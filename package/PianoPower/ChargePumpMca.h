// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef PIANO_CHARGE_PUMP_MCA_H
#define PIANO_CHARGE_PUMP_MCA_H

#include "BatteryHeat.h"
#include "ChargeContract.h"
#include "ChargePumpSession.h"
#include "Gauge.h"
#include "PianoBoardTemps.h"
#include "PianoMca.h"

namespace pianopower {

// A completed MCA cycle supplies capability and readback. The codec serializes writes
// between cycles, so a cycle after the ACK measures the setting made by that write.
struct CpMcaObservation {
  static constexpr uint64_t kFreshMs = 8000;
  static_assert(kFreshMs == PIANO_CPS_PROOF_MS);
  uint64_t busMs = 0, sampledMs = 0, attachMs = 0;

  static bool boardFresh(const piano_board_temps &board, bool ok, uint32_t boardAge, unsigned i)
  {
    if (!ok || i >= PIANO_BOARD_TEMP_COUNT || !(board.valid & (1u << i))) return false;
    if (board.state != PIANO_BOARD_TEMPS_RUNNING) return false;
    const uint32_t maxAge = board.period_ms >= 1000u && board.period_ms <= 10000u ?
                            board.period_ms + 2500u : 1500u;
    return uint64_t(board.age_ms[i]) + boardAge <= maxAge;
  }
  // This pass's own gauge pair replaces the policy's, which is up to one 5 s codec cycle old. The higher of the two was used for the
  // cells until 2027-01-01: near full every step down was followed by more for the seconds the old reading lived, 260 to 280 mV off
  // the request where one step of 75 mV was due (W-526). The Linux port reads the cells once per pass.
  static void packs(PianoCpSys &y, const GaugeReading (&p)[2])
  {
    const bool b = p[1].voltageMv > p[0].voltageMv, warm = p[1].tempDeciC > p[0].tempDeciC;
    y.vbat_min_mv = p[!b].voltageMv;
    y.vbat_max_mv = p[b].voltageMv;
    y.pack_temps_valid = 1;
    for (unsigned i = 0; i < 2; ++i) y.pack_dc[i] = p[i].tempDeciC;
    y.ibat_a_ma = p[0].currentMa;
    y.ibat_b_ma = p[1].currentMa;
    y.t_cool_dc = p[!warm].tempDeciC;
    y.t_warm_dc = p[warm].tempDeciC;
  }
  // What the battery's sensors say together, in place of each gauge's own word.
  static void heat(PianoCpSys &y, const BatteryHeat &h)
  {
    y.no_temp = !h.valid;
    y.pack_temps_valid = h.valid;
    y.t_warm_dc = h.warm;
    y.t_cool_dc = h.cool;
    for (unsigned i = 0; i < 2; ++i) y.pack_dc[i] = h.pack[i];
  }
  uint32_t cycle = 0, link = 0;
  uint32_t pdo[7][3] = {};
  unsigned count = 0;
  int32_t busMv = 0, iclMa = -1, buckMa = -1;
  bool verified = false;
  bool ready = false;
  bool own = false;   // the rows are the source's own list, as UCSI gives it

  // W-525: a whole cycle found no list with the firmware and UCSI gave the source's own (ChargeContract.h, pdo_ask). Such a firmware's
  // PD state proves nothing either.
  static bool ownList(const PianoMca &m, const PianoChargeContract &c)
  {
    return piano_mca_has(&m, McaPdos) && !m.pdos && c.pdo_origin == PIANO_CONTRACT_PDO_UCSI && c.pdo_ask == PIANO_CONTRACT_ASK_YES;
  }

  // The firmware's side of a PD sink with these rows: its own PD state, or, beside the source's own list, that it still has none.
  bool sinkReady(const PianoMca &m) const
  {
    return own ? piano_mca_has(&m, McaPdos) && !m.pdos : piano_mca_has(&m, McaPdState) && m.value[McaPdState] == 2;
  }

