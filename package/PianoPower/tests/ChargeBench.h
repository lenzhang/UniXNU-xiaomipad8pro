// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
#pragma once
// Synthetic UCSI PPM and MCA charging bench. The including host suite defines CHECK.
#include "../ChargeContract.h"
#include "../ChargeLink.h"
#include "../GaugeAlerts.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <set>
#include <vector>

namespace pianopower::test {

inline uint32_t fixedRdo(unsigned object, unsigned ma) {return object << 28 | ma / 10 << 10 | ma / 10;}
inline uint32_t ppsRdo(unsigned object, unsigned mv, unsigned ma) {return object << 28 | (mv / 20) << 9 | ma / 50;}
inline uint64_t key(uint32_t property, uint32_t value) {return uint64_t(property) << 32 | value;}

struct Options {unsigned hv = 1; bool order = false, caps = false, qc = false, fvHot = false;
                // the installed daily profile: no 80/75 limit (OWNER-1720), the pump session present
                bool installed = false;
                bool canon = false;         // piano-power-pdo-canon
                bool stockTable = false;};   // piano-power-stock-table

// One charger: its firmware list (what 0x21011 holds at SNK_Ready), whether it is a PD source, the firmware type it gets, and how
// it answers voltage requests (the bus it then shows; 0: it ignores the request).
struct Charger {
  uint32_t fw[7][3] = {};
  unsigned n = 0;
  bool pd = true;
  int32_t type = PIANO_CHG_T_PD;
  unsigned fixed9Object = 0, ppsObject = 0, fixed9RdoMa = 0;
  uint32_t nineVoltBus = 9000;   // the bus after a 9 V request (a broken source: 10.2 V, or 7.0 V)
  // The answer to the current alone (piano_charge_fixed_ma_word, 33.2): the firmware of a type 10 source requests it at the voltage in
  // force, up to the object's own current; ignored; or taken by a source whose bus then falls to this many mV.
  bool moreCurrent = true;
  uint32_t sagsTo = 0, sagsAbove = 1600;
};

inline Charger xiaomi67() {   // an original-adapter-like list: PD 5/9/12/15/20 V and a 3.3-11 V APDO (6.1 A, read as 5 A)
  Charger c;
  const uint32_t l[6][3] = {{5000, 5000, 3000}, {9000, 9000, 3000}, {12000, 12000, 2250}, {15000, 15000, 1800},
                            {20000, 20000, 1350}, {3300, 11000, 5000}};
  for (unsigned i = 0; i < 6; ++i) for (unsigned k = 0; k < 3; ++k) c.fw[i][k] = l[i][k];
  c.n = 6; c.fixed9Object = 2; c.ppsObject = 6; c.fixed9RdoMa = 3000; c.type = PIANO_CHG_T_PPS;
  return c;
}
inline Charger ppsBank() {    // a power bank with vSafe5V and one 5-11 V APDO only (no fixed 9 V)
  Charger c;
  const uint32_t l[2][3] = {{5000, 5000, 3000}, {5000, 11000, 3000}};
  for (unsigned i = 0; i < 2; ++i) for (unsigned k = 0; k < 3; ++k) c.fw[i][k] = l[i][k];
  c.n = 2; c.ppsObject = 2; c.type = PIANO_CHG_T_PPS;
  return c;
}
inline Charger fixedOnly() {  // a plain PD 18 W charger: 5 V 3 A, 9 V 2 A
  Charger c;
  const uint32_t l[2][3] = {{5000, 5000, 3000}, {9000, 9000, 2000}};
  for (unsigned i = 0; i < 2; ++i) for (unsigned k = 0; k < 3; ++k) c.fw[i][k] = l[i][k];
  c.n = 2; c.fixed9Object = 2; c.fixed9RdoMa = 2000;
  return c;
}
inline Charger qc(int32_t type) {Charger c; c.pd = false; c.type = type; return c;}

// Fast-charge analysis (11-30): a third-party 65 W PD 3.0 charger (5/9/15/20 V fixed, PPS 3.3-11 V 5 A at wire object 5) as the charger
// firmware may decode it into 0x21011. Wire order (fixed first, vSafe5V first) is what our validator assumes; the only APDO-bearing
// list ever captured on this tablet (the Xiaomi adapter after MiPPS, 11-28) came APDO-first with the fixed objects above
// 9 V left out, so the wire object positions of the RDO (5 V: 1, 9 V: 2, PPS: 5) do not index that list.
inline Charger thirdParty65(int layout) {
  Charger c;
  const uint32_t wire[5][3] = {{5000, 5000, 3000}, {9000, 9000, 3000}, {15000, 15000, 3000}, {20000, 20000, 3250}, {3300, 11000, 5000}};
  const uint32_t filtered[3][3] = {{5000, 5000, 3000}, {9000, 9000, 3000}, {3300, 11000, 5000}};
  const uint32_t apdoFirst[3][3] = {{3300, 11000, 5000}, {5000, 5000, 3000}, {9000, 9000, 3000}};
  const uint32_t (*l)[3] = layout == 0 ? wire : layout == 1 ? filtered : apdoFirst;
  c.n = layout == 0 ? 5 : 3;
  for (unsigned i = 0; i < c.n; ++i) for (unsigned k = 0; k < 3; ++k) c.fw[i][k] = l[i][k];
  c.fixed9Object = 2; c.ppsObject = 5; c.fixed9RdoMa = 1600; c.type = PIANO_CHG_T_PPS;   // 1600: the RDO seen on 11-24
  return c;
}

struct Bench {
  PianoChargeContract contract{};
  PianoMca m{};
  ChargeLink link;
  GaugeReading packs[2]{};
  piano_board_temps board{};
  piano_skin_temps skin{};
  PortState port{};
  GaugeAlerts alerts;
  Charger ch;
  Options opt;
  uint64_t now = 1000, control = 0;
  uint32_t rdo = fixedRdo(1, 3000), bus = 5000, icl = 100, fcc = 500, enable = 1, fv = 4400;
  bool connected = true, fwReady = true, ignoreFixed5 = false, cpOff = true, packsFresh = true;
  bool hub = false, provider = false, sleeping = false;
  bool pumpOwns = false, pumpReserve = false, pumpFirst = false;   // the pump session's side of PianoPower's LinkView
  uint16_t pumpIclMa = 0, pumpFccMa = 0, pumpFvMv = 0;
  uint32_t fvCeil = 9999;               // the firmware answers a higher float and holds this one
  uint32_t wakes = 0;
  int measuredIbusMa = 0, hwAicl = -1;
  unsigned overridePpsMa = 0, overridePpsMv = 0;
  unsigned raises = 0, barrierFails = 0;
  std::set<uint64_t> refuse;            // writes the firmware refuses (retcode -1)
  uint32_t mute = 0;                    // a property whose writes are carried out and never answered
  std::multiset<uint64_t> vanish;       // writes that never reach the firmware and are never answered, each once
  bool fvUnread = false;                // the float is not read
  bool floatLate = false;               // a float's answer is lost in this scene: 4650 may stand until that is noticed
  std::vector<PianoChargeWrite> writes;

