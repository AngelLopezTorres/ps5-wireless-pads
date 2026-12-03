/* End-to-end runs of the LE half of the host against the simulated LE
 * controller and pad. */
#include "sim_le.h"
#include "../src/host.h"

#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int g_fail;
#define CHECK(c) do { if (!(c)) { printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); g_fail++; } } while (0)

typedef struct {
    int connects, disconnects, states, slot;
    pad_info info;
    pad_state last;
} seen;

static void on_connect(void *ud, int slot, const pad_info *info)
{
    seen *s = ud;
    s->connects++;
    s->slot = slot;
    s->info = *info;
}

static void on_state(void *ud, int slot, const pad_state *st)
{
    seen *s = ud;
    (void)slot;
    s->states++;
    s->last = *st;
}

static void on_disconnect(void *ud, int slot)
{
    seen *s = ud;
    (void)slot;
    s->disconnects++;
}

static const char *DB = "build/test_le.db";

static void run(host_t *h, int ms)
{
    long end = sim_le_now() + ms;
    while (sim_le_now() < end) host_poll(h, 5);
}

static host_t *open_host(sim_le_t *sim, seen *s)
{
    host_events ev = { on_connect, on_state, on_disconnect, s, NULL };
    return host_open(sim_le_hci(sim), DB, &ev);
}

/* An Xbox Series controller: report 1 is 16 bytes after its id. A is
 * pressed, Share too, the left stick is pushed right. */
static void xbox_pad(sim_le_pad *p, int sc, int rpa)
{
    static const uint8_t addr[6] = { 0x51, 0x52, 0x53, 0x54, 0x55, 0xD6 };
    static const uint8_t report[16] = {
        0xFF, 0xFF, 0x00, 0x80, 0x00, 0x80, 0x00, 0x80,     /* sticks */
        0x00, 0x00, 0x00, 0x00,                             /* triggers */
        0x00,                                               /* hat */
        0x01, 0x00, 0x01,                                   /* A; Share */
    };
    int i;

    memset(p, 0, sizeof *p);
    memcpy(p->addr, addr, 6);
    p->use_rpa = rpa;
    for (i = 0; i < 16; i++) p->irk[i] = (uint8_t)(0x90 + i);
    p->sc = sc;
    p->vid = 0x045E;
    p->pid = 0x0B13;
    p->map[0] = 0x05;                   /* never read: the profile knows the pad */
    p->map_len = 1;
    memcpy(p->report, report, sizeof report);
    p->report_len = sizeof report;
    p->rid_in = 1;
    p->rid_out = 3;
    p->mtu = 185;
}

static void test_xbox_sc(void)
{
    sim_le_pad pad;
    sim_le_t *sim;
    host_t *h;
    seen s;
    uint8_t out[16];

    printf("Xbox Series over LE: Secure Connections pairing, GATT, reports, rumble\n");
    unlink(DB);
    memset(&s, 0, sizeof s);
    xbox_pad(&pad, 1, 0);
    sim = sim_le_new(&pad);
    h = open_host(sim, &s);
    CHECK(h != NULL);
    if (!h) return;
    host_pair(h, 30);
    run(h, 8000);

    CHECK(sim_le_error(sim) == NULL);
    if (sim_le_error(sim)) printf("  pad says: %s\n", sim_le_error(sim));
    CHECK(sim_le_paired(sim));
    CHECK(sim_le_encrypted(sim));
    CHECK(s.connects == 1);
    CHECK(s.info.vid == 0x045E && s.info.pid == 0x0B13);
    CHECK(s.info.profile && strcmp(s.info.profile, "Xbox") == 0);
    CHECK(s.states > 0);
    CHECK((s.last.buttons & 0x4000) && (s.last.buttons & 0x1));     /* cross, create */
    CHECK(s.last.lx == 0xFF && s.last.ly == 0x80);
    CHECK(host_paired_count(h) == 1);

    {
        pad_output o = { .strong = 255, .weak = 51, .player = 1 };
        CHECK(host_set_output(h, s.slot, &o));
        CHECK(sim_le_outputs(sim) == 1);
        CHECK(sim_le_last_output(sim, out, sizeof out) == 8);
        CHECK(out[0] == 0x0F && out[3] == 100 && out[4] == 20 && out[5] == 0xFF);
    }

    {   /* the web page's rumble test: a 500 ms pulse that ends by itself
         * (not repeated), then a report that stops it */
        int before = sim_le_outputs(sim);
        CHECK(host_rumble_pulse(h, s.slot, 500));
        CHECK(sim_le_outputs(sim) == before + 1);
        CHECK(sim_le_last_output(sim, out, sizeof out) == 8);
        CHECK(out[0] == 0x0F && out[3] == 78 && out[4] == 78 && out[5] == 55 && out[7] == 0);
        run(h, 300);
        CHECK(sim_le_outputs(sim) == before + 1);
        run(h, 300);
        CHECK(sim_le_outputs(sim) == before + 2);
        CHECK(sim_le_last_output(sim, out, sizeof out) == 8);
        CHECK(out[3] == 0 && out[4] == 0 && out[5] == 0xFF && out[7] == 0xEB);
        run(h, 1000);
        CHECK(sim_le_outputs(sim) == before + 2);
        CHECK(!host_rumble_pulse(h, s.slot + 1, 500));
    }

    sim_le_power_off(sim);
    run(h, 200);
    CHECK(s.disconnects == 1);
    host_close(h);
    sim_le_free(sim);
}

