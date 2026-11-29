#!/usr/bin/env python3
"""One-button OLED menu for GhostESP (V3: recon + pentest, results on screen).

  tap  (short touch)  -> next row        (from the normal screen: open the menu)
  hold (>= 0.55 s)    -> select / open   (a bar fills along the bottom while holding)

Recon:
  WiFi Scan / Results   on-screen network list with signal bars + detail page
  Stations / BLE Scan   live client / Bluetooth lists
Pentest (every attack asks HOLD=START to confirm):
  per network (hold a WiFi row): Deauth, Capture Handshake
  Pentest submenu: Beacon spam, BLE spam, Evil Portal, Deauth Detector, Stop
Legal: only on networks/devices you own or are authorised to test.

Patches main/managers/status_display_manager.c only. Run from the repo root:
    python3 oled_menu.py
Works on a clean file and on a file that already has an older menu (V1/V2).
"""
import re
import os
import sys

PATH = "main/managers/status_display_manager.c"

# User-editable embedded DuckyScripts for the OLED BadUSB menu (no SD card).
# Created once, never overwritten, so your edits survive re-running this patch.
PAYLOADS = "main/managers/oled_badusb_payloads.h"
PAYLOADS_DEFAULT = r'''/* oled_badusb_payloads.h - DuckyScripts baked into the firmware, shown in the
 * OLED BadUSB menu under "Built-in Scripts". No SD card needed.
 *
 * EDIT THIS FILE to add your own payloads: each entry is { "Menu name",
 * "DuckyScript with \n between lines" }. Keep names short (<= 17 chars).
 * Common commands: STRING <text>, ENTER, GUI r, DELAY <ms>, CTRL/ALT/SHIFT,
 * GUI l (lock). This file is created once and never overwritten by the patch.
 */
#ifndef OLED_BADUSB_PAYLOADS_H
#define OLED_BADUSB_PAYLOADS_H

typedef struct {
    const char *name;
    const char *script;
} oled_badusb_payload_t;

static const oled_badusb_payload_t oled_badusb_payloads[] = {
    {"Type Hello",   "STRING Hello from GhostESP OLED\n"},
    {"Open Website", "GUI r\nDELAY 500\nSTRING https://ghostesp.net\nENTER\n"},
    {"Lock Screen",  "GUI l\n"},
    {"Open Notepad", "GUI r\nDELAY 500\nSTRING notepad\nENTER\n"},
};
#define OLED_BADUSB_PAYLOAD_COUNT \
    (sizeof(oled_badusb_payloads) / sizeof(oled_badusb_payloads[0]))

#endif /* OLED_BADUSB_PAYLOADS_H */
'''


def ensure_payloads_header():
    if os.path.exists(PAYLOADS):
        print("kept existing", PAYLOADS)
    else:
        os.makedirs(os.path.dirname(PAYLOADS), exist_ok=True)
        open(PAYLOADS, "w", encoding="utf-8").write(PAYLOADS_DEFAULT)
        print("created", PAYLOADS, "- edit it to add your own BadUSB scripts")


src = open(PATH, encoding="utf-8").read()

if "OLED_MENU_V9" in src:
    ensure_payloads_header()
    print("already patched (V9)")
    sys.exit(0)


def replace_once(old, new, what):
    global src
    n = src.count(old)
    if n != 1:
        sys.exit(f"ERROR: expected 1 match for {what}, found {n} - file differs from expected")
    src = src.replace(old, new, 1)


