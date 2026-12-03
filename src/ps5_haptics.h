/* Captures PS5 native game DualSense haptic audio from libSceAvcap2.sprx
 * (the same internal stream RemoteplayDaemon uses: sceAvcap2OpenHaptic /
 * sceAvcap2ReadHaptic) and clocks out chronological ~14.2 ms stereo dual-band
 * HD Rumble 2 packets plus classic motor intensities per virtual DualSense. */
#ifndef PH_PS5_HAPTICS_H
#define PH_PS5_HAPTICS_H

#include "pad.h"

#include <stdint.h>

/* Loads libSceIpmi + libSceAvcap2 and resolves the haptic capture NIDs.
 * Non-fatal: if unavailable on a firmware, returns 0 and stays inactive. */
int  haptics_init(void);

/* Non-blocking poll: opens/reopens the haptic session when `active` is non-zero
 * (e.g. at least one virtual pad is live) and queues pending haptic packets. */
void haptics_poll(long now, int active);

/* Advances the chronological ~14.2 ms packet clock for virtual DualSense
 * `device_id` at time `now`. Writes the current stereo dual-band HD frame to
 * `*hd`, classic levels to `*strong`/`*weak`, and sets `*is_new = 1` on the
 * exact tick a fresh packet becomes active.
 * Returns 1 if active vibration is present, 0 if silent/expired. */
int  haptics_step(int32_t device_id, long now, pad_hd_frame *hd,
                  uint8_t *strong, uint8_t *weak, int *is_new);

/* Stops and closes the active capture session (e.g. rest mode or shutdown). */
void haptics_close(void);

#endif
