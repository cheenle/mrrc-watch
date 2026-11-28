/*
 * MRRC link — Wi-Fi + one /WSterminal WebSocket.
 *
 * Protocol taken from the MRRC-Passport terminal (cheenle/mrrc-passport,
 * main/mrrc_net.c), which is the same protocol the 1.54" firmware speaks over
 * four sockets, collapsed into one:
 *
 *   POST /api/auth/login {"password":...}      -> {"ok":true,"token":"..."}
 *   wss://host:port/WSterminal?token=<token>   (token in the query: a browser
 *                                               WebSocket cannot set headers,
 *                                               so the server reads ?token=)
 *   on connect:  {"type":"spectrumCaps","profile":"high"}
 *                {"type":"audioCaps","profile":"pcm16"}
 *   text frames: fullState {data:{...}} / stateUpdate {fields:{...}} / value /
 *                error / onlineUsers (ignored — it is the first frame)
 *   binary frames (op_code 0x02), first byte is the channel:
 *                [0x00] downlink audio, then the codec tag
 *                [0x02] spectrum: [0x02][version][850 bins]
 *
 * Audio is the next stage; this module only draws the screen, so the 0x00
 * frames are counted and dropped.
 */
#include "board.h"
#include "mrrc_audio.h"
#include "mrrc_cfg.h"
#include "mrrc_net.h"
#include "ui.h"

#include <stdio.h>
#include <string.h>

#include "cJSON.h"
#include "esp_event.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_tls.h"
#include "esp_wifi.h"
#include "esp_websocket_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "net";

#define WS_BUF_SIZE    8192
#define WS_TASK_STACK  7168
#define WS_FRAME_MAX   6144        /* fullState measures ~5.5 KB */
#define TOKEN_MAX      256

static const mrrc_cfg_t *s_cfg;
static esp_websocket_client_handle_t s_ws;
static SemaphoreHandle_t s_lock;      /* guards g_state / g_spec */
/* Serialises every write to the socket.
 *
 * esp_websocket_client's send path is not thread-safe, and this firmware sends
 * from three tasks: the WebSocket event task (caps on connect), the app task
 * (tune / PTT / mode / span) and the uplink audio task (a 642-byte frame every
 * 20 ms plus the txhb).  Without this lock the client's internal state gets
 * corrupted and the board reboots every ~80 s under interaction — which is
 * exactly what the server log showed (Terminal client connected/disconnected
 * on a roughly 75 s cycle). */
static SemaphoreHandle_t s_send_mtx;
static char s_token[TOKEN_MAX];
static char s_auth[TOKEN_MAX + 32];
static char s_acc[WS_FRAME_MAX];
static volatile bool s_up;
static volatile bool s_wifi_up;
static int s_rssi = -127;
/* Uplink send failures and socket drops: the two numbers that explain a
 * transmission that stops in the middle. */
static uint32_t s_send_fail, s_ws_drops;

/* Snapshot the UI renders from.  The WebSocket task writes it, the UI task
 * copies it under the lock. */
static mrrc_state_t g_state;
static uint8_t g_spec[MRRC_BINS];
static volatile uint32_t g_spec_seq;
static volatile uint32_t g_state_seq;
static uint32_t s_rx_audio_frames;
static uint32_t s_spec_frames, s_spec_short, s_last_spec_len;
static volatile bool s_tx_busy;        /* half duplex: radio is not receiving */

/* Memory channels, as the server keeps them ("memChannels": six slots, holes
 * allowed).  Recalled with a single memRecall message so the poll cycle cannot
 * capture a half-applied state — the server's own comment says frequency, then
 * mode, then frequency again. */
static mrrc_chan_t s_chan[MRRC_MAX_CH];
static int s_chan_n;

void mrrc_state_lock(void)   { if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY); }
void mrrc_state_unlock(void) { if (s_lock) xSemaphoreGive(s_lock); }

bool mrrc_net_up(void) { return s_up; }
int  mrrc_net_rssi(void) { return s_rssi; }

static void bump_main(void)  { g_state_seq++; }
static void bump_meter(void) { g_state.meter_seq++; }

