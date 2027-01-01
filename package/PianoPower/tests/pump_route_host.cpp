// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin (scenarios): yzddmr6/onepluspad-2pro-macos@8ba1bacd308cd8c9f370867ffa0f331450a854c4
//   drivers/soc/power/tests/charge.cpp and drivers/board/erhai/pump/tests/session.cpp, BSD-2-Clause-Patent: the PPS retry slots,
//   the warm end, the recharge, a source reset against a removal, the walk to the pump's window and its exhaustion.
// The bench is Piano's: the SC8541 session, ChargePumpMca.h's admission, ChargeLink and ChargePolicy run against one source, so a
// session's end, the 9 V that follows it and the next session are the ones the tablet's code makes. Synthetic source, pump and packs.
// PianoPower.cpp's own glue is not built here: step() repeats runCpSession()'s order.
#include <cstdio>
static unsigned checks, failures;
static const char *scene = "";
#define CHECK(x) do { ++checks; if (!(x)) { ++failures; std::printf("FAIL %d [%s]: %s\n", __LINE__, scene, #x); } } while (0)
#include "ChargeBench.h"
#include "ChargePumpMca.h"
#include <functional>

using namespace pianopower;
using namespace pianopower::test;

static constexpr uint32_t kVendorRdo = 0x7301f441u;   // the request the firmware makes after MiPPS: no object of the list

struct Rig : Bench {
  PianoCpSys y{};
  PianoCpState s{};
  PianoCpPlan p{};
  piano_cp_in d{};
  bool vendor = false, readable = false, plugged = true, pumpEnables = true, loseAcks = false, dropped = false;
  int32_t lossMv = 60, stuckMv = 0, sourceMa = 6000, warmDc = 300, coolDc = 300, connDc = 300, cellMv = 3900, socPct = 40;
  uint32_t wordMv = 0, wordMa = 0, attach = 1, taken = 0;
  uint64_t ackMs = 0, stopMs = 0, attachedAt = 0, askedMs = 0, buckAt = 0;
  bool share = false;                                 // the buck's own current is read: it may charge beside the pump
  bool pending = false, wantBuck = false, rootReserve = false;
  unsigned starts = 0, enables = 0, handbacks = 0;
  uint64_t startedAt = 0, endedAt = 0;
  std::vector<uint32_t> words;
  std::function<void(Rig &)> fault;                   // on the inputs of one session pass

  static Options daily() {
    Options o;
    o.installed = o.order = o.caps = o.qc = o.fvHot = o.stockTable = true;
    return o;
  }
  explicit Rig(const Charger &c, bool vendorRdo = false) : Bench(c, daily()), vendor(vendorRdo) {
    if (vendor) rdo = kVendorRdo;
    link.cfg.source_max = 1;
    piano_cp_init(&s);
    d.present = d.ctrl2_valid = d.stat_valid = d.stop_proven = 1;
    d.mipps_done = d.mipps_verified = d.post_start_verified = 1;
    d.source_budget_ma = 6000;
  }

