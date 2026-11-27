/*
 * Bring-up UI for the AMOLED 2.06 — 410 x 502, hand-drawn, no LVGL.
 *
 *   y   0.. 56   title + wall clock (PCF85063)
 *   y  60..250   touch pad; the finger position is a crosshair
 *   y 256..330   tilt pad from the QMI8658 (a dot follows gravity)
 *   y 340..386   microphone level
 *   y 392..470   battery / VBUS / charge / fps / heap
 *   y 480..501   footer: touch controller, IMU presence
 *
 * Every frame is drawn into the full framebuffer but only the rectangle that
 * actually changed is pushed to the panel: a 411 KB full flush over 40 MHz QSPI
 * costs ~82 ms, so a moving crosshair would otherwise cap the UI at 7 fps.
 */
#include "board.h"
#include "board_pins.h"
#include "ui.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "ui_font.h"

static const char *TAG = "ui";

#define W LCD_H_RES
#define H LCD_V_RES

#define C_BG     0x0000
#define C_PANEL  0x18E3
#define C_PANEL_D 0x0861
#define C_ORANGE 0xFD20
#define C_TEXT   0xFFFF
#define C_DIM    0x8410
#define C_GREEN  0x07E0
#define C_RED    0xF800
#define C_BLUE   0x3C1E

/* element geometry, shared by the draw code and the dirty-rect logic */
#define Y_TITLE   0
#define H_TITLE   56
#define Y_TOUCH   60
#define H_TOUCH   190
#define Y_TILT    256
#define H_TILT    74
#define Y_MIC     340
#define H_MIC     46
#define Y_INFO    392
#define H_INFO    78
#define Y_FOOT    (H - 22)
#define H_FOOT    22

static uint16_t *s_fb;
static ui_state_t s_prev;
static bool s_have_prev;

/* ── primitives ──────────────────────────────────────────────────── */
static void fill(int x, int y, int w, int h, uint16_t c)
{
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > W) w = W - x;
    if (y + h > H) h = H - y;
    if (w <= 0 || h <= 0) return;
    for (int r = 0; r < h; r++) {
        uint16_t *p = s_fb + (y + r) * W + x;
        for (int i = 0; i < w; i++) p[i] = c;
    }
}

static void box(int x, int y, int w, int h, uint16_t c)
{
    fill(x, y, w, 2, c);
    fill(x, y + h - 2, w, 2, c);
    fill(x, y, 2, h, c);
    fill(x + w - 2, y, 2, h, c);
}

static void txt(const font_t *f, int x, int y, const char *s, uint16_t c)
{
    font_draw(f, s_fb, W, H, x, y, s, c);
}

/* ── dirty-rect helper ───────────────────────────────────────────── */
typedef struct {
    bool on;
    int x0, y0, x1, y1;
} dirty_t;

static void dirty_add(dirty_t *d, int x, int y, int w, int h)
{
    if (!d->on) {
        d->on = true;
        d->x0 = x; d->y0 = y; d->x1 = x + w; d->y1 = y + h;
        return;
    }
    if (x < d->x0) d->x0 = x;
    if (y < d->y0) d->y0 = y;
    if (x + w > d->x1) d->x1 = x + w;
    if (y + h > d->y1) d->y1 = y + h;
}

/* ── sections ────────────────────────────────────────────────────── */
static void draw_title(const ui_state_t *st, dirty_t *d)
{
    fill(0, Y_TITLE, W, H_TITLE, C_PANEL);
    fill(0, H_TITLE - 2, W, 2, C_ORANGE);
    txt(&font_ui, 16, 14, "MRRC · AMOLED 2.06", C_TEXT);

    char b[24];
    if (st->rtc_ok) {
        snprintf(b, sizeof b, "%02u:%02u:%02u", st->rtc.hour, st->rtc.min, st->rtc.sec);
    } else {
        snprintf(b, sizeof b, "--:--:--");
    }
    txt(&font_ui, W - 16 - font_width(&font_ui, b), 14, b, C_ORANGE);
    dirty_add(d, 0, Y_TITLE, W, H_TITLE);
}

static void draw_touch(const ui_state_t *st, dirty_t *d)
{
    int cx0 = 8, cy0 = Y_TOUCH, cw = W - 16, ch = H_TOUCH;
    fill(cx0 + 2, cy0 + 2, cw - 4, ch - 4, C_BG);
    box(cx0, cy0, cw, ch, C_PANEL);

    if (st->touch_down) {
        /* crosshair inside the pad */
        int px = 10 + (st->tx * (cw - 20)) / W;
        int py = cy0 + 10 + (st->ty * (ch - 20)) / H;
        fill(px - 26, py - 1, 52, 2, C_ORANGE);
        fill(px - 1, py - 26, 2, 52, C_ORANGE);
        char b[40];
        snprintf(b, sizeof b, "%u , %u", st->tx, st->ty);
        txt(&font_small, cx0 + 10, cy0 + ch - 26, b, C_TEXT);
    } else {
        txt(&font_small, cx0 + 10, cy0 + ch - 26, "touch the panel", C_DIM);
    }
    dirty_add(d, cx0, cy0, cw, ch);
}

