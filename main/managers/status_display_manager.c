#include "sdkconfig.h"
#include "managers/status_display_manager.h"

#ifdef CONFIG_WITH_STATUS_DISPLAY

#define LOG_LOCAL_LEVEL ESP_LOG_DEBUG

#include <string.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>

#include "driver/i2c_master.h"
#include "driver/gpio.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/timers.h"
#include "freertos/task.h"
#include "i2c_bus_lock.h"
#include "managers/settings_manager.h"
#include "core/utils.h"
#include "managers/status_display_animations.h"
#ifdef CONFIG_HAS_LORA
#include "managers/lora_manager.h"
#include "managers/lora_mesh.h"
#include "managers/lora_phoneapi.h"
#endif
#ifdef CONFIG_HAS_MESHCORE
#include "managers/meshcore_manager.h"
#include "managers/meshcore_mesh.h"
#include "managers/meshcore_ble.h"
#endif

static esp_err_t status_display_send(uint8_t control, const uint8_t *data, size_t len);

#define STATUS_DISPLAY_I2C_PORT CONFIG_STATUS_DISPLAY_I2C_PORT
#define STATUS_DISPLAY_ADDR CONFIG_STATUS_DISPLAY_I2C_ADDRESS
#define STATUS_CMD 0x00
#define STATUS_DATA 0x40

#if CONFIG_STATUS_DISPLAY_ROTATE_180
#define STATUS_SEGMENT_REMAP_CMD 0xA1
#define STATUS_COM_SCAN_CMD 0xC8
#else
#define STATUS_SEGMENT_REMAP_CMD 0xA0
#define STATUS_COM_SCAN_CMD 0xC0
#endif

static const char *TAG = "StatusDisplay";

static SemaphoreHandle_t s_mutex;
static bool s_ready;
static i2c_master_bus_handle_t s_i2c_bus;
static i2c_master_dev_handle_t s_display_dev;
static bool s_i2c_bus_owned;
static uint8_t *s_buffer;
static uint8_t s_dirty_pages; // pages pending flush (bit = page)
static uint8_t s_drawn_pages; // pages drawn in the last render pass
#define STATUS_BUFFER_SIZE (128 * 8)
#define STATUS_ANIM_TASK_STACK_BYTES 4096
static char s_line1[24];
static char s_line2[24];
// Set by status_display_set_lines_hold(): the held content (e.g. the BLE
// pairing PIN) owns the panel until status_display_clear() releases it.
static bool s_hold_display;
/* OLED_MENU_V1: set while the button menu is on screen */
static volatile bool s_menu_active;
static const int SCALE_Y = CONFIG_STATUS_DISPLAY_SCALE_Y; // 1=1:1 pixels, 2=double-height
#if defined(CONFIG_USE_IO_EXPANDER)
static TickType_t s_next_flush_allowed_tick;
static const TickType_t STATUS_DISPLAY_MIN_FLUSH_INTERVAL_TICKS = pdMS_TO_TICKS(200);
#endif
// idle animation settings
static TimerHandle_t s_idle_timer;
static TickType_t s_last_update_tick;
static const TickType_t ANIM_INTERVAL_TICKS = pdMS_TO_TICKS(150);
static const TickType_t STATUS_UPDATE_MIN_INTERVAL_TICKS = pdMS_TO_TICKS(500);
static TickType_t s_last_status_update_tick;
static int s_anim_frame;
static TaskHandle_t s_anim_task;
static StackType_t *s_anim_task_stack;
static StaticTask_t *s_anim_task_tcb;
static TickType_t s_next_anim_allowed_tick;
static TickType_t s_oom_backoff_until;
static bool s_oom_logged;
#ifdef CONFIG_HAS_LORA
static TickType_t s_last_lora_hud_tick;
#define LORA_MESSAGE_PREVIEW_TICKS pdMS_TO_TICKS(8000)
// 0 = the compact LoRa page, 1..9 = the normal selectable idle animations.
// The PRG button cycles pages; on the compact page a double press toggles the
// selected mesh radio (start when off, stop when on).
static uint8_t s_lora_page;
static bool s_lora_was_running;
static uint16_t s_lora_last_nodes;
static uint32_t s_lora_last_incoming_seq;
static TickType_t s_lora_preview_started_tick;
static bool s_lora_preview_visible;
static char s_lora_preview_who[24];
static char s_lora_preview_text[96];
/* Scratch for the compact page's last-message line. Kept off the status task
 * stack (this board has no PSRAM, so the stack is a small internal one and
 * lora_msg_t alone is ~200 bytes). */
static lora_msg_t s_hud_last_msg;
static char s_hud_who[24];
static char s_hud_text[96];
#ifdef CONFIG_HAS_MESHCORE
static mc_msg_t s_hud_mc_msg;   /* MeshCore message scratch, off the task stack */
#endif
/* Double-press window for the PRG button on the compact page. The button is
 * sampled by the 150 ms animation tick, so the window must span at least two
 * samples (a press pair lands ~150-300 ms apart). The first press is held this
 * long so it cannot pre-empt the toggle. */
#define LORA_HUD_DOUBLE_PRESS_TICKS pdMS_TO_TICKS(400)
/* Press debounce. Must be well under the double-press window (and under the
 * 150 ms sampling period) or the second press is swallowed. */
#define pdMS_TO_TICKS(150) pdMS_TO_TICKS(120)
static bool s_hud_press_armed;
static TickType_t s_hud_press_tick;

/* The persisted backend choice (shared with the app toggle and the `mesh` CLI). */
static bool status_display_meshcore_selected(void) {
#ifdef CONFIG_HAS_MESHCORE
    return mc_manager_default_backend_meshcore();
#else
    return false;
#endif
}

/* True while the selected mesh owns the radio. */
static bool status_display_mesh_running(void) {
#ifdef CONFIG_HAS_MESHCORE
    if (mc_manager_is_running()) return true;
#endif
    return lora_manager_is_running();
}

/* Start/stop the selected mesh from the compact page, mirroring the on-screen
 * LoRa toggle so the persisted backend is respected. */
static void status_display_toggle_radio(void) {
#ifdef CONFIG_HAS_MESHCORE
    if (status_display_meshcore_selected()) {
        if (mc_manager_is_running()) mc_manager_stop();
        else (void)mc_manager_start();
        return;
    }
#endif
    if (lora_manager_is_running()) lora_manager_stop();
    else if (!lora_manager_needs_setup()) (void)lora_manager_start();
}

/* Backend the compact page presents: the live radio owner, else the persisted
 * choice — the same rule the on-device LoRa app uses. */
static bool status_display_meshcore_active(void) {
#ifdef CONFIG_HAS_MESHCORE
    if (mc_manager_is_running()) return true;
    if (lora_manager_is_running()) return false;
#endif
    return status_display_meshcore_selected();
}

/* Companion app-link state for the backend being shown. */
static bool status_display_app_linked(bool meshcore) {
#ifdef CONFIG_HAS_MESHCORE
    if (meshcore) return mc_ble_is_linked();
#else
    (void)meshcore;
#endif
    return lora_phoneapi_is_linked();
}

#ifdef CONFIG_HAS_MESHCORE
/* Newest received MeshCore message (the ring also holds our own sends). */
static bool status_display_mc_latest_incoming(mc_msg_t *out) {
    if (!out) return false;
    for (uint16_t i = mc_manager_msg_count(); i > 0; --i) {
        if (!mc_manager_msg_at((uint16_t)(i - 1), out)) continue;
        if (!out->outgoing) return true;
    }
    return false;
}
#endif
#endif
// static int s_i2c_error_streak; // unused

static esp_err_t status_display_init_i2c(void) { /* SD_FIX_OLED_V1 */
    esp_err_t err = ESP_OK;
    if (!s_i2c_bus) {
#if defined(CONFIG_USE_IO_EXPANDER)
        err = i2c_master_get_bus_handle(STATUS_DISPLAY_I2C_PORT, &s_i2c_bus);
#else
        i2c_master_bus_config_t conf = {
            .i2c_port = STATUS_DISPLAY_I2C_PORT,
            .sda_io_num = CONFIG_STATUS_DISPLAY_SDA_PIN,
            .scl_io_num = CONFIG_STATUS_DISPLAY_SCL_PIN,
            .clk_source = I2C_CLK_SRC_DEFAULT,
            .glitch_ignore_cnt = 7,
            .intr_priority = 0,
            .trans_queue_depth = 0,
            .flags.enable_internal_pullup = true,
        };
        err = i2c_new_master_bus(&conf, &s_i2c_bus);
        if (err == ESP_OK) {
            s_i2c_bus_owned = true;
            ESP_LOGI(TAG, "created I2C bus: port %d SDA=%d SCL=%d",
                     STATUS_DISPLAY_I2C_PORT, CONFIG_STATUS_DISPLAY_SDA_PIN, CONFIG_STATUS_DISPLAY_SCL_PIN);
        } else if (err == ESP_ERR_INVALID_STATE) {
            /* port already created by another driver: reuse its handle */
            err = i2c_master_get_bus_handle(STATUS_DISPLAY_I2C_PORT, &s_i2c_bus);
            if (err == ESP_OK) {
                ESP_LOGW(TAG, "I2C port %d already initialized elsewhere, reusing it", STATUS_DISPLAY_I2C_PORT);
            }
        }
#endif
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "I2C bus setup failed: %s", esp_err_to_name(err));
            s_i2c_bus = NULL;
            return err;
        }
    }

    /* check the panel answers; if not, list what is on the bus */
    if (i2c_bus_lock(STATUS_DISPLAY_I2C_PORT, 200)) {
        esp_err_t p = i2c_master_probe(s_i2c_bus, STATUS_DISPLAY_ADDR, 50);
        if (p == ESP_OK) {
            ESP_LOGI(TAG, "OLED ACK at 0x%02X", STATUS_DISPLAY_ADDR);
        } else {
            ESP_LOGE(TAG, "no ACK at 0x%02X (%s), scanning bus...", STATUS_DISPLAY_ADDR, esp_err_to_name(p));
            int found = 0;
            for (uint16_t a = 0x08; a < 0x78; ++a) {
                if (i2c_master_probe(s_i2c_bus, a, 20) == ESP_OK) {
                    ESP_LOGW(TAG, "  device found at 0x%02X", a);
                    found++;
                }
            }
            if (!found) {
                ESP_LOGE(TAG, "  no I2C device responded: check SDA/SCL wiring, 3V3/GND");
            }
        }
        i2c_bus_unlock(STATUS_DISPLAY_I2C_PORT);
    }

    if (!s_display_dev) {
        i2c_device_config_t dev_conf = {
            .dev_addr_length = I2C_ADDR_BIT_LEN_7,
            .device_address = STATUS_DISPLAY_ADDR,
            .scl_speed_hz = 400000,
            .scl_wait_us = 0,
        };
        err = i2c_master_bus_add_device(s_i2c_bus, &dev_conf, &s_display_dev);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "add OLED device failed: %s", esp_err_to_name(err));
        }
    }

    return err;
}

