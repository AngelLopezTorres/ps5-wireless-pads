#include "ps5_haptics.h"
#include "haptic_dsp.h"
#include "log.h"
#include "ps5_vpad.h"

#include <sys/types.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

#define IPMI_PATH               "/system/common/lib/libSceIpmi.sprx"
#define AVCAP2_PATH             "/system/common/lib/libSceAvcap2.sprx"

#define AVCAP2_ERR_EMPTY        0x81950002u
#define AVCAP2_ERR_OVERRUN      0x81950004u
#define AVCAP2_READ_NOWAIT      1u

#define AVCAP2_HAPTIC_SLOTS     4
#define AVCAP2_HAPTIC_SLOT_SIZE 512

#define T_REOPEN_MS             1000
#define T_HOLD_MS               90
#define MAX_READS_PER_TICK      16

/* From libkernel and ps5-payload-sdk (ps5/kernel.h). */
int      sceKernelLoadStartModule(const char *path, size_t argc, const void *argv,
                                  uint32_t flags, void *opt, int *res);
intptr_t kernel_dynlib_resolve(pid_t pid, uint32_t handle, const char *nid);

/* Exact parameter layout used by RemoteplayDaemon for sceAvcap2OpenHaptic. */
typedef struct {
    uint64_t size;      /* 0x18 */
    uint64_t unk08;     /* 0x10 */
    uint32_t source;    /* 2 (Remote Play haptic mix) */
    uint32_t unk14;     /* 0xFFFFFFFF */
} avcap2_haptic_param;

_Static_assert(sizeof(avcap2_haptic_param) == 0x18, "avcap2_haptic_param must be 24 bytes");

typedef struct {
    uint64_t size;                                                  /* 0x808 */
    uint8_t  slot[AVCAP2_HAPTIC_SLOTS][AVCAP2_HAPTIC_SLOT_SIZE];
} avcap2_haptic_buf;

_Static_assert(sizeof(avcap2_haptic_buf) == 0x808, "avcap2_haptic_buf must be 0x808 bytes");

typedef struct {
    uint64_t size;                                                  /* 0x18 */
    int32_t  user_id[AVCAP2_HAPTIC_SLOTS];
} avcap2_haptic_info;

_Static_assert(sizeof(avcap2_haptic_info) == 0x18, "avcap2_haptic_info must be 0x18 bytes");

typedef int (*avcap2_init_fn)(void);
typedef int (*avcap2_open_haptic_fn)(void **out, const avcap2_haptic_param *param, uint8_t kind);
typedef int (*avcap2_handle_fn)(void *h);
typedef int (*avcap2_read_haptic_fn)(void *h, avcap2_haptic_buf *buf,
                                     avcap2_haptic_info *info, uint32_t flags);

static avcap2_init_fn        p_init;
static avcap2_init_fn        p_term;
static avcap2_open_haptic_fn p_open_haptic;
static avcap2_handle_fn      p_start;
static avcap2_handle_fn      p_stop;
static avcap2_handle_fn      p_close;
static avcap2_read_haptic_fn p_read_haptic;

static int   g_loaded;
static int   g_inited;
static int   g_started;
static void *g_handle;
static long  g_retry_at;
static int   g_last_err;
static int   g_logged_sample;

typedef struct {
    int32_t          user_id;
    int              active;
    uint8_t          strong;
    uint8_t          weak;
    uint32_t         seq;
    long             updated_at;
    pad_hd_frame     hd;
    haptic_dsp_state dsp;
} haptic_slot;

static haptic_slot g_slots[AVCAP2_HAPTIC_SLOTS];

static void *resolve_nid(int mod, const char *nid, const char *name)
{
    intptr_t p = kernel_dynlib_resolve(getpid(), (uint32_t)mod, nid);

    if (!p) log_line("haptics: failed to resolve %s (%s)", name, nid);
    return (void *)p;
}

static void reset_slots(void)
{
    int i;

    memset(g_slots, 0, sizeof g_slots);
    for (i = 0; i < AVCAP2_HAPTIC_SLOTS; i++) g_slots[i].user_id = -1;
}

