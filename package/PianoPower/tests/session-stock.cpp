// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Synthetic Piano pump traces. Only the policy runs, with explicit bus and gauge samples.
#include "ChargePumpSession.h"
#include <cstdio>
#include <initializer_list>

static unsigned checks, failures;
#define CHECK(expr) do { ++checks; if (!(expr)) { ++failures; \
    std::fprintf(stderr, "line %d: %s\n", __LINE__, #expr); } } while (0)

struct Pump {
    PianoCpSys y{};
    piano_cp_in d{};
    PianoCpState s{};
    PianoCpPlan p{};

    explicit Pump(bool verified = true) {
        piano_cp_init(&s);
        y.attached = y.physical_sink = y.awake = y.attach_seq = y.service_generation = 1;
        y.bus_valid = y.contract_valid = y.mca_ready = y.mca_entry = y.verify_idle = 1;
        y.src_kind = PIANO_CPS_SRC_PPS;
        y.apdo_min_mv = 5000;
        y.apdo_max_mv = 11000;
        y.apdo_ma = verified ? 6000 : 5000;
        y.pd_authenticated = d.mipps_verified = verified;
        y.pd_auth_unavailable = !verified;
        y.gauges_valid = y.cells_valid = y.pack_temps_valid = y.ffc_eligible = 1;
        y.soc_high_pct = y.soc_pct = 40;
        y.t_cool_dc = y.pack_dc[0] = 250;
        y.t_warm_dc = y.pack_dc[1] = 260;
        y.conn_valid = y.skin_valid = 1;
        y.t_conn_dc = y.t_skin_dc = 300;
        cells(4100, 3000);
        y.buck_readback = y.buck_ibus_valid = 1;
        y.buck_fcc_set_ma = 500;
        y.vbus_mv = 5000;
        d.present = d.ctrl2_valid = d.stat_valid = d.mipps_done = 1;
        tick(1);
    }

    void cells(int high, int total) {
        y.vbat_max_mv = high;
        y.vbat_min_mv = high - 5;
        y.ibat_a_ma = total / 2;
        y.ibat_b_ma = total - y.ibat_a_ma;
    }

    void tick(unsigned ms) {
        y.now_ms += ms;
        d.now_ms = y.now_ms;
        piano_cp_decide(&y, &d, &s, &p);
        CHECK(!p.handback || (d.stop_proven && !d.switching));
        if (p.out.req_valid & PIANO_CP_REQ_PPS) {
            CHECK(p.out.pps_ma <= (d.mipps_verified ? (d.post_start_verified ? 6000u : 5000u) : 4100u));
            y.pps_taken_word = p.pps_word;
            y.pps_ack_ms = y.pps_bus_ms = y.now_ms;
            d.adc.vbus_mv = y.vbus_mv = int(p.out.pps_mv);
        }
        if ((p.out.req_valid & PIANO_CP_REQ_BUCK) && !y.buck_pending) {
            y.buck_icl_set_ma = p.out.buck_icl_ma;
            y.buck_fcc_set_ma = p.out.buck_fcc_ma;
        }
    }

    void open() {
        tick(3000);
        CHECK(p.state == PIANO_CPS_BUCK_HOLD && !p.out.buck_icl_ma);
        tick(100);
        tick(100);
        CHECK(p.pps_word && p.out.pps_ma == (d.mipps_verified ? 5000u : 4100u));
        tick(100);
        tick(100);
        CHECK(p.out.action == PIANO_CP_ACT_START);
        d.post_start_verified = d.mipps_verified;
        d.switching = 1;
        d.stop_proven = 0;
        d.adc.valid = (1u << PIANO_CP_ADC_IBUS) | (1u << PIANO_CP_ADC_VBUS) | (1u << PIANO_CP_ADC_TDIE);
        d.adc.ibus_ma = 800;
        d.adc.tdie_dc = 450;
        tick(100);
        tick(300);
        CHECK(p.state == PIANO_CPS_CC);
    }

    void stop(int reason) {
        CHECK(p.state == PIANO_CPS_STOPPING && p.exit_reason == reason && p.out.action == PIANO_CP_ACT_STOP);
        d.switching = 0;
        tick(PIANO_CP_GUARD_MS);
        CHECK(p.owns_volt && !p.handback);
        d.stop_proven = 1;
        tick(1);
        CHECK(p.handback && !p.owns_volt);
        y.pps_taken_word = y.pps_ack_ms = y.pps_bus_ms = 0;
        y.vbus_mv = 5000;
    }
};

// The selector consumes "done" even when no target is needed during a stop
// or retry. A missing gauge by itself must preserve FFC on this attachment.
static void fullDuringRetry() {
    for (bool full : {false, true}) {
        Pump r;
        r.open();
        CHECK(r.s.curve.ffc);
        r.y.cells_valid = 0;
        r.tick(100);
        r.stop(PIANO_CPS_EXIT_GAUGE);
        CHECK(!r.s.total_errors && !r.s.chip_errors && r.s.curve.ffc);
        r.y.cells_valid = 1;
        r.y.soc_pct = r.y.soc_high_pct = 99;
        r.y.done = full;
        r.tick(1000);
        CHECK(r.s.curve.done == full && r.s.curve.ffc != full);
        r.y.done = 0;
        r.y.soc_pct = r.y.soc_high_pct = 89;
        r.cells(4300, 3000);
        const uint64_t due = r.s.route.next_ms;   // 30 s after it last carried
        CHECK(due > r.y.now_ms + 25000 && due <= r.y.now_ms + 30000);
        r.tick(unsigned(due - r.y.now_ms) - 1);
        CHECK(r.s.gate == PIANO_CPS_GATE_RETRY);
        r.tick(1);
        CHECK(r.p.state == PIANO_CPS_BUCK_HOLD);
        CHECK(r.s.curve.profile == (full ? PIANO_CHG_CP_NORMAL : PIANO_CHG_CP_FFC));
        ++r.y.attach_seq;
        r.tick(100);
        r.tick(100);
        CHECK(r.p.state == PIANO_CPS_BUCK_HOLD && !r.s.curve.done && r.s.curve.ffc);
    }
    Pump r;
    r.open();
    // During pump ownership a paused buck reporting status 5 is
    // insufficient. Both full flags still terminate the session.
    PianoChargeConfig cfg{};
    PianoChargeState buck{};
    PianoChargeInput in{};
    PianoCpSys sys{};
    in.valid = PIANO_CHG_IN_STATUS;
    in.chgr_status = 5;
    in.cp_buck_owned = 1;
    piano_charge_cp_sys(&cfg, &in, &buck, &sys);
    r.y.done = sys.done;
    r.tick(100);
    CHECK(r.p.state == PIANO_CPS_CC && r.s.curve.ffc);
    in.both_full = 1;
    piano_charge_cp_sys(&cfg, &in, &buck, &sys);
    r.y.done = sys.done;
    r.tick(100);
    CHECK(r.s.curve.done && !r.s.curve.ffc);
    r.stop(PIANO_CPS_EXIT_TAPER);
    CHECK(!r.p.latched && r.s.route.tail && r.s.state == PIANO_CPS_IDLE);
}

static void entryAndHealth() {
    Pump r;
    r.y.soc_entry_max = 77; // 80/75 configuration from piano_charge_cp_sys
    r.y.soc_high_pct = r.y.soc_pct = 78;
    r.tick(3000);
    CHECK(r.s.gate == PIANO_CPS_GATE_SOC);
    r.y.soc_high_pct = r.y.soc_pct = 76;
    r.open();
    r.y.soc_high_pct = r.y.soc_pct = 79;
    r.tick(700);
    CHECK(r.p.state == PIANO_CPS_CC);
    r.y.soc_high_pct = 80;
    r.y.health_hold = 1;
    r.tick(100);
    r.stop(PIANO_CPS_EXIT_HEALTH);
    CHECK(!r.p.latched && !r.s.curve.done);

    Pump high;
    high.y.soc_high_pct = high.y.soc_pct = 92;
    high.tick(3000);
    CHECK(high.s.gate == PIANO_CPS_GATE_SOC);
    high.y.soc_pct = piano_charge_weighted_soc(92, 88, 4000, 6000);
    CHECK(high.y.soc_pct == 90);
    high.open();
    high.y.soc_pct = 92;
    high.tick(700);
    CHECK(high.p.state == PIANO_CPS_CC);
}

// The 42% Android snapshot is aggregate only. Replay the two profile
// hypotheses with identical synthetic cell and bus inputs. The per-gauge
// dual_iterm values label the hypotheses, never drive the session.
static void splitAndCrossing() {
    for (unsigned iterm : {226u, 1175u}) {
        const bool fast = iterm == 1175;
        Pump r(false);
        r.y.ffc_eligible = fast;
        r.cells(4100, 3000);
        r.open();
        CHECK(r.s.initial_ibus_ma == 3400 && r.s.curve.ffc == fast);
        r.d.adc.ibus_ma = 2200;
        r.tick(700);
        CHECK(r.p.ibat_target_ma == 8000 && r.p.ibus_target_ma == 3400);
        CHECK(r.p.out.buck_icl_ma == (fast ? 500u : 0u));
        // At nominal 2:1 the no-share branch has room for only 6800.
        // Compare a ceiling with the snapshot, never infer the actual split.
        if (!fast) CHECK(2 * r.p.ibus_target_ma < 7529);
        if (fast) {
            r.y.buck_ibus_ma = 500;
            r.tick(700); // exactly 2700 combined
            CHECK(r.p.out.buck_icl_ma == 500 && r.p.out.buck_fcc_ma == 1000);
            r.d.adc.ibus_ma = 2401;
            r.tick(700); // wait for room for the new ICL
            CHECK(r.p.out.buck_icl_ma == 500 && r.p.ibus_target_ma == 2400);
            r.d.adc.ibus_ma = 2201;
            r.y.buck_pending = 1;
            r.tick(700);
            CHECK(r.p.out.buck_icl_ma == 500);
            r.y.buck_pending = 0;
            r.tick(700);
            CHECK(r.p.out.buck_icl_ma == 1500 && r.p.out.buck_fcc_ma == 2000);
            CHECK(r.p.ibus_target_ma == 2400); // reserve 1500 before readback
            r.y.buck_ibus_ma = 900;
            r.tick(700);
            CHECK(r.p.ibus_target_ma == 3000); // measured draw, also (8000 - 2000) / 2
            CHECK(2 * r.p.ibus_target_ma + r.p.out.buck_fcc_ma >= 7529);
        }
        r.y.soc_pct = r.y.soc_high_pct = 42;
        for (int mv : {4114, 4142, 4144, 4149, 4150}) {
            r.cells(mv, 7529);
            r.tick(700);
            CHECK(r.s.state == PIANO_CPS_CC && r.p.ibat_target_ma == 8000);
            CHECK(r.s.curve.stage == (fast && mv >= 4144));
        }
        r.cells(4150, 7231);
        r.tick(700);
        CHECK(r.p.ibat_target_ma == 8000);
        r.cells(4150, 7230);
        r.tick(700);
        CHECK(r.s.curve.stage == 1 && r.p.ibat_target_ma == (fast ? 8000u : 7230u));
        std::printf("CN 40%% model, dual_iterm hypothesis %u: ICL %u, 4150/7230 target %u\n",
                    iterm, r.p.out.buck_icl_ma, r.p.ibat_target_ma);
    }
    for (bool verified : {false, true}) {
        Pump r(verified);
        r.y.soc_pct = r.y.soc_high_pct = 70;
        r.cells(4299, verified ? 9041 : 7500);
        r.open();
        if (verified) {
            r.cells(4300, 9041);
            r.tick(700);
            CHECK(r.s.curve.stage == 1 && r.p.ibat_target_ma == 10650u);
        }
        r.cells(4300, verified ? 9040 : 7500);
        r.tick(700);
        CHECK(r.s.curve.stage == 2 && r.p.ibat_target_ma == (verified ? 9040u : 8000u));
        r.cells(4390, 7500);
        r.tick(700);
        CHECK(r.s.curve.stage == 2 && r.p.state == PIANO_CPS_CC);
        r.cells(4480, 7230);
        r.tick(100);
        CHECK(r.s.parallel_done && !r.p.out.buck_icl_ma);
        r.cells(4475, 7230);
        r.tick(700);
        CHECK(r.s.curve.stage == 3 && !r.p.out.buck_icl_ma);
    }
}

static void scenes() {
    // Two possible halves of a normal-scene target at matched skin.
    // No screen-to-column assignment is established by the capture.
    struct Scene {unsigned packed, high, low;};
    for (auto row : {Scene{200, 9000, 12400}, Scene{301, 8000, 10500}, Scene{808, 4400, 4400}}) {
        CHECK(piano_cp_wired_limit(row.packed / 100) == row.high);
        CHECK(piano_cp_wired_limit(row.packed % 100) == row.low);
        std::printf("scene candidates %u: high %u low %u mA (12400 means no vote)\n",
                    row.packed, row.high, row.low);
    }
    Pump r;
    r.open();
    struct Sample {int dc; unsigned target;};
    for (auto sample : {Sample{350, 10500}, Sample{360, 10500}, Sample{390, 4400},
                        Sample{-1, 4400}, Sample{371, 4400}, Sample{370, 9000}, Sample{320, 12000}}) {
        r.y.skin_valid = sample.dc >= 0;
        r.y.t_skin_dc = sample.dc;
        r.tick(700);
        CHECK(r.p.state == PIANO_CPS_CC && r.p.ibat_target_ma == sample.target);
    }
}

static void mixedAndTaper() {
    Pump mixed;
    mixed.y.t_cool_dc = mixed.y.pack_dc[0] = 120;
    mixed.cells(4459, 4000);
    mixed.y.ibat_a_ma = 3000;
    mixed.y.ibat_b_ma = 1000;
    mixed.open();
    mixed.tick(700);
    CHECK(!mixed.s.cold_fv && mixed.p.state == PIANO_CPS_CV);
    mixed.tick(500);
    CHECK(mixed.p.ibat_target_ma == 3013 && !mixed.s.taper_polls);
    mixed.cells(4460, 2999); // mixed CV 4473 - 13, not the all-cold 4493 - 13
    mixed.tick(500);
    CHECK(mixed.p.ibat_target_ma == 4320 && mixed.s.taper_polls == 1);

    for (int warm : {344, 350}) {
        Pump r;
        r.y.soc_pct = r.y.soc_high_pct = 89;
        r.y.t_cool_dc = r.y.pack_dc[0] = 344;
        r.y.t_warm_dc = r.y.pack_dc[1] = warm;
        r.cells(4527, 4000);
        r.open();
        r.tick(700);
        CHECK(r.p.state == PIANO_CPS_CV && r.s.curve.stage == 3);
        const int cutoff = warm == 350 ? 3500 : 3000;
        for (int total : {cutoff - 1, cutoff, cutoff - 1, -1}) {
            r.cells(4527, total);
            r.tick(500);
            CHECK(r.s.taper_polls == (total == cutoff - 1));
        }
        r.cells(4527, cutoff - 1);
        for (int i = 1; i <= 3; ++i) {
            r.tick(500);
            CHECK(r.s.taper_polls == i && r.p.state == PIANO_CPS_CV);
        }
        r.tick(500);
        r.stop(PIANO_CPS_EXIT_TAPER);
        CHECK(!r.p.latched && r.s.route.tail && !r.s.chip_errors);
    }
}

int main() {
    fullDuringRetry();
    entryAndHealth();
    splitAndCrossing();
    scenes();
    mixedAndTaper();
    std::printf("session-stock: %u checks, %u failures\n", checks, failures);
    return failures != 0;
}
