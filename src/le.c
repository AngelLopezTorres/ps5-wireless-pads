/* Bluetooth LE game controllers: HID over GATT (HOGP), as current Xbox
 * controllers and many others speak it.
 *
 *   scanning    pads advertise; in the pairing window any that looks like a
 *               gamepad is taken, otherwise only paired ones (also behind
 *               resolvable private addresses, through their IRK)
 *   pairing     SMP as initiator, "Just Works": LE Secure Connections when
 *               both sides can (the controller does the P-256 maths), LE
 *               legacy otherwise. The keys the pad hands out are stored.
 *   encryption  with the long-term key, on every reconnection
 *   GATT        PnP ID (vendor, product), the HID service, its reports and
 *               their Report References, the Report Map when no profile
 *               knows the pad, then notifications on for every input report
 *
 * Input reports arrive as notifications and go through the same profiles
 * as Classic pads; output reports go out as Write Commands.
 */
#include "host_int.h"
#include "log.h"
#include "smp_crypto.h"
#include "util.h"

#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define OP_LE_SET_EVENT_MASK     0x2001
#define OP_LE_READ_BUFFER_SIZE   0x2002
#define OP_LE_SET_SCAN_PARAMS    0x200B
#define OP_LE_SET_SCAN_ENABLE    0x200C
#define OP_LE_CREATE_CONN        0x200D
#define OP_LE_CREATE_CONN_CANCEL 0x200E
#define OP_LE_CONN_UPDATE        0x2013
#define OP_LE_START_ENCRYPTION   0x2019
#define OP_LE_SET_DATA_LENGTH    0x2022
#define OP_LE_WRITE_DEF_DATA_LEN 0x2024
#define OP_LE_READ_LOCAL_P256    0x2025
#define OP_LE_GENERATE_DHKEY     0x2026

#define CID_ATT     0x0004
#define CID_LE_SIG  0x0005
#define CID_SMP     0x0006

/* SMP commands. */
#define SMP_PAIRING_REQ     0x01
#define SMP_PAIRING_RSP     0x02
#define SMP_CONFIRM         0x03
#define SMP_RANDOM          0x04
#define SMP_PAIRING_FAILED  0x05
#define SMP_ENC_INFO        0x06
#define SMP_CENTRAL_ID      0x07
#define SMP_ID_INFO         0x08
#define SMP_ID_ADDR         0x09
#define SMP_SECURITY_REQ    0x0B
#define SMP_PUBLIC_KEY      0x0C
#define SMP_DHKEY_CHECK     0x0D

/* Connecting, one LE link at a time (le_link.cstate). */
enum { LC_NONE, LC_SCAN_OFF, LC_CREATING, LC_PENDING, LC_CANCELLING, LC_BACKOFF };


/* Pairing as initiator. */
enum {
    SMP_IDLE, SMP_WAIT_RSP, SMP_WAIT_PKEY, SMP_WAIT_CONFIRM, SMP_WAIT_RANDOM,
    SMP_WAIT_DHKEY, SMP_WAIT_CHECK, SMP_ENCRYPTING, SMP_KEYS, SMP_DONE, SMP_FAILED,
};

/* GATT discovery. */
enum {
    G_IDLE, G_MTU, G_PNP, G_SVC, G_CHARS, G_DESCS, G_REFS, G_MAP, G_CCCD,
    G_SW2_RSP_CCCD, G_SW2_INIT, G_SW2_RATE, G_SW2_IN_CCCD, G_SW2_RSP_OFF, G_DONE, G_FAILED,
};

#define UUID_HID_SERVICE    0x1812
#define UUID_PRIMARY        0x2800
#define UUID_CHAR_DECL      0x2803
#define UUID_CCCD           0x2902
#define UUID_REPORT_REF     0x2908
#define UUID_REPORT_MAP     0x2A4B
#define UUID_REPORT         0x2A4D
#define UUID_PNP_ID         0x2A50

/* Nintendo Switch 2 BLE: manufacturer data company id 0x0553, custom 128-bit
 * GATT characteristics (stored LSB-first as sent on the wire). */
#define SW2_COMPANY_ID      0x0553
#define SW2_VID             0x057E
#define SW2_PID_PRO2        0x2069

enum {
    SW2_ROLE_NONE,
    SW2_ROLE_IN_PRO2,       /* 7492866c-ec3e-4619-8258-32755ffcc0f8 (Report 0x09) */
    SW2_ROLE_IN_PRO2_AUD,   /* 7492866c-ec3e-4619-8258-32755ffcc0f9 (Report 0x09 + audio) */
    SW2_ROLE_IN_COMMON,     /* ab7de9be-89fe-49ad-828f-118f09df7fd2 (Report 0x05) */
    SW2_ROLE_RSP,           /* c765a961-d9d8-4d36-a20a-5315b111836a (command response) */
    SW2_ROLE_CMD,           /* 649d4ac9-8eb7-4e6c-af44-1ea54fe5f005 (command write) */
    SW2_ROLE_OUT,           /* cc483f51-9258-427d-a939-630c31f72b05 (HD rumble output) */
};

static const uint8_t k_sw2_uuid_in_pro2[16] = {
    0xF8, 0xC0, 0xFC, 0x5F, 0x75, 0x32, 0x58, 0x82, 0x19, 0x46, 0x3E, 0xEC, 0x6C, 0x86, 0x92, 0x74,
};
static const uint8_t k_sw2_uuid_in_pro2_aud[16] = {
    0xF9, 0xC0, 0xFC, 0x5F, 0x75, 0x32, 0x58, 0x82, 0x19, 0x46, 0x3E, 0xEC, 0x6C, 0x86, 0x92, 0x74,
};
static const uint8_t k_sw2_uuid_in_common[16] = {
    0xD2, 0x7F, 0xDF, 0x09, 0x8F, 0x11, 0x8F, 0x82, 0xAD, 0x49, 0xFE, 0x89, 0xBE, 0xE9, 0x7D, 0xAB,
};
static const uint8_t k_sw2_uuid_cmd[16] = {
    0x05, 0xF0, 0xE5, 0x4F, 0xA5, 0x1E, 0x44, 0xAF, 0x6C, 0x4E, 0xB7, 0x8E, 0xC9, 0x4A, 0x9D, 0x64,
};
static const uint8_t k_sw2_uuid_rsp[16] = {
    0x6A, 0x83, 0x11, 0xB1, 0x15, 0x53, 0x0A, 0xA2, 0x36, 0x4D, 0xD8, 0xD9, 0x61, 0xA9, 0x65, 0xC7,
};
static const uint8_t k_sw2_uuid_out_pro2[16] = {
    0x05, 0x2B, 0xF7, 0x31, 0x0C, 0x63, 0x39, 0xA9, 0x7D, 0x42, 0x58, 0x92, 0x51, 0x3F, 0x48, 0xCC,
};
static const uint8_t k_sw2_uuid_rate_desc[16] = {
    0xCB, 0x6E, 0x48, 0x80, 0xDF, 0x95, 0x57, 0x95, 0xEE, 0x4D, 0x24, 0x5A, 0x10, 0x55, 0x9D, 0x67,
};

static int is_sw2_ids(uint16_t vid, uint16_t pid)
{
    return vid == SW2_VID && pid == SW2_PID_PRO2;
}

static int sw2_char_role(const uint8_t uuid[16])
{
    if (memcmp(uuid, k_sw2_uuid_in_pro2, 16) == 0) return SW2_ROLE_IN_PRO2;
    if (memcmp(uuid, k_sw2_uuid_in_pro2_aud, 16) == 0) return SW2_ROLE_IN_PRO2_AUD;
    if (memcmp(uuid, k_sw2_uuid_in_common, 16) == 0) return SW2_ROLE_IN_COMMON;
    if (memcmp(uuid, k_sw2_uuid_rsp, 16) == 0) return SW2_ROLE_RSP;
    if (memcmp(uuid, k_sw2_uuid_cmd, 16) == 0) return SW2_ROLE_CMD;
    if (memcmp(uuid, k_sw2_uuid_out_pro2, 16) == 0) return SW2_ROLE_OUT;
    return SW2_ROLE_NONE;
}

#define OUR_MTU             247

#define T_LE_CONNECT     8000   /* LE Create Connection to Connection Complete */
#define T_LE_SCAN_OFF     300   /* scan disable answered, or taken as done */
#define T_LE_STATUS      1000   /* Create Connection's status, or taken as accepted */
#define T_LE_CANCEL      1000   /* Create Connection Cancel answered */
#define T_LE_CANCEL_END   300   /* then its Connection Complete (status 0x02) */
#define T_LE_ADDR_GAP    2000   /* one attempt per address at most this often */
#define T_LE_ADDR_REST   5000   /* after every retry was refused */
#define LE_RETRIES          3   /* after a refusal (0x0c) */

static const long k_le_backoff[LE_RETRIES] = { 300, 800, 1500 };
#define T_SMP_STEP       4000   /* no pairing progress: start over (SMP never repeats) */
#define T_ENC            4000   /* encryption with a stored key */
#define T_KEYS           3000   /* the pad's keys after encryption */
#define T_ATT_RESEND     1500
#define ATT_TRIES           4
#define T_SW2_CMD         400
#define T_SCAN_REFRESH   5000
#define T_SETUP         30000

/* ---- helpers --------------------------------------------------------------- */

/* 16 random bytes per call: AES in counter mode, keyed from the system's
 * entropy when there is any and from the clock regardless. */
