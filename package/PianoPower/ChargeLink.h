// SPDX-License-Identifier: BSD-2-Clause-Patent
// ChargePolicy (ChargePolicy.h) wired to PianoMca's codec: what PianoPower does at level 2 with piano-power-policy=1
// (docs/drivers/charging-policy.md §8). Portable, header only, no I/O: the owner hands in what it read besides the codec (the
// charger_pd state, the two packs, the Type-C block, PianoThermal's board temperatures, the wake count) and acts on the outcome
// (relink the codec, set the charging-hold assertion, log). Host-tested with the DSP model of tests/power_host.cpp.
//
//   - Gates: nothing is decided until msm/adsp/charger_pd reports up and the codec's board configuration of this link is through
//     (taken, or given up after five cycles), so the stock board configuration always precedes the first policy write.
//   - Cadence: one decision per finished codec cycle (5 s, and the cycles a notification or a write's read-back start); while a sleep
//     or a shutdown is handed over, also one per write answer, until the plan says ready.
//   - Writes: in the plan's order through piano_mca_queue, whose allowlist (piano_mca_write_allowed_for) is the codec's, not the
//     policy's: a write it refuses is answered to the policy as refused (three refusals: given up until the next attach). Every
//     answer, a timeout's included, goes back through piano_charge_ack(), and so does a late answer to a write the owner's timer had
//     given up on (McaLateWritten: the owner calls answered() for it too). The codec's input limit bound follows the policy's
//     (piano_mca_allow_icl(piano_charge_icl_max)): above 1600 mA only for the stepped Type-C current (charging-policy.md §15); its
//     0x2003 = 0 only with battery health or the charging restart on (charging-policy.md §17).
//   - Read-back: the input limit, the enable bit and the bus voltage request are compared with the first cycle read after they were
//     taken (the policy itself writes a limit again after two disagreeing read-backs); the charge current has none (0x2005 reads 0).
//   - Resync (a wake, Ubuntu #18): the plan's writes are not queued; the owner relinks the codec (board configuration, port enable,
//     UCSI read, everything read again) and the new generation sends everything again.
#ifndef PIANO_POWER_CHARGE_LINK_H
#define PIANO_POWER_CHARGE_LINK_H
#include <stdint.h>
#include "Gauge.h"
#include "BatteryHeat.h"
#include "ChargerPmic.h"
#include "PianoBoardTemps.h"
#include "ChargePolicy.h"
#include "PianoMca.h"
#include "ChargeContract.h"
#include "ChargeSource.h"

namespace pianopower {

struct LinkOptions {
  bool strictContract = false;     // production contract-bounded buck session
  bool sourceMax = false;          // source-side AICL and battery-side FCC for the native policy
  bool writes = true;              // piano-power-write
  unsigned hv = 0;                 // piano-power-hv: 0, 1 fixed 9 V PDO, 2 also a PPS APDO
  bool qc3 = false;                // piano-power-b4pd: HVDCP3 9 V request (0x2011)
  bool rp = false;                 // piano-power-rp: the Type-C Rp current as the 5 V limit of a source without PD
  bool ramp = true;                // piano-power-ramp: AICL with a stepped fallback in the native policy (docs §28)
  unsigned rpMax = 0;              // piano-power-rp-max: the stepped limit's ceiling, mA (0: the 1600 mA cap; at most 3000)
  bool health = false;             // piano-power-health: stop at stopPct, resume at resumePct
  unsigned stopPct = 80, resumePct = 75;
  bool kick = true;                // piano-power-kick: the charging restart (ChargePolicy cfg.kick, charging-policy.md §17)
  // charge/pd1 (charging-policy.md §21), strict session only, each off by default:
  bool hvOrder = false;            // piano-power-hv-order: the other 9 V object when the mode's own is missing (cfg.hv_order)
  bool hvCaps = false;             // piano-power-hv-caps: the stock 9 V rows at a validated 9 V contract (cfg.hv_caps)
  bool qc = false;                 // piano-power-qc: QC2/QC3 9 V through 0x2011 (cfg.qc)
  bool fvHot = false;              // piano-power-fv-hot: 4060 mV from 48 degC and the warm hold (cfg.fv_hot)
  bool pump = false;               // the SC8541 answered: the pump session may own the source (cfg.pump)
  bool mippsRequired = false;      // native MiPPS policy requires adapter proof before elevated PD
  bool ownBus = false;             // piano-power-own-bus: our own VBUS (a USB device on the port) is no source (cfg.own_bus)
  bool stockTable = false;         // piano-power-stock-table: v1.6.5's stock tables (cfg.stock_table): the FLOAT 5 V row 1000 mA,
                                   // the JEITA FCC rows, the hot/cold stops without the health mode, the cold float 4500 mV
  bool hvParity = false;           // piano-power-hv-parity: the non-strict fixed 9 V asks on the first qualifying pass
                                   // (cfg.hv_parity), without the 15 s attach wait
  bool awake = false;              // piano-power-awake: the charging hold is attach-based (cfg.awake), any charger but SDP/CDP
};

// What the owner knows besides the codec, for one decision.
struct LinkView {
  const PianoChargeContract *contract = nullptr;
  bool safetyFresh = false, cpOff = false;   // the pump's control byte: read lately, and off
  bool dtpt = false;                          // a confirmed pack alarm
  uint64_t nowMs = 0;
  bool chargerPdUp = false;                   // msm/adsp/charger_pd reports up (PianoQrtr.c's servreg listener)
  uint64_t chargerPdUpMs = 0;                 // when it was seen coming up (nowMs's clock; each up again moves it)
  const GaugeReading *packs = nullptr;        // the two packs' last reading, or none
  bool packsFresh = false;                    // that reading is recent enough to decide with
  uint64_t packsMs = 0;                       // when it was taken (nowMs's clock; 0: not known)
  const BatteryHeat *heat = nullptr;          // the battery's temperature from all its sensors (none: the packs' reading as it is)
  const PortState *port = nullptr;            // the charger PMIC's Type-C block, or not readable
  const piano_board_temps *board = nullptr;   // PianoThermal's last round, or PianoThermal not there
  const piano_skin_temps *skin = nullptr;     // virtual skin reading for the PPS buck
  uint32_t wakes = 0;                         // system wakes so far
  bool willSleep = false, shutdown = false;   // a handover is asked for
  bool mippsBusy = false;                     // MiPPS runs or owes its 0x21002 = 0: no voltage step (an authentication)
  bool cpFirst = false;                       // charge/mipps2: the pump starts from this 5 V (no 9 V request now)
  bool cpReserve = false;                     // a pump retry is due: the firmware list's 9 V goes back to 5 V for it
  bool mippsFailed = false;                   // ordinary PD after an unavailable or cleared failed exchange
  bool mippsPending = false;                  // MiPPS may run or has not finished (diagnostic status)
  bool mippsCurrent = false;                  // this attachment completed the 5 V exchange and cleanup
  bool cpBuckOwned = false;
  uint16_t cpBuckIclMa = 0, cpBuckFccMa = 0;    // PIANO_CP_REQ_BUCK, while the pump session owns voltage
  uint16_t cpBuckFvMv = 0;                      // ... and the float for that share (0: the policy's own)
  bool displayDark = false;                   // the display is known to be dark (stock's skin rows have a column for it)
};

struct LinkReadback {
  uint32_t property = 0, written = 0;
  int32_t read = 0;
  bool readable = false, agrees = false;
};

// What one step did.
struct LinkOutcome {
  bool decided = false;
  bool resync = false;            // relink the codec now
  bool waitingPd = false;         // not deciding: charger_pd is not up (once per wait)
  bool waitingBoard = false;      // not deciding: the board configuration is not through (once per link)
  bool planChanged = false;       // the class, a limit, the voltage, charging or the hold differ from the last one reported
  bool handoverReady = false;     // willSleep / shutdown: nothing is left to hand over
  uint32_t events = 0;            // PIANO_CHG_EV_*
  unsigned queued = 0, refused = 0, full = 0;
  uint32_t refusedProperty = 0, refusedValue = 0;
  LinkReadback readback[3];       // the input limit, the enable bit, the bus voltage request
  unsigned readbacks = 0;
};

inline int32_t milliToDeci(int32_t mc) { return mc >= 0 ? mc / 100 : -((-mc + 99) / 100); }

// The bus is our own boost's (usb-host.md section 6.4, Q17): a USB device on the port and the DSP's firmware sourcing VBUS for it.
// Prefer a physical role observation to the asynchronous UCSI snapshot. Rd
// retires the sink policy even before a power-role change notification arrives.
inline bool ownBus(const PianoChargeContract *c, const PortState *p, uint64_t nowMs)
{
  if (p && p->ok) {
    if (p->sourceSeen) return false;
    if (p->sinkSeen) return true;
  }
  if (c && piano_contract_status_fresh(c, nowMs)) return c->connected && !c->sink;
  return false;
}

// PM publishes a single request word. Each real transition advances it; bit 0 is OFF, the rest count wakes.
// The worker owns the handover, including its deadline and ACK, for the request it last observed.
class SleepHandover {
 public:
  bool request(bool off)
  {
    const uint32_t current = snapshot();
    if (off == bool(current & 1u)) return false;
    __atomic_store_n(&requested_, current + 1u, __ATOMIC_RELEASE);
    return true;
  }
  uint32_t snapshot() const { return __atomic_load_n(&requested_, __ATOMIC_ACQUIRE); }
  bool pending() const { return snapshot() != current_; }
  bool active() const { return (current_ & 1u) != 0; }
  bool acked() const { return acked_; }
  uint64_t deadline() const { return deadline_; }

