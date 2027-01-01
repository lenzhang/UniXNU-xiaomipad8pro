// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// Origin: yzddmr6/onepluspad-2pro-macos@8ba1bacd308cd8c9f370867ffa0f331450a854c4
// drivers/soc/power/{ChargeModel,ChargeSupply,ChargeFacts}.h, adapted to Piano's MCA and SC8541.
// One worker, one physical source. Neither a charger service reset nor pump handback ends a charge.
#pragma once
#include "ChargeContract.h"
#include "ChargePumpSession.h"
#include "PianoMca.h"

namespace pianopower {
struct ChargeHistory {
  // Published donor codes. Piano's pump speaks PPS. Pump is reserved for serial SUPERVOOC.
  enum Path : uint8_t { Base, Fixed9, Pump, Pps, Qc9 };
  enum Reason : uint8_t { InUse, Offline, NotPd, NoSourceList, NoFixedObject, BackingOff, CellGate, NoInputLimit,
                          PumpDeclined, PumpBackoff, PumpBlocked, PumpFaulted, PumpDone, NoApdo, PpsExhausted };
  static unsigned rank(Path p)
  {
    constexpr Path byPower[] = {Pump, Pps, Fixed9, Qc9, Base};
    unsigned i = 0;
    while (byPower[i] != p && byPower[i] != Base) ++i;
    return unsigned(sizeof byPower / sizeof byPower[0]) - i;
  }

  struct ChargeSummary {
    Path path = Base;
    Reason reason = InUse;
    unsigned pdos = 0;
    decltype(PianoChargeContract::source_pdo) pdo = {};
    uint16_t ppsMinMv = 0, ppsMaxMv = 0, ppsLimitMa = 0, ppsMv = 0, ppsMa = 0;
    uint64_t peakInputMW = 0, durationMs = 0;
    // Piano's original net peak and the protocol at that gauge sample.
    const char *protocol = "unknown";
    uint64_t samples = 0;
    uint32_t peakMW = 0;
  } live, last;
  uint64_t count = 0, published = 0, started = 0, after = 0;
  bool active = false, committed = false, disconnected = false, replug = false;
  unsigned orientation = 0;
  uint32_t ppsSequence = 0, ppsLink = 0;
  int32_t busUV = 0;

  // A disconnect or a connect change the port controller latched while the system slept ended the session, however short it was:
  // the sample after the wake, which may show the same source on the same pin, closes it.
  void resume(uint64_t now)
  {
    after = now;
    busUV = 0;
    replug |= active && committed && disconnected;
    committed = disconnected = false;
  }

  // An initial UCSI confirmation can lag the PMIC. It must not close the
  // session just opened from CC. A later connect change can span both edges.
  void connector(bool sink, bool change)
  {
    if (active && committed && sink && (change || disconnected)) replug = true;
    disconnected = !sink;
    if (sink) committed = true;
  }

  void observe(uint64_t now, bool sink, bool gone, unsigned cc)
  {
    edge(now, sink, gone, replug || (sink && orientation && cc && cc != orientation));
    if (gone) {
      orientation = 0;
      committed = false;
    } else if (sink && cc) orientation = cc;
    replug = false;
  }

  void edge(uint64_t now, bool supply, bool gone, bool replaced)
  {
    if (active && (gone || replaced)) {
      last = live;
      last.durationMs = now >= started ? now - started : 0;
      ++count;
      busUV = 0;
      ppsSequence = 0;
      active = false;
    }
    if (!active && supply && !gone) {
      live = {};
      started = after = now;
      active = true;
    }
  }

  void measure(uint64_t now, uint64_t sampled, int32_t netMW, const char *protocol)
  {
    // Same maximum age as LinkView. Do not relabel cached gauge data after a path change.
    if (!active || sampled <= after || sampled > now || now - sampled > 45000) return;
    after = sampled;
    const uint32_t charge = netMW > 0 ? uint32_t(netMW) : 0;
    if (!live.samples || charge > live.peakMW) {
      live.peakMW = charge;
      live.protocol = protocol;
    }
    ++live.samples;
  }

