// SPDX-License-Identifier: BSD-2-Clause-Patent
// G3 (c17.5 charging coexistence, ANALYSIS.md §4/P7): the daily charging stack (the pump, MiPPS,
// the 80/75 health hold) around a reverse-VBUS source loan. The pump session stands down with the clean
// PIANO_CPS_EXIT_LOAN (never a fault strike, never a latch, no fault-retry delay), refuses to restart while the loan
// is live, and re-arms on its own once the loan is gone — with the 80% hold intact throughout.
//   c++ -std=c++20 -Wall -Wextra -Werror -I.. loan_settle_host.cpp ChargePumpSession.o -o loan_settle_host
#include "ChargePumpSession.h"
#include <algorithm>
#include <cstdio>
#include <cstring>

static unsigned checks, failures;
#define CHECK(x, ...) do { ++checks; if (!(x)) { ++failures; std::printf("FAIL line %u: %s\n", __LINE__, #x); } } while (0)

// The worker + pump + source model (the shape of cp_session_host.cpp's Bench, pared down to the loan cycle).
struct Bench {
  PianoCpSys y{};
  piano_cp_in d{};
  PianoCpState s{};
  PianoCpPlan p{};
  uint64_t now = 1000000;
  uint32_t lastReqMv = 0;

  Bench() {
    piano_cp_init(&s);
    healthy();
  }
  void healthy() {
    std::memset(&y, 0, sizeof y);
    y.attach_seq = 1; y.attached = 1; y.awake = 1;
    y.src_kind = PIANO_CPS_SRC_PPS; y.apdo_min_mv = 3300; y.apdo_max_mv = 11000; y.apdo_ma = 5000;
    y.contract_valid = 1; y.mca_ready = y.mca_entry = y.verify_idle = y.pd_authenticated = 1;
    y.bus_valid = 1; y.vbus_mv = 9000; y.ibus_ma = 1500;
    y.buck_icl_set_ma = 1600; y.buck_fcc_set_ma = 3000;
    y.gauges_valid = 1; y.cells_valid = 1; y.soc_pct = 40;
    y.vbat_max_mv = 3900; y.vbat_min_mv = 3890; y.ibat_a_ma = 600; y.ibat_b_ma = 600;
    y.t_cool_dc = 250; y.t_warm_dc = 260; y.conn_valid = 1; y.t_conn_dc = 300;
    std::memset(&d, 0, sizeof d);
    d.present = 1; d.mipps_done = 1; d.mipps_verified = 1;
    d.source_budget_ma = 5000; d.ctrl2_valid = 1; d.stat_valid = 1;   // the pump's registers read back
  }
  // the pump carries ~7 mA per mV above 2 x VBAT + 280 mV on the bus
  void model() {
    if (d.switching) {
      const int32_t bus = lastReqMv ? (int32_t)lastReqMv - 60 : y.vbus_mv;
      int32_t ibus = 7 * (bus - (2 * y.vbat_max_mv + 280));
      if (ibus < 0) ibus = 0;
      d.adc.valid = (1u << PIANO_CP_ADC_IBUS) | (1u << PIANO_CP_ADC_VBUS) | (1u << PIANO_CP_ADC_TDIE) | (1u << PIANO_CP_ADC_VBAT);
      d.adc.ibus_ma = ibus; d.adc.vbus_mv = bus; d.adc.vbat_mv = y.vbat_max_mv;
      if (!d.adc.tdie_dc) d.adc.tdie_dc = 600;
      y.ibat_a_ma = y.ibat_b_ma = ibus * 95 / 100;
    }
  }
  void run() {
    y.now_ms = now;
    model();
    piano_cp_decide(&y, &d, &s, &p);
    d.faults = 0;
    if (p.out.action == PIANO_CP_ACT_START) { d.switching = 1; d.busocp_ma = p.out.busocp_ma; }
    if (p.out.action == PIANO_CP_ACT_SET_BUSOCP) d.busocp_ma = p.out.busocp_ma;
    if (p.out.action == PIANO_CP_ACT_STOP) { d.switching = 0; d.stop_proven = 1; }   // the stop proof
    if (p.out.req_valid & PIANO_CP_REQ_PPS) {
      CHECK(piano_cp_write_allowed(PIANO_CHG_PPS, p.pps_word, 4));
      y.pps_taken_word = p.pps_word; lastReqMv = p.out.pps_mv;
      y.vbus_mv = (int32_t)p.out.pps_mv - 60;
      y.pps_ack_ms = now; y.pps_bus_ms = now;
    }
    if (p.out.req_valid & PIANO_CP_REQ_BUCK) {
      y.buck_icl_set_ma = p.out.buck_icl_ma; y.buck_fcc_set_ma = p.out.buck_fcc_ma;
      if (y.buck_icl_set_ma <= 500 && y.buck_fcc_set_ma && y.buck_fcc_set_ma <= 500) y.buck_readback = 1;   // the measured readback
    }
  }
  void tick(uint64_t ms) { now += ms; run(); }
  bool until(uint8_t state, uint64_t ms = 40000) {
    for (uint64_t t = 0; t < ms; t += 100) { tick(100); if (s.state == state) return true; }
    return false;
  }
  bool toCC() { run(); return until(PIANO_CPS_CC); }
};

