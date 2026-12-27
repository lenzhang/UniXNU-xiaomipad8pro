// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// The cover from the stored choice to the request: PowerSettingsModel.h's sysctl value for each choice goes into PianoPolicy's own state
// machine, which sees the cover close and open and the charger come and go. The choice is about the battery; on the charger the cover and
// the adaptor are reported and macOS decides (it sleeps, unless an external display is in use), so nothing here asks for a sleep.
#include "PowerSettingsModel.h"
#include "Policy.h"
#include <cstdio>

using namespace pianopolicy;
static int checks, failures;
#define CHECK(c) do { ++checks; if (!(c)) { std::printf("  FAIL %s:%d: %s (battery %s)\n", __FILE__, __LINE__, #c, \
  ps_value_name(PS_LID_BATTERY, s.v[PS_LID_BATTERY])); ++failures; } } while (0)

static bool has(const Actions &a, Kind kind, uint32_t value)
{
  for (unsigned i = 0; i < a.n; ++i)
    if (a.a[i].kind == kind && a.a[i].value == value) return true;
  return false;
}
static bool demands(const Actions &a)   // a sleep of the policy's own
{
  for (unsigned i = 0; i < a.n; ++i)
    if (a.a[i].kind == Kind::root && (a.a[i].value & kSleepNow)) return true;
  return false;
}

int main()
{
  for (int battery = 0; battery < 2; ++battery) {
    ps_settings s = ps_defaults();
    s.v[PS_LID_BATTERY] = battery;
    Config c;
    c.act = c.lid = true;
    c.profile = false;
    Engine e(c);
    Inputs in;
    in.lid = Lid::open;
    in.power = Power::battery;
    in.screen = Screen::on;
    in.sleepOn = true;
    in.wakeMask = kWakePowerKey | kWakeLid;
    in.lidSleepBattery = ps_sysctl_value(&s, PS_LID_BATTERY);
    uint64_t now = 1000;
    const Close onBattery = battery == PS_SLEEP ? Close::sleep : Close::lock;
    CHECK(has(e.step(in, now), Kind::root, kDisableClamshell) == (onBattery == Close::lock));
    const auto step = [&] {
      const Actions a = e.step(in, now += 1000);
      CHECK(!demands(a));
      return a;
    };
    const auto close = [&] { return view(c, in, true).close; };

    in.lid = Lid::closed;   // closed on battery
    Actions a = step();
    CHECK(has(a, Kind::root, kClamshellClosed) && close() == onBattery);

    in.power = Power::external;   // plugged in under the closed cover: macOS's rule, whatever the choice for battery
    a = step();
    CHECK(close() == Close::sleep && !has(a, Kind::root, kDisableClamshell));
    CHECK(has(a, Kind::root, kEnableClamshell) == (onBattery == Close::lock));

    in.power = Power::battery;   // and unplugged again: back to the choice for battery
    a = step();
    CHECK(close() == onBattery && has(a, Kind::root, kDisableClamshell) == (onBattery == Close::lock));

    in.lid = Lid::open;   // opened: reported, the display woken
    ++in.lidOpens;
    a = step();
    CHECK(has(a, Kind::root, kClamshellOpened) && has(a, Kind::userActive, 0));

    in.power = Power::external;   // open, on power, then closed
    step();
    in.lid = Lid::closed;
    a = step();
    CHECK(has(a, Kind::root, kClamshellClosed) && close() == Close::sleep && !has(a, Kind::root, kDisableClamshell));
    in.lidSleepBattery = !in.lidSleepBattery;   // the other choice made while closed on the charger: nothing until the plug is pulled
    a = step();
    CHECK(close() == Close::sleep && !has(a, Kind::root, kDisableClamshell) && !has(a, Kind::root, kEnableClamshell));
  }
  std::printf("%d of %d checks passed\n", checks - failures, checks);
  return failures != 0;
}
