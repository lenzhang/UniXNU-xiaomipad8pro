// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "ChargeLink.h"
#include "ChargePumpMca.h"
#include "ChargePumpImpl.h"
#include <cstdio>
#include <cstdlib>
#include <initializer_list>

using pianopower::CpMcaObservation;

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "%d: %s\n", __LINE__, #x); std::abort(); } } while (0)

namespace {

constexpr uint32_t ppsWord(unsigned mv, unsigned ma) { return (mv / 20) << 16 | ma / 50; }

void readCycle(PianoMca &m, unsigned advertised, unsigned verified)
{
  piano_mca_refresh(&m);
  uint8_t req[PIANO_MCA_REQUEST_BYTES]{};
  while (piano_mca_next(&m, req)) {
    uint8_t reply[PIANO_MCA_RESPONSE_BYTES]{};
    for (unsigned i = 0; i < 16; ++i) reply[i] = req[i];
    piano_contract_put32(reply + 20, m.seq);
    const auto put = [&](unsigned field, unsigned value) { piano_contract_put32(reply + 24 + 4 * field, value); };
    switch (m.sent_property) {
      case PIANO_MCA_PD_STATE: put(0, 2); break;
      case PIANO_MCA_PD_VERIFIED: put(0, verified); break;
      case PIANO_MCA_BUS_VOLTAGE: put(0, 5000000); break;
      case PIANO_MCA_PDOS:
        put(0, 5000); put(1, 5000); put(2, 3000);
        put(3, 3300); put(4, 11000); put(5, advertised);
        put(6, 3300); put(7, 8400); put(8, 3000);
        break;
    }
    const int rc = piano_mca_receive(&m, reply, sizeof reply);
    CHECK(rc == McaAnswer || rc == McaCycleDone);
  }
}

struct Pump {
  PianoCpSys in{};
  PianoCpState st{};
  PianoCpPlan plan{};
  piano_cp_in drv{};

  explicit Pump(unsigned ma = 6000, bool verified = true) {
    piano_cp_init(&st);
    st.was_awake = 1;
    in.now_ms = 4000;
    in.attach_seq = in.service_generation = 1;
    in.attached = in.awake = in.physical_sink = 1;
    in.src_kind = PIANO_CPS_SRC_PPS;
    in.apdo_min_mv = 3300;
    in.apdo_max_mv = 11000;
    in.apdo_ma = ma;
    in.mca_ready = in.mca_entry = in.contract_valid = in.verify_idle = in.pd_authenticated = 1;
    in.bus_valid = in.gauges_valid = in.cells_valid = in.conn_valid = 1;
    in.vbus_mv = 5000;
    in.soc_pct = 40; in.ffc_eligible = 1; in.ibat_a_ma = in.ibat_b_ma = 1500;
    in.vbat_min_mv = 3880;
    in.vbat_max_mv = 3900;
    in.t_cool_dc = in.t_warm_dc = in.t_conn_dc = 300;
    in.buck_icl_set_ma = in.buck_fcc_set_ma = 1500;
    drv.present = drv.ctrl2_valid = drv.stat_valid = drv.mipps_done = 1;
    drv.mipps_verified = verified;
    drv.post_start_verified = verified;   // chgalign B2: the worker's post-start re-read, modeled current with the auth
    drv.source_budget_ma = verified ? 6000 : 5000;
  }

  void tick(unsigned ms = 0) {
    in.now_ms += ms;
    piano_cp_decide(&in, &drv, &st, &plan);
    CHECK(plan.ibus_target_ma <= PIANO_CPS_STAGE_IBUS_MA);
    if (plan.out.req_valid & PIANO_CP_REQ_PPS)
      CHECK(plan.out.pps_mv * plan.out.pps_ma / 1000 <= PIANO_CPS_POWER_MW);
  }

  void pauseAck() {
    in.buck_icl_set_ma = 0;
    in.buck_fcc_set_ma = 500;
    in.buck_readback = 1;
    in.buck_pending = 0;
  }

  void ackPps() {
    CHECK(plan.out.req_valid & PIANO_CP_REQ_PPS);
    in.pps_taken_word = plan.pps_word;
    in.pps_ack_ms = in.pps_bus_ms = in.now_ms;
    in.vbus_mv = static_cast<int32_t>(plan.out.pps_mv);
  }