static void rand_bytes(uint8_t *out, int n)
{
    static uint8_t key[16];
    static uint32_t counter;
    static int seeded;

    if (!seeded) {
        int fd = open("/dev/urandom", O_RDONLY);
        long t = now_ms();
        if (fd >= 0) {
            if (read(fd, key, sizeof key) != (ssize_t)sizeof key) memset(key, 0x5A, sizeof key);
            close(fd);
        }
        key[0] ^= (uint8_t)t;
        key[1] ^= (uint8_t)(t >> 8);
        key[2] ^= (uint8_t)(t >> 16);
        seeded = 1;
    }
    while (n > 0) {
        uint8_t in[16] = { 0 }, block[16];
        long t = now_ms();
        int k = n < 16 ? n : 16;

        counter++;
        put32(in, counter);
        put32(in + 4, (uint32_t)t);
        aes128(key, in, block);
        memcpy(out, block, (size_t)k);
        out += k;
        n -= k;
    }
}

static const uint8_t *link_id_addr(const link_t *l)
{
    return l->le_s.id_addr[0] | l->le_s.id_addr[1] | l->le_s.id_addr[2] |
           l->le_s.id_addr[3] | l->le_s.id_addr[4] | l->le_s.id_addr[5]
           ? l->le_s.id_addr : l->addr;
}

static db_rec *link_db(host_t *h, const link_t *l)
{
    return db_find(h, link_id_addr(l));
}

/* A paired LE pad behind this advertised address: by address, or a
 * resolvable private address its IRK resolves. */
static db_rec *known_pad(host_t *h, uint8_t type, const uint8_t *a)
{
    int i;

    for (i = 0; i < h->ndb; i++) {
        db_rec *d = &h->db[i];
        if (d->le && d->addr_type == type && memcmp(d->addr, a, 6) == 0) return d;
    }
    if (type != 1 || (a[5] & 0xC0) != 0x40) return NULL;   /* not resolvable */
    for (i = 0; i < h->ndb; i++) {
        db_rec *d = &h->db[i];
        uint8_t irk[16];
        uint32_t hash = (uint32_t)a[0] | (uint32_t)a[1] << 8 | (uint32_t)a[2] << 16;
        uint32_t prand = (uint32_t)a[3] | (uint32_t)a[4] << 8 | (uint32_t)a[5] << 16;
        if (!d->le || !d->has_irk) continue;
        smp_reverse(irk, d->irk, 16);
        if (smp_ah(irk, prand) == hash) return d;
    }
    return NULL;
}

/* ---- setup -------------------------------------------------------------------- */

void le_setup(host_t *h)
{
    /* LE events: connection complete, advertising report, connection
     * update, remote features, LTK request, ..., P-256 key, DHKey,
     * enhanced connection complete. */
    static const uint8_t mask[8] = { 0xFF, 0x03, 0, 0, 0, 0, 0, 0 };
    /* Active scanning (names come in scan responses), 60 ms every 60 ms. */
    static const uint8_t scan[7] = { 0x01, 0x60, 0x00, 0x60, 0x00, 0x00, 0x00 };

    if (!hci_sync(h, OP_LE_SET_EVENT_MASK, mask, 8)) {
        log_line("le: the controller does not do LE");
        h->le_ok = 0;
        return;
    }
    h->le_ok = 1;
    if (hci_sync(h, OP_LE_READ_BUFFER_SIZE, NULL, 0) && h->cc_len >= 9 &&
        h->cc[8] && le16(h->cc + 6)) {
        h->le_separate = 1;
        h->le_mtu = le16(h->cc + 6);
        h->lep.credits = h->lep.max = h->cc[8];
        log_line("le: %d LE buffers of %u bytes", h->lep.max, h->le_mtu);
    }
    hci_sync(h, OP_LE_SET_SCAN_PARAMS, scan, 7);
    {   /* Request 251-byte LE Data Length so 63-byte reports fit unfragmented. */
        static const uint8_t dlen[4] = { 0xFB, 0x00, 0x48, 0x08 };
        send_cmd(h, OP_LE_WRITE_DEF_DATA_LEN, dlen, 4);
    }
    /* Answered by an LE event; without it, pairing falls back to legacy. */
    send_cmd(h, OP_LE_READ_LOCAL_P256, NULL, 0);
}

/* Stops scanning if we started it. */
void le_shutdown(host_t *h)
{
    static const uint8_t off[2] = { 0, 0 };

    if (h->le_ok && h->le_scanning) {
        hci_sync(h, OP_LE_SET_SCAN_ENABLE, off, 2);
        h->le_scanning = 0;
    }
}

/* ---- sending -------------------------------------------------------------------- */

static void smp_send(host_t *h, link_t *l, uint8_t code, const uint8_t *d, int n)
{
    uint8_t p[72];

    p[0] = code;
    memcpy(p + 1, d, (size_t)n);
    l2_send(h, l, CID_SMP, p, n + 1);
    l->le_s.t_smp = now_ms();
}

/* Sends `n` bytes as the same bytes reversed: values held MSB first go
 * over the air LSB first. */
static void smp_send_rev(host_t *h, link_t *l, uint8_t code, const uint8_t *msb, int n)
{
    uint8_t v[64];

    smp_reverse(v, msb, (size_t)n);
    smp_send(h, l, code, v, n);
}

static void att_send(host_t *h, link_t *l, const uint8_t *req, int n)
{
    le_link *e = &l->le_s;

    if (req != e->req) {
        memcpy(e->req, req, (size_t)n);
        e->req_len = n;
        e->req_tries = 0;
    }
    e->req_tries++;
    e->t_req = now_ms();
    l2_send(h, l, CID_ATT, e->req, e->req_len);
}

static void start_encryption(host_t *h, link_t *l, const uint8_t ltk_lsb[16],
                             const uint8_t rand[8], uint16_t ediv)
{
    uint8_t p[28];

    put16(p, l->handle);
    memcpy(p + 2, rand, 8);
    put16(p + 10, ediv);
    memcpy(p + 12, ltk_lsb, 16);
    send_cmd(h, OP_LE_START_ENCRYPTION, p, 28);
    l->le_s.enc_sent = 1;
    l->le_s.t_enc = now_ms();
}

/* ---- connecting -------------------------------------------------------------- */

/* Diagnostics, at most 12 lines every 10 s. */
static int le_diag_ok(host_t *h)
{
    long now = now_ms();

    if (now - h->le_diag_t > 10000) {
        if (h->le_diag_skipped) log_line("le: %d diagnostic line(s) skipped", h->le_diag_skipped);
        h->le_diag_t = now;
        h->le_diag_n = h->le_diag_skipped = 0;
    }
    if (h->le_diag_n >= 12) {
        h->le_diag_skipped++;
        return 0;
    }
    h->le_diag_n++;
    return 1;
}

#define LE_DIAG(h, ...) do { if (le_diag_ok(h)) log_line(__VA_ARGS__); } while (0)

static const char *st_str(int st, char *buf, size_t n)
{
    if (st < 0) return "no reply";
    snprintf(buf, n, "0x%02x", (unsigned)st & 0xFFu);
    return buf;
}

/* No attempt on an address until a given time. */
static int le_held(host_t *h, const uint8_t *addr, long now)
{
    int i;

    for (i = 0; i < 4; i++)
        if (memcmp(h->le_hold[i].addr, addr, 6) == 0 && now < h->le_hold[i].until) return 1;
    return 0;
}

static void le_hold(host_t *h, const uint8_t *addr, long until)
{
    int i;

    for (i = 0; i < 4; i++) {
        if (memcmp(h->le_hold[i].addr, addr, 6) == 0) {
            if (until > h->le_hold[i].until) h->le_hold[i].until = until;
            return;
        }
    }
    i = h->le_hold_next;
    h->le_hold_next = (i + 1) % 4;
    memcpy(h->le_hold[i].addr, addr, 6);
    h->le_hold[i].until = until;
}

/* The LE link being connected, if any: there is one at a time. */
static link_t *le_connecting(host_t *h)
{
    int i;

    for (i = 0; i < HOST_MAX_PADS; i++) {
        link_t *l = &h->links[i];
        if (l->used && l->le && !l->connected && l->le_s.cstate != LC_NONE) return l;
    }
    return NULL;
}

/* Some controllers will not scan and connect at once: our scan is turned
 * off, and Create Connection waits for that to be answered. */
static void le_scan_off(host_t *h, link_t *l, long now)
{
    static const uint8_t off[2] = { 0, 0 };

    if (send_cmd(h, OP_LE_SET_SCAN_ENABLE, off, 2)) h->le_scan_out++;
    h->le_scan_last = 0;
    h->le_scanning = 0;
    l->le_s.cstate = LC_SCAN_OFF;
    l->le_s.st_scan = l->le_s.st_create = l->le_s.st_cancel = -1;
    l->le_s.cancel_done = l->le_s.saw02 = 0;
    l->le_s.t_cstate = now;
}

static void le_create(host_t *h, link_t *l, long now)
{
    uint8_t p[25];

    put16(p, 0x0060);                   /* scan interval */
    put16(p + 2, 0x0030);               /* scan window */
    p[4] = 0;                           /* this address, not the accept list */
    p[5] = l->le_s.addr_type;
    memcpy(p + 6, l->addr, 6);
    p[12] = 0;                          /* our public address */
    put16(p + 13, 6);                   /* interval 7.5 .. 15 ms */
    put16(p + 15, 12);
    put16(p + 17, 0);                   /* no latency */
    put16(p + 19, 400);                 /* supervision timeout 4 s */
    put16(p + 21, 0);
    put16(p + 23, 0);
    send_cmd(h, OP_LE_CREATE_CONN, p, 25);
    l->le_s.cstate = LC_CREATING;
    l->le_s.t_cstate = now;
    l->t_create = now;
}

