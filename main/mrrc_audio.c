/*
 * Audio — 16 kHz Int16 PCM both ways, ES8311 out / ES7210 in.
 *
 * The framing is the terminal protocol from the MRRC-Passport source
 * (main/mrrc_audio.c / mrrc_tx.c):
 *
 *   downlink  [0x00][codec tag][payload]   tag 0x02 = 16 kHz Int16 PCM
 *                                          (the channel byte is stripped by
 *                                          mrrc_net before we see it)
 *   uplink    [0x01][0x02][pcm 320 samples]  = 642 B per 20 ms
 *
 * Transmission is half duplex: the radio is not receiving while it transmits, so
 * downlink audio is dropped (not queued) while keyed and any backlog is flushed
 * when the key goes down.
 *
 * ── RX jitter buffer ───────────────────────────────────────────────
 * This is the Passport's measured design, ported 1:1 (main/mrrc_audio.c there).
 * The earlier 256 KB / 8 s raw-byte ring here was wrong in every way the
 * Passport documents:
 *
 *   * a raw-byte ring drops arbitrary *bytes* when full, so the player reads a
 *     frame whose head was trimmed off — a click/pop, and the frame boundary is
 *     lost for the next read too;
 *   * an 8 s ring means 8 s of latency before the operator hears anything, and
 *     once full it can only corrupt (no high-water trim, no adaptive ceiling).
 *
 * The Passport instead uses a 16 KB (0.51 s) ring of **length-prefixed frames**
 * with a bounded, adaptive high-water mark:
 *
 *   prebuffer   160 ms before the first write
 *   re-buffer   only after 200 ms of continuous dryness
 *   ceiling     384 ms (12 288 B), trimmed down to (ceiling - one fan-out tick)
 *   ceiling adapts once a minute: +1 KB when trims dominate, -512 B when
 *               repeats dominate (that direction is starvation, where a wider
 *               band only buys latency)
 *
 * The server fans out in ticks (its own measured "blocks/s=10 offered/s=50",
 * i.e. ~five 20 ms blocks per ~100 ms tick), so a ring that sits AT the ceiling
 * cannot absorb the next tick — it overflows every time.  Trimming with one
 * tick of headroom, only after an actual overflow, is what keeps the ring from
 * pinning at 98 % full (the Passport measured 153 trims/min before that fix).
 */
#include "board.h"
#include "mrrc_audio.h"
#include "mrrc_net.h"

#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "aud";

#define RATE          16000
#define FRAME         320               /* 20 ms */
#define AUDIO_CHAN_TX 0x01
#define AUDIO_TAG_16K 0x02

/* ── jitter buffer, Passport design, sized for the public link ──────
 *
 * The Passport's 16 KB (0.51 s) ring is tuned for a link that delivers a
 * smooth 48-50 frames/s.  This box's public path (reverse proxy + frp tunnel,
 * ~80-120 ms RTT) delivers in multi-second bursts: measured 0 then 87 frames/s
 * within one 5 s window.  A 0.5 s ring cannot bridge that, so the same
 * frame-level design (length-prefixed frames, trim-with-headroom, adaptive
 * ceiling) is kept but the cushion is sized for the stall, not the tick.
 *
 *   4 s ring, 3 s ceiling  -> bridges a 3 s stall at the cost of ~3 s of
 *   latency; a frame that age is still a live QSO, a stutter is not. */
#define AUD_RB_BYTES   131072           /* 4 s of 16 kHz PCM */
#define AUD_FRAME_MAX  1920             /* 60 ms @ 16 kHz mono */
#define AUD_PREBUF_BYTES 5120           /* ~160 ms */
#define AUD_REBUFFER_US  400000LL       /* dry 400 ms -> buffer again */
#define AUD_TICK_BYTES  16384           /* one burst's worth of headroom */
#define AUD_STALL_FLUSH_US 3000000LL    /* dead 3 s -> queued audio is history */
static size_t s_hi = 98304;             /* ~3 s: trim above this */
#define AUD_HI_MAX      114688
#define AUD_HI_MIN       49152

