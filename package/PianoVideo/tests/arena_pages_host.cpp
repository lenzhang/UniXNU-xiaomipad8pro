// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// A session arena on physical pages (VideoArena.h PageArena): the pages, their PA list and the descriptor take no whole-arena
// kernel mapping; kernel VA goes to the CPU-touched buffers alone; every page is zeroed and clean before the SMMU reaches it;
// the views are gone before any page is freed, and not one page leaks over a hundred open/close cycles; 4K and 8K layouts
// place exactly as before. The kernel's primitives are a counting double (below), so every rule is asserted on its ledger.
// The decoder reaches an arena through its buffers' views alone (VideoSession.h SessionArena::cpu): the scripted V4 and AV1
// streaming transactions run over per-buffer views, ask for Bitstream and RAW slots only, and fail closed without one.
// c++ -std=c++20 -O1 -Wall -Wextra -Werror -I .. -I ../vt -I ../../include arena_pages_host.cpp -o /tmp/arena_pages_host && /tmp/arena_pages_host
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <vector>
#include "VideoArena.h"
#include "VideoEncode.h"
#include "RamModel.h"

using namespace pianovideo;
using namespace pianovideo::session;

unsigned checks;
#define CHECK(x) do { if (!(x)) { std::printf("FAIL line %d: %s\n", __LINE__, #x); std::exit(1); } ++checks; } while (0)
#include "SessionPeer.h"   // the scripted decoder firmware; it fails through this file's CHECK

extern "C" volatile uint32_t piano_video_au_4m = 0;   // Host stand-in for the native streamSubmit cap.

