#include "commands.h"
#include <string.h>
#include "esp_log.h"

static const char *TAG = "BLEJAM_CMD";

// Hàm thực thi thật (mày tự viết logic BLE vào đây)
extern void start_ble_jammer(void);
extern void stop_ble_jammer(void);

void handle_blejam_cmd(int argc, char **argv) {
    if (argc < 2) {
        ESP_LOGI(TAG, "Usage: blejam <start|stop>");
        return;
    }

    if (strcmp(argv[1], "start") == 0) {
        start_ble_jammer();
        ESP_LOGI(TAG, "BLE Jammer started");
    } 
    else if (strcmp(argv[1], "stop") == 0) {
        stop_ble_jammer();
        ESP_LOGI(TAG, "BLE Jammer stopped");
    } 
    else {
        ESP_LOGI(TAG, "Unknown action: %s", argv[1]);
    }
}