#include "haptic_dsp.h"

#include <string.h>

/* PS5 libSceAvcap2 haptic stream format (verified from RemoteplayDaemon):
 * 64 stereo float32 LE frames per 512-byte slot over 42.667 ms => 1500 Hz. */
#define HAPTIC_SAMPLE_RATE 1500u

/* 1-pole IIR low-pass coefficient for ~162 Hz -3 dB crossover at 1500 Hz:
 * separates bass rumble (lp) from crisp high-frequency texture (hp). */
#define HAPTIC_LP_ALPHA    0.48f

/* Noise floor in normalized float32 mean-absolute units (~0.8% full scale).
 * Rejects faint background dither/reverb tails so silent gaps between subtle
 * pulses stay completely clean. */
#define HAPTIC_NOISE_FLOOR 0.008f

/* Mean-absolute float32 levels mapping linearly to full actuator amplitude.
 * A full-scale sine wave has mean_abs = 2/pi ~= 0.637; linear scaling keeps
 * delicate UI clicks/dots soft and faithful while heavy hits still punch. */
#define HAPTIC_LF_FULL     0.60f
#define HAPTIC_HF_FULL     0.50f

/* Switch 2 10-bit LRA amplitude bounds per band + combined headroom cap
 * (LF and HF sum onto the same LRA per grip). */
#define SW2_LF_MIN_AMP     0x018u   /* ~2.3% — crisp subtle tick */
#define SW2_HF_MIN_AMP     0x014u   /* ~2.0% */
#define SW2_LF_MAX_AMP     0x2C0u   /* ~69% */
#define SW2_HF_MAX_AMP     0x220u   /* ~53% */
#define SW2_TOTAL_MAX_AMP  0x300u   /* ~75% combined LF+HF headroom */

/* Default resonant frequencies (Hz) when zero-crossing count is too low. */
#define SW2_LF_DEFAULT_HZ  145u
#define SW2_HF_DEFAULT_HZ  320u

/* Frequency bounds (Hz) for LF and HF bands. */
#define SW2_LF_MIN_HZ      55u
#define SW2_LF_MAX_HZ      200u
#define SW2_HF_MIN_HZ      200u
#define SW2_HF_MAX_HZ      560u

static float read_f32_clamped(const uint8_t *p)
{
    float x;

    memcpy(&x, p, sizeof x);
    /* Reject NaN / Inf safely without libm isnan/isfinite. */
    if (!(x >= -1e6f && x <= 1e6f)) return 0.0f;
    if (x < -1.0f) return -1.0f;
    if (x > 1.0f) return 1.0f;
    return x;
}

static uint16_t scale_linear(float mean_abs, float full_scale,
                             uint32_t min_out, uint32_t max_out)
{
    float norm;
    uint32_t v;

    if (mean_abs < HAPTIC_NOISE_FLOOR) return 0;
    norm = (mean_abs - HAPTIC_NOISE_FLOOR) / full_scale;
    if (norm >= 1.0f) return (uint16_t)max_out;
    v = min_out + (uint32_t)(norm * (float)(max_out - min_out) + 0.5f);
    return v > max_out ? (uint16_t)max_out : (uint16_t)v;
}

static uint16_t estimate_hz(uint32_t crossings, size_t frames,
                            uint16_t min_hz, uint16_t max_hz, uint16_t def_hz)
{
    uint32_t hz;

    if (crossings < 2 || frames == 0) return def_hz;
    hz = (crossings * HAPTIC_SAMPLE_RATE) / (uint32_t)(2 * frames);
    if (hz < min_hz) hz = min_hz;
    if (hz > max_hz) hz = max_hz;
    return (uint16_t)hz;
}

static void apply_headroom(pad_hd_sample *s)
{
    uint32_t total = (uint32_t)s->lf_amp + (uint32_t)s->hf_amp;

    if (total > SW2_TOTAL_MAX_AMP) {
        s->lf_amp = (uint16_t)(((uint32_t)s->lf_amp * SW2_TOTAL_MAX_AMP) / total);
        s->hf_amp = (uint16_t)(((uint32_t)s->hf_amp * SW2_TOTAL_MAX_AMP) / total);
    }
}