/* ── uplink ───────────────────────────────────────────────────────── */
static volatile TaskHandle_t s_tx_task;
static volatile bool     s_muted;
static volatile bool     s_tx_want;
static uint32_t s_tx_frames;

/* ── RX ring ──────────────────────────────────────────────────────── */
static uint8_t          *s_rb;
static size_t            s_r, s_w, s_used;
static SemaphoreHandle_t s_mtx;

/* Root-cause counters (mirroring the Passport's profile counters). */
static uint32_t s_frames;         /* frames written to I2S */
static uint32_t s_underruns;      /* player woke to an empty ring */
static uint32_t s_drops;          /* frames the ring refused/lost */
static uint32_t s_drop_lock;      /*   ...because the mutex was contended */
static uint32_t s_drop_full;      /*   ...because the ring was full */
static uint32_t s_trims;          /* frames dropped from the front (high water) */
static uint32_t s_inserts;        /* frames repeated to hold the pace (low water) */
static uint32_t s_rebuffers;      /* times the cushion was rebuilt */
static uint32_t s_flushes;        /* stall recoveries (dead link flush) */
static uint32_t s_wr_max_us;      /* worst single write block */
static size_t   s_used_max;       /* ring high-water mark */
static int64_t  s_last_feed_us;
static volatile bool s_playing;

/* TX diagnostics (peak/RMS/DC/clip + per-channel mic peaks). */
static uint32_t s_diag_frames, s_diag_clip;
static int32_t  s_diag_peak, s_diag_abs, s_diag_dc;
static int32_t  s_diag_peak_l, s_diag_peak_r;
static int32_t  s_dec_acc;         /* 48 kHz -> 16 kHz decimation state */
static int      s_dec_n;
uint32_t        s_fed_bytes, s_fed_mute;

void mrrc_audio_diag_reset(void)
{
    s_diag_frames = s_diag_clip = 0;
    s_diag_peak = s_diag_abs = s_diag_dc = 0;
    s_diag_peak_l = s_diag_peak_r = 0;
}

void mrrc_audio_diag(uint32_t *frames, int32_t *peak, int32_t *rms, int32_t *dc,
                     uint32_t *clip, int32_t *peak_l, int32_t *peak_r)
{
    if (frames) *frames = s_diag_frames;
    if (peak) *peak = s_diag_peak;
    if (rms) *rms = s_diag_frames ? (s_diag_abs / (int32_t)s_diag_frames) : 0;
    if (dc) *dc = s_diag_frames ? (s_diag_dc / (int32_t)s_diag_frames) : 0;
    if (clip) *clip = s_diag_clip;
    if (peak_l) *peak_l = s_diag_peak_l;
    if (peak_r) *peak_r = s_diag_peak_r;
}

/* ── ring buffer: length-prefixed frames ──────────────────────────── */

static void rb_flush(void)
{
    if (!s_mtx || xSemaphoreTake(s_mtx, pdMS_TO_TICKS(20)) != pdTRUE) return;
    s_r = s_w = s_used = 0;
    xSemaphoreGive(s_mtx);
}

