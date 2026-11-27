/*
 * Touch — FT3168 (FT5x06 register set) with a CST820B fallback.
 *
 * Waveshare's own BSP probes both because the board has shipped with two
 * different controllers; probing by I2C address is the only reliable way to
 * tell them apart without a schematic revision number.
 */
#include "board.h"
#include "board_pins.h"

#include "esp_log.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_touch.h"
#include "esp_lcd_touch_ft5x06.h"
#include "esp_lcd_touch_cst816s.h"
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "touch";
static esp_lcd_touch_handle_t s_tp;

esp_err_t board_touch_init(i2c_master_bus_handle_t bus)
{
    if (!bus) return ESP_ERR_INVALID_ARG;

    /* INT is the cheap gate: the controller only acks a read while it has
     * fresh data, and polling it every 100 ms with no finger on the panel made
     * the driver log a NACK every few seconds. */
    gpio_config_t intio = {
        .pin_bit_mask = 1ULL << PIN_TP_INT,
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = GPIO_PULLUP_ENABLE,
    };
    gpio_config(&intio);

    /* Reset line: the controllers latch their address at reset. */
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << PIN_TP_RST,
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_config(&io);
    gpio_set_level(PIN_TP_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(10));
    gpio_set_level(PIN_TP_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(60));

    struct {
        const char *name;
        uint16_t addr;
        esp_lcd_panel_io_i2c_config_t io;
        esp_err_t (*create)(esp_lcd_panel_io_handle_t, const esp_lcd_touch_config_t *,
                            esp_lcd_touch_handle_t *);
    } cand[] = {
        { "FT3168",  0x38, ESP_LCD_TOUCH_IO_I2C_FT5x06_CONFIG(),  esp_lcd_touch_new_i2c_ft5x06 },
        { "CST820B", 0x15, ESP_LCD_TOUCH_IO_I2C_CST816S_CONFIG(), esp_lcd_touch_new_i2c_cst816s },
    };

    esp_lcd_touch_config_t cfg = {
        .x_max = LCD_H_RES,
        .y_max = LCD_V_RES,
        .rst_gpio_num = -1,          /* pulsed above */
        .int_gpio_num = -1,          /* polled, no ISR needed for bring-up */
        .levels = { .reset = 0, .interrupt = 0 },
        .flags = { .swap_xy = 0, .mirror_x = 0, .mirror_y = 0 },
    };

    for (size_t i = 0; i < sizeof cand / sizeof cand[0]; i++) {
        if (i2c_master_probe(bus, cand[i].addr, 100) != ESP_OK) {
            ESP_LOGI(TAG, "%s not present at 0x%02x", cand[i].name, cand[i].addr);
            continue;
        }
        esp_lcd_panel_io_handle_t tp_io = NULL;
        esp_lcd_panel_io_i2c_config_t io_cfg = cand[i].io;
        io_cfg.scl_speed_hz = 400 * 1000;
        if (esp_lcd_new_panel_io_i2c(bus, &io_cfg, &tp_io) != ESP_OK) continue;
        if (cand[i].create(tp_io, &cfg, &s_tp) != ESP_OK) {
            esp_lcd_panel_io_del(tp_io);
            continue;
        }
        ESP_LOGI(TAG, "touch controller: %s at 0x%02x", cand[i].name, cand[i].addr);
        return ESP_OK;
    }
    ESP_LOGE(TAG, "no touch controller answered (tried FT3168 0x38 / CST820B 0x15)");
    return ESP_ERR_NOT_FOUND;
}

bool board_touch_read(touch_point_t *p)
{
    if (!s_tp || !p) return false;
    /* No INT edge since the last read => nothing to do, and no I2C traffic. */
    if (gpio_get_level(PIN_TP_INT) != 0) {
        p->down = false;
        return false;
    }
    esp_lcd_touch_read_data(s_tp);
    esp_lcd_touch_point_data_t pt[1] = { 0 };
    uint8_t cnt = 0;
    if (esp_lcd_touch_get_data(s_tp, pt, &cnt, 1) == ESP_OK && cnt > 0) {
        p->x = pt[0].x;
        p->y = pt[0].y;
        p->down = true;
        return true;
    }
    p->down = false;
    return false;
}