static const uint8_t font_5x7[][5] = {
    {0x00,0x00,0x00,0x00,0x00}, {0x00,0x00,0x5f,0x00,0x00}, {0x00,0x07,0x00,0x07,0x00},
    {0x14,0x7f,0x14,0x7f,0x14}, {0x24,0x2a,0x7f,0x2a,0x12}, {0x23,0x13,0x08,0x64,0x62},
    {0x36,0x49,0x55,0x22,0x50}, {0x00,0x05,0x03,0x00,0x00}, {0x00,0x1c,0x22,0x41,0x00},
    {0x00,0x41,0x22,0x1c,0x00}, {0x14,0x08,0x3e,0x08,0x14}, {0x08,0x08,0x3e,0x08,0x08},
    {0x00,0x50,0x30,0x00,0x00}, {0x08,0x08,0x08,0x08,0x08}, {0x00,0x60,0x60,0x00,0x00},
    {0x20,0x10,0x08,0x04,0x02}, {0x3e,0x51,0x49,0x45,0x3e}, {0x00,0x42,0x7f,0x40,0x00},
    {0x42,0x61,0x51,0x49,0x46}, {0x21,0x41,0x45,0x4b,0x31}, {0x18,0x14,0x12,0x7f,0x10},
    {0x27,0x45,0x45,0x45,0x39}, {0x3c,0x4a,0x49,0x49,0x30}, {0x01,0x71,0x09,0x05,0x03},
    {0x36,0x49,0x49,0x49,0x36}, {0x06,0x49,0x49,0x29,0x1e}, {0x00,0x36,0x36,0x00,0x00},
    {0x00,0x56,0x36,0x00,0x00}, {0x08,0x14,0x22,0x41,0x00}, {0x14,0x14,0x14,0x14,0x14},
    {0x00,0x41,0x22,0x14,0x08}, {0x02,0x01,0x51,0x09,0x06}, {0x32,0x49,0x79,0x41,0x3e},
    {0x7e,0x11,0x11,0x11,0x7e}, {0x7f,0x49,0x49,0x49,0x36}, {0x3e,0x41,0x41,0x41,0x22},
    {0x7f,0x41,0x41,0x22,0x1c}, {0x7f,0x49,0x49,0x49,0x41}, {0x7f,0x09,0x09,0x09,0x01},
    {0x3e,0x41,0x49,0x49,0x7a}, {0x7f,0x08,0x08,0x08,0x7f}, {0x00,0x41,0x7f,0x41,0x00},
    {0x20,0x40,0x41,0x3f,0x01}, {0x7f,0x08,0x14,0x22,0x41}, {0x7f,0x40,0x40,0x40,0x40},
    {0x7f,0x02,0x0c,0x02,0x7f}, {0x7f,0x04,0x08,0x10,0x7f}, {0x3e,0x41,0x41,0x41,0x3e},
    {0x7f,0x09,0x09,0x09,0x06}, {0x3e,0x41,0x51,0x21,0x5e}, {0x7f,0x09,0x19,0x29,0x46},
    {0x46,0x49,0x49,0x49,0x31}, {0x01,0x01,0x7f,0x01,0x01}, {0x3f,0x40,0x40,0x40,0x3f},
    {0x1f,0x20,0x40,0x20,0x1f}, {0x3f,0x40,0x38,0x40,0x3f}, {0x63,0x14,0x08,0x14,0x63},
    {0x07,0x08,0x70,0x08,0x07}, {0x61,0x51,0x49,0x45,0x43}, {0x00,0x7f,0x41,0x41,0x00},
    {0x02,0x04,0x08,0x10,0x20}, {0x00,0x41,0x41,0x7f,0x00}, {0x04,0x02,0x01,0x02,0x04},
    {0x40,0x40,0x40,0x40,0x40}, {0x00,0x01,0x02,0x04,0x00}, {0x20,0x54,0x54,0x54,0x78},
    {0x7f,0x48,0x44,0x44,0x38}, {0x38,0x44,0x44,0x44,0x20}, {0x38,0x44,0x44,0x48,0x7f},
    {0x38,0x54,0x54,0x54,0x18}, {0x08,0x7e,0x09,0x01,0x02}, {0x0c,0x52,0x52,0x52,0x3e},
    {0x7f,0x08,0x04,0x04,0x78}, {0x00,0x44,0x7d,0x40,0x00}, {0x20,0x40,0x44,0x3d,0x00},
    {0x7f,0x10,0x28,0x44,0x00}, {0x00,0x41,0x7f,0x40,0x00}, {0x7c,0x04,0x18,0x04,0x78},
    {0x7c,0x08,0x04,0x04,0x78}, {0x38,0x44,0x44,0x44,0x38}, {0x7c,0x14,0x14,0x14,0x08},
    {0x08,0x14,0x14,0x18,0x7c}, {0x7c,0x08,0x04,0x04,0x08}, {0x48,0x54,0x54,0x54,0x20},
    {0x04,0x3f,0x44,0x40,0x20}, {0x3c,0x40,0x40,0x20,0x7c}, {0x1c,0x20,0x40,0x20,0x1c},
    {0x3c,0x40,0x30,0x40,0x3c}, {0x44,0x28,0x10,0x28,0x44}, {0x0c,0x50,0x50,0x50,0x3c},
    {0x44,0x64,0x54,0x4c,0x44}, {0x00,0x08,0x36,0x41,0x00}, {0x00,0x00,0x7f,0x00,0x00},
    {0x00,0x41,0x36,0x08,0x00}, {0x10,0x08,0x08,0x10,0x08}, {0x00,0x06,0x09,0x09,0x06}
};

static esp_err_t status_display_send(uint8_t control, const uint8_t *data, size_t len) {
    if (!data || !len) return ESP_OK;
    TickType_t now = xTaskGetTickCount();
    if (s_oom_backoff_until && now < s_oom_backoff_until) {
        return ESP_ERR_NO_MEM;
    }
    if (!s_display_dev) {
        return ESP_ERR_INVALID_STATE;
    }
    s_oom_backoff_until = 0;
    s_oom_logged = false;
    bool locked = i2c_bus_lock(STATUS_DISPLAY_I2C_PORT, 120);
    if (!locked) {
        ESP_LOGD(TAG, "status display i2c busy, skipping ctrl=0x%02X", control);
        return ESP_ERR_TIMEOUT;
    }
    i2c_master_transmit_multi_buffer_info_t buffers[] = {
        {.write_buffer = &control, .buffer_size = 1},
        {.write_buffer = data, .buffer_size = len},
    };
    esp_err_t err = i2c_master_multi_buffer_transmit(s_display_dev, buffers, 2, 100);
    i2c_bus_unlock(STATUS_DISPLAY_I2C_PORT);
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "i2c write failed ctrl=0x%02X len=%u err=%s", control, (unsigned)len, esp_err_to_name(err));
    } else {
        ESP_LOGD(TAG, "i2c write ok ctrl=0x%02X len=%u", control, (unsigned)len);
    }
    return err;
}

static esp_err_t status_display_write_command(uint8_t command) {
    return status_display_send(STATUS_CMD, &command, 1);
}

static void status_display_flush(void) {
    if (!s_buffer) return;
#if defined(CONFIG_USE_IO_EXPANDER)
    TickType_t now = xTaskGetTickCount();
    if (now < s_next_flush_allowed_tick) {
        return;
    }
    s_next_flush_allowed_tick = now + STATUS_DISPLAY_MIN_FLUSH_INTERVAL_TICKS;
#endif
    uint8_t dirty = s_dirty_pages;
    for (uint8_t page = 0; page < 8; ++page) {
        if (!(dirty & (uint8_t)(1u << page))) continue;
        uint8_t setup[] = { (uint8_t)(0xB0 | page), 0x00, 0x10 };
        if (status_display_send(STATUS_CMD, setup, sizeof(setup)) != ESP_OK) return;
        const uint8_t *chunk = &s_buffer[page * 128];
        if (status_display_send(STATUS_DATA, chunk, 128) != ESP_OK) return;
        s_dirty_pages &= (uint8_t)~(1u << page);
#if defined(CONFIG_USE_IO_EXPANDER)
        // brief pause lets other IO expander clients grab the bus between bursts;
        // skipped after the last page and for partial flushes
        if (s_dirty_pages) vTaskDelay(pdMS_TO_TICKS(5));
#endif
    }
}

static void status_display_clear_buffer(void) {
    if (s_buffer) memset(s_buffer, 0, STATUS_BUFFER_SIZE);
}

static void status_display_plot_pixel(int x, int y, bool on) {
    if (!s_buffer || x < 0 || x >= 128 || y < 0 || y >= 64) return;
    int index = x + (y / 8) * 128;
    uint8_t bit = 1u << (y & 7);
    if (on) s_buffer[index] |= bit; else s_buffer[index] &= (uint8_t)~bit;
    uint8_t page_bit = (uint8_t)(1u << (y / 8));
    s_drawn_pages |= page_bit;
    s_dirty_pages |= page_bit;
}

static void status_display_draw_char(int x, int y, char c) {
    if (c < 32 || c > 126) c = ' ';
    const uint8_t *glyph = font_5x7[(int)c - 32];
    for (int col = 0; col < 5; ++col) {
        uint8_t column = glyph[col];
        for (int row = 0; row < 7; ++row) {
            bool on = (column >> row) & 0x01;
            // scale vertically by drawing multiple rows per bit
            for (int sy = 0; sy < SCALE_Y; ++sy) {
                status_display_plot_pixel(x + col, y + row * SCALE_Y + sy, on);
            }
        }
    }
}

static void status_display_draw_char_rot90_right(int x, int y, char c)
{
    if (c < 32 || c > 126) c = ' ';
    const uint8_t *glyph = font_5x7[(int)c - 32];
    const int w = 5;
    const int h = 7;
    for (int col = 0; col < w; ++col) {
        uint8_t column = glyph[col];
        for (int row = 0; row < h; ++row) {
            bool on = (column >> row) & 0x01;
            if (!on) continue;
            int X = x + (h - 1 - row);
            int Y = y + col * SCALE_Y;
            for (int sy = 0; sy < SCALE_Y; ++sy) {
                status_display_plot_pixel(X, Y + sy, true);
            }
        }
    }
}

static void status_display_draw_text(int x, int y, const char *text) {
    int cursor = x;
    while (*text && cursor < 128 - 6) {
        status_display_draw_char(cursor, y, *text);
        cursor += 6;
        ++text;
    }
}

#ifdef CONFIG_HAS_LORA
static void status_display_lora_frame_locked(void) {
    s_dirty_pages |= s_drawn_pages;
    s_drawn_pages = 0;
    status_display_clear_buffer();

    // A simple frame keeps this page distinct while leaving room for readable text.
    for (int x = 0; x < 128; x++) {
        status_display_plot_pixel(x, 0, true);
        status_display_plot_pixel(x, 63, true);
    }
    for (int y = 0; y < 64; y++) {
        status_display_plot_pixel(0, y, true);
        status_display_plot_pixel(127, y, true);
    }
    for (int x = 1; x < 127; x++) status_display_plot_pixel(x, 11, true);
}

static void status_display_lora_copy_preview(char *out, size_t out_len,
                                             const char *in) {
    if (!out || out_len == 0) return;
    size_t used = 0;
    bool last_space = true;
    while (in && *in && used + 1 < out_len) {
        unsigned char c = (unsigned char)*in++;
        if (c == '\r' || c == '\n' || c == '\t') c = ' ';
        if (c < 32 || c > 126) c = '?';
        if (c == ' ' && last_space) continue;
        out[used++] = (char)c;
        last_space = (c == ' ');
    }
    while (used > 0 && out[used - 1] == ' ') used--;
    out[used] = '\0';
}

static const char *status_display_lora_wrap_line(const char *src, char out[21]) {
    while (*src == ' ') src++;
    size_t left = strlen(src);
    size_t take = left > 20 ? 20 : left;
    if (left > 20) {
        size_t split = take;
        while (split > 0 && src[split] != ' ') split--;
        if (split > 0) take = split;
    }
    memcpy(out, src, take);
    out[take] = '\0';
    src += take;
    while (*src == ' ') src++;
    return src;
}

static bool status_display_lora_preview_update(TickType_t now) {
    bool have_new = false;
    if (status_display_meshcore_active()) {
#ifdef CONFIG_HAS_MESHCORE
        uint32_t seq = 0;
        if (mc_manager_latest_message(&s_hud_mc_msg, &seq) &&
            seq != 0 && seq != s_lora_last_incoming_seq) {
            s_lora_last_incoming_seq = seq;
            /* Only received traffic gets a preview, never our own sends. */
            have_new = !s_hud_mc_msg.outgoing;
            if (have_new) {
                status_display_lora_copy_preview(s_lora_preview_who,
                                                 sizeof(s_lora_preview_who), s_hud_mc_msg.who);
                status_display_lora_copy_preview(s_lora_preview_text,
                                                 sizeof(s_lora_preview_text), s_hud_mc_msg.text);
            }
        }
#endif
    } else {
        uint32_t seq = 0;
        if (lora_manager_latest_incoming(&s_hud_last_msg, &seq) &&
            seq != 0 && seq != s_lora_last_incoming_seq) {
            s_lora_last_incoming_seq = seq;
            have_new = true;
            status_display_lora_copy_preview(s_lora_preview_who,
                                             sizeof(s_lora_preview_who), s_hud_last_msg.who);
            status_display_lora_copy_preview(s_lora_preview_text,
                                             sizeof(s_lora_preview_text), s_hud_last_msg.text);
        }
    }
    if (have_new) {
        if (s_lora_preview_who[0] == '\0') snprintf(s_lora_preview_who, sizeof(s_lora_preview_who), "UNKNOWN");
        if (s_lora_preview_text[0] == '\0') snprintf(s_lora_preview_text, sizeof(s_lora_preview_text), "(empty message)");
        s_lora_preview_started_tick = now;
        s_lora_preview_visible = true;
        s_last_lora_hud_tick = 0;
        ESP_LOGI(TAG, "message preview: %.20s: %.40s",
                 s_lora_preview_who, s_lora_preview_text);
    }
    if (s_lora_preview_visible &&
        now - s_lora_preview_started_tick >= LORA_MESSAGE_PREVIEW_TICKS) {
        s_lora_preview_visible = false;
        s_last_lora_hud_tick = 0;
    }
    return s_lora_preview_visible;
}

static void status_display_render_lora_preview_locked(void) {
    if (!s_buffer) return;
    status_display_lora_frame_locked();

    bool dm = strncmp(s_lora_preview_who, "DM:", 3) == 0;
    const char *who = dm ? s_lora_preview_who + 3 : s_lora_preview_who;
    char line[24];
    snprintf(line, sizeof(line), "%s  %s", dm ? "NEW DM" : "NEW CHAT",
             status_display_app_linked(status_display_meshcore_active()) ? "APP:LINK"
                                                                         : "APP:WAIT");
    status_display_draw_text(4, 2, line);
    char who_disp[sizeof(s_lora_preview_who)];
    snprintf(who_disp, sizeof(who_disp), "%s", who);
    privacy_redact_text(who_disp);
    snprintf(line, sizeof(line), "FROM: %.14s", who_disp);
    status_display_draw_text(4, 15, line);

    const char *next = s_lora_preview_text;
    for (int row = 0; row < 3; row++) {
        char wrapped[21];
        next = status_display_lora_wrap_line(next, wrapped);
        status_display_draw_text(4, 27 + row * 12, wrapped);
        if (*next == '\0') break;
    }
    status_display_flush();
}

