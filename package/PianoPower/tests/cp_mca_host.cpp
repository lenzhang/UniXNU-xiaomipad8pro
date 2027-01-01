// SPDX-License-Identifier: BSD-2-Clause-Patent
// The 2026-11-28 01:30 transition. Use the production MCA codec, raw contract
// publisher, buck policy, MCA evidence and CP planner. The wire peer and pump
// observations are modeled here. cp_driver_host exercises the physical reads.
#include "ChargeLink.h"
#include "ChargeMipps.h"
#include "ChargePumpMca.h"
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

using namespace pianopower;

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "%d: %s\n", __LINE__, #x); std::abort(); } } while (0)

namespace {
constexpr uint32_t kBefore[2][3] = {{5000, 5000, 3000}, {9000, 9000, 3000}};
constexpr uint32_t kAfter[4][3] = {{3600, 10000, 5000}, {3600, 11000, 5000}, {5000, 5000, 3000}, {9000, 9000, 3000}};
constexpr uint32_t kVendor = 0x7301f441;
constexpr uint32_t kCurrents = (1u << PIANO_CHG_S_ICL) | (1u << PIANO_CHG_S_FCC);

struct Replay {
  PianoMca m{};
  PianoChargeContract contract{};
  ChargeLink buck;
  PianoCpState state{};
  PianoCpPlan plan{};
  PianoCpSys sys{};
  piano_cp_in driver{};
  PianoMipps auth{};
  CpMcaObservation observation;
  CpMcaPpsAck ack;
  GaugeReading packs[2]{};
  piano_board_temps board{};
  uint64_t now = 20000, busReadMs = 0;
  uint32_t busMv = 4996, icl = 1500, fcc = 1500, buckCycle = 0;
  unsigned pdState = 2, enable = 1, soc = 50, attach = 1;
  int temp = 300, vbat = 3688;
  bool after = false, wet = false, dtpt = false, authCurrent = true, pending = false;

  Replay() {
    piano_mca_init(&m, 1, 1);
    LinkOptions options;
    options.strictContract = options.health = true;
    options.kick = false;
    options.hv = 1;
    options.pump = true;
    buck.configure(m, options);
    piano_mca_link(&m, 1);
    m.board_allowed = 1;
    m.board_done = 7;
    piano_contract_init(&contract);
    piano_contract_link(&contract, 1);
    piano_contract_allow_firmware_pdos(&contract, 1);
    piano_cp_init(&state);
    state.was_awake = 1;
    sys = {};
    driver.present = driver.ctrl2_valid = 1;
    board.version = PIANO_BOARD_TEMPS_VERSION;
    board.valid = 1u << PIANO_BOARD_TEMP_CONNECTOR;
    board.milli_c[PIANO_BOARD_TEMP_CONNECTOR] = 31000;

    cycle();
    publish(0x1304b12c);
    CHECK(contract.valid && contract.object == 1 && contract.mv == 5000);
    buckStep(false);
    auth.state = PIANO_MIPPS_RUNNING;
    publish(kVendor); // object 7 was observed before the authentication result
    CHECK(!contract.valid && m.pdos == 2);
    step();
    CHECK(state.state == PIANO_CPS_IDLE);
    auth.state = PIANO_MIPPS_DONE;
    auth.verified = auth.cleared = 1;
    after = true;
    for (unsigned i = 0; i < 2; ++i) {
      cycle();
      publish(kVendor);
      buckStep(false);
    }
    buckCycle = m.cycles;
    CHECK(!contract.valid && contract.last_error == PIANO_CONTRACT_NO_PDOS && !contract.offer_n);
    CHECK(contract.offer_rejects == 2 && contract.offer_withdrawals == 1 && m.pdos == 4);
    CHECK(!(buck.in.valid & PIANO_CHG_IN_CONTRACT) && (buck.in.valid & PIANO_CHG_IN_PD_UNMAPPED));
    CHECK(buck.in.rdo_object == 7 && icl == 1500 && buck.plan.icl_ma == 1500);
    CHECK(buck.plan.ladder == PIANO_CHG_LAD_5V);
  }

  void publish(uint32_t rdo) {
    contract.stage_connected = contract.stage_sink = contract.stage_pd = 1;
    contract.stage_rdo = rdo;
    contract.stage_pdos = 0;
    piano_contract_publish(&contract, now);
  }

  int reply(const uint8_t *req, uint32_t result = 0, uint32_t sequenceOffset = 0) {
    uint8_t resp[PIANO_MCA_RESPONSE_BYTES]{};
    for (unsigned i = 0; i < 16; ++i) resp[i] = req[i];
    const uint32_t prop = piano_contract_u32(req + 12), op = piano_contract_u32(req + 8);
    piano_contract_put32(resp + 16, result);
    piano_contract_put32(resp + 20, piano_contract_u32(req + 16) + sequenceOffset);
    if (op == PIANO_MCA_OP_READ) {
      uint32_t value = 0;
      switch (prop) {
      case PIANO_MCA_PDOS:
        for (unsigned i = 0; i < (after ? 4u : 2u); ++i)
          for (unsigned j = 0; j < 3; ++j)
            piano_contract_put32(resp + 24 + 12 * i + 4 * j, after ? kAfter[i][j] : kBefore[i][j]);
        break;
      case PIANO_MCA_BUS_VOLTAGE: value = busMv * 1000; busReadMs = now; break;
      case PIANO_MCA_USB_TYPE: value = 1; break;
      case PIANO_MCA_PD_STATE: value = pdState; break;
      case PIANO_MCA_DATA_ROLE: value = 1; break;
      case PIANO_MCA_REAL_TYPE: value = after ? PIANO_MCA_TYPE_PD_PPS : PIANO_MCA_TYPE_PD; break;
      case PIANO_MCA_PD_VERIFIED: value = auth.verified; break;
      case PIANO_MCA_CHARGE_ENABLE: value = enable; break;
      case PIANO_MCA_ICL: value = icl; break;
      case PIANO_MCA_LPD_STATUS: value = wet; break;
      case PIANO_MCA_TBAT: value = 30; break;
      case PIANO_MCA_TERM_VOLT: value = 5200; break;
      default: break;
      }
      if (prop != PIANO_MCA_PDOS) piano_contract_put32(resp + 24, value);
    }
    return piano_mca_receive(&m, resp, sizeof resp);
  }

  void cycle() {
    ++now;
    bool done = false;
    for (unsigned i = 0; i < McaFields + 4; ++i) {   // + the link-up's four (W-525)
      uint8_t req[PIANO_MCA_REQUEST_BYTES]{};
      if (!piano_mca_next(&m, req)) {
        CHECK(i == 0);
        piano_mca_refresh(&m);
        CHECK(piano_mca_next(&m, req));
      }
      CHECK(piano_contract_u32(req + 8) == PIANO_MCA_OP_READ);
      if (reply(req) == McaCycleDone) {done = true; break;}
    }
    CHECK(done);
    observation.capture(m, now, buck.st.attach_ms, busReadMs);
    piano_contract_offer_pdos(&contract, m.pdo, m.pdos, pdState == 2);
  }

  void input(bool held) {
    for (auto &pack : packs) {
      pack.ok = true;
      pack.socPct = int(soc);
      pack.tempDeciC = temp;
      pack.voltageMv = vbat;
      pack.currentMa = 2000;
    }
    LinkView view;
    view.nowMs = now;
    view.contract = &contract;
    view.safetyFresh = view.packsFresh = true;
    view.cpOff = !held;
    view.dtpt = dtpt;
    view.packs = packs;
    view.packsMs = now;
    view.board = &board;
    if (held) {
      view.cpBuckOwned = true;
      view.cpBuckIclMa = uint16_t(plan.out.buck_icl_ma);
      view.cpBuckFccMa = uint16_t(plan.out.buck_fcc_ma);
    }
    ChargeLink::fill(buck.in, m, view);
  }

  bool buckStep(bool held, bool apply = true) {
    input(held);
    piano_charge_decide(&buck.cfg, &buck.in, &buck.st, &buck.plan);
    bool fixed5 = false;
    for (unsigned i = 0; i < buck.plan.writes; ++i) {
      const auto &w = buck.plan.write[i];
      if (w.property == PIANO_MCA_ICL && apply) icl = w.value;
      if (w.property == PIANO_MCA_FCC && apply) fcc = w.value;
      if (w.property == PIANO_MCA_PD_FIXED) {
        CHECK(!held && w.value == 5000 && driver.stop_proven);
        fixed5 = true;
        busMv = 5000;
      }
      CHECK(w.property != PIANO_MCA_PPS && w.property != PIANO_MCA_QC_VOLT);
      if (apply) piano_charge_ack(&buck.st, w.property, w.value, 0);
    }
    return fixed5;
  }

