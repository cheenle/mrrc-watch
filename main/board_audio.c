/*
 * Audio — ES8311 (DAC -> NS4150B -> speaker) + ES7210 (ADC <- mic).
 *
 * Both codecs hang off ONE I2S bus and share MCLK/BCLK/WS, so playback and
 * capture run at 16 kHz.  The stereo microphone stream is downmixed to mono
 * for the MRRC uplink.
 *
 * Wiring per the Waveshare pin table:
 *   MCLK 16  BCLK 41  WS 45  DOUT 40 (ESP->ES8311)  DIN 42 (ES7210->ESP)
 *   PA_CTRL 46 (high = amplifier on)
 */
#include "board.h"
#include "board_pins.h"
#include "mrrc_cfg.h"

#include <string.h>

#include "esp_log.h"
#include "esp_check.h"
#include "esp_codec_dev.h"
#include "esp_codec_dev_defaults.h"
#include "driver/i2s_std.h"
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "audio";

/* 16 kHz, not 48: the ES7210/ES8311 pair shares MCLK/BCLK/WS, and Waveshare's
 * own examples run the whole bus at 16 kHz with the microphone in 2-channel
 * mode (CODEC_DEFAULT_SAMPLE_RATE / _CHANNEL).  Running 48 kHz made the ADC
 * return silence — the codec was configured for a rate the shared clock was
 * not delivering. */
#define RATE        16000
#define MIC_CH      2              /* ES7210 always presents 2 channels */
#define CHUNK       320            /* 20 ms @ 16 kHz */

static i2s_chan_handle_t        s_tx, s_rx;
static const audio_codec_data_if_t *s_data_if;
static esp_codec_dev_handle_t   s_spk, s_mic;
static int                      s_vol_pct = 60;
static bool                     s_mic_ready;

static int16_t s_mic_raw[CHUNK * MIC_CH];
int s_peak_l, s_peak_r;            /* per-channel peaks, for the log */

void board_audio_pa(bool on)
{
    static bool init;
    if (!init) {
        gpio_config_t io = {
            .pin_bit_mask = 1ULL << PIN_PA_CTRL,
            .mode = GPIO_MODE_OUTPUT,
        };
        gpio_config(&io);
        init = true;
    }
    gpio_set_level(PIN_PA_CTRL, on ? 1 : 0);
}

