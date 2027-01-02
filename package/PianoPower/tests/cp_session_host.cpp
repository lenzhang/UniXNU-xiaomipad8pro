// SPDX-License-Identifier: BSD-2-Clause-Patent
// The SC8541 pump session (ChargePumpSession.c) against a model of the worker, the pump, the buck and the source: the ladder of an
// authenticated adapter, every gate, every exit (the pump off first, the source handed back only once CHG_EN reads clear), what is
// tried again and what waits for a replug, the temperature and voltage stops, the taper, a replug in every state, the sleep
// handover, the hand-back through the strict buck session's barrier, and the status line.
#include "ChargePumpMca.h"
#include "ChargePumpSession.h"
#include "ChargePumpStatus.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <tuple>
#include <vector>

static unsigned checks, failures;
#define CHECK(x) do { ++checks; if (!(x)) { ++failures; std::printf("FAIL line %u: %s\n", __LINE__, #x); } } while (0)
#define CHECKN(x, name) do { ++checks; if (!(x)) { ++failures; std::printf("FAIL line %u [%s]: %s\n", __LINE__, name, #x); } } while (0)

// The pump carries ~7 mA per mV above 2 x VBAT + 280 mV on the bus (about 140 mA per 20 mV); the buck takes what the session asks.
struct Bench {
  PianoCpSys y{};
  piano_cp_in d{};
  PianoCpState s{};
  PianoCpPlan p{};
  uint64_t now = 1000000;
  bool ack = true, buckObeys = true, pumpObeys = true, busFollows = true, freeze = false;
  int32_t dropMv = 60;                          // the cable
  int32_t pumpOffsetMv = 280, capMa = 100000;   // capMa: what the source gives, whatever is asked
  uint32_t onBusMv = 0;                         // the word in force at the source (0: its 5 V)
  std::vector<uint32_t> words;
  std::vector<int> actions;
  std::vector<uint8_t> states;
  unsigned pendingWrites = 0, aboveCeiling = 0, handbacks = 0, handbackWhileOn = 0, peakBattMw = 0;
  std::function<void(Bench &)> fault;           // applied to the inputs of every call

  Bench() {piano_cp_init(&s); healthy();}
  void healthy() {
    std::memset(&y, 0, sizeof y);
    y.attach_seq = 1; y.service_generation = 1; y.attached = y.physical_sink = 1; y.awake = 1;
    source();
    y.gauges_valid = y.cells_valid = 1; y.soc_pct = 40; y.ffc_eligible = 1;
    y.vbat_max_mv = 3900; y.vbat_min_mv = 3890; y.ibat_a_ma = y.ibat_b_ma = 1500;
    y.t_cool_dc = 250; y.t_warm_dc = 260; y.conn_valid = 1; y.t_conn_dc = 300; y.skin_valid = 1; y.t_skin_dc = 300;
    std::memset(&d, 0, sizeof d);
    d.present = d.ctrl2_valid = d.stat_valid = 1;
    d.mipps_done = d.mipps_verified = 1; d.source_budget_ma = 6000;
  }
  void source() {   // the authenticated Xiaomi adapter at 5 V, the buck at its 5 V row
    y.src_kind = PIANO_CPS_SRC_PPS; y.apdo_min_mv = 3300; y.apdo_max_mv = 11000; y.apdo_ma = 6000;
    y.mca_ready = y.mca_entry = y.verify_idle = y.pd_authenticated = 1;
    y.bus_valid = 1; y.vbus_mv = 5000; y.ibus_ma = 1500;
    y.buck_icl_set_ma = 3000; y.buck_fcc_set_ma = 1500; y.buck_readback = 1;
    y.volt_pending = 0; y.pps_taken_word = 0; y.pps_ack_ms = y.pps_bus_ms = 0;
    onBusMv = 0;
  }
  void model() {
    if (freeze) return;
    const int32_t vbus = onBusMv ? int32_t(onBusMv) - dropMv : 5000;
    if (y.attached) y.vbus_mv = vbus;
    y.pps_bus_ms = now;
    d.adc.valid = 0;
    if (!d.switching) return;
    int32_t ibus = std::clamp(7 * (vbus - (2 * y.vbat_max_mv + pumpOffsetMv)), 0, std::min(capMa, std::max<int32_t>(int32_t(s.req_ma) - y.buck_ibus_ma, 0)));   // the source limits its current
    d.adc.valid = 1u << PIANO_CP_ADC_IBUS | 1u << PIANO_CP_ADC_VBUS | 1u << PIANO_CP_ADC_TDIE | 1u << PIANO_CP_ADC_VBAT;
    d.adc.ibus_ma = ibus; d.adc.vbus_mv = vbus; d.adc.vbat_mv = y.vbat_max_mv;
    if (!d.adc.tdie_dc) d.adc.tdie_dc = 600;
    const int32_t buck = y.buck_icl_set_ma ? int32_t(y.buck_fcc_set_ma) * 9 / 10 : 0;
    y.buck_ibus_valid = 1; y.buck_ibus_ma = y.buck_icl_set_ma == 2000 ? 2000 : int32_t(y.buck_icl_set_ma) * 9 / 10;
    y.ibat_a_ma = y.ibat_b_ma = (ibus * 2 * 97 / 100 + buck) / 2;
    peakBattMw = std::max<unsigned>(peakBattMw, unsigned(y.ibat_a_ma + y.ibat_b_ma) * unsigned(y.vbat_max_mv) / 1000);
  }
  void run() {
    y.now_ms = d.now_ms = now;
    y.mca_entry = y.mca_ready && !s.mca_authority;
    d.post_start_verified = s.start_sent && d.mipps_verified;
    model();
    if (fault) fault(*this);
    piano_cp_decide(&y, &d, &s, &p);
    d.faults = 0;
    exec();
  }
  void exec() {
    if (states.empty() || states.back() != s.state) states.push_back(s.state);
    const auto &o = p.out;
    if (o.action != PIANO_CP_ACT_NONE) actions.push_back(o.action);
    if (o.action == PIANO_CP_ACT_START) {d.stop_proven = 0; if (pumpObeys) d.switching = 1;}
    if (o.action == PIANO_CP_ACT_STOP && pumpObeys) {d.switching = 0; d.stop_proven = 1;}
    if (p.handback) {++handbacks; handbackWhileOn += d.switching; onBusMv = 0; y.pps_taken_word = 0; y.pps_ack_ms = 0;}
    if (o.req_valid & PIANO_CP_REQ_PPS) {
      pendingWrites += y.volt_pending || y.mipps_cleanup_pending;
      aboveCeiling += o.pps_mv > std::min<uint32_t>({std::max(y.apdo_max_mv, y.apdo_over_mv), 2u * uint32_t(y.vbat_max_mv) + 2000u, 11000u}) ||
                      !piano_cp_apdo_covers(&y, o.pps_mv, o.pps_ma);
      words.push_back(p.pps_word);
      CHECK(piano_cp_write_allowed(PIANO_CHG_PPS, p.pps_word, 4));
      CHECK(p.pps_word == ((o.pps_mv / 20) << 16 | o.pps_ma / 50));
      if (ack) {
        y.pps_taken_word = p.pps_word; y.pps_ack_ms = now;
        if (busFollows) onBusMv = o.pps_mv;
      } else {
        y.volt_pending = 1;
      }
    }
    if (buckObeys && (o.req_valid & PIANO_CP_REQ_BUCK)) {y.buck_icl_set_ma = o.buck_icl_ma; y.buck_fcc_set_ma = o.buck_fcc_ma;}
    if (!p.owns_volt) {y.buck_icl_set_ma = 3000; y.buck_fcc_set_ma = 1500;}   // the buck policy has its rows back
  }
  void tick(uint64_t ms = 100) {now += ms; run();}
  void ticks(unsigned n) {while (n--) tick();}
  bool until(int state, uint64_t ms = 30000) {
    for (uint64_t t = 0; t <= ms; t += 100) {if (s.state == state) return true; tick();}
    return false;
  }
  bool toCC() {return until(PIANO_CPS_CC);}
  unsigned count(int action) const {return unsigned(std::count(actions.begin(), actions.end(), action));}
};

// The ladder of the authenticated adapter: 5 V, the buck paused, 2 x cell + 300 mV, CHG_EN, the opening, CC with the buck beside it.
static void ladder() {
  Bench b;
  b.tick();
  CHECK(b.s.state == PIANO_CPS_IDLE && b.s.gate == PIANO_CPS_GATE_SETTLE && b.words.empty());
  CHECK(b.until(PIANO_CPS_BUCK_HOLD, 3500));
  CHECK((b.p.events & PIANO_CPS_EV_START) && b.p.owns_volt && !b.p.sleep_ready && b.s.gate == PIANO_CPS_GATE_RUNNING);
  CHECK(b.p.out.action == PIANO_CP_ACT_SET_BUSOCP && b.p.out.buck_icl_ma == 0 && b.p.out.buck_fcc_ma == 500);
  CHECK(b.words.empty());                       // nothing asked before the buck is paused
  CHECK(b.until(PIANO_CPS_SET_START, 1000));
  b.tick();
  CHECK(b.words.size() == 1 && b.words[0] == ((8100u / 20) << 16 | 5000u / 50));   // the first word at the standard 5 A
  CHECK(b.until(PIANO_CPS_ENABLING, 1000));
  CHECK(!b.count(PIANO_CP_ACT_START));          // CHG_EN only after the word is confirmed on the bus
  b.tick();
  CHECK(b.count(PIANO_CP_ACT_START) == 1);
  CHECK(b.until(PIANO_CPS_OPENING, 1000));
  CHECK(b.until(PIANO_CPS_CC, 3000));
  CHECK(b.s.sessions == 1 && b.s.carried == 1);
  b.ticks(300);
  CHECK(b.s.state == PIANO_CPS_CC && b.s.buck_step == 4);
  CHECK(b.y.buck_icl_set_ma == 2500 && b.y.buck_fcc_set_ma == 4000);
  CHECK((b.words.back() & 0xffff) * 50 == 6000);   // 6 A only after the firmware was read verified again
  CHECK(b.peakBattMw > 35000);                  // the model's battery power; the buck's 9 V rung gives under 9 W
  CHECK(b.s.ibat_target_ma >= 11000 && b.s.ibat_target_ma <= 12400);
  CHECK(int(b.s.ibus_target_ma) <= 4000 && b.d.adc.ibus_ma <= 4000 + 140);   // the SC8541's 8 A (W-578)
  CHECK(!b.pendingWrites && !b.aboveCeiling && b.s.total_errors == 0);
  const std::vector<uint8_t> want = {PIANO_CPS_IDLE, PIANO_CPS_BUCK_HOLD, PIANO_CPS_SET_START, PIANO_CPS_ENABLING, PIANO_CPS_OPENING,
                                     PIANO_CPS_CC};
  CHECK(b.states == want);
  std::printf("  ladder: battery peak %u mW in the model\n", b.peakBattMw);
}

// The authentication finished without a verified adapter: the same ladder and buck beside it, CN third-party PPS, including renewals.
static void unverified(Bench &b) {b.y.pd_authenticated = b.d.mipps_verified = b.d.post_start_verified = 0; b.y.pd_auth_failed = 1;}
static void unverifiedLadder() {
  Bench b;
  unverified(b);
  CHECK(b.toCC());
  b.ticks(300);
  CHECK(b.s.state == PIANO_CPS_CC && b.s.buck_step == 0 && b.s.sessions == 1 && !b.s.total_errors);
  CHECK(b.words.size() > 5 && b.s.req_ma == 4100);
  for (uint32_t w : b.words) CHECK((w & 0xffff) * 50 <= 4100);
  CHECK(b.s.ibat_target_ma == 7800 && !b.s.curve.ffc);   // stock: the normal rows, 200 mA under them, with a charger that is not Xiaomi's
  CHECK(b.s.ibus_target_ma >= 3900 && b.s.ibus_target_ma <= 4000);   // half of that and the stage's loss, 100 mA under the 4.1 A asked
  Bench relative;
  unverified(relative);
  CHECK(relative.toCC());
  CHECK(relative.s.initial_ibus_ma == 4000);
  relative.fault = [](Bench &r) {r.d.adc.ibus_ma = 4500;};
  relative.tick();
  CHECK(relative.s.state == PIANO_CPS_CC);
  relative.fault = [](Bench &r) {r.d.adc.ibus_ma = 4501;};
  relative.tick();
  CHECK(relative.p.exit_reason == PIANO_CPS_EXIT_BUS_HIGH);
  Bench skipped;
  unverified(skipped);
  skipped.y.pd_auth_failed = 0;
  skipped.y.pd_auth_unavailable = 1;
  CHECK(skipped.toCC());
  skipped.ticks(200);
  CHECK(skipped.s.req_ma == 4100 && skipped.s.ibat_target_ma == 7800);
  skipped.y.verify_idle = 0; skipped.y.verify_busy = 1;   // the firmware's own exchange: an orderly end, no latch (proofGap)
  skipped.tick();
  CHECK(skipped.p.exit_reason == PIANO_CPS_EXIT_CONTRACT && skipped.p.out.action == PIANO_CP_ACT_STOP);
  Bench cable;
  unverified(cable);
  cable.y.apdo_ma = 3000;
  CHECK(cable.toCC());
  cable.ticks(100);
  CHECK(cable.s.req_ma == 3000 && cable.s.ibat_target_ma == 5800 && cable.s.ibus_target_ma == 2900);
  b.s.req_ma = 4150;                            // above the unverified cap: over at once
  b.tick();
  CHECK(b.p.exit_reason == PIANO_CPS_EXIT_AUTH_LOST && b.p.out.action == PIANO_CP_ACT_STOP);
}

