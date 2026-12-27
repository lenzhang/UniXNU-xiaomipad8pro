// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of PianoWifiAwdlControl.h: every request of awdl0's side that the ladder's thread has to see kicks it, after the
// store and outside the lock; a refused one and a read do not.
//   c++ -std=c++20 -Wall -Wextra -Werror -I.. -I../../include awdl_control_host.cpp ../awdl/nw_awdl_proto.c ../awdl/nw_p2p_awdl.c
#include "WifiAwdlEngine.h"
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>

using namespace pianowifi;
static unsigned failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); ++failures; } } while (0)

// The kernel's side, as much as the requests use.
struct IOLock { int held; };
using IOSimpleLock = IOLock;
struct Packet { const uint8_t *bytes; };
using mbuf_t = Packet *;
constexpr int THREAD_UNINT = 0;
constexpr uint32_t kMillisecondScale = 1000 * 1000;
static int locksHeld;
static unsigned kicks;
static uint32_t piano_wcn_wifi_ch6_coex;
static struct { bool awdl = true; } gArgs;
static struct {
  void kick()
  {
    ++kicks;
    if (onKick) onKick();
  }
  void (*onKick)() = nullptr;
} gMsixWake;
[[maybe_unused]] static void workKick() { gMsixWake.kick(); }
static IOLock *IOLockAlloc() { return new IOLock{}; }
static void IOLockFree(IOLock *l) { delete l; }
static void IOLockLock(IOLock *l) { CHECK(!l->held); l->held = 1; ++locksHeld; }
static void IOLockUnlock(IOLock *l) { CHECK(l->held); l->held = 0; --locksHeld; }
static int IOLockSleepDeadline(IOLock *, void *, uint64_t, int) { return 0; }
static IOSimpleLock *IOSimpleLockAlloc() { return IOLockAlloc(); }
static void IOSimpleLockFree(IOSimpleLock *l) { IOLockFree(l); }
static void IOSimpleLockLock(IOSimpleLock *l) { IOLockLock(l); }
static void IOSimpleLockUnlock(IOSimpleLock *l) { IOLockUnlock(l); }
static void *IOMallocZero(size_t n) { return std::calloc(1, n); }
static void IOFree(void *p, size_t) { std::free(p); }
static uint64_t mach_absolute_time() { return uint64_t(std::chrono::steady_clock::now().time_since_epoch().count()); }
static void clock_interval_to_deadline(uint32_t, uint32_t, uint64_t *out) { *out = mach_absolute_time(); }
static uint64_t nowMs() { return 1; }
static void note(const char *) {}
static int mbuf_copydata(mbuf_t m, size_t at, size_t n, void *out) { std::memcpy(out, m->bytes + at, n); return 0; }

#include "PianoWifiAwdlControl.h"

// `ask` answers `rc`, with `want` kicks, each of them with the settings in place and no lock but a caller's own held.
template <class Ask>
static void request(int line, unsigned want, int rc, Ask ask)
{
  kicks = 0;
  const int got = ask();
  if (got != rc || kicks != want || locksHeld) {
    std::printf("FAIL line %d: answered %d (want %d), %u kick(s) (want %u), %d lock(s) held\n", line, got, rc, kicks, want, locksHeld);
    ++failures;
  }
}
#define REQUEST(want, rc, call) request(__LINE__, want, rc, [&]() -> int { return call; })
#define TELL(want, call) request(__LINE__, want, 0, [&]() -> int { call; return 0; })

