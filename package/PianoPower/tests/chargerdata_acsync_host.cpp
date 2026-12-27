// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests of the battery's ChargerData (ChargerData.h), the root domain's AC adaptor mirror and the published external power's
// debounce (AcDebounce.h/.c): the reasons from the real ChargePolicy (the 80/75 SoC hold, the board thermistors, the restart,
// the pause), the message bits and their once-per-edge rule, and the PD 5 V -> 9 V blip against a real unplug. No device:
// PIANO_TEST_NO_REAL_DEVICE=1 is all this needs. Built by run-charge-host.sh and build-native-piano-power.sh:
//   cc -std=c11 -fsanitize=address,undefined -c AcDebounce.c ChargePolicy.c
//   c++ -std=c++20 -fsanitize=address,undefined -I .. chargerdata_acsync_host.cpp AcDebounce.o ChargePolicy.o
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "AcDebounce.h"
#include "ChargerData.h"

using namespace pianopower;

static int gFailures = 0, gChecks = 0;
#define CHECK(cond)                                                                 \
  do {                                                                              \
    ++gChecks;                                                                      \
    if (!(cond)) {                                                                  \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
      ++gFailures;                                                                  \
    }                                                                               \
  } while (0)

// ------------------------------------------------------------------------------------------------ a small charger firmware model
// ChargePolicy against a 5 V DCP and the two packs: the writes taken and acknowledged, the battery taking current while enabled.
struct Policy {
  PianoChargeConfig cfg;
  PianoChargeState st;
  PianoChargePlan plan;
  PianoChargeInput in;
  uint32_t icl = 100, fcc = 0, fv = 4400, boardValid = 0;
  int enable = 1, soc = 50, type = PIANO_CHG_T_DCP;
  int conn1Dc = 310, conn2Dc = 300, chgrDc = 330;
  uint64_t now = 0;

  Policy()
  {
    piano_charge_config_default(&cfg);
    piano_charge_init(&st);
    std::memset(&plan, 0, sizeof plan);
  }
  void fill()
  {
    std::memset(&in, 0, sizeof in);
    in.now_ms = now;
    in.generation = 1;
    in.valid = PIANO_CHG_IN_BUS | PIANO_CHG_IN_TYPE | PIANO_CHG_IN_ICL | PIANO_CHG_IN_ENABLE | PIANO_CHG_IN_FV |
               PIANO_CHG_IN_VERIFY | PIANO_CHG_IN_TBAT | PIANO_CHG_IN_TYPEC | PIANO_CHG_IN_GAUGES | boardValid;
    in.bus_mv = 5000;
    in.type = type;
    in.icl_ma = int32_t(icl);
    in.enable = enable;
    in.fv_raw = 2 * int32_t(fv) - 3600;
    in.tbat_c = 30;
    in.typec_source = 1;
    in.rp_ma = 3000;
    in.t_ntc_dc = 300;
    in.t_chgr_dc = chgrDc;
    in.t_conn1_dc = conn1Dc;
    in.t_conn2_dc = conn2Dc;
    in.soc_max_pct = soc;
    in.soc_min_pct = soc > 0 ? soc - 1 : 0;
    in.vbat_max_mv = 3900;
    in.t_warm_dc = 300;
    in.t_cool_dc = 290;
    in.ibat_ma = enable ? 1000 : 0;
  }
  void step(uint64_t dt = 5000)
  {
    now += dt;
    fill();
    piano_charge_decide(&cfg, &in, &st, &plan);
    for (unsigned i = 0; i < plan.writes; ++i) {
      const PianoChargeWrite &w = plan.write[i];
      switch (w.property) {
      case PIANO_CHG_ICL: icl = w.value; break;
      case PIANO_CHG_FCC: fcc = w.value; break;
      case PIANO_CHG_FV: fv = w.value; break;
      case PIANO_CHG_ENABLE: enable = int(w.value); break;
      default: break;
      }
      piano_charge_ack(&st, w.property, w.value, 0);
    }
  }
  // what the publisher (PianoPower.cpp publishBattery) makes of it: a source connected, charging = enabled and taking current
  BatteryValues values() const
  {
    BatteryValues v;
    v.known = v.installed = true;
    v.external = v.chargeCapable = true;
    v.charging = enable == 1 && plan.charge;
    mapChargerHolds(v, st, plan);
    return v;
  }
};

