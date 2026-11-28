/*
 * MRRC terminal UI — 410 x 502 AMOLED, hand-drawn (no LVGL).
 *
 * Ported from the MRRC-Passport terminal (cheenle/mrrc-passport,
 * main/mrrc_ui.c, a 240x320 panel) — that is the reference for this layout,
 * not an invention.  Its rows, top to bottom:
 *
 *   y   0.. 21  chrome bar    [LSB]          VFO A   87%   ⣿   + accent rule
 *   y  30.. 82  frequency     white; red while transmitting
 *   y  84..100  S-meter row   S9+10 ▮▮▮▮░░   FIL 2.4K    AF 128
 *   y 106..117  scope label   SPECTRUM SCOPE              100K
 *   y 120..199  spectrum      blue polyline, red on TX, centre marker
 *   y 200..259  waterfall     Jet, newest row on top
 *   y 262..273  scale         7.029      7.079      7.129
 *   y 276..295  chips bar     FREQ | RX / TX 3 | LINK
 *
 * This panel is 410x502 instead of 240x320, so every row is scaled by ~1.7 in
 * x and ~1.57 in y; the proportions and the element set are unchanged.
 *
 * The scope maths are the same as the handheld and the browser: fixed floor 71
 * / ceiling 233, 30 % EMA on the trace, 2x boost, Jet palette for the
 * waterfall.  Only the rectangle that changed is pushed to the panel (a full
 * 411 KB frame over 40 MHz QSPI costs ~82 ms).
 */
#include "board.h"
#include "board_pins.h"
#include "ui.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "ui_font.h"

static const char *TAG = "ui";

#define W LCD_H_RES
#define H LCD_V_RES

/* ── palette (same source colours as Passport / the web client) ──── */
#define C_BG      0x0000
#define C_BAR     0x2965       /* #2a2a2a chrome */
#define C_BAR_D   0x18E3
#define C_ORANGE  0xFD20       /* #ffa500 accent rule */
#define C_FIELD   0x39E7       /* #3a3a3a text field */
#define C_FIELD_D 0x2104       /* #212121 dim field */
#define C_ACCENT  0xE380       /* #e87a00 bright orange, small accents */
#define C_FAINT   0x6A00       /* ~25 % orange */
#define C_TEXT    0xFFFF
#define C_DIM     0x8410
#define C_RED     0xF800
#define C_GREEN   0x07E0
#define C_BLUE    0x3C1E       /* #3b82f6 — the trace */

/* ── layout (scaled from Passport's 240x320) ────────────────────── */
#define MX        44            /* side margin inside the top/bottom bars */
#define Y_HDR     24            /* first row whose inset is < MX */
#define H_HDR     42
#define Y_FREQ    72
#define Y_SMET    172
#define H_SMET    28
#define Y_LBL     206
/* Trace 82 px (= 55 x 1.5), waterfall fills the rest with 2 px rows.
 *
 * Two px per row halves the history for the same height, but it is far easier
 * to read at arm's length: at 1 px a row, adjacent sweeps smear into a wash on
 * an AMOLED this size.  48 rows x 2 px = 96 px, ~10 s of history at the radio's
 * 5 sweeps/s — the trace above carries the short-term shape, the history the
 * last ten seconds. */
#define Y_PLOT    228
#define H_PLOT    82
#define Y_SCALE   414
#define Y_WF      (Y_PLOT + H_PLOT + 4)
#define WF_ROW_PX 2
#define H_WF      (((Y_SCALE - 3) - Y_WF) / WF_ROW_PX)   /* rows, not pixels */
#define Y_CHIPS   434
#define H_CHIPS   (476 - Y_CHIPS)

#define SCOPE_FLOOR 71
#define SCOPE_CEIL  233
#define FFT_ALPHA   0.30f
#define FFT_BOOST   2.0f

static uint16_t *s_fb;
static uint8_t  *s_wf;
static int       s_wf_head;
static uint16_t  s_heat[64];
static float     s_fft[W];
static bool      s_fft_primed;
static ui_state_t s_prev;
static bool      s_have_prev;
static char      s_toast[40];
static int64_t   s_toast_until_ms;

/* ── primitives ─────────────────────────────────────────────────── */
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

static void txt(const font_t *f, int x, int y, const char *s, uint16_t c)
{
    font_draw(f, s_fb, W, H, x, y, s, c);
}

static void txt_r(const font_t *f, int xr, int y, const char *s, uint16_t c)
{
    txt(f, xr - font_width(f, s), y, s, c);
}

static void txt_c(const font_t *f, int y, const char *s, uint16_t c)
{
    txt(f, (W - font_width(f, s)) / 2, y, s, c);
}

