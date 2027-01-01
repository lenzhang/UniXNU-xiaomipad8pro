// Firmware known sets driving the MCA codec (firmware/known-sets/, boot arg piano-fwset): the default os3 set is byte-identical
// (today's ids on the wire, today's decisions), the os4.0.5 set has the same ids (OS4.0.6.0's charger firmware has them one higher from
// 0x2100b on, which four reads at every link-up show: numbering), the "shift" fixture is that table as a set (the wire moves, the codec's
// decisions do not),
// and the "noid" fixture has no ids (unknown reads are skipped, unknown writes and auxiliary requests are refused, MiPPS refused).
// Build: c++ -std=c++20 -Wall -Wextra -Werror -I.. -I<gen> fwset_mca_host.cpp PianoMca.c PianoFwSets.c -o fwset_mca_host
#include "PianoMca.h"
#include "PianoFwSets.h"
#include "FirmwareSource.h"
#include <cstdio>
#include <cstring>
#include <vector>

static int bad;
static void check(bool ok, const char *what, int line = __builtin_LINE()) { if (!ok) { std::printf("FAIL line %d: %s\n", line, what); ++bad; } }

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

/* W-525: what is on the port, as the charger firmware shows it. Nothing and a charger: measured on the tablet (docs/drivers/
 * charging-buck-session.md); the others by the firmware's code: the PD state is 0 while the tablet feeds a partner that speaks PD. */
struct Port {
    const char *name;
    uint32_t role, pd, type, plugin, mode, snkSrc;
    bool list, feeds;   /* a PD source's list; the tablet gives the power: the permit for it needs plugin, snkSrc and mode */
};
static const Port kPorts[] = {
    {"nothing", 0, 3, 0, 0, 0, 1, false, false},
    {"a drive", 2, 3, 0, 1, 5, 2, false, true},
    {"a dock without power of its own", 2, 0, 0, 1, 5, 2, false, true},
    {"a charger just plugged in", 1, 3, 0, 0, 3, 1, false, false},
    {"a charger", 1, 1, PIANO_MCA_TYPE_DCP, 0, 3, 1, false, false},
    {"a PD source", 1, 2, PIANO_MCA_TYPE_PD, 0, 3, 1, true, false},
    {"a dock with power", 2, 2, PIANO_MCA_TYPE_PD, 0, 3, 1, true, false},
};
static const uint32_t kAsk[4] = {0x2100c, 0x2100d, 0x2100e, 0x21011};

/* The charger firmware. Its table is HyperOS 3's, or that of OS4.0.6.0 with one more property at 0x2100b. */
struct Source {
    bool os4 = false;
    Port port = kPorts[5];
    uint32_t verified = 0, uvdm = 0, adapter = 0;
    std::vector<uint32_t> list = {5000, 11000, 3000, 5000, 5000, 3000, 9000, 9000, 3000};   // the triplets of 0x21011
    uint32_t failsAt = 0, silentAt = 0;   // this wire id is answered with an error, or not at all
    std::vector<uint32_t> asked;
    int answer(PianoMca *m, const uint8_t *out)
    {
        static uint8_t resp[PIANO_MCA_RESPONSE_BYTES];
        const uint32_t wire = le(out + 12);
        asked.push_back(wire);
        if (wire == silentAt) { piano_mca_timeout(m); return 0; }
        std::memset(resp, 0, sizeof resp);
        std::memcpy(resp, out, 16);
        put32(resp + 16, wire == failsAt ? 5 : 0);
        put32(resp + 20, le(out + 16));
        const uint32_t id = !os4 || wire < 0x2100b ? wire : wire == 0x2100b ? 0 : wire - 1;
        if (le(out + 8) == PIANO_MCA_OP_READ && wire != failsAt) switch (id) {
        case PIANO_MCA_REAL_TYPE: put32(resp + 24, port.type); break;
        case PIANO_MCA_PD_STATE: put32(resp + 24, port.pd); break;
        case PIANO_MCA_DATA_ROLE: put32(resp + 24, port.role); break;
        case PIANO_MCA_OTG_PLUGIN: put32(resp + 24, port.plugin); break;
        case PIANO_MCA_TYPEC_MODE: put32(resp + 24, port.mode); break;
        case PIANO_MCA_SNK_SRC: put32(resp + 24, port.snkSrc); break;
        case PIANO_MCA_BUS_VOLTAGE: put32(resp + 24, 5000000); break;
        case PIANO_MCA_PD_VERIFIED: put32(resp + 24, verified); break;
        case 0x2100e: put32(resp + 24, adapter); break;
        case 0x21012: put32(resp + 24, uvdm); break;
        case PIANO_MCA_PDOS: for (unsigned i = 0; port.list && i < list.size(); ++i) put32(resp + 24 + 4 * i, list[i]); break;
        }
        return piano_mca_receive(m, resp, sizeof resp);
    }
    void rest(PianoMca *m)
    {
        static uint8_t out[PIANO_MCA_REQUEST_BYTES];
        unsigned n = 0;
        while (n++ < 100 && piano_mca_next(m, out)) answer(m, out);
        check(n <= 100, "a cycle ends");
    }
    void cycle(PianoMca *m) {asked.clear(); piano_mca_refresh(m); rest(m);}
    void link(PianoMca *m) {asked.clear(); piano_mca_link(m, 0); piano_mca_link(m, 1); rest(m);}   /* and its first cycle */
};
static bool four(const std::vector<uint32_t> &asked) {return asked.size() > 4 && !std::memcmp(asked.data(), kAsk, sizeof kAsk);}