static void le_connect(host_t *h, uint8_t type, const uint8_t *addr, db_rec *bond,
                       uint16_t sw2_vid, uint16_t sw2_pid)
{
    long now = now_ms();
    link_t *l = link_new(h, addr);

    if (!l) return;
    l->le = 1;
    l->le_s.addr_type = type;
    if (bond) {
        l->le_s.bonded = 1;
        memcpy(l->le_s.id_addr, bond->addr, 6);
        l->le_s.id_type = bond->addr_type;
        if (bond->vid || bond->pid) {
            l->vid = bond->vid;
            l->pid = bond->pid;
            l->ids_known = 1;
            if (is_sw2_ids(bond->vid, bond->pid)) l->le_s.sw2 = 1;
        }
    } else {
        l->pairing = 1;
        if (is_sw2_ids(sw2_vid, sw2_pid)) {
            l->le_s.sw2 = 1;
            l->vid = sw2_vid;
            l->pid = sw2_pid;
            l->ids_known = 1;
        }
    }
    l->le_s.ctries = 1;
    le_hold(h, addr, now + T_LE_ADDR_GAP);
    log_line("le pad %s: connecting%s", addr_str(addr), bond ? "" : " to pair");
    le_scan_off(h, l, now);
}

/* One try refused: a line on what each command answered, then wait and
 * try again, or give the address a rest. */
static void le_try_again(host_t *h, link_t *l, long now)
{
    le_link *e = &l->le_s;
    char b1[12], b2[12], b3[12], who[48];

    if (e->saw02 && memcmp(e->addr02, l->addr, 6) != 0)
        snprintf(who, sizeof who, "ended a pending one to %s", addr_str(e->addr02));
    else
        snprintf(who, sizeof who, "%s", e->saw02 ? "ended a pending one (0x02)" : "nothing ended");
    if (e->ctries > LE_RETRIES) {
        log_line("le pad %s: connection refused (status %#04x) on %d tries, cancel needed; "
                 "next attempt in %d s", addr_str(l->addr), e->st_create, e->ctries,
                 T_LE_ADDR_REST / 1000);
        le_hold(h, l->addr, now + T_LE_ADDR_REST);
        link_free(h, l);
        return;
    }
    LE_DIAG(h, "le pad %s: try %d refused: scan off 0x200C %s, create 0x200D %s, "
               "cancel 0x200E %s, %s; again in %ld ms", addr_str(l->addr), e->ctries,
            st_str(e->st_scan, b1, sizeof b1), st_str(e->st_create, b2, sizeof b2),
            st_str(e->st_cancel, b3, sizeof b3), who, k_le_backoff[e->ctries - 1]);
    e->cstate = LC_BACKOFF;
    e->t_retry = now + k_le_backoff[e->ctries - 1];
}

/* Command Complete: scan enable and Create Connection Cancel. */
void le_on_cmd_complete(host_t *h, unsigned op, int status)
{
    link_t *l;
    long now = now_ms();

    if (op == OP_LE_SET_SCAN_ENABLE) {
        if (h->le_scan_out > 0) h->le_scan_out--;
        l = le_connecting(h);
        if (l && l->le_s.cstate == LC_SCAN_OFF) {
            l->le_s.st_scan = status;
            if (h->le_scan_out == 0) le_create(h, l, now);
        } else if (status != 0) {
            LE_DIAG(h, "le: scan %s (0x200C) answered status %#04x",
                    h->le_scan_last ? "on" : "off", status);
        }
    } else if (op == OP_LE_CREATE_CONN_CANCEL) {
        l = le_connecting(h);
        if (!l || l->le_s.cstate != LC_CANCELLING) return;
        l->le_s.st_cancel = status;
        l->le_s.cancel_done = 1;
        l->le_s.t_cstate = now;
        /* 0x0c: nothing was pending, so no Connection Complete follows. */
        if (status != 0 || l->le_s.saw02) le_try_again(h, l, now);
    }
}

/* Command Status of LE Create Connection. The system's driver shares the
 * controller, so it can be theirs: only the one awaited is taken. */
void le_on_create_status(host_t *h, int status)
{
    link_t *l = le_connecting(h);
    long now = now_ms();

    if (!l || l->le_s.cstate != LC_CREATING) {
        if (status != 0) LE_DIAG(h, "le: a create connection (0x200D) not ours answered %#04x", status);
        return;
    }
    l->le_s.st_create = status;
    if (status == 0) {
        l->le_s.cstate = LC_PENDING;
        l->t_create = now;
        return;
    }
    if (status == 0x0C) {
        /* Command Disallowed: a connection is already being made, by a
         * stale attempt or the system. It is cancelled, and ours tried
         * again shortly. */
        send_cmd(h, OP_LE_CREATE_CONN_CANCEL, NULL, 0);
        l->le_s.cancel_needed = 1;
        l->le_s.cstate = LC_CANCELLING;
        l->le_s.t_cstate = now;
        return;
    }
    log_line("pad %s: connection refused (status %#04x)", addr_str(l->addr), status);
    le_hold(h, l->addr, now + T_LE_ADDR_GAP);
    link_free(h, l);
}

/* A link given up before it connected: a Create Connection of ours still
 * pending in the controller would refuse every later one (0x0c). */
void le_abandon(host_t *h, link_t *l)
{
    if (!l->connected && (l->le_s.cstate == LC_CREATING || l->le_s.cstate == LC_PENDING))
        send_cmd(h, OP_LE_CREATE_CONN_CANCEL, NULL, 0);
}

/* Does this advertising data look like a game controller: the gamepad or
 * joystick appearance, or the HID service with a controller-like name. */
static int looks_like_gamepad(const uint8_t *d, int n)
{
    int i = 0, hid = 0, appearance = 0, named = 0;

    while (i + 1 < n) {
        int len = d[i], type;
        const uint8_t *v = d + i + 2;
        if (len == 0 || i + 1 + len > n) break;
        type = d[i + 1];
        if (type == 0x19 && len >= 3) {
            unsigned a = le16(v);
            appearance = a == 0x03C4 || a == 0x03C3;
        } else if ((type == 0x02 || type == 0x03) && len >= 3) {
            int k;
            for (k = 0; k + 1 < len - 1; k += 2) if (le16(v + k) == UUID_HID_SERVICE) hid = 1;
        } else if (type == 0x08 || type == 0x09) {
            char name[32];
            int k, m = len - 1 < 31 ? len - 1 : 31;
            for (k = 0; k < m; k++) name[k] = (char)(v[k] | 0x20);   /* lower case */
            name[m] = '\0';
            named = strstr(name, "controller") || strstr(name, "gamepad") || strstr(name, "pad");
        }
        i += 1 + len;
    }
    return appearance || (hid && named);
}

/* Nintendo Switch 2 manufacturer data (AD type 0xFF):
 *   [0..1] company id 0x0553  [2..4] 01 00 03  [5..6] VID  [7..8] PID */
static int parse_switch2_advert(const uint8_t *d, int n, uint16_t *vid, uint16_t *pid)
{
    int i = 0;

    while (i + 1 < n) {
        int len = d[i], type;
        const uint8_t *v = d + i + 2;
        if (len == 0 || i + 1 + len > n) break;
        type = d[i + 1];
        if (type == 0xFF && len >= 10 && le16(v) == SW2_COMPANY_ID) {
            uint16_t sv = (uint16_t)le16(v + 5);
            uint16_t sp = (uint16_t)le16(v + 7);
            if (is_sw2_ids(sv, sp)) {
                *vid = sv;
                *pid = sp;
                return 1;
            }
        }
        i += 1 + len;
    }
    return 0;
}

static void on_advert(host_t *h, const uint8_t *r, int n)
{
    uint8_t evtype, type, dlen;
    const uint8_t *addr, *data;
    db_rec *bond;
    uint16_t sw2_vid = 0, sw2_pid = 0;
    int i;

    if (n < 10) return;
    evtype = r[0];
    type = r[1];
    addr = r + 2;
    dlen = r[8];
    data = r + 9;
    if (9 + dlen > n || evtype > 1) return;     /* connectable adverts only */
    if (link_by_addr(h, addr) || le_held(h, addr, now_ms())) return;
    for (i = 0; i < HOST_MAX_PADS; i++)         /* one connection attempt at a time */
        if (h->links[i].used && h->links[i].le && !h->links[i].connected) return;

    bond = known_pad(h, type, addr);
    if (bond) {
        for (i = 0; i < HOST_MAX_PADS; i++)
            if (h->links[i].used && h->links[i].le &&
                memcmp(link_id_addr(&h->links[i]), bond->addr, 6) == 0) return;
        le_connect(h, type, addr, bond, 0, 0);
    } else if (now_ms() < h->pair_until) {
        if (parse_switch2_advert(data, dlen, &sw2_vid, &sw2_pid)) {
            log_line("found Switch 2 Pro Controller %s", addr_str(addr));
            le_connect(h, type, addr, NULL, sw2_vid, sw2_pid);
        } else if (looks_like_gamepad(data, dlen)) {
            log_line("found LE gamepad %s", addr_str(addr));
            le_connect(h, type, addr, NULL, 0, 0);
        }
    }
}

