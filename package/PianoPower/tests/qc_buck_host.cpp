// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Synthetic Piano replies through the contract decoder, policy and MCA write checks.
#include <cstdio>

static unsigned checks, failures;
#define CHECK(x) do { ++checks; if (!(x)) { ++failures; std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x); } } while (0)
#include "ChargeBench.h"

using namespace pianopower;
using namespace pianopower::test;

static Options buck(unsigned hv = 1)
{
    Options o;
    o.hv = hv;
    o.installed = o.order = o.caps = o.qc = o.fvHot = o.stockTable = true;
    return o;
}

static void qcRows()
{
    for (int type : {PIANO_CHG_T_HVDCP, PIANO_CHG_T_HVDCP3, PIANO_CHG_T_HVDCP3_B, PIANO_CHG_T_HVDCP3P5}) {
        Bench b(qc(type), buck());
        b.link.cfg.source_max = 1;
        b.link.syncPpsOption(b.m);
        b.port.rpBits = 0;
        CHECK(b.untilOn());
        b.tick();
        CHECK(b.raises == 1 && b.path() == PIANO_CHG_PATH_QC_9V);
        CHECK(b.icl == (type == PIANO_CHG_T_HVDCP ? 1200u : 1600u));
        CHECK(b.fcc == (type == PIANO_CHG_T_HVDCP ? 2600u : 3600u));
        CHECK(!b.count(PIANO_MCA_QC_PULSE) && !b.count(PIANO_CHG_PPS));
        CHECK(!piano_charge_write_allowed(&b.link.cfg, PIANO_MCA_QC_PULSE, 1, 4));
        CHECK(!piano_mca_write_allowed_for(&b.m, PIANO_MCA_QC_PULSE, 1, 4));

        // Same cable, still at 9 V. The current type must govern both votes.
        b.ch.type = PIANO_CHG_T_HVDCP;
        b.tick();
        CHECK(b.icl == 1200 && b.fcc == 2600 && b.link.st.hv_ma == 1200);
        CHECK(b.raises == 1 && !b.count(PIANO_MCA_QC_PULSE));
        b.ch.type = type;
        b.tick();
        CHECK(b.icl == (type == PIANO_CHG_T_HVDCP ? 1200u : 1600u));
        CHECK(b.icl == b.link.st.hv_ma && b.raises == 1);
        b.sleeping = true;
        b.ticks(3);
        CHECK(b.wrote(PIANO_CHG_QC_VOLT, 5000) && b.bus == 5000);
        b.sleeping = false;
        ++b.wakes;
        b.tick();
        CHECK(b.link.plan.events & PIANO_CHG_EV_WAKE);
        CHECK(b.untilOn() && b.icl == b.link.st.hv_ma && b.raises == 2 && !b.count(PIANO_MCA_QC_PULSE));
    }
}

// The two 9 V capabilities overlap. Exercise both existing preferences with
// the same objects. The RDO is set by the simulated source, independently of
// the offered current. A label or the final PPS type cannot determine it.
static Charger mixed(unsigned fixedMa, unsigned rdoMa, unsigned ppsMa)
{
    Charger c = fixedOnly();
    c.type = PIANO_CHG_T_PPS;
    c.fw[1][2] = fixedMa;
    c.fixed9RdoMa = rdoMa;
    c.n = c.ppsObject = 3;
    c.fw[2][0] = 5000;
    c.fw[2][1] = 11000;
    c.fw[2][2] = ppsMa;
    return c;
}