static void rb_put(const uint8_t *d, size_t n)
{
    if (n == 0 || n > AUD_FRAME_MAX) return;
    /* 2 ms, not 0: the consumer holds this mutex for one frame copy (~10 us),
     * but a zero timeout turns every unlucky overlap into a dropped frame. */
    if (xSemaphoreTake(s_mtx, pdMS_TO_TICKS(2)) != pdTRUE) {
        s_drops++; s_drop_lock++;
        return;
    }
    /* High water: a recovery burst must not leave half a second of latency
     * behind.  Trim whole frames from the front down to (ceiling - one tick),
     * only when the ring is actually OVER the ceiling. */
    if (s_used > s_hi) {
        const size_t trim_to = s_hi > AUD_TICK_BYTES ? s_hi - AUD_TICK_BYTES : s_hi;
        while (s_used > trim_to && s_used >= 2) {
            const size_t len = (size_t)((s_rb[s_r] << 8) | s_rb[(s_r + 1) % AUD_RB_BYTES]);
            if (len + 2 > s_used) break;
            s_r = (s_r + 2 + len) % AUD_RB_BYTES;
            s_used -= len + 2;
            s_trims++;
        }
    }
    if (AUD_RB_BYTES - s_used < n + 2) {
        /* Full.  Steady state: drop the newest (one 20 ms frame).  Recovery:
         * once the ring is nearly full, discard from the front so what survives
         * is the freshest audio, not half a second of history. */
        if (s_used > (AUD_RB_BYTES * 3) / 4) {
            while (s_used >= 2 && AUD_RB_BYTES - s_used < n + 2) {
                const size_t len = (size_t)((s_rb[s_r] << 8) | s_rb[(s_r + 1) % AUD_RB_BYTES]);
                if (len + 2 > s_used) break;
                s_r = (s_r + 2 + len) % AUD_RB_BYTES;
                s_used -= len + 2;
                s_trims++;
            }
        }
    }
    if (AUD_RB_BYTES - s_used < n + 2) {
        s_drops++; s_drop_full++;
        xSemaphoreGive(s_mtx);
        return;
    }
    const uint8_t hdr[2] = { (uint8_t)(n >> 8), (uint8_t)(n & 0xFF) };
    for (int i = 0; i < 2; i++) { s_rb[s_w] = hdr[i]; s_w = (s_w + 1) % AUD_RB_BYTES; }
    for (size_t i = 0; i < n; i++) { s_rb[s_w] = d[i]; s_w = (s_w + 1) % AUD_RB_BYTES; }
    s_used += n + 2;
    if (s_used > s_used_max) s_used_max = s_used;
    xSemaphoreGive(s_mtx);
}

static size_t rb_get(uint8_t *out, size_t max, TickType_t wait)
{
    if (xSemaphoreTake(s_mtx, wait) != pdTRUE) return 0;
    if (s_used >= 2) {
        const size_t n = (size_t)((s_rb[s_r] << 8) | s_rb[(s_r + 1) % AUD_RB_BYTES]);
        if (n <= max && s_used >= n + 2) {
            s_r = (s_r + 2) % AUD_RB_BYTES;
            for (size_t i = 0; i < n; i++) {
                out[i] = s_rb[s_r];
                s_r = (s_r + 1) % AUD_RB_BYTES;
            }
            s_used -= n + 2;
            xSemaphoreGive(s_mtx);
            return n;
        }
    }
    xSemaphoreGive(s_mtx);
    return 0;
}