// Tablet, 2026-12-31 21:55 (v1.3.4 without a key, a Xiaomi charger that lists PPS): carried=1, then auth-lost within seconds and
// latched until the replug. An unverified session's proof is a set of readings; one of them missing for a pass is not an end.
struct Gap {const char *what; void (*f)(Bench &);};
static const Gap kGap[] = {
  {"VERIFY_PROCESS not read", [](Bench &b) {b.y.verify_idle = 0;}},
  {"the UCSI status away, the list still there", [](Bench &b) {b.y.pd_auth_failed = b.y.pd_auth_unavailable = 0; b.y.mca_blocked = 1;}},
  {"the whole observation away", [](Bench &b) {
     b.y.pd_auth_failed = b.y.pd_auth_unavailable = b.y.mca_ready = b.y.bus_valid = b.y.src_kind = 0;
     b.y.apdo_min_mv = b.y.apdo_max_mv = b.y.apdo_ma = 0;}},
};
static void proved(Bench &b, bool skipped) {
  b.source();
  unverified(b);
  b.y.pd_auth_failed = !skipped; b.y.pd_auth_unavailable = skipped;
  b.y.mca_blocked = b.y.verify_busy = 0;
}
// the source's readings back, the session's own request and the buck's votes as they are
static void answered(Bench &b, bool skipped) {
  const auto was = b.y;
  const uint32_t bus = b.onBusMv;
  proved(b, skipped);
  b.y.vbus_mv = was.vbus_mv; b.y.buck_icl_set_ma = was.buck_icl_set_ma; b.y.buck_fcc_set_ma = was.buck_fcc_set_ma;
  b.y.pps_taken_word = was.pps_taken_word; b.y.pps_ack_ms = was.pps_ack_ms; b.y.pps_bus_ms = was.pps_bus_ms; b.onBusMv = bus;
}
static void proofGap() {
  for (const bool skipped : {false, true}) for (const Gap &g : kGap) {
    // one pass without it, in every state of a session: it goes on, and nothing is asked meanwhile
    for (int state = PIANO_CPS_BUCK_HOLD; state <= PIANO_CPS_CC; ++state) {
      Bench b;
      proved(b, skipped);
      CHECKN(b.until(state), g.what);
      const size_t words = b.words.size(), actions = b.actions.size();
      g.f(b);
      b.tick();
      CHECKN(b.s.state == state && b.p.owns_volt && !b.p.exit_reason && b.words.size() == words && b.actions.size() == actions, g.what);
      answered(b, skipped);
      CHECKN(b.toCC(), g.what);
      b.ticks(300);
      CHECKN(b.s.state == PIANO_CPS_CC && b.s.sessions == 1 && !b.s.total_errors && b.s.ibus_target_ma >= 3900 && b.s.ibus_target_ma <= 4000, g.what);
    }
    // a pass in every ten, for five minutes (a connector event at each request)
    Bench often;
    proved(often, skipped);
    CHECKN(often.toCC(), g.what);
    for (unsigned i = 0; i < 300; ++i) {g.f(often); often.tick(); answered(often, skipped); often.ticks(9);}
    CHECKN(often.s.state == PIANO_CPS_CC && often.s.sessions == 1, g.what);
    // away for good: over within the freshness limit, not final, and the next session starts once the proof is back
    Bench gone;
    proved(gone, skipped);
    CHECKN(gone.toCC(), g.what);
    gone.ticks(100);
    g.f(gone);
    const uint64_t from = gone.now;
    CHECKN(gone.until(PIANO_CPS_STOPPING, 9000), g.what);
    CHECKN(gone.p.exit_reason == PIANO_CPS_EXIT_CONTRACT && gone.now - from <= PIANO_CPS_PROOF_MS + 100 && gone.now - from > 3000, g.what);
    gone.ticks(200);
    CHECKN(gone.s.state == PIANO_CPS_IDLE && gone.s.sessions == 1 && gone.handbacks == 1 && !gone.handbackWhileOn, g.what);
    proved(gone, skipped);
    CHECKN(gone.toCC() && gone.s.sessions == 2 && gone.s.carried == 2, g.what);
    // before the enable no PPS lease runs: the limit is the proof's own
    Bench early;
    proved(early, skipped);
    early.buckObeys = false;
    CHECKN(early.until(PIANO_CPS_BUCK_HOLD), g.what);
    g.f(early);
    early.ticks(79);
    CHECKN(early.s.state == PIANO_CPS_BUCK_HOLD, g.what);
    early.ticks(2);
    CHECKN(early.s.exits[PIANO_CPS_EXIT_CONTRACT] == 1 && early.s.state != PIANO_CPS_LATCHED, g.what);
    // every guard still acts in the gap, at once
    struct Guard {int why; void (*f)(Bench &);};
    static const Guard kGuard[] = {
      {PIANO_CPS_EXIT_BUS_HIGH, [](Bench &b) {b.d.adc.ibus_ma = 7000;}},
      {PIANO_CPS_EXIT_BUS_HIGH, [](Bench &b) {b.d.adc.vbus_mv = 11000;}},
      {PIANO_CPS_EXIT_CELL_OCP, [](Bench &b) {b.y.ibat_b_ma = 7001;}},
      {PIANO_CPS_EXIT_GAUGE, [](Bench &b) {b.y.cells_valid = 0;}},
      {PIANO_CPS_EXIT_GAUGE, [](Bench &b) {b.d.adc.valid = 0;}},
      {PIANO_CPS_EXIT_SOURCE_LOST, [](Bench &b) {b.d.adc.vbus_mv = 300;}},
      {PIANO_CPS_EXIT_SOURCE_LOST, [](Bench &b) {b.y.attached = 0;}},
      {PIANO_CPS_EXIT_DETACH, [](Bench &b) {b.y.attached = b.y.physical_sink = 0;}},
      {PIANO_CPS_EXIT_SAFETY, [](Bench &b) {b.y.safety_stop = 1;}},
      {PIANO_CPS_EXIT_CONN, [](Bench &b) {b.y.t_conn_dc = 650;}},
      {PIANO_CPS_EXIT_TBAT, [](Bench &b) {b.y.t_warm_dc = 550;}},
      {PIANO_CPS_EXIT_TDIE, [](Bench &b) {b.d.adc.tdie_dc = 1250;}},
      {PIANO_CPS_EXIT_TAPER, [](Bench &b) {b.y.vbat_max_mv = 4551;}},
      {PIANO_CPS_EXIT_PUMP_FAULT, [](Bench &b) {b.d.faults = PIANO_CP_FAULT_HW;}},
      {PIANO_CPS_EXIT_PUMP_FAULT, [](Bench &b) {b.d.switching = 0;}},
      {PIANO_CPS_EXIT_CONTRACT, [](Bench &b) {b.y.mipps_cleanup_pending = 1;}},
      {PIANO_CPS_EXIT_AUTH_LOST, [](Bench &b) {b.s.req_ma = 4150;}},
    };
    for (const Guard &x : kGuard) {
      Bench b;
      proved(b, skipped);
      CHECKN(b.toCC(), g.what);
      b.ticks(30);
      g.f(b);
      b.tick();
      b.fault = x.f;
      b.tick();
      CHECKN(b.p.exit_reason == x.why && b.p.out.action == PIANO_CP_ACT_STOP, piano_cp_exit_name(x.why));
    }
  }
  // the firmware's own exchange: over at once, no start while it runs, the next session after it
  Bench busy;
  proved(busy, true);
  CHECK(busy.toCC());
  busy.ticks(100);
  busy.y.verify_idle = 0; busy.y.verify_busy = 1; busy.y.pd_auth_unavailable = 0;
  busy.tick();
  CHECK(busy.p.exit_reason == PIANO_CPS_EXIT_CONTRACT && busy.p.out.action == PIANO_CP_ACT_STOP);
  busy.ticks(600);
  CHECK(busy.s.state == PIANO_CPS_IDLE && busy.s.sessions == 1 && busy.s.gate == PIANO_CPS_GATE_AUTH);
  proved(busy, true);
  CHECK(busy.toCC() && busy.s.sessions == 2);
  // a session that began verified has an authorization to lose: one pass, final (X3278)
  for (const auto lose : {+[](Bench &b) {b.d.mipps_verified = b.y.pd_authenticated = 0; b.y.pd_auth_failed = 1;},
                          +[](Bench &b) {b.y.pd_authenticated = 0;}, +[](Bench &b) {b.y.verify_idle = 0;}}) {
    Bench b;
    CHECK(b.toCC());
    lose(b);
    b.tick();
    CHECK(b.p.exit_reason == PIANO_CPS_EXIT_AUTH_LOST);
    b.ticks(50);
    CHECK(b.s.state == PIANO_CPS_LATCHED);
  }
}

struct Gate {const char *what; int gate; void (*f)(Bench &);};
static const Gate kGate[] = {
  {"pump absent", PIANO_CPS_GATE_PUMP, [](Bench &b) {b.d.present = 0;}},
  {"pump registers unread", PIANO_CPS_GATE_PUMP, [](Bench &b) {b.d.ctrl2_valid = 0;}},
  {"detached", PIANO_CPS_GATE_DETACHED, [](Bench &b) {b.y.attached = b.y.physical_sink = 0;}},
  {"asleep", PIANO_CPS_GATE_SETTLE, [](Bench &b) {b.y.awake = 0;}},
  {"sleep pending", PIANO_CPS_GATE_SETTLE, [](Bench &b) {b.y.sleep_pending = 1;}},
  {"source loan", PIANO_CPS_GATE_LOAN, [](Bench &b) {b.y.source_loan = 1;}},
  {"MiPPS running", PIANO_CPS_GATE_AUTH, [](Bench &b) {b.d.mipps_done = 0;}},
  {"the exchange passed, not read verified since", PIANO_CPS_GATE_AUTH, [](Bench &b) {b.d.mipps_verified = 0;}},
  {"MiPPS failed, VERIFY_PROCESS still set", PIANO_CPS_GATE_AUTH, [](Bench &b) {unverified(b); b.y.verify_idle = 0;}},
  {"MiPPS failed, no PPS object", PIANO_CPS_GATE_SOURCE, [](Bench &b) {unverified(b); b.y.src_kind = PIANO_CPS_SRC_NONE;}},
  {"the firmware does not read verified", PIANO_CPS_GATE_AUTH, [](Bench &b) {b.y.pd_authenticated = 0;}},
  {"VERIFY_PROCESS set", PIANO_CPS_GATE_AUTH, [](Bench &b) {b.y.verify_idle = 0;}},
  {"80/75 hold", PIANO_CPS_GATE_HEALTH, [](Bench &b) {b.y.health_hold = 1;}},
  {"charging prohibited", PIANO_CPS_GATE_SAFETY, [](Bench &b) {b.y.safety_stop = 1;}},
  {"MiPPS cleanup", PIANO_CPS_GATE_PENDING, [](Bench &b) {b.y.mipps_cleanup_pending = 1;}},
  {"a voltage write in flight", PIANO_CPS_GATE_PENDING, [](Bench &b) {b.y.volt_pending = 1;}},
  {"no PPS object", PIANO_CPS_GATE_SOURCE, [](Bench &b) {b.y.src_kind = PIANO_CPS_SRC_NONE;}},
  {"list not read back", PIANO_CPS_GATE_SOURCE, [](Bench &b) {b.y.mca_entry = b.y.mca_ready = 0;}},
  {"connector event", PIANO_CPS_GATE_SOURCE, [](Bench &b) {b.y.mca_blocked = 1;}},
  {"PPS stops at 8 V", PIANO_CPS_GATE_SOURCE, [](Bench &b) {b.y.apdo_max_mv = 8000;}},
  {"PPS below the opening current", PIANO_CPS_GATE_SOURCE, [](Bench &b) {b.y.apdo_ma = 1150;}},
  {"gauges", PIANO_CPS_GATE_GAUGES, [](Bench &b) {b.y.gauges_valid = 0;}},
  {"one pack unread", PIANO_CPS_GATE_GAUGES, [](Bench &b) {b.y.cells_valid = 0;}},
  {"91 %", PIANO_CPS_GATE_SOC, [](Bench &b) {b.y.soc_pct = 91;}},
  {"cell 3449 mV", PIANO_CPS_GATE_CELL_VOLTS, [](Bench &b) {b.y.vbat_min_mv = 3449;}},
  {"cell 4551 mV", PIANO_CPS_GATE_CELL_VOLTS, [](Bench &b) {b.y.vbat_max_mv = 4551;}},
  {"a cool cell above its 4480 mV float", PIANO_CPS_GATE_CELL_VOLTS, [](Bench &b) {b.y.vbat_max_mv = 4481; b.y.t_cool_dc = 120;}},
  {"battery 7.9 C", PIANO_CPS_GATE_BATTERY_TEMP, [](Bench &b) {b.y.t_cool_dc = 79;}},
  {"no sensor of the battery's temperature", PIANO_CPS_GATE_NO_TEMP, [](Bench &b) {b.y.no_temp = 1;}},
  {"battery 55.0 C", PIANO_CPS_GATE_BATTERY_TEMP, [](Bench &b) {b.y.t_warm_dc = 550;}},
  {"connector unread", PIANO_CPS_GATE_CONNECTOR, [](Bench &b) {b.y.conn_valid = 0;}},
  {"die at its start limit", PIANO_CPS_GATE_DIE_TEMP,
   [](Bench &b) {b.d.adc.valid = 1u << PIANO_CP_ADC_TDIE; b.d.adc.tdie_dc = 10 * PIANO_CPS_TDIE_START_MAX;}},
  {"cell 7 A", PIANO_CPS_GATE_CELL_CURRENT, [](Bench &b) {b.y.ibat_a_ma = 7000;}},
};