/* Analyses one ~14.2 ms packet window (21..22 stereo float32 frames) into 3
 * chronological ~4.7 ms sub-frames on one channel (ch_offset = 0 for L, 4 for R).
 * Frequency is estimated over the full 14.2 ms packet window for stability,
 * while amplitude is tracked per 4.7 ms sub-frame for razor-sharp transients. */
static int analyze_packet_channel(const uint8_t *pcm, size_t pkt_start, size_t pkt_frames,
                                  int ch_offset, float *lp_state,
                                  pad_hd_sample out[3],
                                  float *pkt_peak_lf, float *pkt_peak_hf,
                                  float *chunk_peak_abs)
{
    float lp = *lp_state;
    float prev_lp = lp, prev_hp = 0.0f;
    float sub_lf[3] = { 0.0f, 0.0f, 0.0f };
    float sub_hf[3] = { 0.0f, 0.0f, 0.0f };
    size_t sub_cnt[3] = { 0, 0, 0 };
    uint32_t zc_lf = 0, zc_hf = 0;
    uint16_t lf_hz, hf_hz;
    size_t i;
    int s, active = 0;

    for (i = 0; i < pkt_frames; i++) {
        size_t off = (pkt_start + i) * 8 + (size_t)ch_offset;
        float x = read_f32_clamped(pcm + off);
        float ax = x < 0.0f ? -x : x;
        float hp, alp, ahp;
        size_t slot = (i * 3) / pkt_frames;

        if (slot > 2) slot = 2;
        if (ax > *chunk_peak_abs) *chunk_peak_abs = ax;

        lp += HAPTIC_LP_ALPHA * (x - lp);
        hp = x - lp;

        alp = lp < 0.0f ? -lp : lp;
        ahp = hp < 0.0f ? -hp : hp;
        sub_lf[slot] += alp;
        sub_hf[slot] += ahp;
        sub_cnt[slot]++;

        if (i > 0) {
            if ((prev_lp < 0.0f && lp >= 0.0f) || (prev_lp >= 0.0f && lp < 0.0f)) zc_lf++;
            if ((prev_hp < 0.0f && hp >= 0.0f) || (prev_hp >= 0.0f && hp < 0.0f)) zc_hf++;
        }
        prev_lp = lp;
        prev_hp = hp;
    }
    *lp_state = lp;

    lf_hz = estimate_hz(zc_lf, pkt_frames, SW2_LF_MIN_HZ, SW2_LF_MAX_HZ, SW2_LF_DEFAULT_HZ);
    hf_hz = estimate_hz(zc_hf, pkt_frames, SW2_HF_MIN_HZ, SW2_HF_MAX_HZ, SW2_HF_DEFAULT_HZ);

    for (s = 0; s < 3; s++) {
        float mean_lf = sub_cnt[s] ? sub_lf[s] / (float)sub_cnt[s] : 0.0f;
        float mean_hf = sub_cnt[s] ? sub_hf[s] / (float)sub_cnt[s] : 0.0f;

        if (mean_lf > *pkt_peak_lf) *pkt_peak_lf = mean_lf;
        if (mean_hf > *pkt_peak_hf) *pkt_peak_hf = mean_hf;

        out[s].lf_amp = scale_linear(mean_lf, HAPTIC_LF_FULL, SW2_LF_MIN_AMP, SW2_LF_MAX_AMP);
        out[s].hf_amp = scale_linear(mean_hf, HAPTIC_HF_FULL, SW2_HF_MIN_AMP, SW2_HF_MAX_AMP);
        apply_headroom(&out[s]);
        out[s].lf_freq = out[s].lf_amp ? lf_hz : SW2_LF_DEFAULT_HZ;
        out[s].hf_freq = out[s].hf_amp ? hf_hz : SW2_HF_DEFAULT_HZ;
        if (out[s].lf_amp || out[s].hf_amp) active = 1;
    }
    return active;
}

