// SPDX-License-Identifier: GPL-2.0-or-later
// The flip trace (docs/drivers/native-gop-display.md, "flip trace", 2026-12-14): the last kCapacity presents to PianoDpu and what
// each was, always on, read through machdep.native_gop_flip_trace as text and counted in one log line per period. Portable, no
// kernel headers (tests/gop_flip_trace_host.cpp).
//   Why: the wallpaper switch flickered with the hardware cursor plane on (pad1, 2026-12-13) and the period's counters could not place
//   it (every swap flipped, 0 copies, 0 refusals). What they lack is per present: the swap, the base surface, the layers WindowServer
//   handed over with it, what the cursor did, the bits PianoDpu flushed and the frame that latched, and what was scanned when a swap
//   completed. One line per present carries those; five of them are counted as suspicious:
//     ret_scanned   a swap completed while the DPU still scanned a surface that swap replaced (what WindowServer gets back to draw in)
//     same_frame    a base latched with INTF1's frame counter unchanged since the previous base latch (two bases in one vsync)
//     cursor_mixer  a cursor-only present or a hide that flushed more than the cursor's own pipe (the mixer stages, the CTL)
//     written       a job was to write the surface after the fence its frame was judged finished by, while the surface was on the panel:
//                   the pipes may read tiles half drawn (W-457). fence= is that fence, wrote= the surface's newest writer when the
//                   present returned, wrote_end= the same when the next base replaced it (0: not known, or still on the panel).
//                   A later present of the surface with fence >= that writer: it was drawn again while it was shown. No such
//                   present: the frame's own work came late
//     layers        two swaps carrying layer 0 in a row whose slots other than the cursor's hold other kinds (a second layer arrived)
// One writer (the copy thread: record), any number of readers: a reader copies, then drops what the writer may have reused
// (PianoDpu's DpuFlipRing.h rule). The work loop only adds a completion's flags and timestamp into an entry (complete).
#pragma once
#include <stdint.h>
#include <string.h>
#ifdef KERNEL
#include <libkern/libkern.h>   // snprintf
#else
#include <stdio.h>
#endif
#include "../PianoDpu/PianoDpuFlipClient.h"

