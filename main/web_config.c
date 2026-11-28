#include "web_config.h"

#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include "board.h"
#include "mrrc_cfg.h"
#include "mrrc_net.h"
#include "ui.h"

#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "nvs.h"

extern const uint8_t index_html_start[] asm("_binary_index_html_start");
extern const uint8_t index_html_end[]   asm("_binary_index_html_end");

static const char *TAG = "web";
static httpd_handle_t s_httpd;
static bool s_dns_up;
static int  s_last_err;

#define NVS_NS     "mrrc"
#define PORTAL_KEY "portal"

static esp_err_t send_json(httpd_req_t *req, cJSON *root, const char *status)
{
    char *body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!body) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "json");
    httpd_resp_set_status(req, status ? status : "200 OK");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_sendstr(req, body);
    cJSON_free(body);
    return err;
}

static cJSON *err_json(const char *msg)
{
    cJSON *o = cJSON_CreateObject();
    if (o) {
        cJSON_AddBoolToObject(o, "ok", false);
        cJSON_AddStringToObject(o, "error", msg);
    }
    return o;
}

static char *body_str(httpd_req_t *req)
{
    if (req->content_len <= 0 || req->content_len > 6144) return NULL;
    char *buf = calloc(1, (size_t)req->content_len + 1);
    if (!buf) return NULL;
    size_t got = 0;
    while (got < req->content_len) {
        int n = httpd_req_recv(req, buf + got, req->content_len - got);
        if (n <= 0) {
            free(buf);
            return NULL;
        }
        got += (size_t)n;
    }
    buf[got] = 0;
    return buf;
}

static void restart_soon(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(900));
    esp_restart();
}

static void restart_later(void)
{
    xTaskCreate(restart_soon, "web_restart", 3072, NULL, 4, NULL);
}

static void portal_flag(bool on)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    if (on) nvs_set_u8(h, PORTAL_KEY, 1);
    else nvs_erase_key(h, PORTAL_KEY);
    nvs_commit(h);
    nvs_close(h);
}

bool web_config_portal_requested(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return false;
    uint8_t v = 0;
    bool on = nvs_get_u8(h, PORTAL_KEY, &v) == ESP_OK && v == 1;
    nvs_close(h);
    return on;
}

void web_config_clear_portal_request(void) { portal_flag(false); }

static esp_err_t index_get(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, (const char *)index_html_start,
                           (ssize_t)(index_html_end - index_html_start));
}

static esp_err_t status_get(httpd_req_t *req)
{
    cJSON *o = cJSON_CreateObject();
    if (!o) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "json");
    cJSON_AddStringToObject(o, "version", esp_app_get_description()->version);
    cJSON_AddBoolToObject(o, "link_up", mrrc_net_up());
    /* Which address the configured host resolved to, and its family. */
    cJSON_AddStringToObject(o, "peer", mrrc_net_peer());
    cJSON_AddStringToObject(o, "peer_family", mrrc_net_peer_family());
    cJSON_AddBoolToObject(o, "ap_on", mrrc_net_ap_on());
    cJSON_AddStringToObject(o, "ap_ssid", mrrc_net_ap_ssid());
    cJSON_AddNumberToObject(o, "uptime", (double)(esp_timer_get_time() / 1000000));

    wifi_ap_record_t ap = { 0 };
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        cJSON_AddStringToObject(o, "ssid", (const char *)ap.ssid);
        cJSON_AddNumberToObject(o, "rssi", ap.rssi);
    } else {
        cJSON_AddStringToObject(o, "ssid", "");
        cJSON_AddNumberToObject(o, "rssi", 0);
    }

    char ipbuf[16] = "";
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t ip = { 0 };
    if (sta && esp_netif_get_ip_info(sta, &ip) == ESP_OK && ip.ip.addr) {
        esp_ip4addr_ntoa(&ip.ip, ipbuf, sizeof ipbuf);
    } else {
        esp_netif_t *ap_netif = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
        if (ap_netif && esp_netif_get_ip_info(ap_netif, &ip) == ESP_OK) {
            esp_ip4addr_ntoa(&ip.ip, ipbuf, sizeof ipbuf);
        }
    }
    cJSON_AddStringToObject(o, "ip", ipbuf);

    /* All IPv6 addresses the STA holds (link-local + global), so "no global
     * v6 -> the router's Router Advertisements are not being accepted" is
     * visible from the settings page, not only from the boot log. */
    {
        esp_ip6_addr_t v6[3] = { 0 };
        const int n = sta ? esp_netif_get_all_ip6(sta, v6) : 0;
        char v6buf[3][46] = { 0 };
        cJSON *v6arr = cJSON_CreateArray();
        for (int i = 0; i < n && i < 3; i++) {
            inet_ntop(AF_INET6, &v6[i].addr, v6buf[i], sizeof v6buf[i]);
            cJSON_AddItemToArray(v6arr, cJSON_CreateString(v6buf[i]));
        }
        cJSON_AddNumberToObject(o, "ipv6_count", (double)n);
        cJSON_AddItemToObject(o, "ipv6", v6arr);
    }
    cJSON_AddNumberToObject(o, "heap_free", (double)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    cJSON_AddNumberToObject(o, "heap_min", (double)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));
    return send_json(req, o, NULL);
}

