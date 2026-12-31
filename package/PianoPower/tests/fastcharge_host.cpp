// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// charge/pd1: the Ubuntu port's buck fast-charge set in the strict session (piano-power-hv-order, -hv-caps, -qc, -fv-hot; the
// firmware source list piano-power-pdo-mca underneath). The message sequence driven end to end against synthetic chargers: binary
// GLINK/UCSI replies of this tablet's UCSI 1.1 PPM (bmOptionalFeatures 0), the charger firmware's decoded list (0x21011 triplets
// per MCA cycle), its answers to every planned write (taken, or refused), and the bus voltage it then reports. The model answers;
// it never assigns contract-valid bits. Every planned write must pass both allowlists (the policy's and the codec's), every raise
// must follow the reduced-current barrier, and the daily options (all off) must plan exactly what they planned before.
#include <cstdio>

static unsigned checks, failures;
#define CHECK(x) do { ++checks; if (!(x)) { ++failures; std::printf("FAIL line %u: %s\n", __LINE__, #x); } } while (0)

#include "ChargeBench.h"
using namespace pianopower;
using namespace pianopower::test;

// The daily options (all new ones off): exactly the stage A behaviour of power/pd-hv1, and mode 0 never leaves 5 V.
static void dailyUnchanged() {
  {
    Options o; o.hv = 0;
    for (const Charger &c : {xiaomi67(), fixedOnly(), ppsBank(), qc(PIANO_CHG_T_HVDCP3)}) {
      Bench b(c, o); b.ticks(20);
      CHECK(!b.raises && b.bus == 5000 && !b.count(PIANO_CHG_FV) && !b.count(PIANO_CHG_QC_VOLT) && b.fcc <= 1500);
      CHECK(b.path() == (c.pd ? PIANO_CHG_PATH_PD_5V : PIANO_CHG_PATH_USB_5V));
    }
  }
  Options o;   // mode 1, nothing new
  Bench b(xiaomi67(), o);
  CHECK(b.untilOn() && b.bus == 9000 && b.raises == 1 && b.wrote(PIANO_CHG_PD_FIXED, 9000));
  b.ticks(2);
  CHECK(b.icl == 1600 && b.fcc == 1500 && b.path() == PIANO_CHG_PATH_PD_9V);
  // mode 1 on a PPS-only bank and mode 2 on a fixed-only charger: no 9 V object of the mode's own kind, no request (as before)
  Bench p(ppsBank(), o); p.ticks(16);
  CHECK(!p.raises && p.bus == 5000 && p.link.plan.fallback == PIANO_CHG_FALLBACK_SOURCE);
  Options two; two.hv = 2;
  Bench f(fixedOnly(), two); f.ticks(16);
  CHECK(!f.raises && f.bus == 5000);
  Options invalid; invalid.hv = 3;
  Bench bad(ppsBank(), invalid); bad.ticks(16);
  CHECK(bad.link.cfg.hv == 0 && !bad.count(PIANO_CHG_PPS) && bad.bus == 5000);
  // a QC charger without piano-power-qc: no 0x2011 at all
  Bench q(qc(PIANO_CHG_T_HVDCP3), o); q.ticks(16);
  CHECK(!q.count(PIANO_CHG_QC_VOLT) && q.bus == 5000 && q.icl <= 1600 && q.fcc <= 1500);
}

// piano-power-hv-order: the other object when the mode's own is missing; the mode's own when both exist.
static void order() {
  Options o; o.order = true;
  Bench p(ppsBank(), o);
  CHECK(p.untilOn() && p.raises == 1 && p.wrote(PIANO_CHG_PPS, piano_charge_pps_word(9000, 1600)));
  CHECK(p.contract.protocol == PIANO_CONTRACT_PPS && p.contract.mv == 9000 && p.path() == PIANO_CHG_PATH_PPS_9V);
  Options two; two.hv = 2; two.order = true;
  Bench f(fixedOnly(), two);
  CHECK(f.untilOn() && f.wrote(PIANO_CHG_PD_FIXED, 9000) && !f.count(PIANO_CHG_PPS) && f.path() == PIANO_CHG_PATH_PD_9V);
  Bench x1(xiaomi67(), o);
  CHECK(x1.untilOn() && x1.wrote(PIANO_CHG_PD_FIXED, 9000) && !x1.count(PIANO_CHG_PPS));
  Bench x2(xiaomi67(), two);
  CHECK(x2.untilOn() && x2.wrote(PIANO_CHG_PPS, piano_charge_pps_word(9000, 1600)) && !x2.wrote(PIANO_CHG_PD_FIXED, 9000));
  // the offer changes under the session (the APDO goes): back to 5 V through vSafe5V, never to the other object at 9 V directly
  const auto start = p.writes.size();
  p.ch.n = 1; p.ticks(6);
  CHECK(p.wrote(PIANO_CHG_PD_FIXED, 5000, start) && p.bus == 5000 && p.icl <= 1600);
}

// The strict 9 V profile separates the input budget and the battery's CC vote.
static void caps() {
  Options o; o.caps = true;
  Bench b(xiaomi67(), o);
  CHECK(b.untilOn()); b.ticks(2);
  CHECK(b.bus == 9000 && b.icl == 3000 && b.link.st.hv_ma == 3000 && b.fcc == 4000 && b.link.plan.icl_why == PIANO_CHG_ICL_9V);
  Bench recorded(xiaomi67(), o);
  recorded.ch.fixed9RdoMa = 1600;
  CHECK(recorded.untilOn());
  CHECK(recorded.contract.source_ma == 3000 && recorded.contract.ma == 1600 && recorded.link.st.hv_ma == 1600);
  CHECK(recorded.icl == 1600);
  // the object bounds the input: 9 V 2 A charger -> 2000 in, the stock row min(2 * ICL, 3600) is the CC vote (20261130 parity)
  Bench f(fixedOnly(), o);
  CHECK(f.untilOn()); f.ticks(2);
  CHECK(f.icl == 2000 && f.fcc == 4000);
  // without a connector reading, or with a warm one: the contract's current all the same (stock's connector rule trips from 60 C)
  Bench n(xiaomi67(), o);
  n.board.valid &= ~((1u << PIANO_BOARD_TEMP_CONNECTOR) | (1u << PIANO_BOARD_TEMP_CONNECTOR2));
  CHECK(n.untilOn()); n.ticks(2);
  CHECK(n.bus == 9000 && n.icl == 3000 && n.fcc == 4000);
  Bench w(xiaomi67(), o);
  CHECK(w.untilOn()); w.ticks(2); CHECK(w.icl == 3000);
  w.board.milli_c[PIANO_BOARD_TEMP_CONNECTOR] = 51000; w.ticks(2);
  CHECK(w.bus == 9000 && w.icl == 3000 && w.fcc == 4000);
  w.board.milli_c[PIANO_BOARD_TEMP_CONNECTOR] = 30000; w.ticks(2);
  CHECK(w.icl == 3000 && w.fcc == 4000);
  Options pps = o; pps.hv = 2;
  Bench p(xiaomi67(), pps);
  CHECK(p.untilOn()); p.ticks(2);
  CHECK(p.contract.protocol == PIANO_CONTRACT_PPS && p.icl == 3000 && p.fcc == 4000);
  Bench q(ppsBank(), pps); q.ch.fw[1][2] = 2000;   // a 2 A APDO: the request, the RDO and the input follow it
  CHECK(q.untilOn()); q.ticks(2);
  CHECK(q.wrote(PIANO_CHG_PPS, piano_charge_pps_word(9000, 2000)) && q.icl == 2000 && q.fcc == 4000);
  // the charger thermistor at 86 C: the charger IC guards itself, nothing is lowered
  p.board.milli_c[PIANO_BOARD_TEMP_CHARGER] = 86000; p.ticks(2);
  CHECK(p.icl == 3000 && p.fcc == 4000);
  p.board.milli_c[PIANO_BOARD_TEMP_CHARGER] = 30000; p.ticks(7);
  CHECK(p.icl == 3000 && p.fcc == 4000);
  // a pack at 46 C: stock's normal row goes to 48 C, 9 V and the currents stay
  const auto start = p.writes.size();
  for (auto &g : p.packs) g.tempDeciC = 460;
  p.ticks(6);
  CHECK(!p.wrote(PIANO_CHG_PD_FIXED, 5000, start) && p.bus == 9000 && p.fcc == 4000 && p.icl == 3000);
  for (auto &g : p.packs) g.tempDeciC = 300;
  // the 80 % stop from 9 V with the caps: 9 V VSYS buck bypass stays active with charging off; 75 % resumes at 9 V without re-raising
  Bench h(xiaomi67(), pps);
  CHECK(h.untilOn()); h.ticks(1);
  for (auto &g : h.packs) g.socPct = 80;
  h.ticks(6);
  CHECK(!h.enable && h.bus == 9000 && h.link.st.hold);
  CHECK(h.link.cfg.limit && h.link.cfg.stop_pct == 80 && h.link.cfg.resume_pct == 75);
  for (auto &g : h.packs) g.socPct = 76; h.ticks(4);
  CHECK(!h.enable && h.bus == 9000);   // the hysteresis: still held above 75 %, 9 V bypass intact
  for (auto &g : h.packs) g.socPct = 75;
  const auto raises = h.raises;
  h.ticks(4);
  CHECK(!h.link.st.hold && h.enable && h.bus == 9000 && h.raises == raises);
  // the firmware refuses the raised charge current: never above stage A unless taken, the input stays as it is
  Bench r(xiaomi67(), pps); r.refuse.insert(key(PIANO_CHG_FCC, 3500)); r.refuse.insert(key(PIANO_CHG_FCC, 3600));
  r.refuse.insert(key(PIANO_CHG_FCC, 4000));
  CHECK(r.untilOn()); r.ticks(6);
  CHECK(r.fcc <= 1500 && r.icl == 3000);
}

