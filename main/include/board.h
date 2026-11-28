#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "driver/i2c_master.h"

/* ── display ──────────────────────────────────────────────────────── */
/* Bring the AMOLED up and hand back the 410x502 RGB565 framebuffer
 * (PSRAM).  Everything is drawn into that buffer; board_display_flush()
 * pushes a dirty rectangle. */
esp_err_t    board_display_init(void);
uint16_t    *board_display_fb(void);
void         board_display_flush(int x, int y, int w, int h);
void         board_display_brightness(int percent);   /* 0..100 */

/* ── touch ────────────────────────────────────────────────────────── */
typedef struct {
    uint16_t x, y;
    bool     down;
} touch_point_t;

esp_err_t board_touch_init(i2c_master_bus_handle_t bus);
/* Fills *p with the first touch point; returns true while a finger is down. */
bool      board_touch_read(touch_point_t *p);

/* ── audio ────────────────────────────────────────────────────────── */
esp_err_t board_audio_init(i2c_master_bus_handle_t bus);
size_t    board_spk_write(const int16_t *pcm48k, size_t samples);
/* 16 kHz mono capture, downmixed from the stereo ADC. */
size_t    board_mic_read(int16_t *pcm16k, size_t samples);
bool      board_audio_mic_ready(void);
void      board_audio_pa(bool on);
void      board_audio_set_volume(int pct);
int       board_audio_volume(void);
extern int s_peak_l, s_peak_r;     /* last per-channel mic peaks */

/* ── power / PMIC (AXP2101) ───────────────────────────────────────── */
esp_err_t board_power_init(i2c_master_bus_handle_t bus);
int       board_power_battery_pct(void);   /* -1 = unknown */
bool      board_power_charging(void);
bool      board_power_vbus(void);
void      board_power_dump(void);
/* Clean shutdown through the PMIC (AXP2101 reg 0x10 bit 0). */
esp_err_t board_power_off(void);

/* ── IMU (QMI8658C, 0x6A) ─────────────────────────────────────────── */
typedef struct {
    int32_t ax, ay, az;      /* milli-g */
} board_imu_t;

esp_err_t board_imu_init(i2c_master_bus_handle_t bus);
esp_err_t board_imu_read(board_imu_t *out);

/* ── RTC (PCF85063ATL, 0x51) ──────────────────────────────────────── */
typedef struct {
    uint16_t year;           /* full year, e.g. 2026 */
    uint8_t  month, day, hour, min, sec;
} board_rtc_t;

esp_err_t board_rtc_init(i2c_master_bus_handle_t bus);
esp_err_t board_rtc_get(board_rtc_t *t);
esp_err_t board_rtc_set(const board_rtc_t *t);

/* ── misc ─────────────────────────────────────────────────────────── */
void *board_psram_alloc(size_t bytes);