  // c: where the source's own list would be (none: the firmware's list only)
  void capture(const PianoMca &m, uint64_t now, uint64_t attach, uint64_t busReadMs, const PianoChargeContract *c = nullptr)
  {
    // a contract that is being read again has no list for that time: the last one of this attachment stays
    const bool listed = c && ownList(m, *c) && piano_contract_held(c, now);
    own = listed || (c && own && ready && link == m.links && attachMs == attach && !c->valid && piano_mca_has(&m, McaPdos) && !m.pdos);
    cycle = m.cycles;
    link = m.links;
    attachMs = attach;
    sampledMs = now;
    busMs = piano_mca_has(&m, McaBusVoltage) ? busReadMs : 0;
    busMv = m.value[McaBusVoltage] / 1000;
    iclMa = piano_mca_has(&m, McaIcl) ? m.value[McaIcl] : -1;
    buckMa = piano_mca_has(&m, McaBusCurrent) ? m.value[McaBusCurrent] / 1000 : -1;
    verified = piano_mca_has(&m, McaPdVerified) && m.value[McaPdVerified] == 1;
    ready = sinkReady(m) && piano_mca_has(&m, McaPdos) && (own || m.pdos) && piano_mca_has(&m, McaVerify) && !m.value[McaVerify];
    if (own && !listed) return;
    const unsigned n = own ? c->pdos : m.pdos;
    count = ready && n <= 7 ? n : 0;
    for (unsigned i = 0; i < count; ++i) {
      if (own) piano_contract_source_row(c->source_pdo[i], pdo[i]);
      else for (unsigned j = 0; j < 3; ++j) pdo[i][j] = m.pdo[i][j];
    }
  }

  bool current(const PianoCpSys &sys, uint32_t links, uint64_t attach) const {return current(sys, links, attach, sys.now_ms);}

  // `now`: the caller's own clock. A write leaves right after a cycle ends, when the cycle is newer than the session's last pass.
  bool current(const PianoCpSys &sys, uint32_t links, uint64_t attach, uint64_t now) const
  {
    return (sys.attached || sys.physical_sink) && link == links && attachMs == attach && sampledMs &&
           now >= sampledMs && now - sampledMs <= kFreshMs;
  }

  // Bus voltage is the first read of a cycle. Require a whole cycle
  // newer than the attach/cleanup, including the idle and offer reads.
  bool standardCurrent(const PianoMca &m, const PianoChargeContract &c, uint64_t now,
                       uint64_t attach, uint64_t after, bool attached, bool busy, bool holding = false) const
  {
    return attached && !busy && ready && link == m.links && attachMs == attach &&
           busMs > attach && busMs > after && sampledMs >= busMs && now >= sampledMs && now - busMs <= kFreshMs &&
           piano_mca_has(&m, McaVerify) && !m.value[McaVerify] && sinkReady(m) &&
           !c.connector_event && c.connected && c.sink && c.pd &&
           (holding ? piano_contract_status_held(&c, now) : piano_contract_status_fresh(&c, now));
  }

  // W-525: the buck's proof for a source's own list (ownList): three users' reports stood at 5 V for good without it. The validated UCSI
  // contract proves the PD session, and the same whole cycle an idle VERIFY_PROCESS and an empty list. It stands as soon as that contract
  // does; the pump's (standardCurrent) from the next whole cycle on, whose capture has the rows.
  bool ownListCurrent(const PianoMca &m, const PianoChargeContract &c, uint64_t now,
                      uint64_t attach, uint64_t after, bool attached, bool busy, bool holding = false) const
  {
    return attached && !busy && link == m.links && attachMs == attach &&
           busMs > attach && busMs > after && sampledMs >= busMs && now >= sampledMs && now - busMs <= kFreshMs &&
           piano_mca_has(&m, McaVerify) && !m.value[McaVerify] && ownList(m, c) &&
           !c.connector_event && c.connected && c.sink && c.pd &&
           (holding ? piano_contract_held(&c, now) : piano_contract_fresh(&c, now));
  }