  int32_t busNow() const {
    if (!plugged) return 0;
    if (dropped) return 900;
    if (!wordMv) return int32_t(bus);
    const int32_t mv = stuckMv ? stuckMv : int32_t(wordMv) - lossMv, folded = 2 * cellMv + 280 + sourceMa / 7;
    return d.switching ? std::min(mv, folded) : mv;      // a source at its current limit gives voltage up
  }
  // The pump carries 7 mA per mV above 2 x VBAT + 280 mV, at most what the source gives.
  void plant() {
    const int32_t vbus = busNow();
    d.adc.valid = d.switching ? 1u << PIANO_CP_ADC_IBUS | 1u << PIANO_CP_ADC_VBUS | 1u << PIANO_CP_ADC_TDIE : 0;
    d.adc.ibus_ma = d.switching ? std::clamp(7 * (vbus - 2 * cellMv - 280), 0, std::min<int32_t>(sourceMa, int32_t(wordMa))) : 0;
    d.adc.vbus_mv = vbus;
    d.adc.tdie_dc = 450;
    const int32_t cells = d.switching ? d.adc.ibus_ma * 2 + (icl ? int32_t(fcc) : 0) : int32_t(fcc);
    for (auto &g : packs) {
      g.voltageMv = cellMv; g.currentMa = cells / 2; g.socPct = socPct;
    }
    packs[0].tempDeciC = coolDc; packs[1].tempDeciC = warmDc;
    for (unsigned i = 0; i < 4; ++i) board.milli_c[i] = i == PIANO_BOARD_TEMP_CONNECTOR || i == PIANO_BOARD_TEMP_CONNECTOR2 ? connDc * 100 : 30000;
    if (stopMs && now >= stopMs + PIANO_CP_GUARD_MS) {d.stop_proven = 1; stopMs = 0;}
  }
  void session() {
    plant();
    piano_charge_cp_sys(&link.cfg, &link.in, &link.st, &y);
    y.now_ms = d.now_ms = now;
    y.sleep_pending = sleeping; y.awake = !sleeping;
    y.attached = plugged && busNow() >= 4000; y.physical_sink = plugged;
    y.attach_seq = attach; y.service_generation = 1;
    y.pps_offered = ch.ppsObject != 0;
    y.verify_idle = y.pd_authenticated = 1;
    y.vbat_max_mv = cellMv; y.vbat_min_mv = cellMv - 8;
    y.ibat_a_ma = packs[0].currentMa; y.ibat_b_ma = packs[1].currentMa;
    y.t_cool_dc = coolDc; y.t_warm_dc = warmDc; y.soc_pct = y.soc_high_pct = socPct;
    y.cells_valid = y.gauges_valid = 1; y.conn_valid = 1; y.t_conn_dc = connDc;
    y.buck_icl_set_ma = link.st.icl_set; y.buck_fcc_set_ma = link.st.fcc_set; y.buck_readback = link.st.icl_set == icl;
    y.volt_pending |= pending;
    y.ffc_eligible |= share; y.buck_ibus_valid = share; y.buck_ibus_ma = share ? int32_t(icl) : 0;
    CpMcaObservation o;
    o.link = 1; o.attachMs = link.st.attach_ms; o.sampledMs = o.busMs = now; o.busMv = busNow(); o.verified = o.ready = plugged && ch.pd;
    o.count = o.ready ? ch.n : 0;
    for (unsigned i = 0; i < o.count; ++i) for (unsigned k = 0; k < 3; ++k) o.pdo[i][k] = ch.fw[i][k];
    const bool from9 = link.st.ladder == PIANO_CHG_LAD_9V;
    if (s.state != PIANO_CPS_IDLE || ((link.st.hv == PIANO_CHG_HV_OFF || from9) && !link.st.contract_transition && !link.st.contract_mode_change))
      o.fill(y, contract, s, true, y.attached, from9);
    y.pps_taken_word = taken; y.pps_ack_ms = ackMs; y.pps_bus_ms = now > ackMs ? now : 0;
    if (fault) fault(*this);
    const bool owned = p.owns_volt, reserved = p.reserve;
    const piano_cp_out before = p.out;
    // the pump goes before the buck's 9 V: gCpFirst and policyView()'s settle
    pumpFirst = (link.st.hv == PIANO_CHG_HV_OFF && piano_cp_goes_first(piano_cp_start_gate(&y, &d, &s), now - attachedAt)) ||
                (s.state == PIANO_CPS_IDLE && !piano_cp_waits(&s) && now < s.awake_since_ms + PIANO_CPS_WAKE_SETTLE_MS);
    piano_cp_decide(&y, &d, &s, &p);
    d.faults = 0;
    limits();
    if (p.events & PIANO_CPS_EV_START) {++starts; startedAt = now;}
    if (p.out.action == PIANO_CP_ACT_START) {
      // the entry: the input suspended and read back, the bus measured in the pump's window, the last stop proven
      const int32_t start = int32_t(piano_cp_start_mv(cellMv));
      CHECK(!icl && fcc <= 500 && busNow() >= start - 200 && busNow() <= start + 300 && d.stop_proven && !d.switching);
      ++enables; d.switching = pumpEnables; d.stop_proven = 0;
    } else if (p.out.action == PIANO_CP_ACT_STOP) {
      d.switching = 0; d.stop_proven = 0; stopMs = now;
    }
    if (p.out.req_valid & PIANO_CP_REQ_PPS) {
      CHECK(piano_cp_write_allowed(PIANO_CHG_PPS, p.pps_word, 4) && !pending);
      CHECK(p.out.pps_mv <= std::min<uint32_t>({y.apdo_max_mv, 2u * uint32_t(cellMv) + 2000u, 11000u}) && p.out.pps_ma <= y.apdo_ma);
      words.push_back(p.pps_word);
      if (loseAcks) {pending = true; askedMs = now;}
      else {taken = p.pps_word; ackMs = now; wordMv = p.out.pps_mv; wordMa = p.out.pps_ma;}
    }
    if (pending && now >= askedMs + 10000) pending = false;   // the codec gives the write up
    if (p.handback) {
      CHECK(!d.switching && d.stop_proven && !p.owns_volt && icl <= 500 && fcc <= 500);
      ++handbacks; endedAt = now;
      piano_charge_cp_handback(&link.st, p.handback_word, now);
      link.st.hv_retry_ms = now;
      link.st.restart_aicl = 1;
      bus = wordMv ? wordMv : bus;
      wordMv = wordMa = taken = 0; ackMs = 0;
    }
    pumpOwns = (p.out.req_valid & PIANO_CP_REQ_BUCK) != 0;
    pumpIclMa = uint16_t(p.out.buck_icl_ma); pumpFccMa = uint16_t(p.out.buck_fcc_ma); pumpFvMv = uint16_t(p.out.buck_fv_mv);
    pumpReserve = p.reserve;
    cpOff = !p.owns_volt && !p.handback && !d.switching && d.stop_proven;
    wantBuck |= owned != bool(p.owns_volt) || p.handback || reserved != bool(p.reserve) || piano_cp_buck_changed(&before, &p.out);
  }
  size_t floats(uint32_t mv) const {
    return size_t(std::count_if(writes.begin(), writes.end(), [&](const PianoChargeWrite &w) {return w.property == PIANO_CHG_FV && w.value == mv;}));
  }
  void limits() {
    CHECK(d.adc.ibus_ma < int32_t(PIANO_CP_BUSOCP_MAX_MA));
    CHECK(!d.switching || (packs[0].currentMa < 7000 && packs[1].currentMa < 7000));
    CHECK(!p.handback || (!d.switching && d.stop_proven));
    CHECK(!p.sleep_ready || !d.switching);
  }
  void buck() {
    const bool owned = p.owns_volt || d.switching;
    const size_t from = writes.size();
    const uint32_t before = bus;
    if (wordMv) bus = uint32_t(busNow());
    mcaCycle();
    observe();
    connected = plugged;
    port.attached = port.sourceSeen = plugged;
    decide();
    if (wordMv && bus == uint32_t(busNow())) bus = before;
    for (size_t i = from; i < writes.size(); ++i) {
      const auto &w = writes[i];
      const bool volt = w.property == PIANO_CHG_PD_FIXED || w.property == PIANO_CHG_PPS || w.property == PIANO_CHG_QC_VOLT;
      CHECK(!volt || (!owned && !d.switching));        // the source moves only behind the off proof
      if (w.property == PIANO_CHG_ICL && owned) CHECK(w.value <= std::max<uint32_t>(pumpIclMa, 500));
    }
    // this source's request is no object of the list whatever it is asked; readable: as a PPS request it still says what was asked
    if (vendor && !p.owns_volt) rdo = readable && link.st.volt_set_prop == PIANO_CHG_PPS && bus == 9000 ?
                                      ppsRdo(7, 9000, (link.st.volt_set_value & 0xffff) * 50) : kVendorRdo;
  }
  void step() {
    now += 100;
    session();
    if (wantBuck || now >= buckAt + 1000) {wantBuck = false; buckAt = now; buck();}
  }
  void run(uint64_t ms) {for (const uint64_t end = now + ms; now < end;) step();}
  bool until(const std::function<bool()> &ok, uint64_t ms) {
    for (const uint64_t end = now + ms; now < end;) {if (ok()) return true; step();}
    return ok();
  }
  bool toCC(uint64_t ms = 60000) {return until([&] {return s.state == PIANO_CPS_CC;}, ms);}
  bool idle(uint64_t ms = 5000) {return until([&] {return s.state == PIANO_CPS_IDLE;}, ms);}
  void pull() {plugged = connected = false; port.attached = port.sourceSeen = false; wordMv = wordMa = taken = 0; ackMs = 0; pending = false; bus = 0;}
  void plug() {plugged = connected = true; port.attached = port.sourceSeen = true; bus = 5000; ++attach; attachedAt = now; if (vendor) rdo = kVendorRdo; else rdo = fixedRdo(1, 3000);}
};