namespace gopcompose {
namespace fliptrace {

constexpr uint32_t kCapacity = 256;      // the last 256 presents: seconds of cursor moves, minutes of frames
constexpr uint32_t kLineBytes = 496;     // a formatted entry never reaches this (the test formats the largest values)
constexpr uint32_t kHeadBytes = 1024;    // the first line (the ring's position and the period's counters)
constexpr uint32_t kTextBytes = kHeadBytes + kCapacity * kLineBytes;   // the sysctl's text buffer
constexpr uint64_t kNoEntry = ~0ull;

enum class Kind : uint8_t { none = 0, base = 1, cursorOnly = 2, both = 3, boot = 4, hide = 5 };
constexpr const char *kKindNames[] = {"none", "base", "cursor", "both", "boot", "hide"};
inline const char *kindName(Kind k)
{
  return unsigned(k) < sizeof kKindNames / sizeof *kKindNames ? kKindNames[unsigned(k)] : "?";
}
// What a cursor present did (bits: a present can show and move at once).
constexpr uint8_t kOpShow = 1, kOpHide = 2, kOpMove = 4, kOpImage = 8;
// An entry's flags.
constexpr uint8_t kLatched = 1;        // PianoDpu answered shown
constexpr uint8_t kBaseChanged = 2;    // a latched base (base, both, boot) other than the one the previous latch showed
constexpr uint8_t kSameFrame = 4;      // ... and the frame counter is the previous base latch's (INTF1's counter was seen to move)
constexpr uint8_t kCursorMixer = 8;    // a cursor-only present or a hide that flushed more than the cursor pipe
constexpr uint8_t kLayersChanged = 16; // the swap's slots other than the cursor's hold other kinds than the previous swap's with layer 0
constexpr uint8_t kRetScanned = 32;    // at the swap's completion a surface it replaced was the one scanned
constexpr uint8_t kOwnScanned = 64;    // ... the swap's own layer-0 surface was (a flipped swap completes like that, by design)
constexpr uint8_t kFrameCovered = 128; // the offered frame's producer fence had retired (printed as covered=0|1, not a flags letter)

struct Entry {
  uint64_t machNs;          // mach_absolute_time in ns, read once the call returned
  uint64_t completeNs;      // the swap's completion on the same clock; 0 while pending (or no entry named the swap)
  uint32_t swapID;          // the swap whose job presented (0: a refresh, a power or recovery present)
  uint32_t baseID;          // layer 0's IOSurface id as offered (0: the boot framebuffer; a cursor-only or hide present: no base)
  uint32_t prevBaseID;      // the base the previous latch showed (0: the boot framebuffer)
  uint32_t flushMask;       // the CTL bits PianoDpu flushed
  uint32_t latchFrame;      // INTF1's frame counter as PianoDpu observed the latch
  uint32_t latchUs;         // PianoDpu's flush-to-latch wait
  uint16_t slotKinds;       // 3 bits per slot: SlotKind as WindowServer handed the swap over (0 none, 1 base, 2 cursor, 3 other, 4 video)
  uint8_t kind;             // Kind
  uint8_t cursorOp;         // kOp* bits
  uint8_t layers;           // the swap's layer mask
  uint8_t result;           // PianoDpuFlipResult (base, both, boot)
  uint8_t cursorResult;     // PianoDpuCursorResult (cursor-only, both, hide); 0xff: none asked
  uint8_t flags;            // k* bits
  uint32_t cursorHoldUs;    // deliberate wait for a base before issuing the position, 0 when dispatched without holding
  bool cursorArmed;         // position-only flush returned before latch; frame is the frame at arming
  bool cursorMerged;        // a changed position latched with a base in one flush
  uint64_t fence;           // the fence the offered frame was judged finished by (0: none, or no base)
  uint64_t wrote;           // the newest writer of its surface once the call returned
  uint64_t wroteEnd;        // ... once the next base had replaced it
  uint64_t droppedNs;       // JobInfo's
  uint32_t droppedID, droppedBase;
};
static_assert(sizeof(Entry) == 96, "the trace's record");

// What a swap's job carries for the trace: filled when the swap is programmed, read by the copy thread's presents. Not a field of
// Job (GopCompose.h): a Job sits in the framebuffer's class, which is at its 16 KiB allocation bound. So the jobs' info is a small
// table keyed by the job's serial, in the heap timeline (SwapState): a merged job has the newer swap's serial, so it names that swap.
struct JobInfo {
  uint32_t swapID = 0;      // 0: no swap (a refresh, a recovery)
  uint32_t replacedID = 0;  // layer 0's surface the swap takes off the screen
  uint32_t ownID = 0;       // layer 0's surface the swap brings (0: it does not carry layer 0)
  uint8_t layers = 0;       // the swap's layer mask as handed over
  uint16_t slotKinds = 0;   // 3 bits per slot (Entry::slotKinds)
  uint32_t droppedID = 0;   // the last swap that ended without a picture since the swap before this one (0: none)
  uint32_t droppedBase = 0; // ... layer 0's surface it brought
  uint64_t droppedNs = 0;   // ... when, on machNs' clock
};
struct JobTable {
  static constexpr uint32_t kEntries = 8;   // eight swaps admitted while a job runs before its entry is reused (then: no info, never wrong)
  struct Entry_ {
    uint64_t serial = 0;    // the tag, written after info (release) and read before and after it (acquire)
    JobInfo info;
  };
  Entry_ slots[kEntries];
  // The family's gate (prepareProgrammed): the job of this serial, about to be offered to the copy thread.
  void put(uint64_t serial, const JobInfo &info)
  {
    Entry_ &e = slots[serial & (kEntries - 1)];
    e.info = info;
    __atomic_store_n(&e.serial, serial, __ATOMIC_RELEASE);
  }
  // The copy thread, once it took the job: its info while the entry still is that serial's; a job with another serial (a refresh,
  // a recovery, an entry reused): none.
  JobInfo get(uint64_t serial) const
  {
    const Entry_ &e = slots[serial & (kEntries - 1)];
    if (__atomic_load_n(&e.serial, __ATOMIC_ACQUIRE) != serial) return JobInfo{};
    const JobInfo info = e.info;
    if (__atomic_load_n(&e.serial, __ATOMIC_ACQUIRE) != serial) return JobInfo{};
    return info;
  }
};

// One present as the caller saw it.
struct Present {
  Kind kind = Kind::none;
  uint32_t baseID = 0;      // layer 0's IOSurface id as offered (base, both); 0 for boot, cursor-only and hide
  uint32_t flushMask = 0, latchFrame = 0, latchUs = 0;
  uint8_t cursorOp = 0;     // kOp* bits
  uint8_t result = 0;       // PianoDpuFlipResult
  uint8_t cursorResult = 0xff;  // PianoDpuCursorResult
  bool latched = false;     // PianoDpu answered shown
  bool frameCovered = false; // the offered frame's producer fence had retired (a leased direct present is covered by admission)
  bool cursorArmed = false;
  uint32_t cursorHoldUs = 0;
  uint64_t fence = 0, wrote = 0;   // Entry's
};

enum class Count : uint8_t {
  presents, base, cursorOnly, both, boot, hide, refused, completions, retScanned, sameFrame, cursorMixer, layersChanged,
  cursorMerged, cursorHeld, heldBelow250, heldBelow1000, heldBelow4000, heldBelow8000, heldAtLeast8000, written, count
};

constexpr Count cursorHoldBucket(uint32_t us)
{
  return us < 250 ? Count::heldBelow250 : us < 1000 ? Count::heldBelow1000 : us < 4000 ? Count::heldBelow4000 :
         us < 8000 ? Count::heldBelow8000 : Count::heldAtLeast8000;
}

// The slots other than the cursor's, each its kind: what the layers counter compares between two swaps with layer 0.
constexpr uint16_t layerSet(uint16_t slotKinds)
{
  uint16_t set = 0;
  for (unsigned slot = 0; slot < 4; ++slot) {
    const uint16_t kind = slotKinds >> (3 * slot) & 7;
    if (kind && kind != 2) set |= kind << (3 * slot);
  }
  return set;
}

struct Ring {
  Entry slots[kCapacity];
  // The copy thread writes (record); the work loop reads, and ORs into one entry (complete).
  uint64_t total = 0;            // entries ever written: the slot first, then this (release)
  uint64_t lastSwapEntry = 0;    // the sequence of the last present that named a swap
  uint32_t scannedBase = 0;      // the base the last latched present showed: 0 is the boot framebuffer
  uint32_t latchFrameAt = 0;     // INTF1's frame counter at that latch
  uint8_t frameAlive = 0;        // the counter moved between two latches (a still counter would make every change "one frame")
  uint8_t haveLatch = 0;
  uint64_t counts[unsigned(Count::count)] = {};   // the period's: each taken with one exchange
  uint32_t lastSwapID = 0;       // the copy thread's own
  uint16_t lastLayerSet = 0;
  uint8_t haveSwap = 0;
  uint64_t shownEntry = kNoEntry, shownFence = 0;   // the copy thread's own: the frame on the panel (shownFence 0: nothing left to count)