/* ── field application (same mapping as the Passport, minus the channels) ── */
static void apply_field(const char *k, cJSON *v)
{
    mrrc_state_t *st = &g_state;

    if (!strcmp(k, "active_freq") && cJSON_IsNumber(v)) {
        st->freq_hz = (int32_t)v->valuedouble; bump_main();
    } else if (!strcmp(k, "vfo_a_freq") && cJSON_IsNumber(v)) {
        st->vfo_a_hz = (int32_t)v->valuedouble;
    } else if (!strcmp(k, "vfo_b_freq") && cJSON_IsNumber(v)) {
        st->vfo_b_hz = (int32_t)v->valuedouble;
    } else if (!strcmp(k, "active_vfo") && cJSON_IsString(v)) {
        st->vfo = v->valuestring[0] ? v->valuestring[0] : 'A';
        int32_t want = (st->vfo == 'B') ? st->vfo_b_hz : st->vfo_a_hz;
        if (want) { st->freq_hz = want; }
        bump_main();
    } else if ((!strcmp(k, "mode_display") || !strcmp(k, "mode_name")) && cJSON_IsString(v)) {
        snprintf(st->mode_name, sizeof st->mode_name, "%s", v->valuestring);
        bump_main();
    } else if ((!strcmp(k, "band_name") || !strcmp(k, "band")) && cJSON_IsString(v)) {
        snprintf(st->band_name, sizeof st->band_name, "%s", v->valuestring);
    } else if (!strcmp(k, "s_meter") && cJSON_IsNumber(v)) {
        st->s_meter = (int)v->valuedouble; bump_meter();
    } else if (!strcmp(k, "s_unit") && cJSON_IsString(v)) {
        snprintf(st->s_unit, sizeof st->s_unit, "%s", v->valuestring); bump_meter();
    } else if (!strcmp(k, "af_gain") && cJSON_IsNumber(v)) {
        st->af_gain = (int)v->valuedouble; bump_meter();
    } else if (!strcmp(k, "filter_hz") && cJSON_IsNumber(v)) {
        st->filter_hz = (int)v->valuedouble; bump_meter();
    } else if (!strcmp(k, "scope_span") && cJSON_IsNumber(v)) {
        st->scope_span = (int)v->valuedouble; bump_main();
    } else if (!strcmp(k, "tx_status") && cJSON_IsNumber(v)) {
        st->tx_status = (int)v->valuedouble; bump_main(); bump_meter();
    } else if (!strcmp(k, "is_transmitting") && cJSON_IsBool(v)) {
        st->tx_status = cJSON_IsTrue(v) ? 1 : 0; bump_main(); bump_meter();
    } else if (!strcmp(k, "power_watts") && cJSON_IsNumber(v)) {
        st->power_w = (float)v->valuedouble; bump_meter();
    } else if (!strcmp(k, "id_amps") && cJSON_IsNumber(v)) {
        st->id_amps = (float)v->valuedouble; bump_meter();
    } else if (!strcmp(k, "vd_volts") && cJSON_IsNumber(v)) {
        st->vd_volts = (float)v->valuedouble; bump_meter();
    } else if (!strcmp(k, "alc_pct") && cJSON_IsNumber(v)) {
        st->alc_pct = (float)v->valuedouble; bump_meter();
    } else if (!strcmp(k, "swr_ratio") && cJSON_IsNumber(v)) {
        st->swr = (float)v->valuedouble; bump_meter();
    } else if (!strcmp(k, "serial_connected") && cJSON_IsBool(v)) {
        st->radio_online = cJSON_IsTrue(v); bump_main();
    }
}

static void apply_object(cJSON *obj)
{
    if (!cJSON_IsObject(obj)) return;
    for (cJSON *it = obj->child; it; it = it->next) {
        apply_field(it->string, it);
    }
}

