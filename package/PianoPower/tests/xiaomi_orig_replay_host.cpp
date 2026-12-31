// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// The Xiaomi original charger as the tablet saw it on 2026-12-13 (fixtures/xiaomi_orig_pad1_20261213.h), replayed through the
// production code the way the owner's worker runs it: the UCSI observer (ChargeContract.h) with a notification per command
// completion, the charger codec (PianoMca.c) with one request in flight and a delayed answer, ChargeLink::step /
// receiveContract / checkContract / checkPdAuth in PianoPower::pumpMca's order, the installed boot's options (hv 1, hv-order,
// hv-caps, qc, fv-hot, stock-table, rp + ramp to 3000, MiPPS required, pdo-mca + pdo-canon, no pump, no 80 % limit).
//
// Captured (replayed as is): the 2-object list and the fixed 5 V contract RDO 0x1304b12c, the MiPPS exchange of 28 s, the
// firmware's own renegotiation to RDO 0x7301f441 (object 7), the 4-object APDO-first list, type PD -> PD PPS, the bus readings.
// Modelled (never captured, each named where it is used): the UCSI status bytes around the RDO, 0x21010's read-back after our
// write of 1, and the firmware's answer to a fixed 9 V request from the object-7 state. The 9 V part therefore runs once per
// possible answer: the RDO moves to the fixed 9 V object (wire object 2), the RDO stays undecodable while the bus goes to 9 V,
// the request is ignored, the request is refused.
#include "../ChargeContract.h"
#include "../BatteryTelemetry.h"
#include "../ChargeLink.h"
#include "../GaugeAlerts.h"
#include "fixtures/xiaomi_orig_pad1_20261213.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <vector>

using namespace pianopower;
namespace cap = xiaomi_orig_20261213;

static unsigned checks, failures;
#define CHECK(x) do { ++checks; if (!(x)) { ++failures; std::printf("FAIL line %u: %s\n", __LINE__, #x); } } while (0)

static uint32_t le32(const uint8_t *p) {return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;}
static void put32(uint8_t *p, uint32_t v) {p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); p[2] = uint8_t(v >> 16); p[3] = uint8_t(v >> 24);}

// The firmware's answer to 0x21018 = 9000 from the object-7 state (a model: see the header).
// NineCaptured is no model: the answer as the second capture of 2026-12-13 holds it (the bus at 9 V with the request the
// observer reads unchanged, a connector change 4 s later, then the fixed 9 V request 0x230280a0).
// NineSilent: a third-party charger on 2026-12-31 (0 port notifications). The request changes with the bus and nothing announces
// it: a status poll 0.3 s after the 5 V request already read 0x130280a0.
enum Nine {NineObject2, NineUnmapped, NineIgnored, NineRefused, NineCaptured, NineSilent};

struct Decision {uint64_t ms; uint32_t icl, fcc; uint8_t hv, ladder, fallback, contract, unmapped, notify, cls;};
struct Write {uint64_t ms; uint32_t property, value, busMv;};

struct Rig {
  PianoChargeContract contract{};
  PianoMca m{};
  ChargeLink link;
  GaugeReading packs[2]{};
  piano_board_temps board{};
  piano_skin_temps skin{};
  PortState port{};
  GaugeAlerts alerts;
  struct Frame {uint64_t at; bool ucsi; std::vector<uint8_t> data;};
  std::vector<Frame> inbox;
  uint64_t mippsStartedMs = 0;
  uint32_t icl_at_mipps = 0;
  unsigned cancelledInExchange = 0;
  uint64_t now = 0, plug = 0, cycleStarted = 0, cycleDue = 0, contractRefresh = 0, requestDue = 0;
  // the charger firmware (0x800a) and the PPM (0x800b)
  std::map<uint32_t, uint32_t> props;
  uint32_t list[7][3] = {};
  // The capture's ranges reach 9 V with 5000 mA, so the policy asks for PPS 9 V first (33.8, ppsNine()); the scenarios of the fixed
  // 9 V replay the same source with ranges that end below it.
  bool ranges9 = false;
  enum Pps {PpsNamed, PpsUnnamed, PpsRefused} pps = PpsNamed;
  unsigned listN = 0;
  uint64_t control = 0;
  uint32_t cci = 0, rdo = 0, statusFlags = 0;
  bool notifications = false, connectorChange = false;
  uint16_t statusChange = 0;
  uint32_t busMv = 0, sourceMv = 0;   // sourceMv: the contract voltage in force (0 none, 5000, 9000)
  Nine nine = NineObject2;
  uint64_t renegAt = 0;   // NineCaptured: the firmware's own later renegotiation
  uint32_t renegRdo = 0;
  bool pollOnly = false;  // the worker before 2026-12-31: the contract read by the 5 s status poll alone
  bool proven = true;
  // While the exchange ran the tablet completed no read cycle and sent no write (captured: 6533 -> 6536 cycles and 55 -> 56
  // writes between 16:49:18 and 16:49:48, all three cycles and the write after the verification). Why is not in the capture;
  // the replay models it as slow answers (an inference), and runs the judged part with fast answers too.
  uint32_t busyAnswerMs = 1200;
  bool busHidden = false;   // captured: the bus read 0 until 17 ms before the type turned PD ("a source is attached" at 16:49:14.40)
  bool mippsBusy = false, mippsCurrent = false, mippsFailed = false;
  std::vector<Decision> decisions;
  std::vector<Write> writes;      // as the firmware took them
  unsigned cancelled = 0;
  // Round 3 (the third capture, fixtures: kSafetyValidMissed): the safety sample of each decision as PianoPower::sampleSafety
  // takes it. alertReads is what the next samples read (0x1e all four alert bytes); alertMisses of them read alertMissReads.
  uint32_t alertReads = 0x1e, alertMissReads = 0x1e;
  unsigned alertMisses = 0, safetySamples = 0, missedSamples = 0;
  bool portBlind = false;         // no PMIC Type-C reading (the UCSI observer alone tells a detach)
  bool ppmSilent = false;         // the PPM stops answering reads (a notification's CCI read never resolves)
  // What the power source's adapter would be published from, sampled every millisecond: the strict form went away four times
  // per status poll (the captured "adapter Rp" / "adapter PD contract" lines), the held form may not.
  unsigned freshFlips = 0, heldFlips = 0;
  int wasFresh = -1, wasHeld = -1;

  explicit Rig(Nine answer) : nine(answer)
  {
    piano_contract_init(&contract);
    piano_contract_allow_firmware_pdos(&contract, 1);   // piano-power-pdo-mca=1
    piano_contract_allow_canon(&contract, 1);           // piano-power-pdo-canon=1
    piano_mca_init(&m, 1, 1);
    piano_mca_clamp_pdos(&m, 1);
    LinkOptions o;                 // PianoPower::start with the installed boot's defaults (args-governed-defaults.txt)
    o.strictContract = o.sourceMax = o.writes = true;
    o.hv = 1; o.rp = o.ramp = true; o.rpMax = 3000; o.health = false; o.kick = true;
    o.hvOrder = o.hvCaps = o.qc = o.fvHot = o.stockTable = o.hvParity = o.awake = true;

    o.mippsRequired = true;        // always, in the kext
    link.configure(m, o);
    piano_mca_link(&m, 1);
    m.board_allowed = 1; m.board_done = 7;   // the board configuration is through (not part of this capture's question)
    piano_contract_link(&contract, 1);
    alerts.sampled(0x1e);
    skin.version = PIANO_SKIN_TEMPS_VERSION; skin.virtual_valid = 1; skin.virtual_milli_c = 36000;
    board.version = PIANO_BOARD_TEMPS_VERSION; board.valid = 15; board.state = PIANO_BOARD_TEMPS_RUNNING;
    for (unsigned i = 0; i < 4; ++i) board.milli_c[i] = 36000;
    board.milli_c[PIANO_BOARD_TEMP_BATTERY] = 44700;   // "PianoThermal: ... battery 44.7 C (ADC + PianoPower)"
    for (auto &g : packs) {
      g.ok = true; g.socPct = cap::kSocPct; g.tempDeciC = cap::kGaugeDeciC; g.voltageMv = cap::kPackMv; g.currentMa = -1650;
      g.fullMah = 4400; g.remainingMah = 1940;
    }
    props[PIANO_MCA_ICL] = 100; props[PIANO_MCA_CHARGE_ENABLE] = 1; props[PIANO_MCA_TERM_VOLT] = 4400;
    props[PIANO_MCA_TBAT] = uint32_t(cap::kTbatC); props[PIANO_MCA_PD_STATE] = 1; props[PIANO_MCA_STATUS] = 3;  // model the 3.3 A charging gauge pair
  }