static void test_reconnect_rpa(void)
{
    sim_le_pad pad;
    sim_le_t *sim;
    host_t *h;
    seen s;

    printf("LE pad behind private addresses: paired, off, on again, back with its keys\n");
    unlink(DB);
    memset(&s, 0, sizeof s);
    xbox_pad(&pad, 1, 1);
    sim = sim_le_new(&pad);
    h = open_host(sim, &s);
    host_pair(h, 10);
    run(h, 8000);
    CHECK(s.connects == 1 && sim_le_pairings(sim) == 1);

    sim_le_power_off(sim);
    run(h, 3000);                       /* the pairing window closes */
    sim_le_power_on(sim);               /* a new private address */
    run(h, 8000);
    CHECK(sim_le_error(sim) == NULL);
    if (sim_le_error(sim)) printf("  pad says: %s\n", sim_le_error(sim));
    CHECK(s.connects == 2);
    CHECK(sim_le_pairings(sim) == 1);   /* no second pairing: the stored LTK */
    CHECK(sim_le_encrypted(sim));
    CHECK(s.last.buttons & 0x4000);

    /* And after the host restarts, from the store. */
    host_close(h);
    sim_le_power_off(sim);
    memset(&s, 0, sizeof s);
    h = open_host(sim, &s);
    sim_le_power_on(sim);
    run(h, 8000);
    CHECK(s.connects == 1 && sim_le_pairings(sim) == 1);
    host_close(h);
    sim_le_free(sim);
}

/* A pad no profile knows, with legacy pairing only and a 23-byte ATT MTU,
 * so its report map comes in several blobs. */
static const uint8_t k_desc[] = {
    0x05, 0x01, 0x09, 0x05, 0xA1, 0x01,
    0x85, 0x01,
    0x15, 0x00, 0x26, 0xFF, 0x00, 0x75, 0x08, 0x95, 0x04,
    0x09, 0x30, 0x09, 0x31, 0x09, 0x32, 0x09, 0x35, 0x81, 0x02,
    0x15, 0x00, 0x25, 0x07, 0x75, 0x04, 0x95, 0x01, 0x09, 0x39, 0x81, 0x42,
    0x75, 0x04, 0x95, 0x01, 0x81, 0x03,
    0x05, 0x09, 0x19, 0x01, 0x29, 0x10, 0x15, 0x00, 0x25, 0x01,
    0x75, 0x01, 0x95, 0x10, 0x81, 0x02,
    0x05, 0x02, 0x15, 0x00, 0x26, 0xFF, 0x00, 0x75, 0x08, 0x95, 0x02,
    0x09, 0xC5, 0x09, 0xC4, 0x81, 0x02,
    0xC0,
};

