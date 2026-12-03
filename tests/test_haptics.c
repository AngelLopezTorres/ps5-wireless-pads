/* Unit tests for PS5 DualSense float32 haptic PCM -> HD Rumble 2 DSP (src/haptic_dsp.c). */
#include "../src/haptic_dsp.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int g_fail;
#define CHECK(c) do { if (!(c)) { printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); g_fail++; } } while (0)

static void put_f32(uint8_t *p, float v)
{
    memcpy(p, &v, sizeof v);
}

static void fill_stereo_f32(uint8_t *buf, size_t frames, float l, float r)
{
    size_t i;

    for (i = 0; i < frames; i++) {
        put_f32(buf + 8 * i, l);
        put_f32(buf + 8 * i + 4, r);
    }
}

/* Generates a simple square wave at `hz` on left (`amp_l`) and right (`amp_r`)
 * at 1500 Hz sample rate (64 stereo float32 frames = 512 bytes = 42.67 ms). */
static void fill_wave_f32(uint8_t *buf, size_t start, size_t count,
                          unsigned hz_l, float amp_l, unsigned hz_r, float amp_r)
{
    size_t i;

    for (i = 0; i < count; i++) {
        size_t idx = start + i;
        float sl = 0.0f, sr = 0.0f;
        if (amp_l > 0.0f && hz_l) {
            unsigned half = 1500u / (2u * hz_l);
            if (!half) half = 1;
            sl = ((idx / half) & 1u) ? -amp_l : amp_l;
        }
        if (amp_r > 0.0f && hz_r) {
            unsigned half = 1500u / (2u * hz_r);
            if (!half) half = 1;
            sr = ((idx / half) & 1u) ? -amp_r : amp_r;
        }
        put_f32(buf + 8 * idx, sl);
        put_f32(buf + 8 * idx + 4, sr);
    }
}

