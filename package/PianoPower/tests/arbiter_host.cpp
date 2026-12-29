// SPDX-License-Identifier: BSD-2-Clause-Patent
// The USB-C connector's plan and live switches (package/include/PianoUsbcArbiter.h): epochs, PAN ownership, the display's admission, the
// switch store with its dead-man timer, and the display route's holder driven through every ordering of the dock's events: attach, USB and DP
// notifications, a flip, its failure, detach, an old PAN, epoch loss, a power-role change, sleep.
#include "PianoUsbcArbiter.h"
#include "../../include/tests/PianoUsbcDockCapture.h"
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

using namespace pianousbc;

static unsigned gChecks, gFailures;
#define CHECK(x)                                                                \
  do {                                                                          \
    ++gChecks;                                                                  \
    if (!(x)) {                                                                 \
      if (++gFailures < 20) std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); \
    }                                                                           \
  } while (0)

enum Partner : uint8_t { kNone = 0, kDfp = 1, kUfp = 2, kCableUfp = 4 };

static PianoUsbcObservation sample(uint32_t generation, uint64_t now, bool connected, uint8_t partner = kUfp, bool provider = false,
                                   bool usb = true)
{
  PianoUsbcObservation s{};
  s.version = PIANO_USBC_OBSERVATION_VERSION;
  s.owned = s.ready = s.valid = 1;
  s.generation = generation;
  s.updated_ms = now;
  s.expires_ms = now + 15000;
  s.connector = 1;
  s.status_bytes = 16;
  uint32_t w = 0;
  if (connected) w |= 1u << 19 | uint32_t(partner) << 29 | (usb ? 1u << 21 : 0);
  if (connected && provider) w |= 1u << 20;
  std::memcpy(s.status, &w, 4);
  return s;
}

static std::array<uint8_t, 32> pan(uint8_t mux, uint8_t orientation = 0, uint8_t pin = 0, bool hpd = false, bool irq = false)
{
  std::array<uint8_t, 32> d{};
  const uint32_t owner = 0x800c, type = 1, op = 0x16u | (pin ? 0xff01u << 16 : 0);
  std::memcpy(d.data(), &owner, 4);
  std::memcpy(d.data() + 4, &type, 4);
  std::memcpy(d.data() + 8, &op, 4);
  d[12] = 0;
  d[13] = orientation;
  d[14] = mux;
  d[20] = uint8_t(pin | (hpd ? 0x40 : 0) | (irq ? 0x80 : 0));
  return d;
}

static void testPolicy()
{
  PolicyStore store;
  PianoUsbcPolicy p = store.snapshot(0);
  for (unsigned sw = 0; sw != PIANO_USBC_SW_COUNT; ++sw) CHECK(policyGet(p, sw, 7) == 7);   // unset = the consumer's boot value
  PianoUsbcPolicy none{};                                                                   // no PianoPower: version 0
  CHECK(policyGet(none, PIANO_USBC_SW_DP, 1) == 1);
  CHECK(!store.write(PIANO_USBC_SW_DP, 3, 10) && !store.write(PIANO_USBC_SW_LANES, 4, 10));
  CHECK(store.write(PIANO_USBC_SW_DP, 4, 10) && store.write(PIANO_USBC_SW_LANES, 3, 10) && store.write(PIANO_USBC_SW_COUNT, 0, 10));
  p = store.snapshot(20);
  CHECK(policyGet(p, PIANO_USBC_SW_DP, 0) == 3 && policyGet(p, PIANO_USBC_SW_LANES, 0) == 4);
  CHECK(!store.write(PIANO_USBC_SW_DP, -1, 30));   // -1 unsets
  p = store.snapshot(30);
  CHECK(policyGet(p, PIANO_USBC_SW_DP, 2) == 2 && !((p.set >> PIANO_USBC_SW_DP) & 1u));
  // The dead-man timer: no renewal for lease_s seconds turns the display off; the lanes policy goes back to its boot value.
  CHECK(!store.write(PIANO_USBC_SW_DP, 3, 1000) && !store.write(PIANO_USBC_SW_LEASE_S, 60, 1000));
  CHECK(store.remaining(31000) == 30000);
  p = store.snapshot(61000);
  CHECK(!p.expired && policyGet(p, PIANO_USBC_SW_DP, 0) == 3);
  const uint32_t serial = p.serial;
  p = store.snapshot(61001);
  CHECK(p.expired && p.serial == serial + 1 && store.remaining(61001) == 0);
  CHECK(policyGet(p, PIANO_USBC_SW_DP, 3) == 0 && policyGet(p, PIANO_USBC_SW_LANES, 2) == 2);
  CHECK(store.snapshot(99999).expired);   // latched
  store.renew(100000);
  p = store.snapshot(100001);
  CHECK(!p.expired && policyGet(p, PIANO_USBC_SW_DP, 0) == 3);
  store.reset(100002);
  p = store.snapshot(1000000);
  CHECK(!p.set && !p.expired && policyGet(p, PIANO_USBC_SW_DP, 1) == 1);
  CHECK(!store.write(PIANO_USBC_SW_LEASE_S, 0, 5));   // 0: no timer
  CHECK(!store.snapshot(UINT64_MAX / 2).expired);
}