static void status_display_render_lora_hud_locked(const lora_status_t *st,
                                                   bool mesh_running,
                                                   bool meshcore,
                                                   TickType_t now) {
    if (!st || !s_buffer) return;
    status_display_lora_frame_locked();

    char line[24];
    const char *headline = !mesh_running ? (meshcore ? "MC OFF" : "LORA OFF")
                          : (st->node_count > s_lora_last_nodes) ? "NEW NODE"
                          : (meshcore ? "MESHCORE" : "LORA");
    snprintf(line, sizeof(line), "%s  %s", headline,
             status_display_app_linked(meshcore) ? "APP:LINK" : "APP:WAIT");
    status_display_draw_text(4, 2, line);

    uint32_t mhz = st->freq_hz / 1000000u;
    uint32_t khz = (st->freq_hz % 1000000u) / 1000u;
    if (meshcore) {
        /* MeshCore has no region/band-plan concept, just a frequency. */
        snprintf(line, sizeof(line), "MC %u.%03u SF%d", (unsigned)mhz, (unsigned)khz, st->sf);
    } else {
        snprintf(line, sizeof(line), "%s %u.%03u SF%d",
                 lora_region_name((int)st->region), (unsigned)mhz, (unsigned)khz, st->sf);
    }
    status_display_draw_text(4, 15, line);

#ifdef CONFIG_HAS_MESHCORE
    unsigned msgs = meshcore ? (unsigned)mc_manager_msg_count()
                             : (unsigned)lora_manager_msg_count();
#else
    unsigned msgs = (unsigned)lora_manager_msg_count();
#endif
    if (meshcore) {
        /* No hop limit / relay in MeshCore. */
        snprintf(line, sizeof(line), "N:%d M:%u", st->node_count, msgs);
    } else {
        snprintf(line, sizeof(line), "N:%d M:%u H:%d", st->node_count, msgs, st->hop_limit);
    }
    status_display_draw_text(4, 27, line);

    if (meshcore) {
        snprintf(line, sizeof(line), "TX:%lu RX:%lu",
                 (unsigned long)st->tx_ok, (unsigned long)st->rx_ok);
    } else {
        snprintf(line, sizeof(line), "TX:%lu RX:%lu R:%lu",
                 (unsigned long)st->tx_ok, (unsigned long)st->rx_ok,
                 (unsigned long)st->tx_relay);
    }
    status_display_draw_text(4, 39, line);

    uint32_t errors = st->tx_fail + st->rx_crc_err;
    uint32_t drops = st->q_drops + st->duty_drops;
    bool show_health = (errors || drops) &&
                       (((now / pdMS_TO_TICKS(3000)) & 1u) != 0);

    /* Newest received message for the backend being shown. */
    const char *msg_text = NULL;
    if (mesh_running) {
        if (meshcore) {
#ifdef CONFIG_HAS_MESHCORE
            if (status_display_mc_latest_incoming(&s_hud_mc_msg)) {
                status_display_lora_copy_preview(s_hud_who, sizeof(s_hud_who), s_hud_mc_msg.who);
                status_display_lora_copy_preview(s_hud_text, sizeof(s_hud_text), s_hud_mc_msg.text);
                msg_text = s_hud_text;
            }
#endif
        } else {
            uint32_t seq = 0;
            if (lora_manager_latest_incoming(&s_hud_last_msg, &seq)) {
                status_display_lora_copy_preview(s_hud_who, sizeof(s_hud_who), s_hud_last_msg.who);
                status_display_lora_copy_preview(s_hud_text, sizeof(s_hud_text), s_hud_last_msg.text);
                msg_text = s_hud_text;
            }
        }
    }
    const char *who_txt = s_hud_who;
    if (msg_text && strncmp(who_txt, "DM:", 3) == 0) who_txt += 3;

    if (!mesh_running) {
        /* Stopped: say exactly how to bring the radio up from this page. */
        const char *hint = (!status_display_meshcore_selected() &&
                            lora_manager_needs_setup())
                               ? "SET REGION IN APP"
                               : "PRESS 2X TO START";
        snprintf(line, sizeof(line), "%s", hint);
    } else if (msg_text && (who_txt[0] || msg_text[0])) {
        /* Keep the most recent message on screen instead of only showing it
         * during the new-message preview. */
        char who_disp[sizeof(s_hud_who)];
        snprintf(who_disp, sizeof(who_disp), "%s", who_txt);
        privacy_redact_text(who_disp);
        snprintf(line, sizeof(line), "%.7s: %.12s",
                 who_disp[0] ? who_disp : "UNKNOWN",
                 msg_text[0] ? msg_text : "(empty)");
    } else if (show_health) {
        snprintf(line, sizeof(line), "ERR:%lu Q:%lu DUP:%lu",
                 (unsigned long)errors, (unsigned long)drops,
                 (unsigned long)st->rx_dups);
    } else if (st->last_rssi != 0) {
        snprintf(line, sizeof(line), "RSSI:%d SNR:%.1f", st->last_rssi,
                 (double)st->last_snr);
    } else {
        snprintf(line, sizeof(line), "READY ERR:%lu Q:%lu",
                 (unsigned long)errors, (unsigned long)drops);
    }
    status_display_draw_text(4, 51, line);
    status_display_flush();
    s_lora_last_nodes = (uint16_t)st->node_count;
}
#endif

static void status_display_render_locked(const char *line_one, const char *line_two) {
    // pages from the previous pass still hold content: re-flush them to erase
    s_dirty_pages |= s_drawn_pages;
    s_drawn_pages = 0;
    status_display_clear_buffer();
    int len1 = (int)strlen(line_one);
    int len2 = (int)strlen(line_two);
    int w1 = len1 * 6;
    int w2 = len2 * 6;
    if (w1 > 128) w1 = 128;
    if (w2 > 128) w2 = 128;
    int x1 = (128 - w1) / 2;
    int x2 = (128 - w2) / 2;
    if (x1 < 0) x1 = 0;
    if (x2 < 0) x2 = 0;
    int line_height = 7 * SCALE_Y;
    int gap = 6;
    int total_h = line_height * 2 + gap;
    int y_base = (64 - total_h) / 2;
    if (y_base < 0) y_base = 0;
    status_display_draw_text(x1, y_base, line_one);
    status_display_draw_text(x2, y_base + line_height + gap, line_two);
    status_display_flush();
}

static void status_display_render(const char *line_one, const char *line_two) {
    if (!s_ready) return;
    if (s_menu_active) return; /* OLED_MENU_V1: redrawn when the menu closes */
    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(100)) != pdTRUE) return;
    status_display_render_locked(line_one, line_two);
    xSemaphoreGive(s_mutex);
}

static void anim_clear(void *user)
{
    (void)user;
    status_display_clear_buffer();
}

static void anim_flush(void *user)
{
    (void)user;
    status_display_flush();
}

static void anim_plot_pixel(void *user, int x, int y, bool on)
{
    (void)user;
    status_display_plot_pixel(x, y, on);
}

static void anim_draw_text(void *user, int x, int y, const char *text)
{
    (void)user;
    status_display_draw_text(x, y, text);
}

static void anim_draw_char_rot90_right(void *user, int x, int y, char c)
{
    (void)user;
    status_display_draw_char_rot90_right(x, y, c);
}

static bool status_idle_delay_elapsed(TickType_t now)
{
    uint32_t timeout_ms = settings_get_status_idle_timeout_ms(&G_Settings);
    if (timeout_ms == 0 || timeout_ms == UINT32_MAX) {
        return false;
    }
    TickType_t required = pdMS_TO_TICKS(timeout_ms);
    return (now - s_last_update_tick) >= required;
}

static void status_display_idle_timer_cb(TimerHandle_t t) {
    (void)t;
    // timer runs in FreeRTOS timer task context; keep it light and just notify
    if (s_anim_task) {
        xTaskNotifyGive(s_anim_task);
    }
}

/* Advance to the next status page: the compact LoRa page plus the idle
 * animations on LoRa builds, or just the animation cycle otherwise. */
static void status_display_button_cycle(void) {
#ifdef CONFIG_HAS_LORA
    s_lora_page = (uint8_t)((s_lora_page + 1) % 10);
    if (s_lora_page > 0) {
        settings_set_status_idle_animation(&G_Settings,
                                           (IdleAnimation)(s_lora_page - 1));
        settings_persist_setting(SETTING_IDLE_ANIMATION);
    }
    ESP_LOGI(TAG, "button: page %u/9 (%s)", (unsigned)s_lora_page,
             s_lora_page == 0 ? "LoRa HUD" : "animation");
#else
    IdleAnimation cur = settings_get_status_idle_animation(&G_Settings);
    IdleAnimation next = (IdleAnimation)(((int)cur + 1) % 9);
    settings_set_status_idle_animation(&G_Settings, next);
    settings_persist_setting(SETTING_IDLE_ANIMATION);
#endif
    s_last_update_tick = 0;
    status_display_animations_reset();
}

static void status_display_anim_task(void *arg) {
    (void)arg;
#if CONFIG_STATUS_DISPLAY_BUTTON_PIN >= 0
    int btn_last = 0;
    TickType_t btn_lockout = 0;
#endif
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        TickType_t now = xTaskGetTickCount();
        // A held screen owns the panel: don't let the HUD/animations repaint
        // over it (this is what made the BLE pairing PIN flicker away).
        if (s_hold_display) continue;
        if (s_menu_active) continue; /* OLED_MENU_V1 */
#ifdef CONFIG_HAS_LORA
        lora_status_t lora_status;
        memset(&lora_status, 0, sizeof(lora_status));
        lora_manager_get_status(&lora_status);
        /* Follow the selected backend, so starting MeshCore from the compact
         * page is not reported as "LoRa off". */
        bool mesh_running = status_display_mesh_running();
        bool meshcore = status_display_meshcore_active();
#ifdef CONFIG_HAS_MESHCORE
        if (meshcore) {
            /* Present the MeshCore radio through the same record the page
             * draws. Region and hop limit have no MeshCore equivalent; the
             * render switches those labels when meshcore is set. */
            mc_status_t mc;
            mc_manager_get_status(&mc);
            lora_status.running = mc.running;
            lora_status.radio_present = mc.radio_present;
            lora_status.freq_hz = (uint32_t)(mc.freq_mhz * 1000000.0f + 0.5f);
            lora_status.sf = mc.sf;
            lora_status.bw_khz = (int)(mc.bw_khz + 0.5f);
            lora_status.cr = mc.cr;
            lora_status.tx_dbm = mc.tx_dbm;
            lora_status.tx_ok = mc.tx_ok;
            lora_status.tx_fail = mc.tx_fail;
            lora_status.rx_ok = mc.rx_ok;
            lora_status.rx_dups = mc.rx_dup;
            lora_status.rx_crc_err = mc.rx_bad;
            lora_status.last_rssi = mc.last_rssi;
            lora_status.last_snr = mc.last_snr;
            lora_status.node_count = mc.node_count;
            lora_status.tx_relay = 0;
            lora_status.q_drops = 0;
            lora_status.duty_drops = 0;
        }
#endif
        if (mesh_running && !s_lora_was_running) {
            s_lora_page = 0;
            s_last_lora_hud_tick = 0;
        }
        if (!mesh_running) {
            /* Keep the selected page: the compact HUD stays reachable (and
             * shows the start hint) while the radio is stopped. */
            s_lora_preview_visible = false;
            s_last_lora_hud_tick = 0;
        }
        s_lora_was_running = mesh_running;
        /* Message previews only appear for traffic received while running. */
        bool lora_preview_active = mesh_running &&
                                   status_display_lora_preview_update(now);
#endif
#if CONFIG_STATUS_DISPLAY_BUTTON_PIN >= 0
        // PRG: a single press cycles pages. On the compact LoRa page a double
        // press toggles the radio, so the first press is held for the window
        // before it is treated as a page step.
        {
            int lvl = btn_last; /* OLED_MENU_V1: button handled by the menu task */
            if (btn_last == 0 && lvl == 1 &&
                (btn_lockout == 0 ||
                 (now - btn_lockout) > pdMS_TO_TICKS(150))) {
                btn_lockout = now;
#ifdef CONFIG_HAS_LORA
                if (lora_preview_active) {
                    s_lora_preview_visible = false;
                    lora_preview_active = false;
                    s_last_lora_hud_tick = 0;
                    s_hud_press_armed = false;
                    status_display_animations_reset();
                    ESP_LOGI(TAG, "button: dismissed LoRa message preview");
                } else if (s_lora_page == 0) {
                    if (s_hud_press_armed &&
                        (now - s_hud_press_tick) <= LORA_HUD_DOUBLE_PRESS_TICKS) {
                        s_hud_press_armed = false;
                        ESP_LOGI(TAG, "button: double press -> %s %s",
                                 status_display_mesh_running() ? "stop" : "start",
                                 status_display_meshcore_selected() ? "MeshCore" : "Meshtastic");
                        status_display_toggle_radio();
                        s_last_lora_hud_tick = 0;
                    } else {
                        s_hud_press_armed = true;
                        s_hud_press_tick = now;
                    }
                } else {
                    s_hud_press_armed = false;
                    status_display_button_cycle();
                }
#else
                status_display_button_cycle();
#endif
            }
#ifdef CONFIG_HAS_LORA
            /* No second press arrived in time: run the held page step. */
            if (s_hud_press_armed && s_lora_page == 0 &&
                (now - s_hud_press_tick) > LORA_HUD_DOUBLE_PRESS_TICKS) {
                s_hud_press_armed = false;
                status_display_button_cycle();
            }
#endif
            btn_last = lvl;
        }
#endif
#ifdef CONFIG_HAS_LORA
        if (lora_preview_active) {
            if (s_last_lora_hud_tick == 0 ||
                now - s_last_lora_hud_tick >= pdMS_TO_TICKS(1000)) {
                if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
                    status_display_render_lora_preview_locked();
                    xSemaphoreGive(s_mutex);
                    s_last_lora_hud_tick = now;
                }
            }
            continue;
        }
        if (s_lora_page == 0) {
            if (s_last_lora_hud_tick == 0 ||
                now - s_last_lora_hud_tick >= pdMS_TO_TICKS(1000)) {
                if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
                    status_display_render_lora_hud_locked(&lora_status, mesh_running,
                                                          meshcore, now);
                    xSemaphoreGive(s_mutex);
                    s_last_lora_hud_tick = now;
                }
            }
            continue;
        }
        s_last_lora_hud_tick = 0;
