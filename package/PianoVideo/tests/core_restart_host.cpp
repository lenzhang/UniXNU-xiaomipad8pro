// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// A core failure with several sessions open, through the kext's own functions: core_restart_host.py extracts the session owners,
// piano_video_native_close, the encoder's close, the direct output's arm and release, and stopFailedCore from PianoVideo.cpp.
// Under them run the real Bringup, SelfTest, EncodeSelfTest and ResponseDispatcher on bringup_host.cpp's model, which refuses
// (a violation) every register access to a block that is off, a DMA free under a live route, and an SMMU write without power.
// The core-operation lock is modelled by its rule: held in every entry, given up only inside an HFI wait, and what another
// worker does meanwhile runs exactly there (KernelHw::meanwhile). Every failure here is the model's; none is tablet evidence.
#define main bringup_host_main
#include "bringup_host.cpp"
#undef main
#include <cstdlib>
#include <functional>
#include <utility>
#include "VideoEncodeSession.h"
#include "VideoStreamState.h"
#include "vt/PianoVideoCodec.h"
#include "vt/PianoVideoNative.h"

namespace {
// --------------------------------------------------------------------------------------------------------- the kernel's part
int lockDepth;
struct IOLock {} opLock;
IOLock *gNativeOpLock = &opLock;
unsigned gNativeOpYield;
void IOLockLock(IOLock *) { CHECK(!lockDepth); ++lockDepth; }
void IOLockUnlock(IOLock *) { CHECK(lockDepth == 1); --lockDepth; }
// A worker that finds the system asleep: the lock is free while it waits, and the wake runs then.
constexpr int THREAD_UNINT = 0;
std::function<void()> whileAsleep;
unsigned lockSleeps, lockWakes;
int IOLockSleep(IOLock *, void *, int)
{
  CHECK(lockDepth == 1 && whileAsleep);
  ++lockSleeps;
  lockDepth = 0;
  std::exchange(whileAsleep, nullptr)();
  CHECK(!lockDepth);
  lockDepth = 1;
  return 0;
}
[[maybe_unused]] void IOLockWakeup(IOLock *, void *, bool) { CHECK(lockDepth == 1); ++lockWakes; }
using IOReturn = int;
class IOService;
namespace pianopower {
enum : unsigned long { kOff = 0, kOn = 1 };
constexpr IOReturn kAckNow = 0;
unsigned cancelCalls;
const char *cancelWho, *cancelWhy;
inline IOReturn cancelSystemSleep(const char *who, const char *why)
{
  ++cancelCalls;
  cancelWho = who;
  cancelWhy = why;
  return 0;
}
}
struct PianoVideo { IOReturn setPowerState(unsigned long state, IOService *); } gDriver;
#include "core_restart_lock.inc"

using IOByteCount = uint64_t;
constexpr int kIOReturnSuccess = 0, kIOMapAnywhere = 0, kIOMemoryMapperNone = 0;
#define OSSafeReleaseNULL(p) do { if (p) (p)->release(); (p) = nullptr; } while (0)
void *kernel_task;
std::string gLog;
void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void note(const char *fmt, ...)
{
  char line[900];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  gLog += std::string(line) + '\n';
  if (std::getenv("VIDEO_HOST_ECHO")) std::printf("  # %s\n", line);
}
void cleanToPoc(const uint8_t *, uint64_t) {}
void *IOMallocData(size_t n) { return std::malloc(n); }
void IOFreeData(void *p, size_t) { std::free(p); }
}   // namespace
struct IOMemoryMap {
  uint64_t length;
  uint64_t getLength() { return length; }
  uintptr_t getVirtualAddress() { return 0; }
  void release() { delete this; }
};
// The client's pages: wired while anything may still write them. The test holds one reference.
class IOMemoryDescriptor {
 public:
  uint64_t page, length;
  unsigned refs = 1, wires = 0, unwired = 0;
  IOMemoryDescriptor(uint64_t page, uint64_t length) : page(page), length(length) {}
  uint64_t getLength() { return length; }
  void retain() { ++refs; }
  void release() { CHECK(refs > 1); --refs; }
  int prepare() { ++wires; return 0; }
  void complete() { CHECK(wires); --wires; ++unwired; }
  uint64_t getPhysicalSegment(uint64_t offset, IOByteCount *span, int)
  {
    if (span) *span = 4096;
    return page + offset;
  }
  IOMemoryMap *createMappingInTask(void *, unsigned, int) { return new IOMemoryMap{length}; }
};
namespace {
struct KernelHw : Model {
  struct { uint32_t gen = 0; void kick() { ++gen; } uint32_t now() const { return gen; } } waiter;
  // What another worker does while this one sleeps without the lock; once.
  std::function<void()> meanwhile;
  uint32_t videoIrqGen() const { return waiter.gen; }
  uint32_t videoIrqWatchdog() const { return 0; }
  void videoIrqMiss() {}
  bool videoIrqWait(uint32_t seen, uint32_t)
  {
    CHECK(lockDepth == 1 && gNativeOpYield == 1);
    const unsigned yield = gNativeOpYield;
    gNativeOpYield = 0;
    IOLockUnlock(gNativeOpLock);
    if (auto other = std::exchange(meanwhile, nullptr)) other();
    else sleepMs(5);
    nativeOpLock();
    gNativeOpYield = yield;
    return waiter.gen != seen;
  }
  bool handlerStays = false, masked = true;
  unsigned irqStops = 0;
  bool irqStop() { ++irqStops; masked = true; return !handlerStays; }
  void attachIrq(uint32_t) { masked = false; }
  void reattachIrq(uint32_t) { masked = false; }
  unsigned viewsDropped = 0;
  void dropRawView(const SessionArena &, unsigned) { ++viewsDropped; }
};
struct World {
  KernelHw hw;
  Bringup<KernelHw> core{hw};
  Pin pin;
  World()
  {
    pin = pinOf(hw.image);
    core.firmware.pinBytes = pin.bytes;
    core.firmware.pinSha = pin.sha;
    hw.pixelTableAvailable = true;
    hw.f.sessionAnswers = true;
  }
};
World *gWorld;
#define gHw (gWorld->hw)
#define gBringup (gWorld->core)
session::ResponseDispatcher<Bringup<KernelHw>> gNativeDispatcher;
#include "core_restart_owner.inc"
stream::NativeSlots<NativeOwner> gNative;
bool gNativeEnabled = true;
session::Observation gPreviousNative;
unsigned snapshots;
void nativeSnapshot(NativeOwner &, bool mmio) { CHECK(!mmio); ++snapshots; }
uint64_t gVideoMemKbps;
unsigned gVideoClockWanted;
uint32_t ddrFloor = 1234;
bool thermalWatch = true;
bool videoDdrEvaluate(uint32_t kbps) { ddrFloor = kbps; return true; }
[[maybe_unused]] void videoBurstReset() { CHECK(lockDepth == 1); }
void videoBurstEnd(unsigned slot) { CHECK(lockDepth == 1 && slot < stream::kMaxNativeSessions); }
void videoBurstSubmit(unsigned slot, uint32_t) { CHECK(lockDepth == 1 && slot < stream::kMaxNativeSessions); }
[[maybe_unused]] void videoBurstComplete(unsigned slot) { CHECK(lockDepth == 1 && slot < stream::kMaxNativeSessions); }
void videoClockThermalActive(bool on) { thermalWatch = on; }
void videoClockEvaluate() { if (gBringup.firstHfi && !gBringup.quarantineReason) CHECK(gBringup.domainPowerReady()); }
}   // namespace
volatile uint64_t piano_video_lease_recovered;
volatile uint32_t droidvm_vthost_error_stage;
extern "C" void piano_video_native_wake(void) { gHw.waiter.kick(); }
namespace {
uint64_t nowUs() { return gHw.now; }
}
#include "core_restart_native.inc"

