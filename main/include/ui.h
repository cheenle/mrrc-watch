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
    int      tune_step_hz;

    /* TX meters.  Only id_amps/vd_volts are reported by this backend while
     * keyed; power/swr stay 0 and the panel prints "n/a" for them. */
    float    id_amps, vd_volts;
    float    pwr_w;          /* watts, as reported during TX (0.5 W is normal
                              * for an unmodulated SSB carrier) */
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

/* Touch targets.  All of them are sized for a fingertip on a 410 px panel, and
 * the drawing and the hit tests share one geometry table. */
void ui_mode_menu(bool open);
bool ui_mode_menu_open(void);
int  ui_mode_menu_hit(int x, int y);   /* row index, or -1 */
bool ui_badge_hit(int x, int y);       /* the mode badge: opens the menu */
bool ui_chip_mode_hit(int x, int y);
bool ui_scale_hit(int x, int y);
bool ui_chip_chan_hit(int x, int y);   /* right third of the chips bar: channels */

/* Channel list overlay (same geometry as the mode list). */
void ui_chan_menu(bool open);
bool ui_chan_menu_open(void);
void ui_channels_set(const char **labels, const char **subs, int n,
                     const char *current);
void ui_cal_draw(void);
void ui_cal_expect(int idx, int *x, int *y);   /* frequency-scale row: cycles the step */
void ui_volume_badge(int pct);
void ui_volume_hide(void);
/* Mode names offered by the menu, also used by the caller to send set/mode. */
const char *ui_mode_name(int idx);
bool ui_render(const ui_state_t *st, int *dx, int *dy, int *dw, int *dh);

/* Synthetic FT-710-style spectrum until the Wi-Fi/WebSocket layer is ported:
 * a noise floor around bin value 80 plus a few drifting carriers, so the scope
 * and the waterfall have something real-looking to draw. */
void demo_spectrum(uint8_t *bins, int n, uint32_t frame);