int haptics_init(void)
{
    int mod, res = 0, r;

    if (g_loaded) return 1;
    reset_slots();
    if (!vpad_creds_raise()) {
        log_line("haptics: could not raise credentials");
        return 0;
    }
    /* libSceAvcap2 imports libSceIpmi; load it first so IPC does not fault. */
    r = sceKernelLoadStartModule(IPMI_PATH, 0, NULL, 0, NULL, &res);
    if (r < 0) {
        log_line("haptics: load %s failed: %#x", IPMI_PATH, (unsigned)r);
        return 0;
    }
    mod = sceKernelLoadStartModule(AVCAP2_PATH, 0, NULL, 0, NULL, &res);
    if (mod < 0) {
        log_line("haptics: load %s failed: %#x", AVCAP2_PATH, (unsigned)mod);
        return 0;
    }

    p_init        = (avcap2_init_fn)resolve_nid(mod, "svzPXluOz8U", "sceAvcap2Initialize");
    p_term        = (avcap2_init_fn)resolve_nid(mod, "gojqghDU+1Y", "sceAvcap2Terminate");
    p_open_haptic = (avcap2_open_haptic_fn)resolve_nid(mod, "Tzk7-W5mp0A", "sceAvcap2OpenHaptic");
    p_start       = (avcap2_handle_fn)resolve_nid(mod, "8CGNCwBsItI", "sceAvcap2Start");
    p_stop        = (avcap2_handle_fn)resolve_nid(mod, "Z5dKK0xnQ8g", "sceAvcap2Stop");
    p_close       = (avcap2_handle_fn)resolve_nid(mod, "tR7gPe1i8hw", "sceAvcap2Close");
    p_read_haptic = (avcap2_read_haptic_fn)resolve_nid(mod, "1Xp85wUaVTE", "sceAvcap2ReadHaptic");
    if (!p_init || !p_term || !p_open_haptic || !p_start || !p_stop || !p_close || !p_read_haptic)
        return 0;

    g_loaded = 1;
    log_line("haptics: libSceAvcap2 HD haptic capture ready");
    return 1;
}

void haptics_close(void)
{
    if (g_started && g_handle) p_stop(g_handle);
    if (g_handle) p_close(g_handle);
    if (g_inited) p_term();
    g_started = 0;
    g_handle = NULL;
    g_inited = 0;
    reset_slots();
}

static int haptics_open(long now)
{
    avcap2_haptic_param param;
    const char *step = "Initialize";
    int r;

    if (!g_loaded) return 0;
    if (!vpad_creds_raise()) return 0;

    r = p_init();
    if (r < 0) goto fail;
    g_inited = 1;

    step = "OpenHaptic";
    memset(&param, 0, sizeof param);
    param.size = sizeof param;
    param.unk08 = 0x10;
    param.source = 2;
    param.unk14 = 0xFFFFFFFFu;
    r = p_open_haptic(&g_handle, &param, 0);
    if (r < 0 || !g_handle) {
        g_handle = NULL;
        goto fail;
    }

    step = "Start";
    r = p_start(g_handle);
    if (r < 0) goto fail;

    g_started = 1;
    g_last_err = 0;
    log_line("haptics: PS5 HD haptic capture started");
    return 1;

fail:
    if (r != g_last_err) {
        log_line("haptics: %s failed: %#x (will retry)", step, (unsigned)r);
        g_last_err = r;
    }
    haptics_close();
    g_retry_at = now + T_REOPEN_MS;
    return 0;
}

static unsigned hd_energy(const pad_hd_frame *hd)
{
    unsigned sum = 0;
    int s;

    for (s = 0; s < 3; s++) {
        sum += hd->left[s].lf_amp + hd->left[s].hf_amp
             + hd->right[s].lf_amp + hd->right[s].hf_amp;
    }
    return sum;
}