namespace {
// ------------------------------------------------------------------------------------------------------------- the clients
struct Decoder {
  uint32_t sid = 0;
  NativeOwner *owner = nullptr;   // the kext's; gone after a close that succeeded
  int slot = -1;
};
// As piano_video_native_open and _prepare do it, without the format: reserve, attach, lease and map, OPEN and START.
Decoder decoder(bool direct = false)
{
  Decoder d;
  unsigned phase = 0;
  NativeOp op;
  CHECK(!gNative.acquire(&d.sid, &phase));
  d.slot = gNative.find(d.sid);
  auto *owner = d.owner = new NativeOwner;
  owner->slot = unsigned(d.slot);
  gNative.owner[d.slot] = owner;
  owner->tx.streaming = true;
  owner->tx.sessionId = d.sid;
  CHECK(gNativeDispatcher.attach(owner->slot, owner->tx));
  auto &core = gBringup;
  owner->mem.selection.avcWidth = 320;
  owner->mem.selection.avcHeight = 240;
  owner->mem.arena.copyOut = !direct;
  owner->directMode = direct ? 2 : 0;
  const int rc = core.firstHfi ? core.prepareResidentSession(owner->mem) : core.run(kMmcxDisplayFloor, owner->mem);
  CHECK(!rc && !core.sessionRefused);
  gHw.attachIrq(core.life.generation);
  owner->prepared = owner->attempted = true;
  CHECK(!owner->tx.prepareInput() && owner->tx.inputStarted);
  CHECK(gNative.lease[d.slot].start(d.sid));
  if (direct) {
    owner->tx.directOutput = owner->tx.rawStarted = true;
    owner->tx.psc.n = 4;
    owner->directPageCap = owner->mem.layout.rawBytes() / 4096;
    owner->directPages = static_cast<uint64_t *>(IOMallocData(owner->directPageCap * sizeof(uint64_t)));
    owner->plannedStride = owner->mem.layout.picStride();
    owner->plannedScanlines = owner->mem.layout.picScanlines();
  }
  return d;
}
struct Encoder {
  uint32_t sid = 0;
  int slot = -1;
  NativeEncoderOwner *owner = nullptr;
};
Encoder encoder()
{
  Encoder e;
  unsigned phase = 0;
  NativeOp op;
  CHECK(!gNative.acquire(&e.sid, &phase, stream::Kind::Encode));
  e.slot = gNative.find(e.sid, stream::Kind::Encode);
  auto *owner = e.owner = new NativeEncoderOwner;
  auto &tx = owner->tx;
  CHECK(tx.g.configure(640, 480));
  tx.streaming = true;
  tx.sessionId = owner->mem.encoderId = e.sid;
  CHECK(gNativeDispatcher.attach(unsigned(e.slot), tx));
  auto &core = gBringup;
  CHECK(!(core.firstHfi ? core.prepareResidentSession(owner->mem) : core.run(kMmcxDisplayFloor, owner->mem)));
  gNativeEncoders[e.slot].owner = owner;
  tx.bindInputBank();
  gHw.attachIrq(core.life.generation);
  const int rc = tx.startSession();
  if (rc) std::printf("  encoder start %d stage %u type %08x flags %08x\n", rc, tx.r.stage, tx.r.errorType, tx.r.errorFlags);
  CHECK(!rc && gNative.lease[e.slot].start(e.sid));
  return e;
}
// An encoder's wired source. It may be given back only once, outside the core-operation lock.
struct Source : enc::DirectInput {
  std::vector<uint64_t> frames;
  std::vector<uint8_t> bytes;
  unsigned released = 0;
  Source(uint32_t size) : frames(size / 4096), bytes(size)
  {
    for (unsigned i = 0; i < frames.size(); ++i) frames[i] = 0xa80000000ull + 4096ull * i;
    pages = frames.data();
    cpu = bytes.data();
    count = unsigned(frames.size());
    release = [](enc::DirectInput *in) {
      CHECK(!lockDepth);
      ++static_cast<Source *>(in)->released;
      return true;
    };
  }
};
bool reaches(const SessionMemory &s)
{
  uint64_t pa = 0;
  return gHw.translate(kStreamFirst, s.layout.base, &pa) && pa == s.arena.arenaPages[0];
}
bool pageReachable(uint32_t iova, uint64_t page)
{
  uint64_t pa = 0;
  return gHw.translate(kStreamSecond, iova, &pa) && pa == page;
}
stream::Owner::Phase phaseOf(int slot) { return gNative.lease[slot].phase; }
void fresh(World &w)
{
  gWorld = &w;
  gNative = {};
  for (auto &s : gNativeEncoders) s = {};
  gNativeDispatcher = {};
  gDirectStats = {};
  gLog.clear();
  snapshots = 0;
  ddrFloor = 1234;
  thermalWatch = true;
}
void finish(World &w, const char *what)
{
  CHECK(!lockDepth && !gNativeOpYield);
  quiet(w.hw, what);
  std::printf("  %s\n", what);
}
void allGone(World &w)
{
  for (const auto &l : gNative.lease) CHECK(l.phase == stream::Owner::Idle);
  CHECK(w.hw.arenas.empty() && !w.core.arenasLive());
}

// ---------------------------------------------------------------------------------------------------------------- the cases
// A session's own failure on a core that still answers: its CLOSE is confirmed and nobody else notices.
void localErrorStaysLocal()
{
  for (int error : {kErrHfiTimeout, kErrHfi, kErrNoMemory, kErrStageRejected}) {
    World w;
    fresh(w);
    Decoder a = decoder(true), b = decoder();
    Encoder c = encoder();
    a.owner->tx.fail(error);
    a.owner->error = error;
    bool stopped = false;
    a.owner->tx.rawStarted = false;
    CHECK(!piano_video_native_close(a.sid, &stopped) && stopped && phaseOf(a.slot) == stream::Owner::Idle);
    CHECK(w.core.life.state == CoreState::Active && w.core.life.generation == 1 && !w.core.life.failures && !w.hw.irqStops);
    CHECK(piano_video_native_ready() && !b.owner->tx.r.error && !b.owner->tx.pump() && nativeEncoder(c.sid));
    CHECK(reaches(b.owner->mem) && reaches(c.owner->mem) && w.hw.fw.boots == 1 && w.core.arenasLive() == 2);
    CHECK(!piano_video_native_close(b.sid) && !piano_video_native_encoder_close(c.sid));
    allGone(w);
    CHECK(w.hw.fw.authed && w.core.pst.on);
    finish(w, "one session fails by itself: fenced alone, siblings and the core go on");
  }
}

// The firmware stops answering with two decoders and an encoder open, client pages wired under one of each.
void deadFirmware(bool directFirst)
{
  World w;
  fresh(w);
  Decoder a = decoder(directFirst), b = decoder(!directFirst);
  Encoder c = encoder();
  Decoder &direct = directFirst ? a : b;
  const uint64_t bytes = direct.owner->mem.layout.rawBytes();
  IOMemoryDescriptor surface{0xa00000000ull, bytes};
  CHECK(!piano_video_native_output_arm(direct.sid, 1, &surface, 41, nullptr) && surface.wires == 1);
  const uint32_t rawIova = direct.owner->mem.layout.find(session::Raw, unsigned(direct.owner->armed))->iova();
  CHECK(pageReachable(rawIova, surface.page));
  Source source(c.owner->tx.g.rawBytes);
  enc::DirectInput *input = &source;
  CHECK(!piano_video_native_encoder_submit_direct(c.sid, &input, c.owner->tx.g.rawBytes, 7, false) && !input);
  const uint32_t inputIova = c.owner->tx.layout.find(enc::BufRaw, 0)->iova();
  CHECK(pageReachable(inputIova, source.frames[0]) && !source.released);

  w.hw.f.fwNoReply = true;
  w.core.watchdogSeen = 0;
  gVideoMemKbps = 9;
  bool stopped = false;
  CHECK(!piano_video_native_close(a.sid, &stopped) && stopped && phaseOf(a.slot) == stream::Owner::Idle);
  const auto &life = w.core.life;
  CHECK(life.state == CoreState::SafelyOff && life.generation == 2 && life.failures == 1 && life.firstCause == kErrHfiTimeout);
  CHECK(!life.pasRc && !life.pixelRc && !life.primaryRc && !life.offRc && w.hw.allOff() && w.hw.irqStops == 1 && w.hw.masked);
  CHECK(!ddrFloor && !gVideoMemKbps && !gVideoClockWanted && !thermalWatch && snapshots == 1);
  // One error each, and everything of theirs kept until their own close, now that nothing can reach it.
  CHECK(b.owner->error == kErrHfiTimeout && b.owner->tx.r.error == kErrHfiTimeout && b.owner->tx.pump() == kErrHfiTimeout);
  CHECK(c.owner->tx.deviceError == kErrHfiTimeout && !nativeEncoder(c.sid) && piano_video_native_encoder_poll(c.sid) == kErrArgument);
  CHECK(b.owner->mem.arena && c.owner->mem.arena && !source.released && surface.unwired == (directFirst ? 1u : 0u));
  CHECK(!pageReachable(rawIova, surface.page) && !pageReachable(inputIova, source.frames[0]));
  CHECK(!liveWorkload().mbpf && piano_video_native_ready());

  // The next demand starts the core, with the two old sessions still open.
  w.hw.f.fwNoReply = false;
  Decoder d = decoder(true);
  CHECK(life.state == CoreState::Active && life.restarts == 1 && w.hw.fw.boots == 2 && !w.hw.masked && reaches(d.owner->mem));
  IOMemoryDescriptor next{0xa20000000ull, bytes};
  CHECK(!piano_video_native_output_arm(d.sid, 1, &next, 42, nullptr) && next.wires == 1);
  const uint32_t nextIova = d.owner->mem.layout.find(session::Raw, unsigned(d.owner->armed))->iova();
  const auto primary = std::vector<uint64_t>(w.core.tables.cpu, w.core.tables.cpu + w.core.tables.pageCount * 512);
  const auto pixel = std::vector<uint64_t>(w.core.dma.pixel.cpu, w.core.dma.pixel.cpu + w.core.dma.pixel.pageCount * 512);
  const unsigned reads = w.hw.reads, writes = w.hw.writes;
  stopped = false;
  CHECK(!piano_video_native_close(b.sid, &stopped) && stopped && phaseOf(b.slot) == stream::Owner::Idle);
  CHECK(!piano_video_native_encoder_close(c.sid) && phaseOf(c.slot) == stream::Owner::Idle);
  CHECK(source.released == 1 && surface.unwired == 1 && !surface.wires && surface.refs == 1);
  // The old closes did not touch the new core: no register, no leaf, and its mappings stand.
  CHECK(w.hw.reads == reads && w.hw.writes == writes);
  CHECK(primary == std::vector<uint64_t>(w.core.tables.cpu, w.core.tables.cpu + primary.size()));
  CHECK(pixel == std::vector<uint64_t>(w.core.dma.pixel.cpu, w.core.dma.pixel.cpu + pixel.size()));
  CHECK(reaches(d.owner->mem) && pageReachable(nextIova, next.page) && next.wires == 1 && w.hw.arenas.size() == 1);
  CHECK(piano_video_native_close(b.sid) == -22 && piano_video_native_encoder_close(c.sid) == kErrArgument);   // once
  CHECK(!d.owner->tx.pump() && !d.owner->tx.r.error);
  CHECK(!piano_video_native_close(d.sid) && !next.wires && next.refs == 1 && life.generation == 2 && life.failures == 1);
  allGone(w);
  finish(w, directFirst ? "dead firmware: stopped once, restarted once, old sessions closed late (direct first)"
                        : "dead firmware: stopped once, restarted once, old sessions closed late (direct second)");
}

// A worker asleep in an HFI wait while another session's close stops the core; and, in the second form, while the next session
// already runs on the restarted one. It must come back to one error and to nothing else.
void sleepingWaiter(bool restarted, bool encodes)
{
  World w;
  fresh(w);
  Decoder a = decoder(), b;
  Encoder c;
  if (encodes) c = encoder();
  else b = decoder();
  w.hw.f.fwNoReply = true;
  Decoder d;
  unsigned reads = 0, writes = 0;
  std::vector<uint8_t> uc;
  w.hw.meanwhile = [&] {
    CHECK(!piano_video_native_close(a.sid));
    w.hw.f.fwNoReply = false;
    if (restarted) d = decoder();
    reads = w.hw.reads;
    writes = w.hw.writes;
    uc = w.hw.uc;
  };
  {
    NativeOp op;
    const uint64_t before = w.hw.now;
    if (encodes) {
      CHECK(c.owner->tx.wait([] { return false; }) == kErrHfiTimeout && c.owner->tx.deviceError == kErrHfiTimeout);
      CHECK(c.owner->tx.submitStream(nullptr, c.owner->tx.g.rawBytes, 9) == kErrHfiTimeout && c.owner->tx.drainStream() == kErrHfiTimeout);
    } else {
      CHECK(b.owner->tx.wait([] { return false; }) == kErrHfiTimeout && b.owner->tx.r.error == kErrHfiTimeout);
      CHECK(b.owner->tx.beginDrain() < 0 && b.owner->tx.armOutput(0) < 0 && b.owner->tx.shutdown(false) == kErrHfiTimeout);
      CHECK(b.owner->tx.shutdown(true) == kErrHfiTimeout);
    }
    CHECK(w.hw.now - before < 5000000);
  }
  CHECK(!w.hw.meanwhile && w.hw.reads == reads && w.hw.writes == writes && uc == w.hw.uc);
  CHECK(w.core.life.generation == 2 && w.core.life.failures == 1);
  if (restarted) CHECK(!d.owner->tx.r.error && !d.owner->tx.pump() && reaches(d.owner->mem));
  CHECK(encodes ? !piano_video_native_encoder_close(c.sid) : !piano_video_native_close(b.sid));
  if (restarted) CHECK(!piano_video_native_close(d.sid));
  allGone(w);
  finish(w, encodes ? "an encoder worker asleep across the stop" : "a decoder worker asleep across the stop");
}

// Two closes at once: the first sleeps in its STOP/CLOSE while the second stops the core. Both end well, on one stop.
void simultaneousCloses(unsigned kind)
{
  World w;
  fresh(w);
  Decoder a = decoder(true), b = decoder();
  Encoder c;
  if (kind == 1) c = encoder();
  IOMemoryDescriptor surface{0xa00000000ull, a.owner->mem.layout.rawBytes()};
  CHECK(!piano_video_native_output_arm(a.sid, 1, &surface, 41, nullptr) && surface.wires == 1);
  w.hw.f.fwNoReply = true;
  Decoder d;
  w.hw.meanwhile = [&] {
    if (kind == 2) {
      // The firmware's answer to the sleeper's STOP was a refusal, read by the other worker just before the core failed. Going
      // on to CLOSE would sample the registers of a core that is off by then.
      auto &r = a.owner->tx.r;
      a.owner->tx.fail(kErrHfi, session::Stop, kHfiFwSessionError, 2);
      CHECK(r.error == kErrHfi && a.owner->tx.stopPending);
    }
    piano_video_native_cancel(b.sid);
    CHECK(!piano_video_native_close(b.sid));
    if (kind == 3) { w.hw.f.fwNoReply = false; d = decoder(); }
  };
  bool stopped = false;
  if (kind == 1) {
    CHECK(!piano_video_native_encoder_close(c.sid) && !piano_video_native_close(a.sid, &stopped));
  } else CHECK(!piano_video_native_close(a.sid, &stopped));
  CHECK(stopped && !surface.wires && surface.refs == 1 && surface.unwired == 1);
  CHECK(w.core.life.failures == 1 && w.core.life.stops == 1 && w.hw.irqStops == 1 && w.hw.count("scm shutdown") == 1);
  if (kind == 3) {
    CHECK(w.core.life.state == CoreState::Active && reaches(d.owner->mem) && !d.owner->tx.pump() && !d.owner->tx.r.error);
    CHECK(!piano_video_native_close(d.sid));
  }
  allGone(w);
  finish(w, "two closes at once: one stop, each session released once");
}

// No proof, no release: every page a core could still reach stays wired, for every session, however late it closes.
void heldCore(unsigned kind)
{
  World w;
  fresh(w);
  Decoder a = decoder(), b = decoder(true);
  Encoder c = encoder();
  IOMemoryDescriptor surface{0xa00000000ull, b.owner->mem.layout.rawBytes()};
  CHECK(!piano_video_native_output_arm(b.sid, 1, &surface, 41, nullptr));
  Source source(c.owner->tx.g.rawBytes);
  enc::DirectInput *input = &source;
  CHECK(!piano_video_native_encoder_submit_direct(c.sid, &input, c.owner->tx.g.rawBytes, 7, false));
  w.hw.f.fwNoReply = true;
  if (kind == 0) w.hw.f.scmFail = "shutdown";
  if (kind == 1) w.hw.f.tlbStuckBank = w.core.pixelPlan.bank;
  if (kind == 2) w.hw.f.tlbStuckBank = w.core.plan.bank;
  if (kind == 3) w.hw.f.gdscStaysOn = true;
  if (kind == 4) w.hw.handlerStays = true;
  bool stopped = true;
  CHECK(piano_video_native_close(a.sid, &stopped) == kErrHfiTimeout && !stopped && phaseOf(a.slot) == stream::Owner::Poisoned);
  CHECK(w.core.life.state == CoreState::Quarantined && w.core.life.generation == 1 && !piano_video_native_ready());
  CHECK(b.owner->tx.r.error == kErrHfiTimeout && !nativeEncoder(c.sid));
  w.hw.f = Faults{};   // whatever would answer now is not asked any more
  w.hw.handlerStays = false;
  const unsigned reads = w.hw.reads, writes = w.hw.writes;
  stopped = true;
  CHECK(piano_video_native_close(b.sid, &stopped) == kErrHfiTimeout && !stopped && phaseOf(b.slot) == stream::Owner::Poisoned);
  CHECK(piano_video_native_encoder_close(c.sid) != 0 && phaseOf(c.slot) == stream::Owner::Poisoned);
  CHECK(w.hw.reads == reads && w.hw.writes == writes && w.core.life.holds == 1 && w.core.life.failures == 1);
  CHECK(surface.wires == 1 && !surface.unwired && !source.released && !w.hw.arenaFrees && !w.hw.dmaFrees && w.hw.arenas.size() == 3);
  uint32_t sid = 0;
  unsigned phase = 0;
  CHECK(gNative.acquire(&sid, &phase) == -45);
  finish(w, "a stop that is not proven: every session's memory and pins held, nothing opens");
  // The model's owners are never freed by the kext then; the test gives them back.
  OSSafeReleaseNULL(b.owner->targets[1].map);
  for (auto &t : b.owner->targets) OSSafeReleaseNULL(t.map);
  delete a.owner;
  delete b.owner;
  delete c.owner;
}

// A picture the consumer still holds when the core stops: the session cannot close before it comes back, and its pages stay.
void survivingLoan()
{
  World w;
  fresh(w);
  Decoder a = decoder(), b = decoder();
  auto &o = *b.owner;
  auto *raw = o.mem.layout.find(session::Raw, 1);
  IOMemoryDescriptor loan{o.mem.arena.arenaPages[raw->off / 4096], raw->size};
  CHECK(o.tx.ledger.accept(5) && o.tx.ledger.submit(5, 0) && !o.tx.ledger.claimPicture(5, 1));
  loan.retain();
  o.loans[1] = &loan;
  native::Frame frame;
  frame.memory = &loan;
  frame.index = 1;
  frame.token = 5;
  w.hw.f.fwNoReply = true;
  CHECK(!piano_video_native_close(a.sid) && w.core.life.generation == 2);
  CHECK(piano_video_native_close(b.sid) == -16 && gNative.ownerOf(b.sid) == &o && o.mem.arena && w.hw.arenas.size() == 1);
  w.hw.f.fwNoReply = false;
  Decoder d = decoder();
  const uint64_t before = w.core.mem.commandWordsWritten;
  piano_video_native_frame_release(b.sid, &frame);
  CHECK(loan.refs == 1 && !o.loans[1] && w.core.mem.commandWordsWritten == before);   // no RAW re-queue into the new core
  CHECK(!piano_video_native_close(b.sid) && w.hw.arenas.size() == 1 && reaches(d.owner->mem));
  CHECK(!piano_video_native_close(d.sid));
  allGone(w);
  finish(w, "a picture still lent when the core stops");
}

// A completion for a session of the stopped generation, on the new core's queue; and an owner of it still in the dispatcher.
void staleCompletion()
{
  World w;
  fresh(w);
  Decoder a = decoder(), b = decoder();
  const uint32_t old = b.sid;
  w.hw.f.fwNoReply = true;
  CHECK(!piano_video_native_close(a.sid));
  w.hw.f.fwNoReply = false;
  Decoder d = decoder();
  const auto flags = b.owner->tx.stopPending;
  b.owner->tx.stopPending = 1;
  w.hw.sessionReply(old, session::Stop, 1);
  CHECK(!d.owner->tx.pump() && !d.owner->tx.r.error && !b.owner->tx.r.stopInput && gNativeDispatcher.stale == 1);
  CHECK(gNativeDispatcher.attach(unsigned(b.slot), b.owner->tx));   // even attached, its generation keeps it out
  w.hw.sessionReply(old, session::Stop, 1);
  CHECK(!d.owner->tx.pump() && !b.owner->tx.r.stopInput && gNativeDispatcher.stale == 2);
  b.owner->tx.stopPending = flags;
  CHECK(!piano_video_native_close(b.sid) && !piano_video_native_close(d.sid));
  allGone(w);
  finish(w, "a completion of the stopped generation is dropped");
}

// A restart that gives nothing fails for good, with proof: nothing opens, yet every session gets its memory back.
void restartWithoutOutput()
{
  World w;
  fresh(w);
  Decoder a = decoder();
  w.hw.f.fwNoReply = true;
  CHECK(!piano_video_native_close(a.sid) && piano_video_native_ready());
  w.hw.f.fwNoReply = false;
  Decoder b = decoder(), c = decoder();
  w.hw.f.fwNoReply = true;
  CHECK(!piano_video_native_close(b.sid) && !piano_video_native_ready() && w.core.life.holdStep == CoreStep::RestartLimit);
  CHECK(!piano_video_native_close(c.sid) && w.hw.dmaFrees == 1 && w.hw.allOff() && !w.hw.fw.authed);
  allGone(w);
  finish(w, "a restart that fails before its first output is the last, and holds no memory");
}
}   // namespace

