// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddMr6 and contributors
// Adapted from onepluspad-2pro-macos 475653ff, drivers/soc/thermal/SchedulerCallbacks.inc (boostStorage); UPSTREAM.
// Included in PianoThermal.cpp's anonymous namespace after SchedulerCallbacks.inc.

// NativeUfs serializes transitions. The next switch or thermal pass
// sees the cleared vote, even if the service paused channel writers.
void storageBoost(bool busy)
{
  if (gStorageFloor.request(busy) && busy) raiseToBoost();
}