#endif
#ifdef CONFIG_HAS_LORA
        bool lora_alt_page = s_lora_page != 0;
#else
        bool lora_alt_page = false;
#endif
        if (!lora_alt_page && !status_idle_delay_elapsed(now)) {
            status_display_animations_reset();
            continue;
        }
        if (now < s_next_anim_allowed_tick) continue;
        s_next_anim_allowed_tick = now + ANIM_INTERVAL_TICKS;

        s_anim_frame++;

        IdleAnimation anim = settings_get_status_idle_animation(&G_Settings);
#ifdef CONFIG_HAS_LORA
        if (lora_alt_page) anim = (IdleAnimation)(s_lora_page - 1);
#endif

        if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
            // pages from the previous pass still hold content: re-flush them to erase
            s_dirty_pages |= s_drawn_pages;
            s_drawn_pages = 0;
            StatusAnimGfx gfx = {
                .clear = anim_clear,
                .flush = anim_flush,
                .plot_pixel = anim_plot_pixel,
                .draw_text = anim_draw_text,
                .draw_char_rot90_right = anim_draw_char_rot90_right,
                .width = 128,
                .height = 64,
                .scale_y = SCALE_Y,
                .font_char_width = 5,
                .font_char_height = 7,
                .user = NULL,
            };

            status_display_clear_buffer();
            status_display_animations_step(anim, now, s_anim_frame, &gfx);
            status_display_flush();
            xSemaphoreGive(s_mutex);
        }
    }
}

static void status_display_sanitize(char *dst, size_t dst_len, const char *src) {
    if (!dst_len) return;
    size_t pos = 0;
    while (src && *src && pos < dst_len - 1) {
        char c = *src++;
        if (!isprint((unsigned char)c)) c = ' ';
        dst[pos++] = c;
    }
    dst[pos] = '\0';
}

