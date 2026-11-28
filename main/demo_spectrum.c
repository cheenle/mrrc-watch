/*
 * Synthetic spectrum, used only until the first live WebSocket frame arrives.
 *
 * It matches the FT-710's real statistics: a noise floor around 80..95 of 255
 * with speech-independent ripple, plus a few drifting carriers that rise to
 * ~150.  That is exactly the range the UI's fixed 71/233 floor/ceiling mapping
 * is tuned for, so swapping this for real bins later will not change how the
 * scope looks.
 */
#include "ui.h"

#include <math.h>
#include <stdlib.h>

void demo_spectrum(uint8_t *bins, int n, uint32_t frame)
{
    static const int base[4] = { 210, 380, 470, 690 };
    static const int amp[4]  = { 55, 40, 62, 30 };

    float t = (float)frame * 0.06f;
    for (int i = 0; i < n; i++) {
        /* noise floor: 82 + ripple, deterministic per bin so it does not flicker */
        float v = 82.0f
                + 5.0f * sinf((float)i * 0.31f)
                + 4.0f * sinf((float)i * 0.07f + t * 0.6f)
                + (float)((i * 2654435761u) % 11) - 5.0f;

        for (int k = 0; k < 4; k++) {
            float centre = base[k] + 26.0f * sinf(t * 0.5f + (float)k * 1.7f);
            float d = ((float)i - centre) / 7.0f;
            v += (float)amp[k] * expf(-d * d);
        }
        /* one broad SSB "signal" that fades in and out */
        float env = 0.5f + 0.5f * sinf(t * 0.4f);
        float d = ((float)i - 300.0f) / 22.0f;
        v += 34.0f * env * expf(-d * d);

        if (v < 0) v = 0;
        if (v > 255) v = 255;
        bins[i] = (uint8_t)v;
    }
}
