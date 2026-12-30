// SPDX-License-Identifier: GPL-2.0-or-later
// Host tests for DramHoldLease.h and its integration with Sm8750ClusterVotes + cpuicc::Path (SH0 + MC0 peak hold,
// immediate release, clock-less expiry step-down, and Heat/Sleep withdrawal priority).
#include "../DramHoldLease.h"
#include "../../PianoPower/CpuIcc.h"
#include "../../PianoA830/adreno830/platform/sm8750/Sm8750BandwidthVotes.h"
#include <atomic>
#include <climits>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <vector>

extern "C" uint32_t Sm8750BcmCommand(int commit, int valid, uint32_t x, uint32_t y)
{
  return (commit ? 1u << 30 : 0) | (valid ? 1u << 29 : 0) | ((x & 0x3fffu) << 14) | (y & 0x3fffu);
}

extern "C" int Sm8750CmdDbBcm(const Sm8750CmdDb *, const char *name, uint32_t *addr, uint32_t *unit, uint16_t *width, uint8_t *vcd)
{
  struct Entry {
    const char *name;
    uint32_t addr, unit;
    uint16_t width;
    uint8_t vcd;
  };
  constexpr Entry kEntries[] = {
      {"SH1", 0x50000, 4000000, 16, 3},
      {"SH0", 0x50004, 4000000, 16, 3},
      {"MC0", 0x50008, 4000000, 16, 0},
      {"ACV", 0x5000c, 4000000, 16, 0},
  };
  for (const auto &e : kEntries) {
    if (!std::strcmp(name, e.name)) {
      *addr = e.addr;
      *unit = e.unit;
      *width = e.width;
      *vcd = e.vcd;
      return 0;
    }
  }
  return Sm8750RpmhNotFound;
}

namespace {

using pianothermal::DramHoldLease;

int gFailures = 0;
unsigned gChecks = 0;
#define CHECK(c) do { ++gChecks; if (!(c)) { std::printf("FAIL %s:%d: %s\n", __func__, __LINE__, #c); ++gFailures; } } while (0)

__attribute__((noinline)) void testLeaseBoundsAndCounters()
{
  DramHoldLease lease;
  CHECK(!lease.active(0) && lease.remainingMs(0) == 0);
  CHECK(lease.holds() == 0 && lease.releases() == 0 && lease.expiries() == 0 && lease.refused() == 0);

  // Out-of-range writes rejected with EINVAL without creating a lease.
  CHECK(lease.set(-1, 100) == EINVAL);
  CHECK(lease.set(INT32_MIN, 100) == EINVAL);
  CHECK(lease.set(10001, 100) == EINVAL);
  CHECK(lease.set(INT32_MAX, 100) == EINVAL);
  CHECK(!lease.active(100) && lease.remainingMs(100) == 0);
  CHECK(lease.refused() == 4 && lease.holds() == 0 && lease.releases() == 0 && lease.expiries() == 0);

  // Boundary 1 ms and 10000 ms accepted.
  CHECK(lease.set(1, 100) == 0);
  CHECK(lease.active(100) && lease.remainingMs(100) == 1);
  CHECK(!lease.active(101) && lease.remainingMs(101) == 0);
  CHECK(lease.holds() == 1 && lease.expiries() == 1);
  // Repeated reads after expiry do not double-count expiries.
  CHECK(!lease.active(150) && lease.expiries() == 1);

  CHECK(lease.set(10000, 200) == 0);
  CHECK(lease.active(200) && lease.remainingMs(200) == 10000);
  CHECK(lease.remainingMs(5200) == 5000);

  // EINVAL rejection must NOT clobber an active lease.
  CHECK(lease.set(-5, 5200) == EINVAL);
  CHECK(lease.set(10001, 5200) == EINVAL);
  CHECK(lease.active(5200) && lease.remainingMs(5200) == 5000);
  CHECK(lease.refused() == 6 && lease.holds() == 2 && lease.expiries() == 1);

  // Replacement semantics: extending and shortening an active lease take effect immediately without counting expiry.
  CHECK(lease.set(8000, 5200) == 0);
  CHECK(lease.remainingMs(5200) == 8000 && lease.expiries() == 1);
  CHECK(lease.set(300, 5200) == 0);
  CHECK(lease.remainingMs(5200) == 300 && lease.holds() == 4 && lease.expiries() == 1);

  // Immediate 0 release clears active lease without counting expiry.
  CHECK(lease.set(0, 5300) == 0);
  CHECK(!lease.active(5300) && lease.remainingMs(5300) == 0);
  CHECK(lease.releases() == 1 && lease.expiries() == 1);

  // Unobserved expiry before a new set() still records the prior active -> expired transition.
  CHECK(lease.set(250, 6000) == 0);
  CHECK(lease.set(400, 7000) == 0);
  CHECK(lease.holds() == 6 && lease.expiries() == 2 && lease.remainingMs(7000) == 400);

  // Sleep clear() drops an active lease without incrementing releases or expiries.
  lease.clear(7100);
  CHECK(!lease.active(7100) && lease.remainingMs(7100) == 0);
  CHECK(lease.releases() == 1 && lease.expiries() == 2);
}

struct BusRig {
  struct SentVote {
    uint32_t kbps;
    uint32_t mc0Field;
    uint32_t sh0Field;
    uint32_t acvField;
    uint32_t sh1Field;
  };

