// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026-2027 Leo Zhang.
// The MiPPS authentication as the charger worker runs it, from the plug to the 9 V after a failure: serviceMca, stepPolicy, serviceMipps
// and the two proofs of ordinary PD cut from PianoPower.cpp, on charge_source_host.cpp's wire, with a charger that answers the vendor
// messages for one TEST key. The pump's driver is absent (gCpHook), so a passed exchange is followed here up to its proof. The
// chargers are reports 2d5e5570 (only UCSI gives the four objects, 0x2100d = 1), 636833aa (the same with PPS, and no Xiaomi charger) and the
// capture of 2026-12-13 (the firmware's list).
//   mipps_attach.sh [tree [case]]
#define MIPPS_ATTACH 1
#include "charge_source_host.cpp"

namespace {
CpSession gSession;

struct Adapter {
  // the charger
  bool ucsiOnly = false;       // the firmware reads its list as empty and 0x2100d as 1
  bool os4 = false;            // it has its list, and HyperOS 4's ids
  bool answers = true;         // it knows the vendor messages
  uint32_t silentAt = 0;       // no answer from this command on
  uint32_t resetAt = 0;        // it resets the connection at this command
  uint32_t resets = ~0u;       // ... this many times
  uint32_t raiseAt = 0;        // the bus is at 9 V from this command on
  uint32_t dipAt = 0;          // one low bus reading after this command, without a detach
  uint32_t version = 0x20;
  bool wrongKey = false, listsAfter = true;
  std::vector<std::vector<uint32_t>> after = {{3600, 10000, 5000}, {3600, 11000, 5000}, {5000, 5000, 3000}, {9000, 9000, 3000}};   // its list then
  uint32_t failWrite = 0, failRead = 0;   // this property is answered with an error
  uint32_t clearErrors = 0;    // 0x21002 = 0 fails this often
  uint32_t ignores9 = 0;       // the 9 V request is taken and nothing follows
  uint32_t idleFor = 0;        // the charger chip's state still reads 7 (idle) this long after the plug, as before it
  uint32_t rdo9 = 0x230280a0u; // what UCSI says of the fixed 9 V request
  uint32_t latency = 120;      // ms from a command to its answer
  // The partner (W-652). UCSI calls each Xiaomi charger of a report whose exchange passed a DFP (status 0x200b0000, v1.3.9 to v1.3.11);
  // the tablet is the data device then, and the firmware asks nobody for vendors. A monitor or a dock makes the tablet the data host, at
  // once or swapAt ms after the plug, and the firmware has its vendor list svidMs later.
  bool device = false;
  uint32_t swapAt = 0, svidMs = 250, svid = 0x2717;
  // what happened
  uint32_t verify = 0, verified = 0, pending = 0, state = 0, exchanges = 0, reset = 0, asked9 = 0;
  uint32_t asHost = 0;         // commands while the tablet is the data host and the partner is not known for Xiaomi's
  uint64_t due = 0, listAt = 0, backAt = 0;
  uint8_t challenge[16] = {}, seed[16] = {};
  std::vector<uint32_t> commands;
};
Adapter gA;
PianoMippsKeys gTest;

void testKeys()
{
  gTest = {};
  gTest.count = 3;
  for (unsigned k = 0; k < 3; ++k) {
    for (unsigned i = 0; i < 16; ++i) gTest.k[k].seed[i] = uint8_t(0x10 * k + i);
    for (unsigned i = 0; i < 32; ++i) gTest.k[k].key[i] = uint8_t(0xa5 ^ (7 * i + k));
  }
}

struct Plug : Bench {
  uint64_t at = 0, nine = 0, start = 0, end = 0;
  bool nineInExchange = false, askedInExchange = false, twoAtOnce = false;

