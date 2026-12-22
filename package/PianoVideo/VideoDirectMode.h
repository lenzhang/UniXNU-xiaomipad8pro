// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

namespace pianovideo {
// Internal setting for an absent boot argument. The live sysctl accepts only
// the explicit modes, including 0 as a global copy override.
constexpr uint32_t kDirectAuto = 3;
constexpr uint32_t directSettingValue(uint32_t setting)
{
  return setting == kDirectAuto ? 2 : setting;
}

struct alignas(4) DirectChoice {
  enum class Source : uint16_t { None, Default, Explicit };
  uint16_t mode = 0;
  Source source = Source::None;
  const char *sourceName() const
  {
    return source == Source::None ? "none" : source == Source::Default ? "default" : "explicit";
  }
};

// Default to offering the Iris layout. Each destination still needs its own
// geometry, write lease and mapping checked before it can be armed.
constexpr DirectChoice chooseDirectMode(uint32_t setting)
{
  return {uint16_t(directSettingValue(setting)),
          setting == kDirectAuto ? DirectChoice::Source::Default : DirectChoice::Source::Explicit};
}

enum class CopyReason : uint8_t {
  None, ExplicitCopy, PageList, Geometry, Stride, PlaneAlignment, UvOffset, Short,
  PartialPage, CropOrigin, NoWriteLease, UnverifiedTask, WriteLock, Descriptor,
  ChangedGeometry, Wire, BusySlots, Mapping, Retarget, Count
};

inline const char *copyReasonName(CopyReason reason)
{
  constexpr const char *names[] = {
    "none", "explicit-copy", "page-list", "geometry", "stride", "plane-0-not-on-4KiB", "uv-offset", "short",
    "partial-last-frame", "crop-origin", "no-write-lease", "unverified-task", "write-lock", "descriptor",
    "changed-geometry", "wire", "busy-slots", "mapping", "retarget"
  };
  static_assert(sizeof names / sizeof *names == unsigned(CopyReason::Count));
  return names[unsigned(reason)];
}
}
