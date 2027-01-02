// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "../include/PianoLogVerbose.h"
#include "BatteryMap.h"
#include "ChargeLink.h"
#include "GaugeAlerts.h"

namespace pianopower {
// W-525: how the charger firmware that runs numbers its USB-C properties, for the log and machdep.piano_power_charge.
inline void mcaIdsText(char *out, size_t size, const PianoMca &m) {
  char read[64] = "";
  if (m.ids != McaIdsSilent)
    snprintf(read, sizeof read, " (0x2100c, 0x2100d, 0x2100e, 0x21011 read %u, %u, %u, %u)", m.seen[0], m.seen[1], m.seen[2], m.seen[3]);
  snprintf(out, size, "%s%s%s", piano_mca_ids_moved() ? "OS4 numbering, one id higher from 0x2100b on" : "OS3 numbering",
           m.ids == McaIdsSilent ? ", no answer yet" : m.ids == McaIdsUnsure ? ", not certain yet" : "", read);
}

// A PPS request object without its voltage (bits 19:9), which the pump moves by 20 mV all the time.
inline uint32_t rdoKind(const PianoChargeContract &c)
{
  return c.protocol == PIANO_CONTRACT_FIXED ? c.rdo : c.rdo & ~(0x7ffu << 9);
}

// A line goes to the log when something that decides has changed (path, limits, votes, faults, kind of contract), never because a
// measured value or a counter moved, and a fault that stays is one line (W-644: three lines twice a second left ten seconds of log).
// machdep.piano_power_charge always has the present ones.
struct ChargeLog {
  pianolog::Changes<7> reobserve, ps;
  pianolog::Changes<6> safety;
  pianolog::Changes<12> fast;
  pianolog::Changes<8> link, health;
  pianolog::Changes<15> contract;
  pianolog::Changes<10> source;
  pianolog::Changes<2> pdo[7];
  pianolog::Changes<3> current;
  pianolog::Changes<1> boardValid;
  pianolog::Changes<5> packState[2];

