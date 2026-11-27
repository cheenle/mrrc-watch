/*
 * Bring-up UI for the AMOLED 2.06: one screen that proves every subsystem.
 *
 *   y   0.. 56   title bar        "MRRC · AMOLED 2.06"
 *   y  60..300   touch pad        finger position is drawn as a crosshair
 *   y 310..380   audio level      microphone RMS bar (16 kHz capture)
 *   y 390..470   info block       battery %, VBUS, charging, frame counter
 *   y 480..501   footer           touch controller + free heap
 *
 * No LVGL: a hand-drawn RGB565 framebuffer is what the MRRC terminal needs
 * anyway, and it keeps the bring-up image ~1 MB.
 */
#include "board.h"
#include "board_pins.h"
#include "ui.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "ui";

#define W LCD_H_RES
#define H LCD_V_RES

#define C_BG     0x0000
#define C_PANEL  0x18E3
#define C_ORANGE 0xFD20
#define C_TEXT   0xFFFF
#define C_DIM    0x8410
#define C_GREEN  0x07E0
#define C_RED    0xF800
#define C_BLUE   0x3C1E

#include "ui_font.h"

static uint16_t *s_fb;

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

static void txt(int x, int y, const char *s, uint16_t c)
{
    font_draw(&font_ui, s_fb, W, H, x, y, s, c);
}

static void frame(int x, int y, int w, int h, uint16_t c)
{
    fill(x, y, w, 2, c);
    fill(x, y + h - 2, w, 2, c);
    fill(x, y, 2, h, c);
    fill(x + w - 2, y, 2, h, c);
}

void ui_render(const ui_state_t *st)
{
    if (!s_fb) return;

    fill(0, 0, W, H, C_BG);

    /* title bar */
    fill(0, 0, W, 56, C_PANEL);
    fill(0, 54, W, 2, C_ORANGE);
    txt(16, 16, "MRRC · AMOLED 2.06", C_TEXT);

    /* touch pad */
    frame(8, 60, W - 16, 240, C_PANEL);
    txt(20, 70, "TOUCH", C_DIM);
    if (st->touch_down) {
        int cx = st->tx, cy = st->ty + 60;
        fill(cx - 24, cy - 1, 48, 2, C_ORANGE);
        fill(cx - 1, cy - 24, 2, 48, C_ORANGE);
        char b[48];
        snprintf(b, sizeof b, "%d , %d", st->tx, st->ty);
        txt(20, 268, b, C_TEXT);
    } else {
        txt(20, 268, "no contact", C_DIM);
    }

    /* audio level */
    char b[48];
    snprintf(b, sizeof b, "MIC %d%%", st->mic_pct);
    txt(20, 312, b, C_TEXT);
    fill(20, 340, W - 40, 24, C_PANEL);
    int lw = (W - 44) * st->mic_pct / 100;
    if (lw > 0) fill(22, 342, lw, 20, st->mic_pct > 85 ? C_RED : C_GREEN);

    /* info block */
    fill(0, 390, W, 80, C_BG);
    snprintf(b, sizeof b, "BAT %d%%", st->battery_pct);
    txt(20, 396, b, st->battery_pct < 20 ? C_RED : C_TEXT);
    snprintf(b, sizeof b, "VBUS %s  CHG %s", st->vbus ? "on" : "off",
             st->charging ? "yes" : "no");
    txt(20, 420, b, st->charging ? C_GREEN : C_DIM);
    snprintf(b, sizeof b, "frames %u   disp %.1f fps", (unsigned)st->frames, st->fps);
    txt(20, 444, b, C_DIM);

    /* footer */
    fill(0, H - 22, W, 22, C_PANEL);
    snprintf(b, sizeof b, "touch: %s", st->touch_name);
    txt(10, H - 19, b, C_DIM);
    snprintf(b, sizeof b, "heap %uk", (unsigned)(st->heap / 1024));
    txt(W - 10 - font_width(&font_ui, b), H - 19, b, C_BLUE);
}

void ui_start(void)
{
    s_fb = board_display_fb();
    if (!s_fb) {
        ESP_LOGE(TAG, "no framebuffer");
        return;
    }
    ESP_LOGI(TAG, "UI up: %dx%d", W, H);
}