static Options ppsOptions() {
  Options o;
  o.hv = 2;
  o.order = o.caps = true;
  return o;
}

static void ppsBounds() {
  for (const auto &range : {Charger{.fw = {{5000, 5000, 3000}, {3300, 9000, 5000}}, .n = 2, .ppsObject = 2},
                            Charger{.fw = {{5000, 5000, 3000}, {9000, 11000, 2379}}, .n = 2, .ppsObject = 2}}) {
    Bench b(range, ppsOptions());
    const uint32_t ma = range.fw[1][2] >= 3000 ? 3000 : 2350;
    CHECK(b.untilOn() && b.contract.mv == 9000 && b.contract.ma == ma);
    CHECK(b.wrote(PIANO_CHG_PPS, piano_charge_pps_word(9000, ma)) && b.icl == ma);
  }
  for (unsigned lo : {3300u, 9100u}) {
    Bench b(ppsBank(), ppsOptions());
    b.ch.fw[1][0] = lo;
    b.ch.fw[1][1] = lo == 3300 ? 8999 : 11000;
    b.ticks(12);
    CHECK(b.bus == 5000 && !b.count(PIANO_CHG_PPS));
  }
  Bench multi(ppsBank(), ppsOptions());
  multi.ch.n = 3; multi.ch.fw[2][0] = 3300; multi.ch.fw[2][1] = 21000; multi.ch.fw[2][2] = 1000;
  CHECK(multi.untilOn() && multi.contract.object == 2 && multi.contract.ma == 3000);
  multi.ch.fw[1][2] = 2000;    // old 3 A RDO becomes invalid
  const auto loss = multi.writes.size();
  multi.ticks(6);
  CHECK(multi.wrote(PIANO_CHG_PD_FIXED, 5000, loss));     // out of 9 V, then again within the range the source now has
  CHECK(!multi.wrote(PIANO_CHG_PPS, piano_charge_pps_word(9000, 3000), loss));
  for (unsigned ma : {2500u, 3000u, 3050u}) {
    const auto word = piano_charge_pps_word(9000, ma);
    CHECK(piano_charge_write_allowed(&multi.link.cfg, PIANO_CHG_PPS, word, 4) == (ma <= 3000));
    CHECK(piano_mca_write_allowed_for(&multi.m, PIANO_MCA_PPS, word, 4) == (ma <= 3000));
  }
  // Test the actual returned current and voltage independently of the MCA acknowledgement.
  for (bool overCurrent : {false, true}) {
    Bench b(ppsBank(), ppsOptions());
    if (overCurrent) {
      b.ch.fw[1][2] = 5000;
      b.overridePpsMa = 3050;  // legal against the APDO but above the requested current
    }
    else b.overridePpsMv = 9020;
    CHECK(!b.untilOn() && b.link.st.hv != PIANO_CHG_HV_ON && b.link.st.hv_fails);
    CHECK(b.wrote(PIANO_CHG_PD_FIXED, 5000) && b.icl <= 3000);
  }
}

