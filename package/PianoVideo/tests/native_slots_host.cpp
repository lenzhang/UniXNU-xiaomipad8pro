// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Native decoder slots (VideoStreamState.h stream::NativeSlots; the video-multi line's steps a and c): 16 leases (the
// firmware's max_session_count), every id from one serial per boot, limit 1 refuses the second open with -16 and touches
// no slot, a Poisoned lease quarantines every open (-45, limit 0), encode and decode share the same slots, two owners
// are found by sid, and two sessions' arenas (the real H5 Main10 3840x2176 layout, 736 MiB, placed by ArenaIova through one
// resident core) are distinct objects: retiring one leaves the other's leaves intact. The kernel's entry points
// (PianoVideo.cpp) are thin over this registry; they are built, not host-run.
#include <stdio.h>   // snprintf: VideoBringup.h's includer declares it
#include "../VideoBringup.h"
#include "../VideoStreamState.h"
#include "RamModel.h"
#include <cassert>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <vector>

using namespace pianovideo;
using namespace pianovideo::session;

namespace {
unsigned failures = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)
constexpr uint64_t kXnuDramBase = testram::kWindowStretch;   // the model's hole-free window stretch (page arithmetic only)

using Phase = stream::Owner::Phase;
struct Session {
  SessionMemory mem;   // as PianoVideo.cpp's NativeOwner: this session's own layout and arena
  // The selection is the session's own input (the H5 Main10 3840x2176 aerial), never a field of the shared core.
  Session() { mem.selection.hevc = true; mem.selection.bitdepth = 10; mem.selection.avcWidth = 3840; mem.selection.avcHeight = 2176; }
};
using Slots = stream::NativeSlots<Session>;

// ------------------------------------------------------------------------------------------------------------ the registry
static void idTests()
{
  Slots s;
  // The firmware's max_session_count (sm8750, Linux iris_vcaps.c): 16 leases, all of them usable when the core is ready.
  CHECK(stream::kMaxNativeSessions == 16 && stream::kNativeSessionLimit == 16 && s.limit == 16 && s.sessionLimit() == 16);
  s.limit = 1;   // the single-session limit every case below was written against
  CHECK(s.live() == 0 && !s.quarantined() && s.serial == 0);
  unsigned phase = 9;
  CHECK(s.acquire(nullptr, &phase) == -22 && s.acquire(nullptr, &phase, stream::Kind::Encode) == -22 && s.live() == 0);
  // The first id of a boot, and the shape of every id.
  uint32_t first = 0, second = 0;
  CHECK(s.acquire(&first, &phase) == 0 && first == 0x56360001u && phase == 0 && s.live() == 1);
  CHECK(s.find(first) == 0 && !s.ownerOf(first));   // reserved: no owner before prepare
  // Limit 1: the second open is -16 naming the live lease's phase, and touches no slot state.
  second = 0xdeadbeefu;
  CHECK(s.acquire(&second, &phase) == -16 && phase == unsigned(Phase::Reserved) && second == 0xdeadbeefu);
  CHECK(s.live() == 1 && s.serial == 1 && s.lease[0].id == first && s.lease[1].phase == Phase::Idle && !s.lease[1].id);
  CHECK(s.lease[0].start(first) && s.acquire(&second, &phase) == -16 && phase == unsigned(Phase::Running) && second == 0xdeadbeefu);
  CHECK(s.closing(first, false) == 0 && s.acquire(&second, &phase) == -16 && phase == unsigned(Phase::Closing) && second == 0xdeadbeefu);
  CHECK(s.closing(first, false) == -22);   // Closing owns nothing: no second close
  s.closed(0, false);
  CHECK(s.lease[0].phase == Phase::Idle && !s.lease[0].id && !s.quarantined() && s.sessionLimit() == 1);
  // A reopen draws the next id of the same serial: never the closed session's.
  CHECK(s.acquire(&second, &phase) == 0 && second == 0x56360002u && second != first && s.find(second) == 0 && s.find(first) == -1);
  CHECK(s.closing(second, false) == 0);
  s.closed(0, false);
  // After the last serial the count starts over.
  s.serial = 0xffffu;
  CHECK(s.acquire(&second, &phase) == 0 && second == 0x56360001u && s.live() == 1);
}

