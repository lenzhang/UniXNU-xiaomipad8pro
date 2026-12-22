// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <stdint.h>

namespace pianodpu::flip {

constexpr uint32_t kSurfaceWriteCombined = 0x400;   // IOSurface's requested mode

// Why a flip cleaned its own range instead of relying on the slot's epoch.
enum class CleanReason : unsigned {
  eligible,
  handoff,      // the producer may still be writing
  unknownMode,  // no IOSurface cache mode
  mode,         // a surface that did not ask for write-combined memory
  generation,   // the kernel has no generation for the memory (piano_memory_wimg_generation returned 0)
  attributes,   // a page of the backing is not write-combined
  backing,
  initialClean,
  count
};

inline const char *cleanReasonName(CleanReason reason)
{
  constexpr const char *names[] = {"eligible", "handoff", "unknown-mode", "mode", "generation", "attrs", "backing", "init-clean"};
  static_assert(sizeof names / sizeof names[0] == unsigned(CleanReason::count));
  return names[unsigned(reason)];
}

struct CleanPages {
  unsigned wc = 0, other = 0, unknown = 0;
  bool allWriteCombined() const { return wc && !other && !unknown; }
};

// Inspect the entire wired allocation, including pages outside this flip's pixel range.
template<class Page, class Attribute>
CleanPages cachePages(unsigned count, Page page, Attribute attribute, unsigned mask, unsigned writeCombined)
{
  CleanPages result;
  for (unsigned i = 0; i < count; ++i) {
    unsigned value = 0;
    if (!attribute(page(i), value)) ++result.unknown;
    else if ((value & mask) == writeCombined) ++result.wc;
    else ++result.other;
  }
  return result;
}

// What can be said without looking at the pages.
inline CleanReason cleanEligibility(bool producerComplete, uint32_t mode, uint64_t generation)
{
  if (!producerComplete) return CleanReason::handoff;
  if (!mode) return CleanReason::unknownMode;
  if (mode != kSurfaceWriteCombined) return CleanReason::mode;
  return generation ? CleanReason::eligible : CleanReason::generation;
}

// One epoch per retained, wired slot: the generation of the backing's cache attributes (k27 0174) and what the pages were under it.
// The CPU caches hold nothing of the backing the DPU could miss once it was cleaned as a whole after its pages were seen to be
// write-combined, and that stays true until an attribute changes: a new generation. So the pages are read, and the whole backing is
// cleaned, once for each generation; a later flip of any valid subrange needs the barrier alone. Pages that are not write-combined
// are cleaned for each flip, but not read again.
struct CleanEpoch {
  uint64_t generation = 0;      // 0: nothing is known
  bool writeCombined = false;

  bool known() const { return generation != 0; }

  enum class Action { initialized, skipped, fallback, refused };
  struct Result {
    Action action;
    CleanReason reason;
  };

  // `now` was loaded before anything else of this flip, so an attribute that changes while the pages are read or cleaned gives the
  // next flip another generation, never this one a stale answer. walk() reads the pages; clean(true) cleans the whole backing,
  // clean(false) this flip's range.
  template<class Walk, class Clean, class Barrier>
  Result prepare(CleanReason reason, uint64_t now, Walk walk, Clean clean, Barrier barrier)
  {
    if (reason != CleanReason::eligible) {
      *this = {};
    } else if (generation != now) {
      *this = {};
      const bool wc = walk();
      if (clean(true)) {
        generation = now;
        writeCombined = wc;
        return {Action::initialized, reason};
      }
      reason = CleanReason::initialClean;
    } else if (writeCombined) {
      barrier();
      return {Action::skipped, reason};
    } else {
      reason = CleanReason::attributes;
    }
    return {clean(false) ? Action::fallback : Action::refused, reason};
  }
};

}  // namespace pianodpu::flip