static void gates() {
  for (const Gate &g : kGate) {
    Bench b;
    b.fault = g.f;
    b.ticks(300);
    CHECKN(b.s.state == PIANO_CPS_IDLE && !b.s.sessions && b.words.empty() && b.actions.empty(), g.what);
    CHECKN(b.s.gate == g.gate && piano_cp_start_gate(&b.y, &b.d, &b.s) == g.gate, g.what);
    CHECKN(!b.p.owns_volt && b.p.sleep_ready, g.what);
    // the gate opens again: the pump starts without a replug
    b.fault = nullptr; b.healthy();
    CHECKN(b.toCC(), g.what);
  }
  // the reference's inclusive ends still start
  for (void (*f)(Bench &) : {+[](Bench &b) {b.y.soc_pct = 90;}, +[](Bench &b) {b.y.vbat_min_mv = 3450; b.y.vbat_max_mv = 3460;},
                             +[](Bench &b) {b.y.t_cool_dc = 80;}, +[](Bench &b) {b.y.vbat_max_mv = 4550; b.y.vbat_min_mv = 4540;}, +[](Bench &b) {b.y.t_warm_dc = 549;},
                             +[](Bench &b) {b.y.apdo_ma = 5000;}, +[](Bench &b) {b.y.apdo_ma = 1500;},
                             // what stock and the Linux port charge through: a warm battery, a warm connector below its trip, a warm skin
                             +[](Bench &b) {b.y.t_warm_dc = 450;}, +[](Bench &b) {b.y.t_warm_dc = 480;},
                             +[](Bench &b) {b.y.t_conn_dc = 599;}, +[](Bench &b) {b.y.t_skin_dc = 450;}, +[](Bench &b) {b.y.skin_valid = 0;}}) {
    Bench b; f(b); CHECK(b.until(PIANO_CPS_ENABLING, 10000));
  }
  // awake for 3 s first
  {Bench b; b.toCC(); Bench w; w.y.awake = 0; w.ticks(10); w.y.awake = 1; w.tick(); w.ticks(29); CHECK(w.s.state == PIANO_CPS_IDLE);
   w.ticks(2); CHECK(w.s.state != PIANO_CPS_IDLE);}
  // a pump that reads on while nothing of ours runs is stopped, and holds the sleep until it reads clear
  {Bench b; b.pumpObeys = false; b.d.switching = 1; b.ticks(5); CHECK(b.p.out.action == PIANO_CP_ACT_STOP && !b.p.sleep_ready && !b.s.sessions);}
}

// Whether the buck leaves the 5 V to the pump after an authentication (PianoPower's gCpFirst).
static void goesFirst() {
  Bench b;
  b.ticks(40);
  Bench c;
  c.s.awake_since_ms = 0;
  c.y.now_ms = c.now;
  CHECK(piano_cp_start_gate(&c.y, &c.d, &c.s) == PIANO_CPS_GATE_OPEN && piano_cp_goes_first(PIANO_CPS_GATE_OPEN, 10u * PIANO_CPS_FIRST_HOLD_MS));
  CHECK(piano_cp_start_gate(&b.y, &b.d, &b.s) == PIANO_CPS_GATE_RUNNING);
  for (int g = 1; g < PIANO_CPS_GATES; ++g) {
    const bool observation = g == PIANO_CPS_GATE_SETTLE || g == PIANO_CPS_GATE_PENDING || g == PIANO_CPS_GATE_SOURCE || g == PIANO_CPS_GATE_GAUGES;
    CHECKN(piano_cp_goes_first(g, 0) == observation, piano_cp_gate_name(g));
    CHECKN(piano_cp_goes_first(g, PIANO_CPS_FIRST_HOLD_MS - 1) == observation, piano_cp_gate_name(g));
    CHECKN(!piano_cp_goes_first(g, PIANO_CPS_FIRST_HOLD_MS), piano_cp_gate_name(g));
    CHECK(std::strcmp(piano_cp_gate_name(g), "?"));
  }
}

// Tablet 2, 2027-01-01 19:19:41: the source sent another list, the firmware asked it for 5 V, and the stage went off under 10.2 V asked.
// The pass as the pump's chip gives it: CHG_EN clear, one bit of 0x13..0x1c, VBUS.
static void fellTo5V(Bench &b, unsigned reg, uint8_t bit, int32_t vbus = 5043) {
  b.d.faults = PIANO_CP_FAULT_HW;
  b.d.switching = 0;
  std::memset(b.d.stat, 0, sizeof b.d.stat);
  b.d.stat[reg] = bit;
  b.d.adc.valid |= 1u << PIANO_CP_ADC_VBUS;
  b.d.adc.vbus_mv = vbus;
}

enum After {Retry, Replug, Clean, Tail};   // what follows an exit: a new session at once and one more on the failure count, the latch
                                           // until a replug, at once and uncounted, or after a recharge
struct Exit {const char *what; int why; After after; void (*f)(Bench &);};
static const Exit kExit[] = {
  {"sleep", PIANO_CPS_EXIT_SLEEP, Clean, [](Bench &b) {b.y.sleep_pending = 1;}},
  {"80/75 hold", PIANO_CPS_EXIT_HEALTH, Clean, [](Bench &b) {b.y.health_hold = 1;}},
  {"source loan", PIANO_CPS_EXIT_LOAN, Clean, [](Bench &b) {b.y.source_loan = 1;}},
  {"gauges lost", PIANO_CPS_EXIT_GAUGE, Retry, [](Bench &b) {b.y.gauges_valid = 0;}},
  {"one pack lost", PIANO_CPS_EXIT_GAUGE, Retry, [](Bench &b) {b.y.cells_valid = 0;}},
  {"pump readings lost", PIANO_CPS_EXIT_GAUGE, Retry, [](Bench &b) {b.d.adc.valid = 0;}},
  {"battery 55.0 C", PIANO_CPS_EXIT_TBAT, Clean, [](Bench &b) {b.y.t_warm_dc = 550;}},
  {"no sensor of the battery's temperature", PIANO_CPS_EXIT_NO_TEMP, Clean, [](Bench &b) {b.y.no_temp = 1;}},
  {"battery 7.9 C", PIANO_CPS_EXIT_TBAT, Clean, [](Bench &b) {b.y.t_cool_dc = 79;}},
  {"48 C and a cell above 4060 mV", PIANO_CPS_EXIT_TBAT, Clean, [](Bench &b) {b.y.t_warm_dc = 480; b.y.vbat_max_mv = 4061;}},
  {"connector unread", PIANO_CPS_EXIT_CONN, Retry, [](Bench &b) {b.y.conn_valid = 0;}},
  {"charging prohibited", PIANO_CPS_EXIT_SAFETY, Retry, [](Bench &b) {b.y.safety_stop = 1;}},
  {"12401 mA", PIANO_CPS_EXIT_IBAT_HIGH, Retry, [](Bench &b) {b.y.ibat_a_ma = 6200; b.y.ibat_b_ma = 6201;}},
  {"PPS object gone", PIANO_CPS_EXIT_CONTRACT, Retry, [](Bench &b) {b.y.mca_ready = 0;}},
  {"PPS object smaller", PIANO_CPS_EXIT_CONTRACT, Retry, [](Bench &b) {b.y.apdo_ma = 3000;}},
  {"MiPPS cleanup", PIANO_CPS_EXIT_CONTRACT, Retry, [](Bench &b) {b.y.mipps_cleanup_pending = 1;}},
  {"I2C", PIANO_CPS_EXIT_I2C, Retry, [](Bench &b) {b.d.faults = PIANO_CP_FAULT_BUS;}},
  {"die 125 C", PIANO_CPS_EXIT_TDIE, Retry, [](Bench &b) {b.d.adc.tdie_dc = 1250;}},
  {"input gone on the pump's ADC", PIANO_CPS_EXIT_SOURCE_LOST, Retry, [](Bench &b) {b.d.adc.vbus_mv = 300;}},
  {"SC8541 fault", PIANO_CPS_EXIT_PUMP_FAULT, Retry, [](Bench &b) {b.d.faults = PIANO_CP_FAULT_HW;}},
  {"the stage off, the input current gone, the bus at 5 V", PIANO_CPS_EXIT_SOURCE_LOST, Retry, [](Bench &b) {fellTo5V(b, 1, 0x20);}},
  {"pump stopped by itself, no flag", PIANO_CPS_EXIT_PUMP_FAULT, Retry, [](Bench &b) {b.d.switching = 0;}},
  {"loop deadline missed", PIANO_CPS_EXIT_WATCHDOG, Retry, [](Bench &b) {b.d.faults = PIANO_CP_FAULT_KICK_LATE;}},
  {"pack A 7 A", PIANO_CPS_EXIT_CELL_OCP, Retry, [](Bench &b) {b.y.ibat_a_ma = 7000;}},
  {"pack A -7 A", PIANO_CPS_EXIT_CELL_OCP, Retry, [](Bench &b) {b.y.ibat_a_ma = -7000;}},
  {"pack A above 9 A", PIANO_CPS_EXIT_CELL_OCP, Replug, [](Bench &b) {b.y.ibat_a_ma = 9001;}},
  {"pack B above 7 A", PIANO_CPS_EXIT_CELL_OCP, Replug, [](Bench &b) {b.y.ibat_b_ma = 7001;}},
  {"relative input", PIANO_CPS_EXIT_BUS_HIGH, Retry, [](Bench &b) {b.d.adc.ibus_ma = 4501;}},
  {"absolute input", PIANO_CPS_EXIT_BUS_HIGH, Replug, [](Bench &b) {b.d.adc.ibus_ma = 7000;}},
  {"bus 11 V", PIANO_CPS_EXIT_BUS_HIGH, Replug, [](Bench &b) {b.d.adc.vbus_mv = 11000;}},
  {"bus above the stage", PIANO_CPS_EXIT_BUS_HIGH, Retry, [](Bench &b) {b.d.adc.vbus_mv = 2 * 3900 + 1201;}},
  {"authentication gone", PIANO_CPS_EXIT_AUTH_LOST, Replug, [](Bench &b) {b.y.pd_authenticated = 0;}},
  {"verified reads 0", PIANO_CPS_EXIT_AUTH_LOST, Replug, [](Bench &b) {b.d.mipps_verified = 0;}},
  {"VERIFY_PROCESS set", PIANO_CPS_EXIT_AUTH_LOST, Replug, [](Bench &b) {b.y.verify_idle = 0;}},
  {"11 errors", PIANO_CPS_EXIT_ERRORS, Retry, [](Bench &b) {b.s.errors = PIANO_CPS_ERRORS_MAX;}},
  {"cell 4551 mV", PIANO_CPS_EXIT_TAPER, Tail, [](Bench &b) {b.y.vbat_max_mv = 4551;}},
  {"cell 3449 mV", PIANO_CPS_EXIT_CELL_LOW, Retry, [](Bench &b) {b.y.vbat_min_mv = 3449;}},
};