static void test_generic_legacy(void)
{
    static const uint8_t report[9] = { 0x00, 0x80, 0x80, 0x80, 0x06, 0x02, 0x00, 0xFF, 0x00 };
    sim_le_pad pad;
    sim_le_t *sim;
    host_t *h;
    seen s;

    printf("unknown LE pad: legacy pairing, report map in blobs, generic profile\n");
    unlink(DB);
    memset(&s, 0, sizeof s);
    xbox_pad(&pad, 0, 0);
    pad.vid = 0x2DC8;
    pad.pid = 0x9021;
    memcpy(pad.map, k_desc, sizeof k_desc);
    pad.map_len = sizeof k_desc;
    memcpy(pad.report, report, sizeof report);
    pad.report_len = sizeof report;
    pad.mtu = 23;
    sim = sim_le_new(&pad);
    h = open_host(sim, &s);
    host_pair(h, 30);
    run(h, 10000);
    CHECK(sim_le_error(sim) == NULL);
    if (sim_le_error(sim)) printf("  pad says: %s\n", sim_le_error(sim));
    CHECK(sim_le_paired(sim));
    CHECK(sim_le_blob_reads(sim) >= 3);
    CHECK(s.connects == 1);
    CHECK(s.info.profile && strcmp(s.info.profile, "Generic HID") == 0);
    CHECK(s.last.lx == 0 && (s.last.buttons & 0x80));   /* hat west: left */
    CHECK(s.last.buttons & 0x2000);                      /* button 2: circle */
    CHECK(s.last.l2 == 255 && (s.last.buttons & 0x100)); /* brake */
    host_close(h);

    /* Legacy bonds reconnect with the distributed LTK, EDIV and Rand. */
    sim_le_power_off(sim);
    memset(&s, 0, sizeof s);
    h = open_host(sim, &s);
    sim_le_power_on(sim);
    run(h, 8000);
    CHECK(s.connects == 1 && sim_le_pairings(sim) == 1);
    CHECK(sim_le_error(sim) == NULL);
    host_close(h);
    sim_le_free(sim);
}

static void test_garbage(void)
{
    static const unsigned cids[] = { 0x0004, 0x0005, 0x0006, 0x0040 };
    static const uint8_t codes[] = { 0x05, 0x08, 0x0E, 0x0F, 0x13, 0x30, 0x3E };
    unsigned seed = 4242;
    sim_le_pad pad;
    sim_le_t *sim;
    host_t *h;
    seen s;
    int i;

    printf("garbage ATT, SMP, signaling and LE events on a working LE link\n");
    unlink(DB);
    memset(&s, 0, sizeof s);
    xbox_pad(&pad, 1, 0);
    sim = sim_le_new(&pad);
    h = open_host(sim, &s);
    host_pair(h, 30);
    run(h, 8000);
    CHECK(s.connects == 1);
    for (i = 0; i < 20000; i++) {
        uint8_t junk[300];
        int n, k;
        seed = seed * 1103515245u + 12345u;
        n = (int)((seed >> 8) % 280);
        for (k = 0; k < n; k++) {
            seed = seed * 1103515245u + 12345u;
            junk[k] = (uint8_t)(seed >> 16);
        }
        if (i % 4 == 3) sim_le_inject_event(sim, codes[(seed >> 4) % sizeof codes], junk, n < 255 ? n : 255);
        else sim_le_inject_acl(sim, cids[(seed >> 4) % 4], junk, n);
        if (i % 16 == 0) host_poll(h, 1);
    }
    run(h, 500);
    printf("  connects %d, disconnects %d, connected now %d\n", s.connects, s.disconnects,
           host_connected(h, s.slot));
    /* A garbage Disconnection Complete for our handle ends the link, and the
     * paired pad then reconnects: the count must simply add up. */
    CHECK(host_connected(h, s.slot) == (s.connects - s.disconnects == 1));
    host_close(h);
    sim_le_free(sim);
}

/* Someone else's connection attempt is pending in the shared controller:
 * Create Connection is refused (0x0c) until it is cancelled. */
static void test_refused_then_ok(void)
{
    sim_le_pad pad;
    sim_le_t *sim;
    host_t *h;
    seen s;

    printf("LE Create Connection refused (0x0c): cancel and try again\n");
    unlink(DB);
    memset(&s, 0, sizeof s);
    xbox_pad(&pad, 1, 0);
    pad.foreign_pending = 1;
    pad.foreign_restarts = 1;           /* started again after the first cancel */
    sim = sim_le_new(&pad);
    h = open_host(sim, &s);
    CHECK(h != NULL);
    if (!h) return;
    host_pair(h, 30);
    run(h, 8000);
    CHECK(sim_le_error(sim) == NULL);
    CHECK(s.connects == 1);
    CHECK(sim_le_creates(sim) == 3);
    CHECK(sim_le_cancels(sim) == 2);
    printf("  creates %d, cancels %d, connects %d\n", sim_le_creates(sim), sim_le_cancels(sim), s.connects);
    host_close(h);
    sim_le_free(sim);
}