  bool update(uint32_t request, uint64_t now)
  {
    if (request == current_) return false;
    current_ = request;
    acked_ = false;
    deadline_ = active() ? now + 2000 : 0;
    return true;
  }

  bool takeAck(bool ready, uint64_t now)
  {
    if (!active() || acked_ || (!ready && now < deadline_) || pending()) return false;
    acked_ = true;
    return true;
  }

 private:
  uint32_t requested_ = 0;    // only serialized setPowerState callbacks write this
  uint32_t current_ = 0;
  bool acked_ = false;
  uint64_t deadline_ = 0;
};

// The contract's "the gauges' I2C idle" (docs/power.md 4): from the sleep handover's acknowledgement to the wake no report runs (the
// gauges' bit-banged I2C, the Type-C block and the RTC over SPMI), so the freeze cuts none of them in the middle; the report that
// fell due meanwhile runs right after the wake. The codec's DSP traffic is not paused (the DSP stays as it is). update() once per
// pass of the owner's loop: +1 when the reports stop, -1 when they run again, 0 otherwise.
struct SleepReports {
  bool quiet = false;
  int update(bool policyOn, bool handover, bool acknowledged)
  {
    const bool q = policyOn && handover && acknowledged;
    if (q == quiet) return 0;
    quiet = q;
    return q ? 1 : -1;
  }

  bool chargerWatchRuns(bool located) const { return located && !quiet; }

  uint64_t chargerWatchDeadline(bool located, uint64_t watchDue, uint64_t recoveryDue) const
  {
    if (!chargerWatchRuns(located)) return 0;
    return recoveryDue && (!watchDue || recoveryDue < watchDue) ? recoveryDue : watchDue;
  }
};

// W-033 A5 (analysis 2026-12-23): the gauge sample cadence on the policy worker. The reference refreshes its gauge cache when
// older than 5 s and notifies on change (bq27xxx_battery.c:2149-2150, 1952-1956); ours sampled the packs only in the 30 s report,
// so the pack-derived fields macOS shows (IsCharging, SOC, current, voltage, temperature, time) lagged up to 30 s behind a plug
// or a charge start/stop. The worker asks due() on its own passes (its existing tick: 200 ms lit, 1 s dark; no deadline of its
// own, so no wakeup is added) and takes one sample per kIntervalMs. Every sample the thread takes (the report, a fix judge, this
// cadence) records sampled(now), so two never run back to back. While the reports are paused for a system sleep
// (SleepReports::quiet) nothing is due: no gauge I2C between the handover's acknowledgement and the wake; the first pass after
// the wake samples at once if the 5 s has passed. A sample only refreshes the packs; publication stays with the policy's
// decisions (publishBattery) and the report stays at piano-power-period.
struct GaugeCadence {
  static constexpr uint64_t kIntervalMs = 5000;
  uint64_t nextMs = 0;   // earliest next sample; 0 at start (the first pass samples) and set by sampled()
  // running: gauges on, policy on, the worker not ended; quiet: the sleep pause (SleepReports::quiet)
  bool due(uint64_t now, bool running, bool quiet) const { return running && !quiet && now >= nextMs; }
  void sampled(uint64_t now) { nextMs = now + kIntervalMs; }
};

class ChargeLink {
 public:
  PianoChargeConfig cfg{};
  PianoChargeState st{};
  PianoChargePlan plan{};
  PianoChargeInput in{};
  uint32_t decisions = 0, queuedTotal = 0, refusedTotal = 0, answers = 0, resyncs = 0;
  bool hold = false;              // the charging-hold assertion's level
  bool healthRefused = false;     // the thresholds were refused: battery health stays off

  // After piano_mca_init (and the allow_* calls): the policy's configuration, and the codec told to leave its built-in policy out.
  void configure(PianoMca &m, const LinkOptions &o)
  {
    piano_charge_config_default(&cfg);
    cfg.strict_contract = o.strictContract ? 1 : 0;
    cfg.source_max = o.strictContract && o.sourceMax;
    cfg.writes = o.writes && m.policy ? 1 : 0;
    cfg.hv = uint8_t(o.hv <= 2 ? o.hv : 0);
    cfg.qc3 = o.qc3 ? 1 : 0;
    cfg.rp = o.rp ? 1 : 0;
    cfg.ramp = o.rp && o.ramp ? 1 : 0;
    cfg.rp_cap_ma = uint16_t(cfg.ramp && o.rpMax ? (o.rpMax > PIANO_CHG_RP_ABS_MAX ? PIANO_CHG_RP_ABS_MAX : o.rpMax) : 0);
    cfg.kick = o.kick ? 1 : 0;
    cfg.hv_order = o.strictContract && o.hvOrder ? 1 : 0;
    cfg.hv_caps = o.strictContract && o.hvCaps ? 1 : 0;
    cfg.qc = o.strictContract && o.qc ? 1 : 0;
    cfg.fv_hot = o.strictContract && o.fvHot ? 1 : 0;
    cfg.own_bus = o.ownBus ? 1 : 0;
    cfg.stock_table = o.stockTable ? 1 : 0;
    cfg.hv_parity = o.hvParity ? 1 : 0;
    cfg.awake = o.awake ? 1 : 0;
    cfg.pump = o.strictContract && o.pump;
    cfg.full_charge = cfg.pump;  // allow the FFC session, subject to the independent health hold
    cfg.mipps_required = o.strictContract && o.mippsRequired;
    healthRefused = o.health && piano_charge_config_limit(&cfg, 1, o.stopPct, o.resumePct) != 0;
    piano_charge_init(&st);
    // 0x2003 = 0 through the codec for battery health's stop, the charging restart's, and the charge pause's
    piano_mca_use_external_policy(&m, cfg.strict_contract || cfg.limit || cfg.kick || cfg.pause, ppsEnabled(),
                                  cfg.qc3 || cfg.qc);
    piano_mca_allow_icl(&m, piano_charge_icl_max(&cfg));   // the codec's bound follows the policy's (1600 unless stepped higher)
    // charge/pd1: the charge current up to the stock 9 V rows (3500) and the warm float (0x2007 = 4400 / 4060) only with their options
    piano_mca_allow_fast(&m, cfg.hv_caps, cfg.fv_hot || cfg.hv_caps || cfg.stock_table);
    m.fv_cold = m.policy && m.external && cfg.stock_table;
    m.pump = cfg.pump;
    m.pd_mipps = cfg.mipps_required;
    syncPpsOption(m);
  }