static esp_err_t config_get(httpd_req_t *req)
{
    static mrrc_cfg_t c;
    memcpy(&c, mrrc_cfg_load(), sizeof c);
    cJSON *o = cJSON_CreateObject();
    if (!o) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "json");
    cJSON_AddStringToObject(o, "ssid", c.ssid);
    cJSON_AddStringToObject(o, "host", c.host);
    cJSON_AddNumberToObject(o, "port", c.port);
    cJSON_AddBoolToObject(o, "wifi_pass_set", c.pass[0] != 0);
    cJSON_AddBoolToObject(o, "server_pass_set", c.srv_pass[0] != 0);
    cJSON_AddNumberToObject(o, "mic_gain_db", c.mic_gain_db);
    cJSON_AddNumberToObject(o, "volume", c.volume);
    cJSON_AddNumberToObject(o, "backlight", c.backlight);
    return send_json(req, o, NULL);
}

static bool json_int(const cJSON *root, const char *key, int min, int max, int *out)
{
    const cJSON *v = cJSON_GetObjectItem(root, key);
    if (!cJSON_IsNumber(v)) return false;
    int n = (int)v->valuedouble;
    if (n < min || n > max) return false;
    *out = n;
    return true;
}

static esp_err_t config_post(httpd_req_t *req)
{
    char *body = body_str(req);
    if (!body) return send_json(req, err_json("bad body"), "400 Bad Request");
    cJSON *root = cJSON_Parse(body);
    free(body);
    if (!root) return send_json(req, err_json("bad json"), "400 Bad Request");

    static mrrc_cfg_t c;
    memcpy(&c, mrrc_cfg_load(), sizeof c);
    const cJSON *j;
    if (cJSON_IsString((j = cJSON_GetObjectItem(root, "ssid")))) {
        snprintf(c.ssid, sizeof c.ssid, "%s", j->valuestring);
    }
    if (cJSON_IsString((j = cJSON_GetObjectItem(root, "wifi_pass"))) && j->valuestring[0]) {
        snprintf(c.pass, sizeof c.pass, "%s", j->valuestring);
    }
    if (cJSON_IsTrue(cJSON_GetObjectItem(root, "wifi_pass_clear"))) c.pass[0] = 0;
    if (cJSON_IsString((j = cJSON_GetObjectItem(root, "host")))) {
        snprintf(c.host, sizeof c.host, "%s", j->valuestring);
    }
    if (!json_int(root, "port", 1, 65535, &c.port)) {
        cJSON_Delete(root);
        return send_json(req, err_json("invalid port"), "400 Bad Request");
    }
    if (cJSON_IsString((j = cJSON_GetObjectItem(root, "server_pass"))) && j->valuestring[0]) {
        snprintf(c.srv_pass, sizeof c.srv_pass, "%s", j->valuestring);
    }
    if (!json_int(root, "mic_gain_db", 0, 36, &c.mic_gain_db) || c.mic_gain_db % 3 ||
        !json_int(root, "volume", 0, 100, &c.volume) ||
        !json_int(root, "backlight", 5, 100, &c.backlight)) {
        cJSON_Delete(root);
        return send_json(req, err_json("invalid device setting"), "400 Bad Request");
    }
    cJSON_Delete(root);

    if (!c.ssid[0] || !c.host[0] || !c.srv_pass[0]) {
        return send_json(req, err_json("SSID、服务器和密码不能为空"), "400 Bad Request");
    }
    esp_err_t err = mrrc_cfg_save(&c);
    if (err != ESP_OK) {
        return send_json(req, err_json(esp_err_to_name(err)), "500 Internal Server Error");
    }

    board_audio_set_volume(c.volume);
    board_display_brightness(c.backlight);
    portal_flag(false);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", true);
    cJSON_AddBoolToObject(o, "reboot", true);
    send_json(req, o, NULL);
    restart_later();
    return ESP_OK;
}

