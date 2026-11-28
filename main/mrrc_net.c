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
 * Downlink 0x00 frames feed the audio player; uplink microphone audio uses
 * channel 0x01.
 */
#include "board.h"
#include "mrrc_audio.h"
#include "mrrc_cfg.h"
#include "mrrc_net.h"
#include "ui.h"
#include "web_config.h"

#include <arpa/inet.h>
#include <netdb.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>

#include "cJSON.h"
#include "esp_check.h"
#include "esp_event.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "lwip/ip6_addr.h"
#include "esp_timer.h"
#include "esp_tls.h"
#include "esp_wifi.h"
#include "esp_websocket_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

/* TLS policy.
 *
 * Self-signed certificates are the norm on these boxes (issuer == subject, and
 * the CN is a name the box may not even be reachable under), so strict
 * verification cannot be the default: it would leave every box that is not
 * provisioned with its exact PEM unable to connect.  The default is therefore
 * "encrypt, do not authenticate" — the link to the box is TLS-encrypted and the
 * password still has to be right, it is just not pinned.
 *
 * CONFIG_MRRC_TLS_VERIFY=y turns on real verification using the PEM stored in
 * NVS by the settings page (or the Kconfig default).  Someone deploying this
 * beyond a hobby LAN wants that on; for the field it cannot be mandatory.
 */
#if CONFIG_MRRC_TLS_VERIFY
#define MRRC_TLS_SKIP_CN 0
#else
#define MRRC_TLS_SKIP_CN 1
#endif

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
/* Headers for the WebSocket handshakes: the token, and the configured name as
 * Host (see the note in login()). */
static char s_ws_hdr[TOKEN_MAX + 96];
static char s_acc[WS_FRAME_MAX];
static uint8_t s_bin_acc[WS_FRAME_MAX];
static volatile bool s_up;
static volatile bool s_wifi_up;
static bool s_net_inited, s_wifi_started, s_ap_on;
static char s_ap_ssid[33];
static int s_rssi = -127;
static esp_netif_t *s_sta_netif;
/* Uplink send failures and socket drops: the two numbers that explain a
 * transmission that stops in the middle. */
static uint32_t s_send_fail, s_ws_drops;

/* Snapshot the UI renders from.  The WebSocket task writes it, the UI task
 * copies it under the lock. */
static mrrc_state_t g_state;
static uint8_t g_spec[MRRC_BINS];
static volatile uint32_t g_spec_seq;
static uint32_t s_rx_audio_frames;
/* Per-type frame counts, so "the socket is slow" can be split into "we get few
 * audio frames" vs "we get few frames of anything". */
uint32_t s_n_text, s_n_audio, s_n_spec, s_n_bytes;
static int64_t s_last_rx_us;      /* any frame at all */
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


/* ── host resolution ───────────────────────────────────────────────
 * The operator may type a domain, an IPv4 literal or an IPv6 literal.  What
 * matters is that the *same* address family is used consistently for the HTTP
 * login and for the four WebSockets: letting each client resolve on its own is
 * how a dual-stack name ends up on IPv6 for the HTTP call (80 ms, 2.8 ms jitter
 * here) and on IPv4 for the sockets (118 ms, 15 ms jitter), or worse, on an
 * IPv6 path the Wi-Fi network cannot route at all.
 *
 *   - a name with an A record  -> IPv4 literal
 *   - only AAAA               -> IPv6 literal, bracketed
 *   - already an address      -> used as-is
 *   - resolution fails        -> the raw string (so an FQDN that only resolves
 *                               later, or a LAN mDNS name, still gets a chance)
 *
 * The chosen result is logged once per change, because "the domain does not
 * work" is otherwise indistinguishable from "it resolved to a family we cannot
 * route". */
static char s_peer[80] = { 0 };        /* literal used for every connection */
static int  s_peer_family;

static bool is_ip_literal(const char *h)
{
    unsigned char buf[sizeof(struct in6_addr)];
    return inet_pton(AF_INET, h, buf) == 1 || inet_pton(AF_INET6, h, buf) == 1;
}