static BatteryValues onPower(bool charging)
{
  BatteryValues v;
  v.known = v.installed = v.external = v.chargeCapable = true;
  v.charging = charging;
  return v;
}

// ---------------------------------------------------------------------------------------------------------------- B1: ChargerData
static void testChargerDataPure()
{
  {   // on battery: nothing to explain, whatever a stale hold says
    BatteryValues v;
    v.known = true;
    v.holdSoc = v.holdThermal = v.slowThermal = true;
    const ChargerDataPub d = chargerData(v);
    CHECK(!d.isCharging && d.notChargingReason == 0 && d.slowChargingReason == 0);
  }
  {   // charging normally (5 V or the 9 V buck): IsCharging, no reason
    const ChargerDataPub d = chargerData(onPower(true));
    CHECK(d.isCharging && d.notChargingReason == 0 && d.slowChargingReason == 0);
  }
  {   // the bare "AC attached; not charging": the generic 0x1, never 0
    const ChargerDataPub d = chargerData(onPower(false));
    CHECK(!d.isCharging && d.notChargingReason == kNotChargingGeneric && d.notChargingReason == 0x1 && d.slowChargingReason == 0);
  }
  {   // the SoC hold
    BatteryValues v = onPower(false);
    v.holdSoc = true;
    CHECK(chargerData(v).notChargingReason == 0x01000000u && chargerData(v).notChargingReason == kNotChargingSocHold);
    v.holdThermal = v.holdRestart = true;   // the limit outranks a thermal stop and the restart
    CHECK(chargerData(v).notChargingReason == kNotChargingSocHold);
    v.holdPause = true;                      // the user's pause outranks the limit
    CHECK(chargerData(v).notChargingReason == kNotChargingPause && kNotChargingPause == 0x8);
  }
  {
    BatteryValues v = onPower(false);
    v.holdThermal = true;
    CHECK(chargerData(v).notChargingReason == kNotChargingThermal && kNotChargingThermal == 0x2);
    v.holdThermal = false;
    v.holdRestart = true;
    CHECK(chargerData(v).notChargingReason == kNotChargingRestart && kNotChargingRestart == 0x4);
  }
  {   // slow reasons only while charging
    BatteryValues v = onPower(true);
    v.slowThermal = true;
    v.holdSoc = true;   // a stale hold flag while charging: not a reason
    ChargerDataPub d = chargerData(v);
    CHECK(d.isCharging && d.notChargingReason == 0 && d.slowChargingReason == kSlowChargingThermal && kSlowChargingThermal == 0x1);
    v.slowThermal = false;
    v.slowPort = true;
    d = chargerData(v);
    CHECK(d.slowChargingReason == kSlowChargingPort && kSlowChargingPort == 0x2);
    v.slowThermal = true;   // thermal outranks the port
    CHECK(chargerData(v).slowChargingReason == kSlowChargingThermal);
    v.charging = false;
    d = chargerData(v);
    CHECK(!d.isCharging && d.slowChargingReason == 0 && d.notChargingReason == kNotChargingSocHold);
  }
  // the distinct codes are distinct and non-zero
  const uint32_t codes[] = {kNotChargingGeneric, kNotChargingThermal, kNotChargingRestart, kNotChargingPause, kNotChargingSocHold};
  for (unsigned i = 0; i < 5; ++i) {
    CHECK(codes[i] != 0);
    for (unsigned j = i + 1; j < 5; ++j) CHECK(codes[i] != codes[j]);
  }
}