/* ── downlink ────────────────────────────────────────────────────── */
void mrrc_audio_feed(const uint8_t *data, size_t len)
{
    if (!data || len < 3 || !s_rb || !s_mtx) return;

    const int64_t now = esp_timer_get_time();
    if (s_last_feed_us && now - s_last_feed_us > AUD_STALL_FLUSH_US) {
        /* Stream was dead for over a second: what is queued is history. */
        rb_flush();
        s_playing = false;
        s_flushes++;
    }
    s_last_feed_us = now;

    if (s_muted) return;             /* keyed: the radio is not receiving */

    /* Accepted tags: 0x02 = 16 kHz PCM (negotiated), 0x00 = 48 kHz PCM
     * (fallback).  The codec bus is 16 kHz, so 48 kHz is decimated 3:1 here
     * (box average = 3-tap FIR with a null at 16 kHz) and the ring always
     * stores 16 kHz frames. */
    const uint8_t tag = data[0];
    const uint8_t *pcm = data + 1;
    size_t bytes = (len - 1) & ~(size_t)1;

    if (tag == AUDIO_TAG_16K) {
        rb_put(pcm, bytes);
        s_fed_bytes += (uint32_t)bytes;
    } else if (tag == 0x00) {
        uint8_t  dec[AUD_FRAME_MAX];
        size_t   out = 0;
        size_t   n = bytes / 2;
        for (size_t i = 0; i < n; i++) {
            int16_t v;
            memcpy(&v, pcm + i * 2, 2);
            s_dec_acc += v;
            if (++s_dec_n == 3) {
                int16_t o = (int16_t)(s_dec_acc / 3);
                if (out + 1 < sizeof dec) {
                    dec[out++] = (uint8_t)(o & 0xFF);
                    dec[out++] = (uint8_t)((o >> 8) & 0xFF);
                }
                s_dec_acc = 0;
                s_dec_n = 0;
            }
        }
        if (out) {
            rb_put(dec, out);
            s_fed_bytes += (uint32_t)out;
        }
    } else if ((s_fed_mute++ % 100) == 0) {
        ESP_LOGW(TAG, "unsupported downlink tag 0x%02x (%u)", tag,
                 (unsigned)s_fed_mute);
    }
}

void mrrc_audio_mute(bool on)
{
    s_muted = on;
    if (on) {
        s_playing = false;
        rb_flush();
    }
}

/* ── playback task (Passport's audio_task) ───────────────────────── */
static void play_task(void *arg)
{
    (void)arg;
    static uint8_t  frame[AUD_FRAME_MAX];
    static uint8_t  last[AUD_FRAME_MAX];
    static size_t   last_n;

    /* Governor: evaluated once a minute from the same counters the log line
     * prints, so every ceiling change is explainable afterwards. */
    uint32_t g_ins_prev = 0, g_trim_prev = 0;
    int64_t  g_eval_us = esp_timer_get_time();
    int64_t  dry_since = 0;

    while (1) {
        if (esp_timer_get_time() - g_eval_us > 60000000LL) {
            const uint32_t d_ins = s_inserts - g_ins_prev;
            const uint32_t d_trim = s_trims - g_trim_prev;
            g_ins_prev = s_inserts; g_trim_prev = s_trims; g_eval_us = esp_timer_get_time();
            const size_t hi0 = s_hi;
            if (d_trim > d_ins && d_trim > 20) {
                if (s_hi + 1024 <= AUD_HI_MAX) s_hi += 1024;
            } else if (d_ins > 20 && s_hi >= AUD_HI_MIN + 1024) {
                s_hi -= 512;
            }
            if (s_hi != hi0)
                ESP_LOGI(TAG, "cushion ceiling %u -> %u B (ins=%u trim=%u per min)",
                         (unsigned)hi0, (unsigned)s_hi, (unsigned)d_ins, (unsigned)d_trim);
        }

        /* Half duplex: drop playback while keyed. */
        if (s_muted) {
            s_playing = false;
            dry_since = 0;
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }

        /* Accumulate a cushion before the first write, and rebuild it after a
         * sustained dry spell. */
        if (!s_playing) {
            bool ready;
            if (xSemaphoreTake(s_mtx, pdMS_TO_TICKS(10)) == pdTRUE) {
                ready = s_used >= AUD_PREBUF_BYTES;
                xSemaphoreGive(s_mtx);
            } else {
                ready = false;
            }
            if (!ready) {
                dry_since = 0;
                vTaskDelay(pdMS_TO_TICKS(5));
                continue;
            }
            s_playing = true;
            s_rebuffers++;
            dry_since = 0;
        }

        const size_t n = rb_get(frame, sizeof frame, pdMS_TO_TICKS(100));
        if (n == 0) {
            /* Dry between two fan-out ticks.  Repeat the last frame once so the
             * blocking I2S write keeps pacing the loop at 20 ms — that stops the
             * free-run cascade (starve -> write returns immediately -> the ring
             * drains in a burst -> a pile of underruns). */
            if (last_n) {
                board_spk_write((const int16_t *)last, last_n / 2);
                s_inserts++;
                if (dry_since == 0) dry_since = esp_timer_get_time();
                else if (esp_timer_get_time() - dry_since > AUD_REBUFFER_US) {
                    s_playing = false;      /* really dry: rebuild the cushion */
                    dry_since = 0;
                }
            } else {
                vTaskDelay(pdMS_TO_TICKS(5));
            }
            continue;
        }

        dry_since = 0;
        s_frames++;
        memcpy(last, frame, n);
        last_n = n;

        const int64_t t_wr = esp_timer_get_time();
        board_spk_write((const int16_t *)frame, n / 2);
        const uint32_t wr = (uint32_t)(esp_timer_get_time() - t_wr);
        if (wr > s_wr_max_us) s_wr_max_us = wr;
    }
}

