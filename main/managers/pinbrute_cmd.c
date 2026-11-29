#include "commands.h"
#include <string.h>
#include "esp_log.h"

static const char *TAG = "PINBRUTE_CMD";

// Khai báo các hàm thực thi bên file pin_bruteforce.c của mày
extern void start_pin_bruteforce(void);
extern void stop_pin_bruteforce(void);

void handle_pinbrute_cmd(int argc, char **argv) {
    if (argc < 2) {
        ESP_LOGI(TAG, "Su dung: pinbrute <start|stop>");
        return;
    }

    if (strcmp(argv[1], "start") == 0) {
        start_pin_bruteforce();
        ESP_LOGI(TAG, "Da bat dau Brute-force PIN");
    } 
    else if (strcmp(argv[1], "stop") == 0) {
        stop_pin_bruteforce();
        ESP_LOGI(TAG, "Da dung Brute-force PIN");
    } 
    else {
        ESP_LOGI(TAG, "Lenh khong hop le: %s", argv[1]);
    }
}