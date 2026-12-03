#include "haptic_dsp.h"

#include <string.h>

/* PS5 Remote Play / libSceAvcap2 haptic PCM sample rate (Hz). */
#define HAPTIC_SAMPLE_RATE 3000u

/* Noise floor in int16 mean-absolute units (~0.15% of full scale). */
#define HAPTIC_NOISE_FLOOR 50u

/* Mean-absolute levels mapping to full perceptual output per band. Real
 * DualSense haptic waveforms spend most of their energy in 3%..25% mean-abs;
 * combined with a sqrt perceptual curve, subtle textures stay crisp while
 * heavy impacts hit full strength without saturating early. */
#define HAPTIC_LF_FULL     6500u
#define HAPTIC_HF_FULL     5500u

/* Maximum Switch 2 10-bit LRA amplitudes (safe headroom below 0x3FF). */
#define SW2_LF_MAX_AMP     0x360u   /* ~84% */
#define SW2_HF_MAX_AMP     0x2E0u   /* ~72% */

/* Default resonant frequencies (Hz) when zero-crossing count is too low. */
#define SW2_LF_DEFAULT_HZ  145u
#define SW2_HF_DEFAULT_HZ  320u

/* Frequency bounds (Hz) for LF and HF bands. */
#define SW2_LF_MIN_HZ      55u
#define SW2_LF_MAX_HZ      200u
#define SW2_HF_MIN_HZ      200u
#define SW2_HF_MAX_HZ      560u

/* Integer square root (exact floor(sqrt(x))). */
static uint32_t isqrt32(uint32_t x)
{
    uint32_t res = 0;
    uint32_t bit = 1u << 30;

    while (bit > x) bit >>= 2;
    while (bit != 0) {
        if (x >= res + bit) {
            x -= res + bit;
            res = (res >> 1) + bit;
        } else {
            res >>= 1;
        }
        bit >>= 2;
    }
    return res;
}

/* Maps mean-absolute band energy to 0..max_out using a sqrt perceptual curve. */
static uint16_t scale_band(uint32_t mean_abs, uint32_t full_scale,
                           uint32_t min_out, uint32_t max_out)
{
    uint32_t num, norm16, curved, v;

    if (mean_abs < HAPTIC_NOISE_FLOOR) return 0;
    num = mean_abs - HAPTIC_NOISE_FLOOR;
    if (num >= full_scale) return (uint16_t)max_out;
    /* Scale to 0..65535 then sqrt -> 0..255 for smooth compression. */
    norm16 = (num * 65535u) / full_scale;
    curved = isqrt32(norm16);                       /* 0..255 */
    v = min_out + (curved * (max_out - min_out)) / 255u;
    return v > max_out ? (uint16_t)max_out : (uint16_t)v;
}

static uint16_t estimate_hz(uint32_t crossings, size_t frames,
                            uint16_t min_hz, uint16_t max_hz, uint16_t def_hz)
{
    uint32_t hz;

    if (crossings < 2 || frames == 0) return def_hz;
    /* Full cycles = crossings / 2; Hz = (crossings * sample_rate) / (2 * frames). */
    hz = (crossings * HAPTIC_SAMPLE_RATE) / (uint32_t)(2 * frames);
    if (hz < min_hz) hz = min_hz;
    if (hz > max_hz) hz = max_hz;
    return (uint16_t)hz;
}

static int analyze_channel_slice(const uint8_t *pcm, size_t start, size_t count,
                                 int ch_offset, int32_t *lp_state,
                                 pad_hd_sample *out,
                                 uint32_t *out_lf_mean, uint32_t *out_hf_mean)
{
    int32_t lp = *lp_state;
    int32_t prev_lp = lp, prev_hp = 0;
    uint32_t sum_lf = 0, sum_hf = 0;
    uint32_t zc_lf = 0, zc_hf = 0;
    size_t i;

    for (i = 0; i < count; i++) {
        size_t off = (start + i) * 4 + (size_t)ch_offset;
        uint16_t u = (uint16_t)pcm[off] | ((uint16_t)pcm[off + 1] << 8);
        int32_t x = (int16_t)u;
        int32_t hp;

        /* 1-pole IIR low-pass at ~160 Hz (fs = 3000 Hz, alpha = 1/4 = 0.25):
         * separates heavy bass rumble (lp) from crisp high-frequency texture (hp). */
        lp += (x - lp) >> 2;
        hp = x - lp;

        sum_lf += (uint32_t)(lp < 0 ? -lp : lp);
        sum_hf += (uint32_t)(hp < 0 ? -hp : hp);

        if (i > 0) {
            if ((prev_lp < 0 && lp >= 0) || (prev_lp >= 0 && lp < 0)) zc_lf++;
            if ((prev_hp < 0 && hp >= 0) || (prev_hp >= 0 && hp < 0)) zc_hf++;
        }
        prev_lp = lp;
        prev_hp = hp;
    }
    *lp_state = lp;

    {
        uint32_t mean_lf = count ? sum_lf / (uint32_t)count : 0;
        uint32_t mean_hf = count ? sum_hf / (uint32_t)count : 0;

        *out_lf_mean = mean_lf;
        *out_hf_mean = mean_hf;

        out->lf_amp = scale_band(mean_lf, HAPTIC_LF_FULL, 0x050u, SW2_LF_MAX_AMP);
        out->hf_amp = scale_band(mean_hf, HAPTIC_HF_FULL, 0x040u, SW2_HF_MAX_AMP);
        out->lf_freq = out->lf_amp
                       ? estimate_hz(zc_lf, count, SW2_LF_MIN_HZ, SW2_LF_MAX_HZ, SW2_LF_DEFAULT_HZ)
                       : SW2_LF_DEFAULT_HZ;
        out->hf_freq = out->hf_amp
                       ? estimate_hz(zc_hf, count, SW2_HF_MIN_HZ, SW2_HF_MAX_HZ, SW2_HF_DEFAULT_HZ)
                       : SW2_HF_DEFAULT_HZ;
        return (out->lf_amp | out->hf_amp) != 0;
    }
}