  // A complete source list survives short or missing reads. UCSI (including Piano's
  // committed MCA offer) carries at most seven objects, with empty slots preserved.
  void source(const PianoChargeContract &c, const PianoChargeInput &x, const PianoChargeState &s)
  {
    if (!active || !c.connected || !c.sink || !c.pd || !c.pdos || c.pdos > 7) return;
    const uint32_t first = c.source_pdo[0];
    if (first >> 30 || ((first >> 10) & 1023u) * 50u != 5000 || !(first & 1023u)) return;
    // A periodic report of the same advertised list must not undo the
    // actual source limit selected by CpMcaObservation::fill.
    bool changed = live.pdos != c.pdos;
    for (unsigned i = 0; i < c.pdos; ++i) changed |= c.source_pdo[i] != live.pdo[i];
    const unsigned selected = x.pps9_object;
    if (!changed && !(selected && s.hv_pps && !x.cp_buck_owned)) return;
    live.pdos = c.pdos;
    uint32_t best = 0;
    for (unsigned i = 0; i < c.pdos; ++i) {
      const uint32_t word = live.pdo[i] = c.source_pdo[i];
      // The buck's 9 V target (ChargeLink::fill). The pump reports its selected
      // MCA range and grant separately, including Xiaomi's verified 6 A offers.
      const uint32_t lo = ((word >> 8) & 255u) * 100u, hi = ((word >> 17) & 255u) * 100u;
      const uint32_t ma = (word & 127u) * 50u;
      if (selected && i + 1 != selected) continue;
      if (word >> 28 == 12 && lo < hi && lo <= 9000 && hi >= 9000 && ma > best) {
        best = ma;
        range(lo, hi, ma);
      }
    }
  }

  void range(uint32_t lo, uint32_t hi, uint32_t ma)
  {
    live.ppsMinMv = uint16_t(lo);
    live.ppsMaxMv = uint16_t(hi);
    live.ppsLimitMa = uint16_t(ma);
  }

  // MCA sends the pair atomically, after any send-time clamp. A reply from a
  // previous attachment can still be in flight at a rapid replug.
  void sent(const PianoMca &m)
  {
    if (active && !replug && m.sent_write && m.sent_property == PIANO_MCA_PPS) {
      ppsSequence = m.seq;
      ppsLink = m.links;
    }
  }

  void recordPpsPair(const PianoMca &m)
  {
    if (!active || replug || !ppsSequence || m.seq != ppsSequence || m.links != ppsLink ||
        m.last_property != PIANO_MCA_PPS || m.last_result) return;
    live.ppsMv = uint16_t((m.last_value >> 16) * 20u);
    live.ppsMa = uint16_t((m.last_value & 0xffffu) * 50u);
    ppsSequence = 0;
  }

  void delivered(Path path)
  {
    if (rank(path) > rank(live.path)) live.path = path;
  }

  void reason(Reason why)
  {
    if (active && why != InUse && why != Offline) live.reason = why;
  }

  // McaBusVoltage and McaBusCurrent are successive reads. A policy decision can
  // occur between them, while the codec still has the previous cycle's current.
  void reading(const PianoMca &m, const PianoChargeState &s, bool pump)
  {
    if (m.sent_property == PIANO_MCA_BUS_VOLTAGE) {
      busUV = !pump && !replug && piano_mca_has(&m, McaBusVoltage) ? m.value[McaBusVoltage] : 0;
      // Before a decision can withdraw the raised path. ChargePolicy.c HV_MIN_MV / HV_MAX_MV.
      if (active && busUV >= 8000000 && busUV <= 9600000 &&
          (s.hv == PIANO_CHG_HV_ASKED || s.hv == PIANO_CHG_HV_ON))
        delivered(s.hv_qc ? Qc9 : s.hv_pps ? Pps : Fixed9);
    } else if (m.sent_property == PIANO_MCA_BUS_CURRENT) {
      const int32_t ua = m.value[McaBusCurrent];
      if (active && !replug && !pump && busUV > 0 && ua > 0 &&
          piano_mca_has(&m, McaBusVoltage) && piano_mca_has(&m, McaBusCurrent)) {
        const uint64_t mw = (uint64_t(busUV) * ua + 500000000) / 1000000000;
        if (mw > live.peakInputMW) live.peakInputMW = mw;
      }
      busUV = 0;
    }
  }