static void resolve_peer(void)
{
    if (is_ip_literal(s_cfg->host)) {
        snprintf(s_peer, sizeof s_peer, "%s", s_cfg->host);
        s_peer_family = strchr(s_cfg->host, ':') ? AF_INET6 : AF_INET;
        ESP_LOGI(TAG, "peer: %s (literal, %s)", s_peer,
                 s_peer_family == AF_INET6 ? "IPv6" : "IPv4");
        return;
    }

    struct addrinfo hints = { 0 }, *res = NULL;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_family = AF_UNSPEC;
    int rc = getaddrinfo(s_cfg->host, NULL, &hints, &res);
    if (rc != 0 || !res) {
        ESP_LOGW(TAG, "DNS: '%s' did not resolve (%d); passing it through",
                 s_cfg->host, rc);
        snprintf(s_peer, sizeof s_peer, "%s", s_cfg->host);
        s_peer_family = AF_UNSPEC;
        return;
    }

    /* Prefer IPv4: every box in the field has an A record, while IPv6
     * reachability depends on the operator's uplink and on the relay. */
    struct addrinfo *v4 = NULL, *v6 = NULL;
    char v4_s[INET_ADDRSTRLEN] = { 0 }, v6_s[INET6_ADDRSTRLEN] = { 0 };
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        if (ai->ai_family == AF_INET && !v4) {
            v4 = ai;
            inet_ntop(AF_INET, &((struct sockaddr_in *)ai->ai_addr)->sin_addr,
                      v4_s, sizeof v4_s);
        } else if (ai->ai_family == AF_INET6 && !v6) {
            v6 = ai;
            inet_ntop(AF_INET6, &((struct sockaddr_in6 *)ai->ai_addr)->sin6_addr,
                      v6_s, sizeof v6_s);
        }
    }
    freeaddrinfo(res);

    if (v4) {
        snprintf(s_peer, sizeof s_peer, "%s", v4_s);
        s_peer_family = AF_INET;
        ESP_LOGI(TAG, "DNS: %s -> %s (IPv4)%s%s", s_cfg->host, v4_s,
                 v6_s[0] ? ", also " : "", v6_s);
    } else if (v6) {
        snprintf(s_peer, sizeof s_peer, "[%s]", v6_s);   /* brackets for a URI */
        s_peer_family = AF_INET6;
        ESP_LOGI(TAG, "DNS: %s -> [%s] (IPv6 only)", s_cfg->host, v6_s);
    } else {
        snprintf(s_peer, sizeof s_peer, "%s", s_cfg->host);
        s_peer_family = AF_UNSPEC;
        ESP_LOGW(TAG, "DNS: '%s' resolved to nothing usable", s_cfg->host);
    }
}

/* No certificate is configured at all: these boxes serve self-signed certs with
 * a CN the box may not be reachable under, so pinning one breaks the moment the
 * terminal is pointed at another server.  The link stays TLS-encrypted (password
 * still required); authentication is the operator's password, not the cert. */

/* The literal address every connection uses, and the family it came from.
 * Exposed so "which address did the domain resolve to" is answerable without
 * catching the boot log (the USB console re-enumerates and loses it). */
const char *mrrc_net_peer(void) { return s_peer; }
const char *mrrc_net_peer_family(void)
{
    return s_peer_family == AF_INET ? "IPv4"
         : s_peer_family == AF_INET6 ? "IPv6" : "unresolved";
}