esp_err_t board_audio_init(i2c_master_bus_handle_t bus)
{
    if (!bus) return ESP_ERR_INVALID_ARG;
    const mrrc_cfg_t *cfg = mrrc_cfg_load();
    s_mic_ready = false;
    s_vol_pct = cfg->volume;
    board_audio_pa(false);

    /* ── I2S: one duplex channel pair, codec is slave ── */
    i2s_chan_config_t cc = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    cc.auto_clear = true;
    ESP_RETURN_ON_ERROR(i2s_new_channel(&cc, &s_tx, &s_rx), TAG, "i2s channel");

    i2s_std_config_t std = {
        .clk_cfg  = I2S_STD_CLK_DEFAULT_CONFIG(RATE),
        .slot_cfg = I2S_STD_PHILIP_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                                       I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .mclk = PIN_I2S_MCLK, .bclk = PIN_I2S_BCLK, .ws = PIN_I2S_WS,
            .dout = PIN_I2S_DOUT, .din  = PIN_I2S_DIN,
            .invert_flags = { false, false, false },
        },
    };
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_tx, &std), TAG, "i2s tx");
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_rx, &std), TAG, "i2s rx");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(s_tx), TAG, "i2s tx en");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(s_rx), TAG, "i2s rx en");

    audio_codec_i2s_cfg_t i2s_cfg = {
        .port      = I2S_NUM_0,
        .rx_handle = s_rx,
        .tx_handle = s_tx,
    };
    s_data_if = audio_codec_new_i2s_data(&i2s_cfg);
    if (!s_data_if) {
        ESP_LOGE(TAG, "i2s data if failed");
        return ESP_FAIL;
    }

    /* ── speaker: ES8311 ── */
    audio_codec_i2c_cfg_t i2c_cfg = {
        .port       = I2C_NUM_0,
        .addr       = ES8311_CODEC_DEFAULT_ADDR,
        .bus_handle = bus,
    };
    const audio_codec_ctrl_if_t *ctrl_out = audio_codec_new_i2c_ctrl(&i2c_cfg);
    const audio_codec_gpio_if_t *gpio_if  = audio_codec_new_gpio();
    if (!ctrl_out || !gpio_if) {
        ESP_LOGE(TAG, "es8311 ctrl/gpio if failed");
        return ESP_FAIL;
    }
    esp_codec_dev_hw_gain_t hw_gain = { .pa_voltage = 5.0, .codec_dac_voltage = 3.3 };
    es8311_codec_cfg_t es8311_cfg = {
        .ctrl_if       = ctrl_out,
        .gpio_if       = gpio_if,
        .codec_mode    = ESP_CODEC_DEV_WORK_MODE_DAC,
        .pa_pin        = PIN_PA_CTRL,
        .pa_reverted   = false,
        .master_mode   = false,
        .use_mclk      = true,
        .digital_mic   = false,
        .invert_mclk   = false,
        .invert_sclk   = false,
        .hw_gain       = hw_gain,
    };
    const audio_codec_if_t *es8311 = es8311_codec_new(&es8311_cfg);
    if (!es8311) {
        ESP_LOGE(TAG, "es8311 not answering on the shared I2C bus");
        return ESP_FAIL;
    }
    esp_codec_dev_cfg_t out_cfg = {
        .dev_type = ESP_CODEC_DEV_TYPE_OUT,
        .codec_if = es8311,
        .data_if  = s_data_if,
    };
    s_spk = esp_codec_dev_new(&out_cfg);

    /* ── microphone: ES7210 ── */
    i2c_cfg.addr = ES7210_CODEC_DEFAULT_ADDR;
    const audio_codec_ctrl_if_t *ctrl_in = audio_codec_new_i2c_ctrl(&i2c_cfg);
    if (ctrl_in) {
        /* ES7210 has four analog inputs; mic_selected must say which ones are
         * wired.  The board brings out MIC1/MIC2 (the same pair the Waveshare
         * examples capture as L/R) — leaving it 0 selects none and the ADC
         * happily streams silence, which is exactly what we measured. */
        /* Which analog inputs are wired is not documented.  Selecting more than
         * two flips the driver into TDM mode (`ENABLE_TDM_MAX_NUM = 3`), which
         * does not match our stereo I2S — so the default is the documented pair
         * and the alternative is a build option, to be decided by measurement
         * (see the TX audio diag line: peak/RMS/DC/L/R). */
#if CONFIG_MRRC_MIC_PAIR_34
        const uint8_t mic_sel = ES7210_SEL_MIC3 | ES7210_SEL_MIC4;
#else
        const uint8_t mic_sel = ES7210_SEL_MIC1 | ES7210_SEL_MIC2;
#endif
        es7210_codec_cfg_t es7210_cfg = {
            .ctrl_if      = ctrl_in,
            .mic_selected = mic_sel,
        };
        const audio_codec_if_t *es7210 = es7210_codec_new(&es7210_cfg);
        if (es7210) {
            esp_codec_dev_cfg_t in_cfg = {
                .dev_type = ESP_CODEC_DEV_TYPE_IN,
                .codec_if = es7210,
                .data_if  = s_data_if,
            };
            s_mic = esp_codec_dev_new(&in_cfg);
        }
    }
    if (!s_spk || !s_mic) {
        ESP_LOGE(TAG, "audio codec missing (ES8311=%p ES7210=%p)", s_spk, s_mic);
        return ESP_ERR_NOT_FOUND;
    }

    esp_codec_dev_sample_info_t out_fs = {
        .bits_per_sample = 16, .channel = 1, .sample_rate = RATE,
    };
    if (esp_codec_dev_open(s_spk, &out_fs) != ESP_CODEC_DEV_OK ||
        esp_codec_dev_set_out_vol(s_spk, s_vol_pct) != ESP_CODEC_DEV_OK) {
        ESP_LOGE(TAG, "ES8311 open/volume failed");
        return ESP_FAIL;
    }

    esp_codec_dev_sample_info_t in_fs = {
        .bits_per_sample = 16, .channel = MIC_CH, .sample_rate = RATE,
    };
    /* Gain before open: the ES7210 latches its PGA when the stream starts
     * (Waveshare's helper closes -> set gain -> opens for this reason). */
    if (esp_codec_dev_set_in_gain(s_mic, (float)cfg->mic_gain_db) != ESP_CODEC_DEV_OK ||
        esp_codec_dev_open(s_mic, &in_fs) != ESP_CODEC_DEV_OK) {
        ESP_LOGE(TAG, "ES7210 gain/open failed");
        return ESP_FAIL;
    }
    s_mic_ready = true;
    board_audio_pa(true);

    ESP_LOGI(TAG, "ES8311 out=%p ES7210 in=%p @ %d Hz (mic %d ch, %s inputs, %d dB)",
             s_spk, s_mic, RATE, MIC_CH,
#if CONFIG_MRRC_MIC_PAIR_34
             "3/4",
#else
             "1/2",
#endif
             cfg->mic_gain_db);
    return ESP_OK;
}

