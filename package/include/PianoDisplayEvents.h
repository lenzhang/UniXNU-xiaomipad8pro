// SPDX-License-Identifier: GPL-2.0-or-later
// PianoDisplayEvents.h: tells Core Animation, once per boot, that this display does not take part in shared events (W-580).
//
// On a GPU of family Apple7 or later WindowServer gives every picture it draws a shared event: the GPU signals a value when the
// picture is written, the display signals the next one when it stopped reading it. The display's half goes to the kernel with the swap
// (IOMobileFramebufferSwapSetEventWait and ...SwapSetEventSignal). NativeGopDisplay is an IOMobileFramebufferLegacy, and that family
// has no code for either, so the display's value never comes. With one screen, or an extended desktop, nothing waits for it. While
// the built-in screen is mirrored, WindowServer draws the second screen's pictures into "CA Clone Surface"s, and the GPU waits for the
// display's value before it writes one again: every picture then ended in the 1.8 s limit of a GPU wait, on both screens.
//
// Core Animation has its own setting for a display without events, and on virtual machines, which have this same framebuffer family,
// it is off by itself: the word disable_ca_shared_event of NVRAM's boot-args (QuartzCore 27.2.1: CADeviceUseSharedEvents, CABootArgGetArray). Without
// events WindowServer reuses a surface when its swap is done, which this display reports for both screens. Events that programs put
// on their own surfaces are not touched by it.
//
// That string is not the kernel's boot line (kern.bootargs), is empty on this platform, and does not outlive a boot
// (package/include/PianoNvram.h keeps it out of the saved variables), so the display sets it in each boot's start, and WindowServer
// cannot draw before a display has started.
//
// The pure part has no kernel dependency (host test: package/include/tests/display_events_host.cpp).
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace pianodisplayevents {

constexpr char kVariable[] = "boot-args";
constexpr char kName[] = "disable_ca_shared_event";
constexpr char kWord[] = "disable_ca_shared_event=1";
constexpr size_t kLineBytes = 1024;   // IODTNVRAM refuses boot-args of BOOT_LINE_LENGTH or more

enum class Verdict : uint8_t {
  kSet = 0,   // the word was added, everything else in the string is as it was
  kPresent,   // the string already has the word, with whatever value: not touched
  kNoRoom,    // the string is too long to take it
  kNoNvram,   // this boot has no NVRAM to hold it
  kRefused,   // NVRAM did not take it
};

inline const char *verdictWord(Verdict v)
{
  switch (v) {
    case Verdict::kSet: return "set";
    case Verdict::kPresent: return "present";
    case Verdict::kNoRoom: return "no-room";
    case Verdict::kNoNvram: return "no-nvram";
    case Verdict::kRefused: break;
  }
  return "refused";
}

// Is `name` one of the line's words, alone or with a value? Words end at a space.
inline bool hasWord(const char *line, const char *name)
{
  for (const char *at = line; *at;) {
    while (*at == ' ') ++at;
    const char *n = name;
    while (*n && *at == *n) ++at, ++n;
    if (!*n && (!*at || *at == ' ' || *at == '=')) return true;
    while (*at && *at != ' ') ++at;
  }
  return false;
}

// The line with the word at its end, in `out`. Only kSet leaves something to write.
inline Verdict compose(const char *line, char *out, size_t capacity)
{
  if (hasWord(line, kName)) return Verdict::kPresent;
  size_t n = 0;
  while (line[n]) ++n;
  const size_t gap = n && line[n - 1] != ' ' ? 1 : 0;
  if (n + gap + sizeof kWord > capacity) return Verdict::kNoRoom;
  for (size_t i = 0; i < n; ++i) out[i] = line[i];
  if (gap) out[n++] = ' ';
  for (size_t i = 0; i < sizeof kWord; ++i) out[n + i] = kWord[i];
  return Verdict::kSet;
}
}  // namespace pianodisplayevents

#if defined(KERNEL) && defined(__cplusplus)
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IORegistryEntry.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>

namespace pianodisplayevents {

// From the built-in display's start, whose stack frame is at its limit already. A second call finds the word there.
__attribute__((noinline)) static Verdict publish()
{
  // IODTNVRAM sits on /options before any matching begins (package/include/PianoUnitIdentity.h nvramEntry).
  IORegistryEntry *nvram = IORegistryEntry::fromPath("/options", gIODTPlane);
  if (!nvram || !nvram->metaCast("IODTNVRAM")) {
    if (nvram) nvram->release();
    return Verdict::kNoNvram;
  }
  Verdict verdict = Verdict::kRefused;
  OSObject *now = nvram->copyProperty(kVariable);
  OSString *text = OSDynamicCast(OSString, now);
  char *line = static_cast<char *>(IOMallocData(kLineBytes));
  if (line && (text || !now)) {
    verdict = compose(text ? text->getCStringNoCopy() : "", line, kLineBytes);
    if (verdict == Verdict::kSet) {
      const OSSymbol *key = OSSymbol::withCString(kVariable);
      OSString *value = OSString::withCString(line);
      if (!key || !value || !nvram->setProperty(key, value)) verdict = Verdict::kRefused;
      if (value) value->release();
      if (key) key->release();
    }
  }
  if (line) IOFreeData(line, kLineBytes);
  if (now) now->release();
  nvram->release();
  return verdict;
}
}  // namespace pianodisplayevents
#endif
