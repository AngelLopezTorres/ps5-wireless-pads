#include "haptic_dsp.h"

/* Noise floor in int16 amplitude units (~0.25% of full scale, matching
 * chiaki-ng's threshold). Below this, treat the frame as silent. */
#define HAPTIC_NOISE_FLOOR 80u

/* Mean-absolute level that maps to full rumble (255). Real DualSense haptic
 * waveforms typically sit around 5%..35% mean absolute amplitude. */
#define HAPTIC_FULL_SCALE  10000u

/* Minimum non-zero rumble output so subtle haptic clicks remain palpable on
 * linear resonant actuators (Switch 2 Pro Controller) and ERM motors. */
#define HAPTIC_MIN_OUT     24u

static uint8_t scale_channel(uint32_t mean_abs)
{
    uint32_t v;

    if (mean_abs < HAPTIC_NOISE_FLOOR) return 0;
    v = HAPTIC_MIN_OUT + ((mean_abs - HAPTIC_NOISE_FLOOR) * (255u - HAPTIC_MIN_OUT))
                         / (HAPTIC_FULL_SCALE - HAPTIC_NOISE_FLOOR);
    return v > 255u ? 255u : (uint8_t)v;
}

int haptic_pcm_to_rumble(const uint8_t *pcm, size_t len, uint8_t *left, uint8_t *right)
{
    size_t frames = len / 4, i;
    uint32_t sum_l = 0, sum_r = 0;
    uint8_t l_out, r_out;

    if (left) *left = 0;
    if (right) *right = 0;
    if (!pcm || frames == 0) return 0;

    for (i = 0; i < frames; i++) {
        uint16_t ul = (uint16_t)pcm[4 * i] | ((uint16_t)pcm[4 * i + 1] << 8);
        uint16_t ur = (uint16_t)pcm[4 * i + 2] | ((uint16_t)pcm[4 * i + 3] << 8);
        int32_t sl = (int16_t)ul;
        int32_t sr = (int16_t)ur;
        sum_l += (uint32_t)(sl < 0 ? -sl : sl);
        sum_r += (uint32_t)(sr < 0 ? -sr : sr);
    }

    l_out = scale_channel(sum_l / (uint32_t)frames);
    r_out = scale_channel(sum_r / (uint32_t)frames);
    if (left) *left = l_out;
    if (right) *right = r_out;
    return (l_out | r_out) != 0;
}
