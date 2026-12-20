/*
 * Board support for Waveshare ESP32-S3-Touch-LCD-1.47
 * (display / touch / backlight / microSD).
 * Pin numbers and init sequences are taken from Waveshare's own ESP-IDF
 * examples (Apache-2.0, https://github.com/waveshareteam/ESP32-S3-Touch-LCD-1.47).
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_touch.h"

#define LCD_H_RES        172
#define LCD_V_RES        320
#define SD_MOUNT_POINT   "/sdcard"
#define LCD_DRAW_LINES   50     /* LVGL partial-render buffer height (lines) */

/** Init I2C, SPI display (JD9853) and capacitive touch (AXS5106L). Backlight stays off. */
esp_err_t board_init_display_touch(esp_lcd_panel_io_handle_t *io,
                                   esp_lcd_panel_handle_t *panel,
                                   esp_lcd_touch_handle_t *touch);

/** Backlight 0..100 %. */
void board_backlight_set(uint8_t percent);

/** Mount the microSD card (SDMMC 4-bit, falls back to 1-bit). Safe to call repeatedly. */
esp_err_t board_sd_mount(void);
bool      board_sd_is_mounted(void);

/** Free / total bytes on the card, false if not mounted. */
bool board_sd_space(uint64_t *total_bytes, uint64_t *free_bytes);