  // VERIFY_PROCESS: idle, busy (an exchange of the firmware's own), or not read (neither).
  static void verifyState(PianoCpSys &sys, const PianoMca &m)
  {
    const bool read = piano_mca_has(&m, McaVerify) != 0;
    sys.verify_idle = read && !m.value[McaVerify];
    sys.verify_busy = read && m.value[McaVerify];
  }

  // Which term of standardCurrent (holding) does not stand, for the log.
  const char *missing(const PianoMca &m, const PianoChargeContract &c, uint64_t now) const
  {
    return !piano_mca_has(&m, McaVerify) ? "VERIFY_PROCESS not read" : m.value[McaVerify] ? "VERIFY_PROCESS set" :
           c.connector_event ? "a connector event" : !piano_contract_status_held(&c, now) ? "no current UCSI status" :
           !(c.connected && c.sink && c.pd) ? "the UCSI status is no PD sink" :
           own && !sinkReady(m) ? "the firmware's own list came, or was not read" :
           !own && !piano_mca_has(&m, McaPdState) ? "the PD state not read" : !sinkReady(m) ? "the PD state is not ready" :
           !ready ? "the last cycle was not complete" : !busMs ? "the bus not read" :
           now - busMs > kFreshMs ? "the bus reading is old" : "the attachment's own proof";
  }

  static bool offersPps(const PianoMca &m, const PianoChargeContract &c)
  {
    const bool ucsi = ownList(m, c);
    for (unsigned i = 0; piano_mca_has(&m, McaPdos) && i < (ucsi ? c.pdos : m.pdos) && i < 7; ++i) {
      uint32_t row[3] = {m.pdo[i][0], m.pdo[i][1], m.pdo[i][2]};
      if (ucsi) piano_contract_source_row(c.source_pdo[i], row);
      if (row[0] < row[1] && row[2] >= PIANO_CPS_APDO_MIN_MA) return true;
    }
    return false;
  }

  bool covers(uint32_t mv, uint32_t ma) const
  {
    for (unsigned i = 0; i < count; ++i)
      if (pdo[i][0] < pdo[i][1] && mv >= pdo[i][0] && mv <= pdo[i][1] && ma <= pdo[i][2]) return true;
    return false;
  }