  void step() {
    input(plan.owns_volt);
    piano_charge_cp_sys(&buck.cfg, &buck.in, &buck.st, &sys);
    sys.attach_seq = attach;
    sys.service_generation = m.links;
    sys.cells_valid = 1;
    sys.vbat_min_mv = vbat - 20;
    sys.ibat_a_ma = sys.ibat_b_ma = 2000;
    sys.volt_pending |= pending;
    sys.mipps_cleanup_pending = piano_mipps_cleanup_pending(&auth);
    piano_mipps_fill_cp_in(&auth, 1, &driver);
    sys.verify_idle = 1;
    sys.pd_authenticated = authCurrent && auth.verified && auth.cleared;
    m.cp_high_current = sys.pd_authenticated;
    const bool current = observation.current(sys, m.links, buck.st.attach_ms);
    observation.fill(sys, contract, state, authCurrent && auth.verified && auth.cleared && !sys.mipps_cleanup_pending, current);
    sys.buck_readback = current && observation.cycle != buckCycle && observation.iclMa >= 0 && observation.iclMa <= 500;
    if (current) ack.fill(sys, observation, attach);
    piano_cp_decide(&sys, &driver, &state, &plan);
  }

  void startRequest() {
    step();
    CHECK(state.state == PIANO_CPS_BUCK_HOLD && !sys.contract_valid);
    CHECK(plan.out.req_valid & PIANO_CP_REQ_BUCK);
    CHECK(!buckStep(true, false) && buck.plan.icl_ma == 0 && buck.plan.fcc_ma == 500);
    step();
    CHECK(state.state == PIANO_CPS_BUCK_HOLD && (buck.st.pending & kCurrents));
    piano_charge_ack(&buck.st, PIANO_CHG_ICL, 0, 0);
    piano_charge_ack(&buck.st, PIANO_CHG_FCC, 500, 0);
    buckCycle = m.cycles;
    cycle();  // ACKed limits, but the charger still reads 1500 mA
    step();
    CHECK(state.state == PIANO_CPS_BUCK_HOLD && !sys.buck_readback);
    icl = 0; fcc = 500;
    cycle();
    step();
    CHECK(state.state == PIANO_CPS_SET_START && !(plan.out.req_valid & PIANO_CP_REQ_PPS));
    ++now;
    step();
    CHECK((plan.out.req_valid & PIANO_CP_REQ_PPS) && plan.out.pps_mv == 7660 && plan.out.pps_ma == 5000);
  }

  void send(uint32_t result = 0) {
    uint8_t req[PIANO_MCA_REQUEST_BYTES]{};
    CHECK(piano_mca_queue(&m, PIANO_MCA_PPS, plan.pps_word, 4) == 0);
    ack.queued(m.links, attach, plan.pps_word);
    CHECK(piano_mca_next(&m, req) && piano_contract_u32(req + 12) == 0x21017 &&
          piano_contract_u32(req + 20) == plan.pps_word);
    ack.sequence = m.seq;
    CHECK(reply(req, 0, 1) == McaIgnored);
    CHECK(!ack.atMs);
    CHECK(reply(req, result) == McaWritten);
    ack.acknowledge(m, ++now);
    CHECK(bool(ack.atMs) == !result);
  }

