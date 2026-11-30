// Firmware known sets driving the MCA codec (firmware/known-sets/, boot arg piano-fwset): the default os3 set is byte-identical
// (today's ids on the wire, today's decisions), the os4.0.5 set resolves to the same ids (pad2's charger registry matches OS3's),
// the "shift" fixture is the +1 PD-class table the old PianoMca.h comment expected (the wire moves, the codec's decisions do not),
// and the "noid" fixture has no ids (unknown reads are skipped, unknown writes and auxiliary requests are refused, MiPPS refused).
// Build: c++ -std=c++20 -Wall -Wextra -Werror -I.. -I<gen> fwset_mca_host.cpp PianoMca.c PianoFwSets.c -o fwset_mca_host
#include "PianoMca.h"
#include "PianoFwSets.h"
#include <cstdio>
#include <cstring>
#include <vector>

static int bad;
static void check(bool ok, const char *what) { if (!ok) { std::printf("FAIL %s\n", what); ++bad; } }

static uint32_t le(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }

/* One cycle: send every read, answer each with an empty retcode-0 payload, return the wire property ids in order. */
static std::vector<uint32_t> run_cycle(PianoMca *m)
{
    std::vector<uint32_t> ids;
    static uint8_t out[PIANO_MCA_REQUEST_BYTES];
    piano_mca_refresh(m);
    for (;;) {
        if (!piano_mca_next(m, out)) break;
        const uint32_t wire = le(out + 12);
        ids.push_back(wire);
        static uint8_t resp[PIANO_MCA_RESPONSE_BYTES];
        for (unsigned i = 0; i < sizeof resp; ++i) resp[i] = 0;
        put32(resp, PIANO_MCA_OWNER);
        put32(resp + 4, PIANO_MCA_TYPE_REQUEST);
        put32(resp + 8, PIANO_MCA_OP_READ);
        put32(resp + 12, wire);
        put32(resp + 16, 0);   /* retcode 0, four zero payload bytes */
        put32(resp + 20, m->seq);
        piano_mca_receive(m, resp, sizeof resp);
    }
    return ids;
}

/* The cycle of the os3 firmware: the charger class with the PD state read right after the type (chg-events: kFields order of
 * PianoMca.c), PDOS and PD_VERIFIED gated off (the type is unknown). This sequence is today's behaviour, byte for byte, and the
 * os4.0.5 set must produce exactly it. */
static const uint32_t kOs3Cycle[] = {
    0x20002, 0x20004, 0x2000c, 0x2100d, 0x2008, 0x202a, 0x2003, 0x2001, 0x2026, 0x2027, 0x2019, 0x2012, 0x2029,
    0x200d, 0x200e, 0x21015, 0x21022, 0x20001, 0x2007, 0x201c, 0x201a, 0x201b, 0x21020, 0x21021, 0x2100c, 0x21002, 0x2000a,
};
/* The "shift" fixture: the same reads with every id at or above 0x2100b moved up one (the +1 table the old comment expected). */
static const uint32_t kShiftCycle[] = {
    0x20002, 0x20004, 0x2000c, 0x2100e, 0x2008, 0x202a, 0x2003, 0x2001, 0x2026, 0x2027, 0x2019, 0x2012, 0x2029,
    0x200d, 0x200e, 0x21016, 0x21023, 0x20001, 0x2007, 0x201c, 0x201a, 0x201b, 0x21021, 0x21022, 0x2100d, 0x21002, 0x2000a,
};

static void expect_cycle(PianoMca *m, const uint32_t *want, unsigned n, const char *what)
{
    const std::vector<uint32_t> got = run_cycle(m);
    if (got.size() != n) { std::printf("FAIL %s: %zu reads, want %u\n", what, got.size(), n); ++bad; return; }
    for (unsigned i = 0; i < n; ++i)
        if (got[i] != want[i]) { std::printf("FAIL %s: read %u is %#x, want %#x\n", what, i, got[i], want[i]); ++bad; return; }
    check(true, what);
}

/* A queued PD_FIXED 9000 write under the external policy: the wire carries the set's id, the codec's bookkeeping the canonical one. */
static void expect_write(uint32_t want_wire, const char *what)
{
    PianoMca m;
    piano_mca_init(&m, 1, 1);   /* the policy on, hv on: 9000 is admittable */
    piano_mca_use_external_policy(&m, 0, 1, 0);
    check(piano_mca_queue(&m, PIANO_MCA_PD_FIXED, 9000, 4) == 0, what);
    static uint8_t out[PIANO_MCA_REQUEST_BYTES];
    check(piano_mca_next(&m, out) == PIANO_MCA_REQUEST_BYTES, what);
    check(le(out + 12) == want_wire, what);
    check(m.sent_property == PIANO_MCA_PD_FIXED, what);
    static uint8_t resp[PIANO_MCA_RESPONSE_BYTES];
    for (unsigned i = 0; i < sizeof resp; ++i) resp[i] = 0;
    put32(resp, PIANO_MCA_OWNER);
    put32(resp + 4, PIANO_MCA_TYPE_REQUEST);
    put32(resp + 8, PIANO_MCA_OP_WRITE);
    put32(resp + 12, want_wire);   /* the firmware echoes the wire id */
    put32(resp + 16, 0);
    put32(resp + 20, m.seq);
    check(piano_mca_receive(&m, resp, sizeof resp) == McaWritten, what);
    check(m.last_property == PIANO_MCA_PD_FIXED && m.last_result == 0, what);
}

