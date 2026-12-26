// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <type_traits>
#include <CoreGraphics/CoreGraphics.h>
#include <IOKit/IOKitLib.h>

namespace pianobrightness {
// Signatures and layout verified against the arm64e macOS 27.3 cache.
struct FramebufferBrightnessInfo {
  uint32_t type, flags;
  double maxNits, minNits;
};
static_assert(sizeof(FramebufferBrightnessInfo) == 24);
using FramebufferCallback = void (*)(CFTypeRef, uint32_t, void *);

struct AppleBrightness27_3 {
  bool (*canChange)(CGDirectDisplayID);
  int32_t (*get)(CGDirectDisplayID, float *);
  int32_t (*set)(CGDirectDisplayID, float);
  IOReturn (*mainDisplay)(CFTypeRef *);
  IOReturn (*setCallback)(CFTypeRef, FramebufferCallback, void *);
  IOReturn (*info)(CFTypeRef, FramebufferBrightnessInfo *);
  CFDictionaryRef (*capabilities)(CFTypeRef);
};

// Resolve only the exports the requested operation needs.
template <typename Lookup>
bool resolveBrightness(AppleBrightness27_3 &api, bool probe, void *ds, void *fb, Lookup lookup)
{
  auto symbol = [&](void *library, const char *name, auto &entry) {
    using Fn = std::remove_reference_t<decltype(entry)>;
    entry = reinterpret_cast<Fn>(lookup(library, name));
    return entry != nullptr;
  };
  if (!ds || (probe && !fb)) return false;
  if (!symbol(ds, "DisplayServicesCanChangeBrightness", api.canChange)) return false;
  if (!probe) return symbol(ds, "DisplayServicesSetBrightness", api.set);
  return symbol(ds, "DisplayServicesGetBrightness", api.get)
      && symbol(fb, "IOMobileFramebufferGetMainDisplay", api.mainDisplay)
      && symbol(fb, "IOMobileFramebufferSetBrightnessControlCallback", api.setCallback)
      && symbol(fb, "IOMobileFramebufferGetBrightnessControlInfo", api.info)
      && symbol(fb, "IOMobileFramebufferGetBrightnessControlCapabilities", api.capabilities);
}

} // namespace pianobrightness
