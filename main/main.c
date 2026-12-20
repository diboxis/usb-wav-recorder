/*
 * USB WAV recorder for Waveshare ESP32-S3-Touch-LCD-1.47
 *   USB audio interface (UAC 1.0)  ->  WAV on microSD  ->  USB audio out
 */
#include "esp_check.h"
#include "esp_log.h"

#include "board.h"
#include "recorder.h"
#include "ui.h"

static const char *TAG = "main";

void app_main(void)
{
    esp_lcd_panel_io_handle_t io = NULL;
    esp_lcd_panel_handle_t panel = NULL;
    esp_lcd_touch_handle_t touch = NULL;

    ESP_ERROR_CHECK(board_init_display_touch(&io, &panel, &touch));

    if (board_sd_mount() != ESP_OK) {
        ESP_LOGW(TAG, "No usable SD card (it can be inserted later, REC retries the mount)");
    }

    ESP_ERROR_CHECK(recorder_init());   /* starts the USB host + audio class driver */
    ESP_ERROR_CHECK(ui_init(io, panel, touch));
    ESP_LOGI(TAG, "ready");
}