static void testEpochsAndPan()
{
  Arbiter a;
  uint64_t now = 1000;
  CHECK(a.plan().version == PIANO_USBC_PLAN_VERSION && !a.plan().valid);
  a.ucsi(sample(3, now, false), now);
  const uint64_t empty = a.epoch();
  CHECK(a.plan().valid && !a.plan().connected && !a.plan().admitted);
  // A PAN that arrives before the first connected status stays in the epoch (disconnected -> connected does not bump).
  auto p1 = pan(1);
  CHECK(a.pan(p1.data(), 32, now += 5));
  now += 5; a.ucsi(sample(3, now, true, kUfp, false), now);
  CHECK(a.epoch() == empty && a.plan().pan && a.plan().mux == 1 && a.plan().connected && a.plan().data == 1 && a.plan().power == 2);
  CHECK(!a.plan().admitted);
  // Alt mode: mux 1 -> 2 (pin C, HPD) is a plan update in the same epoch: DP is admitted.
  auto c = pan(2, 0, 3, true);
  CHECK(a.pan(c.data(), 32, now += 100));
  CHECK(a.epoch() == empty && a.plan().pin == 3 && a.plan().hpd && a.plan().admitted == PIANO_USBC_FN_DP);
  // Many UCSI refreshes and 10 minutes later: same epoch, same PAN (no age in the plan).
  for (int i = 0; i != 100; ++i) { now += 6000; a.ucsi(sample(3, now, true, kUfp, false), now); }
  CHECK(a.epoch() == empty && a.plan().pan && a.plan().admitted == PIANO_USBC_FN_DP);
  // Partner flags (alt mode) change: not part of the identity.
  auto alt = sample(3, now += 10, true, kUfp, false);
  alt.status[2] |= 1u << 6;   // bit 22, alt-mode flag
  a.ucsi(alt, now);
  CHECK(a.epoch() == empty);
  // Power-role change (the dock's charger pulled: we become the source): a new epoch ends both.
  now += 10; a.ucsi(sample(3, now, true, kUfp, true), now);
  const uint64_t swapped = a.epoch();
  CHECK(swapped == empty + 1 && !a.plan().pan && !a.plan().admitted && a.plan().power == 1);
  // Detach: a new epoch, nothing admitted.
  now += 10; a.ucsi(sample(3, now, false), now);
  CHECK(a.epoch() == swapped + 1 && !a.plan().admitted && !a.plan().connected);
  // The Mac (a DFP): data role device.
  now += 10; a.ucsi(sample(3, now, true, kDfp, false), now);
  CHECK(!a.plan().admitted && a.plan().data == 2);
  const uint64_t mac = a.epoch();
  // Generation change and transport loss bump.
  now += 10; a.ucsi(sample(4, now, true, kDfp, false), now);
  CHECK(a.epoch() == mac + 1);
  a.revoke();
  CHECK(a.epoch() == mac + 2 && !a.plan().valid && !a.plan().admitted);
  // Stale or unowned samples are not valid, and do not resurrect a PAN.
  auto stale = sample(4, now, true, kUfp, false);
  a.ucsi(stale, now + 20000);
  CHECK(!a.plan().valid && !a.plan().admitted);
  // Malformed PANs are refused.
  auto bad = pan(1);
  CHECK(!a.pan(bad.data(), 20, now) && !a.pan(nullptr, 32, now));
  CHECK(a.pan(bad.data(), 21, now) && a.pan(bad.data(), 31, now));
  bad[12] = 1;
  CHECK(!a.pan(bad.data(), 32, now));
  bad = pan(1);
  bad[4] = 3;
  CHECK(!a.pan(bad.data(), 32, now));
  // PMIC_GLINK_NOTIFY (type 2), the frame the SM8750 firmware actually sends, is a PAN.
  auto notify = pan(1);
  notify[4] = 2;
  CHECK(a.pan(notify.data(), 32, now));
  // Pins: A/B refused, D needs mux 3, lanes policy filters.
  Arbiter b;
  b.ucsi(sample(1, now, true, kCableUfp, false), now);
  auto pinA = pan(2, 0, 1, true);
  b.pan(pinA.data(), 32, now);
  CHECK(!b.plan().admitted);
  auto pinDwrongMux = pan(2, 0, 4, true);
  b.pan(pinDwrongMux.data(), 32, now);
  CHECK(!(b.plan().admitted & PIANO_USBC_FN_DP));
  auto pinD = pan(3, 1, 4, true);
  b.pan(pinD.data(), 32, now);
  CHECK(b.plan().admitted == PIANO_USBC_FN_DP && b.plan().orientation == 1);
  PolicyStore store;
  store.write(PIANO_USBC_SW_LANES, 4, now);
  b.refresh(store.snapshot(now));
  CHECK(!b.plan().admitted);   // D/F excluded by lanes=4
  store.write(PIANO_USBC_SW_LANES, 2, now);
  b.refresh(store.snapshot(now));
  CHECK(b.plan().admitted & PIANO_USBC_FN_DP);
  auto noHpd = pan(3, 1, 4, false);
  b.pan(noHpd.data(), 32, now);
  CHECK(!(b.plan().admitted & PIANO_USBC_FN_DP));
  store.write(PIANO_USBC_SW_LANES, 0, now);
  b.refresh(store.snapshot(now));
  auto tunnel = pan(4);
  b.pan(tunnel.data(), 32, now);
  CHECK(!b.plan().admitted);
  // Reports: HELD marks the display until its route is verified again or the epoch changes; a report for an old epoch is ignored.
  auto pinC = pan(2, 0, 3, true);
  b.pan(pinC.data(), 32, now);
  const uint64_t e = b.epoch();
  b.report(PIANO_USBC_FN_DP, e, PIANO_USBC_HOLDER_HELD, 2);
  CHECK(b.plan().held == PIANO_USBC_FN_DP && !b.plan().admitted && b.plan().dp_state == PIANO_USBC_HOLDER_HELD);
  b.report(PIANO_USBC_FN_DP, e - 1, PIANO_USBC_HOLDER_WAITING, 2);
  CHECK(b.plan().held == PIANO_USBC_FN_DP);
  b.report(PIANO_USBC_FN_DP, e, PIANO_USBC_HOLDER_WAITING, 2);
  CHECK(!b.plan().held && b.plan().admitted == PIANO_USBC_FN_DP);
  b.report(PIANO_USBC_FN_DP, e, PIANO_USBC_HOLDER_HELD, 2);
  now += 1; b.ucsi(sample(1, now, false), now);
  CHECK(!b.plan().held && b.epoch() == e + 1);
  // The state line prints without overflow.
  char line[1024];
  size_t used = 0;
  auto print = [&](const char *fmt, auto... args) {
    if (used + 1 >= sizeof line) return;
    const int n = std::snprintf(line + used, sizeof line - used, fmt, args...);
    if (n > 0) used = std::min(sizeof line - 1, used + size_t(n));
  };
  stateLine(b.plan(), store.snapshot(now), now, store.remaining(now), print);
  CHECK(used > 200 && used < sizeof line - 1 && std::strstr(line, "lanes=0") && std::strstr(line, "dp=boot"));
}

