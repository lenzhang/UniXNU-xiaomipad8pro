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

int main()
{
    qcRows();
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