  uint64_t clockTicks = 1000;   // 1 tick == 1 ms in this model
  uint32_t clusterKhz[2] = {3072000, 2841600};   // throttled clocks -> 3686 MHz DDR tier without hold
  DramHoldLease lease;
  std::atomic<uint64_t> deadlineTicks{0};
  uint64_t expiryCallAt = UINT64_MAX;
  bool voteSoon = false;
  uint64_t voteLater = UINT64_MAX;
  std::mutex state, sending;
  cpuicc::Path path;
  std::vector<SentVote> sent;

  struct Port {
    BusRig &r;
    uint64_t now() const { return r.clockTicks; }
    uint64_t ticks(uint32_t ms) const { return ms; }
    void lock() { r.state.lock(); }
    void unlock() { r.state.unlock(); }
    void sendLock() { r.sending.lock(); }
    void sendUnlock() { r.sending.unlock(); }
    uint32_t peak(unsigned d) const { return r.cpuMemoryKbps(d); }
    int send(uint32_t peak) { return r.recordSend(peak); }
    void enter() { r.voteSoon = true; }
    void enterAt(uint64_t at) { r.voteLater = at; }
    void cancel() { r.voteLater = UINT64_MAX; }
  } port{*this};

  Sm8750ClusterVotes<Port, 2> votes{port};

  BusRig()
  {
    auto db = std::make_unique<Sm8750CmdDb>();
    CHECK(path.discover(*db) == 0);
    CHECK(votes.withdraw(Sm8750ClusterVotes<Port, 2>::NotStarted, false));
    CHECK(votes.settle() == 0);
  }

  uint32_t cpuMemoryKbps(unsigned d) const
  {
    const uint64_t dl = deadlineTicks.load(std::memory_order_acquire);
    if (dl && clockTicks < dl) return Sm8750BandwidthHighestPeak;
    return Sm8750ClusterMemoryKbps(d, clusterKhz[d]);
  }

  int recordSend(uint32_t peak)
  {
    uint32_t maskVotes = 0;
    const auto req = path.request(peak, maskVotes);
    if (!peak) {
      CHECK(req.count == 0 && maskVotes == 0);
      sent.push_back({0, 0, 0, 0, 0});
      return 0;
    }
    CHECK(req.count == 4 && maskVotes == 0x6 && req.wait_mask == 0xa);
    sent.push_back({
        peak,
        req.cmd[0].data & 0x3fffu,   // MC0 (vcd 0)
        req.cmd[3].data & 0x3fffu,   // SH0 (vcd 3)
        req.cmd[1].data & 0x3fffu,   // ACV (vcd 0)
        req.cmd[2].data & 0x3fffu,   // SH1 (vcd 3)
    });
    return 0;
  }

  int writeHoldMs(int32_t ms)
  {
    const int err = lease.set(ms, clockTicks);
    if (err) return err;
    if (ms > 0) {
      deadlineTicks.store(clockTicks + uint64_t(uint32_t(ms)), std::memory_order_release);
      expiryCallAt = clockTicks + uint64_t(uint32_t(ms));
    } else {
      deadlineTicks.store(0, std::memory_order_release);
      expiryCallAt = UINT64_MAX;
    }
    votes.need();
    return 0;
  }

  void park()
  {
    deadlineTicks.store(0, std::memory_order_release);
    lease.clear(clockTicks);
    expiryCallAt = UINT64_MAX;
    votes.withdraw(Sm8750ClusterVotes<Port, 2>::Sleep, true);
    CHECK(votes.settle() == 0);
  }

  void resume()
  {
    if (votes.withdraw(Sm8750ClusterVotes<Port, 2>::Sleep, false)) voteSoon = true;
  }

  void allow(bool ok)
  {
    if (votes.withdraw(Sm8750ClusterVotes<Port, 2>::Heat, !ok)) voteSoon = true;
  }

  void stepOneMs()
  {
    ++clockTicks;
    if (expiryCallAt <= clockTicks) {
      expiryCallAt = UINT64_MAX;
      uint64_t dl = deadlineTicks.load(std::memory_order_acquire);
      while (dl && clockTicks >= dl && !deadlineTicks.compare_exchange_strong(dl, 0)) {
      }
      (void)lease.remainingMs(clockTicks);
      votes.need();
    }
    const bool due = voteLater <= clockTicks;
    if (due) voteLater = UINT64_MAX;
    if (voteSoon || due) {
      voteSoon = false;
      CHECK(votes.settle() == 0);
    }
  }

