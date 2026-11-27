#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "board.h"

typedef struct {
    bool     touch_down;
    uint16_t tx, ty;          /* raw panel coordinates */
    int      mic_pct;         /* 0..100, microphone peak */
    int      battery_pct;     /* -1 = unknown */
    bool     vbus, charging;
    uint32_t frames;
    float    fps;
    uint32_t heap;
    char     touch_name[16];
    /* IMU, milli-g */
    int32_t  ax, ay, az;
    bool     imu_ok;
    /* RTC */
    board_rtc_t rtc;
    bool     rtc_ok;
} ui_state_t;

void ui_start(void);
/* Draws the whole screen into the framebuffer and reports the rectangle that
 * actually changed, so the caller can push only that.  Returns false when
 * nothing changed. */
bool ui_render(const ui_state_t *st, int *dx, int *dy, int *dw, int *dh);
