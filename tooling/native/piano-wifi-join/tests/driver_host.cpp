// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// The driver's own reducers behind the two receipts the join helper reads. Only the station and its worker are modelled.
#include "package/PianoWifi/WifiAssoc.h"
#include "package/PianoWifi/WifiUserControl.h"
#include <cassert>

using namespace pianowifi;
static WifiUserControl owner;
static WifiJoinRequest request;
static uint32_t restarts, station;
static bool usable, authorized;
static uint64_t now;

extern "C" void driver_reset(void)
{
  owner = {};
  request = {};
  request.cancel();   // as registerJoinSysctl does on a native boot
  restarts = station = 0;
  usable = true;
  authorized = false;
}
extern "C" void driver_clock(uint64_t seconds) { now = seconds * 1000; }

extern "C" uint64_t driver_current(void)
{
  const uint32_t user = owner.read();
  if (!owner.canReportJoinReceipt(user, usable, false)) return 0;
  return request.currentReceipt(now, restarts, station, station != 0, authorized && owner.allowed(user));
}
extern "C" uint32_t driver_accept(uint32_t generation)
{
  if (!owner.join()) return 0;
  authorized = false;
  request.accept(generation, now, restarts);
  station = generation;
  request.consume(now);
  return generation;
}
extern "C" void driver_managed(void) { assert(request.managedPhase(station, now, false)); }
extern "C" void driver_finish(int joined)
{
  if (request.finish(request.generation, joined ? 1 : 2, now, restarts) && joined) authorized = true;
  if (!joined) station = 0;
}
extern "C" void driver_leave(void)
{
  const uint32_t stop = owner.disconnect();
  request.cancel();
  station = 0;
  authorized = false;
  owner.stopped(stop);
}
extern "C" void driver_link_loss(void)
{
  station = 0;
  authorized = false;
}
extern "C" void driver_power(int on)
{
  if (on) {
    owner.setPower(true);
    ++restarts;
    usable = true;
    return;
  }
  const uint32_t stop = owner.setPower(false);
  request.cancel();
  driver_link_loss();
  usable = false;
  owner.radioOff(stop);
}
