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
    int32_t user_id;
    uint8_t left;
    uint8_t right;
    long    updated_at;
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

    for (i = 0; i < AVCAP2_HAPTIC_SLOTS; i++) {
        g_slots[i].user_id = -1;
        g_slots[i].left = 0;
        g_slots[i].right = 0;
        g_slots[i].updated_at = 0;
    }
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
    log_line("haptics: libSceAvcap2 haptic capture ready");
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
    log_line("haptics: PS5 haptic capture started");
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

void haptics_poll(long now, int active)
{
    int reads, k;
    int seen[AVCAP2_HAPTIC_SLOTS] = { 0 };
    int32_t seen_uid[AVCAP2_HAPTIC_SLOTS] = { -1, -1, -1, -1 };
    uint8_t tick_l[AVCAP2_HAPTIC_SLOTS] = { 0 };
    uint8_t tick_r[AVCAP2_HAPTIC_SLOTS] = { 0 };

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
            uint8_t l = 0, ri = 0;
            int nz;

            if (info.user_id[k] == -1) continue;
            nz = haptic_pcm_to_rumble(buf.slot[k], AVCAP2_HAPTIC_SLOT_SIZE, &l, &ri);
            seen[k] = 1;
            seen_uid[k] = info.user_id[k];
            if (l > tick_l[k]) tick_l[k] = l;
            if (ri > tick_r[k]) tick_r[k] = ri;

            if (nz && !g_logged_sample) {
                const uint8_t *p = buf.slot[k];
                g_logged_sample = 1;
                log_line("haptics: first signal r=%d slot=%d user=%#x -> L=%u R=%u "
                         "raw=%02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x",
                         r, k, (unsigned)info.user_id[k], l, ri,
                         p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7],
                         p[8], p[9], p[10], p[11], p[12], p[13], p[14], p[15]);
            }
        }
    }

    for (k = 0; k < AVCAP2_HAPTIC_SLOTS; k++) {
        if (!seen[k]) continue;
        g_slots[k].user_id = seen_uid[k];
        g_slots[k].left = tick_l[k];
        g_slots[k].right = tick_r[k];
        g_slots[k].updated_at = now;
    }
}

int haptics_get(int32_t user_id, long now, uint8_t *left, uint8_t *right)
{
    int i;
    uint8_t l = 0, r = 0;

    if (left) *left = 0;
    if (right) *right = 0;
    if (!g_started || user_id == -1) return 0;

    for (i = 0; i < AVCAP2_HAPTIC_SLOTS; i++) {
        if (g_slots[i].user_id != user_id) continue;
        if (now - g_slots[i].updated_at > T_HOLD_MS) continue;
        if (g_slots[i].left > l) l = g_slots[i].left;
        if (g_slots[i].right > r) r = g_slots[i].right;
    }
    if (left) *left = l;
    if (right) *right = r;
    return (l | r) != 0;
}