  void syncPpsOption(PianoMca &m) const
  {
    m.pps_allowed = m.policy && ppsEnabled();
    m.pd_buck = piano_charge_pd_buck(&cfg) != 0;
    m.source_aicl = piano_charge_source_aicl(&cfg) != 0;
    piano_mca_allow_icl(&m, piano_charge_icl_max(&cfg));
  }

  // The charger thermistor's reading was taken while charger_pd was up (at or after it came up this time).
  static bool chargerReadingCounts(const LinkView &v)
  {
    if (!v.chargerPdUp || !v.board) return false;
    const uint64_t age = v.board->age_ms[PIANO_BOARD_TEMP_CHARGER];
    return age <= v.nowMs && v.nowMs - age >= v.chargerPdUpMs;
  }

  // UCSI's source list as this decision's 0x21011 triplets, each at its wire position (an object of another kind stays an empty
  // slot).
  static void sourceList(PianoChargeInput &x, const PianoChargeContract &c)
  {
    x.pdos = c.pdos < 7 ? c.pdos : 7;
    for (unsigned i = 0; i < x.pdos; ++i) piano_contract_source_row(c.source_pdo[i], x.pdo[i]);
  }

  // W-525: a voltage asked by PPS out of UCSI's list is given back by PPS, for the firmware has no such list and refuses 0x21018
  // (piano_mca_5v_as_pps). The source's range that holds 5 V is kept while its contract is read again; 0: 0x21018, as for every other source.
  uint32_t withdrawWord(const PianoMca &m)
  {
    if (!st.attached || m.pdos) pps5_ = 0;
    else if ((in.valid & PIANO_CHG_IN_PDOS) && (in.valid & PIANO_CHG_IN_PDO_UCSI) && in.pdos) {
      uint32_t ma = 0;
      for (unsigned i = 0; i < in.pdos && i < 7; ++i)
        if (in.pdo[i][0] < in.pdo[i][1] && in.pdo[i][0] <= 5000 && in.pdo[i][1] >= 5000 && in.pdo[i][2] > ma) ma = in.pdo[i][2];
      pps5_ = ma ? piano_charge_pps_word(5000, ma < PIANO_CHG_PD_REQUEST_MAX_MA ? ma : PIANO_CHG_PD_REQUEST_MAX_MA) : 0;
    }
    return st.hv_pps || st.volt_set_prop == PIANO_CHG_PPS ? pps5_ : 0;
  }

  // The live source lists an object above 5 V: in the firmware's list, or in UCSI's own while the firmware's was read and is empty
  // (fill's ownList). The policy's input holds the same only from the next decision on.
  static bool listsAbove5(const PianoMca &m, const PianoChargeContract &c)
  {
    if (!piano_mca_has(&m, McaPdos)) return false;
    for (unsigned i = 0; i < m.pdos && i < 7; ++i) if (m.pdo[i][1] > 5000) return true;
    if (m.pdos || !c.valid || c.pdo_origin != PIANO_CONTRACT_PDO_UCSI || !c.pdo_ask) return false;
    for (unsigned i = 0; i < c.pdos && i < 7; ++i) {
      const uint32_t raw = c.source_pdo[i];
      if (!(raw >> 30) ? ((raw >> 10) & 1023) * 50 > 5000 : (raw >> 28) == 12 && ((raw >> 17) & 255) * 100 > 5000) return true;
    }
    return false;
  }