static void handle_json(const char *json, int len)
{
    cJSON *root = cJSON_ParseWithLength(json, (size_t)len);
    if (!root) {
        ESP_LOGW(TAG, "bad JSON (%d B)", len);
        return;
    }
    const cJSON *t = cJSON_GetObjectItem(root, "type");
    const char *type = cJSON_IsString(t) ? t->valuestring : "";

    mrrc_state_lock();
    if (!strcmp(type, "fullState")) {
        apply_object(cJSON_GetObjectItem(root, "data"));
        g_state_seq++;
    } else if (!strcmp(type, "stateUpdate")) {
        apply_object(cJSON_GetObjectItem(root, "fields"));
    } else if (!strcmp(type, "value")) {
        const cJSON *f = cJSON_GetObjectItem(root, "field");
        if (cJSON_IsString(f)) {
            apply_field(f->valuestring, cJSON_GetObjectItem(root, "value"));
        }
    } else if (!strcmp(type, "error")) {
        const cJSON *m = cJSON_GetObjectItem(root, "message");
        if (cJSON_IsString(m)) {
            ESP_LOGW(TAG, "server error: %s", m->valuestring);
            ui_toast(m->valuestring);      /* the operator needs to see a refusal */
        }
    } else if (!strcmp(type, "memChannels")) {
        const cJSON *arr = cJSON_GetObjectItem(root, "channels");
        s_chan_n = 0;
        if (cJSON_IsArray(arr)) {
            int i = 0;
            for (const cJSON *it = arr->child; it && s_chan_n < MRRC_MAX_CH; it = it->next, i++) {
                if (!cJSON_IsObject(it)) continue;
                const cJSON *f = cJSON_GetObjectItem(it, "freq");
                const cJSON *m = cJSON_GetObjectItem(it, "mode");
                const cJSON *l = cJSON_GetObjectItem(it, "label");
                mrrc_chan_t *c = &s_chan[s_chan_n];
                memset(c, 0, sizeof *c);
                c->slot = i;
                c->freq_hz = cJSON_IsNumber(f) ? (int32_t)f->valuedouble : 0;
                if (cJSON_IsString(m)) snprintf(c->mode, sizeof c->mode, "%.7s", m->valuestring);
                if (cJSON_IsString(l)) snprintf(c->label, sizeof c->label, "%.19s", l->valuestring);
                s_chan_n++;
            }
        }
        ESP_LOGI(TAG, "memory channels: %d", s_chan_n);
    } else if (!strcmp(type, "onlineUsers") || !strcmp(type, "audioCaps")) {
        /* informational */
    } else {
        ESP_LOGD(TAG, "unhandled type '%s'", type);
    }
    mrrc_state_unlock();
    cJSON_Delete(root);
}

/* ── WebSocket events ────────────────────────────────────────────── */
static void ws_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    esp_websocket_event_data_t *ev = (esp_websocket_event_data_t *)data;

    switch (id) {
    case WEBSOCKET_EVENT_CONNECTED:
        ESP_LOGI(TAG, "/WSterminal connected");
        s_up = true;
        /* strlen, not a guessed constant: the spectrumCaps message is 40 bytes
         * and sending 41 handed the server a frame with a trailing NUL, which
         * it rejected silently — no error, and no spectrum ever arrived
         * (measured: spec_ok stayed 0 while audio frames flowed). */
        static const char k_caps[] =
            "{\"type\":\"spectrumCaps\",\"profile\":\"high\"}";
        static const char k_audio[] =
            "{\"type\":\"audioCaps\",\"profile\":\"pcm16\"}";
        /* s_up is not set yet, so send_text_locked() would refuse: take the
         * lock directly for the two handshake frames. */
        if (s_send_mtx) xSemaphoreTake(s_send_mtx, portMAX_DELAY);
        esp_websocket_client_send_text(s_ws, k_caps, (int)strlen(k_caps),
                                       pdMS_TO_TICKS(500));
        esp_websocket_client_send_text(s_ws, k_audio, (int)strlen(k_audio),
                                       pdMS_TO_TICKS(500));
        /* Ask for the memory channels: they are pushed on request, not in the
         * initial fullState. */
        esp_websocket_client_send_text(s_ws, "{\"type\":\"memLoadAll\"}",
                                       (int)strlen("{\"type\":\"memLoadAll\"}"),
                                       pdMS_TO_TICKS(500));
        if (s_send_mtx) xSemaphoreGive(s_send_mtx);
        break;

    case WEBSOCKET_EVENT_DISCONNECTED:
        s_ws_drops++;
        ESP_LOGW(TAG, "/WSterminal disconnected (#%u)", (unsigned)s_ws_drops);
        s_up = false;
        break;

    case WEBSOCKET_EVENT_DATA:
        if (!ev) break;

        if (ev->op_code == 0x02 && ev->data_ptr && ev->data_len > 1) {
            const uint8_t *p = (const uint8_t *)ev->data_ptr;
            if (p[0] == 0x02) {
                /* [0x02][version][850 bins] (the server prepends the channel
                 * byte to the same frame /WSspectrum sends). */
                size_t n = (size_t)ev->data_len - 2;
                s_last_spec_len = (uint32_t)ev->data_len;
                if (s_tx_busy) break;   /* stale before it is drawn */
                if (n >= MRRC_BINS) {
                    s_spec_frames++;
                    mrrc_state_lock();
                    memcpy(g_spec, p + 2, MRRC_BINS);
                    g_spec_seq++;
                    mrrc_state_unlock();
                } else {
                    s_spec_short++;
                }
            } else if (p[0] == 0x00) {
                /* Skip the channel byte: mrrc_audio_feed works from the codec
                 * tag onward. */
                s_rx_audio_frames++;
                mrrc_audio_feed(p + 1, (size_t)ev->data_len - 1);
            }
            break;
        }

        if (ev->op_code != 0x01 || ev->payload_len <= 0 || !ev->data_ptr) break;
        if (ev->payload_len > WS_FRAME_MAX) {
            ESP_LOGW(TAG, "text frame too big: %d B", ev->payload_len);
            break;
        }
        if (ev->payload_offset == 0) memset(s_acc, 0, sizeof s_acc);
        memcpy(s_acc + ev->payload_offset, ev->data_ptr, (size_t)ev->data_len);
        if (ev->payload_offset + ev->data_len < ev->payload_len) break;
        handle_json(s_acc, ev->payload_len);
        break;

    case WEBSOCKET_EVENT_ERROR:
        ESP_LOGW(TAG, "/WSterminal transport error");
        s_up = false;
        break;

    default:
        break;
    }
}

