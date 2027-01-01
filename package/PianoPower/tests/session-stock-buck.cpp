// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Host only. Exercise the real charge link with synthetic gauges and MCA fields.
#include "ChargePumpSession.h"
#include <cstdio>

static unsigned checks, failures;
#define CHECK(expr) do { ++checks; if (!(expr)) { ++failures; \
    std::fprintf(stderr, "line %d: %s\n", __LINE__, #expr); } } while (0)

#include "ChargeBench.h"
using namespace pianopower;
using namespace pianopower::test;

struct Buck : Bench {
    PianoCpSys sys{};
    Buck() : Bench(qc(PIANO_CHG_T_FLOAT), {.caps = true, .installed = true, .stockTable = true}) {
        link.cfg.source_max = 1;
        link.cfg.kick = 1;
        packs[0].fullMah = 4000;
        packs[1].fullMah = 6000;
        for (auto &g : packs) g.remainingMah = g.fullMah * 4 / 10;
        field(McaStatus, 3);
        field(McaUsbType, 1);
    }
    void field(unsigned id, int value) {
        m.valid |= 1u << id;
        m.value[id] = value;
    }
    void sample(unsigned ms = 1000) {
        now += ms;
        ++board.rounds;
        decide();
        piano_charge_cp_sys(&link.cfg, &link.in, &link.st, &sys);
        CHECK(!count(PIANO_MCA_TERM_CURRENT));
    }
};

static void fullAndRecharge() {
    for (bool flags : {false, true}) {
        Buck b;
        auto &a = b.packs[0], &c = b.packs[1];
        a.socPct = c.socPct = 100;
        a.remainingMah = 4000;
        c.remainingMah = 5950;
        a.status = kGaugeFc;
        c.status = 0xffff;
        b.sample();
        CHECK(!b.link.in.both_full && !b.sys.done && b.enable);
        c.status = 0;
        b.sample();
        CHECK(!b.link.in.both_full && !b.sys.done && b.enable);
        if (flags) c.status = kGaugeFc;
        else b.field(McaStatus, 5);
        b.sample();
        CHECK(b.link.in.both_full == flags && b.sys.done && b.link.st.charging_done);
        CHECK(!b.enable && !b.link.st.recover_5v && b.link.plan.why_off == PIANO_CHG_OFF_FULL);

        // Release the instantaneous indicators. Raw remaining/full must
        // still decide, even when the displayed percentages disagree.
        a.status = c.status = 0;
        b.field(McaStatus, 3);
        a.socPct = c.socPct = 96;
        c.remainingMah = 5901;
        b.sample();
        CHECK(b.link.in.raw_soc_bp == 9901 && !b.enable && b.sys.done);
        c.fullMah = 0;
        c.remainingMah = 5900;
        b.sample();
        CHECK(!(b.link.in.valid & PIANO_CHG_IN_RAW_SOC) && !b.enable && b.sys.done);
        c.fullMah = 6000;
        a.socPct = c.socPct = 99;
        a.voltageMv = 4481;
        b.sample();
        CHECK(b.link.in.raw_soc_bp == 9900 && b.link.st.recharged && !b.sys.done);
        CHECK(b.link.st.cell_hold && !b.enable && b.sys.safety_stop);
        a.voltageMv = 4461;
        b.sample();
        CHECK(!b.enable);
        a.voltageMv = 4460;
        b.sample();
        CHECK(b.enable && !b.link.st.cell_hold);
        b.sample();
        CHECK(b.enable && b.count(PIANO_CHG_ENABLE) == 2);
    }
}

static void idleRecovery() {
    for (int status : {6, 7}) {
        Buck b;
        b.sample();
        b.field(McaStatus, status);
        b.field(McaInputSuspend, 1);
        b.sample();
        CHECK(b.enable && !b.link.st.recover_5v);
        b.field(McaInputSuspend, 0);
        // the reading from before a plug or an enable is no stuck charger: idle counts after 10 s of it
        for (int i = 0; i < 10; ++i) {
            b.sample();
            CHECK(b.enable && !b.link.st.recover_5v);
        }
        b.field(McaStatus, 3);
        b.sample();
        b.field(McaStatus, status);
        for (int i = 0; i < 10; ++i) {
            b.sample();
            CHECK(b.enable && !b.link.st.recover_5v);
        }
        b.sample();
        CHECK(!b.enable && b.link.st.recover_5v && !b.sys.done);
        b.sample(5000);
        CHECK(b.enable && b.count(PIANO_CHG_ENABLE) == 2);
        b.field(McaStatus, 8);
        b.sample();
        CHECK(!b.link.st.recover_5v && b.enable);
    }
}

static void healthAndCycles() {
    // H4-13 contains raw aging pairs. No measured winner links the
    // callbacks to a current or voltage vote. Compare the actual plans.
    Buck young, aged;
    for (auto &g : young.packs) g.cycles = 141;
    for (int cycles : {799, 800, 801}) {
        for (auto &g : aged.packs) g.cycles = cycles;
        young.sample();
        aged.sample();
        CHECK(young.fv == aged.fv && young.fcc == aged.fcc && young.icl == aged.icl);
    }
    CHECK(!piano_charge_config_limit(&aged.link.cfg, 1, 80, 75));
    struct Step {int soc; bool held;};
    for (auto step : {Step{76, false}, Step{78, false}, Step{80, true},
                      Step{79, true}, Step{76, true}, Step{75, false}}) {
        for (auto b : {&young, &aged}) {
            b->packs[0].socPct = step.soc - 1;
            b->packs[1].socPct = step.soc;
            b->sample();
        }
        CHECK(young.enable && !young.sys.health_hold);
        CHECK(aged.sys.health_hold == step.held && aged.enable != step.held);
    }
    CHECK(aged.enable && aged.count(PIANO_CHG_ENABLE) == 2);
}

static void coldFloat() {
    Buck b;
    auto temp = [&](int warm) {
        b.packs[0].tempDeciC = 120;
        b.packs[1].tempDeciC = warm;
        b.board.milli_c[PIANO_BOARD_TEMP_BATTERY] = 16000;
        b.sample();
    };
    temp(180);
    CHECK(!b.link.st.cold_float && b.fv == 4480);
    temp(170);
    CHECK(!b.link.st.cold_float && b.link.in.fv_raw == 5360);
    temp(160);
    CHECK(b.link.st.cold_float && b.wrote(PIANO_CHG_FV, 4500));
    const auto after = b.writes.size();
    temp(170);
    CHECK(b.link.in.fv_raw == 5400 && b.fv == 4500 && !b.count(PIANO_CHG_FV, after));
    CHECK(!b.wrote(PIANO_CHG_FV, 5400));
    temp(180);
    CHECK(!b.link.st.cold_float && b.wrote(PIANO_CHG_FV, 4480, after));
}

static void interruptedContact() {
    Buck b;
    b.sample();
    b.board.milli_c[PIANO_BOARD_TEMP_CONNECTOR2] = 35000;
    b.sample();
    CHECK(b.link.st.contact_trip && b.sys.safety_stop && !b.enable);
    b.board.valid &= ~(1u << PIANO_BOARD_TEMP_CONNECTOR2);
    b.sample();
    CHECK(b.link.st.contact_trip && !b.enable);
    b.board.valid |= 1u << PIANO_BOARD_TEMP_CONNECTOR2;
    b.sample();
    CHECK(b.link.st.contact_trip && !b.enable);
    b.sample();
    CHECK(!b.link.st.contact_trip && b.enable);
    // Only a policy decision and modeled acknowledgement. No MOS or
    // post-disconnect VBUS evidence is available on this interface.
}

int main() {
    fullAndRecharge();
    idleRecovery();
    healthAndCycles();
    coldFloat();
    interruptedContact();
    std::printf("session-stock-buck: %u checks, %u failures\n", checks, failures);
    return failures != 0;
}
