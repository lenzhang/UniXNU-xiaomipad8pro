// Firmware known sets driving the MCA codec (firmware/known-sets/, boot arg piano-fwset): the default os3 set is byte-identical
// (today's ids on the wire, today's decisions), the os4.0.5 set starts with the same ids (OS4.0.6.0's own, one higher from 0x2100b on, are
// taken once the firmware has shown them: movedIds), the "shift" fixture is that table as a set (the wire moves, the codec's decisions do not),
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
/* The "shift" fixture: the same reads with every id at or above 0x2100b moved up one. */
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

/* W-525: a charger firmware with a source on the port. Its table is HyperOS 3's, or HyperOS 4's with one more property at 0x2100b. */
struct Source {
    bool os4 = false;
    uint32_t type = PIANO_MCA_TYPE_PD, verified = 0, uvdm = 0;
    std::vector<uint32_t> list;       // the triplets of 0x21011
    uint32_t failsAt = 0, silentAt = 0;   // this wire id is answered with an error, or not at all
    std::vector<uint32_t> asked;
    void answer(PianoMca *m, const uint8_t *out)
    {
        static uint8_t resp[PIANO_MCA_RESPONSE_BYTES];
        const uint32_t wire = le(out + 12);
        asked.push_back(wire);
        if (wire == silentAt) { piano_mca_timeout(m); return; }
        std::memset(resp, 0, sizeof resp);
        std::memcpy(resp, out, 16);
        put32(resp + 16, wire == failsAt ? 5 : 0);
        put32(resp + 20, le(out + 16));
        const uint32_t id = !os4 || wire < 0x2100b ? wire : wire == 0x2100b ? 0 : wire - 1;
        if (id == PIANO_MCA_REAL_TYPE) put32(resp + 24, type);
        if (id == PIANO_MCA_PD_STATE) put32(resp + 24, 2);
        if (id == PIANO_MCA_DATA_ROLE) put32(resp + 24, 1);
        if (id == PIANO_MCA_PD_VERIFIED) put32(resp + 24, verified);
        if (id == 0x21012) put32(resp + 24, uvdm);
        if (id == PIANO_MCA_PDOS) for (unsigned i = 0; i < list.size(); ++i) put32(resp + 24 + 4 * i, list[i]);
        piano_mca_receive(m, resp, sizeof resp);
    }
    unsigned cycle(PianoMca *m)   // returns how often the id above the list's was asked
    {
        static uint8_t out[PIANO_MCA_REQUEST_BYTES];
        asked.clear();
        piano_mca_refresh(m);
        while (piano_mca_next(m, out)) answer(m, out);
        unsigned n = 0;
        for (const uint32_t id : asked) n += id == PIANO_MCA_PDOS + 1;
        return n;
    }
};

