/* Converts PS5 DualSense haptic audio frames (16-bit signed LE stereo PCM @
 * 3000 Hz, as returned by libSceAvcap2's sceAvcap2ReadHaptic) into:
 *   1. Stereo 3-subframe dual-band (LF + HF) HD Rumble 2 parameters for the
 *      Nintendo Switch 2 Pro Controller's independent linear resonant actuators.
 *   2. Classic dual-motor rumble intensities (strong/weak, 0..255) for Xbox,
 *      DualShock 4, and DualSense controllers.
 *
 * Pure integer C with no OS or libm dependencies so it can be unit-tested on
 * the host. */
#ifndef PH_HAPTIC_DSP_H
#define PH_HAPTIC_DSP_H

#include "pad.h"

#include <stddef.h>
#include <stdint.h>

/* Persistent 1-pole crossover state per haptic stream (keeps LF/HF split
 * continuous across consecutive PCM chunks without boundary clicks). */
typedef struct {
    int32_t lp_l;
    int32_t lp_r;
} haptic_dsp_state;

/* Analyses one raw stereo int16_t LE haptic PCM buffer (typically 512 bytes =
 * 128 stereo frames @ 3000 Hz) into 3 chronological stereo dual-band HD Rumble
 * sub-frames (`hd`) and classic motor levels (`strong`, `weak`, 0..255).
 * `st` may be NULL for stateless one-shot analysis.
 * Returns 1 if any non-silent vibration was detected, 0 if silent. */
int haptic_pcm_analyze(haptic_dsp_state *st, const uint8_t *pcm, size_t len,
                       pad_hd_frame *hd, uint8_t *strong, uint8_t *weak);

/* Convenience wrapper returning classic left/right intensities (0..255). */
int haptic_pcm_to_rumble(const uint8_t *pcm, size_t len, uint8_t *left, uint8_t *right);

#endif