void haptics_poll(long now, int active)
{
    int reads, k;
    int seen[AVCAP2_HAPTIC_SLOTS] = { 0 };
    int32_t seen_uid[AVCAP2_HAPTIC_SLOTS] = { -1, -1, -1, -1 };
    int tick_active[AVCAP2_HAPTIC_SLOTS] = { 0 };
    uint8_t tick_strong[AVCAP2_HAPTIC_SLOTS] = { 0 };
    uint8_t tick_weak[AVCAP2_HAPTIC_SLOTS] = { 0 };
    unsigned tick_energy[AVCAP2_HAPTIC_SLOTS] = { 0 };
    pad_hd_frame tick_hd[AVCAP2_HAPTIC_SLOTS];

    if (!g_loaded) return;
    if (!active) {
        if (g_started) {
            haptics_close();
            log_line("haptics: paused (no active virtual pad)");
        }
        return;
    }
    if (!g_started) {
        if (now >= g_retry_at) haptics_open(now);
        return;
    }

    memset(tick_hd, 0, sizeof tick_hd);
    for (reads = 0; reads < MAX_READS_PER_TICK; reads++) {
        avcap2_haptic_buf buf;
        avcap2_haptic_info info;
        int r;

        memset(&buf, 0, sizeof buf);
        memset(&info, 0, sizeof info);
        buf.size = sizeof buf;
        info.size = sizeof info;

        r = p_read_haptic(g_handle, &buf, &info, AVCAP2_READ_NOWAIT);
        if ((unsigned)r == AVCAP2_ERR_EMPTY) break;
        if ((unsigned)r == AVCAP2_ERR_OVERRUN) continue;
        if (r < 0) {
            if (r != g_last_err) {
                log_line("haptics: ReadHaptic ended (%#x), reopening", (unsigned)r);
                g_last_err = r;
            }
            haptics_close();
            g_retry_at = now + T_REOPEN_MS;
            return;
        }
        if (r == 0) break;

        for (k = 0; k < AVCAP2_HAPTIC_SLOTS; k++) {
            pad_hd_frame hd;
            uint8_t st = 0, wk = 0;
            unsigned energy;
            int nz;

            if (info.user_id[k] == -1) continue;
            if (g_slots[k].user_id != info.user_id[k]) {
                g_slots[k].dsp.lp_l = 0;
                g_slots[k].dsp.lp_r = 0;
            }
            nz = haptic_pcm_analyze(&g_slots[k].dsp, buf.slot[k],
                                    AVCAP2_HAPTIC_SLOT_SIZE, &hd, &st, &wk);
            energy = nz ? hd_energy(&hd) : 0u;
            seen[k] = 1;
            seen_uid[k] = info.user_id[k];

            /* Keep the most energetic frame within this 4 ms tick so brief
             * haptic clicks are never overwritten by a trailing silent frame. */
            if (!tick_active[k] || energy >= tick_energy[k]) {
                tick_active[k] = nz;
                tick_strong[k] = st;
                tick_weak[k] = wk;
                tick_energy[k] = energy;
                tick_hd[k] = hd;
            }

            if (nz && !g_logged_sample) {
                const uint8_t *p = buf.slot[k];
                g_logged_sample = 1;
                log_line("haptics: first signal r=%d slot=%d user=%#x -> "
                         "L(lf=%u@%uHz hf=%u@%uHz) R(lf=%u@%uHz hf=%u@%uHz) "
                         "raw=%02x%02x%02x%02x %02x%02x%02x%02x",
                         r, k, (unsigned)info.user_id[k],
                         hd.left[0].lf_amp, hd.left[0].lf_freq,
                         hd.left[0].hf_amp, hd.left[0].hf_freq,
                         hd.right[0].lf_amp, hd.right[0].lf_freq,
                         hd.right[0].hf_amp, hd.right[0].hf_freq,
                         p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7]);
            }
        }
    }

    for (k = 0; k < AVCAP2_HAPTIC_SLOTS; k++) {
        if (!seen[k]) continue;
        g_slots[k].user_id = seen_uid[k];
        g_slots[k].active = tick_active[k];
        g_slots[k].strong = tick_strong[k];
        g_slots[k].weak = tick_weak[k];
        g_slots[k].hd = tick_hd[k];
        g_slots[k].updated_at = now;
        g_slots[k].seq++;
    }
}

int haptics_get(int32_t user_id, long now, pad_hd_frame *hd,
                uint8_t *strong, uint8_t *weak, uint32_t *seq)
{
    int i, best = -1;
    unsigned best_energy = 0;

    if (hd) memset(hd, 0, sizeof *hd);
    if (strong) *strong = 0;
    if (weak) *weak = 0;
    if (seq) *seq = 0;
    if (!g_started || user_id == -1) return 0;

    for (i = 0; i < AVCAP2_HAPTIC_SLOTS; i++) {
        unsigned e;
        if (g_slots[i].user_id != user_id || !g_slots[i].active) continue;
        if (now - g_slots[i].updated_at > T_HOLD_MS) continue;
        e = hd_energy(&g_slots[i].hd);
        if (best < 0 || e > best_energy) {
            best = i;
            best_energy = e;
        }
    }
    if (best < 0) return 0;
    if (hd) *hd = g_slots[best].hd;
    if (strong) *strong = g_slots[best].strong;
    if (weak) *weak = g_slots[best].weak;
    if (seq) *seq = g_slots[best].seq;
    return 1;
}
