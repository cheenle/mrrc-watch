#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Downlink: one binary frame body from the server, starting at the codec tag
 * (the channel byte is already stripped by mrrc_net). */
void mrrc_audio_feed(const uint8_t *data, size_t len);

/* Half duplex: drop downlink while keyed. */
void mrrc_audio_mute(bool on);

void mrrc_audio_start(void);

/* Uplink: stream microphone PCM16 at 16 kHz until tx_stop(). */
bool mrrc_audio_tx_start(void);
void mrrc_audio_tx_stop(void);
bool mrrc_audio_tx_active(void);

/* TX-chain diagnostics: peak/RMS/DC/clipping of the frames actually sent. */
void mrrc_audio_diag_reset(void);
void mrrc_audio_diag(uint32_t *frames, int32_t *peak, int32_t *rms, int32_t *dc,
                     uint32_t *clip, int32_t *peak_l, int32_t *peak_r);

void mrrc_audio_stats(uint32_t *play, uint32_t *tx, uint32_t *underrun,
                      uint32_t *dropped, size_t *queued);