static void draw_tilt(const ui_state_t *st, dirty_t *d)
{
    int x0 = 8, y0 = Y_TILT, w = W - 16, h = H_TILT;
    fill(x0 + 2, y0 + 2, w - 4, h - 4, C_BG);
    box(x0, y0, w, h, C_PANEL);
    txt(&font_small, x0 + 10, y0 + 6, "IMU", C_DIM);

    if (st->imu_ok) {
        /* gravity dot: 4 g full scale across half the pad */
        int cx = x0 + w / 2, cy = y0 + h / 2 + 6;
        int px = cx + (st->ax * (w / 2 - 12)) / 4000;
        int py = cy + (st->ay * (h / 2 - 12)) / 4000;
        if (px < x0 + 8) px = x0 + 8;
        if (px > x0 + w - 8) px = x0 + w - 8;
        if (py < y0 + 18) py = y0 + 18;
        if (py > y0 + h - 8) py = y0 + h - 8;
        fill(px - 7, py - 7, 14, 14, C_BLUE);
        char b[48];
        snprintf(b, sizeof b, "%+ld %+ld %+ld mg", (long)st->ax, (long)st->ay,
                 (long)st->az);
        txt(&font_small, x0 + 10, y0 + h - 00 - 20, b, C_DIM);
    } else {
        txt(&font_small, x0 + 10, y0 + h - 20, "IMU not found", C_RED);
    }
    dirty_add(d, x0, y0, w, h);
}

static void draw_mic(const ui_state_t *st, dirty_t *d)
{
    int x0 = 8, y0 = Y_MIC;
    char b[40];
    snprintf(b, sizeof b, "MIC %d%%", st->mic_pct);
    txt(&font_small, x0 + 4, y0, b, C_TEXT);

    int bx = x0 + 4, by = y0 + 22, bw = W - 24, bh = 20;
    fill(bx, by, bw, bh, C_PANEL);
    int lw = (bw - 4) * st->mic_pct / 100;
    if (lw > 0) fill(bx + 2, by + 2, lw, bh - 4, st->mic_pct > 85 ? C_RED : C_GREEN);
    dirty_add(d, x0, y0, W - 8, H_MIC - 6);
}

static void draw_info(const ui_state_t *st, dirty_t *d)
{
    fill(0, Y_INFO, W, H_INFO, C_BG);
    char b[64];
    int x = 20, y = Y_INFO + 4;

    snprintf(b, sizeof b, "BAT %d%%", st->battery_pct);
    txt(&font_ui, x, y, b, st->battery_pct < 20 ? C_RED : C_TEXT);

    snprintf(b, sizeof b, "%s%s", st->vbus ? "VBUS" : "BATT",
             st->charging ? " · CHARGING" : "");
    txt(&font_small, x, y + 34, b, st->charging ? C_GREEN : C_DIM);

    snprintf(b, sizeof b, "%.1f fps   heap %uk", st->fps, (unsigned)(st->heap / 1024));
    txt(&font_small, x, y + 56, b, C_DIM);
    dirty_add(d, 0, Y_INFO, W, H_INFO);
}

static void draw_footer(const ui_state_t *st, dirty_t *d)
{
    fill(0, Y_FOOT, W, H_FOOT, C_PANEL);
    char b[32];
    snprintf(b, sizeof b, "touch: %s", st->touch_name);
    txt(&font_small, 10, Y_FOOT + 3, b, C_DIM);
    snprintf(b, sizeof b, "imu %s", st->imu_ok ? "ok" : "-");
    txt(&font_small, W - 10 - font_width(&font_small, b), Y_FOOT + 3, b,
        st->imu_ok ? C_GREEN : C_RED);
    dirty_add(d, 0, Y_FOOT, W, H_FOOT);
}

bool ui_render(const ui_state_t *st, int *dx, int *dy, int *dw, int *dh)
{
    if (!s_fb) return false;

    /* Which sections changed since the last frame?  Comparing the state is far
     * cheaper than diffing 411 KB, and it keeps the flush honest. */
    bool all = !s_have_prev;
    bool title = all, touch = all, tilt = all, mic = all, info = all, foot = all;
    if (!all) {
        title = st->rtc.sec != s_prev.rtc.sec;
        touch = st->touch_down != s_prev.touch_down || st->tx != s_prev.tx ||
                st->ty != s_prev.ty;
        tilt  = st->ax != s_prev.ax || st->ay != s_prev.ay || st->az != s_prev.az;
        mic   = st->mic_pct != s_prev.mic_pct;
        info  = st->battery_pct != s_prev.battery_pct || st->vbus != s_prev.vbus ||
                st->charging != s_prev.charging ||
                (st->frames / 10) != (s_prev.frames / 10);
        foot  = all;
    }
    bool any = all || title || touch || tilt || mic || info || foot;
    if (!any) return false;

    dirty_t d = { .on = false };
    if (all) {
        fill(0, 0, W, H, C_BG);
    }
    if (title) draw_title(st, &d);
    if (touch) draw_touch(st, &d);
    if (tilt)  draw_tilt(st, &d);
    if (mic)   draw_mic(st, &d);
    if (info)  draw_info(st, &d);
    if (foot)  draw_footer(st, &d);

    s_prev = *st;
    s_have_prev = true;

    if (dx) *dx = d.x0;
    if (dy) *dy = d.y0;
    if (dw) *dw = d.x1 - d.x0;
    if (dh) *dh = d.y1 - d.y0;
    return d.on;
}

void ui_start(void)
{
    s_fb = board_display_fb();
    if (!s_fb) {
        ESP_LOGE(TAG, "no framebuffer");
        return;
    }
    ESP_LOGI(TAG, "UI up: %dx%d (dirty-rect flush)", W, H);
}
