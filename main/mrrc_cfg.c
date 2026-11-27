/*
 * Configuration — NVS keys shared with the MRRC-Passport terminal.
 *
 * The five keys are the ones the Passport reads (main/mrrc_cfg.c), so a board
 * provisioned by the box's /passport flashing page works here unchanged, and
 * vice versa:
 *
 *   ssid, pass, host, port, srv_pass      (namespace "mrrc")
 *
 * This build also compiles the same values in through Kconfig, so a fresh
 * board comes up on the bench network without provisioning; NVS wins over the
 * compiled defaults whenever it holds a value.
 */
#include "board.h"
#include "mrrc_cfg.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "cfg";
static mrrc_cfg_t s_cfg;

static void nvs_defaults(mrrc_cfg_t *c)
{
    snprintf(c->ssid, sizeof c->ssid, "%s", CONFIG_MRRC_WIFI_SSID);
    snprintf(c->pass, sizeof c->pass, "%s", CONFIG_MRRC_WIFI_PASSWORD);
    snprintf(c->host, sizeof c->host, "%s", CONFIG_MRRC_SERVER_HOST);
    c->port = CONFIG_MRRC_SERVER_PORT;
    snprintf(c->srv_pass, sizeof c->srv_pass, "%s", CONFIG_MRRC_SERVER_PASSWORD);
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

    size_t n;
    n = sizeof s_cfg.ssid;
    char tmp[96];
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
    nvs_close(h);

    ESP_LOGI(TAG, "config: wifi '%s', server %s:%d (NVS overrides compiled defaults)",
             s_cfg.ssid, s_cfg.host, s_cfg.port);
    return &s_cfg;
}
