// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddMr6 and contributors
// Adapted from onepluspad-2pro-macos 475653ff, drivers/soc/thermal/SchedulerCallbacks.inc (boostStorage); UPSTREAM.
// Included in PianoThermal.cpp's anonymous namespace after SchedulerCallbacks.inc.

// "piano-storage-boost": commands are waited for, or none has been for a while. Thread context, one caller at a time. The clusters
// move now, as at a context switch: up to the floor, or back to what their cores ask for by themselves. While the thermal thread has
// the callbacks paused, and without the event governor, only the word changes; its next pass reads it.
void storageBoost(bool busy)
{
  if (!gStorageFloor.request(busy)) return;
  CallbackScope scope(gGate);
  if (!scope.admitted) return;
  for (auto &ds : gScheduler->domains)
    schedutil::withWriter(ds.lock, FastRequest::Demand, [&] {
      if (!busy) ds.idleSinceUpdate = true;   // the level held for storage is not a running thread's
      schedMove(*gScheduler, ds, FastRequest::Demand, mach_absolute_time());
    });
}