static void ppsRefresh() {
  Bench b(ppsBank(), ppsOptions());
  CHECK(b.untilOn());
  const auto word = piano_charge_pps_word(9000, 3000);
  auto last = b.link.st.hv_asked_ms;
  auto writes = b.writes.size();
  b.now = last + 3999; b.decide();
  CHECK(!b.count(PIANO_CHG_PPS, writes));
  b.now = last + 4000; b.decide();
  CHECK(b.wrote(PIANO_CHG_PPS, word, writes) && b.icl == 3000);
  b.ticks(20);
  CHECK(b.count(PIANO_CHG_PPS, writes) >= 20 && b.bus == 9000 && b.icl == 3000 && b.raises == 1);
  // At the worker deadline, queue via ChargeLink even with no new MCA cycle.
  last = b.link.st.hv_asked_ms;
  LinkOutcome out;
  b.now = last + 4000;
  b.link.step(b.m, b.view(), out);
  CHECK(out.decided && out.queued == 1 && b.m.queue[0].property == PIANO_MCA_PPS);
  // A stall across the deadline must revoke the buffered write before it can reach GLINK.
  b.now = last + 8000;
  b.link.step(b.m, b.view(), out);
  uint8_t request[PIANO_MCA_REQUEST_BYTES];
  const unsigned n = piano_mca_next(&b.m, request);
  CHECK(!n || piano_contract_u32(request + 12) != PIANO_MCA_PPS);
  CHECK(b.link.st.hv != PIANO_CHG_HV_ON && b.link.st.hv_fails && b.link.plan.icl_ma <= 1600);

  for (bool late : {false, true}) {
    Bench r(ppsBank(), ppsOptions());
    CHECK(r.untilOn());
    r.now = r.link.st.hv_asked_ms + 4000;
    if (late) {
      const auto before = r.link.st.hv_asked_ms;
      r.link.step(r.m, r.view(), out);
      CHECK(piano_mca_next(&r.m, request) == PIANO_MCA_REQUEST_BYTES && piano_contract_u32(request + 12) == PIANO_MCA_PPS);
      r.m.last_property = PIANO_MCA_PPS; r.m.last_value = word; r.m.last_result = 0;
      r.now = before + 8000;
      r.link.answered(r.m, r.now);
      CHECK(r.link.st.hv_asked_ms == before && r.link.st.pps_failed);
    } else {
      r.refuse.insert(key(PIANO_CHG_PPS, word));
      r.decide();
    }
    const auto failedAt = r.writes.size();
    r.ticks(6);
    CHECK(r.link.st.hv_fails && !r.barrierFails);   // out of 9 V, and asked again behind the barrier
    CHECK(r.wrote(PIANO_CHG_PD_FIXED, 5000, failedAt));
  }
  Bench reject(ppsBank(), ppsOptions());
  reject.refuse.insert(key(PIANO_CHG_PPS, word));
  // refused each time: the first time again at once, then 15 s apart and doubling, never given up and never a storm
  CHECK(!reject.untilOn(60) && reject.count(PIANO_CHG_PPS) >= 3 && reject.count(PIANO_CHG_PPS) <= 6 &&
        reject.wrote(PIANO_CHG_PD_FIXED, 5000) && reject.link.st.hv_fails >= 3);
  Bench stalled(ppsBank(), ppsOptions());
  stalled.ch.nineVoltBus = 5000;
  CHECK(!stalled.untilOn() && stalled.raises >= 1 && stalled.wrote(PIANO_CHG_PD_FIXED, 5000) && stalled.link.st.hv_fails);
  Bench stuck(ppsBank(), ppsOptions());
  CHECK(stuck.untilOn());
  stuck.ignoreFixed5 = true;
  stuck.refuse.insert(key(PIANO_CHG_PPS, word));
  stuck.ticks(10);
  CHECK(stuck.bus == 9000 && stuck.icl <= 1600 && stuck.link.st.hv != PIANO_CHG_HV_ON);   // held behind the barrier: no raise from an unknown bus
  CHECK(stuck.count(PIANO_CHG_PD_FIXED) == 3);  // ACK without voltage readback gets bounded retries
  stuck.ticks(5);
  CHECK(stuck.count(PIANO_CHG_PD_FIXED) == 3);
}

// VBUS falls first, with CC and the last PD contract still present. A normal 5 V withdrawal
// must not erase the failed request. Run the installed policy with its reduced-current barrier.
static void resetDuringRaise() {
  Options o; o.order = o.caps = o.installed = o.stockTable = true;
  Bench b(fixedOnly(), o);
  b.ch.nineVoltBus = 5000;
  for (unsigned i = 0; i < 12 && !b.raises; ++i) b.tick();
  CHECK(b.raises == 1 && b.link.st.hv == PIANO_CHG_HV_ASKED);
  b.now += 750; b.bus = 0; b.decide();
  CHECK(b.link.st.attached && b.link.st.hv_fails == 1 && b.link.st.hv_backoff_until_ms == b.now);   // the first: no wait of ours
  b.now += 1100; b.bus = 5000; b.rdo = fixedRdo(1, 3000); b.observe(); b.decide();
  CHECK(b.bus == 5000 && b.enable);
  b.ch.nineVoltBus = 9000;
  CHECK(b.untilOn() && b.raises == 2 && !b.barrierFails);
  b.ticks(14);
  CHECK(!b.link.st.hv_fails && !b.link.st.hv_backoff_until_ms);   // a steady minute at 9 V
}

static void ppsLifecycle() {
  Bench b(ppsBank(), ppsOptions());
  CHECK(b.untilOn());
  const auto word = piano_charge_pps_word(9000, 3000);
  CHECK(!piano_mca_write_allowed_for(&b.m, PIANO_MCA_PPS, piano_charge_pps_word(10000, 3000), 4));
  CHECK(!piano_mca_write_allowed_for(&b.m, PIANO_MCA_PPS, piano_charge_pps_word(9000, 5000), 4));
  CHECK(piano_mca_queue(&b.m, 0x21002, 1, 4) == -1);   // MiPPS verify needs its separate auxiliary channel
  auto start = b.writes.size();
  b.bus = 5000; b.rdo = fixedRdo(1, 3000);    // source reset without a physical detach
  b.ticks(8);
  // the source's reset ends nothing: asked again, for 500 mA less, as it came under the whole current
  CHECK(b.raises >= 2 && b.wrote(PIANO_CHG_PPS, piano_charge_pps_word(9000, 2500), start) && !b.wrote(PIANO_CHG_PPS, word, start) && !b.barrierFails);
  b.ch.type = PIANO_CHG_T_UNKNOWN; b.fwReady = false; b.tick();
  CHECK(b.link.st.type == PIANO_CHG_T_UNKNOWN);
  b.ch.type = PIANO_CHG_T_PPS; b.fwReady = true; b.ticks(8);
  CHECK(b.untilOn());
  b.bus = 0; b.connected = false; b.tick();
  CHECK(!b.link.st.attached && !b.link.st.volt_want_prop && !b.link.st.ladder_obj && b.icl == 100);
  b.ticks(4);
  b.bus = 5000; b.connected = true;
  CHECK(b.untilOn());
  b.ch = qc(PIANO_CHG_T_DCP); b.bus = 0; b.connected = false; b.tick();
  b.bus = 5000; b.connected = true; start = b.writes.size(); b.ticks(10);
  CHECK(!b.count(PIANO_CHG_PPS, start) && b.path() == PIANO_CHG_PATH_USB_5V);

  Bench sleep(ppsBank(), ppsOptions());
  CHECK(sleep.untilOn());
  sleep.now = sleep.link.st.hv_asked_ms + 4000;
  LinkOutcome out;
  sleep.link.step(sleep.m, sleep.view(), out);
  CHECK(out.queued == 1);
  LinkView v = sleep.view(); v.willSleep = true;
  sleep.link.step(sleep.m, v, out);
  CHECK(!out.handoverReady && sleep.link.st.volt_want_prop == PIANO_CHG_PD_FIXED &&
        sleep.link.st.volt_want_value == 5000 && !piano_charge_pps_due(&sleep.link.st, sleep.now + 60000));
  for (unsigned i = 0; i < sleep.m.queued; ++i) CHECK(sleep.m.queue[i].property != PIANO_MCA_PPS);
  v.willSleep = false; v.wakes = 1;
  sleep.link.step(sleep.m, v, out);
  CHECK(out.resync && sleep.link.st.hv != PIANO_CHG_HV_ON && !sleep.link.st.pps_acked &&
        sleep.link.st.volt_want_prop != PIANO_CHG_PPS);

  Bench noHealth(ppsBank(), ppsOptions());
  noHealth.link.cfg.limit = 0; noHealth.link.syncPpsOption(noHealth.m);
  CHECK(!noHealth.untilOn() && !noHealth.count(PIANO_CHG_PPS));
  CHECK(!piano_mca_write_allowed_for(&noHealth.m, PIANO_MCA_PPS, word, 4));
  noHealth.link.cfg.limit = 1; noHealth.link.cfg.resume_pct = 76; noHealth.link.syncPpsOption(noHealth.m);
  CHECK(noHealth.untilOn() && noHealth.count(PIANO_CHG_PPS));

  const auto generation = sleep.contract.generation;
  piano_contract_timeout(&sleep.contract, sleep.now);
  CHECK(sleep.contract.quarantined && !piano_contract_fresh(&sleep.contract, sleep.now));
  CHECK(piano_contract_recover_detach(&sleep.contract) && sleep.contract.generation > generation &&
        !sleep.contract.offer_n && !sleep.contract.rdo);
  CHECK(!piano_contract_recover_detach(&sleep.contract));
}