static void exits() {
  bool seen[PIANO_CPS_EXIT_REASONS] = {};
  for (const Exit &e : kExit) {
    Bench b;
    CHECKN(b.toCC(), e.what);
    b.ticks(30);
    const size_t words = b.words.size();
    b.fault = e.f;
    b.tick();
    b.fault = nullptr; b.d.faults = 0;
    seen[e.why] = true;
    CHECKN(b.s.state == PIANO_CPS_STOPPING && b.p.out.action == PIANO_CP_ACT_STOP, e.what);
    if (b.s.exit_reason != e.why) std::printf("  %s: exit %s, want %s\n", e.what, piano_cp_exit_name(b.s.exit_reason), piano_cp_exit_name(e.why));
    CHECKN(b.p.exit_reason == e.why && b.words.size() == words && !b.p.handback && !b.p.sleep_ready, e.what);
    b.y.no_temp = b.y.sleep_pending = b.y.health_hold = b.y.source_loan = b.y.safety_stop = b.y.mipps_cleanup_pending = 0;
    b.y.t_warm_dc = 260; b.y.t_cool_dc = 250; b.y.t_conn_dc = b.y.t_skin_dc = 300; b.y.conn_valid = 1;
    b.y.gauges_valid = b.y.cells_valid = b.y.pd_authenticated = b.y.verify_idle = b.d.mipps_verified = b.y.mca_ready = 1;
    b.y.apdo_ma = 6000; b.y.vbat_max_mv = 3900; b.y.vbat_min_mv = 3890; b.d.adc.tdie_dc = 600; b.y.ibat_a_ma = b.y.ibat_b_ma = 600;
    for (int i = 0; i < 20 && b.s.state == PIANO_CPS_STOPPING; ++i) b.tick();
    // proven off, the driver's 500 ms guard, then the request handed back once
    CHECKN(b.handbacks == 1 && !b.handbackWhileOn && !b.d.switching, e.what);
    CHECKN(b.s.exits[e.why] == 1, e.what);
    CHECKN((b.s.state == PIANO_CPS_LATCHED) == (e.after == Replug), e.what);
    const uint64_t ended = b.now;
    if (e.after == Replug) {
      b.ticks(3000);
      CHECKN(b.s.state == PIANO_CPS_LATCHED && b.s.sessions == 1 && b.s.gate == PIANO_CPS_GATE_LATCHED && b.p.sleep_ready, e.what);
      ++b.y.attach_seq; b.source();
      b.tick();
      CHECKN(b.p.events & PIANO_CPS_EV_UNLATCHED, e.what);
    }
    if (e.after == Tail) {
      b.ticks(3000);
      CHECKN(b.s.state == PIANO_CPS_IDLE && b.s.sessions == 1 && b.s.gate == PIANO_CPS_GATE_TAIL && b.p.sleep_ready, e.what);
      b.y.soc_pct -= 3;                         // a recharge: at once
    }
    const uint64_t from = e.after == Retry ? ended : b.now;
    CHECKN(b.until(PIANO_CPS_BUCK_HOLD, 40000), e.what);
    CHECKN(b.s.route.quick == (e.after == Retry), e.what);
    CHECKN(e.after != Retry || b.now <= from + 4000, e.what);
    CHECKN(e.after != Tail || b.now <= from + 200, e.what);
    CHECKN(e.after != Clean || b.now <= ended + 4000, e.what);
    CHECKN(b.toCC() && b.s.sessions == 2 && b.s.carried == 2, e.what);
  }
  // the reasons with a scenario of their own below
  for (int r : {PIANO_CPS_EXIT_DETACH, PIANO_CPS_EXIT_BUCK, PIANO_CPS_EXIT_OPEN_FAIL, PIANO_CPS_EXIT_ENABLE_FAIL, PIANO_CPS_EXIT_START_FAIL,
                PIANO_CPS_EXIT_STUCK, PIANO_CPS_EXIT_LOST, PIANO_CPS_EXIT_STALL, PIANO_CPS_EXIT_ENTRY_EXHAUSTED}) seen[r] = true;
  for (int r = 1; r < PIANO_CPS_EXIT_REASONS; ++r) {CHECKN(seen[r], piano_cp_exit_name(r)); CHECK(std::strcmp(piano_cp_exit_name(r), "?"));}
  // the pump lost by the driver: latched, and a replug does not help while it stays lost
  {Bench b; CHECK(b.toCC()); b.fault = [](Bench &x) {x.d.lost = 1;}; b.ticks(10); CHECK(b.s.state == PIANO_CPS_LATCHED && b.s.exits[PIANO_CPS_EXIT_LOST] == 1);
   ++b.y.attach_seq; b.ticks(5); CHECK(b.s.state == PIANO_CPS_LATCHED);
   b.fault = nullptr; b.d.lost = 0; ++b.y.attach_seq; b.source(); CHECK(b.toCC());}
}

// A cause that stays: how many sessions one attach may cost, in an hour. The first three follow each other at once; then the
// fixed contract goes first and the tries come from it, 30 s apart at least: eleven in all without a delivery (the Linux port's
// total budget), without a quota once one carried. Five failures of the chip itself latch, whatever it carried. A replug renews
// all of it.
static void bounded() {
  struct Row {const char *what; int why; unsigned most; void (*setup)(Bench &); void (*f)(Bench &);};
  const Row rows[] = {
    {"11-24: the source gives 100 mA and stays there", PIANO_CPS_EXIT_OPEN_FAIL, 5, [](Bench &b) {b.capMa = 100;}, nullptr},
    {"opens, then falls to 100 mA", PIANO_CPS_EXIT_STALL, 5, nullptr, [](Bench &b) {b.capMa = b.s.state == PIANO_CPS_CC ? 100 : 100000;}},
    {"the PPS word never taken", PIANO_CPS_EXIT_START_FAIL, 11, [](Bench &b) {b.ack = false;}, [](Bench &b) {if (b.s.state == PIANO_CPS_IDLE) b.y.volt_pending = 0;}},
    {"the bus never follows the word", PIANO_CPS_EXIT_START_FAIL, 11, [](Bench &b) {b.busFollows = false;}, nullptr},
    {"the buck never pauses", PIANO_CPS_EXIT_BUCK, 11, [](Bench &b) {b.buckObeys = false;}, nullptr},
    {"CHG_EN never reads set", PIANO_CPS_EXIT_ENABLE_FAIL, 11, nullptr, [](Bench &b) {b.d.switching = 0; b.d.stop_proven = 1;}},
    {"the bus collapses at every start", PIANO_CPS_EXIT_SOURCE_LOST, 0, nullptr, [](Bench &b) {if (b.s.state == PIANO_CPS_CC) b.d.adc.vbus_mv = 300;}},
    {"I2C fails in every session", PIANO_CPS_EXIT_I2C, 11, nullptr, [](Bench &b) {if (b.s.state == PIANO_CPS_OPENING) b.d.faults = PIANO_CP_FAULT_BUS;}},
    {"the loop misses its deadline every time", PIANO_CPS_EXIT_WATCHDOG, 5, nullptr, [](Bench &b) {if (b.s.state == PIANO_CPS_OPENING) b.d.faults = PIANO_CP_FAULT_KICK_LATE;}},
    {"the stage turns itself off every time", PIANO_CPS_EXIT_PUMP_FAULT, 5, nullptr, [](Bench &b) {if (b.s.state == PIANO_CPS_OPENING) b.d.switching = 0;}},
    {"a flagged SC8541 fault", PIANO_CPS_EXIT_PUMP_FAULT, 5, nullptr, [](Bench &b) {if (b.s.state == PIANO_CPS_CC) b.d.faults = PIANO_CP_FAULT_HW;}},
    {"the bus rises above the stage every time", PIANO_CPS_EXIT_BUS_HIGH, 0, nullptr, [](Bench &b) {if (b.s.state == PIANO_CPS_CC) b.d.adc.vbus_mv = 2 * 3900 + 1201;}},
    {"gauge lost in every session", PIANO_CPS_EXIT_GAUGE, 0, nullptr, [](Bench &b) {b.y.cells_valid = b.s.state != PIANO_CPS_CC;}},
    {"a register read back wrong in a session", PIANO_CPS_EXIT_PUMP_FAULT, 1, nullptr, [](Bench &b) {if (b.s.state == PIANO_CPS_CC) b.d.faults = PIANO_CP_FAULT_READBACK;}},
    {"pack B above 7 A", PIANO_CPS_EXIT_CELL_OCP, 1, nullptr, [](Bench &b) {if (b.s.state == PIANO_CPS_CC) b.y.ibat_b_ma = 7100;}},
    {"the pump's bus at 7 A", PIANO_CPS_EXIT_BUS_HIGH, 1, nullptr, [](Bench &b) {if (b.s.state == PIANO_CPS_CC) b.d.adc.ibus_ma = 7000;}},
  };
  for (const Row &r : rows) {
    Bench b;
    if (r.setup) r.setup(b);
    b.fault = r.f;
    uint64_t last = 0;
    unsigned starts = 0;
    for (unsigned i = 0; i < 36000; ++i) {
      b.tick();
      if (!(b.p.events & PIANO_CPS_EV_START)) continue;
      CHECKN(starts < 3 || b.now - last >= 30000, r.what);
      last = b.now; ++starts;
      if (!r.most && starts == 12) break;
    }
    if (!r.most) {
      CHECKN(starts == 12 && b.s.exits[r.why] == 11 && !b.s.total_errors && !b.s.chip_errors && !b.handbackWhileOn, r.what);
      continue;
    }
    CHECKN(starts == r.most && b.s.sessions == starts && b.s.exits[r.why] == starts, r.what);
    CHECKN((b.s.state == PIANO_CPS_LATCHED || b.s.gate == PIANO_CPS_GATE_EXHAUSTED) && !b.d.switching && b.p.sleep_ready && !b.handbackWhileOn, r.what);
    std::printf("  %-48s %-11s %2u session(s) in an hour\n", r.what, piano_cp_exit_name(r.why), starts);
    b.fault = nullptr; b.ack = b.busFollows = b.buckObeys = true; b.capMa = 100000;
    b.y.t_warm_dc = 260; b.y.t_conn_dc = 300; b.y.cells_valid = 1; b.y.ibat_a_ma = b.y.ibat_b_ma = 600;
    ++b.y.attach_seq; b.source();
    CHECKN(b.toCC(), r.what);
  }
}

// Who gave up, the source or the chip? The stage goes off by itself for both. The source: the flags name the input alone, and VBUS is gone
// from under a request still in force. Nothing of that is the chip's: no count, no latch however often, the next session as soon as ever.
static void inputFell() {
  static const uint8_t protect[] = PIANO_CP_PROTECTION_MASKS, input[] = PIANO_CP_INPUT_FELL_MASKS;
  // one such end of a session that carried current: why it ended, and how the counts stand
  const auto end = [](Bench &b, std::function<void(Bench &)> first, std::function<void(Bench &)> later = nullptr) {
    CHECK(b.toCC());
    b.ticks(30);
    b.fault = std::move(first);
    b.tick();
    CHECK(b.s.state == PIANO_CPS_STOPPING && b.p.out.action == PIANO_CP_ACT_STOP);   // whoever it was: the pump is told to stop at once
    b.fault = std::move(later);
    for (int i = 0; i < 20 && b.s.state == PIANO_CPS_STOPPING; ++i) b.tick();
    b.fault = nullptr;
    return int(b.s.exit_reason);
  };
  for (unsigned reg = 0; reg < PIANO_CP_STAT_BYTES; ++reg)
    for (unsigned bit = 0; bit < 8; ++bit) {
      const uint8_t m = uint8_t(1u << bit);
      if (!(protect[reg % 5] & m)) continue;
      const bool source = input[reg % 5] & m;
      Bench b;
      const int why = end(b, [=](Bench &x) {fellTo5V(x, reg, m);});
      CHECK(why == (source ? PIANO_CPS_EXIT_SOURCE_LOST : PIANO_CPS_EXIT_PUMP_FAULT));
      CHECK(b.s.chip_errors == (source ? 0 : 1) && b.s.total_errors == b.s.chip_errors);
    }
  {Bench b; CHECK(end(b, [](Bench &x) {fellTo5V(x, 0, 0);}) == PIANO_CPS_EXIT_SOURCE_LOST && !b.s.chip_errors);}   // no flag left to read
  // the two bits by their place: IBUS_UCP_FALL in 0x14 and 0x19, VBUS_ERRLO in 0x17 and 0x1c; known in the pass that stops, for the log
  for (const auto &at : {std::pair{1u, 0x20}, std::pair{6u, 0x20}, std::pair{4u, 0x08}, std::pair{9u, 0x08}}) {
    Bench b;
    CHECK(b.toCC());
    b.ticks(30);
    b.fault = [&](Bench &x) {fellTo5V(x, at.first, uint8_t(at.second));};
    b.tick();
    CHECK((b.p.events & PIANO_CPS_EV_EXIT) && b.p.exit_reason == PIANO_CPS_EXIT_SOURCE_LOST && b.p.exit_faults == PIANO_CP_FAULT_HW);
  }
  // a fault of the chip beside them stays one
  for (const uint32_t f : {uint32_t(PIANO_CP_FAULT_READBACK), uint32_t(PIANO_CP_FAULT_STOP_STUCK)}) {
    Bench b;
    CHECK(end(b, [=](Bench &x) {fellTo5V(x, 1, 0x20); x.d.faults |= f;}) != PIANO_CPS_EXIT_SOURCE_LOST && b.s.state == PIANO_CPS_LATCHED);
  }
  // the same flags while the source keeps its voltage, a status that was not read, and a reading of VBUS that is not there: the chip's
  {Bench b; CHECK(end(b, [](Bench &x) {fellTo5V(x, 1, 0x20, 2 * 3900 + 200);}) == PIANO_CPS_EXIT_PUMP_FAULT && b.s.chip_errors == 1);}
  {Bench b; CHECK(end(b, [](Bench &x) {fellTo5V(x, 1, 0x20); x.d.stat_valid = 0;}) == PIANO_CPS_EXIT_PUMP_FAULT && b.s.chip_errors == 1);}
  {Bench b; b.fault = nullptr; CHECK(end(b, [](Bench &x) {fellTo5V(x, 1, 0x20); x.d.adc.valid = 0;}) == PIANO_CPS_EXIT_PUMP_FAULT && b.s.chip_errors == 1);}
  // a tenth under twice the cells is the line: 7020 mV at 3.9 V
  {Bench b; CHECK(end(b, [](Bench &x) {fellTo5V(x, 1, 0x20, 7019);}) == PIANO_CPS_EXIT_SOURCE_LOST);}
  {Bench b; CHECK(end(b, [](Bench &x) {fellTo5V(x, 1, 0x20, 7020);}) == PIANO_CPS_EXIT_PUMP_FAULT);}
  // the stage is off first and the bus seen to fall a pass later: known by the time the session is counted
  {Bench b;
   CHECK(end(b, [](Bench &x) {fellTo5V(x, 1, 0x20, 7800);},
             [](Bench &x) {x.d.adc.valid = 1u << PIANO_CP_ADC_VBUS; x.d.adc.vbus_mv = 5043;}) == PIANO_CPS_EXIT_SOURCE_LOST);
   CHECK(!b.s.chip_errors && b.s.exits[PIANO_CPS_EXIT_SOURCE_LOST] == 1 && !b.s.exits[PIANO_CPS_EXIT_PUMP_FAULT]);}
  // ... but a flag of the chip's own stays one, whatever the bus does afterwards
  {Bench b;
   CHECK(end(b, [](Bench &x) {fellTo5V(x, 1, 0x80, 7800);},
             [](Bench &x) {x.d.adc.valid = 1u << PIANO_CP_ADC_VBUS; x.d.adc.vbus_mv = 5043;}) == PIANO_CPS_EXIT_PUMP_FAULT && b.s.chip_errors == 1);}
  // the plug pulled: the pump sees the bus go first, the connector says so before the session is counted
  {Bench b;
   CHECK(end(b, [](Bench &x) {fellTo5V(x, 1, 0x20, 1200);}, [](Bench &x) {x.y.attached = x.y.physical_sink = 0;}) == PIANO_CPS_EXIT_DETACH);
   CHECK(!b.s.chip_errors && !b.s.total_errors);}
  // a transfer that failed in the same pass does not latch a source's stop; beside a flag of the chip it does, as before
  {Bench b; CHECK(end(b, [](Bench &x) {fellTo5V(x, 1, 0x20); x.d.faults |= PIANO_CP_FAULT_BUS;}) == PIANO_CPS_EXIT_SOURCE_LOST && b.s.state == PIANO_CPS_IDLE);}
  {Bench b; CHECK(end(b, [](Bench &x) {fellTo5V(x, 1, 0x80); x.d.faults |= PIANO_CP_FAULT_BUS;}) == PIANO_CPS_EXIT_PUMP_FAULT && b.s.state == PIANO_CPS_LATCHED);}
  // a charger that lowers its offer every two minutes, twelve times on one attachment
  Bench warm;
  uint64_t slowest = 0;
  for (unsigned n = 1; n <= 12; ++n) {
    CHECK(end(warm, [](Bench &x) {fellTo5V(x, 1, 0x20);}) == PIANO_CPS_EXIT_SOURCE_LOST);
    const uint64_t off = warm.now;
    CHECK(warm.s.state == PIANO_CPS_IDLE && !warm.s.chip_errors && !warm.s.total_errors && warm.s.exits[PIANO_CPS_EXIT_SOURCE_LOST] == n);
    CHECK(warm.toCC());
    slowest = std::max(slowest, warm.now - off);
    warm.ticks(1200);
    CHECK(warm.s.state == PIANO_CPS_CC);
  }
  CHECK(slowest <= 6000 && warm.s.sessions == 13);
  std::printf("  another list every two minutes: 12 stops, no count, the pump carries again after %llu ms at most\n", (unsigned long long)slowest);
}

