/* Linux host harness: runs PadBridge's real Bluetooth stack and web UI
 * directly on a local Bluetooth adapter via Linux HCI_CHANNEL_USER, so real
 * controllers (including Switch 2 Pro Controller) can be tested on a PC.
 *
 * Usage:
 *   sudo ./build/linux_test [--dev N] [--port P] [--pair] [--raw]
 *
 * Brings hciN down to claim HCI_CHANNEL_USER and restores it on exit (Ctrl+C).
 */
#include "../src/host.h"
#include "../src/log.h"
#include "../src/profiles.h"
#include "../src/util.h"
#include "../src/web.h"

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef AF_BLUETOOTH
#define AF_BLUETOOTH 31
#endif
#define BTPROTO_HCI      1
#define HCI_CHANNEL_USER 1
#define HCIDEVUP         _IOW('H', 201, int)
#define HCIDEVDOWN       _IOW('H', 202, int)

#define HCI_PKT_CMD      0x01
#define HCI_PKT_ACL      0x02
#define HCI_PKT_EVT      0x04

struct sockaddr_hci {
    sa_family_t    hci_family;
    unsigned short hci_dev;
    unsigned short hci_channel;
};

#define RING 128

typedef struct {
    unsigned char d[RING][HCI_PKT_MAX];
    int len[RING];
    int head, count;
} ring;

typedef struct {
    int fd;
    int dev;
    int raw;
    int dead;
    ring ev, acl;
} linux_hci;

static volatile sig_atomic_t g_sigstop;

static void on_sig(int sig)
{
    (void)sig;
    g_sigstop = 1;
}

static void ring_put(ring *r, const unsigned char *p, int n)
{
    int slot;

    if (n <= 0 || n > HCI_PKT_MAX) return;
    if (r->count == RING) {
        r->head = (r->head + 1) % RING;
        r->count--;
    }
    slot = (r->head + r->count) % RING;
    memcpy(r->d[slot], p, (size_t)n);
    r->len[slot] = n;
    r->count++;
}

static int ring_get(ring *r, unsigned char *out, int max)
{
    int n;

    if (!r->count) return 0;
    n = r->len[r->head] < max ? r->len[r->head] : max;
    memcpy(out, r->d[r->head], (size_t)n);
    r->head = (r->head + 1) % RING;
    r->count--;
    return n;
}

static void hci_dev_ctl(int dev, unsigned long req)
{
    int ctl = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, BTPROTO_HCI);
    if (ctl < 0) return;
    (void)ioctl(ctl, req, dev);
    close(ctl);
}

static int hci_write_all(int fd, const unsigned char *buf, int len)
{
    ssize_t n;

    do {
        n = write(fd, buf, (size_t)len);
    } while (n < 0 && errno == EINTR);
    return n == len;
}

static int op_cmd(void *ctx, unsigned op, const void *params, int plen)
{
    linux_hci *c = ctx;
    unsigned char pkt[4 + 255];

    if (c->dead || plen < 0 || plen > 255) return 0;
    pkt[0] = HCI_PKT_CMD;
    put16(pkt + 1, op);
    pkt[3] = (unsigned char)plen;
    if (plen > 0) memcpy(pkt + 4, params, (size_t)plen);
    if (!hci_write_all(c->fd, pkt, 4 + plen)) {
        if (errno != EAGAIN && errno != EWOULDBLOCK) c->dead = 1;
        return 0;
    }
    return 1;
}