// ------------------------------------------------------------------------------------------------ the display route's holder
enum Event : uint8_t {
  kAttachUfpSink, kPanUsb, kPanDpC, kPanDpD, kPanDpCflip, kDpOn, kDpOff, kDpFail, kDetach, kRevoke, kPowerSwap, kOldPan, kSleep, kWake,
  kEventCount
};

struct Model {
  Arbiter arb;
  PolicyStore store;
  uint64_t now = 1000;
  uint32_t generation = 1;
  bool connected = false, provider = false, asleep = false;
  struct Holder {
    bool running = false, held = false;
    uint64_t epoch = 0;
    uint8_t pin = 0;
  } dp;
  std::vector<Event> trace;

  explicit Model()
  {
    store.write(PIANO_USBC_SW_DP, 0, now);
    arb.ucsi(sample(generation, now, false), now);
  }
  void observe() { arb.ucsi(sample(generation, now, connected, kUfp, provider), now); }

  void holder()
  {
    const PianoUsbcPolicy pol = store.snapshot(now);
    arb.refresh(pol);
    const auto &p = arb.plan();
    const bool want = policyGet(pol, PIANO_USBC_SW_DP, 2) && !asleep;
    if (dp.running && (p.epoch != dp.epoch || !want || !(p.admitted & PIANO_USBC_FN_DP) || p.pin != dp.pin)) stop(false);
    if (dp.held && p.epoch != dp.epoch) dp.held = false;
    if (!dp.running && !dp.held && want && (p.admitted & PIANO_USBC_FN_DP)) {
      dp = {true, false, p.epoch, p.pin};
      arb.report(PIANO_USBC_FN_DP, p.epoch, PIANO_USBC_HOLDER_RUNNING, 2);
    }
  }
  void stop(bool failed)
  {
    dp.running = false;
    dp.held = failed;
    arb.report(PIANO_USBC_FN_DP, dp.epoch, failed ? PIANO_USBC_HOLDER_HELD : PIANO_USBC_HOLDER_OFF, 2);
  }

