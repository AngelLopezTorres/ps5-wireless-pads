/* Unit tests for PS5 DualSense haptic PCM -> HD Rumble 2 DSP (src/haptic_dsp.c). */
#include "../src/haptic_dsp.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int g_fail;
#define CHECK(c) do { if (!(c)) { printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); g_fail++; } } while (0)

static void put_s16(uint8_t *p, int16_t v)
{
    uint16_t u = (uint16_t)v;
    p[0] = (uint8_t)(u & 0xFFu);
    p[1] = (uint8_t)(u >> 8);
}

static void fill_stereo(uint8_t *buf, size_t frames, int16_t l, int16_t r)
{
    size_t i;

    for (i = 0; i < frames; i++) {
        put_s16(buf + 4 * i, l);
        put_s16(buf + 4 * i + 2, r);
    }
}

/* Generates a simple square wave at `hz` on left (`amp_l`) and right (`amp_r`)
 * at 3000 Hz sample rate. */
static void fill_wave(uint8_t *buf, size_t start, size_t count,
                      unsigned hz_l, int16_t amp_l, unsigned hz_r, int16_t amp_r)
{
    size_t i;

    for (i = 0; i < count; i++) {
        size_t idx = start + i;
        int16_t sl = 0, sr = 0;
        if (amp_l && hz_l) {
            unsigned half = 3000u / (2u * hz_l);
            if (!half) half = 1;
            sl = ((idx / half) & 1u) ? -amp_l : amp_l;
        }
        if (amp_r && hz_r) {
            unsigned half = 3000u / (2u * hz_r);
            if (!half) half = 1;
            sr = ((idx / half) & 1u) ? -amp_r : amp_r;
        }
        put_s16(buf + 4 * idx, sl);
        put_s16(buf + 4 * idx + 2, sr);
    }
}

int main(void)
{
    uint8_t pcm[512];
    pad_hd_frame hd;
    haptic_dsp_state st;
    uint8_t l = 99, r = 99, strong = 99, weak = 99;

    printf("haptic_dsp: silence and noise floor\n");
    memset(pcm, 0, sizeof pcm);
    memset(&st, 0, sizeof st);
    CHECK(haptic_pcm_analyze(&st, pcm, sizeof pcm, &hd, &strong, &weak) == 0);
    CHECK(strong == 0 && weak == 0);
    CHECK(hd.left[0].lf_amp == 0 && hd.left[0].hf_amp == 0);
    CHECK(hd.right[2].lf_amp == 0 && hd.right[2].hf_amp == 0);

    fill_stereo(pcm, 128, 30, -35);
    CHECK(haptic_pcm_to_rumble(pcm, sizeof pcm, &l, &r) == 0);
    CHECK(l == 0 && r == 0);

    printf("haptic_dsp: stereo independence (left-only bass vs right-only treble)\n");
    memset(pcm, 0, sizeof pcm);
    memset(&st, 0, sizeof st);
    /* Left: ~80 Hz bass wave; Right: silent. */
    fill_wave(pcm, 0, 128, 80, 4000, 0, 0);
    CHECK(haptic_pcm_analyze(&st, pcm, sizeof pcm, &hd, &strong, &weak) == 1);
    CHECK(hd.left[1].lf_amp > 0x150 && hd.left[1].lf_freq >= 60 && hd.left[1].lf_freq <= 120);
    CHECK(hd.right[1].lf_amp == 0 && hd.right[1].hf_amp == 0);
    CHECK(strong > 100);

    /* Right: ~375 Hz high-frequency texture; Left: silent. */
    memset(pcm, 0, sizeof pcm);
    memset(&st, 0, sizeof st);
    fill_wave(pcm, 0, 128, 0, 0, 375, 4000);
    CHECK(haptic_pcm_analyze(&st, pcm, sizeof pcm, &hd, &strong, &weak) == 1);
    CHECK(hd.left[1].lf_amp == 0 && hd.left[1].hf_amp == 0);
    CHECK(hd.right[1].hf_amp > 0x150 && hd.right[1].hf_freq >= 280 && hd.right[1].hf_freq <= 460);
    CHECK(weak > 100);

    printf("haptic_dsp: 3 chronological sub-frames track burst timing\n");
    memset(pcm, 0, sizeof pcm);
    memset(&st, 0, sizeof st);
    /* Silent for first 2/3, loud burst in final 1/3. */
    fill_wave(pcm, 85, 43, 120, 5000, 300, 5000);
    CHECK(haptic_pcm_analyze(&st, pcm, sizeof pcm, &hd, &strong, &weak) == 1);
    CHECK(hd.left[0].lf_amp == 0 && hd.right[0].hf_amp == 0);
    CHECK(hd.left[1].lf_amp == 0 && hd.right[1].hf_amp == 0);
    CHECK(hd.left[2].lf_amp > 0x150 && hd.right[2].hf_amp > 0x100);

    printf("haptic_dsp: subtle tap clears perceptual floor, loud hit clamps safely\n");
    fill_stereo(pcm, 128, 120, -120);
    CHECK(haptic_pcm_to_rumble(pcm, sizeof pcm, &l, &r) == 1);
    CHECK(l >= 20 && r >= 20 && l < 120 && r < 120);

    fill_wave(pcm, 0, 128, 100, 30000, 400, 30000);
    CHECK(haptic_pcm_analyze(NULL, pcm, sizeof pcm, &hd, &strong, &weak) == 1);
    CHECK(hd.left[1].lf_amp <= 0x360 && hd.right[1].hf_amp <= 0x2E0);
    CHECK(strong == 255 && weak == 255);

    printf("haptic_dsp: empty / short input\n");
    CHECK(haptic_pcm_to_rumble(NULL, 512, &l, &r) == 0 && l == 0 && r == 0);
    CHECK(haptic_pcm_to_rumble(pcm, 3, &l, &r) == 0 && l == 0 && r == 0);

    printf(g_fail ? "%d check(s) failed\n" : "all haptic checks passed\n", g_fail);
    return g_fail != 0;
}
