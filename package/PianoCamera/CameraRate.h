// SPDX-License-Identifier: GPL-2.0-or-later
// UniXNU-piano (2026-12-23, W-105; private 20261223-app-sweep/REPORT-app-sweep-pad1-1223.md section 4 row 5): camera frames
// delivered versus expected, in one read-only sysctl (machdep.piano_camera_rate, any user). Before, PianoCamera printed summary
// lines only at a stream's start and stop (and every 900th pixel-path frame), so a 10 fps stream behind a 30 fps sensor mode had
// no number while it ran.
//
//   produced   frames the live ring published to the client (PianoCameraLiveStatus.produced)
//   dropped    sensor frames the client never got: sequence gaps the stream saw and frames a full ring refused (.dropped)
//   expected   produced + dropped: the sensor frames of the stream
//   paced      the pacing's skips (.paced; their missing frames are in dropped)
//   stream-fps the delivered rate from the stream's first to its last delivered frame (one decimal)
//   first-ms / last-ms / uptime-ms   uptime of those two frames and of the read: two reads give the rate between them,
//              (produced2 - produced1) / (uptime2 - uptime1)
//
// The pure half, host-tested (tests/camera_rate_host.cpp). PianoCamera.cpp keeps a Clock beside gLiveStatus under gServeLock:
// every delivered frame stores its mach time (two stores in the frame path, which already holds the lock), a start resets both;
// the handler copies status and clock under the lock and formats after it. Times here are uptime nanoseconds.
#pragma once
#include <stddef.h>
#include <stdint.h>
#ifdef KERNEL
#include <libkern/libkern.h>   // snprintf
#else
#include <stdio.h>
#endif

#include "PianoCameraABI.h"

namespace pianocamera::rate {

// Mach times of the current or last stream's first and last delivered frame (0: none yet).
struct Clock {
  uint64_t first, last;
};

// A frame was delivered at `now`; `produced` is the count before it.
inline void Delivered(Clock &clock, uint64_t produced, uint64_t now)
{
  if (!produced) clock.first = now;
  clock.last = now;
}

inline const char *StateName(uint32_t state)
{
  switch (state) {
  case kPianoCameraStarting: return "starting";
  case kPianoCameraStreaming: return "streaming";
  case kPianoCameraStopped: return "stopped";
  case kPianoCameraFailed: return "failed";
  default: return "none";
  }
}

inline const char *SensorName(uint32_t sensor)
{
  return sensor == kPianoCameraRear ? "rear" : sensor == kPianoCameraFront ? "front" : "none";
}

// Tenths of frames per second over [firstNs, lastNs]: produced - 1 intervals. 0 below two frames or without a span.
inline uint64_t StreamFpsTenths(uint64_t produced, uint64_t firstNs, uint64_t lastNs)
{
  if (produced < 2 || lastNs <= firstNs) return 0;
  const uint64_t span = lastNs - firstNs;
  // (produced - 1) * 1e10 stays below 2^64 for any stream shorter than 58 years at 1000 fps; rounded to the nearest tenth.
  return ((produced - 1) * 10000000000ull + span / 2) / span;
}

// The sysctl's line (NUL-terminated, truncated to bytes); returns what snprintf returns.
inline int Format(char *out, size_t bytes, const PianoCameraLiveStatus &s, uint64_t firstNs, uint64_t lastNs, uint64_t nowNs)
{
  const uint64_t fps = StreamFpsTenths(s.produced, firstNs, lastNs), ms = 1000000;
  return snprintf(out, bytes,
                  "state=%s sensor=%s produced=%llu dropped=%llu expected=%llu paced=%llu stream-fps=%llu.%llu first-ms=%llu last-ms=%llu "
                  "uptime-ms=%llu",
                  StateName(s.state), SensorName(s.sensor), (unsigned long long)s.produced, (unsigned long long)s.dropped,
                  (unsigned long long)(s.produced + s.dropped), (unsigned long long)s.paced, (unsigned long long)(fps / 10),
                  (unsigned long long)(fps % 10), (unsigned long long)(firstNs / ms), (unsigned long long)(lastNs / ms),
                  (unsigned long long)(nowNs / ms));
}

}  // namespace pianocamera::rate