  static void fill(PianoChargeInput &x, const PianoMca &m, const LinkView &v, bool ownBusGuard = false,
                   bool limitPpsRange = false)
  {
    x = PianoChargeInput();
    x.now_ms = v.nowMs;
    x.generation = m.links;
    x.wakes = v.wakes;
    x.sleep = v.willSleep ? PIANO_CHG_WILL_SLEEP : PIANO_CHG_AWAKE;
    auto has = [&](int f) { return piano_mca_has(&m, f) != 0; };
    if (has(McaBusVoltage)) {x.valid |= PIANO_CHG_IN_BUS; x.bus_mv = m.value[McaBusVoltage] / 1000;}
    if (has(McaBusCurrent)) {x.valid |= PIANO_CHG_IN_IBUS; x.ibus_ma = m.value[McaBusCurrent] / 1000;}
    if (has(McaType)) {x.valid |= PIANO_CHG_IN_TYPE; x.type = m.value[McaType];}
    if (has(McaIcl)) {x.valid |= PIANO_CHG_IN_ICL; x.icl_ma = m.value[McaIcl];}
    if (has(McaChargeEnable)) {x.valid |= PIANO_CHG_IN_ENABLE; x.enable = m.value[McaChargeEnable];}
    if (has(McaTermVolt)) {x.valid |= PIANO_CHG_IN_FV; x.fv_raw = m.value[McaTermVolt];}
    if (has(McaVerify)) {x.valid |= PIANO_CHG_IN_VERIFY; x.verify = m.value[McaVerify];}
    if (v.mippsBusy) {x.valid |= PIANO_CHG_IN_VERIFY; x.verify = 1;}
    if (pdAuthenticated(m, v.mippsCurrent && !v.mippsBusy)) x.valid |= PIANO_CHG_IN_PD_AUTH;
    if (v.mippsFailed && !v.mippsBusy && has(McaVerify) && !m.value[McaVerify]) x.valid |= PIANO_CHG_IN_PD_STANDARD;
    x.mipps_pending = (v.mippsPending || v.mippsBusy) ? 1 : 0;
    x.cp_first = v.cpFirst ? 1 : 0;
    x.cp_reserve = v.cpReserve ? 1 : 0;
    x.cp_buck_owned = v.cpBuckOwned;
    x.cp_buck_icl_ma = v.cpBuckIclMa;
    x.cp_buck_fv_mv = v.cpBuckFvMv;
    x.usb_online = piano_mca_usb_online(&m);
    x.input_suspended = has(McaInputSuspend) && m.value[McaInputSuspend] != 0;
    if (has(McaStatus)) {x.valid |= PIANO_CHG_IN_STATUS; x.chgr_status = m.value[McaStatus];}
    if (has(McaAiclEnable)) {x.valid |= PIANO_CHG_IN_HW_AICL; x.hw_aicl = m.value[McaAiclEnable];}
    x.cp_buck_fcc_ma = v.cpBuckFccMa;
    if (v.heat) {
      const HeatTrack &fw = v.heat->at[kHeatFirmware];
      if (fw.why == HeatWhy::counts) {x.valid |= PIANO_CHG_IN_TBAT; x.tbat_c = fw.hot / 10;}
    } else if (has(McaTbat)) {x.valid |= PIANO_CHG_IN_TBAT; x.tbat_c = m.value[McaTbat];}
    if (has(McaAiclStatus)) {x.valid |= PIANO_CHG_IN_AICL; x.aicl_ma = m.value[McaAiclStatus];}
    if (has(McaPdos)) {
      x.valid |= PIANO_CHG_IN_PDOS;
      x.pdos = m.pdos < 7 ? m.pdos : 7;
      for (unsigned i = 0; i < x.pdos; ++i)
        for (unsigned k = 0; k < 3; ++k) x.pdo[i][k] = m.pdo[i][k];
    }
    // Charge round 3 (2026-12-13): the snapshot of this decision is the last validated one, also while a notification's CCI
    // read is in flight (piano_contract_held, ChargeContract.h: the PPM notifies once per command of our own 5 s status poll).
    // A notification is the policy's business only once it has outlived that grace unresolved. Captured on the tablet: every
    // poll took the contract away for four 8 ms windows, the decision in each planned the Type-C class ("DCP/QC", 1500 mA)
    // against the contract's 500 mA barrier, and the power source's adapter went "Rp" and "PD contract" in turn.
    // The PMIC's own Type-C reading is an observation too: when it sees no source on the port (a detach, or our own boost
    // sourcing it) the snapshot is not held across a notification; the strict form decides, as before.
    const bool noSource = v.port && v.port->ok && !v.port->sourceSeen;
    const bool held = v.contract && (noSource ? piano_contract_status_fresh(v.contract, v.nowMs)
                                              : piano_contract_status_held(v.contract, v.nowMs));
    // W-432: the firmware's list was read and is empty, and UCSI gave the source's own (ChargeContract.h, pdo_ask). It stands in for
    // 0x21011 in this decision, by wire position: the 5 V row, a PPS contract at 5 V and the 9 V request all look their object up here.
    const bool ownList = held && v.contract->valid && v.contract->pdo_origin == PIANO_CONTRACT_PDO_UCSI && v.contract->pdo_ask &&
                         has(McaPdos) && !x.pdos;
    if (ownList) sourceList(x, *v.contract);
    if (held && (x.valid & PIANO_CHG_IN_TYPE)) x.type = sourceType(x.type, peripheralPartner(*v.contract));
    if (v.contract) {
      x.contract_notify_pending = v.contract->notify_pending && !held;
      x.contract_notify_ms = v.contract->notify_ms;
    }
    // cfg.qc's evidence that the partner is no PD source: a fresh status of a connected sink in a non-PD operation mode
    if (held && v.contract->connected && v.contract->sink && !v.contract->pd)
      x.valid |= PIANO_CHG_IN_NONPD;
    // UCSI's connector partner type: 2 a UFP, 4 a powered cable and a UFP.
    if (held && v.contract->connected && ((v.contract->status_flags >> 29) == 2 || (v.contract->status_flags >> 29) == 4))
      x.valid |= PIANO_CHG_IN_PERIPHERAL;
    // charge/mipps2: a fresh PD sink status whose RDO does not decode against the firmware's list (a verified MiPPS adapter's vendor
    // object). 0x21011 is the firmware's own list, not the source's objects by position: cp-first2 had RDO object 7 with a 4-entry
    // list whose first slot was no 5000/5000 object, cp-first1 object 7 with 2 entries. So no position test here: any RDO object
    // 1-7 with this cycle's list read. Ubuntu's 5 V PD input (xiaomi_mca_5v_input, xiaomi_mca_pd_5v_ma) never looks at the RDO; the
    // buck policy gives the class's 5 V row from a 5000/5000 entry at any slot (else 500 mA).
    if (held && v.contract->connected && v.contract->sink &&
        v.contract->pd && !v.contract->valid && (x.valid & PIANO_CHG_IN_PDOS) && x.pdos) {
      const unsigned object = piano_contract_unmapped_object(v.contract);
      if (object) {
        x.valid |= PIANO_CHG_IN_PD_UNMAPPED;
        x.rdo_object = uint8_t(object);
        x.pd_rdo = v.contract->rdo;
      }
    }
    if (v.contract) x.contract_observing = v.contract->linked && !v.contract->quarantined &&
        v.contract->stage != PianoContractIdle &&
        (v.contract->last_error == PIANO_CONTRACT_OK || v.contract->last_error == PIANO_CONTRACT_CHANGED);
    // The buck's contract still requires the selected PDO and current RDO.
    if (held && v.contract->valid) {
      const PianoChargeContract &c = *v.contract;
      x.valid |= PIANO_CHG_IN_CONTRACT | PIANO_CHG_IN_SOURCE;
      x.contract_generation = c.generation;
      x.contract_link_generation = m.links;
      x.contract_mv = c.mv; x.contract_ma = c.ma; x.contract_protocol = c.protocol; x.contract_object = c.object;
      if (c.pdo_origin == PIANO_CONTRACT_PDO_UCSI) x.valid |= PIANO_CHG_IN_PDO_UCSI;
      if (c.pdo_origin == PIANO_CONTRACT_PDO_FIRMWARE && c.offer_canon) x.valid |= PIANO_CHG_IN_PDO_CANON;
      x.fixed9_ma = x.pps9_ma = 0;
      bool fixed5 = false;
      for (unsigned i = 0; i < c.pdos && i < 7; ++i) {
        const uint32_t raw = c.source_pdo[i];
        if ((raw >> 30) == 0) {
          const uint32_t mv = ((raw >> 10) & 1023) * 50, ma = (raw & 1023) * 10;
          if (mv == 5000 && ma >= 100) fixed5 = true;
          if (mv == 9000 && ma > x.fixed9_ma && ma <= 5000) {
            x.fixed9_ma = ma;
            x.fixed9_object = uint8_t(i + 1);
          }
        } else if ((raw >> 28) == 12) {
          const uint32_t lo = ((raw >> 8) & 255) * 100, hi = ((raw >> 17) & 255) * 100, ma = (raw & 127) * 50;
          if (limitPpsRange && (lo < 3300 || hi > 11000)) continue;
          if (lo < hi && lo <= 9000 && hi >= 9000 && lo >= 3000 && hi <= 21000 && ma >= 500 && ma <= 5000) {
            // With firmware PDOs, check the selected slot against this cycle's list too. An older UCSI snapshot can
            // outlive a new firmware offer until the next agreeing GET_CONNECTOR_STATUS pair.
            const bool matches = c.pdo_origin != PIANO_CONTRACT_PDO_FIRMWARE ||
                                 (i < c.offer_n && piano_contract_firmware_pdo_word(c.offer_pdo[i][0],
                                      c.offer_pdo[i][1], c.offer_pdo[i][2]) == raw);
            if ((x.valid & PIANO_CHG_IN_PDOS) &&
                (i >= x.pdos || piano_contract_firmware_pdo_word(x.pdo[i][0], x.pdo[i][1], x.pdo[i][2]) !=
                  piano_contract_firmware_pdo_word(lo, hi, ma))) continue;
            if (matches && ma > x.pps9_ma) {
              x.pps9_ma = ma;
              x.pps9_object = uint8_t(i + 1);
            }
          }
        }
      }
      // With the source's own list UCSI alone proves the PD session; the firmware side that gave no list may not report its state.
      if (fixed5 && (ownList || (has(McaPdState) && m.value[McaPdState] == 2)) &&
          (!has(McaType) || x.type == PIANO_CHG_T_UNKNOWN || x.type == PIANO_CHG_T_FLOAT ||
           x.type == PIANO_CHG_T_TYPEC || x.type == PIANO_CHG_T_DCP)) {
        x.type = c.protocol == PIANO_CONTRACT_PPS ? PIANO_CHG_T_PPS : PIANO_CHG_T_PD;
        x.valid |= PIANO_CHG_IN_TYPE;
      }
    }
    // Stale-PD truth fix (2026-12-02 pad1 RCA A5): the firmware's 0x2000c can keep classifying the attached plain 5 V
    // source as a cached PD adapter (types 10/11/12) while both live observations say otherwise: UCSI freshly reports a
    // connected sink in a non-PD operation mode and the PMIC's Type-C block sees the source's Rp. The live truth governs
    // the effective type (as the validated contract above upgrades unknown types), so the class rows, the Type-C Rp
    // limit and the BC1.2/AICL walk apply instead of the strict PD no-contract clamp (the 100 mA that drained the
    // packs). Never over a validated contract and only at a 5 V bus: a raised 9 V session is not reclassified
    // mid-flight. With Rp evidence the source is a BC1.2/Type-C charger (the DCP class carries the row and the AICL
    // probe); without any Type-C reading, the floating class (the 5 V rows, the probe's floor).
    if ((x.valid & PIANO_CHG_IN_TYPE) && (x.valid & PIANO_CHG_IN_NONPD) && !(x.valid & PIANO_CHG_IN_CONTRACT) &&
        (x.type == PIANO_CHG_T_PD || x.type == PIANO_CHG_T_PPS || x.type == PIANO_CHG_T_PD_VERIFY) &&
        (x.valid & PIANO_CHG_IN_BUS) && x.bus_mv >= 4000 && x.bus_mv < 6000)
      x.type = v.port && v.port->ok && v.port->sourceSeen ?
          (rpMilliamps(v.port->rpBits) == 500 ? PIANO_CHG_T_SDP : PIANO_CHG_T_DCP) : PIANO_CHG_T_FLOAT;
    if (m.board_allowed && m.board_done == 7) x.safety |= PIANO_CHG_SAFE_BOARD;
    if (v.safetyFresh && v.cpOff) x.safety |= PIANO_CHG_SAFE_CP_OFF;
    // As the Linux port (xiaomi_mca_wet, its ISC/SOA reads): a wet port and a pack alarm are what a reading says, a reading that failed
    // is neither. Wet: 5 V charging goes on, no 9 V and no pump. A pack alarm: no charging (2, the policy's faults).
    if (!has(McaLpd) || m.value[McaLpd] == 0) x.safety |= PIANO_CHG_SAFE_LPD_DRY;
    if (v.dtpt) x.faults |= 2;   // it stands until a reading clears it (GaugeAlerts.h)
    else x.safety |= PIANO_CHG_SAFE_DTPT;
    // the gauges only when both packs read (one charger feeds both)
    if (v.packs && v.packsFresh && v.packs[0].ok && v.packs[1].ok) {
      const GaugeReading &a = v.packs[0], &b = v.packs[1];
      x.valid |= PIANO_CHG_IN_GAUGES;
      x.both_full = gaugeWordCredible(kGaugeStatus, a.status) && gaugeWordCredible(kGaugeStatus, b.status) &&
                    (a.status & b.status & kGaugeFc);
      x.soc_max_pct = a.socPct > b.socPct ? a.socPct : b.socPct;
      x.soc_min_pct = a.socPct > b.socPct ? b.socPct : a.socPct;
      x.vbat_max_mv = a.voltageMv > b.voltageMv ? a.voltageMv : b.voltageMv;
      const GaugeReading &ta = a.tempBad ? b : a, &tb = b.tempBad ? a : b;   // a pack without one has the other's
      x.t_warm_dc = ta.tempDeciC > tb.tempDeciC ? ta.tempDeciC : tb.tempDeciC;
      x.t_cool_dc = ta.tempDeciC > tb.tempDeciC ? tb.tempDeciC : ta.tempDeciC;
      if (v.heat) {x.t_warm_dc = v.heat->warm; x.t_cool_dc = v.heat->cool;}
      if (v.heat ? !v.heat->valid : a.tempBad && b.tempBad) x.t_warm_dc = x.t_cool_dc = PIANO_CHG_NO_TEMP;
      x.ibat_ma = a.currentMa + b.currentMa;
      x.gauge_ms = v.packsMs;
      if (a.fullMah > 0 && a.fullMah < 0xffff && b.fullMah > 0 && b.fullMah < 0xffff &&
          a.remainingMah >= 0 && a.remainingMah <= a.fullMah && b.remainingMah >= 0 && b.remainingMah <= b.fullMah) {
        x.valid |= PIANO_CHG_IN_RAW_SOC;
        x.raw_soc_bp = uint16_t(piano_charge_weighted_soc(a.remainingMah * 10000 / a.fullMah,
            b.remainingMah * 10000 / b.fullMah, a.fullMah, b.fullMah));
      }
    }
    if (v.port && v.port->ok && (!v.port->attached || v.port->sourceSeen || v.port->sinkSeen)) {
      x.valid |= PIANO_CHG_IN_TYPEC;
      x.typec_source = v.port->sourceSeen ? 1 : 0;
      x.rp_ma = v.port->sourceSeen ? rpMilliamps(v.port->rpBits) : 0;
    }
    if (v.port && v.port->ok && !v.port->attached && !v.port->sourceSeen)
      x.physical_detach = 1;
    else if (!(x.valid & PIANO_CHG_IN_TYPEC) && held) {
      if (!v.contract->connected) x.physical_detach = 1;
      else if (v.contract->sink) {
        const unsigned mode = (v.contract->status_flags >> 16) & 7;
        x.valid |= PIANO_CHG_IN_TYPEC;
        x.typec_source = 1;
        x.rp_ma = mode == 5 ? 3000 : mode == 4 ? 1500 : 500;
      }
    }
    if (ownBusGuard && ownBus(v.contract, v.port, v.nowMs)) x.valid |= PIANO_CHG_IN_OWN_BUS;
    // PianoThermal's: each temperature only with its valid bit (missing = unknown, never cool). The charger thermistor only from a
    // reading taken after charger_pd came up: its pin is the DSP firmware's, and before that firmware runs the channel reads the
    // pin's load (59.5-60.8 C at an idle board, 2026-11-12 queue5 P12; PianoThermal also holds it out while the pin is not
    // high-impedance, AdcChannels.h kPinGates).
    if (v.board && v.board->version == PIANO_BOARD_TEMPS_VERSION) {
      static const struct {unsigned index; uint32_t bit;} kMap[] = {
          {PIANO_BOARD_TEMP_BATTERY, PIANO_CHG_IN_NTC}, {PIANO_BOARD_TEMP_CHARGER, PIANO_CHG_IN_CHGR},
          {PIANO_BOARD_TEMP_CONNECTOR, PIANO_CHG_IN_CONN1}, {PIANO_BOARD_TEMP_CONNECTOR2, PIANO_CHG_IN_CONN2}};
      int32_t *const dst[] = {&x.t_ntc_dc, &x.t_chgr_dc, &x.t_conn1_dc, &x.t_conn2_dc};
      for (unsigned i = 0; i < 4; ++i) {
        if (!(v.board->valid & (1u << kMap[i].index))) continue;
        if (kMap[i].index == PIANO_BOARD_TEMP_CHARGER && !chargerReadingCounts(v)) continue;
        if (i == 0 && v.heat && v.heat->at[kHeatBoard].why != HeatWhy::counts) continue;
        x.valid |= kMap[i].bit;
        *dst[i] = i == 0 && v.heat ? v.heat->at[kHeatBoard].hot : milliToDeci(v.board->milli_c[kMap[i].index]);
        if (i >= 2) {
          const unsigned channel = kMap[i].index;
          x.contact_round = v.board->rounds;
          x.contact_mc[i - 2] = v.board->milli_c[channel];
          if (v.nowMs > v.board->age_ms[channel]) x.contact_ms[i - 2] = v.nowMs - v.board->age_ms[channel];
        }
      }
      // xiaomi_mca_connector_board uses the gauge pair and four raw NTCs.
      const unsigned mask = (1u << PIANO_SKIN_QUIET) | (1u << PIANO_SKIN_CHARGER) |
                            (1u << PIANO_SKIN_WIFI) | (1u << PIANO_SKIN_MSM);
      if ((x.valid & PIANO_CHG_IN_GAUGES) && x.t_warm_dc != PIANO_CHG_NO_TEMP && v.skin && v.skin->version == PIANO_SKIN_TEMPS_VERSION &&
          (v.skin->valid & mask) == mask && chargerReadingCounts(v)) {
        const auto *mc = v.skin->milli_c;
        const int cell = x.t_cool_dc <= 150 || x.t_cool_dc > 1000 ? x.t_cool_dc : x.t_warm_dc;
        x.board_mc = int32_t((50000LL * cell + 131LL * mc[PIANO_SKIN_QUIET] - 9LL * mc[PIANO_SKIN_CHARGER] +
                             89LL * mc[PIANO_SKIN_WIFI] + 232LL * mc[PIANO_SKIN_MSM]) / 1000 + 1600);
        x.board_valid = 1;
      }
    }
    if (v.skin && v.skin->version == PIANO_SKIN_TEMPS_VERSION && v.skin->virtual_valid) {
      const int32_t dc = milliToDeci(v.skin->virtual_milli_c);
      if (dc > -400 && dc < 1250) {
        x.valid |= PIANO_CHG_IN_SKIN;
        x.t_skin_dc = int16_t(dc);
      }
    }
    x.display_dark = v.displayDark ? 1 : 0;
  }