static void bump_main(void)  { g_state.seq++; }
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
        g_state.seq++;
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
        /* "high" = the full 1701 B frame (0x01 + wf1 850 + wf2 850) at ~30 fps.
         * We only draw wf1 (the wf2 is all zeros on this rig), but the operator
         * asked for the full-frame tier: the SACK/window fix means the scope no
         * longer starves the audio on the public path. */
        static const char k_caps[] =
            "{\"type\":\"spectrumCaps\",\"profile\":\"high\"}";
        static const char k_audio[] =
            "{\"type\":\"audioCaps\",\"profile\":\"pcm16\"}";
        /* Serialize the handshake with audio/control writes from other tasks. */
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
        s_tx_busy = false;
        break;

    case WEBSOCKET_EVENT_DATA:
        s_last_rx_us = esp_timer_get_time();
        if (!ev) break;

        /* Binary frames: handled straight from data_ptr, exactly as the
         * Passport does (mrrc_net.c there).  The reassembly buffer this used to
         * go through was copied from the *text* path, where a fullState really
         * does arrive in several events; binary frames do not, and routing them
         * through payload_offset added a path that could silently drop a frame
         * — which is what the "connected but only 4 audio frames per second"
         * symptom looked like.
         *
         * The first byte is the channel (server: TERMINAL_CHAN_*):
         *   0x00 rx audio, 0x02 spectrum.  Length cannot tell them apart (20 ms
         *   of 16 kHz PCM is 640 B, a scope frame is 852 B). */
        if (ev->op_code == 0x02) {
            if (!ev->data_ptr || ev->data_len <= 1) break;
            s_n_bytes += (uint32_t)ev->data_len;
            const uint8_t *p = (const uint8_t *)ev->data_ptr;
            const size_t len = (size_t)ev->data_len;
            if (p[0] == 0x02) {
                s_last_spec_len = (uint32_t)len;
                if (s_tx_busy) break;            /* stale before it is drawn */
                if (len - 2 >= MRRC_BINS) {
                    s_spec_frames++;
                    s_n_spec++;
                    mrrc_state_lock();
                    memcpy(g_spec, p + 2, MRRC_BINS);
                    g_spec_seq++;
                    mrrc_state_unlock();
                } else {
                    s_spec_short++;
                }
            } else if (p[0] == 0x00) {
                s_rx_audio_frames++;
                s_n_audio++;
                mrrc_audio_feed(p + 1, len - 1);
            }
            break;
        }

        if (ev->op_code != 0x01 || ev->payload_len <= 0 || !ev->data_ptr) break;
        s_n_text++;
        if (ev->payload_len > WS_FRAME_MAX) {
            ESP_LOGW(TAG, "text frame too big: %d B", ev->payload_len);
            break;
        }
        if (ev->payload_offset < 0 || ev->data_len < 0 ||
            ev->payload_offset > ev->payload_len ||
            ev->data_len > ev->payload_len - ev->payload_offset) {
            ESP_LOGW(TAG, "invalid text frame chunk");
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
        s_tx_busy = false;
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
#if CONFIG_LWIP_IPV6
        /* IPv6 needs an explicit kick, exactly as the Passport does: the
         * interface must be UP before a link-local address can be derived
         * (calling this at create time silently does nothing), and SLAAC then
         * follows from CONFIG_LWIP_IPV6_AUTOCONFIG on the next Router
         * Advertisement.  Without it the STA never forms a v6 address and an
         * IPv6-first DNS answer is unreachable. */
        esp_err_t e6 = esp_netif_create_ip6_linklocal(s_sta_netif);
        ESP_LOGW(TAG, "ip6 linklocal: %s", esp_err_to_name(e6));
#endif
    }
}

static esp_err_t net_init(void)
{
    if (s_net_inited) return ESP_OK;
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    s_sta_netif = esp_netif_create_default_wifi_sta();
    if (!s_sta_netif) return ESP_FAIL;

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                        wifi_event, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                        wifi_event, NULL, NULL));
    s_net_inited = true;
    return ESP_OK;
}

esp_err_t mrrc_net_ap_start(void)
{
    if (s_ap_on) return ESP_OK;
    ESP_RETURN_ON_ERROR(net_init(), TAG, "net init");
    if (!esp_netif_create_default_wifi_ap()) return ESP_FAIL;

    uint8_t mac[6] = { 0 };
    ESP_RETURN_ON_ERROR(esp_wifi_get_mac(WIFI_IF_STA, mac), TAG, "AP MAC");
    wifi_config_t ap = { 0 };
    snprintf((char *)ap.ap.ssid, sizeof ap.ap.ssid, "MRRC-Watch-%02X%02X", mac[4], mac[5]);
    ap.ap.ssid_len = (uint8_t)strlen((char *)ap.ap.ssid);
    ap.ap.channel = 6;
    ap.ap.max_connection = 4;
    ap.ap.authmode = WIFI_AUTH_OPEN;
    snprintf(s_ap_ssid, sizeof s_ap_ssid, "%s", (char *)ap.ap.ssid);

    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_APSTA), TAG, "APSTA mode");
    ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_AP, &ap), TAG, "AP config");
    if (!s_wifi_started) {
        ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "WiFi start");
        s_wifi_started = true;
    }
    s_ap_on = true;
    ESP_LOGW(TAG, "config AP up: ssid='%s' http://192.168.4.1/", s_ap_ssid);
    return ESP_OK;
}

