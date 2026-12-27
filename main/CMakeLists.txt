idf_component_register(
    SRCS "main.c" "board.c" "wav.c" "storage.c" "recorder.c" "ui.c"
    INCLUDE_DIRS "."
    REQUIRES esp_lcd driver fatfs sdmmc esp_timer esp_ringbuf usb
             lvgl esp_lvgl_port esp_lcd_touch usb_host_uac
             esp_lcd_jd9853 esp_lcd_touch_axs5106
)