  void apply(Event e)
  {
    trace.push_back(e);
    now += 250;
    const bool before = dp.running;
    const uint64_t epochBefore = arb.epoch();
    const auto notify = [&](uint8_t mux, uint8_t side, uint8_t pin) {
      auto d = pan(mux, side, pin, pin != 0);
      arb.pan(d.data(), 32, now);
    };
    switch (e) {
      case kAttachUfpSink: connected = true; observe(); break;
      case kPanUsb: notify(1, 0, 0); break;
      case kPanDpC: notify(2, 0, 3); break;
      case kPanDpD: notify(3, 0, 4); break;
      case kPanDpCflip:   // a flip is an unplug and a plug the other way round
        connected = false;
        observe();
        connected = true;
        observe();
        notify(2, 1, 3);
        break;
      case kDpOn: store.write(PIANO_USBC_SW_DP, 3, now); break;
      case kDpOff: store.write(PIANO_USBC_SW_DP, 0, now); break;
      case kDpFail: if (dp.running) stop(true); break;
      case kDetach: connected = false; observe(); break;
      case kRevoke: arb.revoke(); ++generation; observe(); break;
      case kPowerSwap: if (connected) { provider = !provider; observe(); } break;
      case kOldPan: for (int i = 0; i != 20; ++i) { now += 60000; observe(); } break;   // 20 minutes of quiet refreshes
      case kSleep: asleep = true; break;
      case kWake: asleep = false; observe(); break;
      default: break;
    }
    const bool epochChanged = arb.epoch() != epochBefore;
    if (e == kDpFail || e == kDpOff || e == kDpOn || e == kPanUsb || e == kPanDpC || e == kPanDpD || e == kOldPan) CHECK(!epochChanged);
    holder();
    if (before && !dp.running) CHECK(epochChanged || e == kDpFail || e == kDpOff || e == kSleep || e == kPanUsb);
    if (!connected) CHECK(!dp.running);
    if (dp.running) CHECK(dp.epoch == arb.epoch() && !arb.plan().held);
    if (dp.held) CHECK(arb.plan().held == PIANO_USBC_FN_DP);
  }
};