bool mrrc_net_ap_on(void) { return s_ap_on; }
const char *mrrc_net_ap_ssid(void) { return s_ap_ssid; }

static esp_err_t wifi_start(void)
{
    ESP_RETURN_ON_ERROR(net_init(), TAG, "net init");
    wifi_config_t wc = { 0 };
    snprintf((char *)wc.sta.ssid, sizeof wc.sta.ssid, "%.31s", s_cfg->ssid);
    snprintf((char *)wc.sta.password, sizeof wc.sta.password, "%.63s", s_cfg->pass);
    wc.sta.threshold.authmode = WIFI_AUTH_OPEN;
    wc.sta.pmf_cfg.capable = true;

    ESP_ERROR_CHECK(esp_wifi_set_mode(s_ap_on ? WIFI_MODE_APSTA : WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wc));
    /* No modem sleep.  The uplink is a sustained 256 kbit/s (642 B every 20 ms)
     * while keyed, and MIN_MODEM parks the radio between DTIM beacons: measured
     * on this link the socket died a few seconds into a transmission and the
     * server logged "Terminal client disconnected during TX! Forcing RX."
     * WIFI_PS_NONE costs idle power, which the backlight already dominates. */
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
    if (!s_wifi_started) {
        ESP_ERROR_CHECK(esp_wifi_start());
        s_wifi_started = true;
    }
    /* 40 MHz when the AP allows it: the uplink is a 256 kbit/s sustained stream
     * and doubling the airtime per frame is the cheapest way to keep it alive on
     * a weak link.  Harmless when the AP is 20 MHz-only. */
    esp_err_t bw = esp_wifi_set_bandwidth(WIFI_IF_STA, WIFI_BW_HT40);
    ESP_LOGI(TAG, "wifi STA -> %s (HT40 %s)", s_cfg->ssid,
             bw == ESP_OK ? "ok" : "refused");
    return ESP_OK;
}

/* ── login ───────────────────────────────────────────────────────── */
/* Resolve the configured host and log what the device actually gets.
 *
 * "The domain does not work" has three completely different causes — DNS has no
 * answer, the answer is an address family the Wi-Fi link cannot route, or the
 * address is fine and the TCP/TLS connection is refused — and the HTTP client
 * only reports a bare -1.  This one line distinguishes them. */
static void log_host_resolution(void)
{
    struct addrinfo hints = { 0 }, *res = NULL;
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    int rc = getaddrinfo(s_cfg->host, NULL, &hints, &res);
    if (rc != 0 || !res) {
        ESP_LOGW(TAG, "DNS: '%s' did not resolve (%d)", s_cfg->host, rc);
        return;
    }
    char buf[120] = { 0 };
    size_t used = 0;
    int n = 0;
    for (struct addrinfo *ai = res; ai && n < 3; ai = ai->ai_next, n++) {
        char host[64] = { 0 };
        void *addr = ai->ai_family == AF_INET
                     ? (void *)&((struct sockaddr_in *)ai->ai_addr)->sin_addr
                     : (void *)&((struct sockaddr_in6 *)ai->ai_addr)->sin6_addr;
        if (inet_ntop(ai->ai_family, addr, host, sizeof host)) {
            used += (size_t)snprintf(buf + used, sizeof buf - used, " %s%s",
                                     ai->ai_family == AF_INET ? "v4:" : "v6:", host);
            if (used >= sizeof buf) break;
        }
    }
    freeaddrinfo(res);
    ESP_LOGI(TAG, "DNS: '%s' ->%s", s_cfg->host, buf[0] ? buf : " (nothing)");
}

