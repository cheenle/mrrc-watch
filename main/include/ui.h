#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "board.h"

#define MRRC_BINS 850

typedef struct {
    /* radio state (from the MRRC server once the net layer lands; simulated
     * for now by demo_spectrum.c) */
    int32_t  freq_hz;
    char     mode_name[12];
    char     vfo;
    int      s_meter;
    char     s_unit[12];
    int      filter_hz;
    int      af_gain;
    int      tx_status;
    float    swr, alc;
    int      power_w;
    int      rssi;
    bool     link_up;
    int      volume_pct;
    int32_t  step_hz;
    int32_t  span_hz;

    /* local */
    int      battery_pct;
    bool     charging;
    bool     ui_mode_vol;
    int      tx_secs;
    uint8_t  spec[MRRC_BINS];
    uint32_t spec_seq;

    uint32_t clock_sec;      /* seconds-of-day, changes once a second */
    uint8_t  rtc_hour, rtc_min;

    /* sensor readouts, logged while the UI has no room for them */
    int32_t  ax, ay, az;

    uint32_t frames;
    float    fps;
} ui_state_t;

void ui_start(void);
void ui_toast(const char *msg);

/* True when a panel point is inside the scope + waterfall block, i.e. the area
 * a horizontal drag tunes from. */
bool ui_hit_scope(int x, int y);
bool ui_render(const ui_state_t *st, int *dx, int *dy, int *dw, int *dh);

/* Synthetic FT-710-style spectrum until the Wi-Fi/WebSocket layer is ported:
 * a noise floor around bin value 80 plus a few drifting carriers, so the scope
 * and the waterfall have something real-looking to draw. */
void demo_spectrum(uint8_t *bins, int n, uint32_t frame);