// Twice as many sessions as ids beside one decoder and one encoder that stay open: none is refused and no two share an id.
// From yzddmr6/onepluspad-2pro-macos drivers/soc/video/tests/load_host.cpp, 0def6f37f80f9d4f1cf8fd4619f84d6318e880bb.
static void idsStartOverTests()
{
  Slots s;
  unsigned phase = 0, refused = 0, shared = 0;
  uint32_t decoder = 0, encoder = 0;
  CHECK(s.acquire(&decoder, &phase) == 0 && s.lease[0].start(decoder));
  CHECK(s.acquire(&encoder, &phase, stream::Kind::Encode) == 0 && s.lease[1].start(encoder));
  for (unsigned i = 0; i < 2 * 0xffffu; ++i) {
    uint32_t id = 0;
    if (s.acquire(&id, &phase)) { ++refused; continue; }
    shared += id == decoder || id == encoder || !(id & 0xffffu) || (id & 0xffff0000u) != 0x56360000u;
    CHECK(s.closing(id, false) == 0);
    s.closed(2, false);
  }
  CHECK(!refused && !shared && s.find(decoder) == 0 && s.find(encoder, stream::Kind::Encode) == 1 && s.live() == 2);
}

static void twoSlotTests()
{
  Slots s;
  s.limit = 2;   // the test-only hook: two live sessions
  unsigned phase = 0;
  uint32_t a = 0, b = 0, c = 0;
  // Unique ids across slots, every one of the boot's shape.
  CHECK(s.acquire(&a, &phase) == 0 && s.acquire(&b, &phase) == 0 && a == 0x56360001u && b == 0x56360002u);
  CHECK((a & 0xffff0000u) == 0x56360000u && (b & 0xffff0000u) == 0x56360000u && s.find(a) == 0 && s.find(b) == 1 && s.live() == 2);
  CHECK(s.sessionLimit() == 2 && s.acquire(&c, &phase) == -16 && phase == unsigned(Phase::Reserved) && c == 0);
  // Owner lookup by sid for two owners.
  Session A, B;
  s.owner[0] = &A;
  s.owner[1] = &B;
  CHECK(s.ownerOf(a) == &A && s.ownerOf(b) == &B && !s.ownerOf(0x56360003u) && !s.ownerOf(0) && s.ownerOf(a) != s.ownerOf(b));
  CHECK(&s.ownerOf(a)->mem != &s.ownerOf(b)->mem);
  // A healthy close of the first: its owner goes, the second keeps its lease, its owner and its id; a third session takes the
  // free slot with the next id and leaves the second's lookup unchanged.
  CHECK(s.closing(a, false) == 0 && !s.ownerOf(a));
  s.closed(0, false);
  s.owner[0] = nullptr;
  CHECK(s.lease[0].phase == Phase::Idle && s.lease[1].id == b && s.ownerOf(b) == &B);
  CHECK(s.acquire(&c, &phase) == 0 && c == 0x56360003u && s.find(c) == 0 && s.find(a) == -1 && s.ownerOf(b) == &B && s.live() == 2);
  // Loans held refuse a close (-16) and the lease keeps owning its id.
  CHECK(s.closing(b, true) == -16 && s.lease[1].phase == Phase::Reserved && s.ownerOf(b) == &B);
  CHECK(s.closing(b, false) == 0 && s.closing(c, false) == 0);
  s.closed(1, false);
  s.closed(0, true, -70);   // the third session failed with DMA held: Poisoned
  CHECK(s.lease[1].phase == Phase::Idle && s.lease[0].phase == Phase::Poisoned);
  // Quarantine: every open is -45 with the caller's word untouched, the encoder too, and the limit reads 0. The healthy idle
  // slot does not lift it, and nothing moves however often an open is tried.
  CHECK(s.quarantined() && s.sessionLimit() == 0);
  const uint32_t serial = s.serial;
  for (unsigned attempt = 0; attempt < 3; ++attempt) {
    uint32_t reopened = 0x12345678u;
    CHECK(s.acquire(&reopened, &phase) == -45 && phase == 0 && reopened == 0x12345678u);
    CHECK(s.acquire(&reopened, &phase, stream::Kind::Encode) == -45 && reopened == 0x12345678u);
  }
  CHECK(s.serial == serial && s.lease[1].phase == Phase::Idle && s.live() == 1);
}