/* ── TX level control ──────────────────────────────────────────────
 * Measured while transmitting: the uplink peaked at -18 dBFS but the radio's
 * ALC only flickered at the start of each word (31 % at the onset, then 0 %)
 * and output stayed around 15 W.  That is a crest-factor problem, not a level
 * problem — normalising the peaks (which the server already does) cannot raise
 * the average, so SSB PEP stays low while the onsets splatter.
 *
 * A single-band AGC with a soft limiter fixes exactly that: it lifts the quiet
 * parts of speech toward the target and stops the onsets from crossing full
 * scale.  Attack 3 ms / release 250 ms, makeup up to +18 dB, soft knee from
 * -6 dBFS. */
#define AGC_TARGET      0.28f
#define AGC_MAX_GAIN    8.0f         /* +18 dB */
#define AGC_ATTACK      0.055f       /* per sample @16k: ~3 ms */
#define AGC_RELEASE     0.00025f     /* ~250 ms */
#define LIMIT_KNEE      0.85f        /* soft knee starts here */
static float s_agc_gain = 1.0f, s_agc_env;

static void tx_level(int16_t *pcm, int n)
{
    for (int i = 0; i < n; i++) {
        float x = (float)pcm[i] / 32768.0f;
        float a = x < 0 ? -x : x;

        s_agc_env += (a - s_agc_env) * (a > s_agc_env ? AGC_ATTACK : AGC_RELEASE);

        float want = (s_agc_env > 1e-4f) ? AGC_TARGET / s_agc_env : AGC_MAX_GAIN;
        if (want > AGC_MAX_GAIN) want = AGC_MAX_GAIN;
        if (want < 0.25f) want = 0.25f;
        s_agc_gain += (want - s_agc_gain) * 0.02f;

        float y = x * s_agc_gain;
        float ay = y < 0 ? -y : y;
        if (ay > LIMIT_KNEE) {                    /* soft knee, then hard clip */
            float over = ay - LIMIT_KNEE;
            ay = LIMIT_KNEE + over / (1.0f + over * 3.0f);
            y = (y < 0) ? -ay : ay;
        }
        if (y > 0.999f) y = 0.999f;
        if (y < -0.999f) y = -0.999f;
        pcm[i] = (int16_t)(y * 32767.0f);
    }
}