  void bump(Count c) { __atomic_add_fetch(&counts[unsigned(c)], 1, __ATOMIC_RELAXED); }
  // The period's counters (the 10 s line): each is read and zeroed in one step, so a present that lands meanwhile is one
  // period's or the other's, never both or neither.
  void take(uint64_t *out)
  {
    for (unsigned i = 0; i < unsigned(Count::count); ++i) out[i] = __atomic_exchange_n(&counts[i], 0, __ATOMIC_RELAXED);
  }
  void peek(uint64_t *out) const
  {
    for (unsigned i = 0; i < unsigned(Count::count); ++i) out[i] = __atomic_load_n(&counts[i], __ATOMIC_RELAXED);
  }

  // The copy thread, before it records the base that replaced it: the newest writer of the surface that was on the panel.
  void replaced(uint64_t wrote)
  {
    const uint64_t t = __atomic_load_n(&total, __ATOMIC_RELAXED);
    if (shownEntry != kNoEntry && t - shownEntry < kCapacity)
      __atomic_store_n(&slots[shownEntry & (kCapacity - 1)].wroteEnd, wrote, __ATOMIC_RELAXED);
    if (shownFence && wrote > shownFence) bump(Count::written);
    shownEntry = kNoEntry;
    shownFence = 0;
  }

