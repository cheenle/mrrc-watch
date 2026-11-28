/*
 * Configuration — NVS keys shared with the MRRC-Passport terminal.
 *
 *   ssid, pass, host, port, srv_pass      (namespace "mrrc")
 *
 * The settings page additionally stores tls_cert, mic_gain, volume and
 * backlight in the same namespace.  Credentials never belong in tracked files.
 */
#include "mrrc_cfg.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "cfg";
static mrrc_cfg_t s_cfg;

static void decode_cert(char *out, size_t out_size, const char *src)
{
    size_t n = 0;
    while (*src && n + 1 < out_size) {
        if (*src == '|') {
            out[n++] = '\n';
            src++;
        } else if (src[0] == '\\' && src[1] == 'n') {
            out[n++] = '\n';
            src += 2;
        } else {
            out[n++] = *src++;
        }
    }
    out[n] = 0;
}

static void nvs_defaults(mrrc_cfg_t *c)
{
    memset(c, 0, sizeof *c);
    snprintf(c->ssid, sizeof c->ssid, "%s", CONFIG_MRRC_WIFI_SSID);
    snprintf(c->pass, sizeof c->pass, "%s", CONFIG_MRRC_WIFI_PASSWORD);
    snprintf(c->host, sizeof c->host, "%s", CONFIG_MRRC_SERVER_HOST);
    c->port = CONFIG_MRRC_SERVER_PORT;
    snprintf(c->srv_pass, sizeof c->srv_pass, "%s", CONFIG_MRRC_SERVER_PASSWORD);
    decode_cert(c->cert_pem, sizeof c->cert_pem, CONFIG_MRRC_SERVER_CERT_PEM);
    c->mic_gain_db = CONFIG_MRRC_MIC_GAIN_DB;
    c->volume = 60;
    c->backlight = 80;
}

const mrrc_cfg_t *mrrc_cfg_load(void)
{
    nvs_defaults(&s_cfg);

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }

    nvs_handle_t h;
    if (nvs_open("mrrc", NVS_READONLY, &h) != ESP_OK) {
        ESP_LOGI(TAG, "no NVS config, using compiled defaults (wifi '%s', server %s:%d)",
                 s_cfg.ssid, s_cfg.host, s_cfg.port);
        return &s_cfg;
    }

    char tmp[96];
    size_t n = sizeof tmp;
    if (nvs_get_str(h, "ssid", tmp, &n) == ESP_OK && tmp[0]) {
        snprintf(s_cfg.ssid, sizeof s_cfg.ssid, "%.35s", tmp);
    }
    n = sizeof tmp;
    if (nvs_get_str(h, "pass", tmp, &n) == ESP_OK) {
        snprintf(s_cfg.pass, sizeof s_cfg.pass, "%.67s", tmp);
    }
    n = sizeof tmp;
    if (nvs_get_str(h, "host", tmp, &n) == ESP_OK && tmp[0]) {
        snprintf(s_cfg.host, sizeof s_cfg.host, "%.63s", tmp);
    }
    int32_t p = 0;
    if (nvs_get_i32(h, "port", &p) == ESP_OK && p > 0 && p < 65536) s_cfg.port = (int)p;
    n = sizeof tmp;
    if (nvs_get_str(h, "srv_pass", tmp, &n) == ESP_OK) {
        snprintf(s_cfg.srv_pass, sizeof s_cfg.srv_pass, "%.67s", tmp);
    }

    static char cert[MRRC_CERT_MAX];
    n = sizeof cert;
    if (nvs_get_str(h, "tls_cert", cert, &n) == ESP_OK) {
        decode_cert(s_cfg.cert_pem, sizeof s_cfg.cert_pem, cert);
    }

    int32_t v;
    if (nvs_get_i32(h, "mic_gain", &v) == ESP_OK && v >= 0 && v <= 36) {
        s_cfg.mic_gain_db = (int)v;
    }
    if (nvs_get_i32(h, "volume", &v) == ESP_OK && v >= 0 && v <= 100) {
        s_cfg.volume = (int)v;
    }
    if (nvs_get_i32(h, "backlight", &v) == ESP_OK && v >= 5 && v <= 100) {
        s_cfg.backlight = (int)v;
    }
    nvs_close(h);

    ESP_LOGI(TAG, "config: wifi '%s', server %s:%d (NVS overrides compiled defaults)",
             s_cfg.ssid, s_cfg.host, s_cfg.port);
    return &s_cfg;
}

esp_err_t mrrc_cfg_save(const mrrc_cfg_t *cfg)
{
    if (!cfg) return ESP_ERR_INVALID_ARG;
    nvs_handle_t h;
    esp_err_t err = nvs_open("mrrc", NVS_READWRITE, &h);
    if (err != ESP_OK) return err;

#define SAVE_STR(key, value) do { \
    err = nvs_set_str(h, key, value); \
    if (err != ESP_OK) goto out; \
} while (0)
#define SAVE_I32(key, value) do { \
    err = nvs_set_i32(h, key, value); \
    if (err != ESP_OK) goto out; \
} while (0)

    SAVE_STR("ssid", cfg->ssid);
    SAVE_STR("pass", cfg->pass);
    SAVE_STR("host", cfg->host);
    SAVE_I32("port", cfg->port);
    SAVE_STR("srv_pass", cfg->srv_pass);
    SAVE_STR("tls_cert", cfg->cert_pem);
    SAVE_I32("mic_gain", cfg->mic_gain_db);
    SAVE_I32("volume", cfg->volume);
    SAVE_I32("backlight", cfg->backlight);
    err = nvs_commit(h);

out:
    nvs_close(h);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "saved: wifi '%s', server %s:%d", cfg->ssid, cfg->host, cfg->port);
    } else {
        ESP_LOGE(TAG, "save failed: %s", esp_err_to_name(err));
    }
#undef SAVE_STR
#undef SAVE_I32
    return err;
}