  // ---- the source and the firmware's readings
  uint32_t busMa() const
  {
    if (!busMv) return 0;
    const uint32_t icl = props.count(PIANO_MCA_ICL) ? props.at(PIANO_MCA_ICL) : 100;
    // captured: 397 mA at the 100 mA limit, 2734 mA at the 3000 mA limit; between and at 9 V the limit itself (a model)
    return icl <= 100 ? cap::kBusLightMa : sourceMv == 9000 ? icl : icl >= 3000 ? cap::kBusLoadedMa : icl;
  }
  void measure()
  {
    const uint32_t ma = busMa();
    if (!sourceMv) busMv = 0;
    else if (sourceMv == 9000) busMv = 9000 - ma / 10;   // a model: 0.1 Ohm
    else busMv = cap::kBusLightMv - (ma > cap::kBusLightMa ? (ma - cap::kBusLightMa) * (cap::kBusLightMv - cap::kBusLoadedMv) /
                                                             (cap::kBusLoadedMa - cap::kBusLightMa) : 0);
    props[PIANO_MCA_BUS_VOLTAGE] = busHidden ? 0 : busMv * 1000;
    props[PIANO_MCA_BUS_CURRENT] = busHidden ? 0 : ma * 1000;
    props[PIANO_MCA_AICL_STATUS] = props[PIANO_MCA_ICL];
  }
  void setList(const uint32_t (*l)[3], unsigned n)
  {
    listN = n;
    for (unsigned i = 0; i < 7; ++i) for (unsigned k = 0; k < 3; ++k) list[i][k] = i < n ? l[i][k] : 0;
    for (unsigned i = 0; i < n; ++i) if (list[i][0] != list[i][1] && !ranges9) list[i][1] = 5900;
  }
  void push(uint64_t at, bool ucsi, const uint8_t *data, uint32_t length)
  {
    Frame f{at, ucsi, std::vector<uint8_t>(data, data + length)};
    size_t i = inbox.size();
    while (i && inbox[i - 1].at > at) --i;
    inbox.insert(inbox.begin() + long(i), f);
  }
  void ucsiNotify(uint64_t at)
  {
    if (!notifications) return;
    uint8_t n[24] = {};
    put32(n, PIANO_CONTRACT_OWNER); put32(n + 4, 2); put32(n + 8, PIANO_CONTRACT_NOTIFY);
    push(at, true, n, sizeof n);
  }
  void mcaNotify(uint64_t at, uint32_t id)
  {
    uint8_t n[272] = {};   // "mca: notification id 0 data 0 (272 bytes ...)"
    put32(n, PIANO_MCA_OWNER); put32(n + 4, PIANO_MCA_TYPE_NOTIFY); put32(n + 12, id);
    push(at, false, n, sizeof n);
  }
  // A change at the connector: the status the PPM reports from now on, announced the way a PPM does (CCI's connector field and
  // a notification; the status change bits are a model, see the header).
  void connector(bool connected, bool pd, uint32_t newRdo, uint16_t change)
  {
    statusFlags = (connected ? 1u << 19 : 0) | (connected ? (pd ? 3u : 5u) : 0u) << 16;   // sink; PD, else Type-C 3.0 A
    rdo = pd ? newRdo : 0;
    statusChange = change;
    connectorChange = true;
    ucsiNotify(now + 2);
  }

  // The source back at 5 V by itself (a model), the request then read as the capture's 5 V one (0x130280a0).
  void dropToFive()
  {
    sourceMv = 5000; renegAt = 0;
    connector(true, true, cap::kRdoBackAt5, 0x60);
    mcaNotify(now + 1, 0);
  }

  // ---- 0x800b: the PPM (UCSI 1.1, bmOptionalFeatures 0: no PDO details, as this tablet's)
  void ppm(const uint8_t *request, uint32_t length)
  {
    const uint32_t op = le32(request + 8);
    uint8_t r[64] = {};
    put32(r, PIANO_CONTRACT_OWNER); put32(r + 4, 1); put32(r + 8, op);
    if (op == PIANO_CONTRACT_WRITE) {
      CHECK(length == 12 + 48 + 4);
      control = le32(request + 20) | uint64_t(le32(request + 24)) << 32;
      const unsigned command = control & 255;
      if (command == 1) {cci = 1u << 27; notifications = false; connectorChange = false;}
      else if (command == 4) {
        cci = 1u << 29;
        if (control & (1ull << 16)) connectorChange = false;
      } else if (command == 5) {cci = 1u << 31; notifications = (control >> 16) != 0;}
      else if (command == 6) cci = 1u << 31 | 16u << 8;
      else if (command == 0x12) cci = 1u << 31 | 9u << 8;
      else cci = 1u << 31 | 1u << 30;   // an error: nothing else is ever sent
      push(now + 3, true, r, 16);
      ucsiNotify(now + 4);
      return;
    }
    if (ppmSilent) return;
    r[12] = 0x10; r[13] = 1;
    put32(r + 16, cci | (connectorChange ? 1u << 1 : 0));
    put32(r + 20, uint32_t(control)); put32(r + 24, uint32_t(control >> 32));
    const unsigned command = control & 255;
    if (command == 6) {put32(r + 28, 0x4046); r[32] = 1;}
    else if (command == 0x12) {put32(r + 28, statusFlags | statusChange); put32(r + 32, rdo);}
    push(now + 3, true, r, sizeof r);
  }

  // ---- 0x800a: the charger firmware
  uint64_t answerMs() const {return mippsBusy ? busyAnswerMs : 6;}
  void firmware(const uint8_t *request)
  {
    const uint32_t op = le32(request + 8), prop = le32(request + 12), seq = le32(request + 16);
    uint8_t r[PIANO_MCA_RESPONSE_BYTES] = {};
    put32(r, PIANO_MCA_OWNER); put32(r + 4, PIANO_MCA_TYPE_REQUEST); put32(r + 8, op); put32(r + 12, prop); put32(r + 20, seq);
    if (op == PIANO_MCA_OP_READ) {
      if (prop == PIANO_MCA_BUS_VOLTAGE || prop == PIANO_MCA_BUS_CURRENT) measure();
      if (prop == PIANO_MCA_PDOS) {
        for (unsigned i = 0; i < 7; ++i) for (unsigned k = 0; k < 3; ++k) put32(r + 24 + 4 * (3 * i + k), list[i][k]);
      } else if (prop == PIANO_MCA_CHARGE_ENABLE || prop == PIANO_MCA_INPUT_SUSPEND || prop == PIANO_MCA_AICL_ENABLE) {
        r[24] = uint8_t(props.count(prop) ? props[prop] : 0);
      } else if (prop == PIANO_MCA_TERM_VOLT) {
        // "float (0x2007) 5200 = 4400 mV": written in mV, read back in the firmware's raw unit
        put32(r + 24, piano_charge_fv_raw(props[prop]));
      } else put32(r + 24, props.count(prop) ? props[prop] : 0);
      push(now + answerMs(), false, r, sizeof r);
      return;
    }
    const bool oneByte = prop == PIANO_MCA_CHARGE_ENABLE || prop == PIANO_MCA_AICL_ENABLE || prop == PIANO_MCA_RERUN_AICL ||
                         prop == PIANO_MCA_RESTART_AICL;
    const uint32_t value = oneByte ? request[20] : le32(request + 20);
    uint32_t retcode = 0;
    if (prop == PIANO_MCA_PD_FIXED && value == 9000) {
      if (nine == NineRefused) retcode = 1;
      else if (nine == NineCaptured) {
        sourceMv = 9000;
        renegAt = now + answerMs() + cap::kNineRenegAfterMs; renegRdo = cap::kRdoFixed9;
      } else if (nine == NineSilent) {
        sourceMv = 9000; rdo = cap::kRdoFixed9;
      } else if (nine != NineIgnored) {
        sourceMv = 9000;
        // NineObject2 (a model): the source's fixed 9 V object is wire object 2, asked for with the list's 3000 mA, as the
        // captured 5 V request was (0x1304b12c). NineUnmapped (a model): the RDO the observer reads stays undecodable.
        connector(true, true, nine == NineObject2 ? (2u << 28 | 300u << 10 | 300u) : (6u << 28 | 300u << 10 | 300u), 0x60);
        mcaNotify(now + 30, 0);
      }
    } else if (prop == PIANO_MCA_PPS && value >> 16 == 450) {
      // a model: the request read changes as late as the captured one did after 0x21018, and stays the firmware's object 7
      if (pps == PpsRefused) retcode = 1;
      else {
        if (sourceMv != 9000 && pps == PpsNamed) {
          renegAt = now + answerMs() + cap::kNineRenegAfterMs; renegRdo = 7u << 28 | 450u << 9 | (value & 0xffff);
        }
        sourceMv = 9000;
      }
    } else if (prop == PIANO_MCA_PD_FIXED && value == 5000 && sourceMv == 9000 && nine == NineCaptured) {
      sourceMv = 5000;
      renegAt = now + answerMs() + cap::kFiveRenegAfterMs; renegRdo = cap::kRdoBackAt5;
    } else if (prop == PIANO_MCA_PD_FIXED && value == 5000 && sourceMv == 9000 && nine == NineSilent) {
      sourceMv = 5000; rdo = cap::kRdoBackAt5;
    } else if (prop == PIANO_MCA_PD_FIXED && value == 5000 && sourceMv == 9000) {
      sourceMv = 5000;
      connector(true, true, cap::kRdoFixed5, 0x60);
      mcaNotify(now + 30, 0);
    }
    if (!retcode) props[prop] = value;
    // Model the charging response to a successful restart. The fixture
    // supplies the gauge load, but no sequence of charger-status reads.
    // A stop reads 7, disabled (ChargerWdog.h: full-on -> disabled at every stop of ours).
    if (!retcode && prop == PIANO_MCA_CHARGE_ENABLE) props[PIANO_MCA_STATUS] = value ? 3 : 7;
    put32(r + 16, retcode);
    writes.push_back({now - plug, prop, value, busMv});
    push(now + answerMs(), false, r, sizeof r);
  }

