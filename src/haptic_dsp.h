/* Converts PS5 DualSense haptic audio chunks (32-bit IEEE-754 float LE stereo
 * PCM @ 1500 Hz, 512 bytes = 64 stereo frames = 42.67 ms per chunk, as
 * returned by libSceAvcap2's sceAvcap2ReadHaptic) into:
 *   1. Three chronological stereo dual-band (LF + HF) HD Rumble 2 packets
 *      (~14.2 ms each, 3 x ~4.7 ms sub-frames per packet) for the Nintendo
 *      Switch 2 Pro Controller's independent linear resonant actuators.
 *   2. Classic dual-motor rumble intensities (strong/weak, 0..255) for Xbox,
 *      DualShock 4, and DualSense controllers.
 *
 * Self-contained C with no OS or libm dependencies so it can be unit-tested
 * on the host. */
#ifndef PH_HAPTIC_DSP_H
#define PH_HAPTIC_DSP_H

#include "pad.h"

#include <stddef.h>
#include <stdint.h>

/* Each 42.67 ms PS5 haptic chunk maps 1:1 to 3 chronological ~14.2 ms Switch 2
 * BLE HD Rumble 2 packets (each carrying 3 x ~4.7 ms sub-frames). */
#define HAPTIC_PACKETS_PER_CHUNK 3

/* Persistent 1-pole crossover state per haptic stream (keeps LF/HF split
 * continuous across consecutive chunks without boundary clicks). */
typedef struct {
    float lp_l;
    float lp_r;
} haptic_dsp_state;

/* One ~14.2 ms chronological output packet derived from a PS5 haptic chunk. */
typedef struct {
    pad_hd_frame hd;
    uint8_t      strong;
    uint8_t      weak;
    uint8_t      active;
} haptic_packet;

/* Analyses one raw stereo float32 LE haptic buffer (typically 512 bytes = 64
 * stereo frames @ 1500 Hz = 42.67 ms) into up to HAPTIC_PACKETS_PER_CHUNK (3)
 * chronological packets (~14.2 ms each).
 * `st` may be NULL for stateless one-shot analysis.
 * Optional `peak_l_milli` / `peak_r_milli` receive per-channel peak magnitude
 * scaled 0..1000 for diagnostic logging.
 * Returns the number of packets written (0 if input is empty/too short). */
int haptic_pcm_analyze_chunk(haptic_dsp_state *st, const uint8_t *pcm, size_t len,
                             haptic_packet out[HAPTIC_PACKETS_PER_CHUNK],
                             unsigned *peak_l_milli, unsigned *peak_r_milli);

/* Convenience wrapper returning classic left/right intensities (0..255) across
 * a chunk. Returns 1 if non-silent vibration was detected, 0 otherwise. */
int haptic_pcm_to_rumble(const uint8_t *pcm, size_t len, uint8_t *left, uint8_t *right);

#endif