// The bus falls with the cable in: a source reset. The pump comes back at once, twice; the third in a row leaves the input to the
// buck's 9 V, and the pump comes back from it: from a decoded contract directly, from the firmware list's only once that is taken
// back to 5 V (the pump cannot start from it).
static void droop() {
  for (const unsigned how : {0u, 1u, 2u}) {
    const bool vendor = how != 0;
    scene = how == 2 ? "droop, PPS 9 V from the list, read back" : vendor ? "droop, 9 V from the list" : "droop, decoded 9 V";
    Rig r(xiaomi67(), vendor);
    r.readable = how == 2;
    size_t from = 0;
    for (unsigned n = 1; n <= 2; ++n) {
      CHECK(r.toCC(20000) && r.starts == n);
      r.run(5000);
      r.dropped = true; r.step(); r.dropped = false;
      CHECK(r.s.exit_reason == PIANO_CPS_EXIT_SOURCE_LOST && r.idle());
      const uint64_t off = r.now;
      CHECK(r.toCC(20000) && r.startedAt <= off + 6000);   // no wait of ours
    }
    CHECK(r.starts == 3);
    r.run(20000);
    CHECK(r.s.state == PIANO_CPS_CC && r.starts == 3);
    from = r.writes.size();
    r.dropped = true;
    r.step();
    CHECK(r.s.state == PIANO_CPS_STOPPING && r.p.out.action == PIANO_CP_ACT_STOP && r.s.exit_reason == PIANO_CPS_EXIT_SOURCE_LOST);
    r.dropped = false;
    CHECK(r.idle());
    const uint64_t lost = r.now;
    CHECK(r.until([&] {return r.link.st.hv == PIANO_CHG_HV_ON;}, 25000) && r.bus == 9000);   // no gap: 9 V until the slot
    CHECK(r.starts == 3 && r.s.gate == PIANO_CPS_GATE_RETRY);
    const uint64_t raised = r.now;
    CHECK(r.toCC(60000) && r.starts == 4);
    CHECK(r.startedAt >= lost + 28000 && r.startedAt <= lost + 60000 && r.startedAt > raised);
    if (how == 1) CHECK(r.count(PIANO_CHG_PD_FIXED, from) >= 3 && !r.barrierFails);         // 5 V, 9 V, 5 V
    // the pump starts from the buck's PPS 9 V itself: no way through 5 V but the one after the pump's own end
    if (how == 2) CHECK(r.count(PIANO_CHG_PPS, from) >= 1 && r.count(PIANO_CHG_PD_FIXED, from) == 1 && !r.barrierFails);
    r.run(70000);
    CHECK(r.s.state == PIANO_CPS_CC && r.starts == 4 && !r.s.route.quick);   // a steady minute starts the quick tries over
  }
}