  void start(unsigned expectedMa) {
    tick();
    CHECK(st.state == PIANO_CPS_BUCK_HOLD && plan.out.buck_icl_ma == 0 && plan.out.buck_fcc_ma == 500);
    in.buck_pending = 1;
    tick(100);
    CHECK(st.state == PIANO_CPS_BUCK_HOLD && plan.out.action == PIANO_CP_ACT_NONE);
    pauseAck();
    tick(100);
    CHECK(st.state == PIANO_CPS_SET_START);
    tick(100);
    CHECK(plan.out.pps_ma == expectedMa && plan.out.pps_mv == piano_cp_start_mv(in.vbat_max_mv));
    ackPps();
    tick(100);
    CHECK(st.state == PIANO_CPS_ENABLING);
    tick(100);
    CHECK(plan.out.action == PIANO_CP_ACT_START);
  }

  void running(unsigned expectedMa = 6000) {
    start(expectedMa);
    drv.switching = 1;
    drv.stop_proven = 0;
    drv.adc.valid = (1u << PIANO_CP_ADC_IBUS) | (1u << PIANO_CP_ADC_VBUS) | (1u << PIANO_CP_ADC_TDIE);
    drv.adc.vbus_mv = in.vbus_mv;
    drv.adc.ibus_ma = 800;
    drv.adc.tdie_dc = 450;
    tick(100);
    CHECK(st.state == PIANO_CPS_OPENING);
    tick(300);
    CHECK(st.state == PIANO_CPS_CC);
  }

  void guardedStop(bool latched) {
    CHECK(st.state == PIANO_CPS_STOPPING && plan.owns_volt && !plan.handback);
    drv.switching = 0;
    drv.faults = 0;
    drv.stop_proven = 0;
    pauseAck();
    tick(PIANO_CP_GUARD_MS);
    CHECK(st.state == PIANO_CPS_STOPPING && !plan.handback);
    drv.stop_proven = 1;
    tick(1);
    CHECK(plan.handback && !plan.owns_volt && bool(plan.latched) == latched);
  }
};

void sourceCapability()
{
  PianoMca m{};
  piano_mca_init(&m, 1, 1);
  piano_mca_use_external_policy(&m, 1, 1, 0);
  m.pump = 1;
  readCycle(m, 6100, 0);
  CHECK(m.pdos == 3 && m.pdo[1][2] == 6000 && m.pdo[2][2] == 3000);
  uint32_t offer[7]{};
  CHECK(piano_contract_firmware_pdos(m.pdo, m.pdos, offer) == 3 && (offer[1] & 127u) == 100);

  Pump standard(6000, false);
  PianoChargeContract contract{};
  contract.status_valid = contract.connected = contract.sink = contract.pd = contract.valid = 1;
  contract.updated_ms = standard.in.now_ms;
  CpMcaObservation observation;
  observation.capture(m, standard.in.now_ms, 1, standard.in.now_ms);
  standard.in.apdo_ma = 0;
  standard.in.mca_ready = 0;
  observation.fill(standard.in, contract, standard.st, true, true);
  CHECK(standard.in.mca_entry && standard.in.apdo_ma == 4100 && !observation.verified);
  CHECK(piano_mca_write_allowed_for(&m, PIANO_MCA_PPS, ppsWord(8100, 4100), 4));
  CHECK(!piano_mca_write_allowed_for(&m, PIANO_MCA_PPS, ppsWord(8100, 4150), 4));
  CHECK(!piano_mca_write_allowed_for(&m, PIANO_MCA_PPS, ppsWord(8100, 6000), 4));
  standard.tick();   // its authentication has not finished: the buck keeps this charger, whatever its PPS offers
  CHECK(standard.st.state == PIANO_CPS_IDLE && standard.st.gate == PIANO_CPS_GATE_AUTH && !standard.plan.owns_volt);

  readCycle(m, 1500, 0);
  Pump cable(3000);
  observation.capture(m, cable.in.now_ms, 1, cable.in.now_ms);
  cable.in.mca_ready = 0;
  observation.fill(cable.in, contract, cable.st, false, true);
  CHECK(cable.in.apdo_ma == 3000 && cable.in.apdo_max_mv == 8400);
  cable.start(3000);

  readCycle(m, 6100, 1);
  Pump direct;
  observation.capture(m, direct.in.now_ms, 1, direct.in.now_ms);
  direct.in.mca_ready = 0;
  observation.fill(direct.in, contract, direct.st, false, true);
  CHECK(observation.verified && direct.in.apdo_ma == 4100);
  direct.in.mca_ready = 0;
  observation.fill(direct.in, contract, direct.st, true, true);
  CHECK(direct.in.apdo_ma == 6000);
  m.cp_high_current = 1;
  CHECK(piano_mca_write_allowed_for(&m, PIANO_MCA_PPS, ppsWord(8100, 6000), 4));
  CHECK(!piano_mca_write_allowed_for(&m, PIANO_MCA_PPS, ppsWord(8100, 6050), 4));
  direct.running();
  readCycle(m, 6100, 0);
  CHECK(!piano_mca_write_allowed_for(&m, PIANO_MCA_PPS, ppsWord(8100, 6000), 4));
  direct.drv.mipps_verified = 0;
  direct.tick(100);
  CHECK(direct.plan.exit_reason == PIANO_CPS_EXIT_AUTH_LOST && direct.plan.out.action == PIANO_CP_ACT_STOP);
  direct.guardedStop(true);

  // chgalign B2: verified but the post-start re-read has not landed yet: the start word still goes at the standard 5000 mA
  {
    Pump pre;
    pre.drv.post_start_verified = 0;
    pre.start(5000);
  }

  Pump small(1500);
  small.in.t_warm_dc = 419;
  small.in.apdo_max_mv = piano_cp_start_mv(small.in.vbat_max_mv);
  small.start(1500);
  Pump closed(1000);
  closed.tick();
  CHECK(closed.st.state == PIANO_CPS_IDLE);
  closed.in.apdo_ma = 3000;
  closed.in.t_warm_dc = 550;
  closed.tick(100);
  CHECK(closed.st.state == PIANO_CPS_IDLE);
}

struct Buck {
  PianoMca m{};
  pianopower::ChargeLink link;
  PianoChargeInput in{};
  PianoChargePlan plan{};