int main(void)
{
    uint8_t pcm[512];
    haptic_packet pkts[HAPTIC_PACKETS_PER_CHUNK];
    haptic_dsp_state st;
    unsigned pk_l = 0, pk_r = 0;
    uint8_t l = 99, r = 99;
    int n;

    printf("haptic_dsp: silence and noise floor\n");
    memset(pcm, 0, sizeof pcm);
    memset(&st, 0, sizeof st);
    n = haptic_pcm_analyze_chunk(&st, pcm, sizeof pcm, pkts, &pk_l, &pk_r);
    CHECK(n == 3 && pk_l == 0 && pk_r == 0);
    CHECK(!pkts[0].active && !pkts[1].active && !pkts[2].active);
    CHECK(pkts[0].strong == 0 && pkts[0].weak == 0);

    /* Subtle float32 background dither (< 0.008f) must stay completely silent. */
    fill_stereo_f32(pcm, 64, 0.004f, -0.005f);
    CHECK(haptic_pcm_to_rumble(pcm, sizeof pcm, &l, &r) == 0);
    CHECK(l == 0 && r == 0);

    printf("haptic_dsp: stereo independence (left-only bass vs right-only treble)\n");
    memset(pcm, 0, sizeof pcm);
    memset(&st, 0, sizeof st);
    /* Left: ~90 Hz bass wave; Right: silent. */
    fill_wave_f32(pcm, 0, 64, 90, 0.35f, 0, 0.0f);
    n = haptic_pcm_analyze_chunk(&st, pcm, sizeof pcm, pkts, &pk_l, &pk_r);
    CHECK(n == 3 && pkts[1].active && pk_l >= 340 && pk_r == 0);
    CHECK(pkts[1].hd.left[1].lf_amp > 0x0C0 && pkts[1].hd.left[1].lf_freq >= 60 && pkts[1].hd.left[1].lf_freq <= 140);
    CHECK(pkts[1].hd.right[1].lf_amp == 0 && pkts[1].hd.right[1].hf_amp == 0);
    CHECK(pkts[1].strong > 80);

    /* Right: ~375 Hz high-frequency texture; Left: silent. */
    memset(pcm, 0, sizeof pcm);
    memset(&st, 0, sizeof st);
    fill_wave_f32(pcm, 0, 64, 0, 0.0f, 375, 0.35f);
    n = haptic_pcm_analyze_chunk(&st, pcm, sizeof pcm, pkts, &pk_l, &pk_r);
    CHECK(n == 3 && pkts[1].active && pk_l == 0 && pk_r >= 340);
    CHECK(pkts[1].hd.left[1].lf_amp == 0 && pkts[1].hd.left[1].hf_amp == 0);
    CHECK(pkts[1].hd.right[1].hf_amp > 0x0A0 && pkts[1].hd.right[1].hf_freq >= 260 && pkts[1].hd.right[1].hf_freq <= 480);
    CHECK(pkts[1].weak > 80);

    printf("haptic_dsp: 3 chronological packets isolate brief dots cleanly\n");
    memset(pcm, 0, sizeof pcm);
    memset(&st, 0, sizeof st);
    /* Brief pulse only inside packet 2 (frames 42..63); packets 0 and 1 stay silent. */
    fill_wave_f32(pcm, 42, 22, 120, 0.30f, 300, 0.30f);
    n = haptic_pcm_analyze_chunk(&st, pcm, sizeof pcm, pkts, &pk_l, &pk_r);
    CHECK(n == 3);
    CHECK(!pkts[0].active && !pkts[1].active && pkts[2].active);
    CHECK(pkts[2].hd.left[1].lf_amp > 0x080 && pkts[2].hd.right[1].hf_amp > 0x060);

    printf("haptic_dsp: delicate dot stays soft, loud hit obeys combined headroom\n");
    memset(pcm, 0, sizeof pcm);
    memset(&st, 0, sizeof st);
    fill_stereo_f32(pcm, 64, 0.03f, -0.03f);
    n = haptic_pcm_analyze_chunk(&st, pcm, sizeof pcm, pkts, &pk_l, &pk_r);
    CHECK(n == 3 && pkts[1].active);
    /* Soft 3% signal must stay gentle (< 0x060), not slam full scale. */
    CHECK(pkts[1].hd.left[1].lf_amp >= 0x018 && pkts[1].hd.left[1].lf_amp < 0x060);
    CHECK(pkts[1].hd.right[1].lf_amp >= 0x018 && pkts[1].hd.right[1].lf_amp < 0x060);

    fill_wave_f32(pcm, 0, 64, 100, 1.0f, 375, 1.0f);
    n = haptic_pcm_analyze_chunk(NULL, pcm, sizeof pcm, pkts, &pk_l, &pk_r);
    CHECK(n == 3 && pkts[1].active);
    CHECK(pkts[1].hd.left[1].lf_amp + pkts[1].hd.left[1].hf_amp <= 0x300);
    CHECK(pkts[1].hd.right[1].lf_amp + pkts[1].hd.right[1].hf_amp <= 0x300);
    CHECK(pkts[1].strong == 255 && pkts[1].weak == 255);

    printf("haptic_dsp: NaN / Inf and empty / short input safety\n");
    memset(pcm, 0xFF, sizeof pcm);  /* all NaNs */
    memset(&st, 0, sizeof st);
    n = haptic_pcm_analyze_chunk(&st, pcm, sizeof pcm, pkts, &pk_l, &pk_r);
    CHECK(n == 3 && !pkts[0].active && !pkts[1].active && !pkts[2].active);
    CHECK(haptic_pcm_to_rumble(NULL, 512, &l, &r) == 0 && l == 0 && r == 0);
    CHECK(haptic_pcm_to_rumble(pcm, 7, &l, &r) == 0 && l == 0 && r == 0);

    printf(g_fail ? "%d check(s) failed\n" : "all haptic checks passed\n", g_fail);
    return g_fail != 0;
}
