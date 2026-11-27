/*
 * Audio — ES8311 (DAC -> NS4150B -> speaker) + ES7210 (ADC <- mic).
 *
 * Both codecs hang off ONE I2S bus and share MCLK/BCLK/WS, so playback and
 * capture run at the same sample rate.  We run the bus at 48 kHz (playback is
 * the latency-critical direction) and decimate the microphone 3:1 to 16 kHz
 * in software, which is the rate the MRRC uplink wants.
 *
 * Wiring per the Waveshare pin table:
 *   MCLK 16  BCLK 41  WS 45  DOUT 40 (ESP->ES8311)  DIN 42 (ES7210->ESP)
 *   PA_CTRL 46 (high = amplifier on)
 */
#include "board.h"
#include "board_pins.h"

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

#define RATE        48000
#define MIC_DECIM   3              /* 48 kHz -> 16 kHz */
#define CHUNK       960            /* 20 ms @ 48 kHz */

static i2s_chan_handle_t        s_tx, s_rx;
static const audio_codec_data_if_t *s_data_if;
static esp_codec_dev_handle_t   s_spk, s_mic;

static int16_t s_mic48[CHUNK];
static int      s_dec_phase;
static int32_t  s_dec_acc;
static int      s_dec_n;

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
        es7210_codec_cfg_t es7210_cfg = { .ctrl_if = ctrl_in };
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
    if (!s_mic) ESP_LOGW(TAG, "no microphone codec (ES7210 at 0x40 did not answer)");

    if (s_spk) {
        esp_codec_dev_sample_info_t fs = {
            .bits_per_sample = 16, .channel = 1, .sample_rate = RATE,
        };
        esp_codec_dev_open(s_spk, &fs);
        esp_codec_dev_set_out_vol(s_spk, 60);
    }
    if (s_mic) {
        esp_codec_dev_sample_info_t fs = {
            .bits_per_sample = 16, .channel = 1, .sample_rate = RATE,
        };
        esp_codec_dev_open(s_mic, &fs);
        esp_codec_dev_set_in_gain(s_mic, 30.0f);
    }
    board_audio_pa(true);

    ESP_LOGI(TAG, "ES8311 out=%p ES7210 in=%p @ %d Hz (mic decimated %d:1)",
             s_spk, s_mic, RATE, MIC_DECIM);
    return ESP_OK;
}

size_t board_spk_write(const int16_t *pcm48k, size_t samples)
{
    if (!s_spk || !pcm48k) return 0;
    int ok = esp_codec_dev_write(s_spk, (void *)pcm48k, (int)(samples * sizeof(int16_t)));
    return ok == ESP_CODEC_DEV_OK ? samples : 0;
}

size_t board_mic_read(int16_t *pcm16k, size_t samples)
{
    if (!s_mic || !pcm16k || !samples) return 0;
    size_t out = 0;
    while (out < samples) {
        size_t got = 0;
        if (i2s_channel_read(s_rx, s_mic48, sizeof s_mic48, &got, 1000) != ESP_OK) break;
        size_t n = got / sizeof(int16_t);
        for (size_t i = 0; i < n; i++) {
            /* box-average decimation 48k -> 16k: cheap, and the codec's own
             * low-pass already band-limits below 8 kHz */
            s_dec_acc += s_mic48[i];
            if (++s_dec_n == MIC_DECIM) {
                int16_t v = (int16_t)(s_dec_acc / MIC_DECIM);
                s_dec_acc = 0;
                s_dec_n = 0;
                if (out < samples) pcm16k[out++] = v;
            }
        }
        (void)s_dec_phase;
        if (out >= samples) break;
    }
    return out;
}
