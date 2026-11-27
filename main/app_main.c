/*
 * MRRC board bring-up — Waveshare ESP32-S3-Touch-AMOLED-2.06
 *
 * Boot order matters on this board: the shared I2C bus comes up first (touch,
 * PMIC and both audio codecs sit on it), then display, then audio.  The app
 * then runs a loop that proves each subsystem live on screen:
 *
 *   - display: 410x502 at ~10 fps, full-frame repaint
 *   - touch:   crosshair follows the finger
 *   - audio:   microphone peak meter (and a chirp at boot on the speaker)
 *   - PMIC:    battery %, VBUS and charge state from the AXP2101
 */
#include "board.h"
#include "board_pins.h"
#include "ui.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "driver/i2c_master.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "app";

static i2c_master_bus_handle_t s_i2c;

static esp_err_t i2c_up(void)
{
    i2c_master_bus_config_t cfg = {
        .clk_source        = I2C_CLK_SRC_DEFAULT,
        .i2c_port          = I2C_NUM_0,
        .scl_io_num        = PIN_I2C_SCL,
        .sda_io_num        = PIN_I2C_SDA,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    return i2c_new_master_bus(&cfg, &s_i2c);
}

/* Two-tone chirp so "does the speaker work" needs no audio file. */
static void chirp(void)
{
    static int16_t buf[4800];       /* 100 ms @ 48 kHz */
    for (int tone = 0; tone < 2; tone++) {
        float f = tone ? 880.0f : 440.0f;
        for (int i = 0; i < 4800; i++) {
            buf[i] = (int16_t)(9000.0f * sinf(2.0f * 3.14159265f * f * i / 48000.0f));
        }
        board_spk_write(buf, 4800);
    }
}

void app_main(void)
{
    ESP_LOGI(TAG, "MRRC bring-up · ESP32-S3-Touch-AMOLED-2.06");
    ESP_LOGI(TAG, "flash %s, psram %u KB free",
             CONFIG_ESPTOOLPY_FLASHSIZE,
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));

    ESP_ERROR_CHECK(i2c_up());
    esp_err_t tperr = board_touch_init(s_i2c);
    board_power_init(s_i2c);
    ESP_ERROR_CHECK(board_display_init());
    ui_start();
    if (board_audio_init(s_i2c) == ESP_OK) chirp();
    else ESP_LOGW(TAG, "audio init failed — the rest of the board still works");

    ui_state_t st;
    memset(&st, 0, sizeof st);
    st.battery_pct = -1;
    snprintf(st.touch_name, sizeof st.touch_name, "%s",
             tperr == ESP_OK ? "ready" : "missing");

    int64_t t_start = esp_timer_get_time() / 1000;   /* ms, same unit as now */
    int64_t t_last_info = 0;
    uint32_t frames = 0;
    int16_t mic[320];               /* 20 ms @ 16 kHz */

    while (1) {
        int64_t now = esp_timer_get_time() / 1000;

        touch_point_t p;
        if (board_touch_read(&p)) {
            st.touch_down = true;
            st.tx = p.x;
            st.ty = p.y;
        } else {
            st.touch_down = false;
        }

        size_t got = board_mic_read(mic, 320);
        if (got) {
            int peak = 0;
            for (size_t i = 0; i < got; i++) {
                int a = mic[i] < 0 ? -mic[i] : mic[i];
                if (a > peak) peak = a;
            }
            int pct = peak * 100 / 32768;
            if (pct > 100) pct = 100;
            /* fast attack, slow release, so a click stays visible */
            st.mic_pct = pct > st.mic_pct ? pct : (st.mic_pct * 3 + pct) / 4;
        }

        if (now - t_last_info > 5000) {
            t_last_info = now;
            st.battery_pct = board_power_battery_pct();
            st.vbus = board_power_vbus();
            st.charging = board_power_charging();
            st.heap = esp_get_free_heap_size();
            float dt_s = (float)(now - t_start) / 1000.0f;
            st.fps = dt_s > 0.5f ? (float)frames / dt_s : 0.0f;
            st.frames = frames;
            ESP_LOGI(TAG, "bat=%d%% vbus=%d chg=%d mic=%d%% touch=%d,%d fps=%.1f heap=%u",
                     st.battery_pct, st.vbus, st.charging, st.mic_pct, st.tx, st.ty,
                     st.fps, (unsigned)st.heap);
            t_last_info = now;
        }

        st.frames = frames++;
        ui_render(&st);
        board_display_flush(0, 0, LCD_H_RES, LCD_V_RES);

        vTaskDelay(pdMS_TO_TICKS(100));   /* 10 fps is plenty for bring-up */
    }
}