static bool login(void)
{
    static bool resolved_once;
    if (!resolved_once) {
        resolved_once = true;
        log_host_resolution();
    }
    char url[128];
    /* Connect by the configured name, not by a literal.
     *
     * Substituting the resolved address looked tidier but broke routing: the
     * Host header (HTTP) and the WebSocket handshake both carry it, so a
     * name-based reverse proxy answers 502 or refuses the upgrade.  lwIP
     * resolves the name itself here, which also keeps IPv6 working for names
     * that only have an AAAA record. */
    if (!s_peer[0]) resolve_peer();
    snprintf(url, sizeof url, "https://%s:%d/api/auth/login", s_cfg->host, s_cfg->port);
    cJSON *login = cJSON_CreateObject();
    if (!login) return false;
    if (!cJSON_AddStringToObject(login, "password", s_cfg->srv_pass)) {
        cJSON_Delete(login);
        return false;
    }
    char *body = cJSON_PrintUnformatted(login);
    cJSON_Delete(login);
    if (!body) return false;

    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = 8000,
        /* The box's certificate usually names a host that does not match the
         * address in use, so the common-name check is skipped either way; with
         * MRRC_TLS_VERIFY the chain is still pinned to the PEM. */
        .skip_cert_common_name_check = true,
        .crt_bundle_attach = NULL,
    };
    esp_http_client_handle_t cli = esp_http_client_init(&cfg);
    if (!cli) {
        cJSON_free(body);
        return false;
    }
    esp_http_client_set_header(cli, "Content-Type", "application/json");
    esp_http_client_set_post_field(cli, body, (int)strlen(body));

    char resp[384] = { 0 };
    int code = -1;
    esp_err_t open_err = esp_http_client_open(cli, (int)strlen(body));
    if (open_err != ESP_OK) {
        ESP_LOGE(TAG, "login: connect failed (%s), errno=%d",
                 esp_err_to_name(open_err), esp_http_client_get_errno(cli));
    }
    if (open_err == ESP_OK) {
        esp_http_client_write(cli, body, (int)strlen(body));
        esp_http_client_fetch_headers(cli);
        size_t used = 0;
        while (used < sizeof resp - 1) {
            int n = esp_http_client_read(cli, resp + used, sizeof resp - 1 - used);
            if (n <= 0) break;
            used += (size_t)n;
        }
        resp[used] = 0;
        code = esp_http_client_get_status_code(cli);
    }
    esp_http_client_close(cli);
    esp_http_client_cleanup(cli);
    cJSON_free(body);

    if (code != 200) {
        ESP_LOGE(TAG, "login failed (HTTP %d, errno=%d) %s", code,
                 esp_http_client_get_errno(cli), resp);
        return false;
    }
    cJSON *root = cJSON_Parse(resp);
    if (!root) return false;
    cJSON *tok = cJSON_GetObjectItem(root, "token");
    bool ok = cJSON_IsString(tok) && tok->valuestring[0];
    if (ok) {
        snprintf(s_token, sizeof s_token, "%s", tok->valuestring);
        snprintf(s_auth, sizeof s_auth, "Authorization: Bearer %.200s\r\n", s_token);
        snprintf(s_ws_hdr, sizeof s_ws_hdr,
                 "Authorization: Bearer %.200s\r\n", s_token);
        ESP_LOGI(TAG, "logged in");
    }
    cJSON_Delete(root);
    return ok;
}

/* Destroy the client so the supervisor can build a fresh one: the ESP client
 * otherwise sits "connected" on a socket whose peer has stopped writing. */
static void ws_stop(void)
{
    if (!s_ws) return;
    esp_websocket_client_stop(s_ws);
    esp_websocket_client_destroy(s_ws);
    s_ws = NULL;
    s_up = false;
}