static void testChargerHoldsFromPlan()
{
  PianoChargeState s;
  PianoChargePlan p;
  std::memset(&s, 0, sizeof s);
  std::memset(&p, 0, sizeof p);
  BatteryValues v;
  mapChargerHolds(v, s, p);
  CHECK(!v.holdSoc && !v.holdThermal && !v.holdRestart && !v.holdPause && !v.slowThermal && !v.slowPort);
  const uint8_t thermal[] = {PIANO_CHG_OFF_HOT, PIANO_CHG_OFF_COLD, PIANO_CHG_OFF_WARM_FV};
  for (uint8_t w : thermal) {
    p.why_off = w;
    mapChargerHolds(v, s, p);
    CHECK(v.holdThermal && !v.holdSoc && !v.holdPause);
  }
  const uint8_t generic[] = {PIANO_CHG_OFF_SLEEP, PIANO_CHG_OFF_ADMIN, PIANO_CHG_OFF_STALE, PIANO_CHG_OFF_FAULT, PIANO_CHG_OFF_FIRMWARE};
  for (uint8_t w : generic) {
    p.why_off = w;
    mapChargerHolds(v, s, p);
    BatteryValues n = onPower(false);
    mapChargerHolds(n, s, p);
    CHECK(chargerData(n).notChargingReason == kNotChargingGeneric);
  }
  p.why_off = PIANO_CHG_OFF_LIMIT;
  mapChargerHolds(v, s, p);
  CHECK(v.holdSoc);
  p.why_off = PIANO_CHG_OFF_NONE;
  s.hold = 1;   // an established hold the plan has not restated
  mapChargerHolds(v, s, p);
  CHECK(v.holdSoc);
  s.hold = 0;
  p.why_off = PIANO_CHG_OFF_PAUSE;
  mapChargerHolds(v, s, p);
  CHECK(v.holdPause && !v.holdSoc);
  p.why_off = PIANO_CHG_OFF_NONE;
  p.icl_why = PIANO_CHG_ICL_CONN;
  mapChargerHolds(v, s, p);
  CHECK(v.slowThermal && v.holdThermal);
  p.icl_why = PIANO_CHG_ICL_CHGR;
  mapChargerHolds(v, s, p);
  CHECK(v.slowThermal && v.holdThermal);
  p.icl_why = PIANO_CHG_ICL_RP;
  mapChargerHolds(v, s, p);
  CHECK(!v.slowThermal && !v.holdThermal);
  p.cls = PIANO_CHG_C_SDP;
  mapChargerHolds(v, s, p);
  CHECK(v.slowPort);
  p.cls = PIANO_CHG_C_DCP;
  mapChargerHolds(v, s, p);
  CHECK(!v.slowPort);
  p.kick_stage = PIANO_CHG_KICK_STOPPING;
  mapChargerHolds(v, s, p);
  CHECK(v.holdRestart);
  p.kick_stage = PIANO_CHG_KICK_RESUMING;
  mapChargerHolds(v, s, p);
  CHECK(v.holdRestart);
  p.kick_stage = PIANO_CHG_KICK_WATCHING;
  mapChargerHolds(v, s, p);
  CHECK(!v.holdRestart);
}