static bool status_display_ensure_anim_task(void) {
    if (s_anim_task != NULL) {
        return true;
    }
    // LoRa builds keep the worker because it also owns the live radio HUD.
#ifndef CONFIG_HAS_LORA
    // Idle animation disabled -> no worker needed, ever. Saves 3k stack + TCB.
    uint32_t timeout_ms = settings_get_status_idle_timeout_ms(&G_Settings);
    if (timeout_ms == 0 || timeout_ms == UINT32_MAX) {
        return false;
    }
#endif
    s_next_anim_allowed_tick = 0;
    s_anim_task_stack = heap_caps_malloc(STATUS_ANIM_TASK_STACK_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_anim_task_tcb = heap_caps_malloc(sizeof(StaticTask_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (s_anim_task_stack && s_anim_task_tcb) {
        s_anim_task = xTaskCreateStatic(status_display_anim_task, "status_anim",
                                        STATUS_ANIM_TASK_STACK_BYTES, NULL,
                                        tskIDLE_PRIORITY + 1,
                                        s_anim_task_stack, s_anim_task_tcb);
        if (s_anim_task) {
            ESP_LOGI(TAG, "status animation task stack allocated from PSRAM: %d bytes", STATUS_ANIM_TASK_STACK_BYTES);
            return true;
        }
    }
    free(s_anim_task_stack);
    free(s_anim_task_tcb);
    s_anim_task_stack = NULL;
    s_anim_task_tcb = NULL;
    if (xTaskCreate(status_display_anim_task, "status_anim", STATUS_ANIM_TASK_STACK_BYTES,
                    NULL, tskIDLE_PRIORITY + 1, &s_anim_task) == pdPASS) {
        return true;
    }
    s_anim_task = NULL;
    return false;
}


/* ======================= OLED_MENU_V8 =======================
 * One-button recon + pentest menu on the status OLED.
 *   tap  = next row (from the normal screen: open the menu)
 *   hold = select   (bar fills along the bottom while holding)
 * Attacks go through simulateCommand(), the same queue the web UI uses, and
 * each one asks for a second hold to confirm. Use only where authorised.
 */
#if CONFIG_STATUS_DISPLAY_BUTTON_PIN >= 0
#include "esp_wifi.h"
#include "esp_timer.h"
#include "scans/wifi/ap_scan.h"
#include "managers/wifi_manager.h"
#include "scans/wifi/station_scan.h"
#include "core/ouis.h"
#if !defined(CONFIG_IDF_TARGET_ESP32S2) && !defined(GHOSTESP_NO_NATIVE_BLE)
#include "scans/ble/advertiser_scan.h"
#define OLED_MENU_HAS_BLE 1
#else
#define OLED_MENU_HAS_BLE 0
#endif
#ifdef CONFIG_HAS_BADUSB
#include <stdlib.h>
#include "managers/badusb_manager.h"
#include "managers/oled_badusb_payloads.h" /* user-editable embedded scripts */
#define OLED_MENU_BADUSB_MAX 16
#endif

#ifndef OLED_MENU_BTN_ACTIVE_LEVEL
#define OLED_MENU_BTN_ACTIVE_LEVEL 1 /* TTP223: output HIGH while touched */
#endif
#define OLED_MENU_POLL_MS 20
#define OLED_MENU_TAP_MIN_MS 40
#define OLED_MENU_HOLD_MS 550
#define OLED_MENU_BAR_DELAY_MS 120
#define OLED_MENU_TIMEOUT_MS 30000
#define OLED_MENU_REFRESH_MS 1000
#define OLED_MENU_SCAN_POLL_MS 250
#define OLED_MENU_SCAN_EST_MS 6000
#define OLED_MENU_SCAN_MAX_MS 20000
#define OLED_MENU_VISIBLE 5
#define OLED_MENU_AP_MAX 40

void simulateCommand(const char *commandString);

typedef enum {
    MS_OFF, MS_MENU, MS_WIFI_SCANNING, MS_WIFI_LIST, MS_WIFI_ACTIONS, MS_WIFI_DETAIL,
    MS_STA_LIST, MS_STA_DETAIL, MS_BLE_LIST, MS_BLE_DETAIL,
    MS_PENTEST,
#ifdef CONFIG_HAS_BADUSB
    MS_BADUSB, MS_BADUSB_SCRIPTS, MS_BADUSB_PAYLOADS,
#endif
    MS_CONFIRM, MS_HELP, MS_INFO, MS_REBOOT
} oled_menu_state_t;

enum {
    IC_WIFI, IC_LIST, IC_STA, IC_BLE, IC_STOP, IC_ANIM, IC_INFO, IC_POWER, IC_BACK,
    IC_SKULL, IC_DEAUTH, IC_BEACON, IC_PORTAL, IC_SHIELD, IC_DETAIL, IC_HELP
};
enum {
    A_WIFI_SCAN, A_WIFI_LIST, A_STA, A_BLE, A_PENTEST, A_STOP, A_ANIM, A_HELP,
    A_INFO, A_REBOOT, A_EXIT
};

/* 7x7 icons, one byte per row, bit7 = leftmost pixel */
static const uint8_t k_icons[][7] = {
    [IC_WIFI]   = {0x7C, 0x82, 0x38, 0x44, 0x00, 0x10, 0x00},
    [IC_LIST]   = {0x00, 0xFE, 0x00, 0xFE, 0x00, 0xFE, 0x00},
    [IC_STA]    = {0x38, 0x28, 0x28, 0x28, 0x38, 0x38, 0x00},
    [IC_BLE]    = {0x18, 0x54, 0x38, 0x10, 0x38, 0x54, 0x18},
    [IC_STOP]   = {0x00, 0x7C, 0x7C, 0x7C, 0x7C, 0x7C, 0x00},
    [IC_ANIM]   = {0x10, 0x54, 0x38, 0xFE, 0x38, 0x54, 0x10},
    [IC_INFO]   = {0x7C, 0x92, 0x82, 0x92, 0x92, 0x92, 0x7C},
    [IC_POWER]  = {0x10, 0x54, 0x92, 0x92, 0x82, 0x44, 0x38},
    [IC_BACK]   = {0x00, 0x10, 0x30, 0x7E, 0x30, 0x10, 0x00},
    [IC_SKULL]  = {0x38, 0x7C, 0xAA, 0x7C, 0x7C, 0x54, 0x54},
    [IC_DEAUTH] = {0x7C, 0x82, 0x38, 0x54, 0x38, 0x82, 0x44},
    [IC_BEACON] = {0x10, 0x10, 0x38, 0x38, 0x7C, 0x7C, 0x7C},
    [IC_PORTAL] = {0x38, 0x44, 0xBA, 0xA2, 0xBA, 0x44, 0x38},
    [IC_SHIELD] = {0x7C, 0x7C, 0x7C, 0x7C, 0x38, 0x38, 0x10},
    [IC_DETAIL] = {0x7E, 0x42, 0x5A, 0x42, 0x5A, 0x42, 0x7E},
    [IC_HELP]   = {0x38, 0x44, 0x04, 0x18, 0x10, 0x00, 0x10},
};

typedef struct { const char *label; uint8_t icon; uint8_t act; } oled_menu_item_t;

static const oled_menu_item_t s_menu_items[] = {
    {"WiFi Scan",    IC_WIFI,  A_WIFI_SCAN},
    {"WiFi Results", IC_LIST,  A_WIFI_LIST},
    {"Stations",     IC_STA,   A_STA},
#if OLED_MENU_HAS_BLE
    {"BLE Scan",     IC_BLE,   A_BLE},
#endif
    {"Pentest",      IC_SKULL, A_PENTEST},
    {"Stop All",     IC_STOP,  A_STOP},
    {"Animation",    IC_ANIM,  A_ANIM},
    {"Help",         IC_HELP,  A_HELP},
    {"Info",         IC_INFO,  A_INFO},
    {"Reboot",       IC_POWER, A_REBOOT},
    {"Exit",         IC_BACK,  A_EXIT},
};
#define OLED_MENU_COUNT ((int)(sizeof(s_menu_items) / sizeof(s_menu_items[0])))

/* An action row in a submenu or on the network-actions page.
 * cmd1/cmd2: shell commands run in order (NULL = none). confirm: ask HOLD=START.
 * A NULL cmd1 with act != 0 is a special handled in menu_run_special(). */
typedef struct {
    const char *label;
    uint8_t icon;
    uint8_t confirm;
    uint8_t special; /* 0 = run cmd1/cmd2; else a SP_* code */
    const char *cmd1;
    const char *cmd2;
} oled_act_t;

enum {
    SP_NONE, SP_BACK, SP_DETAILS, SP_DEAUTH, SP_HANDSHAKE, SP_STOP_PT,
    SP_BADUSB, SP_BADUSB_SCRIPTS, SP_BADUSB_PAYLOADS
};

static const oled_act_t s_pentest[] = {
    {"Deauth Flood",    IC_DEAUTH, 1, SP_NONE, "wifitest -p",  NULL},
    {"Auth Flood",      IC_DEAUTH, 1, SP_NONE, "wifitest -a",  NULL},
    {"EAPOL Logoff",    IC_DEAUTH, 1, SP_NONE, "wifitest -e",  NULL},
    {"Channel Switch",  IC_DEAUTH, 1, SP_NONE, "wifitest -c",  NULL},
    {"Bad Msg",         IC_DEAUTH, 1, SP_NONE, "wifitest -b",  NULL},
    {"Beacon Rickroll", IC_BEACON, 1, SP_NONE, "beaconspam -rr", NULL},
    {"Beacon Random",   IC_BEACON, 1, SP_NONE, "beaconspam -r",  NULL},
    {"Beacon AP-List",  IC_BEACON, 1, SP_NONE, "beaconspam -l",  NULL},
#if OLED_MENU_HAS_BLE
    {"BLE Spam Apple",  IC_BLE,    1, SP_NONE, "blespam -apple",   NULL},
    {"BLE Spam MS",     IC_BLE,    1, SP_NONE, "blespam -ms",      NULL},
    {"BLE Spam Samsung",IC_BLE,    1, SP_NONE, "blespam -samsung", NULL},
    {"BLE Spam Google", IC_BLE,    1, SP_NONE, "blespam -google",  NULL},
#endif
    {"Evil Portal",     IC_PORTAL, 1, SP_NONE, "startportal default FreeWiFi", NULL},
    {"Karma",           IC_PORTAL, 1, SP_NONE, "karma start", NULL},
    {"DNS Sinkhole",    IC_SHIELD, 1, SP_NONE, "sinkhole start", NULL},
    {"DHCP Starve",     IC_STA,    1, SP_NONE, "dhcpstarve start", NULL},
#ifdef CONFIG_HAS_BADUSB
    {"BadUSB",          IC_SKULL,  0, SP_BADUSB, NULL, NULL},
#endif
    {"Deauth Detector", IC_SHIELD, 0, SP_NONE, "pineap", NULL},
    {"Stop Pentest",    IC_STOP,   0, SP_STOP_PT, NULL, NULL},
    {"Back",            IC_BACK,   0, SP_BACK, NULL, NULL},
};
#define OLED_PENTEST_COUNT ((int)(sizeof(s_pentest) / sizeof(s_pentest[0])))

#ifdef CONFIG_HAS_BADUSB
/* BadUSB submenu. "Run Built-in" + jiggler + keyboard work with no SD card;
 * "Run SD Script" needs scripts in /mnt/ghostesp/badusb/ (an SD card). */
static const oled_act_t s_badusb[] = {
    {"Built-in Scripts", IC_SKULL, 0, SP_BADUSB_PAYLOADS, NULL,             NULL},
    {"Ghost Art",     IC_SKULL, 1, SP_NONE,           "badusb run builtin",  NULL},
    {"Run SD Script", IC_LIST,  0, SP_BADUSB_SCRIPTS, NULL,                  NULL},
    {"Mouse Jiggler", IC_ANIM,  1, SP_NONE,           "badusb jiggle_start", NULL},
    {"Stop Jiggler",  IC_STOP,  0, SP_NONE,           "badusb jiggle_stop",  NULL},
    {"Keyboard On",   IC_DETAIL,1, SP_NONE,           "badusb keyboard_start", NULL},
    {"Keyboard Off",  IC_STOP,  0, SP_NONE,           "badusb keyboard_stop",  NULL},
    {"Stop BadUSB",   IC_STOP,  0, SP_NONE,           "badusb stop",         NULL},
    {"Back",          IC_BACK,  0, SP_BACK,           NULL,                  NULL},
};
#define OLED_BADUSB_COUNT ((int)(sizeof(s_badusb) / sizeof(s_badusb[0])))
static char s_bad_scripts[OLED_MENU_BADUSB_MAX][64];
static int s_bad_n;
#endif

/* network-actions page (target = s_detail_idx into the AP snapshot) */
static const oled_act_t s_wifi_acts[] = {
    {"Details",        IC_DETAIL, 0, SP_DETAILS,   NULL, NULL},
    {"Deauth",         IC_DEAUTH, 1, SP_DEAUTH,    NULL, NULL},
    {"Capture Handsh", IC_WIFI,   1, SP_HANDSHAKE, NULL, NULL},
    {"Back",           IC_BACK,   0, SP_BACK,      NULL, NULL},
};
#define OLED_WIFI_ACT_COUNT ((int)(sizeof(s_wifi_acts) / sizeof(s_wifi_acts[0])))

typedef struct {
    char ssid[33];
    uint8_t bssid[6];
    int8_t rssi;
    uint8_t channel;
    uint8_t auth;
} oled_menu_ap_t;

static TaskHandle_t s_menu_task;
static oled_menu_state_t s_menu_state = MS_OFF;
static int s_menu_sel;      /* main menu row */
static int s_list_sel;      /* scan-list row, 0 = "< Back" */
static int s_sub_sel;       /* pentest / wifi-actions row */
static int s_detail_idx;    /* item shown on a detail/target page */
static int s_help_page;     /* 0..2 in the Help screen */
static TickType_t s_menu_last_input;
static TickType_t s_menu_last_render;
static TickType_t s_scan_started;
static TickType_t s_scan_last_poll;
static uint32_t s_frame;
static bool s_sta_aps_reloaded;
static oled_menu_ap_t s_aps[OLED_MENU_AP_MAX];
static int s_ap_n;
#if OLED_MENU_HAS_BLE
static AdvertiserDeviceInfo s_ble_info; /* large: keep it off the stack */
#endif

/* pending action for the confirm screen */
static char s_cf_title[18];
static char s_cf_sub[18];
static char s_cf_cmd1[80];
static char s_cf_cmd2[24];
static bool s_cf_has_cmd2;
static oled_menu_state_t s_cf_return;
static int s_cf_payload = -1; /* >=0: run embedded badusb payload instead of cmds */

/* ------------------------------------------------------------------ */
/* drawing primitives (1:1 scale, ignores CONFIG_STATUS_DISPLAY_SCALE_Y) */

static void ui_fill(int x0, int y0, int x1, int y1, bool on) {
    for (int y = y0; y <= y1; ++y)
        for (int x = x0; x <= x1; ++x)
            status_display_plot_pixel(x, y, on);
}

static void ui_text(int x, int y, const char *s, bool inv, int max_chars) {
    int drawn = 0;
    for (; s && *s && x <= 128 - 6; ++s, x += 6) {
        if (max_chars > 0 && drawn++ >= max_chars) break;
        char c = *s;
        if (c < 32 || c > 126) c = '?';
        const uint8_t *g = font_5x7[(int)c - 32];
        for (int col = 0; col < 5; ++col)
            for (int row = 0; row < 7; ++row) {
                bool on = ((g[col] >> row) & 1) != 0;
                status_display_plot_pixel(x + col, y + row, inv ? !on : on);
            }
    }
}

static void ui_text_center(int y, const char *s) {
    int len = (int)strlen(s);
    if (len > 21) len = 21;
    ui_text((128 - len * 6) / 2, y, s, false, 21);
}

static void ui_icon(int x, int y, int icon, bool inv) {
    for (int r = 0; r < 7; ++r)
        for (int c = 0; c < 7; ++c) {
            bool on = ((k_icons[icon][r] >> (7 - c)) & 1) != 0;
            if (on) status_display_plot_pixel(x + c, y + r, !inv);
        }
}

static int ui_rssi_bars(int rssi) {
    if (rssi >= -55) return 4;
    if (rssi >= -67) return 3;
    if (rssi >= -75) return 2;
    if (rssi >= -85) return 1;
    return 0;
}

static void ui_bars(int x, int y, int bars, bool inv) {
    for (int k = 0; k < 4; ++k) {
        int h = 1 + k * 2; /* 1,3,5,7 */
        int bx = x + k * 3;
        if (k < bars) ui_fill(bx, y + 7 - h, bx + 1, y + 6, !inv);
        else ui_fill(bx, y + 6, bx + 1, y + 6, !inv);
    }
}

/* small padlock, 5 wide x 7 tall, top-left at (x, y) */
static void ui_lock(int x, int y, bool inv) {
    bool on = !inv;
    ui_fill(x + 1, y, x + 3, y, on);          /* shackle top */
    status_display_plot_pixel(x, y + 1, on);
    status_display_plot_pixel(x + 4, y + 1, on);
    status_display_plot_pixel(x, y + 2, on);
    status_display_plot_pixel(x + 4, y + 2, on);
    ui_fill(x, y + 3, x + 4, y + 6, on);      /* body */
    status_display_plot_pixel(x + 2, y + 4, inv); /* keyhole */
}

static void ui_begin(void) {
    status_display_clear_buffer();
    s_dirty_pages = 0xFF;
    s_drawn_pages = 0;
}

static void ui_header(const char *title, const char *right) {
    ui_fill(0, 0, 127, 8, true);
    status_display_plot_pixel(0, 0, false);
    status_display_plot_pixel(127, 0, false);
    ui_text(2, 1, title, true, 13);
    if (right && *right) {
        int len = (int)strlen(right);
        if (len > 7) len = 7;
        ui_text(128 - 2 - len * 6, 1, right, true, 7);
    }
}

static void ui_sel_bar(int y) {
    ui_fill(0, y - 1, 121, y + 7, true);
    status_display_plot_pixel(0, y - 1, false);
    status_display_plot_pixel(121, y - 1, false);
    status_display_plot_pixel(0, y + 7, false);
    status_display_plot_pixel(121, y + 7, false);
}

static void ui_scrollbar(int total, int top) {
    if (total <= OLED_MENU_VISIBLE) return;
    const int y0 = 11, y1 = 59, span = y1 - y0 + 1;
    for (int y = y0; y <= y1; y += 2) status_display_plot_pixel(125, y, true);
    int h = span * OLED_MENU_VISIBLE / total;
    if (h < 4) h = 4;
    int pos = y0 + (span - h) * top / (total - OLED_MENU_VISIBLE);
    ui_fill(124, pos, 126, pos + h - 1, true);
}

static int ui_top(int sel) {
    int top = sel - (OLED_MENU_VISIBLE - 1);
    return top < 0 ? 0 : top;
}

static void ui_mac(char *out, size_t len, const uint8_t *m) {
    snprintf(out, len, "%02X:%02X:%02X:%02X:%02X:%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
}

/* ------------------------------------------------------------------ */
/* data */

static void menu_snapshot_aps(void) {
    uint16_t cnt = 0;
    wifi_ap_record_t *aps = NULL;
    ap_scan_get_results(&cnt, &aps);
    s_ap_n = 0;
    if (!aps) return;
    for (int i = 0; i < (int)cnt && s_ap_n < OLED_MENU_AP_MAX; ++i) {
        oled_menu_ap_t *d = &s_aps[s_ap_n];
        const char *ssid = (const char *)aps[i].ssid;
        int j = 0;
        for (; j < 32 && ssid[j]; ++j) {
            char c = ssid[j];
            d->ssid[j] = (c < 32 || c > 126) ? '?' : c;
        }
        d->ssid[j] = '\0';
        if (!d->ssid[0]) snprintf(d->ssid, sizeof(d->ssid), "<hidden>");
        memcpy(d->bssid, aps[i].bssid, 6);
        d->rssi = aps[i].rssi;
        d->channel = aps[i].primary;
        d->auth = (uint8_t)aps[i].authmode;
        s_ap_n++;
    }
}

static const char *menu_ssid_for_bssid(const uint8_t *bssid) {
    for (int i = 0; i < s_ap_n; ++i)
        if (memcmp(s_aps[i].bssid, bssid, 6) == 0) return s_aps[i].ssid;
    return NULL;
}

static const char *menu_auth_name(uint8_t a) {
    static const char *names[] = {
        "Open", "WEP", "WPA", "WPA2", "WPA/WPA2", "WPA2-Ent", "WPA3", "WPA2/WPA3", "WAPI", "OWE"
    };
    return a < sizeof(names) / sizeof(names[0]) ? names[a] : "Other";
}

static int menu_sta_count(void) {
    int n = station_count;
    if (n < 0) n = 0;
    if (n > MAX_STATIONS) n = MAX_STATIONS;
    return n;
}

static int menu_ble_count(void) {
#if OLED_MENU_HAS_BLE
    int n = advertiser_scan_get_count();
    return n < 0 ? 0 : n;
#else
    return 0;
#endif
}

/* ------------------------------------------------------------------ */
/* screens */

static void draw_iconlist(const char *title, int sel, int total,
                          const char *(*label_at)(int, int *icon)) {
    char right[32];
    snprintf(right, sizeof(right), "%d/%d", sel + 1, total);
    ui_header(title, right);
    int top = ui_top(sel);
    for (int i = 0; i < OLED_MENU_VISIBLE && top + i < total; ++i) {
        int idx = top + i, icon = IC_BACK;
        bool is_sel = idx == sel;
        int y = 12 + i * 10;
        const char *lbl = label_at(idx, &icon);
        if (is_sel) ui_sel_bar(y);
        ui_icon(3, y, icon, is_sel);
        ui_text(14, y, lbl, is_sel, 17);
    }
    ui_scrollbar(total, top);
}

static const char *lbl_menu(int i, int *icon) { *icon = s_menu_items[i].icon; return s_menu_items[i].label; }
static const char *lbl_pentest(int i, int *icon) { *icon = s_pentest[i].icon; return s_pentest[i].label; }
static const char *lbl_wifiact(int i, int *icon) { *icon = s_wifi_acts[i].icon; return s_wifi_acts[i].label; }

static void draw_menu(void)    { draw_iconlist("GHOST ESP", s_menu_sel, OLED_MENU_COUNT, lbl_menu); }
static void draw_pentest(void) { draw_iconlist("PENTEST", s_sub_sel, OLED_PENTEST_COUNT, lbl_pentest); }
#ifdef CONFIG_HAS_BADUSB
static const char *lbl_badusb(int i, int *icon) { *icon = s_badusb[i].icon; return s_badusb[i].label; }
static void draw_badusb(void) { draw_iconlist("BADUSB", s_sub_sel, OLED_BADUSB_COUNT, lbl_badusb); }
static void row_badusb(int idx, char *buf, size_t len, int *bars, int *lock) {
    snprintf(buf, len, "%.20s", s_bad_scripts[idx]);
    *bars = -1; *lock = -1;
}
static void row_payload(int idx, char *buf, size_t len, int *bars, int *lock) {
    snprintf(buf, len, "%.20s", oled_badusb_payloads[idx].name);
    *bars = -1; *lock = -1;
}
#endif

static void draw_wifi_actions(void) {
    char title[14];
    snprintf(title, sizeof(title), "%.13s", s_detail_idx < s_ap_n ? s_aps[s_detail_idx].ssid : "AP");
    draw_iconlist(title, s_sub_sel, OLED_WIFI_ACT_COUNT, lbl_wifiact);
}

/* out: bars = -1 none / 0..4 signal; lock = -1 none / 0 open / 1 secured */
typedef void (*row_fn_t)(int idx, char *buf, size_t len, int *bars, int *lock);

static void row_wifi(int idx, char *buf, size_t len, int *bars, int *lock) {
    snprintf(buf, len, "%.15s", s_aps[idx].ssid);
    *bars = ui_rssi_bars(s_aps[idx].rssi);
    *lock = s_aps[idx].auth == 0 ? 0 : 1; /* WIFI_AUTH_OPEN == 0 */
}
static void row_sta(int idx, char *buf, size_t len, int *bars, int *lock) {
    station_ap_pair_t p = station_ap_list[idx];
    char vendor[20];
    if (ouis_lookup_vendor_bytes(p.station_mac, vendor, sizeof(vendor)))
        snprintf(buf, len, "%.11s %02X%02X", vendor, p.station_mac[4], p.station_mac[5]);
    else /* randomized / unknown MAC: show the device-specific tail */
        snprintf(buf, len, "Device %02X:%02X:%02X", p.station_mac[3], p.station_mac[4], p.station_mac[5]);
    *bars = -1; *lock = -1;
}
static void row_ble(int idx, char *buf, size_t len, int *bars, int *lock) {
    *lock = -1;
#if OLED_MENU_HAS_BLE
    if (advertiser_scan_get_device(idx, &s_ble_info) < 0) { snprintf(buf, len, "?"); *bars = -1; return; }
    if (s_ble_info.name[0]) snprintf(buf, len, "%.16s", s_ble_info.name);
    else ui_mac(buf, len, s_ble_info.mac);
    *bars = ui_rssi_bars(s_ble_info.rssi);
#else
    (void)idx; snprintf(buf, len, "-"); *bars = -1;
#endif
}

static void draw_list(const char *title, int n, bool live, row_fn_t fn) {
    char right[32];
    if (live) snprintf(right, sizeof(right), "%d%s", n, (s_frame & 1) ? " *" : "  ");
    else snprintf(right, sizeof(right), "%d", n);
    ui_header(title, right);

    int total = n + 1;
    if (s_list_sel >= total) s_list_sel = total - 1;
    int top = ui_top(s_list_sel);
    for (int i = 0; i < OLED_MENU_VISIBLE && top + i < total; ++i) {
        int idx = top + i;
        bool sel = idx == s_list_sel;
        int y = 12 + i * 10;
        if (sel) ui_sel_bar(y);
        if (idx == 0) {
            ui_icon(3, y, IC_BACK, sel);
            ui_text(14, y, live ? "Back (stop)" : "Back", sel, 17);
            continue;
        }
        char buf[40];
        int bars = -1, lock = -1;
        fn(idx - 1, buf, sizeof(buf), &bars, &lock);
        int maxc = bars >= 0 ? (lock >= 0 ? 15 : 17) : 20;
        ui_text(2, y, buf, sel, maxc);
        if (lock == 1) ui_lock(97, y, sel);
        if (bars >= 0) ui_bars(108, y, bars, sel);
    }
    if (n == 0) {
        ui_text_center(32, live ? "Listening..." : "Nothing found");
        if (!live) ui_text_center(44, "Run WiFi Scan");
    }
    ui_scrollbar(total, top);
}

static void draw_scanning(void) {
    uint32_t ms = (uint32_t)pdTICKS_TO_MS(xTaskGetTickCount() - s_scan_started);
    char right[32];
    snprintf(right, sizeof(right), "%us", (unsigned)(ms / 1000));
    ui_header("WIFI SCAN", right);
    static const char *dots[] = {"Scanning   ", "Scanning.  ", "Scanning.. ", "Scanning..."};
    ui_icon(60, 14, IC_WIFI, false);
    ui_text_center(25, dots[(ms / 400) % 4]);
    int pct = (int)(ms * 100u / OLED_MENU_SCAN_EST_MS);
    if (pct > 97) pct = 97;
    ui_fill(13, 37, 114, 37, true);
    ui_fill(13, 44, 114, 44, true);
    ui_fill(13, 37, 13, 44, true);
    ui_fill(114, 37, 114, 44, true);
    int w = 98 * pct / 100;
    if (w > 0) ui_fill(15, 39, 15 + w - 1, 42, true);
    ui_text_center(52, "tap = cancel");
}

static void draw_line(int row, const char *s) {
    ui_text(2, 12 + row * 10, s, false, 21);
}

static void draw_wifi_detail(void) {
    const oled_menu_ap_t *a = &s_aps[s_detail_idx];
    char line[48], mac[20];
    ui_header("NETWORK", NULL);
    draw_line(0, a->ssid);
    if (strlen(a->ssid) > 21) draw_line(1, a->ssid + 21);
    ui_mac(mac, sizeof(mac), a->bssid);
    draw_line(2, mac);
    snprintf(line, sizeof(line), "CH %-3u %d dBm", (unsigned)a->channel, (int)a->rssi);
    draw_line(3, line);
    draw_line(4, menu_auth_name(a->auth));
    ui_bars(108, 42, ui_rssi_bars(a->rssi), false);
}

static void draw_sta_detail(void) {
    char line[48], mac[20];
    if (s_detail_idx >= menu_sta_count()) return;
    station_ap_pair_t p = station_ap_list[s_detail_idx];
    ui_header("STATION", NULL);
    ui_mac(mac, sizeof(mac), p.station_mac);
    draw_line(0, mac);
    draw_line(1, "connected to:");
    const char *ssid = menu_ssid_for_bssid(p.ap_bssid);
    snprintf(line, sizeof(line), "%.21s", ssid ? ssid : "(unknown AP)");
    draw_line(2, line);
    ui_mac(mac, sizeof(mac), p.ap_bssid);
    draw_line(3, mac);
}

static void draw_ble_detail(void) {
#if OLED_MENU_HAS_BLE
    char line[48], mac[20];
    ui_header("BLE DEVICE", NULL);
    if (advertiser_scan_get_device(s_detail_idx, &s_ble_info) < 0) { draw_line(1, "device gone"); return; }
    draw_line(0, s_ble_info.name[0] ? s_ble_info.name : "(no name)");
    ui_mac(mac, sizeof(mac), s_ble_info.mac);
    draw_line(1, mac);
    snprintf(line, sizeof(line), "%d dBm  seen %lu", (int)s_ble_info.rssi,
             (unsigned long)s_ble_info.seen_count);
    draw_line(2, line);
    const char *vendor = s_ble_info.manufacturer[0] ? s_ble_info.manufacturer
                       : s_ble_info.oui_vendor[0]   ? s_ble_info.oui_vendor : "";
    if (vendor[0]) { snprintf(line, sizeof(line), "%.21s", vendor); draw_line(3, line); }
    if (s_ble_info.adv_type[0]) { snprintf(line, sizeof(line), "%.21s", s_ble_info.adv_type); draw_line(4, line); }
    ui_bars(108, 32, ui_rssi_bars(s_ble_info.rssi), false);
#endif
}

static void draw_confirm(void) {
    ui_header("CONFIRM", NULL);
    ui_icon(60, 11, IC_SKULL, false);
    ui_text_center(21, s_cf_title);
    if (s_cf_sub[0]) ui_text_center(31, s_cf_sub);
    ui_fill(14, 42, 113, 42, true);
    ui_text_center(45, "HOLD = start");
    ui_text_center(55, "tap = cancel");
}

static void draw_info(void) {
    char line[48];
    uint32_t up = (uint32_t)(esp_timer_get_time() / 1000000LL);
    ui_header("INFO", NULL);
    snprintf(line, sizeof(line), "Up   %02u:%02u:%02u",
             (unsigned)(up / 3600), (unsigned)((up / 60) % 60), (unsigned)(up % 60));
    draw_line(0, line);
    snprintf(line, sizeof(line), "Heap %u KB  IRAM %u",
             (unsigned)(esp_get_free_heap_size() / 1024),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024));
    draw_line(1, line);
    snprintf(line, sizeof(line), "APs %d  STA %d", s_ap_n, menu_sta_count());
    draw_line(2, line);
    snprintf(line, sizeof(line), "BLE %d", menu_ble_count());
    draw_line(3, line);
    draw_line(4, "Web 192.168.4.1");
}

#define OLED_HELP_PAGES 3
static void draw_help(void) {
    char right[32];
    snprintf(right, sizeof(right), "%d/%d", s_help_page + 1, OLED_HELP_PAGES);
    ui_header("HELP", right);
    if (s_help_page == 0) {
        draw_line(0, "tap  = next item");
        draw_line(1, "hold = select /");
        draw_line(2, "       open");
        draw_line(3, "bar fills while you");
        draw_line(4, "hold = confirmed");
    } else if (s_help_page == 1) {
        draw_line(0, "In a list:");
        draw_line(1, "top row = Back");
        draw_line(2, "hold a WiFi row ->");
        draw_line(3, "Deauth / Handshake");
        draw_line(4, "hold item = details");
    } else {
        draw_line(0, "Pentest asks you");
        draw_line(1, "to HOLD again to");
        draw_line(2, "confirm. Use only");
        draw_line(3, "on your own gear.");
        draw_line(4, "Web: 192.168.4.1");
    }
    ui_text_center(56, "tap=next  hold=exit");
}

static void draw_reboot(void) {
    ui_header("REBOOT?", NULL);
    ui_icon(60, 14, IC_POWER, false);
    ui_text_center(30, "hold = reboot");
    ui_text_center(42, "tap  = cancel");
}

static void menu_render(void) {
    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(200)) != pdTRUE) return;
    ui_begin();
    switch (s_menu_state) {
    case MS_MENU:          draw_menu(); break;
    case MS_WIFI_SCANNING: draw_scanning(); break;
    case MS_WIFI_LIST:     draw_list("WIFI", s_ap_n, false, row_wifi); break;
    case MS_WIFI_ACTIONS:  draw_wifi_actions(); break;
    case MS_WIFI_DETAIL:   draw_wifi_detail(); break;
    case MS_STA_LIST:      draw_list("STATIONS", menu_sta_count(), true, row_sta); break;
    case MS_STA_DETAIL:    draw_sta_detail(); break;
    case MS_BLE_LIST:      draw_list("BLE", menu_ble_count(), true, row_ble); break;
    case MS_BLE_DETAIL:    draw_ble_detail(); break;
    case MS_PENTEST:       draw_pentest(); break;
#ifdef CONFIG_HAS_BADUSB
    case MS_BADUSB:        draw_badusb(); break;
    case MS_BADUSB_SCRIPTS: draw_list("SD SCRIPTS", s_bad_n, false, row_badusb); break;
    case MS_BADUSB_PAYLOADS: draw_list("SCRIPTS", (int)OLED_BADUSB_PAYLOAD_COUNT, false, row_payload); break;
#endif
    case MS_CONFIRM:       draw_confirm(); break;
    case MS_HELP:          draw_help(); break;
    case MS_INFO:          draw_info(); break;
    case MS_REBOOT:        draw_reboot(); break;
    default: break;
    }
    status_display_flush();
    xSemaphoreGive(s_mutex);
    s_menu_last_render = xTaskGetTickCount();
    s_frame++;
}

static void menu_message(const char *title, const char *l1, const char *l2, int ms) {
    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(200)) == pdTRUE) {
        ui_begin();
        ui_header(title, NULL);
        if (l1) ui_text_center(24, l1);
        if (l2) ui_text_center(36, l2);
        status_display_flush();
        xSemaphoreGive(s_mutex);
    }
    if (ms > 0) vTaskDelay(pdMS_TO_TICKS(ms));
}

