/*
 * Display — SH8601 AMOLED over QSPI, 410x502, RGB565.
 *
 * The panel is 432x502 internally and the 410 px window starts at x=22, so
 * every push carries that gap (esp_lcd_panel_set_gap).  Init commands and the
 * QSPI wiring are taken from Waveshare's BSP
 * (bsp/esp32_s3_touch_amoled_2_06/esp32_s3_touch_amoled_2_06.c); the QSPI
 * panel driver is the waveshare/esp_lcd_sh8601 component.
 *
 * Frame pushes go through a small internal-RAM band buffer: the full frame is
 * 411 KB in PSRAM, and QSPI DMA is happier copying from internal memory in
 * 32-line chunks than streaming 411 KB of PSRAM in one transfer.
 *
 * Every 16-bit pixel is byte-swapped on the way out.  Measured on this panel:
 * it latches the two bytes of an RGB565 word in the opposite order, so an
 * orange 0xFD20 arrives as 0x20FD (= blue), pure green 0x07E0 arrives as
 * 0xE007 (= magenta) and grey/white look fine because they are palindromic.
 * Setting the MADCTL BGR bit instead only makes red look right and turns green
 * into magenta, which is how this was pinned down.
 */
#include "board.h"
#include "board_pins.h"
#include "mrrc_cfg.h"

#include <string.h>

#include "esp_log.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_lcd_sh8601.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "disp";

#define BAND_LINES 32
#define BAND_BYTES (LCD_H_RES * BAND_LINES * 2)

static esp_lcd_panel_handle_t    s_panel;
static esp_lcd_panel_io_handle_t s_io;
static uint16_t                 *s_fb;        /* 410x502 RGB565, PSRAM */
static uint16_t                 *s_band[2];    /* ping-pong, internal RAM */
static int                       s_band_cur;

/* Same sequence the BSP sends.  0x2A/0x2B are the panel's own window; 0x51 is
 * brightness (set to 0 first, then to 0xFF after DISPON, as the BSP does). */
static const sh8601_lcd_init_cmd_t s_init_cmds[] = {
    { 0x11, (uint8_t[]){ 0x00 }, 0, 120 },
    { 0xC4, (uint8_t[]){ 0x80 }, 1, 0 },
    { 0x44, (uint8_t[]){ 0x01, 0xD1 }, 2, 0 },
    { 0x35, (uint8_t[]){ 0x00 }, 1, 0 },
    { 0x53, (uint8_t[]){ 0x20 }, 1, 10 },
    { 0x63, (uint8_t[]){ 0xFF }, 1, 10 },
    { 0x51, (uint8_t[]){ 0x00 }, 1, 10 },
    { 0x2A, (uint8_t[]){ 0x00, 0x16, 0x01, 0xAF }, 4, 0 },
    { 0x2B, (uint8_t[]){ 0x00, 0x00, 0x01, 0xF5 }, 4, 0 },
    { 0x29, (uint8_t[]){ 0x00 }, 0, 10 },
    { 0x51, (uint8_t[]){ 0xFF }, 1, 0 },
};

void *board_psram_alloc(size_t bytes)
{
    void *p = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) {
        ESP_LOGW(TAG, "PSRAM alloc %u failed, falling back to internal",
                 (unsigned)bytes);
        p = heap_caps_malloc(bytes, MALLOC_CAP_8BIT);
    }
    return p;
}

uint16_t *board_display_fb(void) { return s_fb; }

void board_display_brightness(int percent)
{
    if (!s_io) return;
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    uint8_t lvl = (uint8_t)(255 * percent / 100);
    esp_lcd_panel_io_tx_param(s_io, 0x51, &lvl, 1);
}

void board_display_flush(int x, int y, int w, int h)
{
    if (!s_panel || !s_fb) return;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > LCD_H_RES) w = LCD_H_RES - x;
    if (y + h > LCD_V_RES) h = LCD_V_RES - y;
    if (w <= 0 || h <= 0) return;

    for (int row = 0; row < h; row += BAND_LINES) {
        int lines = (h - row > BAND_LINES) ? BAND_LINES : (h - row);
        uint16_t *band = s_band[s_band_cur & 1];
        s_band_cur++;
        for (int r = 0; r < lines; r++) {
            const uint16_t *src = s_fb + (y + row + r) * LCD_H_RES + x;
            uint16_t *dst = band + r * w;
            for (int i = 0; i < w; i++) {
                uint16_t v = src[i];
                dst[i] = (uint16_t)((v >> 8) | (v << 8));
            }
        }
        esp_lcd_panel_draw_bitmap(s_panel, x, y + row, x + w, y + row + lines, band);
    }
}

esp_err_t board_display_init(void)
{
    spi_bus_config_t buscfg = SH8601_PANEL_BUS_QSPI_CONFIG(
        PIN_LCD_SCLK, PIN_LCD_D0, PIN_LCD_D1, PIN_LCD_D2, PIN_LCD_D3,
        LCD_H_RES * BAND_LINES * 2);
    ESP_RETURN_ON_ERROR(spi_bus_initialize(LCD_SPI_HOST, &buscfg, SPI_DMA_CH_AUTO),
                        TAG, "qspi bus");

    esp_lcd_panel_io_spi_config_t io_cfg =
        SH8601_PANEL_IO_QSPI_CONFIG(PIN_LCD_CS, NULL, NULL);
    ESP_RETURN_ON_ERROR(
        esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)LCD_SPI_HOST, &io_cfg, &s_io),
        TAG, "panel io");

    sh8601_vendor_config_t vendor = {
        .init_cmds      = s_init_cmds,
        .init_cmds_size = sizeof s_init_cmds / sizeof s_init_cmds[0],
        .flags          = { .use_qspi_interface = 1 },
    };
    esp_lcd_panel_dev_config_t pcfg = {
        .reset_gpio_num = PIN_LCD_RST,
        .rgb_ele_order  = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 16,
        .vendor_config  = &vendor,
    };
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_sh8601(s_io, &pcfg, &s_panel), TAG, "panel");

    ESP_RETURN_ON_ERROR(esp_lcd_panel_reset(s_panel), TAG, "reset");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_init(s_panel), TAG, "init");
    /* 410 px window inside the 432 px panel RAM. */
    ESP_RETURN_ON_ERROR(esp_lcd_panel_set_gap(s_panel, LCD_X_GAP, 0), TAG, "gap");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_disp_on_off(s_panel, true), TAG, "dispon");

    size_t fb_bytes = (size_t)LCD_H_RES * LCD_V_RES * sizeof(uint16_t);
    s_fb = board_psram_alloc(fb_bytes);
    s_band[0] = heap_caps_malloc(BAND_BYTES, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    s_band[1] = heap_caps_malloc(BAND_BYTES, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (!s_fb || !s_band[0] || !s_band[1]) {
        ESP_LOGE(TAG, "no memory (fb=%p band=%p/%p)", s_fb, s_band[0], s_band[1]);
        return ESP_ERR_NO_MEM;
    }
    memset(s_fb, 0, fb_bytes);
    board_display_flush(0, 0, LCD_H_RES, LCD_V_RES);
    board_display_brightness(mrrc_cfg_load()->backlight);

    ESP_LOGI(TAG, "SH8601 QSPI %dx%d up, fb in PSRAM, free heap=%u",
             LCD_H_RES, LCD_V_RES, (unsigned)esp_get_free_heap_size());
    return ESP_OK;
}