  // The copy thread: one present into the ring. machNs: mach_absolute_time in ns once the call returned. Returns the entry's sequence.
  uint64_t record(const Present &p, const JobInfo &job, uint64_t machNs)
  {
    const uint64_t t = __atomic_load_n(&total, __ATOMIC_RELAXED);
    Entry &e = slots[t & (kCapacity - 1)];
    const uint32_t scanned = __atomic_load_n(&scannedBase, __ATOMIC_ACQUIRE);
    const uint32_t prevFrame = __atomic_load_n(&latchFrameAt, __ATOMIC_ACQUIRE);
    const bool withBase = p.kind == Kind::base || p.kind == Kind::both || p.kind == Kind::boot;
    e = Entry{};
    e.machNs = machNs;
    e.swapID = job.swapID;
    e.layers = job.layers;
    e.slotKinds = job.slotKinds;
    e.droppedNs = job.droppedNs;
    e.droppedID = job.droppedID;
    e.droppedBase = job.droppedBase;
    e.kind = uint8_t(p.kind);
    e.cursorOp = p.cursorOp;
    e.result = p.result;
    e.cursorResult = p.cursorResult;
    e.flushMask = p.flushMask;
    e.latchFrame = p.latchFrame;
    e.latchUs = p.latchUs;
    e.baseID = withBase ? p.baseID : 0;
    e.prevBaseID = scanned;
    e.cursorArmed = p.cursorArmed;
    const bool position = p.latched && (p.flushMask & kPianoDpuCursorPipeFlush) &&
                          (p.cursorOp & (kOpMove | kOpImage)) == kOpMove;
    e.cursorMerged = position && p.kind == Kind::both && (p.flushMask & ~kPianoDpuCursorPipeFlush);
    e.cursorHoldUs = position ? p.cursorHoldUs : 0;
    if (e.cursorMerged) bump(Count::cursorMerged);
    if (e.cursorHoldUs) {
      bump(Count::cursorHeld);
      bump(cursorHoldBucket(e.cursorHoldUs));
    }
    if (p.latched) e.flags |= kLatched;
    if (p.frameCovered) e.flags |= kFrameCovered;
    if (withBase && p.latched) {
      if (p.baseID != scanned) {
        e.flags |= kBaseChanged;
        if (haveLatch && frameAlive && p.latchFrame == prevFrame) e.flags |= kSameFrame;
      }
      if (haveLatch && p.latchFrame != prevFrame) frameAlive = 1;   // the copy thread's own, with haveLatch
      haveLatch = 1;
      __atomic_store_n(&latchFrameAt, p.latchFrame, __ATOMIC_RELEASE);
      __atomic_store_n(&scannedBase, p.baseID, __ATOMIC_RELEASE);
      const bool written = p.fence && p.wrote > p.fence;
      if (written) bump(Count::written);
      shownEntry = p.baseID ? t : kNoEntry;
      shownFence = written ? 0 : p.fence;   // counted once
    }
    e.fence = p.fence;
    e.wrote = p.wrote;
    if ((p.kind == Kind::cursorOnly || p.kind == Kind::hide) && p.latched && (p.flushMask & ~kPianoDpuCursorPipeFlush))
      e.flags |= kCursorMixer;
    // The layers two swaps with layer 0 brought: compared once per swap (its job may present more than once).
    if (job.swapID && (job.layers & 1) && (!haveSwap || job.swapID != lastSwapID)) {
      const uint16_t set = layerSet(job.slotKinds);
      if (haveSwap && set != lastLayerSet) e.flags |= kLayersChanged;
      lastLayerSet = set;
      lastSwapID = job.swapID;
      haveSwap = 1;
    }
    bump(Count::presents);
    switch (p.kind) {
      case Kind::base: bump(Count::base); break;
      case Kind::cursorOnly: bump(Count::cursorOnly); break;
      case Kind::both: bump(Count::both); break;
      case Kind::boot: bump(Count::boot); break;
      case Kind::hide: bump(Count::hide); break;
      case Kind::none: break;
    }
    if (!p.latched) bump(Count::refused);
    if (e.flags & kSameFrame) bump(Count::sameFrame);
    if (e.flags & kCursorMixer) bump(Count::cursorMixer);
    if (e.flags & kLayersChanged) bump(Count::layersChanged);
    if (job.swapID) __atomic_store_n(&lastSwapEntry, t, __ATOMIC_RELAXED);
    __atomic_store_n(&total, t + 1, __ATOMIC_RELEASE);
    return t;
  }