static void menu_progress(int w) {
    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(50)) != pdTRUE) return;
    for (int x = 0; x < 128; ++x) {
        status_display_plot_pixel(x, 62, x < w);
        status_display_plot_pixel(x, 63, x < w);
    }
    status_display_flush();
    xSemaphoreGive(s_mutex);
}

/* ------------------------------------------------------------------ */
/* navigation */

static void menu_goto(oled_menu_state_t st) { s_menu_state = st; menu_render(); }

static void menu_open(void) { s_menu_active = true; menu_goto(MS_MENU); }

static void menu_close(bool show_anim) {
    s_menu_state = MS_OFF;
    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(200)) == pdTRUE) {
        s_dirty_pages = 0xFF;
        status_display_render_locked(s_line1, s_line2);
        xSemaphoreGive(s_mutex);
    }
    s_menu_active = false;
    if (!show_anim) s_last_update_tick = xTaskGetTickCount();
    status_display_animations_reset();
}

static void menu_open_list(oled_menu_state_t st, int n) {
    s_list_sel = n > 0 ? 1 : 0;
    menu_goto(st);
}

/* queue a confirmable action; sub (target line) and cmd2 may be NULL */
static void menu_ask_confirm(const char *title, const char *sub, const char *cmd1,
                             const char *cmd2, oled_menu_state_t ret) {
    snprintf(s_cf_title, sizeof(s_cf_title), "%.17s", title);
    if (sub) snprintf(s_cf_sub, sizeof(s_cf_sub), "%.17s", sub);
    else s_cf_sub[0] = '\0';
    snprintf(s_cf_cmd1, sizeof(s_cf_cmd1), "%.79s", cmd1);
    s_cf_has_cmd2 = cmd2 != NULL;
    if (cmd2) snprintf(s_cf_cmd2, sizeof(s_cf_cmd2), "%.23s", cmd2);
    s_cf_return = ret;
    s_cf_payload = -1;
    menu_goto(MS_CONFIRM);
}

#ifdef CONFIG_HAS_BADUSB
/* confirm screen that will run an embedded DuckyScript (no SD) */
static void menu_ask_confirm_payload(int idx, oled_menu_state_t ret) {
    snprintf(s_cf_title, sizeof(s_cf_title), "Run script");
    snprintf(s_cf_sub, sizeof(s_cf_sub), "%.17s", oled_badusb_payloads[idx].name);
    s_cf_payload = idx;
    s_cf_return = ret;
    menu_goto(MS_CONFIRM);
}
#endif