void le_poll(host_t *h, long now)
{
    int want = 0, i, j;
    uint8_t p[2];

    if (!h->le_ok) return;
    if (now < h->pair_until) want = 1;
    for (i = 0; i < h->ndb && !want; i++) {
        int linked = 0;
        if (!h->db[i].le) continue;
        for (j = 0; j < HOST_MAX_PADS; j++)
            if (h->links[j].used && h->links[j].le &&
                memcmp(link_id_addr(&h->links[j]), h->db[i].addr, 6) == 0) linked = 1;
        if (!linked) want = 1;
    }
    for (i = 0; i < HOST_MAX_PADS; i++)
        if (h->links[i].used && h->links[i].le && !h->links[i].connected) want = 0;

    /* Sent again now and then: its reply may have gone astray. */
    if (want != h->le_scanning || (want && now - h->t_scan > T_SCAN_REFRESH)) {
        p[0] = (uint8_t)want;
        p[1] = 0;
        if (send_cmd(h, OP_LE_SET_SCAN_ENABLE, p, 2)) h->le_scan_out++;
        h->le_scan_last = want;
        h->le_scanning = want;
        h->t_scan = now;
    }
}

/* ---- HCI LE events ----------------------------------------------------------- */

void le_on_meta(host_t *h, const unsigned char *ev, int len)
{
    link_t *l;

    switch (ev[0]) {
    case 0x01:  /* Connection Complete */
    case 0x0A:  /* Enhanced Connection Complete */
        if (len < 12) break;
        if (ev[1] == 0x02 && (l = le_connecting(h)) && l->le_s.cstate == LC_CANCELLING) {
            /* The end of the attempt our cancel stopped, whoever's. */
            l->le_s.saw02 = 1;
            memcpy(l->le_s.addr02, ev + 6, 6);
            if (l->le_s.cancel_done) le_try_again(h, l, now_ms());
            break;
        }
        l = link_by_addr(h, ev + 6);
        if (!l || !l->le || l->connected) break;
        if (ev[1] != 0) {
            if (l->le_s.cstate != LC_PENDING && l->le_s.cstate != LC_NONE) {
                LE_DIAG(h, "le pad %s: connection complete %#04x while retrying, ignored",
                        addr_str(l->addr), ev[1]);
                break;
            }
            log_line("le pad %s: connection failed (status %#04x)", addr_str(l->addr), ev[1]);
            le_hold(h, l->addr, now_ms() + T_LE_ADDR_GAP);
            link_free(h, l);
            break;
        }
        l->connected = 1;
        l->handle = le16(ev + 2) & 0x0FFF;
        l->t_conn = now_ms();
        if (l->le_s.cancel_needed)
            log_line("le pad %s: connected, handle %#05x (try %d, after a cancel)",
                     addr_str(l->addr), l->handle, l->le_s.ctries);
        else
            log_line("le pad %s: connected, handle %#05x", addr_str(l->addr), l->handle);
        l->le_s.cstate = LC_NONE;
        if (l->le_s.sw2) {
            uint8_t dl[6];
            put16(dl, l->handle);
            put16(dl + 2, 251);
            put16(dl + 4, 2120);
            send_cmd(h, OP_LE_SET_DATA_LENGTH, dl, 6);
        }
        break;

    case 0x02:  /* Advertising Report: one report per event, in practice */
        if (len >= 3 && ev[1] >= 1) on_advert(h, ev + 2, len - 2);
        break;

    case 0x07:  /* Data Length Change */
        if (len >= 11)
            log_line("le: data length handle %#05x tx=%u rx=%u",
                     le16(ev + 1) & 0x0FFF, le16(ev + 3), le16(ev + 7));
        break;

    case 0x08:  /* Read Local P-256 Public Key Complete */
        if (len >= 66 && ev[1] == 0) {
            memcpy(h->le_pk, ev + 2, 64);
            h->le_pk_ok = 1;
        } else {
            log_line("le: no P-256 key from the controller, legacy pairing only");
        }
        break;

    case 0x09:  /* Generate DHKey Complete */
        l = h->dhkey_owner;
        h->dhkey_owner = NULL;
        if (!l || !l->used) break;
        if (len >= 34 && ev[1] == 0) {
            memcpy(l->le_s.dhkey, ev + 2, 32);
            l->le_s.have_dhkey = 1;
        } else {
            log_line("le pad %s: DHKey failed (status %#04x)", addr_str(l->addr), ev[1]);
            l->le_s.smp = SMP_FAILED;
            link_disconnect(h, l, "pairing failed");
        }
        break;

    default:
        break;
    }
}

/* ---- pairing -------------------------------------------------------------- */

static void smp_fail(host_t *h, link_t *l, uint8_t reason, const char *why)
{
    smp_send(h, l, SMP_PAIRING_FAILED, &reason, 1);
    l->le_s.smp = SMP_FAILED;
    log_line("le pad %s: pairing failed: %s", addr_str(l->addr), why);
    link_disconnect(h, l, "pairing failed");
}

/* Initiator and responder as the 7-byte "type || address" SC functions use. */
static void sc_addrs(host_t *h, link_t *l, uint8_t a[7], uint8_t b[7])
{
    a[0] = 0;                           /* our public address */
    smp_reverse(a + 1, h->bdaddr, 6);
    b[0] = l->le_s.addr_type;
    smp_reverse(b + 1, l->addr, 6);
}

static void legacy_confirm(host_t *h, link_t *l, const uint8_t r[16], uint8_t out[16])
{
    static const uint8_t tk[16];        /* Just Works */
    uint8_t preq[7], pres[7], ia[6], ra[6];

    smp_reverse(preq, l->le_s.preq, 7);
    smp_reverse(pres, l->le_s.pres, 7);
    smp_reverse(ia, h->bdaddr, 6);
    smp_reverse(ra, l->addr, 6);
    smp_c1(tk, r, preq, pres, 0, l->le_s.addr_type, ia, ra, out);
}

static void bond_save(host_t *h, link_t *l)
{
    le_link *e = &l->le_s;
    db_rec *d;

    if (e->keys_got & 0x02) {           /* the pad's identity address */
        d = db_put(h, e->id_addr);
        d->addr_type = e->id_type;
        memcpy(d->irk, e->dist_irk, 16);    /* kept as sent: LSB first */
        d->has_irk = 1;
    } else {
        memcpy(e->id_addr, l->addr, 6);
        e->id_type = e->addr_type;
        d = db_put(h, l->addr);
        d->addr_type = e->addr_type;
        d->has_irk = 0;
    }
    d->le = 1;
    if (e->sc) {
        smp_reverse(d->key, e->ltk, 16);
        d->ediv = 0;
        memset(d->rand, 0, 8);
    } else {
        memcpy(d->key, e->dist_ltk, 16);
        d->ediv = e->dist_ediv;
        memcpy(d->rand, e->dist_rand, 8);
    }
    if (l->ids_known) {
        d->vid = l->vid;
        d->pid = l->pid;
    }
    db_save(h);
    e->bonded = 1;
    e->smp = SMP_DONE;
    log_line("le pad %s: paired (%s), keys stored", addr_str(l->addr), e->sc ? "Secure Connections" : "legacy");
}

static void smp_start(host_t *h, link_t *l)
{
    le_link *e = &l->le_s;

    e->preq[0] = SMP_PAIRING_REQ;
    e->preq[1] = 0x03;                  /* NoInputNoOutput */
    e->preq[2] = 0x00;                  /* no OOB data */
    e->preq[3] = (uint8_t)(0x01 | (h->le_pk_ok ? 0x08 : 0));   /* bonding, SC */
    e->preq[4] = 16;                    /* key size */
    e->preq[5] = 0x00;                  /* we hand out no keys */
    e->preq[6] = 0x03;                  /* the pad's LTK and identity */
    smp_send(h, l, SMP_PAIRING_REQ, e->preq + 1, 6);
    e->smp = SMP_WAIT_RSP;
}

static void smp_step(host_t *h, link_t *l, long now)
{
    le_link *e = &l->le_s;

    if (e->smp == SMP_IDLE) {
        smp_start(h, l);
        return;
    }
    if (e->smp == SMP_DONE || e->smp == SMP_FAILED || e->smp == SMP_KEYS) return;

    if (e->sc && e->have_pkb && !e->dhkey_asked && !h->dhkey_owner) {
        h->dhkey_owner = l;
        send_cmd(h, OP_LE_GENERATE_DHKEY, e->pkb, 64);
        e->dhkey_asked = 1;
    }
    if (e->smp == SMP_WAIT_DHKEY && e->have_dhkey) {
        /* Both nonces in, DHKey known: derive the keys and prove it. */
        uint8_t w[32], a[7], b[7], mackey[16], ea[16], io[3], r[16] = { 0 };
        smp_reverse(w, e->dhkey, 32);
        sc_addrs(h, l, a, b);
        smp_f5(w, e->na, e->nb, a, b, mackey, e->ltk);
        io[0] = e->preq[3];
        io[1] = e->preq[2];
        io[2] = e->preq[1];
        smp_f6(mackey, e->na, e->nb, r, io, a, b, ea);
        memcpy(e->cb, mackey, 16);      /* keep MacKey for the pad's check */
        smp_send_rev(h, l, SMP_DHKEY_CHECK, ea, 16);
        e->smp = SMP_WAIT_CHECK;
    }
    if (now - e->t_smp > T_SMP_STEP) smp_fail(h, l, 0x08, "timed out");
}