// The skin lowers the currents by stock's wired rows and nothing else: no step of ours, no withdrawal of the 9 V, no wait to come back.
static void ppsThermals() {
  Bench b(ppsBank(), ppsOptions());
  CHECK(b.untilOn() && b.icl == 3000);
  const auto start = b.writes.size();
  struct Row {int mc; unsigned icl;};
  for (const Row &row : {Row{35000, 1800}, Row{42400, 1700}, Row{43500, 1700}, Row{44000, 1200}, Row{47000, 1200}}) {
    b.skin.virtual_milli_c = row.mc; b.ticks(4);
    CHECK(b.bus == 9000 && b.icl == row.icl && b.link.st.hv == PIANO_CHG_HV_ON && b.enable);
  }
  CHECK(b.link.st.hv_ma == 3000 && b.contract.ma == 3000);
  b.skin.virtual_valid = 0; b.ticks(6);            // a skin that no longer reads keeps its row
  CHECK(b.bus == 9000 && b.icl == 1200);
  b.skin.virtual_valid = 1; b.skin.virtual_milli_c = 32000; b.ticks(2);
  CHECK(b.icl == 3000);
  b.board.milli_c[PIANO_BOARD_TEMP_CHARGER] = 100000; b.ticks(12);   // the charger IC guards itself
  CHECK(b.icl == 3000 && b.bus == 9000 && !b.wrote(PIANO_CHG_PD_FIXED, 5000, start));
}

static void batteryDrivenBudget() {
  for (unsigned mode : {1u, 2u}) {
    auto opt = ppsOptions();
    opt.hv = mode;
    for (int busDraw : {0, 2800}) {
      Bench b(xiaomi67(), opt);
      b.measuredIbusMa = busDraw;
      b.tick();
      CHECK(b.icl <= 1600 && b.fcc <= 1500);
      if (!b.raises) b.tick();
      CHECK(b.raises == 1 && b.link.st.hv_ma == 3000 && b.icl <= 500);
      b.tick();
      CHECK(b.link.st.hv == PIANO_CHG_HV_ON && b.icl == 3000 && b.fcc == 4000 && b.fv == 4480);
      CHECK((mode == 1 && b.wrote(PIANO_CHG_PD_FIXED, 9000)) ||
            (mode == 2 && b.wrote(PIANO_CHG_PPS, piano_charge_pps_word(9000, 3000))));
      CHECK(!b.wrote(PIANO_CHG_ICL, 1600));   // the whole current at once, no step on the row
      // The PMIC stays in CV at the requested float as measured current falls.
      for (auto &pack : b.packs) {
        pack.socPct = 79;
        pack.voltageMv = 4480;
        pack.currentMa = 100;
      }
      b.tick();
      CHECK(b.enable && b.fv == 4480 && b.fcc == 4000 && b.icl == 3000);
      CHECK(!piano_mca_write_allowed_for(&b.m, PIANO_MCA_TERM_VOLT, 4540, 4));
    }
  }
  for (uint32_t mv : {12000u, 15000u, 20000u}) {
    for (bool pps : {false, true}) {
      const Charger offer{.fw = {{5000, 5000, 3000}, {pps ? 3300u : mv, mv, 3000}}, .n = 2};
      Bench b(offer, ppsOptions());
      b.ticks(6);
      CHECK(b.bus == 5000 && b.link.st.hv_ma == 0 && b.raises == 0 && b.fv == 4480);
      CHECK(!b.count(PIANO_CHG_PD_FIXED) && !b.count(PIANO_CHG_PPS));
      CHECK(!piano_charge_write_allowed(&b.link.cfg, PIANO_CHG_PD_FIXED, mv, 4));
      CHECK(!piano_mca_write_allowed_for(&b.m, PIANO_MCA_PD_FIXED, mv, 4));
      const auto word = piano_charge_pps_word(mv, 3000);
      CHECK(!piano_charge_write_allowed(&b.link.cfg, PIANO_CHG_PPS, word, 4));
      CHECK(!piano_mca_write_allowed_for(&b.m, PIANO_MCA_PPS, word, 4));
    }
  }
  // 9 V at 42 to 47 C: the row of a cool pack
  {
    Options fixed; fixed.caps = true;
    Bench w(xiaomi67(), fixed);
    CHECK(w.untilOn());
    w.ticks(8);
    CHECK(w.fcc == 4000);
    for (int dc : {420, 455, 479}) {
      w.packs[1].tempDeciC = dc;
      w.ticks(4);
      CHECK(w.icl == 3000 && w.fcc == 4000 && w.bus == 9000 && w.link.st.hv_ma == 3000);
    }
  }
}