  void running() {
    startRequest();
    send();
    step();
    CHECK(!sys.pps_taken_word && state.state == PIANO_CPS_SET_START);
    busMv = 7660 - 501;
    cycle();
    step();
    CHECK(state.state == PIANO_CPS_SET_START);
    busMv = 7660 + 301;
    cycle();
    step();
    CHECK(state.state == PIANO_CPS_SET_START);
    busMv = 7660;
    cycle();
    contract.notify_pending = 1;
    step();
    CHECK(state.state == PIANO_CPS_SET_START && plan.out.action == PIANO_CP_ACT_NONE);
    contract.notify_pending = 0;
    step();
    CHECK(state.state == PIANO_CPS_ENABLING && plan.mca_authority && !contract.valid);
    step();
    CHECK(plan.out.action == PIANO_CP_ACT_START);
    driver.switching = 1;
    driver.ctrl2_valid = 0;
    step();
    CHECK(state.state == PIANO_CPS_ENABLING);
    driver.ctrl2_valid = driver.stat_valid = 1;
    driver.adc.valid = (1u << PIANO_CP_ADC_IBUS) | (1u << PIANO_CP_ADC_VBUS) | (1u << PIANO_CP_ADC_TDIE);
    driver.adc.vbus_mv = 7660;
    driver.adc.tdie_dc = 400;
    driver.adc.ibus_ma = 3800;
    step();
    CHECK(state.state == PIANO_CPS_OPENING);
    now += 300;
    step();
    CHECK(state.state == PIANO_CPS_CC && plan.owns_volt);
  }
};

void lifecycle() {
  Replay daily;
  daily.authCurrent = false;
  daily.step();
  CHECK(daily.state.state == PIANO_CPS_IDLE && !daily.plan.mca_authority && !daily.sys.contract_valid);

  Replay b;
  b.running();
  b.driver.adc.ibus_ma = PIANO_CPS_STAGE_IBUS_MA;
  const uint64_t firstAck = b.ack.atMs;
  const uint32_t word = b.state.req_word;
  b.now = firstAck + PIANO_CPS_PPS_REFRESH_MS - 1;
  b.step();
  CHECK(!(b.plan.out.req_valid & PIANO_CP_REQ_PPS) && b.plan.ibus_target_ma == PIANO_CPS_STAGE_IBUS_MA && b.plan.ibat_target_ma == 10000);
  b.now++;
  b.step();
  CHECK((b.plan.out.req_valid & PIANO_CP_REQ_PPS) && b.plan.pps_word == word);
  b.send();
  b.cycle();
  b.step();
  CHECK(b.state.pps_confirmed_ms == b.ack.atMs && b.ack.atMs > firstAck);
  PianoCpSys other = b.sys;
  b.ack.fill(other, b.observation, b.attach + 1);
  CHECK(!other.pps_taken_word && !other.pps_ack_ms);
  auto stale = b.observation;
  stale.busMs = b.ack.atMs - 1;
  b.ack.fill(other, stale, b.attach);
  CHECK(!other.pps_taken_word && !other.pps_ack_ms);
  stale = b.observation;
  ++stale.link;
  b.ack.fill(other, stale, b.attach);
  CHECK(!other.pps_taken_word && !other.pps_ack_ms);

  b.vbat = 4505;  // the fast profile's 4540 mV CV, with its 40 mV entry margin
  PianoCpSys cv = b.sys;
  cv.vbat_max_mv = b.vbat;
  b.driver.adc.ibus_ma = int32_t(piano_cp_ibat_target(&cv, &b.driver, &b.state, 1, 7660) / 2);
  b.now += 800;
  b.step();
  CHECK(b.state.state == PIANO_CPS_CV);
  b.driver.adc.ibus_ma = 3600;   // within the regulator's band: only the renewal is due
  b.now = b.ack.atMs + PIANO_CPS_PPS_REFRESH_MS;
  b.step();
  CHECK(b.state.state == PIANO_CPS_CV && (b.plan.out.req_valid & PIANO_CP_REQ_PPS) && b.plan.pps_word == word);
  b.send();
  b.cycle();
  b.step();
  b.soc = 80;   // the 80 % hold
  b.step();
  CHECK(b.state.state == PIANO_CPS_STOPPING && b.plan.exit_reason == PIANO_CPS_EXIT_HEALTH && !b.plan.handback);
  b.driver.switching = 0;
  b.now += 499;
  b.step();
  CHECK(b.plan.owns_volt && !b.plan.handback && !b.buckStep(true));
  b.now++;
  b.driver.stop_proven = 1;
  b.step();
  CHECK(b.plan.handback && !b.plan.owns_volt && !b.plan.mca_authority && b.plan.handback_word);
  piano_charge_cp_handback(&b.buck.st, b.plan.handback_word, b.now);
  CHECK(!b.buckStep(false)); // the raw-unmapped buck first lowers its transition ICL
  b.cycle();
  CHECK(b.buckStep(false) && b.busMv == 5000);
  b.cycle();
  b.buckStep(false);
  CHECK(!b.buck.st.contract_mode_change && !b.buck.st.contract_transition && !b.contract.valid && b.icl == 1500);
}

void gatesAndStops() {
  for (unsigned test = 0; test < 13; ++test) {
    Replay b;
    switch (test) {
    case 0: b.auth.verified = 0; break;
    case 1: b.temp = 550; break;
    case 2: b.soc = 80; break;
    case 3: b.wet = true; b.cycle(); break;
    case 4: b.dtpt = true; break;
    case 5: b.buck.cfg.admin_stop = 1; break;
    case 6: b.enable = 0; b.cycle(); break;
    case 7: b.authCurrent = false; break;
    case 8: b.auth.cleared = 0; break;
    case 9: b.contract.notify_pending = 1; break;
    case 10: b.now += CpMcaObservation::kFreshMs + 1; break;
    case 11: b.pdState = 1; b.cycle(); break;
    case 12: b.observation.pdo[0][1] = b.observation.pdo[1][1] = 7600; break;   // below 2 x cell + 300
    }
    b.step();
    CHECK(b.state.state == PIANO_CPS_IDLE);
  }
  for (unsigned test = 0; test < 9; ++test) {
    Replay b;
    b.running();
    unsigned why = PIANO_CPS_EXIT_SAFETY;
    switch (test) {
    case 0: b.wet = true; b.cycle(); break;
    case 1: b.dtpt = true; break;
    case 2: b.buck.cfg.admin_stop = 1; break;
    case 3: b.enable = 0; b.cycle(); break;
    case 4: b.soc = 80; why = PIANO_CPS_EXIT_HEALTH; break;
    case 5: b.temp = 550; why = PIANO_CPS_EXIT_TBAT; break;
    case 6: b.driver.faults = PIANO_CP_FAULT_HW; why = PIANO_CPS_EXIT_PUMP_FAULT; break;
    case 7: ++b.attach; why = PIANO_CPS_EXIT_DETACH; break;
    case 8: piano_mca_link(&b.m, 1); why = PIANO_CPS_EXIT_DETACH; break;
    }
    b.step();
    CHECK(b.state.state == PIANO_CPS_STOPPING && b.plan.exit_reason == why && b.plan.out.action == PIANO_CP_ACT_STOP);
    b.driver.switching = 0;
    b.driver.ctrl2_valid = 0;
    b.driver.faults |= PIANO_CP_FAULT_STOP_STUCK;
    b.now += 2100;
    b.step();
    CHECK(b.plan.owns_volt && !b.plan.handback && !b.plan.sleep_ready && b.plan.exit_reason == PIANO_CPS_EXIT_STUCK);
    b.driver.ctrl2_valid = b.driver.stop_proven = 1;
    b.driver.faults = 0;
    b.step();
    CHECK(bool(b.plan.handback) == (test < 7) && b.state.state == (test == 7 ? PIANO_CPS_IDLE : PIANO_CPS_LATCHED));
  }

  Replay none;
  none.startRequest();
  none.state.active_src = PIANO_CPS_SRC_NONE;
  none.step();
  CHECK(none.plan.exit_reason == PIANO_CPS_EXIT_CONTRACT && !(none.plan.out.req_valid & PIANO_CP_REQ_PPS));
  CHECK(none.plan.owns_volt && !none.plan.handback && none.state.state == PIANO_CPS_STOPPING);
}

// Which row of the list a request is made in, and which one is above it.
void rowAbove() {
  Replay b;
  b.running();
  const auto list = [&](std::initializer_list<std::array<uint32_t, 3>> rows) {
    b.observation.count = 0;
    for (const auto &r : rows) {for (unsigned k = 0; k < 3; ++k) b.observation.pdo[b.observation.count][k] = r[k]; ++b.observation.count;}
  };
  const auto at = [&](uint32_t mv, uint32_t ma, bool entering = false) {
    PianoCpSys y = b.sys;
    y.mca_ready = 0; y.apdo_min_mv = y.apdo_max_mv = y.apdo_ma = y.apdo_over_mv = y.apdo_over_ma = 0;
    PianoCpState s = b.state;
    s.req_mv = mv; s.req_ma = ma; s.mca_authority = !entering;
    if (entering) b.observation.busMv = 5000;
    b.observation.fill(y, b.contract, s, true, true);
    return y;
  };
  using A = std::array<uint32_t, 3>;
  const A ten{3600, 10000, 4950}, eleven{3600, 11000, 4850}, five{5000, 5000, 3000}, nine{9000, 9000, 3000};
  const auto is = [](const PianoCpSys &y, uint32_t top, uint32_t ma, uint32_t over, uint32_t overMa) {
    return y.mca_ready && y.apdo_max_mv == top && y.apdo_ma == ma && y.apdo_over_mv == over && y.apdo_over_ma == overMa;
  };
  list({ten, eleven, five, nine});
  CHECK(is(at(9800, 4950), 10000, 4950, 11000, 4850) && is(at(10000, 4950), 10000, 4950, 11000, 4850));
  CHECK(is(at(10020, 4850), 11000, 4850, 0, 0) && is(at(10000, 4850), 10000, 4950, 11000, 4850));   // and back
  list({eleven, ten});
  CHECK(is(at(9800, 4950), 10000, 4950, 11000, 4850));
  list({A{3600, 10000, 6000}, A{3600, 11000, 6000}});            // the list of a cool charger: the higher row, as ever
  CHECK(is(at(9800, 6000), 11000, 6000, 0, 0));
  list({ten, A{3600, 21000, 3000}, A{3300, 16000, 4000}, A{3600, 9900, 4900}});   // the most current of those above, never over 11 V
  CHECK(is(at(9800, 4950), 10000, 4950, 11000, 4000));
  list({ten, A{3300, 16000, 4000}, A{3600, 21000, 3000}});
  CHECK(is(at(9800, 4950), 10000, 4950, 11000, 4000));
  // none: it does not hold the voltage in force, carries too little to open a pump, is no range, or reaches over what a charger of ours may
  for (const A &r : {A{9900, 11000, 4850}, A{3600, 11000, PIANO_CPS_APDO_MIN_MA - 50}, A{11000, 11000, 4850}, A{3600, 28000, 4850}, A{3000, 11000, 4850}}) {
    list({ten, r});
    CHECK(is(at(9800, 4950), 10000, 4950, 0, 0));
  }
  list({ten, eleven});
  const PianoCpSys in = at(0, 0, true);
  CHECK(!in.apdo_over_mv);                                      // a session opens in its own row
  const PianoCpSys y = at(10000, 4950);
  CHECK(piano_cp_apdo_covers(&y, 10000, 4950) && piano_cp_apdo_covers(&y, 10020, 4850) && piano_cp_apdo_covers(&y, 11000, 4850));
  CHECK(!piano_cp_apdo_covers(&y, 10020, 4900) && !piano_cp_apdo_covers(&y, 11020, 4850) && !piano_cp_apdo_covers(&y, 3580, 1000) &&
        !piano_cp_apdo_covers(&y, 10000, 5000));
}

void failedRenewal() {
  Replay b;
  b.running();
  const uint64_t ok = b.ack.atMs;
  b.now = ok + PIANO_CPS_PPS_REFRESH_MS;
  b.step();
  CHECK(b.plan.out.req_valid & PIANO_CP_REQ_PPS);
  b.send(1);
  b.cycle();
  b.now = ok + PIANO_CPS_PPS_REFRESH_MS + 2000;
  b.step();
  CHECK((b.plan.out.req_valid & PIANO_CP_REQ_PPS) && b.state.pps_confirmed_ms == ok);
  b.send(1);
  b.cycle();
  b.now = ok + PIANO_CPS_PPS_EXPIRE_MS;
  b.step();
  CHECK(b.plan.exit_reason == PIANO_CPS_EXIT_CONTRACT && b.state.state == PIANO_CPS_STOPPING && !b.plan.handback);
}
void boardFreshness() {
  piano_board_temps b{};
  b.version = PIANO_BOARD_TEMPS_VERSION;
  b.state = PIANO_BOARD_TEMPS_RUNNING;
  b.valid = (1u << PIANO_BOARD_TEMP_CONNECTOR) | (1u << PIANO_BOARD_TEMP_CONNECTOR2);
  b.period_ms = 5000;
  b.age_ms[PIANO_BOARD_TEMP_CONNECTOR] = 3280;
  b.age_ms[PIANO_BOARD_TEMP_CONNECTOR2] = 5200;
  CHECK(CpMcaObservation::boardFresh(b, true, 300, PIANO_BOARD_TEMP_CONNECTOR));
  CHECK(CpMcaObservation::boardFresh(b, true, 700, PIANO_BOARD_TEMP_CONNECTOR2));
  b.age_ms[PIANO_BOARD_TEMP_CONNECTOR] = 7501;
  CHECK(!CpMcaObservation::boardFresh(b, true, 0, PIANO_BOARD_TEMP_CONNECTOR));
  b.age_ms[PIANO_BOARD_TEMP_CONNECTOR] = 2000;
  b.period_ms = 30000;
  CHECK(!CpMcaObservation::boardFresh(b, true, 0, PIANO_BOARD_TEMP_CONNECTOR));
  b.period_ms = 5000;
  b.state = PIANO_BOARD_TEMPS_STOPPED;
  CHECK(!CpMcaObservation::boardFresh(b, true, 0, PIANO_BOARD_TEMP_CONNECTOR));
  b.state = PIANO_BOARD_TEMPS_RUNNING;
  CHECK(!CpMcaObservation::boardFresh(b, false, 0, PIANO_BOARD_TEMP_CONNECTOR));
}
void busOcpTracksLiveCurrent() {
  Replay b;
  b.running();
  b.driver.adc.ibus_ma = 4200;
  b.temp = 100;  // 10.0 C: the stock 8-13 C row, 4320 mA with the buck paused (2160 mA bus), while live ibus is still 4200 mA
  b.now += 800;
  b.step();
  CHECK(b.state.state == PIANO_CPS_CC);
  CHECK(b.plan.ibus_target_ma == 2160);
  // BUSOCP must stay above live 4200 mA + 1000 mA margin (= 5000 mA), never slashed to the new target's
  CHECK(b.state.busocp_ma >= 5000);
  // Once PPS steps down and live ibus follows to 1700 mA, BUSOCP follows the target
  b.driver.adc.ibus_ma = 1700;
  b.now += 800;
  b.step();
  CHECK(b.state.busocp_ma >= 3000 && b.state.busocp_ma <= 3250);
}
void consecutiveStepDownRenewsLease() {
  Replay b;
  b.running();
  const uint64_t startAck = b.ack.atMs;
  b.driver.adc.ibus_ma = 4250;
  b.temp = 150;  // 15.0 C: the stock 13-18 C row, 7232 mA (3616 mA bus) -> consecutive 700 ms step-downs
  for (unsigned i = 0; i < 14; ++i) {
    b.now += 750;
    b.step();
    CHECK(b.state.state == PIANO_CPS_CC);
    if (b.plan.out.req_valid & PIANO_CP_REQ_PPS) {
      b.send(0);
      // Simulate a newer step-down being queued BEFORE the previous step-down's MCA cycle completes:
      // queued() must preserve lastAtMs/lastWord so the next completed cycle still refreshes pps_confirmed_ms.
      if (i % 2 == 1) {
        b.ack.queued(b.m.links, b.attach, b.state.req_word - (1u << 16));
        b.busMv = int32_t(b.state.req_mv) - 600;
        b.cycle();
      } else {
        b.busMv = int32_t(b.state.req_mv) - 600;
        b.cycle();
      }
    }
  }
  CHECK(b.state.state == PIANO_CPS_CC);
  CHECK(b.now >= startAck + PIANO_CPS_PPS_EXPIRE_MS + 1000);
  CHECK(b.state.pps_confirmed_ms > startAck);
}
// chgfast ONE change (2026-12-01): the send-time verdict of the session's own word. A PPS word above the 4100 mA budget whose
// only failing term is the auth is sent clamped to 4100 mA (the Run 5 word), never dropped in silence; a genuine held/safe/
// mcaSafe refusal still drops and names its term.
void wordGate()
{
  const uint32_t run5ish = (7960u / 20) << 16 | 6000u / 50;   // 7960 mV / 6000 mA: tonight's ask, at the verified budget
  // (i) the auth alone not current: sent, clamped to 4100 mA, same voltage
  {
    const CpWordVerdict v = cp_word_gate(run5ish, 6000, true, true, false, false, false, false, false, false,
                                         false, true, true, true, true, true, false);
    CHECK(v.send && v.clamped);
    CHECK(v.word == ((7960u / 20) << 16 | 4100u / 50));
    CHECK(!v.why[0]);
  }
  // the auth current: the 6000 mA word goes out as asked, unclamped
  {
    const CpWordVerdict v = cp_word_gate(run5ish, 6000, true, true, false, false, false, false, false, false,
                                         false, true, true, true, true, true, true);
    CHECK(v.send && !v.clamped && v.word == run5ish);
  }
  // a word at or below 4100 mA with the auth not current: sent unclamped (the original clause could not have dropped it either)
  {
    const uint32_t word = (8100u / 20) << 16 | 4100u / 50;
    const CpWordVerdict v = cp_word_gate(word, 6000, true, true, false, false, false, false, false, false,
                                         false, true, true, true, true, true, false);
    CHECK(v.send && !v.clamped && v.word == word);
  }
  // (ii) a genuine safety false drops, naming the term
  {
    const CpWordVerdict v = cp_word_gate(run5ish, 6000, false, true, false, false, false, false, false, false,
                                         false, true, true, true, true, true, true);
    CHECK(!v.send && !v.clamped && !std::strcmp(v.why, "held"));
  }
  {
    const CpWordVerdict v = cp_word_gate(run5ish, 6000, true, true, false, false, true, false, false, false,
                                         false, true, true, true, true, true, true);
    CHECK(!v.send && !std::strcmp(v.why, "safe(safety-stop)"));
  }
  {
    const CpWordVerdict v = cp_word_gate(run5ish, 6000, true, false, false, false, false, false, false, false,
                                         false, true, false, false, true, true, true);
    CHECK(!v.send && !std::strcmp(v.why, "safe(running,charge-enable,lpd)"));
  }
  {
    const CpWordVerdict v = cp_word_gate(run5ish, 6000, true, true, false, false, false, false, false, false,
                                         false, true, true, true, true, false, true);
    CHECK(!v.send && !std::strcmp(v.why, "mcaSafe"));
  }
}
// Tablet 1, 2026-12-31: a renewal queued while a cycle runs leaves when the cycle ends, and that cycle is then newer than the
// session's last pass. Judged by the pass's clock the reading lay in the future: the word was dropped, and three drops ended the lease.
void renewalAfterTheCycle()
{
  CpMcaObservation o;
  o.link = 2; o.attachMs = 100; o.sampledMs = 5030;
  PianoCpSys sys = {};
  sys.attached = 1; sys.now_ms = 5000;   // the pass that queued the word
  CHECK(!o.current(sys, 2, 100));        // for that pass itself the later cycle does not exist
  CHECK(o.current(sys, 2, 100, 5031));   // for the word leaving now it is 1 ms old
  CHECK(!o.current(sys, 2, 100, 5030 + CpMcaObservation::kFreshMs + 1));
  CHECK(!o.current(sys, 3, 100, 5031) && !o.current(sys, 2, 101, 5031));
  sys.attached = 0;
  CHECK(!o.current(sys, 2, 100, 5031));
}
// chgalign round 3 item 2 (2026-12-01): the 6 A budget exists only on a PD_VERIFIED re-read from the firmware completed
// after THIS session's start. The pre-start cache does not count (the start re-arms the codec list), a 0/absent re-read
// and a stale or foreign attachment all end it.
void postStartVerified()
{
  PianoCpSys sys{};
  sys.now_ms = 100000;
  sys.attached = 1;
  CpMcaObservation o;
  o.sampledMs = 99000;   // before the start: the cache the start invalidated
  o.link = 1;
  o.attachMs = 1;
  CHECK(!cp_post_start_verified(0, o, sys, 1, 1));          // no start known
  CHECK(!cp_post_start_verified(99500, o, sys, 1, 1));      // sampled before the start
  o.sampledMs = 100000;                                     // == the start is still not after it
  CHECK(!cp_post_start_verified(100000, o, sys, 1, 1));
  o.verified = true;                                        // the re-read answered 1, after the start, current
  CHECK(cp_post_start_verified(99500, o, sys, 1, 1));
  o.verified = false;                                       // the re-read answered 0 / its read went absent
  CHECK(!cp_post_start_verified(99500, o, sys, 1, 1));
  o.verified = true;
  o.sampledMs = 100000 - CpMcaObservation::kFreshMs - 1;    // past the freshness
  CHECK(!cp_post_start_verified(o.sampledMs - 1, o, sys, 1, 1));
  o.sampledMs = 100000;
  CHECK(!cp_post_start_verified(99500, o, sys, 2, 1));      // another service generation
  CHECK(!cp_post_start_verified(99500, o, sys, 1, 2));      // another attachment
  sys.attached = 0; sys.physical_sink = 0;
  CHECK(!cp_post_start_verified(99500, o, sys, 1, 1));      // nothing attached
}
// A notification alone does not restart the cycle. An explicit owner refresh at its deadline still restarts
// (PianoMca.c piano_mca_receive, after advance()), so the bus (field 0, the policy's attach term) is re-read at once instead
// of after the whole pass-through; before, piano_mca_refresh only set refresh_wanted and finish() honored it at the cycle end.
void notificationRestartsAtAnswerBoundary() {
  Replay b;
  uint8_t req[PIANO_MCA_REQUEST_BYTES]{};
  uint8_t notify[16]{};
  piano_contract_put32(notify, PIANO_MCA_OWNER);
  piano_contract_put32(notify + 4, PIANO_MCA_TYPE_NOTIFY);
  const uint32_t cycles = b.m.cycles, notes = b.m.notifications;
  // Read PD state and source PDOs immediately after the bus and source type,
  // before the rest of the cycle can delay a new contract.
  piano_mca_refresh(&b.m);
  const uint32_t head[] = {PIANO_MCA_BUS_VOLTAGE, PIANO_MCA_BUS_CURRENT, PIANO_MCA_REAL_TYPE,
                           PIANO_MCA_PD_STATE, PIANO_MCA_PDOS};
  for (uint32_t prop : head) {
    CHECK(piano_mca_next(&b.m, req) && piano_contract_u32(req + 8) == PIANO_MCA_OP_READ && piano_contract_u32(req + 12) == prop);
    CHECK(b.reply(req) == McaAnswer);
  }
  CHECK(b.m.cursor == McaIcl && b.m.cycles == cycles && !b.m.refresh_wanted && !b.m.queued);
  // The worker requests a refresh only once due. The codec leaves the cursor and refresh flag alone.
  CHECK(piano_mca_receive(&b.m, notify, sizeof notify) == McaNotified && b.m.notifications == notes + 1);
  CHECK(!b.m.refresh_wanted);
  piano_mca_refresh(&b.m);
  CHECK(b.m.refresh_wanted && b.m.cursor == McaIcl && b.m.cycles == cycles);
  // ONE more read answer, the field in flight: the restart lands at this boundary (refresh_wanted spent, back at field 0)
  CHECK(piano_mca_next(&b.m, req) && piano_contract_u32(req + 12) == PIANO_MCA_ICL);
  CHECK(b.reply(req) == McaAnswer && !b.m.refresh_wanted && b.m.cursor == McaBusVoltage && b.m.cycles == cycles);
  // the next request is the bus again (field 0), not the old next field (the battery temperature)
  CHECK(piano_mca_next(&b.m, req) && piano_contract_u32(req + 8) == PIANO_MCA_OP_READ && piano_contract_u32(req + 12) == PIANO_MCA_BUS_VOLTAGE);
  CHECK(b.reply(req) == McaAnswer && piano_mca_has(&b.m, McaBusVoltage) && b.m.cursor == McaBusCurrent);
  // the restarted cycle ends as a normal one: one completed pass-through counts (cycles + 1), then the codec is idle
  int r = McaAnswer;
  unsigned answers = 0;
  while (r != McaCycleDone && answers < McaFields) {
    CHECK(piano_mca_next(&b.m, req) && piano_contract_u32(req + 8) == PIANO_MCA_OP_READ);
    r = b.reply(req);
    CHECK(r == McaAnswer || r == McaCycleDone);
    ++answers;
  }
  CHECK(r == McaCycleDone && answers && answers < McaFields && b.m.cycles == cycles + 1 && b.m.cursor == 0xffu);   // 0xff: NO_CYCLE
  CHECK(!piano_mca_next(&b.m, req));
  // the !queued guard: a write queued mid-cycle keeps drop_write()'s write-then-readback order (the writes go first, the
  // remembered refresh follows their last answer), so the notification is honored neither at the boundary nor at the cycle's end
  piano_mca_refresh(&b.m);
  CHECK(piano_mca_next(&b.m, req) && piano_contract_u32(req + 12) == PIANO_MCA_BUS_VOLTAGE && b.reply(req) == McaAnswer);
  CHECK(piano_mca_queue(&b.m, PIANO_MCA_ICL, 1500, 4) == 0 && b.m.queued == 1);
  CHECK(piano_mca_receive(&b.m, notify, sizeof notify) == McaNotified && !b.m.refresh_wanted && b.m.cursor == McaBusCurrent);
  piano_mca_refresh(&b.m);
  CHECK(piano_mca_next(&b.m, req) && piano_contract_u32(req + 12) == PIANO_MCA_BUS_CURRENT);
  CHECK(b.reply(req) == McaAnswer && b.m.refresh_wanted && b.m.cursor == McaType);   // deferred: not restarted at the boundary
  r = McaAnswer;
  answers = 0;
  while (r != McaCycleDone && answers < McaFields) {
    CHECK(piano_mca_next(&b.m, req) && piano_contract_u32(req + 8) == PIANO_MCA_OP_READ);
    r = b.reply(req);
    ++answers;
  }
  CHECK(r == McaCycleDone && b.m.cycles == cycles + 2 && b.m.refresh_wanted && b.m.queued == 1);   // still remembered: the write is owed
  // the write goes out first, and its answer releases the refresh: the bus is re-read right after it
  CHECK(piano_mca_next(&b.m, req) && piano_contract_u32(req + 8) == PIANO_MCA_OP_WRITE && piano_contract_u32(req + 12) == PIANO_MCA_ICL);
  CHECK(b.reply(req) == McaWritten && !b.m.queued && !b.m.refresh_wanted && b.m.cursor == McaBusVoltage);
  CHECK(piano_mca_next(&b.m, req) && piano_contract_u32(req + 12) == PIANO_MCA_BUS_VOLTAGE);
}
// chg-events (2026-12-01): the answer-boundary restart is capped at two in a row, so an owner that refreshes between every
// answer cannot pin the cycle at field 0: the third refresh goes back to the old wait-for-the-cycle-end path, the cycle
// completes (cycles counts, the 5 s sweep's decisions and the cp capture keep their pacing), and the counter resets.
void refreshStormStillCompletesCycles() {
  Replay b;
  uint8_t req[PIANO_MCA_REQUEST_BYTES]{};
  const uint32_t cycles = b.m.cycles;
  piano_mca_refresh(&b.m);
  // two restarts in a row land (the bus is re-read each time), a refresh before every answer
  CHECK(piano_mca_next(&b.m, req) && piano_contract_u32(req + 12) == PIANO_MCA_BUS_VOLTAGE);
  piano_mca_refresh(&b.m);
  CHECK(b.reply(req) == McaAnswer && b.m.refresh_restarts == 1 && b.m.cursor == McaBusVoltage && !b.m.refresh_wanted);
  CHECK(piano_mca_next(&b.m, req) && piano_contract_u32(req + 12) == PIANO_MCA_BUS_VOLTAGE);
  piano_mca_refresh(&b.m);
  CHECK(b.reply(req) == McaAnswer && b.m.refresh_restarts == 2 && b.m.cursor == McaBusVoltage);
  // the third refresh is capped: remembered only, the cycle continues past the bus
  CHECK(piano_mca_next(&b.m, req) && piano_contract_u32(req + 12) == PIANO_MCA_BUS_VOLTAGE);
  piano_mca_refresh(&b.m);
  CHECK(b.reply(req) == McaAnswer && b.m.refresh_restarts == 2 && b.m.refresh_wanted && b.m.cursor == McaBusCurrent);
  // the storm keeps up before every answer and the cycle still completes; its end consumes the remembered refresh (queued 0)
  int r = McaAnswer;
  unsigned answers = 0;
  while (r != McaCycleDone && answers < 3 * McaFields) {
    piano_mca_refresh(&b.m);
    CHECK(piano_mca_next(&b.m, req) && piano_contract_u32(req + 8) == PIANO_MCA_OP_READ);
    r = b.reply(req);
    CHECK(r == McaAnswer || r == McaCycleDone);
    ++answers;
  }
  CHECK(r == McaCycleDone && b.m.cycles == cycles + 1 && b.m.refresh_restarts == 0 && !b.m.refresh_wanted && b.m.queued == 0);
  // the storm's last refresh is consumed by finish()'s own restart (the fallback path), so the bus is re-read once more
  CHECK(piano_mca_next(&b.m, req) && piano_contract_u32(req + 8) == PIANO_MCA_OP_READ && piano_contract_u32(req + 12) == PIANO_MCA_BUS_VOLTAGE);
}
// The charger of 2026-12-27: PPS 5-11 V 5 A offered from the start, the firmware already on object 7 at 5 V, the first MiPPS
// command never answered. The real engine, codec, contract, buck policy and planner; the pump's hardware and the source are modeled.
constexpr uint32_t kOpenPps[3][3] = {{5000, 11000, 5000}, {5000, 5000, 3000}, {9000, 9000, 3000}};
constexpr uint32_t kOpenPps6A[3][3] = {{5000, 11000, 6000}, {5000, 5000, 3000}, {9000, 9000, 3000}};

struct Charger {
  PianoMca m{};
  PianoChargeContract contract{};
  ChargeLink buck;
  PianoCpState state{};
  PianoCpPlan plan{};
  PianoCpSys sys{};
  piano_cp_in driver{};
  PianoMipps auth{};
  CpMcaObservation observation;
  CpMcaPpsAck ack;
  GaugeReading packs[2]{};
  piano_board_temps board{};
  const uint32_t (*list)[3];
  unsigned listed;
  uint32_t rdo;
  bool answers, first = false, asked9 = false, started = false;
  uint64_t now = 20000, busReadMs = 0, doneMs = 0, startMs = 0;
  uint32_t busMv = 5000, icl = 3000, fcc = 2000, maxMa = 0, maxMv = 0, floatRaw = 5360;
  int temp = 310, vbat = 3800, conn = 31000;
  uint32_t buckCycle = 0;