static void sw2_bond_save(host_t *h, link_t *l)
{
    le_link *e = &l->le_s;
    db_rec *d;

    memcpy(e->id_addr, l->addr, 6);
    e->id_type = e->addr_type;
    d = db_put(h, l->addr);
    d->le = 1;
    d->addr_type = e->addr_type;
    d->has_irk = 0;
    d->vid = l->vid;
    d->pid = l->pid;
    db_save(h);
    e->bonded = 1;
    e->smp = SMP_DONE;
    log_line("le pad %s: Switch 2 controller saved", addr_str(l->addr));
}

static void on_smp(host_t *h, link_t *l, const uint8_t *d, int n)
{
    le_link *e = &l->le_s;
    uint8_t v[16];

    if (e->sw2 || n < 1) return;
    switch (d[0]) {
    case SMP_PAIRING_RSP:
        if (e->smp != SMP_WAIT_RSP || n < 7) break;
        memcpy(e->pres, d, 7);
        e->sc = (e->preq[3] & 0x08) && (d[3] & 0x08);
        e->keys_expected = d[6] & (e->sc ? 0x02 : 0x03);
        if (e->sc) {
            smp_send(h, l, SMP_PUBLIC_KEY, h->le_pk, 64);
            e->smp = SMP_WAIT_PKEY;
        } else {
            uint8_t c[16];
            rand_bytes(e->na, 16);
            legacy_confirm(h, l, e->na, c);
            smp_send_rev(h, l, SMP_CONFIRM, c, 16);
            e->smp = SMP_WAIT_CONFIRM;
        }
        break;

    case SMP_PUBLIC_KEY:
        if (e->smp != SMP_WAIT_PKEY || n < 65) break;
        memcpy(e->pkb, d + 1, 64);
        e->have_pkb = 1;
        rand_bytes(e->na, 16);
        e->smp = SMP_WAIT_CONFIRM;      /* the pad commits first */
        e->t_smp = now_ms();
        break;

    case SMP_CONFIRM:
        if (e->smp != SMP_WAIT_CONFIRM || n < 17) break;
        smp_reverse(e->cb, d + 1, 16);
        e->have_cb = 1;
        smp_send_rev(h, l, SMP_RANDOM, e->na, 16);
        e->smp = SMP_WAIT_RANDOM;
        break;

    case SMP_RANDOM:
        if (e->smp != SMP_WAIT_RANDOM || n < 17) break;
        smp_reverse(e->nb, d + 1, 16);
        if (e->sc) {
            uint8_t pkbx[32], pkax[32];
            smp_reverse(pkbx, e->pkb, 32);
            smp_reverse(pkax, h->le_pk, 32);
            smp_f4(pkbx, pkax, e->nb, 0, v);
            if (memcmp(v, e->cb, 16) != 0) {
                smp_fail(h, l, 0x04, "the pad's confirm value does not match");
                break;
            }
            e->smp = SMP_WAIT_DHKEY;
            e->t_smp = now_ms();
            smp_step(h, l, now_ms());
        } else {
            static const uint8_t tk[16];
            uint8_t stk[16], lsb[16];
            static const uint8_t zero[8];
            legacy_confirm(h, l, e->nb, v);
            if (memcmp(v, e->cb, 16) != 0) {
                smp_fail(h, l, 0x04, "the pad's confirm value does not match");
                break;
            }
            smp_s1(tk, e->nb, e->na, stk);
            memcpy(e->ltk, stk, 16);
            smp_reverse(lsb, stk, 16);
            start_encryption(h, l, lsb, zero, 0);
            e->smp = SMP_ENCRYPTING;
        }
        break;

    case SMP_DHKEY_CHECK:
        if (e->smp != SMP_WAIT_CHECK || n < 17) break;
        {
            uint8_t a[7], b[7], io[3], r[16] = { 0 }, eb[16], lsb[16];
            static const uint8_t zero[8];
            sc_addrs(h, l, a, b);
            io[0] = e->pres[3];
            io[1] = e->pres[2];
            io[2] = e->pres[1];
            smp_f6(e->cb, e->nb, e->na, r, io, b, a, v);    /* e->cb holds MacKey */
            smp_reverse(eb, d + 1, 16);
            if (memcmp(v, eb, 16) != 0) {
                smp_fail(h, l, 0x0B, "the pad's DHKey check does not match");
                break;
            }
            smp_reverse(lsb, e->ltk, 16);
            start_encryption(h, l, lsb, zero, 0);
            e->smp = SMP_ENCRYPTING;
        }
        break;

    case SMP_PAIRING_FAILED:
        log_line("le pad %s: the pad refused pairing (reason %#04x)", addr_str(l->addr),
                 n > 1 ? d[1] : 0);
        e->smp = SMP_FAILED;
        link_disconnect(h, l, "pairing refused");
        break;

    case SMP_ENC_INFO:
        if (n >= 17) memcpy(e->dist_ltk, d + 1, 16);
        break;
    case SMP_CENTRAL_ID:
        if (n < 11) break;
        e->dist_ediv = (uint16_t)le16(d + 1);
        memcpy(e->dist_rand, d + 3, 8);
        e->keys_got |= 0x01;
        break;
    case SMP_ID_INFO:
        if (n >= 17) memcpy(e->dist_irk, d + 1, 16);
        break;
    case SMP_ID_ADDR:
        if (n < 8) break;
        e->id_type = d[1];
        memcpy(e->id_addr, d + 2, 6);
        e->keys_got |= 0x02;
        break;

    case SMP_SECURITY_REQ:              /* the pad asks for security */
        if (!l->enc_on && e->bonded && !e->enc_sent) {
            db_rec *r = link_db(h, l);
            if (r) start_encryption(h, l, r->key, r->rand, r->ediv);
        }
        break;

    default:
        break;
    }

    if (e->smp == SMP_KEYS && (e->keys_got & e->keys_expected) == e->keys_expected)
        bond_save(h, l);
}

void le_on_encryption(host_t *h, link_t *l, int status, int on)
{
    le_link *e = &l->le_s;

    if (status == 0 && on) {
        if (!l->enc_on) log_line("le pad %s: link encrypted", addr_str(l->addr));
        l->enc_on = 1;
        l->auth_ok = 1;
        if (e->smp == SMP_ENCRYPTING) {
            e->smp = SMP_KEYS;
            e->t_smp = now_ms();
            /* The keys may have come in the same batch as this event. */
            if ((e->keys_got & e->keys_expected) == e->keys_expected) bond_save(h, l);
        }
        return;
    }
    log_line("le pad %s: encryption failed (status %#04x)", addr_str(l->addr), status);
    if (e->bonded && !l->pairing && (status == 0x06 || status == 0x05)) {
        log_line("le pad %s: it forgot us; pair it again", addr_str(l->addr));
        db_forget(h, link_id_addr(l));
    }
    link_disconnect(h, l, "encryption failed");
}

/* ---- GATT ---------------------------------------------------------------------- */

static int is_input_report(const gatt_char *c)
{
    return c->uuid == UUID_REPORT && (c->rtype == 1 || (!c->ref && (c->props & 0x10)));
}

static int sw2_wants_notify(const le_link *e, const gatt_char *c)
{
    return (e->sw2_in_val && c->value == e->sw2_in_val) ||
           (e->sw2_rsp_val && c->value == e->sw2_rsp_val);
}

/* The next characteristic from index `from` that `want` accepts, or -1. */
static int next_char(le_link *e, int from, int (*want)(const le_link *, const gatt_char *))
{
    int i;

    for (i = from; i < e->nch; i++) if (want(e, &e->ch[i])) return i;
    return -1;
}

static int wants_descs(const le_link *e, const gatt_char *c)
{
    if (e->sw2) return sw2_wants_notify(e, c) && c->value < c->end;
    return c->uuid == UUID_REPORT && c->value < c->end;
}

static int wants_ref(const le_link *e, const gatt_char *c)
{
    (void)e;
    return c->uuid == UUID_REPORT && c->ref;
}

static int wants_cccd(const le_link *e, const gatt_char *c)
{
    if (e->sw2) return sw2_wants_notify(e, c) && c->cccd;
    return is_input_report(c) && c->cccd;
}

static void read_by_type(host_t *h, link_t *l, uint16_t start, uint16_t end, uint16_t uuid)
{
    uint8_t q[7];

    q[0] = 0x08;
    put16(q + 1, start);
    put16(q + 3, end);
    put16(q + 5, uuid);
    att_send(h, l, q, 7);
}

static void read_handle(host_t *h, link_t *l, uint16_t handle)
{
    uint8_t q[3];

    q[0] = 0x0A;
    put16(q + 1, handle);
    att_send(h, l, q, 3);
}

/* Sends one Switch 2 0x91 command via ATT Write Command to sw2_cmd_val. */
static int sw2_send_cmd(host_t *h, link_t *l, uint8_t cmd, uint8_t sub,
                        const uint8_t *data, int dlen)
{
    le_link *e = &l->le_s;
    uint8_t q[48];

    if (!e->sw2_cmd_val || 11 + dlen > (int)sizeof q) return 0;
    q[0] = 0x52;                                /* ATT Write Command */
    put16(q + 1, e->sw2_cmd_val);
    q[3] = cmd;
    q[4] = 0x91;
    q[5] = 0x01;                                /* Bluetooth LE transport */
    q[6] = sub;
    q[7] = 0x00;
    q[8] = (uint8_t)dlen;
    q[9] = 0x00;
    q[10] = 0x00;
    if (dlen > 0) memcpy(q + 11, data, (size_t)dlen);
    if (!l2_send(h, l, CID_ATT, q, 11 + dlen)) return 0;
    e->sw2_cmd_wait = 1;
    e->t_sw2_cmd = now_ms();
    return 1;
}