int main()
{
  static const uint8_t mac[6] = {2, 1, 2, 3, 4, 5};
  int owner = 0;
  REQUEST(0, 0, piano_wifi_awdl_available());   // before the control exists there is no awdl0
  REQUEST(0, -1, piano_wifi_awdl_configure(1, 1, mac));
  awdlInit();
  REQUEST(0, 1, piano_wifi_awdl_available());
  auto &c = *gAwdlControl;

  pw_awdl_events sink = {};
  REQUEST(0, -1, piano_wifi_awdl_attach(&sink));
  sink.ctx = &owner;
  REQUEST(1, 0, piano_wifi_awdl_attach(&sink));
  REQUEST(0, -1, piano_wifi_awdl_attach(&sink));

  // the first enable: the engine is quiet, so only this ends the thread's sleep
  gMsixWake.onKick = [] { CHECK(gAwdlControl->settings.enabled && gAwdlControl->settings.dirty && !gAwdlControl->lock->held); };
  REQUEST(1, 0, piano_wifi_awdl_configure(1, 1, mac));
  gMsixWake.onKick = nullptr;
  REQUEST(0, -1, piano_wifi_awdl_configure(1, 1, nullptr));

  const uint16_t freqs[2] = {2437, 5745}, wrong[1] = {1};
  gMsixWake.onKick = [] { CHECK(gAwdlControl->settings.scheduleChanged && !gAwdlControl->lock->held); };
  REQUEST(1, 0, piano_wifi_awdl_set_chanseq(freqs, 2));
  REQUEST(0, -1, piano_wifi_awdl_set_chanseq(wrong, 1));
  pw_awdl_election_params election = {};
  election.has_metric = 1;
  gMsixWake.onKick = [] { CHECK(gAwdlControl->settings.electionChanged && !gAwdlControl->lock->held); };
  REQUEST(1, 0, piano_wifi_awdl_set_election_params(&election));
  REQUEST(0, -1, piano_wifi_awdl_set_election_params(nullptr));
  gMsixWake.onKick = [] { CHECK(gAwdlControl->settings.servicesChanged && !gAwdlControl->lock->held); };
  REQUEST(1, 0, piano_wifi_awdl_set_service_tlvs(nullptr, 0));
  REQUEST(0, -1, piano_wifi_awdl_set_service_tlvs(mac, sizeof c.settings.services + 1));

  uint8_t action[16] = {NW_WLAN_CATEGORY_VENDOR_SPEC, NW_AWDL_OUI_0, NW_AWDL_OUI_1, NW_AWDL_OUI_2, NW_AWDL_ACTION_TYPE, 1};
  gMsixWake.onKick = [] { CHECK(gAwdlControl->action.bytes == 16 && !gAwdlControl->lock->held); };
  REQUEST(1, 0, piano_wifi_awdl_tx_action(nullptr, 0, action, sizeof action));
  REQUEST(0, -1, piano_wifi_awdl_tx_action(nullptr, 0, action, 1));
  gMsixWake.onKick = nullptr;

  TELL(1, piano_wifi_awdl_interface_up(&owner, 1));
  TELL(0, piano_wifi_awdl_interface_up(&c, 1));   // somebody else's
  const uint8_t frame[60] = {};
  Packet packet = {frame};
  REQUEST(0, -ENETDOWN, piano_wifi_awdl_tx_data(&packet, sizeof frame));
  c.setTxLive(true);
  REQUEST(1, 0, piano_wifi_awdl_tx_data(&packet, sizeof frame));
  for (unsigned i = 1; i < c.tx.queue.kSlots; ++i)
    REQUEST(1, 0, piano_wifi_awdl_tx_data(&packet, sizeof frame));
  REQUEST(0, -ENOBUFS, piano_wifi_awdl_tx_data(&packet, sizeof frame));
  CHECK(c.tx.queue.count == 128);
  TELL(0, piano_wifi_awdl_interface_up(&c, 0));
  CHECK(c.tx.queue.full() && c.tx.enabled());
  TELL(1, piano_wifi_awdl_interface_up(&owner, 0));
  CHECK(c.tx.queue.empty() && c.tx.flush);
  REQUEST(0, -ENETDOWN, piano_wifi_awdl_tx_data(&packet, sizeof frame));
  TELL(1, piano_wifi_awdl_interface_up(&owner, 1));
  REQUEST(1, 0, piano_wifi_awdl_tx_data(&packet, sizeof frame));

  // reads wake nobody
  pw_awdl_status status;
  char cc[3];
  TELL(0, piano_wifi_awdl_status_get(&status));
  TELL(0, piano_wifi_awdl_country_get(cc));

  TELL(1, piano_wifi_awdl_wake_worker());
  c.live = true;
  piano_wcn_wifi_ch6_coex = 1;
  TELL(1, piano_wifi_awdl_sleep_quiesce());
  CHECK(c.quiescing && c.tx.queue.empty() && !piano_wcn_wifi_ch6_coex);
  REQUEST(0, -ENETDOWN, piano_wifi_awdl_tx_data(&packet, sizeof frame));
  c.live = c.quiescing = false;
  gMsixWake.onKick = [] { CHECK(!gAwdlControl->settings.enabled && !gAwdlControl->lock->held); };
  REQUEST(1, 0, piano_wifi_awdl_configure(0, 0, nullptr));
  gMsixWake.onKick = nullptr;
  TELL(0, piano_wifi_awdl_detach(&c));
  TELL(1, piano_wifi_awdl_detach(&owner));
  CHECK(!c.sink.ctx && !c.settings.enabled);
  REQUEST(0, -ENETDOWN, piano_wifi_awdl_tx_data(&packet, sizeof frame));
  int replacement = 0;
  sink.ctx = &replacement;
  REQUEST(1, 0, piano_wifi_awdl_attach(&sink));
  TELL(0, piano_wifi_awdl_detach(&owner));
  TELL(0, piano_wifi_awdl_interface_up(&owner, 1));
  CHECK(c.sink.ctx == &replacement && !c.tx.enabled() && c.tx.queue.empty());
  TELL(1, piano_wifi_awdl_detach(&replacement));

  std::printf("awdl_control_host: %s\n", failures ? "FAILED" : "all passed");
  return failures ? 1 : 0;
}