/* ── Wi-Fi ───────────────────────────────────────────────────────── */
static void wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        s_wifi_up = false;
        ESP_LOGW(TAG, "wifi disconnected, retrying");
        esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)data;
        ESP_LOGI(TAG, "got ip " IPSTR, IP2STR(&ev->ip_info.ip));
        s_wifi_up = true;
    }
}

static esp_err_t wifi_start(void)
{
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                        wifi_event, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                        wifi_event, NULL, NULL));

    wifi_config_t wc = { 0 };
    snprintf((char *)wc.sta.ssid, sizeof wc.sta.ssid, "%.31s", s_cfg->ssid);
    snprintf((char *)wc.sta.password, sizeof wc.sta.password, "%.63s", s_cfg->pass);
    wc.sta.threshold.authmode = WIFI_AUTH_OPEN;
    wc.sta.pmf_cfg.capable = true;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wc));
    /* No modem sleep.  The uplink is a sustained 256 kbit/s (642 B every 20 ms)
     * while keyed, and MIN_MODEM parks the radio between DTIM beacons: measured
     * on this link the socket died a few seconds into a transmission and the
     * server logged "Terminal client disconnected during TX! Forcing RX."
     * WIFI_PS_NONE costs idle power, which the backlight already dominates. */
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
    ESP_ERROR_CHECK(esp_wifi_start());
    /* 40 MHz when the AP allows it: the uplink is a 256 kbit/s sustained stream
     * and doubling the airtime per frame is the cheapest way to keep it alive on
     * a weak link.  Harmless when the AP is 20 MHz-only. */
    esp_err_t bw = esp_wifi_set_bandwidth(WIFI_IF_STA, WIFI_BW_HT40);
    ESP_LOGI(TAG, "wifi STA -> %s (HT40 %s)", s_cfg->ssid,
             bw == ESP_OK ? "ok" : "refused");
    return ESP_OK;
}

