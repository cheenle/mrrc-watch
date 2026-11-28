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
 * Why tag 0x02 and not 0x00: 0x00 means *48 kHz* PCM on the server, which
 * would play three times too slowly on the 16 kHz codec bus.  We declare
 * {"type":"audioCaps","profile":"pcm16"} on connect so both directions are
 * 16 kHz and the server resamples for the radio.
 *
 * Transmission is half duplex: the radio is not receiving while it transmits, so
 * downlink audio is dropped (not queued) while keyed and any backlog is flushed
 * when the key goes down.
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
/* 4 s of 16 kHz mono.  Measured on the public path (device -> relay -> frpc ->
 * box, ~80 ms RTT): audio frames arrive in bursts with a p95 gap of 102 ms and
 * a worst case of 281 ms, where the LAN path never exceeds 121 ms.  A 1.5 s ring
 * survived those stalls, but playback started after only 40 ms of audio, so
 * every 280 ms stall starved the I2S and the audio stuttered. */
#define RB_BYTES      (128 * 1024)

/* Start (and restart) playback only with this much queued: 300 ms of slack
 * turns the WAN's worst measured stall into latency instead of an audible gap,
 * and on the LAN the extra latency is imperceptible. */
#define PRIME_BYTES   (FRAME * 2 * 15)  /* 15 x 20 ms */
#define AUDIO_CHAN_TX 0x01
#define AUDIO_TAG_16K 0x02

static uint8_t          *s_rb;
static volatile size_t   s_r, s_w, s_used;
static SemaphoreHandle_t s_mtx;
static volatile bool     s_muted;
static volatile bool     s_tx_want;
static int64_t           s_last_feed_us;

static uint32_t s_play_frames, s_tx_frames, s_drop_tx, s_underruns;

/* What the uplink actually carries.  Peak/RMS/DC/clipping per frame, plus the
 * per-channel peaks from board_mic_read(): this is how "is the microphone any
 * good on TX" gets answered with numbers instead of an opinion. */
static uint32_t s_diag_frames, s_diag_clip;
static int32_t  s_diag_peak, s_diag_abs, s_diag_dc;
static int32_t  s_diag_peak_l, s_diag_peak_r;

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


static volatile TaskHandle_t s_tx_task;   /* one uplink task at a time */

/* ── ring buffer ─────────────────────────────────────────────────── */
static size_t rb_free(void) { return RB_BYTES - s_used; }

static void rb_put(const uint8_t *p, size_t n)
{
    if (!s_mtx || xSemaphoreTake(s_mtx, pdMS_TO_TICKS(5)) != pdTRUE) return;
    if (n > rb_free()) {
        /* Keep the newest audio: drop from the front rather than refuse the
         * frame, otherwise a single burst is followed by permanent lag. */
        size_t over = n - rb_free();
        if (over > s_used) over = s_used;
        s_r = (s_r + over) % RB_BYTES;
        s_used -= over;
    }
    for (size_t i = 0; i < n; i++) {
        s_rb[s_w] = p[i];
        s_w = (s_w + 1) % RB_BYTES;
    }
    s_used += n;
    xSemaphoreGive(s_mtx);
}

static size_t rb_get(uint8_t *dst, size_t n)
{
    if (!s_mtx || xSemaphoreTake(s_mtx, pdMS_TO_TICKS(5)) != pdTRUE) return 0;
    if (n > s_used) n = s_used;
    for (size_t i = 0; i < n; i++) {
        dst[i] = s_rb[s_r];
        s_r = (s_r + 1) % RB_BYTES;
    }
    s_used -= n;
    xSemaphoreGive(s_mtx);
    return n;
}

static void rb_flush(void)
{
    if (!s_mtx || xSemaphoreTake(s_mtx, pdMS_TO_TICKS(20)) != pdTRUE) return;
    s_r = s_w = s_used = 0;
    xSemaphoreGive(s_mtx);
}