  // the installed boot's options (args-governed-defaults.txt); pump: the SC8541 answered, so its session may own the source
  explicit Buck(bool pump = true, bool health = false) {
    piano_mca_init(&m, 1, 1);
    pianopower::LinkOptions options;
    options.strictContract = options.sourceMax = options.rp = options.ramp = true;
    options.rpMax = 3000;
    options.pump = pump;
    options.health = health;
    options.hv = 1;
    options.hvOrder = options.hvCaps = options.qc = options.fvHot = options.stockTable = options.awake = true;
    options.kick = true;
    link.configure(m, options);
    in.now_ms = 1000;
    in.generation = 1;
    in.valid = PIANO_CHG_IN_BUS | PIANO_CHG_IN_TYPE | PIANO_CHG_IN_ICL | PIANO_CHG_IN_FV |
               PIANO_CHG_IN_GAUGES | PIANO_CHG_IN_ENABLE | PIANO_CHG_IN_VERIFY |
               PIANO_CHG_IN_CONN1 | PIANO_CHG_IN_NONPD | PIANO_CHG_IN_HW_AICL | PIANO_CHG_IN_STATUS |
               PIANO_CHG_IN_RAW_SOC | PIANO_CHG_IN_CHGR | PIANO_CHG_IN_SKIN;
    in.safety = PIANO_CHG_SAFE_ALL;
    in.enable = 1;
    in.type = PIANO_CHG_T_FLOAT;
    in.bus_mv = 5000;
    in.icl_ma = 100;
    in.fv_raw = piano_charge_fv_raw(4400);
    in.soc_min_pct = in.soc_max_pct = 50;
    in.raw_soc_bp = 5000;
    in.chgr_status = 3;
    in.t_cool_dc = in.t_warm_dc = in.t_conn1_dc = in.t_chgr_dc = in.t_skin_dc = 300;
    in.vbat_max_mv = 3900;
    in.ibat_ma = 1000;
  }

  void tick(unsigned ms = 500, bool apply = true) {
    in.now_ms += ms;
    in.gauge_ms = in.now_ms;
    link.syncPpsOption(m);
    m.cp_buck_owned = in.cp_buck_owned;
    piano_charge_decide(&link.cfg, &in, &link.st, &plan);
    CHECK(!(plan.events & PIANO_CHG_EV_REFUSED));
    if (!apply) return;
    for (unsigned i = 0; i < plan.writes; ++i) {
      const auto &w = plan.write[i];
      CHECK(piano_mca_write_allowed_for(&m, w.property, w.value, w.bytes));
      piano_charge_ack(&link.st, w.property, w.value, 0);
      switch (w.property) {
        case PIANO_CHG_ICL: in.icl_ma = static_cast<int32_t>(w.value); break;
        case PIANO_CHG_FV: in.fv_raw = piano_charge_fv_raw(w.value); break;
        case PIANO_CHG_ENABLE: in.enable = static_cast<int32_t>(w.value); break;
        case PIANO_CHG_AICL_ENABLE: in.hw_aicl = 1; break;
      }
    }
  }