// A charger that carries the pump and drops its bus 4 s later, every time. And one that carried it and then fails try after try (W-526
// table 3 row 6: 30, 120, 480 s of 9 V between them): eight tries 30 s apart, then every 480 s; one that carries starts over.
static void droopsForever() {
  scene = "a charger that drops again and again";
  Rig r(xiaomi67());
  uint64_t lost = 0, longest = 0;
  for (unsigned n = 1; n <= 12; ++n) {
    CHECK(r.toCC(60000) && r.starts == n);
    if (lost) longest = std::max(longest, r.startedAt - lost);
    r.run(4000);
    r.dropped = true; r.step(); r.dropped = false;
    lost = r.now;
    CHECK(r.idle());
  }
  CHECK(longest >= 20000 && longest <= 36000);
  scene = "a charger that delivered, then fails";
  Rig f(xiaomi67());
  CHECK(f.toCC());
  f.run(70000);
  f.pumpEnables = false;
  f.dropped = true; f.step(); f.dropped = false;
  std::vector<uint64_t> at;
  unsigned seen = f.starts;
  for (const uint64_t end = f.now + 1500000; f.now < end;) {
    f.step();
    if (f.starts != seen) {seen = f.starts; at.push_back(f.now);}
  }
  CHECK(at.size() >= 11);
  for (size_t i = 1; i < at.size(); ++i) CHECK(i < 10 ? at[i] - at[i - 1] <= 48000 : at[i] - at[i - 1] >= 440000);
  f.pumpEnables = true;
  CHECK(f.toCC(600000));
}