// The real policy: the shipped 80/75 limit, then the board thermistors.
static void testChargerDataFromPolicy()
{
  {   // the policy stays as shipped: stop 80, resume 75 (AGENTS.md:19; ChargePolicy.c piano_charge_config_default)
    PianoChargeConfig c;
    piano_charge_config_default(&c);
    CHECK(c.stop_pct == 80 && c.resume_pct == 75);
  }
  Policy p;
  CHECK(piano_charge_config_limit(&p.cfg, 1, 80, 75) == 0 && p.cfg.limit);
  p.soc = 70;
  for (int i = 0; i < 6; ++i) p.step();
  CHECK(p.plan.charge && p.enable == 1);
  ChargerDataPub d = chargerData(p.values());
  CHECK(d.isCharging && d.notChargingReason == 0 && d.slowChargingReason == 0);
  // 82 %: the stop, published as the SoC hold
  p.soc = 82;
  p.step();
  CHECK(p.plan.why_off == PIANO_CHG_OFF_LIMIT && p.enable == 0);
  d = chargerData(p.values());
  CHECK(!d.isCharging && d.notChargingReason == 0x01000000u && d.slowChargingReason == 0);
  // 76 %: still held (the hysteresis), still the SoC hold
  p.soc = 76;
  for (int i = 0; i < 3; ++i) p.step();
  CHECK(p.st.hold && p.enable == 0);
  CHECK(chargerData(p.values()).notChargingReason == kNotChargingSocHold);
  // 75 %: resumes; no reason any more
  p.soc = 75;
  p.step();
  CHECK(p.plan.charge && p.enable == 1);
  d = chargerData(p.values());
  CHECK(d.isCharging && d.notChargingReason == 0);

  // a connector at 61 degC: the input at 100 mA. Charging still: SlowChargingReason thermal; not charging: NotChargingReason thermal
  Policy t;
  t.boardValid = PIANO_CHG_IN_CONN1 | PIANO_CHG_IN_CONN2;
  for (int i = 0; i < 4; ++i) t.step();
  CHECK(t.plan.icl_why != PIANO_CHG_ICL_CONN && t.icl > 100);
  CHECK(chargerData(t.values()).slowChargingReason == 0);
  t.conn1Dc = 610;
  t.step();
  CHECK(t.plan.icl_why == PIANO_CHG_ICL_CONN && t.icl == 100);
  BatteryValues v = t.values();
  CHECK(v.charging);
  d = chargerData(v);
  CHECK(d.isCharging && d.slowChargingReason == kSlowChargingThermal && d.notChargingReason == 0);
  v.charging = false;   // 100 mA does not cover the system: the packs take nothing
  d = chargerData(v);
  CHECK(!d.isCharging && d.notChargingReason == kNotChargingThermal);
  // both below 50: released, no reason
  t.conn1Dc = 400;
  t.step();
  CHECK(t.plan.icl_why != PIANO_CHG_ICL_CONN);
  CHECK(chargerData(t.values()).slowChargingReason == 0);
  // the charger at 85 degC: 500 mA at most
  t.boardValid |= PIANO_CHG_IN_CHGR;
  t.chgrDc = 860;
  t.step();
  CHECK(t.plan.icl_why == PIANO_CHG_ICL_CHGR && t.icl == 500);
  CHECK(chargerData(t.values()).slowChargingReason == kSlowChargingThermal);

  // an SDP computer port: the 500 mA row, charging slowly for the port's sake
  Policy u;
  u.type = PIANO_CHG_T_SDP;
  for (int i = 0; i < 4; ++i) u.step();
  CHECK(u.plan.cls == PIANO_CHG_C_SDP);
  v = u.values();
  if (v.charging) CHECK(chargerData(v).slowChargingReason == kSlowChargingPort);
  v.charging = true;
  CHECK(chargerData(v).slowChargingReason == kSlowChargingPort);

  // the pause: the charger powers the system
  Policy w;
  w.cfg.pause = 1;
  for (int i = 0; i < 4; ++i) w.step();
  CHECK(w.plan.why_off == PIANO_CHG_OFF_PAUSE);
  d = chargerData(w.values());
  CHECK(!d.isCharging && d.notChargingReason == kNotChargingPause);
}

// ---------------------------------------------------------------------------------------------------- B2: the root domain mirror
// The publisher's sequence: each publication's (debounced) external power to piano_ac_root_sync_due, sent and marked done when due.
struct Root {
  PianoAcRootSync sync{};
  unsigned sent = 0;
  uint32_t last = 0;
  bool connected = true;   // IOPMrootDomain's acAdaptorConnected starts true
  void publish(bool external)
  {
    uint32_t msg = 0;
    if (!piano_ac_root_sync_due(&sync, external, &msg)) return;
    sent++;
    last = msg;
    // IOPMrootDomain::handlePowerNotification
    if (msg & PIANO_IOPM_SET_AC_ADAPTOR_CONNECTED) connected = (msg & PIANO_IOPM_SET_VALUE) != 0;
    piano_ac_root_sync_done(&sync, external);
  }
};