  // A swap's completion (the work loop for one that waited, the gated thread for one that completes at once): completionNs is the
  // same mach-absolute nanosecond clock as machNs. entry: the sequence of the job's last present (kNoEntry: none); its timestamp and
  // flags go there while it still is that swap's. True: a replaced surface was still scanned (ret_scanned).
  bool complete(const JobInfo &job, uint64_t entry, uint64_t completionNs)
  {
    const uint32_t scanned = __atomic_load_n(&scannedBase, __ATOMIC_ACQUIRE);
    uint8_t flags = 0;
    if (job.replacedID && job.replacedID == scanned) flags |= kRetScanned;
    if (job.ownID && job.ownID == scanned) flags |= kOwnScanned;
    bump(Count::completions);
    if (entry != kNoEntry && job.swapID) {
      const uint64_t t = __atomic_load_n(&total, __ATOMIC_ACQUIRE);
      Entry &e = slots[entry & (kCapacity - 1)];
      if (t > entry && t - entry < kCapacity && e.swapID == job.swapID) {
        __atomic_store_n(&e.completeNs, completionNs, __ATOMIC_RELEASE);
        if (flags) __atomic_fetch_or(&e.flags, flags, __ATOMIC_ACQ_REL);
      }
    }
    if (flags & kRetScanned) bump(Count::retScanned);
    return (flags & kRetScanned) != 0;
  }

