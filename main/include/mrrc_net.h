#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "ui.h"

/* Radio state as the link layer keeps it; memory channels are stored separately. */
typedef struct {
    int32_t  freq_hz, vfo_a_hz, vfo_b_hz;
    char     vfo, mode_name[12], band_name[8];
    int      s_meter;              /* 0..255 */
    char     s_unit[12];
    int      af_gain, filter_hz, scope_span;
    int      tx_status;            /* 0 RX, 1 TX, 2 TUNE */
    float    power_w, swr, alc_pct;
    float    id_amps, vd_volts;   /* PA drain / supply, real during TX */
    bool     radio_online;
    uint32_t seq, meter_seq;
} mrrc_state_t;

void mrrc_net_start(void);
bool mrrc_net_up(void);
int  mrrc_net_rssi(void);
const char *mrrc_net_peer(void);
const char *mrrc_net_peer_family(void);
esp_err_t mrrc_net_ap_start(void);
bool mrrc_net_ap_on(void);
const char *mrrc_net_ap_ssid(void);
void mrrc_state_lock(void);
void mrrc_state_unlock(void);

/* Copy the last known state (+ spectrum) for one UI frame. */
void mrrc_net_snapshot(mrrc_state_t *out, uint8_t *spec, uint32_t *spec_seq,
                       bool *link_up);

/* Downlink audio frames received so far. */
uint32_t mrrc_net_audio_frames(void);
uint32_t mrrc_net_send_fail(void);
uint32_t mrrc_net_ws_drops(void);

/* Spectrum delivery counters: frames accepted, frames rejected as too short,
 * and the byte length of the last one (852 = [chan][version][850]). */
void mrrc_net_ws_stats(uint32_t *spec_ok, uint32_t *spec_short, uint32_t *last_len);

/* Binary frame on the same socket (uplink audio), and the TX control pair. */
bool mrrc_net_send_bin(const void *data, size_t len);
void mrrc_net_send_txhb(void);
bool mrrc_net_set_ptt(bool on);
bool mrrc_net_tx_busy(void);

/* Ask the server to tune the radio.  Sent both while dragging (throttled) and
 * once on release, so the VFO lands on the value the finger left behind even if
 * an intermediate message was dropped. */
#define MRRC_MAX_CH 6

typedef struct {
    int     slot;
    int32_t freq_hz;
    char    mode[8];
    char    label[20];
} mrrc_chan_t;

/* Memory channels as pushed by the server (holes are dropped, so the index here
 * is NOT the slot index — slot is). */
int  mrrc_net_channels(const mrrc_chan_t **out);
void mrrc_net_recall_channel(int idx);

void mrrc_net_set_freq(int32_t hz);
void mrrc_net_set_mode(const char *name);
void mrrc_net_set_span(int idx);