static void tx_task(void *arg)
{
    /* [0] channel, [1] codec tag, [2..] samples — one buffer, as the Passport
     * builds it (allocating per frame is what starved the C3). */
    static uint8_t buf[2 + FRAME * sizeof(int16_t)];
    _Static_assert(sizeof buf == 2 + FRAME * 2, "TX frame size must be header + PCM");
    uint8_t *b = buf;
    int16_t *pcm = (int16_t *)(b + 2);
    b[0] = AUDIO_CHAN_TX;
    b[1] = AUDIO_TAG_16K;

    int64_t last_hb = 0;
    const int64_t started = esp_timer_get_time();
    const size_t bytes = 2 + FRAME * sizeof(int16_t);

    while (s_tx_want) {
        const int64_t now = esp_timer_get_time();
        if (now - last_hb > 1500000) {       /* server force-RX after 5 s */
            last_hb = now;
            mrrc_net_send_txhb();
        }
        if (now - started > 180000000LL) {
            ESP_LOGW(TAG, "TX timeout (180 s)");
            break;
        }
        if (board_mic_read(pcm, FRAME) != FRAME) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        tx_level(pcm, FRAME);       /* AGC + limiter, see the note above */

        {
            int32_t pk = 0, asum = 0, dsum = 0;
            for (int i = 0; i < FRAME; i++) {
                int v = pcm[i];
                int a = v < 0 ? -v : v;
                if (a > pk) pk = a;
                if (a >= 32760) s_diag_clip++;
                asum += a;
                dsum += v;
            }
            s_diag_frames++;
            if (pk > s_diag_peak) s_diag_peak = pk;
            s_diag_abs += asum / FRAME;
            s_diag_dc += dsum / FRAME;
            if (s_peak_l > s_diag_peak_l) s_diag_peak_l = s_peak_l;
            if (s_peak_r > s_diag_peak_r) s_diag_peak_r = s_peak_r;
        }
        if (mrrc_net_send_bin(buf, bytes)) s_tx_frames++;
        else vTaskDelay(pdMS_TO_TICKS(20));
    }
    s_tx_want = false;
    s_tx_task = NULL;
    vTaskDelete(NULL);
}

bool mrrc_audio_tx_start(void)
{
    if (s_tx_task || !s_rb || !s_mtx || !board_audio_mic_ready()) return false;
    s_tx_want = true;
    rb_flush();                     /* drop the pre-key backlog */
    mrrc_audio_mute(true);
    /* 8 KB: send_bin is called from here and the WebSocket client can allocate
     * inside it. */
    if (xTaskCreatePinnedToCore(tx_task, "tx", 8192, NULL, 8, (TaskHandle_t *)&s_tx_task, 1) != pdPASS) {
        s_tx_task = NULL;
        s_tx_want = false;
        mrrc_audio_mute(false);
        ESP_LOGE(TAG, "no memory for the uplink task");
        return false;
    }
    return true;
}

void mrrc_audio_tx_stop(void)
{
    s_tx_want = false;
    mrrc_audio_mute(false);
}

bool mrrc_audio_tx_active(void) { return s_tx_task != NULL; }

void mrrc_audio_stats(uint32_t *play, uint32_t *tx, uint32_t *underrun,
                      uint32_t *dropped, size_t *queued)
{
    if (play) *play = s_frames;
    if (tx) *tx = s_tx_frames;
    if (underrun) *underrun = s_underruns;
    if (dropped) *dropped = s_drops;
    if (queued) *queued = s_used;
}

void mrrc_audio_profile(uint32_t *trims, uint32_t *inserts, uint32_t *rebuf,
                        uint32_t *wr_max_us, size_t *hi, size_t *used_max)
{
    if (trims)    *trims    = s_trims;
    if (inserts)  *inserts  = s_inserts;
    if (rebuf)    *rebuf    = s_rebuffers;
    if (wr_max_us) *wr_max_us = s_wr_max_us;
    if (hi)       *hi       = s_hi;
    if (used_max) *used_max = s_used_max;
}

void mrrc_audio_start(void)
{
    s_mtx = xSemaphoreCreateMutex();
    s_rb = board_psram_alloc(AUD_RB_BYTES);
    if (!s_mtx || !s_rb) {
        ESP_LOGE(TAG, "no ring buffer");
        return;
    }
    xTaskCreatePinnedToCore(play_task, "play", 6144, NULL, 7, NULL, 1);
    ESP_LOGI(TAG, "audio up: 16 kHz PCM both ways, ring %d KB (hi %d B)",
             AUD_RB_BYTES / 1024, (int)s_hi);
}