static void start(PianoMca *m)
{
    piano_mca_init(m, 1, 1);
    piano_mca_use_external_policy(m, 0, 1, 0);
}

/* The permit for the power of a drive or a dock (FirmwareSource.h; nothing asks for it today), from what the codec holds; all else as it
 * has to be. */
static pianopower::FwSourceWhy permit(const PianoMca &m)
{
    const auto reading = [&m](int field) {
        pianopower::FwReading r;
        r.has = piano_mca_has(&m, field); r.ageMs = 0; r.value = m.value[field];
        return r;
    };
    pianopower::FwSourceSample s;
    s.wanted = s.portOk = s.attached = s.sinkSeen = s.contract = s.ownBus = s.boardAcked = s.settled = s.gaugesFresh = true;
    s.plugin = reading(McaOtgPlugin); s.snkSrc = reading(McaSnkSrc); s.typecMode = reading(McaTypecMode); s.busUv = reading(McaBusVoltage);
    s.ibusUa = reading(McaBusCurrent); s.lpd = reading(McaLpd);
    s.connValid = 1; s.connMilliC[0] = 30000;
    return pianopower::FirmwareSource().step(s);
}

/* W-525: how the firmware numbers its USB-C properties is known before the first cycle of a link, whatever is on the port. */
static void numbering()
{
    static uint8_t out[PIANO_MCA_REQUEST_BYTES];
    char what[160];
    PianoMca m;
    for (const bool os4 : {false, true}) for (const Port &port : kPorts) for (const uint32_t adapter : {0u, 1u, 2u, 3u, 0x1234u})
        for (const uint32_t verified : {0u, 1u}) {
            std::snprintf(what, sizeof what, "%s table, %s, adapter %#x, verified %u", os4 ? "os4" : "os3", port.name, adapter, verified);
            Source f;
            f.os4 = os4; f.port = port; f.adapter = adapter; f.verified = verified;
            start(&m);
            f.link(&m);
            check(four(f.asked), what);
            check(m.ids == (os4 ? McaIdsMoved : McaIdsOs3) && piano_mca_ids_moved() == os4 && (m.events & McaEvIds), what);
            std::vector<uint32_t> want(kAsk, kAsk + 4), first = want;
            for (const uint32_t id : os4 ? kShiftCycle : kOs3Cycle) {
                want.push_back(id);
                if (id == PIANO_MCA_PD_STATE + os4) want.push_back(PIANO_MCA_PDOS + os4);   /* the external policy's cycle has the list */
            }
            if (!os4) first.clear();                                   /* the other numbering is asked for twice, ... */
            first.insert(first.end(), want.begin(), want.end());
            check(f.asked == first, what);                             /* ... and no id of the other table is in the whole cycle */
            check(m.value[McaPdState] == (int32_t)port.pd && m.value[McaDataRole] == (int32_t)port.role && m.pdos == (port.list ? 3 : 0), what);
            check((permit(m) == pianopower::FwSourceWhy::ok) == port.feeds, what);
            /* a write goes to its own id; the next cycle and the firmware's next start ask as they have to */
            check(!piano_mca_queue(&m, PIANO_MCA_PD_FIXED, 5000, 4) && piano_mca_next(&m, out) && le(out + 12) == (os4 ? 0x21019 : 0x21018), what);
            f.answer(&m, out);
            f.asked.clear();
            f.rest(&m);   /* the cycle behind a write */
            check(f.asked == std::vector<uint32_t>(want.begin() + 4, want.end()), what);
            m.events = 0;
            f.link(&m);
            check(f.asked == want && piano_mca_ids_moved() == os4 && (m.events & McaEvIds), what);
        }

    /* One of the four is not answered, or with an error: the ids stay as they were, at first HyperOS 3's, and the next cycle asks again. */
    for (const bool os4 : {false, true}) for (const uint32_t id : kAsk) for (const bool silent : {false, true}) {
        std::snprintf(what, sizeof what, "%s table, %s at %#x", os4 ? "os4" : "os3", silent ? "no answer" : "an error", id);
        Source f;
        f.os4 = os4; f.port = kPorts[1];
        (silent ? f.silentAt : f.failsAt) = id;
        start(&m);
        piano_mca_link(&m, 1);
        for (unsigned i = 0; i < 4; ++i) {
            if (!piano_mca_next(&m, out)) break;
            f.answer(&m, out);
            if (le(out + 12) == id) break;
        }
        check(f.asked.back() == id && m.ids == McaIdsSilent && !piano_mca_ids_moved(), what);
        check(piano_mca_next(&m, out) && le(out + 12) == PIANO_MCA_BUS_VOLTAGE, what);   /* and the cycle goes on */
        f.answer(&m, out);
        f.rest(&m);
        f.silentAt = f.failsAt = 0;
        f.cycle(&m);
        check(four(f.asked) && m.ids == (os4 ? McaIdsMoved : McaIdsOs3) && piano_mca_ids_moved() == os4, what);
        check((permit(m) == pianopower::FwSourceWhy::ok), what);
        (silent ? f.silentAt : f.failsAt) = id;
        f.link(&m);
        check(m.ids == McaIdsSilent && piano_mca_ids_moved() == os4, what);   /* what was known holds */
    }

    /* The one case in which nothing is certain: a dock that took the host's role from the tablet that feeds it. */
    {
        Source f;
        f.os4 = true; f.port = kPorts[2]; f.port.role = 1;
        start(&m);
        PianoMcaAux aux = {};
        piano_mca_allow_mipps(&m, &aux);
        f.link(&m);
        for (unsigned i = 0; i < 3; ++i) {
            check(four(f.asked) && m.ids == McaIdsUnsure && !piano_mca_ids_moved(), "not certain: asked before every cycle");
            f.cycle(&m);
        }
        /* a request on its way when the next cycle is due keeps its answer */
        check(!piano_mca_aux_request(&m, 0, 0x2100e, nullptr, 4) && piano_mca_next(&m, out), "an exchange's request");
        piano_mca_refresh(&m);
        check(f.answer(&m, out) == McaAuxDone, "an exchange's answer");
        f.rest(&m);
        f.port = kPorts[0];
        f.cycle(&m);
        check(four(f.asked) && m.ids == McaIdsMoved && m.value[McaPdState] == 3, "found once it is gone");
        f.cycle(&m);
        check(!four(f.asked), "and not asked again");
    }

    /* A change between two cycles leaves none of the neighbours' values. */
    {
        Source f;
        f.os4 = true; f.silentAt = kAsk[0];
        start(&m);
        f.link(&m);
        check(piano_mca_has(&m, McaPdState) && m.value[McaPdState] == 1, "the data role taken for the PD state");
        f.silentAt = 0;
        piano_mca_refresh(&m);
        for (unsigned i = 0; i < 4; ++i) { piano_mca_next(&m, out); f.answer(&m, out); }
        for (unsigned i = 0; i < 4; ++i) { check(!piano_mca_ids_moved(), "once is not enough"); piano_mca_next(&m, out); f.answer(&m, out); }
        check(piano_mca_ids_moved() && !piano_mca_has(&m, McaPdState) && !piano_mca_has(&m, McaDataRole) && !piano_mca_has(&m, McaPdos) &&
              piano_mca_has(&m, McaType), "the neighbours' values are gone");
    }

    /* A cable pulled in this moment, the role gone and the PD state not yet: HyperOS 3's table looks like the other one for one round. */
    const Port pulled = {"a PD source, pulled", 0, 2, 0, 0, 0, 1, false, false};
    for (const bool lost : {false, true}) {
        Source f;
        const auto round = [&] { f.port = pulled; for (unsigned i = 0; i < 4; ++i) { piano_mca_next(&m, out); f.answer(&m, out); } f.port = kPorts[0]; };
        start(&m);
        piano_mca_link(&m, 1);
        round();
        if (lost) f.silentAt = kAsk[2];   /* the second round has no answer: the next cycle starts with a first one */
        f.rest(&m);
        check(!piano_mca_ids_moved() && m.ids == (lost ? McaIdsSilent : McaIdsOs3), "one round is not taken");
        if (!lost) continue;
        f.silentAt = 0;
        piano_mca_refresh(&m);
        round();
        f.rest(&m);
        check(!piano_mca_ids_moved() && m.ids == McaIdsOs3, "nor one after a lost one");
    }
    /* ... and for as long as it likes where the list or a Xiaomi adapter's id is still there */
    for (const bool list : {false, true}) {
        Source f;
        f.port = pulled; f.port.list = list; f.adapter = list ? 0 : 0x1234;
        start(&m);
        f.link(&m);
        check(!piano_mca_ids_moved() && m.ids == McaIdsOs3, "a list or an adapter's id: HyperOS 3");
    }

    /* A request that never left is built again; a stale answer is none. */
    {
        Source f;
        f.os4 = true;
        start(&m);
        piano_mca_link(&m, 1);
        check(piano_mca_next(&m, out) && le(out + 12) == kAsk[0], "the first read");
        piano_mca_unsent(&m, 0);
        check(piano_mca_next(&m, out) && le(out + 12) == kAsk[0], "built again");
        put32(out + 16, le(out + 16) - 1);
        check(f.answer(&m, out) == McaIgnored && m.ids == McaIdsAsk, "the answer of the lost one");
        piano_mca_link(&m, 0);
        check(!piano_mca_next(&m, out) && m.ids == McaIdsUnasked, "no link, no question");
    }
}

