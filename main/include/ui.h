#pragma once

#include <stdbool.h>
#include <stdint.h>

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
} ui_state_t;

void ui_start(void);
void ui_render(const ui_state_t *st);