  explicit Plug(const Adapter &a, bool keys = true)
  {
    gA = a;
    gSession = {};
    gCpSess = &gSession;
    gMippsKeys = {};
    if (keys) gMippsKeys = gTest;
    gArgs.mipps = true;
    gMippsWasAttached = false; gMippsExhausted = 0;
    gMippsAttachSeq = gMippsTriedSeq = gMippsUps = gMippsLink = gMippsReenters = gMippsAttempts = gMippsGone = gMippsTurnSeq = gMippsRuns =
        gMippsResultSeen = gMippsLastError = gMippsLastVerified = gMippsLastAdapter = 0;
    gMippsAttachMs = gMippsDoneMs = gMippsWakeMs = gMippsSourceMs = gMippsTurnMs = gMippsStartMs = 0;
    LinkOptions o;   // startCharger's, with a key
    o.strictContract = o.sourceMax = o.rp = o.hvOrder = o.hvCaps = o.qc = o.fvHot = o.ownBus = o.stockTable = o.hvParity = o.awake = true;
    o.hv = 1;
    o.rpMax = 3000;
    o.mippsRequired = true;
    p.fLink.configure(p.fMca, o);
    gFw.hook = [this](bool write, uint32_t property, const uint8_t *in, uint8_t *out, uint32_t *error) {return answer(write, property, in, out, error);};
    source();
  }
  void source()
  {
    gFw.pd = true;
    gFw.os4 = gA.os4;
    gFw.busUv = 5000000;
    gFw.rdo = 0x1304b12cu;
    gA.verified = gA.pending = gA.state = 0; gA.listAt = 0;
    if (gA.ucsiOnly) {gFw.own = {0x0a01912cu, 0x0002d12cu, 0x0004b12cu, 0x00064145u}; gFw.list = {}; gFw.pdState = 1;}
    else {gFw.own = {}; gFw.list = {{5000, 5000, 3000}, {9000, 9000, 3000}}; gFw.pdState = 2;}
  }
  bool answer(bool write, uint32_t property, const uint8_t *in, uint8_t *out, uint32_t *error)
  {
    const uint32_t word = write ? get32(in) : 0;
    if (!gFw.plugged) return false;
    if ((write && property == gA.failWrite) || (!write && property == gA.failRead)) {*error = 5; return true;}
    if (write && property >= 0x21003 && property <= 0x2100a) {
      const uint32_t cmd = property - 0x21002;
      gA.commands.push_back(cmd);
      gA.asHost += hosts() && vendor() != 0x2717;
      twoAtOnce |= gA.pending != 0 && gNow < gA.due && cmd != gA.pending;
      if (cmd == 4) std::memcpy(gA.seed, in, 16);
      if (cmd == 5) std::memcpy(gA.challenge, in, 16);
      if (cmd == gA.raiseAt) {gFw.busUv = 8969000; gFw.rdo = 0x230280a0u; change = true;}
      dip = cmd == gA.dipAt;
      if (cmd == gA.resetAt && gA.reset < gA.resets) {++gA.reset; gA.backAt = gNow + 900; return true;}
      if (gA.answers && !(gA.silentAt && cmd >= gA.silentAt)) {gA.pending = cmd; gA.due = gNow + gA.latency;}
      return true;
    }
    if (gA.pending && gNow >= gA.due) {gA.state = gA.pending; gA.pending = 0;}
    switch (property) {
    case 0x21002:
      if (!write) {put32(out, gA.verify); return true;}
      if (!word && gA.clearErrors) {--gA.clearErrors; *error = 5; return true;}
      if (word && !gA.verify) {++gA.exchanges; gA.state = 0; if (!start) start = gNow;}
      if (!word && gA.verify) end = gNow;
      gA.verify = word;
      return true;
    case 0x21010:
      if (write) {gA.verified = word; if (word && gA.listsAfter) gA.listAt = gNow + 400;}
      else put32(out, gA.verified);
      return true;
    case PIANO_MCA_BUS_VOLTAGE:
      if (write || !dip || !gA.verify) return false;
      dip = false;
      put32(out, 3600000);
      return true;
    case PIANO_MCA_STATUS:
      if (write || gNow >= at + gA.idleFor) return false;
      put32(out, 7);
      return true;
    case 0x21012: put32(out, gA.state); return true;
    case 0x21003: put32(out, gA.version); return true;
    case 0x2100e: put32(out, 0x1234); return true;
    case 0x2100f: put32(out, vendor()); return true;
    case 0x21007: {
      uint8_t m[20] = {}, d[32];
      unsigned k = 0;
      for (unsigned i = 0; i < gTest.count; ++i) {
        bool same = true;
        for (unsigned j = 0; j < 16; ++j) same &= gTest.k[i].seed[j] == gA.seed[(j & ~3u) + 3 - (j & 3)];
        if (same) k = i;
      }
      for (unsigned j = 0; j < 16; ++j) m[j] = gA.challenge[(j & ~3u) + 3 - (j & 3)];
      put32(&m[16], 0x34120000u);
      piano_mipps_hmac_sha256(gTest.k[k].key, 32, m, 20, d);
      if (gA.wrongKey) for (auto &b : d) b ^= 0x5a;
      for (unsigned j = 0; j < 16; ++j) out[j] = d[(j & ~3u) + 3 - (j & 3)];
      return true;
    }
    case PIANO_MCA_PD_FIXED:
      if (!write) return false;
      nineInExchange |= word == 9000 && gA.verify;
      askedInExchange |= gA.verify != 0;
      gFw.writes.push_back({gNow, property, word});
      gA.asked9 += word == 9000;
      if (word == 9000 && gA.ignores9) return true;
      gFw.busUv = word * 1000;
      gFw.rdo = word == 9000 ? 0x230280a0u : 0x1304b12cu;
      change = true;
      return true;
    case PIANO_MCA_PPS:
      if (!write) return false;
      if (const uint32_t ma = piano_charge_fixed_ma(word)) {gFw.rdo = (gFw.rdo & 0x7f000000u) | ma / 10 << 10 | ma / 10; change = true;}
      return true;
    }
    return false;
  }
  bool change = false, dip = false;
  bool hosts() const {return gA.device && gNow >= at + gA.swapAt;}
  uint32_t vendor() const {return hosts() && gNow >= at + gA.swapAt + gA.svidMs ? gA.svid : 0;}
  void plugIn() {at = gNow; plug(PIANO_CHG_T_PD, 3000, gA.device && !gA.swapAt ? 2 : 1); gFw.capableMa = 3000;}
  // The charger's own side of time, 10 ms at a time.
  void go(uint64_t ms)
  {
    for (uint64_t t = 0; t < ms; t += 10) {
      run(10);
      if (gA.device && gFw.plugged && gFw.partner == 1 && hosts()) {gFw.partner = 2; gFw.display = true; change = true;}   // the swap
      if (change) {change = false; connectorChange(false); notify();}
      if (gA.backAt && gFw.plugged && gNow + 800 < gA.backAt + 10) {unplug();}
      if (gA.backAt && gNow >= gA.backAt) {gA.backAt = 0; gA.verify = 0; source(); plugIn();}
      if (gA.listAt && gNow >= gA.listAt) {
        gA.listAt = 0;
        gFw.type = PIANO_CHG_T_PPS; gFw.pdState = 2; gFw.rdo = 0x7301f441u; gFw.own = {};
        gFw.list = gA.after;
        change = true;
      }
      if (gFw.busUv > 8000000 && !nine) nine = gNow;
    }
  }
  std::string text()
  {
    char b[400];
    p.mippsText(b, sizeof b, gNow);
    return b;
  }
  bool shows(const char *what) {return text().find(what) != std::string::npos;}
};

// What both chargers give without any key: the floor every failure has to come back to.
struct Floor {uint32_t icl; uint32_t busUv;};
Floor ordinary(bool ucsiOnly)
{
  Adapter a;
  a.ucsiOnly = ucsiOnly;
  Plug b(a, false);
  b.plugIn();
  b.go(60000);
  CHECK(gFw.busUv == 9000000 && !gA.exchanges && gA.asked9 == 1 && b.icl() == 3000 && b.shows("wait=no-key") && b.shows("ordinary_pd=1"));
  return {b.icl(), gFw.busUv};
}

void passes()
{
  for (const bool ucsiOnly : {false, true}) {
    gCase = ucsiOnly ? "passes, only UCSI gives the list" : "passes, the firmware gives the list";
    Adapter a;
    a.ucsiOnly = ucsiOnly;
    Plug b(a);
    b.plugIn();
    b.go(20000);
    std::printf("  %s: started %llu ms after the plug, took %llu ms\n    %s\n", gCase.c_str(), (unsigned long long)(b.start - b.at),
                (unsigned long long)(b.end - b.start), b.text().c_str());
    CHECK(gA.exchanges == 1 && gA.verified == 1 && !b.nineInExchange && !b.twoAtOnce);
    CHECK((gA.commands == std::vector<uint32_t>{1, 2, 3, 4, 5, 7, 6}));
    CHECK(b.start - b.at <= 3000 && b.end - b.start < 2000);
    CHECK(b.p.mippsExchangeCurrent() && b.p.cpMcaAuthCurrent() && ChargeLink::pdAuthenticated(b.p.fMca, true));
    CHECK(b.shows("this_attach=verified") && b.shows("pd_verified=1") && b.shows("cleared=1"));
    CHECK(gMipps.step_ms[1] && gMipps.step_ms[16] >= gMipps.step_ms[13] && gMipps.step_ms[13] > gMipps.step_ms[2]);
    b.unplug();
    b.go(2000);
    CHECK(!b.p.mippsExchangeCurrent() && b.shows("this_attach=not-run") && b.shows("wait=no-source"));
  }
  // UCSI gives the list late, once ordinary PD's own proof stands: the exchange still goes first (W-525)
  for (const uint32_t ppm : {100u, 250u, 400u, 700u}) {
    gCase = "passes, UCSI answers after " + std::to_string(ppm) + " ms";
    Adapter a;
    a.ucsiOnly = true;
    Plug b(a);
    gFw.ppmMs = ppm;
    b.plugIn();
    b.go(40000);
    CHECK(gA.exchanges == 1 && gA.verified == 1 && !b.nineInExchange && b.nine > b.end);
  }
  // the firmware still reads 0x2100d = 1 and no list after the exchange: the proof stands all the same
  gCase = "passes, and the PD state stays 1";
  Adapter a;
  a.ucsiOnly = true;
  a.listsAfter = false;
  Plug b(a);
  b.plugIn();
  b.go(40000);
  CHECK(gA.verified == 1 && ChargeLink::pdAuthenticated(b.p.fMca, b.p.mippsExchangeCurrent()) && gFw.busUv == 9000000 && b.icl() == 3000);
}

struct Failure {
  const char *name;
  const char *step, *error;
  uint32_t exchanges, resets;
  uint32_t within;              // 9 V this many ms after the plug
  void (*set)(Adapter &);
};
const Failure kFailures[] = {
  {"the start is refused", "verify-start", "firmware transport failed", 2, 0, 12000, [](Adapter &a) {a.failWrite = 0x21002;}},
  {"no vendor messages (any other PD charger)", "cmd1-version", "command not answered", 2, 0, 12000, [](Adapter &a) {a.answers = false;}},
  {"version 0", "read-version", "not a MiPPS adapter", 1, 0, 9000, [](Adapter &a) {a.version = 0;}},
  {"0x21010 = 0 is refused", "clear-verified", "firmware transport failed", 2, 0, 12000, [](Adapter &a) {a.failWrite = 0x21010;}},
  {"no answer from command 2 on", "cmd2", "command not answered", 2, 0, 16000, [](Adapter &a) {a.silentAt = 2;}},
  {"no answer from command 3 on", "cmd3", "command not answered", 2, 0, 22000, [](Adapter &a) {a.silentAt = 3;}},
  {"no answer to the seed", "cmd4-seed", "command not answered", 2, 0, 22000, [](Adapter &a) {a.silentAt = 4;}},
  {"no answer to the challenge", "cmd5-challenge", "command not answered", 2, 0, 27000, [](Adapter &a) {a.silentAt = 5;}},
  {"the answer cannot be read", "read-answer", "firmware transport failed", 2, 0, 16000, [](Adapter &a) {a.failRead = 0x21007;}},
  {"the adapter ID cannot be read", "read-adapter", "firmware transport failed", 2, 0, 16000, [](Adapter &a) {a.failRead = 0x2100e;}},
  {"another key's answer", "check-answer", "answer matches no adapter ID", 2, 0, 16000, [](Adapter &a) {a.wrongKey = true;}},
  {"no answer to command 7", "cmd7-accept", "command not answered", 2, 0, 24000, [](Adapter &a) {a.silentAt = 7;}},
  {"the charger resets at command 1", "cmd1-version", "source gone", 2, 2, 20000, [](Adapter &a) {a.resetAt = 1;}},
  {"the charger resets at the challenge", "cmd5-challenge", "source gone", 2, 2, 20000, [](Adapter &a) {a.resetAt = 5;}},
  {"a low bus reading at the challenge, no detach", "cmd5-challenge", "source gone", 2, 0, 16000, [](Adapter &a) {a.dipAt = 5;}},
  {"the end is refused three times", "cmd1-version", "command not answered", 2, 0, 20000, [](Adapter &a) {a.answers = false; a.clearErrors = 3;}},
};

void fails()
{
  for (const bool ucsiOnly : {false, true}) {
    const Floor floor = ordinary(ucsiOnly);
    for (const Failure &f : kFailures) {
      gCase = std::string(f.name) + (ucsiOnly ? ", only UCSI gives the list" : ", the firmware gives the list");
      Adapter a;
      a.ucsiOnly = ucsiOnly;
      f.set(a);
      Plug b(a);
      const uint64_t plugged = gNow;
      b.plugIn();
      b.go(90000);
      // never less than without the exchange, and as soon as it is over
      CHECK(gFw.busUv == floor.busUv && b.icl() == floor.icl && gA.asked9 == 1);
      CHECK(b.nine && b.nine - plugged <= f.within && !b.nineInExchange);
      // a bounded number of exchanges and of the charger's resets
      CHECK((f.exchanges == gA.exchanges || gA.failWrite == 0x21002) && gMippsRuns == f.exchanges && gA.reset == f.resets);
      const std::string shown = std::string("step=") + f.step;
      CHECK(b.shows(shown.c_str()) && b.shows(f.error) && b.shows("ordinary_pd=1"));
      CHECK(!gA.verify && !gA.verified);
      if (!ucsiOnly) {
        std::printf("  %-44s %-15s %u exchange(s), %u reset(s), 9 V %5.1f s after the plug\n", f.name, f.step, gMippsRuns, gA.reset,
                    double(b.nine - plugged) / 1000);
      }
      if (b.nine == 0) std::printf("    %s\n", b.text().c_str());
      // the next plug starts afresh
      b.unplug();
      b.go(6000);
      gA = {};
      gA.ucsiOnly = ucsiOnly;
      b.source();
      b.plugIn();
      b.go(15000);
      CHECK(gA.exchanges == 1 && gA.verified == 1);
    }
  }
}

// One reset, then it answers: the second attach gets its exchange. And a bus that is at 9 V in the middle is no source gone for good.
void recovers()
{
  gCase = "one reset, then it answers";
  Adapter a;
  a.resetAt = 3; a.resets = 1;
  Plug b(a);
  b.plugIn();
  b.go(30000);
  CHECK(gA.exchanges == 2 && gA.verified == 1 && gA.reset == 1 && !gMippsGone && b.shows("this_attach=verified"));
  // the firmware raises the bus by itself, as on stock's capture: no reason to give up, and nothing is asked of the source meanwhile
  for (const uint32_t at : {1u, 5u}) {
    gCase = "the bus is at 9 V from command " + std::to_string(at) + " on";
    a = {};
    a.raiseAt = at;
    Plug c(a);
    c.plugIn();
    c.go(20000);
    CHECK(gA.exchanges == 1 && gA.verified == 1 && c.shows("this_attach=verified") && !c.askedInExchange);
  }
}

// The charger chip's state is the one from before the plug for the first readings (tablet 1, 2027-01-01 11:32:42: "charging restart 1
// of 3" 0.3 s after the plug). Charging was off for 6 s, which held the pump's gate at "safety" after the exchange, so 9 V was asked and
// taken back. Idle that stays is still restarted.
void idle()
{
  for (const uint32_t ms : {600u, 3000u, 8000u}) {
    gCase = "the charger chip reads idle for " + std::to_string(ms) + " ms after the plug";
    Adapter a;
    a.idleFor = ms;
    Plug b(a);
    b.plugIn();
    bool stopped = false;
    for (unsigned i = 0; i < 2000; ++i) {
      b.go(10);
      PianoCpSys y{};
      piano_charge_cp_sys(&b.p.fLink.cfg, &b.p.fLink.in, &b.p.fLink.st, &y);
      if (b.end && !b.nine) stopped |= y.safety_stop != 0;       // the pump's start from 5 V, between the exchange and the 9 V
    }
    unsigned off = 0;
    for (const auto &w : gFw.writes) off += w.at >= b.at && w.property == PIANO_MCA_CHARGE_ENABLE && !w.value;
    CHECK(!off && !stopped && !b.p.fLink.st.kick_count && gA.verified == 1 && b.nine);
  }
  gCase = "the charger chip stays idle";
  Adapter a;
  a.idleFor = 10000000;
  Plug b(a);
  b.plugIn();
  b.go(40000);
  uint64_t first = 0;
  for (const auto &w : gFw.writes) if (!first && w.at >= b.at && w.property == PIANO_MCA_CHARGE_ENABLE && !w.value) first = w.at;
  CHECK(first >= b.at + PIANO_CHG_PMIC_IDLE_MS && first <= b.at + 20000);
}

// Report 636833aa (v1.3.7, no key in the build): a PPS charger that is no Xiaomi one, in before the system starts. Type 11, the firmware on
// its own PPS request for 5 V (object 7), 0x2100d = 1, 0x21011 empty, seven objects that only UCSI gives. It stood at 5 V for good:
// icl=1400, 4684 mV x 1200 mA, fallback=9 (AUTH). The way from the charger loses what those two readings say, and the PMIC's own regulation
// draws no more than keeps the bus at 4684 mV. That tablet most likely has the charger firmware of OS4.0.6.0 or one like it, where the two ids are other
// properties (hyperOs4 below); a firmware without the list answers 0x21018 with an error (adsp.b19 0x60028170), and acknowledges 0x21017 and
// does nothing (0x60027570: Ignores). Takes is what the charger itself would do.
struct PpsPlug : Plug {
  enum Answer {Takes, Ignores, Refuses, Only9} words = Takes;   // 0x21017; Only9: what the pump asks is ignored
  bool gives5 = true;          // 0x21017 = 5 V is taken where 9 V is; else answered with an error
  bool readsPps = true;        // UCSI names the PPS request in force; else its word stays the one before
  bool keeps = false;          // the firmware keeps a raised request alive by itself; else the source ends it 12 s after our last word
  static constexpr uint32_t kOwnRdo = 0x7301f43cu, kVreg = 4684;
  static constexpr double kPumpOhm = 0.12;
  double ohm = 0.263, gives = 3.0;
  uint32_t source = 5000, cellMv = 3900, dipMs = 0;
  uint64_t dipAt = 0, asked = 0;
  unsigned raises = 0, ended = 0;
  BenchPump chip;