/* ── login ───────────────────────────────────────────────────────── */
static bool login(void)
{
    char url[128];
    snprintf(url, sizeof url, "https://%s:%d/api/auth/login", s_cfg->host, s_cfg->port);
    char body[96];
    snprintf(body, sizeof body, "{\"password\":\"%s\"}", s_cfg->srv_pass);

    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = 8000,
        /* the box serves a self-signed certificate (issuer == subject) */
        .skip_cert_common_name_check = true,
        .crt_bundle_attach = NULL,
    };
    esp_http_client_handle_t cli = esp_http_client_init(&cfg);
    if (!cli) return false;
    esp_http_client_set_header(cli, "Content-Type", "application/json");
    esp_http_client_set_post_field(cli, body, (int)strlen(body));

    char resp[384] = { 0 };
    int code = -1;
    if (esp_http_client_open(cli, (int)strlen(body)) == ESP_OK) {
        esp_http_client_write(cli, body, (int)strlen(body));
        esp_http_client_fetch_headers(cli);
        int n = esp_http_client_read(cli, resp, sizeof resp - 1);
        if (n > 0) resp[n] = 0;
        code = esp_http_client_get_status_code(cli);
    }
    esp_http_client_close(cli);
    esp_http_client_cleanup(cli);

    if (code != 200) {
        ESP_LOGE(TAG, "login failed (HTTP %d) %s", code, resp);
        return false;
    }
    cJSON *root = cJSON_Parse(resp);
    if (!root) return false;
    cJSON *tok = cJSON_GetObjectItem(root, "token");
    bool ok = cJSON_IsString(tok) && tok->valuestring[0];
    if (ok) {
        snprintf(s_token, sizeof s_token, "%s", tok->valuestring);
        snprintf(s_auth, sizeof s_auth, "Authorization: Bearer %s\r\n", s_token);
        ESP_LOGI(TAG, "logged in");
    }
    cJSON_Delete(root);
    return ok;
}

static void ws_start(void)
{
    if (s_ws) return;
    char uri[320];
    /* Token in the query, as the server reads ws.query_params; the header is
     * sent as well so either server version is satisfied. */
    snprintf(uri, sizeof uri, "wss://%.63s:%d/WSterminal?token=%.200s",
             s_cfg->host, s_cfg->port, s_token);

    esp_websocket_client_config_t cfg = {
        .uri = uri,
        .headers = s_auth,
        .buffer_size = WS_BUF_SIZE,
        .task_stack = WS_TASK_STACK,
        .reconnect_timeout_ms = 500,
        .network_timeout_ms = 10000,
        .ping_interval_sec = 15,
        .pingpong_timeout_sec = 25,
        .skip_cert_common_name_check = true,
    };
    s_ws = esp_websocket_client_init(&cfg);
    if (!s_ws) {
        ESP_LOGE(TAG, "ws init failed");
        return;
    }
    esp_websocket_register_events(s_ws, WEBSOCKET_EVENT_ANY, ws_event, NULL);
    esp_websocket_client_start(s_ws);
}

/* ── supervisor ──────────────────────────────────────────────────── */
static void net_task(void *arg)
{
    wifi_start();
    int64_t last_rssi = 0;

    while (1) {
        int64_t now = esp_timer_get_time() / 1000;

        if (now - last_rssi > 5000) {
            last_rssi = now;
            wifi_ap_record_t ap;
            if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) s_rssi = ap.rssi;
        }

        if (s_wifi_up && !s_token[0]) {
            if (!login()) {
                vTaskDelay(pdMS_TO_TICKS(10000));
                continue;
            }
        }
        if (s_wifi_up && s_token[0]) ws_start();

        vTaskDelay(pdMS_TO_TICKS(500));
    }
}

void mrrc_net_start(void)
{
    s_cfg = mrrc_cfg_load();
    s_lock = xSemaphoreCreateMutex();
    s_send_mtx = xSemaphoreCreateMutex();
    memset(&g_state, 0, sizeof g_state);
    g_state.swr = 1.0f;
    g_state.power_w = 0;
    g_state.freq_hz = 0;
    snprintf(g_state.mode_name, sizeof g_state.mode_name, "---");
    xTaskCreatePinnedToCore(net_task, "net", 8192, NULL, 5, NULL, 0);
}

void mrrc_net_snapshot(mrrc_state_t *out, uint8_t *spec, uint32_t *spec_seq,
                       bool *link_up)
{
    if (!out) return;
    mrrc_state_lock();
    *out = g_state;
    if (spec) memcpy(spec, g_spec, MRRC_BINS);
    if (spec_seq) *spec_seq = g_spec_seq;
    mrrc_state_unlock();
    if (link_up) *link_up = s_up;
}