  // ---- the owner's worker (PianoPower::work / pumpMca / stepPolicy)
  LinkView view()
  {
    LinkView v;
    v.nowMs = now; v.chargerPdUp = true; v.chargerPdUpMs = 1;
    v.contract = &contract; v.safetyFresh = true; v.cpOff = true; v.dtpt = alerts.active();
    v.packs = packs; v.packsFresh = true; v.packsMs = now; v.board = &board; v.skin = &skin;
    port.ok = !portBlind; port.attached = port.sourceSeen = sourceMv != 0; port.cc = sourceMv ? 2 : 0; port.rpBits = sourceMv ? 0x2 : 0;
    v.port = &port;   // "a source is attached (charger present) on CC2, Rp bits 0x2 (3000 mA)"
    v.mippsBusy = mippsBusy; v.mippsPending = mippsBusy; v.mippsCurrent = mippsCurrent; v.mippsFailed = mippsFailed;
    return v;
  }
  // PianoPower::stepPolicy: a decision that is due takes its own safety sample first (sampleSafety, GaugeAlerts::sampled).
  void sampleSafety()
  {
    uint32_t reads = alertReads;
    if (alertMisses) {--alertMisses; reads = alertMissReads; ++missedSamples;}
    ++safetySamples;
    alerts.beginSample();
    alerts.sampled(reads, now);
  }
  void stepPolicy()
  {
    LinkOutcome o;
    const unsigned queued = m.queued;
    if (plug && link.due(m, view())) sampleSafety();
    link.step(m, view(), o);
    if (!o.decided || !plug) return;
    (void)queued;
    decisions.push_back({now - plug, link.plan.icl_ma, link.plan.fcc_ma, link.st.hv, link.plan.ladder, link.plan.fallback,
                         uint8_t((link.in.valid & PIANO_CHG_IN_CONTRACT) ? link.in.contract_object : 0),
                         uint8_t((link.in.valid & PIANO_CHG_IN_PD_UNMAPPED) ? link.in.rdo_object : 0),
                         link.in.contract_notify_pending, link.plan.cls});
    if (std::getenv("XR_TRACE"))
      std::printf("  %6llu ms  icl %4u fcc %4u hv %u ladder %u fallback %u contract-object %u unmapped %u notify %u bus %u type %d "
                  "queued %u pending %#x set %u/%u rb %d ramp %u/%u w%u\n",
                  (unsigned long long)(now - plug), link.plan.icl_ma, link.plan.fcc_ma, link.st.hv, link.plan.ladder,
                  link.plan.fallback, decisions.back().contract, decisions.back().unmapped, decisions.back().notify,
                  link.in.bus_mv, link.in.type, m.queued, link.st.pending, link.st.icl_set, link.st.fcc_set, link.in.icl_ma,
                  link.plan.ramp_ma, link.plan.ramp_target_ma, link.plan.ramp_wait);
  }
  void offer(bool cycleComplete)
  {
    const bool ready = piano_mca_has(&m, McaPdos) && piano_mca_has(&m, McaPdState) && m.value[McaPdState] == 2 && m.pdos;
    piano_contract_sample_pdos(&contract, m.pdo, m.pdos, ready, cycleComplete);
  }
  void pass()
  {
    if (renegAt && now >= renegAt) {
      renegAt = 0;
      connector(true, true, renegRdo, 0x60);
      mcaNotify(now + 1, 0);
    }
    while (!inbox.empty() && inbox.front().at <= now) {
      const Frame f = inbox.front();
      inbox.erase(inbox.begin());
      if (f.ucsi) {link.receiveContract(m, contract, now, f.data.data(), uint32_t(f.data.size())); continue;}
      const int r = piano_mca_receive(&m, f.data.data(), uint32_t(f.data.size()));
      if (r == McaNotified) batteryRefreshOnNotification(cycleStarted, cycleDue);   // as the worker does
      if (r == McaAnswer || r == McaCycleDone || r == McaWritten) requestDue = 0;
      if (r == McaWritten) link.answered(m, now);
      if (contract.pdo_fallback && (r == McaCycleDone || (r == McaAnswer && m.sent_property == PIANO_MCA_PDOS))) offer(r == McaCycleDone);
    }
    {
      const int fresh = piano_contract_fresh(&contract, now) != 0, held = piano_contract_held(&contract, now) != 0;
      if (wasFresh >= 0 && fresh != wasFresh) ++freshFlips;
      if (wasHeld >= 0 && held != wasHeld) ++heldFlips;
      wasFresh = fresh; wasHeld = held;
    }
    if (requestDue && now >= requestDue) {link.timeout(m); requestDue = 0;}
    if (now >= cycleDue) {cycleStarted = now; piano_mca_refresh(&m); cycleDue = now + 5000;}
    stepPolicy();
    uint8_t out[PIANO_CONTRACT_REQUEST_MAX];
    if (now >= contractRefresh || (!pollOnly && link.contractBehindBus(m, contract))) {piano_contract_refresh(&contract); contractRefresh = now + 5000;}
    const uint32_t n = piano_contract_next(&contract, now, out);
    if (n) ppm(out, n);
    const unsigned before = m.queued;
    if (link.checkContract(m, contract, now)) {
      cancelled += before - m.queued;
      if (mippsBusy && now - plug < cap::kRenegMs) cancelledInExchange += before - m.queued;
      stepPolicy();
    }
    if (requestDue) return;
    if (link.checkPdAuth(m, mippsCurrent, mippsFailed)) stepPolicy();
    uint8_t request[PIANO_MCA_REQUEST_BYTES];
    if (piano_mca_next(&m, request)) {
      firmware(request);
      link.sent(m);
      requestDue = now + (m.sent_write ? 3000 : 1000) + (mippsBusy ? busyAnswerMs : 0);
    }
  }
  void runTo(uint64_t sincePlug) {for (; now < plug + sincePlug; ++now) pass();}

  // ---- the captured sequence
  void idle() {for (; now < 8000; ++now) pass(); CHECK(contract.initialized && contract.status_valid && !contract.connected);}
  void attach()
  {
    plug = now;
    sourceMv = 5000;
    props[PIANO_MCA_REAL_TYPE] = uint32_t(cap::kTypeAttach);
    connector(true, false, 0, 0x4000);
    mcaNotify(now + 1, 0);
    busHidden = true;
    runTo(cap::kPdMs - 17);
    busHidden = false;
    mcaNotify(now, 0);
    runTo(cap::kPdMs);
    props[PIANO_MCA_REAL_TYPE] = uint32_t(cap::kTypePd);
    props[PIANO_MCA_PD_STATE] = 2;
    setList(cap::kListAttach, 2);
    connector(true, true, cap::kRdoFixed5, 0x60);
    mcaNotify(now + 1, 0);
    runTo(cap::kMippsStartMs);
    // "MiPPS: authentication started" (captured 16 ms after the contract). The owner now starts it once the 5 V limits are
    // in the firmware (ChargeLink::authMayStart, PianoPower::mippsEligibleNow); the exchange then takes the captured 28 s.
    while (!link.authMayStart(m, now)) {pass(); ++now;}
    mippsStartedMs = now - plug;
    icl_at_mipps = props[PIANO_MCA_ICL];
    mippsBusy = true;
    link.requestDecision();
  }
  void exchange()
  {
    runTo(cap::kRenegMs);
    // the firmware renegotiates by itself during the exchange: the RDO the observer reads is 0x7301f441 from here on
    connector(true, true, cap::kRdoAfterMipps, 0x60);
    mcaNotify(now + 1, 0); mcaNotify(now + 2, 2);
    runTo(cap::kMippsDoneMs);
    mippsBusy = false; mippsCurrent = true;   // "MiPPS: verified (adapter 0xa661)"
    if (proven) props[PIANO_MCA_PD_VERIFIED] = 1;   // a model: the engine's own write of 1 reads back (never logged)
    link.requestDecision();
    cycleDue = now + 500;
    runTo(cap::kListVerifiedMs);
    setList(cap::kListVerified, 4);
    props[PIANO_MCA_REAL_TYPE] = uint32_t(cap::kTypeVerified);
    mcaNotify(now + 1, 0);
  }