// piano-power-qc: QC2/QC3 through 0x2011 behind the barrier, 5 V on any loss.
static void qcPath() {
  Options o; o.qc = true;
  Bench b(qc(PIANO_CHG_T_HVDCP3), o);
  b.ticks(1);
  CHECK((b.link.in.valid & PIANO_CHG_IN_NONPD) && !(b.link.in.valid & PIANO_CHG_IN_CONTRACT));
  CHECK(b.untilOn() && b.raises == 1 && b.wrote(PIANO_CHG_QC_VOLT, 9000) && b.bus == 9000);
  b.ticks(2);
  CHECK(b.icl == 1600 && b.fcc == 1500 && b.path() == PIANO_CHG_PATH_QC_9V);
  Options oc = o; oc.caps = true;
  Bench c(qc(PIANO_CHG_T_HVDCP3_B), oc);
  CHECK(c.untilOn()); c.ticks(2);
  CHECK(c.icl == 1600 && c.fcc == 3600);   // 20261130 parity: the stock QC3 row 3600 (MCA_FCC_MAX_MA), not 2 x ICL
  Bench c2(qc(PIANO_CHG_T_HVDCP), oc);
  CHECK(c2.untilOn()); c2.ticks(2);
  CHECK(c2.icl == 1200 && c2.fcc == 2600);  // 20261130 parity: the stock QC2 row 2600, not 2 x ICL
  // a dock with its own supply (UCSI partner type 2): its USB devices are on D+/D-, so no QC request; it charges at 5 V
  Bench dock(qc(PIANO_CHG_T_HVDCP3), oc);
  dock.hub = true;
  CHECK(!dock.untilOn(40) && dock.raises == 0 && !dock.wrote(PIANO_CHG_QC_VOLT, 9000) && dock.enable && dock.icl >= 500);
  CHECK((dock.link.in.valid & PIANO_CHG_IN_NONPD) && (dock.link.in.valid & PIANO_CHG_IN_PERIPHERAL));
  // the source drops to 5 V by itself: 0x2011 = 5000, blocked until a detach
  auto start = b.writes.size();
  b.bus = 5000; b.ticks(4);
  CHECK(b.wrote(PIANO_CHG_QC_VOLT, 5000, start) && b.link.st.hv_fails && b.icl <= 1600);
  CHECK(b.untilOn(20));   // asked again by itself
  const auto raises = b.raises;
  b.connected = false; b.bus = 0; b.ticks(2);
  b.connected = true; b.bus = 5000;   // physical UCSI detach and replug
  CHECK(b.untilOn(20) && b.raises == raises + 1);
  // a bounded inhibit (the 80 % stop's vote): 5 V and charging off; lifted: asked again after the pause
  start = b.writes.size();
  CHECK(!piano_charge_config_transaction(&b.link.cfg, 1, 80, 75, 1, 1));
  b.ticks(4);
  CHECK(!b.enable && b.bus == 5000 && b.wrote(PIANO_CHG_QC_VOLT, 5000, start));
  CHECK(!piano_charge_config_transaction(&b.link.cfg, 1, 80, 75, 1, 0));
  CHECK(b.untilOn(20) && b.enable);
  // mode 0: 5 V and no request any more
  start = b.writes.size();
  CHECK(!piano_charge_config_transaction(&b.link.cfg, 1, 80, 75, 0, 0));
  b.ticks(10);
  CHECK(b.bus == 5000 && b.wrote(PIANO_CHG_QC_VOLT, 5000, start) && !b.wrote(PIANO_CHG_QC_VOLT, 9000, start));
  // the firmware refuses 9 V: the session waits at the barrier's currents, then 5 V and blocked
  Bench r(qc(PIANO_CHG_T_HVDCP3), o); r.refuse.insert(key(PIANO_CHG_QC_VOLT, 9000));
  r.ticks(16);
  CHECK(r.bus == 5000 && r.link.st.hv != PIANO_CHG_HV_ON && r.icl <= 1600 && r.fcc <= 1500);
  // a source that answers with 10.2 V: never taken as 9 V, back to 5 V
  Charger hi = qc(PIANO_CHG_T_HVDCP3); hi.nineVoltBus = 10200;
  Bench v(hi, o); v.ticks(14);
  CHECK(v.link.st.hv != PIANO_CHG_HV_ON && v.link.st.hv_fails && v.wrote(PIANO_CHG_QC_VOLT, 5000));
  // a pack at 46 C: asked and held, stock's row goes to 48 C
  Bench t(qc(PIANO_CHG_T_HVDCP3), o);
  for (auto &g : t.packs) g.tempDeciC = 460;
  t.ticks(16);
  CHECK(t.raises == 1 && t.bus == 9000);
  // a PD charger the firmware calls HVDCP3: the UCSI status says PD, so no QC request (the PD session decides)
  Charger pdqc = fixedOnly(); pdqc.type = PIANO_CHG_T_HVDCP3;
  Bench d(pdqc, o); d.ticks(16);
  CHECK(!d.count(PIANO_CHG_QC_VOLT));
}

// The other safety fallbacks of the PD session with the options on: a bus out of window after the request, a lost contract.
static void pdFallbacks() {
  Options o; o.order = o.caps = true;
  Charger hi = xiaomi67(); hi.nineVoltBus = 10200;
  Bench v(hi, o); v.ticks(14);
  CHECK(v.link.st.hv != PIANO_CHG_HV_ON && v.wrote(PIANO_CHG_PD_FIXED, 5000) && v.icl <= 1600 && v.fcc <= 1500);
  Charger lo = xiaomi67(); lo.nineVoltBus = 7000;
  Bench w(lo, o); w.ticks(14);
  CHECK(w.link.st.hv != PIANO_CHG_HV_ON && w.wrote(PIANO_CHG_PD_FIXED, 5000));
  Bench b(xiaomi67(), o);
  CHECK(b.untilOn()); b.ticks(1);
  const auto start = b.writes.size();
  b.fwReady = false; b.ticks(5);   // the firmware leaves SNK_Ready: the list is withdrawn, the contract goes
  CHECK(b.wrote(PIANO_CHG_PD_FIXED, 5000, start) && b.bus == 5000 && b.icl <= 500);
}

// piano-power-fv-hot: 4060 mV from 48 C, the warm hold at that float, 4400 again below 46 C; the 80/75 limit unchanged.
static void warmFloat() {
  Options o; o.hv = 0; o.fvHot = true;
  Bench b(fixedOnly(), o);
  b.ticks(4);
  CHECK(!b.count(PIANO_CHG_FV) && b.fv == 4400);
  for (auto &g : b.packs) {g.tempDeciC = 485; g.voltageMv = 4000;}
  b.ticks(3);
  CHECK(b.fv == 4060 && b.link.st.term_hot && !b.link.st.fv_hold && b.enable);
  for (auto &g : b.packs) g.voltageMv = 4080;   // above the warm float: held
  b.ticks(2);
  CHECK(b.link.st.fv_hold && !b.enable && b.link.plan.why_off == PIANO_CHG_OFF_WARM_FV);
  for (auto &g : b.packs) g.tempDeciC = 470;   // 47 C: still the warm row (hysteresis to 46)
  b.ticks(2);
  CHECK(b.fv == 4060 && !b.enable);
  for (auto &g : b.packs) g.tempDeciC = 455;
  b.ticks(3);
  CHECK(b.fv == 4400 && !b.link.st.term_hot && !b.link.st.fv_hold && b.enable);
  CHECK(b.link.cfg.limit && b.link.cfg.stop_pct == 80 && b.link.cfg.resume_pct == 75);
  // the 80 % stop wins over a warm release: still held at 80 %
  for (auto &g : b.packs) {g.socPct = 80; g.tempDeciC = 300;}
  b.ticks(3);
  CHECK(!b.enable && b.link.plan.why_off == PIANO_CHG_OFF_LIMIT);
  // without the option the float is never written, whatever the temperature
  Options n; n.hv = 0;
  Bench d(fixedOnly(), n);
  for (auto &g : d.packs) {g.tempDeciC = 500; g.voltageMv = 4200;}
  d.ticks(6);
  CHECK(!d.count(PIANO_CHG_FV) && d.fv == 4400);
  // with 9 V on and the pack warming through 46 to 48 C: 5 V first (45 C), then the warm float
  Options h; h.caps = h.fvHot = true;
  Bench w(xiaomi67(), h);
  CHECK(w.untilOn());
  for (auto &g : w.packs) g.tempDeciC = 490;
  w.ticks(6);
  CHECK(w.bus == 9000 && w.fv == 4060 && w.enable);   // 9 V stays in the warm row
}