static void pdSelection()
{
    // W-249 reports 9 V/3 A plus 5-11 V/5 A. The weak combinations
    // below are synthetic. The pump is idle for this buck decision.
    // Fixed 9 V is the mode's own object, unless the source is a PPS source whose range gives more than the 1600 mA the
    // firmware can ask of its fixed object (33.2).
    for (auto c : {fixedOnly(), mixed(3000, 1600, 1600), mixed(900, 700, 900), mixed(3000, 700, 1500)}) {
        Bench b(c, buck());
        CHECK(b.untilOn() && b.path() == PIANO_CHG_PATH_PD_9V);
        CHECK(b.link.in.fixed9_ma == c.fw[1][2] && b.link.in.pps9_ma == c.fw[2][2]);
        CHECK(b.link.in.contract_object == 2 && b.link.in.contract_ma == c.fixed9RdoMa);
        CHECK(b.icl == c.fixed9RdoMa && b.fcc == (b.icl > 1600 ? 4000u : std::min(3000u, 2 * b.icl)));
        CHECK(b.raises == 1 && !b.count(PIANO_CHG_PPS));
    }
    // The PPS object is asked for what it lists, 3000 at most, and drawn 200 below that above stock's 2500 row.
    struct Row {Charger c; unsigned ask, draw, fcc;};
    for (const Row &row : {Row{mixed(3000, 1600, 5000), 3000, 2800, 4000}, Row{mixed(3000, 1600, 3000), 3000, 2800, 4000},
                           Row{mixed(3000, 1600, 2600), 2600, 2500, 3500}, Row{mixed(900, 700, 2220), 2200, 2200, 3500},
                           Row{mixed(3000, 1600, 1700), 1700, 1700, 3400}}) {
        Bench b(row.c, buck());
        CHECK(b.untilOn() && b.path() == PIANO_CHG_PATH_PPS_9V && b.link.in.contract_object == 3);
        b.ticks(20);
        CHECK(b.icl == row.draw && b.fcc == row.fcc && b.link.in.contract_ma == row.ask && b.raises == 1);
        CHECK(!b.wrote(PIANO_CHG_PD_FIXED, 9000) && b.count(PIANO_CHG_PPS) >= 20);   // the keep-alive
        for (const auto &w : b.writes) if (w.property == PIANO_CHG_PPS) CHECK(w.value == piano_charge_pps_word(9000, row.ask));
    }
    // It refuses, or the source drops the PPS request: 5 V, then the fixed object at 1600.
    {
        Bench b(mixed(3000, 1600, 3000), buck());
        b.refuse.insert(key(PIANO_CHG_PPS, piano_charge_pps_word(9000, 3000)));
        b.ticks(40);
        CHECK(b.path() == PIANO_CHG_PATH_PD_9V && b.bus == 9000 && b.icl == 1600 && b.fcc == 3000 && b.enable);
        b.ticks(60);
        CHECK(b.path() == PIANO_CHG_PATH_PD_9V && b.icl == 1600);
    }

    auto c = mixed(900, 700, 3000);
    Bench b(c, buck(2));
    CHECK(!piano_charge_config_limit(&b.link.cfg, 1, 85, 79));
    b.overridePpsMa = 1750;
    CHECK(b.untilOn() && b.path() == PIANO_CHG_PATH_PPS_9V);
    CHECK(b.link.in.pps9_object == 3 && b.link.in.contract_object == 3);
    CHECK(b.icl == 1750 && b.fcc == 3500 && !b.wrote(PIANO_CHG_PD_FIXED, 9000));
    const auto start = b.writes.size();
    b.tick();
    CHECK(b.wrote(PIANO_CHG_PPS, piano_charge_pps_word(9000, 3000), start));
    CHECK(b.icl == 1750 && b.fcc == 3500);  // renewal alone grants nothing
    const auto renewed = b.writes.size();
    b.ch.fw[2][2] = 1800; // still covers the RDO, no longer covers the request
    b.ticks(2);
    CHECK(!b.wrote(PIANO_CHG_PPS, piano_charge_pps_word(9000, 3000), renewed) && b.wrote(PIANO_CHG_PD_FIXED, 5000, renewed));
    CHECK(b.bus == 5000 && b.link.st.hv != PIANO_CHG_HV_ON);

    // Losing the 9 V range entirely leaves only fixed 9 V.
    c.fw[2][1] = 8800;
    Bench narrow(c, buck(2));
    CHECK(narrow.untilOn() && narrow.link.in.pps9_ma == 0 && !narrow.count(PIANO_CHG_PPS));
    CHECK(narrow.icl == 700 && narrow.fcc == 1400);

    Bench only(ppsBank(), buck());
    only.ch.fw[1][2] = 1350;
    CHECK(only.untilOn() && only.wrote(PIANO_CHG_PPS, piano_charge_pps_word(9000, 1350)));
    CHECK(only.icl == 1350 && only.fcc == 2700);
    const auto beforeSleep = only.writes.size();
    only.sleeping = true;
    only.ticks(3);
    CHECK(only.bus == 5000 && only.wrote(PIANO_CHG_PD_FIXED, 5000, beforeSleep));
    only.ch = mixed(900, 700, 800);
    ++only.wakes;
    only.sleeping = false;
    only.tick();
    CHECK(only.link.plan.events & PIANO_CHG_EV_WAKE);
    CHECK(only.untilOn() && only.icl == 700 && !only.count(PIANO_CHG_PPS, beforeSleep));
}