  // Use only this poll's switching pump and ADC pair. A stop can consume the
  // sample which established the peak, so observe before piano_cp_decide.
  void pumpInput(const PianoCpSys &y, const PianoCpState &s, const piano_cp_in &d)
  {
    if (!active || replug || !y.physical_sink || y.source_loan) return;
    if (s.state != PIANO_CPS_IDLE && (s.active_attach != y.attach_seq || s.active_service != y.service_generation)) return;
    if (y.mca_ready && !y.mca_blocked) range(y.apdo_min_mv, y.apdo_max_mv, y.apdo_ma);
    if (s.state < PIANO_CPS_OPENING || s.state > PIANO_CPS_CV || !d.switching) return;
    constexpr unsigned pair = (1u << PIANO_CP_ADC_VBUS) | (1u << PIANO_CP_ADC_IBUS);
    if ((d.adc.valid & pair) != pair || d.adc.vbus_mv <= 0 || d.adc.ibus_ma <= 0) return;
    // Opening becomes CC once IBUS exceeds OPEN_IBUS_MA (ChargePumpSession.c).
    if (s.state == PIANO_CPS_OPENING && d.adc.ibus_ma <= 600) return;
    delivered(Pps);
    const uint64_t mw = (uint64_t(d.adc.vbus_mv) * d.adc.ibus_ma + 500) / 1000;
    if (mw > live.peakInputMW) live.peakInputMW = mw;
  }

  void pumpReason(const PianoCpSys &y, const PianoCpState &s)
  {
    if (!active || replug || !y.physical_sink || y.source_loan || y.sleep_pending) return;
    // The idle session also polls computer ports. Its wake settle and
    // admission gates only explain a path on a PPS-capable supply.
    if (!live.ppsLimitMa) return;
    if (s.state != PIANO_CPS_IDLE && (s.active_attach != y.attach_seq || s.active_service != y.service_generation)) return;
    if (s.state == PIANO_CPS_LATCHED || s.exit_reason >= PIANO_CPS_EXIT_FAULT_FIRST) reason(PumpFaulted);
    else if (s.exit_reason == PIANO_CPS_EXIT_TAPER) reason(PumpDone);
    else if (s.gate == PIANO_CPS_GATE_PUMP || s.gate == PIANO_CPS_GATE_SAFETY) reason(PumpBlocked);
    else if (s.gate == PIANO_CPS_GATE_RANGE) return;   // the buck's decision names what it found
    else if (s.gate == PIANO_CPS_GATE_HEALTH || s.gate >= PIANO_CPS_GATE_GAUGES) reason(CellGate);
    else if (s.gate == PIANO_CPS_GATE_AUTH && y.pd_auth_failed) reason(PumpDeclined);
    else if (s.gate == PIANO_CPS_GATE_RETRY || s.gate == PIANO_CPS_GATE_SETTLE ||
             s.gate == PIANO_CPS_GATE_PENDING) reason(PumpBackoff);
  }

  void decision(const PianoChargeState &s, const PianoChargePlan &p, const PianoChargeInput &x,
                const PianoChargeContract &c, bool pumpReady)
  {
    if (!active || p.own_bus || !(x.valid & PIANO_CHG_IN_BUS) || x.bus_mv <= 0) return;
    const bool raised = s.hv == PIANO_CHG_HV_ON && x.bus_mv >= 8000 && x.bus_mv <= 9600;
    if (raised && !x.cp_buck_owned) delivered(s.hv_qc ? Qc9 : s.hv_pps ? Pps : Fixed9);
    if (x.cp_buck_owned) return;
    const bool known = piano_contract_status_held(&c, x.now_ms) && c.connected && c.sink;
    if (s.hold || (p.fallback >= PIANO_CHG_FALLBACK_SAFETY && p.fallback <= PIANO_CHG_FALLBACK_HEALTH))
      reason(CellGate);
    else if (s.pps_buck_refused || s.pps_failed) reason(PpsExhausted);
    else if (pumpReady && known && c.pd && live.pdos && !live.ppsLimitMa) reason(NoApdo);
    else if (s.hv == PIANO_CHG_HV_BLOCKED || p.fallback == PIANO_CHG_FALLBACK_TIMEOUT) reason(BackingOff);
    else if (raised || s.hv == PIANO_CHG_HV_ASKED) reason(InUse);
    else if (!known || (c.pd && !c.pdos)) reason(NoSourceList);
    else if (!c.pd) reason(NotPd);
    else if (!x.fixed9_ma) reason(NoFixedObject);
    else if (!(x.valid & PIANO_CHG_IN_ICL) || !x.icl_ma) reason(NoInputLimit);
  }
};
} // namespace pianopower