  Bench(const Charger &c, const Options &o) : ch(c), opt(o) {
    piano_contract_init(&contract);
    piano_contract_allow_firmware_pdos(&contract, true);
    piano_contract_allow_canon(&contract, o.canon);
    piano_contract_link(&contract, 1);
    piano_mca_init(&m, 1, o.hv != 0); m.links = 1; m.board_allowed = 1; m.board_done = 7;
    LinkOptions lo; lo.strictContract = true; lo.health = !o.installed; lo.hv = o.hv; lo.kick = false;
    lo.pump = o.installed;
    if (o.installed) {lo.rp = lo.ramp = true; lo.rpMax = 3000;}   // piano-power-rp=1 -ramp=1 -rp-max=3000
    port.ok = port.attached = port.sourceSeen = true; port.cc = 1; port.rpBits = 0x2;   // a 3.0 A Rp (every PD charger)
    lo.hvOrder = o.order; lo.hvCaps = o.caps; lo.qc = o.qc; lo.fvHot = o.fvHot;
    lo.stockTable = o.stockTable;
    link.configure(m, lo);
    alerts.sampled(0x1e);
    skin.version = PIANO_SKIN_TEMPS_VERSION; skin.virtual_valid = 1; skin.virtual_milli_c = 30000;
    board.version = PIANO_BOARD_TEMPS_VERSION; board.valid = 15; board.state = PIANO_BOARD_TEMPS_RUNNING;
    for (unsigned i = 0; i < 4; ++i) board.milli_c[i] = 30000;
    for (auto &g : packs) {g.ok = true; g.socPct = 40; g.tempDeciC = 300; g.voltageMv = 3900; g.currentMa = 300;}
  }
  void mcaCycle() {piano_contract_offer_pdos(&contract, ch.fw, fwReady && ch.pd ? ch.n : 0, fwReady && ch.pd);}
  LinkView view() {
    auto put = [&](int field, int32_t value) {m.valid |= 1u << field; m.value[field] = value;};
    put(McaBusVoltage, int32_t(bus * 1000)); put(McaBusCurrent, measuredIbusMa * 1000);
    put(McaType, ch.type); put(McaIcl, int32_t(icl)); put(McaChargeEnable, int32_t(enable));
    put(McaTermVolt, int32_t(2 * std::min(fv, fvCeil) - 3600)); put(McaVerify, 0); put(McaTbat, packs[0].tempDeciC / 10);
    put(McaPdState, fwReady && ch.pd ? 2 : 1); put(McaLpd, 0);
    if (fvUnread) m.valid &= ~(1u << McaTermVolt);
    if (hwAicl >= 0) put(McaAiclEnable, hwAicl);
    if (opt.installed && fwReady && ch.pd) {   // ChargeLink also reads the cycle's own 0x21011 list, as on the tablet
      put(McaPdos, int32_t(ch.n)); m.pdos = uint8_t(ch.n);
      for (unsigned i = 0; i < 7; ++i) for (unsigned k = 0; k < 3; ++k) m.pdo[i][k] = i < ch.n ? ch.fw[i][k] : 0;
    }
    LinkView v; v.nowMs = now; v.chargerPdUp = true; v.chargerPdUpMs = 1; v.willSleep = sleeping; v.wakes = wakes;
    v.contract = &contract; v.safetyFresh = true; v.cpOff = cpOff; v.dtpt = alerts.active();
    v.packs = packs; v.packsFresh = packsFresh; v.packsMs = now; v.board = &board; v.skin = &skin;
    if (opt.installed) v.port = &port;
    m.cp_buck_owned = pumpOwns;
    v.cpBuckOwned = pumpOwns; v.cpBuckIclMa = pumpIclMa; v.cpBuckFccMa = pumpFccMa; v.cpBuckFvMv = pumpFvMv; v.cpReserve = pumpReserve; v.cpFirst = pumpFirst;
    return v;
  }
  bool raise(const PianoChargeWrite &w) const {
    return (w.property == PIANO_CHG_PD_FIXED && w.value == 9000) || (w.property == PIANO_CHG_PPS && bus < 6000) ||
           (w.property == PIANO_CHG_QC_VOLT && w.value == 9000);
  }
  void decide() {
    ChargeLink::fill(link.in, m, view(), link.cfg.own_bus || link.cfg.hv_caps, m.pd_buck || opt.hv == 2);
    piano_charge_decide(&link.cfg, &link.in, &link.st, &link.plan);
    for (unsigned i = 0; i < link.plan.writes; ++i) {
      const auto w = link.plan.write[i];
      CHECK(piano_charge_write_allowed(&link.cfg, w.property, w.value, w.bytes));
      CHECK(piano_mca_write_allowed_for(&m, w.property, w.value, w.bytes));
      if (raise(w)) {
        // the barrier: the input limit at most the 9 V row's 1600 mA (what the source sold at 5 V), acknowledged and read back
        // before any raise, from 5 V. The charge current is not part of it (the Linux port lowers the input alone).
        const bool ok = link.st.icl_set && link.st.icl_set <= (w.property == PIANO_CHG_QC_VOLT ? 1500u : 1600u) &&
                        link.in.icl_ma >= 0 && uint32_t(link.in.icl_ma) <= link.st.icl_set && bus < 6000;
        CHECK(ok);
        if (!ok) {++barrierFails; if (getenv("FC_DEBUG")) std::printf("  raise %#x=%u icl_set=%u fcc_set=%u in.icl=%d bus=%u hv=%u\n", w.property, w.value, link.st.icl_set, link.st.fcc_set, link.in.icl_ma, bus, link.st.hv);}
        // from a decoded 5 V request, or (2026-12-13, strict_list) from the firmware's list when a PD sink's own request
        // cannot be decoded
        if (w.property != PIANO_CHG_QC_VOLT)
          CHECK((contract.valid && contract.mv == 5000) ||
                (link.st.hv_list && !contract.valid && contract.pd));
        else CHECK(!contract.valid && !contract.pd && piano_charge_is_qc(ch.type));
        ++raises;
      }
      writes.push_back(w);
      if (const auto gone = vanish.find(key(w.property, w.value)); gone != vanish.end()) {vanish.erase(gone); continue;}
      if (refuse.count(key(w.property, w.value))) {piano_charge_ack(&link.st, w.property, w.value, -1); continue;}
      switch (w.property) {
      case PIANO_CHG_ICL: icl = w.value; break;
      case PIANO_CHG_FCC: fcc = w.value; break;
      case PIANO_CHG_FV: fv = w.value; break;
      case PIANO_CHG_ENABLE: enable = w.value; for (auto &g : packs) g.currentMa = enable ? 300 : 0; break;
      case PIANO_CHG_PD_FIXED:
        if (w.value == 9000 && ch.fixed9Object) {bus = ch.nineVoltBus; rdo = fixedRdo(ch.fixed9Object, ch.fixed9RdoMa);}
        else if (w.value == 5000 && !ignoreFixed5) {bus = 5000; rdo = fixedRdo(1, 3000);}
        break;
      case PIANO_CHG_PPS:
        if (const uint32_t ma = piano_charge_fixed_ma(w.value)) {
          CHECK(ch.type == PIANO_CHG_T_PD && bus > 8000 && ch.fixed9Object);
          if (ch.moreCurrent) {
            rdo = fixedRdo(ch.fixed9Object, std::min(ma, ch.fw[ch.fixed9Object - 1][2]));
          }
        } else if (ch.ppsObject) {bus = (w.value >> 16) * 20 == 9000 ? ch.nineVoltBus : 5000;
                           rdo = ppsRdo(ch.ppsObject, overridePpsMv ? overridePpsMv : (w.value >> 16) * 20,
                                        overridePpsMa ? overridePpsMa : (w.value & 0xffff) * 50);}
        break;
      case PIANO_CHG_QC_VOLT: if (!ch.pd) bus = w.value == 9000 ? ch.nineVoltBus : 5000; break;
      case PIANO_CHG_AICL_ENABLE: case PIANO_CHG_RERUN_AICL: case PIANO_CHG_RESTART_AICL:
        CHECK(opt.installed); break;   // the source-AICL votes (taken, no model)
      default: CHECK(false);
      }
      if (w.property != mute) piano_charge_ack(&link.st, w.property, w.value, 0);
    }
    CHECK(link.plan.charge || link.plan.fv_mv != PIANO_CHG_FV_PUMP);   // never while the battery rests or charging is stopped
    CHECK(fv != PIANO_CHG_FV_PUMP || floatLate || refuse.count(key(PIANO_CHG_FV, PIANO_CHG_FV_FULL)) || (pumpOwns && pumpFvMv == PIANO_CHG_FV_PUMP && icl));
    if (ch.sagsTo && bus > 8000 && icl > ch.sagsAbove) bus = ch.sagsTo;   // a source that cannot hold what it lists
    if (opt.installed) {CHECK(icl <= 3000 && fcc <= 4000 && (bus < 6000 || opt.caps)); return;}   // the 9 V rows' bounds
    if (bus < 6000) CHECK(icl <= 3000 && fcc <= std::max(3000u, icl));
    else if (!opt.caps) CHECK(icl <= 1600 && fcc <= 1500);
    else if (!ch.pd) CHECK(icl <= 1600 && fcc <= (link.st.hv_qc ? 3600u : std::max(2 * icl, 500u)));
    else CHECK(icl <= 3000 && fcc <= 4000);   // 20261130 parity: the stock PD 9 V row min(2 * ICL, 4000)
    // the float: the firmware's 4400; 4060 from 48 C with fv-hot or the caps; the stock 4480 with the caps, at PD 9 V and since
    // 2026-12-07 on a USB 5 V session (no PD) alike
    CHECK(fv == 4400 || ((opt.fvHot || opt.caps) && fv == 4060) || (opt.caps && fv == 4480));
      }
  int wire() {
    uint8_t request[PIANO_CONTRACT_REQUEST_MAX];
    const auto n = piano_contract_next(&contract, now, request);
    if (!n) {now += 200; return 0;}
    const auto op = piano_contract_u32(request + 8);
    uint8_t response[544] = {};
    piano_contract_put32(response, PIANO_CONTRACT_OWNER); piano_contract_put32(response + 4, 1); piano_contract_put32(response + 8, op);
    uint32_t length = 16;
    if (op == PIANO_CONTRACT_WRITE) {
      control = piano_contract_u32(request + 20) | (uint64_t(piano_contract_u32(request + 24)) << 32);
    } else {
      length = 64; response[12] = 0x10; response[13] = 1;   // UCSI 1.1, bmOptionalFeatures 0
      uint32_t cci = 0; uint8_t *msg = response + 28;
      if (contract.stage != PianoContractProbe) {
        const unsigned command = control & 255;
        cci = command == 1 ? 1u << 27 : command == 4 ? 1u << 29 : 1u << 31;
        if (command == 6) {cci |= 16u << 8; piano_contract_put32(msg, 0x4046); msg[4] = 1; msg[5] = 0;}
        else if (command == 0x12) {
          cci |= 9u << 8;
          const uint32_t partner = hub && connected ? (1u << 21) | (2u << 29) | (uint32_t(provider) << 20) : 0;
          piano_contract_put32(msg, partner | (connected ? 1u << 19 : 0) | (ch.pd && connected ? 3u : 1u) << 16);
          piano_contract_put32(msg + 4, ch.pd && connected ? rdo : 0);
        }
      }
      piano_contract_put32(response + 16, cci);
    }
    now += 20;
    return piano_contract_receive(&contract, now, response, length);
  }
  void observe() {
    const auto seq = contract.seq;
    piano_contract_refresh(&contract);
    for (unsigned i = 0; i < 200 && contract.seq == seq && !contract.quarantined; ++i)
      if (wire() < 0) break;
  }
  void tick(uint64_t ms = 5000) {now += ms; mcaCycle(); observe(); decide();}
  void ticks(unsigned n) {for (unsigned i = 0; i < n; ++i) tick();}
  bool untilOn(unsigned n = 16) {for (unsigned i = 0; i < n && link.st.hv != PIANO_CHG_HV_ON; ++i) tick(); return link.st.hv == PIANO_CHG_HV_ON;}
  bool wrote(uint32_t property, uint32_t value, size_t after = 0) const {
    for (size_t i = after; i < writes.size(); ++i) if (writes[i].property == property && writes[i].value == value) return true;
    return false;
  }
  size_t count(uint32_t property, size_t after = 0) const {
    size_t k = 0;
    for (size_t i = after; i < writes.size(); ++i) if (writes[i].property == property) ++k;
    return k;
  }
  int path() const {return piano_charge_path(&link.st, &link.plan, &link.in);}
};

}  // namespace pianopower::test