// The real dock session of 2026-12-13 (include/tests/PianoUsbcDockCapture.h): the firmware's own bytes, header type 2.
static void testDockCapture()
{
  using namespace pianodock20261213;
  Arbiter a;
  PianoUsbcPolicy policy{};
  policy.version = PIANO_USBC_POLICY_VERSION;
  uint64_t now = 5000;
  a.ucsi(sample(6, now, false), now);
  now += 100; a.ucsi(sample(6, now, true, kCableUfp, true, false), now);   // powered cable + UFP, we source, no USB flag
  const uint64_t epoch = a.epoch();
  CHECK(!a.plan().admitted && !a.plan().pan);
  // PAN #1: attach, pin D, HPD low.
  CHECK(a.pan(kPanAttach, sizeof kPanAttach, now += 335));
  CHECK(a.epoch() == epoch && a.plan().pan && a.plan().mux == 3 && a.plan().pin == 4 && a.plan().orientation == 0 &&
        a.plan().dp_svid && !a.plan().hpd && a.plan().pans == 1);
  CHECK(!a.plan().admitted);
  a.refresh(policy);
  // PAN #2: HPD high. Pin D is admitted.
  CHECK(a.pan(kPanHpdHigh, sizeof kPanHpdHigh, now += 1764));
  CHECK(a.epoch() == epoch && a.plan().hpd && a.plan().pin == 4 && a.plan().mux == 3 && a.plan().admitted == PIANO_USBC_FN_DP);
  // PAN #3: detach (mux 0). The plan is back to "no PAN": nothing is admitted for DP.
  CHECK(a.pan(kPanDetach, sizeof kPanDetach, now += 5345));
  CHECK(!a.plan().pan && !a.plan().mux && !a.plan().pin && !a.plan().hpd && !a.plan().dp_svid && a.plan().orientation == 2 &&
        !(a.plan().admitted & PIANO_USBC_FN_DP) && a.plan().pans == 3);
  now += 1100; a.ucsi(sample(6, now, false), now);
  CHECK(a.epoch() == epoch + 1 && !a.plan().admitted);

  // The other order: the detach's UCSI status first, the mux-0 PAN after it, in the new epoch. A kept PAN there would
  // describe the next plain device (no alt mode, so no PAN ever): connecting does not open an epoch.
  Arbiter b;
  now = 5000;
  b.ucsi(sample(6, now, true, kCableUfp, true, false), now);
  CHECK(b.pan(kPanAttach, sizeof kPanAttach, now += 300) && b.pan(kPanHpdHigh, sizeof kPanHpdHigh, now += 1700));
  now += 5000; b.ucsi(sample(6, now, false), now);
  const uint64_t empty = b.epoch();
  CHECK(!b.plan().pan);
  CHECK(b.pan(kPanDetach, sizeof kPanDetach, now += 20));
  CHECK(b.epoch() == empty && !b.plan().pan);
  now += 3000; b.ucsi(sample(6, now, true, kUfp, true, false), now);       // a mouse on an OTG adapter
  CHECK(b.epoch() == empty && !b.plan().pan && !b.plan().admitted);
}

static void testHolder()
{
  {
    Model m;
    for (Event e : {kAttachUfpSink, kPanUsb, kDpOn}) m.apply(e);
    CHECK(!m.dp.running);
    m.apply(kPanDpC);
    CHECK(m.dp.running);
    m.apply(kOldPan);   // the PAN has no age
    CHECK(m.dp.running);
    m.apply(kDpFail);
    CHECK(!m.dp.running && m.dp.held && (m.arb.plan().held & PIANO_USBC_FN_DP));
    m.apply(kPowerSwap);   // a new epoch clears the mark; DP waits for a PAN of its own
    CHECK(!m.dp.running && !m.arb.plan().held);
    m.apply(kPanDpD);
    CHECK(m.dp.running && m.dp.pin == 4);
  }
  // Every ordering of eight events after the attach, all invariants checked per step.
  const std::array<std::array<Event, 8>, 2> pools = {{
      {kPanUsb, kPanDpC, kDpOn, kDpFail, kDetach, kOldPan, kPanDpD, kPowerSwap},
      {kPanDpCflip, kPanDpD, kDpOn, kDpOff, kSleep, kWake, kDpFail, kRevoke},
  }};
  for (auto pool : pools) {
    std::sort(pool.begin(), pool.end());
    unsigned runs = 0;
    do {
      Model m;
      m.apply(kAttachUfpSink);
      for (Event e : pool) m.apply(e);
      m.apply(kDetach);
      CHECK(!m.dp.running);
      ++runs;
    } while (std::next_permutation(pool.begin(), pool.end()));
    CHECK(runs == 40320);
  }
}

int main()
{
  testPolicy();
  testEpochsAndPan();
  testDockCapture();
  testHolder();
  std::printf("arbiter_host: %u checks, %u failures\n", gChecks, gFailures);
  return gFailures ? 1 : 0;
}
