# Diagnosing "stutters on WAN, fine on LAN"

The bug is never where it sounds. Measure the **arrival rate** and the
**server-side queue**, both sides, before touching code.

## 1. Device side: per-frame arrival counter

Log, every 5 s, the delta of a frame counter incremented in the WebSocket DATA
handler (binary audio frames, *before* the jitter buffer):

```
ws/s: text=12 audio=250 spec=0 bytes=163710
```

- `audio=250 / 5 s = 50/s` with 20 ms frames is realtime. Steady 50/s = the
  socket is fine; any remaining stutter is the jitter buffer.
- `audio=0` for several windows while `link=1` = the socket reports CONNECTED
  but the peer has stopped writing. Add a silence watchdog (rebuild after ~8 s)
  and fix the TLS/ACK config, don't shorten `network_timeout_ms`.

## 2. Server side: per-socket mailbox

If the server has a per-socket queue, log on disconnect the two numbers that
separate the two ways media goes missing:

```
Terminal media losses: 70s, audio 3500 frames (50.0/s) dropped 1435 (8.6s),
max pump stall 4 ms, max queue wait 7 ms
```

- `dropped` large (30-40 %) = the device reads slower than production, the
  server queue overflows, and that overflow **is** the stutter.
- `max pump stall` large (seconds) = one `send` blocked because the device's
  TCP window closed — the device stopped reading for seconds.
- `max pump stall` small **and** `max queue wait` small but `dropped` large =
  look again: the drops happen in a burst where the producer enqueues faster
  than the pump drains, or the queue maxsize is too small for the burst.

## 3. The smoking-gun log line

`transport_base: esp_tls_conn_read error, errno=No more processes` then
`transport_ws: Requested to read 2, actually read 0 bytes`:

- `No more processes` = `EAGAIN` (errno 11), not a process error. It is a
  partial TLS record read → `mbedtls_ssl_read` returned `WANT_READ`.
- Fix: `MBEDTLS_SSL_IN_CONTENT_LEN=16384` (see the config reference). Do not
  "fix" it by shortening `network_timeout_ms`.

## 4. Which layer to suspect, by symptom

| Symptom | Layer | Fix |
|---|---|---|
| steady low arrival (5/s) on WAN, fine on LAN | TCP window/scaling | `WND_DEFAULT` + `WND_SCALE` |
| burst (87/s) then silence (0/s) cycle | loss recovery | `SACK_OUT`, `OOSEQ_MAX_PBUFS` |
| `errno=No more processes` then disconnect | TLS record fragmentation | `SSL_IN_CONTENT_LEN=16384` |
| arrival ~50/s but still stutters | jitter buffer | frame-level ring sized to the stall |
| server drops 30%+ with high pump stall | device reads slowly | TCP window + ACK config |
| reboots every ~80 s under interaction | WS client thread safety | serialize all sends |

## Method

1. Measure arrival rate on the device (steady? bursty? rate?).
2. Measure the server mailbox (drops? pump stall? queue wait?).
3. Apply the config block, rebuild with `sdkconfig` deleted, re-measure.
4. Only after arrival is steady ~50/s, tune the jitter buffer.
