// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// Main-thread QRTR session and scheduling rules, adapted from Sm8750Sensors.cpp.
#pragma once
#include <PianoAdspContract.h>
#include "SensorsGuard.h"
#include "SensorsStream.h"

namespace pianosensors {

// Snapshot under gGuardLock. A DSP or charger restart can fit between two
// observations. Capture that edge before sg_observe adopts the new baseline.
struct Observation {
  int state, reason;
  bool lost;
};

inline Observation observe(SgGuard &guard, const SgDsp &d, uint64_t now)
{
  const bool moved = guard.started && (d.link_generation != guard.link0 || d.charger_ups != guard.charger_ups0);
  const int state = sg_observe(&guard, &d, now);
  return {state, guard.reason, moved || (state == SG_WAIT && guard.reason != SG_REASON_NONE)};
}

// A quiet request holds traffic without losing the hub. A real loss must clear
// the list even if QRTR later reannounces the same endpoint and generation.
inline void disconnect(ScClient *list, PianoQrtrServer &sns, SsEngine *engine, PianoQrtrServer *servers)
{
  if (list && list->up) sc_service(list, 0, sns.generation);
  sns.up = 0;
  if (!engine) return;
  for (int i = 0; i < SS_TOTAL_STREAMS; ++i) {
    ss_service(engine, i, 0, servers[i].generation);
    servers[i].up = 0;
  }
}

// Each port follows service 400 independently. A SUID belongs to the instance
// that answered the lookup. Check this before delivering any buffered packets.
inline bool follow(SsEngine *engine, int i, const PianoQrtrServer &sns,
                   PianoQrtrServer &previous, const PianoQrtrServer &server)
{
  const bool match = sns.up && server.up && server.node == sns.node && server.port == sns.port &&
                     server.instance == sns.instance;
  if (server.generation == previous.generation && match == bool(previous.up)) return false;
  previous = server;
  previous.up = match;
  ss_service(engine, i, match, server.generation);
  return true;
}

// Packets and condition changes wake the worker. DSP health has no callback.
// 250 ms during discovery, 1 s for health, 10 ms minimum for due work, as in
// Sm8750Sensors::runStreams. Extra queues supply their own drain deadline.
inline uint32_t waitMs(const ScClient *list, const SsEngine *engine, uint64_t now)
{
  const uint32_t wait = list && list->up && !sc_settled(list) ? 250 : 1000;
  const uint64_t due = engine ? ss_deadline(engine) : 0;
  if (!due) return wait;
  if (due <= now || due - now < 10) return 10;
  return due - now < wait ? uint32_t(due - now) : wait;
}

} // namespace pianosensors