  // ---- what the replay is judged by
  unsigned flips(uint64_t from, uint64_t to) const   // changes of the planned input limit between consecutive decisions
  {
    unsigned n = 0; uint32_t last = 0; bool have = false;
    for (const Decision &d : decisions) {
      if (d.ms < from || d.ms >= to) continue;
      if (have && d.icl != last) ++n;
      last = d.icl; have = true;
    }
    return n;
  }
  unsigned clsFlips(uint64_t from, uint64_t to) const   // changes of the planned class
  {
    unsigned n = 0; uint8_t last = 0; bool have = false;
    for (const Decision &d : decisions) {
      if (d.ms < from || d.ms >= to) continue;
      if (have && d.cls != last) ++n;
      last = d.cls; have = true;
    }
    return n;
  }
  unsigned ladderFlips(uint64_t from, uint64_t to) const
  {
    unsigned n = 0; uint8_t last = 0; bool have = false;
    for (const Decision &d : decisions) {
      if (d.ms < from || d.ms >= to) continue;
      if (have && d.ladder != last) ++n;
      last = d.ladder; have = true;
    }
    return n;
  }
  // A plan that goes somewhere and straight back: the limits or the class of a decision differ from the one before and
  // equal the one before that (what the tablet did on every status poll).
  unsigned thrash(uint64_t from, uint64_t to) const
  {
    unsigned n = 0;
    for (size_t i = 2; i < decisions.size(); ++i) {
      const Decision &a = decisions[i - 2], &b = decisions[i - 1], &d = decisions[i];
      if (a.ms < from || d.ms >= to) continue;
      const bool ab = a.icl != b.icl || a.fcc != b.fcc || a.cls != b.cls;
      const bool ad = a.icl != d.icl || a.fcc != d.fcc || a.cls != d.cls;
      n += ab && !ad;
    }
    return n;
  }
  uint32_t minIcl(uint64_t from, uint64_t to) const
  {
    uint32_t v = 0xffffffffu;
    for (const Decision &d : decisions) if (d.ms >= from && d.ms < to && d.icl < v) v = d.icl;
    return v;
  }
  int64_t firstWrite(uint32_t property, uint32_t value, uint64_t from = 0) const
  {
    for (const Write &w : writes) if (w.ms >= from && w.property == property && w.value == value) return int64_t(w.ms);
    return -1;
  }
  unsigned count(uint32_t property, uint64_t from = 0) const
  {
    unsigned n = 0;
    for (const Write &w : writes) n += w.ms >= from && w.property == property;
    return n;
  }
  uint32_t maxWritten(uint32_t property, uint64_t from = 0) const
  {
    uint32_t v = 0;
    for (const Write &w : writes) if (w.ms >= from && w.property == property && w.value > v) v = w.value;
    return v;
  }
  // The limits no scenario may pass, whatever the source does: the codec's and the policy's allowlists took every write
  // (ChargeLink::step refuses otherwise), no pump, PPS or QC word, the float one of the buck's, the currents within the caps.
  void limits() const
  {
    unsigned more = 0;
    for (const Write &w : writes) {
      if (w.property == PIANO_MCA_ICL) CHECK(w.value >= 100 && w.value <= 3000 && (w.busMv < 6000 || w.value <= PIANO_CHG_ICL_ABS_MAX));
      if (w.property == PIANO_MCA_FCC) CHECK(w.value >= 100 && w.value <= 4000);
      if (w.property == PIANO_MCA_PD_FIXED) CHECK(w.value == 5000 || w.value == 9000);
      if (w.property == PIANO_MCA_TERM_VOLT) CHECK(w.value == 4400 || w.value == 4480 || w.value == 4060 || w.value == 4500);
      // the one PPS word: more current from the fixed 9 V in force (33.2), which this replay's firmware does not act on
      CHECK(w.property != PIANO_MCA_PPS || (ranges9 && w.value == piano_charge_pps_word(9000, 3000)) || (w.value == piano_charge_fixed_ma_word(3000) && w.busMv >= 8000 && ++more == 1));
      CHECK(w.property != PIANO_MCA_QC_VOLT && w.property != PIANO_MCA_QC_PULSE &&
            w.property != PIANO_MCA_CP_STATE && w.property != PIANO_MCA_INPUT_SUSPEND);
    }
    CHECK(!link.refusedTotal);
  }
};

static void summary(const char *name, const Rig &r)
{
  std::printf("%s: %zu decisions, %zu writes, %u cancelled; MiPPS window: %u input-limit flips, lowest plan %u mA, "
              "firmware input limit %u mA; 9 V asked at %lld ms; end: bus %u mV, input limit %u mA, charge current %u mA, hv %u, "
              "fallback %u\n",
              name, r.decisions.size(), r.writes.size(), r.cancelled, r.flips(cap::kMippsStartMs + 200, cap::kRenegMs),
              r.minIcl(cap::kMippsStartMs + 200, cap::kRenegMs), r.maxWritten(PIANO_MCA_ICL, 0),
              (long long)r.firstWrite(PIANO_MCA_PD_FIXED, 9000), r.busMv, r.props.at(PIANO_MCA_ICL),
              r.props.count(PIANO_MCA_FCC) ? r.props.at(PIANO_MCA_FCC) : 0, r.link.st.hv, r.link.plan.fallback);
}

// The captured part, the same for every answer to the 9 V request: no oscillation while MiPPS runs, the 5 V contract's own
// current from the first seconds, 9 V asked within seconds of the verification.
static void captured(Rig &r)
{
  r.idle();
  r.attach();
  r.exchange();
  // (a) the 24 s of the exchange: the tablet planned 500 / 100 mA in turn, 43 times, and the firmware stayed at 100 mA
  CHECK(r.flips(cap::kMippsStartMs + 200, cap::kRenegMs) <= 2);
  CHECK(r.minIcl(cap::kMippsStartMs + 200, cap::kRenegMs) >= 500);
  // the contract decision's first input step is in the firmware before the exchange starts, and the start waits at most 3 s
  CHECK(r.icl_at_mipps >= 500 && r.mippsStartedMs >= cap::kMippsStartMs && r.mippsStartedMs <= 3000);
  CHECK(r.cancelledInExchange == 0);            // a notification no longer throws the queued limits away
  CHECK(r.firstWrite(PIANO_MCA_PD_FIXED, 9000) < 0 || r.firstWrite(PIANO_MCA_PD_FIXED, 9000) >= int64_t(cap::kMippsDoneMs));
  CHECK(r.count(PIANO_MCA_PD_FIXED, 0) == 0 || r.firstWrite(PIANO_MCA_PD_FIXED, 9000) >= 0);
  // the object-7 state as captured: a fresh PD sink status whose RDO maps to nothing
  r.runTo(cap::kListVerifiedMs + 300);
  CHECK(r.contract.rdo == cap::kRdoAfterMipps || r.link.st.hv != PIANO_CHG_HV_OFF);
}

static void nineVolts(Nine answer, const char *name)
{
  Rig r(answer);
  captured(r);
  r.runTo(cap::kListVerifiedMs + 30000);
  summary(name, r);
  const int64_t asked = r.firstWrite(PIANO_MCA_PD_FIXED, 9000);
  // (b) fixed 9 V is asked for from the firmware's list, within 10 s of the verification (the tablet: never)
  CHECK(asked >= int64_t(cap::kMippsDoneMs) && asked < int64_t(cap::kMippsDoneMs) + 10000);
  // the barrier before it: the reduced input and charge currents were in the firmware when the request went out
  uint32_t icl = 100, fcc = 500;
  for (const Write &w : r.writes) {
    if (int64_t(w.ms) > asked) break;
    if (w.property == PIANO_MCA_ICL) icl = w.value;
    if (w.property == PIANO_MCA_FCC) fcc = w.value;
  }
  CHECK(icl <= 1600 && fcc <= 4000);
  r.limits();
  switch (answer) {
  case NineObject2:
    CHECK(r.link.st.hv == PIANO_CHG_HV_ON && r.busMv >= 8000 && r.contract.valid && r.contract.mv == 9000 && r.contract.object == 2);
    CHECK(r.count(PIANO_MCA_PD_FIXED) == 1);
    // 9 V asked from the firmware's list, as the 5 V request could not be decoded: the 1600 mA row, and no more is asked (33.2)
    CHECK(r.props[PIANO_MCA_ICL] == 1600 && !r.count(PIANO_MCA_PPS));
    break;
  case NineUnmapped:
    CHECK(r.link.st.hv == PIANO_CHG_HV_ON && r.busMv >= 8000 && !r.contract.valid);
    CHECK(r.count(PIANO_MCA_PD_FIXED) == 1);
    CHECK(r.props[PIANO_MCA_ICL] == 1600);   // no decoded request: the stock fixed row (the reference's fallback)
    break;
  case NineIgnored: case NineRefused:
    // never above 5 V: the 5 V row, and 9 V asked for again in growing steps (at once, then 15 s apart and doubling)
    CHECK(r.link.st.hv != PIANO_CHG_HV_ON && r.busMv < 6000);
    std::printf("  voltage requests: %u\n", r.count(PIANO_MCA_PD_FIXED));
    CHECK(r.count(PIANO_MCA_PD_FIXED) <= 12);
    break;
  case NineCaptured: case NineSilent: break;   // judged by capturedNine()
  }
  // steady from here: no further voltage writes, no flapping input limit
  const size_t volts = r.count(PIANO_MCA_PD_FIXED);
  r.runTo(cap::kListVerifiedMs + 60000);
  if (answer == NineIgnored || answer == NineRefused) {
    CHECK(r.count(PIANO_MCA_PD_FIXED) <= volts + 8 && r.link.st.hv_fails >= 2);
    r.limits();
    return;
  }
  CHECK(r.count(PIANO_MCA_PD_FIXED) == volts);
  CHECK(r.flips(cap::kListVerifiedMs + 30000, cap::kListVerifiedMs + 60000) <= 1);
  r.limits();
}