static int op_acl_send(void *ctx, const unsigned char *pkt, int len)
{
    linux_hci *c = ctx;
    unsigned char buf[1 + HCI_PKT_MAX];

    if (c->dead || len < 4 || len > HCI_PKT_MAX) return 0;
    if (c->raw && len >= 9 && le16(pkt + 6) == 0x0004 &&
        (pkt[8] == 0x02 || pkt[8] == 0x12 || pkt[8] == 0x52)) {
        int i, plen = len - 8;
        printf("[tx att]");
        for (i = 0; i < plen && i < 32; i++) printf(" %02x", pkt[8 + i]);
        if (plen > 32) printf(" ...");
        printf("\n");
        fflush(stdout);
    }
    buf[0] = HCI_PKT_ACL;
    memcpy(buf + 1, pkt, (size_t)len);
    if (!hci_write_all(c->fd, buf, 1 + len)) {
        if (errno != EAGAIN && errno != EWOULDBLOCK) c->dead = 1;
        return 0;
    }
    return 1;
}

static void dump_raw_acl(const unsigned char *acl, int len)
{
    /* ACL: [0..1] handle/flags [2..3] acl_len [4..5] l2cap_len [6..7] cid [8..] payload */
    unsigned hdr, pb, cid;
    if (len < 9) return;
    hdr = le16(acl);
    pb = (hdr >> 12) & 3u;
    if (pb == 1) return; /* continuation fragment */
    cid = le16(acl + 6);
    if (cid == 0x0004 && acl[8] == 0x1B && len >= 11) {
        static long last_t;
        static uint16_t last_hd;
        long now = now_ms();
        uint16_t hd = (uint16_t)le16(acl + 9);
        int i, plen = len - 11;
        if (hd != 0x001A && hd == last_hd && now - last_t < 250) return;
        last_t = now;
        last_hd = hd;
        printf("[raw notify handle=%#06x l2len=%u fraglen=%d]", hd, le16(acl + 4), plen);
        for (i = 0; i < plen && i < 32; i++) printf(" %02x", acl[11 + i]);
        if (plen > 32) printf(" ...");
        printf("\n");
        fflush(stdout);
    } else if (cid == 0x0005 || cid == 0x0006 || (cid == 0x0004 && acl[8] == 0x01)) {
        int i, plen = len - 8;
        printf("[raw l2 cid=%#06x l2len=%u]", cid, le16(acl + 4));
        for (i = 0; i < plen && i < 24; i++) printf(" %02x", acl[8 + i]);
        printf("\n");
        fflush(stdout);
    }
}

static int op_pump(void *ctx, int timeout_ms)
{
    linux_hci *c = ctx;
    struct pollfd pfd;
    int r;

    if (c->dead) return -1;
    pfd.fd = c->fd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    r = poll(&pfd, 1, timeout_ms);
    if (r < 0) return errno == EINTR ? 0 : -1;
    if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
        c->dead = 1;
        return -1;
    }
    while (pfd.revents & POLLIN) {
        unsigned char buf[1 + HCI_PKT_MAX];
        ssize_t n = read(c->fd, buf, sizeof buf);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
            c->dead = 1;
            return -1;
        }
        if (buf[0] == HCI_PKT_EVT && n > 1) {
            ring_put(&c->ev, buf + 1, (int)(n - 1));
        } else if (buf[0] == HCI_PKT_ACL && n > 1) {
            if (c->raw) dump_raw_acl(buf + 1, (int)(n - 1));
            ring_put(&c->acl, buf + 1, (int)(n - 1));
        }
        pfd.revents = 0;
        if (poll(&pfd, 1, 0) <= 0) break;
    }
    return c->ev.count || c->acl.count;
}

static int op_next_event(void *ctx, unsigned char *out, int max)
{
    linux_hci *c = ctx;
    return ring_get(&c->ev, out, max);
}

static int op_next_acl(void *ctx, unsigned char *out, int max)
{
    linux_hci *c = ctx;
    return ring_get(&c->acl, out, max);
}

static void op_close(void *ctx)
{
    linux_hci *c = ctx;

    if (c->fd >= 0) close(c->fd);
    c->fd = -1;
    hci_dev_ctl(c->dev, HCIDEVUP);
}

static const hci_ops k_linux_ops = {
    op_cmd, op_acl_send, op_pump, op_next_event, op_next_acl, op_close, NULL,
};