  // Retain physical edges across missing samples. A generic UCSI command-complete
  // notification is not a cable change. Only committed status establishes that edge.
  bool cableRestart(PianoMca &m, PianoChargeContract &c, const PortState *port)
  {
    bool restart = ucsiReplug_;
    ucsiReplug_ = false;
    if (port && port->ok) {
      revokeSinkContract(m, c, port);
      const int cc = port->sourceSeen ? port->cc : port->attached && !port->sinkSeen ? cableCc_ : 0;
      if (cableCc_ != cc) {
        requestDecision();
        if (cableCc_ >= 0 && cc) restart = true;
        if (!cc) piano_contract_restart_quarantine(&c);
        cableCc_ = cc;
      }
    }
    if (piano_mca_has(&m, McaBusVoltage)) {
      const bool online = m.value[McaBusVoltage] >= 4000000;
      // A VBUS collapse retries observation but retains the source's sag and pump fault budgets.
      if (online != cableVbus_) requestDecision();
      if (cableVbus_ == 1 && !online && piano_contract_restart_quarantine(&c)) requestDecision();
      cableVbus_ = online;
    }
    if (restart) {
      offer_.replaced();
      ucsiSink_ = -1;
      requestDecision();
    }
    return restart;
  }

  uint64_t wedgeDeadline() const {return piano_charge_wedge_deadline(&in, &st);}