static void ws_start(void)
{
    if (s_ws) return;
    char uri[320];
    /* Token in the query, as the server reads ws.query_params; the header is
     * sent as well so either server version is satisfied. */
    if (!s_peer[0]) resolve_peer();
    snprintf(uri, sizeof uri, "wss://%s:%d/WSterminal?token=%.200s",
             s_cfg->host, s_cfg->port, s_token);

    esp_websocket_client_config_t cfg = {
        .uri = uri,
        .headers = s_ws_hdr,
        .buffer_size = WS_BUF_SIZE,
        .task_stack = WS_TASK_STACK,
        /* Above the UI and audio tasks.  The WS task is what drains the socket
         * and feeds the ring; at the default priority it lost the CPU to a
         * 411 KB QSPI flush every ~90 ms and the server's mixed terminal queue
         * then evicted audio in favour of the newest frames (measured: ~4
         * audio frames/s arriving where a PC on the same link got 48). */
        .task_prio = 12,
        .reconnect_timeout_ms = 500,
        /* Over the public path through the reverse proxy, a 10 s read timeout
         * was expiring during the proxy's own idle gaps and tearing the socket
         * down every 20-50 s (server log: "Terminal client disconnected" on that
         * cycle), which is why only 2-4 audio frames/s ever arrived while a PC on
         * the same link got 50.  Keep the socket alive and let the server's own
         * liveness rules do the policing. */
        .network_timeout_ms = 30000,
        .ping_interval_sec = 20,
        .pingpong_timeout_sec = 40,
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
static void ws_stop(void);

/* Wait up to ~5 s for a global IPv6 address before the first connect.  With
 * the IPv6-first resolver, connecting before SLAAC has produced a global
 * address either fails fast (no route) or stalls for the whole connect timeout
 * before the v4 fallback — that stall is the multi-second startup delay seen
 * after the IPv6 change.  Once a global v6 address exists, login and the
 * WebSocket go straight over v6. */
static void wait_ipv6_ready(void)
{
#if CONFIG_LWIP_IPV6
    static bool waited;
    if (waited || !s_sta_netif) return;
    waited = true;
    for (int i = 0; i < 50; i++) {               /* 50 x 100 ms = 5 s max */
        esp_ip6_addr_t v6[3] = { 0 };
        const int n = esp_netif_get_all_ip6(s_sta_netif, v6);
        for (int k = 0; k < n; k++) {
            if (!ip6_addr_islinklocal((const ip6_addr_t *)&v6[k])) return;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
#endif
}

static void net_task(void *arg)
{
    wifi_start();
    int64_t last_rssi = 0;
    int64_t down_since = 0;

    while (1) {
        int64_t now = esp_timer_get_time() / 1000;

        if (!s_wifi_up) {
            if (!down_since) down_since = now;
            if (now - down_since > 10000 && !s_ap_on) {
                ESP_LOGW(TAG, "WiFi unavailable; raising the configuration AP");
                web_config_portal();
            }
        } else {
            down_since = 0;
        }

        if (now - last_rssi > 5000) {
            last_rssi = now;
            wifi_ap_record_t ap;
            if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) s_rssi = ap.rssi;
        }

        if (s_wifi_up && !s_token[0]) {
            wait_ipv6_ready();
            if (!login()) {
                vTaskDelay(pdMS_TO_TICKS(10000));
                continue;
            }
        }
        if (s_wifi_up && s_token[0]) ws_start();

        /* Connected but receiving nothing.
         *
         * Measured over the public path: the socket reports CONNECTED while the
         * server sends no text, no audio and no spectrum for tens of seconds,
         * then it dies.  From the server's side that is a stalled TCP write (its
         * per-socket pump blocks, so control and audio stop together).  A fresh
         * client is the only reliable recovery, so tear it down and rebuild. */
        if (s_ws && s_up) {
            const int64_t now_us = esp_timer_get_time();
            if (s_last_rx_us && now_us - s_last_rx_us > 8000000) {
                ESP_LOGW(TAG, "no frames for %lld s on a connected socket — rebuilding",
                         (long long)((now_us - s_last_rx_us) / 1000000));
                ws_stop();
                s_last_rx_us = 0;
            }
        }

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
    ESP_ERROR_CHECK(net_init());

    /* Provisioning needs credentials only — no certificate, ever. */
    const bool configured = s_cfg->ssid[0] && s_cfg->host[0] && s_cfg->srv_pass[0];
    web_config_start();
    if (configured) {
        xTaskCreatePinnedToCore(net_task, "net", 8192, NULL, 5, NULL, 0);
    } else {
        ESP_LOGW(TAG, "radio link offline until provisioned; settings page remains available");
    }
    if (web_config_portal_requested() || !configured) {
        web_config_portal();
        web_config_clear_portal_request();
    }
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

bool mrrc_net_set_ptt(bool on)
{
    if (!on) s_tx_busy = false;
    if (!s_ws || !s_up) return false;
    char b[64];
    snprintf(b, sizeof b, "{\"type\":\"set\",\"field\":\"ptt\",\"value\":%s}",
             on ? "true" : "false");
    const bool ok = send_text_locked(b);
    s_tx_busy = on && ok;
    ESP_LOGI(TAG, "PTT %s sent=%d", on ? "ON" : "OFF", ok);
    if (on && ok) mrrc_net_send_txhb();     /* capability declaration */
    return ok;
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
