#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#define MRRC_CERT_MAX 4000

typedef struct {
    char ssid[36];
    char pass[68];
    char host[64];
    int  port;
    char srv_pass[68];
    char cert_pem[MRRC_CERT_MAX];
    int  mic_gain_db;
    int  volume;
    int  backlight;
} mrrc_cfg_t;

/* Reads NVS once and returns the (static) config.  Compiled Kconfig values are
 * the defaults; present NVS keys win. */
const mrrc_cfg_t *mrrc_cfg_load(void);
esp_err_t mrrc_cfg_save(const mrrc_cfg_t *cfg);