int haptic_pcm_analyze_chunk(haptic_dsp_state *st, const uint8_t *pcm, size_t len,
                             haptic_packet out[HAPTIC_PACKETS_PER_CHUNK],
                             unsigned *peak_l_milli, unsigned *peak_r_milli)
{
    haptic_dsp_state local = { 0.0f, 0.0f };
    size_t frames = len / 8;
    float pk_l = 0.0f, pk_r = 0.0f;
    int p, produced = 0;

    if (out) memset(out, 0, sizeof(haptic_packet) * HAPTIC_PACKETS_PER_CHUNK);
    if (peak_l_milli) *peak_l_milli = 0;
    if (peak_r_milli) *peak_r_milli = 0;
    if (!pcm || !out || frames == 0) return 0;
    if (!st) st = &local;

    for (p = 0; p < HAPTIC_PACKETS_PER_CHUNK; p++) {
        size_t start = (frames * (size_t)p) / HAPTIC_PACKETS_PER_CHUNK;
        size_t end = (frames * (size_t)(p + 1)) / HAPTIC_PACKETS_PER_CHUNK;
        size_t count = end > start ? end - start : 0;
        float peak_lf = 0.0f, peak_hf = 0.0f;
        int act = 0;

        if (count == 0) continue;
        act |= analyze_packet_channel(pcm, start, count, 0, &st->lp_l,
                                      out[produced].hd.left, &peak_lf, &peak_hf, &pk_l);
        act |= analyze_packet_channel(pcm, start, count, 4, &st->lp_r,
                                      out[produced].hd.right, &peak_lf, &peak_hf, &pk_r);
        out[produced].strong = (uint8_t)scale_linear(peak_lf, HAPTIC_LF_FULL, 12u, 255u);
        out[produced].weak   = (uint8_t)scale_linear(peak_hf, HAPTIC_HF_FULL, 12u, 255u);
        out[produced].active = (uint8_t)(act ? 1 : 0);
        produced++;
    }

    if (peak_l_milli) *peak_l_milli = (unsigned)(pk_l * 1000.0f + 0.5f);
    if (peak_r_milli) *peak_r_milli = (unsigned)(pk_r * 1000.0f + 0.5f);
    return produced;
}

int haptic_pcm_to_rumble(const uint8_t *pcm, size_t len, uint8_t *left, uint8_t *right)
{
    haptic_packet pkts[HAPTIC_PACKETS_PER_CHUNK];
    uint32_t max_l = 0, max_r = 0;
    int n, p, s, active = 0;

    if (left) *left = 0;
    if (right) *right = 0;
    n = haptic_pcm_analyze_chunk(NULL, pcm, len, pkts, NULL, NULL);
    for (p = 0; p < n; p++) {
        if (pkts[p].active) active = 1;
        for (s = 0; s < 3; s++) {
            uint32_t ml = ((uint32_t)pkts[p].hd.left[s].lf_amp * 255u) / SW2_LF_MAX_AMP;
            uint32_t mh = ((uint32_t)pkts[p].hd.left[s].hf_amp * 255u) / SW2_HF_MAX_AMP;
            uint32_t mr = ((uint32_t)pkts[p].hd.right[s].lf_amp * 255u) / SW2_LF_MAX_AMP;
            uint32_t mrh = ((uint32_t)pkts[p].hd.right[s].hf_amp * 255u) / SW2_HF_MAX_AMP;
            if (mh > ml) ml = mh;
            if (mrh > mr) mr = mrh;
            if (ml > max_l) max_l = ml;
            if (mr > max_r) max_r = mr;
        }
    }
    if (left) *left = max_l > 255u ? 255u : (uint8_t)max_l;
    if (right) *right = max_r > 255u ? 255u : (uint8_t)max_r;
    return active;
}