/* Refused on every try: a few tries, then the address rests; no loop. */
static void test_refused_backoff(void)
{
    sim_le_pad pad;
    sim_le_t *sim;
    host_t *h;
    seen s;

    printf("LE Create Connection refused on every try: backoff, then a rest\n");
    unlink(DB);
    memset(&s, 0, sizeof s);
    xbox_pad(&pad, 1, 0);
    pad.foreign_pending = 1;
    pad.foreign_restarts = 7;           /* clears on the 8th cancel */
    sim = sim_le_new(&pad);
    h = open_host(sim, &s);
    CHECK(h != NULL);
    if (!h) return;
    host_pair(h, 60);
    run(h, 4000);
    CHECK(sim_le_creates(sim) == 4);    /* the first try and three more */
    CHECK(sim_le_cancels(sim) == 4);
    CHECK(s.connects == 0);
    run(h, 3000);
    CHECK(sim_le_creates(sim) == 4);    /* resting */
    run(h, 20000);
    CHECK(sim_le_creates(sim) == 9);
    CHECK(sim_le_cancels(sim) == 8);
    CHECK(s.connects == 1);
    CHECK(sim_le_paired(sim));
    printf("  creates %d, cancels %d, connects %d\n", sim_le_creates(sim), sim_le_cancels(sim), s.connects);
    host_close(h);
    sim_le_free(sim);
}

static int pair_once(int drop_every, unsigned seed)
{
    sim_le_pad pad;
    sim_le_t *sim;
    host_t *h;
    seen s;
    int ok;

    unlink(DB);
    memset(&s, 0, sizeof s);
    xbox_pad(&pad, 1, 0);
    pad.drop_every = drop_every;
    pad.seed = seed;
    sim = sim_le_new(&pad);
    h = open_host(sim, &s);
    if (!h) {
        sim_le_free(sim);
        return 0;
    }
    host_pair(h, 60);
    run(h, 45000);
    ok = s.connects >= 1 && s.states > 0 && (s.last.buttons & 0x4000);
    if (!ok) printf("  seed %u: connects %d states %d pairings %d error %s\n", seed, s.connects,
                    s.states, sim_le_pairings(sim), sim_le_error(sim) ? sim_le_error(sim) : "-");
    host_close(h);
    sim_le_free(sim);
    return ok;
}

static void test_stress(void)
{
    int ok = 0, runs = 30;
    unsigned seed;

    printf("LE pairing under 1-in-10 packet loss, %d runs\n", runs);
    for (seed = 1; seed <= (unsigned)runs; seed++) ok += pair_once(10, seed * 104729);
    printf("  %d/%d runs ended with a working pad\n", ok, runs);
    if (ok < runs) g_fail++;
}

static void sw2_pad(sim_le_pad *p, int variant)
{
    static const uint8_t addr[6] = { 0x69, 0x20, 0x7E, 0x05, 0x22, 0x98 };
    unsigned x = 3648, y = 2048;        /* left stick pushed right */

    memset(p, 0, sizeof *p);
    memcpy(p->addr, addr, 6);
    p->sw2 = 1;
    p->sw2_variant = variant;
    p->vid = 0x057E;
    p->pid = 0x2069;
    p->mtu = 185;
    if (variant == 0) {
        /* Report 0x05 (ab7de9be-...7fd2, handle 0x000A): 63-byte payload. */
        p->report_len = 63;
        p->report[0] = 0x01;            /* counter */
        p->report[4] = 0x04;            /* B (cross) */
        p->report[5] = 0x02 | 0x10;     /* + (options), Home (PS) */
        p->report[6] = 0x02 | 0x80;     /* Up, ZL */
        p->report[10] = (uint8_t)x;
        p->report[11] = (uint8_t)((x >> 8) | ((y & 0x0F) << 4));
        p->report[12] = (uint8_t)(y >> 4);
        p->report[13] = 0x00; p->report[14] = 0x08; p->report[15] = 0x80;
        p->report[0x1F] = (uint8_t)(3920 & 0xFF);   /* ~77% */
        p->report[0x20] = (uint8_t)(3920 >> 8);
    } else {
        /* Report 0x09 (7492866c-...0f8 / ...0f9): Pro 2 native layout. */
        p->report_len = variant == 1 ? 115 : 63;
        p->report[0] = 0x01;
        p->report[1] = (uint8_t)(7u << 2);
        p->report[2] = 0x01 | 0x40;     /* B (cross), + (options) */
        p->report[3] = 0x08 | 0x20;     /* Up, ZL */
        p->report[4] = 0x01;            /* Home (PS) */
        p->report[5] = (uint8_t)x;
        p->report[6] = (uint8_t)((x >> 8) | ((y & 0x0F) << 4));
        p->report[7] = (uint8_t)(y >> 4);
        p->report[8] = 0x00; p->report[9] = 0x08; p->report[10] = 0x80;
    }
}

