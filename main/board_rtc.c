/*
 * RTC — PCF85063ATL on the shared I2C bus, address 0x51.
 *
 * Registers are plain BCD:
 *   0x00 control 1  bit5 = STOP (freeze the prescaler while writing)
 *   0x04 seconds, 0x05 minutes, 0x06 hours (24 h), 0x07 day,
 *   0x08 weekday, 0x09 month, 0x0A year (00..99)
 *
 * The chip keeps running off the AXP2101's backup rail, so the clock survives
 * a battery pull — but a freshly assembled board starts at 2000-01-01, which is
 * what this driver uses as "never set" and seeds from the firmware build date.
 */
#include "board.h"
#include "board_pins.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"

static const char *TAG = "rtc";
static i2c_master_dev_handle_t s_dev;

static inline uint8_t bcd2bin(uint8_t v) { return (uint8_t)((v >> 4) * 10 + (v & 0x0F)); }
static inline uint8_t bin2bcd(uint8_t v) { return (uint8_t)(((v / 10) << 4) | (v % 10)); }

static esp_err_t rd(uint8_t reg, uint8_t *buf, size_t n)
{
    return i2c_master_transmit_receive(s_dev, &reg, 1, buf, n, 100);
}

static esp_err_t wr(uint8_t reg, const uint8_t *buf, size_t n)
{
    uint8_t tmp[8];
    if (n + 1 > sizeof tmp) return ESP_ERR_INVALID_SIZE;
    tmp[0] = reg;
    memcpy(tmp + 1, buf, n);
    return i2c_master_transmit(s_dev, tmp, n + 1, 100);
}

esp_err_t board_rtc_init(i2c_master_bus_handle_t bus)
{
    if (!bus) return ESP_ERR_INVALID_ARG;
    i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address  = I2C_ADDR_PCF85063,
        .scl_speed_hz    = 400 * 1000,
    };
    esp_err_t err = i2c_master_bus_add_device(bus, &cfg, &s_dev);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "PCF85063 not on the bus");
        return err;
    }

    board_rtc_t t;
    if (board_rtc_get(&t) != ESP_OK) return ESP_FAIL;
    if (t.year < 2024) {
        /* Never set: seed from the build date so the display is not 2000-01-01. */
        const char *d = __DATE__ " " __TIME__;   /* "Nov 27 2026 23:10:05" */
        char mon[4] = { 0 };
        int day = 1, year = 2026, hh = 0, mm = 0, ss = 0;
        static const char *mons[] = { "Jan","Feb","Mar","Apr","May","Jun",
                                      "Jul","Aug","Sep","Oct","Nov","Dec" };
        if (sscanf(d, "%3s %d %d %d:%d:%d", mon, &day, &year, &hh, &mm, &ss) == 6) {
            for (int i = 0; i < 12; i++) {
                if (!strcmp(mon, mons[i])) { t.month = (uint8_t)(i + 1); break; }
            }
            t.year = (uint16_t)year;
            t.day = (uint8_t)day;
            t.hour = (uint8_t)hh;
            t.min = (uint8_t)mm;
            t.sec = (uint8_t)ss;
            board_rtc_set(&t);
            ESP_LOGI(TAG, "RTC was unset, seeded from the build date");
        }
    }
    ESP_LOGI(TAG, "PCF85063ATL up");
    return ESP_OK;
}

esp_err_t board_rtc_get(board_rtc_t *t)
{
    if (!s_dev || !t) return ESP_ERR_INVALID_STATE;
    uint8_t b[7];
    esp_err_t err = rd(0x04, b, sizeof b);
    if (err != ESP_OK) return err;
    t->sec   = bcd2bin(b[0] & 0x7F);        /* bit7 = OS (oscillator stopped) */
    t->min   = bcd2bin(b[1] & 0x7F);
    t->hour  = bcd2bin(b[2] & 0x3F);
    t->day   = bcd2bin(b[3] & 0x3F);
    t->month = bcd2bin(b[5] & 0x1F);
    t->year  = (uint16_t)(2000 + bcd2bin(b[6]));
    return ESP_OK;
}

esp_err_t board_rtc_set(const board_rtc_t *t)
{
    if (!s_dev || !t) return ESP_ERR_INVALID_STATE;
    uint8_t ctrl[1] = { 0x20 };             /* STOP = 1 while writing */
    wr(0x00, ctrl, 1);
    uint8_t b[6] = {
        bin2bcd(t->sec), bin2bcd(t->min), bin2bcd(t->hour),
        bin2bcd(t->day), 1 /* weekday: unused */, bin2bcd(t->month),
    };
    wr(0x04, b, sizeof b);
    uint8_t year = bin2bcd((uint8_t)(t->year % 100));
    wr(0x0A, &year, 1);
    uint8_t run[1] = { 0x00 };              /* STOP = 0 */
    wr(0x00, run, 1);
    return ESP_OK;
}
