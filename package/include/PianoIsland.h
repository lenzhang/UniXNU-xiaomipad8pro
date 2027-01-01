// SPDX-License-Identifier: GPL-2.0-or-later
// PianoIsland.h: the user's "no" to macOS's own Dynamic Island (docs/island.md), once per boot and before any daemon runs.
//
// The device tree of a release says what a MacBook Pro's does (configs/k273-adt.toml): /product artwork-device-subtype = 1986 and
// partially-occluded-display = 1. libMobileGestalt reads both from IODeviceTree:/product when a program first asks, so macOS draws
// its island. With piano-island=0 on the boot line (piano-update island off, Piano Monitor's switch) both go back here to what the
// device tree said before W-460: the subtype 0, and no partially-occluded-display at all.
//
// The choice is a word of the boot line and not an edit of the device tree: an update makes the device tree anew, and carries the
// words a user added to the boot menu's macOS entry (tooling/installer/menu_config.py carry_args).
//
// The pure part has no kernel dependency (host test: package/include/tests/island_host.cpp).
#pragma once
#include <stdint.h>

namespace pianoisland {

constexpr char kArgument[] = "piano-island";
constexpr char kNode[] = "/product";
constexpr char kSubtype[] = "artwork-device-subtype";
constexpr char kOccluded[] = "partially-occluded-display";
constexpr uint32_t kPlainSubtype = 0;

enum class Verdict : uint8_t {
  kOn = 0,    // no piano-island=0: the device tree stays as the release made it
  kOff,       // both values are as they were before the island
  kNoNode,    // asked for, but there is no /product
  kRefused,   // asked for, but the registry did not take the subtype: nothing was changed
};

inline const char *verdictWord(Verdict v)
{
  switch (v) {
    case Verdict::kOn: return "on";
    case Verdict::kOff: return "off";
    case Verdict::kNoNode: return "no-product-node";
    case Verdict::kRefused: break;
  }
  return "refused";
}

// Only piano-island=0 is a no: a word without a value or with another one leaves the release's device tree alone.
inline bool wantedOff(bool given, int value) { return given && value == 0; }

// The /product node as the kernel half binds it to the registry (and the host test to its model).
struct Product {
  void *context;
  bool (*setSubtype)(void *context, uint32_t value);
  void (*removeOccluded)(void *context);
};

// Both or none: an occluded display without its shape would leave the strip at the top without the island.
inline Verdict apply(bool off, Product *product)
{
  if (!off) return Verdict::kOn;
  if (!product) return Verdict::kNoNode;
  if (!product->setSubtype(product->context, kPlainSubtype)) return Verdict::kRefused;
  product->removeOccluded(product->context);
  return Verdict::kOff;
}
}  // namespace pianoisland

#if defined(KERNEL) && defined(__cplusplus)
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IORegistryEntry.h>
#include <libkern/c++/OSData.h>
#include <pexpert/pexpert.h>

namespace pianoisland {

// A device tree's number is four bytes in the registry, as MobileGestalt reads it.
inline bool registrySetSubtype(void *context, uint32_t value)
{
  OSData *data = OSData::withBytes(&value, sizeof value);
  const bool taken = data && static_cast<IORegistryEntry *>(context)->setProperty(kSubtype, data);
  if (data) data->release();
  return taken;
}

inline void registryRemoveOccluded(void *context) { static_cast<IORegistryEntry *>(context)->removeProperty(kOccluded); }

// Once per boot, from a driver's start: the device tree plane is complete before any matching begins.
inline Verdict applyFromBootLine()
{
  int value = -1;
  const bool given = PE_parse_boot_argn(kArgument, &value, sizeof value);
  if (!wantedOff(given, value)) return apply(false, nullptr);
  IORegistryEntry *node = IORegistryEntry::fromPath(kNode, gIODTPlane);
  Product product{node, registrySetSubtype, registryRemoveOccluded};
  const Verdict verdict = apply(true, node ? &product : nullptr);
  if (node) node->release();
  return verdict;
}
}  // namespace pianoisland
#endif