static int init_cmd_sync(linux_hci *c, unsigned op, const void *params, int plen)
{
    long deadline = now_ms() + 3000;
    unsigned char ev[HCI_PKT_MAX];

    if (!op_cmd(c, op, params, plen)) return 0;
    while (now_ms() < deadline) {
        int n;
        if (op_pump(c, 50) < 0) return 0;
        while ((n = op_next_event(c, ev, (int)sizeof ev)) > 0) {
            if (ev[0] == 0x0E && n >= 6 && le16(ev + 3) == op)
                return ev[5] == 0;
        }
    }
    return 0;
}

static int linux_hci_open(linux_hci *c, int dev, int raw)
{
    struct sockaddr_hci sa;
    static const unsigned char le_host[2] = { 0x01, 0x01 };
    int i;

    memset(c, 0, sizeof *c);
    c->fd = -1;
    c->dev = dev;
    c->raw = raw;

    /* HCI_CHANNEL_USER requires the adapter to be DOWN first. */
    hci_dev_ctl(dev, HCIDEVDOWN);

    c->fd = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK, BTPROTO_HCI);
    if (c->fd < 0) {
        fprintf(stderr, "linux_test: socket(AF_BLUETOOTH) failed: %s\n", strerror(errno));
        return 0;
    }

    memset(&sa, 0, sizeof sa);
    sa.hci_family = AF_BLUETOOTH;
    sa.hci_dev = (unsigned short)dev;
    sa.hci_channel = HCI_CHANNEL_USER;

    /* Kernel may take a moment to finish tearing down hciN. */
    for (i = 0; i < 20; i++) {
        if (bind(c->fd, (struct sockaddr *)&sa, sizeof sa) == 0) break;
        if (errno != EBUSY && errno != EALREADY) {
            fprintf(stderr, "linux_test: bind(hci%d, HCI_CHANNEL_USER) failed: %s\n"
                            "Hint: run with sudo (and if busy, stop bluetooth service briefly).\n",
                    dev, strerror(errno));
            close(c->fd);
            c->fd = -1;
            return 0;
        }
        usleep(100000);
    }
    if (i == 20) {
        fprintf(stderr, "linux_test: hci%d stayed busy; try: sudo systemctl stop bluetooth\n", dev);
        close(c->fd);
        c->fd = -1;
        return 0;
    }

    if (!init_cmd_sync(c, 0x0C03, NULL, 0)) {
        fprintf(stderr, "linux_test: HCI_Reset (0x0C03) failed\n");
        op_close(c);
        return 0;
    }
    /* Enable LE Host Support and default 251-byte LE Data Length on dual-mode adapters. */
    (void)init_cmd_sync(c, 0x0C6D, le_host, 2);
    {
        static const unsigned char dlen[4] = { 0xFB, 0x00, 0x48, 0x08 };
        (void)init_cmd_sync(c, 0x2024, dlen, 4);
    }
    return 1;
}

typedef struct {
    pad_state last[HOST_MAX_PADS];
    int has_last[HOST_MAX_PADS];
    long last_print[HOST_MAX_PADS];
} mon_ctx;

static void on_connect(void *ud, int slot, const pad_info *info)
{
    mon_ctx *m = ud;

    m->has_last[slot] = 0;
    printf("\n==> CONNECTED slot %d: %s (%04x:%04x, profile %s)\n",
           slot + 1, pad_display_name(info->vid, info->pid, info->profile),
           info->vid, info->pid, info->profile ? info->profile : "-");
    fflush(stdout);
}

static void on_disconnect(void *ud, int slot)
{
    mon_ctx *m = ud;

    m->has_last[slot] = 0;
    printf("\n==> DISCONNECTED slot %d\n", slot + 1);
    fflush(stdout);
}

