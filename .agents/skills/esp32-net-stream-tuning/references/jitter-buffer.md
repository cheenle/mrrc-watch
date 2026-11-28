# Frame-level jitter buffer for bursty links

Once the socket delivers the right *average* rate, the remaining stutter comes
from *burstiness*: the network hands over several seconds of audio at once,
then nothing for several seconds. A raw-byte ring fails here in three ways:

- dropping raw **bytes** when full leaves the consumer reading a frame whose
  head was trimmed off → clicks, and the frame boundary is lost for the next
  read too;
- a ring sized to the *tick* (0.5 s) trims during bursts and starves during
  stalls no matter how fast the player is;
- no ceiling means it fills to full and then only corrupts.

## Design (ported from a Passport-class device, verified)

Store **length-prefixed frames** in the ring: `[len_hi][len_lo][payload]`. The
consumer never splits a packet, and trimming drops **whole frames**.

```c
#define RATE 16000
#define FRAME 320                      /* 20 ms of int16 */

/* size these to the measured stall, not the tick */
#define AUD_RB_BYTES    131072         /* 4 s — bridge a 3 s stall */
#define AUD_PREBUF_BYTES 5120          /* 160 ms before first write */
#define AUD_REBUFFER_US 400000LL       /* dry this long -> re-buffer */
#define AUD_TICK_BYTES  16384          /* one burst's headroom */
static size_t s_hi = 98304;            /* 3 s ceiling: trim above this */

/* whole-frame put: trim old frames from the front when over the ceiling */
static void rb_put(const uint8_t *d, size_t n) {
    if (!n || n > AUD_FRAME_MAX) return;
    if (xSemaphoreTake(s_mtx, pdMS_TO_TICKS(2)) != pdTRUE) return; /* 2ms, not 0 */
    if (s_used > s_hi) {
        const size_t trim_to = s_hi - AUD_TICK_BYTES;
        while (s_used > trim_to && s_used >= 2) {
            size_t len = (s_rb[s_r] << 8) | s_rb[(s_r+1) % AUD_RB_BYTES];
            if (len + 2 > s_used) break;
            s_r = (s_r + 2 + len) % AUD_RB_BYTES;
            s_used -= len + 2;
            s_trims++;                  /* whole frame dropped, no click */
        }
    }
    /* full: drop newest (steady) or oldest (recovery, keep freshest) */
    ...
    /* write 2-byte length header + payload */
}

/* whole-frame get */
static size_t rb_get(uint8_t *out, size_t max, TickType_t wait) {
    if (xSemaphoreTake(s_mtx, wait) != pdTRUE) return 0;
    if (s_used >= 2) {
        size_t n = (s_rb[s_r] << 8) | s_rb[(s_r+1) % AUD_RB_BYTES];
        if (n <= max && s_used >= n + 2) { /* copy n bytes, advance, return n */ }
    }
    xSemaphoreGive(s_mtx);
    return 0;
}
```

## Player loop (the part that makes it smooth)

```c
for (;;) {
    /* adaptive ceiling once a minute: trims dominate -> widen, repeats
     * dominate -> narrow (repeats mean starvation; wider only buys latency) */
    if (!s_playing) {
        bool ready = (s_used >= AUD_PREBUF_BYTES);
        if (!ready) { vTaskDelay(pdMS_TO_TICKS(5)); continue; }
        s_playing = true;
    }
    size_t n = rb_get(frame, sizeof frame, pdMS_TO_TICKS(100));
    if (!n) {
        if (last_n) {                       /* dry between bursts */
            bsp_write(last, last_n / 2);    /* repeat last frame: paces the
                                             * loop at 20 ms so it cannot
                                             * free-run and drain the ring */
            if (dry > AUD_REBUFFER_US) { s_playing = false; dry = 0; }
        }
        continue;
    }
    memcpy(last, frame, n); last_n = n;
    bsp_write((int16_t *)frame, n / 2);     /* blocking I2S write = the pace */
}
```

## Rules that took real measurement to learn

- **Repeat the last frame when dry, don't re-buffer immediately.** One repeat is
  20 ms of held audio; the alternative (re-prime the buffer) is a long silence.
  Only re-buffer after `AUD_REBUFFER_US` of continuous dryness.
- **Trim only *above* the ceiling, down to `ceiling - one_tick`.** Trimming at
  `ceiling - one_tick` directly made the ring hover just under the ceiling and
  trim every incoming frame (measured 153 trims/min → the "occasional stutter").
- **Adapt the ceiling, don't grow blindly.** A bigger ring on a link that
  already keeps up only adds latency; a 24 KB experiment on a smooth link sat
  permanently full and changed nothing.
- **The blocking I2S write *is* the pace.** If the player is slower than
  realtime, it is not the buffer — it is the write path or task priority. A
  player pinned to a core that a higher-priority socket task also uses will
  fall behind during bursts.
- **Stall flush:** if the stream is dead > ~1 s, flush the ring and re-prime —
  what is queued is stale, and replaying it then fighting the recovery burst
  with a full ring is worse.