int main()
{
    /* 1. No selection at all: os3, the bytes this codec has always sent. */
    check(!strcmp(piano_fwset_active()->short_name, "os3"), "the default set is os3");
    {
        PianoMca m;
        piano_mca_init(&m, 0, 0);
        expect_cycle(&m, kOs3Cycle, sizeof kOs3Cycle / sizeof kOs3Cycle[0], "os3 default cycle");
        expect_write(0x21018, "os3 default pd_fixed write");
        check(piano_fwset_mipps(piano_fwset_active()), "os3 MiPPS allowed");
        check(piano_fwset_mca_id(piano_fwset_active(), "data_role") == 0x2100c, "os3 data_role");
    }

    /* 2. os4.0.5: the ids are the OS3 ids (the pad2 registry evidence), so everything matches os3's bytes. */
    piano_fwset_use("os4");
    check(!strcmp(piano_fwset_active()->short_name, "os4"), "os4 selected");
    check(!strcmp(piano_fwset_active()->id, "os4.0.5"), "os4.0.5 selected");
    {
        PianoMca m;
        piano_mca_init(&m, 0, 0);
        expect_cycle(&m, kOs3Cycle, sizeof kOs3Cycle / sizeof kOs3Cycle[0], "os4 cycle matches os3");
        expect_write(0x21018, "os4 pd_fixed write");
        check(piano_fwset_mipps(piano_fwset_active()), "os4 MiPPS allowed");
        check(piano_fwset_mca_id(piano_fwset_active(), "data_role") == 0x2100c, "os4 data_role is the OS3 id");
    }

    /* 3. The shifted fixture: the wire moves, the codec's decisions and bookkeeping stay canonical. */
    piano_fwset_use("shift");
    {
        PianoMca m;
        piano_mca_init(&m, 0, 0);
        expect_cycle(&m, kShiftCycle, sizeof kShiftCycle / sizeof kShiftCycle[0], "shifted cycle");
        expect_write(0x21019, "shifted pd_fixed write");
        check(piano_fwset_mipps(piano_fwset_active()), "shift MiPPS allowed (its ids cover the MiPPS keys)");
    }

    /* 4. The no-ids fixture: only its two known rows are read, unknown writes and auxiliary requests refused, MiPPS refused. */
    piano_fwset_use("noid");
    check(!piano_fwset_mipps(piano_fwset_active()), "noid MiPPS refused");
    {
        static const uint32_t kNoidCycle[] = {0x20002, 0x2001};
        PianoMca m;
        piano_mca_init(&m, 1, 1);
        piano_mca_use_external_policy(&m, 0, 1, 0);
        expect_cycle(&m, kNoidCycle, sizeof kNoidCycle / sizeof kNoidCycle[0], "noid cycle keeps only its known reads");
        check(piano_mca_queue(&m, PIANO_MCA_PD_FIXED, 9000, 4) == 0, "noid queue accepts (policy check only)");
        static uint8_t out[PIANO_MCA_REQUEST_BYTES];
        check(piano_mca_next(&m, out) == 0, "noid write never goes out");
        check(m.refused == 1 && (m.events & McaEvRefused), "noid write refused");
        check(piano_mca_queue(&m, PIANO_MCA_ICL, 1500, 4) == 0, "noid second queue accepts");
        check(piano_mca_next(&m, out) == 0, "noid icl never goes out");
        PianoMcaAux aux = {};
        piano_mca_allow_mipps(&m, &aux);
        const uint8_t one[4] = {0, 0, 0, 0};
        check(piano_mca_aux_request(&m, 1, 0x21002, one, 4) == 0, "noid aux request queued");
        check(piano_mca_next(&m, out) == 0, "noid aux never goes out");
        check(aux.refused == 1 && !aux.wanted, "noid aux refused");
    }

    /* 5. Unknown set names fall back to os3, never to nothing. */
    piano_fwset_use("bogus");
    check(!strcmp(piano_fwset_active()->short_name, "os3"), "an unknown name falls back to os3");
    piano_fwset_use(nullptr);
    check(!strcmp(piano_fwset_active()->short_name, "os3"), "no name at all: os3");

    if (bad) { std::printf("fwset mca host test: %d FAILURES\n", bad); return 1; }
    std::printf("fwset mca host test: all passed\n");
    return 0;
}