// (a) daily CP+MiPPS charging -> the loan is admitted -> a clean stand-down -> restore.
static void loanStandDown()
{
  Bench b;
  CHECK(b.toCC(), "the daily session charges (PPS pump, MiPPS done)");
  CHECK(b.p.owns_volt && !b.s.total_errors);
  // the connector arbiter admits a reverse-VBUS source loan: charging stands down, settled off, no fault
  b.y.source_loan = 1;
  b.tick(100);
  CHECK((b.p.events & PIANO_CPS_EV_EXIT) && b.s.exit_reason == PIANO_CPS_EXIT_LOAN, "the loan exit is the clean LOAN");
  CHECK(b.s.state == PIANO_CPS_STOPPING && b.p.out.action == PIANO_CP_ACT_STOP, "the pump stops first");
  CHECK(!(b.p.events & PIANO_CPS_EV_LATCHED) && !b.s.total_errors, "never a fault strike or a latch");
  b.tick(600);   // the stop proof + the 500 ms guard
  CHECK(b.s.state == PIANO_CPS_IDLE && !b.d.switching, "CHG_EN proven clear: the session is over");
  CHECK(b.p.handback && b.p.handback_word, "the raised word goes back to the buck's barrier");
  CHECK(!piano_cp_waits(&b.s), "no fault-retry delay: charging may re-arm at once after the loan");
  // while the loan is live: no restart, though every other start gate is healthy
  b.tick(1000);
  CHECK(b.s.state == PIANO_CPS_IDLE);
  CHECK(piano_cp_start_gate(&b.y, &b.d, &b.s) != PIANO_CPS_GATE_OPEN, "no pump start while the source loan is admitted");
  // the loan is gone (detach, or the charger/Mac is back): charging re-arms without a reboot
  b.y.source_loan = 0;
  CHECK(b.until(PIANO_CPS_CC), "charging re-arms on its own after the loan");
  CHECK(!b.s.total_errors);
}

// (a) the daily-conflict regression: repeated loans in one attach must never latch the pump (the old
// EXIT_SAFETY path latched it at 3 strikes, killing daily CP after a few host loans until replug).
static void loanNeverLatches()
{
  Bench b;
  for (unsigned round = 0; round < 6; ++round) {
    CHECK(b.toCC(), "round %u: charging", round);
    b.y.source_loan = 1;
    b.tick(100);
    CHECK(b.s.exit_reason == PIANO_CPS_EXIT_LOAN, "round %u: the loan exit", round);
    b.tick(600);
    CHECK(b.s.state == PIANO_CPS_IDLE && !b.s.total_errors && b.s.state != PIANO_CPS_LATCHED,
          "round %u: no strike, no latch", round);
    b.tick(1000);
    CHECK(piano_cp_start_gate(&b.y, &b.d, &b.s) != PIANO_CPS_GATE_OPEN, "round %u: still no start under the loan", round);
    b.y.source_loan = 0;
  }
  CHECK(b.toCC(), "charging still re-arms after six loans on one attach");
  CHECK(!b.s.total_errors);
}