// The buck's float beside the pump (tablet 1, 2027-01-01: at 4480 the charger chip ended its share with the cells at 4350 to 4390 mV).
// 4650 only while the pump's fast rows plan that share; the normal float is back with the end of the share, of the session, of the row.
static void sharedFloat() {
  const auto shared = [](Rig &r) {
    r.share = true;
    CHECK(r.toCC() && r.until([&] {return r.pumpIclMa >= 500 && r.fv == PIANO_CHG_FV_PUMP;}, 20000));
    CHECK(r.link.plan.fv_why == PIANO_CHG_FV_WHY_PUMP && r.floats(PIANO_CHG_FV_PUMP) == 1);
  };
  scene = "the buck's float beside the pump";
  {
    Rig r(xiaomi67());
    r.fvCeil = 4590;                                     // what the Linux port read back
    shared(r);
    r.run(60000);
    CHECK(r.fv == PIANO_CHG_FV_PUMP && r.floats(PIANO_CHG_FV_PUMP) == 1);          // taken once, not sent again
    r.cellMv = 4480; r.run(3000);
    CHECK(r.s.parallel_done && r.fv == PIANO_CHG_FV_FULL && !r.icl && r.s.state == PIANO_CPS_CC);
  }
  for (const int how : {0, 1, 2, 3, 4}) {
    Rig r(xiaomi67());
    shared(r);
    if (how == 0) {r.sleeping = true; r.step(); r.run(8000);}
    if (how == 1) {r.link.cfg.pause = 1; r.wantBuck = true; r.run(3000);}
    if (how == 2) {r.dropped = true; r.step(); r.dropped = false; CHECK(r.until([&] {return r.s.state == PIANO_CPS_STOPPING || r.s.state == PIANO_CPS_IDLE;}, 2000)); r.run(1100);}
    if (how == 3) {r.warmDc = 485; r.run(3000);}
    if (how == 4) {r.coolDc = 140; r.run(3000);}
    CHECK(r.fv != PIANO_CHG_FV_PUMP && r.fv <= (how == 4 ? PIANO_CHG_FV_COLD : PIANO_CHG_FV_FULL));
    CHECK(how != 3 || r.fv == PIANO_CHG_FV_HOT);
  }
  {
    scene = "the raised float refused";
    Rig r(xiaomi67());
    r.share = true;
    r.refuse.insert(key(PIANO_CHG_FV, PIANO_CHG_FV_PUMP));
    CHECK(r.toCC());
    r.run(60000);
    CHECK(r.s.state == PIANO_CPS_CC && r.fv == PIANO_CHG_FV_FULL && r.icl >= 500 && r.d.switching && r.starts == 1);
    std::printf("  the raised float refused: asked %zu times in a minute\n", r.floats(PIANO_CHG_FV_PUMP));
  }
  {
    scene = "another maker's charger";                  // no share beside the pump, no raised float
    Rig r(xiaomi67());
    r.share = true;
    r.fault = [](Rig &x) {x.d.mipps_verified = x.d.post_start_verified = 0; x.y.pd_authenticated = 0; x.y.pd_auth_failed = 1;};
    CHECK(r.toCC());
    r.run(60000);
    CHECK(!r.floats(PIANO_CHG_FV_PUMP));
  }
}

