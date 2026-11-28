# lwIP + MBEDTLS config for high-RTT / lossy streams

Add to `sdkconfig.defaults` (ESP-IDF 5.x). Rebuild after deleting the remote
`build/sdkconfig` so defaults actually take effect.

```kconfig
# ── TCP: large window + window scaling (needs PSRAM for the buffers) ──
CONFIG_LWIP_TCP_SND_BUF_DEFAULT=65535
CONFIG_LWIP_TCP_WND_DEFAULT=65535
CONFIG_LWIP_TCP_RECVMBOX_SIZE=64        # recommended: TCP_WND/MSS + 2
CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP=y  # move WiFi/lwIP buffers to PSRAM
CONFIG_LWIP_WND_SCALE=y                 # depends on the line above
CONFIG_LWIP_TCP_RCV_SCALE=2             # effective window = 65535 << 2

# ── TCP: loss recovery — the single biggest WAN fix ──
CONFIG_LWIP_TCP_SACK_OUT=y              # retransmit lost segments, not the window
CONFIG_LWIP_TCP_OOSEQ_MAX_PBUFS=16      # tolerate reordering without dropping
# CONFIG_LWIP_TCP_HIGH_SPEED_RETRANSMISSION is y by default (RTO 1.5 s vs 3 s)

# ── TLS: full 16 KB records in one read ──
CONFIG_MBEDTLS_SSL_IN_CONTENT_LEN=16384
CONFIG_MBEDTLS_SSL_OUT_CONTENT_LEN=4096
CONFIG_MBEDTLS_DYNAMIC_BUFFER=y
```

## Why each one

| Setting | Symptom without it |
|---|---|
| `WND_DEFAULT` + `WND_SCALE` | Delivery collapses to a few frames/s on WAN; data arrives in bursts after stalling in the tunnel. |
| `SACK_OUT` | One lost packet → whole-window retransmit → "burst then silence" cycle, server-side queue overflow. |
| `OOSEQ_MAX_PBUFS` | Out-of-order segments dropped → retransmit storms on multi-hop paths. |
| `SSL_IN_CONTENT_LEN=16384` | `mbedtls_ssl_read` returns `WANT_READ` on fragmented 16 KB records → `errno=No more processes` (EAGAIN) → spurious socket teardown. |
| `RECVMBOX_SIZE` | lwIP core ↔ app mailbox full → received packets dropped. |

## Notes

- `SPIRAM_TRY_ALLOCATE_WIFI_LWIP` and `LWIP_WND_SCALE` are gated: window
  scaling is only available when WiFi/lwIP buffers go to PSRAM. On an S3 with
  octal PSRAM this is the standard config; on a C3 (no PSRAM) skip both and use
  a moderate `WND_DEFAULT` (e.g. 32768) with scaling off.
- `MBEDTLS_DYNAMIC_BUFFER=y` makes the 16 KB buffers allocate only when the TLS
  connection opens, so it does not permanently eat 32 KB of heap.
- `network_timeout_ms` / ping settings in `esp_websocket_client_config_t` do
  **not** fix this. The disconnect is EOF/EAGAIN from record fragmentation, not
  a timeout.

## Measured before/after (ESP32-S3, 80-120 ms RTT + reverse proxy + frp tunnel)

- before: device received **5 frames/s** (server sent 50/s); server dropped
  31-41 % of frames; reconnect every 8-30 s.
- after: device received **steady 50 frames/s**; no server drops; one reconnect
  per session. The `SACK_OUT` change alone converted the burst/stall cycle into
  a flat 50/s.