  template<class Line>
  void buck(const PianoChargeState &s, const PianoChargePlan &p, const PianoChargeInput &x, const PianoChargeContract &c,
            const PianoChargeConfig &cfg, const PianoMca &mca, const GaugeAlerts &alerts, const GaugeReading (&pack)[2],
            const piano_board_temps *board, uint64_t now, uint64_t packMs, unsigned seq, unsigned revision,
            unsigned safetyValid, unsigned cpCtrl, bool inhibit, int path, int inMw, int batMw, bool applied,
            unsigned fvMv, bool fvValid, bool verbose, Line line) {
    const int rawType = piano_mca_has(&mca, McaType) ? mca.value[McaType] : -1;
    const unsigned pdoCount = piano_mca_has(&mca, McaPdos) ? unsigned(mca.pdos) : 0xffu;
    const int lpd = piano_mca_has(&mca, McaLpd) ? mca.value[McaLpd] : -1;
    const bool fastChange = fast.changed(path, s.hv, s.hv_pps, s.hv_qc, s.hv_ma, p.icl_ma, p.fcc_ma, p.fv_mv, p.fv_why, s.term_hot,
                                         s.fv_hold, p.fallback);
    line(verbose || fastChange, "buck-fast: seq=%u path=%s hv=%u pps=%u qc=%u budget=%u icl=%u fcc=%u in=%d mW battery=%d mW fv=%u fv_why=%s hot=%u hold=%u fallback=%u "
         "[PianoFastChargeV1]", seq, piano_charge_path_name(path), s.hv, s.hv_pps, s.hv_qc, s.hv_ma, p.icl_ma, p.fcc_ma, inMw,
         batMw, p.fv_mv ? p.fv_mv : 4400u, piano_charge_fv_why_name(p.fv_why), s.term_hot, s.fv_hold, p.fallback);
    const bool linkChange = link.changed(c.generation, mca.links, rawType, x.type, c.valid, c.connector, c.sink, c.pd);
    line(verbose || linkChange, "buck: seq=%u gen=%u link=%u raw=%d effective=%d valid=%u connector=%u sink=%u pd=%u", seq, c.generation,
         mca.links, rawType, x.type, c.valid, c.connector, c.sink, c.pd);
    const bool contractChange = contract.changed(c.generation, rdoKind(c), c.protocol, c.protocol == PIANO_CONTRACT_PPS ? 0 : c.mv, c.ma,
         c.last_error, piano_contract_held(&c, now), piano_contract_status_held(&c, now), c.connected, c.sink, c.pd,
         c.quarantined, x.valid & PIANO_CHG_IN_PD_UNMAPPED, pdoCount, c.pdos);
    line(verbose || contractChange, "buck-contract: gen=%u seq=%u rdo=%#x protocol=%u mv=%u ma=%u error=%d %s stage=%u inflight=%u quarantine=%u cci=%#x cmd=%#llx control=%#llx obj=%u unmapped=%u mca_pdos=%u",
         c.generation, c.seq, c.rdo, c.protocol, c.mv, c.ma, c.last_error,
         piano_contract_held(&c, now) ? "validated" : !piano_contract_status_held(&c, now) ? "status unknown/stale" :
         !c.connected ? "fresh disconnected status" : !c.sink ? "fresh source status" : !c.pd ? "fresh non-PD status" :
         c.last_error == PIANO_CONTRACT_NO_PDOS ? "fresh PD status/no source PDOs" : "fresh PD status/invalid RDO",
         c.stage, c.in_flight, c.quarantined, c.cci, c.command, c.control_readback, (c.rdo >> 28) & 15u,
         (x.valid & PIANO_CHG_IN_PD_UNMAPPED) ? 1u : 0u, pdoCount);
    // W-432: where a PD source's list is missing. pd = 0x2100d (2: SNK_Ready); list = 0x21011 as read (count, unusable slots << 8; -1 not
    // read) and what this decision used; offers taken/rejected/withdrawn; ask = pdo_ask, unadvertised GET_PDOS sent and without a list;
    // status = UCSI's word (operation mode 18:16, direction 20, partner 31:29); volt = the voltage request wanted, and the one taken;
    // left = the last raised voltage given up: reason (PIANO_CHG_FALLBACK_*), charger status, enable bit, when.
    const int pdState = piano_mca_has(&mca, McaPdState) ? mca.value[McaPdState] : -1;
    const int list = piano_mca_has(&mca, McaPdos) ? mca.value[McaPdos] : -1;
    const bool sourceChange = source.changed(pdState, list, x.pdos, c.pdo_ask, c.pdo_asks != 0, c.pdo_empty != 0, c.pdo_origin, p.cls,
                                             s.volt_want_prop == PIANO_CHG_PPS ? 0 : s.volt_want_value, p.icl_why);
    line(verbose || sourceChange, "buck-source: pd=%d list=%d used=%u offers=%u/%u/%u ask=%u/%u/%u origin=%u features=%#x status=%#x class=%u why=%u "
         "rp=%u volt=%#x:%u/%#x:%u hv_ms=%llu left=%u/%d/%d/%llu", pdState, list, x.pdos, c.offers, c.offer_rejects, c.offer_withdrawals, c.pdo_ask, c.pdo_asks,
         c.pdo_empty, c.pdo_origin, c.features, c.status_flags, p.cls, p.icl_why, x.rp_ma, s.volt_want_prop, s.volt_want_value,
         s.volt_set_prop, s.volt_set_value, s.hv_asked_ms, s.hv_left_why, s.hv_left_status, s.hv_left_enable, s.hv_left_ms);
    for (unsigned i = 0; i < 7; ++i) {
      if (i >= c.pdos) { pdo[i].seen = false; continue; }
      const bool changed = pdo[i].changed(c.generation, c.source_pdo[i]);
      line(verbose || changed, "buck-pdo: gen=%u index=%u raw=%#x", c.generation, i + 1, c.source_pdo[i]);
    }
    const bool currentChange = current.changed(path, fvValid, x.valid & (PIANO_CHG_IN_BUS | PIANO_CHG_IN_IBUS | PIANO_CHG_IN_ICL));
    line(verbose || currentChange, "buck-current: seq=%u icl=%u/%u rb=%d fcc=%u/%u fcc_rb=unknown bus=%d/%d fv=%u/%d valid=%u", seq, p.icl_ma, s.icl_set,
         x.icl_ma, p.fcc_ma, s.fcc_set, x.bus_mv, x.ibus_ma, fvMv, x.fv_raw, fvValid);
    const bool healthChange = health.changed(cfg.limit, cfg.stop_pct, cfg.resume_pct, s.hold, p.charge, applied, p.why_off, inhibit);
    line(verbose || healthChange, "buck-health: seq=%u rev=%u enabled=%u stop=%u resume=%u hold=%u desired=%u pending=%u applied=%u reason=%u inhibit=%u",
         seq, revision, cfg.limit, cfg.stop_pct, cfg.resume_pct, s.hold, p.charge, !applied,
         applied, p.why_off, inhibit ? 1u : 0u);
    const bool safetyChange = safety.changed(safetyValid, cpCtrl, lpd, alerts.active(), mca.last_result, p.fallback);
    line(verbose || safetyChange, "buck-safety: seq=%u valid=%#x cp=%#x lpd=%d dtpt=%u ack=%#x/%u/%d timeout=%u fallback=%u", seq, safetyValid,
         cpCtrl, lpd,
         alerts.active(), mca.last_property, mca.last_value, mca.last_result, mca.timeouts, p.fallback);
    const bool alertChange = reobserve.changed(alerts.retried, alerts.retryValid, alerts.alarms, alerts.isc[0], alerts.isc[1],
                                              alerts.soa[0], alerts.soa[1]);
    line(verbose || alertChange, "buck-reobserve: PianoBuckReobserveV6 seq=%u uptime=%llu tried=%#x ok=%#x total=%u first=%u/%u/%u/%u final=%u/%u/%u/%u", seq, now,
         alerts.retried, alerts.retryValid, alerts.rereads, alerts.firstIsc[0], alerts.firstSoa[0], alerts.firstIsc[1], alerts.firstSoa[1],
         alerts.isc[0], alerts.soa[0], alerts.isc[1], alerts.soa[1]);
    const bool boardChange = boardValid.changed(board ? board->valid : 0);
    line(verbose || boardChange, "buck-board: seq=%u valid=%#x age=%u/%u/%u/%u", seq, board ? board->valid : 0,
         board ? board->age_ms[0] : ~0u, board ? board->age_ms[1] : ~0u,
         board ? board->age_ms[2] : ~0u, board ? board->age_ms[3] : ~0u);
    for (unsigned i = 0; i < 2; ++i) {
      const bool changed = packState[i].changed(pack[i].ok, alerts.isc[i], alerts.soa[i], pack[i].error, pack[i].failedCommand);
      line(verbose || changed, "buck-pack: seq=%u pack=%u valid=%u soc=%d ma=%d temp=%d isc=%u soa=%u age=%llu mv=%d error=%u failed=%#x",
         seq, i, pack[i].ok, pack[i].socPct, pack[i].currentMa, pack[i].tempDeciC, alerts.isc[i], alerts.soa[i], now - packMs,
         pack[i].voltageMv, unsigned(pack[i].error), pack[i].failedCommand);
    }
  }