// The safety limits stay where they were, from the captured state.
static void safety()
{
  {   // a pack at 46.5 C: 9 V all the same (stock's row goes to 48 C)
    Rig r(NineObject2);
    for (auto &g : r.packs) g.tempDeciC = 465;
    r.board.milli_c[PIANO_BOARD_TEMP_BATTERY] = 46500;
    captured(r);
    r.runTo(cap::kListVerifiedMs + 30000);
    summary("pack at 46.5 C", r);
    CHECK(r.link.st.hv == PIANO_CHG_HV_ON && r.props[PIANO_MCA_ICL] == 1600);
    r.limits();
  }
  {   // ... and a 9 V session in force goes back to 5 V when the pack reaches 55 C (stock's end of charging)
    Rig r(NineObject2);
    captured(r);
    r.runTo(cap::kListVerifiedMs + 30000);
    CHECK(r.link.st.hv == PIANO_CHG_HV_ON);
    for (auto &g : r.packs) g.tempDeciC = 555;
    r.board.milli_c[PIANO_BOARD_TEMP_BATTERY] = 55500;
    r.runTo(cap::kListVerifiedMs + 50000);
    summary("pack passes 55 C at 9 V", r);
    CHECK(r.busMv < 6000 && r.firstWrite(PIANO_MCA_PD_FIXED, 5000) > 0 && r.link.st.hv != PIANO_CHG_HV_ON);
    r.limits();
  }
  {   // a cool pack (35 C): the same request, and the 9 V input at the stock fixed row
    Rig r(NineObject2);
    for (auto &g : r.packs) g.tempDeciC = 350;
    r.board.milli_c[PIANO_BOARD_TEMP_BATTERY] = 35000;
    r.props[PIANO_MCA_TBAT] = 35;
    captured(r);
    r.runTo(cap::kListVerifiedMs + 30000);
    CHECK(r.link.st.hv == PIANO_CHG_HV_ON && r.props[PIANO_MCA_ICL] == 1600);
    r.runTo(cap::kListVerifiedMs + 90000);   // the charge current's own 30 s raise steps, as on every 9 V session
    summary("pack at 35 C", r);
    CHECK(r.link.st.hv == PIANO_CHG_HV_ON && r.props[PIANO_MCA_ICL] == 1600 && r.props[PIANO_MCA_FCC] >= 3000);
    r.limits();
  }
  {   // A disabled PMIC after negotiation recovers at 5 V and requalifies.
    Rig r(NineObject2);
    captured(r);
    r.runTo(cap::kListVerifiedMs + 30000);
    CHECK(r.link.st.hv == PIANO_CHG_HV_ON);
    r.props[PIANO_MCA_STATUS] = 7;
    r.runTo(cap::kListVerifiedMs + 90000);
    CHECK(r.firstWrite(PIANO_MCA_PD_FIXED, 5000) > 0);
    CHECK(r.link.st.hv_left_why == PIANO_CHG_FALLBACK_HEALTH && r.link.st.hv_left_status == 7 && r.link.st.hv_left_enable == 1);
    CHECK(r.firstWrite(PIANO_MCA_CHARGE_ENABLE, 0) > r.firstWrite(PIANO_MCA_PD_FIXED, 5000));
    CHECK(r.firstWrite(PIANO_MCA_CHARGE_ENABLE, 1) > r.firstWrite(PIANO_MCA_CHARGE_ENABLE, 0));
    CHECK(!r.link.st.recover_5v && r.link.st.hv == PIANO_CHG_HV_ON);
    r.limits();
  }
  {   // the connector at 60 C or more: the input at 100 mA and back to 5 V, as before
    Rig r(NineObject2);
    captured(r);
    r.runTo(cap::kListVerifiedMs + 30000);
    r.board.milli_c[PIANO_BOARD_TEMP_CONNECTOR] = 61000;
    r.runTo(cap::kListVerifiedMs + 50000);
    summary("connector at 61 C", r);
    CHECK(r.props[PIANO_MCA_ICL] == 100 && r.busMv < 6000 && r.firstWrite(PIANO_MCA_PD_FIXED, 5000) > 0);
    r.limits();
  }
  {   // the exchange never finishes: no voltage request at all, the 5 V limits steady
    Rig r(NineObject2);
    r.idle(); r.attach();
    r.runTo(60000);
    summary("exchange never ends", r);
    CHECK(r.count(PIANO_MCA_PD_FIXED) == 0 && r.busMv < 6000);
    CHECK(r.flips(cap::kMippsStartMs + 200, 60000) <= 2);
  }
  {   // 0x21010 does not read 1 after the exchange (a model of the unlogged read-back): the adapter is not proven, 5 V
    Rig r(NineObject2);
    r.proven = false;
    captured(r);
    r.runTo(cap::kListVerifiedMs + 30000);
    summary("0x21010 not 1", r);
    CHECK(r.count(PIANO_MCA_PD_FIXED) == 0 && r.busMv < 6000 && r.props[PIANO_MCA_ICL] == 1800);
  }
  {   // the firmware answers at its usual speed through the exchange (the slow answers are an inference): the same result
    Rig r(NineObject2);
    r.busyAnswerMs = 6;
    captured(r);
    r.runTo(cap::kListVerifiedMs + 30000);
    summary("fast answers in the exchange", r);
    CHECK(r.link.st.hv == PIANO_CHG_HV_ON && r.busMv >= 8000);
    r.limits();
  }
}

// The second capture: what the firmware really answers. 9 V holds through the firmware's own renegotiation (the tablet: "9 V
// not reached, lost or refused: 5 V until the source is detached" 28 ms before the fixed 9 V request was read), and the
// observer's status polls change nothing afterwards.
static void capturedNine(bool cool)
{
  Rig r(NineCaptured);
  if (cool) {   // the second capture's pack: "battery 34.4 C (ADC + PianoPower)", "tbat 32 C"
    for (auto &g : r.packs) g.tempDeciC = 344;
    r.board.milli_c[PIANO_BOARD_TEMP_BATTERY] = 34400;
    r.props[PIANO_MCA_TBAT] = 32;
  }
  captured(r);
  r.runTo(cap::kListVerifiedMs + 60000);
  summary(cool ? "9 V as captured, the pack at 34.4 C" : "9 V as captured (request unchanged 4 s, connector change, fixed 9 V request)", r);
  const int64_t asked = r.firstWrite(PIANO_MCA_PD_FIXED, 9000);
  CHECK(asked >= int64_t(cap::kMippsDoneMs) && asked < int64_t(cap::kMippsDoneMs) + 10000);
  // the captured order was replayed: a decision at 9 V with no request at all (the emptied snapshot), then the decoded one
  bool emptied = false, decoded = false;
  for (const Decision &d : r.decisions) {
    if (int64_t(d.ms) <= asked) continue;
    if (d.hv == PIANO_CHG_HV_ON && !d.contract && !d.unmapped && !d.notify) emptied = true;
    if (emptied && d.contract == 2) decoded = true;
    CHECK(d.hv != PIANO_CHG_HV_BLOCKED && d.hv != PIANO_CHG_HV_OFF);   // never "lost", never latched
    if (int64_t(d.ms) > asked + 1000) CHECK(d.hv == PIANO_CHG_HV_ON && d.icl >= 500);
  }
  CHECK(emptied && decoded);
  CHECK(r.link.st.hv == PIANO_CHG_HV_ON && r.busMv >= 8000);
  CHECK(r.contract.valid && r.contract.rdo == cap::kRdoFixed9 && r.contract.mv == 9000 && r.contract.ma == 1600 && r.contract.object == 2);
  CHECK(r.count(PIANO_MCA_PD_FIXED) == 1);          // one request, no withdrawal
  CHECK(r.props[PIANO_MCA_ICL] == 1600);            // the request's own 1600 mA (and the stock fixed row)
  if (cool) CHECK(r.props[PIANO_MCA_FCC] >= 3000);  // the stock 9 V charge current (2 x the input), no warm row
  // the observer's polls (four notifications each, every 5 s) at 9 V: no change of class, input limit or charge current
  CHECK(r.clsFlips(uint64_t(asked) + 1000, cap::kListVerifiedMs + 60000) == 0);
  CHECK(r.ladderFlips(uint64_t(asked) + 1000, cap::kListVerifiedMs + 60000) == 0);
  CHECK(r.flips(uint64_t(asked) + 1000, cap::kListVerifiedMs + 60000) == 0);
  CHECK(r.count(PIANO_MCA_ICL, uint64_t(asked) + 10000) == 0);
  r.limits();
}

// A 9 V session the source leaves by itself (a model: the bus back at 5 V and the captured 5 V request 0x130280a0 read) is a
// transition, not the end: 5 V is asked for, and 9 V again after the pause (the reference: OFF and re-evaluate).
static void sourceLeavesNine()
{
  Rig r(NineCaptured);
  captured(r);
  r.runTo(cap::kListVerifiedMs + 20000);
  CHECK(r.link.st.hv == PIANO_CHG_HV_ON);
  r.dropToFive();
  r.runTo(cap::kListVerifiedMs + 28000);
  CHECK(r.firstWrite(PIANO_MCA_PD_FIXED, 5000) > 0);
  r.runTo(cap::kListVerifiedMs + 60000);
  summary("the source leaves 9 V by itself once", r);
  CHECK(r.link.st.hv == PIANO_CHG_HV_ON && r.busMv >= 8000 && r.props[PIANO_MCA_ICL] == 1600);
  CHECK(r.count(PIANO_MCA_PD_FIXED) == 3);   // 9 V, 5 V, 9 V
  r.limits();
}

