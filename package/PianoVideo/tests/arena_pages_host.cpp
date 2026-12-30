// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// A session arena on physical pages (VideoArena.h PageArena): the pages, their PA list and the descriptor take no whole-arena
// kernel mapping; kernel VA goes to the CPU-touched buffers alone; every page is zeroed and clean before the SMMU reaches it;
// the views are gone before any page is freed, and not one page leaks over a hundred open/close cycles; 4K and 8K layouts
// place exactly as before. The kernel's primitives are a counting double (below), so every rule is asserted on its ledger.
// The decoder reaches an arena through its buffers' views alone (VideoSession.h SessionArena::cpu): the scripted V4 and AV1
// streaming transactions run over per-buffer views, ask for Bitstream and RAW slots only, and fail closed without one.
// (e) names each step of a fresh backing as it finishes it, from the one function the kext's console runs (arenaStage): the
// lines, whole and in order, for a 4K session, a parked backing and every refusal (tests/arena_stage_notes_mutate.py deletes
// each note in turn). The grab never sleeps (REA-arena-alloc-list-stall): every grab is made with KMA_ZERO | KMA_NOPAGEWAIT,
// a free pool too small for the whole arena is taken in chunks with bounded pauses for the pageout daemon (VideoArena.h
// kGrabChunkPages, the pads' steady state) and refused, holding nothing, when the pauses run out (the r5u9y pad2 state, which
// waited before); the first line carries the pool's four counts, so the next RAM boot shows what the grab met.
// The page list's link and the queue links are one field in XNU (REA-arena-pagelist-link-assert): see unlinking() below.
// c++ -std=c++20 -O1 -Wall -Wextra -Werror -I .. -I ../vt -I ../../include arena_pages_host.cpp -o /tmp/arena_pages_host && /tmp/arena_pages_host
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>
#include "VideoArena.h"
#include "VideoEncode.h"
#include "RamModel.h"

using namespace pianovideo;
using namespace pianovideo::session;

unsigned checks;
#define CHECK(x) do { if (!(x)) { std::printf("FAIL line %d: %s\n", __LINE__, #x); std::exit(1); } ++checks; } while (0)
#include "SessionPeer.h"   // the scripted decoder firmware; it fails through this file's CHECK