uint32_t mrrc_net_audio_frames(void) { return s_rx_audio_frames; }

uint32_t mrrc_net_send_fail(void) { return s_send_fail; }
uint32_t mrrc_net_ws_drops(void) { return s_ws_drops; }

void mrrc_net_ws_stats(uint32_t *spec_ok, uint32_t *spec_short, uint32_t *last_len)
{
    if (spec_ok) *spec_ok = s_spec_frames;
    if (spec_short) *spec_short = s_spec_short;
    if (last_len) *last_len = s_last_spec_len;
}

/* ── transmit path ──────────────────────────────────────────────── */
/* Every send goes through these two, and they are the only places that talk to
 * esp_websocket_client_send_* after the handshake. */
static bool send_text_locked(const char *txt)
{
    if (!s_ws || !s_up || !txt) return false;
    if (!s_send_mtx) return false;
    xSemaphoreTake(s_send_mtx, portMAX_DELAY);
    int r = esp_websocket_client_send_text(s_ws, txt, (int)strlen(txt),
                                           pdMS_TO_TICKS(400));
    xSemaphoreGive(s_send_mtx);
    return r >= 0;
}
bool mrrc_net_send_bin(const void *data, size_t len)
{
    if (!s_ws || !s_up || !data || !s_send_mtx) return false;
    xSemaphoreTake(s_send_mtx, portMAX_DELAY);
    int r = esp_websocket_client_send_bin(s_ws, (const char *)data, (int)len,
                                          pdMS_TO_TICKS(600));
    xSemaphoreGive(s_send_mtx);
    if (r < 0) {
        if ((s_send_fail++ % 20) == 0) {
            ESP_LOGW(TAG, "uplink send failed (%u so far)", (unsigned)s_send_fail);
        }
        return false;
    }
    return true;
}

void mrrc_net_send_txhb(void)
{
    bool ok = send_text_locked("{\"type\":\"txhb\"}");
    ESP_LOGI(TAG, "txhb sent=%d", ok);
}

void mrrc_net_set_ptt(bool on)
{
    if (!s_ws || !s_up) return;
    char b[64];
    snprintf(b, sizeof b, "{\"type\":\"set\",\"field\":\"ptt\",\"value\":%s}",
             on ? "true" : "false");
    send_text_locked(b);
    s_tx_busy = on;
    ESP_LOGI(TAG, "PTT %s", on ? "ON" : "OFF");
    if (on) mrrc_net_send_txhb();     /* capability declaration */
}

bool mrrc_net_tx_busy(void) { return s_tx_busy; }

void mrrc_net_set_freq(int32_t hz)
{
    if (!s_ws || !s_up) return;
    char b[80];
    snprintf(b, sizeof b, "{\"type\":\"set\",\"field\":\"freq\",\"value\":%ld}",
             (long)hz);
    send_text_locked(b);
}

void mrrc_net_set_mode(const char *name)
{
    if (!s_ws || !s_up || !name) return;
    char b[80];
    snprintf(b, sizeof b, "{\"type\":\"set\",\"field\":\"mode\",\"value\":\"%.7s\"}",
             name);
    send_text_locked(b);
    ESP_LOGI(TAG, "mode -> %s", name);
}

void mrrc_net_set_span(int idx)
{
    if (!s_ws || !s_up) return;
    char b[64];
    snprintf(b, sizeof b, "{\"type\":\"set\",\"field\":\"scope_span\",\"value\":%d}", idx);
    send_text_locked(b);
    ESP_LOGI(TAG, "span -> %d", idx);
}

int mrrc_net_channels(const mrrc_chan_t **out)
{
    if (out) *out = s_chan;
    return s_chan_n;
}

void mrrc_net_recall_channel(int idx)
{
    if (idx < 0 || idx >= s_chan_n) return;
    const mrrc_chan_t *c = &s_chan[idx];
    char b[160];
    snprintf(b, sizeof b,
             "{\"type\":\"memRecall\",\"freq\":%ld,\"mode\":\"%.7s\"}",
             (long)c->freq_hz, c->mode);
    send_text_locked(b);
    ESP_LOGI(TAG, "recall %d: %.19s (%ld %s)", idx, c->label, (long)c->freq_hz, c->mode);
}