static void testRootSync()
{
  CHECK(PIANO_IOPM_SET_VALUE == 0x10000u && PIANO_IOPM_SET_AC_ADAPTOR_CONNECTED == 0x40000u);
  {   // booted on battery: the first publication says so (the kernel's true from boot is corrected)
    Root r;
    CHECK(r.connected);
    r.publish(false);
    CHECK(r.sent == 1 && r.last == PIANO_IOPM_SET_AC_ADAPTOR_CONNECTED && !r.connected);
    // steady on battery: nothing more
    for (int i = 0; i < 20; ++i) r.publish(false);
    CHECK(r.sent == 1);
    // 0 -> 1: one message with kIOPMSetValue
    r.publish(true);
    CHECK(r.sent == 2 && r.last == (PIANO_IOPM_SET_AC_ADAPTOR_CONNECTED | PIANO_IOPM_SET_VALUE) && r.connected);
    for (int i = 0; i < 20; ++i) r.publish(true);
    CHECK(r.sent == 2 && r.sync.messages == 2);
    // 1 -> 0: one message without it
    r.publish(false);
    CHECK(r.sent == 3 && r.last == PIANO_IOPM_SET_AC_ADAPTOR_CONNECTED && !r.connected);
    r.publish(false);
    CHECK(r.sent == 3);
  }
  {   // booted on power: the first publication is sent too (once), then nothing while unchanged
    Root r;
    r.publish(true);
    CHECK(r.sent == 1 && r.connected && (r.last & PIANO_IOPM_SET_VALUE));
    r.publish(true);
    CHECK(r.sent == 1);
  }
  {   // no root domain yet: not marked done, so the next publication sends it
    PianoAcRootSync s{};
    uint32_t msg = 0;
    CHECK(piano_ac_root_sync_due(&s, 0, &msg) && msg == PIANO_IOPM_SET_AC_ADAPTOR_CONNECTED);
    CHECK(piano_ac_root_sync_due(&s, 0, &msg));   // still due
    piano_ac_root_sync_done(&s, 0);
    CHECK(!piano_ac_root_sync_due(&s, 0, &msg));
    CHECK(piano_ac_root_sync_due(&s, 5, &msg) && msg == (PIANO_IOPM_SET_AC_ADAPTOR_CONNECTED | PIANO_IOPM_SET_VALUE));
  }
}