static esp_err_t reboot_post(httpd_req_t *req)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", true);
    send_json(req, o, NULL);
    restart_later();
    return ESP_OK;
}

static esp_err_t portal_post(httpd_req_t *req)
{
    portal_flag(true);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", true);
    send_json(req, o, NULL);
    restart_later();
    return ESP_OK;
}

static esp_err_t scan_get(httpd_req_t *req)
{
    wifi_scan_config_t sc = { .show_hidden = false };
    esp_err_t err = esp_wifi_scan_start(&sc, true);
    if (err != ESP_OK) return send_json(req, err_json("WiFi 扫描未就绪"), "200 OK");

    uint16_t n = 20;
    wifi_ap_record_t *aps = calloc(n, sizeof *aps);
    if (!aps) return send_json(req, err_json("no memory"), "200 OK");
    if (esp_wifi_scan_get_ap_records(&n, aps) != ESP_OK) n = 0;
    for (int i = 0; i < (int)n; i++) {
        for (int k = i + 1; k < (int)n; k++) {
            if (aps[k].rssi > aps[i].rssi) {
                wifi_ap_record_t tmp = aps[i];
                aps[i] = aps[k];
                aps[k] = tmp;
            }
        }
    }

    cJSON *o = cJSON_CreateObject();
    cJSON *list = cJSON_AddArrayToObject(o, "aps");
    for (int i = 0; i < (int)n; i++) {
        if (!aps[i].ssid[0]) continue;
        cJSON *a = cJSON_CreateObject();
        cJSON_AddStringToObject(a, "ssid", (const char *)aps[i].ssid);
        cJSON_AddNumberToObject(a, "rssi", aps[i].rssi);
        cJSON_AddNumberToObject(a, "ch", aps[i].primary);
        cJSON_AddBoolToObject(a, "secure", aps[i].authmode != WIFI_AUTH_OPEN);
        cJSON_AddItemToArray(list, a);
    }
    free(aps);
    return send_json(req, o, NULL);
}

