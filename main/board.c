#include "board.h"
#include "audio.h"

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/ledc.h"
#include "driver/spi_master.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_lcd_touch_cst816s.h"
#include "esp_log.h"
#include "esp_lvgl_port.h"

enum { LCD_SIZE = 240, BUFFER_ROWS = 16 };

static i2c_master_bus_handle_t i2c_bus;
static adc_oneshot_unit_handle_t battery_adc;
static adc_cali_handle_t battery_calibration;

static void init_battery_monitor(void)
{
    const adc_oneshot_unit_init_cfg_t unit_config = { .unit_id = ADC_UNIT_1 };
    const adc_oneshot_chan_cfg_t channel_config = {
        .atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    const adc_cali_curve_fitting_config_t calibration_config = {
        .unit_id = ADC_UNIT_1, .chan = ADC_CHANNEL_0,
        .atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    if (adc_oneshot_new_unit(&unit_config, &battery_adc) != ESP_OK) {
        return;
    }
    if (adc_oneshot_config_channel(battery_adc, ADC_CHANNEL_0, &channel_config) == ESP_OK &&
        adc_cali_create_scheme_curve_fitting(&calibration_config, &battery_calibration) == ESP_OK) {
        return;
    }
    adc_oneshot_del_unit(battery_adc);
    battery_adc = NULL;
}

int nova_battery_mv(void)
{
    int raw;
    int millivolts;
    if (!battery_adc ||
        adc_oneshot_read(battery_adc, ADC_CHANNEL_0, &raw) != ESP_OK ||
        adc_cali_raw_to_voltage(battery_calibration, raw, &millivolts) != ESP_OK) {
        return -1;
    }
    return millivolts * 3;
}

static bool init_touch(lv_display_t *display)
{
    const i2c_master_bus_config_t bus_config = {
        .i2c_port = 0, .scl_io_num = GPIO_NUM_7, .sda_io_num = GPIO_NUM_8,
        .clk_source = I2C_CLK_SRC_DEFAULT, .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    ESP_ERROR_CHECK(i2c_new_master_bus(&bus_config, &i2c_bus));

    const esp_lcd_panel_io_i2c_config_t io_config =
        ESP_LCD_TOUCH_IO_I2C_CST816S_CONFIG();
    esp_lcd_panel_io_handle_t io;
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_i2c(i2c_bus, &io_config, &io));
    const esp_lcd_touch_config_t config = {
        .x_max = LCD_SIZE, .y_max = LCD_SIZE,
        .rst_gpio_num = GPIO_NUM_NC, .int_gpio_num = GPIO_NUM_5,
    };
    esp_lcd_touch_handle_t touch = NULL;
    esp_err_t result = esp_lcd_touch_new_i2c_cst816s(io, &config, &touch);
    if (result != ESP_OK) {
        ESP_LOGW("nova", "CST816S init: %s", esp_err_to_name(result));
        esp_lcd_panel_io_del(io);
        return false;
    }
    const lvgl_port_touch_cfg_t touch_config = { .disp = display, .handle = touch };
    lv_indev_t *indev = lvgl_port_add_touch(&touch_config);
    if (!indev) return false;

    // CST816x register 0xFE disables sensor autosleep when set to a nonzero value.
    const uint8_t awake = 1;
    result = esp_lcd_panel_io_tx_param(io, 0xFE, &awake, sizeof(awake));
    if (result == ESP_OK && lvgl_port_lock(0)) {
        lv_indev_set_mode(indev, LV_INDEV_MODE_TIMER);
        lv_timer_set_period(lv_indev_get_read_timer(indev), 20);
        lvgl_port_unlock();
        ESP_LOGI("nova", "Touch samples continuously for gestures");
    } else {
        ESP_LOGW("nova", "Touch stays in interrupt mode");
    }
    return true;
}

bool nova_board_init(void)
{
    const spi_bus_config_t bus = {
        .sclk_io_num = GPIO_NUM_1, .mosi_io_num = GPIO_NUM_2,
        .miso_io_num = GPIO_NUM_NC, .quadwp_io_num = GPIO_NUM_NC,
        .quadhd_io_num = GPIO_NUM_NC,
        .max_transfer_sz = LCD_SIZE * BUFFER_ROWS * sizeof(uint16_t),
    };
    ESP_ERROR_CHECK(spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO));

    const esp_lcd_panel_io_spi_config_t io_config = {
        .dc_gpio_num = GPIO_NUM_3, .cs_gpio_num = GPIO_NUM_11,
        .pclk_hz = 40000000, .lcd_cmd_bits = 8, .lcd_param_bits = 8,
        .trans_queue_depth = 2,
    };
    esp_lcd_panel_io_handle_t io;
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi(SPI2_HOST, &io_config, &io));
    const esp_lcd_panel_dev_config_t panel_config = {
        .reset_gpio_num = GPIO_NUM_4, .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 16,
    };
    esp_lcd_panel_handle_t panel;
    ESP_ERROR_CHECK(esp_lcd_new_panel_st7789(io, &panel_config, &panel));
    ESP_ERROR_CHECK(esp_lcd_panel_reset(panel));
    ESP_ERROR_CHECK(esp_lcd_panel_init(panel));
    ESP_ERROR_CHECK(esp_lcd_panel_invert_color(panel, true));
    ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(panel, true));

    const lvgl_port_cfg_t lvgl = ESP_LVGL_PORT_INIT_CONFIG();
    ESP_ERROR_CHECK(lvgl_port_init(&lvgl));
    const lvgl_port_display_cfg_t display_config = {
        .io_handle = io, .panel_handle = panel,
        .buffer_size = LCD_SIZE * BUFFER_ROWS,
        .hres = LCD_SIZE, .vres = LCD_SIZE, .color_format = LV_COLOR_FORMAT_RGB565,
        .flags = { .buff_dma = true, .swap_bytes = true },
    };
    lv_display_t *display = lvgl_port_add_disp(&display_config);
    ESP_ERROR_CHECK(display ? ESP_OK : ESP_ERR_NO_MEM);

    const ledc_timer_config_t backlight_timer = {
        .speed_mode = LEDC_LOW_SPEED_MODE, .duty_resolution = LEDC_TIMER_10_BIT,
        .timer_num = LEDC_TIMER_0, .freq_hz = 5000, .clk_cfg = LEDC_AUTO_CLK,
    };
    const ledc_channel_config_t backlight = {
        .gpio_num = GPIO_NUM_6, .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_0, .timer_sel = LEDC_TIMER_0, .duty = 1023,
        .intr_type = LEDC_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(ledc_timer_config(&backlight_timer));
    ESP_ERROR_CHECK(ledc_channel_config(&backlight));
    init_battery_monitor();
    bool touch_ready = init_touch(display);
    nova_audio_init(i2c_bus);
    return touch_ready;
}


void nova_board_brightness(unsigned percent)
{
    if (percent > 100) percent = 100;
    ledc_set_duty_and_update(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, percent * 1023 / 100, 0);
}
