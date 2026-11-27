#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    char ssid[36];
    char pass[68];
    char host[64];
    int  port;
    char srv_pass[68];
} mrrc_cfg_t;

/* Reads NVS once and returns the (static) config.  Compiled Kconfig values are
 * the defaults; present NVS keys win. */
const mrrc_cfg_t *mrrc_cfg_load(void);
