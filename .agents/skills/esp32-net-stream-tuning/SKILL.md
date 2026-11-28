---
name: esp32-net-stream-tuning
description: Diagnose and fix stuttering/lossy real-time streams (WebSocket audio, telemetry, video-ish data) on ESP32-S3/C3 over WAN, high-RTT, or lossy links. Use when an ESP32 stream works on LAN but stutters or drops over the public internet, or when esp_websocket_client/MBEDTLS/lwIP needs tuning.
---

# ESP32-S3/C3 network stream tuning

Real-time streaming on ESP32-S3/C3 (audio over `/WS*`, telemetry, any sustained
20-60 Hz binary feed) that is smooth on LAN but stutters over WAN is almost
never the application logic. It is the **lwIP + MBEDTLS + esp_websocket_client
stack not being tuned for high RTT / multi-hop / lossy paths**. The server is
the same in both cases; only latency, hop count, and packet loss differ, and
those hit three specific defaults.

## The three defaults that cause the stutter

1. **Small TCP window, no window scaling.** `LWIP_TCP_WND_DEFAULT` around 23 KB
   with `LWIP_WND_SCALE=n` caps data in flight. At 80-120 ms RTT this collapses
   throughput to a few KB/s — measured 5 frames/s delivered while the server
   sent 50/s. The rest sits in the tunnel/proxy, then arrives as a burst.

2. **Small MBEDTLS receive buffer.** `MBEDTLS_SSL_IN_CONTENT_LEN=6144` makes
   mbedtls split 16 KB TLS records. Over a lossy path a record arrives
   fragmented, `mbedtls_ssl_read` returns `WANT_READ`, the transport logs
   `esp_tls_conn_read error, errno=No more processes` (= `EAGAIN`, errno 11)
   and `esp_websocket_client` tears the socket down as "read 0 bytes".

3. **SACK disabled.** `LWIP_TCP_SACK_OUT=n` means one lost segment forces a
   whole-window retransmit → a "several seconds of burst (87 frames/s) then
   several seconds of silence (0/s)" cycle. This is the single biggest fix for
   lossy WAN links.

## Fix order (each step is cheap and measurable)

1. Apply the config block in `references/lwip-mbedtls-config.md`.
2. Rebuild with the **remote `sdkconfig` deleted first** (`rm -f sdkconfig` on
   the build host), otherwise stale values win over `sdkconfig.defaults`.
3. Measure arrival rate at the device and the server-side queue before/after
   (see `references/diagnostics.md`). The goal is a steady ~50 frames/s at the
   device (for 20 ms frames), not bursts.

## If it still stutters after the config fix

The remaining stutter is the **jitter buffer**, not the socket. A link that
delivers the right *average* but in multi-second bursts needs a frame-level
jitter buffer sized to the stall, not a raw-byte ring. Implement the design in
`references/jitter-buffer.md` (length-prefixed frames, adaptive high-water
mark, trim-with-headroom, repeat-last-frame). Measure the stall duration first,
then size the ring to it — a 0.5 s ring on a link with 5 s stalls will trim
during bursts and starve during stalls no matter what else you fix.

## esp_websocket_client pitfalls (apply always)

- **Not thread-safe.** Serialize every `send_text`/`send_bin` from all tasks
  through one mutex. Three tasks writing concurrently corrupts client state and
  reboots the board every ~80 s under interaction.
- **Binary frames: read `ev->data_ptr` / `ev->data_len` directly.** Do not route
  binary frames through the `payload_offset` reassembly buffer — that path is
  for *text* frames (a `fullState` JSON arrives in chunks). Binary frames do
  not, and routing them through reassembly silently drops frames.
- **EAGAIN ≠ dead link.** `errno=No more processes` is `EAGAIN` (a partial TLS
  record), not a peer close. Fix the MBEDTLS buffer, don't shorten timeouts.
- **A silence watchdog helps recovery.** Rebuild the client after N seconds of
  "connected but zero frames" — the ESP client reports CONNECTED while the peer
  has stopped writing.

## Read the references

- `references/lwip-mbedtls-config.md` — the exact Kconfig values and why.
- `references/diagnostics.md` — server-side vs device-side counters, and how to
  tell a backpressured socket from a stalled pump.
- `references/jitter-buffer.md` — the frame-level ring design with adaptive
  watermark.