static void test_switch2_pro2(void)
{
    sim_le_pad pad;
    sim_le_t *sim;
    host_t *h;
    seen s;
    uint8_t out[64];
    int variant;

    printf("Switch 2 Pro Controller over BLE: 0x0553 advert, 128-bit GATT, init, rumble, reconnect\n");
    unlink(DB);
    memset(&s, 0, sizeof s);
    sw2_pad(&pad, 0);
    sim = sim_le_new(&pad);
    h = open_host(sim, &s);
    CHECK(h != NULL);
    if (!h) return;
    host_pair(h, 10);
    run(h, 6000);

    CHECK(sim_le_error(sim) == NULL);
    if (sim_le_error(sim)) printf("  pad says: %s\n", sim_le_error(sim));
    CHECK(sim_le_pairings(sim) == 0);               /* never sends SMP */
    CHECK(!sim_le_encrypted(sim));
    CHECK(sim_le_sw2_enabled(sim));                 /* rate desc 0x000C written with 85 00 */
    CHECK(sim_le_sw2_in_handle(sim) == 0x000A);     /* prefers ab7de9be-...7fd2 */
    CHECK(s.connects == 1);
    CHECK(s.info.vid == 0x057E && s.info.pid == 0x2069);
    CHECK(s.info.profile && strcmp(s.info.profile, "Switch Pro 2") == 0);
    CHECK(s.states > 0);
    CHECK((s.last.buttons & PAD_CROSS) && (s.last.buttons & PAD_OPTIONS));
    CHECK((s.last.buttons & PAD_UP) && (s.last.buttons & PAD_L2) && s.last.l2 == 255);
    CHECK(s.last.buttons & PAD_PS);
    CHECK(s.last.lx == 255 && s.last.ly == 128 && s.last.rx == 128 && s.last.ry == 128);
    CHECK(s.last.has_battery && s.last.battery_pct == 77 && !s.last.charging);
    CHECK(host_paired_count(h) == 1);

    /* 4 bonding commands + read info + LEDs + connect click + feature init/enable = 9 writes. */
    CHECK(sim_le_outputs(sim) == 9);
    CHECK(sim_le_last_output(sim, out, sizeof out) == 12);
    CHECK(out[0] == 0x0C && out[1] == 0x91 && out[2] == 0x01 && out[3] == 0x04);
    CHECK(out[5] == 0x04 && out[8] == 0x2F);

    /* HD rumble test sends vibration packets to 0x0012. */
    CHECK(host_rumble_pulse(h, s.slot, 200));
    CHECK(sim_le_last_output(sim, out, sizeof out) == 33 && out[0] == 0x00 && out[1] == 0x50);
    run(h, 400);

    /* Power off, wait past pairing window, power on: reconnects automatically (4 init cmds). */
    sim_le_power_off(sim);
    run(h, 5000);
    CHECK(s.disconnects == 1);
    sim_le_power_on(sim);
    run(h, 6000);
    CHECK(sim_le_error(sim) == NULL);
    CHECK(s.connects == 2);
    CHECK(s.last.buttons & PAD_CROSS);

    /* Restart host from persisted pads.db. */
    host_close(h);
    sim_le_power_off(sim);
    memset(&s, 0, sizeof s);
    h = open_host(sim, &s);
    sim_le_power_on(sim);
    run(h, 6000);
    CHECK(sim_le_error(sim) == NULL);
    CHECK(s.connects == 1 && (s.last.buttons & PAD_CROSS));
    host_close(h);
    sim_le_free(sim);

    /* Fallback variants: 7492866c-...0f9 (FW 2.0+ audio, 115 bytes) and 7492866c-...0f8. */
    for (variant = 1; variant <= 2; variant++) {
        unlink(DB);
        memset(&s, 0, sizeof s);
        sw2_pad(&pad, variant);
        sim = sim_le_new(&pad);
        h = open_host(sim, &s);
        host_pair(h, 10);
        run(h, 6000);
        CHECK(sim_le_error(sim) == NULL);
        CHECK(sim_le_sw2_in_handle(sim) == (variant == 1 ? 0x002E : 0x000E));
        CHECK(s.connects == 1 && s.states > 0 && (s.last.buttons & PAD_CROSS));
        host_close(h);
        sim_le_free(sim);
    }
}

int main(void)
{
    test_xbox_sc();
    test_reconnect_rpa();
    test_generic_legacy();
    test_switch2_pro2();
    test_garbage();
    test_refused_then_ok();
    test_refused_backoff();
    test_stress();
    printf(g_fail ? "%d check(s) failed\n" : "all LE checks passed\n", g_fail);
    return g_fail != 0;
}