namespace {
constexpr uint64_t kMiB = 1024 * 1024;
constexpr uint64_t kWindow = testram::kWindowStretch;   // a hole-free stretch of the model's window: every page of it managed

// The kernel's page-list API as a counting double. A page is a node of the allocator's list (scattered, no two adjacent: the
// free list after some uptime); a view is a kernel mapping of part of an arena. Every arena of a case shares one ledger, so
// its counters run across all of the case's open and close cycles, and the kernel map's room is the ledger's to set. The
// double refuses what it is told to, and fails the case when one of the kernel's own rules is broken: a page freed while a
// view or the descriptor still names it, or while the SMMU still reaches it, or mapped for DMA before it is zeroed and clean.
struct PageNode {
  uint64_t pa = 0;
  PageNode *next = nullptr;
  bool allocated = false, wired = false, zeroed = false, cleaned = false, freed = false, described = false, dma = false;
  uint64_t zeroedAt = 0, wiredAt = 0, cleanedAt = 0;
};
struct ViewModel {
  uint64_t off = 0, bytes = 0;
  bool live = false;
};
struct Ledger {
  uint64_t clock = 1, nextPa = kWindow, room = ~0ull;   // room: the free bytes of the kernel's shared data range
  uint64_t liveBytes = 0, peakBytes = 0;
  unsigned live = 0, allocated = 0, freed = 0, wired = 0, zeroed = 0, cleaned = 0;
  unsigned requests = 0, mapped = 0, unmapped = 0, described = 0, undescribed = 0, refused = 0;
  unsigned refusePages = 0, refuseDescribe = 0, refuseViews = 0, extraPages = 0;   // extraPages: a list longer than asked for
  std::vector<std::unique_ptr<PageNode>> pageStore;
  std::vector<std::unique_ptr<ViewModel>> viewStore;
  uint64_t tick() { return clock++; }
};
struct Api {
  using Page = PageNode;
  using Map = ViewModel;
  Ledger *g = nullptr;
  uint64_t basePa = 0;
  std::vector<Page *> order;   // page i of the arena, as the PA list numbers them
  std::vector<ViewModel *> liveViews;
  bool described = false;
  Page *pages(unsigned count)
  {
    if (g->refusePages) {
      --g->refusePages;
      return nullptr;
    }
    basePa = g->nextPa;
    count += g->extraPages;
    Page *list = nullptr;
    for (unsigned i = 0; i < count; ++i) {
      auto page = std::make_unique<Page>();
      page->pa = basePa + 8192ull * i;
      page->allocated = true;
      page->zeroed = true;   // KMA_ZERO: the allocator zeroes every page it hands out
      page->zeroedAt = g->tick();
      page->next = list;   // the kernel prepends each page it grabs: the head is the last one
      list = page.get();
      g->pageStore.push_back(std::move(page));
      ++g->allocated;
    }
    order.clear();
    for (Page *p = list; p; p = p->next) order.push_back(p);
    g->nextPa += 8192ull * count;
    return list;
  }
  static Page *next(Page *p) { return p->next; }
  static uint64_t pa(Page *p) { return p->pa; }
  Page &at(uint64_t address) { return *order[unsigned((address - basePa) / 8192)]; }
  void wire(Page *p)
  {
    CHECK(p->allocated && !p->wired && !p->freed);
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
  void clean(uint64_t address)
  {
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
    ViewModel *v = view.get();
    g->viewStore.push_back(std::move(view));
    liveViews.push_back(v);
    g->liveBytes += bytes;
    if (g->liveBytes > g->peakBytes) g->peakBytes = g->liveBytes;
    ++g->live;
    ++g->mapped;
    return v;
  }
  static volatile uint8_t *address(ViewModel *v) { return reinterpret_cast<volatile uint8_t *>(uintptr_t(v)); }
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
    const unsigned index = unsigned((p->pa - basePa) / 8192);
    for (const ViewModel *v : liveViews) CHECK(!(index * 4096 < v->off + v->bytes && v->off < (index + 1) * 4096));
    p->freed = true;
    p->next = nullptr;   // the kernel's link is the freed page's own: a walk that reads it after the free stops here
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
// Nothing is held any more, and every pair of the ledger's counters is balanced.
void settled(const Ledger &g)
{
  CHECK(!g.live && !g.liveBytes);
  CHECK(g.allocated == g.freed && g.allocated == g.wired);
  CHECK(g.mapped == g.unmapped && g.requests == g.mapped + g.refused);   // no request was left unanswered
  CHECK(g.described == g.undescribed);
}

// (a) A session arena takes kernel VA for its CPU-touched buffers alone. The aerial's layout: 4K HEVC Main10, Ncap 10, 684 MiB.
void accounting()
{
  Ledger g;
  Layout l;
  CHECK(l.initHevc(3840, 2176, 10) && l.arenaBytes() == 684 * kMiB && l.maxN() == 10 && l.used == 31);
  std::vector<uint64_t> pas(l.arenaBytes() / 4096);
  PageArena<Api> arena;
  arena.api.g = &g;
  CHECK(arena.attach(pas.data(), l.arenaBytes()) && arena.held() && arena.count == 175104);
  CHECK(!arena.viewCount && !arena.mappedBytes() && !g.requests);   // the pages, their list and the descriptor: no kernel VA
  for (unsigned i = 0; i < arena.count; ++i) CHECK(pas[i] == arena.api.basePa + 8192ull * (arena.count - 1 - i));   // list order
  // A direct-output session: both Bitstream slots (13.5 MiB of the shared range) and nothing else.
  CHECK(arena.takeViews(l, false) && arena.viewCount == 2 && arena.mappedBytes() == 2 * kInputBytes && arena.mappedBytes() == viewBytes(l, false));
  CHECK(g.requests == 2 && g.liveBytes == 2 * kInputBytes && g.peakBytes == 2 * kInputBytes);
  for (const auto &v : g.viewStore) CHECK(covers(l, *v));
  for (uint32_t type : {Persist, Dpb, Bin, Comv, NonComv, Line, Partial})
    if (const Buffer *b = l.find(type, 0)) CHECK(!arena.view(*b));
  CHECK(g.requests == 2 && arena.viewCount == 2);   // the firmware's own buffers are never mapped, not even on request
  // A picture that had no destination is copied out of slot 0: that view is taken on request, kept, and it is the only one.
  const Buffer &raw = *l.find(Raw, 0);
  volatile uint8_t *slot0 = arena.view(raw);
  CHECK(slot0 && arena.viewCount == 3 && arena.mappedBytes() == 2 * kInputBytes + l.rawBytes() && g.requests == 3);
  CHECK(arena.view(raw) == slot0 && g.requests == 3);
  // A session that copies its pictures out: both Bitstream slots and all ten RAW slots (252.5 MiB); the arena itself still none.
  const uint64_t copying = 2 * kInputBytes + 10 * l.rawBytes();
  CHECK(viewBytes(l, true) == copying && l.rawBytes() == 25067520);
  CHECK(arena.takeViews(l, true) && arena.viewCount == 12 && arena.mappedBytes() == copying && g.requests == 12);
  for (const auto &v : g.viewStore) CHECK(covers(l, *v));
  // Back to a direct-output session on the same parked arena: the RAW views it never touches go.
  CHECK(arena.takeViews(l, false) && arena.viewCount == 2 && arena.mappedBytes() == 2 * kInputBytes && g.requests == 12);
  arena.release();
  CHECK(!arena.held() && !arena.viewCount);
  settled(g);

  // The pad1 refusal (REA-ledger1 §4: a third 684 MiB arena against the 2664.9 MiB claim, each arena holding two kernel
  // mappings of itself): on pages, three direct 4K arenas hold 40.5 MiB of the range between them.
  Ledger three;
  three.room = 64 * kMiB;
  std::vector<uint64_t> lists[3];
  PageArena<Api> arenas[3];
  for (unsigned n = 0; n < 3; ++n) {
    lists[n].resize(l.arenaBytes() / 4096);
    arenas[n].api.g = &three;
    CHECK(arenas[n].attach(lists[n].data(), l.arenaBytes()) && arenas[n].takeViews(l, false));
  }
  CHECK(three.live == 6 && three.liveBytes == 3 * 2 * kInputBytes && three.peakBytes == 3 * 2 * kInputBytes);
  for (PageArena<Api> &a : arenas) a.release();
  settled(three);

  // The row this backs, a direct-output session's two Bitstream slots: 13.5 MiB at 4K, 25.5 MiB above 4096 wide, 27 MiB for
  // VP9, every one under 32 MiB, in one run or two.
  struct Direct { const char *name; uint32_t width, height, depth; unsigned kind; };
  for (const Direct &d : {Direct{"HEVC Main10 4K", 3840, 2176, 10, 1}, Direct{"HEVC Main 4K", 3840, 2176, 8, 1},
                          Direct{"AVC 4K", 3840, 2160, 8, 0}, Direct{"AVC 4096 wide", 4096, 2176, 8, 0},
                          Direct{"VP9 4K", 3840, 2176, 8, 2}, Direct{"AV1 4K", 3840, 2176, 8, 3},
                          Direct{"AVC 8K", 7680, 4352, 8, 0}, Direct{"HEVC Main 8K", 7680, 4320, 8, 1},
                          Direct{"VP9 8K", 7680, 4352, 8, 2}, Direct{"AV1 8K", 7680, 4352, 8, 3}}) {
    Layout wide;
    const bool ok = d.kind == 0 ? wide.init(d.width, d.height) : d.kind == 1 ? wide.initHevc(d.width, d.height, d.depth) :
                    d.kind == 2 ? wide.initVp9(d.width, d.height, d.depth) : wide.initAv1(d.width, d.height, d.depth);
    CHECK(ok && !wide.find(Bitstream, 2) && viewBytes(wide, false) == 2 * wide.inputBytes() && viewBytes(wide, false) <= 32 * kMiB);
    CHECK(viewBytes(wide, true) == viewBytes(wide, false) + wide.maxN() * wide.rawBytes());
    CHECK(wide.used <= unsigned(kViews));
  }
}

// A refusal holds nothing: the pages, the descriptor, or (the pad1 case) the kernel map's room for a view.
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
  g.refusePages = 1;
  CHECK(!arena.attach(pas.data(), bytes) && !arena.held() && !g.allocated && !g.requests && !g.wired);
  g.refuseDescribe = 1;
  CHECK(!arena.attach(pas.data(), bytes) && !arena.held() && g.allocated == g.freed && !g.described && !g.requests);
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
                         Shape{"AVC 8K", 0, 7680, 4352, 8, true}, Shape{"HEVC Main 8K", 1, 7680, 4320, 8, true},
                         Shape{"VP9 8K", 2, 7680, 4352, 8, false}, Shape{"AV1 8K", 3, 7680, 4352, 8, true}}) {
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
  // The IOVA gate is not this change's: HEVC Main10 at 8K (a pixel run over one range) has no layout, as before.
  Layout refused;
  CHECK(!refused.initHevc(7680, 4320, 10));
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
  CHECK(s.run() == 0 && !s.r.error && s.r.checksum && s.r.decoded == 1 && peer.closes == 1 && peer.inputCount == 1);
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
  tx.checkGolden = false;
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
  testram::bind();
  accounting();
  refusals();
  cycles();
  placing();
  sessionViews();
  std::printf("arena pages PASS: no whole-arena kernel mapping, kernel VA for the CPU-touched buffers alone, zero and clean before the SMMU map, views then descriptor then pages, no leak over 100 cycles, 4K and 8K layouts placed, the decoder's V4 and streaming paths and their sentinel through per-buffer views (%u checks)\n", checks);
}
