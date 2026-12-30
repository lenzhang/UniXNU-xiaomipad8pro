// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang. The same V3 bank, with independent backed session pages and invalid guards.
#pragma once
#include "VideoOps.h"
#include "VideoBuffers.h"
#include "VideoSmmu.h"
namespace pianovideo
{
namespace session
{
// First fit in 2 MiB blocks over two ranges: HIGH [kArenaBase, kIovaLimit), then LOW [kIovaLowBase, kIovaBase). HIGH is searched
// first, so one and two sessions place exactly where they did before the rung. A run may use consecutive blocks across an L1
// boundary inside its range (0xC0000000 in HIGH, 0x40000000 in LOW), never across the UC hole at kIovaBase.
// Only the exact reservation can be released, after its DMA fence.
class ArenaIova {
  uint16_t highRuns[kArenaIovaBytes / kArenaGranule] = {}, lowRuns[kLowIovaBytes / kArenaGranule] = {};
  uint16_t pixelRuns[kPixelIovaBytes / kArenaGranule] = {};
  uint32_t usedHigh = 0, usedLow = 0, usedPixel = 0;   // relaxed snapshots for the native state text
  unsigned tablePages = vsmmu::kMaxSessionTablePages;
  static uint32_t take(uint16_t *runs, unsigned count, uint32_t rangeBase, unsigned need)
  {
    unsigned start = 0, free = 0;
    for (unsigned i = 0; i < count;) {
      if (runs[i]) {
        i += runs[i];
        start = i;
        free = 0;
      } else {
        ++i;
        if (++free == need) {
          runs[start] = uint16_t(need);
          return rangeBase + start * kArenaGranule;
        }
      }
    }
    return 0;
  }
public:
  // The pages of the core's table (VideoBringup.h). LOW is searched only when they cover all of it: the high-only fallback
  // after a refused table allocation (PianoVideo.cpp dmaAlloc) never places a session there.
  void tables(unsigned pages) { tablePages = pages; }
  // Every run at once, for a core whose routes are proven gone (VideoBringup.h controlledStop). In place: the maps are
  // several KiB, too much for a kernel stack temporary.
  void clear()
  {
    for (auto &run : highRuns) run = 0;
    for (auto &run : lowRuns) run = 0;
    for (auto &run : pixelRuns) run = 0;
    __atomic_store_n(&usedHigh, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&usedLow, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&usedPixel, 0u, __ATOMIC_RELAXED);
  }
  uint32_t take(uint32_t bytes)
  {
    if (!arenaRange(kArenaBase, bytes)) return 0;   // whole blocks, and no larger than the larger range
    if (uint32_t base = take(highRuns, sizeof highRuns / sizeof *highRuns, kArenaBase, bytes / kArenaGranule)) {
      __atomic_fetch_add(&usedHigh, bytes, __ATOMIC_RELAXED);
      return base;
    }
    if (tablePages < vsmmu::kMaxSessionTablePages) return 0;
    const uint32_t base = take(lowRuns, sizeof lowRuns / sizeof *lowRuns, kIovaLowBase, bytes / kArenaGranule);
    if (base) __atomic_fetch_add(&usedLow, bytes, __ATOMIC_RELAXED);
    return base;
  }
  bool release(uint32_t base, uint32_t bytes, bool pixel = false)
  {
    if (pixel) {
      if (!pixelRange(base, bytes)) return false;
      auto &run = pixelRuns[(base - kPixelIovaBase) / kArenaGranule];
      if (run != bytes / kArenaGranule) return false;
      run = 0;
      __atomic_fetch_sub(&usedPixel, bytes, __ATOMIC_RELAXED);
      return true;
    }
    if (!arenaRange(base, bytes)) return false;
    const bool inHigh = base >= kIovaBase;
    uint16_t *runs = inHigh ? highRuns : lowRuns;
    auto &run = runs[(base - (inHigh ? kArenaBase : kIovaLowBase)) / kArenaGranule];
    if (run != bytes / kArenaGranule) return false;
    run = 0;
    __atomic_fetch_sub(inHigh ? &usedHigh : &usedLow, bytes, __ATOMIC_RELAXED);
    return true;
  }
  // E6: place a layout. One run first, exactly as before (every 4K layout, and an 8K one that fits a range and finds a hole). A
  // layout that is too large for one range, or found no hole, and is wider than 4096 is split into two runs: the non-pixel run is
  // taken first, then the pixel run, each HIGH then LOW and each inside ONE range. The first run is released if the second finds no
  // room (a half-placed layout holds nothing). Two runs need the whole table (LOW's pages): after a refused larger table
  // (tables() below the full count) a two-run layout is refused outright and nothing is placed.
  bool placeLayout(Layout &l)
  {
    if (!l.split) {
      const uint32_t bytes = l.arenaBytes();
      if (const uint32_t base = take(bytes)) {
        if (l.place(base)) return true;
        release(base, bytes);
        return false;
      }
      if (!l.splitRuns()) return false;
    }
    const uint32_t total = l.arenaBytes(), first = l.split, second = total - l.split;
    if (!total || (!l.pixelBank && tablePages < vsmmu::kMaxSessionTablePages)) return false;
    const uint32_t b1 = take(first);
    if (!b1) return false;
    const uint32_t b2 = l.pixelBank ?
      (pixelRange(kPixelIovaBase, second) ? take(pixelRuns, sizeof pixelRuns / sizeof *pixelRuns,
                                                kPixelIovaBase, second / kArenaGranule) : 0) :
      take(second);
    if (!b2) {
      release(b1, first);
      return false;
    }
    if (l.pixelBank) __atomic_fetch_add(&usedPixel, second, __ATOMIC_RELAXED);
    if (l.placeRuns(b1, b2)) return true;
    release(b1, first);
    release(b2, second, l.pixelBank);
    return false;
  }
  // Every run of a placed layout, after its DMA fence. False when any run was not the exact reservation.
  bool releaseLayout(const Layout &l)
  {
    bool ok = true;
    for (unsigned r = 0; r < l.runs(); ++r) ok = release(l.runBase(r), l.runBytes(r), r && l.pixelBank) && ok;
    return ok;
  }
  // The reserved MiB of a range, for the native state text.
  uint32_t usedMib(bool low) const { return __atomic_load_n(low ? &usedLow : &usedHigh, __ATOMIC_RELAXED) >> 20; }
  uint32_t pixelUsedMib() const { return __atomic_load_n(&usedPixel, __ATOMIC_RELAXED) >> 20; }
};

// Callers serialize these pointer transfers. Wiring, unwiring and hardware
// operations take place outside the cache lock.
constexpr unsigned kArenaDecayMs = 5000;
template <class Backing>
struct ArenaCache {
  Backing *idle = nullptr;
  uint64_t deadline = 0;
  bool pressured = false;
  Backing *detach()
  {
    auto *backing = idle;
    idle = nullptr;
    deadline = 0;
    return backing;
  }
  Backing *expire(uint64_t now)
  {
    return idle && now >= deadline ? detach() : nullptr;
  }
  Backing *pressure(uint32_t reasons, uint32_t level)
  {
    pressured = level != PIANO_VM_PRESSURE_NORMAL;
    return pressured || (reasons & PIANO_VM_PRESSURE_WIRED_SHORTAGE) ? detach() : nullptr;
  }
  bool park(Backing *backing, uint64_t until)
  {
    if (idle || pressured) return false;
    idle = backing;
    deadline = until;
    return true;
  }
};

// The park decision of KernelHw::arenaFree (REA-arena-reuse: on pad2 step-3 0 of 505 session arenas were reused). It is the
// kernel's decision in one place so a host test runs the very code the kext does; Env supplies the kernel's primitives:
//   bool hasLock()                     the cache lock exists
//   void lock() / void unlock()        the cache lock
//   uint64_t deadline()                now + kArenaDecayMs
//   bool hasTimer()                    the decay thread call exists (read under the lock)
//   void parked(Backing *, uint64_t deadline)   the backing is idle now: the ledger store and the timer arm
//   void emit(const char *line)        one finished line
// The pressure level is NOT read here: machdep.piano_vm_pressure_level is CTLFLAG_RD|CTLFLAG_LOCKED without CTLFLAG_KERN, so
// kernel_sysctlbyname refuses it with EPERM (xnu kern_newsysctl.c:1862). The pressure handler already latches it into
// cache.pressured under the cache lock, and ArenaCache::park refuses on `pressured` or a held `idle`.
// Returns true when the backing was parked (the caller then frees nothing). With no backing or decay false (the teardown path)
// nothing is noted; when decay was asked for and the backing is not parked, exactly one note names the values the gate saw
// (a flag of a step the gate never reached prints as 0).
template <class Env, class Cache, class Backing>
inline bool arenaPark(Env &env, Cache &cache, Backing *backing, bool decay)
{
  if (!backing || !decay) return false;
  const bool lockExists = env.hasLock();
  bool timer = false, idleHeld = false, pressured = false, parked = false;
  if (lockExists) {
    env.lock();
    const uint64_t deadline = env.deadline();
    timer = env.hasTimer();
    if (timer && cache.park(backing, deadline)) {
      env.parked(backing, deadline);
      parked = true;
    }
    idleHeld = cache.idle != nullptr && !parked;   // park refuses on idle held; a parked backing is not "held" evidence
    pressured = cache.pressured;
    env.unlock();
  }
  if (parked) return true;
  char line[160];
  snprintf(line, sizeof line, "session arena park refused: decay %u lock %u decay-call %u idle-held %u pressured %u",
           1u, lockExists ? 1u : 0u, timer ? 1u : 0u, idleHeld ? 1u : 0u, pressured ? 1u : 0u);
  env.emit(line);
  return false;
}

// M0: a session arena is kernel pages. It was an IOBufferMemoryDescriptor allocated at the page size (any larger alignment
// makes one physically contiguous: alignment > page_size sets kIOMemoryPhysicallyContiguous, then IOKernelAllocateWithPhysicalRestrict
// calls kmem_alloc_contig); it is the page-list backing now (PageArena below). Either way the arena is ordinary pages and the
// SMMU gives each its own 4 KiB leaf. The buffer guards and the 2 MiB IOVA rounding are unchanged: every buffer sits at a
// 16 KiB offset of a page-aligned base.
constexpr uint32_t kArenaAllocAlign = 4096;
static_assert(kArenaAllocAlign == 4096 && !(16384 % kArenaAllocAlign), "a page-sized allocation keeps every buffer on its pages");
// The physically contiguous runs of a page list, in page order: 1 for the contiguous arena XNU used to make, the page count
// when no two pages are adjacent. The session arena log line reports it (pa-runs).
// Each pass covers at most the arena's uint32_t byte count. Keep holes
// outside the cache operation, including holes between adopted regions.
template <class Visit>
inline unsigned paRuns(const uint64_t *pages, unsigned count, Visit visit)
{
  unsigned runs = 0;
  for (unsigned i = 0; i < count;) {
    const unsigned first = i++;
    while (i < count && pages[i] == pages[i - 1] + 4096) ++i;
    visit(pages[first], (i - first) * 4096u);
    ++runs;
  }
  return runs;
}
inline unsigned paRuns(const uint64_t *pages, unsigned count)
{
  return paRuns(pages, count, [](uint64_t, unsigned) {});
}

// ------------------------------------------------------------------------------------------------- an arena on physical pages
// Which buffers of a layout the CPU ever touches, and so the only ones that take kernel VA when the arena stands on physical
// pages (REA-arena-kernel-va §2): every Bitstream slot (the AU copy-in, the encoder's stream read-out) and every RAW slot of a
// session that copies its pictures out. A direct-output session writes no RAW; it reads slot 0 alone, and only when a picture
// had no destination, so that one is taken on request (PageArena::view). PERSIST is touched by the zero pass alone; the DPB and
// the scratch buffers belong to the firmware through the SMMU.
inline bool cpuTouched(uint32_t type, bool copyOut) { return type == Bitstream || (copyOut && type == Raw); }
// A view covers its buffer's capacity, rounded to whole pages as its kernel mapping is.
inline uint64_t viewLength(const Buffer &b) { return (uint64_t(b.capacity) + 4095) & ~4095ull; }
// The kernel bytes the views of a layout take when its session is attached.
inline uint64_t viewBytes(const Layout &layout, bool copyOut)
{
  uint64_t bytes = 0;
  for (unsigned i = 0; i < layout.used; ++i)
    if (cpuTouched(layout.buf[i].type, copyOut)) bytes += viewLength(layout.buf[i]);
  return bytes;
}

// One session arena on the page-list API: REA-arena-kernel-va §3 and REA-arena-kva-linkcheck §3, Linux iris's
// DMA_ATTR_NO_KERNEL_MAPPING for the firmware's own buffers (iris_buffer.c iris_create_internal_buffer). The arena is `count`
// zeroed wired pages and their PA list (arenaPages: the SMMU tables, paRuns and the direct retarget read it as before) behind
// one physical descriptor. It has no whole-arena kernel mapping: the only kernel VA it ever takes is a view per CPU-touched
// buffer. Api is what the kernel side provides (PianoVideo.cpp: vm_page_alloc_list, vm_page_wire, flush_dcache64,
// vm_page_free_unlocked, IOMemoryDescriptor::withOptions and createMappingInTask) and what a host double counts:
//   using Page, Map;
//   Page **handles(unsigned count)       the array that holds the pages once they are off the list (count entries); null when
//                                         refused. Taken BEFORE the grab, so a refusal holds no page
//   void freeHandles(Page **, unsigned count)   the array back
//   Page *pages(unsigned count)          count pages as a list, each zeroed by the allocator; null when refused. The kernel's
//                                         grab never sleeps (KMA_NOPAGEWAIT): a pool too small is a refusal, not a wait
//   static Page *next(Page *)            the successor of a page in the list (vmp_snext)
//   static void link(Page *tail, Page *head)   chain one grab's list behind another's last page (its vmp_snext)
//   void pause()                         one bounded wait for the pageout daemon to refill the free pool (the kernel: 5 ms)
//   void unlink(Page *)                  take a page off the list: its list link zeroed. XNU keeps the list link and the queue links
//                                         in ONE field (vm_page.h:287-289), and vm_page_wire / vm_page_free_unlocked assert the
//                                         queue links are zero (vm_page_queues_remove), so a page is unlinked before it is wired
//   void freeList(Page *)                free a list that is still linked and unwired (vm_page_free_list); a single page is a list
//   static uint64_t pa(Page *)           a page's physical address
//   void wire(Page *)                    the wiring is the arena's to do, page by page, on a page that is off the list
//   void zero(uint64_t pa)               zero one page through its physical alias
//   void orderPages(uint64_t *, unsigned) assign offsets once, before any views or translations
//   void clean(uint64_t pa, unsigned bytes) clean a contiguous run to the Point of Coherence
//   bool describe(uint64_t *pas, unsigned count)   the physical descriptor over the PA list, kept by reference
//   Map *map(uint64_t offset, uint64_t bytes)      the kernel view of [offset, offset + bytes) of the arena
//   static volatile uint8_t *address(Map *) / static void unmap(Map *) / void undescribe() / void free(Page *)
// The stage notes of a fresh backing (REA-arena-boot-hang §5 item 3). The r5u9y pad2 RAM boot stalled inside this path with its
// console silent from the dma line on, so no line could say which step had stopped; the console did flow up to there, so a line
// after each step leaves the stopped step's the last. One function, arenaStage, formats every line for the kext's console and
// for the host test alike; Notes is where the two differ:
//   static uint64_t nowUs()               the clock the durations read
//   static void emit(const char *line)    one finished line (the kernel: the driver's own log; a host double: its list)
//   static void pool(unsigned &free, unsigned &target, unsigned &reserved, unsigned &wired)
//                                          the free pool's counts, for the first line alone (arenaStagePool)
// `us` on a line is how long that line's step has run; a view's lines, that view. The notes move no step and add no lock or
// sleep, and their count is bounded: nineteen lines for a direct 4K session (one that copies its pictures out adds two a view),
// of which the wiring's are one in kStageStride pages.
constexpr unsigned kStageStride = 16384;
// The free pool macOS keeps is small: the pageout daemon refills it to vm_page_free_target (16000 pages, 62.5 MiB, on the
// pads) and leaves the rest of the reclaimable memory on its inactive and speculative queues. One grab for a whole arena
// (156 MiB for a 1080p VP9 session, 194 MiB for AVC) therefore meets a pool too small for it whenever the pad has run for a
// while: pad1 2026-12-20 00:22 (40 min uptime, 6.4 GiB on those queues a minute before) refused a 1080p VP9 arena at free
// 16527, and the session decoded in software (VP9) or failed (Safari AV1, which has no software path in VideoToolbox). Such a
// grab goes on in chunks the pool covers, each refused chunk followed by one pause of the Api while the daemon refills it (a
// grab under the target wakes it). Bounded: kGrabPauseBudget pauses in all (1.5 s in the kernel, the session-open thread
// holding the core-operation lock as it does through the grab), then the arena is refused as before, holding nothing.
constexpr unsigned kGrabChunkPages = 2048;   // 8 MiB, an eighth of the target
constexpr unsigned kGrabPauseBudget = 300;
struct NoStageNotes {
  static uint64_t nowUs() { return 0; }
  static void emit(const char *) {}
  static void pool(unsigned &free, unsigned &target, unsigned &reserved, unsigned &wired) { free = target = reserved = wired = 0; }
};
// The steps are REA-arena-boot-hang §2's: 0 the fresh backing begins, 1 its pages, 2 the wiring, 3 the clean, 5 the descriptor
// (4 is unused), 6 a view. `format` is the line after the step: at most
// two conversions, both %llu, filled from a and b. A line that has a duration ends in " us" and that duration, appended here
// from `us`; a line without one leaves it at kStageNoUs.
constexpr uint64_t kStageNoUs = ~0ull;
// One finished line: the step, the body and, unless it is kStageNoUs, the duration.
template <class Notes>
inline void arenaStageLine(unsigned step, const char *body, uint64_t us)
{
  char line[160];
  if (us == kStageNoUs) snprintf(line, sizeof line, "arena-stage: %u %s", unsigned(step), body);
  else snprintf(line, sizeof line, "arena-stage: %u %s us %llu", unsigned(step), body, (unsigned long long)us);
  Notes::emit(line);
}
template <class Notes>
__attribute__((format(printf, 2, 0))) inline void arenaStage(unsigned step, const char *format, uint64_t a, uint64_t b = 0, uint64_t us = kStageNoUs)
{
  char body[128];
  snprintf(body, sizeof body, format, (unsigned long long)a, (unsigned long long)b);
  arenaStageLine<Notes>(step, body, us);
}
// The first line, and the only one with a second formatter: it carries the free pool as the grab is about to meet it
// (REA-arena-alloc-list-stall Q3). The grab passes KMA_NOPAGEWAIT, so a pool with too little in it is taken in chunks with
// bounded pauses (kGrabChunkPages) instead of freezing the pad (PianoVideo.cpp KernelPageApi::pages); whether it had 684 MiB and the reserve at uptime 18 s was
// left open, and this line settles it on the next RAM boot. `pages` is what is asked for; Notes::pool gives the rest: free, the
// pages the grab takes from; target, the free count the entry would wait for; reserved, what is kept for VM-privileged threads;
// wired. The line has no duration.
template <class Notes>
inline void arenaStagePool(unsigned step, uint64_t pages)
{
  unsigned free = 0, target = 0, reserved = 0, wired = 0;
  Notes::pool(free, target, reserved, wired);
  char body[128];
  snprintf(body, sizeof body, "fresh begin pages %llu free %u target %u reserved %u wired %u",
           (unsigned long long)pages, free, target, reserved, wired);
  arenaStageLine<Notes>(step, body, kStageNoUs);
}
template <class Api, class Notes = NoStageNotes>
struct PageArena {
  using Page = typename Api::Page;
  using Map = typename Api::Map;
  struct View {
    uint32_t type = 0, index = ~0u;
    uint64_t off = 0, bytes = 0;
    Map *map = nullptr;
    volatile uint8_t *va = nullptr;
  };
  Api api;                      // the primitives, and what they hold (the descriptor and its ranges)
  Page **handles = nullptr;     // the arena's pages, `count` entries in list order, wired and off the list; null = nothing held
  uint64_t *pas = nullptr;      // the owner's PA list (the arena's arenaPages), in list order
  unsigned count = 0;           // pages
  bool described = false;       // the physical descriptor stands over pas[]
  View views[kViews] = {};
  unsigned viewCount = 0;       // views[0, viewCount), packed
  PageArena() = default;
  PageArena(const PageArena &) = delete;
  PageArena &operator=(const PageArena &) = delete;
  ~PageArena() { release(); }
  bool held() const { return handles != nullptr; }
  uint64_t mappedBytes() const
  {
    uint64_t bytes = 0;
    for (unsigned i = 0; i < viewCount; ++i) bytes += views[i].bytes;
    return bytes;
  }
  // The pages of a fresh arena when one grab found the pool short (kGrabChunkPages): one chain in the same shape as a single
  // grab's, still linked and unwired, so the wiring below is the same for both. Null, holding nothing, when the pauses ran out.
  Page *chunkedChain(unsigned &pauses)
  {
    Page *head = nullptr, *tail = nullptr;
    unsigned got = 0;
    while (got < count) {
      const unsigned want = count - got < kGrabChunkPages ? count - got : kGrabChunkPages;
      Page *chunk = api.pages(want);
      if (!chunk) {
        if (pauses == kGrabPauseBudget) {
          if (head) api.freeList(head);
          return nullptr;
        }
        api.pause();
        ++pauses;
        continue;
      }
      Page *last = chunk;
      for (Page *p = chunk; p; p = Api::next(p)) {
        last = p;
        ++got;
      }
      if (tail) Api::link(tail, chunk);
      else head = chunk;
      tail = last;
    }
    return head;
  }
  // Every attach of a session. A fresh arena takes its pages: allocated zeroed, taken off the list and wired one by one (the
  // list link is the queue link, REA-arena-pagelist-link-assert), published on the PA list and cleaned to the Point of
  // Coherence, then described. A parked one is zeroed and cleaned again through its pages, as the
  // whole-arena bzero was. Either way the SMMU finds no page that is not zeroed and clean. False, holding nothing, when the
  // pages or the descriptor were refused. Under frame logging a fresh backing ends each of its steps with a stage note (arenaStage); the first
  // of them, printed before the grab, also carries the free pool's counts (arenaStagePool).
  bool attach(uint64_t *pageList, uint32_t bytes)
  {
    if (!bytes || bytes % 4096) return false;
    if (held()) {
      if (pas != pageList || count != bytes / 4096) return false;
      for (unsigned i = 0; i < count; ++i) api.zero(pas[i]);
      paRuns(pas, count, [&](uint64_t pa, unsigned n) { api.clean(pa, n); });
      return true;
    }
    pas = pageList;
    count = bytes / 4096;
    if (frameLogging()) arenaStagePool<Notes>(0, count);
    uint64_t began = Notes::nowUs();
    handles = api.handles(count);   // before the grab: a refusal here holds no page
    if (!handles) {
      arenaStage<Notes>(1, "handles refused count %llu", count, 0, Notes::nowUs() - began);
      reset();
      return false;
    }
    for (unsigned i = 0; i < count; ++i) handles[i] = nullptr;
    Page *chain = api.pages(count);   // linked through vmp_snext: no page of it is wired while it is on the chain
    if (chain) {
      if (frameLogging()) arenaStage<Notes>(1, "pages allocated count %llu", count, 0, Notes::nowUs() - began);
    } else {
      unsigned pauses = 0;
      chain = chunkedChain(pauses);
      if (!chain || frameLogging()) arenaStage<Notes>(1, chain ? "pages allocated count %llu in chunks after %llu pauses" : "pages refused count %llu after %llu pauses",
                        count, pauses, Notes::nowUs() - began);
      if (!chain) {
        release();
        return false;
      }
    }
    began = Notes::nowUs();
    unsigned wired = 0;
    bool surplus = false;
    for (Page *p = chain, *next; p; p = next) {
      if (wired == count) {   // a list longer than the pages asked for names no arena: the rest is still linked and unwired
        api.freeList(p);
        surplus = true;
        break;
      }
      next = api.next(p);
      api.unlink(p);
      if (api.next(p)) {   // the read-back: the unlink did not take, so wiring would hit the queue-link assert. Checked before the
        api.freeList(p);   // first wire, and on every page after it. This page still heads the rest of the chain: free it whole
        arenaStage<Notes>(2, "unlink refused at %llu of %llu", wired, count, Notes::nowUs() - began);
        release();   // the pages wired before this one go through the handles
        return false;
      }
      handles[wired++] = p;
      api.wire(p);
      if (wired % kStageStride == 0 && frameLogging()) arenaStage<Notes>(2, "wired %llu of %llu", wired, count, Notes::nowUs() - began);
    }
    if (frameLogging()) arenaStage<Notes>(2, "wired done count %llu", wired, 0, Notes::nowUs() - began);
    began = Notes::nowUs();
    for (unsigned i = 0; i < wired; ++i) pas[i] = api.pa(handles[i]);
    api.orderPages(pas, wired);
    paRuns(pas, wired, [&](uint64_t pa, unsigned n) { api.clean(pa, n); });
    if (frameLogging()) arenaStage<Notes>(3, "cleaned count %llu", wired, 0, Notes::nowUs() - began);
    began = Notes::nowUs();
    described = !surplus && wired == count && api.describe(pas, count);
    if (!described || frameLogging()) arenaStage<Notes>(5, described ? "described count %llu" : "describe refused count %llu", count, 0, Notes::nowUs() - began);
    if (!described) release();
    return described;
  }
  // The kernel view of one CPU-touched buffer, taken when first asked for and kept with the arena. Null for any other buffer
  // (nothing else is ever mapped), and when the kernel map has no room for it. A parked arena's next session may have placed
  // this slot elsewhere: such a view is dropped and taken again. Under frame logging every mapping prints a stage note before it and one
  // after: done, or refused.
  volatile uint8_t *view(const Buffer &b)
  {
    if (!held() || !b.capacity || b.surfaceOnly || !cpuTouched(b.type, true) ||
        (b.off & 4095) || b.off + viewLength(b) > uint64_t(count) * 4096) return nullptr;
    for (unsigned i = 0; i < viewCount; ++i) {
      if (views[i].type != b.type || views[i].index != b.index) continue;
      if (views[i].off == b.off && views[i].bytes == viewLength(b)) return views[i].va;
      drop(i);
      break;
    }
    if (viewCount == kViews) return nullptr;
    const unsigned index = viewCount;
    const uint64_t pages = viewLength(b) / 4096;
    if (frameLogging()) arenaStage<Notes>(6, "view %llu begin pages %llu", index, pages);
    const uint64_t began = Notes::nowUs();
    Map *map = api.map(b.off, viewLength(b));
    if (!map) {
      arenaStage<Notes>(6, "view %llu refused pages %llu", index, pages, Notes::nowUs() - began);
      return nullptr;
    }
    View &v = views[viewCount++];
    v.type = b.type;
    v.index = b.index;
    v.off = b.off;
    v.bytes = viewLength(b);
    v.map = map;
    v.va = api.address(map);
    if (!v.va) {
      drop(viewCount - 1);
      arenaStage<Notes>(6, "view %llu refused pages %llu", index, pages, Notes::nowUs() - began);
      return nullptr;
    }
    if (frameLogging()) arenaStage<Notes>(6, "view %llu done pages %llu", index, pages, Notes::nowUs() - began);
    return v.va;
  }
  void dropView(uint32_t type, unsigned index)
  {
    for (unsigned i = 0; i < viewCount; ++i)
      if (views[i].type == type && views[i].index == index) {
        drop(i);
        return;
      }
  }
  void dropViews()
  {
    while (viewCount) drop(viewCount - 1);
  }
  // Make the views exactly the CPU-touched buffers of a layout: one this session never touches goes (a parked arena's previous
  // session may have copied out where this one writes in place), a missing one is mapped. False when the kernel map refused
  // one; the views taken until then stay for the release.
  bool takeViews(const Layout &layout, bool copyOut)
  {
    if (!held()) return false;
    for (unsigned i = viewCount; i;) {
      --i;
      const Buffer *b = layout.find(views[i].type, views[i].index);
      if (!b || !cpuTouched(b->type, copyOut) || views[i].off != b->off || views[i].bytes != viewLength(*b)) drop(i);
    }
    for (unsigned n = 0; n < layout.used; ++n)
      if (cpuTouched(layout.buf[n].type, copyOut) && !view(layout.buf[n])) return false;
    return true;
  }
  // The arena gone: its views first (a page still mapped must never be freed), then the descriptor, then every page from the
  // handles (each is off the list and wired: vm_page_free_unlocked unwires and frees it), then the array. The arena reads
  // empty afterwards, and nothing is held.
  void release()
  {
    dropViews();
    if (described) {
      api.undescribe();
      described = false;
    }
    if (handles) {
      for (unsigned i = 0; i < count; ++i)
        if (handles[i]) api.free(handles[i]);
      api.freeHandles(handles, count);
    }
    reset();
  }
private:
  void drop(unsigned i)
  {
    api.unmap(views[i].map);
    views[i] = views[--viewCount];
  }
  void reset()
  {
    handles = nullptr;
    pas = nullptr;
    count = 0;
    described = false;
  }
};

// The arena's table: its L3 pages are allocated and both L1 entries of its range (HIGH: 2 and 3, LOW: 0 and 1) link their
// L2 tables, so a session may cross the L1 boundary inside its range. The page count is what decides: today's table
// (kHighOnlyTablePages) takes HIGH arenas only.
inline bool arenaTables(const vsmmu::Tables &t, uint32_t base, uint32_t bytes)
{
  const unsigned needed = t.pixel ? (pixelRange(base, bytes) ? vsmmu::kPixelTablePages : 0) :
                                  vsmmu::sessionTablePages(bytes, base);
  if (!needed || t.pageCount < needed || !vsmmu::validTableStorage(t)) return false;
  const unsigned firstL1 = base >> 30, lastL1 = (base + bytes - 1) >> 30;
  for (unsigned i = firstL1; i <= lastL1; ++i)
    if (t.cpu[i] != vsmmu::tableDesc(t.pa + t.l2(i << 30) * 4096)) return false;
  return true;
}

inline uint64_t &arenaLink(vsmmu::Tables &t, uint32_t iova)
{
  return t.cpu[t.l2(iova) * 512 + ((iova >> 21) & 511u)];
}

// Every run's own tables (E6). retargetRaw needs only the run of its RAW slot.
inline bool layoutTables(const vsmmu::Tables &t, const Layout &layout, const vsmmu::Tables *pixel = nullptr)
{
  if (!layout.arenaBytes() || t.pixel || (layout.pixelBank && (!layout.split || !pixel || !pixel->pixel))) return false;
  for (unsigned r = 0; r < layout.runs(); ++r)
    if (!arenaTables(r && layout.pixelBank ? *pixel : t, layout.runBase(r), layout.runBytes(r))) return false;
  return true;
}

// Why buildArena refused (diagnostic only: what is accepted or refused does not depend on it). Field use per reason:
//   Layout    index 0, pa 0: the tables do not hold the layout, no page list, or no buffer
//   Slots     index = layout.used (more buffers than kSlots), pa 0
//   Placement index = buffer, pa 0: no capacity, wrong run base/offset, offset not 16 KiB aligned, or inside the previous guard
//   Guard     index = buffer, pa 0: the buffer and its guard end past the layout
//   RunCross  index = buffer, pa 0: the buffer and its guard cross a run boundary
//   Unmanaged index = page index in the arena, pa = that page's PA (not a managed DRAM page)
//   Walk      index = page index in the arena, pa = the IOVA (not a PA) whose walk did not read back the page
struct ArenaMapFail {
  enum Reason : unsigned { None, Layout, Slots, Placement, Guard, RunCross, Unmanaged, Walk };
  Reason reason = None;
  unsigned index = 0;
  uint64_t pa = 0;
  static const char *name(Reason r)
  {
    switch (r) {
      case Layout: return "layout";
      case Slots: return "slots";
      case Placement: return "placement";
      case Guard: return "guard";
      case RunCross: return "run-cross";
      case Unmanaged: return "unmanaged";
      case Walk: return "walk";
      default: return "none";
    }
  }
};

// Map a placed layout: page i of the backing is leaf i of its run (layout offset order), so each run links its own L2 entries to
// its own logical L3 pages and a RAW slot stays one contiguous leaf range. A layout with one run is exactly today's mapping.
inline bool buildArena(vsmmu::Tables &t, const Layout &layout, const uint64_t *pages, unsigned *mappedPages = nullptr,
                       ArenaMapFail *why = nullptr, vsmmu::Tables *pixel = nullptr)
{
  const auto refuse = [why](ArenaMapFail::Reason r, unsigned index = 0, uint64_t pa = 0) {
    if (why) *why = ArenaMapFail{r, index, pa};
    return false;
  };
  if (why) *why = ArenaMapFail{};
  const uint32_t arenaBytes = layout.arenaBytes();
  if (!layoutTables(t, layout, pixel) || !pages || !layout.used) return refuse(ArenaMapFail::Layout);
  if (layout.used > kSlots) return refuse(ArenaMapFail::Slots, layout.used);
  const unsigned arenaPages = arenaBytes / 4096;
  unsigned mapped = 0;
  uint64_t guardEnd = 0;
  for (unsigned n = 0; n < layout.used; ++n) {
    const auto &b = layout.buf[n];
    const unsigned r = layout.runOf(b.off);
    if (!b.capacity || b.base != layout.runBase(r) || b.runOff != (r ? layout.split : 0) || (b.off & 16383) || b.off < guardEnd)
      return refuse(ArenaMapFail::Placement, n);
    if (layout.pixelBank && (b.pixelData() != (r != 0))) return refuse(ArenaMapFail::Placement, n);
    guardEnd = b.off + ((uint64_t(b.capacity) + 16383) & ~16383ull) + 16384;
    if (guardEnd > layout.bytes) return refuse(ArenaMapFail::Guard, n);
    if (layout.runOf(uint32_t(guardEnd - 1)) != r) return refuse(ArenaMapFail::RunCross, n);   // a buffer and its guard stay inside one run
    if (b.surfaceOnly) {
      if (!layout.surfaceStart || b.off < layout.surfaceStart || b.type != Raw || !b.index)
        return refuse(ArenaMapFail::Placement, n);
      continue;
    }
    if (guardEnd > layout.backedBytes()) return refuse(ArenaMapFail::Guard, n);
    const unsigned count = (b.capacity + 4095) / 4096;
    for (unsigned i = 0; i < count; ++i)
      if (!arenaPagePa(pages[b.off / 4096 + i])) return refuse(ArenaMapFail::Unmanaged, b.off / 4096 + i, pages[b.off / 4096 + i]);
    mapped += count;
  }
  for (unsigned r = 0; r < layout.runs(); ++r) {
    auto &bank = r && layout.pixelBank ? *pixel : t;
    const unsigned first = bank.leaf(layout.runBase(r)), count = layout.runBytes(r) / 4096;
    for (unsigned i = 0; i < count; ++i) bank.cpu[first + i] = 0;
  }
  for (unsigned n = 0; n < layout.used; ++n) {
    const auto &b = layout.buf[n];
    if (b.surfaceOnly) continue;
    auto &bank = layout.pixelBank && b.runOff ? *pixel : t;
    const unsigned leaf = bank.leaf(b.iova()), start = b.off / 4096, count = (b.capacity + 4095) / 4096;
    for (unsigned i = 0; i < count; ++i) bank.cpu[leaf + i] = vsmmu::pageDesc(pages[start + i]);
  }
  for (unsigned r = 0; r < layout.runs(); ++r) {
    auto &bank = r && layout.pixelBank ? *pixel : t;
    for (uint32_t off = 0; off < layout.runBytes(r); off += kArenaGranule)
      arenaLink(bank, layout.runBase(r) + off) = vsmmu::tableDesc(bank.pa + uint64_t(bank.leaf(layout.runBase(r) + off)) * 8);
  }
  for (unsigned i = 0; i < arenaPages; ++i) {
    const uint32_t iova = layout.iovaAt(i * 4096);
    const auto &bank = layout.pixelBank && layout.runOf(i * 4096) ? *pixel : t;
    const uint64_t want = i * 4096 < layout.backedBytes() && bank.cpu[bank.leaf(iova)] ? pages[i] : 0;
    if (vsmmu::walk(bank, iova) != want)
      return refuse(ArenaMapFail::Walk, i, iova);
  }
  if (mappedPages) *mappedPages = mapped;
  return true;
}

// buildArena/unmapLayout change only these L3 entries and their L2 links.
// L3 pages are contiguous within a run. L2 pages need not be adjacent
// across a GiB boundary (notably HIGH), so split the links there.
template <class Hw>
void cleanArenaTables(Hw &hw, vsmmu::Tables &t, uint32_t base, uint32_t bytes)
{
  hw.cleanToPoc(t.cpu + t.leaf(base), uint64_t(bytes / 4096) * sizeof(uint64_t));
  for (unsigned left = bytes / kArenaGranule; left;) {
    const unsigned room = 512 - ((base >> 21) & 511);
    const unsigned n = left < room ? left : room;
    hw.cleanToPoc(&arenaLink(t, base), n * sizeof(uint64_t));
    base += n * kArenaGranule;
    left -= n;
  }
}

inline bool unmapArena(vsmmu::Tables &t, uint32_t base, uint32_t bytes)
{
  if (!arenaTables(t, base, bytes)) return false;
  for (uint32_t off = 0; off < bytes; off += kArenaGranule)
    arenaLink(t, base + off) = 0;
  const unsigned first = t.leaf(base);
  for (unsigned i = 0; i < bytes / 4096; ++i)
    t.cpu[first + i] = 0;
  return true;
}
// Unmap every run of a layout; nothing is written unless all of its runs' tables are present.
inline bool unmapLayout(vsmmu::Tables &t, const Layout &layout, vsmmu::Tables *pixel = nullptr)
{
  if (!layoutTables(t, layout, pixel)) return false;
  for (unsigned r = 0; r < layout.runs(); ++r)
    if (!unmapArena(r && layout.pixelBank ? *pixel : t, layout.runBase(r), layout.runBytes(r))) return false;
  return true;
}
} // namespace session
} // namespace pianovideo