  Charger(const uint32_t (*pdos)[3], unsigned n, uint32_t request, bool verified) : list(pdos), listed(n), rdo(request), answers(verified) {
    piano_mca_init(&m, 1, 1);
    LinkOptions o;   // PianoPower::start with the installed boot's defaults and the pump
    o.strictContract = o.sourceMax = o.writes = o.rp = o.ramp = o.pump = o.mippsRequired = true;
    o.hvOrder = o.hvCaps = o.qc = o.fvHot = o.stockTable = o.hvParity = o.awake = true;
    o.health = o.kick = false;
    o.hv = 1;
    o.rpMax = 3000;
    buck.configure(m, o);
    piano_mca_link(&m, 1);
    m.board_allowed = 1;
    m.board_done = 7;
    piano_contract_init(&contract);
    piano_contract_link(&contract, 1);
    piano_contract_allow_firmware_pdos(&contract, 1);
    piano_contract_allow_canon(&contract, 1);
    piano_cp_init(&state);
    CHECK(piano_charge_pump(&buck.cfg));
    state.was_awake = 1;
    driver.present = driver.ctrl2_valid = 1;
    board.version = PIANO_BOARD_TEMPS_VERSION;
    board.valid = 1u << PIANO_BOARD_TEMP_CONNECTOR;
    cycle();
    publish();
    authenticate();
  }

