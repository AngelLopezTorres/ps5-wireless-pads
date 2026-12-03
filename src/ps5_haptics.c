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
#define HAPTIC_PKT_MS           14      /* 42.67 ms chunk / 3 chronological packets */
#define HAPTIC_STALE_MS         24      /* expire cleanly if stream goes silent */
#define HAPTIC_Q_CAP            6       /* up to 2 chunks (85 ms) buffered */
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
    int32_t  device_id[AVCAP2_HAPTIC_SLOTS];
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
    int32_t          device_id;
    haptic_dsp_state dsp;
    haptic_packet    q[HAPTIC_Q_CAP];
    int              q_head;
    int              q_len;
    haptic_packet    cur;
    int              has_cur;
    long             cur_at;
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
    for (i = 0; i < AVCAP2_HAPTIC_SLOTS; i++) g_slots[i].device_id = -1;
}

static void slot_push(haptic_slot *s, const haptic_packet *pkt)
{
    int tail;

    if (s->q_len >= HAPTIC_Q_CAP) {
        s->q_head = (s->q_head + 1) % HAPTIC_Q_CAP;
        s->q_len--;
    }
    tail = (s->q_head + s->q_len) % HAPTIC_Q_CAP;
    s->q[tail] = *pkt;
    s->q_len++;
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
    g_logged_sample = 0;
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

void haptics_poll(long now, int active)
{
    int reads, k;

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
            haptic_slot *s = &g_slots[k];
            haptic_packet pkts[HAPTIC_PACKETS_PER_CHUNK];
            unsigned pk_l = 0, pk_r = 0;
            int n, p;

            if (info.device_id[k] == -1) continue;
            if (s->device_id != info.device_id[k]) {
                memset(s, 0, sizeof *s);
                s->device_id = info.device_id[k];
            }
            n = haptic_pcm_analyze_chunk(&s->dsp, buf.slot[k], AVCAP2_HAPTIC_SLOT_SIZE,
                                         pkts, &pk_l, &pk_r);
            for (p = 0; p < n; p++) {
                slot_push(s, &pkts[p]);
                if (pkts[p].active && !g_logged_sample) {
                    const pad_hd_frame *hd = &pkts[p].hd;
                    g_logged_sample = 1;
                    log_line("haptics: first signal r=%d slot=%d dev=%#x -> "
                             "L(lf=%u@%uHz hf=%u@%uHz) R(lf=%u@%uHz hf=%u@%uHz) "
                             "pk=%u/%u",
                             r, k, (unsigned)info.device_id[k],
                             hd->left[0].lf_amp, hd->left[0].lf_freq,
                             hd->left[0].hf_amp, hd->left[0].hf_freq,
                             hd->right[0].lf_amp, hd->right[0].lf_freq,
                             hd->right[0].hf_amp, hd->right[0].hf_freq,
                             pk_l, pk_r);
                }
            }
        }
    }
}

int haptics_step(int32_t device_id, long now, pad_hd_frame *hd,
                 uint8_t *strong, uint8_t *weak, int *is_new)
{
    int i;
    haptic_slot *s = NULL;

    if (hd) memset(hd, 0, sizeof *hd);
    if (strong) *strong = 0;
    if (weak) *weak = 0;
    if (is_new) *is_new = 0;
    if (!g_started || device_id == -1) return 0;

    for (i = 0; i < AVCAP2_HAPTIC_SLOTS; i++) {
        if (g_slots[i].device_id == device_id) {
            s = &g_slots[i];
            break;
        }
    }
    if (!s) return 0;

    if (s->q_len > 0 && (!s->has_cur || now - s->cur_at >= HAPTIC_PKT_MS)) {
        s->cur = s->q[s->q_head];
        s->q_head = (s->q_head + 1) % HAPTIC_Q_CAP;
        s->q_len--;
        s->has_cur = 1;
        s->cur_at = now;
        if (is_new) *is_new = 1;
    } else if (s->has_cur && s->q_len == 0 && now - s->cur_at >= HAPTIC_STALE_MS) {
        s->has_cur = 0;
        memset(&s->cur, 0, sizeof s->cur);
    }

    if (!s->has_cur || !s->cur.active) return 0;
    if (hd) *hd = s->cur.hd;
    if (strong) *strong = s->cur.strong;
    if (weak) *weak = s->cur.weak;
    return 1;
}