// A system sleep with sessions open. The core goes off with its firmware kept; a worker that calls in meanwhile, or comes back
// from its HFI wait, touches nothing until the wake; both sessions go on.
void systemSleep()
{
  World w;
  fresh(w);
  // Nothing was ever decoded: no register is touched.
  gDriver.setPowerState(pianopower::kOn, nullptr);
  gDriver.setPowerState(pianopower::kOff, nullptr);
  gDriver.setPowerState(pianopower::kOn, nullptr);
  CHECK(!w.hw.reads && !w.hw.writes && !gSystemSleeping);
  Decoder a = decoder(), b = decoder();
  Encoder c = encoder();
  const unsigned wakes = lockWakes;
  gDriver.setPowerState(pianopower::kOff, nullptr);
  CHECK(gSystemSleeping && w.core.residentCollapsed && w.hw.allOff() && w.hw.masked && w.hw.fw.authed && !w.core.life.failures);
  CHECK(pianopower::cancelCalls == 0);
  unsigned reads = w.hw.reads, writes = w.hw.writes;
  whileAsleep = [&] {
    CHECK(w.hw.reads == reads && w.hw.writes == writes);
    gDriver.setPowerState(pianopower::kOn, nullptr);
  };
  CHECK(!piano_video_native_close(a.sid) && !whileAsleep && lockWakes == wakes + 1);
  CHECK(!w.core.residentCollapsed && w.core.pst.on && !w.hw.masked && w.hw.count("scm auth") == 1 && w.core.life.generation == 1);
  CHECK(!b.owner->tx.pump() && !b.owner->tx.r.error && reaches(b.owner->mem) && reaches(c.owner->mem));

  // The same, with the sleep and the wake inside a worker's HFI wait.
  w.hw.meanwhile = [&] {
    gDriver.setPowerState(pianopower::kOff, nullptr);
    CHECK(w.core.residentCollapsed);
    reads = w.hw.reads, writes = w.hw.writes;
    whileAsleep = [&] {
      CHECK(w.hw.reads == reads && w.hw.writes == writes);
      gDriver.setPowerState(pianopower::kOn, nullptr);
    };
  };
  {
    NativeOp op;
    CHECK(!b.owner->tx.wait([&] { return !w.hw.meanwhile; }) && !b.owner->tx.r.error);
  }
  CHECK(!whileAsleep && !w.core.residentCollapsed && w.core.rep.collapses == 2);
  CHECK(!b.owner->tx.pump() && !piano_video_native_close(b.sid));
  CHECK(!piano_video_native_encoder_close(c.sid));

  // No session left: the core stays off through the wake, and the next prepare brings it back.
  gDriver.setPowerState(pianopower::kOff, nullptr);
  gDriver.setPowerState(pianopower::kOn, nullptr);
  CHECK(w.core.residentCollapsed && w.hw.allOff() && !gSystemSleeping);
  Decoder d = decoder();
  CHECK(!w.core.residentCollapsed && w.core.pst.on && w.hw.count("scm auth") == 1);
  CHECK(!piano_video_native_close(d.sid));

  // A busy firmware keeps its core, and the interrupt comes back: the sleep is cancelled.
  w.hw.fw.wfi = w.hw.fw.idle = w.hw.fw.pcReady = false;
  unsigned cancels = pianopower::cancelCalls;
  gDriver.setPowerState(pianopower::kOff, nullptr);
  CHECK(!w.core.residentCollapsed && w.core.pst.on && !w.hw.masked && !w.core.life.failures);
  CHECK(pianopower::cancelCalls == cancels + 1 && pianopower::cancelWho && pianopower::cancelWhy);
  w.hw.fw.wfi = w.hw.fw.idle = true;
  gDriver.setPowerState(pianopower::kOn, nullptr);
  // Quiescence that fails leaves the core powered too: cancelled before the acknowledgement.
  w.hw.handlerStays = true;
  cancels = pianopower::cancelCalls;
  gDriver.setPowerState(pianopower::kOff, nullptr);
  CHECK(!w.core.residentCollapsed && w.core.pst.on && !w.hw.masked && !w.core.life.failures);
  CHECK(pianopower::cancelCalls == cancels + 1);
  w.hw.handlerStays = false;
  gDriver.setPowerState(pianopower::kOn, nullptr);
  allGone(w);
  finish(w, "a system sleep: the core collapsed, workers held off it, sessions resumed");
}

int main()
{
  testram::bind();
  systemSleep();
  localErrorStaysLocal();
  deadFirmware(true);
  deadFirmware(false);
  for (bool restarted : {false, true})
    for (bool encodes : {false, true}) sleepingWaiter(restarted, encodes);
  for (unsigned kind = 0; kind < 4; ++kind) simultaneousCloses(kind);
  for (unsigned kind = 0; kind < 5; ++kind) heldCore(kind);
  survivingLoan();
  staleCompletion();
  restartWithoutOutput();
  if (failures) {
    std::printf("core restart host: %d failed\n", failures);
    return 1;
  }
  std::puts("core restart host PASS: the kext's closes over the modelled core (injected failures, never hardware evidence)");
  return 0;
}
