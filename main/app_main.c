/*
 * MRRC terminal — Waveshare ESP32-S3-Touch-AMOLED-2.06
 *
 * Boot order: shared I2C first (touch, PMIC, IMU, RTC all sit on it), then
 * display, then audio.  The UI uses the live /WSterminal state and spectrum;
 * demo_spectrum.c is used only until the first real spectrum frame arrives.
 *
 * Touch, microphone, IMU and RTC are all live and logged, so the panel, the
 * audio path and the sensors stay verified while the UI work continues.
 */
#include "board.h"
#include "board_pins.h"
#include "mrrc_audio.h"
#include "mrrc_cfg.h"
#include "board_input.h"
#include "driver/gpio.h"
#include "mrrc_net.h"
#include "web_config.h"
#include "ui.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "app";

/* SS05 index -> span in Hz, same table as the Passport. */
static const int32_t k_span_hz[10] = {
    1000, 2000, 5000, 10000, 20000, 50000, 100000, 200000, 500000, 1000000
};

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

static void i2c_scan_log(void)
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

/* Two-tone chirp so the speaker path needs no audio file. */
static void chirp(void)
{
    static int16_t buf[1600];       /* 100 ms @ 16 kHz */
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
    ESP_LOGI(TAG, "MRRC terminal · ESP32-S3-Touch-AMOLED-2.06");
    ESP_LOGI(TAG, "flash %s, psram %u KB free", CONFIG_ESPTOOLPY_FLASHSIZE,
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));

    ESP_ERROR_CHECK(i2c_up());
    esp_err_t tperr = board_touch_init(s_i2c);
    board_power_init(s_i2c);
    bool imu_ok = board_imu_init(s_i2c) == ESP_OK;
    bool rtc_ok = board_rtc_init(s_i2c) == ESP_OK;

    ESP_ERROR_CHECK(board_display_init());
    ui_start();
    if (board_audio_init(s_i2c) == ESP_OK) chirp();
    else ESP_LOGW(TAG, "audio init failed");

    ESP_LOGI(TAG, "touch=%s imu=%d rtc=%d", tperr == ESP_OK ? "ok" : "missing",
             imu_ok, rtc_ok);

    board_input_init();
    mrrc_audio_start();
    /* Wi-Fi + the single /WSterminal socket (protocol from the Passport). */
    mrrc_net_start();

    /* The console re-enumerates over USB, so replay the diagnostics once. */
    vTaskDelay(pdMS_TO_TICKS(6000));
    ESP_LOGI(TAG, "--- recap ---");
    board_power_dump();
    i2c_scan_log();