static void encoderTests()
{
  Slots s;
  unsigned phase = 0;
  uint32_t encoder = 0, decoder = 7;
  constexpr auto encode = stream::Kind::Encode;
  CHECK(s.acquire(&encoder, &phase, encode) == 0 && encoder == 0x56360001u && s.live() == 1);
  CHECK(s.find(encoder) == -1 && s.find(encoder, encode) == 0);
  CHECK(s.acquire(&decoder, &phase) == 0 && decoder == 0x56360002u && s.live() == 2);
  for (unsigned i = 2; i < stream::kMaxNativeSessions; ++i) {
    uint32_t sid = 0;
    CHECK(s.acquire(&sid, &phase, i % 2 ? encode : stream::Kind::Decode) == 0);
    CHECK(sid == 0x56360001u + i);
  }
  uint32_t next = 0;
  CHECK(s.acquire(&next, &phase, encode) == -16 && next == 0 && s.live() == 16);
  CHECK(s.acquire(&next, &phase) == -16 && next == 0);
  CHECK(s.closing(encoder, false) == -22);
  CHECK(s.lease[0].closing(encoder, false) == 0);
  CHECK(s.acquire(&next, &phase, encode) == -16);
  s.closed(0, false);
  CHECK(s.acquire(&next, &phase, encode) == 0 && next == 0x56360011u);
  CHECK(s.find(decoder) == 1 && s.lease[0].closing(next, false) == 0);
  s.closed(0, true, -70);
  CHECK(s.lease[0].phase == Phase::Poisoned && s.quarantined() && s.sessionLimit() == 0);
  CHECK(s.acquire(&decoder, &phase) == -45 && s.acquire(&encoder, &phase, encode) == -45);
}

// ------------------------------------------------------------------------------------------------------- two arenas, one core
// A resident core with a recording bank: every TLB sync copies the cleaned table into the device's view.
struct SlotHw {
  void barrier() {}
  uint64_t clock = 0;
  volatile uint32_t mmWords_[PIANO_MM_WORDS] = {};
  volatile uint32_t mmLock_ = 0;
  volatile uint32_t *mmWords() { return mmWords_; }
  volatile uint32_t *mmLock() { return &mmLock_; }
  int rpmhVote(const piano_rpmh_cmd *, unsigned) { return 0; }
  int scmRemoteState(uint32_t) { return 0; }
  void stage(int, const char *) {}
  void sleepMs(unsigned n) { clock += uint64_t(n) * 1000; }
  uint64_t nowUs() const { return clock; }
  std::map<uint64_t, uint32_t> registers;
  std::vector<uint64_t> cleanTable, deviceTable;
  uint64_t bank = 0;
  unsigned bankSyncs = 0, globalSyncs = 0, arenaAllocs = 0, arenaFrees = 0;
  uint32_t rd(uint64_t pa) {
    const auto it = registers.find(pa);
    return it == registers.end() ? 0 : it->second;
  }
  void wr(uint64_t pa, uint32_t value) {
    if (pa == bank + vsmmu::kTlbiAll || pa == kSmmu + vsmmu::kTlbiAllNsnh) return;
    if (pa == bank + vsmmu::kTlbSync) {
      assert(!cleanTable.empty());
      ++bankSyncs;
    } else if (pa == kSmmu + vsmmu::kTlbGsync) {
      assert(bankSyncs > globalSyncs);
      deviceTable = cleanTable;
      ++globalSyncs;
    } else {
      registers[pa] = value;
    }
  }
  const uint64_t *tableBase = nullptr;
  void cleanToPoc(const uint64_t *p, size_t bytes) {
    if (!tableBase) {
      tableBase = p;
      cleanTable.resize(bytes / sizeof(*p));
    }
    const size_t offset = p - tableBase;
    assert(offset + bytes / sizeof(*p) <= cleanTable.size());
    std::memcpy(cleanTable.data() + offset, p, bytes);
  }
  bool dmaAlloc(Dma &) { std::abort(); }   // UC and tables stay resident in this fixture
  void dmaFree(Dma &) { std::abort(); }
  void reclaimArenaMemory(uint32_t) { std::abort(); }
  uint32_t refusedIova = 0;   // k27 0139: the address-space refusals prepareSession counts
  void noteRefusedIova(uint32_t bytes) { refusedIova += bytes; }
  // Each session gets its own page list (window pages of a range of its own, 768 MiB apart) and its own backing owner.
  bool arenaAlloc(SessionArena &a, const Dma &, uint32_t bytes, const session::Layout &) {
    assert(!a.arena && !a.arenaPages && !a.arenaBytes);
    auto *pages = new std::vector<uint64_t>(bytes / 4096);
    for (unsigned i = 0; i < pages->size(); ++i) (*pages)[i] = kXnuDramBase + 0x10000000ull + arenaAllocs * 0x30000000ull + i * 4096ull;
    a.arenaPages = pages->data();
    a.owner = pages;
    a.arena = reinterpret_cast<volatile uint8_t *>(uintptr_t(arenaAllocs + 1));   // the CPU alias is never read here
    a.arenaBytes = bytes;
    a.mixed = true;
    ++arenaAllocs;
    return true;
  }
  void arenaFree(SessionArena &a, bool) {
    ++arenaFrees;
    delete static_cast<std::vector<uint64_t> *>(a.owner);
    a = SessionArena{};
  }
  void delayUs(uint32_t) {}
  void note(const char *, ...) {}
};

