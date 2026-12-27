// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// The cover from the stored choice to the request: PowerSettingsModel.h's sysctl value for each pair of choices goes into PianoPolicy's own
// state machine, which sees the cover close and open and the charger come and go.
#include "PowerSettingsModel.h"
#include "Policy.h"
#include <cstdio>

using namespace pianopolicy;
static int checks, failures;
#define CHECK(c) do { ++checks; if (!(c)) { std::printf("  FAIL %s:%d: %s (battery %s, power %s)\n", __FILE__, __LINE__, #c, \
  ps_value_name(PS_LID_BATTERY, s.v[PS_LID_BATTERY]), ps_value_name(PS_LID_POWER, s.v[PS_LID_POWER])); ++failures; } } while (0)

static bool has(const Actions &a, Kind kind, uint32_t value)
{
  for (unsigned i = 0; i < a.n; ++i)
    if (a.a[i].kind == kind && a.a[i].value == value) return true;
  return false;
}

int main()
{
  for (int battery = 0; battery < 2; ++battery)
    for (int power = 0; power < 2; ++power) {
      ps_settings s = ps_defaults();
      s.v[PS_LID_BATTERY] = battery;
      s.v[PS_LID_POWER] = power;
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
      in.lidSleepAC = ps_sysctl_value(&s, PS_LID_POWER);
      uint64_t now = 1000;
      const bool sleepsBattery = battery == PS_SLEEP, sleepsPower = power == PS_SLEEP;
      e.step(in, now);
      const auto step = [&] { return e.step(in, now += 1000); };
      const auto close = [&] { return view(c, in, true).close; };

      in.lid = Lid::closed;   // closed on battery
      Actions a = step();
      CHECK(has(a, Kind::root, kClamshellClosed) && close() == (sleepsBattery ? Close::sleep : Close::lock));
      CHECK(!has(a, Kind::root, kLidSleepNow));

      in.power = Power::external;   // plugged in under the closed cover: the choice for power counts from here
      a = step();
      CHECK(close() == (sleepsPower ? Close::sleep : Close::lock) && has(a, Kind::root, kLidSleepNow) == sleepsPower);
      CHECK(!has(step(), Kind::root, kLidSleepNow));   // asked once

      in.power = Power::battery;   // and unplugged again: back to the choice for battery, no sleep request of the power side
      a = step();
      CHECK(close() == (sleepsBattery ? Close::sleep : Close::lock) && !has(a, Kind::root, kLidSleepNow));

      in.lid = Lid::open;   // opened: reported, the display woken, nothing asks for sleep
      ++in.lidOpens;
      a = step();
      CHECK(has(a, Kind::root, kClamshellOpened) && has(a, Kind::userActive, 0) && !has(a, Kind::root, kLidSleepNow));

      in.power = Power::external;   // open, on power, then closed: a new request
      step();
      in.lid = Lid::closed;
      CHECK(has(step(), Kind::root, kLidSleepNow) == sleepsPower);
      in.lidSleepAC = !in.lidSleepAC;   // the other choice made while closed counts at once
      CHECK(has(step(), Kind::root, kLidSleepNow) == !sleepsPower);
    }
  std::printf("%d of %d checks passed\n", checks - failures, checks);
  return failures != 0;
}