/* ── rounded panel geometry ──────────────────────────────────────
 * The AMOLED is a watch panel: 410x502 px over 33.09x41.51 mm with a 9.2 mm
 * corner radius (numbers straight out of Waveshare's
 * examples/esp-idf/04_Immersive_block/main/main.c: SCREEN_WIDTH_MM,
 * SCREEN_HEIGHT_MM, CORNER_RADIUS_MM).
 *
 *   px/mm      = min(410/33.09, 502/41.51) = 12.09
 *   corner R   = 9.2 mm x 12.09 = 111 px — 27 % of the screen width
 *
 * What that costs per row (visible span):
 *   y=  0  x in [111,298]     y= 24  [ 42,367]     y= 50  [ 18,391]
 *   y= 68  x in [  9,400]     y=111  [  0,409]  <- full width from here
 *   y=478  x in [ 44,365]     y=490  [ 63,346]
 *
 * So the first ~23 px and the last ~23 px of the panel are unusable at the
 * edges, and a full-width bar at y=0 would lose its text entirely.  The layout
 * below therefore starts its top bar at y=24 and ends the bottom bar at y=476,
 * and every row that is drawn near a corner is inset by corner_inset(y). */
#define CORNER_R 111

/* Horizontal inset of the visible area at row y (0 in the middle band). */
static int corner_inset(int y)
{
    int dy;
    if (y < CORNER_R)                    dy = CORNER_R - y;
    else if (y > H - 1 - CORNER_R)       dy = y - (H - 1 - CORNER_R);
    else                                 return 0;
    int r2 = CORNER_R * CORNER_R - dy * dy;
    if (r2 <= 0) return CORNER_R;
    return CORNER_R - (int)sqrtf((float)r2);
}

/* Horizontal band that follows the panel's curve. */
static void band(int y, int h, uint16_t c)
{
    for (int r = 0; r < h; r++) {
        int row = y + r;
        int ins = corner_inset(row);
        if (W - 2 * ins > 0) fill(ins, row, W - 2 * ins, 1, c);
    }
}

/* Black out everything outside the rounded rect: the panel cannot show it, and
 * leaving the framebuffer's content there bleeds a lighter grey into the bezel
 * on some units. */
static void mask_corners(void)
{
    for (int y = 0; y < CORNER_R; y++) {
        int ins = corner_inset(y);
        if (ins > 0) {
            fill(0, y, ins, 1, C_BG);
            fill(W - ins, y, ins, 1, C_BG);
        }
        int yb = H - 1 - y;
        ins = corner_inset(yb);
        if (ins > 0) {
            fill(0, yb, ins, 1, C_BG);
            fill(W - ins, yb, ins, 1, C_BG);
        }
    }
}

/* Text on a field plate — the handheld convention, kept by Passport. */
static void plate(const font_t *f, int x, int y, const char *s, uint16_t fg,
                  uint16_t bg)
{
    int w = font_width(f, s);
    fill(x - 4, y - 2, w + 8, 18, bg);
    txt(f, x, y, s, fg);
}