// The pump takes the bus from the buck's 9 V and gives it back: alike from either object, without a word of the buck's meanwhile.
static void pumpHandover()
{
    for (unsigned ppsMa : {1500u, 5000u}) {
        Bench b(mixed(3000, 1600, ppsMa), buck());
        CHECK(b.untilOn());
        b.ticks(4);
        const int path = ppsMa > 1600 ? PIANO_CHG_PATH_PPS_9V : PIANO_CHG_PATH_PD_9V;
        CHECK(b.path() == path);
        auto start = b.writes.size();
        b.pumpOwns = true; b.cpOff = false; b.pumpIclMa = 100; b.pumpFccMa = 500; b.bus = 8900;
        for (unsigned i = 0; i < 30; ++i) b.tick(1000);
        CHECK(b.icl == 100 && !b.count(PIANO_CHG_PPS, start) && !b.count(PIANO_CHG_PD_FIXED, start) && !b.link.st.pps_buck_refused);
        start = b.writes.size();
        b.pumpOwns = false; b.cpOff = true; b.pumpIclMa = b.pumpFccMa = 0; b.bus = 5000; b.rdo = fixedRdo(1, 3000);
        for (unsigned i = 0; i < 30; ++i) b.tick(1000);
        CHECK(b.path() == path && b.bus == 9000 && b.icl == (ppsMa > 1600 ? 2800u : 1600u) && b.wrote(PIANO_CHG_PD_FIXED, 5000, start));
    }
}

static void aicl()
{
    Bench b(mixed(900, 700, 800), buck());
    b.link.cfg.source_max = 1;
    b.link.syncPpsOption(b.m);
    b.hwAicl = 0;
    CHECK(b.untilOn());
    // enabled ahead of the input vote, which does not wait for the read-back
    size_t enable = 0, vote = 0;
    for (size_t i = 0; i < b.writes.size(); ++i) {
        if (b.writes[i].property == PIANO_CHG_AICL_ENABLE) enable = i + 1;
        if (b.writes[i].property == PIANO_CHG_ICL && b.writes[i].value == 700) vote = i + 1;
    }
    CHECK(b.icl == 700 && enable && vote > enable);
    const auto start = b.writes.size();
    b.hwAicl = 1;
    b.tick();
    CHECK(b.icl == 700 && b.count(PIANO_CHG_RERUN_AICL, start) == 1);
    b.tick();
    CHECK(b.count(PIANO_CHG_RERUN_AICL, start) == 1);
    b.m.valid |= 1u << McaAiclStatus;
    b.m.value[McaAiclStatus] = 550;
    b.tick();
    CHECK(b.link.in.aicl_ma == 550 && b.icl == 700 && b.fcc == 1400);
    CHECK(b.count(PIANO_CHG_RERUN_AICL, start) == 1 && !b.count(PIANO_CHG_PPS));
}