  // authFinished: this attachment's authentication, passed or failed (CN Q64-68 limits third-party PPS)
  void fill(PianoCpSys &sys, const PianoChargeContract &contract, const PianoCpState &state,
            bool authFinished, bool observationCurrent, bool from9 = false) const
  {
    if (!observationCurrent || !ready) return;
    const bool blocked = contract.notify_pending || contract.connector_event ||
                         !piano_contract_status_fresh(&contract, sys.now_ms);
    const bool sink = contract.status_valid && contract.connected && contract.sink && contract.pd;
    const bool unmapped = piano_contract_unmapped_object(&contract) != 0;
    const bool freshBus = busMs && sys.now_ms >= busMs && sys.now_ms - busMs <= kFreshMs;
    const bool entering = !state.mca_authority;
    const bool mapped = sys.contract_valid;
    if (entering && (blocked || !sink || (!mapped && !(authFinished && unmapped)) || !freshBus ||
        (from9 ? (!mapped || busMv < 8000 || busMv > 9600) : (busMv < 4500 || busMv >= 6000)))) return;
    if (!entering && !blocked && !sink) return;

    const uint32_t start = piano_cp_start_mv(sys.vbat_max_mv);
    const uint32_t low = state.req_word && !entering ? state.req_mv : start;
    const uint32_t floor = PIANO_CPS_APDO_MIN_MA;
    const uint32_t high = low;
    const uint32_t minMa = state.req_word && !entering && state.req_ma > floor ? state.req_ma : floor;
    if (!low || high > PIANO_CPS_REQ_MAX_MV) return;
    bool ranges = false;
    for (unsigned i = 0; i < count; ++i) {
      const uint32_t lo = pdo[i][0], hi = pdo[i][1];
      ranges |= lo < hi;
      const uint32_t cap = authFinished && verified && !sys.pd_auth_failed && !sys.pd_auth_unavailable ?
                           PIANO_CP_BUDGET_VERIFIED_MA : PIANO_CP_THIRD_IBUS_MA;
      const uint32_t ma = pdo[i][2] < cap ? pdo[i][2] : cap;
      const uint32_t capped = hi < PIANO_CPS_REQ_MAX_MV ? hi : PIANO_CPS_REQ_MAX_MV;
      if (lo < 3300 || lo >= hi || hi > 21000 || lo > low || capped < high || ma < minMa ||
          ma > PIANO_CP_BUDGET_VERIFIED_MA) continue;
      if (sys.mca_ready && (ma < sys.apdo_ma || (ma == sys.apdo_ma && capped <= sys.apdo_max_mv))) continue;
      sys.mca_ready = 1;
      sys.src_kind = PIANO_CPS_SRC_PPS;
      sys.apdo_min_mv = lo;
      sys.apdo_max_mv = capped;
      sys.apdo_ma = ma;
    }
    // A row with less current was left out above. It counts once the voltage has to go over the end of the one in use.
    for (unsigned i = 0; sys.mca_ready && !entering && i < count; ++i) {
      const uint32_t capped = pdo[i][1] < PIANO_CPS_REQ_MAX_MV ? pdo[i][1] : PIANO_CPS_REQ_MAX_MV;
      if (pdo[i][0] < 3300 || pdo[i][0] > low || pdo[i][1] > 21000 || capped <= sys.apdo_max_mv || pdo[i][2] < floor ||
          pdo[i][2] >= sys.apdo_ma || pdo[i][2] <= sys.apdo_over_ma) continue;
      sys.apdo_over_mv = capped;
      sys.apdo_over_ma = pdo[i][2];
    }
    sys.mca_entry = entering && sys.mca_ready;
    // Ordinary PD only: a verified adapter's ranges come into the list after its authentication.
    sys.pps_unfit = entering && ranges && !sys.mca_ready && (sys.pd_auth_failed || sys.pd_auth_unavailable);
    sys.mca_blocked = blocked;
    sys.bus_valid = freshBus;
    sys.vbus_mv = busMv;
    sys.pps_bus_ms = freshBus ? busMs : 0;
  }
};

// An ACK is specific to one transmitted write. Even an identical renewal word
// needs a new sequence and a completed readback cycle.
struct CpMcaPpsAck {
  uint32_t link = 0, attach = 0, sequence = 0, cycle = 0, word = 0;
  uint64_t atMs = 0;
  uint32_t lastLink = 0, lastAttach = 0, lastCycle = 0, lastWord = 0;
  uint64_t lastAtMs = 0;

  void queued(uint32_t links, uint32_t attachment, uint32_t value)
  {
    const bool keepLast = lastAtMs && lastLink == links && lastAttach == attachment;
    const uint32_t ll = keepLast ? lastLink : 0, la = keepLast ? lastAttach : 0,
                   lc = keepLast ? lastCycle : 0, lw = keepLast ? lastWord : 0;
    const uint64_t lt = keepLast ? lastAtMs : 0;
    *this = {};
    link = links;
    attach = attachment;
    word = value;
    lastLink = ll;
    lastAttach = la;
    lastCycle = lc;
    lastWord = lw;
    lastAtMs = lt;
  }

  bool matches(const PianoMca &m) const
  {
    return sequence && sequence == m.seq && link == m.links &&
           m.last_property == PIANO_MCA_PPS && m.last_value == word;
  }

  void acknowledge(const PianoMca &m, uint64_t now)
  {
    if (!matches(m) || m.last_result) return;
    cycle = m.cycles;
    atMs = now;
    lastLink = link;
    lastAttach = attach;
    lastCycle = cycle;
    lastWord = word;
    lastAtMs = now;
  }