// ------------------------------------------------------------------------------------------------------------ B3: the debounce
static void testDebounce()
{
  CHECK(PIANO_AC_STEP_MS == 500u && PIANO_AC_MIN_STEP_MS == 450u && PIANO_AC_CONFIRMS == 2u);
  {   // the first observation is taken as it is, either way
    PianoAcDebounce d{};
    PianoAcStep s = piano_ac_debounce_step(&d, 1000, 0, PIANO_AC_GONE_NONE);
    CHECK(s.what == PIANO_AC_FIRST && !s.published && !s.recheck_ms);
    PianoAcDebounce e{};
    s = piano_ac_debounce_step(&e, 1000, 1, PIANO_AC_GONE_NONE);
    CHECK(s.what == PIANO_AC_FIRST && s.published);
  }
  {   // 0 -> 1: at once (0 ms)
    PianoAcDebounce d{};
    piano_ac_debounce_step(&d, 1000, 0, PIANO_AC_GONE_NONE);
    const PianoAcStep s = piano_ac_debounce_step(&d, 1001, 1, PIANO_AC_GONE_NONE);
    CHECK(s.what == PIANO_AC_ATTACH && s.published && s.changed && !s.recheck_ms);
  }
  {   // a PD 5 V -> 9 V blip: the online flag 0 for one poll (UCSI busy with the renegotiation: nothing usable), 1 again 200 ms later
    PianoAcDebounce d{};
    piano_ac_debounce_step(&d, 10000, 1, PIANO_AC_GONE_NONE);
    PianoAcStep s = piano_ac_debounce_step(&d, 20000, 0, PIANO_AC_GONE_NONE);
    CHECK(s.what == PIANO_AC_HOLDING && s.published && !s.changed && s.confirms == 1 && s.recheck_ms == 20000 + PIANO_AC_STEP_MS);
    s = piano_ac_debounce_step(&d, 20200, 1, PIANO_AC_GONE_NONE);
    CHECK(s.what == PIANO_AC_ABSORBED && s.published && !s.changed && !s.recheck_ms && d.absorbed == 1 && d.confirmed == 0);
    // and a PPS APDO renegotiation blip at the recheck itself: the second observation reads 1 again
    s = piano_ac_debounce_step(&d, 30000, 0, PIANO_AC_GONE_NONE);
    CHECK(s.published && s.recheck_ms == 30500);
    s = piano_ac_debounce_step(&d, 30500, 1, PIANO_AC_GONE_NONE);
    CHECK(s.what == PIANO_AC_ABSORBED && s.published && d.absorbed == 2);
  }
  {   // a real unplug without UCSI: two observations >= 450 ms apart, then 1 -> 0
    PianoAcDebounce d{};
    piano_ac_debounce_step(&d, 0, 1, PIANO_AC_GONE_NONE);
    PianoAcStep s = piano_ac_debounce_step(&d, 5000, 0, PIANO_AC_GONE_NONE);
    CHECK(s.published && s.confirms == 1);
    // observations in between (the policy's 200 ms decisions) do not count
    s = piano_ac_debounce_step(&d, 5200, 0, PIANO_AC_GONE_NONE);
    CHECK(s.what == PIANO_AC_HOLDING && s.published && s.confirms == 1 && s.recheck_ms == 5500);
    s = piano_ac_debounce_step(&d, 5449, 0, PIANO_AC_GONE_NONE);
    CHECK(s.published && s.confirms == 1);
    // 450 ms after the first: confirmed
    s = piano_ac_debounce_step(&d, 5450, 0, PIANO_AC_GONE_NONE);
    CHECK(s.what == PIANO_AC_DROP_CONFIRMED && !s.published && s.changed && !s.recheck_ms && d.confirmed == 1);
    s = piano_ac_debounce_step(&d, 6000, 0, PIANO_AC_GONE_NONE);
    CHECK(s.what == PIANO_AC_STEADY && !s.published && !s.changed);
    // re-plug: at once
    s = piano_ac_debounce_step(&d, 9000, 1, PIANO_AC_GONE_NONE);
    CHECK(s.what == PIANO_AC_ATTACH && s.published && s.changed);
  }
  {   // the recheck cadence: observed at recheck_ms each time, two observations drop it
    PianoAcDebounce d{};
    piano_ac_debounce_step(&d, 0, 1, PIANO_AC_GONE_NONE);
    PianoAcStep s = piano_ac_debounce_step(&d, 100, 0, PIANO_AC_GONE_NONE);
    const uint64_t first = 100;
    CHECK(s.recheck_ms == first + 500);
    s = piano_ac_debounce_step(&d, s.recheck_ms, 0, PIANO_AC_GONE_NONE);
    CHECK(!s.published && s.changed);
  }
  {   // an explicit UCSI disconnect: at once, even mid-hold; and our own bus likewise
    PianoAcDebounce d{};
    piano_ac_debounce_step(&d, 0, 1, PIANO_AC_GONE_NONE);
    PianoAcStep s = piano_ac_debounce_step(&d, 100, 0, PIANO_AC_GONE_UCSI);
    CHECK(s.what == PIANO_AC_DROP_EXPLICIT && !s.published && s.changed && !s.recheck_ms && d.explicit_drops == 1);
    piano_ac_debounce_step(&d, 200, 1, PIANO_AC_GONE_NONE);
    s = piano_ac_debounce_step(&d, 300, 0, PIANO_AC_GONE_NONE);
    CHECK(s.published);
    s = piano_ac_debounce_step(&d, 350, 0, PIANO_AC_GONE_UCSI);
    CHECK(s.what == PIANO_AC_DROP_EXPLICIT && !s.published);
    piano_ac_debounce_step(&d, 400, 1, PIANO_AC_GONE_NONE);
    s = piano_ac_debounce_step(&d, 500, 0, PIANO_AC_GONE_OWN_BUS);
    CHECK(s.what == PIANO_AC_DROP_EXPLICIT && !s.published);
  }
  {   // a source seen wins over a stale UCSI "gone" (the existing rule: the online flag or the port keeps AC)
    PianoAcDebounce d{};
    piano_ac_debounce_step(&d, 0, 1, PIANO_AC_GONE_NONE);
    const PianoAcStep s = piano_ac_debounce_step(&d, 100, 1, PIANO_AC_GONE_UCSI);
    CHECK(s.published && s.what == PIANO_AC_STEADY);
  }
  {   // a clock that goes back never counts as spaced
    PianoAcDebounce d{};
    piano_ac_debounce_step(&d, 0, 1, PIANO_AC_GONE_NONE);
    piano_ac_debounce_step(&d, 10000, 0, PIANO_AC_GONE_NONE);
    PianoAcStep s = piano_ac_debounce_step(&d, 5000, 0, PIANO_AC_GONE_NONE);
    CHECK(s.published && s.confirms == 1 && s.recheck_ms == 5500);
    s = piano_ac_debounce_step(&d, 5450, 0, PIANO_AC_GONE_NONE);
    CHECK(!s.published);
  }
}