// 33.2: more than 1600 mA from a fixed 9 V object. The firmware's request by voltage is 1600 mA; the current alone is asked once.
static void fixedMoreCurrent()
{
    auto source = [](unsigned ma) {Charger c = fixedOnly(); c.fw[1][2] = ma; c.fixed9RdoMa = std::min(1600u, ma); return c;};
    auto on = [](Bench &b) {
        CHECK(b.untilOn() && b.icl == std::min(1600u, b.ch.fw[1][2]) && !b.count(PIANO_CHG_PPS));
        b.ticks(6);
        CHECK(b.bus == 9000 || b.ch.sagsTo);
    };
    // up to what the source lists, and to 3000 mA; the battery current goes from stock's 3000 mA row to 4000
    for (unsigned ma : {1650u, 2000u, 2220u, 2500u, 3000u, 5000u}) {
        Bench b(source(ma), buck());
        on(b);
        const unsigned want = std::min(3000u, ma / 50 * 50);
        CHECK(b.icl == want && b.link.in.contract_ma == want && b.fcc == std::min(4000u, 2 * want) && b.enable);
        CHECK(b.count(PIANO_CHG_PPS) == 1 && b.wrote(PIANO_CHG_PPS, piano_charge_fixed_ma_word(want)) && b.raises == 1);
        // a warm skin: stock's lower input for the 9 V buck holds with the larger request too
        b.skin.virtual_milli_c = 44000;
        b.ticks(2);
        CHECK(b.icl <= 1800 && b.fcc <= 3600);
    }
    // nothing to ask for: the source has no more, or it is a PPS source (the firmware handles its word differently)
    for (unsigned ma : {900u, 1600u}) {Bench b(source(ma), buck()); on(b); CHECK(b.icl == ma && !b.count(PIANO_CHG_PPS));}
    {Bench b(mixed(3000, 1600, 1500), buck()); on(b); CHECK(b.icl == 1600 && !b.count(PIANO_CHG_PPS));}
    // the source or the firmware does not follow, or refuses the word: 1600 mA stays, and it is not asked again on this attach
    for (bool refused : {false, true}) {
        Charger c = source(3000);
        c.moreCurrent = false;
        Bench b(c, buck());
        if (refused) b.refuse.insert(key(PIANO_CHG_PPS, piano_charge_fixed_ma_word(3000)));
        on(b);
        b.ticks(60);
        CHECK(b.bus == 9000 && b.icl == 1600 && b.fcc == 3000 && b.count(PIANO_CHG_PPS) == 1 && b.raises == 1 && b.enable);
        // a replug asks again
        b.connected = false; b.port.attached = b.port.sourceSeen = false; b.ch.type = 0; b.bus = 0; b.ch.pd = false;
        b.ticks(4);
        b.connected = true; b.port.attached = b.port.sourceSeen = true; b.ch = source(3000); b.bus = 5000; b.rdo = fixedRdo(1, 3000);
        b.refuse.clear();
        b.ticks(2);
        CHECK(b.untilOn());
        b.ticks(6);
        CHECK(b.count(PIANO_CHG_PPS) == 2 && b.icl == 3000);
    }
    // a source that cannot hold what it lists: 5 V, then 500 mA less each time; after 8 minutes the whole current is tried again
    for (unsigned holds : {2500u, 2000u, 1600u}) {
        Charger c = source(3000);
        c.sagsTo = 7000; c.sagsAbove = holds;
        Bench b(c, buck());
        on(b);
        CHECK(b.wrote(PIANO_CHG_PD_FIXED, 5000));
        b.ticks(60);
        CHECK(b.link.st.hv == PIANO_CHG_HV_ON && b.bus == 9000 && b.icl == holds && b.enable);
        const auto start = b.writes.size();
        b.ticks(100);   // 8 minutes and a little: the cut has run out
        CHECK(b.wrote(PIANO_CHG_PPS, piano_charge_fixed_ma_word(3000), start) && b.count(PIANO_CHG_PPS, start) <= 4);
        b.ch.sagsTo = 0;
        b.ticks(200);
        CHECK(b.bus == 9000 && b.icl == 3000);   // the source carries it now
    }
    // the same with a PPS source, whose requests name the lower current
    {
        Charger c = mixed(3000, 1600, 3000);
        c.sagsTo = 7000; c.sagsAbove = 2500;
        Bench b(c, buck());
        CHECK(b.untilOn());
        b.ticks(60);
        CHECK(b.path() == PIANO_CHG_PATH_PPS_9V && b.bus == 9000 && b.link.in.contract_ma == 2300 && b.icl == 2300);
        b.ch.sagsTo = 0;
        const auto raises = b.raises;
        // renewed in place, without a way through 5 V; the input goes down for the change of request and up again
        for (unsigned i = 0; i < 550; ++i) b.tick(1000);
        CHECK(b.path() == PIANO_CHG_PATH_PPS_9V && b.link.in.contract_ma == 3000 && b.icl == 2800 && b.raises == raises);
    }
    // the codec's own bounds
    {
        Bench b(source(3000), buck());
        on(b);
        auto allowed = [&](uint32_t ma) {return piano_mca_write_allowed_for(&b.m, PIANO_MCA_PPS, piano_charge_fixed_ma_word(ma), 4) &&
                                                piano_charge_write_allowed(&b.link.cfg, PIANO_CHG_PPS, piano_charge_fixed_ma_word(ma), 4);};
        CHECK(allowed(1650) && allowed(3000) && !allowed(1600) && !allowed(3050) && !allowed(0));
        b.m.value[McaVerify] = 1; CHECK(!allowed(2500)); b.m.value[McaVerify] = 0;
        for (int type : {0, int(PIANO_CHG_T_PPS), 12}) {b.m.value[McaType] = type; CHECK(!allowed(2500));}
        b.m.value[McaType] = PIANO_CHG_T_PD; CHECK(allowed(2500));
        b.m.hv_allowed = 0; CHECK(!allowed(2500));
    }
}

// REVIEW-p4-qc-1227 (HOLD on 1395597da). A session negotiated as QC2 takes 1600 mA once the type reads 3.0, and must come back
// to its own 1200 mA row when the type does: through a pause, and through refused writes.
static Bench reclassified()
{
    Bench b(qc(PIANO_CHG_T_HVDCP), buck());
    b.link.cfg.source_max = 1;
    b.link.syncPpsOption(b.m);
    b.port.rpBits = 0;
    CHECK(b.untilOn());
    b.tick();
    b.ch.type = PIANO_CHG_T_HVDCP3;
    b.ticks(2);
    CHECK(b.icl == 1600 && b.link.st.icl_set == 1600 && b.bus == 9000);
    return b;
}

