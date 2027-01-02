// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "../include/PianoDpDisplay.h"

namespace gopdp {

constexpr bool physicalEnabled(uint32_t arg, bool fake) { return pianodpd::enabled(arg) && !fake; }

constexpr unsigned dotPitch(unsigned pixels, unsigned widthMm)
{
  return widthMm ? unsigned((uint64_t(pixels) * 2546 + widthMm * 50) / (widthMm * 100)) : 96;
}

constexpr bool publishable(const pianodpd::Head &head)
{
  return head.generation && head.sink.manufacturer && head.timingId &&
         head.mode.horizontal.active && head.mode.vertical.active && head.mode.refresh16_16;
}

struct Change {
  bool unplug = false, plug = false, vblank = false;
  bool resumed = false;   // the display that is plugged shows black again: the frame of the moment goes to it
};

// Observe successful queries on the physical IOMFB instance's work loop.
// Publish sink attributes and the timing before plug. Cancel queued swaps
// before unplug. A skipped disconnect still yields unplug then plug on the
// next live generation of another display or mode. A dark head is a display
// whose link is down for the moment (its sleep, a retrain): it stays plugged.
class HeadState {
 public:
  // Whether next is the plugged display in its mode, so that its attributes stand.
  bool same(const pianodpd::Head &next) const
  {
    return current.generation && next.generation >= current.generation && next.sink == current.sink &&
           next.mode == current.mode && next.timingId == current.timingId;
  }

  Change observe(const pianodpd::Head &next)
  {
    if (!publishable(next)) {
      const bool wasOnline = current.generation != 0;
      current = {};
      return {.unplug = wasOnline};
    }
    if (next.generation < lastGeneration) return {};
    if (next.dark) {
      if (next.generation == current.generation) current.dark = true;
      return {};
    }
    if (next.generation == lastGeneration) {
      if (!same(next)) return {};
      const uint32_t frames = next.frame - current.frame;
      if (frames >= 0x80000000u) return {};
      current = next;
      return {.vblank = frames != 0};
    }
    const bool resumed = same(next), wasOnline = current.generation != 0;
    current = next;
    lastGeneration = next.generation;
    if (resumed) return {.resumed = true};
    return {.unplug = wasOnline, .plug = true};
  }

  // Whether frames reach it.
  bool lit() const { return current.generation && !current.dark; }

 private:
  uint64_t lastGeneration = 0;
  pianodpd::Head current;
};

// The modes the display that is plugged did not take, which its next plug leaves out: macOS drops every mode of a display that refused one
// until it is plugged in again, and would ask a display that is the same for the same mode.
class RefusedModes {
 public:
  void add(const pianodpd::Sink &from, uint32_t id)
  {
    if (from != sink) count = 0;
    sink = from;
    if (!has(id) && count < pianodp::kMaxExternalTimingModes) ids[count++] = id;
  }
  void clear() { count = 0; }

  // Out of the list, except the one the display runs in. Answers how many stay.
  uint32_t strip(pianodpd::HeadMode *list, uint32_t modes, const pianodpd::Head &running)
  {
    if (running.sink != sink) count = 0;
    uint32_t kept = 0;
    for (uint32_t i = 0; i < modes; ++i)
      if (list[i].id == running.timingId || !has(list[i].id)) list[kept++] = list[i];
    return kept;
  }

 private:
  pianodpd::Sink sink;
  uint32_t ids[pianodp::kMaxExternalTimingModes]{}, count = 0;

  bool has(uint32_t id) const
  {
    for (uint32_t i = 0; i < count; ++i)
      if (ids[i] == id) return true;
    return false;
  }
};

// What a job of the display leaves to do. A display that is dark is owed nothing: when it lights, the frame of the moment is brought to
// it. Black is not offered twice either: there is no surface a retry could hold. Nor is a frame that the output can never take
// (pianoDpuFlipFinal): the frame before stays until the next one, and no vsync interrupt and copy thread run for it.
constexpr bool settled(bool frame, bool shown, bool paused, bool final = false) { return !frame || shown || paused || final; }

}  // namespace gopdp
