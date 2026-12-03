/* The controller state every profile reduces its reports to, and what the
 * console may send back. Buttons use the bit layout of ScePadData.buttons,
 * so the PS5 output needs no remapping. */
#ifndef PH_PAD_H
#define PH_PAD_H

#include <stdint.h>

enum {
    PAD_CREATE   = 0x00000001u,     /* Share / Create / View */
    PAD_L3       = 0x00000002u,
    PAD_R3       = 0x00000004u,
    PAD_OPTIONS  = 0x00000008u,
    PAD_UP       = 0x00000010u,
    PAD_RIGHT    = 0x00000020u,
    PAD_DOWN     = 0x00000040u,
    PAD_LEFT     = 0x00000080u,
    PAD_L2       = 0x00000100u,
    PAD_R2       = 0x00000200u,
    PAD_L1       = 0x00000400u,
    PAD_R1       = 0x00000800u,
    PAD_TRIANGLE = 0x00001000u,
    PAD_CIRCLE   = 0x00002000u,
    PAD_CROSS    = 0x00004000u,
    PAD_SQUARE   = 0x00008000u,
    PAD_PS       = 0x00010000u,
    PAD_TOUCHPAD = 0x00100000u,
};

typedef struct {
    uint32_t buttons;
    uint8_t  lx, ly, rx, ry;        /* 0..255, 128 centred, y grows downwards */
    uint8_t  l2, r2;                /* 0..255 */

    uint8_t  has_motion;            /* raw sensor counts, as the pad sends them */
    int16_t  gyro[3], accel[3];

    uint8_t  has_touch;
    struct { uint8_t down; uint16_t x, y; } touch[2];

    uint8_t  has_battery;
    uint8_t  battery_pct, charging;
} pad_state;

/* One dual-band LRA sample for HD Rumble 2 (Switch 2 Pro Controller). */
typedef struct {
    uint16_t lf_freq;               /* low-band frequency in Hz (41..640) */
    uint16_t lf_amp;                /* low-band amplitude (0..1023) */
    uint16_t hf_freq;               /* high-band frequency in Hz (41..640) */
    uint16_t hf_amp;                /* high-band amplitude (0..1023) */
} pad_hd_sample;

/* Three chronological stereo sub-frames derived from a PS5 haptic PCM chunk. */
typedef struct {
    pad_hd_sample left[3];
    pad_hd_sample right[3];
} pad_hd_frame;

/* What the console asks of the controller. */
typedef struct {
    uint8_t strong, weak;           /* rumble motors, 0..255 */
    uint8_t r, g, b;                /* light bar, where there is one */
    uint8_t player;                 /* 1-based player number */
    uint8_t pulse_10ms;             /* > 0: a rumble that ends by itself after
                                       this many 10 ms (test pulse); 0: until
                                       the next report */
    uint8_t      has_hd;            /* 1: hd carries stereo dual-band sub-frames */
    pad_hd_frame hd;
} pad_output;

typedef struct {
    uint16_t vid, pid;
    const char *profile;
    unsigned char addr[6];
} pad_info;

static inline void pad_state_reset(pad_state *s)
{
    *s = (pad_state){ 0 };
    s->lx = s->ly = s->rx = s->ry = 128;
}

#endif