namespace {
constexpr uint64_t kMiB = 1024 * 1024;
constexpr uint64_t kWindow = testram::kWindowStretch;   // a hole-free stretch of the model's window: every page of it managed

// The kernel's page-list API as a counting double. A page is a node of the allocator's list (scattered, no two adjacent: the
// free list after some uptime); a view is a kernel mapping of part of an arena. Every arena of a case shares one ledger, so
// its counters run across all of the case's open and close cycles, and the kernel map's room is the ledger's to set. The
// double refuses what it is told to, and fails the case when one of the kernel's own rules is broken: a page freed while a
// view or the descriptor still names it, or while the SMMU still reaches it, or mapped for DMA before it is zeroed and clean.
// The flag word of a grab is the kernel entry's: the ledger keeps the word of every grab, and the free pool is the ledger's to
// size (freePages), so a grab the pool cannot cover runs it dry.
constexpr unsigned int kZero = 0x80, kNoPageWait = 0x2;   // KMA_ZERO, KMA_NOPAGEWAIT: the kext's kPageListZero, kPageListNoPageWait
constexpr unsigned int kGrabFlags = kZero | kNoPageWait;
// Every grab one refused attach makes: the whole arena once, then one chunk after each of its kGrabPauseBudget pauses and one
// before the first (VideoArena.h chunkedChain).
constexpr unsigned kEveryGrab = 2 + kGrabPauseBudget;
static_assert(kGrabFlags == 0x82);
// XNU's struct vm_page starts with ONE union (vm_page.h:287-289): vmp_pageq, the queue links, and vmp_snext, the link of a page
// list from vm_page_alloc_list, are the same storage. The double has that one field, `link`: next() reads it, and the fake wire
// and free fail the case when it is not zero, exactly like vm_page_queues_remove's MACH_ASSERT (vm_resident.c:10589 / :10616).
struct PageNode {
  uint64_t pa = 0;
  PageNode *link = nullptr;   // vmp_snext == vmp_pageq
  bool allocated = false, wired = false, zeroed = false, cleaned = false, freed = false, described = false, dma = false;
  uint64_t zeroedAt = 0, wiredAt = 0, cleanedAt = 0;
};
struct ViewModel {
  uint64_t off = 0, bytes = 0;
  bool live = false, null = false;   // null: the kernel map hands back a mapping that has no address
};
struct Ledger {
  uint64_t clock = 1, nextPa = kWindow, room = ~0ull;   // room: the free bytes of the kernel's shared data range
  uint64_t liveBytes = 0, peakBytes = 0;
  unsigned live = 0, allocated = 0, freed = 0, wired = 0, zeroed = 0, cleaned = 0;
  unsigned requests = 0, mapped = 0, unmapped = 0, described = 0, undescribed = 0, refused = 0;
  unsigned refusePages = 0, refuseDescribe = 0, refuseViews = 0, extraPages = 0;   // extraPages: a list longer than asked for
  unsigned refuseHandles = 0;   // the next handle arrays refused
  unsigned handleArrays = 0, handleFrees = 0, listFreed = 0;   // arrays given and returned; pages freed through the list primitive
  unsigned listFrees = 0;   // calls of the list-free primitive
  unsigned nullViews = 0;   // the next views mapped, each without an address
  unsigned freePages = ~0u;   // pages in the free pool: a grab for more than this runs it dry
  unsigned refill = 0;   // pages the pageout daemon returns to the pool during one pause of the arena's
  unsigned pauses = 0;   // the arena's pauses
  std::vector<unsigned> flags;   // the flag word of every grab
  std::vector<std::unique_ptr<PageNode>> pageStore;
  std::vector<std::unique_ptr<ViewModel>> viewStore;
  uint64_t tick() { return clock++; }
};
struct Api {
  using Page = PageNode;
  using Map = ViewModel;
  Ledger *g = nullptr;
  uint64_t basePa = 0;
  std::vector<Page *> order;   // page i of the arena, as the PA list numbers them: every grab of one attach, in chain order
  std::unordered_map<uint64_t, unsigned> byPa;   // a page's PA -> its index in order
  std::vector<ViewModel *> liveViews;
  bool described = false;
  unsigned flags = kGrabFlags;   // the word this double's grab hands the entry
  unsigned breakUnlinkAt = ~0u;   // the unlink call (counted from 0 in each attach) that does not take: the link stays set
  unsigned unlinks = 0;
  unsigned handleCount = 0;   // the size of the array handed out last
  Page **handles(unsigned count)
  {
    if (g->refuseHandles) {
      --g->refuseHandles;
      return nullptr;
    }
    ++g->handleArrays;
    unlinks = 0;
    order.clear();   // a fresh arena's grabs begin
    byPa.clear();
    handleCount = count;
    return new Page *[count];
  }
  void freeHandles(Page **h, unsigned count)
  {
    CHECK(h && count == handleCount);
    delete[] h;
    ++g->handleFrees;
  }
  // The kernel's own consumers pop a page off the list before they wire it (_vm_page_list_pop zeroes vmp_snext).
  void unlink(Page *p)
  {
    if (unlinks++ != breakUnlinkAt) p->link = nullptr;
  }
  // vm_page_free_list on a still-linked, unwired list: each page is popped and its link zeroed, then it is freed.
  void freeList(Page *list)
  {
    ++g->listFrees;
    for (Page *p = list, *next; p; p = next) {
      next = p->link;
      p->link = nullptr;
      CHECK(p->allocated && !p->freed && !p->wired && !p->described && !p->dma);
      p->freed = true;
      ++g->freed;
      ++g->listFreed;
    }
  }
  Page *pages(unsigned count)
  {
    g->flags.push_back(flags);
    if (g->refusePages) {
      --g->refusePages;
      return nullptr;
    }
    if (count > g->freePages) {
      // The pool runs dry under the grab. With KMA_NOPAGEWAIT the entry fails the call at once and hands back what it took.
      // Without it a thread that is not VM-privileged sleeps in VM_PAGE_WAIT, no timeout, holding every page so far: the r5u9y
      // pad2 freeze. The double has no such sleep, so that word ends the case here.
      CHECK(flags & kNoPageWait);
      return nullptr;
    }
    if (g->freePages != ~0u) g->freePages -= count;
    basePa = g->nextPa;
    count += g->extraPages;
    Page *list = nullptr;
    for (unsigned i = 0; i < count; ++i) {
      auto page = std::make_unique<Page>();
      page->pa = basePa + 8192ull * i;
      page->allocated = true;
      page->zeroed = true;   // KMA_ZERO: the allocator zeroes every page it hands out
      page->zeroedAt = g->tick();
      page->link = list;   // the kernel prepends each page it grabs: the head is the last one
      list = page.get();
      g->pageStore.push_back(std::move(page));
      ++g->allocated;
    }
    for (Page *p = list; p; p = p->link) {
      byPa.emplace(p->pa, unsigned(order.size()));
      order.push_back(p);
    }
    g->nextPa += 8192ull * count;
    return list;
  }
  static Page *next(Page *p) { return p->link; }
  // The chunked grab's join: only ever the last page of one grab's list, to the head of the next.
  static void link(Page *tail, Page *head)
  {
    CHECK(tail && head && tail->link == nullptr && !tail->wired && !head->wired);
    tail->link = head;
  }
  void pause()
  {
    ++g->pauses;
    if (g->freePages != ~0u) g->freePages += g->refill;
  }
  unsigned indexOf(uint64_t address) const
  {
    const auto it = byPa.find(address);
    CHECK(it != byPa.end());
    return it->second;
  }
  static uint64_t pa(Page *p) { return p->pa; }
  Page &at(uint64_t address) { return *order[indexOf(address)]; }   // the page of that PA
  void wire(Page *p)
  {
    CHECK(p->allocated && !p->wired && !p->freed);
    CHECK(p->link == nullptr);   // vm_page_wire -> vm_page_queues_remove: vmp_pageq.next == 0 && .prev == 0
    p->wired = true;
    p->wiredAt = g->tick();
    ++g->wired;
  }
  void zero(uint64_t address)
  {
    Page &p = at(address);
    CHECK(p.allocated && !p.freed);
    p.zeroed = true;
    p.zeroedAt = g->tick();
    ++g->zeroed;
  }
  void orderPages(uint64_t *, unsigned) {}   // scattered in list order
  void clean(uint64_t address, unsigned bytes)
  {
    CHECK(bytes == 4096);   // every other physical page belongs to somebody else
    Page &p = at(address);
    CHECK(p.allocated && p.wired && !p.freed);
    p.cleaned = true;
    p.cleanedAt = g->tick();
    ++g->cleaned;
  }
  bool describe(uint64_t *, unsigned count)
  {
    if (g->refuseDescribe) {
      --g->refuseDescribe;
      return false;
    }
    described = true;
    for (unsigned i = 0; i < count; ++i) order[i]->described = true;
    ++g->described;
    return true;
  }
  ViewModel *map(uint64_t off, uint64_t bytes)
  {
    ++g->requests;
    if (g->refuseViews) {
      --g->refuseViews;
      ++g->refused;
      return nullptr;
    }
    if (bytes > g->room - g->liveBytes) {   // the shared data range has no room for it
      ++g->refused;
      return nullptr;
    }
    auto view = std::make_unique<ViewModel>();
    view->off = off;
    view->bytes = bytes;
    view->live = true;
    if (g->nullViews) {
      --g->nullViews;
      view->null = true;
    }
    ViewModel *v = view.get();
    g->viewStore.push_back(std::move(view));
    liveViews.push_back(v);
    g->liveBytes += bytes;
    if (g->liveBytes > g->peakBytes) g->peakBytes = g->liveBytes;
    ++g->live;
    ++g->mapped;
    return v;
  }
  static volatile uint8_t *address(ViewModel *v) { return v->null ? nullptr : reinterpret_cast<volatile uint8_t *>(uintptr_t(v)); }
  void unmap(ViewModel *v)
  {
    CHECK(v->live);
    v->live = false;
    liveViews.erase(std::find(liveViews.begin(), liveViews.end(), v));
    g->liveBytes -= v->bytes;
    --g->live;
    ++g->unmapped;
  }
  void undescribe()
  {
    CHECK(described);
    described = false;
    ++g->undescribed;
    for (Page *p : order) {
      CHECK(p->described);
      p->described = false;
    }
  }
  void free(Page *p)
  {
    CHECK(p->allocated && !p->freed && p->wired && !p->described && !p->dma);
    CHECK(p->link == nullptr);   // vm_page_free_prepare_queues -> vm_page_queues_remove asserts the same on a wired page
    const unsigned index = indexOf(p->pa);
    for (const ViewModel *v : liveViews) CHECK(!(index * 4096 < v->off + v->bytes && v->off < (index + 1) * 4096));
    p->freed = true;
    ++g->freed;
  }
  // The SMMU map (VideoBringup.h mapArena) as the case drives it: no page is named before it is zeroed and clean, the
  // allocator's zero before the clean.
  void dmaMap()
  {
    for (Page *p : order) {
      CHECK(p->allocated && !p->freed && p->wired && p->zeroed && p->cleaned && p->zeroedAt < p->cleanedAt);
      p->dma = true;
    }
  }
  void dmaUnmap()
  {
    for (Page *p : order) {
      CHECK(p->dma);
      p->dma = false;
    }
  }
};
// The view is exactly one buffer's extent of the layout, a CPU-touched one.
bool covers(const Layout &l, const ViewModel &v)
{
  for (unsigned i = 0; i < l.used; ++i) {
    const Buffer &b = l.buf[i];
    if (cpuTouched(b.type, true) && b.off == v.off && viewLength(b) == v.bytes) return true;
  }
  return false;
}
// Nothing is held any more, and every pair of the ledger's counters is balanced. Every grab of the ledger's carried the flag
// word that cannot sleep, KMA_ZERO | KMA_NOPAGEWAIT (the kext's KernelPageApi::pages; stageNotes pins its lines by text).
void settled(const Ledger &g)
{
  CHECK(!g.live && !g.liveBytes);
  CHECK(g.allocated == g.freed && g.allocated == g.wired + g.listFreed);   // a page is freed wired, or off the list unwired
  CHECK(g.handleArrays == g.handleFrees);   // every handle array given came back
  CHECK(g.mapped == g.unmapped && g.requests == g.mapped + g.refused);   // no request was left unanswered
  CHECK(g.described == g.undescribed);
  CHECK(!g.flags.empty());
  for (unsigned word : g.flags) CHECK(word == kGrabFlags);
}

// (a) A session arena takes kernel VA for its CPU-touched buffers alone. The aerial's layout: 4K HEVC Main10, Ncap 16, 736 MiB.
void accounting()
{
  const uint64_t pages[] = {0x1000, 0x2000, 0x3000, 0x6000, 0x8000, 0x9000};
  unsigned visited = 0;
  CHECK(paRuns(pages, 6, [&](uint64_t pa, unsigned bytes) {
    CHECK(pa == pages[visited]);
    CHECK(bytes == (visited == 0 ? 12288u : visited == 3 ? 4096u : 8192u));
    visited += bytes / 4096;
  }) == 3 && visited == 6);
  Ledger g;
  Layout l;
  CHECK(l.initHevc(3840, 2176, 10) && l.arenaBytes() == 736 * kMiB && l.maxN() == 16 && l.rawCount == 4 && l.used == 31);
  std::vector<uint64_t> pas(l.arenaBytes() / 4096);
  PageArena<Api> arena;
  arena.api.g = &g;
  CHECK(arena.attach(pas.data(), l.arenaBytes()) && arena.held() && arena.count == 188416);
  CHECK(!arena.viewCount && !arena.mappedBytes() && !g.requests);   // the pages, their list and the descriptor: no kernel VA
  for (unsigned i = 0; i < arena.count; ++i) CHECK(pas[i] == arena.api.basePa + 8192ull * (arena.count - 1 - i));   // list order
  // A direct-output session: both Bitstream slots (16 MiB of the shared range) and nothing else.
  CHECK(arena.takeViews(l, false) && arena.viewCount == 2 && arena.mappedBytes() == 2 * kStreamInputBytes && arena.mappedBytes() == viewBytes(l, false));
  CHECK(g.requests == 2 && g.liveBytes == 2 * kStreamInputBytes && g.peakBytes == 2 * kStreamInputBytes);
  for (const auto &v : g.viewStore) CHECK(covers(l, *v));
  for (uint32_t type : {Persist, Dpb, Bin, Comv, NonComv, Line, Partial})
    if (const Buffer *b = l.find(type, 0)) CHECK(!arena.view(*b));
  CHECK(g.requests == 2 && arena.viewCount == 2);   // the firmware's own buffers are never mapped, not even on request
  // A picture that had no destination is copied out of slot 0: that view is taken on request, kept, and it is the only one.
  const Buffer &raw = *l.find(Raw, 0);
  volatile uint8_t *slot0 = arena.view(raw);
  CHECK(slot0 && arena.viewCount == 3 && arena.mappedBytes() == 2 * kStreamInputBytes + l.rawBytes() && g.requests == 3);
  CHECK(arena.view(raw) == slot0 && g.requests == 3);
  // A session that copies its pictures out: both Bitstream slots and all four RAW slots; the arena itself still none.
  const uint64_t copying = 2 * kStreamInputBytes + 4 * l.rawBytes();
  CHECK(viewBytes(l, true) == copying && l.rawBytes() == 25067520);
  CHECK(arena.takeViews(l, true) && arena.viewCount == 6 && arena.mappedBytes() == copying && g.requests == 6);
  for (const auto &v : g.viewStore) CHECK(covers(l, *v));
  // Back to a direct-output session on the same parked arena: the RAW views it never touches go.
  CHECK(arena.takeViews(l, false) && arena.viewCount == 2 && arena.mappedBytes() == 2 * kStreamInputBytes && g.requests == 6);
  arena.release();
  CHECK(!arena.held() && !arena.viewCount);
  settled(g);

  // The pad1 refusal (REA-ledger1 §4: a third 736 MiB arena against the 2664.9 MiB claim, each arena holding two kernel
  // mappings of itself): on pages, three direct 4K arenas hold 48 MiB of the range between them.
  Ledger three;
  three.room = 64 * kMiB;
  std::vector<uint64_t> lists[3];
  PageArena<Api> arenas[3];
  for (unsigned n = 0; n < 3; ++n) {
    lists[n].resize(l.arenaBytes() / 4096);
    arenas[n].api.g = &three;
    CHECK(arenas[n].attach(lists[n].data(), l.arenaBytes()) && arenas[n].takeViews(l, false));
  }
  CHECK(three.live == 6 && three.liveBytes == 3 * 2 * kStreamInputBytes && three.peakBytes == 3 * 2 * kStreamInputBytes);
  for (PageArena<Api> &a : arenas) a.release();
  settled(three);

  // The row this backs, a direct-output session's two Bitstream slots: 16 MiB at 4K, 25.5 MiB above 4096 wide, 27 MiB for
  // VP9, every one under 32 MiB, in one run or two.
  struct Direct { const char *name; uint32_t width, height, depth; unsigned kind; };
  for (const Direct &d : {Direct{"HEVC Main10 4K", 3840, 2176, 10, 1}, Direct{"HEVC Main 4K", 3840, 2176, 8, 1},
                          Direct{"AVC 4K", 3840, 2160, 8, 0}, Direct{"AVC 4096 wide", 4096, 2176, 8, 0},
                          Direct{"VP9 4K", 3840, 2176, 8, 2}, Direct{"AV1 4K", 3840, 2176, 8, 3},
                          Direct{"AV1 10-bit 360p", 640, 384, 10, 3}, Direct{"AV1 10-bit 1080p", 1920, 1088, 10, 3},
                          Direct{"AV1 10-bit 4K", 3840, 2176, 10, 3},
                          Direct{"AVC 8K", 7680, 4352, 8, 0}, Direct{"HEVC Main 8K", 7680, 4320, 8, 1},
                          Direct{"VP9 8K", 7680, 4352, 8, 2}, Direct{"AV1 8K", 7680, 4352, 8, 3}}) {
    Layout wide;
    const bool ok = d.kind == 0 ? wide.init(d.width, d.height) : d.kind == 1 ? wide.initHevc(d.width, d.height, d.depth) :
                    d.kind == 2 ? wide.initVp9(d.width, d.height, d.depth) : wide.initAv1(d.width, d.height, d.depth);
    CHECK(ok && !wide.find(Bitstream, 2) && viewBytes(wide, false) == 2 * wide.inputBytes() && viewBytes(wide, false) <= 32 * kMiB);
    if (d.kind == 3 && d.depth == 10) CHECK(wide.dpbBytes() >= Av1Geometry::tp10UbwcShape(d.width, d.height).bytes());
    CHECK(viewBytes(wide, true) == viewBytes(wide, false) + wide.rawCount * wide.rawBytes());
    CHECK(wide.used <= unsigned(kViews));
  }
}

// A refusal holds nothing: the pages (told to refuse, or a free pool too small for the grab), the descriptor, or (the pad1
// case) the kernel map's room for a view.
void refusals()
{
  Ledger g;
  Layout l;
  CHECK(l.init());
  const uint32_t bytes = l.arenaBytes();
  std::vector<uint64_t> pas(bytes / 4096);
  PageArena<Api> arena;
  arena.api.g = &g;
  CHECK(!arena.attach(pas.data(), bytes + 1) && !arena.held() && !g.allocated);   // whole pages only
  g.refusePages = kEveryGrab;
  CHECK(!arena.attach(pas.data(), bytes) && !arena.held() && !g.allocated && !g.requests && !g.wired);
  CHECK(!g.refusePages && g.pauses == kGrabPauseBudget && g.flags.size() == kEveryGrab);   // the whole grab, then every chunk's
  // The r5u9y pad2 state (REA-arena-alloc-list-stall): the pool holds fewer pages than the grab asks for. KMA_NOPAGEWAIT makes
  // the whole grab a refusal, not a wait, where the wait froze the pad; one page short is enough. The chunks then take what the
  // pool holds, and with no page coming back while they pause the arena is refused, every chunk freed unwired off its list.
  g.pauses = 0;
  g.freePages = bytes / 4096 - 1;
  CHECK(!arena.attach(pas.data(), bytes) && !arena.held() && !g.requests && !g.wired && g.pauses == kGrabPauseBudget);
  CHECK(g.allocated && g.allocated == g.freed && g.allocated == g.listFreed && g.freePages < kGrabChunkPages);
  // The pads' steady state (pad1 2026-12-20 00:22): the pool sits near the free target, far below the arena, and the pageout
  // daemon refills it while the session-open thread pauses. The arena is taken in chunks, all of it, one chain in list order,
  // every page off the list and wired, and released like any other.
  const unsigned arenaPages = bytes / 4096;
  CHECK(arenaPages > 2 * kGrabChunkPages);
  for (const unsigned pool : {arenaPages / 8, arenaPages / 2 + 1, kGrabChunkPages - 1}) {
    const unsigned before = g.allocated, wiredBefore = g.wired;
    g.pauses = 0;
    g.freePages = pool;
    g.refill = arenaPages / 8 + 1;
    CHECK(arena.attach(pas.data(), bytes) && arena.held() && g.allocated - before == bytes / 4096);
    CHECK(g.pauses > 0 && g.pauses <= kGrabPauseBudget && g.wired - wiredBefore == bytes / 4096 && arena.api.order.size() == bytes / 4096);
    for (unsigned i = 0; i < bytes / 4096; ++i) CHECK(arena.handles[i] == arena.api.order[i] && pas[i] == arena.api.order[i]->pa);
    std::vector<uint64_t> sorted(pas);
    std::sort(sorted.begin(), sorted.end());
    CHECK(std::adjacent_find(sorted.begin(), sorted.end()) == sorted.end());   // no page twice
    arena.release();
    CHECK(!arena.held() && g.allocated == g.freed && g.allocated == g.wired + g.listFreed);
  }
  g.refill = 0;
  g.freePages = ~0u;
  g.refuseDescribe = 1;
  CHECK(!arena.attach(pas.data(), bytes) && !arena.held() && g.allocated == g.freed && g.described == g.undescribed && !g.requests);
  // A list that is not exactly the pages asked for names no arena (the kernel's entry returns the count or fails).
  g.extraPages = 1;
  CHECK(!arena.attach(pas.data(), bytes) && !arena.held() && g.allocated == g.freed);
  g.extraPages = 0;
  settled(g);
  // The kernel map one page short of the second Bitstream view: the session is refused with its first view still taken, and
  // the release gives everything back.
  g.room = 2 * kInputBytes - 4096;
  CHECK(arena.attach(pas.data(), bytes) && !arena.takeViews(l, false) && arena.viewCount == 1 && g.live == 1 && g.liveBytes == kInputBytes);
  CHECK(!arena.takeViews(l, true) && arena.viewCount == 1);
  arena.release();
  settled(g);
  // Room for what a direct session needs is not room for one that copies out: its eleventh RAW slot is refused at the range's
  // end, the fifty-four after it never asked for.
  const uint64_t copying = 2 * kInputBytes + 10 * l.rawBytes();
  g.room = copying;
  CHECK(arena.attach(pas.data(), bytes) && !arena.takeViews(l, true));
  CHECK(arena.viewCount == 12 && g.live == 12 && g.liveBytes == copying && g.refused == 3);   // the two before, then this one
  CHECK(viewBytes(l, true) == 2 * kInputBytes + 64 * l.rawBytes());
  arena.release();
  settled(g);
}

// (a) The unfixed attach walked the list and wired every page while it was still linked: the double's wire() fails the case on
// the first page, as vm_page_queues_remove's assert did on the tablet (the fail-before run of this file on the base commit stops
// at that CHECK). (b) The fixed attach unlinks each page first: every page is wired with a zero link, the PAs are the grab's
// order, the handle array is the arena's and goes back with the pages, each freed exactly once (the double's free() fails the
// case on a second free or a link that is not zero). (c) An unlink that does not take (the link stays set): the arena refuses
// before the wire of that page, frees the still-linked list through the list-free primitive and the pages it had wired through
// their handles, each exactly once, and holds nothing. (d) A handle array that is refused: no grab is made, nothing is freed.
void unlinking()
{
  Layout l;
  CHECK(l.init());
  const uint32_t bytes = l.arenaBytes();
  const unsigned pages = bytes / 4096;
  std::vector<uint64_t> pas(pages);
  {
    Ledger g;
    PageArena<Api> arena;
    arena.api.g = &g;
    CHECK(arena.attach(pas.data(), bytes) && arena.held() && arena.count == pages);
    CHECK(g.handleArrays == 1 && g.handleFrees == 0 && g.listFrees == 0 && g.wired == pages && g.cleaned == pages && g.described == 1);
    for (unsigned i = 0; i < pages; ++i) {
      const PageNode *p = arena.handles[i];
      CHECK(p && p->wired && !p->freed && p->link == nullptr && p == arena.api.order[i]);   // off the list, wired, in grab order
      CHECK(pas[i] == p->pa && pas[i] == arena.api.basePa + 8192ull * (pages - 1 - i));
    }
    arena.release();
    CHECK(!arena.held() && !arena.handles && g.freed == pages && g.listFreed == 0 && g.listFrees == 0 && g.handleFrees == 1);
    for (const auto &page : g.pageStore) CHECK(page->freed);
    settled(g);
    arena.release();   // nothing is held: nothing is freed twice
    CHECK(g.freed == pages && g.handleFrees == 1);
  }
  for (const unsigned at : {0u, 1u, pages / 2, pages - 2}) {   // the first page: nothing wired yet; then after wired pages (the last page's link is zero anyway)
    Ledger g;
    PageArena<Api> arena;
    arena.api.g = &g;
    arena.api.breakUnlinkAt = at;
    CHECK(!arena.attach(pas.data(), bytes) && !arena.held() && !arena.handles && !arena.count);
    CHECK(g.allocated == pages && g.wired == at && g.cleaned == 0 && g.described == 0 && !g.requests);
    CHECK(g.listFrees == 1 && g.listFreed == pages - at && g.freed == pages && g.handleFrees == 1);   // every page back once
    for (const auto &page : g.pageStore) CHECK(page->freed && page->link == nullptr);
    settled(g);
  }
  {
    Ledger g;
    g.refuseHandles = 1;
    PageArena<Api> arena;
    arena.api.g = &g;
    CHECK(!arena.attach(pas.data(), bytes) && !arena.held());
    CHECK(g.flags.empty() && !g.allocated && !g.freed && !g.wired && !g.listFrees && !g.handleArrays && !g.handleFrees);   // no grab
    g.refuseHandles = 0;
    CHECK(arena.attach(pas.data(), bytes) && arena.held());   // and the next attach is a fresh one
    arena.release();
    settled(g);
  }
}

// (c) A hundred sessions on one arena, fresh and parked by turns, copying out and writing in place by turns: the views, the
// descriptor and the pages go in that order (the double fails a page freed under a live view, the descriptor or the SMMU), and
// every page comes back.
void cycles()
{
  Ledger g;
  Layout l;
  CHECK(l.init() && l.maxN() == kMaxN);
  const uint32_t bytes = l.arenaBytes();
  const unsigned pages = bytes / 4096;
  std::vector<uint64_t> pas(pages);
  auto arena = std::make_unique<PageArena<Api>>();
  arena->api.g = &g;
  unsigned fresh = 0, parked = 0;
  for (unsigned n = 0; n < 100; ++n) {
    const bool freshNow = !arena->held();
    fresh += freshNow;
    parked += !freshNow;
    CHECK(arena->attach(pas.data(), bytes) && arena->count == pages);
    if (freshNow)
      for (const PageNode *p : arena->api.order) CHECK(p->zeroedAt < p->wiredAt && p->wiredAt < p->cleanedAt);
    else
      for (const PageNode *p : arena->api.order) CHECK(p->zeroedAt < p->cleanedAt && p->cleanedAt > p->wiredAt);   // re-zeroed
    CHECK(g.zeroed == parked * pages && g.cleaned == (fresh + parked) * pages && g.wired == fresh * pages);
    arena->api.dmaMap();
    const bool copyOut = n % 2 == 0;
    CHECK(arena->takeViews(l, copyOut) && arena->viewCount == 2 + (copyOut ? unsigned(kMaxN) : 0u));
    CHECK(arena->mappedBytes() == viewBytes(l, copyOut) && g.liveBytes == arena->mappedBytes() && g.live == arena->viewCount);
    for (const auto &v : g.viewStore) CHECK(!v->live || covers(l, *v));
    arena->api.dmaUnmap();
    // One arena in three goes now, by the release or by its destructor; the others are parked with their pages and views for
    // the next session.
    if (n % 3 == 0) {
      if (n % 6 == 0) {
        arena.reset();
        arena = std::make_unique<PageArena<Api>>();
        arena->api.g = &g;
      } else {
        arena->release();
        CHECK(!arena->held() && !arena->viewCount && !g.live);
      }
    }
  }
  arena->release();
  settled(g);
  // Fresh at 0, at 1 (a new object after the destructor) and after every release: 34 arenas; the other 66 sessions parked.
  CHECK(fresh == 34 && parked == 66 && g.allocated == fresh * pages && g.freed == fresh * pages && g.zeroed == parked * pages);
  CHECK(g.described == fresh && g.requests == g.mapped && g.mapped >= 34 * 66 && g.mapped < 100 * 66);   // a parked arena keeps the views its next session still uses
}

// (b), (d) Every page zeroed and clean before the SMMU reaches it, and a layout placed exactly as before: one run or two,
// its leaves the page list's, its views the CPU-touched buffers'.
void placed(Ledger &g, Layout &l, bool twoRuns)
{
  ArenaIova iova;
  CHECK(iova.placeLayout(l) && l.runs() == (twoRuns ? 2u : 1u));
  const unsigned pages = l.arenaBytes() / 4096;
  std::vector<uint64_t> pas(pages), words(vsmmu::kMaxSessionTablePages * 512), uc(vsmmu::kUcPages);
  for (unsigned i = 0; i < uc.size(); ++i) uc[i] = testram::kRegion0Page + 4096ull * i;
  PageArena<Api> arena;
  arena.api.g = &g;
  CHECK(arena.attach(pas.data(), l.arenaBytes()) && arena.count == pages);
  CHECK(paRuns(pas.data(), pages) == pages);   // a scattered list: every page its own run
  arena.api.dmaMap();   // every page zeroed and clean (the double checks each) before the table names it
  vsmmu::Tables t{words.data(), testram::kRegion1Page + 0x100000ull, vsmmu::kMaxSessionTablePages};
  CHECK(vsmmu::build(t, uc.data(), uc.size(), testram::kRegion1Page + 0x200000ull));
  unsigned mapped = 0, expected = 0;
  for (unsigned i = 0; i < l.used; ++i) expected += (l.buf[i].capacity + 4095) / 4096;
  CHECK(buildArena(t, l, pas.data(), &mapped) && mapped == expected);
  for (unsigned i = 0; i < pages; ++i) CHECK(vsmmu::walk(t, l.iovaAt(4096 * i)) == (l.mapped(i) ? pas[i] : 0));
  for (bool copyOut : {false, true}) {
    CHECK(arena.takeViews(l, copyOut) && arena.mappedBytes() == viewBytes(l, copyOut));
    for (const auto &v : g.viewStore) CHECK(covers(l, *v));
  }
  CHECK(unmapLayout(t, l));
  arena.api.dmaUnmap();
  arena.release();
  CHECK(iova.releaseLayout(l) && !iova.usedMib(false) && !iova.usedMib(true));
  settled(g);
}

void placing()
{
  struct Shape { const char *name; unsigned kind; uint32_t width, height, depth; bool two; };
  for (const Shape &s : {Shape{"HEVC Main10 4K", 1, 3840, 2176, 10, false}, Shape{"AVC 4096 wide", 0, 4096, 2176, 8, false},
                         Shape{"VP9 4K", 2, 3840, 2176, 8, false}, Shape{"AV1 4K", 3, 3840, 2176, 8, false},
                         Shape{"AV1 10-bit 1080p", 3, 1920, 1088, 10, false}, Shape{"AV1 10-bit 4K", 3, 3840, 2176, 10, false},
                         Shape{"AVC 8K", 0, 7680, 4352, 8, true}, Shape{"HEVC Main 8K", 1, 7680, 4320, 8, true},
                         Shape{"VP9 8K", 2, 7680, 4352, 8, false}, Shape{"AV1 8K", 3, 7680, 4352, 8, false}}) {
    Ledger g;
    Layout l;
    const bool built = s.kind == 0 ? l.init(s.width, s.height) : s.kind == 1 ? l.initHevc(s.width, s.height, s.depth) :
                       s.kind == 2 ? l.initVp9(s.width, s.height, s.depth) : l.initAv1(s.width, s.height, s.depth);
    CHECK(built);
    placed(g, l, s.two);
  }
  // The encoder's layout: four Bitstream and four RAW slots, every one of them CPU-touched.
  Ledger g;
  Layout enc;
  enc::Geometry geometry;
  CHECK(geometry.configure(1920, 1080) && enc::buildLayout(enc, geometry) && enc.find(Bitstream, 3) && !enc.find(Bitstream, 4));
  CHECK(viewBytes(enc, true) == 4 * (viewLength(*enc.find(Raw, 0)) + viewLength(*enc.find(Bitstream, 0))));
  placed(g, enc, false);
  Layout wide;
  wide.decoderInputs = stream::Inputs;
  ArenaIova bank;
  CHECK(wide.initHevc(7680, 4352, 10) && wide.splitBanks(false) && bank.placeLayout(wide));
  Ledger large;
  large.room = 4ull * kInputBytesWide;
  PageArena<Api> pages;
  pages.api.g = &large;
  std::vector<uint64_t> pas(wide.backedBytes() / 4096);
  CHECK(wide.backedBytes() > 2000u * 1024 * 1024 && pages.attach(pas.data(), wide.backedBytes()));
  CHECK(pages.takeViews(wide, false) && pages.mappedBytes() == 4ull * kInputBytesWide);
  CHECK(!pages.view(*wide.find(Dpb, 0)));
  CHECK(pages.viewCount == 4);
  std::vector<uint64_t> primaryWords(vsmmu::kMaxSessionTablePages * 512), pixelWords(vsmmu::kPixelTablePages * 512),
                        uc(vsmmu::kUcPages);
  for (unsigned i = 0; i < uc.size(); ++i) uc[i] = testram::kRegion0Page + uint64_t(i) * 4096;
  vsmmu::Tables primary{primaryWords.data(), testram::kRegion1Page + 0x1000000, vsmmu::kMaxSessionTablePages};
  vsmmu::Tables pixel{pixelWords.data(), testram::kRegion1Page + 0x2000000, vsmmu::kPixelTablePages, true};
  CHECK(vsmmu::build(primary, uc.data(), uc.size(), testram::kRegion1Page + 0x3000000));
  CHECK(vsmmu::build(pixel, nullptr, 0, 0));
  pages.api.dmaMap();
  CHECK(buildArena(primary, wide, pas.data(), nullptr, nullptr, &pixel));
  for (unsigned n = 0; n < wide.used; ++n) {
    const auto &b = wide.buf[n];
    const auto &table = b.port == 2 ? pixel : primary;
    CHECK(vsmmu::walk(table, b.iova()) == pas[b.off / 4096]);
    CHECK(!vsmmu::walk(table, b.iova() + uint32_t(viewLength(b))));
  }
  CHECK(unmapLayout(primary, wide, &pixel));
  pages.api.dmaUnmap();
  pages.release();
  CHECK(!large.live && !large.liveBytes && large.freed == pas.size());
  CHECK(bank.releaseLayout(wide));
  // Wide envelope edge AV1 10-bit (7680x4352 and 8192x4352): split-bank placement and DPB >= TP10-UBWC footprint.
  for (const uint32_t w : {7680u, 8192u}) {
    Layout av1Wide;
    CHECK(av1Wide.initAv1(w, 4352, 10) && av1Wide.dpbBytes() >= Av1Geometry::tp10UbwcShape(w, 4352).bytes());
    CHECK(av1Wide.splitBanks(true) && bank.placeLayout(av1Wide) && bank.releaseLayout(av1Wide));
  }
}

void eightFourKPageLists()
{
  struct Session {
    Layout layout;
    std::vector<uint64_t> pa;
    PageArena<Api> arena;
  };
  Ledger memory;
  ArenaIova iova;
  Session sessions[8];
  std::vector<uint64_t> primaryWords(vsmmu::kMaxSessionTablePages * 512), pixelWords(vsmmu::kPixelTablePages * 512);
  std::vector<uint64_t> uc(vsmmu::kUcPages);
  for (unsigned i = 0; i < uc.size(); ++i) uc[i] = testram::kRegion0Page + uint64_t(i) * 4096;
  vsmmu::Tables primary{primaryWords.data(), testram::kRegion1Page + 0x1000000, vsmmu::kMaxSessionTablePages};
  vsmmu::Tables pixel{pixelWords.data(), testram::kRegion1Page + 0x2000000, vsmmu::kPixelTablePages, true};
  CHECK(vsmmu::build(primary, uc.data(), uc.size(), testram::kRegion1Page + 0x3000000));
  CHECK(vsmmu::build(pixel, nullptr, 0, 0));
  // pad2's eight-stream mix. Back it entirely with scattered pages above 4 GiB.
  const unsigned depths[] = {0, 8, 10, 8, 10, 8, 10, 0};
  for (unsigned i = 0; i < 8; ++i) {
    auto &[layout, pa, arena] = sessions[i];
    layout.decoderInputs = stream::Inputs;
    layout.minDpb = 5;
    CHECK(depths[i] ? layout.initHevc(3840, 2176, depths[i]) : layout.init(3840, 2176));
    CHECK(layout.splitBanks(true) && iova.placeLayout(layout));
    pa.resize(layout.backedBytes() / 4096);
    arena.api.g = &memory;
    CHECK(arena.attach(pa.data(), layout.backedBytes()) && paRuns(pa.data(), pa.size()) == pa.size());
    CHECK(arena.takeViews(layout, false) && arena.viewCount == stream::Inputs);
    arena.api.dmaMap();
    CHECK(buildArena(primary, layout, pa.data(), nullptr, nullptr, &pixel));
  }
  CHECK(uint64_t(memory.allocated) * 4096 > 3ull * 1024 * kMiB && memory.live == 8 * stream::Inputs);
  for (auto &[layout, pa, arena] : sessions) {
    for (unsigned at = 0; at < layout.arenaBytes(); at += 4096) {
      const auto &table = layout.runOf(at) ? pixel : primary;
      const unsigned index = at / 4096;
      const bool mapped = layout.mapped(index);
      CHECK(!mapped || (index < pa.size() && pa[index] > UINT32_MAX));
      CHECK(vsmmu::walk(table, layout.iovaAt(at)) == (mapped ? pa[index] : 0));
    }
  }
  for (auto &[layout, pa, arena] : sessions) {
    CHECK(unmapLayout(primary, layout, &pixel));
    arena.api.dmaUnmap();
    arena.release();
    CHECK(iova.releaseLayout(layout));
  }
  CHECK(!iova.usedMib(false) && !iova.usedMib(true) && !iova.pixelUsedMib() && memory.allocated == memory.freed);
  settled(memory);
  std::puts("eight concurrent mixed 4K page lists PASS above 4 GiB, both SMMU banks, guarded IOVAs and full unwind");
}

// (e) The stage notes (REA-arena-boot-hang §5 item 3): a fresh backing names each of its steps as it finishes it, from the one
// function the kext's console runs (VideoArena.h arenaStage), in the order the steps run and in no other: the beginning, the
// pages, the wiring every kStageStride pages and its end, the clean, the descriptor, then each view's beginning and its end.
// The beginning's line is the one with a second formatter (arenaStagePool): it carries the free pool's four counts (REA-arena-
// alloc-list-stall Q3), which is what tells the next RAM boot whether a refused grab met a pool too small for it.
// The kernel's log is a shim here: Capture keeps the lines and reads the double's tick counter for its clock. Every line is
// compared whole with one written out here, so a note that goes missing, moves or changes its words fails this test; a
// refusal ends its step's lines with the refusal.
struct Capture {
  static inline std::vector<std::string> lines;
  static inline const Ledger *clock = nullptr;
  static uint64_t nowUs() { return clock->clock; }
  static void emit(const char *line) { lines.emplace_back(line); }
  // The free pool's counts, four different numbers: a line that carries one of them in another's place is not the expected one.
  static void pool(unsigned &free, unsigned &target, unsigned &reserved, unsigned &wired)
  {
    free = 123456;
    target = 4000;
    reserved = 4321;
    wired = 987654;
  }
};
// The first line of a fresh backing, whole: the pages asked for and the pool's four counts in their order.
const std::string kBegin = "arena-stage: 0 fresh begin pages 188416 free 123456 target 4000 reserved 4321 wired 987654";
// The captured lines against the expected ones; the first difference is printed.
bool sameLines(const char *what, const std::vector<std::string> &want)
{
  const auto &got = Capture::lines;
  for (size_t i = 0; i < got.size() && i < want.size(); ++i) {
    if (got[i] == want[i]) continue;
    std::printf("FAIL %s: line %zu reads \"%s\", want \"%s\"\n", what, i, got[i].c_str(), want[i].c_str());
    return false;
  }
  if (got.size() == want.size()) return true;
  const size_t i = std::min(got.size(), want.size());
  std::printf("FAIL %s: %zu lines, want %zu; the next is \"%s\"\n", what, got.size(), want.size(),
              i < got.size() ? got[i].c_str() : want[i].c_str());
  return false;
}
// A file's whole text, empty when it cannot be read; and how many times a needle is in a text.
std::string readText(const std::string &path)
{
  std::FILE *file = std::fopen(path.c_str(), "rb");
  if (!file) return {};
  std::string text;
  char block[4096];
  for (size_t n; (n = std::fread(block, 1, sizeof block, file)) > 0;) text.append(block, n);
  std::fclose(file);
  return text;
}
unsigned occurrences(const std::string &text, const std::string &needle)
{
  unsigned n = 0;
  for (size_t at = 0; (at = text.find(needle, at)) != std::string::npos; at += needle.size()) ++n;
  return n;
}
// The wiring's progress lines, one in kStageStride pages (eleven for 188416), as the wiring runs them off.
void wiring(std::vector<std::string> &into)
{
  for (unsigned n = kStageStride; n <= 188416; n += kStageStride)
    into.push_back("arena-stage: 2 wired " + std::to_string(n) + " of 188416 us " + std::to_string(n));
}

void stageNotes()
{
  Ledger g;
  Layout l;
  CHECK(l.initHevc(3840, 2176, 10) && l.arenaBytes() == 736 * kMiB);   // the aerial's layout (accounting)
  const unsigned pages = l.arenaBytes() / 4096;   // 188416
  CHECK(pages == 188416 && kStreamInputBytes / 4096 == 2048 && l.rawBytes() / 4096 == 6120);
  std::vector<uint64_t> pas(pages);
  Capture::clock = &g;
  PageArena<Api, Capture> arena;
  arena.api.g = &g;
  // A fresh backing for a direct-output session, then its two Bitstream slots. The double's clock ticks once for each page
  // the allocator hands out, once for each it wires and once for each it cleans, and never for the descriptor or a view: so
  // every line's us is its own step's, counted from that step's beginning, and none is a running total.
  CHECK(arena.attach(pas.data(), l.arenaBytes()) && arena.takeViews(l, false) && arena.viewCount == 2);
  std::vector<std::string> fresh{kBegin, "arena-stage: 1 pages allocated count 188416 us 188416"};
  wiring(fresh);
  const std::vector<std::string> last{
      "arena-stage: 2 wired done count 188416 us 188416",
      "arena-stage: 3 cleaned count 188416 us 188416",
      "arena-stage: 5 described count 188416 us 0",
      "arena-stage: 6 view 0 begin pages 2048",
      "arena-stage: 6 view 0 done pages 2048 us 0",
      "arena-stage: 6 view 1 begin pages 2048",
      "arena-stage: 6 view 1 done pages 2048 us 0"};
  fresh.insert(fresh.end(), last.begin(), last.end());
  CHECK(fresh.size() == 20 && sameLines("a fresh 4K backing", fresh));   // twenty lines, as VideoArena.h says
  // The view a direct session takes on request (a picture that had no destination) is noted like the others; asked for again,
  // the one it has is returned with no line.
  Capture::lines.clear();
  CHECK(arena.view(*l.find(Raw, 0)) && arena.viewCount == 3);
  CHECK(sameLines("a view on request", {"arena-stage: 6 view 2 begin pages 6120", "arena-stage: 6 view 2 done pages 6120 us 0"}));
  CHECK(arena.view(*l.find(Raw, 0)) && Capture::lines.size() == 2);
  // The parked backing: its pages are zeroed and cleaned again with no line (the notes are the fresh path's), and the views it
  // keeps are kept in silence. A session that copies its pictures out then takes four more, each noted in its turn.
  Capture::lines.clear();
  CHECK(arena.attach(pas.data(), l.arenaBytes()) && arena.takeViews(l, false) && arena.viewCount == 2 && Capture::lines.empty());
  CHECK(arena.takeViews(l, true) && arena.viewCount == 6);
  std::vector<std::string> parked;
  for (unsigned n = 2; n < 6; ++n) {
    parked.push_back("arena-stage: 6 view " + std::to_string(n) + " begin pages 6120");
    parked.push_back("arena-stage: 6 view " + std::to_string(n) + " done pages 6120 us 0");
  }
  CHECK(sameLines("a parked backing's copy-out views", parked));
  arena.release();
  // Each refusal ends its step's lines: the list, told to refuse and with a pool too small for the grab (the r5u9y pad2
  // state: the grab is refused on the next line, where it waited before); the descriptor, and a list that is not the pages
  // asked for, where it is never asked (the surplus page is freed off the list, unwired, and the arena is refused); a view the
  // kernel map has no room for, and a mapping that comes back with no address.
  for (const bool dry : {false, true}) {
    Capture::lines.clear();
    g.refusePages = dry ? 0 : kEveryGrab;
    g.freePages = dry ? pages - 1 : ~0u;
    CHECK(!arena.attach(pas.data(), l.arenaBytes()) && !arena.held());
    // The refused list allocates nothing; the dry pool hands out whole chunks until it holds less than one (91 of them).
    const std::string us = dry ? std::to_string((pages - 1) / kGrabChunkPages * kGrabChunkPages) : "0";
    CHECK(sameLines(dry ? "a pool too small for the grab" : "a refused list",
                    {kBegin, "arena-stage: 1 pages refused count 188416 after 300 pauses us " + us}));
  }
  // A pool short for the whole arena that the pageout daemon refills: the chunks take it all, then the same lines as one grab.
  Capture::lines.clear();
  g.pauses = 0;
  g.freePages = 16000;
  g.refill = 16000;
  CHECK(arena.attach(pas.data(), l.arenaBytes()) && arena.held() && g.pauses > 0);
  std::vector<std::string> chunked{
      kBegin, "arena-stage: 1 pages allocated count 188416 in chunks after " + std::to_string(g.pauses) + " pauses us 188416"};
  chunked.insert(chunked.end(), fresh.begin() + 2, fresh.begin() + 16);   // the wiring, the clean and the descriptor as before
  CHECK(sameLines("a pool refilled under a chunked grab", chunked));
  arena.release();
  g.refill = 0;
  g.freePages = ~0u;
  g.refuseDescribe = 1;
  Capture::lines.clear();
  CHECK(!arena.attach(pas.data(), l.arenaBytes()) && !arena.held());
  std::vector<std::string> expected(fresh.begin(), fresh.begin() + 15);   // the beginning through the clean
  expected.push_back("arena-stage: 5 describe refused count 188416 us 0");
  CHECK(sameLines("a refused descriptor", expected));
  Capture::lines.clear();
  g.extraPages = 1;
  CHECK(!arena.attach(pas.data(), l.arenaBytes()) && !arena.held());
  expected = {fresh[0], "arena-stage: 1 pages allocated count 188416 us 188417"};   // the allocator made 188417
  expected.insert(expected.end(), fresh.begin() + 2, fresh.begin() + 14);   // the same eleven progress lines, and the wiring's end:
  expected.push_back(fresh[14]);   // the surplus page is freed unwired off the list, so only 188416 are wired and cleaned
  expected.push_back("arena-stage: 5 describe refused count 188416 us 0");
  CHECK(sameLines("a longer list", expected));
  g.extraPages = 0;
  // The handle array refused: the grab is never made. An unlink that does not take: the arena stops before the wire of that
  // page (the first, or one after wired pages and a progress line), frees the rest of the still-linked list and the pages it
  // wired, holds nothing.
  Capture::lines.clear();
  g.refuseHandles = 1;
  CHECK(!arena.attach(pas.data(), l.arenaBytes()) && !arena.held() && !g.flags.empty() && g.handleArrays == g.handleFrees);
  CHECK(sameLines("a refused handle array", {kBegin, "arena-stage: 1 handles refused count 188416 us 0"}));
  const unsigned grabs = g.flags.size();
  for (const unsigned at : {0u, kStageStride + 3}) {
    Capture::lines.clear();
    arena.api.breakUnlinkAt = at;
    CHECK(!arena.attach(pas.data(), l.arenaBytes()) && !arena.held() && g.flags.size() > grabs);
    expected = {kBegin, "arena-stage: 1 pages allocated count 188416 us 188416"};
    if (at) expected.push_back("arena-stage: 2 wired 16384 of 188416 us 16384");
    expected.push_back("arena-stage: 2 unlink refused at " + std::to_string(at) + " of 188416 us " + std::to_string(at));
    CHECK(sameLines(at ? "an unlink that stops taking" : "an unlink that never takes", expected));
    arena.api.breakUnlinkAt = ~0u;
  }
  Capture::lines.clear();
  g.room = 2 * kStreamInputBytes - 4096;   // the kernel map one page short of the second Bitstream view
  CHECK(arena.attach(pas.data(), l.arenaBytes()) && !arena.takeViews(l, false) && arena.viewCount == 1);
  expected.assign(fresh.begin(), fresh.begin() + 18);   // through the first view's end
  expected.push_back("arena-stage: 6 view 1 begin pages 2048");
  expected.push_back("arena-stage: 6 view 1 refused pages 2048 us 0");
  CHECK(sameLines("a refused view", expected));
  arena.release();
  Capture::lines.clear();
  g.room = ~0ull;
  g.nullViews = 1;
  CHECK(arena.attach(pas.data(), l.arenaBytes()) && !arena.takeViews(l, false) && !arena.viewCount);
  expected.assign(fresh.begin(), fresh.begin() + 17);   // through the first view's beginning
  expected.push_back("arena-stage: 6 view 0 refused pages 2048 us 0");
  CHECK(sameLines("a view with no address", expected));
  arena.release();
  settled(g);
  // The kext runs this very function with its console notes: its one backing is the template over them, and a line leaves
  // through the driver's own note. Were that binding lost, a boot would print no line at all, which reads as a stall before
  // step 1.
  const std::string here = __FILE__;
  const size_t slash = here.find_last_of('/');
  const std::string kext = readText((slash == std::string::npos ? std::string(".") : here.substr(0, slash)) + "/../PianoVideo.cpp");
  CHECK(!kext.empty() && occurrences(kext, "session::PageArena<KernelPageApi, KernelStageNotes> arena;") == 1 &&
        occurrences(kext, "static void emit(const char *line) { note(\"%s\", line); }") == 1);
  // The kext's grab is the word every grab of the ledger's carries, KMA_ZERO | KMA_NOPAGEWAIT: its two constants and its call,
  // by their text (the kext is not compiled here). Without that flag a pool too small for the grab is the r5u9y pad2 wait
  // again, and the first line's counts are what would name it on a boot, so the four kernel reads are pinned the same way:
  // a binding lost would print a zero where the count belongs.
  CHECK(occurrences(kext, "constexpr unsigned int kPageListZero = 0x80;") == 1 &&
        occurrences(kext, "constexpr unsigned int kPageListNoPageWait = 0x2;") == 1 &&
        occurrences(kext, "vm_page_alloc_list(n, kPageListZero | kPageListNoPageWait, &list)") == 1);
  // The unlink that makes the wire legal, and the primitives around it, by their text: without the write, the first wire of a
  // boot is the r5u9y 20:14 panic again (vm_page_queues_remove's assert), and the double cannot see the kext.
  CHECK(occurrences(kext, "if (list) vm_page_free_list(list, false);") == 1 &&
        occurrences(kext, "static Page **handles(unsigned n) { return IONew(Page *, n); }") == 1 &&
        occurrences(kext, "static void freeHandles(Page **handles, unsigned n) { IODelete(handles, Page *, n); }") == 1);
  CHECK(occurrences(kext, "static void unlink(Page *page) { *reinterpret_cast<Page *volatile *>(page) = nullptr; }") == 1);
  // The chunked grab's two kernel steps: the join writes the same link word the unlink clears, and the pause is a bounded
  // sleep of the session-open thread, never a wait inside the VM.
  CHECK(occurrences(kext, "static void link(Page *tail, Page *head) { *reinterpret_cast<Page *volatile *>(tail) = head; }") == 1 &&
        occurrences(kext, "static void pause() { IOSleep(5); }") == 1);
  CHECK(occurrences(kext, "free = vm_page_free_count;") == 1 && occurrences(kext, "target = vm_page_free_target;") == 1 &&
        occurrences(kext, "reserved = vm_page_free_reserved;") == 1 && occurrences(kext, "wired = vm_page_wire_count;") == 1);
}
// The decoder reaches its session's arena one buffer at a time (VideoSession.h SessionArena::cpu). With a view per buffer and
// no alias of the arena, the V4 transaction puts the AU and the sentinel where the scripted firmware reads them, and it asks
// for Bitstream and RAW slots alone; a buffer without a view fails the session before a byte is written.
struct Views {
  void *bytes;   // the arena the scripted firmware reads
  std::vector<std::pair<uint32_t, uint32_t>> asked;   // (type, index) of every view requested
  uint32_t refuse = 0;   // a buffer type that gets none
  static volatile uint8_t *give(void *owner, const session::Buffer &b)
  {
    auto &v = *static_cast<Views *>(owner);
    v.asked.emplace_back(b.type, b.index);
    return b.type == v.refuse ? nullptr : static_cast<volatile uint8_t *>(v.bytes) + b.off;
  }
};
void sessionViews()
{
  Peer peer;
  session::Layout l;
  CHECK(l.init());
  Views views{peer.arena.data(), {}, 0};
  SessionArena arena;
  arena.owner = &views;
  arena.mixed = peer.dma.mixedArena;
  arena.arenaBytes = l.arenaBytes();
  arena.view = Views::give;
  CHECK(!arena.arena && bool(arena));
  SelfTest<Peer> s(peer, l);
  s.backing = &arena;
  CHECK(s.nativeInput(kSessionId, kAccessUnit, sizeof kAccessUnit, kTimestamp));
  CHECK(s.run() == 0 && !s.r.error && s.r.decoded == 1 && peer.closes == 1 && peer.inputCount == 1);
  CHECK(!views.asked.empty() && views.asked.front() == std::make_pair(uint32_t(Bitstream), 0u));
  bool sentinel = false;
  for (const auto &[type, index] : views.asked) {
    CHECK((type == Bitstream || type == Raw) && l.find(type, index));   // never PERSIST, the DPB or a scratch buffer
    sentinel |= type == Raw;
  }
  CHECK(sentinel);
  // The AU is in the first Bitstream slot and the sentinel in the first RAW slots the transaction queues (the last of them
  // took the picture): each through its own view.
  CHECK(std::memcmp(peer.arena.data() + l.find(Bitstream, 0)->off, peer.expectedInput.data(), peer.expectedInput.size()) == 0);
  CHECK(peer.raws.size() >= 2);
  for (unsigned i = 0; i + 1 < peer.raws.size(); ++i) {
    const session::Buffer &b = *l.find(Raw, i);
    for (uint64_t at = 0; at < b.capacity; at += 997) CHECK(peer.arena[b.off + at] == 0xa5);
  }
  // No view for a RAW slot: the sentinel is refused before a byte of it is written, and the session fails closed.
  for (const uint32_t missing : {uint32_t(Raw), uint32_t(Bitstream)}) {
    Peer q;
    session::Layout fresh;
    CHECK(fresh.init());
    Views harsh{q.arena.data(), {}, missing};
    SessionArena none;
    none.owner = &harsh;
    none.mixed = q.dma.mixedArena;
    none.arenaBytes = fresh.arenaBytes();
    none.view = Views::give;
    SelfTest<Peer> t(q, fresh);
    t.backing = &none;
    CHECK(t.nativeInput(kSessionId, kAccessUnit, sizeof kAccessUnit, kTimestamp));
    CHECK(t.run() == kErrNoMemory && t.r.error == kErrNoMemory && !t.r.decoded && q.closes == 1);
    for (const session::Buffer &b : {*(fresh.find(Bitstream, 0)), *(fresh.find(Raw, 0))})
      for (uint64_t i = 0; i < b.capacity; i += 4096) CHECK(q.arena[b.off + i] == 0 && q.arena[b.off + i + 4095] == 0);
  }
  // An arena with neither an alias nor a view gives nothing, and is not an arena (VideoBringup.h's retireArena reads it so).
  const SessionArena none;
  SelfTest<Peer> plain(peer, l);
  plain.backing = &none;
  CHECK(!none.cpu(*l.find(Raw, 2)) && !bool(none) && !plain.sessionCpu(*l.find(Raw, 2)) && !plain.sessionMixedArena());
  // The streaming path: an AV1 session's key frame, then two whole TUs in flight beside each other. The second goes into the
  // second Bitstream slot through that slot's own view, and the scripted firmware reads it where the slot is.
  Peer p;
  p.av1 = true;
  p.depth = 8;
  p.firmwareMinimum = 11;
  p.av1Level = 12;
  CHECK(p.ag.configure(1280, 736, 8));
  session::Layout av1;
  CHECK(av1.initAv1(1280, 736, 8) && av1.find(Bitstream, 1)->off);
  Views streaming{p.arena.data(), {}, 0};
  SessionArena inFlight;
  inFlight.owner = &streaming;
  inFlight.mixed = p.dma.mixedArena;
  inFlight.arenaBytes = av1.arenaBytes();
  inFlight.view = Views::give;
  SelfTest<Peer> tx(p, av1);
  tx.backing = &inFlight;
  tx.streaming = true;
  tx.activeWidth = 1280;
  tx.activeHeight = 720;
  tx.expectedProfile = 0;
  tx.expectedLevel = 12;
  tx.expectedDepth = 8;
  tx.expectedTier = 0;
  tx.psc.resolution = (1280u << 16) | 736;
  tx.psc.crop[0] = 0;
  tx.psc.crop[1] = 16;
  tx.psc.depth = 0x00080008;
  tx.psc.profile = 0;
  tx.psc.level = 12;
  tx.psc.tier = 0;
  tx.psc.n = 11;
  tx.initialPsc = tx.psc;
  tx.sessionId = 0x5632abcd;
  tx.accessUnit = nullptr;
  tx.accessUnitBytes = 0;
  CHECK(tx.prepareInput() == 0);
  p.hw.clock += 10000000;
  CHECK(tx.pump() == 0);
  const std::vector<uint8_t> key = {0x12, 0x00, 0x0a, 0x03, 0x00, 1, 2, 0x32, 0x02, 0x00, 9};
  p.expectedInput = key;
  CHECK(tx.nativeInput(0x5632abcd, key.data(), uint32_t(key.size()), kTimestamp));
  CHECK(tx.transaction() == 0 && tx.pump() == 0 && tx.r.decoded == 1);
  // The ledger's next input is its least-used slot: the key frame's own comes back only after its EBD, so these two TUs
  // alternate the two Bitstream slots while both are in flight.
  const std::vector<uint8_t> inter = {0x12, 0x00, 0x32, 0x02, 0x40, 0x21};
  const session::Buffer &first = *av1.find(Bitstream, 0), &second = *av1.find(Bitstream, 1);
  p.expectedToken = kTimestamp + 1;
  CHECK(tx.streamSubmit(key.data(), uint32_t(key.size()), kTimestamp + 1) == 0 && tx.r.etb == 2);
  CHECK(std::memcmp(p.arena.data() + second.off, key.data(), key.size()) == 0);
  p.expectedInput = inter;
  p.expectedToken = kTimestamp + 2;
  CHECK(tx.streamSubmit(inter.data(), uint32_t(inter.size()), kTimestamp + 2) == 0 && tx.r.etb == 3);   // the other slot
  CHECK(std::memcmp(p.arena.data() + first.off, inter.data(), inter.size()) == 0);
  CHECK(std::memcmp(p.arena.data() + second.off, key.data(), key.size()) == 0 && p.arena[second.off - 1] == 0);
  const auto asked = [&](uint32_t type, uint32_t index) {
    return streaming.asked.end() != std::find(streaming.asked.begin(), streaming.asked.end(), std::make_pair(type, index));
  };
  CHECK(asked(Bitstream, 0) && asked(Bitstream, 1) && !asked(Raw, 0) && !asked(Persist, 0));   // a streaming AV1 session never CPU-touches RAW
  for (const auto &[type, index] : streaming.asked) CHECK((type == Bitstream || type == Raw) && av1.find(type, index));
}

} // namespace

int main()
{
  decodeQuiet = 0;  // Check every allocation and map stage.
  testram::bind();
  accounting();
  refusals();
  unlinking();
  cycles();
  placing();
  stageNotes();
  sessionViews();
  eightFourKPageLists();
  std::printf("arena pages PASS: no whole-arena kernel mapping, kernel VA for the CPU-touched buffers alone, zero and clean before the SMMU map, views then descriptor then pages, no leak over 100 cycles, 4K and 8K layouts placed, each step of a fresh backing noted on the console in order with the free pool on the first line, every grab KMA_ZERO | KMA_NOPAGEWAIT, a pool too small for one grab taken in chunks while the pageout daemon refills it, and a refusal holding nothing once the pauses run out, every page off the list (one link field with the queue links, zero at wire and free) before it is wired and freed from a handle array, an unlink that does not take refused with the list freed whole, the decoder's V4 and streaming paths and their sentinel through per-buffer views (%u checks)\n", checks);
}
