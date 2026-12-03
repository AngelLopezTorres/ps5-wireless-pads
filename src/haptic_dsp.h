/* Converts PS5 DualSense haptic audio frames (16-bit signed LE stereo PCM,
 * as returned by libSceAvcap2's sceAvcap2ReadHaptic) into left/right rumble
 * intensities (0..255). Pure C with no OS dependencies so it can be unit-tested
 * on the host. */
#ifndef PH_HAPTIC_DSP_H
#define PH_HAPTIC_DSP_H

#include <stddef.h>
#include <stdint.h>

/* Analyses one raw haptic PCM buffer (interleaved int16_t L, R little-endian)
 * and writes rumble levels 0..255 to *left and *right. Returns 1 if any
 * non-silent vibration was detected, 0 if silent. */
int haptic_pcm_to_rumble(const uint8_t *pcm, size_t len, uint8_t *left, uint8_t *right);

#endif