static void qcPause()
{
    Bench b = reclassified();
    b.link.cfg.pause = 1;
    b.tick();
    CHECK(!b.enable && b.icl == 1600 && b.bus == 9000);   // the stop alone: the 3.0 row still holds
    b.ch.type = PIANO_CHG_T_HVDCP;
    const auto paused = b.writes.size();
    b.tick();
    CHECK(b.icl == 1200 && b.link.plan.icl_ma == 1200 && !b.enable && b.bus == 9000);
    b.ch.type = PIANO_CHG_T_HVDCP3;
    b.ticks(3);
    CHECK(b.icl == 1200 && b.count(PIANO_CHG_ICL, paused) == 1);   // a paused vote never goes up
    b.link.cfg.pause = 0;
    b.ticks(3);
    CHECK(b.enable == 1 && b.icl == 1600);

    // The stop goes first, and a tighter retained limit stays.
    Bench both = reclassified();
    both.ch.type = PIANO_CHG_T_HVDCP;
    both.link.cfg.pause = 1;
    const auto at = both.writes.size();
    both.tick();
    CHECK(both.writes[at].property == PIANO_CHG_ENABLE && !both.enable && both.icl == 1200);
    Bench tight = reclassified();
    tight.link.st.icl_set = tight.icl = 500;
    tight.link.cfg.pause = 1;
    tight.ch.type = PIANO_CHG_T_HVDCP;
    const auto low = tight.writes.size();
    tight.ticks(2);
    CHECK(tight.icl == 500 && !tight.count(PIANO_CHG_ICL, low));

    // The higher vote is still on its way when the pause and the type arrive: one write in flight, then the reduction.
    Bench late = reclassified();
    late.link.st.icl_set = 1200;
    late.link.st.want[PIANO_CHG_S_ICL] = 1600;
    late.link.st.pending |= 1u << PIANO_CHG_S_ICL;
    late.link.st.pending_ms[PIANO_CHG_S_ICL] = late.now + 5000;
    late.link.cfg.pause = 1;
    late.ch.type = PIANO_CHG_T_HVDCP;
    const auto flight = late.writes.size();
    late.tick();
    CHECK(!late.count(PIANO_CHG_ICL, flight) && late.link.plan.icl_ma == 1200);
    piano_charge_ack(&late.link.st, PIANO_CHG_ICL, 1600, 0);
    late.tick();
    CHECK(late.icl == 1200 && late.link.st.icl_set == 1200);
}

static void qcRefusedReduction()
{
    for (const bool paused : {false, true}) {
        Bench b = reclassified();
        b.link.cfg.pause = paused;
        b.tick();
        b.refuse.insert(key(PIANO_CHG_ICL, 1200));
        b.ch.type = PIANO_CHG_T_HVDCP;
        const auto from = b.writes.size();
        b.ticks(3);
        CHECK(b.count(PIANO_CHG_ICL, from) == 3 && b.icl == 1600);
        b.ticks(5);                                       // 25 s: spaced, not a write every pass
        CHECK(b.count(PIANO_CHG_ICL, from) == 3);
        b.refuse.clear();
        b.ticks(12);
        CHECK(b.icl == 1200 && b.link.st.icl_set == 1200 && !b.link.st.icl_retry_ms);
        CHECK(b.count(PIANO_CHG_ICL, from) == 4 && b.bus == 9000);
    }
    // The battery current has the same rule.
    Bench f = reclassified();
    f.refuse.insert(key(PIANO_CHG_FCC, 2600));
    f.ch.type = PIANO_CHG_T_HVDCP;
    f.ticks(4);
    CHECK(f.fcc == 3600);
    f.refuse.clear();
    f.ticks(14);
    CHECK(f.fcc == 2600 && f.icl == 1200);
}

int main()
{
    qcPause();
    qcRefusedReduction();
    qcRows();
    pdSelection();
    pumpHandover();
    aicl();
    fixedMoreCurrent();
    // A wake can leave an already-high bus without a session owned by this policy.
    Bench high(qc(PIANO_CHG_T_HVDCP), buck());
    high.bus = 9000;
    high.port.rpBits = 0;
    high.tick();
    CHECK(high.icl == 1200 && !high.raises);
    high.bus = 5000;
    high.tick();
    CHECK(high.icl <= 1600 && high.raises == 1);   // at 5 V: 9 V is asked for at once, behind the barrier
    std::printf("QC buck: %u checks, %u failures\n", checks, failures);
    return failures != 0;
}