  // A decision is due after a codec cycle, a read loss or re-link deadline, or during handover.
  bool due(const PianoMca &m, const LinkView &v) const
  {
    if (!m.external) return false;
    if (force_ || m.cycles != lastCycles_ || v.wakes != st.wakes) return true;
    const bool handover = v.willSleep || v.shutdown;
    if (!handover && st.attached && (in.valid & PIANO_CHG_IN_TYPEC) && in.typec_source) {
      const bool busValid = piano_mca_has(&m, McaBusVoltage);
      if (busValid != ((in.valid & PIANO_CHG_IN_BUS) != 0)) return true;
      const uint64_t deadline = wedgeDeadline();
      if (deadline && v.nowMs >= deadline) return true;
    }
    if (!handover && v.nowMs != in.now_ms && piano_charge_pps_due(&st, v.nowMs)) return true;
    return handover && (!lastHandover_ || answers != answersAtDecision_);
  }

  void step(PianoMca &m, const LinkView &v, LinkOutcome &o)
  {
    o = LinkOutcome();
    if (!m.external) return;
    const bool handover = v.willSleep || v.shutdown;
    if (!v.chargerPdUp) {
      if (st.volt_want_prop == PIANO_CHG_PPS || cfg.hv_caps || m.source_aicl) cancelQueued(m);
      if (!pdNoted_) {pdNoted_ = true; o.waitingPd = true;}
      if (handover) o.handoverReady = !st.disabled && !st.pending && !(cfg.writes && cfg.limit);
      hold = naming_ = false;
      return;
    }
    pdNoted_ = false;
    if (m.links != boardLinks_) {boardLinks_ = m.links; boardNoted_ = false;}
    // chg-events (2026-12-01): the bus-online edge decides at the read answer, not at the cycle end. The firmware's type-2
    // "changed" notification re-reads the bus first (field 0, McaBusVoltage; PianoMca.c piano_mca_receive), so a plug/unplug is
    // decided at that first answer (notification -> decision in 1-2 exchanges, measured 0.6-2.4 s before) instead of waiting for
    // the ~29-exchange cycle or the 5 s fCycleDue timer; due() also handles stale VBUS with a live Rp. The online edge uses the
    // last valid level (xiaomi_mca.c XM:5275, qcom_battmgr.c BM:2847). Before board_settled, the evidence is seen while the
    // board is still being configured, and due() honors the request (force_) once it is.
    if (piano_mca_has(&m, McaBusVoltage)) {
      const int8_t online = m.value[McaBusVoltage] >= 4000000 ? 1 : 0;   // microvolts (fill() divides by 1000): ChargePolicy.c ONLINE_MV
      if (online != online_) {requestDecision(); online_ = online;}
    }
    if (!piano_mca_board_settled(&m)) {
      if (!boardNoted_) {boardNoted_ = true; o.waitingBoard = true;}
      if (handover) o.handoverReady = false;
      return;
    }
    if (!due(m, v)) {
      o.handoverReady = handover && lastHandover_ && plan.sleep_ready && !m.queued && !m.sent_write;
      return;
    }
    force_ = false;
    const bool newCycle = m.cycles != lastCycles_;
    lastCycles_ = m.cycles;
    lastHandover_ = handover;
    answersAtDecision_ = answers;
    const bool buckPps = st.volt_want_prop == PIANO_CHG_PPS;
    const bool buckFixed = st.volt_want_prop == PIANO_CHG_PD_FIXED && st.volt_want_value == 9000;
    syncPpsOption(m);
    m.cp_buck_owned = v.cpBuckOwned;
    const bool wasOwnBus = (in.valid & PIANO_CHG_IN_OWN_BUS) != 0;
    fill(in, m, v, cfg.own_bus || cfg.hv_caps, cfg.hv == 2 || m.pd_buck);
    offer_.settle(in);
    in.pps_contract_revoked = ppsContractRevoked_;
    ppsContractRevoked_ = false;
    if (!wasOwnBus && (in.valid & PIANO_CHG_IN_OWN_BUS)) cancelQueued(m);
    if (v.shutdown) piano_charge_shutdown(&cfg, &in, &st, &plan);
    else piano_charge_decide(&cfg, &in, &st, &plan);
    if (buckPps && (handover || st.volt_want_prop != PIANO_CHG_PPS ||
                    !(in.valid & PIANO_CHG_IN_CONTRACT))) cancelQueued(m);
    const bool pdBuckPlan = plan.cls == PIANO_CHG_C_PD || plan.cls == PIANO_CHG_C_PD_PPS;
    if (!v.cpBuckOwned && (m.source_aicl || (cfg.hv_caps && (handover || buckFixed || buckPps || pdBuckPlan || plan.fv_mv))) &&
        ((buckFixed && st.volt_want_value != 9000) || unsafeBuckWrites(m))) cancelQueued(m);
    decisions++;
    o.decided = true;
    o.events = plan.events;
    if (newCycle) readBack(m, o);
    if (plan.resync && !v.shutdown) {
      // the writes go to the new generation instead (the policy forgets this one when the generation moves)
      o.resync = true;
      resyncs++;
      for (auto &r : rb_) r = Pending();
      hold = false;
      return;
    }
    if (in.physical_detach || plan.own_bus || ((in.valid & PIANO_CHG_IN_BUS) && (!st.attached || st.type >= 0))) naming_ = false;
    piano_mca_5v_as_pps(&m, withdrawWord(m));
    for (unsigned i = 0; i < plan.writes; ++i) {
      const PianoChargeWrite &w = plan.write[i];
      const int r = piano_mca_queue(&m, w.property, w.value, w.bytes);
      if (!r) {o.queued++; queuedTotal++; continue;}
      if (r == -2) {o.full++; continue;}   // left pending: the policy plans it again after 10 s
      piano_charge_ack(&st, w.property, w.value, -1);
      o.refused++;
      refusedTotal++;
      o.refusedProperty = w.property;
      o.refusedValue = w.value;
    }
    hold = plan.hold_awake && !handover;
    o.handoverReady = handover && plan.sleep_ready;
    if (plan.cls != shown_.cls || plan.icl_ma != shown_.icl || plan.fcc_ma != shown_.fcc || plan.hv != shown_.hv ||
        plan.charge != shown_.charge || plan.icl_why != shown_.why || (hold ? 1 : 0) != shown_.hold) {
      shown_ = {plan.cls, plan.hv, plan.charge, plan.icl_why, uint8_t(hold ? 1 : 0), plan.icl_ma, plan.fcc_ma};
      o.planChanged = true;
    }
  }

  void requestDecision() {force_ = true;}

  // The system woke because external power came or went. The wake relinks the codec, and until its next answers there is no source
  // for keepAwake() to follow: it holds until a decision knows what is plugged in, or that nothing is.
  void plugged() {naming_ = true;}
  // The system must stay up, its cover closed too: a charge is supervised here, asleep nothing ends it at full or follows the
  // temperatures; or the plug is not named yet. A computer port, a full battery and a held one do not need it.
  bool keepAwake() const
  {
    return naming_ || (hold && plan.why_off != PIANO_CHG_OFF_FULL && plan.why_off != PIANO_CHG_OFF_LIMIT &&
                       plan.why_off != PIANO_CHG_OFF_ADMIN && plan.why_off != PIANO_CHG_OFF_PAUSE);
  }

