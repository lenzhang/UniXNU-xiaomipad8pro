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
        r.tick(3999);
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
    r.y.done = 1;
    r.tick(100);
    CHECK(r.s.curve.done && !r.s.curve.ffc);
    r.stop(PIANO_CPS_EXIT_TAPER);
    CHECK(r.p.latched);
}

int main() {
    fullDuringRetry();
    std::printf("session-stock: %u checks, %u failures\n", checks, failures);
    return failures != 0;
}