// 2026-11-24: a source that stays at about 100 mA. In the opening it never reaches 600 mA; in CC 5 s without it end the session.
static void stall() {
  Bench b;
  CHECK(b.toCC());
  b.ticks(50);
  b.capMa = 100;
  const uint64_t from = b.now;
  while (b.s.state == PIANO_CPS_CC && b.now < from + 20000) b.tick();
  CHECK(b.s.exit_reason == PIANO_CPS_EXIT_STALL && b.now - from >= 6300 && b.now - from <= 7000);
  CHECK(b.until(PIANO_CPS_IDLE, 3000) && b.handbacks == 1);
  // A short current dip with a controlled return stays below the
  // independent trip. An abrupt return above it must stop immediately.
  Bench surge;
  CHECK(surge.toCC());
  surge.capMa = 100; surge.ticks(40); surge.capMa = 100000; surge.tick();
  CHECK(surge.p.exit_reason == PIANO_CPS_EXIT_BUS_HIGH);
  Bench c;
  CHECK(c.toCC());
  for (int n = 0; n < 5; ++n) {c.capMa = 100; c.ticks(40); c.capMa = 3800; c.ticks(40);}
  if (c.s.state != PIANO_CPS_CC || c.s.total_errors) std::printf("  dips: %s last %s errors %u\n", piano_cp_state_name(c.s.state), piano_cp_exit_name(c.s.exit_reason), c.s.total_errors);
  CHECK(c.s.state == PIANO_CPS_CC && !c.s.total_errors);
}

// The battery's temperature and voltage inside a session: what each step does to the target, and where the pump leaves.
static void batterySteps() {
  Bench b;
  CHECK(b.toCC());
  b.ticks(100);
  const uint32_t full = b.s.ibat_target_ma;
  for (int dc = 300; dc < 550; dc += 10) {
    b.y.t_warm_dc = dc; b.ticks(10);
    CHECK(b.s.state == PIANO_CPS_CC && b.s.ibat_target_ma == (dc < 480 ? full : 4320));   // no step of ours at 42 or 45 C
  }
  b.y.t_warm_dc = 549; b.ticks(10);
  CHECK(b.s.state == PIANO_CPS_CC);
  b.y.t_warm_dc = 550; b.tick();
  CHECK(b.s.state == PIANO_CPS_STOPPING && b.s.exit_reason == PIANO_CPS_EXIT_TBAT && b.p.out.action == PIANO_CP_ACT_STOP);
  // stock's hysteresis: no restart from 55 down to 53, one below it
  for (int dc : {550, 549, 540, 530}) {b.y.t_warm_dc = dc; b.ticks(100); CHECK(b.s.state == PIANO_CPS_IDLE && b.s.sessions == 1);}
  CHECK(b.s.gate == PIANO_CPS_GATE_BATTERY_TEMP);
  b.y.t_warm_dc = 529; CHECK(b.until(PIANO_CPS_CC, 10000) && b.s.sessions == 2);
  // 48-55 C: stock's warm row, 4320 mA through the pump until the cells reach 4060 mV; there until below 46 C
  {
    Bench w;
    w.y.t_warm_dc = 480;
    CHECK(w.toCC());
    w.ticks(200);
    CHECK(w.s.state == PIANO_CPS_CC && w.s.ibat_target_ma == 4320);
    w.y.vbat_max_mv = 4061; w.tick();
    CHECK(w.p.exit_reason == PIANO_CPS_EXIT_TBAT && w.p.out.action == PIANO_CP_ACT_STOP);
    w.y.vbat_max_mv = 4050; w.y.vbat_min_mv = 4040; w.y.t_warm_dc = 470; w.ticks(200);
    CHECK(w.s.state == PIANO_CPS_IDLE && w.s.gate == PIANO_CPS_GATE_BATTERY_TEMP && w.s.sessions == 1);
    w.y.t_warm_dc = 459;
    CHECK(w.toCC() && w.s.sessions == 2 && !w.s.route.quick);
    w.ticks(200);
    CHECK(w.s.ibat_target_ma > 8000);
  }
  // the stock rows below: 18 C 12 A, 13 C 7100 mA, 8 C 4320 mA
  struct Cold {int dc; uint32_t most;};
  for (const Cold &c : {Cold{170, 7100}, Cold{120, 4320}, Cold{85, 4320}}) {
    Bench k;
    k.y.t_cool_dc = c.dc; k.y.t_warm_dc = c.dc + 5;
    CHECK(k.toCC());
    k.ticks(200);
    CHECK(k.s.state == PIANO_CPS_CC && k.s.ibat_target_ma <= c.most && k.s.ibat_target_ma > 1500);
  }
  // the cell-voltage stop: above the float of the profile in force the pump leaves at once
  for (int mv : {4481, 4500, 4551}) {
    Bench v;
    v.y.soc_pct = 95 - 6;
    CHECK(v.toCC());
    v.y.t_cool_dc = 120; v.y.t_warm_dc = 200;   // the cold profile: 4480 mV
    v.y.vbat_max_mv = mv;
    v.tick();
    CHECK(v.s.exit_reason == PIANO_CPS_EXIT_TAPER && v.p.out.action == PIANO_CP_ACT_STOP);
  }
}

// CV, the taper and the hand-back: the buck finishes the charge; no second pump session before a recharge or a replug.
static void taper() {
  Bench b;
  CHECK(b.toCC());
  for (int mv = 3900; mv <= 4540 && b.s.state != PIANO_CPS_STOPPING && b.s.state != PIANO_CPS_LATCHED; mv += 5) {
    b.y.vbat_max_mv = mv; b.y.vbat_min_mv = mv - 8;
    b.ticks(20);
    CHECK(b.s.state == PIANO_CPS_CC || b.s.state == PIANO_CPS_CV || b.s.state == PIANO_CPS_STOPPING || b.s.state == PIANO_CPS_LATCHED);
  }
  for (int i = 0; i < 2000 && b.s.state == PIANO_CPS_CV; ++i) b.tick();
  CHECK(std::find(b.states.begin(), b.states.end(), uint8_t(PIANO_CPS_CV)) != b.states.end());
  CHECK(b.s.exit_reason == PIANO_CPS_EXIT_TAPER);
  CHECK(b.until(PIANO_CPS_IDLE, 3000));
  CHECK(b.handbacks == 1 && !b.handbackWhileOn && b.s.exits[PIANO_CPS_EXIT_TAPER] == 1 && !b.aboveCeiling);
  b.tick();
  CHECK(!b.p.owns_volt && b.p.sleep_ready && !b.s.total_errors);
  b.y.vbat_max_mv = 4300; b.ticks(3000);
  CHECK(b.s.sessions == 1 && b.s.gate == PIANO_CPS_GATE_TAIL);
  ++b.y.attach_seq; b.source(); b.y.vbat_max_mv = 3900; b.y.vbat_min_mv = 3890;
  CHECK(b.toCC());
}

// The cable pulled and put back in every state, slowly and faster than a poll.
static void replug() {
  for (int state = PIANO_CPS_BUCK_HOLD; state <= PIANO_CPS_LATCHED; ++state)
    for (bool seen : {true, false}) {
      Bench b;
      const char *name = piano_cp_state_name(state);
      if (state == PIANO_CPS_STOPPING || state == PIANO_CPS_LATCHED) {
        CHECKN(b.toCC(), name);
        b.d.faults = PIANO_CP_FAULT_READBACK; b.run();
        if (state == PIANO_CPS_LATCHED) CHECKN(b.until(state), name);
      } else if (state == PIANO_CPS_CV) {
        CHECKN(b.toCC(), name);
        b.y.vbat_max_mv = 4505; CHECKN(b.until(state, 5000), name);
      } else {
        CHECKN(b.until(state), name);
      }
      const size_t words = b.words.size();
      const unsigned started = b.s.sessions;
      if (seen) {b.y.attached = b.y.physical_sink = 0; b.y.mca_ready = b.y.pd_authenticated = b.d.mipps_done = b.d.mipps_verified = 0; b.ticks(20);}
      ++b.y.attach_seq;
      b.y.attached = b.y.physical_sink = 1; b.source();
      b.y.pd_authenticated = b.d.mipps_done = b.d.mipps_verified = 0;   // the new adapter is not authenticated yet
      b.ticks(100);
      CHECKN(b.s.state == PIANO_CPS_IDLE && !b.d.switching && b.words.size() == words && b.s.gate == PIANO_CPS_GATE_AUTH, name);
      CHECKN(b.s.sessions == started && !b.s.total_errors && !b.handbackWhileOn, name);
      b.y.pd_authenticated = b.d.mipps_done = b.d.mipps_verified = 1; b.y.vbat_max_mv = 3900; b.y.vbat_min_mv = 3890;
      CHECKN(b.toCC() && b.s.sessions == started + 1, name);
    }
  // a timed re-link on the same cable keeps what the attachment taught; a sleep in CC resumes
  Bench b;
  CHECK(b.toCC());
  b.s.chip_errors = b.s.total_errors = 4;
  ++b.y.service_generation; b.ticks(20);
  CHECK(b.s.chip_errors == 4 && b.s.route.delivered && b.s.exits[PIANO_CPS_EXIT_DETACH] == 1);
}

// The word above 5 A follows the firmware's verified read, each way.
static void verifiedCurrent() {
  Bench b;
  b.fault = [](Bench &x) {x.d.post_start_verified = 0;};
  CHECK(b.toCC());
  b.ticks(300);
  for (uint32_t w : b.words) CHECK((w & 0xffff) * 50 <= 5000);
  b.fault = nullptr;
  b.ticks(300);
  CHECK(b.s.req_ma == 6000);
  b.fault = [](Bench &x) {x.d.post_start_verified = 0;};
  b.ticks(100);
  CHECK(b.s.req_ma == 5000 && b.s.state == PIANO_CPS_CC);   // the renewal steps back, the session goes on
}

