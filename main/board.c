#include "board.h"

#include <stdio.h>
#include <string.h>
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/ledc.h"
#include "driver/spi_master.h"
#include "driver/sdmmc_host.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"

#include "esp_lcd_jd9853.h"
#include "esp_lcd_touch_axs5106.h"

static const char *TAG = "board";

/* ---------------- Pins (Waveshare docs + their ESP-IDF examples) ---------------- */
#define PIN_LCD_SCLK   GPIO_NUM_38
#define PIN_LCD_MOSI   GPIO_NUM_39
#define PIN_LCD_CS     GPIO_NUM_21
#define PIN_LCD_DC     GPIO_NUM_45
#define PIN_LCD_RST    GPIO_NUM_40
#define PIN_LCD_BL     GPIO_NUM_46

#define PIN_I2C_SDA    GPIO_NUM_42
#define PIN_I2C_SCL    GPIO_NUM_41
/* NOTE: Waveshare's wiki table labels these the other way round, but every one of
 * their ESP-IDF examples (incl. the factory firmware) uses INT=47, RST=48. */
#define PIN_TP_INT     GPIO_NUM_47
#define PIN_TP_RST     GPIO_NUM_48

#define PIN_SD_CLK     GPIO_NUM_16
#define PIN_SD_CMD     GPIO_NUM_15
#define PIN_SD_D0      GPIO_NUM_17
#define PIN_SD_D1      GPIO_NUM_18
#define PIN_SD_D2      GPIO_NUM_13
#define PIN_SD_D3      GPIO_NUM_14

#define LCD_SPI_HOST        SPI2_HOST
#define LCD_PIXEL_CLOCK_HZ  (80 * 1000 * 1000)

static sdmmc_card_t *s_card = NULL;
static bool s_bl_ready = false;

/* ---------------------------------- Display ---------------------------------- */
static esp_err_t display_init(esp_lcd_panel_io_handle_t *io, esp_lcd_panel_handle_t *panel)
{
    spi_bus_config_t buscfg = {
        .sclk_io_num = PIN_LCD_SCLK,
        .mosi_io_num = PIN_LCD_MOSI,
        .miso_io_num = GPIO_NUM_NC,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = LCD_H_RES * LCD_DRAW_LINES * 2,
    };
    ESP_RETURN_ON_ERROR(spi_bus_initialize(LCD_SPI_HOST, &buscfg, SPI_DMA_CH_AUTO), TAG, "spi bus");

    esp_lcd_panel_io_spi_config_t io_config = JD9853_PANEL_IO_SPI_CONFIG(PIN_LCD_CS, PIN_LCD_DC, NULL, NULL);
    io_config.pclk_hz = LCD_PIXEL_CLOCK_HZ;
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)LCD_SPI_HOST, &io_config, io),
                        TAG, "panel io");

    esp_lcd_panel_dev_config_t panel_config = {
        .reset_gpio_num = PIN_LCD_RST,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 16,
    };
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_jd9853(*io, &panel_config, panel), TAG, "panel");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_reset(*panel), TAG, "reset");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_init(*panel), TAG, "init");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_invert_color(*panel, true), TAG, "invert");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_mirror(*panel, false, false), TAG, "mirror");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_set_gap(*panel, 34, 0), TAG, "gap"); /* 172 px panel in 240 px RAM */
    ESP_RETURN_ON_ERROR(esp_lcd_panel_disp_on_off(*panel, true), TAG, "on");
    return ESP_OK;
}

/* ----------------------------------- Touch ----------------------------------- */
static esp_err_t touch_init(esp_lcd_touch_handle_t *touch)
{
    i2c_master_bus_handle_t bus = NULL;
    i2c_master_bus_config_t bus_cfg = {
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .i2c_port = (i2c_port_num_t)0,
        .scl_io_num = PIN_I2C_SCL,
        .sda_io_num = PIN_I2C_SDA,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = 1,
    };
    ESP_RETURN_ON_ERROR(i2c_new_master_bus(&bus_cfg, &bus), TAG, "i2c bus");

    static i2c_master_dev_handle_t dev;
    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = ESP_LCD_TOUCH_IO_I2C_AXS5106_ADDRESS,
        .scl_speed_hz = 400000,
    };
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(bus, &dev_cfg, &dev), TAG, "i2c dev");

    esp_lcd_touch_config_t tp_cfg = {};
    tp_cfg.x_max = LCD_H_RES;
    tp_cfg.y_max = LCD_V_RES;
    tp_cfg.rst_gpio_num = PIN_TP_RST;
    tp_cfg.int_gpio_num = PIN_TP_INT;
    /* Portrait (rotation 0) as in Waveshare's examples */
    tp_cfg.flags.swap_xy = 0;
    tp_cfg.flags.mirror_x = 1;
    tp_cfg.flags.mirror_y = 0;
    return esp_lcd_touch_new_i2c_axs5106(dev, &tp_cfg, touch);
}