// 2026-12-07 (pad2 stopped at 94 % on a 15 W USB source: path "USB 5 V", fallback NO_CONTRACT): the stock 4480 mV float on a
// USB 5 V session (no PD) with the caps, through the codec's allowlist and the charger model, as at PD 9 V; 4060 from 48 C and
// 4480 again below 46; the firmware's 4400 without the caps or in mode 0, with a stale gauge reading, and for a QC session.
static void usbFiveVoltFloat() {
  Charger typec; typec.pd = false; typec.type = PIANO_CHG_T_TYPEC;   // a Type-C 3 A source without PD: the Mac mini's port
  {
    Options o; o.caps = true;
    Bench b(typec, o);
    b.ticks(1);
    CHECK(b.path() == PIANO_CHG_PATH_USB_5V && b.link.plan.fallback == PIANO_CHG_FALLBACK_NO_CONTRACT);
    CHECK(b.count(PIANO_CHG_FV) == 1 && b.fv == 4480 && b.link.plan.fv_mv == 4480 && b.bus == 5000 && b.enable && !b.raises);
    b.ticks(6);
    CHECK(b.count(PIANO_CHG_FV) == 1 && b.fv == 4480);   // in force: not sent again
    // 2026-12-08 (pad2 at 89 % "not charging" on the firmware's 4400, packs 43 C, the virtual skin latched in its 42-44 C band after
    // a GPU run): the skin latch no longer gates the plain USB 5 V float (xiaomi_mca.c reads the cells' own temperatures only); the
    // input limit is unchanged, the latch holds through the dead band; fv_why names the rule's first false term (FULL: none)
    for (auto &g : b.packs) g.tempDeciC = 430;
    const uint32_t icl = b.icl;
    b.skin.virtual_milli_c = 44000; b.tick();
    CHECK(b.fv == 4480 && b.link.plan.fv_mv == 4480 && b.link.plan.fv_why == PIANO_CHG_FV_WHY_FULL);
    b.skin.virtual_milli_c = 43000; b.ticks(6);
    CHECK(b.fv == 4480 && b.link.plan.fv_mv == 4480 && b.link.plan.fv_why == PIANO_CHG_FV_WHY_FULL &&
          b.count(PIANO_CHG_FV) == 1 && b.icl == icl && b.enable);
    for (auto &g : b.packs) g.tempDeciC = 485;
    b.ticks(2);
    CHECK(b.fv == 4060 && b.link.st.term_hot && b.count(PIANO_CHG_FV) == 2 && b.link.plan.fv_why == PIANO_CHG_FV_WHY_WARM_FLOAT);
    for (auto &g : b.packs) g.tempDeciC = 455;
    b.ticks(2);
    CHECK(b.fv == 4480 && !b.link.st.term_hot && b.link.plan.fv_why == PIANO_CHG_FV_WHY_FULL);
    // a stale gauge reading: the firmware's 4400 at once, the stale stop next; the full float when the gauges read again
    const auto before = b.writes.size();
    b.packsFresh = false; b.tick();
    CHECK(b.fv == 4400 && b.wrote(PIANO_CHG_FV, 4400, before) && b.link.plan.fv_why == PIANO_CHG_FV_WHY_GAUGE_STALE);
    b.ticks(13);                 // the charge limit (on here) cannot be watched for a minute
    CHECK(!b.enable && b.fv == 4400 && b.link.plan.fv_why == PIANO_CHG_FV_WHY_NO_CHARGE);
    b.packsFresh = true; b.ticks(6);
    CHECK(b.fv == 4480 && b.enable && b.count(PIANO_CHG_FV) == 5 && b.link.plan.fv_why == PIANO_CHG_FV_WHY_FULL);
    b.skin.virtual_milli_c = 41999; b.ticks(2);
    CHECK(b.fv == 4480);
  }
  {   // a hot skin keeps the 9 V PD session and its float
    Options o; o.caps = true;
    Bench b(fixedOnly(), o);
    CHECK(b.untilOn() && b.fv == 4480 && b.link.plan.fv_why == PIANO_CHG_FV_WHY_FULL);
    const auto before = b.writes.size();
    b.skin.virtual_milli_c = 44000; b.ticks(9);
    CHECK(b.bus == 9000 && b.fv == 4480 && b.link.plan.fv_why == PIANO_CHG_FV_WHY_FULL && !b.wrote(PIANO_CHG_PD_FIXED, 5000, before));
  }
  {   // without the caps, or in mode 0: the float is never written at 5 V
    Options o;
    Bench b(typec, o);
    b.ticks(10);
    CHECK(!b.count(PIANO_CHG_FV) && b.fv == 4400 && b.path() == PIANO_CHG_PATH_USB_5V);
    Options zero; zero.hv = 0; zero.caps = true;
    Bench z(typec, zero);
    z.ticks(10);
    CHECK(!z.count(PIANO_CHG_FV) && z.fv == 4400);
  }
  {   // a QC session: the battery's own full float, as on every source
    Options o; o.qc = true; o.caps = true;
    Bench b(qc(PIANO_CHG_T_HVDCP3), o);
    b.ticks(1);
    CHECK(b.untilOn()); b.ticks(2);
    CHECK(b.fv == 4480 && b.path() == PIANO_CHG_PATH_QC_9V);
  }
}

// The codec side: the fast rows and the warm float only with their options.
static void codec() {
  PianoMca m{};
  piano_mca_init(&m, 1, 1); piano_mca_use_external_policy(&m, 1, 1, 0);
  CHECK(!piano_mca_write_allowed_for(&m, PIANO_MCA_FCC, 3000, 4) && piano_mca_write_allowed_for(&m, PIANO_MCA_FCC, 1500, 4));
  CHECK(!piano_mca_write_allowed_for(&m, PIANO_MCA_TERM_VOLT, 4060, 4) && !piano_mca_write_allowed_for(&m, PIANO_MCA_TERM_VOLT, 4400, 4));
  CHECK(!piano_mca_write_allowed_for(&m, PIANO_MCA_QC_VOLT, 9000, 4));
  piano_mca_allow_fast(&m, 1, 1); piano_mca_use_external_policy(&m, 1, 1, 1);
  CHECK(piano_mca_write_allowed_for(&m, PIANO_MCA_FCC, 3600, 4) && piano_mca_write_allowed_for(&m, PIANO_MCA_FCC, 4000, 4) &&
        !piano_mca_write_allowed_for(&m, PIANO_MCA_FCC, 4001, 4));
  CHECK(piano_mca_write_allowed_for(&m, PIANO_MCA_TERM_VOLT, 4060, 4) && piano_mca_write_allowed_for(&m, PIANO_MCA_TERM_VOLT, 4400, 4));
  CHECK(!piano_mca_write_allowed_for(&m, PIANO_MCA_TERM_VOLT, 4480, 4) && !piano_mca_write_allowed_for(&m, PIANO_MCA_TERM_VOLT, 4060, 1));
  CHECK(piano_mca_write_allowed_for(&m, PIANO_MCA_QC_VOLT, 9000, 4) && !piano_mca_write_allowed_for(&m, PIANO_MCA_QC_VOLT, 12000, 4));
  PianoMca off{};
  piano_mca_init(&off, 0, 1); piano_mca_use_external_policy(&off, 1, 1, 1); piano_mca_allow_fast(&off, 1, 1);
  CHECK(!off.fcc_fast && !off.fv_hot);   // reads only: nothing admitted
  // the policy's own allowlist follows the options
  PianoChargeConfig c; piano_charge_config_default(&c); c.strict_contract = 1; c.hv = 1;
  CHECK(!piano_charge_write_allowed(&c, PIANO_CHG_FCC, 1600, 4) && !piano_charge_write_allowed(&c, PIANO_CHG_ICL, 2500, 4));
  CHECK(!piano_charge_write_allowed(&c, PIANO_CHG_PPS, piano_charge_pps_word(9000, 1600), 4));
  CHECK(!piano_charge_write_allowed(&c, PIANO_CHG_QC_VOLT, 9000, 4) && !piano_charge_write_allowed(&c, PIANO_CHG_FV, 4060, 4));
  c.hv_caps = c.hv_order = c.qc = c.fv_hot = c.limit = 1;
  CHECK(piano_charge_write_allowed(&c, PIANO_CHG_FCC, 3600, 4) && piano_charge_write_allowed(&c, PIANO_CHG_FCC, 4000, 4) &&
        !piano_charge_write_allowed(&c, PIANO_CHG_FCC, 4001, 4));
  CHECK(piano_charge_write_allowed(&c, PIANO_CHG_ICL, 3000, 4) && !piano_charge_write_allowed(&c, PIANO_CHG_ICL, 3001, 4));
  CHECK(piano_charge_write_allowed(&c, PIANO_CHG_PPS, piano_charge_pps_word(9000, 1600), 4));
  CHECK(!piano_charge_write_allowed(&c, PIANO_CHG_PPS, piano_charge_pps_word(11000, 3000), 4));
  CHECK(piano_charge_write_allowed(&c, PIANO_CHG_QC_VOLT, 9000, 4) && piano_charge_write_allowed(&c, PIANO_CHG_FV, 4060, 4));
  CHECK(piano_charge_write_allowed(&c, PIANO_CHG_FV, 4480, 4));
  CHECK(!piano_charge_write_allowed(&c, PIANO_CHG_FV, 4481, 4));
  CHECK(piano_charge_qc_icl_9v(PIANO_CHG_T_HVDCP) == 1200 && piano_charge_qc_icl_9v(PIANO_CHG_T_HVDCP3P5) == 1600 &&
        !piano_charge_qc_icl_9v(PIANO_CHG_T_PD) && piano_charge_qc_fcc_9v(PIANO_CHG_T_HVDCP) == 2600);
}