  void publish() {
    contract.stage_connected = contract.stage_sink = contract.stage_pd = 1;
    contract.stage_rdo = rdo;
    contract.stage_pdos = 0;
    piano_contract_publish(&contract, now);
  }

  // The engine against an adapter that acknowledges nothing (the firmware takes every write, the UVDM state stays 0).
  void authenticate() {
    auth.state = PIANO_MIPPS_RUNNING;
    policy();
    step();
    CHECK(state.state == PIANO_CPS_IDLE && !asked9);   // neither the pump nor the 9 V step before the exchange has ended
    if (answers) {
      auth.state = PIANO_MIPPS_DONE;
      auth.verified = auth.cleared = 1;
    } else {
      PianoMippsKeys keys{};
      keys.count = 1;
      uint8_t challenge[16]{};
      auth = {};
      const uint64_t began = now;
      CHECK(!piano_mipps_start(&auth, &keys, 0, challenge, now));
      while (auth.state != PIANO_MIPPS_DONE) {
        PianoMippsRequest q{};
        piano_mipps_next(&auth, now, 1, 1, &q);
        if (q.kind == PIANO_MIPPS_REQ_NONE) {now = q.wait_until_ms > now ? q.wait_until_ms : now + 1; continue;}
        uint8_t zero[16]{};
        if (q.prop == PIANO_MCA_BUS_VOLTAGE) piano_contract_put32(zero, 5000000);
        piano_mipps_reply(&auth, now, 0, zero, q.kind == PIANO_MIPPS_REQ_WRITE ? 0 : q.len);
        CHECK(now < began + 10000);
      }
      CHECK(!auth.verified && auth.cleared && auth.error == PIANO_MIPPS_E_TIMEOUT && now - began >= 1000 && now - began < 1500);
    }
    doneMs = now;
  }