// The state the tablet was left in: 9 V withdrawn, and the firmware's requests after it in the captured order (the 9 V request
// still read for 4.7 s at 5 V, then a new generation with the 5 V request 0x130280a0). The tablet then planned the Type-C
// class and the PD class in turn on every status poll of the observer (219 + 262 policy lines, the charge current written
// 3000 and 1500 mA in turn). The withdrawal here is the pack passing 55 C (the tablet's was the false loss, which no longer
// happens); judged over 30 s of polls: one class, one ladder stage, no plan that goes somewhere and straight back.
static void fiveAfterNineIsQuiet(bool blocked)
{
  Rig r(NineCaptured);
  captured(r);
  r.runTo(cap::kListVerifiedMs + 20000);
  CHECK(r.link.st.hv == PIANO_CHG_HV_ON);
  if (blocked) {r.nine = NineIgnored; r.dropToFive();}   // (a model) the source leaves 9 V and ignores the next request
  else {
    for (auto &g : r.packs) g.tempDeciC = 555;
    r.board.milli_c[PIANO_BOARD_TEMP_BATTERY] = 55500;
  }
  r.runTo(cap::kListVerifiedMs + 70000);
  CHECK(r.link.st.hv != PIANO_CHG_HV_ON && r.busMv < 6000);
  CHECK(r.contract.valid && r.contract.rdo == cap::kRdoBackAt5 && r.contract.ma == 1600);
  const size_t writes = r.writes.size();
  const unsigned cancelledBefore = r.cancelled;
  const uint64_t from = cap::kListVerifiedMs + 70000, to = cap::kListVerifiedMs + 100000;
  r.runTo(to);
  summary(blocked ? "9 V blocked at the captured 5 V contract" : "9 V withdrawn to the captured 5 V contract", r);
  std::printf("  30 s of status polls: %u back-and-forth plans, %u class changes, %u ladder changes, %zu writes\n",
              r.thrash(from, to), r.clsFlips(from, to), r.ladderFlips(from, to), r.writes.size() - writes);
  CHECK(r.clsFlips(from, to) == 0);
  CHECK(r.ladderFlips(from, to) <= (blocked ? 4u : 0u));   // (a request that is ignored is asked again, in growing steps)
  // (an input step whose two writes are answered across a poll may plan the charge current once more: at most two a step)
  CHECK(r.thrash(from, to) <= (blocked ? 6u : 0u));
  CHECK(r.writes.size() - writes <= 8);    // the input steps' own writes
  CHECK(r.cancelled == cancelledBefore);   // and no poll throws one away
  r.limits();
}

// ---- Round 3: the third capture (2026-12-13 20:52-20:56, fixtures: "The third capture").

// 9 V in force on the fixed contract, the observer polling every 5 s. One safety sample does not read pack B's ISC byte
// (SafetyValid 0x17, captured once in 2034 decisions). The tablet withdrew 9 V in that decision (fallback 2) and needed 15 s
// to be back. A read that failed is no observation: nothing is written, the session stays.
static void missedAlertReadKeepsNine()
{
  Rig r(NineCaptured);
  captured(r);
  r.runTo(cap::kListVerifiedMs + 30000);
  CHECK(r.link.st.hv == PIANO_CHG_HV_ON && r.contract.rdo == cap::kRdoFixed9 && r.props[PIANO_MCA_ICL] == 1600);
  const size_t writes = r.writes.size(), decisions = r.decisions.size();
  r.alertMissReads = cap::kSafetyValidMissed & 0x1e; r.alertMisses = 1;
  r.link.requestDecision();
  r.runTo(cap::kListVerifiedMs + 50000);
  summary("one missed alert read at 9 V", r);
  CHECK(r.missedSamples == 1 && r.alerts.holds == 1 && r.decisions.size() > decisions);   // the miss was sampled and decided on
  for (size_t i = decisions; i < r.decisions.size(); ++i)
    CHECK(r.decisions[i].hv == PIANO_CHG_HV_ON && r.decisions[i].fallback == PIANO_CHG_FALLBACK_NONE && r.decisions[i].icl == 1600);
  CHECK(r.count(PIANO_MCA_PD_FIXED) == 1 && r.busMv >= 8000);   // the one 9 V request, no withdrawal
  CHECK(r.writes.size() == writes);
  CHECK(r.alerts.complete() && !r.alerts.held);                  // and the next sample read all four again
  r.limits();
}

// Reads that keep failing are no alarm (the Linux port and stock count a failed read as level 0): 9 V stays. A confirmed alert during the failed reads of the other pack is an alert at once.
static void failingAlertReadsStillGate()
{
  {
    Rig r(NineCaptured);
    captured(r);
    r.runTo(cap::kListVerifiedMs + 30000);
    CHECK(r.link.st.hv == PIANO_CHG_HV_ON);
    r.alertMissReads = cap::kSafetyValidMissed & 0x1e; r.alertMisses = ~0u;
    r.link.requestDecision();
    r.runTo(cap::kListVerifiedMs + 30000 + GaugeAlerts::kKeepMs - 1000);
    CHECK(r.link.st.hv == PIANO_CHG_HV_ON && r.count(PIANO_MCA_PD_FIXED) == 1);          // within the bound: held
    r.runTo(cap::kListVerifiedMs + 30000 + GaugeAlerts::kKeepMs + 12000);
    summary("pack B's alert byte unread for good", r);
    CHECK(r.link.st.hv == PIANO_CHG_HV_ON && r.count(PIANO_MCA_PD_FIXED) == 1);
    CHECK(!r.alerts.complete());
    r.limits();
  }
  {
    Rig r(NineCaptured);
    captured(r);
    r.runTo(cap::kListVerifiedMs + 30000);
    r.alertMissReads = cap::kSafetyValidMissed & 0x1e; r.alertMisses = ~0u;
    r.alerts.isc[0] = 3;                                         // pack A reads level 3 while pack B's byte fails
    r.link.requestDecision();
    r.runTo(cap::kListVerifiedMs + 33000);
    CHECK(r.alerts.active() && r.link.st.hv != PIANO_CHG_HV_ON && r.firstWrite(PIANO_MCA_PD_FIXED, 5000) > 0);
    r.limits();
  }
}

// The status polls (four notifications each, a CCI read 7-8 ms after every one) take nothing away from a validated snapshot:
// what the adapter is published from never changes at 9 V, and no decision is taken for a notification.
static void pollsKeepTheSnapshot()
{
  Rig r(NineCaptured);
  captured(r);
  r.runTo(cap::kListVerifiedMs + 30000);
  CHECK(r.link.st.hv == PIANO_CHG_HV_ON && r.contract.rdo == cap::kRdoFixed9);
  r.freshFlips = r.heldFlips = 0;
  const size_t decisions = r.decisions.size();
  const unsigned samples = r.safetySamples;
  r.runTo(cap::kListVerifiedMs + 60000);
  std::printf("  30 s of status polls at 9 V: strict snapshot %u changes, held snapshot %u; %zu decisions, %u safety samples\n",
              r.freshFlips, r.heldFlips, r.decisions.size() - decisions, r.safetySamples - samples);
  CHECK(r.freshFlips >= 6 * 8 - 8);   // the rig does produce the captured windows (six polls, four notifications each)
  CHECK(r.heldFlips == 0);
  // the 5 s cycle's own and one per new snapshot; the tablet took eight per poll (56 in 30 s, 20:53:54-20:54:24)
  CHECK(r.decisions.size() - decisions <= 14);
  for (size_t i = decisions; i < r.decisions.size(); ++i) CHECK(!r.decisions[i].notify && r.decisions[i].contract == 2);
}