/* A PD source whose list the firmware does not have: one line, and no other id is tried. */
static void noList()
{
    PianoMca m;
    start(&m);
    Source f;
    f.port.list = false;
    for (unsigned i = 1; i < PIANO_MCA_NO_LIST; ++i) f.cycle(&m);
    check(!(m.events & McaEvNoList) && piano_mca_has(&m, McaPdos) && !m.pdos, "no line yet");
    f.cycle(&m);
    check(m.events & McaEvNoList, "a line for a PD source without a list");
    for (const uint32_t id : f.asked) check(id != PIANO_MCA_PDOS + 1, "its neighbour is not asked");
    m.events = 0;
    for (unsigned i = 0; i < 300; ++i) f.cycle(&m);
    check(!m.events, "and only one");
    f.port.list = true;
    f.cycle(&m);
    check(m.pdos == 3 && !m.no_list, "its list comes late");
    f.port = kPorts[4];
    for (unsigned i = 0; i < 300; ++i) f.cycle(&m);
    check(!m.events, "a charger without PD has none to miss");
}

int main()
{
    numbering();
    noList();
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

    /* 2. os4.0.5: the OS3 ids, so everything matches os3's bytes. */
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
        piano_mca_init(&m, 0, 0);
        piano_mca_link(&m, 1);
        static uint8_t out[PIANO_MCA_REQUEST_BYTES];
        check(piano_mca_next(&m, out) && le(out + 12) == PIANO_MCA_BUS_VOLTAGE && m.ids == McaIdsUnasked, "a set with other ids is not asked");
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