  bool failed() const {return !auth.verified && auth.cleared && auth.error != PIANO_MIPPS_OK && observation.sampledMs > doneMs;}
  bool passed() const {return auth.verified && auth.cleared && observation.verified && observation.sampledMs > doneMs;}

  void cycle() {
    ++now;
    uint8_t req[PIANO_MCA_REQUEST_BYTES]{};
    piano_mca_refresh(&m);
    for (bool done = false; !done;) {
      CHECK(piano_mca_next(&m, req) && piano_contract_u32(req + 8) == PIANO_MCA_OP_READ);
      uint8_t resp[PIANO_MCA_RESPONSE_BYTES]{};
      std::memcpy(resp, req, 16);
      std::memcpy(resp + 20, req + 16, 4);
      uint32_t value = 0;
      switch (piano_contract_u32(req + 12)) {
      case PIANO_MCA_PDOS: std::memcpy(resp + 24, list, listed * sizeof list[0]); value = list[0][0]; break;
      case PIANO_MCA_BUS_VOLTAGE: value = busMv * 1000; busReadMs = now; break;
      case PIANO_MCA_PD_STATE: value = 2; break;
      case PIANO_MCA_REAL_TYPE: value = listed == 3 ? PIANO_MCA_TYPE_PD_PPS : PIANO_MCA_TYPE_PD; break;
      case PIANO_MCA_CHARGE_ENABLE: value = 1; break;
      case PIANO_MCA_PD_VERIFIED: value = auth.verified; break;
      case PIANO_MCA_ICL: value = icl; break;
      case PIANO_MCA_TBAT: value = 31; break;
      case PIANO_MCA_TERM_VOLT: value = floatRaw; break;
      default: break;
      }
      piano_contract_put32(resp + 24, value);
      const int r = piano_mca_receive(&m, resp, sizeof resp);
      CHECK(r == McaAnswer || r == McaCycleDone);
      done = r == McaCycleDone;
    }
    observation.capture(m, now, buck.st.attach_ms, busReadMs);
    piano_contract_offer_pdos(&contract, m.pdo, m.pdos, true);
  }

  void input() {
    for (auto &pack : packs) {
      pack.ok = true;
      pack.socPct = 30;
      pack.tempDeciC = temp;
      pack.voltageMv = vbat;
      pack.currentMa = 2000;
    }
    board.milli_c[PIANO_BOARD_TEMP_CONNECTOR] = conn;
    LinkView v;
    v.nowMs = now;
    v.contract = &contract;
    v.safetyFresh = v.packsFresh = true;
    v.cpOff = !plan.owns_volt;
    v.packs = packs;
    v.packsMs = now;
    v.board = &board;
    v.mippsBusy = auth.state != PIANO_MIPPS_DONE;
    v.mippsCurrent = auth.verified;
    v.mippsFailed = !auth.verified && auth.error != PIANO_MIPPS_OK;
    v.cpFirst = first;
    if (plan.owns_volt) {
      v.cpBuckOwned = true;
      v.cpBuckIclMa = uint16_t(plan.out.buck_icl_ma);
      v.cpBuckFccMa = uint16_t(plan.out.buck_fcc_ma);
    }
    ChargeLink::fill(buck.in, m, v);
  }

  void policy() {
    input();
    piano_charge_decide(&buck.cfg, &buck.in, &buck.st, &buck.plan);
    for (unsigned i = 0; i < buck.plan.writes; ++i) {
      const auto &w = buck.plan.write[i];
      if (w.property == PIANO_MCA_ICL) icl = w.value;
      if (w.property == PIANO_MCA_FCC) fcc = w.value;
      if (w.property == PIANO_MCA_TERM_VOLT) floatRaw = piano_charge_fv_raw(w.value);
      if (w.property == PIANO_MCA_PD_FIXED && w.value == 9000) {
        CHECK(!plan.owns_volt);
        asked9 = true;
        busMv = 8918;
        rdo = listed == 3 ? 0x230280a0 : 0x2304b12c;
      }
      if (w.property == PIANO_MCA_PPS && w.value >> 16 == 450) {   // the buck's PPS 9 V: object 7 again, as this source always reads
        CHECK(!plan.owns_volt);
        asked9 = true;
        busMv = 8918;
        rdo = 7u << 28 | 450u << 9 | (w.value & 0xffff);
      }
      piano_charge_ack(&buck.st, w.property, w.value, 0);
    }
  }

  // PianoPower::runCpSession's order: the system side, the proof, the source, the decision, the word through the codec.
  void step() {
    input();
    piano_charge_cp_sys(&buck.cfg, &buck.in, &buck.st, &sys);
    sys.attach_seq = 1;
    sys.service_generation = m.links;
    sys.cells_valid = 1;
    sys.vbat_min_mv = vbat - 20;
    sys.ibat_a_ma = sys.ibat_b_ma = 2000;
    CpMcaObservation::verifyState(sys, m);
    sys.verify_idle &= auth.state == PIANO_MIPPS_DONE;
    sys.pd_authenticated = ChargeLink::pdAuthenticated(m, auth.verified && auth.cleared);
    sys.pd_auth_failed = failed() && observation.standardCurrent(m, contract, now, buck.st.attach_ms, doneMs, true, false,
                                                                state.mca_authority);   // PianoPower::cpStandardCurrent
    sys.mipps_cleanup_pending = auth.state != PIANO_MIPPS_DONE || !(failed() || passed());
    piano_mipps_fill_cp_in(&auth, 1, &driver);
    const bool current = observation.current(sys, m.links, buck.st.attach_ms);
    driver.mipps_verified = passed() && current;
    driver.post_start_verified = cp_post_start_verified(startMs, observation, sys, m.links, buck.st.attach_ms);
    const bool from9 = buck.st.ladder == PIANO_CHG_LAD_9V;
    if (state.state != PIANO_CPS_IDLE || ((buck.st.hv == PIANO_CHG_HV_OFF || from9) && !buck.st.contract_transition))
      observation.fill(sys, contract, state, passed() || failed(), current, from9);
    sys.buck_readback = current && observation.cycle != buckCycle && observation.iclMa >= 0 && observation.iclMa <= 500;
    if (current) ack.fill(sys, observation, 1);
    driver.now_ms = now;
    first = (driver.mipps_verified || (sys.pd_auth_failed && CpMcaObservation::offersPps(m, contract))) && buck.st.hv == PIANO_CHG_HV_OFF &&
            piano_cp_goes_first(piano_cp_start_gate(&sys, &driver, &state), now - doneMs);
    piano_cp_decide(&sys, &driver, &state, &plan);
    if (plan.events & PIANO_CPS_EV_START) {startMs = now; buckCycle = m.cycles;}
    if (plan.out.action == PIANO_CP_ACT_START) {
      started = true;
      driver.switching = driver.stat_valid = 1;
      driver.adc.valid = ~0u;
      driver.adc.tdie_dc = 400;
    }
    if (plan.out.action == PIANO_CP_ACT_STOP) driver.switching = 0;
    if (plan.out.req_valid & PIANO_CP_REQ_PPS) {
      maxMa = plan.out.pps_ma > maxMa ? plan.out.pps_ma : maxMa;
      maxMv = plan.out.pps_mv > maxMv ? plan.out.pps_mv : maxMv;
      m.cp_high_current = driver.mipps_verified;
      const auto gate = cp_word_gate(plan.pps_word, state.req_ma, true, true, false, false, false, false, false, false,
                                     false, true, true, true, true, true, driver.mipps_verified);
      CHECK(gate.send && !gate.clamped);
      uint8_t req[PIANO_MCA_REQUEST_BYTES]{};
      CHECK(piano_mca_queue(&m, PIANO_MCA_PPS, plan.pps_word, 4) == 0);   // the codec's own allowlist: above 5 A only when verified
      ack.queued(m.links, 1, plan.pps_word);
      CHECK(piano_mca_next(&m, req));
      ack.sequence = m.seq;
      uint8_t resp[PIANO_MCA_RESPONSE_BYTES]{};
      std::memcpy(resp, req, 16);
      std::memcpy(resp + 20, req + 16, 4);
      CHECK(piano_mca_receive(&m, resp, sizeof resp) == McaWritten);
      ack.acknowledge(m, now);
      busMv = plan.out.pps_mv;
    }
    driver.adc.vbus_mv = int32_t(busMv);
    if (driver.switching) driver.adc.ibus_ma = state.state <= PIANO_CPS_OPENING ? 700 : int32_t(plan.ibus_target_ma);
  }