#ifdef CONFIG_MRRC_TOUCH_CAL
    /* Calibration: draw the four targets, log every press against the expected
     * point, and do nothing else.  Read the ratios off the log and then either
     * fix the driver's swap/mirror flags or correct here. */
    ui_cal_draw();
    board_display_flush(0, 0, LCD_H_RES, LCD_V_RES);
    ESP_LOGW(TAG, "TOUCH CALIBRATION: tap targets 1..4 in order");
    int cal_idx = 0;
    static bool cal_was_down;
    while (1) {
        touch_point_t p;
        const bool down = board_touch_read(&p);
        if (down && !cal_was_down) {
            int ex, ey;
            ui_cal_expect(cal_idx, &ex, &ey);
            ESP_LOGW(TAG, "cal %d: expected %d,%d  got %u,%u  (dx %+d dy %+d)",
                     cal_idx + 1, ex, ey, p.x, p.y, (int)p.x - ex, (int)p.y - ey);
            cal_idx = (cal_idx + 1) & 3;
        }
        cal_was_down = down;
        /* Prove the INT line itself is alive: without this a "no taps" report
         * cannot be told apart from "the controller never asserts INT". */
        static int64_t t_int;
        if (esp_timer_get_time() / 1000 - t_int > 1000) {
            t_int = esp_timer_get_time() / 1000;
            ESP_LOGI(TAG, "cal poll: INT=%d", gpio_get_level(PIN_TP_INT));
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
#endif

    ui_state_t st;
    memset(&st, 0, sizeof st);
    st.battery_pct = -1;

    /* Last snapshot from the link layer; also read by the gesture code (span). */
    static mrrc_state_t radio;

    /* Watch panel: drop the backlight after 20 s without a touch and restore it
     * on the next one.  AMOLED power is dominated by lit pixels, so this is the
     * single biggest saving when the terminal is just sitting on a frequency. */
    #define DIM_AFTER_MS 20000
    int64_t t_last_touch = esp_timer_get_time() / 1000;
    bool dimmed = false;

    int64_t t_start = esp_timer_get_time() / 1000;
    int64_t t_tx_start = t_start;
    bool ptt_on = false;
    bool vol_mode = false;

    /* ── touch tuning ────────────────────────────────────────────────
     * Drag horizontally across the scope/waterfall to tune.  One step is
     * TUNE_PX_PER_KHZ pixels and one step is 1 kHz, so the frequency always
     * lands on a whole kHz (the operator asked for integers, and a scope drag
     * that leaves 7314.37 kHz on the VFO is useless).
     *
     * The display follows the finger locally and the server is told at most
     * every TUNE_SEND_MS, plus once on release: a 10 Hz stream of `set freq`
     * messages would queue behind the audio uplink and feel laggy, and the
     * final message guarantees the VFO ends where the finger left it. */
    /* Tuning granularity.  The gesture keeps its 4 px per step, but a step is
     * whatever the operator selected by tapping the scale row: 1 kHz for casual
     * tuning, 100 Hz for fine work, 10 kHz for band hopping. */
    int32_t tune_step = 1000;
    #define TUNE_PX_PER_KHZ 4
    #define TUNE_SEND_MS    120
    #define LOCK_PX         14       /* movement before the axis is decided */
    #define LONGPRESS_MS    700
    /* Gesture state for the scope block.  Axis lock: a finger on glass wanders a
     * few pixels, so nothing is decided until it has travelled LOCK_PX; after
     * that the dominant axis owns the gesture and the other one is ignored, so a
     * tuning drag can never change the volume by accident. */
    enum { G_IDLE, G_PENDING, G_TUNE, G_VOL } gstate = G_IDLE;
    int16_t gx0 = 0, gy0 = 0;
    int32_t tune_base = 0, tune_now = 0;
    int64_t g_down_ms = 0, tune_last_send = 0;
    int vol_base = 60;
    int64_t t_last_log = t_start;
    int64_t t_last_info = 0;
    uint32_t frames = 0;
    int16_t mic[320];
    int mic_peak = 0;
    board_rtc_t rt = { 0 };
    int touch_reads = 0, touch_hits = 0;

    while (1) {
        int64_t now = esp_timer_get_time() / 1000;

        /* ── sensors ─────────────────────────────────────────────── */
        if (tperr == ESP_OK) {
            touch_point_t p;
            touch_reads++;
            const bool down = board_touch_read(&p);
            if (down) {
                touch_hits++;
                t_last_touch = now;
                if (dimmed) {
                    const int brightness = mrrc_cfg_load()->backlight;
                    board_display_brightness(brightness);
                    dimmed = false;
                    ESP_LOGI(TAG, "backlight -> %d%% (touch)", brightness);
                }
            }

            static bool was_down;
            if (down && !was_down) {
                ESP_LOGI(TAG, "press %u,%u | badge=%d chip=%d scope=%d menu=%d",
                         p.x, p.y, ui_badge_hit(p.x, p.y), ui_chip_mode_hit(p.x, p.y),
                         ui_hit_scope(p.x, p.y), ui_mode_menu_hit(p.x, p.y));
            }
            was_down = down;

            if (down && gstate == G_IDLE) {
                /* Tap targets first: a tap must never start a gesture. */
                const int row = ui_mode_menu_hit(p.x, p.y);
                if (ui_chan_menu_open()) {
                    if (row >= 0) {
                        ESP_LOGI(TAG, "tap: channel row %d", row);
                        mrrc_net_recall_channel(row);
                        ui_chan_menu(false);
                    } else if (!ui_chip_chan_hit(p.x, p.y)) {
                        ui_chan_menu(false);
                    }
                } else if (ui_mode_menu_open()) {
                    if (row >= 0) {
                        ESP_LOGI(TAG, "tap: mode row %d (%s)", row, ui_mode_name(row));
                        mrrc_net_set_mode(ui_mode_name(row));
                        ui_mode_menu(false);
                    } else if (!ui_badge_hit(p.x, p.y)) {
                        ui_mode_menu(false);        /* tap outside closes */
                    }
                } else if (ui_badge_hit(p.x, p.y)) {
                    ui_mode_menu(true);
                    ESP_LOGI(TAG, "tap: mode menu at %u,%u", p.x, p.y);
                } else if (ui_chip_mode_hit(p.x, p.y)) {
                    vol_mode = !vol_mode;
                    ESP_LOGI(TAG, "tap: knob mode -> %s", vol_mode ? "VOL" : "FREQ");
                } else if (ui_chip_chan_hit(p.x, p.y)) {
                    ui_chan_menu(true);
                    ESP_LOGI(TAG, "tap: channel list");
                } else if (ui_scale_hit(p.x, p.y)) {
                    tune_step = (tune_step == 1000) ? 100
                              : (tune_step == 100)  ? 10000 : 1000;
                    ESP_LOGI(TAG, "tap: step -> %ld Hz", (long)tune_step);
                } else {
                    ESP_LOGI(TAG, "tap: miss at %u,%u", p.x, p.y);
                }
                if (gstate == G_IDLE && ui_hit_scope(p.x, p.y)) {
                    gstate = G_PENDING;
                    gx0 = (int16_t)p.x; gy0 = (int16_t)p.y;
                    g_down_ms = now;
                    tune_base = tune_now = st.freq_hz;
                    vol_base = board_audio_volume();
                }
            } else if (down && gstate == G_PENDING) {
                const int dx = p.x - gx0, dy = p.y - gy0;
                const int adx = dx < 0 ? -dx : dx, ady = dy < 0 ? -dy : dy;
                if (adx >= LOCK_PX || ady >= LOCK_PX) {
                    gstate = (adx >= ady) ? G_TUNE : G_VOL;
                } else if (now - g_down_ms >= LONGPRESS_MS) {
                    /* Still finger: cycle the span.  The server owns the ladder,
                     * so send the next index and let the echo redraw the axis. */
                    static const int k_ladder[] = { 5, 6, 7, 8, 9 };
                    int cur = radio.scope_span, next = k_ladder[1];
                    for (size_t i = 0; i < sizeof k_ladder / sizeof k_ladder[0]; i++) {
                        if (k_ladder[i] == cur) {
                            next = k_ladder[(i + 1) % (sizeof k_ladder / sizeof k_ladder[0])];
                            break;
                        }
                    }
                    mrrc_net_set_span(next);
                    ui_toast("SPAN");
                    gstate = G_IDLE;
                }
            } else if (down && gstate == G_TUNE) {
                int32_t steps = (int32_t)(p.x - gx0) / TUNE_PX_PER_KHZ;
                int32_t want = ((tune_base / tune_step) + steps) * tune_step;
                if (want < 100000) want = 100000;
                if (want > 54000000) want = 54000000;
                tune_now = want;
                if (now - tune_last_send >= TUNE_SEND_MS) {
                    tune_last_send = now;
                    mrrc_net_set_freq(tune_now);
                }
            } else if (down && gstate == G_VOL) {
                /* 300 px of travel spans the whole range: on a 410 px panel the
                 * scope block is ~250 px tall, so this is a reachable drag. */
                int pct = vol_base - (p.y - gy0) * 100 / 300;
                if (pct < 0) pct = 0;
                if (pct > 100) pct = 100;
                board_audio_set_volume(pct);
                ui_volume_badge(pct);
            } else if (!down && gstate != G_IDLE) {
                if (gstate == G_TUNE) {
                    mrrc_net_set_freq(tune_now);    /* final value, always sent */
                    ESP_LOGI(TAG, "tune -> %ld Hz", (long)tune_now);
                } else if (gstate == G_VOL) {
                    ESP_LOGI(TAG, "volume -> %d%%", board_audio_volume());
                }
                gstate = G_IDLE;
            }
        }
        if (imu_ok) {
            board_imu_t imu;
            if (board_imu_read(&imu) == ESP_OK) {
                st.ax = imu.ax; st.ay = imu.ay; st.az = imu.az;
            }
        }
        if (!mrrc_audio_tx_active()) {
            size_t got = board_mic_read(mic, 320);
            if (got) {
                int peak = 0;
                for (size_t i = 0; i < got; i++) {
                    int a = mic[i] < 0 ? -mic[i] : mic[i];
                    if (a > peak) peak = a;
                }
                mic_peak = peak > mic_peak ? peak : (mic_peak * 3 + peak) / 4;
            }
        }

        if (now - t_last_info > 1000) {
            t_last_info = now;
            st.battery_pct = board_power_battery_pct();
            st.charging = board_power_charging();
            if (rtc_ok && board_rtc_get(&rt) == ESP_OK) {
                st.rtc_hour = rt.hour;
                st.rtc_min = rt.min;
                st.clock_sec = (uint32_t)rt.hour * 3600 + rt.min * 60 + rt.sec;
            }
            float dt = (float)(now - t_start) / 1000.0f;
            st.fps = dt > 0.5f ? (float)frames / dt : 0.0f;
        }

        /* ── live state from the link ─────────────────────────────── */
        static bool have_live_spec;
        mrrc_net_snapshot(&radio, st.spec, &st.spec_seq, &st.link_up);
        st.rssi = mrrc_net_rssi();
        if (st.spec_seq) have_live_spec = true;
        if (!have_live_spec) {
            /* Keep the panel alive only until the first real spectrum arrives. */
            demo_spectrum(st.spec, MRRC_BINS, frames);
            st.spec_seq = frames;
        }

        static int32_t freq_prev;
        static uint32_t freq_changes;
        st.freq_hz = (gstate == G_TUNE) ? tune_now
                            : (radio.freq_hz ? radio.freq_hz : 7079510);
        if (st.freq_hz != freq_prev) { freq_prev = st.freq_hz; freq_changes++; }
        if (gstate != G_TUNE && tune_now && radio.freq_hz == tune_now) tune_now = 0;
        st.vfo = radio.vfo ? radio.vfo : 'A';
        snprintf(st.mode_name, sizeof st.mode_name, "%.7s",
                 radio.mode_name[0] ? radio.mode_name : "---");
        snprintf(st.s_unit, sizeof st.s_unit, "%.11s", radio.s_unit);
        st.s_meter = radio.s_meter;
        st.filter_hz = radio.filter_hz;
        st.af_gain = radio.af_gain;
        st.tx_status = radio.tx_status;
        st.swr = radio.swr > 0 ? radio.swr : 1.0f;
        st.power_w = (int)(radio.power_w + 0.5f);
        st.pwr_w = radio.power_w;
        st.span_hz = k_span_hz[radio.scope_span >= 0 && radio.scope_span <= 9
                               ? radio.scope_span : 6];
        st.volume_pct = board_audio_volume();
        st.ui_mode_vol = vol_mode;
        st.tune_step_hz = tune_step;
        st.id_amps = radio.id_amps;
        st.vd_volts = radio.vd_volts;
        st.alc = radio.alc_pct;

        /* ── memory channels: label list + "which one am I on" ────────── */
        {
            static const char *labels[8];
            /* Pointers, one per row.  This used to be a char[8][16] cast to
             * const char **, which made the UI read the first 16 bytes of the
             * array as a pointer and dereference it — a guaranteed
             * LoadProhibited, i.e. a reboot loop, on the frame after the
             * channel list arrived. */
            static const char *subs[8];
            static char labelbuf[8][20];
            static char subbuf[8][16];
            const mrrc_chan_t *ch;
            int n = mrrc_net_channels(&ch);
            const char *current = NULL;
            for (int i = 0; i < n && i < 8; i++) {
                snprintf(labelbuf[i], sizeof labelbuf[i], "%.19s",
                         ch[i].label[0] ? ch[i].label : "CH");
                /* Two steps: one long format string here trips
                 * -Werror=format-truncation for a region it cannot bound. */
                snprintf(subbuf[i], sizeof subbuf[i], "%ld", (long)(ch[i].freq_hz / 1000));
                size_t used = strlen(subbuf[i]);
                if (used + 1 < sizeof subbuf[i]) {
                    snprintf(subbuf[i] + used, sizeof subbuf[i] - used, " %.7s", ch[i].mode);
                }
                labels[i] = labelbuf[i];
                subs[i] = subbuf[i];
                /* the channel we are sitting on: within 1 kHz */
                int32_t d = radio.freq_hz - ch[i].freq_hz;
                if (d < 0) d = -d;
                if (d <= 1000) current = labelbuf[i];
            }
            ui_channels_set(labels, subs, n, current);
        }
        st.step_hz = 1000;
        st.tx_secs = radio.tx_status ? (int)((now - t_tx_start) / 1000) : 0;
        frames++;

#ifdef CONFIG_MRRC_PTT_SELFTEST
        /* Bench self-test: key for 3 s, once, 25 s in.  This exists because the
         * first transmit attempt took the firmware down (TX frame buffer was
         * 318 bytes too small) and a button press cannot be scripted. */
        {
            static int stage;
            if (stage == 0 && now > 25000) {
                ESP_LOGW(TAG, "SELFTEST: PTT on");
                if (st.link_up && mrrc_net_set_ptt(true) && mrrc_audio_tx_start()) {
                    stage = 1;
                    ptt_on = true;
                    t_tx_start = now;
                } else {
                    stage = 2;
                    mrrc_audio_tx_stop();
                    mrrc_net_set_ptt(false);
                    ESP_LOGE(TAG, "SELFTEST: could not start TX");
                }
            } else if (stage == 1 && now - t_tx_start > 3000) {
                stage = 2;
                ESP_LOGW(TAG, "SELFTEST: PTT off");
                mrrc_audio_tx_stop();
                mrrc_net_set_ptt(false);
                ptt_on = false;
            }
        }
#endif

        /* A dropped link or an exited uplink task ends the transmission.  The
         * operator must release and press PTT again after recovery, rather than
         * talking into a dead uplink or keying the radio automatically. */
        if (ptt_on && (!st.link_up || !mrrc_audio_tx_active())) {
            ESP_LOGW(TAG, "TX stopped: %s", !st.link_up ? "link lost" : "uplink stopped");
            mrrc_audio_tx_stop();
            mrrc_net_set_ptt(false);
            ptt_on = false;
            ui_toast("TX STOPPED");
        }

        /* ── keys: BOOT long = PTT, PWR click = FREQ/VOL ─────────── */
        input_event_t ev;
        while ((ev = board_input_get_event()) != INPUT_NONE) {
            switch (ev) {
            case INPUT_BOOT_LONG:
                if (!ptt_on && st.link_up) {
                    if (mrrc_net_set_ptt(true) && mrrc_audio_tx_start()) {
                        ptt_on = true;
                        t_tx_start = now;
                    } else {
                        mrrc_audio_tx_stop();
                        mrrc_net_set_ptt(false);
                        ui_toast("TX START FAILED");
                        ESP_LOGE(TAG, "could not start PTT/audio");
                    }
                }
                break;
            case INPUT_BOOT_RELEASE:
                if (ptt_on) {
                    mrrc_audio_tx_stop();
                    mrrc_net_set_ptt(false);
                    ptt_on = false;
                }
                break;
            case INPUT_PWR_CLICK:
                vol_mode = !vol_mode;
                break;
            case INPUT_PWR_HOLD:
                if (ptt_on) {
                    mrrc_audio_tx_stop();
                    mrrc_net_set_ptt(false);
                    ptt_on = false;
                }
                /* Tell the operator, draw it, then cut the rails.  Without the
                 * repaint the panel would freeze mid-frame and look like a
                 * crash rather than a shutdown. */
                ESP_LOGW(TAG, "PWR held 2 s -> shutting down");
                ui_toast("POWER OFF");
                ui_render(&st, NULL, NULL, NULL, NULL);
                board_display_flush(0, 0, LCD_H_RES, LCD_V_RES);
                vTaskDelay(pdMS_TO_TICKS(400));
                board_power_off();
                vTaskDelay(pdMS_TO_TICKS(1500));
                esp_restart();      /* if the PMIC refused, reboot instead */
                break;
            default:
                break;
            }
        }
        if (ptt_on && now - t_tx_start > 180000) {     /* failsafe */
            ESP_LOGW(TAG, "PTT failsafe");
            mrrc_audio_tx_stop();
            mrrc_net_set_ptt(false);
            ptt_on = false;
        }
        st.tx_status = ptt_on ? 1 : radio.tx_status;

        int dx, dy, dw, dh;
        if (ui_render(&st, &dx, &dy, &dw, &dh)) {
            board_display_flush(dx, dy, dw, dh);
        }

        /* While keyed, print the TX chain numbers once a second: this is the only
         * view of what the microphone actually contributes to the uplink. */
        if (ptt_on) {
            static int64_t t_diag;
            if (now - t_diag > 1000) {
                t_diag = now;
                uint32_t f, clip;
                int32_t pk, rms, dc, pkl, pkr;
                mrrc_audio_diag(&f, &pk, &rms, &dc, &clip, &pkl, &pkr);
                ESP_LOGI(TAG, "TX audio: frames=%u peak=%ld (%.0f dBFS) rms=%ld "
                         "dc=%ld clip=%u | L=%ld R=%ld",
                         (unsigned)f, (long)pk,
                         20.0f * log10f((float)(pk > 0 ? pk : 1) / 32768.0f),
                         (long)rms, (long)dc, (unsigned)clip, (long)pkl, (long)pkr);
                mrrc_audio_diag_reset();
            }
        }

        if (now - t_last_log > 5000) {
            t_last_log = now;
            uint32_t play_n, tx_n, under_n, drop_n;
            size_t queued;
            mrrc_audio_stats(&play_n, &tx_n, &under_n, &drop_n, &queued);
            uint32_t spec_ok, spec_short, spec_len;
            mrrc_net_ws_stats(&spec_ok, &spec_short, &spec_len);
            ESP_LOGI(TAG, "play=%u tx=%u under=%u q=%u | link=%d rssi=%d rx_audio=%u "
                     "spec=%lu/%u(len %u) rx=%u wsdrops=%u upfail=%u freq=%ld(%u chg) %s S%d "
                     "span=%ldk bat=%d%% chg=%d mic=%d (%.0f dBFS) imu=%d %+d,%+d,%+d mg "
                     "rtc=%02u:%02u touch %d/%d fps=%.1f heap=%u",
                     (unsigned)play_n, (unsigned)tx_n, (unsigned)under_n,
                     (unsigned)queued,
                     st.link_up, st.rssi, (unsigned)mrrc_net_audio_frames(),
                     (unsigned long)st.spec_seq, (unsigned)spec_ok, (unsigned)spec_len,
                     (unsigned)mrrc_net_audio_frames(), (unsigned)mrrc_net_ws_drops(),
                     (unsigned)mrrc_net_send_fail(),
                     (long)st.freq_hz, (unsigned)freq_changes, st.mode_name,
                     st.s_meter, (long)(st.span_hz / 1000),
                     st.battery_pct, st.charging, mic_peak,
                     20.0f * log10f((float)(mic_peak > 0 ? mic_peak : 1) / 32768.0f),
                     imu_ok, (int)st.ax, (int)st.ay, (int)st.az, st.rtc_hour, st.rtc_min,
                     touch_hits, touch_reads, st.fps, (unsigned)esp_get_free_heap_size());
            {
                extern uint32_t s_n_text, s_n_audio, s_n_spec, s_n_bytes;
                static uint32_t lt, la, ls_, lb;
                ESP_LOGI(TAG, "ws/s: text=%u audio=%u spec=%u bytes=%u",
                         (unsigned)(s_n_text - lt), (unsigned)(s_n_audio - la),
                         (unsigned)(s_n_spec - ls_), (unsigned)(s_n_bytes - lb));
                lt = s_n_text; la = s_n_audio; ls_ = s_n_spec; lb = s_n_bytes;
            }
            {
                uint32_t trims, inserts, rebuf, wr_max;
                size_t hi, used_max;
                mrrc_audio_profile(&trims, &inserts, &rebuf, &wr_max, &hi, &used_max);
                ESP_LOGI(TAG, "jb: trim=%u ins=%u rebuf=%u wr=%uus hi=%u usedmax=%u",
                         (unsigned)trims, (unsigned)inserts, (unsigned)rebuf,
                         (unsigned)wr_max, (unsigned)hi, (unsigned)used_max);
            }
            ESP_LOGI(TAG, "web=%d err=%d", (int)web_config_running(),
                     web_config_last_err());
            ESP_LOGI(TAG, "heap=%u min=%u internal=%u", (unsigned)esp_get_free_heap_size(),
                     (unsigned)esp_get_minimum_free_heap_size(),
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
        }

        if (!dimmed && !ptt_on && now - t_last_touch > DIM_AFTER_MS) {
            board_display_brightness(25);
            dimmed = true;
            ESP_LOGI(TAG, "backlight -> 25%% (idle %d s)", DIM_AFTER_MS / 1000);
        }

        vTaskDelay(pdMS_TO_TICKS(80));   /* ~12 fps scope cadence */
    }
}