// A real withdrawal (the pack passes 55 C for a while, then cools) and the way back to 9 V, as the tablet went after its false
// one: the request read stays the 9 V one for 4.7 s at 5 V, a new generation with the 5 V request, then after HV_RENEG_MS the
// 500 mA barrier and 9 V asked again. On the tablet a status poll of the observer fell into that barrier (20:53:45.733-.799):
// "PD ... 500 mA (row)" and "DCP/QC ... 1500 mA (Rp, 3000 mA advertised)" planned in turn in its notification windows, six
// ladder lines, five input-limit writes, each window's decision cancelling the barrier's queued writes. Here the poll is put
// where the tablet had it (the moment the barrier starts). Judged from the 5 V contract read to the 9 V request: one class, no
// plan that goes somewhere and straight back, nothing cancelled.
static void wayBackToNineIsQuiet()
{
  Rig r(NineCaptured);
  captured(r);
  r.runTo(cap::kListVerifiedMs + 30000);
  CHECK(r.link.st.hv == PIANO_CHG_HV_ON);
  for (auto &g : r.packs) g.tempDeciC = 555;
  r.board.milli_c[PIANO_BOARD_TEMP_BATTERY] = 55500;
  r.link.requestDecision();
  r.runTo(cap::kListVerifiedMs + 31000);
  const int64_t withdrawn = r.firstWrite(PIANO_MCA_PD_FIXED, 5000);
  CHECK(withdrawn > 0);
  // to the 5 V contract (the firmware's own renegotiation, a real change: decided on as before)
  while (!(piano_contract_held(&r.contract, r.now) && r.contract.rdo == cap::kRdoBackAt5) && r.now < r.plug + 100000) {r.pass(); ++r.now;}
  r.runTo(r.now - r.plug + 300);
  for (auto &g : r.packs) g.tempDeciC = 446;
  r.board.milli_c[PIANO_BOARD_TEMP_BATTERY] = 44700;
  r.link.requestDecision();
  const uint64_t from = r.now - r.plug;
  // the second request goes out behind its barrier at once, and the observer's poll falls right there
  const uint64_t barrier = r.now - r.plug;
  const unsigned cancelledBefore = r.cancelled;
  r.contractRefresh = r.now;
  r.freshFlips = 0;
  while (r.firstWrite(PIANO_MCA_PD_FIXED, 9000, uint64_t(withdrawn)) < 0 && r.now < r.plug + 100000) {r.pass(); ++r.now;}
  const unsigned cancelledAfter = r.cancelled, pollWindows = r.freshFlips;
  r.runTo(cap::kListVerifiedMs + 70000);
  summary("the way back to 9 V after a withdrawal", r);
  const int64_t again = r.firstWrite(PIANO_MCA_PD_FIXED, 9000, uint64_t(withdrawn));
  CHECK(again > int64_t(barrier) && r.link.st.hv == PIANO_CHG_HV_ON && r.busMv >= 8000 && r.props[PIANO_MCA_ICL] == 1600);
  const uint64_t to = uint64_t(again);
  unsigned inBarrier = 0;
  for (const Decision &d : r.decisions) inBarrier += d.ms >= barrier && d.ms < to;
  std::printf("  the way back (%llu-%llu ms, barrier and poll at %llu): %u back-and-forth plans, %u class changes, %u decisions "
              "in the barrier, the 9 V request %lld ms after it started\n", (unsigned long long)from, (unsigned long long)to,
              (unsigned long long)barrier, r.thrash(from, to), r.clsFlips(from, to), inBarrier, (long long)(again - int64_t(barrier)));
  CHECK(pollWindows >= 1);                   // the poll ran in the barrier (its notification windows)
  CHECK(r.clsFlips(from, to) == 0);
  CHECK(r.thrash(from, to) == 0);
  CHECK(cancelledAfter == cancelledBefore);
  CHECK(again - int64_t(barrier) <= 400);    // the barrier's two writes and the request, undisturbed
  for (const Decision &d : r.decisions) if (d.ms >= from && d.ms < to) CHECK(!d.notify && d.contract == 1);
  r.limits();
}

// A real detach at 9 V, told by the observer alone (no PMIC Type-C reading): the notification, the CCI read naming the
// connector 3 ms later, the status. The held snapshot ends with the CCI read, not with its grace; nothing goes up meanwhile.
static void realDetach()
{
  Rig r(NineCaptured);
  captured(r);
  r.runTo(cap::kListVerifiedMs + 30000);
  CHECK(r.link.st.hv == PIANO_CHG_HV_ON && piano_contract_held(&r.contract, r.now));
  r.portBlind = true;
  const uint32_t generation = r.contract.generation;
  const size_t writes = r.writes.size();
  const uint64_t at = r.now - r.plug;
  r.sourceMv = 0; r.props[PIANO_MCA_REAL_TYPE] = 0; r.props[PIANO_MCA_PD_STATE] = 0; r.setList(cap::kListAttach, 0);
  r.connector(false, false, 0, 0x4000);
  r.mcaNotify(r.now + 1, 0);
  uint64_t gone = 0;
  for (; r.now < r.plug + at + 200; ++r.now) {
    r.pass();
    if (!gone && !piano_contract_held(&r.contract, r.now)) gone = r.now - r.plug - at;
  }
  std::printf("  detach: the snapshot was held for %llu ms after the event\n", (unsigned long long)gone);
  CHECK(gone && gone <= 20 && gone < PIANO_CONTRACT_NOTIFY_GRACE_MS);
  CHECK(r.contract.generation != generation);
  r.runTo(at + 8000);
  CHECK(r.contract.status_valid && !r.contract.connected && !r.link.st.attached && r.link.st.hv == PIANO_CHG_HV_OFF);
  for (size_t i = writes; i < r.writes.size(); ++i) {
    if (r.writes[i].property == PIANO_MCA_ICL) CHECK(r.writes[i].value <= 500);
    CHECK(r.writes[i].property != PIANO_MCA_PD_FIXED || r.writes[i].value == 5000);
  }
  for (const Decision &d : r.decisions) if (d.ms > at + 20) CHECK(!d.contract && d.hv != PIANO_CHG_HV_ON);
  r.limits();
}

// A real change of contract: the source goes back to 5 V by itself (the captured 5 V request read). The 9 V snapshot is gone
// with the CCI read that names the connector; the session follows as before (5 V asked, 9 V again after the pause).
static void realChangeToFive()
{
  Rig r(NineCaptured);
  captured(r);
  r.runTo(cap::kListVerifiedMs + 30000);
  CHECK(r.link.st.hv == PIANO_CHG_HV_ON);
  const uint32_t generation = r.contract.generation;
  const uint64_t at = r.now - r.plug;
  r.dropToFive();
  uint64_t gone = 0, five = 0;
  for (; r.now < r.plug + at + 200; ++r.now) {
    r.pass();
    if (!gone && !(piano_contract_held(&r.contract, r.now) && r.contract.mv == 9000)) gone = r.now - r.plug - at;
    if (!five && piano_contract_held(&r.contract, r.now) && r.contract.mv == 5000) five = r.now - r.plug - at;
  }
  std::printf("  change to 5 V: the 9 V snapshot ended %llu ms after the event, the 5 V contract was read at %llu ms\n",
              (unsigned long long)gone, (unsigned long long)five);
  CHECK(gone && gone <= 20 && five && five <= 100 && r.contract.generation != generation);
  for (const Decision &d : r.decisions) if (d.ms > at + 20 && d.ms < at + 200) CHECK(d.hv != PIANO_CHG_HV_ON || d.icl <= 500);
  r.runTo(at + 3000);
  CHECK(r.firstWrite(PIANO_MCA_PD_FIXED, 5000, at) > 0 && r.link.st.hv != PIANO_CHG_HV_BLOCKED);
  r.runTo(at + 40000);
  CHECK(r.link.st.hv == PIANO_CHG_HV_ON && r.busMv >= 8000);   // and back, as sourceLeavesNine()
  r.limits();
}

// A notification whose CCI read is never answered: held for the grace, then not (the policy's own notification rules from
// there), and the transport's 1.5 s bound quarantines the observer as before.
static void unresolvedNotification()
{
  Rig r(NineCaptured);
  captured(r);
  r.runTo(cap::kListVerifiedMs + 30000);
  while (r.contract.stage != PianoContractIdle || r.contract.notify_pending) {r.pass(); ++r.now;}
  CHECK(piano_contract_held(&r.contract, r.now));
  r.ppmSilent = true;
  r.notifications = true; r.ucsiNotify(r.now);
  const uint64_t at = r.now;
  for (; r.now < at + PIANO_CONTRACT_NOTIFY_GRACE_MS - 5; ++r.now) {r.pass(); CHECK(piano_contract_held(&r.contract, r.now));}
  for (; r.now < at + PIANO_CONTRACT_NOTIFY_GRACE_MS + 20; ++r.now) r.pass();
  CHECK(!piano_contract_held(&r.contract, r.now) && !piano_contract_status_held(&r.contract, r.now));
  for (; r.now < at + 2000; ++r.now) r.pass();
  CHECK(r.contract.quarantined && !r.contract.valid);
  r.runTo(r.now - r.plug + 20000);
  CHECK(r.props[PIANO_MCA_ICL] <= 1600);
  r.limits();
}

// 2026-12-31: a charger plugged in with the 80 % limit's hold in force at 88 %, 9 V already on (the hold keeps it), and the limit
// lifted. The enable goes 0 -> 1, and the revision that followed 1.6 s later at the latest (rev 3 -> 4) decided again before 0x2003
// and 0x2001 were read after our write. The policy took the 0 (and the 7, disabled) from before its own write for the
// firmware's own stop and sent the source back to 5 V. Every phase of the read cycle, every distance of the second decision.
static void ownResumeKeepsNine()
{
  unsigned runs = 0, fell = 0, resumed = 0;
  for (unsigned phase = 0; phase < 5000; phase += 500)
    for (unsigned second : {20u, 60u, 200u, 1600u}) {
      Rig r(NineCaptured);
      for (auto &g : r.packs) {g.socPct = 88; g.tempDeciC = 316;}
      r.board.milli_c[PIANO_BOARD_TEMP_BATTERY] = 31600;
      r.props[PIANO_MCA_TBAT] = 31;
      captured(r);
      r.runTo(cap::kListVerifiedMs + 20000);
      piano_charge_config_transaction(&r.link.cfg, 1, 80, 75, 1, 0);
      r.link.requestDecision();
      r.runTo(cap::kListVerifiedMs + 40000 + phase);
      CHECK(r.link.st.hold && !r.props[PIANO_MCA_CHARGE_ENABLE] && r.link.st.hv == PIANO_CHG_HV_ON && r.busMv >= 8000);
      const uint64_t lifted = r.now - r.plug;
      piano_charge_config_transaction(&r.link.cfg, 0, 80, 75, 1, 0);
      r.link.cancelQueued(r.m);
      r.link.requestDecision();
      r.runTo(lifted + second);
      r.link.requestDecision();
      r.runTo(lifted + 30000);
      ++runs;
      fell += r.firstWrite(PIANO_MCA_PD_FIXED, 5000, lifted) >= 0;
      resumed += r.props[PIANO_MCA_CHARGE_ENABLE] == 1 && r.count(PIANO_MCA_CHARGE_ENABLE, lifted) == 1 &&
                 r.link.st.hv == PIANO_CHG_HV_ON && r.props[PIANO_MCA_ICL] == 1600;
      r.limits();
    }
  std::printf("  the limit lifted at 9 V: %u runs, back to 5 V in %u, charging again with one write in %u\n", runs, fell, resumed);
  CHECK(runs == 40 && !fell && resumed == runs);
}