esp_err_t board_init_display_touch(esp_lcd_panel_io_handle_t *io,
                                   esp_lcd_panel_handle_t *panel,
                                   esp_lcd_touch_handle_t *touch)
{
    ESP_RETURN_ON_ERROR(display_init(io, panel), TAG, "display");
    ESP_RETURN_ON_ERROR(touch_init(touch), TAG, "touch");

    /* Backlight PWM (starts at 0 %) */
    ledc_timer_config_t timer = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .timer_num = LEDC_TIMER_0,
        .duty_resolution = LEDC_TIMER_10_BIT,
        .freq_hz = 5000,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    ESP_RETURN_ON_ERROR(ledc_timer_config(&timer), TAG, "bl timer");
    ledc_channel_config_t ch = {
        .gpio_num = PIN_LCD_BL,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_0,
        .intr_type = LEDC_INTR_DISABLE,
        .timer_sel = LEDC_TIMER_0,
        .duty = 0,
        .hpoint = 0,
    };
    ESP_RETURN_ON_ERROR(ledc_channel_config(&ch), TAG, "bl channel");
    s_bl_ready = true;
    return ESP_OK;
}

void board_backlight_set(uint8_t percent)
{
    if (!s_bl_ready) {
        return;
    }
    if (percent > 100) {
        percent = 100;
    }
    uint32_t duty = ((uint32_t)percent * 1023) / 100;
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, duty);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
}

/* ------------------------------------ microSD ----------------------------------- */
bool board_sd_is_mounted(void)
{
    return s_card != NULL;
}

esp_err_t board_sd_mount(void)
{
    if (s_card) {
        return ESP_OK;
    }

    esp_vfs_fat_sdmmc_mount_config_t mount_config = {
        .format_if_mount_failed = false,
        .max_files = 6,
        .allocation_unit_size = 16 * 1024,
    };

    const int widths[] = {4, 1};
    esp_err_t ret = ESP_FAIL;
    for (size_t i = 0; i < sizeof(widths) / sizeof(widths[0]); i++) {
        sdmmc_host_t host = SDMMC_HOST_DEFAULT();
        sdmmc_slot_config_t slot = {};
        slot.cd = SDMMC_SLOT_NO_CD;
        slot.wp = SDMMC_SLOT_NO_WP;
        slot.width = widths[i];
        slot.flags = SDMMC_SLOT_FLAG_INTERNAL_PULLUP;
        slot.clk = PIN_SD_CLK;
        slot.cmd = PIN_SD_CMD;
        slot.d0 = PIN_SD_D0;
        slot.d1 = PIN_SD_D1;
        slot.d2 = PIN_SD_D2;
        slot.d3 = PIN_SD_D3;

        ret = esp_vfs_fat_sdmmc_mount(SD_MOUNT_POINT, &host, &slot, &mount_config, &s_card);
        if (ret == ESP_OK) {
            ESP_LOGI(TAG, "SD mounted (%d-bit bus)", widths[i]);
            sdmmc_card_print_info(stdout, s_card);
            return ESP_OK;
        }
        ESP_LOGW(TAG, "SD mount with %d-bit bus failed: %s", widths[i], esp_err_to_name(ret));
        s_card = NULL;
    }
    return ret;
}

bool board_sd_space(uint64_t *total_bytes, uint64_t *free_bytes)
{
    if (!s_card) {
        return false;
    }
    uint64_t total = 0, free_b = 0;
    if (esp_vfs_fat_info(SD_MOUNT_POINT, &total, &free_b) != ESP_OK) {
        return false;
    }
    if (total_bytes) {
        *total_bytes = total;
    }
    if (free_bytes) {
        *free_bytes = free_b;
    }
    return true;
}