size_t board_spk_write(const int16_t *pcm, size_t samples)
{
    if (!s_spk || !pcm) return 0;
    int ok = esp_codec_dev_write(s_spk, (void *)pcm, (int)(samples * sizeof(int16_t)));
    return ok == ESP_CODEC_DEV_OK ? samples : 0;
}

size_t board_mic_read(int16_t *pcm, size_t samples)
{
    if (!s_mic_ready || !pcm || !samples) return 0;
    if (samples > CHUNK) samples = CHUNK;

    /* esp_codec_dev_read keeps the codec's own framing: 2 interleaved channels. */
    int want = (int)(samples * MIC_CH * sizeof(int16_t));
    if (esp_codec_dev_read(s_mic, s_mic_raw, want) != ESP_CODEC_DEV_OK) return 0;

    /* Mono downmix of the two channels.
     *
     * This used to pick, per sample, whichever channel was louder — a quick way
     * to find out which capsule was wired.  As an uplink it is wrong: the
     * selection flips whenever the two inputs cross, so the transmitted signal
     * is a zipper of two different noise floors, and the phase jumps every time
     * it flips.  Measured on the self-test: peak -9 dBFS but RMS only -47 dBFS
     * (crest factor 38 dB) — the signature of a sparse, hopping signal rather
     * than continuous speech.
     *
     * Averaging is the correct downmix here: the capsules are ~1 cm apart, so
     * below 8 kHz the path difference is a fraction of a wavelength and the two
     * signals add coherently (worst case a few dB of comb at the top end).
     * The per-channel peaks are still reported so a dead capsule shows up. */
    int pl = 0, pr = 0;
    for (size_t i = 0; i < samples; i++) {
        int l = s_mic_raw[i * MIC_CH];
        int r = s_mic_raw[i * MIC_CH + 1];
        int al = l < 0 ? -l : l;
        int ar = r < 0 ? -r : r;
        if (al > pl) pl = al;
        if (ar > pr) pr = ar;
        int32_t mix = (l + r) / 2;
        if (mix > 32767) mix = 32767;
        if (mix < -32768) mix = -32768;
        pcm[i] = (int16_t)mix;
    }
    s_peak_l = pl;
    s_peak_r = pr;
    return samples;
}

/* Local speaker volume.  This is the device's own amplifier, not the radio's AF
 * gain: a swipe on a handheld should be audible immediately, and the AF gain is
 * a server-side setting the operator tunes from the radio or the web UI. */
void board_audio_set_volume(int pct)
{
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    s_vol_pct = pct;
    if (s_spk) esp_codec_dev_set_out_vol(s_spk, pct);
}

int board_audio_volume(void) { return s_vol_pct; }

bool board_audio_mic_ready(void) { return s_mic_ready; }