  bool writes(unsigned prop, unsigned value) const {
    for (unsigned i = 0; i < plan.writes; ++i)
      if (plan.write[i].property == prop && plan.write[i].value == value) return true;
    return false;
  }

  void pd(bool fixed9) {
    in.valid = (in.valid & ~PIANO_CHG_IN_NONPD) | PIANO_CHG_IN_CONTRACT | PIANO_CHG_IN_SOURCE | PIANO_CHG_IN_PDOS;
    in.type = PIANO_CHG_T_PD;
    in.contract_generation = in.contract_link_generation = 1;
    in.contract_protocol = 1;
    in.contract_object = 1;
    in.contract_ma = 3000;
    in.contract_mv = 5000;
    in.pdos = 3;
    in.pdo[0][0] = in.pdo[0][1] = 5000; in.pdo[0][2] = 3000;
    in.pdo[1][0] = in.pdo[1][1] = 9000; in.pdo[1][2] = fixed9 ? 3500 : 0;
    in.pdo[2][0] = 3300; in.pdo[2][1] = 11000; in.pdo[2][2] = 6000;
    in.fixed9_ma = fixed9 ? 3500 : 0;
    in.pps9_ma = 6000;
    in.pps9_object = 3;
  }
};

void parallelBuck()
{
  Pump pump;
  pump.running();
  Buck buck;
  buck.in.cp_buck_owned = 1;
  buck.in.safety &= ~PIANO_CHG_SAFE_CP_OFF;
  buck.in.bus_mv = pump.in.vbus_mv;
  constexpr unsigned icl[] = {500, 1500, 2000, 2500};
  for (unsigned i = 0; i < 4; ++i) {
    constexpr int stage[] = {800, 2300, 3000, 3300};
    constexpr int draw[] = {0, 450, 1300, 1950};
    pump.drv.adc.ibus_ma = stage[i];
    pump.in.buck_ibus_valid = 1;
    pump.in.buck_ibus_ma = draw[i];
    pump.tick(700);
    CHECK(pump.plan.out.buck_fcc_ma == 1000 * (i + 1) && pump.plan.out.buck_icl_ma == icl[i]);
    pump.in.buck_ibus_valid = 1;
    pump.in.buck_ibus_ma = 0;
    if (pump.plan.pps_word) pump.ackPps();
    pump.tick(700);  // The vote has not yet reached the codec.
    CHECK(pump.plan.out.buck_icl_ma == icl[i] && pump.plan.ibus_target_ma <= 6000 - icl[i]);
    if (pump.plan.pps_word) pump.ackPps();
    pump.in.buck_ibus_valid = 0;
    buck.in.cp_buck_icl_ma = static_cast<uint16_t>(pump.plan.out.buck_icl_ma);
    buck.in.cp_buck_fcc_ma = static_cast<uint16_t>(pump.plan.out.buck_fcc_ma);
    buck.tick();
    CHECK(buck.link.st.icl_set == icl[i] && buck.link.st.fcc_set == 1000 * (i + 1));
    pump.in.buck_icl_set_ma = buck.link.st.icl_set;
    pump.in.buck_fcc_set_ma = buck.link.st.fcc_set;
  }
  pump.in.buck_ibus_valid = 1;
  pump.in.buck_ibus_ma = 2300;
  pump.tick(700);
  CHECK(pump.plan.ibus_target_ma == 3700);
  pump.in.buck_ibus_ma = 1600;
  pump.tick(700);
  CHECK(pump.plan.ibus_target_ma == 4000);
  pump.in.vbat_max_mv = 4500;   // 40 mV below the fast profile's 4540
  pump.tick(700);
  CHECK(pump.st.state == PIANO_CPS_CV && pump.plan.out.buck_icl_ma == 0 && pump.plan.out.buck_fcc_ma == 500);
  buck.in.cp_buck_icl_ma = 0;
  buck.in.cp_buck_fcc_ma = 500;
  buck.tick();
  CHECK(buck.writes(PIANO_CHG_ICL, 0) && buck.writes(PIANO_CHG_FCC, 500));
  CHECK(buck.plan.write[0].property == PIANO_CHG_FCC && buck.plan.write[1].property == PIANO_CHG_ICL);
  pump.in.t_warm_dc = 550;
  pump.tick(500);
  CHECK(pump.plan.out.action == PIANO_CP_ACT_STOP && pump.plan.out.buck_icl_ma == 0);
  pump.drv.stop_proven = 1;
  pump.drv.switching = 0;
  pump.in.buck_readback = 0;
  pump.tick(PIANO_CP_GUARD_MS);
  CHECK(!pump.plan.handback && pump.plan.owns_volt);
  pump.pauseAck();
  pump.tick(1);
  CHECK(pump.plan.handback && !pump.plan.latched);

  buck.in.cp_buck_owned = 0;
  buck.in.cp_buck_fcc_ma = 0;
  buck.in.safety = PIANO_CHG_SAFE_ALL;
  buck.in.bus_mv = 5000;
  buck.in.type = PIANO_CHG_T_SDP;
  buck.link.st.restart_aicl = 1;
  buck.tick();
  CHECK(!buck.writes(PIANO_CHG_RESTART_AICL, 1));
  for (unsigned retry = 0; retry < 5 && !buck.writes(PIANO_CHG_RESTART_AICL, 1); ++retry) buck.tick();
  CHECK(buck.writes(PIANO_CHG_RESTART_AICL, 1));
}

void retryAndGuards()
{
  Pump consecutive;
  for (unsigned i = 1; i <= 5; ++i) {
    consecutive.running();
    consecutive.tick(700);  // successful regulation must not reset the attachment counter
    if (consecutive.plan.pps_word) consecutive.ackPps();
    consecutive.drv.faults = PIANO_CP_FAULT_BUS;
    consecutive.tick(100);
    CHECK(consecutive.plan.exit_reason == PIANO_CPS_EXIT_I2C);
    consecutive.guardedStop(i == 5);
    CHECK(consecutive.st.total_errors == i && consecutive.st.chip_errors == i);
    if (i < 5) {
      // the first three again at once; after the third in a row the fixed contract has 30 s first (ChargePumpRoute.h)
      CHECK(consecutive.st.route.fell_back == (i >= PUMP_ROUTE_QUICK));
      if (consecutive.st.route.fell_back) {
        consecutive.tick(unsigned(consecutive.st.route.next_ms - consecutive.in.now_ms) - 1);
        CHECK(consecutive.st.state == PIANO_CPS_IDLE && consecutive.st.gate == PIANO_CPS_GATE_RETRY);
        consecutive.in.now_ms++;
      }
      consecutive.in.vbus_mv = 5000;
    }
  }
  consecutive.in.attach_seq++;
  consecutive.tick(100);
  CHECK(!consecutive.plan.latched && consecutive.st.total_errors == 0);

  Pump total;
  for (unsigned i = 1; i <= 11; ++i) {
    total.running();
    total.st.state = PIANO_CPS_OPENING;   // an opening read counts only towards the total
    if (total.plan.out.req_valid & PIANO_CP_REQ_PPS) total.ackPps();
    CHECK(total.st.chip_errors == 0);
    total.drv.faults = PIANO_CP_FAULT_BUS;
    total.tick(100);
    total.guardedStop(false);   // each session carried current: no quota, and no source errors kept
    CHECK(total.st.total_errors == 0 && total.st.chip_errors == 0 && total.st.exits[PIANO_CPS_EXIT_I2C] == i);
    CHECK(total.st.route.fell_back == (i >= PUMP_ROUTE_QUICK));
    if (total.st.route.fell_back) total.in.now_ms = total.st.route.next_ms;
    total.in.vbus_mv = 5000;
  }

  const auto check = [](unsigned reason, auto fault, bool terminal) {
    Pump p;
    p.running();
    fault(p);
    p.tick(100);
    CHECK(p.plan.exit_reason == reason && p.plan.out.action == PIANO_CP_ACT_STOP);
    p.guardedStop(terminal);
  };
  check(PIANO_CPS_EXIT_TBAT, [](Pump &p) {p.in.t_warm_dc = 550;}, false);
  check(PIANO_CPS_EXIT_CONN, [](Pump &p) {p.in.conn_valid = 0;}, false);
  check(PIANO_CPS_EXIT_TDIE, [](Pump &p) {p.drv.adc.tdie_dc = 1250;}, false);
  check(PIANO_CPS_EXIT_CELL_OCP, [](Pump &p) {p.in.ibat_a_ma = 7000;}, false);
  check(PIANO_CPS_EXIT_CELL_OCP, [](Pump &p) {p.in.ibat_a_ma = 9001;}, true);
  check(PIANO_CPS_EXIT_CELL_OCP, [](Pump &p) {p.in.ibat_b_ma = -7001;}, true);
  check(PIANO_CPS_EXIT_BUS_HIGH, [](Pump &p) {p.drv.adc.vbus_mv = 11000;}, true);
  check(PIANO_CPS_EXIT_WATCHDOG, [](Pump &p) {p.drv.faults = PIANO_CP_FAULT_KICK_LATE;}, false);
  check(PIANO_CPS_EXIT_PUMP_FAULT, [](Pump &p) {p.drv.faults = PIANO_CP_FAULT_HW;}, false);
  check(PIANO_CPS_EXIT_LOST, [](Pump &p) {p.drv.lost = 1;}, true);
  check(PIANO_CPS_EXIT_SAFETY, [](Pump &p) {p.in.safety_stop = 1;}, false);

  Pump brownout;
  brownout.running();
  brownout.in.attached = 0; // low VBUS, with a physical sink still present
  brownout.tick(100);
  CHECK(brownout.plan.exit_reason == PIANO_CPS_EXIT_SOURCE_LOST);
  brownout.guardedStop(false);
  CHECK(brownout.plan.handback_word && brownout.st.route.quick == 1 && brownout.st.route.delivered);

  Pump stuck;
  stuck.running();
  stuck.in.safety_stop = 1;
  stuck.tick(100);
  stuck.tick(2100);
  CHECK(stuck.plan.exit_reason == PIANO_CPS_EXIT_STUCK && stuck.plan.owns_volt && !stuck.plan.handback);
  stuck.guardedStop(true);
  static_assert(PIANO_CP_KICK_MS == 1000 && PIANO_CP_BATOCP_MA == 12000 &&
                PIANO_CPS_STAGE_IBUS_MA * 2 < PIANO_CP_BATOCP_MA && PIANO_CP_BUSOVP_MV == 11000);
  CHECK(!pianopower::cpWriteAllowed(PIANO_CP_REG_CTRL2, PIANO_CP_EN_BYPASS, PIANO_CP_EN_BYPASS, -1));
  CHECK(!pianopower::cpWriteAllowed(PIANO_CP_REG_BATOCP, 0xff, PIANO_CP_ENC_BATOCP(12500), -1));
}

void buckModes()
{
  Buck pps;
  pps.pd(false);
  CHECK(piano_charge_pps_enabled(&pps.link.cfg));
  for (unsigned tries = 0; tries < 8 && pps.link.st.hv != PIANO_CHG_HV_ASKED; ++tries) pps.tick();
  CHECK(pps.writes(PIANO_CHG_PPS, ppsWord(9000, 3000)) && pps.in.now_ms < 15000);   // the stock in_pps row
  pps.in.contract_protocol = 2;
  pps.in.contract_object = 3;
  pps.in.contract_ma = 2500;
  pps.in.contract_mv = pps.in.bus_mv = 9000;
  pps.tick();
  CHECK(pps.link.st.hv == PIANO_CHG_HV_ON);
  pps.tick();  // AICL enable read-back
  CHECK(pps.plan.icl_ma == 2500 && pps.plan.fcc_ma == 3500);
  pps.in.chgr_status = 7;
  for (unsigned i = 0; i < 20; ++i) {   // idle for less than 10 s: nothing yet
    pps.tick();
    CHECK(!pps.writes(PIANO_CHG_PD_FIXED, 5000) && !pps.writes(PIANO_CHG_ENABLE, 0));
  }
  bool withdrew = false;
  for (unsigned i = 0; i < 6; ++i) {
    pps.tick();
    withdrew |= pps.writes(PIANO_CHG_PD_FIXED, 5000);
    CHECK(!pps.writes(PIANO_CHG_ENABLE, 0));
  }
  CHECK(withdrew);
  pps.in.contract_mv = pps.in.bus_mv = 5000;
  pps.in.contract_protocol = 1;
  pps.in.contract_object = 1;
  for (unsigned i = 0; i < 6 && pps.in.enable; ++i) pps.tick();
  CHECK(!pps.in.enable);
  pps.tick(5000);
  CHECK(pps.in.enable);

  Buck fixed;
  fixed.pd(true);
  for (unsigned tries = 0; tries < 8 && fixed.link.st.hv != PIANO_CHG_HV_ASKED; ++tries) fixed.tick();
  CHECK(fixed.writes(PIANO_CHG_PD_FIXED, 9000));
  fixed.in.contract_object = 2;
  fixed.in.contract_mv = fixed.in.bus_mv = 9000;
  fixed.in.contract_ma = 3000;
  fixed.in.type = PIANO_CHG_T_PPS;
  fixed.tick();
  fixed.tick();
  CHECK(fixed.plan.icl_ma == 3000 && fixed.plan.fcc_ma == 4000);   // the request's current up to the 3000 mA ceiling (33.2)

  // The explicit PPS preference with a weak fixed PDO, and the normal
  // fallback with only 5 V fixed. Both still need the new RDO.
  for (bool weak : {false, true}) {
    Buck b;
    b.pd(weak);
    if (weak) {
      b.link.cfg.hv = 2;
      b.in.fixed9_ma = b.in.pdo[1][2] = 900;
    }
    CHECK(!piano_charge_config_limit(&b.link.cfg, 1, 85, 79));
    for (unsigned i = 0; i < 10 && b.link.st.hv != PIANO_CHG_HV_ASKED; ++i) b.tick();
    CHECK(b.writes(PIANO_CHG_PPS, ppsWord(9000, 3000)));
    CHECK(b.plan.icl_ma <= 1600);
    b.in.contract_protocol = 2; b.in.contract_object = 3;
    b.in.contract_ma = 2000; b.in.contract_mv = b.in.bus_mv = 9000;
    b.tick();
    b.tick();
    CHECK(b.plan.icl_ma == 2000 && b.plan.fcc_ma == 3500);
    b.in.soc_max_pct = 85;
    b.tick();
    CHECK(b.link.st.hold && !b.plan.charge);
  }
}

// A charger the pump never runs on is decided the same, write for write, with the pump present and absent: the tag's buck behaviour.
void plainChargersUnchanged()
{
  struct Source {int type; bool pd, fixed9, typec; int rp;};
  static constexpr Source sources[] = {
      {PIANO_CHG_T_SDP, false, false, false, 0},    {PIANO_CHG_T_DCP, false, false, true, 1500},
      {PIANO_CHG_T_FLOAT, false, false, true, 3000}, {PIANO_CHG_T_UNKNOWN, false, false, true, 3000},
      {PIANO_CHG_T_OCP, false, false, true, 3000},  {PIANO_CHG_T_HVDCP3_B, false, false, true, 500},
      {PIANO_CHG_T_PD, true, true, true, 3000},     {PIANO_CHG_T_PPS, true, false, true, 3000},
      {PIANO_CHG_T_PPS, true, true, true, 3000}};
  unsigned passes = 0, writes = 0;
  for (const Source &s : sources)
    for (unsigned seed = 1; seed <= 24; ++seed)
      for (const bool health : {false, true}) {
        Buck with(true, health), without(false, health);
        uint32_t r = seed * 2654435761u;
        const auto rnd = [&](unsigned n) {r = r * 1664525u + 1013904223u; return (r >> 8) % n;};
        for (Buck *b : {&with, &without}) {
          if (s.pd) b->pd(s.fixed9);
          b->in.type = s.type;
          if (s.typec) {b->in.valid |= PIANO_CHG_IN_TYPEC; b->in.typec_source = 1; b->in.rp_ma = static_cast<uint16_t>(s.rp);}
        }
        for (unsigned i = 0; i < 120; ++i) {
          const unsigned event = rnd(40), ms = 500 + rnd(3000);
          const int soc = 40 + static_cast<int>(rnd(3)) + static_cast<int>(i) / 2, cell = 3900 + static_cast<int>(5 * i);
          const int temp = event == 1 ? 460 : event == 2 ? 490 : event == 3 ? 180 : 300 + static_cast<int>(rnd(120));
          for (Buck *b : {&with, &without}) {
            // the source follows the request it was given, and may sag or go
            const bool hv = b->link.st.hv == PIANO_CHG_HV_ASKED || b->link.st.hv == PIANO_CHG_HV_ON;
            b->in.bus_mv = event == 4 ? 0 : event == 5 ? 4300 : hv ? 9000 : 5000;
            if (s.pd) {
              b->in.contract_mv = hv ? 9000 : 5000;
              b->in.contract_protocol = hv && b->link.st.hv_pps ? 2 : 1;
              b->in.contract_object = !hv ? 1 : b->link.st.hv_pps ? 3 : 2;
            }
            b->in.soc_min_pct = b->in.soc_max_pct = soc;
            b->in.raw_soc_bp = soc * 100;
            b->in.vbat_max_mv = cell > 4480 ? 4480 : cell;
            b->in.t_cool_dc = b->in.t_warm_dc = temp;
            b->in.chgr_status = event == 6 ? 5 : event == 7 ? 7 : 3;
            b->tick(ms);
          }
          CHECK(with.plan.writes == without.plan.writes && with.plan.icl_ma == without.plan.icl_ma &&
                with.plan.fcc_ma == without.plan.fcc_ma && with.plan.fv_mv == without.plan.fv_mv &&
                with.plan.bus_mv == without.plan.bus_mv && with.plan.charge == without.plan.charge &&
                with.link.st.hv == without.link.st.hv && with.link.st.ladder == without.link.st.ladder);
          for (unsigned w = 0; w < with.plan.writes; ++w)
            CHECK(with.plan.write[w].property == without.plan.write[w].property &&
                  with.plan.write[w].value == without.plan.write[w].value);
          ++passes;
          writes += with.plan.writes;
        }
      }
  CHECK(passes == 9u * 24u * 2u * 120u && writes > 1000);
}

}  // namespace

