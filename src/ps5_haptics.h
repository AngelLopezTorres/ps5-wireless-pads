/* Captures PS5 native game DualSense haptic audio from libSceAvcap2.sprx
 * (the same internal stream RemoteplayDaemon uses: sceAvcap2OpenHaptic /
 * sceAvcap2ReadHaptic) and exposes per-user left/right rumble intensities. */
#ifndef PH_PS5_HAPTICS_H
#define PH_PS5_HAPTICS_H

#include <stdint.h>

/* Loads libSceIpmi + libSceAvcap2 and resolves the haptic capture NIDs.
 * Non-fatal: if unavailable on a firmware, returns 0 and stays inactive. */
int  haptics_init(void);

/* Non-blocking poll: opens/reopens the haptic session when `active` is non-zero
 * (e.g. at least one virtual pad is live) and drains pending haptic PCM frames. */
void haptics_poll(long now, int active);

/* Reads the latest haptic rumble level (0..255) for `user_id` at time `now`.
 * Returns 1 if active vibration is present, 0 if silent/expired. */
int  haptics_get(int32_t user_id, long now, uint8_t *left, uint8_t *right);

/* Stops and closes the active capture session (e.g. rest mode or shutdown). */
void haptics_close(void);

#endif