struct Core {
  SlotHw hw;
  Bringup<SlotHw> core{hw};
  std::vector<uint64_t> words;
  std::vector<uint32_t> queues;
  Core() : words(vsmmu::kMaxSessionTablePages * 512), queues(kUcBytes / 4) {
    core.dmaHeld = core.firstHfi = core.fst.loaded = true;
    auto &p = core.pst;
    p.on = p.railsUp = p.busOn = p.axi0 = p.axi1 = true;
    p.ctrlGdsc = p.ctrlFreerun = p.ctrlClk = p.codecGdsc = p.codecFreerun = p.codecClk = true;
    for (unsigned i = 0; i < vsmmu::kUcPages; ++i) core.dma.pages[i] = kXnuDramBase + i * 4096;
    core.dma.scratch = kXnuDramBase + 0x3000000;
    core.tables = {words.data(), kXnuDramBase + 0x2000000, vsmmu::kMaxSessionTablePages};
    assert(vsmmu::build(core.tables, core.dma.pages, vsmmu::kUcPages, core.dma.scratch));
    core.mem.uc = queues.data();
    hfi::initQueues(core.mem);
    hw.registers = {{kSmmu + vsmmu::kIdr0, vsmmu::kIdr0S1ts | 8},
                    {kSmmu + vsmmu::kIdr1, 0x60000008},
                    {kSmmu + vsmmu::kIdr2, vsmmu::kIdr2Ptfs4k | (2 << 4)},
                    {kSmmu + vsmmu::smrOffset(0), 0x80000800},
                    {kSmmu + 128 * 4096 + vsmmu::kSctlr, vsmmu::kSctlrM}};
    core.plan = vsmmu::plan([&](uint32_t off) { return hw.rd(kSmmu + off); });
    assert(!core.plan.error);
    hw.bank = kSmmu + core.plan.cb();
    hw.cleanToPoc(words.data(), words.size() * sizeof(words[0]));   // apply's own syncs see the built table
    assert(!vsmmu::apply(core.plan, core.tables.pa, core.ops, core.routed));
  }
  // What the firmware reaches for every page of a session's arena: its own page where the layout maps one, a fault (0)
  // elsewhere; and the device's table is the last synchronized one.
  bool translated(const SessionMemory &s) const {
    const unsigned count = s.arena.arenaBytes / 4096;
    for (unsigned i = 0; i < count; ++i)
      if (vsmmu::walk(core.tables, s.layout.base + 4096 * i) != (s.layout.mapped(i) ? s.arena.arenaPages[i] : 0)) return false;
    return hw.deviceTable == words && hw.deviceTable == hw.cleanTable;
  }
  bool ucIntact() const {
    for (unsigned i = 0; i < vsmmu::kWindowPages; ++i)
      if (vsmmu::walk(core.tables, kIovaBase + 4096 * i) != (i < vsmmu::kUcPages ? core.dma.pages[i] : core.dma.scratch)) return false;
    return true;
  }
};