// (a) the loan wins over a MiPPS drain and over the safety prohibit (it is not a fault), and the 80% health
// hold stays in force around loans: it ends a session by itself and keeps refusing a restart afterwards.
static void loanVsCleanupAndHealth()
{
  {
    Bench b;
    CHECK(b.toCC());
    b.y.source_loan = 1;
    b.y.mipps_cleanup_pending = 1;   // MiPPS is writing its 0x21002 = 0 cleanup as the loan arrives
    b.y.safety_stop = 1;
    b.tick(100);
    CHECK(b.s.exit_reason == PIANO_CPS_EXIT_LOAN, "the loan exit wins while MiPPS drains (not CONTRACT, not SAFETY)");
    b.tick(600);
    CHECK(b.s.state == PIANO_CPS_IDLE && !b.s.total_errors);
  }
  {
    Bench b;
    CHECK(b.toCC());
    b.y.health_hold = 1;   // the SMC 80% stop is in force (reached by charging, not by the loan)
    b.tick(100);
    CHECK(b.s.exit_reason == PIANO_CPS_EXIT_HEALTH, "the health hold ends a charging session by itself");
    b.tick(700);
    CHECK(b.s.state == PIANO_CPS_IDLE);
    CHECK(piano_cp_start_gate(&b.y, &b.d, &b.s) != PIANO_CPS_GATE_OPEN, "the hold refuses a restart");
    // a loan arriving while the hold ends a running session: the loan exit wins (clean), and the hold still refuses afterwards
    b.y.health_hold = 0;
    CHECK(b.until(PIANO_CPS_CC), "charging again");
    b.y.health_hold = 1;
    b.y.source_loan = 1;
    b.tick(100);
    CHECK(b.s.exit_reason == PIANO_CPS_EXIT_LOAN, "the loan exit wins over the hold (a loan is not a fault)");
    CHECK(!b.s.total_errors);
    b.tick(600);
    CHECK(b.s.state == PIANO_CPS_IDLE);
    b.y.source_loan = 0;
    b.tick(600);
    CHECK(b.s.state == PIANO_CPS_IDLE);
    CHECK(piano_cp_start_gate(&b.y, &b.d, &b.s) != PIANO_CPS_GATE_OPEN, "the 80% hold is intact after the loan (never lifted)");
  }
  // an idle session under a loan never starts; the moment it lifts, the normal start gates decide again
  {
    Bench b;
    b.y.source_loan = 1;
    b.run();
    bool started = false;
    for (int i = 0; i < 300; ++i) { b.tick(100); if (b.s.state != PIANO_CPS_IDLE && b.s.state != PIANO_CPS_LATCHED) started = true; }
    CHECK(!started, "no session under the loan");
    CHECK(piano_cp_start_gate(&b.y, &b.d, &b.s) != PIANO_CPS_GATE_OPEN);
    b.y.source_loan = 0;
    CHECK(b.until(PIANO_CPS_BUCK_HOLD, 12000), "the loan lifted: the normal start path runs");
  }
}