  void fill(PianoCpSys &sys, const CpMcaObservation &observation, uint32_t attachment) const
  {
    sys.pps_taken_word = 0;
    sys.pps_ack_ms = 0;
    if (atMs && observation.link == link && attachment == attach && observation.cycle != cycle &&
        observation.busMs >= atMs) {
      sys.pps_taken_word = word;
      sys.pps_ack_ms = atMs;
      return;
    }
    if (lastAtMs && observation.link == lastLink && attachment == lastAttach && observation.cycle != lastCycle &&
        observation.busMs >= lastAtMs) {
      sys.pps_taken_word = lastWord;
      sys.pps_ack_ms = lastAtMs;
    }
  }
};

// A delayed write must still fit the source class at transmission.
struct CpWordVerdict {
  uint32_t word = 0;        // the word to queue: the input or the third-party clamp
  bool send = false;
  bool clamped = false;
  char why[80] = {};        // a drop's false term: "held", "safe(...)" (the false sub-terms), "mcaSafe"; empty when sent
};

inline CpWordVerdict cp_word_gate(uint32_t value, uint32_t /*reqMa*/, bool held, bool running,
                                  bool adminStop, bool pause, bool safetyStop, bool healthHold, bool alerts, bool handover,
                                  bool shutdown, bool busOk, bool chgEn, bool lpdOk, bool mippsQuiet, bool mcaSafe,
                                  bool verified)
{
  CpWordVerdict v;
  v.word = value;
  auto put = [&v](const char *s) {
    unsigned n = 0;
    while (v.why[n]) ++n;
    if (n && n + 1 < sizeof v.why) v.why[n++] = ',';
    while (*s && n + 1 < sizeof v.why) v.why[n++] = *s++;
    v.why[n] = 0;
  };
  if (!held) {
    put("held");
    return v;
  }
  const struct { bool ok; const char *name; } safeTerms[] = {
    {running, "running"}, {!adminStop, "admin-stop"}, {!pause, "pause"}, {!safetyStop, "safety-stop"},
    {!healthHold, "health-hold"}, {!alerts, "alerts"}, {!handover, "handover"}, {!shutdown, "shutdown"},
    {busOk, "bus>=4v"}, {chgEn, "charge-enable"}, {lpdOk, "lpd"}, {mippsQuiet, "mipps-quiet"},
  };
  for (const auto &t : safeTerms)
    if (!t.ok) put(t.name);
  if (v.why[0]) {   // safe=0: the false sub-terms, wrapped as safe(...)
    char inner[sizeof v.why] = {};
    for (unsigned i = 0; i < sizeof inner && v.why[i]; ++i) inner[i] = v.why[i];
    unsigned n = 0;
    v.why[n++] = 's'; v.why[n++] = 'a'; v.why[n++] = 'f'; v.why[n++] = 'e'; v.why[n++] = '(';
    for (unsigned i = 0; inner[i] && n + 1 < sizeof v.why; ++i) v.why[n++] = inner[i];
    if (n + 1 < sizeof v.why) v.why[n++] = ')';
    v.why[n] = 0;
    return v;
  }
  if (!mcaSafe) {
    put("mcaSafe");
    return v;
  }
  if (!verified && (value & 0xffffu) * 50u > PIANO_CP_THIRD_IBUS_MA) {
    v.word = (value & 0xffff0000u) | (PIANO_CP_THIRD_IBUS_MA / 50u);
    v.send = true;
    v.clamped = true;
    return v;
  }
  v.send = true;
  return v;
}

// chgalign B2 (2026-12-01, round 3 item 2): the verified budget above the 5000 mA standard exists only on a PD_VERIFIED
// re-read from the firmware COMPLETED AFTER this session's start. The start (EV_START) re-arms the codec list and with it
// invalidates the cache the pre-start reads had filled; the observation (the last completed cycle) counts only once its
// sample is newer than the start, and only while it stays current on this attachment/service (8 s). Ubuntu re-reads
// PD_VERIFIED before every budget above 5 A (xiaomi_mca.c:4509-4528); a re-read that answers 0 ends the session
// (stop_reason's auth-lost), one that goes absent just drops the budget back and the renewal steps the word to 5000 mA.
inline bool cp_post_start_verified(uint64_t startMs, const CpMcaObservation &o, const PianoCpSys &sys, uint32_t links,
                                   uint64_t attach)
{
  return startMs && o.sampledMs > startMs && o.verified && o.current(sys, links, attach);
}

}  // namespace pianopower
#endif