  // An answered write. The pump's voltage request goes out again every few seconds, and by 20 mV steps: it is shown when its current or
  // its answer changes, or its voltage by half a volt. ATTACH: the attachment it belongs to.
  bool write(const PianoMca &m, uint64_t attach)
  {
    const uint32_t mv = (m.last_value >> 16) * 20u, ma = (m.last_value & 0xffffu) * 50u;
    if (m.last_property != PIANO_MCA_PPS) {
      if (m.last_property == PIANO_MCA_PD_FIXED) ppsMv = 0;
      return true;
    }
    const uint32_t moved = mv > ppsMv ? mv - ppsMv : ppsMv - mv;
    const bool changed = pps.changed(attach, ma, m.last_result);
    if (!changed && ppsMv && moved < 500) return false;
    ppsMv = mv;
    return true;
  }
  pianolog::Changes<3> pps;
  uint32_t ppsMv = 0;

  template<class Line> void battery(const BatteryValues &v, uint64_t t, bool verbose, Line line) {
    // every 5 %: one is half a minute at 10 A
    const bool changed = ps.changed(v.percent / 5, v.clamped, v.external, v.charging, v.full, v.adapter, v.adapterPd);
    line(verbose || changed, "[%llus] ps: %u %%%s, %s, %u mV, %d mA (instant %d), %u/%u mAh (design %u), %u cycles, time remaining %u min%s%s", t,
         v.percent, v.clamped ? " (floor)" : "",
         v.external ? (v.charging ? "on power, charging" : v.full ? "on power, full" : "on power, not charging") : "on battery",
         v.voltageMv, v.amperageMa, v.instantMa, v.rawMah, v.fullMah, v.designMah, v.cycles, v.timeRemaining,
         v.timeRemaining == kTimeUnknown ? " (unknown)" : "",
         v.adapter ? (v.adapterPd ? " | adapter PD contract" : " | adapter Rp") : "");
  }
};
}
