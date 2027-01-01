// SPDX-License-Identifier: GPL-2.0-or-later
// PianoIsland.h: macOS's own Dynamic Island for the user who wants it (docs/island.md), once per boot and before any daemon runs.
//
// The device tree of a release has no island (configs/k273-adt.toml): /product artwork-device-subtype = 0 and no
// partially-occluded-display. libMobileGestalt reads both from IODeviceTree:/product when a program first asks. With piano-island=1 on
// the boot line (piano-update island on, Piano Monitor's switch) both get here what a MacBook Pro's say, 1986 and 1, and macOS draws
// its island. The values are those of the real Mac17,11, as sqlsec/Snapdragon-Hackintosh tools/stage1-kernel/build_x1e_adt.py (MIT)
// sets them on the Yoga Slim 7x; 1986 is the shape Eraserhead_1986 of SystemAppearance.bundle.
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
constexpr uint32_t kPlainSubtype = 0;      // a release's device tree
constexpr uint32_t kIslandSubtype = 1986;
constexpr uint32_t kIslandOccluded = 1;

enum class Verdict : uint8_t {
  kOff = 0,   // no piano-island=1: the device tree stays as the release made it
  kOn,        // both values are the real Mac's
  kNoNode,    // asked for, but there is no /product
  kRefused,   // asked for, but the registry did not take both: no island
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

// Only piano-island=1 is a yes: no word, or one with another value or none, leaves the release's device tree alone.
inline bool wanted(bool given, int value) { return given && value == 1; }

// The /product node as the kernel half binds it to the registry (and the host test to its model).
struct Product {
  void *context;
  bool (*set)(void *context, const char *key, uint32_t value);
};

// Both or none: an occluded display without its shape would leave the strip at the top without the island.
inline Verdict apply(bool on, const Product *product)
{
  if (!on) return Verdict::kOff;
  if (!product) return Verdict::kNoNode;
  if (!product->set(product->context, kSubtype, kIslandSubtype)) return Verdict::kRefused;
  if (product->set(product->context, kOccluded, kIslandOccluded)) return Verdict::kOn;
  product->set(product->context, kSubtype, kPlainSubtype);
  return Verdict::kRefused;
}
}  // namespace pianoisland

#if defined(KERNEL) && defined(__cplusplus)
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IORegistryEntry.h>
#include <libkern/c++/OSData.h>
#include <pexpert/pexpert.h>

namespace pianoisland {

// A device tree's number is four bytes, little endian, in the registry, as MobileGestalt reads it.
inline bool registrySet(void *context, const char *key, uint32_t value)
{
  OSData *data = OSData::withBytes(&value, sizeof value);
  const bool taken = data && static_cast<IORegistryEntry *>(context)->setProperty(key, data);
  if (data) data->release();
  return taken;
}

// Once per boot, from a driver's start: the device tree plane is complete before any matching begins.
inline Verdict applyFromBootLine()
{
  int value = -1;
  const bool given = PE_parse_boot_argn(kArgument, &value, sizeof value);
  if (!wanted(given, value)) return apply(false, nullptr);
  IORegistryEntry *node = IORegistryEntry::fromPath(kNode, gIODTPlane);
  const Product product{node, registrySet};
  const Verdict verdict = apply(true, node ? &product : nullptr);
  if (node) node->release();
  return verdict;
}
}  // namespace pianoisland
#endif