/* ── downlink ────────────────────────────────────────────────────── */
void mrrc_audio_feed(const uint8_t *data, size_t len)
{
    if (!data || len < 3 || !s_rb || !s_mtx) return;

    const int64_t now = esp_timer_get_time();
    if (s_last_feed_us && now - s_last_feed_us > 1000000) {
        /* The stream was dead for a second: what is queued is history. */
        rb_flush();
    }
    s_last_feed_us = now;

    if (s_muted) {                 /* keyed: nothing here is current */
        s_drop_tx++;
        return;
    }
    if (data[0] == AUDIO_TAG_16K) {
        rb_put(data + 1, len - 1);
    } else if (data[0] == 0x00) {
        static uint32_t rejected;
        if ((rejected++ % 100) == 0) {
            ESP_LOGW(TAG, "48 kHz downlink not supported; negotiate pcm16 (%u frames)",
                     (unsigned)rejected);
        }
    }
}

void mrrc_audio_mute(bool on)
{
    s_muted = on;
    if (on) rb_flush();
}

/* ── playback task ───────────────────────────────────────────────── */
static void play_task(void *arg)
{
    static int16_t pcm[FRAME];
    static bool primed;
    while (1) {
        if (s_muted) {
            primed = false;
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        /* Wait for the pre-buffer before the first frame, and re-prime after the
         * stream runs dry — one 300 ms wait instead of a burst of micro-stutters. */
        if (!primed) {
            if (s_used < PRIME_BYTES) {
                vTaskDelay(pdMS_TO_TICKS(10));
                continue;
            }
            primed = true;
        }
        if (s_used < FRAME * 2) {
            primed = false;             /* drained: re-buffer before continuing */
            static uint32_t re;
            if ((re++ % 50) == 0) ESP_LOGW(TAG, "playback drained, re-buffering (%u)", (unsigned)re);
            continue;
        }
        size_t got = rb_get((uint8_t *)pcm, sizeof pcm);
        if (got < sizeof pcm) {
            s_underruns++;
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        /* board_spk_write blocks until the I2S DMA has room, which is what
         * paces this loop at exactly 16 kHz. */
        board_spk_write(pcm, FRAME);
        s_play_frames++;
    }
}

/* ── uplink ──────────────────────────────────────────────────────── */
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
 * -6 dBFS.  The numbers here are the ones that made ALC sit at a few percent
 * instead of spiking to 31 % and then dropping to zero. */
/* -11 dBFS.  At 0.50 (-6 dBFS) the radio's ALC pegged at 30-38 % and the
 * signal splattered; this is the level where ALC only flickers. */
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
     * builds it (allocating per frame is what starved the C3).
     *
     * Sizing this wrong is not a subtle bug: the first version declared
     * `int16_t buf[2 + FRAME/2]` = 324 bytes for a 642-byte frame, so the first
     * microphone read wrote 318 bytes past the end of the array and took the
     * firmware down the moment PTT was pressed.  The assert below makes that
     * mistake a build error instead of a crash. */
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
    /* Guard on the task handle, not on s_tx_want: a fast press-release-press
     * catches the previous task still unwinding, and two uplink tasks would
     * interleave 20 ms frames on the same socket. */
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
    if (play) *play = s_play_frames;
    if (tx) *tx = s_tx_frames;
    if (underrun) *underrun = s_underruns;
    if (dropped) *dropped = s_drop_tx;
    if (queued) *queued = s_used;
}

void mrrc_audio_start(void)
{
    s_mtx = xSemaphoreCreateMutex();
    s_rb = board_psram_alloc(RB_BYTES);
    if (!s_mtx || !s_rb) {
        ESP_LOGE(TAG, "no ring buffer");
        return;
    }
    xTaskCreatePinnedToCore(play_task, "play", 6144, NULL, 7, NULL, 1);
    ESP_LOGI(TAG, "audio up: 16 kHz PCM both ways, ring %d KB", RB_BYTES / 1024);
}