// W-558: the row is for the cells. What the system takes beside them, by the pump, the buck and both gauges, is asked on top: after it was
// there for ten seconds, never more of it than there is, and at once no longer when it ends, when one gauge reads low, or where a
// temperature sets the limit.
struct Load {int32_t ma = 0; double b = 1;};
static void feed(Bench &b, const Load *load) {
  b.fault = [load](Bench &x) {
    if (!x.d.switching) return;
    const int32_t gave = 2 * x.d.adc.ibus_ma + (x.y.buck_icl_set_ma ? int32_t(x.y.buck_fcc_set_ma) : 0);
    x.y.ibat_a_ma = std::max(0, gave - load->ma) / 2;
    x.y.ibat_b_ma = int32_t(x.y.ibat_a_ma * load->b);
  };
}
static void systemLoad() {
  Load load;
  Bench b;
  b.y.vbat_max_mv = 4350; b.y.vbat_min_mv = 4340; b.y.soc_pct = 70;
  feed(b, &load);
  CHECK(b.toCC());
  b.ticks(300);
  CHECK(b.s.ibat_target_ma == 9040 && b.s.load_ma == 0);
  const uint32_t none = b.s.ibus_target_ma, fcc = b.y.buck_fcc_set_ma;
  CHECK(none == (9040 - fcc) / 2);
  load.ma = 1200;                               // begins: nothing for 12 steps, all of it after 16
  b.ticks(12 * 7 - 1);
  CHECK(b.s.load_ma == 0 && b.s.ibus_target_ma == none);
  b.ticks(4 * 7 + 2);
  CHECK(b.s.load_ma >= 1190 && b.s.load_ma <= 1200 && b.s.ibat_target_ma == 9040 && b.s.ibus_target_ma >= none + 595 && b.s.ibus_target_ma <= none + 600);
  b.ticks(100);
  CHECK(b.y.ibat_a_ma + b.y.ibat_b_ma <= 9040 && b.y.ibat_a_ma + b.y.ibat_b_ma >= 9040 - 500 && b.s.load_ma <= 1200);
  load.ma = 0;                                  // ends: gone with the second step, and the request goes down
  const uint32_t asked = b.s.req_mv;
  b.ticks(15);
  CHECK(b.s.load_ma == 0 && b.s.ibus_target_ma == none && b.s.req_mv < asked);
  load.ma = 1200; load.b = 1;
  b.ticks(200);
  CHECK(b.s.load_ma >= 1190);
  load.ma = 0;                                  // a gauge that reads low is no load, the lower of both or none
  for (double low : {0.9, 0.5, 0.1, 0.0}) {load.b = low; b.ticks(200); CHECK(b.s.load_ma == 0);}
  load.b = 1;
  load.ma = 20000;                              // both read nothing: nothing is known of a load
  b.ticks(200);
  CHECK(b.y.ibat_a_ma == 0 && b.s.load_ma == 0);
  // short of it for eight seconds in every ten: never counted
  for (unsigned i = 0; i < 1200; ++i) {load.ma = i % 100 < 80 ? 1200 : 0; b.tick(); CHECK(b.s.load_ma <= 1200 && (i < 100 || b.s.load_ma == 0));}
  // where a temperature sets the limit the load stays inside it: the board's skin, a warm, a cool and a cold battery
  for (const auto &hot : {+[](Bench &x) {x.y.t_skin_dc = 430;}, +[](Bench &x) {x.y.t_warm_dc = 490;}, +[](Bench &x) {x.y.t_cool_dc = 170;},
                          +[](Bench &x) {x.y.t_cool_dc = 120;}, +[](Bench &x) {x.y.pack_temps_valid = 1; x.y.pack_dc[0] = 170; x.y.pack_dc[1] = 250;}}) {
    Bench h;
    load.ma = 1200;
    feed(h, &load);
    CHECK(h.toCC());
    h.ticks(300);
    CHECK(h.s.load_ma >= 1100);
    hot(h);
    h.ticks(8);
    CHECK(h.s.state == PIANO_CPS_CC && h.s.load_ma == 0 && 2 * h.s.ibus_target_ma <= h.s.ibat_target_ma);
  }
  // and up to the limit of a skin that is warm, when the row is the lower one
  unsigned part = 0;
  for (int dc = 330; dc <= 450; dc += 5) {
    Bench h;
    load.ma = 2500;
    h.y.vbat_max_mv = 4350; h.y.vbat_min_mv = 4340; h.y.t_skin_dc = dc;
    feed(h, &load);
    CHECK(h.toCC());
    h.ticks(400);
    PianoSkinStage stage{};
    const uint32_t most = piano_cp_wired_limit(piano_skin_level(&stage, 1, dc, 0));
    CHECK(h.s.ibat_target_ma <= most && (most == PIANO_CPS_IBAT_MAX_MA || h.s.ibat_target_ma + h.s.load_ma <= most));
    part += h.s.load_ma && h.s.ibat_target_ma + h.s.load_ma == most;
  }
  CHECK(part);
  // another session starts without the last one's load
  load.ma = 1200; b.ticks(300);
  CHECK(b.s.load_ma >= 1190);
  b.y.sleep_pending = 1; CHECK(b.until(PIANO_CPS_IDLE, 10000));
  b.y.sleep_pending = 0; CHECK(b.toCC());
  CHECK(b.s.sessions == 2 && b.s.load_ma == 0);
  for (unsigned i = 0; i < 90; ++i) {b.tick(); CHECK(b.s.load_ma == 0);}   // its ten seconds begin anew
}

// Project each measured pack's share before raising the combined vote. Keep the
// balanced ladder intact and require another valid sample after losing a gauge.
static void packShare() {
  for (bool highA : {false, true}) {
    Bench b;
    CHECK(b.toCC());
    b.fault = [highA](Bench &x) {
      x.y.ibat_a_ma = highA ? 5400 : 1800;
      x.y.ibat_b_ma = highA ? 1800 : 5400;
    };
    const size_t first = b.words.size();
    b.ticks(100);
    CHECK(b.s.state == PIANO_CPS_CC && b.s.ibat_target_ma == 9333 && b.s.req_ma == 4650);
    CHECK(b.words.size() > first);
    for (size_t i = first; i < b.words.size(); ++i) CHECK((b.words[i] & 0xffff) * 50 <= 4650);
    b.y.cells_valid = 0;
    b.tick();
    CHECK(b.p.out.action == PIANO_CP_ACT_STOP && b.p.exit_reason == PIANO_CPS_EXIT_GAUGE);
    b.d.stop_proven = 0;
    b.pumpObeys = false;
    b.ticks(10);
    CHECK(!b.handbacks && !b.p.sleep_ready && b.p.owns_volt);
    b.d.stop_proven = 1;
    b.tick();
    CHECK(b.handbacks == 1 && !b.handbackWhileOn && !b.p.sleep_ready);
    b.ticks(600);   // past its slot: a slot is not spent on a gate that is closed
    CHECK(b.s.sessions == 1 && b.s.gate == PIANO_CPS_GATE_GAUGES && !b.s.route.reserved && !b.s.route.attempts);
    b.pumpObeys = true;
    b.y.cells_valid = 1;
    b.fault = nullptr;
    CHECK(b.toCC() && b.s.sessions == 2);
    b.ticks(100);
    CHECK(b.s.req_ma == 6000 && b.s.buck_step == 4);
  }
}

static void stuck() {
  Bench b;
  CHECK(b.toCC());
  b.pumpObeys = false;   // CHG_EN keeps reading set
  b.y.health_hold = 1;
  b.tick();
  CHECK(b.s.state == PIANO_CPS_STOPPING);
  b.ticks(100);
  CHECK(b.s.state == PIANO_CPS_STOPPING && b.s.exit_reason == PIANO_CPS_EXIT_STUCK && !b.handbacks && !b.p.sleep_ready);
  CHECK(b.count(PIANO_CP_ACT_STOP) >= 15);   // asked again every 500 ms; the source is held while the pump may still switch
  b.pumpObeys = true;
  b.ticks(20);
  CHECK(b.s.state == PIANO_CPS_LATCHED && b.handbacks == 1 && !b.handbackWhileOn);
  Bench g;
  CHECK(g.toCC());
  g.y.health_hold = 1; g.ticks(2);
  g.d.faults = PIANO_CP_FAULT_STOP_STUCK; g.ticks(10);   // the driver's guard found it still set
  CHECK(g.s.state == PIANO_CPS_LATCHED && g.s.exits[PIANO_CPS_EXIT_STUCK] == 1);
}

static void derate() {
  Bench b;
  CHECK(b.toCC());
  b.ticks(200);
  const uint32_t full = b.s.derate_ma;
  b.d.adc.tdie_dc = 1199; b.ticks(20);
  CHECK(b.s.derate_ma == full);
  const uint32_t before = b.s.ibus_target_ma;
  b.d.adc.tdie_dc = 1200; b.ticks(7);
  CHECK(b.s.derate_ma == before - 200);
  b.ticks(300);
  CHECK(b.s.state == PIANO_CPS_CC && b.s.derate_ma == 1000 && !b.s.total_errors);
  b.d.adc.tdie_dc = 1140; b.ticks(7);
  CHECK(b.s.derate_ma == 1050);              // back a quarter as fast
  // one pack far above its share
  Bench o;
  CHECK(o.toCC());
  o.ticks(50);
  o.fault = [](Bench &x) {x.y.ibat_a_ma = 6900; x.y.ibat_b_ma = 100; x.y.t_skin_dc = 390;};
  o.ticks(14);
  CHECK(o.s.state == PIANO_CPS_CC && o.s.ibat_target_ma < 8000);   // below 7 A: the share lowers the target, no stop
  o.fault = [](Bench &x) {x.y.ibat_a_ma = 7000; x.y.ibat_b_ma = 100;};
  o.tick();
  CHECK(o.p.exit_reason == PIANO_CPS_EXIT_CELL_OCP && o.p.out.action == PIANO_CP_ACT_STOP);
}

static void allowlist() {
  const auto word = [](uint32_t mv, uint32_t ma) {return (mv / 20) << 16 | ma / 50;};
  CHECK(!piano_cp_write_allowed(PIANO_CHG_PPS, word(5980, 3000), 4));
  CHECK(piano_cp_write_allowed(PIANO_CHG_PPS, word(6000, 3000), 4));
  CHECK(piano_cp_write_allowed(PIANO_CHG_PPS, word(8100, 5000), 4) && piano_cp_write_allowed(PIANO_CHG_PPS, word(11000, 6000), 4));
  CHECK(!piano_cp_write_allowed(PIANO_CHG_PPS, word(11020, 5000), 4) && !piano_cp_write_allowed(PIANO_CHG_PPS, word(4980, 5000), 4));
  CHECK(!piano_cp_write_allowed(PIANO_CHG_PPS, word(9000, 6050), 4) && !piano_cp_write_allowed(PIANO_CHG_PPS, word(9000, 950), 4));
  CHECK(!piano_cp_write_allowed(PIANO_CHG_PPS, word(9000, 5000), 2));
  CHECK(!piano_cp_write_allowed(PIANO_CHG_ICL, 3000, 4) && !piano_cp_write_allowed(PIANO_CHG_PD_FIXED, 9000, 4));
}

static void sleepHandover() {
  Bench b;
  CHECK(b.toCC());
  b.pumpObeys = false;
  b.y.sleep_pending = 1; b.tick();
  CHECK(b.s.state == PIANO_CPS_STOPPING && !b.p.sleep_ready);
  b.d.switching = 0; b.d.stop_proven = 1; b.tick();
  CHECK(!b.handbacks && !b.p.sleep_ready);     // the 500 ms guard
  b.ticks(6);
  CHECK(b.handbacks == 1);
  b.tick();
  CHECK(b.p.sleep_ready);
  b.y.awake = 0; b.ticks(20);
  b.y.awake = 1; b.y.sleep_pending = 0; b.pumpObeys = true; b.source();
  b.ticks(20); CHECK(b.s.state == PIANO_CPS_IDLE);
  CHECK(b.toCC() && !b.s.total_errors);
}

