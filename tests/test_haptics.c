/* Unit tests for PS5 haptic PCM-to-rumble conversion (src/haptic_dsp.c). */
#include "../src/haptic_dsp.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int g_fail;
#define CHECK(c) do { if (!(c)) { printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); g_fail++; } } while (0)

static void fill_stereo(uint8_t *buf, size_t frames, int16_t l, int16_t r)
{
    size_t i;

    for (i = 0; i < frames; i++) {
        uint16_t ul = (uint16_t)l;
        uint16_t ur = (uint16_t)r;
        buf[4 * i + 0] = (uint8_t)(ul & 0xFFu);
        buf[4 * i + 1] = (uint8_t)(ul >> 8);
        buf[4 * i + 2] = (uint8_t)(ur & 0xFFu);
        buf[4 * i + 3] = (uint8_t)(ur >> 8);
    }
}

int main(void)
{
    uint8_t pcm[512];
    uint8_t l = 99, r = 99;

    printf("haptic_pcm_to_rumble: silence and noise floor\n");
    memset(pcm, 0, sizeof pcm);
    CHECK(haptic_pcm_to_rumble(pcm, sizeof pcm, &l, &r) == 0);
    CHECK(l == 0 && r == 0);

    fill_stereo(pcm, 128, 40, -50);
    CHECK(haptic_pcm_to_rumble(pcm, sizeof pcm, &l, &r) == 0);
    CHECK(l == 0 && r == 0);

    printf("haptic_pcm_to_rumble: asymmetric left/right and negative samples\n");
    fill_stereo(pcm, 128, -5000, 0);
    CHECK(haptic_pcm_to_rumble(pcm, sizeof pcm, &l, &r) == 1);
    CHECK(l >= 100 && l <= 180 && r == 0);

    fill_stereo(pcm, 128, 0, 12000);
    CHECK(haptic_pcm_to_rumble(pcm, sizeof pcm, &l, &r) == 1);
    CHECK(l == 0 && r == 255);

    printf("haptic_pcm_to_rumble: subtle tap clears minimum floor\n");
    fill_stereo(pcm, 128, 120, -120);
    CHECK(haptic_pcm_to_rumble(pcm, sizeof pcm, &l, &r) == 1);
    CHECK(l >= 24 && r >= 24 && l < 60 && r < 60);

    printf("haptic_pcm_to_rumble: empty / short input\n");
    CHECK(haptic_pcm_to_rumble(NULL, 512, &l, &r) == 0 && l == 0 && r == 0);
    CHECK(haptic_pcm_to_rumble(pcm, 3, &l, &r) == 0 && l == 0 && r == 0);

    printf(g_fail ? "%d check(s) failed\n" : "all haptic checks passed\n", g_fail);
    return g_fail != 0;
}
