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
    static int16_t buf[1600];       /* 100 ms @ 16 kHz, same as the I2S bus */
    for (int tone = 0; tone < 2; tone++) {
        float f = tone ? 880.0f : 440.0f;
        for (int i = 0; i < 1600; i++) {
            buf[i] = (int16_t)(9000.0f * sinf(2.0f * 3.14159265f * f * i / 16000.0f));
        }
        board_spk_write(buf, 1600);
    }
}

void app_main(void)
{
    ESP_LOGI(TAG, "MRRC bring-up · ESP32-S3-Touch-AMOLED-2.06");
    ESP_LOGI(TAG, "flash %s, psram %u KB free",
             CONFIG_ESPTOOLPY_FLASHSIZE,
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));

    ESP_ERROR_CHECK(i2c_up());

    /* One bus scan at boot: the pin table claims touch + PMIC + IMU + RTC +
     * both codecs share GPIO14/15, and "which of them actually answers" is the
     * fastest way to tell a missing part from a wrong address. */
    {
        char found[128] = { 0 };
        for (uint8_t a = 0x08; a < 0x78; a++) {
            if (i2c_master_probe(s_i2c, a, 20) == ESP_OK) {
                size_t n = strlen(found);
                snprintf(found + n, sizeof found - n, " 0x%02x", a);
            }
        }
        ESP_LOGI(TAG, "I2C devices:%s", found[0] ? found : " (none)");
    }
    esp_err_t tperr = board_touch_init(s_i2c);
    board_power_init(s_i2c);
    esp_err_t imuerr = board_imu_init(s_i2c);
    esp_err_t rtcok  = board_rtc_init(s_i2c);
    ESP_ERROR_CHECK(board_display_init());
    ui_start();
    if (board_audio_init(s_i2c) == ESP_OK) chirp();
    else ESP_LOGW(TAG, "audio init failed — the rest of the board still works");

    /* A console attached over USB-Serial-JTAG misses the first seconds of boot
     * (the port re-enumerates), so the diagnostics are replayed once at 6 s. */
    vTaskDelay(pdMS_TO_TICKS(6000));
    ESP_LOGI(TAG, "--- recap ---");
    board_power_dump();
    {
        char found[128] = { 0 };
        for (uint8_t a = 0x08; a < 0x78; a++) {
            if (i2c_master_probe(s_i2c, a, 20) == ESP_OK) {
                size_t n = strlen(found);
                snprintf(found + n, sizeof found - n, " 0x%02x", a);
            }
        }
        ESP_LOGI(TAG, "I2C devices:%s", found[0] ? found : " (none)");
    }

    ui_state_t st;
    memset(&st, 0, sizeof st);
    st.battery_pct = -1;
    snprintf(st.touch_name, sizeof st.touch_name, "%s",
             tperr == ESP_OK ? "ready" : "missing");
    st.imu_ok = (imuerr == ESP_OK);
    st.rtc_ok = (rtcok == ESP_OK);

    /* The PCF85063 keeps the date across reboots, but this board's RTC does not
     * appear to advance on its own (see the rtc-a/rtc-b line below), so the UI
     * clock is driven by esp_timer and only *seeded* from the RTC. */
    int32_t sw_sec_of_day = 12 * 3600;
    bool sw_clock = false;
    {
        board_rtc_t rt;
        if (board_rtc_get(&rt) == ESP_OK) {
            sw_sec_of_day = rt.hour * 3600 + rt.min * 60 + rt.sec;
            sw_clock = rt.year >= 2024;
            vTaskDelay(pdMS_TO_TICKS(2100));
            board_rtc_t rt2;
            if (board_rtc_get(&rt2) == ESP_OK) {
                int32_t a = rt.hour * 3600 + rt.min * 60 + rt.sec;
                int32_t b = rt2.hour * 3600 + rt2.min * 60 + rt2.sec;
                ESP_LOGI(TAG, "rtc-a %02u:%02u:%02u  rtc-b %02u:%02u:%02u  (%s)",
                         rt.hour, rt.min, rt.sec, rt2.hour, rt2.min, rt2.sec,
                         a == b ? "NOT ticking, using the software clock"
                                : "ticking");
            }
        }
    }
    int64_t sw_base_ms = esp_timer_get_time() / 1000;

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
        static uint32_t mic_zero, mic_total;
        static int last_peak;
        if (!got) mic_zero++;
        mic_total++;
        if (got) {
            int peak = 0;
            for (size_t i = 0; i < got; i++) {
                int a = mic[i] < 0 ? -mic[i] : mic[i];
                if (a > peak) peak = a;
            }
            /* This board's analog mics sit around -60 dBFS for speech (peak of
             * ~35 counts out of 32768), so a full-scale meter would always read
             * 0 %.  Scale to 1000 counts instead and keep the dB in the log. */
            int pct = peak * 100 / 1000;
            if (pct > 100) pct = 100;
            /* fast attack, slow release, so a click stays visible */
            last_peak = peak;
            st.mic_pct = pct > st.mic_pct ? pct : (st.mic_pct * 3 + pct) / 4;
        }

        if (st.imu_ok) {
            board_imu_t imu;
            if (board_imu_read(&imu) == ESP_OK) {
                st.ax = imu.ax; st.ay = imu.ay; st.az = imu.az;
            } else {
                st.imu_ok = false;      /* one NACK is enough: stop polling */
            }
        }

        if (now - t_last_info > 5000) {
            t_last_info = now;
            st.battery_pct = board_power_battery_pct();
            st.vbus = board_power_vbus();
            st.charging = board_power_charging();
            st.heap = esp_get_free_heap_size();
            board_rtc_t rt;
            if (board_rtc_get(&rt) == ESP_OK) {
                st.rtc = rt;                 /* PCF85063 ticks: measured 2 s/2 s */
                st.rtc_ok = true;
            } else {
                int32_t secs = sw_sec_of_day + (int32_t)((now - sw_base_ms) / 1000);
                secs %= 86400;
                st.rtc.hour = (uint8_t)(secs / 3600);
                st.rtc.min = (uint8_t)((secs / 60) % 60);
                st.rtc.sec = (uint8_t)(secs % 60);
                st.rtc_ok = sw_clock;
            }
            float dt_s = (float)(now - t_start) / 1000.0f;
            st.fps = dt_s > 0.5f ? (float)frames / dt_s : 0.0f;
            st.frames = frames;
            ESP_LOGI(TAG, "bat=%d%% vbus=%d chg=%d mic=%d%% touch=%d,%d fps=%.1f "
                     "imu=%d rtc=%02u:%02u heap=%u",
                     st.battery_pct, st.vbus, st.charging, st.mic_pct, st.tx, st.ty,
                     st.fps, st.imu_ok, st.rtc.hour, st.rtc.min,
                     (unsigned)st.heap);
            ESP_LOGI(TAG, "mic: %u/%u empty, peak %d (%.0f dBFS) | L=%d R=%d",
                     (unsigned)mic_zero, (unsigned)mic_total, last_peak,
                     20.0f * log10f((float)(last_peak > 0 ? last_peak : 1) / 32768.0f),
                     s_peak_l, s_peak_r);
            mic_zero = mic_total = 0;
            t_last_info = now;
        }

        st.frames = frames++;
        int dx, dy, dw, dh;
        if (ui_render(&st, &dx, &dy, &dw, &dh)) {
            board_display_flush(dx, dy, dw, dh);
        }

        vTaskDelay(pdMS_TO_TICKS(20));    /* the flush, not the sleep, is the limit */
    }
}