  // `seconds` of the owner's worker: the observer's status, a codec cycle, the first look, the policy
  void run(unsigned seconds) {
    for (unsigned i = 0; i < seconds * 5; ++i) {
      now += 199;
      cycle();
      publish();
      step();
      policy();
    }
  }
};

void offerWatch() {
  PianoMcaOfferWatch w{};
  uint8_t req[PIANO_MCA_REQUEST_BYTES]{}, resp[PIANO_MCA_RESPONSE_BYTES]{};
  auto prepare = [&]() {
    std::memcpy(resp, req, 16);
    piano_contract_put32(resp + 20, piano_contract_u32(req + 16));
  };
  const uint32_t word = (8500u / 20 << 16) | 4100u / 50;
  piano_mca_watch_set(&w, word);
  CHECK(piano_mca_watch_next(&w, 1, req) && piano_contract_u32(req + 12) == PIANO_MCA_PDOS);
  prepare();
  piano_mca_watch_set(&w, 0);
  piano_mca_watch_set(&w, word);
  CHECK(piano_mca_watch_next(&w, 10, req));
  CHECK(piano_mca_watch_receive(&w, resp, sizeof resp) && !w.folded); // previous session
  prepare();
  std::memcpy(resp + 24, kAfter, sizeof kAfter);
  CHECK(!piano_mca_watch_next(&w, 115, req));
  CHECK(piano_mca_watch_receive(&w, resp, sizeof resp) && !w.folded);
  CHECK(piano_mca_watch_next(&w, 120, req));
  prepare();
  piano_contract_put32(resp + 32, 1000);
  piano_contract_put32(resp + 44, 3000);
  CHECK(piano_mca_watch_receive(&w, resp, sizeof resp) && w.folded);
  CHECK(piano_mca_watch_next(&w, 121, req) && piano_contract_u32(req + 8) == PIANO_MCA_OP_WRITE &&
        piano_contract_u32(req + 12) == PIANO_MCA_ICL && !piano_contract_u32(req + 20));
  prepare();
  CHECK(piano_mca_watch_receive(&w, resp, sizeof resp) && w.paused);
  CHECK(!piano_mca_watch_next(&w, 500, req));
}

// 2027-01-01, tablet 2: 3.6-11 V 6 A became 3.6-11 V 4.85 A, and the firmware asked for 5 V. It says so itself (notification 2, in
// the log of tablet 1: 4 ms before the list); the watch reads the list then, not with its next 100 ms.
void offerNotified() {
  const uint32_t word = (10220u / 20 << 16) | 6000u / 50;
  const uint32_t before[][3] = {{3600, 10000, 6000}, {3600, 11000, 6000}, {5000, 5000, 3000}, {9000, 9000, 3000}};
  const uint32_t after[][3] = {{3600, 10000, 4950}, {3600, 11000, 4850}, {5000, 5000, 3000}, {9000, 9000, 3000}};
  PianoMcaOfferWatch w{};
  uint8_t req[PIANO_MCA_REQUEST_BYTES]{};
  const auto notice = [](uint32_t id, uint32_t data = 0, uint32_t owner = PIANO_MCA_OWNER) {
    std::array<uint8_t, 272> n{};
    piano_contract_put32(n.data(), owner); piano_contract_put32(n.data() + 4, PIANO_MCA_TYPE_NOTIFY);
    piano_contract_put32(n.data() + 12, id); piano_contract_put32(n.data() + 16, data);
    return n;
  };
  const auto answer = [&](const uint32_t (*list)[3], unsigned n, const uint8_t *to) {
    uint8_t resp[PIANO_MCA_RESPONSE_BYTES]{};
    std::memcpy(resp, to, 16);
    piano_contract_put32(resp + 20, piano_contract_u32(to + 16));
    for (unsigned i = 0; i < n; ++i) for (unsigned k = 0; k < 3; ++k) piano_contract_put32(resp + 24 + 12 * i + 4 * k, list[i][k]);
    return piano_mca_watch_receive(&w, resp, sizeof resp);
  };
  const auto hears = [&](const std::array<uint8_t, 272> &n) {return piano_mca_watch_notified(&w, n.data(), uint32_t(n.size()));};
  CHECK(!hears(notice(PIANO_MCA_NOTIFY_LIST)));                     // no session: nothing to do
  piano_mca_watch_set(&w, word);
  CHECK(piano_mca_watch_next(&w, 1000, req) && answer(before, 4, req) && !w.folded);
  CHECK(piano_mca_watch_next(&w, 1100, req) && answer(before, 4, req) && !w.folded);   // the same list: on it goes
  // the word comes 20 ms into the 100: without it the next read would be at 1200
  CHECK(!piano_mca_watch_next(&w, 1120, req));
  for (uint32_t id : {0u, 1u, 3u, 5u, 7u, 8u}) CHECK(!hears(notice(id, 2)) && !piano_mca_watch_next(&w, 1120, req));
  CHECK(!hears(notice(PIANO_MCA_NOTIFY_LIST, 0, PIANO_MCA_OWNER_UCSI)) && !piano_mca_watch_next(&w, 1120, req));
  CHECK(hears(notice(PIANO_MCA_NOTIFY_LIST)) && piano_mca_watch_next(&w, 1120, req) && piano_contract_u32(req + 12) == PIANO_MCA_PDOS);
  CHECK(answer(after, 4, req) && w.folded);
  CHECK(!hears(notice(PIANO_MCA_NOTIFY_LIST)));                     // folded: the pause is what is due
  CHECK(piano_mca_watch_next(&w, 1121, req) && piano_contract_u32(req + 8) == PIANO_MCA_OP_WRITE && !piano_contract_u32(req + 20));
  // an answer already on its way when the word comes is the list from before: it is not taken for the new one
  piano_mca_watch_set(&w, 0); piano_mca_watch_set(&w, word);
  uint8_t old[PIANO_MCA_REQUEST_BYTES]{};
  CHECK(piano_mca_watch_next(&w, 2000, old) && hears(notice(PIANO_MCA_NOTIFY_LIST)) && piano_mca_watch_next(&w, 2003, req));
  CHECK(answer(before, 4, old) && !w.folded && !w.list && answer(after, 4, req) && w.folded);
  // ... also when it arrives before the new read went out
  piano_mca_watch_set(&w, 0); piano_mca_watch_set(&w, word);
  CHECK(piano_mca_watch_next(&w, 2500, old) && hears(notice(PIANO_MCA_NOTIFY_LIST)) && answer(before, 4, old) && !w.list);
  CHECK(piano_mca_watch_next(&w, 2501, req) && answer(after, 4, req) && w.folded);
  // another list that still holds the request is another contract too, and so is the same row at another place
  const uint32_t more[][3] = {{3600, 10000, 6000}, {3600, 11000, 6100}, {5000, 5000, 3000}, {9000, 9000, 3000}};
  const uint32_t moved[][3] = {{5000, 5000, 3000}, {9000, 9000, 3000}, {3600, 10000, 6000}, {3600, 11000, 6000}};
  const uint32_t junk[][3] = {{3600, 10000, 6000}, {3600, 11000, 6000}, {5000, 5000, 3000}, {9000, 9000, 3000}, {0, 7, 9}, {65535, 1, 1}};
  const struct {const uint32_t (*list)[3]; unsigned n; bool folds;} then[] = {{more, 4, true}, {moved, 4, true}, {before, 3, true}, {junk, 6, false}, {before, 4, false}};
  for (const auto &t : then) {
    piano_mca_watch_set(&w, 0); piano_mca_watch_set(&w, word);
    CHECK(piano_mca_watch_next(&w, 3000, req) && answer(before, 4, req) && !w.folded);
    piano_mca_watch_set(&w, (9800u / 20 << 16) | 6000u / 50);       // the session's next word: the watch keeps what it knows
    CHECK(piano_mca_watch_next(&w, 3100, req) && answer(t.list, t.n, req) && bool(w.folded) == t.folds);
  }
}

void unauthenticatedPps() {
  // this charger: a pump session within 4100 mA, from its 5 V, the buck's 9 V never in between
  Charger b(kOpenPps, 3, 0x7301f464, false);
  CHECK(!b.contract.valid && piano_contract_unmapped_object(&b.contract) == 7);
  b.run(30);
  CHECK(b.started && !b.asked9 && b.state.state == PIANO_CPS_CC && b.plan.owns_volt && !b.plan.exit_reason);
  CHECK(b.maxMa == 4100 && b.maxMv >= 7900 && b.maxMv <= 11000);
  CHECK(b.plan.ibat_target_ma == 7800 && b.plan.ibus_target_ma <= 4000);

  const auto proof = [&](bool attached, bool busy, uint64_t after) {
    return b.observation.standardCurrent(b.m, b.contract, b.now, b.buck.st.attach_ms, after, attached, busy);
  };
  CHECK(proof(true, false, b.doneMs));
  const auto held = [&]() {
    return b.observation.standardCurrent(b.m, b.contract, b.now, b.buck.st.attach_ms, b.doneMs, true, false, true);
  };
  b.contract.notify_pending = 1; b.contract.notify_ms = b.now;
  CHECK(!proof(true, false, b.doneMs) && held());
  b.contract.connector_event = 1;
  CHECK(!held());
  b.contract.connector_event = 0;
  b.contract.notify_ms -= PIANO_CONTRACT_NOTIFY_GRACE_MS + 1;
  CHECK(!held());
  b.contract.notify_pending = 0;
  CHECK(!proof(false, false, 0) && !proof(true, true, 0) && !proof(true, false, b.observation.busMs));
  ++b.m.links;
  CHECK(!proof(true, false, 0));
  --b.m.links;
  b.m.value[McaVerify] = 1;
  CHECK(!proof(true, false, 0));
  b.m.value[McaVerify] = 0;
  b.now += 8001;
  CHECK(!proof(true, false, 0));

  // the buck was quicker: the pump starts from its 9 V, whose request the RDO names and no table does
  Charger late(kOpenPps, 3, 0x7301f464, false);
  for (unsigned i = 0; i < 25; ++i) {late.now += 199; late.cycle(); late.publish(); late.policy();}
  CHECK(late.asked9 && !late.contract.valid && (late.contract.rdo >> 9 & 0x7ff) * 20 == 9000 && late.buck.st.hv == PIANO_CHG_HV_ON);
  late.run(30);
  CHECK(late.started && late.state.state == PIANO_CPS_CC && late.maxMa == 4100);

  // a 6 A object: the unauthenticated adapter stays within 4.1 A, the authenticated one goes above as before
  Charger six(kOpenPps6A, 3, 0x7301f464, false), verified(kOpenPps6A, 3, 0x7301f464, true);
  six.run(30);
  verified.run(30);
  CHECK(six.state.state == PIANO_CPS_CC && six.maxMa == 4100);
  CHECK(verified.state.state == PIANO_CPS_CC && verified.maxMa > 5000);

  // every stop holds without the authentication
  const auto stops = [&](unsigned reason, const auto &alter) {
    Charger c(kOpenPps, 3, 0x7301f464, false);
    c.run(20);
    CHECK(c.state.state == PIANO_CPS_CC);
    alter(c);
    c.now += 199;
    c.cycle();
    c.publish();
    c.step();
    CHECK(c.plan.exit_reason == reason && c.plan.out.action == PIANO_CP_ACT_STOP && !c.driver.switching);
  };
  stops(PIANO_CPS_EXIT_TAPER, [](Charger &c) {c.vbat = 4560;});
  stops(PIANO_CPS_EXIT_TBAT, [](Charger &c) {c.temp = 550;});
  stops(PIANO_CPS_EXIT_PUMP_FAULT, [](Charger &c) {c.driver.faults = PIANO_CP_FAULT_HW;});
  stops(PIANO_CPS_EXIT_CONN, [](Charger &c) {c.conn = 60000;});   // stock's connector rule, from this pass's reading
  stops(PIANO_CPS_EXIT_CONTRACT, [](Charger &c) {c.doneMs = ~0ull;});        // another attachment's result proves nothing
  stops(PIANO_CPS_EXIT_AUTH_LOST, [](Charger &c) {c.state.req_ma = 4150;});  // above the unauthenticated cap

  // Each reading of the proof missing for one pass, as the worker can meet it: the pump goes on. Missing for good: CONTRACT in time.
  struct Term {const char *what; void (*f)(Charger &);};
  std::vector<const char *> named;
  const Term terms[] = {
    {"a connector event (captured 2026-12-13, seconds after a voltage request): the status is invalid until the next one answers",
     [](Charger &c) {c.contract.connector_event = 1; piano_contract_invalidate(&c.contract, PIANO_CONTRACT_CHANGED, 1);}},
    {"a notification older than its grace", [](Charger &c) {c.contract.notify_pending = 1; c.contract.notify_ms = c.now - 1001;}},
    {"the status older than 15 s", [](Charger &c) {c.contract.updated_ms = c.now - PIANO_CONTRACT_FRESH_MS - 1;}},
    {"the bus read failed", [](Charger &c) {c.observation.busMs = 0;}},
    {"the bus read older than 8 s", [](Charger &c) {c.observation.busMs = c.now - 8001;}},
    {"VERIFY_PROCESS not read", [](Charger &c) {c.m.valid &= ~(1u << McaVerify);}},
    {"the PD state not read", [](Charger &c) {c.m.valid &= ~(1u << McaPdState);}},
    {"the PD state in a transition", [](Charger &c) {c.m.value[McaPdState] = 5; c.observation.ready = false;}},
    {"a status without PD", [](Charger &c) {c.contract.pd = 0;}},
    {"a cycle without the list", [](Charger &c) {c.observation.ready = false; c.observation.count = 0;}},
  };
  for (const Term &t : terms) {
    const auto pass = [&](Charger &c) {c.now += 199; c.cycle(); c.publish(); t.f(c); c.step();};
    Charger c(kOpenPps, 3, 0x7301f464, false);
    c.run(20);
    CHECK(c.state.state == PIANO_CPS_CC);
    for (unsigned i = 0; i < 5; ++i) {
      pass(c);
      if (!i) named.push_back(c.observation.missing(c.m, c.contract, c.now));
      CHECK(!c.sys.pd_auth_failed && c.state.state == PIANO_CPS_CC && !c.plan.exit_reason && c.driver.switching);
      CHECK(!(c.plan.out.req_valid & PIANO_CP_REQ_PPS));
      c.contract.connector_event = c.contract.notify_pending = 0;
      c.run(2);
      CHECK(c.state.state == PIANO_CPS_CC && c.state.sessions == 1 && c.driver.switching);
    }
    const uint64_t from = c.now;
    while (c.state.state == PIANO_CPS_CC && c.now < from + 20000) {pass(c); c.contract.connector_event = c.contract.notify_pending = 0;}
    if (c.plan.exit_reason != PIANO_CPS_EXIT_CONTRACT) std::printf("  %s: exit %s\n", t.what, piano_cp_exit_name(c.plan.exit_reason));
    CHECK(c.plan.exit_reason == PIANO_CPS_EXIT_CONTRACT && !c.driver.switching && c.now - from <= PIANO_CPS_PROOF_MS + 200);
  }
  const char *const expect[] = {"a connector event", "no current UCSI status", "no current UCSI status", "the bus not read", "the bus reading is old",
                                "VERIFY_PROCESS not read", "the PD state not read", "the PD state is not ready", "the UCSI status is no PD sink",
                                "the last cycle was not complete"};
  CHECK(named.size() == 10);
  for (unsigned i = 0; i < named.size(); ++i) CHECK(!std::strcmp(named[i], expect[i]));
  stops(PIANO_CPS_EXIT_AUTH_LOST, [](Charger &c) {c.state.began_verified = 1;  c.doneMs = ~0ull;});

  // a PD charger without a PPS object: the buck's fixed 9 V, never the pump
  Charger plain(kBefore, 2, 0x1304b12c, false);
  plain.run(30);
  CHECK(!plain.started && plain.asked9 && plain.state.state == PIANO_CPS_IDLE && !plain.maxMa);
}
}  // namespace

