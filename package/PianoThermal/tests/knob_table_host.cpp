// SPDX-License-Identifier: BSD-2-Clause-Patent
// c++ -std=c++20 -O2 -Wall -Wextra -Werror knob_table_host.cpp -o /tmp/knob_table_host && /tmp/knob_table_host
#include "../CpuKnobs.h"
#include "../Cluster.h"
#include <assert.h>
#include <string.h>

using namespace pianothermal::knobs;

static void checkRows()
{
  static Table table(kCpuKnobs);
  assert(table.replace("hot=80,96,99,100,110,100000000000000000000 perf_tick_ms=2"));
  static char text[256], copy[256];
  assert(table.format(text, sizeof text));
  assert(strstr(text, "hot=85,96,99,100,105,105"));   // never above 105 C (above 95 C: Envelope.h JunctionEnvelope decides)
  assert(strstr(text, "perf_tick_ms=4,4,4,4,4,4"));
  static Table parsed(kCpuKnobs);
  assert(parsed.replace(text));
  assert(parsed.format(copy, sizeof copy) && !strcmp(text, copy));
  assert(parsed.format(copy, sizeof copy, true) && strstr(copy, "knob_state=battery-auto"));

  const char *bad[] = {"", "hot=100 fullopp=bad", "hot=100,90", "hot=1,2,3,4,5,6,7", "hot=95,",
                       "hot=95+1", "hot=95 unknown=1", "hot=95=95", "hot=95 launch_clamp="};
  for (const char *line : bad) {
    assert(!parsed.replace(line));
    assert(parsed.format(copy, sizeof copy) && !strcmp(text, copy));
  }
  assert(!parsed.setRow(hot, "95,94"));
  assert(parsed.format(copy, sizeof copy) && !strcmp(text, copy));
  assert(parsed.setRow(hot, "95"));
  assert(parsed.format(copy, sizeof copy) && strstr(copy, "hot=95,95,95,95,95,95"));
}

static void checkStates()
{
  static Table table(kCpuKnobs);
  assert(table.setRow(hot, "90,91,92,93,94,95"));
  for (unsigned i = 0; i < kStates; ++i) {
    table.select(PowerState(i));
    assert(table.effective(hot) == 90 + i);
  }
  table.setOverride(hot, 92);
  table.setOverride(launchClamp, 1);
  assert(table.overrideCount() == 2);
  assert(table.replace("hot=85,86,87,88,89,90"));
  for (unsigned i = 0; i < kStates; ++i) {
    table.select(PowerState(i));
    assert(table.effective(hot) == 92 && table.effective(launchClamp) == 1);
  }
  table.clearOverrides();
  assert(table.overrideCount() == 0 && table.effective(hot) == 90);

  static Table defaults(kCpuKnobs);
  const PowerState states[] = {PowerState::acStrong, PowerState::batteryAuto, PowerState::lowPower, PowerState::acStrong};
  const unsigned expected[] = {0, 1, 1, 0}, expectedHot[] = {105, 95, 95, 105};
  for (unsigned i = 0; i < 4; ++i) {
    defaults.select(states[i]);
    assert(defaults.effective(launchClamp) == expected[i]);
    assert(defaults.effective(hot) == expectedHot[i]);
  }

  // The boot argument piano-cpufreq-hot fills the row; 0 keeps the compiled one. 0 stays a value where the row has it.
  static char text[256];
  defaults.fillRow(hot, 0);
  assert(defaults.format(text, sizeof text) && strstr(text, "hot=105,95,95,95,95,95"));
  defaults.fillRow(hot, 90);
  defaults.fillRow(launchClamp, 0);
  assert(defaults.format(text, sizeof text) && strstr(text, "hot=90,90,90,90,90,90 launch_clamp=0,0,0,0,0,0"));
}

// Model the source/capacity poll and the column selection within a CPU tick.
struct SocTick {
  Table<cpuKnobCount> table{kCpuKnobs};
  pianothermal::perf::SocLimit limit;
  uint64_t powerAtNs = 0;
  int32_t capacity = 2, sampledSoc = -1;
  unsigned reads = 0;
  bool fullSeen = false;

  void sampleSoc()
  {
    sampledSoc = capacity;
    ++reads;
  }

  void start(uint64_t now)
  {
    sampleSoc();
    powerAtNs = now;
  }

  void tick(uint64_t now)
  {
    const bool fullBefore = table.effective(fullopp) != 0;
    const bool socRead = (fullBefore && !fullSeen) || now - powerAtNs >= 10000000000ull;
    if (socRead) {
      sampleSoc();
      powerAtNs = now;
    }
    table.select(PowerState::acWeak);
    const bool fullNow = table.effective(fullopp) != 0;
    if (fullNow && (socRead || !fullSeen)) {
      if (!socRead) sampleSoc();
      limit.update(sampledSoc);
    }
    fullSeen = fullNow;
  }
};

static void checkFirstFullOppTick()
{
  static SocTick poll;
  assert(poll.table.setRow(fullopp, "1,1,1,0,1,1"));
  assert(!poll.table.effective(fullopp));
  poll.start(1000000000ull);
  assert(poll.sampledSoc == 2 && poll.reads == 1);

  // AC enables full OPP on the first tick, before the next periodic read.
  poll.tick(1005000000ull);
  assert(poll.fullSeen && poll.limit.khz(1) == 1401600 && poll.reads == 2);
  poll.tick(1010000000ull);
  assert(poll.reads == 2 && poll.limit.khz(1) == 1401600);
}

static void checkPerfMaxTableWriteDuringTick()
{
  using namespace pianothermal;
  static Table table(kCpuKnobs);
  table.select(PowerState::acStrong);
  PerfMaxLease lease;
  lease.permit(PerfMaxLease::awake, true);
  bool pending = false;
  uint32_t revision = 0;
  const auto finishTick = [&](uint32_t hotC, uint32_t snapshotRevision, uint64_t nowMs) {
    const auto trips = cpuJunctionTrips({}, hotC, true, 0);
    const auto &sensor = kMap[1].sensors[kMap[1].cpuFirst];
    constexpr int32_t temperature = 1000;
    const ThermalInput thermal{true, temperature - sensorHot(sensor, trips),
                               temperature - sensorRelease(sensor, trips), false, temperature};
    lease.updateGuard(true, false, false, thermal, thermal);
    if (pending && snapshotRevision == revision && lease.set(table.effective(perfMax), nowMs)) pending = false;
    return thermal.hotExcessDeci;
  };

  const uint32_t hotBefore = table.effective(hot);
  const uint32_t revisionBefore = revision;
  assert(hotBefore == 105 && !table.effective(perfMax));
  // A single table write lands after the snapshot and before admission.
  assert(table.replace("hot=95 perf_max=60"));
  ++revision;
  pending = true;
  assert(finishTick(hotBefore, revisionBefore, 100) == -50);
  assert(pending && !lease.active(100));

  assert(finishTick(table.effective(hot), revision, 105) == 50);
  assert(!pending && lease.active(105));
  assert(lease.active(60104) && !lease.active(60105));
}

int main()
{
  checkRows();
  checkStates();
  checkFirstFullOppTick();
  checkPerfMaxTableWriteDuringTick();
}