// (b) weekly review 2026-12-02 #1: a genuine hardware fault in the same decision as a loan is evaluated before
// the clean LOAN exit, so finish() records the fault strike, the terminal latch and the fault retry delay — the
// driver faults are consumed through takeFaults() either way, and an unconditional loan exit would swallow them.
// A loan-only shutdown (no fault present) stays completely strike-free (loanStandDown above).
static void loanNeverMasksFaults()
{
  // the watchdog: KICK_LATE with the loan live, a missed deadline -> WATCHDOG, strike, retry delay (not a clean LOAN)
  {
    Bench b;
    CHECK(b.toCC(), "the session charges");
    b.y.source_loan = 1;
    b.d.faults = PIANO_CP_FAULT_KICK_LATE;
    b.tick(100);
    CHECK(b.s.exit_reason == PIANO_CPS_EXIT_WATCHDOG, "the loan does not mask the watchdog");
    CHECK(b.s.state == PIANO_CPS_STOPPING && b.p.out.action == PIANO_CP_ACT_STOP, "the pump stops first");
    b.tick(600);   // the stop proof + the 500 ms guard: finish() strikes and latches
    CHECK(b.s.total_errors == 1, "the fault strike is recorded");
    CHECK(b.s.state == PIANO_CPS_IDLE && b.s.route.quick == 1 && !piano_cp_waits(&b.s), "counted, and tried again at once");
  }
  // a fault that may be tried again (I2C has five in a row): each loan+fault round strikes and waits its retry
  {
    Bench b;
    CHECK(b.toCC());
    for (unsigned round = 0; round < 5; ++round) {
      CHECK(b.s.state == PIANO_CPS_CC);
      b.d.adc.tdie_dc = 600;
      b.d.faults = PIANO_CP_FAULT_BUS;
      b.tick(100);
      CHECK(b.s.exit_reason == PIANO_CPS_EXIT_I2C, "round %u: the bus fault", round);
      b.y.source_loan = 1;
      b.tick(600);
      CHECK(b.s.total_errors == round + 1 && b.s.exits[PIANO_CPS_EXIT_I2C] == round + 1, "round %u: the strike is recorded", round);
      b.y.source_loan = 0;
      if (round < 4) {
        CHECK(b.s.state == PIANO_CPS_IDLE && piano_cp_waits(&b.s) == (round >= 2), "round %u: the third in a row waits for its slot", round);
        CHECK(b.until(PIANO_CPS_CC), "round %u: charging re-arms after its fault retry", round);
      } else CHECK(b.s.state == PIANO_CPS_LATCHED, "the fifth in a row latches");
    }
    b.y.source_loan = 1;
    b.tick(100);
    CHECK(b.s.state == PIANO_CPS_LATCHED && b.s.total_errors == 5);
  }
  // cell OCP: the gauges' absolute limit with the loan live -> CELL_OCP, not LOAN (decided directly: the bench's
  // bus model would overwrite the pack currents on its own)
  {
    Bench b;
    CHECK(b.toCC());
    b.y.source_loan = 1;
    b.y.ibat_a_ma = b.y.ibat_b_ma = PIANO_CPS_CELL_OCP_MA + 1;   // pack B above stock's 7 A: the pump ends for the attach
    b.y.now_ms = b.now;
    piano_cp_decide(&b.y, &b.d, &b.s, &b.p);
    CHECK(b.s.exit_reason == PIANO_CPS_EXIT_CELL_OCP, "the loan does not mask the cell overcurrent");
    if (b.p.out.action == PIANO_CP_ACT_STOP) { b.d.switching = 0; b.d.stop_proven = 1; }
    b.tick(600);   // the stop proof and guard precede the latch
    CHECK(!b.s.total_errors && b.s.exits[PIANO_CPS_EXIT_CELL_OCP] == 1 && b.s.state == PIANO_CPS_LATCHED,
          "cell OCP latches independently of adapter retries");
  }
  // bus high: the pump's own VBUS above 2 x VBAT + 1200 with the loan live -> BUS_HIGH, not LOAN
  {
    Bench b;
    CHECK(b.toCC());
    b.y.source_loan = 1;
    b.d.adc.valid |= 1u << PIANO_CP_ADC_VBUS;
    b.d.adc.vbus_mv = 2 * b.y.vbat_max_mv + 1200 + 1;
    b.y.now_ms = b.now;
    piano_cp_decide(&b.y, &b.d, &b.s, &b.p);
    CHECK(b.s.exit_reason == PIANO_CPS_EXIT_BUS_HIGH, "the loan does not mask the bus overvoltage");
    if (b.p.out.action == PIANO_CP_ACT_STOP) { b.d.switching = 0; b.d.stop_proven = 1; }
    b.tick(600);
    CHECK(!b.s.total_errors && b.s.exits[PIANO_CPS_EXIT_BUS_HIGH] == 1 && b.s.route.quick == 1,
          "stage overvoltage counts as a failed session, not as an adapter error");
  }
  // and the clean loan is still the exit when only prohibitions stand beside it (no fault anywhere)
  {
    Bench b;
    CHECK(b.toCC());
    b.y.source_loan = 1;
    b.y.mipps_cleanup_pending = 1;
    b.y.health_hold = 1;
    b.tick(100);
    CHECK(b.s.exit_reason == PIANO_CPS_EXIT_LOAN, "the loan exit wins over the hold and the drain (not faults)");
    b.tick(600);
    CHECK(b.s.state == PIANO_CPS_IDLE && !b.s.total_errors, "completely strike-free");
    CHECK(!piano_cp_waits(&b.s), "no fault-retry delay");
  }
}

int main()
{
  loanStandDown();
  loanNeverLatches();
  loanVsCleanupAndHealth();
  loanNeverMasksFaults();
  std::printf("%u checks, %u failures\n", checks, failures);
  return failures ? 1 : 0;
}