  void pass(unsigned ms)
  {
    for (; ms; --ms) stepOneMs();
  }
};

__attribute__((noinline)) void testSh0Mc0OverrideReleaseExpiryAndSafety()
{
  auto rig = std::make_unique<BusRig>();
  constexpr uint32_t kThrottledKbps = 3686 * 4000;   // 14,744,000 kB/s under c0=3072 / c1=2841.6 MHz
  constexpr uint32_t kPeakKbps = Sm8750BandwidthHighestPeak;   // 4761 * 4000 = 19,044,000 kB/s

  // Baseline at throttled CPU clocks: 3686 MHz tier on both MC0 (width 16 / busWidth 4) and SH0 (width 16 / busWidth 16).
  CHECK(!rig->sent.empty() && rig->sent.back().kbps == kThrottledKbps);
  const uint32_t throttledMc0 = rig->sent.back().mc0Field;
  const uint32_t throttledSh0 = rig->sent.back().sh0Field;
  CHECK(throttledMc0 == 14744 && throttledSh0 == 3686);

  // 1) Active lease overrides throttled clocks to Sm8750BandwidthHighestPeak on BOTH MC0 and SH0 after WindowMs (8 ms).
  rig->sent.clear();
  CHECK(rig->writeHoldMs(500) == 0);
  rig->pass(7);
  CHECK(rig->sent.empty());
  rig->pass(1);
  CHECK(rig->sent.size() == 1 && rig->sent.back().kbps == kPeakKbps);
  CHECK(rig->sent.back().mc0Field == 0x3fff && rig->sent.back().sh0Field == 4761);
  CHECK(rig->sent.back().acvField == 1 && rig->sent.back().sh1Field == 1);

  // Invalid write during active lease returns EINVAL and leaves SH0/MC0 hold intact.
  CHECK(rig->writeHoldMs(10001) == EINVAL);
  CHECK(rig->writeHoldMs(-1) == EINVAL);
  rig->pass(100);
  CHECK(rig->sent.size() == 1 && rig->votes.report().sent == kPeakKbps);
  CHECK(rig->lease.remainingMs(rig->clockTicks) == 392);

  // 2) Immediate 0 release drops peak demand immediately; Sm8750ClusterVotes steps down after HoldMs (64 ms).
  CHECK(rig->writeHoldMs(0) == 0);
  CHECK(!rig->lease.active(rig->clockTicks));
  rig->pass(63);
  CHECK(rig->sent.size() == 1);
  rig->pass(1);
  CHECK(rig->sent.size() == 2 && rig->sent.back().kbps == kThrottledKbps);
  CHECK(rig->sent.back().mc0Field == throttledMc0 && rig->sent.back().sh0Field == throttledSh0);

  // 3) Expiry transition WITHOUT any CPU cluster clock change triggers delayed need() at deadline + 64 ms step-down.
  rig->sent.clear();
  const uint32_t expiriesBefore = rig->lease.expiries();
  CHECK(rig->writeHoldMs(200) == 0);
  rig->pass(8);
  CHECK(rig->sent.size() == 1 && rig->sent.back().kbps == kPeakKbps);
  // Clocks never change; advance to 199 ms since write (191 ms more): still held at top peak.
  rig->pass(191);
  CHECK(rig->sent.size() == 1 && rig->votes.report().sent == kPeakKbps);
  // At 200 ms, delayed expiry callback fires need() and observes active -> expired.
  rig->pass(1);
  CHECK(rig->lease.expiries() == expiriesBefore + 1 && !rig->lease.active(rig->clockTicks));
  rig->pass(63);
  CHECK(rig->sent.size() == 1);
  rig->pass(1);
  CHECK(rig->sent.size() == 2 && rig->sent.back().kbps == kThrottledKbps);
  CHECK(rig->sent.back().mc0Field == throttledMc0 && rig->sent.back().sh0Field == throttledSh0);

  // 4) Votes::Heat withdrawal (critical / battery 48-55 C) overrides an active lease immediately.
  rig->sent.clear();
  CHECK(rig->writeHoldMs(5000) == 0);
  rig->pass(8);
  CHECK(rig->sent.size() == 1 && rig->sent.back().kbps == kPeakKbps);
  rig->allow(false);
  rig->pass(1);
  CHECK(rig->sent.size() == 2 && rig->sent.back().kbps == 0 && rig->votes.report().sent == 0);
  // Cooling while lease is still active restores peak immediately upon Heat clearing.
  rig->allow(true);
  rig->pass(1);
  CHECK(rig->sent.size() == 3 && rig->sent.back().kbps == kPeakKbps);

  // 5) Votes::Sleep (park) withdraws immediately AND clears the active lease so wake does not inherit a stale hold.
  rig->park();
  CHECK(rig->sent.size() == 4 && rig->sent.back().kbps == 0 && !rig->lease.active(rig->clockTicks));
  rig->resume();
  rig->pass(1);
  CHECK(rig->sent.size() == 5 && rig->sent.back().kbps == kThrottledKbps);
}

}  // namespace

int main()
{
  testLeaseBoundsAndCounters();
  testSh0Mc0OverrideReleaseExpiryAndSafety();
  if (!gFailures)
    std::printf("PASS: DramHoldLease bounds, counters, SH0+MC0 peak override, clock-less expiry, Heat/Sleep withdrawal (%u checks)\n",
                gChecks);
  return gFailures != 0;
}