int haptic_pcm_analyze(haptic_dsp_state *st, const uint8_t *pcm, size_t len,
                       pad_hd_frame *hd, uint8_t *strong, uint8_t *weak)
{
    haptic_dsp_state local = { 0, 0 };
    pad_hd_frame tmp;
    size_t frames = len / 4;
    size_t s;
    uint32_t peak_lf = 0, peak_hf = 0;
    int active = 0;

    if (!st) st = &local;
    if (!hd) hd = &tmp;
    memset(hd, 0, sizeof *hd);
    if (strong) *strong = 0;
    if (weak) *weak = 0;
    if (!pcm || frames == 0) return 0;

    for (s = 0; s < 3; s++) {
        size_t start = (frames * s) / 3;
        size_t end = (frames * (s + 1)) / 3;
        size_t count = end > start ? end - start : 0;
        uint32_t lf_l = 0, hf_l = 0, lf_r = 0, hf_r = 0;

        if (count == 0) {
            /* Very short buffer (< 3 frames): repeat the first valid slice. */
            if (s > 0) {
                hd->left[s] = hd->left[s - 1];
                hd->right[s] = hd->right[s - 1];
            }
            continue;
        }
        active |= analyze_channel_slice(pcm, start, count, 0, &st->lp_l,
                                        &hd->left[s], &lf_l, &hf_l);
        active |= analyze_channel_slice(pcm, start, count, 2, &st->lp_r,
                                        &hd->right[s], &lf_r, &hf_r);

        if (lf_l > peak_lf) peak_lf = lf_l;
        if (lf_r > peak_lf) peak_lf = lf_r;
        if (hf_l > peak_hf) peak_hf = hf_l;
        if (hf_r > peak_hf) peak_hf = hf_r;
    }

    if (strong) *strong = (uint8_t)scale_band(peak_lf, HAPTIC_LF_FULL, 24u, 255u);
    if (weak)   *weak   = (uint8_t)scale_band(peak_hf, HAPTIC_HF_FULL, 24u, 255u);
    return active;
}

int haptic_pcm_to_rumble(const uint8_t *pcm, size_t len, uint8_t *left, uint8_t *right)
{
    pad_hd_frame hd;
    uint32_t max_l = 0, max_r = 0;
    int s, active;

    if (left) *left = 0;
    if (right) *right = 0;
    active = haptic_pcm_analyze(NULL, pcm, len, &hd, NULL, NULL);
    for (s = 0; s < 3; s++) {
        uint32_t ml = ((uint32_t)hd.left[s].lf_amp * 255u) / SW2_LF_MAX_AMP;
        uint32_t mh = ((uint32_t)hd.left[s].hf_amp * 255u) / SW2_HF_MAX_AMP;
        uint32_t mr = ((uint32_t)hd.right[s].lf_amp * 255u) / SW2_LF_MAX_AMP;
        uint32_t mrh = ((uint32_t)hd.right[s].hf_amp * 255u) / SW2_HF_MAX_AMP;
        if (mh > ml) ml = mh;
        if (mrh > mr) mr = mrh;
        if (ml > max_l) max_l = ml;
        if (mr > max_r) max_r = mr;
    }
    if (left) *left = max_l > 255u ? 255u : (uint8_t)max_l;
    if (right) *right = max_r > 255u ? 255u : (uint8_t)max_r;
    return active;
}