static void gatt_go(host_t *h, link_t *l, int state);

/* Steps through Switch 2 BLE initialisation: optional 0x15 bonding when
 * pairing, then player LEDs, connect chime, and feature flags (0x07). */
static void sw2_init_step(host_t *h, link_t *l)
{
    static const uint8_t k_ltk1[17] = {
        0x00, 0xEA, 0xBD, 0x47, 0x13, 0x89, 0x35, 0x42,
        0xC6, 0x79, 0xEE, 0x07, 0xF2, 0x53, 0x2C, 0x6C, 0x31,
    };
    static const uint8_t k_ltk2[17] = {
        0x00, 0x40, 0xB0, 0x8A, 0x5F, 0xCD, 0x1F, 0x9B,
        0x41, 0x12, 0x5C, 0xAC, 0xC6, 0x3F, 0x38, 0xA0, 0x73,
    };
    static const uint8_t k_leds[4] = { 0x01, 0x03, 0x07, 0x0F };
    le_link *e = &l->le_s;
    uint8_t d[16];
    int sent = 0;

    e->sw2_cmd_wait = 0;
    if (!e->sw2_cmd_val) {
        gatt_go(h, l, G_SW2_IN_CCCD);
        return;
    }
    if (!l->pairing && e->sw2_init_step < 4) e->sw2_init_step = 4;

    switch (e->sw2_init_step) {
    case 0:                                     /* bond: set host MAC */
        d[0] = 0x00;
        d[1] = 0x02;
        memcpy(d + 2, h->bdaddr, 6);
        memcpy(d + 8, h->bdaddr, 6);
        sent = sw2_send_cmd(h, l, 0x15, 0x01, d, 14);
        break;
    case 1:                                     /* bond: LTK part 1 */
        sent = sw2_send_cmd(h, l, 0x15, 0x04, k_ltk1, 17);
        break;
    case 2:                                     /* bond: LTK part 2 */
        sent = sw2_send_cmd(h, l, 0x15, 0x02, k_ltk2, 17);
        break;
    case 3:                                     /* bond: commit */
        d[0] = 0x00;
        sent = sw2_send_cmd(h, l, 0x15, 0x03, d, 1);
        break;
    case 4:                                     /* read controller info (0x13000) */
        {
            static const uint8_t rd_info[8] = {
                0x40, 0x7E, 0x00, 0x00, 0x00, 0x30, 0x01, 0x00,
            };
            sent = sw2_send_cmd(h, l, 0x02, 0x04, rd_info, 8);
        }
        break;
    case 5:                                     /* player LEDs */
        memset(d, 0, 8);
        d[0] = k_leds[l->out.player >= 1 && l->out.player <= 4 ? l->out.player - 1 : 0];
        sent = sw2_send_cmd(h, l, 0x09, 0x07, d, 8);
        break;
    case 6:                                     /* soft connection click */
        memset(d, 0, 4);
        d[0] = 0x03;
        sent = sw2_send_cmd(h, l, 0x0A, 0x02, d, 4);
        break;
    case 7:                                     /* feature mask: buttons+sticks+IMU+rumble */
        memset(d, 0, 4);
        d[0] = 0x2F;
        sent = sw2_send_cmd(h, l, 0x0C, 0x02, d, 4);
        break;
    case 8:                                     /* feature enable */
        memset(d, 0, 4);
        d[0] = 0x2F;
        sent = sw2_send_cmd(h, l, 0x0C, 0x04, d, 4);
        break;
    default:
        gatt_go(h, l, G_SW2_RATE);
        return;
    }
    if (sent) e->sw2_init_step++;
}

/* Moves to `state`, sending its first request. */
static void gatt_go(host_t *h, link_t *l, int state)
{
    le_link *e = &l->le_s;
    uint8_t q[8];
    int i;

    e->gatt = state;
    switch (state) {
    case G_MTU:
        q[0] = 0x02;
        put16(q + 1, OUR_MTU);
        att_send(h, l, q, 3);
        break;
    case G_PNP:
        read_by_type(h, l, 0x0001, 0xFFFF, UUID_PNP_ID);
        break;
    case G_SVC:
        {   /* Find By Type Value: primary services whose value is HID */
            uint8_t r[9];
            r[0] = 0x06;
            put16(r + 1, 0x0001);
            put16(r + 3, 0xFFFF);
            put16(r + 5, UUID_PRIMARY);
            put16(r + 7, UUID_HID_SERVICE);
            att_send(h, l, r, 9);
        }
        break;
    case G_CHARS:
        read_by_type(h, l, e->cursor, e->svc_end, UUID_CHAR_DECL);
        break;
    case G_DESCS:
        i = next_char(e, e->idx, wants_descs);
        if (i < 0) {
            e->idx = 0;
            gatt_go(h, l, e->sw2 ? G_SW2_RSP_CCCD : G_REFS);
            break;
        }
        e->idx = i;
        q[0] = 0x04;
        put16(q + 1, (uint16_t)(e->ch[i].value + 1));
        put16(q + 3, e->ch[i].end);
        att_send(h, l, q, 5);
        break;
    case G_SW2_RSP_CCCD:
        if (!e->sw2_rsp_cccd) {
            e->sw2_init_step = 0;
            gatt_go(h, l, G_SW2_INIT);
            break;
        }
        q[0] = 0x12;
        put16(q + 1, e->sw2_rsp_cccd);
        q[3] = 0x01;
        q[4] = 0x00;
        att_send(h, l, q, 5);
        break;
    case G_SW2_INIT:
        sw2_init_step(h, l);
        break;
    case G_SW2_RATE:
        if (!e->sw2_rate_desc) {
            gatt_go(h, l, G_SW2_IN_CCCD);
            break;
        }
        q[0] = 0x12;
        put16(q + 1, e->sw2_rate_desc);
        q[3] = 0x85;
        q[4] = 0x00;
        att_send(h, l, q, 5);
        break;
    case G_SW2_IN_CCCD:
        if (!e->sw2_in_cccd) {
            gatt_go(h, l, G_SW2_RSP_OFF);
            break;
        }
        q[0] = 0x12;
        put16(q + 1, e->sw2_in_cccd);
        q[3] = 0x01;
        q[4] = 0x00;
        att_send(h, l, q, 5);
        break;
    case G_SW2_RSP_OFF:
        if (!e->sw2_rsp_cccd) {
            e->gatt = G_DONE;
            if (!e->bonded) sw2_bond_save(h, l);
            break;
        }
        q[0] = 0x12;
        put16(q + 1, e->sw2_rsp_cccd);
        q[3] = 0x00;
        q[4] = 0x00;
        att_send(h, l, q, 5);
        break;
    case G_REFS:
        i = next_char(e, e->idx, wants_ref);
        if (i < 0) {
            e->idx = 0;
            if (l->prof) {
                gatt_go(h, l, G_CCCD);
            } else {
                e->map_len = 0;
                gatt_go(h, l, G_MAP);
            }
            break;
        }
        e->idx = i;
        read_handle(h, l, e->ch[i].ref);
        break;
    case G_MAP:
        if (!e->map_handle) {
            link_disconnect(h, l, "no profile and no report map");
            e->gatt = G_FAILED;
            break;
        }
        if (e->map_len == 0) {
            read_handle(h, l, e->map_handle);
        } else {
            q[0] = 0x0C;                /* read blob */
            put16(q + 1, e->map_handle);
            put16(q + 3, (uint16_t)e->map_len);
            att_send(h, l, q, 5);
        }
        break;
    case G_CCCD:
        i = next_char(e, e->idx, wants_cccd);
        if (i < 0) {
            e->gatt = G_DONE;
            if (e->sw2 && !e->bonded) sw2_bond_save(h, l);
            break;
        }
        e->idx = i;
        q[0] = 0x12;
        put16(q + 1, e->ch[i].cccd);
        q[3] = 0x01;                    /* notifications on */
        q[4] = 0x00;
        att_send(h, l, q, 5);
        break;
    default:
        break;
    }
}

/* Settles which profile reads this pad, once its ids are known. */
static void choose_profile(link_t *l)
{
    l->prof = profile_find(l->vid, l->pid);
    if (l->prof && l->prof->setup) l->prof->setup(l->pctx.bytes, l->vid, l->pid);
    if (!l->prof)
        log_line("le pad %s: %04x:%04x has no profile, reading its report map",
                 addr_str(l->addr), l->vid, l->pid);
}