static void menu_confirm_run(void) {
#ifdef CONFIG_HAS_BADUSB
    if (s_cf_payload >= 0) {
        const char *script = oled_badusb_payloads[s_cf_payload].script;
        char *buf = strdup(script); /* execute_buffer takes ownership */
        ESP_LOGW(TAG, "menu: run embedded payload '%s'", oled_badusb_payloads[s_cf_payload].name);
        if (buf) badusb_manager_execute_buffer(buf, strlen(buf));
        else menu_message("BADUSB", "Out of memory", NULL, 1000);
        s_cf_payload = -1;
        menu_message("STARTED", s_cf_sub, NULL, 1000);
        menu_goto(MS_BADUSB);
        return;
    }
#endif
    ESP_LOGW(TAG, "menu: run '%s'%s%s", s_cf_cmd1,
             s_cf_has_cmd2 ? " + " : "", s_cf_has_cmd2 ? s_cf_cmd2 : "");
    simulateCommand(s_cf_cmd1);
    if (s_cf_has_cmd2) simulateCommand(s_cf_cmd2);
    menu_message("STARTED", s_cf_title, NULL, 1000);
    menu_goto(MS_MENU);
}

static void menu_start_wifi_scan(void) {
    if (ap_scan_is_running()) {
        menu_message("WIFI SCAN", "A scan is already", "running", 1200);
        menu_goto(MS_MENU);
        return;
    }
    esp_err_t err = ap_scan_start_async();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "menu: wifi scan start failed: %s", esp_err_to_name(err));
        menu_message("WIFI SCAN", "Could not start", esp_err_to_name(err), 1500);
        menu_goto(MS_MENU);
        return;
    }
    s_scan_started = s_scan_last_poll = xTaskGetTickCount();
    menu_goto(MS_WIFI_SCANNING);
}

static void menu_poll_wifi_scan(TickType_t now) {
    if (pdTICKS_TO_MS(now - s_scan_last_poll) < OLED_MENU_SCAN_POLL_MS) return;
    s_scan_last_poll = now;
    if (ap_scan_check_done()) {
        ap_scan_finish_async();
        menu_snapshot_aps();
        ESP_LOGW(TAG, "menu: wifi scan done, %d networks", s_ap_n);
        menu_open_list(MS_WIFI_LIST, s_ap_n);
        return;
    }
    if (pdTICKS_TO_MS(now - s_scan_started) > OLED_MENU_SCAN_MAX_MS) {
        ap_scan_cancel_async();
        menu_message("WIFI SCAN", "Scan timed out", NULL, 1200);
        menu_goto(MS_MENU);
        return;
    }
    menu_render();
}

static void menu_leave_list(void) {
    if (s_menu_state == MS_STA_LIST) simulateCommand("stopscan");
#if OLED_MENU_HAS_BLE
    if (s_menu_state == MS_BLE_LIST) simulateCommand("blescan -s");
#endif
    menu_goto(MS_MENU);
}

static void menu_do_special(const oled_act_t *a) {
    char c1[40];
    switch (a->special) {
    case SP_BACK:
        if (s_menu_state == MS_PENTEST) menu_goto(MS_MENU);
        else if (s_menu_state == MS_WIFI_ACTIONS) menu_goto(MS_WIFI_LIST);
        else menu_goto(MS_PENTEST); /* MS_BADUSB -> pentest */
        break;
    case SP_DETAILS:
        menu_goto(MS_WIFI_DETAIL);
        break;
#ifdef CONFIG_HAS_BADUSB
    case SP_BADUSB:
        s_sub_sel = 0;
        menu_goto(MS_BADUSB);
        break;
    case SP_BADUSB_SCRIPTS:
        s_bad_n = badusb_manager_list_scripts(s_bad_scripts, OLED_MENU_BADUSB_MAX);
        if (s_bad_n < 0) s_bad_n = 0;
        ESP_LOGW(TAG, "menu: %d badusb scripts on SD", s_bad_n);
        menu_open_list(MS_BADUSB_SCRIPTS, s_bad_n);
        break;
    case SP_BADUSB_PAYLOADS:
        menu_open_list(MS_BADUSB_PAYLOADS, (int)OLED_BADUSB_PAYLOAD_COUNT);
        break;
#endif
    case SP_DEAUTH:
        snprintf(c1, sizeof(c1), "select -a %d", s_detail_idx);
        menu_ask_confirm("Deauth", s_detail_idx < s_ap_n ? s_aps[s_detail_idx].ssid : NULL,
                         c1, "wifitest -d", MS_WIFI_ACTIONS);
        break;
    case SP_HANDSHAKE:
        snprintf(c1, sizeof(c1), "select -a %d", s_detail_idx);
        menu_ask_confirm("Capture HS", s_detail_idx < s_ap_n ? s_aps[s_detail_idx].ssid : NULL,
                         c1, "wifitest -hsd", MS_WIFI_ACTIONS);
        break;
    case SP_STOP_PT:
        simulateCommand("stop");
        simulateCommand("stopspam");
        simulateCommand("stopportal");
        simulateCommand("pineap -s");
#if OLED_MENU_HAS_BLE
        simulateCommand("blespam -s");
#endif
        menu_message("PENTEST", "Stopped all", NULL, 900);
        menu_goto(MS_PENTEST);
        break;
    default:
        menu_goto(MS_MENU);
        break;
    }
}

static void menu_run_act(const oled_act_t *a) {
    if (a->special != SP_NONE) { menu_do_special(a); return; }
    if (a->confirm) {
        menu_ask_confirm(a->label, NULL, a->cmd1, a->cmd2, s_menu_state);
        return;
    }
    oled_menu_state_t ret = s_menu_state; /* submenu we came from */
    simulateCommand(a->cmd1);
    if (a->cmd2) simulateCommand(a->cmd2);
    menu_message("STARTED", a->label, NULL, 1000);
    menu_goto(ret);
}

static void menu_activate_main(void) {
    switch (s_menu_items[s_menu_sel].act) {
    case A_WIFI_SCAN: menu_start_wifi_scan(); break;
    case A_WIFI_LIST:
        if (!ap_scan_is_running()) menu_snapshot_aps();
        menu_open_list(MS_WIFI_LIST, s_ap_n);
        break;
    case A_STA:
        if (!ap_scan_is_running()) menu_snapshot_aps();
        s_sta_aps_reloaded = s_ap_n > 0;
        simulateCommand("scansta");
        menu_open_list(MS_STA_LIST, 0);
        break;
#if OLED_MENU_HAS_BLE
    case A_BLE:
        simulateCommand("blescan -adv");
        menu_open_list(MS_BLE_LIST, 0);
        break;
#endif
    case A_PENTEST:
        s_sub_sel = 0;
        menu_goto(MS_PENTEST);
        break;
    case A_STOP:
        simulateCommand("stop");
        simulateCommand("stopscan");
#if OLED_MENU_HAS_BLE
        simulateCommand("blescan -s");
#endif
        menu_message("STOP", "Stopping all", "scans and tests", 900);
        menu_goto(MS_MENU);
        break;
    case A_ANIM:   status_display_button_cycle(); menu_close(true); break;
    case A_HELP:   s_help_page = 0; menu_goto(MS_HELP); break;
    case A_INFO:   menu_goto(MS_INFO); break;
    case A_REBOOT: menu_goto(MS_REBOOT); break;
    case A_EXIT:
    default:       menu_close(false); break;
    }
}

static int menu_list_count(void) {
    switch (s_menu_state) {
    case MS_WIFI_LIST: return s_ap_n;
    case MS_STA_LIST:  return menu_sta_count();
    case MS_BLE_LIST:  return menu_ble_count();
#ifdef CONFIG_HAS_BADUSB
    case MS_BADUSB_SCRIPTS: return s_bad_n;
    case MS_BADUSB_PAYLOADS: return (int)OLED_BADUSB_PAYLOAD_COUNT;
#endif
    default:           return 0;
    }
}

static void menu_on_tap(void) {
    switch (s_menu_state) {
    case MS_OFF: menu_open(); break;
    case MS_MENU: s_menu_sel = (s_menu_sel + 1) % OLED_MENU_COUNT; menu_render(); break;
    case MS_PENTEST: s_sub_sel = (s_sub_sel + 1) % OLED_PENTEST_COUNT; menu_render(); break;
    case MS_WIFI_ACTIONS: s_sub_sel = (s_sub_sel + 1) % OLED_WIFI_ACT_COUNT; menu_render(); break;
#ifdef CONFIG_HAS_BADUSB
    case MS_BADUSB: s_sub_sel = (s_sub_sel + 1) % OLED_BADUSB_COUNT; menu_render(); break;
    case MS_BADUSB_SCRIPTS:
    case MS_BADUSB_PAYLOADS:
#endif
    case MS_WIFI_SCANNING:
        if (s_menu_state == MS_WIFI_SCANNING) {
            ap_scan_cancel_async();
            menu_message("WIFI SCAN", "Cancelled", NULL, 700);
            menu_goto(MS_MENU);
        } else {
            s_list_sel = (s_list_sel + 1) % (menu_list_count() + 1);
            menu_render();
        }
        break;
    case MS_WIFI_LIST:
    case MS_STA_LIST:
    case MS_BLE_LIST:
        s_list_sel = (s_list_sel + 1) % (menu_list_count() + 1);
        menu_render();
        break;
    case MS_WIFI_DETAIL: menu_goto(MS_WIFI_ACTIONS); break;
    case MS_STA_DETAIL:  menu_goto(MS_STA_LIST); break;
    case MS_BLE_DETAIL:  menu_goto(MS_BLE_LIST); break;
    case MS_CONFIRM:     menu_goto(s_cf_return); break; /* tap = cancel */
    case MS_HELP:        s_help_page = (s_help_page + 1) % OLED_HELP_PAGES; menu_render(); break;
    case MS_INFO:
    case MS_REBOOT:      menu_goto(MS_MENU); break;
    }
}

static void menu_on_hold(void) {
    switch (s_menu_state) {
    case MS_OFF: menu_open(); break;
    case MS_MENU: menu_activate_main(); break;
    case MS_PENTEST: menu_run_act(&s_pentest[s_sub_sel]); break;
    case MS_WIFI_ACTIONS: menu_run_act(&s_wifi_acts[s_sub_sel]); break;
#ifdef CONFIG_HAS_BADUSB
    case MS_BADUSB: menu_run_act(&s_badusb[s_sub_sel]); break;
    case MS_BADUSB_SCRIPTS:
        if (s_list_sel == 0 || s_list_sel > s_bad_n) { menu_goto(MS_BADUSB); break; }
        {
            char c1[80];
            snprintf(c1, sizeof(c1), "badusb run %s", s_bad_scripts[s_list_sel - 1]);
            menu_ask_confirm("Run script", s_bad_scripts[s_list_sel - 1], c1, NULL, MS_BADUSB_SCRIPTS);
        }
        break;
    case MS_BADUSB_PAYLOADS:
        if (s_list_sel == 0 || s_list_sel > (int)OLED_BADUSB_PAYLOAD_COUNT) { menu_goto(MS_BADUSB); break; }
        menu_ask_confirm_payload(s_list_sel - 1, MS_BADUSB_PAYLOADS);
        break;
#endif
    case MS_WIFI_SCANNING: menu_on_tap(); break;
    case MS_WIFI_LIST:
    case MS_STA_LIST:
    case MS_BLE_LIST: {
        oled_menu_state_t list = s_menu_state;
        if (s_list_sel == 0 || s_list_sel > menu_list_count()) { menu_leave_list(); break; }
        s_detail_idx = s_list_sel - 1;
        if (list == MS_WIFI_LIST) { s_sub_sel = 0; menu_goto(MS_WIFI_ACTIONS); }
        else menu_goto(list == MS_STA_LIST ? MS_STA_DETAIL : MS_BLE_DETAIL);
        break;
    }
    case MS_WIFI_DETAIL: menu_goto(MS_WIFI_ACTIONS); break;
    case MS_STA_DETAIL:  menu_goto(MS_STA_LIST); break;
    case MS_BLE_DETAIL:  menu_goto(MS_BLE_LIST); break;
    case MS_CONFIRM:     menu_confirm_run(); break;
    case MS_HELP:        menu_goto(MS_MENU); break;
    case MS_INFO:        menu_goto(MS_MENU); break;
    case MS_REBOOT:
        menu_message("REBOOT", "Rebooting...", NULL, 300);
        esp_restart();
        break;
    }
}

static bool menu_state_times_out(void) {
    switch (s_menu_state) {
    case MS_MENU: case MS_PENTEST: case MS_WIFI_ACTIONS:
#ifdef CONFIG_HAS_BADUSB
    case MS_BADUSB:
#endif
    case MS_CONFIRM: case MS_HELP: case MS_INFO: case MS_REBOOT:
        return true;
    default:
        return false;
    }
}