// ---------------------------------------------------------------------------------- B2 + B3 together: what the kernel is told
static void testDebouncedRootSync()
{
  PianoAcDebounce d{};
  Root r;
  auto publish = [&](uint64_t now, int raw, int gone) {
    const PianoAcStep s = piano_ac_debounce_step(&d, now, raw, gone);
    r.publish(s.published);
    return s;
  };
  // booted unplugged
  publish(1000, 0, PIANO_AC_GONE_NONE);
  CHECK(r.sent == 1 && !r.connected);
  // plugged: at once
  publish(2000, 1, PIANO_AC_GONE_NONE);
  CHECK(r.sent == 2 && r.connected);
  // 5 V -> 9 V: one poll of 0, absorbed: the kernel sees no edge at all
  publish(3000, 0, PIANO_AC_GONE_NONE);
  publish(3200, 1, PIANO_AC_GONE_NONE);
  CHECK(r.sent == 2 && r.connected);
  // steady polls: nothing
  for (uint64_t t = 4000; t < 60000; t += 5000) publish(t, 1, PIANO_AC_GONE_NONE);
  CHECK(r.sent == 2);
  // unplug with only the online flag: two spaced polls, then one 1 -> 0
  publish(70000, 0, PIANO_AC_GONE_NONE);
  CHECK(r.sent == 2 && r.connected);
  publish(70500, 0, PIANO_AC_GONE_NONE);
  CHECK(r.sent == 3 && !r.connected && r.last == PIANO_IOPM_SET_AC_ADAPTOR_CONNECTED);
  // re-plug, then a UCSI-confirmed unplug: both at once
  publish(80000, 1, PIANO_AC_GONE_NONE);
  CHECK(r.sent == 4 && r.connected);
  publish(81000, 0, PIANO_AC_GONE_UCSI);
  CHECK(r.sent == 5 && !r.connected);
  for (uint64_t t = 82000; t < 90000; t += 500) publish(t, 0, PIANO_AC_GONE_UCSI);
  CHECK(r.sent == 5);
}

// Randomised: whatever the observations, the published value never drops without either an explicit reason or two spaced 0s,
// an attach is always at once, and the root domain is told exactly once per published change (plus the first).
static void testDebounceFuzz()
{
  unsigned seed = 12345;
  auto rnd = [&](unsigned n) {seed = seed * 1103515245u + 12345u; return (seed >> 16) % n;};
  for (int run = 0; run < 200; ++run) {
    PianoAcDebounce d{};
    Root r;
    uint64_t now = rnd(1000);
    int published = -1;
    unsigned changes = 0;
    uint64_t firstZero = 0;
    bool zeroRun = false;
    for (int i = 0; i < 400; ++i) {
      now += 50 + rnd(700);
      const int raw = rnd(3) != 0;
      const int gone = raw ? (rnd(8) == 0 ? PIANO_AC_GONE_UCSI : 0) : (rnd(6) == 0 ? int(1 + rnd(2)) : 0);
      const PianoAcStep s = piano_ac_debounce_step(&d, now, raw, gone);
      if (raw) CHECK(s.published);
      if (!raw && !zeroRun) {zeroRun = true; firstZero = now;}
      if (raw) zeroRun = false;
      if (published == 1 && !s.published) {
        CHECK(!raw);
        CHECK(gone != 0 || now >= firstZero + PIANO_AC_MIN_STEP_MS);
      }
      if (published >= 0 && int(s.published) != published) changes++;
      CHECK(s.changed == (published >= 0 && int(s.published) != published));
      if (s.recheck_ms) CHECK(s.published && s.recheck_ms > now - PIANO_AC_MIN_STEP_MS);
      published = s.published;
      r.publish(s.published);
      CHECK(r.connected == bool(s.published));
    }
    CHECK(r.sent == changes + 1);
  }
}

int main()
{
  testChargerDataPure();
  testChargerHoldsFromPlan();
  testChargerDataFromPolicy();
  testRootSync();
  testDebounce();
  testDebouncedRootSync();
  testDebounceFuzz();
  if (gFailures) {
    std::fprintf(stderr, "chargerdata_acsync_host: %d of %d checks FAILED\n", gFailures, gChecks);
    return EXIT_FAILURE;
  }
  std::printf("chargerdata_acsync_host: all %d checks passed (ChargerData, root domain AC sync, AC debounce)\n", gChecks);
  return EXIT_SUCCESS;
}
