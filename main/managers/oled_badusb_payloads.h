/* oled_badusb_payloads.h - DuckyScripts baked into the firmware, shown in the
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
