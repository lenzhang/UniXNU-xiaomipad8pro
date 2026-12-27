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
    for (auto c : {fixedOnly(), mixed(3000, 1600, 5000), mixed(900, 700, 3000), mixed(3000, 700, 3000)}) {
        Bench b(c, buck());
        CHECK(b.untilOn() && b.path() == PIANO_CHG_PATH_PD_9V);
        CHECK(b.link.in.fixed9_ma == c.fw[1][2] && b.link.in.pps9_ma == c.fw[2][2]);
        CHECK(b.link.in.contract_object == 2 && b.link.in.contract_ma == c.fixed9RdoMa);
        CHECK(b.icl == std::min(1600u, c.fixed9RdoMa) && b.fcc == std::min(3000u, 2 * b.icl));
        CHECK(b.raises == 1 && !b.count(PIANO_CHG_PPS));
    }

    auto c = mixed(900, 700, 3000);
    Bench b(c, buck(2));
    CHECK(!piano_charge_config_limit(&b.link.cfg, 1, 85, 79));
    b.overridePpsMa = 1500;
    CHECK(b.untilOn() && b.path() == PIANO_CHG_PATH_PPS_9V);
    CHECK(b.link.in.pps9_object == 3 && b.link.in.contract_object == 3);
    CHECK(b.icl == 1500 && b.fcc == 3000 && !b.wrote(PIANO_CHG_PD_FIXED, 9000));
    const auto start = b.writes.size();
    b.tick();
    CHECK(b.wrote(PIANO_CHG_PPS, piano_charge_pps_word(9000, 2500), start));
    CHECK(b.icl == 1500 && b.fcc == 3000);  // renewal alone grants nothing
    const auto renewed = b.writes.size();
    b.ch.fw[2][2] = 1750; // still covers the RDO, no longer covers the request
    b.ticks(2);
    CHECK(!b.count(PIANO_CHG_PPS, renewed) && b.wrote(PIANO_CHG_PD_FIXED, 5000, renewed));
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
    only.ch = mixed(900, 700, 3000);
    ++only.wakes;
    only.sleeping = false;
    only.tick();
    CHECK(only.link.plan.events & PIANO_CHG_EV_WAKE);
    CHECK(only.untilOn() && only.icl == 700 && !only.count(PIANO_CHG_PPS, beforeSleep));
}

static void aicl()
{
    Bench b(mixed(900, 700, 3000), buck());
    b.link.cfg.source_max = 1;
    b.link.syncPpsOption(b.m);
    b.hwAicl = 0;
    CHECK(b.untilOn());
    CHECK(b.icl <= 500 && b.wrote(PIANO_CHG_AICL_ENABLE, 1));
    const auto start = b.writes.size();
    b.hwAicl = 1;
    b.tick();
    CHECK(b.icl == 700 && !b.count(PIANO_CHG_RERUN_AICL, start));
    b.tick();
    CHECK(b.count(PIANO_CHG_RERUN_AICL, start) == 1);
    b.m.valid |= 1u << McaAiclStatus;
    b.m.value[McaAiclStatus] = 550;
    b.tick();
    CHECK(b.link.in.aicl_ma == 550 && b.icl == 700 && b.fcc == 1400);
    CHECK(b.count(PIANO_CHG_RERUN_AICL, start) == 1 && !b.count(PIANO_CHG_PPS));
}

int main()
{
    qcRows();
    pdSelection();
    aicl();
    // A wake can leave an already-high bus without a session owned by this policy.
    Bench high(qc(PIANO_CHG_T_HVDCP), buck());
    high.bus = 9000;
    high.port.rpBits = 0;
    high.tick();
    CHECK(high.icl == 1200 && !high.raises);
    high.bus = 5000;
    high.tick();
    CHECK(high.icl == 1500 && !high.raises);
    std::printf("QC buck: %u checks, %u failures\n", checks, failures);
    return failures != 0;
}