MENU_CODE = r'''
/* ======================= OLED_MENU_V9 =======================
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
    SP_NONE, SP_BACK, SP_DETAILS, SP_TARGET_ATTACK, SP_STOP_PT,
    SP_BADUSB, SP_BADUSB_SCRIPTS, SP_BADUSB_PAYLOADS
};

static const oled_act_t s_pentest[] = {
    {"Probe Flood",     IC_DEAUTH, 1, SP_NONE, "wifitest -p",  NULL},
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
    {"BLE Jammer",      IC_BLE,    1, SP_NONE, "blejam start",   NULL},
    {"PIN Brute",       IC_SKULL,  1, SP_NONE, "pinbrute start", NULL},
    {"Stop Jammer",     IC_STOP,   0, SP_NONE, "blejam stop",    NULL},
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
    {"Details",        IC_DETAIL, 0, SP_DETAILS,       NULL,            NULL},
    {"Deauth",         IC_DEAUTH, 1, SP_TARGET_ATTACK, "wifitest -d",   NULL},
    {"Capture Handsh", IC_WIFI,   1, SP_TARGET_ATTACK, "wifitest -hsd", NULL},
    {"Bad Msg",        IC_DEAUTH, 1, SP_TARGET_ATTACK, "wifitest -b",   NULL},
    {"Auth Flood",     IC_DEAUTH, 1, SP_TARGET_ATTACK, "wifitest -a",   NULL},
    {"EAPOL Logoff",   IC_DEAUTH, 1, SP_TARGET_ATTACK, "wifitest -e",   NULL},
    {"Chan Switch",    IC_DEAUTH, 1, SP_TARGET_ATTACK, "wifitest -c",   NULL},
    {"Back",           IC_BACK,   0, SP_BACK,          NULL,            NULL},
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
    case SP_TARGET_ATTACK:
        snprintf(c1, sizeof(c1), "select -a %d", s_detail_idx);
        menu_ask_confirm(a->label, s_detail_idx < s_ap_n ? s_aps[s_detail_idx].ssid : NULL,
                         c1, a->cmd1, MS_WIFI_ACTIONS);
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
    ESP_LOGW(TAG, "OLED menu V9 on GPIO %d: tap = next, hold = select",
             CONFIG_STATUS_DISPLAY_BUTTON_PIN);
}
#else
static void status_menu_start(void) {}
#endif
/* ===================== end OLED_MENU_V9 ===================== */

'''

# Replace an existing V1/V2 menu block, or insert fresh with hooks.
m = re.search(r"\n/\* ======================= OLED_MENU_V[12345678] =", src)
if m:
    start = m.start()
    end_m = re.search(r"/\* ===================== end OLED_MENU_V[12345678] ===================== \*/\n\n", src)
    if not end_m:
        sys.exit("ERROR: old menu end marker not found")
    src = src[:start] + MENU_CODE + src[end_m.end():]
    print("upgrading existing menu -> V9")
else:
    replace_once(
        "static bool s_hold_display;\n",
        "static bool s_hold_display;\n"
        "/* OLED_MENU: set while the button menu is on screen */\n"
        "static volatile bool s_menu_active;\n",
        "s_hold_display declaration")
    replace_once(
        "        if (s_hold_display) continue;\n",
        "        if (s_hold_display) continue;\n"
        "        if (s_menu_active) continue; /* OLED_MENU */\n",
        "anim task hold check")
    replace_once(
        "            int lvl = gpio_get_level(CONFIG_STATUS_DISPLAY_BUTTON_PIN);\n",
        "            int lvl = btn_last; /* OLED_MENU: button handled by the menu task */\n",
        "anim task button read")
    replace_once(
        "static void status_display_render(const char *line_one, const char *line_two) {\n"
        "    if (!s_ready) return;\n",
        "static void status_display_render(const char *line_one, const char *line_two) {\n"
        "    if (!s_ready) return;\n"
        "    if (s_menu_active) return; /* OLED_MENU: redrawn when the menu closes */\n",
        "status_display_render")
    replace_once(
        '    ESP_LOGI(TAG, "status display ready");\n',
        '    ESP_LOGI(TAG, "status display ready");\n'
        "    status_menu_start(); /* OLED_MENU */\n",
        "status display ready log")
    replace_once(
        "void status_display_init(void) {\n    if (s_ready) return;\n",
        MENU_CODE + "void status_display_init(void) {\n    if (s_ready) return;\n",
        "status_display_init definition")

open(PATH, "w", encoding="utf-8").write(src)
print("patched", PATH, "- OLED menu V9 (per-network attacks)")
ensure_payloads_header()