  // A reader: the newest records (at most max) into out, oldest first, as they were at one read. A record is dropped when its slot
  // may have been reused while it was copied (sequence s is safe only while the writer has not started s + kCapacity): a full ring
  // yields kCapacity - 1. first: the sequence of out[0]. Returns the count.
  uint32_t snapshot(Entry *out, uint32_t max, uint64_t *first) const
  {
    *first = 0;
    if (!out) return 0;
    const uint64_t t1 = __atomic_load_n(&total, __ATOMIC_ACQUIRE);
    uint64_t n = t1 < kCapacity ? t1 : kCapacity;
    if (n > max) n = max;
    const uint64_t begin = t1 - n;
    for (uint64_t i = 0; i < n; ++i) {
      const Entry &e = slots[(begin + i) & (kCapacity - 1)];
      out[i] = e;
      out[i].completeNs = __atomic_load_n(&e.completeNs, __ATOMIC_ACQUIRE);
    }
    const uint64_t t2 = __atomic_load_n(&total, __ATOMIC_ACQUIRE);
    uint64_t safe = t2 >= kCapacity ? t2 - kCapacity + 1 : 0;   // the oldest sequence still intact
    if (safe > t1) safe = t1;
    const uint64_t drop = safe > begin ? safe - begin : 0;
    if (drop) memmove(out, out + drop, size_t(n - drop) * sizeof(Entry));
    *first = begin + drop;
    return uint32_t(n - drop);
  }
};

// The kinds of the four slots as four letters: - none, b base, c cursor, o other, v video, p a frame on a part of the panel (writes 5 bytes with the terminator).
constexpr char kKindLetters[8] = {'-', 'b', 'c', 'o', 'v', 'p', '?', '?'};
static inline void kindsText(uint16_t slotKinds, char *out)
{
  for (unsigned slot = 0; slot < 4; ++slot) out[slot] = kKindLetters[(slotKinds >> (3 * slot)) & 7];
  out[4] = 0;
}
static inline void opText(uint8_t op, char *out)
{
  unsigned n = 0;
  if (op & kOpShow) out[n++] = 's';
  if (op & kOpHide) out[n++] = 'h';
  if (op & kOpMove) out[n++] = 'm';
  if (op & kOpImage) out[n++] = 'i';
  if (!n) out[n++] = '-';
  out[n] = 0;
}
static inline void flagsText(uint8_t flags, char *out)
{
  unsigned n = 0;
  if (flags & kLatched) out[n++] = 'L';
  if (flags & kBaseChanged) out[n++] = 'B';
  if (flags & kSameFrame) out[n++] = 'F';
  if (flags & kCursorMixer) out[n++] = 'C';
  if (flags & kLayersChanged) out[n++] = 'Y';
  if (flags & kRetScanned) out[n++] = 'R';
  if (flags & kOwnScanned) out[n++] = 'O';
  if (!n) out[n++] = '-';
  out[n] = 0;
}

// The end of an entry's line, after its first used characters. Its own function: the kernel bounds a stack frame.
static __attribute__((noinline)) size_t formatDropped(char *out, size_t size, size_t used, const Entry &e)
{
  const size_t at = used < size ? used : size ? size - 1 : 0;
  const int n = snprintf(out + at, size - at, " dropped=%u drop_base=%08x drop_t=%llu.%06u\n", e.droppedID, e.droppedBase,
                         static_cast<unsigned long long>(e.droppedNs / 1000000ull), unsigned(e.droppedNs / 1000ull % 1000000ull));
  if (n < 0) return 0;
  used += size_t(n);
  if (used >= size && size >= 2) out[size - 2] = '\n';   // cut: still one line
  return used;
}

// One entry as one line, the columns in a fixed order. Writes at most size - 1 characters and the terminator; returns the length
// as snprintf would (a line that does not fit is cut and ends with a newline: a reader never sees two lines joined).
static inline size_t formatEntry(char *out, size_t size, uint64_t seq, const Entry &e)
{
  char kinds[5], op[5], flags[8];
  kindsText(e.slotKinds, kinds);
  opText(e.cursorOp, op);
  flagsText(e.flags, flags);
  const unsigned long long ms = e.machNs / 1000000ull, us = e.machNs / 1000ull % 1000000ull;
  const unsigned long long completeMs = e.completeNs / 1000000ull, completeUs = e.completeNs / 1000ull % 1000000ull;
  const int n = snprintf(out, size, "#%llu t=%llu.%06u complete=%llu.%06u swap=%u %s base=%08x prev=%08x flush=%08x frame=%u latch=%u "
                                "layers=%02x kinds=%s op=%s res=%s cur=%s covered=%u flags=%s arm=%u merged=%u hold_us=%u "
                                "fence=%llu wrote=%llu wrote_end=%llu",
                          static_cast<unsigned long long>(seq), ms, unsigned(us), completeMs, unsigned(completeUs), e.swapID,
                          kindName(Kind(e.kind)), e.baseID, e.prevBaseID, e.flushMask, e.latchFrame, e.latchUs, unsigned(e.layers), kinds,
                          op, pianoDpuFlipResultName(e.result),
                          e.cursorResult < unsigned(PianoDpuCursorResult::count) ? kPianoDpuCursorResults[e.cursorResult] : "-",
                          (e.flags & kFrameCovered) != 0, flags, e.cursorArmed, e.cursorMerged, e.cursorHoldUs,
                          static_cast<unsigned long long>(e.fence), static_cast<unsigned long long>(e.wrote),
                          static_cast<unsigned long long>(e.wroteEnd));
  if (n < 0) return 0;
  return formatDropped(out, size, size_t(n), e);
}

// The whole trace as text: the first line (where the ring is, the period's counters as they stand: the 10 s line resets them), then
// the entries oldest first (a snapshot copy: the caller formats with no lock held). Returns the length, as snprintf (bounded).
static __attribute__((noinline)) size_t formatAll(char *out, size_t size, const Entry *entries, uint32_t count, uint64_t first,
                                                  uint64_t total, uint64_t nowNs, const uint64_t *counts)
{
  if (!size) return 0;
  out[0] = 0;
  size_t used = 0;
  const unsigned long long ms = nowNs / 1000000ull, us = nowNs / 1000ull % 1000000ull;
  int n = snprintf(out + used, size - used, "flip trace: %u presents (first #%llu, %llu written), now %llu.%06u ms; this period: presents=%llu "
                                            "base=%llu cursor=%llu both=%llu boot=%llu hide=%llu not_shown=%llu completions=%llu; suspicious: "
                                            "ret_scanned=%llu same_frame=%llu cursor_mixer=%llu layers=%llu; cursor_merged=%llu "
                                            "cursor_held=%llu hold_us_lt250=%llu lt1000=%llu lt4000=%llu lt8000=%llu ge8000=%llu; written=%llu\n",
                   unsigned(count), static_cast<unsigned long long>(first), static_cast<unsigned long long>(total), ms, unsigned(us),
                   static_cast<unsigned long long>(counts[unsigned(Count::presents)]),
                   static_cast<unsigned long long>(counts[unsigned(Count::base)]),
                   static_cast<unsigned long long>(counts[unsigned(Count::cursorOnly)]),
                   static_cast<unsigned long long>(counts[unsigned(Count::both)]),
                   static_cast<unsigned long long>(counts[unsigned(Count::boot)]),
                   static_cast<unsigned long long>(counts[unsigned(Count::hide)]),
                   static_cast<unsigned long long>(counts[unsigned(Count::refused)]),
                   static_cast<unsigned long long>(counts[unsigned(Count::completions)]),
                   static_cast<unsigned long long>(counts[unsigned(Count::retScanned)]),
                   static_cast<unsigned long long>(counts[unsigned(Count::sameFrame)]),
                   static_cast<unsigned long long>(counts[unsigned(Count::cursorMixer)]),
                   static_cast<unsigned long long>(counts[unsigned(Count::layersChanged)]),
                   static_cast<unsigned long long>(counts[unsigned(Count::cursorMerged)]),
                   static_cast<unsigned long long>(counts[unsigned(Count::cursorHeld)]),
                   static_cast<unsigned long long>(counts[unsigned(Count::heldBelow250)]),
                   static_cast<unsigned long long>(counts[unsigned(Count::heldBelow1000)]),
                   static_cast<unsigned long long>(counts[unsigned(Count::heldBelow4000)]),
                   static_cast<unsigned long long>(counts[unsigned(Count::heldBelow8000)]),
                   static_cast<unsigned long long>(counts[unsigned(Count::heldAtLeast8000)]),
                   static_cast<unsigned long long>(counts[unsigned(Count::written)]));
  if (n < 0) return 0;
  used = size_t(n) < size ? size_t(n) : size;
  for (uint32_t i = 0; i < count && used < size; ++i) {
    n = int(formatEntry(out + used, size - used, first + i, entries[i]));
    if (n < 0) break;
    used += size_t(n) < size - used ? size_t(n) : size - used;
  }
  out[used < size ? used : size - 1] = 0;   // terminated whatever was cut
  return used < size ? used : size - 1;    // the terminator's index: the caller sends used + 1 bytes
}

}  // namespace fliptrace
}  // namespace gopcompose