// Fast-charge analysis (11-30): what the installed profile does with each firmware list layout of the same charger (a characterization of
// the current strict contract path, not a wish): wire order and filtered fixed-first reach 9 V on the fixed object; an APDO-first
// list is refused as a whole (ChargeContract.h piano_contract_firmware_pdos: vSafe5V first, fixed before APDOs), so no contract is
// ever valid, no voltage request is planned and the session stays at 5 V. Flip these expectations only with the MCA-authority
// fixed-9 V change named in the analysis (its Fix-image gate), never by sorting the list.
static void firmwareListOrder() {
  for (int canon = 0; canon < 2; ++canon)
  for (int layout = 0; layout < 3; ++layout) {
    Options o; o.order = o.caps = o.qc = o.fvHot = o.installed = true; o.canon = canon;
    Bench b(thirdParty65(layout), o);
    const bool on = b.untilOn(24);
    b.ticks(2);
    if (getenv("FC_DEBUG"))
      std::printf("  canon %d layout %d: on=%d bus=%u icl=%u fcc=%u valid=%u err=%u rejects=%u path=%d fallback=%u ladder=%u raises=%u\n",
                  canon, layout, on, b.bus, b.icl, b.fcc, b.contract.valid, b.contract.last_error, b.contract.offer_rejects, b.path(),
                  b.link.plan.fallback, b.link.st.ladder, b.raises);
    if (layout < 2 || canon) {
      CHECK(on && b.bus == 9000 && b.wrote(PIANO_CHG_PD_FIXED, 9000) && b.contract.valid && b.contract.mv == 9000);
      CHECK(b.path() == PIANO_CHG_PATH_PD_9V && b.icl == 1600);   // the firmware's 1600 mA RDO bounds the fixed 9 V budget
      CHECK(b.contract.offer_canon == (layout == 2));                // a source-order list never takes the canonical reading
      CHECK(!b.count(PIANO_CHG_PPS) && b.contract.protocol == PIANO_CONTRACT_FIXED);
    } else {
      // today's installed behaviour: the list is refused, no contract, the PD unmapped 5 V row (1500 mA), never 9 V
      CHECK(!on && !b.raises && b.bus == 5000 && !b.contract.valid && b.contract.offer_rejects > 0);
      CHECK(!b.count(PIANO_CHG_PD_FIXED) && !b.count(PIANO_CHG_PPS));
      CHECK(b.icl == 1500 && b.path() == PIANO_CHG_PATH_PD_5V);
    }
  }
  // canonical reading, a wrong suffix assumption (the firmware left out a fixed object below 9 V, so 9 V is wire object 3): the
  // 9 V RDO decodes past the two-object table, the session never confirms 9 V and goes back to 5 V (fail closed)
  {
    Options o; o.order = o.caps = o.qc = o.fvHot = o.installed = o.canon = true;
    Charger c = thirdParty65(2); c.fixed9Object = 3;
    Bench b(c, o);
    const bool on = b.untilOn(24);
    b.ticks(4);
    CHECK(!on && b.link.st.hv != PIANO_CHG_HV_ON && b.wrote(PIANO_CHG_PD_FIXED, 9000) && b.wrote(PIANO_CHG_PD_FIXED, 5000));
    CHECK(b.bus == 5000 && b.icl <= 3000 && b.contract.valid && b.contract.mv == 5000);   // the 5 V contract row stays
    if (getenv("FC_DEBUG")) std::printf("  canon wrong-object: on=%d bus=%u icl=%u hv=%u valid=%u\n", on, b.bus, b.icl, b.link.st.hv,
                                        b.contract.valid);
  }
  // the live switch (machdep.piano_power_pdo_canon): off mid-session withdraws the offer it took; the session leaves 9 V
  {
    Options o; o.order = o.caps = o.qc = o.fvHot = o.installed = o.canon = true;
    Bench b(thirdParty65(2), o);
    CHECK(b.untilOn(24) && b.contract.offer_canon);
    const auto start = b.writes.size();
    piano_contract_allow_canon(&b.contract, 0);
    CHECK(!b.contract.offer_n && !b.contract.offer_canon && b.contract.offer_withdrawals == 1);
    b.ticks(6);
    CHECK(b.link.st.hv != PIANO_CHG_HV_ON && b.wrote(PIANO_CHG_PD_FIXED, 5000, start) && b.bus == 5000 && !b.contract.valid);
    CHECK(b.icl <= 1500);
    if (getenv("FC_DEBUG")) std::printf("  canon live off: hv=%u bus=%u icl=%u valid=%u\n", b.link.st.hv, b.bus, b.icl, b.contract.valid);
  }
  // canonical reading, fail-closed cases: no vSafe5V, a fixed object below 5 V, a repeated voltage, an unencodable triplet
  {
    uint32_t out[7];
    const uint32_t noSafe[2][3] = {{3300, 11000, 3000}, {9000, 9000, 3000}};
    const uint32_t low[3][3] = {{3300, 11000, 3000}, {5000, 5000, 3000}, {3300, 3300, 2000}};
    const uint32_t twice[3][3] = {{3300, 11000, 3000}, {9000, 9000, 3000}, {9000, 9000, 2000}};
    const uint32_t bad[3][3] = {{3300, 11000, 3000}, {5000, 5000, 3000}, {9000, 9000, 7000}};
    const uint32_t ok[4][3] = {{3600, 10000, 5000}, {3600, 11000, 5000}, {5000, 5000, 3000}, {9000, 9000, 3000}};   // 11-28 capture
    CHECK(!piano_contract_firmware_canon(noSafe, 2, out) && !piano_contract_firmware_canon(low, 3, out));
    CHECK(!piano_contract_firmware_canon(twice, 3, out) && !piano_contract_firmware_canon(bad, 3, out));
    CHECK(!piano_contract_firmware_pdos(ok, 4, out) && piano_contract_firmware_canon(ok, 4, out) == 2);
    CHECK(out[0] == piano_contract_firmware_pdo_word(5000, 5000, 3000) && out[1] == piano_contract_firmware_pdo_word(9000, 9000, 3000));
    CHECK(!out[2] && !out[6]);
  }
  // the Xiaomi adapter after MiPPS (11-28 capture: that 4-tuple list, RDO object 7 a PPS-format vendor object at 5 V): the
  // canonical reading leaves it unmapped (object 7 is past the two fixed objects), so the bounded 5 V row and the pump's own MCA
  // path stay exactly as on Run 5; only a fixed request after the pump hands back can validate (objects 1 and 2)
  for (int canon = 0; canon < 2; ++canon) {
    Options o; o.order = o.caps = o.qc = o.fvHot = o.installed = true; o.canon = canon;
    Charger x;
    const uint32_t l[4][3] = {{3600, 10000, 5000}, {3600, 11000, 5000}, {5000, 5000, 3000}, {9000, 9000, 3000}};
    for (unsigned i = 0; i < 4; ++i) for (unsigned k = 0; k < 3; ++k) x.fw[i][k] = l[i][k];
    x.n = 4; x.fixed9Object = 2; x.fixed9RdoMa = 1600; x.type = PIANO_CHG_T_PPS;
    Bench b(x, o);
    b.rdo = 0x7301f441u;
    b.ticks(10);
    CHECK(!b.contract.valid && b.contract.last_error == (canon ? PIANO_CONTRACT_RDO : PIANO_CONTRACT_NO_PDOS) && b.bus == 5000 && !b.raises);
    CHECK(b.icl == 1500 && b.link.st.ladder == PIANO_CHG_LAD_5V);
    CHECK(b.contract.offer_canon == canon);
    if (getenv("FC_DEBUG")) std::printf("  post-auth canon %d: icl=%u ladder=%u valid=%u\n", canon, b.icl, b.link.st.ladder, b.contract.valid);
    // the pump's hand-back: fixed 5 V on object 1 (ChargePumpSession's withdrawal); with the canonical reading this is a contract
    b.rdo = fixedRdo(1, 3000);
    const bool on = b.untilOn(24);
    b.ticks(2);
    if (getenv("FC_DEBUG")) std::printf("  post-auth canon %d after 5 V: on=%d bus=%u icl=%u valid=%u mv=%u\n", canon, on, b.bus, b.icl,
                                        b.contract.valid, b.contract.mv);
    if (canon) CHECK(on && b.bus == 9000 && b.contract.valid && b.contract.mv == 9000 && b.icl == 1600);
    else CHECK(!on && b.bus == 5000 && !b.contract.valid && b.icl == 1500);
  }
}