// The raised float never outlives its use: not in a reading above it, a pause that meets a lost answer, direct supply, or a row that
// takes it away and leaves the buck's currents as they are.
static void raisedFloatEnds() {
  const auto shared = [](Rig &r) {
    r.share = true;
    CHECK(r.toCC() && r.until([&] {return r.pumpIclMa >= 500 && r.fv == PIANO_CHG_FV_PUMP;}, 20000));
  };
  {
    scene = "a float above the raised one";
    Rig r(xiaomi67());
    shared(r);
    r.run(5000);
    r.fv = 4700;
    const size_t asked = r.floats(PIANO_CHG_FV_PUMP);
    r.run(5000);
    CHECK(r.fv == PIANO_CHG_FV_PUMP && r.floats(PIANO_CHG_FV_PUMP) == asked + 1);
  }
  // 0: the answer to 4650 is lost; 1: and the 4480 after it never arrives; 2: the answer comes during the pause; 3: as 0, no reading
  for (const int how : {0, 1, 2, 3}) {
    scene = how == 0 ? "pause, 4650 not answered" : how == 1 ? "pause, 4650 not answered, 4480 lost" :
            how == 2 ? "pause, 4650 answered late" : "pause, 4650 not answered, no reading";
    Rig r(xiaomi67());
    r.share = r.floatLate = true;
    CHECK(r.toCC() && r.link.st.fv_set == PIANO_CHG_FV_FULL);
    r.mute = PIANO_CHG_FV;
    CHECK(r.until([&] {return r.fv == PIANO_CHG_FV_PUMP;}, 20000) && r.link.st.fv_set != PIANO_CHG_FV_PUMP);
    r.mute = 0;
    r.fvUnread = how == 3;
    if (how == 1) r.vanish.insert(key(PIANO_CHG_FV, PIANO_CHG_FV_FULL));
    r.link.cfg.pause = 1;
    r.wantBuck = true;
    r.run(2000);
    if (how == 2) piano_charge_ack(&r.link.st, PIANO_CHG_FV, PIANO_CHG_FV_PUMP, 0);
    r.run(how == 1 ? 26000 : how == 2 ? 2000 : 14000);
    CHECK(r.fv == PIANO_CHG_FV_FULL && r.link.st.fv_set == PIANO_CHG_FV_FULL && r.vanish.empty() && !r.enable);
    const size_t asked = r.count(PIANO_CHG_FV);
    r.run(30000);
    CHECK(r.fv == PIANO_CHG_FV_FULL && r.count(PIANO_CHG_FV) == asked);   // and then nothing more
  }
  for (const int how : {0, 1, 2}) {
    scene = how == 0 ? "the health limit beside the pump" : how == 1 ? "full beside the pump" : "a cell at its ceiling beside the pump";
    Rig r(xiaomi67());
    shared(r);
    if (how == 0) {r.link.cfg.limit = 1; r.link.cfg.stop_pct = 80; r.link.cfg.resume_pct = 75; for (auto &g : r.packs) g.socPct = 85;}
    if (how == 1) r.link.st.charging_done = 1;
    if (how == 2) r.link.st.cell_hold = 1;
    r.now += 100;
    r.buck();                                              // the policy decides first: the session has not heard of it yet
    CHECK(!r.link.plan.charge && r.pumpOwns && r.pumpFvMv == PIANO_CHG_FV_PUMP);
    CHECK(r.link.plan.fv_why == PIANO_CHG_FV_WHY_FULL && r.fv == PIANO_CHG_FV_FULL);
  }
  {
    scene = "the row takes the float and leaves the currents";
    Rig r(xiaomi67());
    shared(r);
    r.run(5000);
    piano_cp_out last = r.p.out;
    r.coolDc = 140;
    CHECK(r.until([&] {const bool gone = !r.p.out.buck_fv_mv; if (!gone) last = r.p.out; return gone;}, 20000));
    CHECK(last.buck_icl_ma == r.p.out.buck_icl_ma && last.buck_fcc_ma == r.p.out.buck_fcc_ma);
    CHECK(r.fv != PIANO_CHG_FV_PUMP);                      // the same pass, not the policy's next sample
  }
}

// The cable pulled: no failure, nothing owed, and the next cable starts at once.
static void unplug() {
  scene = "unplug";
  Rig r(xiaomi67());
  CHECK(r.toCC());
  r.run(5000);
  r.pull();
  r.step();
  CHECK(r.p.out.action == PIANO_CP_ACT_STOP);
  r.run(3000);
  CHECK(r.s.state == PIANO_CPS_IDLE && r.s.exit_reason == PIANO_CPS_EXIT_DETACH && !r.d.switching && !r.p.owns_volt);
  CHECK(!r.s.total_errors && !piano_cp_waits(&r.s));
  r.plug();
  const uint64_t at = r.now;
  CHECK(r.toCC(30000) && r.starts == 2 && r.startedAt <= at + 15000);
}

// The battery reaches 55 C again and again. The pump leaves each time, waits until it is under 53 C, and always comes back; below
// 55 it never leaves.
static void warm() {
  scene = "warm hold and cooling";
  Rig r(xiaomi67());
  for (unsigned round = 1; round <= 5; ++round) {
    CHECK(r.toCC(120000) && r.starts == round);
    r.run(3000);
    for (int dc : {420, 450, 480, 500, 549}) {
      r.warmDc = dc;
      r.run(2000);
      CHECK(r.s.state == PIANO_CPS_CC && r.starts == round);
    }
    r.warmDc = 550;
    r.step();
    CHECK(r.p.out.action == PIANO_CP_ACT_STOP && r.s.exit_reason == PIANO_CPS_EXIT_TBAT);
    for (int dc : {549, 540, 530}) {
      r.warmDc = dc;
      r.run(40000);
      CHECK(r.s.state == PIANO_CPS_IDLE && r.starts == round && !r.d.switching);
    }
    r.warmDc = 529;
  }
  CHECK(r.toCC(120000));
  scene = "cold";
  Rig k(xiaomi67());
  k.coolDc = k.warmDc = 150;
  CHECK(k.toCC());
  k.coolDc = 79;
  k.step();
  CHECK(k.s.exit_reason == PIANO_CPS_EXIT_TBAT);
  k.coolDc = 99; k.run(60000);
  CHECK(k.starts == 1);
  k.coolDc = 100;
  CHECK(k.toCC(60000) && k.starts == 2);
}