static void on_state(void *ud, int slot, const pad_state *st)
{
    mon_ctx *m = ud;
    long now = now_ms();
    int btn_changed = !m->has_last[slot] || m->last[slot].buttons != st->buttons;
    int stick_moved = !m->has_last[slot] ||
                      abs((int)m->last[slot].lx - (int)st->lx) > 6 ||
                      abs((int)m->last[slot].ly - (int)st->ly) > 6 ||
                      abs((int)m->last[slot].rx - (int)st->rx) > 6 ||
                      abs((int)m->last[slot].ry - (int)st->ry) > 6;

    if (!btn_changed && !(stick_moved && now - m->last_print[slot] >= 80)) return;
    m->last[slot] = *st;
    m->has_last[slot] = 1;
    m->last_print[slot] = now;

    printf("[P%d] btn=%08x  L=(%3u,%3u) R=(%3u,%3u) L2=%3u R2=%3u",
           slot + 1, (unsigned)st->buttons, st->lx, st->ly, st->rx, st->ry, st->l2, st->r2);
    if (st->has_battery)
        printf("  bat=%u%%%s", st->battery_pct, st->charging ? "+" : "");
    printf("\n");
    fflush(stdout);
}

int main(int argc, char **argv)
{
    int dev = 0, port = 8095, auto_pair = 0, raw = 0, i;
    volatile int stop = 0, bt_state = WEB_BT_OK, retry = 0;
    linux_hci lh;
    hci_t hci = { &k_linux_ops, &lh };
    mon_ctx mon;
    host_events ev;
    host_t *h;
    web_cfg wc;
    web_t *w;

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--dev") == 0 && i + 1 < argc) dev = atoi(argv[++i]);
        else if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) port = atoi(argv[++i]);
        else if (strcmp(argv[i], "--pair") == 0) auto_pair = 1;
        else if (strcmp(argv[i], "--raw") == 0) raw = 1;
        else {
            fprintf(stderr, "Usage: %s [--dev N] [--port P] [--pair] [--raw]\n", argv[0]);
            return 2;
        }
    }

    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);

    log_open("build/linux_test.log");
    if (!linux_hci_open(&lh, dev, raw)) return 1;

    memset(&mon, 0, sizeof mon);
    memset(&ev, 0, sizeof ev);
    ev.on_connect = on_connect;
    ev.on_state = on_state;
    ev.on_disconnect = on_disconnect;
    ev.ud = &mon;

    h = host_open(hci, "build/linux_test.db", &ev);
    if (!h) {
        fprintf(stderr, "linux_test: host_open failed (see build/linux_test.log)\n");
        op_close(&lh);
        return 1;
    }

    memset(&wc, 0, sizeof wc);
    wc.host = &h;
    wc.stop = &stop;
    wc.retry = &retry;
    wc.bt_state = &bt_state;
    wc.bt_reason = "";
    wc.log_path = "build/linux_test.log";
    wc.version = "linux-test";
    wc.combo_text = "Ctrl+C to stop";
    w = web_start(&wc, port);

    printf("PadBridge Linux Bluetooth test running on hci%d\n", dev);
    if (w) printf("Web UI: http://localhost:%d/\n", port);
    printf("Press Ctrl+C to stop and restore hci%d.\n", dev);
    if (auto_pair) {
        printf("Pairing window open for 60 s -- hold Sync on your Pro Controller 2 now!\n");
        host_pair(h, 60);
    } else {
        printf("Open the Web UI and click 'Pair a controller (60 s)', or run with --pair.\n");
    }
    fflush(stdout);

    while (!g_sigstop && !stop) {
        host_poll(h, 5);
        if (w) web_poll(w);
        if (host_transport_lost(h)) {
            fprintf(stderr, "linux_test: Bluetooth transport lost\n");
            break;
        }
    }

    printf("\nStopping and restoring hci%d...\n", dev);
    if (w) web_stop(w);
    host_close(h);
    log_close();
    return 0;
}