// chgalign round 3 item 4 (2026-12-01): cfg.stock_table's PD 5 V row follows the source's 5 V PDO up to 3000 mA (the
// daily profile's codec bound; Ubuntu's 5 V input ceiling), so the bounded 5 V fallback of a source whose contract never
// validates no longer sits at the stage-A 1500 on a 5 V / 3 A adapter. Off, every value is today's.
static void stockTable5v() {
  for (int stock = 0; stock < 2; ++stock) {
    Options o; o.order = o.caps = o.qc = o.fvHot = o.installed = o.canon = true; o.stockTable = stock != 0;
    Charger x;
    const uint32_t l[4][3] = {{3600, 10000, 5000}, {3600, 11000, 5000}, {5000, 5000, 3000}, {9000, 9000, 3000}};
    for (unsigned i = 0; i < 4; ++i) for (unsigned k = 0; k < 3; ++k) x.fw[i][k] = l[i][k];
    x.n = 4; x.fixed9Object = 2; x.fixed9RdoMa = 1600; x.type = PIANO_CHG_T_PPS;
    if (stock) {   // the ranges give more than the fixed 9 V: they go first (33.8), read back as object 7, which no table names
      Charger ranged = x;
      ranged.ppsObject = 7;
      Bench pps(ranged, o);
      pps.rdo = 0x7301f441u;
      pps.ticks(10);
      CHECK(pps.raises == 1 && pps.bus == 9000 && pps.path() == PIANO_CHG_PATH_PPS_9V && pps.icl == 2800 && pps.link.st.hv_list);
      CHECK(!pps.contract.valid && !pps.barrierFails && !pps.count(PIANO_CHG_PD_FIXED));
    }
    x.fw[0][1] = x.fw[1][1] = 5900;   // from here on ranges that end below 9 V (a 5 V PROG source)
    Bench b(x, o);
    b.rdo = 0x7301f441u;   // the vendor object: the 5 V request never validates
    if (stock) b.refuse.insert(key(PIANO_CHG_PD_FIXED, 9000));   // the row itself: the firmware refuses the list's 9 V request
    b.ticks(40);
    // (after the refused request the bench's source answers the vSafe5V withdrawal with a decodable fixed 5 V request)
    CHECK((stock || !b.contract.valid) && b.bus == 5000 && b.path() == PIANO_CHG_PATH_PD_5V);
    CHECK(b.icl == (stock ? 3000u : 1500u));
    // 2026-12-13 (the Xiaomi original charger's state after MiPPS, captured): with the stock table the unmapped state asks
    // for fixed 9 V from the firmware's list (strict_list, the reference's hv_step); without it nothing is asked, as before
    CHECK(stock ? b.raises >= 1 && b.link.st.hv != PIANO_CHG_HV_ON && b.link.st.hv_fails : !b.raises);
    if (stock) {
      Bench on(x, o);
      on.rdo = 0x7301f441u;
      on.ticks(10);
      // the bench's source answers with its fixed 9 V object (1600 mA requested): decoded, within the PD PPS type's stock row
      CHECK(on.raises == 1 && on.bus == 9000 && on.path() == PIANO_CHG_PATH_PD_9V && on.icl == 1600 && on.link.st.hv_list);
      CHECK(on.contract.valid && on.contract.mv == 9000 && !on.barrierFails);
    }
    if (getenv("FC_DEBUG")) std::printf("  stock-table %d: icl=%u ladder=%u\n", stock, b.icl, b.link.st.ladder);
  }
  // a 5 V / 2 A source: the row takes the PDO's 2000 mA under stock_table (a lower offer stands)
  {
    Options o; o.order = o.caps = o.qc = o.fvHot = o.installed = true; o.stockTable = true;
    Charger x;
    const uint32_t l[3][3] = {{3600, 10000, 5000}, {5000, 5000, 2000}, {9000, 9000, 2000}};
    for (unsigned i = 0; i < 3; ++i) for (unsigned k = 0; k < 3; ++k) x.fw[i][k] = l[i][k];
    x.n = 3; x.type = PIANO_CHG_T_PPS;
    Bench b(x, o);
    b.rdo = 0x7301f441u;   // the same unmapped vendor object: the bounded 5 V row governs
    b.refuse.insert(key(PIANO_CHG_PD_FIXED, 9000));   // (the list's 9 V request refused: the row is what is tested here)
    b.ticks(40);
    CHECK(!b.contract.valid && b.bus == 5000 && b.path() == PIANO_CHG_PATH_PD_5V);
    CHECK(b.icl == 2000);
    if (getenv("FC_DEBUG")) std::printf("  stock-table 2 A: icl=%u valid=%u\n", b.icl, b.contract.valid);
  }
}

int main() {
  dailyUnchanged();
  order();
  caps();
  ppsBounds();
  ppsRefresh();
  resetDuringRaise();
  ppsLifecycle();
  ppsThermals();
  batteryDrivenBudget();
  qcPath();
  pdFallbacks();
  warmFloat();
  usbFiveVoltFloat();
  codec();
  firmwareListOrder();
  stockTable5v();
  std::printf("fast charge (charge/pd1): %u checks / %u failures\n", checks, failures);
  return failures ? 1 : 0;
}