static void dns_task(void *arg)
{
    (void)arg;
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) vTaskDelete(NULL);
    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(53),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(sock, (struct sockaddr *)&addr, sizeof addr) != 0) {
        close(sock);
        vTaskDelete(NULL);
    }

    uint8_t buf[512];
    for (;;) {
        struct sockaddr_in from;
        socklen_t flen = sizeof from;
        int len = recvfrom(sock, buf, sizeof buf, 0, (struct sockaddr *)&from, &flen);
        if (len < 12) continue;
        int qend = 12;
        while (qend < len && buf[qend] != 0) qend += buf[qend] + 1;
        qend += 5;
        if (qend > len) continue;
        uint16_t qtype = (uint16_t)((buf[qend - 4] << 8) | buf[qend - 3]);

        uint8_t out[600];
        int n = 0;
        out[n++] = buf[0]; out[n++] = buf[1];
        out[n++] = 0x81; out[n++] = 0x80;
        out[n++] = 0; out[n++] = 1;
        out[n++] = 0; out[n++] = qtype == 1 ? 1 : 0;
        out[n++] = 0; out[n++] = 0;
        out[n++] = 0; out[n++] = 0;
        memcpy(out + n, buf + 12, (size_t)(qend - 12));
        n += qend - 12;
        if (qtype == 1) {
            static const uint8_t answer[] = {
                0xC0, 0x0C, 0x00, 0x01, 0x00, 0x01,
                0x00, 0x00, 0x00, 0x3C, 0x00, 0x04, 192, 168, 4, 1,
            };
            memcpy(out + n, answer, sizeof answer);
            n += sizeof answer;
        }
        sendto(sock, out, (size_t)n, 0, (struct sockaddr *)&from, flen);
    }
}

static void web_start_httpd(void)
{
    if (s_httpd) return;
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.stack_size = 6144;
    cfg.max_uri_handlers = 12;
    /* Four browser sockets is plenty, and it matters: httpd_start() refuses to
     * run when max_open_sockets + 3 (its own listen/UDP sockets) exceeds
     * CONFIG_LWIP_MAX_SOCKETS, and it fails with a bare ESP_ERR_INVALID_ARG
     * (258) that looks like a memory problem but is not.  With the default 7
     * and LWIP_MAX_SOCKETS=8 this server could never start. */
    cfg.max_open_sockets = 4;
    cfg.lru_purge_enable = true;
    cfg.uri_match_fn = httpd_uri_match_wildcard;
    esp_err_t err = httpd_start(&s_httpd, &cfg);
    if (err != ESP_OK) {
        s_last_err = (int)err;
        ESP_LOGE(TAG, "HTTP server failed: %s", esp_err_to_name(err));
        s_httpd = NULL;
        return;
    }

    const httpd_uri_t uris[] = {
        { .uri = "/",           .method = HTTP_GET,  .handler = index_get },
        { .uri = "/config",     .method = HTTP_GET,  .handler = index_get },
        { .uri = "/api/status", .method = HTTP_GET,  .handler = status_get },
        { .uri = "/api/config", .method = HTTP_GET,  .handler = config_get },
        { .uri = "/api/config", .method = HTTP_POST, .handler = config_post },
        { .uri = "/api/scan",   .method = HTTP_GET,  .handler = scan_get },
        { .uri = "/api/portal", .method = HTTP_POST, .handler = portal_post },
        { .uri = "/api/reboot", .method = HTTP_POST, .handler = reboot_post },
    };
    for (size_t i = 0; i < sizeof uris / sizeof uris[0]; i++) {
        httpd_register_uri_handler(s_httpd, &uris[i]);
    }
    ESP_LOGI(TAG, "settings page up on :80");
}

void web_config_start(void)
{
    web_start_httpd();
    if (mrrc_net_ap_on() && !s_dns_up) {
        s_dns_up = true;
        xTaskCreate(dns_task, "web_dns", 3072, NULL, 3, NULL);
    }
}

/* Is the settings page actually serving?  There is no way to catch the boot
 * logs over USB after a re-enumeration, so this is printed in the periodic
 * status line instead. */
bool web_config_running(void) { return s_httpd != NULL; }
int  web_config_last_err(void) { return s_last_err; }

void web_config_portal(void)
{
    if (mrrc_net_ap_start() == ESP_OK) {
        web_config_start();
        ui_toast("CONFIG AP: MRRC-Watch");
    }
}
