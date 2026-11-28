# IDF 5.4 patches for IPv6-first with IPv4 fallback

The device connects to the box by hostname, and `ba4eg.mrrc.vlsc.net` has both
an A and an AAAA record.  The stock stack resolves AF_UNSPEC with IPv4 first,
so the faster/steadier IPv6 path was never used.  These two small patches to
the **build host's** `~/esp-idf` (5.4 — the one `build_on_radio.sh` uses; the
6.1 tree for the other project is untouched) make AF_UNSPEC prefer IPv6, and
make a v6 connect that fails fall back to v4 (e.g. when this STA has no global
v6 address).

They are NOT in this repo as git objects because they live inside the IDF
tree; re-apply after an IDF update. Both files keep `.bak-*` copies on the
build host (`netdb.c.bak-ipv6-first`, `esp_tls.c.bak-v6fallback`).

## 1. lwIP: AF_UNSPEC resolves IPv6 first

File: `components/lwip/lwip/src/api/netdb.c`, inside `lwip_getaddrinfo()`.

```diff
 #endif /* LWIP_IPV4 && LWIP_IPV6 */
     } else {
 #if LWIP_IPV4 && LWIP_IPV6
-      /* AF_UNSPEC: prefer IPv4 */
-      u8_t type = NETCONN_DNS_IPV4_IPV6;
+      /* AF_UNSPEC: prefer IPv6, fall back to IPv4 (mrrc-watch) */
+      u8_t type = NETCONN_DNS_IPV6_IPV4;
```

`NETCONN_DNS_IPV6_IPV4` = "resolve AAAA first, fall back to A only when there
is no AAAA" (DNS-level fallback, not connect-level).

## 2. esp-tls: connect-level IPv4 fallback

File: `components/esp-tls/esp_tls.c`.

Rename `tcp_connect` to `tcp_connect_af` and add an `esp_tls_addr_family_t
addr_family` parameter; delete the line that read `cfg->addr_family` (it is now
a parameter).  Then add this wrapper just before `esp_tls_low_level_conn`:

```c
/* IPv6-first with IPv4 fallback (mrrc-watch): AF_UNSPEC resolves v6 first
 * (lwIP netdb.c), but a host with an AAAA record is unreachable over v6 when
 * this STA has no global v6 address.  Retry the connect over AF_INET once. */
static inline esp_err_t tcp_connect(const char *host, int hostlen, int port, const esp_tls_cfg_t *cfg, esp_tls_error_handle_t error_handle, int *sockfd)
{
    esp_tls_addr_family_t af = (cfg != NULL) ? cfg->addr_family : ESP_TLS_AF_UNSPEC;
    esp_err_t ret = tcp_connect_af(host, hostlen, port, cfg, error_handle, sockfd, af);
    if (ret != ESP_OK && af == ESP_TLS_AF_UNSPEC) {
        ESP_LOGW(TAG, "connect via AF_UNSPEC failed (%s), retrying IPv4", esp_err_to_name(ret));
        ret = tcp_connect_af(host, hostlen, port, cfg, error_handle, sockfd, ESP_TLS_AF_INET);
    }
    return ret;
}
```

## Firmware side (already in this repo)

`sdkconfig.defaults` needs `CONFIG_LWIP_IPV6_AUTOCONFIG=y` so the STA forms a
link-local address, and `main/mrrc_net.c` calls
`esp_netif_create_ip6_linklocal(s_sta_netif)` in the `IP_EVENT_STA_GOT_IP`
handler (the Passport does exactly this — the interface must be UP before a
link-local address can be derived).  `/api/status` then reports `ipv6_count`
and the `ipv6[]` list to confirm the address actually arrived.
