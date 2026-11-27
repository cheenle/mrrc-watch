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
/* 16 kHz mono capture (the codec runs at 48 kHz; this decimates 3:1). */
size_t    board_mic_read(int16_t *pcm16k, size_t samples);
void      board_audio_pa(bool on);

/* ── power / PMIC (AXP2101) ───────────────────────────────────────── */
esp_err_t board_power_init(i2c_master_bus_handle_t bus);
int       board_power_battery_pct(void);   /* -1 = unknown */
bool      board_power_charging(void);
bool      board_power_vbus(void);

/* ── misc ─────────────────────────────────────────────────────────── */
void *board_psram_alloc(size_t bytes);
