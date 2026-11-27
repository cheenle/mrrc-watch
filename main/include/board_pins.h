/*
 * Board pins — Waveshare ESP32-S3-Touch-AMOLED-2.06
 *
 * Source: docs.waveshare.net/ESP32-S3-Touch-AMOLED-2.06 (GPIO 分配 table) and
 * the official BSP (waveshareteam/Waveshare-ESP32-components,
 * bsp/esp32_s3_touch_amoled_2_06, v2.0.1).  The two agree on every pin below.
 * SoC: ESP32-S3R8 — 8 MB octal PSRAM, 32 MB flash (measured on this unit).
 *
 * Do not "improve" these numbers: the display is QSPI (4 data lines) and the
 * audio codecs share one I2S bus, so a wrong pin is a silent bus, not a
 * compile error.
 */
#pragma once

#include <driver/gpio.h>

/* ── display: SH8601 (CO5300-compatible) AMOLED, QSPI, 410x502 ─────────
 * The panel's own RAM is 432x502; the 410 px window sits at x = 22, which is
 * why frame pushes carry an x-gap (esp_lcd_panel_set_gap(22, 0)). */
#define PIN_LCD_SCLK      GPIO_NUM_11
#define PIN_LCD_D0        GPIO_NUM_4
#define PIN_LCD_D1        GPIO_NUM_5
#define PIN_LCD_D2        GPIO_NUM_6
#define PIN_LCD_D3        GPIO_NUM_7
#define PIN_LCD_CS        GPIO_NUM_12
#define PIN_LCD_RST       GPIO_NUM_8
#define PIN_LCD_TE        GPIO_NUM_13     /* tearing-effect sync (unused) */
#define LCD_H_RES         410
#define LCD_V_RES         502
#define LCD_X_GAP         0x16            /* 22 px, from the BSP */
#define LCD_SPI_HOST      SPI2_HOST

/* ── touch: FT3168 (FT5x06-compatible), fallback CST820B, on the shared I2C ── */
#define PIN_TP_RST        GPIO_NUM_9
#define PIN_TP_INT        GPIO_NUM_38

/* ── shared I2C: touch, AXP2101, QMI8658C, PCF85063ATL, ES8311, ES7210 ── */
#define PIN_I2C_SCL       GPIO_NUM_14
#define PIN_I2C_SDA       GPIO_NUM_15
#define I2C_ADDR_ES8311   0x18
#define I2C_ADDR_ES7210   0x40
#define I2C_ADDR_AXP2101  0x34
#define I2C_ADDR_QMI8658  0x6A
#define I2C_ADDR_PCF85063 0x51

/* ── audio: one I2S bus, ES8311 (DAC) + ES7210 (ADC) share the clocks ──── */
#define PIN_I2S_MCLK      GPIO_NUM_16
#define PIN_I2S_BCLK      GPIO_NUM_41
#define PIN_I2S_WS        GPIO_NUM_45
#define PIN_I2S_DOUT      GPIO_NUM_40     /* ESP32 -> ES8311 */
#define PIN_I2S_DIN       GPIO_NUM_42     /* ES7210 -> ESP32 */
#define PIN_PA_CTRL       GPIO_NUM_46     /* NS4150B speaker amp, high = on */

/* ── buttons: BOOT is active-low, PWR reads high while pressed ─────────── */
#define PIN_BTN_BOOT      GPIO_NUM_0
#define PIN_BTN_PWR       GPIO_NUM_10

/* ── micro SD (unused by this project, kept for completeness) ──────────── */
#define PIN_SD_CMD        GPIO_NUM_1
#define PIN_SD_CLK        GPIO_NUM_2
#define PIN_SD_D0         GPIO_NUM_3
#define PIN_SD_CS         GPIO_NUM_17

/* ── native USB (download / console) ──────────────────────────────────── */
#define PIN_USB_DM        GPIO_NUM_19
#define PIN_USB_DP        GPIO_NUM_20