// Full: the buck finishes, the pump stays away, and a recharge brings it back without a replug.
static void recharge() {
  scene = "taper, full, recharge";
  Rig r(xiaomi67());
  r.socPct = 88;
  CHECK(r.toCC());
  r.cellMv = 4560;
  r.step();
  CHECK(r.p.out.action == PIANO_CP_ACT_STOP && r.s.exit_reason == PIANO_CPS_EXIT_TAPER);
  r.cellMv = 4400;
  r.run(120000);
  CHECK(r.s.state == PIANO_CPS_IDLE && r.starts == 1 && r.bus == 9000);
  r.socPct = 90; r.run(60000);
  r.socPct = 88; r.run(60000);
  CHECK(r.starts == 1);                 // two points are the gauge, not a recharge
  r.socPct = 87; r.cellMv = 4250;
  CHECK(r.toCC(30000) && r.starts == 2);
}

// A pump that never enables: three sessions at once, then from the 9 V 30, 120, 480 s after it was up and every 480 s, eleven in
// all. Another APDO starts over.
static void slots() {
  scene = "a pump that never enables";
  Rig r(xiaomi67());
  r.pumpEnables = false;
  std::vector<uint64_t> at;
  unsigned seen = 0;
  uint64_t up = 0;
  for (const uint64_t end = r.now + 3600000; r.now < end;) {
    r.step();
    if (r.starts != seen) {seen = r.starts; at.push_back(r.now);}
    if (!up && seen == 3 && r.link.st.hv == PIANO_CHG_HV_ON) up = r.now;
  }
  CHECK(at.size() == 11 && up);
  if (at.size() == 11) {
    const auto near = [&](uint64_t t, uint64_t ms) {return t >= up + ms && t <= up + ms + 45000;};
    CHECK(at[2] - at[0] < 60000 && near(at[3], 30000) && near(at[4], 120000) && near(at[5], 480000));
    for (unsigned i = 6; i < 11; ++i) CHECK(at[i] - at[i - 1] >= 440000 && at[i] - at[i - 1] <= 520000);
  }
  CHECK(r.s.state == PIANO_CPS_IDLE && r.bus == 9000 && r.link.st.hv == PIANO_CHG_HV_ON && r.s.gate == PIANO_CPS_GATE_EXHAUSTED);
  r.pumpEnables = true;
  r.ch.fw[5][2] = 3000;
  r.d.mipps_verified = 1;
  CHECK(r.toCC(120000) && r.starts == 12);
  scene = "a source that stays at 100 mA";
  Rig low(xiaomi67());
  low.sourceMa = 100;
  low.run(1800000);                     // five failures of the stage: latched until a replug, the 9 V charges on
  CHECK(low.starts == 5 && low.s.state == PIANO_CPS_LATCHED && low.bus == 9000 && low.link.st.hv == PIANO_CHG_HV_ON);
  low.pull(); low.run(3000); low.sourceMa = 6000; low.plug();
  CHECK(low.toCC(30000));
}

// The walk. A cable or a source that reads low gets a higher request, counted and bounded.
static void walk() {
  scene = "a source 900 mV low";
  Rig r(xiaomi67());
  r.lossMv = 900;
  CHECK(r.toCC(30000) && r.starts == 1 && r.enables == 1 && r.words.size() >= 2);
  CHECK((r.words[0] >> 16) * 20 == piano_cp_start_mv(3900));
  scene = "a bus that never rises";
  Rig flat(xiaomi67());
  flat.stuckMv = 5000;
  CHECK(flat.until([&] {return flat.s.exits[PIANO_CPS_EXIT_START_FAIL] == 1;}, 30000) && !flat.enables);
  CHECK(flat.words.size() == 2);        // 8100, then the ceiling, held there while it is counted
  CHECK((flat.words.back() >> 16) * 20 == 9800);
  scene = "a bus that stops short";
  Rig low(xiaomi67());
  low.stuckMv = 7000;
  CHECK(low.until([&] {return low.handbacks == 1;}, 30000) && low.s.exit_reason == PIANO_CPS_EXIT_ENTRY_EXHAUSTED && !low.enables);
  low.stuckMv = 0;
  CHECK(low.toCC(30000) && low.starts == 2);   // the bus rises now: the next try is not refused
}

