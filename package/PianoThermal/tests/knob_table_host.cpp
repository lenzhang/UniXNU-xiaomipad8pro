// SPDX-License-Identifier: BSD-2-Clause-Patent
// c++ -std=c++20 -O2 -Wall -Wextra -Werror knob_table_host.cpp -o /tmp/knob_table_host && /tmp/knob_table_host
#include "../CpuKnobs.h"
#include <assert.h>
#include <string.h>

using namespace pianothermal::knobs;

static void checkRows()
{
  static Table table(kCpuKnobs);
  assert(table.replace("hot=80,96,99,100,110,100000000000000000000 perf_tick_ms=2"));
  static char text[256], copy[256];
  assert(table.format(text, sizeof text));
  assert(strstr(text, "hot=85,96,99,100,105,105"));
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
  assert(table.setRow(hot, "95,96,97,98,99,100"));
  for (unsigned i = 0; i < kStates; ++i) {
    table.select(PowerState(i));
    assert(table.effective(hot) == 95 + i);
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
}

int main()
{
  checkRows();
  checkStates();
}