  // The bus follows our fixed voltage request within milliseconds, and this PPM announces nothing: the contract in hand is then the
  // one from before it, and the policy waits on it. True once for each charger read cycle that shows the difference; the owner
  // reads the contract then and not at its next status poll, up to 5 s later (2026-12-31: 5 s at 5 V, 5 s at 500 mA after an ask).
  bool contractBehindBus(const PianoMca &m, const PianoChargeContract &c)
  {
    if (m.cycles == behindCycles_ || !c.valid || c.protocol != 1 || !piano_mca_has(&m, McaBusVoltage)) return false;
    if (st.volt_set_prop != PIANO_CHG_PD_FIXED || st.volt_set_value != st.volt_want_value) return false;
    const int32_t bus = m.value[McaBusVoltage] / 1000;
    if (bus < 4000 || (bus >= 6000) == (c.mv >= 6000)) return false;
    behindCycles_ = m.cycles;
    return true;
  }

  // Check before sending, and on every UCSI reply during mode 2 PPS. A
  // notification and its CCI read can arrive before the next decision.
  bool checkContract(PianoMca &m, const PianoChargeContract &c, uint64_t now)
  {
    // lost: the held snapshot (a notification whose CCI read is in flight takes nothing away, ChargeContract.h). The mode 2
    // PPS session keeps its own, strict rule: any notification revokes it.
    const bool fresh = piano_contract_held(&c, now);
    const bool lost = contractWasFresh_ && !fresh;
    const bool changed = contractGeneration_ != c.generation;
    const bool revokePps = mode2Pps() && (c.notify_pending || c.connector_event || c.quarantined ||
                                          (c.valid && !piano_contract_fresh(&c, now)));
    const bool newlyRevoked = revokePps && !ppsContractRevoked_;
    contractWasFresh_ = fresh;
    contractGeneration_ = c.generation;
    if (newlyRevoked) ppsContractRevoked_ = true;
    if (!lost && !changed && !newlyRevoked) return false;
    // A notification alone (the PPM sends one per command completion, so four per status poll of ours) on an unchanged, still
    // valid snapshot at 5 V: the decision that follows holds the session (ChargePolicy notify_hold) and step() drops any
    // queued limit above its plan (unsafeBuckWrites). Cancelling here as well threw away every limit the last decision had
    // queued whenever the firmware was slow to take it (captured 2026-12-13: 30 s at 100 mA beside a 3 A contract).
    // A queued voltage request, a changed or lost snapshot and a session above 5 V are cancelled as before. A session blocked
    // at 5 V is a 5 V session like any other.
    const bool notifyOnly = lost && !changed && !newlyRevoked && c.valid && c.notify_pending && !c.quarantined &&
                            !c.connector_event && (m.source_aicl || cfg.hv_caps) &&
                            (st.hv == PIANO_CHG_HV_OFF || st.hv == PIANO_CHG_HV_BLOCKED) && !queuedVoltage(m);
    if (!notifyOnly) cancelQueued(m);
    requestDecision();
    return true;
  }

  bool queuedVoltage(const PianoMca &m) const
  {
    for (unsigned i = 0; i < m.queued; ++i) {
      const auto &w = m.queue[i];
      if (w.property == PIANO_MCA_PPS || w.property == PIANO_MCA_PD_FIXED || w.property == PIANO_MCA_QC_VOLT ||
          w.property == PIANO_MCA_QC_PULSE) return true;
    }
    return false;
  }

  // MiPPS may start: the limits of the decision in force are in the firmware (nothing queued, in flight or unanswered), or
  // 3 s have passed since the attach. The exchange keeps the firmware busy for 28 s (three captures, 2026-11-28 and 12-13)
  // and on 12-13 no policy write got through in that time; what was not written before it started waited for its end.
  bool authMayStart(const PianoMca &m, uint64_t now) const
  {
    if (!st.attached || now >= st.attach_ms + 3000) return true;
    return decisions && !m.queued && !m.sent_write && !st.pending && st.icl_set && st.icl_set == plan.icl_ma;
  }

  int receiveContract(PianoMca &m, PianoChargeContract &c, uint64_t now, const uint8_t *data, uint32_t len)
  {
    const bool valid = c.valid;
    const uint32_t generation = c.generation;
    const uint32_t seq = c.seq;
    const bool wasHeld = piano_contract_status_held(&c, now);
    const int result = piano_contract_receive(&c, now, data, len);
    if (seq != c.seq && c.status_valid) {
      const bool sink = c.connected && c.sink;
      if (sink && ucsiSink_ >= 0 && (!ucsiSink_ || c.stage_connect_event)) ucsiReplug_ = true;
      ucsiSink_ = sink;
    }
    const bool cancelled = mode2Pps() && checkContract(m, c, now);
    // Preserve the earlier cancellation for replies that invalidate a snapshot
    // even when it was already stale when this worker last checked.
    if (!cancelled && ((valid && !c.valid) || generation != c.generation || result < 0)) {
      cancelQueued(m);
      requestDecision();
    }
    // A notification resolved on a snapshot that was held all along (the CCI read of one of our own command completions)
    // changed nothing a decision could use; a new snapshot, or one that had gone unheld, is decided on.
    if (result == 2 && (seq != c.seq || !wasHeld)) requestDecision();
    return result;
  }

  bool queuedSinkRaise(const PianoMca &m) const
  {
    if ((!cfg.own_bus && !cfg.hv_caps) || !m.queued || m.in_flight) return false;
    for (unsigned i = 0; i < m.queued; ++i) {
      const auto &w = m.queue[i];
      if (w.property == PIANO_MCA_PPS || w.property == PIANO_MCA_PD_FIXED ||
          (w.property == PIANO_MCA_ICL && w.value > PIANO_CHG_ICL_DEFAULT) ||
          (w.property == PIANO_MCA_FCC && w.value > PIANO_CHG_FCC_DEFAULT) ||
          (w.property == PIANO_MCA_CHARGE_ENABLE && w.value)) return true;
    }
    return false;
  }

  static bool pdAuthenticated(const PianoMca &m, bool exchangeCurrent)
  {
    // The firmware's type after a passed exchange is PD PPS (11) on every capture of the Xiaomi original charger (2026-11-28,
    // 2026-12-13); "PD verified" (12) was never reported. The proof is the exchange of this attachment and 0x21010 reading 1
    // (Ubuntu: xiaomi_mca_authenticated has no type test, xiaomi_mca_adapter_verified adds the 0x21010 read); the type only has
    // to be a PD one.
    const int32_t type = piano_mca_has(&m, McaType) ? m.value[McaType] : -1;
    return exchangeCurrent && (type == PIANO_CHG_T_PD || type == PIANO_CHG_T_PPS || type == PIANO_CHG_T_PD_VERIFY) &&
           piano_mca_has(&m, McaPdVerified) && m.value[McaPdVerified] == 1 &&
           piano_mca_has(&m, McaVerify) && m.value[McaVerify] == 0;
  }

  // Recheck proof after the policy's decision, since a voltage write can wait behind an MCA refresh.
  bool checkPdAuth(PianoMca &m, bool exchangeCurrent, bool failedCurrent = false)
  {
    if (!cfg.mipps_required || pdAuthenticated(m, exchangeCurrent) || m.in_flight) return false;
    for (unsigned i = 0; i < m.queued; ++i) {
      const auto &w = m.queue[i];
      if (failedCurrent && piano_mca_has(&m, McaVerify) && !m.value[McaVerify] &&
          ((w.property == PIANO_MCA_PD_FIXED && w.value == 9000) ||
           (w.property == PIANO_MCA_PPS && ((w.value >> 16) == 9000 / 20 || piano_charge_fixed_ma(w.value)) &&
            (w.value & 0xffffu) * 50u <= PIANO_CHG_ICL_ABS_MAX))) continue;
      if ((w.property == PIANO_MCA_PD_FIXED && w.value > 5000) || w.property == PIANO_MCA_PPS) {
        cancelQueued(m);
        return true;
      }
    }
    return false;
  }