/* ── Jet palette (identical maths to the web client) ────────────── */
static void heat_init(void)
{
    for (int i = 0; i < 64; i++) {
        const float v = i / 63.0f;
        int r, g, b;
        if (v < 0.125f) {
            const float u = v / 0.125f;  r = 0; g = 0; b = (int)(128 + u * 127);
        } else if (v < 0.375f) {
            const float u = (v - 0.125f) / 0.25f;  r = 0; g = (int)(u * 255); b = 255;
        } else if (v < 0.625f) {
            const float u = (v - 0.375f) / 0.25f;  r = (int)(u * 255); g = 255;
            b = (int)(255 * (1 - u));
        } else if (v < 0.875f) {
            const float u = (v - 0.625f) / 0.25f;  r = 255; g = (int)(255 * (1 - u)); b = 0;
        } else {
            const float u = (v - 0.875f) / 0.125f; r = (int)(255 * (1 - u * 0.5f)); g = 0; b = 0;
        }
        s_heat[i] = (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
    }
}

static void bins_to_cols(const uint8_t *bins, uint8_t *cols)
{
    for (int x = 0; x < W; x++) {
        int a = (x * MRRC_BINS) / W;
        int b = ((x + 1) * MRRC_BINS) / W;
        if (b <= a) b = a + 1;
        uint8_t m = 0;
        for (int i = a; i < b && i < MRRC_BINS; i++) if (bins[i] > m) m = bins[i];
        cols[x] = m;
    }
}

#define BINS_TO_IDX(v) \
    ((int)((v) <= SCOPE_FLOOR ? 0 : ((v) >= SCOPE_CEIL ? 63 : \
     ((v) - SCOPE_FLOOR) * 63 / (SCOPE_CEIL - SCOPE_FLOOR))))

/* ── dirty rect ─────────────────────────────────────────────────── */
typedef struct { bool on; int x0, y0, x1, y1; } dirty_t;

static void dirty_add(dirty_t *d, int x, int y, int w, int h)
{
    if (!d->on) { d->on = true; d->x0 = x; d->y0 = y; d->x1 = x + w; d->y1 = y + h; return; }
    if (x < d->x0) d->x0 = x;
    if (y < d->y0) d->y0 = y;
    if (x + w > d->x1) d->x1 = x + w;
    if (y + h > d->y1) d->y1 = y + h;
}

/* ── touch targets ──────────────────────────────────────────────────
 * This is a 410 px watch panel and the corner radius eats 111 px of each
 * corner, so every interactive box is deliberately large: 44 px is the
 * smallest edge here, which is about the pad of a fingertip on glass. */
#define MENU_X      30
#define MENU_W      (W - 2 * MENU_X)
#define MENU_TOP    96
#define MENU_ROW_H  60
#define MENU_GAP    4
#define MENU_ROWS   5

static const char *k_modes[MENU_ROWS] = { "LSB", "USB", "CW-U", "AM", "FM" };

/* Channel list overlay shares the geometry with the mode list. */
#define CHAN_ROWS 8
static char s_chan_label[CHAN_ROWS][20];
static char s_chan_sub[CHAN_ROWS][12];
static int  s_chan_n;
static char s_chan_now[20];          /* label of the channel we are on */

typedef enum { OVL_NONE = 0, OVL_MODES, OVL_CHANS } ovl_t;
static ovl_t s_ovl;
static int  s_menu_sel;
static int  s_vol_show;          /* >0 = draw the volume bar */
static int  s_vol_pct;

void ui_mode_menu(bool open)
{
    s_ovl = open ? OVL_MODES : OVL_NONE;
    if (open) s_menu_sel = -1;
}

void ui_chan_menu(bool open)
{
    s_ovl = open ? OVL_CHANS : OVL_NONE;
    if (open) s_menu_sel = -1;
}

bool ui_chan_menu_open(void) { return s_ovl == OVL_CHANS; }

void ui_channels_set(const char **labels, const char **subs, int n,
                     const char *current)
{
    if (n > CHAN_ROWS) n = CHAN_ROWS;
    s_chan_n = n;
    for (int i = 0; i < n; i++) {
        const char *l = (labels && labels[i]) ? labels[i] : "";
        const char *b = (subs && subs[i]) ? subs[i] : "";
        snprintf(s_chan_label[i], sizeof s_chan_label[i], "%s", l);
        snprintf(s_chan_sub[i], sizeof s_chan_sub[i], "%s", b);
    }
    snprintf(s_chan_now, sizeof s_chan_now, "%s", current ? current : "");
}

bool ui_mode_menu_open(void) { return s_ovl == OVL_MODES; }

const char *ui_mode_name(int idx)
{
    return (idx >= 0 && idx < MENU_ROWS) ? k_modes[idx] : NULL;
}

void ui_volume_badge(int pct)
{
    s_vol_pct = pct;
    s_vol_show = 1;
}

void ui_volume_hide(void) { s_vol_show = 0; }

/* Row geometry is shared by the drawing and the hit test, so a tap can never be
 * off by the padding. */
static void menu_row_rect(int i, int *y, int *h)
{
    *y = MENU_TOP + i * (MENU_ROW_H + MENU_GAP);
    *h = MENU_ROW_H;
}

int ui_mode_menu_hit(int x, int y)
{
    if (s_ovl == OVL_NONE) return -1;
    if (x < MENU_X || x >= MENU_X + MENU_W) return -1;
    const int rows = (s_ovl == OVL_CHANS) ? s_chan_n : MENU_ROWS;
    for (int i = 0; i < rows; i++) {
        int ry, rh;
        menu_row_rect(i, &ry, &rh);
        if (y >= ry && y < ry + rh) return i;
    }
    return -1;
}

bool ui_badge_hit(int x, int y)
{
    /* badge sits at MX, y 30..58; the tap box is padded to 44 px tall */
    return x >= MX - 8 && x < MX + 110 && y >= Y_HDR + 2 && y < Y_HDR + 46;
}

bool ui_scale_hit(int x, int y)
{
    /* the row under the waterfall, padded to 44 px of touch height */
    return x >= 0 && x < W && y >= Y_SCALE - 6 && y < Y_CHIPS;
}

bool ui_chip_mode_hit(int x, int y)
{
    return x >= 0 && x < 150 && y >= Y_CHIPS - 6 && y < H;
}

bool ui_chip_chan_hit(int x, int y)
{
    return x >= W - 190 && x < W && y >= Y_CHIPS - 6 && y < H;
}

static void draw_mode_menu(void)
{
    const bool chans = (s_ovl == OVL_CHANS);
    const int rows = chans ? s_chan_n : MENU_ROWS;

    fill(0, MENU_TOP - 34, W, H - (MENU_TOP - 34), 0x0000);
    txt(&font_small, MENU_X, MENU_TOP - 26,
        chans ? "CHANNELS  (tap to recall)" : "MODE  (tap to select)", C_DIM);

    for (int i = 0; i < rows; i++) {
        int y, h;
        menu_row_rect(i, &y, &h);
        fill(MENU_X, y, MENU_W, h, C_FIELD);
        /* two columns: label left, frequency/mode right */
        txt(&font_ui, MENU_X + 20, y + 16,
            chans ? s_chan_label[i] : k_modes[i], C_TEXT);
        if (chans) {
            txt_r(&font_small, MENU_X + MENU_W - 20, y + 22, s_chan_sub[i], C_DIM);
        }
    }
    if (chans && rows == 0) {
        txt(&font_ui, MENU_X + 20, MENU_TOP + 16, "no channels", C_DIM);
    }
}

static void draw_vol_bar(void)
{
    /* bar above the chips bar, so it does not cover the trace */
    int y = Y_CHIPS - 44;
    fill(MENU_X, y, MENU_W, 30, C_FIELD_D);
    int w = (MENU_W - 8) * s_vol_pct / 100;
    if (w > 0) fill(MENU_X + 4, y + 4, w, 22, C_ACCENT);
    char b[16];
    snprintf(b, sizeof b, "VOL %d", s_vol_pct);
    txt(&font_small, MENU_X + 8, y + 7, b, C_TEXT);
}

/* overlays are defined after ui_render(), which draws them */
static void draw_mode_menu(void);
static void draw_vol_bar(void);

/* ── chrome bar ─────────────────────────────────────────────────── */
static void draw_rssi(int x, int y, int rssi)
{
    int bars = rssi > -55 ? 4 : rssi > -67 ? 3 : rssi > -75 ? 2 : 1;
    for (int i = 0; i < 4; i++) {
        int h = 5 + i * 4;
        fill(x + i * 5, y + 20 - h, 3, h, i < bars ? C_GREEN : C_BAR_D);
    }
}

static void draw_top(const ui_state_t *st, dirty_t *d)
{
    band(Y_HDR, H_HDR, C_BAR);
    for (int x = 0; x < W; x++) {
        int y = Y_HDR + H_HDR - 2;
        if (x >= corner_inset(y) && x < W - corner_inset(y)) {
            s_fb[y * W + x] = C_ORANGE;          /* accent rule */
            s_fb[(y + 1) * W + x] = C_ORANGE;
        }
    }

    char mode[8];
    snprintf(mode, sizeof mode, "%.5s", st->mode_name[0] ? st->mode_name : "---");
    int mw = font_width(&font_ui, mode) + 18;
    if (mw > 118) mw = 118;                 /* never reach the right cluster */
    fill(MX, Y_HDR + 6, mw, 28, C_ORANGE);
    txt(&font_ui, MX + 9, Y_HDR + 8, mode, C_TEXT);

    int xr = W - MX;
    draw_rssi(xr - 20, Y_HDR + 8, st->rssi);
    xr -= 30;

    char b[24];
    if (st->battery_pct >= 0) {
        snprintf(b, sizeof b, "%d%%", st->battery_pct);
        txt_r(&font_ui, xr, Y_HDR + 8, b, st->battery_pct < 20 ? C_RED : C_TEXT);
        xr -= font_width(&font_ui, b) + 16;
    }
    /* No VFO label: with a longer mode name ("DATA-U") the badge ran into the
     * clock.  The clock is the last item on the left of the battery. */
    snprintf(b, sizeof b, "%02u:%02u", st->rtc_hour, st->rtc_min);
    txt_r(&font_ui, xr, Y_HDR + 8, b, C_TEXT);

    dirty_add(d, 0, Y_HDR, W, H_HDR);
}

static void draw_frequency(const ui_state_t *st, dirty_t *d)
{
    /* Clear first.  This is the only section that used to draw straight over
     * the previous frame: dirty-rect flushing means the old glyphs are still
     * in the framebuffer, so a changed frequency ("7.300.000" -> "14.074.000")
     * laid the new digits on top of the old ones.  It never showed while the
     * demo sweep kept the frequency constant. */
    band(Y_FREQ, Y_SMET - Y_FREQ, C_BG);
    char b[24];
    snprintf(b, sizeof b, "%ld.%03ld.%03ld", (long)(st->freq_hz / 1000000),
             (long)((st->freq_hz / 1000) % 1000), (long)(st->freq_hz % 1000));
    txt_c(&font_big, Y_FREQ, b, st->tx_status > 0 ? C_RED : C_TEXT);
    dirty_add(d, 0, Y_FREQ, W, Y_SMET - Y_FREQ);
}

/* S-unit text, a segmented S-meter bar, then FIL and AF on the same line —
 * exactly the Passport row. */
static void draw_smeter(const ui_state_t *st, dirty_t *d)
{
    fill(0, Y_SMET, W, Y_LBL - Y_SMET, C_BG);
    char b[24];

    int x = 8;
    snprintf(b, sizeof b, "%s", st->s_unit[0] ? st->s_unit : "-");
    plate(&font_small, x, Y_SMET + 4, b, C_TEXT, C_FIELD);
    x += font_width(&font_small, b) + 16;

    /* 12 segments, filled from s_meter (0..255).
     *
     * The rig's S-meter is NOT linear: raw 0..255 maps onto the S_UNIT_LEVELS
     * ladder (FT-710: S9 = 130, +20 = 172, +60 = 255).  A straight raw/256*12
     * fill therefore showed a real S9 as a half bar, which is why the meter
     * "read low".  Fill against the ladder instead. */
    static const uint8_t s_ladder[12] = { 0, 12, 27, 40, 55, 65,
                                          80, 95, 112, 130, 150, 172 };
    const int segs = 12, seg_w = 14, seg_gap = 3;
    int bar_w = segs * (seg_w + seg_gap);
    int filled = 0;
    for (int i = 0; i < segs; i++)
        if ((int)st->s_meter >= s_ladder[i]) filled = i + 1;
    for (int i = 0; i < segs; i++) {
        fill(x + i * (seg_w + seg_gap), Y_SMET + 5, seg_w, 14,
             i < filled ? C_ACCENT : C_FIELD_D);
    }
    x += bar_w + 18;

    if (st->filter_hz > 0) {
        snprintf(b, sizeof b, "FIL %d.%dK", st->filter_hz / 1000,
                 (st->filter_hz % 1000) / 100);
    } else {
        snprintf(b, sizeof b, "FIL -");
    }
    plate(&font_small, x, Y_SMET + 4, b, C_TEXT, C_FIELD);
    x += font_width(&font_small, b) + 16;

    snprintf(b, sizeof b, "AF %d", st->af_gain);
    if (x + font_width(&font_small, b) + 8 < W) {
        plate(&font_small, x, Y_SMET + 4, b, C_TEXT, C_FIELD);
    }
    dirty_add(d, 0, Y_SMET, W, Y_LBL - Y_SMET);
}

/* "SPECTRUM SCOPE" left, span right. */
static void draw_scope_label(const ui_state_t *st, dirty_t *d)
{
    fill(0, Y_LBL, W, Y_PLOT - Y_LBL, C_BG);
    txt(&font_small, 8, Y_LBL + 2, "SPECTRUM SCOPE", C_DIM);

    char b[16];
    int32_t sp = st->span_hz;
    if (sp >= 1000000) snprintf(b, sizeof b, "%ldM", (long)(sp / 1000000));
    else snprintf(b, sizeof b, "%ldK", (long)(sp / 1000));
    txt_r(&font_small, W - 8, Y_LBL + 2, b, C_DIM);
    dirty_add(d, 0, Y_LBL, W, Y_PLOT - Y_LBL);
}

/* ── TX panel ──────────────────────────────────────────────────────
 * While keyed there is no spectrum to draw: the server stops sending scope to a
 * keyed socket and we drop any that arrive, so the trace and the waterfall are
 * stale by definition.  The whole block is cleared and given over to the meters
 * the operator actually needs while talking.
 *
 * What the backend reports here (measured, FT-710 + ATR-1000): power_watts and
 * swr_ratio ARE populated during TX (0.3-0.5 W unmodulated, SWR 1.13), ALC and
 * COMP stay 0, and id_amps/vd_volts are live.  So power and SWR get the big
 * numerals and the rest a small line — no invented bars for fields that never
 * arrive. */
static void draw_tx_panel(const ui_state_t *st)
{
    const int top = Y_PLOT;
    const int bottom = Y_WF + H_WF * WF_ROW_PX;
    fill(0, top, W, bottom - top, C_BG);

    char b[32];
    txt(&font_small, 14, top + 2, "TRANSMIT", C_RED);
    snprintf(b, sizeof b, "TX %d s", st->tx_secs);
    txt_r(&font_small, W - 14, top + 2, b, C_RED);

    /* POWER — the number that answers "is it coming up at all" */
    txt(&font_small, 14, top + 20, "POWER", C_DIM);
    snprintf(b, sizeof b, "%.1f", st->pwr_w);
    txt(&font_big, 14, top + 30, b, C_ORANGE);
    txt(&font_ui, 14 + font_width(&font_big, b) + 8, top + 62, "W", C_ORANGE);

    /* SWR — its own line, big enough to read at arm's length */
    int y = top + 100;
    txt(&font_small, 14, y, "SWR", C_DIM);
    snprintf(b, sizeof b, "%.2f", st->swr);
    txt(&font_ui, 14, y + 16, b, st->swr > 2.0f ? C_RED : C_GREEN);

    /* the two DC meters, which are the ones that move on this radio */
    y = top + 148;
    snprintf(b, sizeof b, "ID %.2f A", st->id_amps);
    txt(&font_small, 14, y, b, C_TEXT);
    snprintf(b, sizeof b, "VD %.1f V", st->vd_volts);
    txt(&font_small, 14 + 160, y, b, C_TEXT);

    y += 20;
    snprintf(b, sizeof b, "ALC %d  COMP %d", (int)(st->alc + 0.5f), 0);
    txt(&font_small, 14, y, b, C_DIM);
}

static void draw_plot(bool tx)
{
    fill(0, Y_PLOT, W, H_PLOT, C_BG);
    int yprev = -1;
    for (int x = 0; x < W; x++) {
        float mapped = (s_fft[x] - (float)SCOPE_FLOOR) /
                       (float)(SCOPE_CEIL - SCOPE_FLOOR) * FFT_BOOST;
        if (mapped < 0.0f) mapped = 0.0f;
        if (mapped > 1.0f) mapped = 1.0f;
        int y = Y_PLOT + (H_PLOT - 1) - (int)(mapped * (H_PLOT - 1));
        uint16_t tc = tx ? C_RED : C_BLUE;
        if (yprev < 0) {
            s_fb[y * W + x] = tc;
        } else {
            int a = y < yprev ? y : yprev;
            int b = y < yprev ? yprev : y;
            for (int yy = a; yy <= b; yy++) s_fb[yy * W + x] = tc;
            if (b + 1 < Y_PLOT + H_PLOT) s_fb[(b + 1) * W + x] = tc;
        }
        yprev = y;
    }
    /* centre marker: the radio runs CENTER mode, VFO == scope centre */
    for (int y = Y_PLOT; y < Y_PLOT + H_PLOT; y += 6) {
        uint16_t *p = &s_fb[y * W + W / 2];
        if (*p == C_BG) *p = C_BAR_D;
    }
}

static void draw_waterfall(const uint8_t *idx)
{
    s_wf_head = (s_wf_head + 1) % H_WF;
    memcpy(s_wf + s_wf_head * W, idx, W);
    /* newest row on top, as in the Passport; each row WF_ROW_PX tall */
    for (int r = 0; r < H_WF; r++) {
        int k = (s_wf_head - r + H_WF) % H_WF;
        const uint8_t *src = s_wf + k * W;
        for (int dy = 0; dy < WF_ROW_PX; dy++) {
            int row = Y_WF + r * WF_ROW_PX + dy;
            if (row >= Y_SCALE) break;
            uint16_t *dst = s_fb + row * W;
            const int ins = corner_inset(row);
            for (int x = ins; x < W - ins; x++) dst[x] = s_heat[src[x]];
        }
    }
}

static void fmt_mhz(char *out, size_t n, int32_t hz)
{
    if (hz < 0) hz = 0;
    snprintf(out, n, "%ld.%03ld", (long)(hz / 1000000), (long)((hz / 1000) % 1000));
}

static void draw_toast(dirty_t *d)
{
    if (!s_toast[0]) return;
    if (esp_timer_get_time() / 1000 > s_toast_until_ms) {
        s_toast[0] = 0;
        return;
    }
    int w = font_width(&font_small, s_toast) + 20;
    int x = (W - w) / 2;
    if (x < 8) { x = 8; w = W - 16; }
    fill(x, Y_SCALE - 2, w, 22, C_RED);
    txt(&font_small, x + 10, Y_SCALE + 2, s_toast, C_TEXT);
    dirty_add(d, x, Y_SCALE - 2, w, 22);
}

static void draw_scale(const ui_state_t *st, dirty_t *d)
{
    fill(0, Y_SCALE, W, Y_CHIPS - Y_SCALE, C_BG);
    int32_t half = st->span_hz / 2;
    char b[16];
    const int ins = corner_inset(Y_SCALE) + 8;

    fmt_mhz(b, sizeof b, st->freq_hz - half);
    txt(&font_small, ins, Y_SCALE, b, C_DIM);

    fmt_mhz(b, sizeof b, st->freq_hz);
    txt_c(&font_small, Y_SCALE, b, C_TEXT);

    fmt_mhz(b, sizeof b, st->freq_hz + half);
    txt_r(&font_small, W - ins, Y_SCALE, b, C_DIM);
    dirty_add(d, 0, Y_SCALE, W, Y_CHIPS - Y_SCALE);
}

/* chips bar: knob mode | RX or TX seconds | link, on one flat bar. */
static void draw_chips(const ui_state_t *st, dirty_t *d)
{
    band(Y_CHIPS, H_CHIPS, C_BAR);
    char b[24];
    const int ty = Y_CHIPS + 8;

    snprintf(b, sizeof b, "%s", st->ui_mode_vol ? "VOL" : "FREQ");
    plate(&font_small, MX - 12, ty, b, C_TEXT,
          st->ui_mode_vol ? C_ACCENT : C_FIELD);

    /* Tuning step, right where the operator looks after a swipe.  1k / 100 /
     * 10k, cycled by tapping the frequency-scale row. */
    int sw = font_width(&font_small, b) + 16;
    if (st->tune_step_hz >= 10000)      snprintf(b, sizeof b, "10k");
    else if (st->tune_step_hz >= 1000)  snprintf(b, sizeof b, "%ldk",
                                                  (long)(st->tune_step_hz / 1000));
    else                                snprintf(b, sizeof b, "%ld",
                                                  (long)st->tune_step_hz);
    plate(&font_small, MX - 12 + sw, ty, b, C_TEXT, C_FIELD_D);

    if (st->tx_status > 0) {
        snprintf(b, sizeof b, "TX %d", st->tx_secs);
        txt_c(&font_small, ty, b, C_RED);
    } else {
        txt_c(&font_small, ty, "RX", C_TEXT);
    }

    snprintf(b, sizeof b, "%s", st->link_up ? "LINK" : "noSRV");
    txt_r(&font_small, W - MX + 12, ty, b, st->link_up ? C_TEXT : C_RED);
    dirty_add(d, 0, Y_CHIPS, W, H_CHIPS);
}

/* ── entry points ───────────────────────────────────────────────── */
void ui_toast(const char *msg)
{
    snprintf(s_toast, sizeof s_toast, "%s", msg ? msg : "");
    s_toast_until_ms = esp_timer_get_time() / 1000 + 3000;
}

bool ui_render(const ui_state_t *st, int *dx, int *dy, int *dw, int *dh)
{
    if (!s_fb) return false;

    bool all = !s_have_prev;
    static int menu_was; static bool vol_was;
    if (menu_was != (int)s_ovl || vol_was != (s_vol_show != 0)) all = true;
    menu_was = (int)s_ovl;
    vol_was = (s_vol_show != 0);
    bool tx_dirty = st->tx_secs != s_prev.tx_secs ||
                    st->pwr_w != s_prev.pwr_w || st->swr != s_prev.swr ||
                    st->id_amps != s_prev.id_amps || st->vd_volts != s_prev.vd_volts ||
                    st->alc != s_prev.alc;
    bool spec = all || st->spec_seq != s_prev.spec_seq ||
                st->tx_status != s_prev.tx_status ||
                (st->tx_status > 0 && tx_dirty);

    dirty_t d = { .on = false };
    if (all) fill(0, 0, W, H, C_BG);

    if (spec) {
        uint8_t cols[W], idx[W];
        bins_to_cols(st->spec, cols);
        for (int x = 0; x < W; x++) {
            idx[x] = (uint8_t)BINS_TO_IDX(cols[x]);
            if (!s_fft_primed) s_fft[x] = (float)cols[x];
            else s_fft[x] = s_fft[x] * (1.0f - FFT_ALPHA) + (float)cols[x] * FFT_ALPHA;
        }
        s_fft_primed = true;
        if (st->tx_status > 0) {
            draw_tx_panel(st);          /* scope and waterfall are stale: gone */
        } else {
            draw_plot(false);
            draw_waterfall(idx);
        }
        dirty_add(&d, 0, Y_PLOT, W, (Y_WF + H_WF * WF_ROW_PX) - Y_PLOT);
    }
    if (all || st->clock_sec != s_prev.clock_sec || st->battery_pct != s_prev.battery_pct ||
        st->rssi != s_prev.rssi || strcmp(st->mode_name, s_prev.mode_name)) {
        draw_top(st, &d);
    }
    if (all || st->freq_hz != s_prev.freq_hz || st->tx_status != s_prev.tx_status) {
        draw_frequency(st, &d);
    }
    if (all || st->s_meter != s_prev.s_meter || strcmp(st->s_unit, s_prev.s_unit) ||
        st->filter_hz != s_prev.filter_hz || st->af_gain != s_prev.af_gain) {
        draw_smeter(st, &d);
    }
    if (all || st->span_hz != s_prev.span_hz) {
        draw_scope_label(st, &d);
    }
    if (all || st->span_hz != s_prev.span_hz || st->freq_hz != s_prev.freq_hz) {
        draw_scale(st, &d);
    }
    if (all || st->tx_status != s_prev.tx_status || st->tx_secs != s_prev.tx_secs ||
        st->link_up != s_prev.link_up || st->ui_mode_vol != s_prev.ui_mode_vol ||
        st->tune_step_hz != s_prev.tune_step_hz) {
        draw_chips(st, &d);
    }

    if (s_toast[0]) draw_toast(&d);
    if (s_ovl != OVL_NONE) {
        draw_mode_menu();
        dirty_add(&d, 0, MENU_TOP - 34, W, H - (MENU_TOP - 34));
    }
    if (s_vol_show) {
        draw_vol_bar();
        dirty_add(&d, MENU_X, Y_CHIPS - 44, MENU_W, 30);
    }
    if (spec) mask_corners();       /* keeps the draw off the bezel curve */

    s_prev = *st;
    s_have_prev = true;

    if (!d.on) return false;
    if (dx) *dx = d.x0;
    if (dy) *dy = d.y0;
    if (dw) *dw = d.x1 - d.x0;
    if (dh) *dh = d.y1 - d.y0;
    return true;
}

bool ui_hit_scope(int x, int y)
{
    const int y0 = Y_PLOT;
    const int y1 = Y_WF + H_WF * WF_ROW_PX;
    return x >= 0 && x < W && y >= y0 && y < y1;
}

void ui_start(void)
{
    s_fb = board_display_fb();
    s_wf = board_psram_alloc((size_t)H_WF * W);
    if (!s_fb || !s_wf) {
        ESP_LOGE(TAG, "UI buffers missing (fb=%p wf=%p)", s_fb, s_wf);
        return;
    }
    memset(s_wf, 0, (size_t)H_WF * W);
    heat_init();
    ESP_LOGI(TAG, "Passport-style UI up: %dx%d, waterfall %d rows", W, H, H_WF);
}

/* ── touch calibration screen ─────────────────────────────────────
 * Four targets at coordinates the firmware knows exactly.  Tapping them in
 * order 1..4 tells us, from the reported points, whether the touch controller's
 * mapping is offset, scaled, swapped or mirrored — which is not something to
 * guess at, because every gesture sits on top of it.
 *
 * Kept in the image (behind CONFIG_MRRC_TOUCH_CAL) so re-calibrating a unit is
 * a build flag, not a code change.
 */
static const int k_cal_xy[4][2] = {
    { 80, 140 }, { W - 80, 140 }, { 80, H - 140 }, { W - 80, H - 140 },
};

void ui_cal_draw(void)
{
    fill(0, 0, W, H, C_BG);
    for (int i = 0; i < 4; i++) {
        int x = k_cal_xy[i][0], y = k_cal_xy[i][1];
        fill(x - 34, y - 34, 68, 68, C_FIELD);
        fill(x - 34, y - 34, 68, 2, C_ORANGE);
        fill(x - 34, y + 32, 68, 2, C_ORANGE);
        char b[4];
        snprintf(b, sizeof b, "%d", i + 1);
        txt(&font_ui, x - font_width(&font_ui, b) / 2, y - 14, b, C_TEXT);
    }
    txt_c(&font_small, 30, "tap 1 2 3 4 in order", C_DIM);
}

void ui_cal_expect(int idx, int *x, int *y)
{
    if (idx < 0) idx = 0;
    if (idx > 3) idx = 3;
    *x = k_cal_xy[idx][0];
    *y = k_cal_xy[idx][1];
}