// Tablet 2, 2027-01-01 from 19:19:49: 3.6-10 V 4.95 A and 3.6-11 V 4.85 A. The session took the first and stood at 10000 mV to the end of
// the record: 2.3 A on the pump where 2.76 A were wanted, 7 A into the cells where their row allows 9.
static void climbsIntoTheOtherRow() {
  struct Row {uint32_t lo, hi, ma;};
  // the choice CpMcaObservation::fill makes (cp_mca_host: rowAbove)
  const auto offer = [](Bench &b, Row a, Row c) {
    b.fault = [=](Bench &x) {
      const bool in = x.s.req_mv <= a.hi && x.s.req_ma <= a.ma;
      const Row r = in ? a : c;
      x.y.apdo_min_mv = r.lo; x.y.apdo_max_mv = r.hi; x.y.apdo_ma = r.ma;
      x.y.apdo_over_mv = in ? c.hi : 0; x.y.apdo_over_ma = in ? c.ma : 0;
    };
  };
  const auto run = [&](Bench &b, Row a, Row c, int32_t drop) {
    b.y.vbat_max_mv = 4400; b.y.vbat_min_mv = 4395;
    offer(b, a, c);
    CHECK(b.toCC());
    b.ticks(50);
    while (b.dropMv < drop) {b.dropMv += 20; b.ticks(20);}        // the cells fill, the cable warms
    b.ticks(300);
    CHECK(b.s.state == PIANO_CPS_CC && !b.aboveCeiling && !b.pendingWrites);
  };
  const Row ten{3600, 10000, 4950}, eleven{3600, 11000, 4850};
  const auto words = [](const Bench &b, unsigned from) {
    unsigned turns = 0;
    for (size_t i = from + 1; i < b.words.size(); ++i) turns += (b.words[i] >> 16 > 500) != (b.words[i - 1] >> 16 > 500);
    return turns;
  };
  Bench one; run(one, ten, Row{3600, 10000, 4850}, 700);
  CHECK(one.s.req_mv == 10000 && one.s.req_ma == 4950);
  const int32_t held = one.d.adc.ibus_ma;
  Bench b; run(b, ten, eleven, 700);
  for (size_t i = 1; i < b.words.size(); ++i) CHECK(b.words[i] >> 16 <= 500 || b.words[i - 1] >> 16 >= 500);   // from the row's own end, by 20 mV
  CHECK(b.s.req_mv > 10000 && b.s.req_mv <= 10500 && b.s.req_ma == 4850 && b.d.adc.ibus_ma > held + 200);
  // The share settles: it asked for a raise, gave it up while the pump made room, and asked again, every 4 s (W-578).
  for (int i = 0; i < 400; ++i) {b.tick(); CHECK(b.s.buck_step == 3 && b.d.adc.ibus_ma >= 2650);}
  CHECK(b.d.adc.ibus_ma <= int32_t(b.p.ibus_target_ma) && b.d.adc.ibus_ma + b.y.buck_ibus_ma <= 4850);
  const auto at = unsigned(b.words.size()) - 1;
  b.ticks(3000);
  CHECK(b.s.state == PIANO_CPS_CC && words(b, at) == 0 && !b.aboveCeiling);     // and stays there
  for (uint32_t w : b.words) CHECK((w & 0xffff) * 50 <= ((w >> 16) * 20 > 10000 ? 4850u : 4950u));
  // less is wanted there: back under 10 V, and at that row's current again
  const int32_t up = b.d.adc.ibus_ma; const uint32_t upMv = b.s.req_mv;
  b.dropMv = 100;
  b.ticks(600);
  CHECK(b.s.state == PIANO_CPS_CC && b.s.req_mv <= 10000 && b.s.req_ma == 4950);
  // a row above with too little for what is drawn is none: no step into it and back
  for (uint32_t ma : {4850u, 4650u, 4500u, 3000u, 1500u}) {
    Bench c; run(c, ten, Row{3600, 11000, ma}, 700);
    const uint32_t first = unsigned(c.words.size()) - 1;
    c.ticks(3000);
    CHECK(c.s.state == PIANO_CPS_CC && !c.aboveCeiling && words(c, first) == 0);
    CHECK(c.d.adc.ibus_ma >= held - 150);                                        // never less than without it
    if (c.s.req_mv > 10000) CHECK(c.d.adc.ibus_ma + c.y.buck_ibus_ma <= int32_t(ma));
  }
  std::printf("  10 V 4.95 A beside 11 V 4.85 A: %d mA on the pump at 10000 mV, %d mA at %u mV\n", held, up, upMv);
}

static void requestsBounded() {
  for (uint32_t top : {8600u, 9500u, 11000u}) {
    Bench b;
    b.y.apdo_max_mv = top;
    CHECK(b.toCC());
    for (int i = 0; i < 6000 && b.s.state != PIANO_CPS_LATCHED; ++i) {
      if (i % 50 == 0 && b.y.vbat_max_mv < 4500) {b.y.vbat_max_mv += 5; b.y.vbat_min_mv += 5;}
      b.tick();
    }
    CHECK(!b.aboveCeiling && !b.pendingWrites);
    for (uint32_t w : b.words) CHECK((w >> 16) * 20 <= top);
  }
  // a step up waits for the bus to follow the last one
  Bench b;
  CHECK(b.toCC());
  b.busFollows = false; b.onBusMv = b.s.req_mv - 1500;
  const uint32_t at = b.s.req_mv;
  bool held = false;
  for (int i = 0; i < 40; ++i) {b.tick(); held |= (b.p.events & PIANO_CPS_EV_UNCONFIRMED) != 0; CHECK(b.s.req_mv <= at);}
  CHECK(held || b.s.state != PIANO_CPS_CC);
}

// The cells near the last row: this pass's pair decides, not the policy's reading of up to 5 s ago (W-526 table 3 row 8). The cells
// came back under the limit, and the older reading alone kept the request going down.
static void freshCells() {
  uint32_t cut[2] = {};
  for (const bool old : {true, false}) {
    Bench b;
    b.y.vbat_max_mv = 4500; b.y.vbat_min_mv = 4495;
    CHECK(b.toCC());
    b.ticks(50);
    const uint32_t at = b.s.req_mv;
    pianopower::GaugeReading now[2];
    for (auto &g : now) {g.ok = true; g.tempDeciC = 300;}
    now[0].voltageMv = 4528; now[1].voltageMv = 4532; now[1].tempDeciC = 310;
    b.fault = [&](Bench &x) {
      for (auto &g : now) g.currentMa = 1900;
      PianoCpSys &y = x.y;
      y.vbat_max_mv = 4548;                              // piano_charge_cp_sys: the policy's
      pianopower::CpMcaObservation::packs(y, now);
      CHECK(y.vbat_max_mv == 4532 && y.vbat_min_mv == 4528 && y.t_warm_dc == 310 && y.t_cool_dc == 300 && y.ibat_a_ma == 1900);
      if (old) y.vbat_max_mv = 4548;
    };
    b.ticks(50);
    CHECK(b.s.state == PIANO_CPS_CC || b.s.state == PIANO_CPS_CV);
    cut[old] = at - std::min(at, b.s.req_mv);
  }
  std::printf("  near full for 5 s: the request goes down %u mV; with the old reading %u mV\n", cut[0], cut[1]);
  CHECK(cut[0] <= 20 && cut[1] >= 200);
}

// Which limit is in force, by name, and the buck's float: only in the fast rows and only with the buck's share.
static void limits() {
  struct Row {const char *name; void (*f)(Bench &);};
  static const Row rows[] = {
    {"row", [](Bench &b) {b.y.vbat_max_mv = 4380; b.y.vbat_min_mv = 4375;}},
    {"skin", [](Bench &b) {b.y.t_skin_dc = 430;}},
    {"row", [](Bench &b) {unverified(b);}},                // 7800: under the 8000 of any charger that is not Xiaomi's
  };
  for (const auto &row : rows) {
    Bench b;
    row.f(b);
    CHECK(b.toCC());
    b.ticks(100);
    const bool same = !std::strcmp(piano_cp_limit_name(b.s.limit), row.name);
    if (!same) std::printf("  limit %s, expected %s\n", piano_cp_limit_name(b.s.limit), row.name);
    CHECK(same);
    CHECK(b.p.out.buck_fv_mv == (b.s.buck_step ? PIANO_CHG_FV_PUMP : 0u));
  }
  Bench b;
  b.tick();
  CHECK(!b.p.out.buck_fv_mv);
  CHECK(b.toCC());
  b.ticks(100);
  CHECK(b.s.buck_step && b.p.out.buck_fv_mv == PIANO_CHG_FV_PUMP);
  b.y.t_cool_dc = 140; b.ticks(20);                      // the cool row: the normal float, with or without the share
  CHECK(b.s.state == PIANO_CPS_CC && !b.p.out.buck_fv_mv);
  CHECK(!std::strcmp(piano_cp_limit_name(PIANO_CPS_LIMITS), "?") && !std::strcmp(piano_cp_limit_name(-1), "?"));
}

static void statusLine() {
  Bench b;
  pianopower::PumpStatus v{"PPS", true, "9 V", 600, 3900, 3890, 260, 300, 310, 0, 3};
  char text[704];
  b.tick();
  pianopower::pumpStatusText(text, sizeof text, v, b.s, b.p, b.y, b.d);
  CHECK(std::string(text) == "pump state=idle gate=settle adapter=PPS auth=yes rung=9 V ask=0mV/0mA bus=5000mV/0mA buck=0mA batt=600mA "
                             "cell=3890-3900mV tbat=260 tconn=300 tskin=310 tdie=0 sessions=0 carried=0 errors=0 last=none exits=none");
  CHECK(b.toCC());
  b.ticks(100);
  pianopower::pumpStatusText(text, sizeof text, v, b.s, b.p, b.y, b.d);
  CHECK(std::strstr(text, "state=cc gate=running") && std::strstr(text, "rung=pump") && std::strstr(text, "sessions=1 carried=1"));
  char ask[48];
  std::snprintf(ask, sizeof ask, " ask=%umV/%umA bus=%dmV/%dmA", b.s.req_mv, b.s.req_ma, b.d.adc.vbus_mv, b.d.adc.ibus_ma);
  CHECK(std::strstr(text, ask));
  // what the session wants, what sets it, and the charger chip's state: 6.7 A went in on tablet 1 and no line said why (W-525)
  std::snprintf(ask, sizeof ask, " want=%umA/%umA load=0mA by=source chgr=3 batt=", b.s.ibat_target_ma, b.s.ibus_target_ma);
  CHECK(std::strstr(text, ask));
  b.y.t_warm_dc = 550; b.ticks(10); b.s.exits[PIANO_CPS_EXIT_STALL] = 2;
  pianopower::pumpStatusText(text, sizeof text, v, b.s, b.p, b.y, b.d);
  CHECK(std::strstr(text, "last=tbat exits=tbat:1,stall:2"));
  {   // ... while it holds the source, with every reason once: the longest line a tablet can show
    Bench c;
    CHECK(c.toCC());
    for (auto &n : c.s.exits) n = 99;
    pianopower::pumpStatusText(text, sizeof text, v, c.s, c.p, c.y, c.d);
    CHECK(std::strlen(text) < sizeof text - 1 && std::strstr(text, " by=") && std::strstr(text, "cell-low:99"));
  }
  CHECK(!std::strstr(text, " turn="));
  v.turnGate = piano_cp_gate_name(PIANO_CPS_GATE_BATTERY_TEMP); v.turnMs = 4294967295u;   // what gave the source to the buck (W-633)
  // every reason at its widest fits what PianoPower gives it, and a short buffer is cut, not overrun
  for (auto &n : b.s.exits) n = 65535;
  pianopower::pumpStatusText(text, sizeof text, v, b.s, b.p, b.y, b.d);
  const std::string full = text;
  CHECK(full.size() < sizeof text - 1 && full.find("cell-low:65535") != std::string::npos);
  CHECK(full.ends_with(" turn=battery-temp@4294967295ms"));
  std::printf("  the pump line at its widest: %zu of %zu characters\n", full.size(), sizeof text - 1);
  for (size_t cap = 1; cap < full.size(); cap += 7) {
    std::vector<char> small(cap);
    pianopower::pumpStatusText(small.data(), cap, v, b.s, b.p, b.y, b.d);
    CHECK(std::string(small.data()) == full.substr(0, cap - 1));
  }
}

// the buck side: piano_charge_cp_handback puts the strict session on its barrier, then vSafe5V, never a raise first
static void buckHandback() {
  PianoChargeConfig c;
  piano_charge_config_default(&c);
  c.strict_contract = 1; c.hv = 2; c.hv_order = 1; c.hv_caps = 1;
  PianoChargeState s;
  piano_charge_init(&s);
  s.started = 1; s.attached = 1; s.type = PIANO_CHG_T_PPS; s.icl_set = 500; s.fcc_set = 500;
  s.enable_set = 1; s.fv_set = 4400;
  const uint32_t word = (8600u / 20) << 16 | 5000u / 50;
  piano_charge_cp_handback(&s, word, 50000);
  CHECK(s.volt_set_prop == PIANO_CHG_PPS && s.volt_set_value == word);
  CHECK(s.volt_want_prop == PIANO_CHG_PD_FIXED && s.volt_want_value == 5000);
  CHECK(s.contract_transition && s.transition_ma == 500);
  CHECK(s.contract_mode_change);
  CHECK(s.hv == PIANO_CHG_HV_OFF);
  CHECK(s.hv_retry_ms == 50000);
}

