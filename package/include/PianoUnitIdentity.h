// SPDX-License-Identifier: GPL-2.0-or-later
// PianoUnitIdentity.h: the unit's Mac identity in NVRAM — 4D1EDE05-38C7-4A6A-9CC6-4BCCA8B38C14:MLB (17 bytes) and :ROM (6 bytes)
// — copied once per boot from the device tree the identity file filled (docs/identity.md sections 10 and 11).
//
// Why at boot, from the device tree. On a Mac the boot firmware fills these two variables and Apple's userland reads them beside the
// device tree's serial-number and mlb-serial-number (the upstream review of 2026-12-13 ranks them first among the pieces of its
// Apple ID fix; not yet seen on a boot here). On this platform NVRAM is XNU's IODTNVRAM in the CHRP format (xnu-12377,
// iokit/Kernel): one dictionary holds every variable of the boot. The boot's /chosen nvram-proxy-data is imported into it once
// (IONVRAM.cpp IODTNVRAM::initImageFormat), and a CHRP record is a name and a value without a GUID: IONVRAMCHRPHandler.cpp
// unserializeVariables keys every common record with Apple's own GUID and serializeVariables writes the bare name back. So a
// variable under another GUID can only be set at run time (IODTNVRAM::setProperty, IONVRAM.cpp setPropertyWithGUIDAndName), lives
// in that dictionary and is gone at the next boot: no proxy record can carry it in, and the Path B controller's disk projection
// keeps reviewed names only (package/include/PianoNvram.h pn_keys). The device tree is the authority and NVRAM follows it, every
// boot.
//
// The rules (tooling/identity/unit_identity.py, repeated because the kernel cannot load it): MLB is 17 letters and digits; ROM is
// 12 hex digits, a non-zero unicast address (the first octet even; locally administered, bit 1 set, is allowed: a unit's Wi-Fi
// address is, and /chosen piano-unit-rom may equal mac-address-wifi0). The identity is the pair: when one of the two is missing
// or malformed, neither is set. A value NVRAM already holds byte for byte is not written again. A value never reaches a log line
// or a registry property: the verdict text is built from the verdicts and the lengths alone.
//
// The pure part below has no kernel dependency (host test: package/include/tests/unit_identity_host.cpp).
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace pianounitidentity {

constexpr char kMlbKey[] = "4D1EDE05-38C7-4A6A-9CC6-4BCCA8B38C14:MLB";
constexpr char kRomKey[] = "4D1EDE05-38C7-4A6A-9CC6-4BCCA8B38C14:ROM";
constexpr unsigned kMlbBytes = 17, kRomBytes = 6, kMaxBytes = 17;
constexpr size_t kTextBytes = 320;   // the longest verdict line fits

// A device-tree property as the registry hands it out: its bytes and its length (a string may or may not carry its NUL).
struct Property {
  const void *bytes;
  size_t length;
};

// The device tree's value: absent, or well formed and ready for NVRAM.
enum class Shape : uint8_t { kAbsent = 0, kMalformed, kWellFormed };

// What became of one of the two this boot.
enum class Verdict : uint8_t {
  kAbsent = 0,   // the device tree carries no such property: nothing set
  kMalformed,    // the property is not well formed: refused, never echoed
  kHeldBack,     // well formed, but the other one is not: the identity is the pair, so neither was set
  kNoNvram,      // well formed, but this boot has no NVRAM to hold it: nothing set
  kSet,          // NVRAM lacked the value or held another: written, and read back equal
  kPresent,      // NVRAM already held exactly this value: no write
  kRefused,      // NVRAM did not take the write, or did not read back equal
};

inline size_t textBytes(const Property &p)
{
  if (!p.bytes) return 0;
  const char *s = static_cast<const char *>(p.bytes);
  size_t n = p.length;
  while (n && s[n - 1] == 0) --n;   // a device-tree string ends in one NUL
  return n;
}

inline bool letterOrDigit(char c)
{
  return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

inline int hexValue(char c)
{
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

inline Shape mlbShape(const Property &p, uint8_t out[kMlbBytes])
{
  if (!p.bytes) return Shape::kAbsent;
  const size_t n = textBytes(p);
  if (n != kMlbBytes) return Shape::kMalformed;
  const char *s = static_cast<const char *>(p.bytes);
  for (unsigned i = 0; i < kMlbBytes; ++i)
    if (!letterOrDigit(s[i])) return Shape::kMalformed;
  for (unsigned i = 0; i < kMlbBytes; ++i) out[i] = uint8_t(s[i]);
  return Shape::kWellFormed;
}

inline Shape romShape(const Property &p, uint8_t out[kRomBytes])
{
  if (!p.bytes) return Shape::kAbsent;
  const size_t n = textBytes(p);
  if (n != 2 * kRomBytes) return Shape::kMalformed;
  const char *s = static_cast<const char *>(p.bytes);
  bool any = false;
  for (unsigned i = 0; i < kRomBytes; ++i) {
    const int high = hexValue(s[2 * i]), low = hexValue(s[2 * i + 1]);
    if (high < 0 || low < 0) return Shape::kMalformed;
    out[i] = uint8_t(high << 4 | low);
    any = any || out[i] != 0;
  }
  if (out[0] & 1) return Shape::kMalformed;   // unicast: the group bit clear (locally administered is allowed)
  if (!any) return Shape::kMalformed;         // not all zero
  return Shape::kWellFormed;
}

struct Identity {
  Shape mlb, rom;
  size_t mlbLength, romLength;   // what the verdict text may say: a well-formed value's bytes, or a malformed property's characters
  uint8_t mlbBytes[kMlbBytes], romBytes[kRomBytes];
};

inline Identity shape(const Property &mlbProperty, const Property &romProperty)
{
  Identity id{};
  id.mlb = mlbShape(mlbProperty, id.mlbBytes);
  id.rom = romShape(romProperty, id.romBytes);
  id.mlbLength = id.mlb == Shape::kWellFormed ? kMlbBytes : textBytes(mlbProperty);
  id.romLength = id.rom == Shape::kWellFormed ? kRomBytes : textBytes(romProperty);
  return id;
}

// NVRAM as the kernel half binds it to IODTNVRAM (and the host test to its model).
struct Store {
  void *context;
  // The variable's length and up to `capacity` of its bytes; 0 when NVRAM lacks it.
  unsigned (*copy)(void *context, const char *key, void *out, size_t capacity);
  // Writes exactly `length` bytes; true when NVRAM took them.
  bool (*set)(void *context, const char *key, const void *bytes, size_t length);
};

struct Report {
  Verdict mlb, rom;
  size_t mlbLength, romLength;
  unsigned writes;   // the values written this boot (0, 1 or 2)
};

// One variable: already there, or written and read back.
inline Verdict follow(const char *key, const uint8_t *value, unsigned length, Store &store)
{
  uint8_t current[kMaxBytes];
  unsigned have = store.copy(store.context, key, current, sizeof current);
  if (have == length && memcmp(current, value, length) == 0) return Verdict::kPresent;
  if (!store.set(store.context, key, value, length)) return Verdict::kRefused;
  have = store.copy(store.context, key, current, sizeof current);   // read back: what userland will read
  return have == length && memcmp(current, value, length) == 0 ? Verdict::kSet : Verdict::kRefused;
}

// One field's verdict before NVRAM is consulted.
inline Verdict standing(Shape own)
{
  if (own == Shape::kMalformed) return Verdict::kMalformed;
  if (own == Shape::kAbsent) return Verdict::kAbsent;
  return Verdict::kHeldBack;   // well formed: it stays held back unless the other one is well formed too
}

// The decision. `store` is null when this boot has no NVRAM. Nothing is written unless both values are well formed.
inline Report publish(const Identity &id, Store *store)
{
  Report r{standing(id.mlb), standing(id.rom), id.mlbLength, id.romLength, 0};
  if (r.mlb != Verdict::kHeldBack || r.rom != Verdict::kHeldBack) return r;
  if (!store) {
    r.mlb = r.rom = Verdict::kNoNvram;
    return r;
  }
  r.mlb = follow(kMlbKey, id.mlbBytes, kMlbBytes, *store);
  r.rom = follow(kRomKey, id.romBytes, kRomBytes, *store);
  r.writes = unsigned(r.mlb == Verdict::kSet) + unsigned(r.rom == Verdict::kSet);
  return r;
}

// One word per verdict, for the registry property a tablet check reads without printing a value.
inline const char *verdictWord(Verdict v)
{
  switch (v) {
    case Verdict::kAbsent: return "absent";
    case Verdict::kMalformed: return "malformed";
    case Verdict::kHeldBack: return "held-back";
    case Verdict::kNoNvram: return "no-nvram";
    case Verdict::kSet: return "set";
    case Verdict::kPresent: return "present";
    case Verdict::kRefused: break;
  }
  return "refused";
}

// The console line: verdicts and lengths only, so it cannot echo a value. A verdict about NVRAM's content names the variable (MLB,
// ROM); one about the device tree names the property. Returns the text's length.
inline size_t describe(const Report &r, char *out, size_t capacity)
{
  size_t at = 0;
  const auto put = [&](const char *s) {
    for (; *s && at + 1 < capacity; ++s) out[at++] = *s;
    return at;
  };
  const auto number = [&](size_t value) {
    char digits[24];
    unsigned n = 0;
    do {
      digits[n++] = char('0' + value % 10);
      value /= 10;
    } while (value);
    while (n && at + 1 < capacity) out[at++] = digits[--n];
    return at;
  };
  const auto field = [&](Verdict v, const char *name, const char *property, size_t length) {
    switch (v) {
      case Verdict::kSet: put(name), put(" set ("); break;
      case Verdict::kPresent: put(name), put(" already present ("); break;
      case Verdict::kMalformed: put(property), put(" malformed ("); break;
      default: break;
    }
    switch (v) {
      case Verdict::kSet:
      case Verdict::kPresent: number(length), put(" bytes)"); break;
      case Verdict::kMalformed: number(length), put(" bytes; refused, not echoed)"); break;
      case Verdict::kAbsent: put(property), put(" absent"); break;
      case Verdict::kHeldBack: put(property), put(" held back (the identity is the pair)"); break;
      case Verdict::kNoNvram: put(name), put(" not set (no NVRAM to hold it)"); break;
      case Verdict::kRefused: put(name), put(" refused (NVRAM did not take it, or did not read back equal)"); break;
    }
    return at;
  };
  if (r.mlb == Verdict::kAbsent && r.rom == Verdict::kAbsent) {
    put("nothing set: the device tree carries neither mlb-serial-number nor piano-unit-rom");
  } else {
    // "nothing set" when NVRAM holds neither of the two afterwards (a pair already present is in NVRAM, not "nothing").
    const auto held = [](Verdict v) { return v == Verdict::kSet || v == Verdict::kPresent; };
    if (!held(r.mlb) && !held(r.rom)) put("nothing set: ");
    at = field(r.mlb, "MLB", "mlb-serial-number", r.mlbLength);
    put(", ");
    at = field(r.rom, "ROM", "piano-unit-rom", r.romLength);
  }
  out[at] = 0;
  return at;
}
}  // namespace pianounitidentity

#if defined(KERNEL) && defined(__cplusplus)
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IORegistryEntry.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSObject.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>

namespace pianounitidentity {

// IODTNVRAM: the object IOPlatformExpertDevice::createNVRAM() puts on the device tree's /options before any matching (it imports
// /chosen nvram-proxy-data there). XNU's own writers and NativeUfs's Path B controller find it by this path. Retained; null when
// /options is not IODTNVRAM: without ArmDTPlatform's excludeList fix (PIANO_K27_ARMDT_OPTIONS=1) a plain nub shadows it, and
// nothing in userland can read NVRAM through that path either.
inline IORegistryEntry *nvramEntry()
{
  IORegistryEntry *entry = IORegistryEntry::fromPath("/options", gIODTPlane);
  if (entry && entry->metaCast("IODTNVRAM")) return entry;
  if (entry) entry->release();
  return nullptr;
}

// A device-tree property, retained until release(): its bytes are valid that long.
struct TreeProperty {
  OSObject *object = nullptr;
  Property value{};
  void release()
  {
    if (object) object->release();
    object = nullptr;
    value = Property{};
  }
};

constexpr char kNotText[1] = {0};   // a property of another type: "present, empty", malformed to the pure part

// The property as text.
inline void treeProperty(TreeProperty &t, IORegistryEntry *entry, const char *name)
{
  t.release();
  if (!entry) return;
  OSObject *object = entry->copyProperty(name);
  if (!object) return;
  OSData *data = OSDynamicCast(OSData, object);
  OSString *string = OSDynamicCast(OSString, object);
  if (data) {
    t.value = Property{data->getBytesNoCopy(), data->getLength()};
    t.object = object;
  } else if (string && string->getLength()) {
    t.value = Property{string->getCStringNoCopy(), string->getLength()};
    t.object = object;
  } else {
    t.value = Property{kNotText, 1};
    object->release();
  }
}

inline unsigned nvramCopy(void *context, const char *key, void *out, size_t capacity)
{
  IORegistryEntry *nvram = static_cast<IORegistryEntry *>(context);
  OSObject *object = nvram->copyProperty(key);
  if (!object) return 0;
  OSData *data = OSDynamicCast(OSData, object);
  unsigned length = kMaxBytes + 1;   // a value of another type is never "the same"
  if (data) {
    length = unsigned(data->getLength());
    const size_t take = length < capacity ? length : capacity;
    if (take) memcpy(out, data->getBytesNoCopy(), take);
  }
  object->release();
  return length;
}

inline bool nvramSet(void *context, const char *key, const void *bytes, size_t length)
{
  IORegistryEntry *nvram = static_cast<IORegistryEntry *>(context);
  const OSSymbol *name = OSSymbol::withCString(key);
  OSData *value = name ? OSData::withBytes(bytes, unsigned(length)) : nullptr;
  const bool taken = value && nvram->setProperty(name, value);
  if (value) value->release();
  if (name) name->release();
  return taken;
}

// Once per boot: the device tree's pair into NVRAM. Called from a driver's start (no lock needed: /chosen and the root are
// static, IODTNVRAM has its own).
inline Report publishFromDeviceTree()
{
  IORegistryEntry *root = IORegistryEntry::fromPath("/", gIODTPlane);
  IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
  TreeProperty mlb, rom;
  treeProperty(mlb, root, "mlb-serial-number");
  treeProperty(rom, chosen, "piano-unit-rom");
  if (root) root->release();
  if (chosen) chosen->release();
  IORegistryEntry *nvram = nvramEntry();
  const Identity id = shape(mlb.value, rom.value);   // copies both values
  mlb.release();
  rom.release();
  Report report = publish(id, nullptr);
  if (nvram) {
    Store store{nvram, nvramCopy, nvramSet};
    report = publish(id, &store);
    nvram->release();
  }
  return report;
}
}  // namespace pianounitidentity
#endif