  // The PMIC role may change while a charging write waits for its turn.
  bool checkOwnBus(PianoMca &m, PianoChargeContract *c, const PortState *p, uint64_t now)
  {
    if (!queuedSinkRaise(m) || !ownBus(c, p, now)) return false;
    if (c) revokeSinkContract(m, *c, p);
    cancelQueued(m);
    requestDecision();
    return true;
  }

  void revokeSinkContract(PianoMca &m, PianoChargeContract &c, const PortState *p)
  {
    if (!p || !p->ok || !p->sinkSeen || p->sourceSeen || !c.status_valid || !c.connected || !c.sink) return;
    piano_contract_revoke_port(&c);
    piano_contract_invalidate(&c, PIANO_CONTRACT_CHANGED, 1);
    piano_contract_refresh(&c);
    cancelQueued(m);
    requestDecision();
  }

  // A configuration/contract change revokes unsent policy writes. The single
  // already-sent transaction is still matched and its ACK reported; board
  // setup is never cancelled. No stale unsent enable/HV/up-current escapes.
  void cancelQueued(PianoMca &m)
  {
    unsigned dst = m.sent_write ? 1 : 0;
    for (unsigned i = dst; i < m.queued; ++i) {
      const uint32_t prop = m.queue[i].property;
      if (prop == PIANO_MCA_CP_STATE || prop == PIANO_MCA_OTG_CFG || prop == PIANO_MCA_CID_CFG) {
        m.queue[dst++] = m.queue[i];
      } else {
        const int slot = piano_charge_slot(prop, m.queue[i].value);
        if (slot >= 0) st.pending &= uint8_t(~(1u << slot));
        // Cancellation is not a firmware refusal. An unsent stop alone
        // creates no right to lift a firmware-owned disable afterwards.
        if (prop == PIANO_CHG_ENABLE && !m.queue[i].value && !disableObligation_) {
          st.disabled = 0;
          // A connector notification can cancel the restart before its
          // first byte. Re-evaluate 6/7 on the next pass instead of
          // waiting for an enable acknowledgement that cannot arrive.
          if (st.recover_5v && st.kick_stage == PIANO_CHG_KICK_STOPPING) {
            st.kick_stage = PIANO_CHG_KICK_IDLE;
            if (st.kick_count) --st.kick_count;
          }
        }
        force_ = true;
      }
    }
    m.queued = uint8_t(dst);
  }

  // Called only when the owner hands this serialized request to GLINK.
  void sent(const PianoMca &m)
  {
    if (m.sent_write && m.queued && m.queue[0].property == PIANO_CHG_ENABLE && !m.queue[0].value)
      disableObligation_ = true;
  }

  // The codec answered a write (McaWritten): the policy learns the result; a taken limit, enable or voltage is read back next cycle.
  void answered(const PianoMca &m, uint64_t now = 0, bool late = false)
  {
    if (!m.external) return;
    if (m.last_property == PIANO_MCA_PPS && late) return;   // a timed-out renew cannot extend the PPS deadline
    answers++;
    const int32_t result = m.last_property == PIANO_MCA_PPS && piano_charge_pps_expired(&st, now) ? -60 : m.last_result;
    piano_charge_ack(&st, m.last_property, m.last_value, result);
    if (!result && now && m.last_property == PIANO_MCA_ICL && st.aicl_floor && m.last_value > st.aicl_floor)
      st.aicl_watch_ms = now;
    if (result) return;
    if (m.last_property == PIANO_CHG_ENABLE) disableObligation_ = m.last_value == 0;
    const int slot = m.last_property == PIANO_MCA_ICL ? 0 : m.last_property == PIANO_MCA_CHARGE_ENABLE ? 1
                     : m.last_property == PIANO_MCA_PD_FIXED || m.last_property == PIANO_MCA_PPS ? 2 : -1;
    if (slot >= 0) rb_[slot] = Pending{m.last_property, m.last_value, m.cycles, true};
  }

  // The owner's timer gave up on the request in flight: a write's goes to the policy as no answer (-60, a refusal).
  void timeout(PianoMca &m)
  {
    const bool write = m.in_flight && m.sent_write;
    piano_mca_timeout(&m);
    if (write) answered(m);
  }

 private:
  bool ppsEnabled() const {return piano_charge_pps_enabled(&cfg);}
  bool mode2Pps() const {return cfg.hv == 2 && st.volt_want_prop == PIANO_CHG_PPS;}

  bool unsafeBuckWrites(const PianoMca &m) const
  {
    const unsigned first = m.sent_write ? 1 : 0;
    if (!plan.charge && plan.writes && plan.write[0].property == PIANO_MCA_CHARGE_ENABLE && !plan.write[0].value &&
        first < m.queued && !(m.queue[first].property == PIANO_MCA_CHARGE_ENABLE && !m.queue[first].value))
      return true;
    for (unsigned i = first; i < m.queued; ++i) {
      const auto &w = m.queue[i];
      if ((w.property == PIANO_MCA_ICL && w.value > plan.icl_ma) ||
          (w.property == PIANO_MCA_FCC && w.value > plan.fcc_ma) ||
          (w.property == PIANO_MCA_TERM_VOLT && w.value > plan.fv_mv &&
           (plan.fv_mv || w.value > PIANO_CHG_FV_DEFAULT)) ||
          (w.property == PIANO_MCA_CHARGE_ENABLE && w.value == 1 && !plan.charge)) return true;
    }
    return false;
  }
  struct Pending {uint32_t property = 0, value = 0, cycle = 0; bool armed = false;};
  struct Shown {uint8_t cls = 0xff, hv = 0xff, charge = 0xff, why = 0xff, hold = 0xff; uint32_t icl = 0, fcc = 0;};
  uint32_t lastCycles_ = 0, answersAtDecision_ = 0, boardLinks_ = 0;
  uint32_t contractGeneration_ = 0, behindCycles_ = 0;
  uint32_t pps5_ = 0;
  bool contractWasFresh_ = false, ppsContractRevoked_ = false;
  bool force_ = false, disableObligation_ = false;
  int8_t cableCc_ = -1, cableVbus_ = -1, ucsiSink_ = -1;
  bool ucsiReplug_ = false;
  int8_t online_ = -1;   // the last bus-online sample: -1 unknown, 0 below, 1 at/above the policy's 4 V attach term (ChargePolicy.c ONLINE_MV)
  bool lastHandover_ = false, pdNoted_ = false, boardNoted_ = false;
  bool naming_ = false;
  SourceOffer offer_;
  Pending rb_[3];
  Shown shown_;

  void readBack(const PianoMca &m, LinkOutcome &o)
  {
    for (Pending &p : rb_) {
      if (!p.armed || m.cycles <= p.cycle || o.readbacks >= 3) continue;
      LinkReadback &r = o.readback[o.readbacks++];
      r.property = p.property;
      r.written = p.value;
      if (p.property == PIANO_MCA_ICL) {
        r.readable = piano_mca_has(&m, McaIcl) != 0;
        r.read = m.value[McaIcl];
        r.agrees = r.readable && r.read <= int32_t(p.value) + 50 && r.read + 50 >= int32_t(p.value);
      } else if (p.property == PIANO_MCA_CHARGE_ENABLE) {
        r.readable = piano_mca_has(&m, McaChargeEnable) != 0;
        r.read = m.value[McaChargeEnable];
        r.agrees = r.readable && r.read == int32_t(p.value);
      } else {
        // the bus voltage request: 9 V counts from 7.6 to below 10 V, 5 V below 6 V (the PPS word asks for 9 V)
        r.readable = piano_mca_has(&m, McaBusVoltage) != 0;
        r.read = m.value[McaBusVoltage] / 1000;
        const bool nine = p.property == PIANO_MCA_PPS || p.value == 9000;
        r.agrees = r.readable && (nine ? r.read >= 7600 && r.read < 10000 : r.read < 6000);
      }
      p.armed = false;
    }
  }
};

}  // namespace pianopower
#endif