// the glue: the system side from the buck's input and state
static void glue() {
  PianoChargeConfig c;
  piano_charge_config_default(&c);
  c.strict_contract = 1; c.hv = 2; c.limit = 1; c.stop_pct = 80; c.resume_pct = 75;
  PianoChargeInput in;
  std::memset(&in, 0, sizeof in);
  in.now_ms = 100000;
  in.valid = PIANO_CHG_IN_CONTRACT | PIANO_CHG_IN_PDOS | PIANO_CHG_IN_BUS | PIANO_CHG_IN_GAUGES | PIANO_CHG_IN_CONN1 |
             PIANO_CHG_IN_CONN2 | PIANO_CHG_IN_IBUS;
  in.generation = 3; in.contract_generation = 7; in.contract_link_generation = 3; in.contract_protocol = 1;
  in.contract_mv = 9000; in.contract_ma = 1600;
  in.pdos = 4;
  const uint32_t pdo[4][3] = {{5000, 5000, 3000}, {9000, 9000, 3000}, {3300, 11000, 6100}, {3300, 16000, 3000}};
  std::memcpy(in.pdo, pdo, sizeof pdo);
  in.bus_mv = 8900; in.ibus_ma = 1500;
  in.soc_max_pct = 60; in.soc_min_pct = 58; in.vbat_max_mv = 3950; in.t_warm_dc = 300; in.t_cool_dc = 280; in.gauge_ms = 100000;
  in.t_conn1_dc = 310; in.t_conn2_dc = 330;
  PianoChargeState s;
  piano_charge_init(&s);
  s.attached = 1; s.icl_set = 1600; s.fcc_set = 3000;
  PianoCpSys y;
  piano_charge_cp_sys(&c, &in, &s, &y);
  CHECK(y.contract_valid);
  CHECK(y.src_kind == PIANO_CPS_SRC_NONE && !y.apdo_ma);   // the PPS object comes from the codec's observation (CpMcaObservation)
  CHECK(!y.health_hold);
  CHECK(y.conn_valid && y.t_conn_dc == 330);
  in.valid |= PIANO_CHG_IN_NTC | PIANO_CHG_IN_ENABLE;
  in.enable = 1;
  in.safety = PIANO_CHG_SAFE_LPD_DRY | PIANO_CHG_SAFE_DTPT;
  in.t_conn2_dc = 1250;
  in.t_ntc_dc = 900;
  piano_charge_cp_sys(&c, &in, &s, &y);
  CHECK(y.conn_valid && y.t_conn_dc == 1250 && y.t_warm_dc == 300 && y.t_cool_dc == 280 && !y.no_temp && !y.safety_stop);   // the packs count
  in.valid &= ~PIANO_CHG_IN_GAUGES;
  piano_charge_cp_sys(&c, &in, &s, &y);
  CHECK(y.t_warm_dc == 900 && y.t_cool_dc == 900 && !y.no_temp);   // without them the board's
  in.valid &= ~PIANO_CHG_IN_NTC;
  piano_charge_cp_sys(&c, &in, &s, &y);
  CHECK(y.no_temp);
  in.valid |= PIANO_CHG_IN_GAUGES | PIANO_CHG_IN_NTC;
  piano_charge_cp_sys(&c, &in, &s, &y);
  s.contact_trip = 1;   // stock's connector rule tripped
  piano_charge_cp_sys(&c, &in, &s, &y);
  CHECK(y.safety_stop);
  s.contact_trip = 0;
  CHECK(!y.cells_valid);   // the worker's
  CHECK(y.buck_icl_set_ma == 1600);
  in.soc_max_pct = 80;
  piano_charge_cp_sys(&c, &in, &s, &y);
  CHECK(y.health_hold);
  s.hold = 1; in.soc_max_pct = 76;
  piano_charge_cp_sys(&c, &in, &s, &y);
  CHECK(y.health_hold);
  in.contract_notify_pending = 1;   // a notification in flight hides the contract
  piano_charge_cp_sys(&c, &in, &s, &y);
  CHECK(!y.contract_valid);
}

static void contactTrip() {
  PianoChargeConfig c{};
  PianoChargeState s{};
  PianoChargeInput in{};
  PianoChargePlan p{};
  piano_charge_init(&s);
  in.bus_mv = 5000;
  auto sample = [&](int a, int b, unsigned round) {
    in.valid = PIANO_CHG_IN_BUS | PIANO_CHG_IN_CONN1 | (b ? PIANO_CHG_IN_CONN2 : 0);
    in.t_conn1_dc = a / 100; in.t_conn2_dc = b / 100;
    in.contact_mc[0] = a; in.contact_mc[1] = b;
    in.contact_round = round;
    in.contact_ms[0] = in.contact_ms[1] = in.now_ms = round * 1000;
    piano_charge_decide(&c, &in, &s, &p);
    if (s.contact_trip) CHECK(!p.charge && p.why_off == PIANO_CHG_OFF_FAULT);
    return s.contact_trip;
  };
  CHECK(!sample(33000, 28000, 1));
  CHECK(!sample(35000, 34000, 2)); // only the cooler contact rose fast
  CHECK(sample(35000, 38000, 3));
  CHECK(sample(35000, 38000, 3));
  CHECK(sample(35000, 0, 4));
  CHECK(sample(35000, 35000, 5));
  CHECK(!sample(35000, 35000, 6));
  in.board_valid = 1; in.board_mc = 51000;
  CHECK(!sample(60000, 35000, 16));
  in.board_mc = 50999;
  CHECK(sample(60000, 35000, 17));
  CHECK(sample(55000, 35000, 18));
  CHECK(!sample(54999, 35000, 19));
  in.board_valid = 0;
  CHECK(sample(60000, 35000, 22));
  CHECK(!sample(40000, 40000, 23));
  in.board_valid = 1; in.board_mc = 53000;
  CHECK(sample(65000, 40000, 33));
}

int main() {
  contactTrip();
  CHECK(piano_cp_start_mv(4114) == 8520 && piano_cp_start_mv(4119) == 8520 && piano_cp_start_mv(4120) == 8540);
  {
    Bench b;
    b.y.soc_high_pct = 95;
    CHECK(b.toCC() && !b.s.curve.ffc);
    b.y.soc_high_pct = 94;
    b.ticks(100);
    CHECK(b.s.curve.ffc);
    b.y.sleep_pending = 1;
    b.tick();
    CHECK(!b.s.curve.ffc);
    Bench mixed;
    mixed.y.pack_temps_valid = 1;
    mixed.y.t_cool_dc = mixed.y.pack_dc[0] = 120;
    mixed.y.pack_dc[1] = 260;
    mixed.y.ibat_a_ma = 3000; mixed.y.ibat_b_ma = 1000;
    CHECK(piano_cp_ibat_target(&mixed.y, &mixed.d, &mixed.s, 1, 9000) == 3013);
    mixed.y.ibat_a_ma = 1000; mixed.y.ibat_b_ma = 3000;
    CHECK(piano_cp_ibat_target(&mixed.y, &mixed.d, &mixed.s, 1, 9000) == 4320);
  }
  {
    Bench row;
    CHECK(row.toCC());
    row.ticks(80);
    row.y.vbat_max_mv = 4300;
    row.fault = [](Bench &b) {b.y.ibat_a_ma = b.y.ibat_b_ma = 4700;};
    const auto old = row.s.req_mv;
    row.tick(700);
    CHECK(row.s.curve.stage == 1 && row.s.req_mv < old && !row.s.taper_polls);
  }
  for (int warm : {340, 350}) {
    Bench b;
    CHECK(b.toCC());
    b.y.t_warm_dc = warm;
    b.y.vbat_max_mv = 4527;
    b.fault = [](Bench &r) {
      r.d.adc.valid |= 1u << PIANO_CP_ADC_IBAT;
      r.d.adc.ibat_ma = 600;
      r.y.ibat_a_ma = r.y.ibat_b_ma = 1600;
    };
    b.tick(700);
    for (int i = 0; i < 3; ++i) b.tick(500);
    CHECK(b.s.state == PIANO_CPS_CV && b.s.taper_polls == (warm == 350 ? 3 : 0));
    b.tick(500);
    CHECK(warm == 350 ? b.p.exit_reason == PIANO_CPS_EXIT_TAPER : b.s.state == PIANO_CPS_CV);
  }
  // A third-party charger of 3 A, and the tablet takes 1.5 A of what the cells should get: the load comes on top, 100 mA of the charger's
  // current stay free all the same. Xiaomi's gives all it has.
  for (const bool xiaomi : {false, true}) {
    Bench b;
    if (!xiaomi) unverified(b);
    b.y.apdo_ma = 3000;
    b.y.vbat_max_mv = b.y.vbat_min_mv = 4200;
    int32_t takes = 750;   // of each pack's current
    b.fault = [&takes](Bench &r) {if (r.d.switching) {r.y.ibat_a_ma -= takes; r.y.ibat_b_ma -= takes;}};
    CHECK(b.toCC());
    uint32_t most = 0;
    for (int i = 0; i < 600; ++i) {b.tick(); if (i >= 300) most = std::max(most, b.s.ibus_target_ma + uint32_t(xiaomi ? b.y.buck_ibus_ma : 0));}
    CHECK(b.s.load_ma > 1000 && most == (xiaomi ? 3000u : 2900u));
    // one step that reads no load ends none (one wrong reading), a second one does
    for (const unsigned steps : {1u, 2u}) {
      uint32_t least = UINT32_MAX;
      takes = 0; for (unsigned i = 0; i < 7 * steps; ++i) {b.tick(); least = std::min(least, b.s.load_ma);}
      takes = 750; for (int i = 0; i < 14; ++i) {b.tick(); least = std::min(least, b.s.load_ma);}
      CHECK(steps == 1 ? least > 1000 : least < 300);
      b.ticks(200);
    }
  }
  // The buck's reading is the codec's, up to a cycle of 5 s old: a share just given is not taken back because it does not show yet.
  {
    Bench b;
    b.y.vbat_max_mv = b.y.vbat_min_mv = 3900;
    int32_t shown = 450;
    uint64_t read = 0;
    unsigned less = 0, last = 0;
    b.fault = [&](Bench &r) {if (r.now >= read + 5000) {read = r.now; shown = r.y.buck_ibus_ma;} r.y.buck_ibus_ma = shown;};
    CHECK(b.toCC());
    for (int i = 0; i < 600; ++i) {b.tick(); less += b.s.buck_step < last; last = b.s.buck_step;}
    CHECK(!less && last == 4);
  }
  // The band of the regulation: 20 mV up once the pump is 140 mA and the cells are 200 mA under their targets, and not before (W-578).
  for (const auto &[pump, cells, up] : {std::tuple{140, 200, 1}, {139, 200, 0}, {140, 199, 0}}) {
    Bench b;
    CHECK(b.toCC());
    b.ticks(100);
    const int32_t bus = int32_t(b.s.ibus_target_ma) - pump, all = int32_t(b.s.ibat_target_ma) - cells;
    b.fault = [bus, all](Bench &r) {r.d.adc.ibus_ma = bus; r.y.ibat_a_ma = all / 2; r.y.ibat_b_ma = all - all / 2;};
    const uint32_t before = b.s.req_mv;
    b.tick(700);
    CHECK(b.s.req_mv == before + 20u * unsigned(up));
  }
  {
    Bench b;
    CHECK(b.toCC());
    b.fault = [](Bench &r) {r.d.adc.ibus_ma = 2700; r.y.buck_ibus_ma = 0;};
    b.tick(700);
    CHECK(b.s.buck_step == 1);
    b.fault = [](Bench &r) {r.d.adc.ibus_ma = 2700; r.y.buck_ibus_ma = 1;};
    b.y.buck_readback = 0; b.tick(700);
    CHECK(b.s.buck_step == 1);
    b.y.buck_readback = 1;
    b.y.mca_blocked = 1; b.tick(700);
    CHECK(b.s.buck_step == 1 && b.p.out.buck_icl_ma == 500 && !(b.p.out.req_valid & PIANO_CP_REQ_PPS));
    b.y.mca_blocked = 0; b.tick(700);
    CHECK(b.s.buck_step == 2);
    b.y.vbat_max_mv = 4480; b.tick(700); b.tick(700);
    CHECK(!b.s.parallel_done && b.s.buck_step);      // one reading, or two, is a load that ended (W-578)
    b.y.vbat_max_mv = 4479; b.tick(700);
    b.y.vbat_max_mv = 4480; b.tick(700); b.tick(700);
    CHECK(!b.s.parallel_done && b.s.buck_step);
    b.tick(700);
    CHECK(b.s.parallel_done && b.s.buck_step == 0);
    b.y.vbat_max_mv = 4100; b.tick(700);
    CHECK(b.s.state == PIANO_CPS_CC && !b.s.buck_step);
  }
  // the looser of stock's game and everyday skin ladders, each with its own release; the last reading stays while none arrives
  for (int dark : {0, 1}) {
    PianoSkinStage stage = {};
    const unsigned at39 = dark ? 3 : 5, at45 = 12;
    CHECK(piano_skin_level(&stage, 1, 390, dark) == at39);
    CHECK(piano_skin_level(&stage, 0, 300, dark) == at39);
    CHECK(piano_skin_level(&stage, 1, 381, dark) == at39);
    CHECK(piano_skin_level(&stage, 1, 380, dark) == (dark ? 3u : 4u));
    CHECK(piano_skin_level(&stage, 1, 450, dark) == at45);
    CHECK(piano_skin_level(&stage, 1, 320, dark) == 0);
  }
  for (unsigned level = 0; level <= 15; ++level) {
    const unsigned input[] = {3000,1800,1800,1800,1800,1800,1800,1800,1800,1700,1600,1400,1200,1100,1100,1000};
    uint32_t a = 3000, b = 4000, c = 3000, d = 4000;
    piano_wired_buck(level, 0, &a, &b);
    piano_wired_buck(level, 1, &c, &d);
    CHECK(a == input[level] && c == a);
    CHECK(b == (!level ? 4000u : level <= 10 ? 3000u : level == 11 ? 1250u : level == 12 ? 1000u : 750u));
    CHECK(d == (!level ? 4000u : level <= 9 ? 3500u : level == 15 ? 700u : 8000u - 500u * level));
    a = b = 500;
    piano_wired_buck(level, 1, &a, &b);
    CHECK(a == 500 && b == 500);
  }
  ladder();
  unverifiedLadder();
  proofGap();
  gates();
  goesFirst();
  exits();
  bounded();
  inputFell();
  stall();
  batterySteps();
  taper();
  replug();
  verifiedCurrent();
  packShare();
  systemLoad();
  stuck();
  derate();
  allowlist();
  sleepHandover();
  requestsBounded();
  climbsIntoTheOtherRow();
  freshCells();
  limits();
  statusLine();
  buckHandback();
  glue();
  std::printf("cp_session_host: %u checks, %u failures\n", checks, failures);
  return failures ? 1 : 0;
}