static void arenaTests()
{
  Core c;
  constexpr uint32_t bytes = 736u * 1024 * 1024;
  // Every session below carries its own selection (Session() above): the H5 Main10 3840x2176 layout
  // (geometry_host.cpp): 770359296 bytes guarded, 736 MiB placed. The core holds no per-session codec fields.
  // Two owners of one resident core: each leases its own arena, placed by ArenaIova's first fit (the second straddles
  // 0xC0000000), each a distinct object with its own pages and backing owner.
  Session A, B;
  CHECK(c.core.prepareResidentSession(A.mem) == kOk);
  CHECK(A.mem.layout.bytes == 770359296u && A.mem.layout.arenaBytes() == 771751936u && A.mem.layout.base == kArenaBase && A.mem.arena.arenaBytes == bytes);
  CHECK(c.core.prepareResidentSession(B.mem) == kOk);
  CHECK(B.mem.layout.base == A.mem.layout.base + A.mem.layout.arenaBytes() && B.mem.layout.base < 0xc0000000u && B.mem.layout.base + bytes > 0xc0000000u);
  CHECK(A.mem.arena.arena != B.mem.arena.arena && A.mem.arena.arenaPages != B.mem.arena.arenaPages && A.mem.arena.owner != B.mem.arena.owner);
  CHECK(A.mem.arena.mixed && B.mem.arena.mixed && B.mem.arena.arenaBytes == bytes && c.hw.arenaAllocs == 2 && !c.core.sessionRefused);
  CHECK(c.translated(A.mem) && c.translated(B.mem) && c.ucIntact());
  // The registry maps each lease to its own owner: two owners by sid, two arenas.
  Slots slots;
  slots.limit = 2;
  unsigned phase = 0;
  uint32_t sidA = 0, sidB = 0;
  CHECK(slots.acquire(&sidA, &phase) == 0 && slots.acquire(&sidB, &phase) == 0 && sidA != sidB);
  const int slotA = slots.find(sidA), slotB = slots.find(sidB);
  slots.owner[slotA] = &A;
  slots.owner[slotB] = &B;
  CHECK(slots.ownerOf(sidA) == &A && slots.ownerOf(sidB) == &B && &slots.ownerOf(sidA)->mem != &slots.ownerOf(sidB)->mem);
  CHECK(slots.ownerOf(sidA)->mem.arena.arenaPages != slots.ownerOf(sidB)->mem.arena.arenaPages);
  // The first session closes healthily and retires its arena: its leaves and links go, its backing is freed and its IOVA
  // range returns; the second's leaves are exactly as they were, and so is the UC window.
  CHECK(slots.closing(sidA, false) == 0 && c.core.retireArena(A.mem) == kOk);
  slots.closed(slotA, false);
  slots.owner[slotA] = nullptr;
  CHECK(!A.mem.arena.arena && !A.mem.arena.arenaPages && !A.mem.arena.owner && !A.mem.arena.arenaBytes && c.hw.arenaFrees == 1);
  for (uint32_t off = 0; off < bytes; off += 4096) CHECK(vsmmu::walk(c.core.tables, kArenaBase + off) == 0);
  CHECK(c.translated(B.mem) && c.ucIntact() && slots.ownerOf(sidB) == &B && slots.live() == 1 && !slots.ownerOf(sidA));
  // A third session takes the released range (first fit) while the second keeps its own.
  Session C;
  CHECK(c.core.prepareResidentSession(C.mem) == kOk && C.mem.layout.base == kArenaBase && C.mem.arena.arena != B.mem.arena.arena);
  CHECK(c.translated(B.mem) && c.translated(C.mem));
  // The last two retire too: the allocator is empty again and two fresh sessions fit exactly as before.
  CHECK(c.core.retireArena(B.mem) == kOk && c.core.retireArena(C.mem) == kOk && c.hw.arenaFrees == 3);
  for (uint32_t off = 0; off < 2 * bytes; off += 4096) CHECK(vsmmu::walk(c.core.tables, kArenaBase + off) == 0);
  CHECK(c.ucIntact());
  Session D, E;
  CHECK(c.core.prepareResidentSession(D.mem) == kOk && c.core.prepareResidentSession(E.mem) == kOk);
  CHECK(D.mem.layout.base == kArenaBase && E.mem.layout.base == kArenaBase + bytes && c.translated(D.mem) && c.translated(E.mem));
}
}  // namespace

int main()
{
  testram::bind();
  idTests();
  idsStartOverTests();
  twoSlotTests();
  encoderTests();
  arenaTests();
  if (!failures)
    std::puts("native slots PASS: 16-slot bound, one id serial, limit 1 refuses -16 untouched, quarantine -45 and limit 0, mixed encode and decode, two owners by sid, two 736 MiB session arenas independent");
  return failures ? 1 : 0;
}