int main()
{
  sourceCapability();
  for (int status : {5, 6, 7}) {
    Buck b;
    b.tick();
    b.in.chgr_status = status;
    b.in.input_suspended = 1; b.tick();
    CHECK(!b.writes(PIANO_CHG_ENABLE, 0));
    b.in.input_suspended = 0; b.in.both_full = 1; b.tick();
    CHECK(!b.writes(PIANO_CHG_ENABLE, 0));
    b.in.both_full = 0;
    for (int i = 0; i < 10; ++i) {b.tick(1000); CHECK(!b.writes(PIANO_CHG_ENABLE, 0));}
    b.tick(1000);
    CHECK(b.writes(PIANO_CHG_ENABLE, 0) == (status != 5));
    if (status != 5) {
      b.tick(5000);
      CHECK(b.writes(PIANO_CHG_ENABLE, 1));
      b.in.chgr_status = 8; b.tick();
      CHECK(!b.link.st.recover_5v);
    }
  }
  {
    Buck cold;
    cold.in.t_warm_dc = cold.in.t_cool_dc = 160;
    cold.tick();
    CHECK(cold.writes(PIANO_CHG_FV, 4500) && cold.in.fv_raw == 5400);
    CHECK(!piano_mca_write_allowed_for(&cold.m, PIANO_CHG_FV, 4550, 4));
    cold.tick();
    CHECK(!cold.writes(PIANO_CHG_FV, 4500));
    cold.in.vbat_max_mv = 4500; cold.tick();
    CHECK(!cold.link.st.cell_hold);
    cold.in.vbat_max_mv = 4501; cold.tick();
    CHECK(cold.link.st.cell_hold && !cold.in.enable);
    cold.in.vbat_max_mv = 4481; cold.tick();
    CHECK(!cold.in.enable);
    cold.in.vbat_max_mv = 4480; cold.tick();
    CHECK(cold.in.enable);
    cold.in.t_warm_dc = 180; cold.tick();
    CHECK(!cold.link.st.cold_float && cold.in.fv_raw != 5400);
    cold.in.vbat_max_mv = 4481; cold.tick();
    CHECK(!cold.in.enable);
    cold.in.vbat_max_mv = 4461; cold.tick();
    CHECK(!cold.in.enable);
    cold.in.vbat_max_mv = 4460; cold.tick();
    CHECK(cold.in.enable);
  }
  CHECK(piano_charge_weighted_soc(10000, 9500, 4000, 6000) == 9700);
  for (bool gauge : {false, true}) {
    Buck b;
    b.tick();
    b.in.raw_soc_bp = 9950;
    b.in.chgr_status = gauge ? 3 : 5;
    b.in.both_full = gauge;
    b.tick();
    CHECK(b.link.st.charging_done && !b.in.enable);
    b.in.raw_soc_bp = 9901; b.tick();
    CHECK(!b.in.enable);
    b.in.valid &= ~PIANO_CHG_IN_RAW_SOC;
    b.in.raw_soc_bp = 9900; b.tick();
    CHECK(!b.in.enable);
    b.in.valid |= PIANO_CHG_IN_RAW_SOC;
    b.in.vbat_max_mv = 4481; b.tick();
    CHECK(!b.in.enable && b.link.st.cell_hold);
    b.in.vbat_max_mv = 4460; b.tick();
    CHECK(b.in.enable && !b.link.st.charging_done);
    b.tick();
    CHECK(b.in.enable && !b.writes(PIANO_CHG_ENABLE, 0));
  }
  parallelBuck();
  retryAndGuards();
  buckModes();
  plainChargersUnchanged();
  std::puts("Ubuntu charging P1–P5 host regressions passed");
}