// An enable that does not take is stopped, proven off and repeated from the window, three times.
static void enable() {
  scene = "the second enable takes";
  Rig r(xiaomi67());
  r.pumpEnables = false;
  CHECK(r.until([&] {return r.enables == 1;}, 30000));
  r.run(800);
  r.pumpEnables = true;
  CHECK(r.toCC(10000) && r.starts == 1 && r.enables == 2);
  scene = "no enable takes";
  Rig n(xiaomi67());
  n.pumpEnables = false;
  CHECK(n.until([&] {return n.handbacks == 1;}, 40000) && n.enables == 4 && n.s.exit_reason == PIANO_CPS_EXIT_ENABLE_FAIL);
}

// A source whose current stops at 900 mA though the list says 6 A: its bus folds back, and the pump keeps what it gives.
static void limited() {
  scene = "a source that folds back";
  Rig r(xiaomi67());
  r.sourceMa = 900;
  CHECK(r.toCC(30000));
  r.run(60000);
  CHECK(r.s.state == PIANO_CPS_CC && r.starts == 1 && r.d.adc.ibus_ma >= 850 && r.d.adc.ibus_ma <= 900 && r.s.route.delivered);
  CHECK(r.s.req_mv <= std::min<uint32_t>(r.y.apdo_max_mv, 2 * 3900 + 2000));
}

// Lost answers and refused reductions.
static void writesLost() {
  scene = "answers stop in CC";
  Rig r(xiaomi67());
  CHECK(r.toCC());
  r.run(5000);
  r.loseAcks = true;
  CHECK(r.until([&] {return r.s.state == PIANO_CPS_IDLE;}, 60000) && !r.d.switching);
  r.loseAcks = false;
  CHECK(r.toCC(120000) && r.starts == 2);
  scene = "the input pause refused";
  Rig q(xiaomi67());
  q.refuse.insert(key(PIANO_CHG_ICL, 0));
  CHECK(q.until([&] {return q.s.exits[PIANO_CPS_EXIT_BUCK] == 1;}, 60000) && !q.enables && q.words.empty());
  q.refuse.clear();
  CHECK(q.toCC(120000) && q.starts == 2);
}

// The pause button (or a prohibition that passes) is no fault of the pump, however often.
static void pauses() {
  scene = "paused five times";
  Rig r(xiaomi67());
  for (unsigned i = 1; i <= 5; ++i) {
    CHECK(r.toCC(120000) && r.starts == i);
    r.run(2000);
    r.link.cfg.pause = 1;
    r.wantBuck = true;
    CHECK(r.until([&] {return r.s.state == PIANO_CPS_IDLE;}, 5000));
    r.run(40000);
    CHECK(!r.enable && !r.d.switching && r.starts == i);
    r.link.cfg.pause = 0;
  }
  CHECK(r.toCC(120000));
}

// The lid: the pump off and proven before the sleep is let go, the session back after the wake.
static void lid() {
  scene = "lid";
  Rig r(xiaomi67());
  for (unsigned i = 1; i <= 4; ++i) {
    CHECK(r.toCC(60000) && r.starts == i);
    r.run(3000);
    r.sleeping = true;
    r.step();
    CHECK(r.p.out.action == PIANO_CP_ACT_STOP && !r.p.sleep_ready);
    CHECK(r.until([&] {return r.p.sleep_ready && r.link.plan.sleep_ready;}, 15000) && !r.d.switching && r.d.stop_proven && r.bus == 5000);
    r.now += 600000;
    r.sleeping = false; ++r.wakes;
    const uint64_t woke = r.now;
    CHECK(r.toCC(60000) && r.startedAt >= woke + 3000 && r.startedAt <= woke + 12000);
    r.run(1000);
    r.sleeping = true; r.step(); r.run(8000); r.sleeping = false; ++r.wakes;
    r.starts = i;
  }
}

int main() {
  droop();
  droopsForever();
  sharedFloat();
  raisedFloatEnds();
  unplug();
  warm();
  recharge();
  slots();
  walk();
  enable();
  limited();
  writesLost();
  pauses();
  lid();
  std::printf("pump route: %u checks, %u failures\n", checks, failures);
  return failures != 0;
}