// 2026-12-31: a plain PD charger (5 V 3 A and 9 V 3 A, no PPS), a build without the MiPPS keys. The charger announces no change of
// its request. The time from the 9 V request to 9 V in force, and from a withdrawal's 5 V on the bus to the next 9 V request, was
// the rest of the observer's 5 s poll: now the bus reading that contradicts the contract has it read.
static void contractFollowsTheBus()
{
  uint64_t on[2] = {}, back[2] = {};   // the worst phase: [0] poll only, [1] as the worker does it
  for (unsigned way = 0; way < 2; ++way)
    for (unsigned phase = 0; phase < 5000; phase += 500) {
      Rig r(NineSilent);
      r.pollOnly = !way;
      for (auto &g : r.packs) g.tempDeciC = 316;
      r.board.milli_c[PIANO_BOARD_TEMP_BATTERY] = 31600;
      r.props[PIANO_MCA_TBAT] = 31;
      r.idle();
      r.attach();
      r.contractRefresh = r.now + phase;
      r.mippsBusy = false; r.mippsFailed = true;
      r.link.requestDecision();
      const auto until = [&](auto done) {const uint64_t t = r.now; while (!done() && r.now < t + 40000) {r.pass(); ++r.now;} return r.now - t;};
      until([&] {return r.firstWrite(PIANO_MCA_PD_FIXED, 9000) >= 0;});
      on[way] = std::max(on[way], until([&] {return r.link.st.hv == PIANO_CHG_HV_ON;}));
      CHECK(r.link.st.hv == PIANO_CHG_HV_ON && r.busMv >= 8000);
      for (auto &g : r.packs) g.tempDeciC = 555;      // a real reason to leave 9 V, gone again at once
      r.link.requestDecision();
      const uint64_t from = r.now - r.plug;
      until([&] {return r.firstWrite(PIANO_MCA_PD_FIXED, 5000, from) >= 0;});
      for (auto &g : r.packs) g.tempDeciC = 316;
      back[way] = std::max(back[way], until([&] {return r.firstWrite(PIANO_MCA_PD_FIXED, 9000, from) >= 0;}));
      r.runTo(r.now - r.plug + 40000);
      CHECK(r.link.st.hv == PIANO_CHG_HV_ON && r.props[PIANO_MCA_ICL] == 1600 && r.count(PIANO_MCA_PD_FIXED) == 3);
      r.limits();
    }
  std::printf("  9 V in force after the request: %llu ms at worst (%llu with the poll alone); asked again after a withdrawal: %llu ms "
              "(%llu)\n", (unsigned long long)on[1], (unsigned long long)on[0], (unsigned long long)back[1], (unsigned long long)back[0]);
  CHECK(on[0] > 4000 && back[0] > 4000);
  CHECK(on[1] < 1000 && back[1] < 1000);
}

// The capture's own ranges (5000 mA) after MiPPS: PPS 9 V from the list. Nothing decodes; the answer, the bus and the raw request carry it.
static void ppsNine()
{
  // below the first skin level (35 C), whose row holds the buck's input at 1800 mA: the end of the first case
  const auto cool = [](Rig &r) {r.skin.virtual_milli_c = 32000;};
  for (const auto how : {Rig::PpsNamed, Rig::PpsUnnamed, Rig::PpsRefused}) {
    Rig r(NineCaptured);
    r.ranges9 = true; r.pps = how; cool(r);
    captured(r);
    r.runTo(cap::kListVerifiedMs + 8000);
    const int64_t asked = r.firstWrite(PIANO_MCA_PPS, piano_charge_pps_word(9000, 3000));
    CHECK(asked >= int64_t(cap::kMippsDoneMs) && asked < int64_t(cap::kMippsDoneMs) + 10000);
    r.runTo(cap::kListVerifiedMs + 60000);
    summary(how == Rig::PpsNamed ? "PPS 9 V from the list" : how == Rig::PpsUnnamed ? "PPS 9 V, the request never read" : "PPS 9 V refused", r);
    CHECK(r.link.st.hv == PIANO_CHG_HV_ON && r.busMv >= 8000);
    if (how == Rig::PpsNamed) {
      CHECK(!r.contract.valid && r.link.st.hv_pps && r.props[PIANO_MCA_ICL] == 2800 && r.props[PIANO_MCA_FCC] == 4000);
      CHECK(!r.count(PIANO_MCA_PD_FIXED) && r.count(PIANO_MCA_PPS) >= 10);
      // not above 1600 mA before the request read back says so
      for (const Write &w : r.writes)
        if (w.property == PIANO_MCA_ICL && w.value > 1600 && int64_t(w.ms) > asked) {CHECK(w.ms >= uint64_t(asked) + cap::kNineRenegAfterMs); break;}
      r.skin.virtual_milli_c = 36000;
      r.runTo(cap::kListVerifiedMs + 75000);
      CHECK(r.link.st.hv_pps && r.props[PIANO_MCA_ICL] == 1800 && r.props[PIANO_MCA_FCC] == 3500);
      cool(r);
      // a connector notification every 300 ms and slow answers: a renewal or a limit that still waits is not thrown away
      const unsigned cancelledBefore = r.cancelled;
      r.mippsBusy = true;   // the firmware's slow answers of the exchange
      for (unsigned i = 0; i < 100; ++i) {r.ucsiNotify(r.now + 1); r.runTo(r.now - r.plug + 300);}
      r.mippsBusy = false;
      std::printf("cancelled in steady PPS: %u\n", r.cancelled - cancelledBefore);
      CHECK(r.link.st.hv_pps && r.cancelled == cancelledBefore);
      // the charger stops taking the renewal: 5 V, whose request decodes again, and the fixed 9 V at 1600 mA
      r.pps = Rig::PpsRefused;
      r.runTo(cap::kListVerifiedMs + 120000);
      CHECK(r.link.st.hv == PIANO_CHG_HV_ON && !r.link.st.hv_pps && r.props[PIANO_MCA_ICL] == 1600 && r.firstWrite(PIANO_MCA_PD_FIXED, 5000) > 0);
    } else {
      CHECK(!r.link.st.hv_pps && r.props[PIANO_MCA_ICL] == 1600 && r.firstWrite(PIANO_MCA_PD_FIXED, 9000) > asked);
    }
    r.limits();
  }
  // Our own way back to 5 V leaves a request that decodes against a table of the fixed objects alone. The range is asked for all the same.
  Rig r(NineCaptured);
  r.ranges9 = true; cool(r);
  captured(r);
  r.runTo(cap::kListVerifiedMs + 20000);
  for (auto &g : r.packs) g.tempDeciC = 555;
  r.board.milli_c[PIANO_BOARD_TEMP_BATTERY] = 55500;
  r.runTo(cap::kListVerifiedMs + 40000);
  CHECK(r.busMv < 6000 && r.contract.valid && r.contract.mv == 5000);
  for (auto &g : r.packs) g.tempDeciC = 350;
  r.board.milli_c[PIANO_BOARD_TEMP_BATTERY] = 35000;
  r.runTo(cap::kListVerifiedMs + 90000);
  summary("PPS 9 V after our own 5 V", r);
  CHECK(r.link.st.hv == PIANO_CHG_HV_ON && r.link.st.hv_pps && r.props[PIANO_MCA_ICL] == 2800);
  CHECK(r.firstWrite(PIANO_MCA_PD_FIXED, 9000) < 0);
  r.limits();
}

int main()
{
  if (std::getenv("XR_RESUME")) {ownResumeKeepsNine(); contractFollowsTheBus(); return failures ? 1 : 0;}
  if (std::getenv("XR_ROUND3")) {
    missedAlertReadKeepsNine();
    failingAlertReadsStillGate();
    pollsKeepTheSnapshot();
    wayBackToNineIsQuiet();
    realDetach();
    realChangeToFive();
    unresolvedNotification();
    std::printf("xiaomi_orig_replay_host (round 3): %u checks, %u failures\n", checks, failures);
    return failures ? 1 : 0;
  }
  capturedNine(false);
  capturedNine(true);
  sourceLeavesNine();
  fiveAfterNineIsQuiet(false);
  fiveAfterNineIsQuiet(true);
  if (std::getenv("XR_ONLY")) return failures ? 1 : 0;
  ppsNine();
  nineVolts(NineObject2, "9 V answered with the fixed object's RDO");
  nineVolts(NineUnmapped, "9 V answered with an undecodable RDO");
  nineVolts(NineIgnored, "9 V request ignored");
  nineVolts(NineRefused, "9 V request refused");
  safety();
  missedAlertReadKeepsNine();
  failingAlertReadsStillGate();
  pollsKeepTheSnapshot();
  wayBackToNineIsQuiet();
  realDetach();
  realChangeToFive();
  unresolvedNotification();
  ownResumeKeepsNine();
  contractFollowsTheBus();
  std::printf("xiaomi_orig_replay_host: %u checks, %u failures\n", checks, failures);
  return failures ? 1 : 0;
}