// W-556: a list with a range that is not the pump's. From ordinary PD that is the answer, and the buck's 9 V comes at once. A verified adapter's
// ranges come into the list after its authentication: the pump's turn stays, and it starts when they are there.
void rangeToCome() {
  constexpr uint32_t kShort[3][3] = {{3300, 5900, 3000}, {5000, 5000, 3000}, {9000, 9000, 3000}};
  Charger plain(kShort, 3, 0x1304b12c, false);
  plain.run(1);
  CHECK(plain.state.gate == PIANO_CPS_GATE_RANGE && !plain.first);
  plain.run(4);
  CHECK(plain.asked9 && !plain.state.sessions);
  Charger own(kShort, 3, 0x1304b12c, true);
  own.run(3);
  CHECK(own.state.gate == PIANO_CPS_GATE_SOURCE && own.first && !own.asked9);
  own.list = kOpenPps6A;
  own.run(10);
  CHECK(own.state.sessions == 1 && own.state.state == PIANO_CPS_CC && !own.asked9);
}

int main()
{
  lifecycle();
  rangeToCome();
  gatesAndStops();
  failedRenewal();
  rowAbove();
  boardFreshness();
  busOcpTracksLiveCurrent();
  consecutiveStepDownRenewsLease();
  wordGate();
  renewalAfterTheCycle();
  postStartVerified();
  notificationRestartsAtAnswerBoundary();
  refreshStormStillCompletesCycles();
  offerWatch();
  offerNotified();
  unauthenticatedPps();
  std::puts("cp_mca_host: captured object 7, physical-proof gates, scoped PPS renewal, guarded 5 V return, the chgfast word gate, the post-start verified re-read, the mid-cycle owner refresh and its storm cap, the unauthenticated PPS source passed");
}