static void status_menu_task(void *arg) {
    (void)arg;
    bool pressed = false, hold_fired = false;
    int last_bar = 0;
    TickType_t press_start = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(OLED_MENU_POLL_MS));
        if (!s_ready) continue;
        TickType_t now = xTaskGetTickCount();
        bool down = gpio_get_level(CONFIG_STATUS_DISPLAY_BUTTON_PIN) == OLED_MENU_BTN_ACTIVE_LEVEL;

        if (down && !pressed) {
            pressed = true; hold_fired = false; press_start = now; last_bar = 0;
        } else if (down && pressed) {
            uint32_t held = (uint32_t)pdTICKS_TO_MS(now - press_start);
            if (!hold_fired && s_menu_state != MS_OFF && held >= OLED_MENU_BAR_DELAY_MS) {
                int w = (int)(held * 128u / OLED_MENU_HOLD_MS);
                if (w > 128) w = 128;
                if (w / 8 != last_bar / 8) { menu_progress(w); last_bar = w; }
            }
            if (!hold_fired && held >= OLED_MENU_HOLD_MS) {
                hold_fired = true; s_menu_last_input = now; menu_on_hold();
            }
        } else if (!down && pressed) {
            pressed = false;
            uint32_t held = (uint32_t)pdTICKS_TO_MS(now - press_start);
            if (!hold_fired && held >= OLED_MENU_TAP_MIN_MS) {
                s_menu_last_input = now; menu_on_tap();
            } else if (!hold_fired && last_bar > 0) {
                menu_render();
            }
        }

        if (s_menu_state == MS_OFF || pressed) continue;
        now = xTaskGetTickCount();

        if (s_menu_state == MS_WIFI_SCANNING) { menu_poll_wifi_scan(now); continue; }
        if ((s_menu_state == MS_STA_LIST || s_menu_state == MS_STA_DETAIL) &&
            !s_sta_aps_reloaded && station_scan_is_active() && !ap_scan_is_running()) {
            menu_snapshot_aps();
            s_sta_aps_reloaded = true;
        }
        if (menu_state_times_out() &&
            pdTICKS_TO_MS(now - s_menu_last_input) >= OLED_MENU_TIMEOUT_MS) {
            menu_close(false);
        } else if (pdTICKS_TO_MS(now - s_menu_last_render) >= OLED_MENU_REFRESH_MS) {
            menu_render();
        }
    }
}

static void status_menu_start(void) {
    if (s_menu_task) return;
    if (xTaskCreate(status_menu_task, "oled_menu", 8192, NULL, tskIDLE_PRIORITY + 2,
                    &s_menu_task) != pdPASS) {
        s_menu_task = NULL;
        ESP_LOGE(TAG, "OLED menu task create failed");
        return;
    }
    ESP_LOGW(TAG, "OLED menu V8 on GPIO %d: tap = next, hold = select",
             CONFIG_STATUS_DISPLAY_BUTTON_PIN);
}
#else
static void status_menu_start(void) {}
#endif
/* ===================== end OLED_MENU_V8 ===================== */

void status_display_init(void) {
    if (s_ready) return;

    ESP_LOGI(TAG, "initializing status display on I2C port %d addr 0x%02X", STATUS_DISPLAY_I2C_PORT, STATUS_DISPLAY_ADDR);

    // Configure power control pin (Vext) if specified
#if CONFIG_STATUS_DISPLAY_POWER_PIN >= 0
    gpio_reset_pin(CONFIG_STATUS_DISPLAY_POWER_PIN);
    gpio_set_direction(CONFIG_STATUS_DISPLAY_POWER_PIN, GPIO_MODE_OUTPUT);
    // Set LOW to power on display (Heltec V3 Vext pin behavior)
    gpio_set_level(CONFIG_STATUS_DISPLAY_POWER_PIN, 0);
    vTaskDelay(pdMS_TO_TICKS(10)); // Small delay for power to stabilize
    ESP_LOGI(TAG, "power control pin %d set LOW (display ON)", CONFIG_STATUS_DISPLAY_POWER_PIN);
#endif

    // Configure reset pin if specified
#if CONFIG_STATUS_DISPLAY_RESET_PIN >= 0
    gpio_reset_pin(CONFIG_STATUS_DISPLAY_RESET_PIN);
    gpio_set_direction(CONFIG_STATUS_DISPLAY_RESET_PIN, GPIO_MODE_OUTPUT);
    // Reset sequence: LOW -> delay -> HIGH
    gpio_set_level(CONFIG_STATUS_DISPLAY_RESET_PIN, 0);
    vTaskDelay(pdMS_TO_TICKS(10));
    gpio_set_level(CONFIG_STATUS_DISPLAY_RESET_PIN, 1);
    vTaskDelay(pdMS_TO_TICKS(10));
    ESP_LOGI(TAG, "reset pin %d sequence completed", CONFIG_STATUS_DISPLAY_RESET_PIN);
#endif

    // Animation-cycle button (e.g. Heltec V3 PRG): input with pullup,
    // polled by the anim task. -1 disables.
#if CONFIG_STATUS_DISPLAY_BUTTON_PIN >= 0
    gpio_reset_pin(CONFIG_STATUS_DISPLAY_BUTTON_PIN);
    gpio_set_direction(CONFIG_STATUS_DISPLAY_BUTTON_PIN, GPIO_MODE_INPUT);
    gpio_set_pull_mode(CONFIG_STATUS_DISPLAY_BUTTON_PIN, GPIO_PULLUP_ONLY);
    ESP_LOGI(TAG, "animation button on pin %d", CONFIG_STATUS_DISPLAY_BUTTON_PIN);
#endif

    if (!s_mutex) {
        s_mutex = xSemaphoreCreateMutex();
        if (!s_mutex) {
            ESP_LOGE(TAG, "failed to create mutex");
            return;
        }
    }

    if (!s_buffer) {
#if CONFIG_SPIRAM
        s_buffer = heap_caps_malloc(STATUS_BUFFER_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_buffer) {
            ESP_LOGI(TAG, "buffer allocated in PSRAM");
        } else
#endif
        {
            s_buffer = heap_caps_malloc(STATUS_BUFFER_SIZE, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        }
        if (!s_buffer) {
            ESP_LOGE(TAG, "failed to allocate display buffer");
            return;
        }
    }

    esp_err_t err = status_display_init_i2c();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "status display I2C init failed: %s", esp_err_to_name(err));
        return;
    }

    // quick probe: display off
    err = status_display_write_command(0xAE);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "probe failed (driver missing or device NACK): %s", esp_err_to_name(err));
        return;
    }

    uint8_t init_cmds[] = {
        // addressing mode: PAGE addressing (matches per-page flush)
        0x20, 0x02, 0xB0, STATUS_COM_SCAN_CMD, 0x00, 0x10, 0x40,
        0x81, 0x8F, STATUS_SEGMENT_REMAP_CMD, 0xA6, 0xA8, 0x3F, 0xA4, 0xD3,
        0x00, 0xD5, 0x80, 0xD9, 0xF1, 0xDA, 0x12, 0xDB,
        0x40, 0x8D, 0x14, 0xAF
    };

    for (size_t i = 0; i < sizeof(init_cmds); ++i) {
        ESP_LOGD(TAG, "send init cmd[%u]=0x%02X", (unsigned)i, init_cmds[i]);
        if (status_display_write_command(init_cmds[i]) != ESP_OK) {
            ESP_LOGE(TAG, "command 0x%02X failed", init_cmds[i]);
            return;
        }
    }

    // clear any garbage before first text
    status_display_clear_buffer();
    s_dirty_pages = 0xFF;
    status_display_flush();

    s_ready = true;
    status_display_sanitize(s_line1, sizeof(s_line1), "GhostESP: Revival");
    status_display_sanitize(s_line2, sizeof(s_line2), "made with <3");
    status_display_render(s_line1, s_line2);
    // setup idle animation timer
    s_last_update_tick = xTaskGetTickCount();
    s_last_status_update_tick = 0;
    s_anim_frame = 0;
    s_idle_timer = xTimerCreate("status_idle", ANIM_INTERVAL_TICKS, pdTRUE, NULL, status_display_idle_timer_cb);
    if (s_idle_timer) {
        xTimerStart(s_idle_timer, 0);
    }
    // create animation worker task (lazy: skipped when idle timeout disabled)
    (void)status_display_ensure_anim_task();
    ESP_LOGI(TAG, "status display ready");
    status_menu_start(); /* OLED_MENU_V1 */
}

bool status_display_is_ready(void) {
    return s_ready;
}

static void status_display_render_lines(const char *line_one, const char *line_two) {
    if (!s_ready) {
        ESP_LOGW(TAG, "set_lines called while display not ready");
        return;
    }
    char tmp1[sizeof(s_line1)];
    char tmp2[sizeof(s_line2)];
    status_display_sanitize(tmp1, sizeof(tmp1), line_one ? line_one : "");
    status_display_sanitize(tmp2, sizeof(tmp2), line_two ? line_two : "");
    if (strcmp(tmp1, s_line1) == 0 && strcmp(tmp2, s_line2) == 0) return;
    strcpy(s_line1, tmp1);
    strcpy(s_line2, tmp2);
    status_display_render(s_line1, s_line2);
    // reset idle timer
    s_last_update_tick = xTaskGetTickCount();
    status_display_animations_reset();
    // late-create anim worker if idle animation was enabled after boot
    (void)status_display_ensure_anim_task();
}

void status_display_set_lines(const char *line_one, const char *line_two) {
    // A held screen takes priority over transient status messages.
    if (s_hold_display) return;
    status_display_render_lines(line_one, line_two);
}

void status_display_set_lines_hold(const char *line_one, const char *line_two) {
    if (!s_ready) {
        ESP_LOGW(TAG, "set_lines_hold called while display not ready");
        return;
    }
    s_hold_display = true;
    status_display_render_lines(line_one, line_two);
}

void status_display_show_attack(const char *attack_name, const char *target) {
    if (!s_ready) {
        ESP_LOGW(TAG, "show_attack ignored (display not ready)");
        return;
    }
    char line_one[sizeof(s_line1)];
    snprintf(line_one, sizeof(line_one), "Test: %s", attack_name ? attack_name : "?");
    const char *line_two_src = target ? target : "";
    status_display_set_lines(line_one, line_two_src);
}

void status_display_show_status(const char *status_line) {
    if (!s_ready) {
        ESP_LOGW(TAG, "show_status ignored (display not ready)");
        return;
    }
    TickType_t now = xTaskGetTickCount();
    if (now - s_last_status_update_tick < STATUS_UPDATE_MIN_INTERVAL_TICKS) {
        return;
    }
    s_last_status_update_tick = now;
    status_display_set_lines("Status:", status_line ? status_line : "");
}

void status_display_clear(void) {
    // Always release a held screen, even if the panel is not ready.
    s_hold_display = false;
    if (!s_ready) return;
    status_display_render_lines("", "");
}

void status_display_deinit(void) {
    if (!s_ready) return;
    ESP_LOGI(TAG, "deinitializing status display");
    status_display_clear_buffer();
    s_dirty_pages = 0xFF;
    status_display_flush();
    s_ready = false;
    s_hold_display = false;
    if (s_idle_timer) {
        xTimerStop(s_idle_timer, 0);
        xTimerDelete(s_idle_timer, 0);
        s_idle_timer = NULL;
    }
    if (s_anim_task) {
        vTaskDelete(s_anim_task);
        s_anim_task = NULL;
    }
    heap_caps_free(s_anim_task_stack);
    heap_caps_free(s_anim_task_tcb);
    s_anim_task_stack = NULL;
    s_anim_task_tcb = NULL;
    if (s_display_dev) {
        i2c_master_bus_rm_device(s_display_dev);
        s_display_dev = NULL;
    }
    if (s_i2c_bus_owned && s_i2c_bus) {
        i2c_del_master_bus(s_i2c_bus);
        s_i2c_bus = NULL;
        s_i2c_bus_owned = false;
    }
#if CONFIG_STATUS_DISPLAY_POWER_PIN >= 0
    // Turn off display by setting power pin HIGH
    gpio_set_level(CONFIG_STATUS_DISPLAY_POWER_PIN, 1);
    ESP_LOGI(TAG, "power control pin %d set HIGH (display OFF)", CONFIG_STATUS_DISPLAY_POWER_PIN);
#endif
}

#else

#include <string.h>
#include "managers/views/tdongle_status_screen.h"

static bool status_display_use_tdongle_lcd(void)
{
#if defined(CONFIG_WITH_SCREEN) && defined(CONFIG_BUILD_CONFIG_TEMPLATE)
    return strcmp(CONFIG_BUILD_CONFIG_TEMPLATE, "LilyGo T-Dongle-S3") == 0 ||
           strcmp(CONFIG_BUILD_CONFIG_TEMPLATE, "LilyGo T-Dongle-C5") == 0;
#else
    return false;
#endif
}

void status_display_init(void) {}

bool status_display_is_ready(void)
{
    return status_display_use_tdongle_lcd() && tdongle_status_is_ready();
}

void status_display_set_lines(const char *a, const char *b)
{
    if (status_display_use_tdongle_lcd()) tdongle_status_set_lines(a, b);
}

void status_display_set_lines_hold(const char *a, const char *b)
{
    if (status_display_use_tdongle_lcd()) tdongle_status_set_lines(a, b);
}

void status_display_show_attack(const char *a, const char *b)
{
    if (status_display_use_tdongle_lcd()) tdongle_status_show_attack(a, b);
}

void status_display_show_status(const char *s)
{
    if (status_display_use_tdongle_lcd()) tdongle_status_show_status(s);
}

void status_display_clear(void)
{
    if (status_display_use_tdongle_lcd()) tdongle_status_clear();
}

void status_display_deinit(void) {}

#endif
