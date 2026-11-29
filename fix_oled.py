#!/usr/bin/env python3
"""Patch main/managers/status_display_manager.c (GhostESP Development-deki @51b5c8be).

- Creates the I2C master bus on port 0 FIRST (SDA/SCL from Kconfig: 8/9) and only
  falls back to i2c_master_get_bus_handle() if another driver already owns the port.
  -> removes the "this port has not been initialized" error.
- Probes the OLED address and, if nothing ACKs, scans the bus and logs every address found.
- Logs the real error name when the first SSD1306 command fails.

Run from the repo root:  python3 fix_oled.py
"""
import re
import sys

PATH = "main/managers/status_display_manager.c"
src = open(PATH, encoding="utf-8").read()

if "SD_FIX_OLED_V1" in src:
    print("already patched")
    sys.exit(0)

NEW_INIT_I2C = r'''static esp_err_t status_display_init_i2c(void) { /* SD_FIX_OLED_V1 */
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
'''

pat = re.compile(r"static esp_err_t status_display_init_i2c\(void\) \{.*?\n    return err;\n\}\n", re.S)
src, n = pat.subn(lambda m: NEW_INIT_I2C, src, count=1)
if n != 1:
    sys.exit("ERROR: status_display_init_i2c() not found - file differs from expected")

old_probe = '''    if (status_display_write_command(0xAE) != ESP_OK) {
        ESP_LOGE(TAG, "probe failed (driver missing or device NACK)");'''
new_probe = '''    err = status_display_write_command(0xAE);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "probe failed (driver missing or device NACK): %s", esp_err_to_name(err));'''
if old_probe not in src:
    sys.exit("ERROR: probe block not found - file differs from expected")
src = src.replace(old_probe, new_probe, 1)

open(PATH, "w", encoding="utf-8").write(src)
print("patched", PATH)