static void movedIds()
{
    const std::vector<uint32_t> list = {5000, 11000, 3000, 5000, 5000, 3000, 9000, 9000, 3000};
    const auto start = [](PianoMca *m) {
        piano_mca_init(m, 1, 1);
        piano_mca_use_external_policy(m, 0, 1, 0);
        m->pump = 1;
    };
    PianoMca m;
    /* HyperOS 3: a list is taken where it is and the id above is not asked. */
    start(&m);
    Source three;
    three.list = list;
    check(!three.cycle(&m) && m.pdos == 3 && m.value[McaPdState] == 2 && !m.events, "os3 table: one read of the list");
    /* ... without one it is asked once in a cycle; whatever small number it gives, nothing moves and the empty list stands. */
    three.list.clear();
    for (const uint32_t uvdm : {0u, 1u, 7u, 0x21u}) {
        three.uvdm = uvdm;
        check(three.cycle(&m) == 1 && !m.pdos && piano_mca_has(&m, McaPdos) && !m.value[McaPdos] && m.value[McaPdState] == 2 && !m.errors,
              "os3 table, no list: the id above is a number");
    }
    three.failsAt = PIANO_MCA_PDOS + 1;
    check(three.cycle(&m) == 1 && piano_mca_has(&m, McaPdos) && !m.pdos, "os3 table, no list: an error above");
    three.failsAt = 0; three.silentAt = PIANO_MCA_PDOS + 1;
    check(three.cycle(&m) == 1 && piano_mca_has(&m, McaPdos) && !m.pdos, "os3 table, no list: silence above");
    three.silentAt = 0;
    check(!(m.events & McaEvNoList), "no line yet");
    three.cycle(&m); three.cycle(&m); three.cycle(&m);
    check((m.events & (McaEvNoList | McaEvIdsMoved)) == McaEvNoList, "one line for a PD source without a list");
    m.events = 0;
    for (unsigned i = 0; i < 300; ++i) three.cycle(&m);
    check(!m.events, "and only one");
    three.list = list;
    check(!three.cycle(&m) && m.pdos == 3, "its list comes late: read where it is");
    /* No PD source: never asked. */
    three.list.clear(); three.type = 1;
    check(!three.cycle(&m), "no PD source");

    /* HyperOS 4: the whole cycle again under its ids, none of the neighbours' values kept, also behind a verified adapter's 1. */
    for (const uint32_t verified : {0u, 1u}) {
        start(&m);
        Source four;
        four.os4 = true; four.list = list; four.verified = verified;
        four.cycle(&m);
        check((m.events & (McaEvNoList | McaEvIdsMoved)) == McaEvIdsMoved && m.pdos == 3 && m.cycles == 1, "os4 table: found in the first cycle");
        check(m.value[McaPdState] == 2 && m.value[McaDataRole] == 1 && m.value[McaPdVerified] == (int32_t)verified, "os4 table: its own values");
        unsigned low = 0, wrong = 0;
        for (const uint32_t id : four.asked) { low += id == PIANO_MCA_PD_STATE; wrong += id == 0x21020 || id == 0x21015; }
        check(low == 2 && !wrong, "os4 table: the old ids only up to the list");   /* 0x2100d twice: the PD state asked wrong, then the data role */
        m.events = 0;
        four.cycle(&m);
        std::vector<uint32_t> want(kShiftCycle, kShiftCycle + sizeof kShiftCycle / sizeof kShiftCycle[0]);
        want.insert(want.begin() + 4, 0x21012);
        want.push_back(0x21011);
        check(four.asked == want && !m.events, "os4 table: the next cycle");
        /* a write, and a list that goes: nothing is looked for above the new id, a restarted service changes nothing */
        static uint8_t out[PIANO_MCA_REQUEST_BYTES];
        check(!piano_mca_queue(&m, PIANO_MCA_PD_FIXED, 9000, 4) && piano_mca_next(&m, out) && le(out + 12) == 0x21019, "os4 table: 9 V");
        four.answer(&m, out);
        piano_mca_link(&m, 0); piano_mca_link(&m, 1);
        four.list.clear();
        four.cycle(&m);
        unsigned above = 0;
        for (const uint32_t id : four.asked) above += id == 0x21013;
        check(!above && !m.pdos && !(m.events & McaEvNoList), "os4 table: no list");
    }
    /* between the two: what was read under the old ids is unknown, and a link that goes in between starts from the first read again */
    {
        static uint8_t out[PIANO_MCA_REQUEST_BYTES];
        start(&m);
        Source four;
        four.os4 = true; four.list = list;
        piano_mca_refresh(&m);
        while (piano_mca_next(&m, out) && le(out + 12) != PIANO_MCA_PDOS + 1) four.answer(&m, out);
        check(piano_mca_has(&m, McaPdState) && m.value[McaPdState] == 1, "os4 table: the neighbour's value first");
        piano_mca_link(&m, 0); piano_mca_link(&m, 1);
        check(piano_mca_next(&m, out) && le(out + 12) == PIANO_MCA_BUS_VOLTAGE, "a new link starts from the first read");
        do four.answer(&m, out); while (!(m.events & McaEvIdsMoved) && piano_mca_next(&m, out));
        check((m.events & McaEvIdsMoved) && !piano_mca_has(&m, McaPdState) && piano_mca_has(&m, McaType), "os4 table: the neighbours' values are gone");
        check(m.pdos == 3 && !piano_mca_has(&m, McaPdos), "os4 table: the count for the log, and no list to decide on yet");
    }
    /* a list without a 5 V object is no source's list */
    start(&m);
    Source odd;
    odd.os4 = true; odd.list = {9000, 9000, 3000};
    odd.cycle(&m);
    check(!(m.events & McaEvIdsMoved) && !m.pdos && !m.pdo[0][0], "no 5 V: not taken for the source's list");
}

int main()
{
    movedIds();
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

    /* 2. os4.0.5: what is asked first are the OS3 ids, so everything matches os3's bytes. */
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