  explicit PpsPlug(bool pump = false, bool keys = false) : Plug(Adapter{}, keys)
  {
    gFw.pd = true; gFw.list = {}; gFw.pdState = 1; gFw.rdo = kOwnRdo;
    gFw.own = {0x0a01912cu, 0x0002d12cu, 0x0003c12cu, 0x0004b12cu, 0x0006412cu, 0xc8dc323cu, 0xc990323cu};
    gFw.hook = [this](bool write, uint32_t property, const uint8_t *in, uint8_t *out, uint32_t *error) {return ppsAnswer(write, property, in, out, error);};
    if (!pump) return;
    piano_cp_init(&gSession.st);
    gSession.plan.sleep_ready = 1;
    chip.sense = [this](piano_cp_adc *a) {
      *a = {};
      a->valid = ~0u;
      a->ibus_ma = int32_t(pumpAmps() * 1000); a->vbus_mv = a->vac1_mv = int32_t(busMv()); a->vbat_mv = int32_t(cellMv); a->tdie_dc = 400;
    };
    gCpHook = &chip;
    LinkOptions o;
    o.strictContract = o.sourceMax = o.rp = o.hvOrder = o.hvCaps = o.qc = o.fvHot = o.ownBus = o.stockTable = o.hvParity = o.awake = true;
    o.hv = 1; o.rpMax = 3000;
    o.mippsRequired = o.pump = true;
    p.fLink.configure(p.fMca, o);
  }
  ~PpsPlug() {gCpHook = nullptr;}
  double pumpAmps() const
  {
    return chip.on ? std::clamp((source / 1000.0 - amps() * ohm - 2 * cellMv / 1000.0) / (ohm + kPumpOhm), 0.0, std::max(0.0, gives - amps())) : 0;
  }
  double amps() const {return std::min(icl() / 1000.0, source == 5000 ? (5000 - kVreg) / 1000.0 / ohm : 5.0);}   // the buck's
  double busMv() const {return source - (amps() + pumpAmps()) * ohm * 1000;}
  double watts() const {return busMv() * (amps() + pumpAmps()) / 1000;}
  bool ppsAnswer(bool write, uint32_t property, const uint8_t *in, uint8_t *out, uint32_t *error)
  {
    const uint32_t word = write ? get32(in) : 0;
    if (!gFw.plugged) return false;
    if (write) {
      if (property == PIANO_MCA_ICL && word > 1900 && dipMs && !dipAt) dipAt = gNow;
      if (property == PIANO_MCA_PD_FIXED) {
        CHECK(word == 5000 || word == 9000);
        if (gFw.list.empty()) {*error = 0x202; return true;}
        raises += source == 5000 && word > 5000;
        source = word; asked = ~0ull >> 1;                        // a fixed contract stands without more words
        gFw.rdo = word == 9000 ? gA.rdo9 : 0x1304b12cu; change = true;
        return true;
      }
      if (property != PIANO_MCA_PPS) return answer(write, property, in, out, error);
      const uint32_t mv = (word >> 16) * 20, ma = (word & 0xffff) * 50;
      CHECK(ma >= 1000 && ma <= gives * 1000 && (mv == 9000 || mv == 5000 || (gCpHook && mv >= 6000 && mv <= 11000)));
      asked = gNow;
      if (words == Refuses || (mv == 5000 && !gives5)) *error = 0x202;
      if (*error || words == Ignores || (words == Only9 && mv != 9000 && mv != 5000)) return true;
      const uint32_t rdo = 0x63000000u | mv / 20 << 9 | ma / 50;   // object 6, 5-11 V 3 A, is the first that holds it
      if (rdo != gFw.rdo && readsPps) {gFw.rdo = rdo; change = true;}
      raises += source == 5000 && mv > 5000;
      source = mv;
      return true;
    }
    switch (property) {
    case PIANO_MCA_BUS_VOLTAGE: put32(out, dipAt && gNow < dipAt + dipMs ? 4300000 : uint32_t(busMv() * 1000)); return true;
    case PIANO_MCA_BUS_CURRENT: put32(out, uint32_t(amps() * 1e6)); return true;
    case PIANO_MCA_AICL_STATUS: put32(out, uint32_t(amps() * 1000)); return true;
    }
    return answer(write, property, in, out, error);
  }
  // a charger firmware that has the list: its PPS objects first and no fixed one above 9 V
  void listed(bool os4)
  {
    gFw.os4 = gA.os4 = os4;
    gFw.pdState = 2;
    gFw.list = {{5000, 11000, 3000}, {5000, 20000, 3000}, {5000, 5000, 3000}, {9000, 9000, 3000}};
  }
  void start() {plugIn(); gFw.type = PIANO_CHG_T_PPS; gFw.connectChange = false;}   // the cable was in: no change to announce
  void live(uint64_t ms)
  {
    for (uint64_t t = 0; t < ms; t += 100) {
      for (auto &g : p.fPack) {
        g.voltageMv = int(cellMv);
        g.currentMa = g.averageMa = int(pumpAmps() * 1000 + busMv() * amps() * 0.9 / cellMv * 500);
      }
      go(100);
      if (!keeps && source > 5000 && gNow > asked + 12000) {source = 5000; gFw.rdo = kOwnRdo; change = true; ++ended;}
    }
  }
};

void ppsOfUcsiOnly()
{
  // 9 V from its own range, in seconds and for good, also after the bus dipped under the first 3 A
  for (const uint32_t dip : {0u, 3000u}) {
    gCase = dip ? "a PPS charger only UCSI lists, a dip at the start" : "a PPS charger only UCSI lists";
    PpsPlug b;
    b.dipMs = dip;
    b.start();
    b.live(20000);
    CHECK(b.p.fLink.st.hv == PIANO_CHG_HV_ON && b.p.fLink.st.hv_pps && b.icl() == 2800 && b.busMv() > 8200 && b.watts() > 22);
    b.live(600000);
    CHECK(b.p.fLink.st.hv == PIANO_CHG_HV_ON && b.icl() == 2800 && b.raises == 1 && !b.ended);
    std::printf("  %s: %.0f mV x %u mA, %.1f W\n", gCase.c_str(), b.busMv(), b.icl(), b.watts());
  }
  // The firmware takes the 9 V word and nothing follows, or answers it with an error: the 5 V current stands again within half a minute, and
  // 9 V is tried now and then. Never less than that.
  for (const auto words : {PpsPlug::Ignores, PpsPlug::Refuses}) {
    gCase = words == PpsPlug::Ignores ? "9 V ignored" : "9 V refused";
    PpsPlug b;
    b.words = words;
    b.start();
    b.live(600000);
    unsigned full = 0;
    for (unsigned i = 0; i < 1800; ++i) {b.live(1000); full += b.icl() == 3000;}
    std::printf("  %s: %u of 1800 s at the 5 V current\n", gCase.c_str(), full);
    CHECK(b.source == 5000 && full >= 1650);
  }
  // 9 V sags on a cable twice as bad: back to 5 V, and 9 V again with 500 mA less. The 5 V request goes the way the 9 V one went, and a
  // firmware that refuses that too leaves it to the source.
  for (const auto back : {0, 1, 2}) {
    gCase = back == 0 ? "9 V sags, 5 V refused" : back == 1 ? "9 V sags, 5 V taken" : "9 V sags, 5 V taken, and the firmware keeps what is asked";
    PpsPlug b;
    b.gives5 = back; b.keeps = back == 2; b.ohm = 0.55;
    b.start();
    b.live(60000);
    CHECK(b.p.fLink.st.hv == PIANO_CHG_HV_ON && b.icl() == 2300 && b.raises == 2 && b.ended == !back);
    // The whole current is asked again in place 8 minutes later: kept when the way carries it now, else 500 mA less again. Never for good.
    for (const double ohm : {0.263, 0.55}) {
      gCase = gCase.substr(0, gCase.find(';')) + "; asked whole again on " + (ohm < 0.5 ? "a good cable" : "the bad one");
      b.ohm = ohm;
      const unsigned raises = b.raises;
      unsigned nine = 0;
      for (unsigned i = 0; i < 1200; ++i) {b.live(1000); nine += b.source == 9000 && b.icl() >= 2300;}
      std::printf("  %s: %u of 1200 s at 9 V with 2300 mA or more, %u mA at the end\n", gCase.c_str(), nine, b.icl());
      CHECK(b.p.fLink.st.hv_pps && nine >= 1100 && (ohm < 0.5 ? b.icl() == 2800 && b.raises == raises : b.icl() == 2300));
      b.ohm = 0.55;
      b.live(60000);
    }
  }
}

// The same charger with the pump's chip there: its session takes the list as the buck does.
void pumpOnUcsiOnly()
{
  const auto report = [](PpsPlug &b, const char *what) {
    std::printf("  %s, %s: %.0f mV x %.0f mA (pump %.0f), %.1f W, %s, %u session(s), gate=%s, last exit %s\n", gCase.c_str(), what, b.busMv(),
                (b.amps() + b.pumpAmps()) * 1000, b.pumpAmps() * 1000, b.watts(), piano_cp_state_name(gSession.st.state),
                unsigned(gSession.st.sessions), piano_cp_gate_name(gSession.st.gate), piano_cp_exit_name(gSession.st.exit_reason));
  };
  for (const bool keeps : {false, true}) {
    gCase = keeps ? "the pump, and the firmware keeps what is asked" : "the pump";
    PpsPlug b(true);
    b.keeps = keeps;
    b.start();
    b.live(20000);
    report(b, "after 20 s");
    b.live(600000);
    report(b, "after 10 min");
    CHECK(gSession.st.state == PIANO_CPS_CC && gSession.st.sessions == 1 && b.pumpAmps() > 2.5 && !b.ended && !gOffer.folded);
    // the cells are full for the pump: its hand-back to the buck ends, and the buck's 9 V follows
    b.cellMv = 4560;
    b.live(40000);
    report(b, "40 s after the pump's end");
    CHECK(gSession.st.state == PIANO_CPS_IDLE && !b.chip.on && b.p.fLink.st.hv == PIANO_CHG_HV_ON && b.icl() >= 2300 && b.source == 9000);
  }
  // A charger that passed the exchange and whose list the firmware still reads as empty: the buck runs beside the pump, and the watch on
  // the firmware's list, which would end both at once, stays off.
  {
    gCase = "the pump on an authenticated charger";
    PpsPlug b(true, true);
    b.keeps = true; b.gives = 5.0; b.ohm = 0.1;
    gFw.own[5] = 0xc8dc3264u;
    gA.listsAfter = false;
    b.start();
    b.live(60000);
    report(b, "after 60 s");
    CHECK(gA.verified == 1 && gSession.st.state == PIANO_CPS_CC && gSession.st.sessions == 1 && b.icl() >= 500 && b.pumpAmps() > 2.5);
    CHECK(!gOffer.word && !gOffer.folded);
  }
  // Not taken, or the bus does not follow: a bounded number of tries, and the buck as without the pump, at 9 V where that word is taken
  for (const auto words : {PpsPlug::Only9, PpsPlug::Ignores, PpsPlug::Refuses}) {
    gCase = words == PpsPlug::Only9 ? "the pump's words ignored" : words == PpsPlug::Ignores ? "all words ignored" : "all words refused";
    PpsPlug b(true);
    b.words = words;
    b.keeps = true;
    b.start();
    unsigned full[2] = {};
    unsigned sessions = 0;
    for (unsigned i = 0; i < 7200; ++i) {
      b.live(1000);
      // a word that may still arrive, and no way to take it back: the barrier's current until it would have
      if (words == PpsPlug::Refuses && gSession.st.route.ended_ms && gNow < gSession.st.route.ended_ms + 14000) CHECK(b.icl() <= 500);
      if (i == 3600) sessions = gSession.st.sessions;
      full[i >= 3600] += words == PpsPlug::Only9 ? b.source == 9000 && b.icl() == 2800 : b.icl() == 3000;
    }
    report(b, "after 2 h");
    std::printf("    at the buck's full current: %u s of the first hour, %u s of the second, %u starts of the chip\n", full[0], full[1], b.chip.starts);
    CHECK(!b.chip.starts && gSession.st.sessions <= 11 && gSession.st.sessions == sessions && full[0] >= 3000 && full[1] >= 3300);
  }
}

// W-525: OS4.0.6.0's charger firmware. Asked with the ids of OS3.0.303 it shows what five reports have: 0x2100d = 1 is its data role, the
// empty 0x21011 its pd_verified. The first four reads of the link tell, before any other request, also after a wake in mid-charge.
bool numbered(Bench &b, bool os4, bool first = true)
{
  static const uint32_t ask[8] = {0x2100c, 0x2100d, 0x2100e, 0x21011, 0x2100c, 0x2100d, 0x2100e, 0x21011};
  const size_t n = first && os4 ? 8 : 4;   // twice, where that changes the numbering in use
  char text[128];
  mcaIdsText(text, sizeof text, b.p.fMca);   // the log's line, and the tablet's (machdep.piano_power_charge)
  std::printf("  %s: %s\n", gCase.c_str(), text);
  CHECK(std::strstr(text, os4 ? "OS4 numbering, one id higher from 0x2100b on (" : "OS3 numbering (") == text);
  return gFw.asked.size() > n && !std::memcmp(gFw.asked.data(), ask, 4 * n) && gFw.asked[n] == PIANO_MCA_BUS_VOLTAGE &&
         (b.p.events & McaEvIds) && b.p.fMca.ids == (os4 ? McaIdsMoved : McaIdsOs3) && piano_mca_ids_moved() == os4;
}

// Tablet 2, 2027-01-01 19:19:41. A Xiaomi charger lowers its list, the charger firmware asks it for 5 V by itself, and the bus is gone from
// under the pump. early: the firmware's word about the list comes that much before the bus falls (not known yet); none: it does not come.
void newListUnderThePump()
{
  const auto notice = [](PpsPlug &b, uint32_t id) {
    std::vector<uint8_t> m(PIANO_MCA_RESPONSE_BYTES);
    put32(m.data(), PIANO_MCA_OWNER); put32(&m[4], PIANO_MCA_TYPE_NOTIFY); put32(&m[12], id);
    b.deliver(m);
  };
  for (const int early : {60, 30, 0, -40, -1000}) {
    gCase = early == -1000 ? "another list, no word of it" : "another list, the word " + std::to_string(early) + " ms before the bus falls";
    PpsPlug b(true, true);
    b.keeps = true; b.gives = 5.0; b.ohm = 0.25; b.cellMv = 4370;
    b.chip.starved = [&] {return b.source / 1000.0 - b.amps() * b.ohm < 2 * b.cellMv / 1000.0;};
    b.start();
    b.live(60100);                           // what follows depends on where in the worker's cycles it falls, and did before W-652: no more is shown here
    const double before = b.pumpAmps();
    CHECK(gA.verified == 1 && gSession.st.state == PIANO_CPS_CC && gSession.st.sessions == 1 && before > 2 && b.source > 10000 && gOffer.word);
    const unsigned total = gSession.st.total_errors;
    unsigned cleanly = 0;
    uint64_t slowest = 0;
    for (unsigned n = 1; n <= 7; ++n) {
      // in turn lower, as measured, and back up: the request in force is still covered by that one, and the firmware asks for 5 V all the same
      const auto list = [&] {gFw.list = n & 1 ? decltype(gFw.list){{3600, 10000, 4950}, {3600, 11000, 4850}, {5000, 5000, 3000}, {9000, 9000, 3000}}
                                              : decltype(gFw.list){{3600, 10000, 5000}, {3600, 11000, 5000}, {5000, 5000, 3000}, {9000, 9000, 3000}};};
      const auto fall = [&] {b.source = 5000; gFw.rdo = 0x7301f434u; b.change = true;};
      const unsigned faulted = gSession.st.exits[PIANO_CPS_EXIT_PUMP_FAULT], starts = b.chip.starts;
      list();
      if (early >= 0) notice(b, 2);
      if (early > 0) b.go(uint64_t(early));
      const bool clean = !b.chip.on;         // the stage is off, and the bus still there
      fall();
      if (early < 0 && early > -1000) {b.go(uint64_t(-early)); notice(b, 2);}
      uint64_t carries = 0;
      for (unsigned i = 1; i <= 100 && !carries; ++i) {
        b.live(100);
        if (b.chip.on && b.chip.starts > starts && b.pumpAmps() > 0.6 && gSession.st.state == PIANO_CPS_CC) carries = i * 100;
      }
      cleanly += clean;
      slowest = std::max(slowest, carries);
      CHECK(carries && carries <= 8100 && (early < 60 || clean));      // 8.1 s with e784a7036c, too: this bench's charger is a slow one
      CHECK(!gSession.st.chip_errors && gSession.st.total_errors == total && gSession.st.exits[PIANO_CPS_EXIT_PUMP_FAULT] == faulted);
      b.live(60000);
      CHECK(gSession.st.state == PIANO_CPS_CC && gSession.st.sessions == n + 1 && !gOffer.folded && b.pumpAmps() > before - 0.35);
      CHECK(b.source > 10000);               // above 10 V again, in whichever row carries less
    }
    std::printf("  %s: %u of 7 stopped before it fell, exits contract %u source-lost %u pump-fault %u, the pump carries again after %llu ms at most\n",
                gCase.c_str(), cleanly, unsigned(gSession.st.exits[PIANO_CPS_EXIT_CONTRACT]), unsigned(gSession.st.exits[PIANO_CPS_EXIT_SOURCE_LOST]),
                unsigned(gSession.st.exits[PIANO_CPS_EXIT_PUMP_FAULT]), (unsigned long long)slowest);
  }
  // the charger's temperature flag and the firmware's other words leave a session alone
  gCase = "other words of the firmware";
  PpsPlug b(true, true);
  b.keeps = true; b.gives = 5.0; b.ohm = 0.25; b.cellMv = 4370;
  b.start();
  b.live(60000);
  for (const uint32_t id : {2u, 7u, 5u, 2u}) {notice(b, id); b.live(3000);}
  CHECK(gSession.st.state == PIANO_CPS_CC && gSession.st.sessions == 1);
}

// W-644: with the pump carrying current for minutes the log says nothing, and a new offer of the charger is one line.
void quietLog()
{
  gCase = "a steady charge in the log";
#ifdef FOLLOW_OFFERS
  gOffers = {};   // the other cases' plugs
#endif
  std::vector<std::string> notes;
  PpsPlug b(true, true);
  b.keeps = true; b.gives = 5.0; b.ohm = 0.25; b.cellMv = 4370;
  b.chip.starved = [&] {return b.source / 1000.0 - b.amps() * b.ohm < 2 * b.cellMv / 1000.0;};
  b.start();
  b.live(90000);
  CHECK(gSession.st.state == PIANO_CPS_CC);
  gChargeLogLock = &gLock;                   // the state text holds the lines, so the log needs only the changes
  b.live(1000);
  gNotes = &notes;
  b.live(60000);
  std::printf("  %s: %zu lines in a minute\n", gCase.c_str(), notes.size());
  for (size_t i = 0; i < notes.size() && i < 12; ++i) std::printf("    %.110s\n", notes[i].c_str());
  CHECK(notes.empty());
  notes.clear();
  gFw.list = {{3600, 10000, 3950}, {3600, 11000, 3900}, {5000, 5000, 3000}, {9000, 9000, 3000}};
  b.source = 5000; gFw.rdo = 0x7301f434u; b.change = true;
  b.live(30000);
  gNotes = nullptr;
  gChargeLogLock = nullptr;
  unsigned offers = 0;
  for (const auto &n : notes)
    if (n.rfind("charger-offer: ", 0) == 0) {++offers; std::printf("  %s\n", n.c_str());}
  CHECK(offers == 1);
#ifdef FOLLOW_OFFERS
  const auto *c = gOffers.last(0);
  CHECK(c && !gOffers.last(1) && c->answer == ChargeOffers::Back && !std::strcmp(c->why, "source-lost") && c->now.pdo[0][2] == 3950);
  CHECK(c && c->before.pdo[0][2] == 5000 && c->inMw > 30000 && c->askMa <= 3950 && gOffers.best.pdo[0][2] == 5000);
#endif
}

void hyperOs4()
{
  for (const bool pump : {false, true}) {
    unsigned raises[2] = {};
    for (const bool os4 : {false, true}) {
      gCase = std::string(os4 ? "HyperOS 4" : "HyperOS 3") + ", report 636833aa's charger" + (pump ? ", the pump" : "");
      PpsPlug b(pump);
      b.listed(os4);
      b.start();
      uint64_t found = 0;
      for (unsigned i = 0; i < 2000; ++i) {
        b.live(100);
        if (!found && b.p.fMca.pdos == 4 && piano_mca_has(&b.p.fMca, McaPdState) && b.p.fMca.value[McaPdState] == 2) found = gNow - b.at;
      }
      std::printf("  %s: the list after %llu ms, then %.0f mV x %.0f mA (pump %.0f), %.1f W\n", gCase.c_str(), (unsigned long long)found, b.busMv(),
                  (b.amps() + b.pumpAmps()) * 1000, b.pumpAmps() * 1000, b.watts());
      CHECK(numbered(b, os4) && !(b.p.events & McaEvNoList) && found && found <= 1000);
      CHECK(!b.p.fContract.pdo_asks && b.watts() > 20 && !b.ended);
      CHECK(pump ? gSession.st.state == PIANO_CPS_CC && b.pumpAmps() > 2 : b.source == 9000 && b.p.fLink.st.hv == PIANO_CHG_HV_ON);
      raises[os4] = b.raises;
      // a wake: the link starts again, with the charger and its contract in place
      gFw.asked.clear(); b.p.events = 0;
      b.p.relinkMca(gNow, "test");
      b.live(200000);
      CHECK(numbered(b, os4, false) && b.p.fMca.pdos == 4 && b.watts() > 20);
      // the next charger: a change of the cable links the codec again, too
      b.unplug();
      b.live(3000);
      b.source = 5000; gFw.pd = true; gFw.rdo = PpsPlug::kOwnRdo; gFw.asked.clear();
      b.plugIn(); gFw.type = PIANO_CHG_T_PPS;
      b.live(30000);
      CHECK(piano_mca_ids_moved() == os4 && b.p.fMca.pdos == 4 && b.watts() > 20);
    }
    CHECK(raises[0] == raises[1]);
  }
  // A Xiaomi charger on it: the exchange runs to its end under the ids that moved (adapter ID, UVDM state, pd_verified), as on HyperOS 3
  uint32_t last[2] = {};
  for (const bool os4 : {false, true}) {
    gCase = os4 ? "HyperOS 4, a Xiaomi charger" : "HyperOS 3, a Xiaomi charger";
    Adapter a;
    a.os4 = os4;
    Plug b(a);
    b.plugIn();
    b.go(40000);
    CHECK(numbered(b, os4) && gA.exchanges == 1 && gA.verified == 1 && !b.nineInExchange && gFw.busUv == 9000000);
    last[os4] = b.icl();
    // a wake behind it: the adapter's id is still there
    gFw.asked.clear();
    b.p.relinkMca(gNow, "test");
    b.go(20000);
    CHECK(numbered(b, os4, false));
  }
  CHECK(last[0] && last[0] == last[1]);
  // Nothing on the port at the start, and a charger later
  for (const bool os4 : {false, true}) {
    gCase = os4 ? "HyperOS 4, nothing at the start" : "HyperOS 3, nothing at the start";
    PpsPlug b;
    b.listed(os4);
    b.live(20000);
    CHECK(numbered(b, os4));
    b.start();
    b.live(60000);
    CHECK(piano_mca_ids_moved() == os4 && b.p.fMca.pdos == 4 && b.watts() > 20);
  }
  // No list with the firmware: a line in the log, and all as before (ppsOfUcsiOnly)
  {
    gCase = "no list";
    PpsPlug b;
    b.start();
    b.live(60000);
    CHECK(numbered(b, false) && (b.p.events & McaEvNoList) && !b.p.fMca.pdos && piano_mca_has(&b.p.fMca, McaPdos));
    CHECK(b.p.fContract.pdo_origin == PIANO_CONTRACT_PDO_UCSI && b.p.fLink.st.hv == PIANO_CHG_HV_ON);
  }
}

// W-556: a charger that answers no vendor message and whose list has a range for the pump (Anker, 5-11 V 5 A; tablet 1, 2027-01-01 18:54),
// at that tablet's tempo. With the cells where the pump does not start, the buck's step from 5 V to 9 V and the pump's turn undid each other
// 33 times a second, for the 15 s the pump's turn lasts. And the 9 V went back to 5 V and up again: here every 10 s for good, there once.
struct Settle {const char *name; int soc; bool pump; uint32_t within, ma; void (*set)(PpsPlug &);};
const Settle kSettles[] = {
  {"91 %, the pump does not start", 91, false, 6000, 2800, nullptr},
  {"60 %, the pump starts", 60, true, 7000, 0, nullptr},
  // 3.3-5.9 V: a range, and none for the pump
  {"60 %, a 5 V range only", 60, false, 6000, 1600, [](PpsPlug &) {gFw.list = {{3300, 5900, 3000}, {5000, 5000, 3000}, {9000, 9000, 3000}};}},
  {"60 %, fixed objects only", 60, false, 6000, 1600, [](PpsPlug &) {gFw.list = {{5000, 5000, 3000}, {9000, 9000, 3000}};}},
};

void settling(PpsPlug &b, const Settle &c, bool os4)
{
  gA.answers = false;
  b.listed(os4);
  b.gives = 5.0; b.ohm = 0.1; b.keeps = true;
  gFw.list = {{5000, 11000, 5000}, {5000, 5000, 3000}, {9000, 9000, 3000}};
  gFw.rdo = 0x7301f42du;
  if (c.set) c.set(b);
  gFw.readMs = gFw.writeMs = 1;
  for (auto &g : b.p.fPack) g.socPct = c.soc;
  b.start();
}

void settles()
{
  for (const Settle &c : kSettles) {
    for (const bool os4 : {false, true}) {
      gCase = std::string("settles, ") + c.name + (os4 ? ", HyperOS 4" : "");
      PpsPlug b(true, true);
      settling(b, c, os4);
      uint64_t up = 0;
      for (unsigned i = 0; i < 3000; ++i) {
        b.live(100);
        if (!up && (c.pump ? gSession.st.state == PIANO_CPS_CC : b.p.fLink.st.hv == PIANO_CHG_HV_ON)) up = gNow - b.at;
      }
      unsigned writes = 0, turns = 0;      // of the buck's input limit, and how often its direction changed
      uint32_t last = 0;
      int way = 0;
      for (const auto &w : gFw.writes) {
        if (w.at < b.at || w.property != PIANO_MCA_ICL) continue;
        ++writes;
        if (last && w.value != last) {const int d = w.value > last ? 1 : -1; turns += way && d != way; way = d;}
        last = w.value;
      }
      std::printf("  %s: %s after %.1f s; in 5 minutes %u raise(s), %u writes of the input limit, %u turn(s); %u mA at %u mV\n", gCase.c_str(),
                  c.pump ? "pump" : "9 V", double(up) / 1000, b.raises, writes, turns, b.icl(), b.source);
      CHECK(up && up <= c.within && turns <= 2 && b.raises == 1 && !b.ended);
      CHECK(c.pump ? gSession.st.sessions == 1 && b.pumpAmps() > 2.5 : !gSession.st.sessions && b.source == 9000 && b.icl() == c.ma);
    }
  }
  // One reading of pack B that failed: the pump's turn lasts until the next one, and with it the buck's begins, not a charger's cycle later.
  for (unsigned ms = 200; ms <= 1400; ms += 200) {
    gCase = "settles, pack B read " + std::to_string(ms) + " ms after the proof";
    PpsPlug b(true, true);
    settling(b, kSettles[0], false);
    uint64_t proof = 0;
    for (unsigned i = 0; i < 1000 && (!proof || gNow < proof + ms); ++i) {
      gSession.packs[1].ok = false; gSession.packsMs = gNow;
      b.live(10);
      if (!proof && (b.p.fLink.in.valid & PIANO_CHG_IN_PD_STANDARD)) proof = gNow;
    }
    CHECK(proof && gCpFirst && gSession.st.gate == PIANO_CPS_GATE_GAUGES && b.p.fLink.st.hv == PIANO_CHG_HV_OFF);
    gSession.packsMs = 0;
    for (unsigned i = 0; i < 25; ++i) b.live(10);
    CHECK(!gCpFirst && (b.p.fLink.st.raising || b.p.fLink.st.hv != PIANO_CHG_HV_OFF));
  }
  // The proof that stays away ends the 9 V as soon as UCSI gave up, and until then no more than 1600 mA is drawn from it. A slow
  // reading changes nothing else.
  for (const uint32_t ms : {100u, 1000000u}) {
    gCase = "settles, UCSI answers after " + std::to_string(ms) + " ms";
    PpsPlug b(true, true);
    settling(b, kSettles[0], false);
    b.live(20000);
    CHECK(b.source == 9000 && b.icl() == 2800);
    gFw.ppmMs = ms;
    gFw.rdo ^= 1;                                 // the source's answer names 50 mA less
    b.connectorChange(false);
    uint64_t lost = 0, since = 0, down = 0;        // the first loss, and the one that lasts
    for (unsigned i = 0; i < 1500 && !down; ++i) {
      b.live(10);
      const bool gone = !(b.p.fLink.in.valid & PIANO_CHG_IN_PD_STANDARD);
      if (!lost && gone) lost = gNow;
      if (!gone) since = 0; else if (!since) since = gNow;
      if (b.source == 5000) down = gNow;
      else if (since && gNow > since + 200) CHECK(b.icl() <= 1600);   // a reading in flight comes first: 100 ms at most, at any phase
    }
    std::printf("  %s: %s, %lld ms after the proof was gone\n", gCase.c_str(), down ? "back to 5 V" : "9 V stayed", down ? (long long)(down - lost) : 0ll);
    for (unsigned i = 0; ms == 100 && i < 200 && b.icl() != 2800; ++i) b.live(10);   // the end may fall into one more such reading
    CHECK(lost && (ms == 100 ? !down && b.icl() == 2800 : down && down - lost <= 2000));
  }
}

// The same two rules on the decision itself: whose turn it is, is asked before the input goes down and not after; and the 2 s.
void settleRules()
{
  gCase = "settles, one decision";
  PpsPlug b(true, true);
  settling(b, kSettles[0], false);
  PianoChargeInput in{};
  PianoChargeState st{};
  bool begun = false;
  for (unsigned i = 0; i < 20000 && !begun; ++i) {
    in = b.p.fLink.in; st = b.p.fLink.st;
    b.go(10);
    begun = gFw.busUv > 8000000 || b.icl() == 1600;
  }
  CHECK(begun && !st.raising && st.hv == PIANO_CHG_HV_OFF);   // the decision before the one that lowered the input
  in = b.p.fLink.in;
  in.icl_ma = 3000;
  PianoChargePlan plan{};
  const auto decide = [&](PianoChargeState &s, bool first, bool reserve = false) {
    in.cp_first = first; in.cp_reserve = reserve; in.now_ms += 20;
    piano_charge_decide(&b.p.fLink.cfg, &in, &s, &plan);
    return s.raising != 0;
  };
  PianoChargeState turn = st;
  CHECK(!decide(turn, true) && plan.icl_ma == 3000 && !turn.contract_transition);          // the pump's turn: nothing begins
  CHECK(decide(turn, false) && plan.icl_ma == 1600 && turn.contract_transition);           // not its turn: the input goes down
  for (unsigned i = 0; i < 5; ++i) CHECK(decide(turn, true) && plan.icl_ma == 1600);       // and the way is gone to its end
  PianoChargeState retry = turn;
  CHECK(!decide(retry, true, true) && !retry.contract_transition && plan.icl_ma == 3000);  // a due retry of the pump still ends it
  CHECK(!decide(retry, true) && plan.icl_ma == 3000);                                      // and then it is the pump's turn again
  turn.icl_set = 1600; turn.pending = 0; in.icl_ma = 1600;
  CHECK(!decide(turn, true) && turn.hv == PIANO_CHG_HV_ASKED && turn.volt_want_prop == PIANO_CHG_PPS);

  gCase = "settles, the proof's 2 s";
  b.live(20000);
  // being read; a notification open; nobody reads; the bus gone; a health stop; a request that failed; a source of 1 A, being read
  for (const int how : {0, 1, 2, 3, 4, 5, 6}) {
    in = b.p.fLink.in; st = b.p.fLink.st;
    CHECK(st.hv == PIANO_CHG_HV_ON && st.hv_list);
    in.valid &= ~uint32_t(PIANO_CHG_IN_PD_STANDARD);
    in.contract_observing = how != 1 && how != 2; in.contract_notify_pending = how == 1;
    if (how == 3) in.bus_mv = 7000;
    if (how == 4) in.safety &= ~uint32_t(PIANO_CHG_SAFE_LPD_DRY);
    if (how == 5) st.pps_failed = 1;
    if (how == 6) st.hv_ma = 1000;
    const uint64_t from = in.now_ms;
    uint32_t held = 0;
    for (unsigned i = 0; i < 200; ++i) {
      in.now_ms += 20;
      for (auto &ms : st.pending_ms) ms = in.now_ms;
      piano_charge_decide(&b.p.fLink.cfg, &in, &st, &plan);
      CHECK(plan.icl_ma <= (how == 6 && st.hv == PIANO_CHG_HV_ON ? 1000u : 1600u));
      if (st.hv == PIANO_CHG_HV_OFF) {held = uint32_t(in.now_ms - from); break;}
    }
    CHECK(how <= 1 || how == 6 ? held >= 2000 && held <= 2040 : held == 20);
    CHECK(st.volt_want_prop == PIANO_CHG_PD_FIXED && st.volt_want_value == 5000);
  }
}

// GitHub #40 (v1.3.10, HyperOS 4, the original charger; W-633): after the exchange its list is 5-11 V 6 A, 5 V 3 A, 9 V 3 A, and it stood at
// 9 V, 14 W, for good: `pump state=idle gate=source adapter=PD PPS auth=yes rung=PD 9 V sessions=0`, `path=PD 9 V hv=2 pps=0`. A range above
// 5000 mA was left out of the buck's PPS 9 V, so it took the fixed one at 1600 mA. And where the request for that cannot be read, the pump,
// which a gate had kept closed when its turn came, had no way back from it. closed: how long the gate stays so after the exchange (here the
// charge, 95 %; the report does not say which it was). fixedRead, ppsRead: UCSI's word for the two requests names them, or stays the old one.
struct SixAmps {const char *name; uint32_t closed; bool fixedRead, ppsRead;};
const SixAmps kSixAmps[] = {
  {"nothing closed", 0, false, true},
  {"95 % for good", ~0u, false, true},
  {"95 % for good, the PPS request unread", ~0u, false, false},
  {"closed for 20 s", 20000, true, true},
  {"closed for 20 s, the fixed request unread", 20000, false, true},
  {"closed for 5 s, both unread", 5000, false, false},
};

void sixAmps()
{
  for (const SixAmps &c : kSixAmps) {
    gCase = std::string("6 A, ") + c.name;
    PpsPlug b(true, true);
    gA.os4 = gFw.os4 = true;
    gA.after = {{5000, 11000, 6000}, {5000, 5000, 3000}, {9000, 9000, 3000}};
    gA.latency = 10;                              // the report's exchange took 440 ms
    if (!c.fixedRead) gA.rdo9 = 0x7301f441u;
    b.readsPps = c.ppsRead;
    gFw.readMs = gFw.writeMs = 1;
    gFw.list = {{5000, 5000, 3000}, {9000, 9000, 3000}}; gFw.own = {}; gFw.pdState = 2; gFw.rdo = 0x1304b12cu;
    b.keeps = true; b.gives = 6.0; b.ohm = 0.1;
    b.start(); gFw.type = PIANO_CHG_T_PD;
    uint64_t over = 0;
    for (unsigned i = 0; i < 12000; ++i) {
      if (!over && gMipps.verified && !gMippsActive) over = gNow;
      const bool closed = over && c.closed && gNow - over < c.closed;
      for (auto &g : b.p.fPack) {
        if (g.socPct != (closed ? 95 : 50)) gSession.packsMs = 0;
        g.socPct = closed ? 95 : 50;
      }
      if (i < 3000) b.go(10);
      else b.live(100);
    }
    char text[kPumpText];
    b.p.pumpText(text, sizeof text);
    std::printf("  %s: %.0f mV x %.0f mA (pump %.0f), %.1f W\n    %s\n", gCase.c_str(), b.busMv(), (b.amps() + b.pumpAmps()) * 1000,
                b.pumpAmps() * 1000, b.watts(), text);
    CHECK(gA.verified == 1 && b.p.fMca.pdos == 3 && b.p.fMca.pdo[0][2] == 6000);
    if (c.closed == ~0u) {
      CHECK(b.source == 9000 && b.p.fLink.st.hv == PIANO_CHG_HV_ON && !gSession.st.sessions);
      CHECK(!c.ppsRead || (b.p.fLink.st.hv_pps && b.icl() == 2800 && b.watts() > 22));
      CHECK(c.ppsRead || b.icl() == 1600);        // refused, as far as we can see: the fixed 9 V, never less than before
    } else {
      CHECK(gSession.st.state == PIANO_CPS_CC && gSession.st.sessions == 1 && b.pumpAmps() > 2.5 && b.watts() > 30);
    }
    CHECK((std::strstr(text, " turn=soc@") != nullptr) == (c.closed != 0));   // what the report could not say
  }
}

// W-652, report 9e1512c7: a monitor that charges the tablet by the cable that should carry the picture (status 0x404b0000: a UFP that
// feeds us, in an alternate mode). The firmware asks it for its vendors and modes as soon as the tablet is the data host, and our vendor
// command takes the place of the next step. Stock sends none to a partner without Xiaomi's number.
void monitor()
{
  struct Case {const char *name; uint32_t swapAt, svidMs, svid; uint64_t within;};
  const Case cases[] = {
    {"a monitor", 0, 250, 0xff01, 5000},
    {"a monitor that swaps the roles after 200 ms", 200, 250, 0xff01, 5000},
    {"a monitor that swaps the roles after 1.5 s", 1500, 250, 0xff01, 6000},
    {"a dock with another vendor first", 200, 100, 0x05ac, 5000},
    {"a hub that answers no vendor message", 0, 0, 0, 7000},
  };
  for (const Case &c : cases) {
    for (const bool os4 : {false, true}) {
      gCase = std::string(c.name) + (os4 ? ", HyperOS 4" : ", HyperOS 3");
      Adapter a;
      a.os4 = os4; a.device = true; a.swapAt = c.swapAt; a.svidMs = c.svidMs; a.svid = c.svid; a.answers = false;
      Plug b(a);
      b.plugIn();
      b.go(60000);
      std::printf("  %s: %zu command(s), 9 V %.1f s after the plug\n    %s\n", gCase.c_str(), gA.commands.size(), double(b.nine - b.at) / 1000,
                  b.text().c_str());
      CHECK(gA.commands.empty() && !gA.asHost && !gA.exchanges);
      // it charges as before, sooner: no try, no second one
      CHECK(gFw.busUv == 9000000 && b.nine && b.nine - b.at <= c.within && gA.asked9 == 1 && b.icl() == 3000);
      CHECK(gMippsRuns == 1 && !gMippsGone && b.shows("this_attach=failed") && b.shows("(not a Xiaomi charger)") && b.shows("ordinary_pd=1") &&
            b.shows("host=1"));
      char vendor[24];
      std::snprintf(vendor, sizeof vendor, "vendor=%#x ", c.svid);
      CHECK(b.shows(vendor));
      // a Xiaomi charger afterwards has its exchange
      b.unplug();
      b.go(6000);
      gA = {};
      gA.os4 = os4;
      b.source();
      b.plugIn();
      b.go(15000);
      CHECK(gA.exchanges == 1 && gA.verified == 1);
    }
  }
  // the swap comes in the middle of the exchange: no further command
  gCase = "the roles swap in the exchange";
  Adapter a;
  a.device = true; a.swapAt = 2700; a.svid = 0xff01; a.answers = false;
  Plug b(a);
  b.plugIn();
  b.go(60000);
  std::printf("  %s: %zu command(s), 9 V %.1f s after the plug\n    %s\n", gCase.c_str(), gA.commands.size(), double(b.nine - b.at) / 1000,
              b.text().c_str());
  CHECK(!gA.asHost && gA.commands.size() == 1 && gA.exchanges == 1 && !gA.verify && b.nine && b.shows("(not a Xiaomi charger)"));
  // a Xiaomi charger that is a USB device to us is known by its number
  gCase = "a Xiaomi charger with the tablet as data host";
  a = {};
  a.device = true; a.svidMs = 400;
  Plug x(a);
  x.plugIn();
  x.go(20000);
  CHECK(!gA.asHost && gA.exchanges == 1 && gA.verified == 1 && x.shows("vendor=0x2717 "));
}

// Pure helpers.
void table()
{
  gCase = "another try";
  CHECK(piano_mipps_again(PIANO_MIPPS_E_TIMEOUT, 1, 0) && !piano_mipps_again(PIANO_MIPPS_E_TIMEOUT, 2, 0));
  CHECK(piano_mipps_again(PIANO_MIPPS_E_GONE, 2, 1) && !piano_mipps_again(PIANO_MIPPS_E_GONE, 3, 1) && !piano_mipps_again(PIANO_MIPPS_E_GONE, 1, 2));
  CHECK(!piano_mipps_again(PIANO_MIPPS_E_VENDOR, 1, 0));
  CHECK(!piano_mipps_again(PIANO_MIPPS_E_NOADAPTER, 1, 0) && !piano_mipps_again(PIANO_MIPPS_E_NOKEY, 0, 0) && !piano_mipps_again(PIANO_MIPPS_OK, 1, 0));
  for (uint32_t i = 0; i < 22; ++i) CHECK(std::strcmp(piano_mipps_step_name(i), "?"));
  CHECK(!std::strcmp(piano_mipps_step_name(22), "?"));
}
}  // namespace

int main(int argc, char **argv)
{
  testKeys();
  const struct {const char *name; void (*run)();} cases[] = {{"passes", passes}, {"fails", fails}, {"recovers", recovers}, {"idle", idle},
                                                           {"pps", ppsOfUcsiOnly}, {"pump", pumpOnUcsiOnly}, {"list", newListUnderThePump}, {"quiet", quietLog}, {"os4", hyperOs4}, {"settles", settles},
                                                           {"rules", settleRules}, {"table", table}, {"6a", sixAmps}, {"monitor", monitor}};
  bool ran = false;
  for (const auto &c : cases) {
    if (argc > 1 && std::strcmp(argv[1], c.name)) continue;
    ran = true;
    c.run();
  }
  std::printf("mipps_attach_host: %u checks, %u failure(s)\n", gChecks, gFailed);
  return !ran || gFailed ? 1 : 0;
}