static void chars_done(host_t *h, link_t *l)
{
    le_link *e = &l->le_s;
    int i;

    if (e->sw2) {
        for (i = 0; i < e->nch; i++) {
            if (!e->ch[i].end)
                e->ch[i].end = (uint16_t)(e->ch[i].value < 0xFFFB ? e->ch[i].value + 4 : 0xFFFF);
        }
        if (!e->sw2_in_val) {
            link_disconnect(h, l, "no Switch 2 input characteristic");
            e->gatt = G_FAILED;
            return;
        }
        log_line("le pad %s: Switch 2 handles in=%#06x (rid %#04x) cmd=%#06x rsp=%#06x out=%#06x",
                 addr_str(l->addr), e->sw2_in_val, e->sw2_in_rid,
                 e->sw2_cmd_val, e->sw2_rsp_val, e->sw2_out_val);
        choose_profile(l);
        e->idx = 0;
        gatt_go(h, l, G_DESCS);
        return;
    }

    for (i = 0; i < e->nch; i++) {
        e->ch[i].end = (uint16_t)(i + 1 < e->nch ? e->ch[i + 1].decl - 1 : e->svc_end);
        if (e->ch[i].uuid == UUID_REPORT_MAP) e->map_handle = e->ch[i].value;
    }
    choose_profile(l);
    e->idx = 0;
    gatt_go(h, l, G_DESCS);
}

/* Records one Switch 2 128-bit characteristic, keeping the highest-priority
 * input stream (Common 0x05 > Pro Controller 2 0x09 > 0x09+audio). */
static void sw2_record_char(le_link *e, uint16_t decl, uint8_t props, uint16_t val,
                            const uint8_t uuid[16])
{
    int role = sw2_char_role(uuid), prio = 0, store = 0;
    uint8_t rid = 0;

    if (role == SW2_ROLE_NONE) return;
    switch (role) {
    case SW2_ROLE_IN_COMMON:   prio = 3; rid = 0x05; store = 1; break;
    case SW2_ROLE_IN_PRO2:     prio = 2; rid = 0x09; store = 1; break;
    case SW2_ROLE_IN_PRO2_AUD: prio = 1; rid = 0x09; store = 1; break;
    case SW2_ROLE_RSP:         e->sw2_rsp_val = val; store = 1; break;
    case SW2_ROLE_CMD:         e->sw2_cmd_val = val; break;
    case SW2_ROLE_OUT:         if (!e->sw2_out_val) e->sw2_out_val = val; break;
    default: break;
    }
    if (prio > e->sw2_in_prio) {
        e->sw2_in_prio = prio;
        e->sw2_in_val = val;
        e->sw2_in_rid = rid;
    }
    if (store && e->nch < LE_MAX_CHARS) {
        gatt_char *c = &e->ch[e->nch++];
        memset(c, 0, sizeof *c);
        c->decl = decl;
        c->props = props;
        c->value = val;
        c->rid = rid;
        c->rtype = (uint8_t)role;
    }
}

/* A response to our pending request. */
static void on_att_response(host_t *h, link_t *l, const uint8_t *d, int n)
{
    le_link *e = &l->le_s;
    int err = d[0] == 0x01 && n >= 5 && d[1] == e->req[0];
    int i;

    if (!err && d[0] != e->req[0] + 1) return;      /* not the answer we wait for */
    e->req_len = 0;                                 /* answered */

    switch (e->gatt) {
    case G_MTU:
        if (!err && n >= 3) {
            unsigned m = le16(d + 1);
            e->mtu = (uint16_t)(m < OUR_MTU ? (m < 23 ? 23 : m) : OUR_MTU);
        }
        if (e->sw2) {
            e->svc_start = 0x0001;
            e->svc_end = 0xFFFF;
            e->cursor = 0x0001;
            e->nch = 0;
            gatt_go(h, l, G_CHARS);
        } else {
            gatt_go(h, l, l->ids_known ? G_SVC : G_PNP);
        }
        break;

    case G_PNP:
        /* Read By Type response: entry length, then handle + PnP ID:
         * vendor id source, vendor, product, version. */
        if (!err && n >= 2 + 2 + 7 && d[1] >= 9) {
            db_rec *r;
            l->vid = (uint16_t)le16(d + 5);
            l->pid = (uint16_t)le16(d + 7);
            log_line("le pad %s: vendor %04x product %04x", addr_str(l->addr), l->vid, l->pid);
            if ((r = link_db(h, l)) != NULL) {
                r->vid = l->vid;
                r->pid = l->pid;
                db_save(h);
            }
        }
        l->ids_known = 1;
        gatt_go(h, l, G_SVC);
        break;

    case G_SVC:
        if (err || n < 5) {
            link_disconnect(h, l, "no HID service");
            e->gatt = G_FAILED;
            break;
        }
        e->svc_start = (uint16_t)le16(d + 1);
        e->svc_end = (uint16_t)le16(d + 3);
        e->cursor = e->svc_start;
        e->nch = 0;
        gatt_go(h, l, G_CHARS);
        break;

    case G_CHARS:
        if (err || n < 2) {
            chars_done(h, l);
            break;
        }
        {
            int len = d[1], got = 0;
            uint16_t last = e->cursor;
            if (len < 7) {
                chars_done(h, l);
                break;
            }
            for (i = 2; i + len <= n; i += len) {
                uint16_t decl = (uint16_t)le16(d + i);
                uint8_t props = d[i + 2];
                uint16_t val = (uint16_t)le16(d + i + 3);
                last = decl;
                got = 1;
                if (e->sw2) {
                    if (e->nch > 0 && !e->ch[e->nch - 1].end && decl > e->ch[e->nch - 1].value)
                        e->ch[e->nch - 1].end = (uint16_t)(decl - 1);
                    if (len == 21) sw2_record_char(e, decl, props, val, d + i + 5);
                } else {
                    gatt_char *c;
                    if (e->nch == LE_MAX_CHARS) break;
                    c = &e->ch[e->nch++];
                    memset(c, 0, sizeof *c);
                    c->decl = decl;
                    c->props = props;
                    c->value = val;
                    c->uuid = len == 7 ? (uint16_t)le16(d + i + 5) : 0;
                }
            }
            if (!got || last < e->cursor || last >= e->svc_end ||
                (!e->sw2 && e->nch == LE_MAX_CHARS)) {
                chars_done(h, l);
            } else {
                e->cursor = (uint16_t)(last + 1);
                gatt_go(h, l, G_CHARS);
            }
        }
        break;

    case G_DESCS:
        if (!err && n >= 2) {
            gatt_char *c = &e->ch[e->idx];
            uint16_t last_hd = 0;
            if (d[1] == 1) {                        /* handle + 16-bit uuid pairs */
                for (i = 2; i + 4 <= n; i += 4) {
                    uint16_t hd = (uint16_t)le16(d + i), u = (uint16_t)le16(d + i + 2);
                    last_hd = hd;
                    if (e->sw2 && (u == UUID_PRIMARY || u == UUID_CHAR_DECL)) break;
                    if (u == UUID_REPORT_REF) c->ref = hd;
                    else if (u == UUID_CCCD) {
                        c->cccd = hd;
                        if (e->sw2 && c->value == e->sw2_in_val) e->sw2_in_cccd = hd;
                        if (e->sw2 && c->value == e->sw2_rsp_val) e->sw2_rsp_cccd = hd;
                    }
                }
            } else if (e->sw2 && d[1] == 2) {       /* handle + 128-bit uuid pairs */
                for (i = 2; i + 18 <= n; i += 18) {
                    uint16_t hd = (uint16_t)le16(d + i);
                    last_hd = hd;
                    if (c->value == e->sw2_in_val &&
                        memcmp(d + i + 2, k_sw2_uuid_rate_desc, 16) == 0)
                        e->sw2_rate_desc = hd;
                }
            }
            /* Switch 2 input char has a 128-bit descriptor right after 0x2902. */
            if (e->sw2 && c->value == e->sw2_in_val && last_hd && last_hd < c->end && !e->sw2_rate_desc) {
                uint8_t q[5];
                q[0] = 0x04;
                put16(q + 1, (uint16_t)(last_hd + 1));
                put16(q + 3, c->end);
                att_send(h, l, q, 5);
                break;
            }
        }
        e->idx++;
        gatt_go(h, l, G_DESCS);
        break;

    case G_SW2_RSP_CCCD:
        if (err) LE_DIAG(h, "le pad %s: Switch 2 cmd-rsp CCCD error %#04x", addr_str(l->addr), d[4]);
        e->sw2_init_step = 0;
        gatt_go(h, l, G_SW2_INIT);
        break;

    case G_SW2_RATE:
        if (err) LE_DIAG(h, "le pad %s: Switch 2 rate desc error %#04x", addr_str(l->addr), d[4]);
        gatt_go(h, l, G_SW2_IN_CCCD);
        break;

    case G_SW2_IN_CCCD:
        if (err) LE_DIAG(h, "le pad %s: Switch 2 input CCCD error %#04x", addr_str(l->addr), d[4]);
        gatt_go(h, l, G_SW2_RSP_OFF);
        break;

    case G_SW2_RSP_OFF:
        if (err) LE_DIAG(h, "le pad %s: Switch 2 cmd-rsp off error %#04x", addr_str(l->addr), d[4]);
        e->gatt = G_DONE;
        if (!e->bonded) sw2_bond_save(h, l);
        break;

    case G_REFS:
        if (!err && n >= 3) {
            e->ch[e->idx].rid = d[1];
            e->ch[e->idx].rtype = d[2];
        }
        e->idx++;
        gatt_go(h, l, G_REFS);
        break;

    case G_MAP:
        if (err) {
            link_disconnect(h, l, "report map unreadable");
            e->gatt = G_FAILED;
            break;
        }
        {
            int got = n - 1;
            if (e->map_len + got > (int)sizeof e->map) got = (int)sizeof e->map - e->map_len;
            memcpy(e->map + e->map_len, d + 1, (size_t)got);
            e->map_len += got;
            if (n - 1 >= e->mtu - 1 && e->map_len < (int)sizeof e->map) {
                gatt_go(h, l, G_MAP);   /* there is more */
                break;
            }
        }
        if (!generic_setup(l->pctx.bytes, e->map, e->map_len, l->vid, l->pid, h->map_dir)) {
            link_disconnect(h, l, "no usable report map");
            e->gatt = G_FAILED;
            break;
        }
        l->prof = &generic_profile;
        e->idx = 0;
        gatt_go(h, l, G_CCCD);
        break;

    case G_CCCD:
        e->idx++;
        gatt_go(h, l, G_CCCD);
        break;

    default:
        break;
    }
}

/* Requests from the pad's own GATT client: we offer no attributes. */
static void on_att_request(host_t *h, link_t *l, const uint8_t *d, int n)
{
    uint8_t r[5];

    if (d[0] == 0x02 && n >= 3) {               /* Exchange MTU */
        r[0] = 0x03;
        put16(r + 1, OUR_MTU);
        l2_send(h, l, CID_ATT, r, 3);
        return;
    }
    r[0] = 0x01;
    r[1] = d[0];
    put16(r + 2, n >= 3 ? le16(d + 1) : 0);
    r[4] = (d[0] == 0x04 || d[0] == 0x06 || d[0] == 0x08 || d[0] == 0x10)
           ? 0x0A                               /* attribute not found */
           : 0x06;                              /* request not supported */
    l2_send(h, l, CID_ATT, r, 5);
}

static void on_att(host_t *h, link_t *l, const uint8_t *d, int n)
{
    le_link *e = &l->le_s;
    uint8_t op;

    if (n < 1) return;
    op = d[0];
    if (op == 0x1B || op == 0x1D) {             /* notification, indication */
        uint16_t hd;
        int i;
        if (op == 0x1D) {
            uint8_t c = 0x1E;
            l2_send(h, l, CID_ATT, &c, 1);
        }
        if (n < 3) return;
        hd = (uint16_t)le16(d + 1);
        if (e->sw2) {
            uint8_t rep[256];
            if (hd == e->sw2_rsp_val && e->gatt == G_SW2_INIT && e->sw2_cmd_wait) {
                sw2_init_step(h, l);
                return;
            }
            for (i = 0; i < e->nch; i++) {
                const gatt_char *c = &e->ch[i];
                if (c->value != hd || !c->rid) continue;
                if (n - 3 <= (int)sizeof rep - 1) {
                    rep[0] = c->rid;
                    memcpy(rep + 1, d + 3, (size_t)(n - 3));
                    link_input(h, l, rep, n - 2);
                }
                return;
            }
            return;
        }
        for (i = 0; i < e->nch; i++) {
            const gatt_char *c = &e->ch[i];
            uint8_t rep[256];
            if (c->value != hd || !is_input_report(c)) continue;
            if (n - 3 > (int)sizeof rep - 1) return;
            if (c->rid) {
                rep[0] = c->rid;
                memcpy(rep + 1, d + 3, (size_t)(n - 3));
                link_input(h, l, rep, n - 2);
            } else {
                link_input(h, l, d + 3, n - 3);
            }
            return;
        }
        return;
    }
    if (op == 0x52 || op == 0xD2) return;       /* commands need no answer */
    if (op & 1 || op == 0x1E) {                 /* a response or confirmation */
        if (e->req_len) on_att_response(h, l, d, n);
        return;
    }
    on_att_request(h, l, d, n);
}

static void on_le_signaling(host_t *h, link_t *l, const uint8_t *d, int n)
{
    uint8_t r[6];

    if (n < 4) return;
    if (d[0] == 0x12 && n >= 12) {              /* connection parameter update request */
        uint8_t p[14];
        r[0] = 0x13;
        r[1] = d[1];
        put16(r + 2, 2);
        put16(r + 4, 0);                        /* accepted */
        l2_send(h, l, CID_LE_SIG, r, 6);
        put16(p, l->handle);
        memcpy(p + 2, d + 4, 8);                /* interval min, max, latency, timeout */
        put16(p + 10, 0);
        put16(p + 12, 0);
        send_cmd(h, OP_LE_CONN_UPDATE, p, 14);
    } else if (!(d[0] & 1) && d[0] != 0x12) {   /* other requests: rejected */
        r[0] = 0x01;
        r[1] = d[1];
        put16(r + 2, 2);
        put16(r + 4, 0);                        /* command not understood */
        l2_send(h, l, CID_LE_SIG, r, 6);
    }
}

void le_on_frame(host_t *h, link_t *l, unsigned cid, const unsigned char *d, int len)
{
    if (cid == CID_ATT) on_att(h, l, d, len);
    else if (cid == CID_SMP) on_smp(h, l, d, len);
    else if (cid == CID_LE_SIG) on_le_signaling(h, l, d, len);
}

int le_send_report(host_t *h, link_t *l, const unsigned char *rep, int len)
{
    le_link *e = &l->le_s;
    uint8_t q[80];
    int i;

    if (len < 1 || len - 1 > (int)sizeof q - 3 || len - 1 > e->mtu - 3) return 0;
    if (e->sw2) {
        uint16_t hd = rep[0] == 0x01 ? e->sw2_cmd_val : rep[0] == 0x02 ? e->sw2_out_val : 0;
        if (!hd) return 0;
        q[0] = 0x52;                            /* write command */
        put16(q + 1, hd);
        memcpy(q + 3, rep + 1, (size_t)(len - 1));
        return l2_send(h, l, CID_ATT, q, len + 2);
    }
    for (i = 0; i < e->nch; i++) {
        const gatt_char *c = &e->ch[i];
        if (c->uuid != UUID_REPORT || c->rtype != 2 || c->rid != rep[0]) continue;
        q[0] = 0x52;                            /* write command */
        put16(q + 1, c->value);
        memcpy(q + 3, rep + 1, (size_t)(len - 1));
        return l2_send(h, l, CID_ATT, q, len + 2);
    }
    return 0;
}

/* ---- the link's state machine ----------------------------------------------- */

void le_step(host_t *h, link_t *l, long now)
{
    le_link *e = &l->le_s;

    if (!l->connected) {
        switch (e->cstate) {
        case LC_SCAN_OFF:           /* its answer may have gone to the system */
            if (now - e->t_cstate > T_LE_SCAN_OFF) {
                h->le_scan_out = 0;
                le_create(h, l, now);
            }
            return;
        case LC_CREATING:           /* likewise: taken as accepted */
            if (now - e->t_cstate > T_LE_STATUS) e->cstate = LC_PENDING;
            return;
        case LC_CANCELLING:
            if (now - e->t_cstate > (e->cancel_done ? T_LE_CANCEL_END : T_LE_CANCEL))
                le_try_again(h, l, now);
            return;
        case LC_BACKOFF:
            if (now >= e->t_retry) {
                e->ctries++;
                le_scan_off(h, l, now);
            }
            return;
        default:
            break;
        }
        if (now - l->t_create > T_LE_CONNECT) {
            char b1[12], b2[12];
            send_cmd(h, OP_LE_CREATE_CONN_CANCEL, NULL, 0);
            log_line("le pad %s: did not connect (scan off 0x200C %s, create 0x200D %s), cancelled",
                     addr_str(l->addr), st_str(e->st_scan, b1, sizeof b1),
                     st_str(e->st_create, b2, sizeof b2));
            le_hold(h, l->addr, now + T_LE_ADDR_GAP);
            link_free(h, l);
        }
        return;
    }
    if (l->disconnecting) return;
    if (!l->ready && now - l->t_conn > T_SETUP) {
        link_disconnect(h, l, "setup did not finish");
        return;
    }

    if (!e->sw2 && !l->enc_on) {
        if (e->bonded) {
            db_rec *r = link_db(h, l);
            if (!r) {
                link_disconnect(h, l, "no stored key");
            } else if (!e->enc_sent) {
                start_encryption(h, l, r->key, r->rand, r->ediv);
            } else if (now - e->t_enc > T_ENC) {
                link_disconnect(h, l, "encryption not answered");
            }
        } else {
            smp_step(h, l, now);
        }
        return;
    }
    if (e->smp == SMP_KEYS && now - e->t_smp > T_KEYS) {
        log_line("le pad %s: not every key came, storing what did", addr_str(l->addr));
        bond_save(h, l);
    }

    /* GATT: one request at a time, repeated if its answer went astray. */
    if (e->gatt == G_IDLE) {
        e->mtu = 23;
        gatt_go(h, l, G_MTU);
    } else if (e->sw2 && e->gatt == G_SW2_INIT) {
        if (!e->sw2_cmd_wait || now - e->t_sw2_cmd >= T_SW2_CMD) sw2_init_step(h, l);
    } else if (e->gatt != G_DONE && e->gatt != G_FAILED && e->req_len &&
               now - e->t_req > T_ATT_RESEND) {
        if (e->req_tries >= ATT_TRIES) {
            e->gatt = G_FAILED;
            link_disconnect(h, l, "GATT not answered");
            return;
        }
        att_send(h, l, e->req, e->req_len);
    }

    if (e->gatt == G_DONE && !l->ready && (e->smp == SMP_DONE || e->bonded)) link_ready(h, l);
    if (l->ready) {
        init_tick(h, l, now);
        if (l->prof->rumble_refresh_ms && !l->out.has_hd && (l->out.strong || l->out.weak) &&
            now - l->t_out >= l->prof->rumble_refresh_ms)
            send_output(h, l);
    }
}
