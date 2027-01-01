#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Drive the cursor and direct swap workers and their counters on host doubles."""
from pathlib import Path
import os
import shlex
import subprocess
import tempfile

tests = Path(__file__).resolve().parent
driver = (tests.parent / 'NativeGopDisplay.cpp').read_text()
methods = ['static gopdirect::Layout ioSurfaceLayout(', 'static bool ioSurfaceLinear(',
           'static bool ioSurfaceUbwcInitialized(', 'static gopdirect::Surface ioSurfacePackedRgb(',
           'static PackedRows __attribute__((noinline)) readPackedRows(', 'IOMemoryDescriptor *NativeGopDisplay::fillFlip(',
           'IOMemoryDescriptor *NativeGopDisplay::fillCursorGlyph(', 'bool __attribute__((noinline)) NativeGopDisplay::scaleCursor(', 'void NativeGopDisplay::recordCursor(', 'void NativeGopDisplay::recordLatch(',
           'void NativeGopDisplay::traceFence(',
           'void __attribute__((noinline)) NativeGopDisplay::traceShown(',
           'void NativeGopDisplay::invalidateCursorHoldImage(',
           'bool __attribute__((noinline)) NativeGopDisplay::runCursorPosition(',
           'void __attribute__((noinline)) NativeGopDisplay::prepareCursorRetry(',
           'bool NativeGopDisplay::cursorCanOutliveBase(',
           'bool NativeGopDisplay::runCursorJob(', 'void NativeGopDisplay::cursorRefusal(', 'bool NativeGopDisplay::openSource(',
           'bool __attribute__((noinline)) NativeGopDisplay::compressedFlip(',
           'static OSObject *decodeFrame(', 'template <class Read>\nstatic int readDecoded(',
           'bool __attribute__((noinline)) NativeGopDisplay::openDecoded(', 'void NativeGopDisplay::dropDecoded(',
           'uint32_t NativeGopDisplay::callDirectFrame(',
           # caaf54b29 marked the definition noinline; the anchor must carry the attribute
           'bool __attribute__((noinline)) NativeGopDisplay::restoreDirect(',
           'bool __attribute__((noinline)) NativeGopDisplay::endDirectLease(', 'bool __attribute__((noinline)) NativeGopDisplay::keepDirect(',
           'bool __attribute__((noinline)) NativeGopDisplay::releasePanelSurface(', 'NativeGopDisplay::PanelCopy __attribute__((noinline)) NativeGopDisplay::copyPanelPicture(',
           'void __attribute__((noinline)) NativeGopDisplay::clearScanout(',
           'bool NativeGopDisplay::panelFenceReady(', 'void NativeGopDisplay::noteJobFence(', 'bool NativeGopDisplay::runJob(',
           'static gopbootcover::Picture bootPicture(', 'int NativeGopDisplay::copyBootArtwork(',
           'int NativeGopDisplay::saveBootArtwork(', 'int __attribute__((noinline)) NativeGopDisplay::saveStretched(',
           'int NativeGopDisplay::decodeBootArtwork(',
           'bool NativeGopDisplay::coverBootSwap(',
           'bool NativeGopDisplay::directProducerReady(', 'bool NativeGopDisplay::directSourcesCurrent(',
           'void __attribute__((noinline)) NativeGopDisplay::recordDirectLeaseFailure(',
           'gopfence::Acquire NativeGopDisplay::waitDirectFallback(', 'bool __attribute__((noinline)) NativeGopDisplay::runOrdinaryFallback(',
           'bool NativeGopDisplay::leaveDirectUndrawn(', 'void NativeGopDisplay::leaveUndrawn(',
           'bool NativeGopDisplay::runDirectJob(',
           'bool __attribute__((noinline)) NativeGopDisplay::keptCursorShown(',
           'int NativeGopDisplay::directStats(',
           'gopfence::WorkerAcquire __attribute__((noinline)) NativeGopDisplay::acquireWorkerFence(']
assert 'fSwapTimeline->bootCover.enabled = keepBootPicture;' in driver
worker = driver.split('void NativeGopDisplay::copyLoop()', 1)[1]
assert worker.index('retryCursor = !runCursorPosition(job)') < worker.index('prepareCursorRetry(job)')
acquire_start = worker.index('acquireWorkerFence(job, fenceRoute)')
assert acquire_start < worker.index('fCapture.beginWrite()', acquire_start)
retry = worker[worker.index('if (retryCursor ||'):]
assert retry.index('retryJob = job;') < retry.index('continue;') < retry.index('finishJob(fBusy')
start = [driver.index(method) for method in methods]
bodies = '\n'.join(driver[at:driver.index('\n}', at) + 2] for at in start)
bodies = driver[driver.index('struct PackedRows {'):].split('\n};', 1)[0] + '\n};\n' + bodies
bodies = bodies.replace('__asm__ volatile("dsb sy" ::: "memory");', 'std::atomic_thread_fence(std::memory_order_seq_cst);')
main = r'''
using namespace gopcompose;

static void deferredOrdinaryAcquire()
{
  for (bool direct : {false, true}) {
    NativeGopDisplay d;
    d.fDirectEnabled = true;
    IOSurface base{.width = 3200, .height = 2136, .rowBytes = 12800, .memory = {2136 * 12800}};
    Job job{};
    job.kind = Job::kFull;
    job.base = &base;
    job.flip = job.fenced = job.surfaceAcquire = job.scanoutFamilyReady = job.scanoutFullscreen = true;
    job.scanoutActive = job.scanoutChanged = 1;
    job.fence = 1;
    job.serial = 1;
    base.seed = direct ? 1 : 0;
    job.scanout[0] = {d.producer, ioSurfaceMemory(&base), base.seed};
    d.ordinaryReady = false;
    bool flipped = false;
    assert(d.runDirectJob(job, true, false, flipped, nullptr, true));
    if (direct) {
      assert(d.frames == std::vector<uint32_t>{uint32_t(job.scanout[0].producer.issued)});   // the GPU's clock learns the producer
      assert(flipped && d.dpu.directFrames == 1 && d.ordinaryAcquires == 0);
      assert(d.restoreDirect());
    } else {
      assert(!flipped && !d.dpu.directFrames && d.ordinaryAcquires == 1 && !d.legacy);
      d.ordinaryReady = true;
      assert(d.runDirectJob(job, true, false, flipped, nullptr, true));
      assert(flipped && !d.dpu.directFrames && d.ordinaryAcquires == 2 && d.legacy == 1);
    }
  }
  std::puts("GOP lease route: 2 scenarios passed (real lease uses producer, refusal acquires ordinary surface before latch)");
}

void NativeGopDisplay::testDeferredAcquire()
{
  auto &d = *this;
  d.fDirectEnabled = d.fShotEnabled = true;
  IOSurface base{.width = 3200, .height = 2136, .rowBytes = 12800, .memory = {2136 * 12800}};
  Job job{};
  job.kind = Job::kFull;
  job.base = &base;
  job.flip = job.fenced = job.surfaceAcquire = job.scanoutFamilyReady = job.scanoutFullscreen = true;
  job.scanoutActive = job.scanoutChanged = 1;
  base.seed = 0;
  job.scanout[0] = {d.producer, ioSurfaceMemory(&base), base.seed}; // zero seed refuses the lease
  job.serial = job.fence = 1;
  const auto acquireStarted = mach_absolute_time();
  const auto acquire = d.acquireWorkerFence(job, gopfence::Route::tryLease);
  assert(acquire.deferred && !d.globalAcquires && !d.ordinaryAcquires);
  bool flipped = false, shown = false;
  d.scratch.drawAt = acquireStarted;
  d.fCapture.beginWrite();
  assert(d.runDirectJob(job, acquire.fence.retired, acquire.fence.covered, flipped, &shown, acquire.deferred));
  assert(flipped && shown && d.scratch.drawAt > acquireStarted && d.ordinaryAcquires == 1 && !d.globalAcquires);
  assert(d.fCapture.epoch & 1);
  d.fCapture.finishWrite();
  assert(d.fCapture.check(d.fCapture.epoch, true) == 0);
}

static void deferredCapture()
{
  NativeGopDisplay d;
  d.testDeferredAcquire();
  std::puts("GOP deferred acquire: one wait on the way to the composed frame, capture readable while waiting, wake timestamp after retirement");
}

static void retiredDesktopAfterGpuLoss()
{
  for (bool retiredByWait : {true, false}) {
    NativeGopDisplay d;
    IOSurface base{.width = 3200, .height = 2136, .rowBytes = 12800};
    Job desktop{};
    desktop.kind = Job::kFull;
    desktop.base = &base;
    desktop.fenced = desktop.flip = desktop.surfaceAcquire = true;
    desktop.fenceSequence = d.scratch.acquiredFence = 0x100000001ull;
    bool flipped = false;
    assert(d.runJob(desktop, retiredByWait, retiredByWait, &flipped, nullptr));
    assert(d.scratch.needStrictFence == !retiredByWait);
    Job refresh = desktop;
    refresh.refresh = refresh.last = true;
    refresh.fenced = false;
    d.fRefreshPolicy = kRefreshAlways;
    Job cursor{};
    cursor.kind = Job::kCursor;
    cursor.base = &base;
    if (!retiredByWait) {
      d.sequenceRetired = 0xffffffffu;
      d.gpuAnswers = false;
      const unsigned before = d.legacy;
      assert(d.runJob(cursor, true, false, &flipped, nullptr) && d.legacy == before);
      assert(d.runJob(refresh, true, false, &flipped, nullptr) && d.legacy == before && d.fUnfinished);
      d.gpuAnswers = true;
      d.sequenceRetired = desktop.fenceSequence;
      assert(d.runJob(refresh, true, false, &flipped, nullptr));
      assert(!d.scratch.needStrictFence);
    }
    d.gpuAnswers = false;
    const unsigned before = d.legacy;
    assert(d.runJob(cursor, true, false, &flipped, nullptr));
    assert(d.runJob(refresh, true, false, &flipped, nullptr));
    assert(!d.fUnfinished && d.legacy == before + 2 && !d.scratch.needStrictFence);
  }
  std::puts("GOP fence coverage: cursor and refresh continue after a covered desktop loses the GPU");
}

static void directLeaseDiagnostics()
{
  using gopdirect::LeaseFailure;
  using gopdirect::kLeaseFailureNames;
  constexpr auto lease = unsigned(gopdirect::Reason::lease);
  constexpr uint32_t width = 3200, height = 2136, pitch = 12800;
  std::vector<uint8_t> bytes(27983872);
  IOSurface base{.format = 0x26424741, .width = width, .height = height, .rowBytes = pitch,
                 .memory = {bytes.size(), bytes.data()}, .planes = 1, .compression = 2,
                 .plane = {width, height, 0, pitch, 4}};
  NativeGopDisplay d;
  d.fDirectEnabled = true;
  auto &stats = d.scratch.leaseStats;
  Job job{};
  job.kind = Job::kFull;
  job.base = &base;
  job.flip = job.fenced = job.scanoutFamilyReady = job.scanoutFullscreen = true;
  job.scanoutActive = job.scanoutChanged = 1;
  job.fence = 1;
  const auto submit = [&] {
    ++job.serial;
    job.scanout[0] = {d.producer, ioSurfaceMemory(&base), base.seed};
    bool flipped = false;
    assert(d.runDirectJob(job, true, true, flipped, nullptr));
  };
  for (unsigned i = 1; i < unsigned(LeaseFailure::cursorCurrent); ++i) {
    const auto reason = LeaseFailure(i);
    d.fGpu = reason == LeaseFailure::noService ? nullptr : &d.gpu;
    d.gpu.failPlatform = reason == LeaseFailure::platform;
    d.gpu.emptyLease = reason == LeaseFailure::emptyToken;
    // Exercise the actual zero-seed predicate. The other hardware-side outcomes
    // are supplied by the platform double at the same output argument.
    base.seed = reason == LeaseFailure::requestSeed ? 0 : 1;
    const uint32_t usage = reason == LeaseFailure::mappingWritable ? 1 : 0;
    d.gpu.refusal = i >= unsigned(LeaseFailure::requestNull) && i < unsigned(LeaseFailure::platform) &&
                    reason != LeaseFailure::requestSeed ? pianodisplay::LeaseDiagnostic{reason, usage}
                                                       : pianodisplay::LeaseDiagnostic{};
    submit();
    assert(!d.dpu.directFrames && d.fDirectRefused[lease] == i && d.fDirectFallbacks == i);
    for (unsigned field = 1; field < unsigned(LeaseFailure::count); ++field)
      assert(stats.counter(field) == (field <= i ? 1u : 0u));
    const auto last = stats.last();
    assert(last.values[0] == base.format && last.values[1] == unsigned(gopdirect::Layout::compressed));
    assert(last.values[2] == width && last.values[3] == height && last.values[4] == pitch && last.values[5] == usage);
  }
  assert(!d.gpu.acquisitions && d.dpu.base == &base);
  d.gpu.emptyLease = false;
  submit();
  assert(d.fDirectHits == 1 && d.gpu.acquisitions == 1 && d.dpu.directFrames == 1);
  job.kind = Job::kCursor;
  job.scanoutChanged = 2;
  job.scanoutFullscreen = false;
  d.gpu.leaseValid = false;
  submit();
  assert(stats.counter(unsigned(LeaseFailure::cursorCurrent)) == 1);
  assert(d.fDirectFallbacks == unsigned(LeaseFailure::count) - 1 && d.fDirectRefused[lease] == d.fDirectFallbacks);
  // The lease is over and the swap done: a copy of the frame is on the panel, not whatever the boot framebuffer held.
  assert(!base.lease.refs && d.dpu.keptFrames == 1 && !d.dpu.shadowFrames && d.dpu.bootFlips == 1);
  submit();
  assert(stats.counter(unsigned(LeaseFailure::cursorCurrent)) == 1);
  assert(d.fDirectFallbacks == unsigned(LeaseFailure::count) - 1); // awaiting a new base

  // Verify the existing name/order contract and enough room for every uint64
  // at maximum width using the sysctl handler itself.
  gFlipWithheldUncovered = d.fDirectHits = d.fDirectFallbacks = UINT64_MAX;
  std::fill(std::begin(d.fDirectRefused), std::end(d.fDirectRefused), UINT64_MAX);
  std::fill(std::begin(d.fDirectDpuRefused), std::end(d.fDirectDpuRefused), UINT64_MAX);
  stats.record(LeaseFailure::noService, {{UINT64_MAX, UINT64_MAX, UINT64_MAX, UINT64_MAX, UINT64_MAX, UINT64_MAX}});
  for (unsigned i = 1; i < unsigned(LeaseFailure::count); ++i)
    const_cast<uint64_t &>(stats.counter(i)) = UINT64_MAX;
  auto &pointer = d.scratch.composeCursor;
  pointer.moves = pointer.us = pointer.maxUs = UINT64_MAX;
  sysctl_req out;
  assert(!d.directStats(nullptr, &d, 0, &out) && out.row.back() == '\0');
  std::istringstream actual(out.row.substr(0, out.row.size() - 1));
  const auto field = [&](const std::string &name) {
    std::string token;
    assert(actual >> token);
    assert(token == name + "=18446744073709551615");
  };
  std::istringstream old("hits fallbacks flip-withheld-uncovered disabled layers roles z-order detach geometry color format "
    "bounds missing-fence pending-fence visibility hardware in-flight serial cursor slot-move seed lease "
    "dpu-off dpu-format dpu-planes dpu-size dpu-stride dpu-align dpu-memory dpu-slots dpu-clean dpu-latch dpu-fault "
    "dpu-underrun dpu-version dpu-paused dpu-plan dpu-fence dpu-stale dpu-indeterminate dpu-cursor dpu-scale");
  std::string word;
  while (old >> word)
    field(word);
  for (unsigned i = 1; i < unsigned(LeaseFailure::count); ++i)
    field(std::string("lease-") + kLeaseFailureNames[i]);
  for (const char *name : {"format", "layout", "width", "height", "stride", "usage"})
    field(std::string("lease-last-") + name);
  for (const char *name : {"compose-cursor-moves", "compose-cursor-us", "compose-cursor-max-us"})
    field(name);
  assert(!(actual >> word));
  gFlipWithheldUncovered = 0;
  std::printf("NativeGopDisplay lease diagnostics: %u causes, legacy sysctl prefix and full-width decimal suffix passed\n",
              unsigned(LeaseFailure::count) - 1);
}

// One swap through the role mapping and the pipeline, then the copy thread's cursor step for it.
static bool present(NativeGopDisplay &d, LayerRoles &roles, Pipeline &pipe, const SwapLayers &in, const SlotKind kinds[kLayers],
                    Job *presented = nullptr, bool covered = true, bool *uncoveredFlip = nullptr)
{
  LayerChange change;
  const auto job = pipe.swapJob(roles.resolve(in, kinds, &pipe.layers), true, 1, true, &change);
  if (presented) *presented = job;
  if (job.kind == Job::kNone) return false;
  Overlay o{};
  auto *glyph = static_cast<IOSurface *>(const_cast<void *>(job.overlay));
  if (glyph) {
    o.visible = true;
    o.x = job.x1;
    o.y = job.y1;
    o.glyph = {0, 0, int32_t(glyph->width), int32_t(glyph->height)};
  }
  const Rect onPanel = glyph ? Rect{job.x1, job.y1, int32_t(glyph->width), int32_t(glyph->height)} : Rect{};
  bool flipped = false;
  return d.runCursorJob(job, static_cast<IOSurface *>(const_cast<void *>(job.base)), glyph, o, onPanel, covered, flipped,
                        false, uncoveredFlip);
}

// WindowServer's own desktop surface is what the pipes fetch. The numbers are 3200x2136 in UBWC 5.0, not the code's own answer.
static void expectOwnTiles(const DpuModel &dpu, const IOSurface &desktop)
{
  const auto &f = dpu.scanned;
  assert(f.surface == &desktop && f.memory == &desktop.memory && f.format == kFormatBGRALossless && f.planes == 2);
  assert(f.offset == 139264 && f.rowBytes == 12800 && f.plane.dataBytes == 27443200 && f.offset + f.plane.dataBytes == 27582464);
  assert(!f.plane.metaOffset && f.plane.metaStride == 256 && f.plane.metaBytes == 139264);
  assert(f.plane.modifier == 0x0500000000000001ull && f.plane.seed == desktop.seed);
}

static void windowServerLosslessDesktop()
{
  std::vector<uint8_t> bytes(27983872, 0), decodedBytes(27340800, 0);
  IOSurface desktop{.format = 0x26424741, .width = 3200, .height = 2136, .rowBytes = 12800,
                    .memory = {bytes.size(), bytes.data()}, .planes = 1, .plane = {3200, 2136, 0, 12800, 4}};
  IOSurface rows{.memory = {decodedBytes.size(), decodedBytes.data()}};
  uint32_t server = 0;
  for (bool tiles : {false, true}) for (uint32_t compression : {0u, 1u, 2u}) for (bool glyph : {false, true}) for (bool client : {false, true}) {
    goptiles::desktop.want(tiles);
    goptiles::desktop.connected(++server);   // each WindowServer draws what the switch said when it came
    const bool compressed = tiles && compression;
    // The direct swap: one lease on the desktop, no offer to the GPU client whether or not one is there.
    desktop.compression = compression;
    gGpu = {.rows = client ? &rows : nullptr};
    NativeGopDisplay d;
    d.fDirectEnabled = true;
    IOSurface pointer;
    Job job{};
    job.base = &desktop;
    job.kind = Job::kFull;
    job.serial = job.fence = 1;
    job.flip = job.fenced = job.scanoutFamilyReady = job.scanoutFullscreen = true;
    job.scanoutActive = job.scanoutChanged = glyph ? 3 : 1;
    job.scanout[0] = {d.producer, ioSurfaceMemory(&desktop), desktop.seed};
    if (glyph) {
      job.overlay = &pointer;
      job.overlayChanged = true;
      job.scanout[1] = {d.producer, ioSurfaceMemory(&pointer), pointer.seed};
    }
    bool flipped = false;
    const auto before = desktop.lease.refs;
    assert(d.runDirectJob(job, true, false, flipped, nullptr, true));
    assert(flipped && d.fDirectNeedsShadow && d.dpu.directFrames == 1 && desktop.lease.refs == before + 2);
    assert(!gGpu.offers && !d.copies && d.fSwapTimeline->compressedShown == compressed && d.fLosslessFlips == 1);
    if (compressed) expectOwnTiles(d.dpu, desktop);
    else assert(d.dpu.scanned.surface == &desktop && !d.dpu.scanned.plane.modifier && d.dpu.scanned.format == kFormatBGRA &&
                d.dpu.scanned.planes == 1 && !d.dpu.scanned.offset);
    assert(d.restoreDirect() && desktop.lease.refs == before);
  }
  // The first direct frame after shadow may itself be held. A late shadow must retry retirement on the same serial,
  // without attempting to decode that leased backing or reporting the failed frame as shown.
  {
    NativeGopDisplay d;
    d.fDirectEnabled = true;
    d.dpu.holdDirect = d.dpu.stallShadow = true;
    Job job{};
    job.base = &desktop;
    job.kind = Job::kFull;
    job.serial = job.fence = 1;
    job.flip = job.fenced = job.scanoutFamilyReady = job.scanoutFullscreen = true;
    job.scanoutActive = job.scanoutChanged = 1;
    job.scanout[0] = {d.producer, ioSurfaceMemory(&desktop), desktop.seed};
    bool flipped = false, shown = false;
    assert(!d.runDirectJob(job, true, true, flipped, &shown));
    assert(d.fDirectNeedsShadow && desktop.lease.refs == 1 && d.dpu.scanned.plane.modifier);
    d.dpu.stallShadow = false;
    assert(d.runDirectJob(job, true, true, flipped, &shown));
    assert(!shown && !flipped && d.fUnfinished && !d.fDirectNeedsShadow && !desktop.lease.refs);
    assert(d.dpu.directFrames == 1 && d.dpu.shadowFrames == 2 && !d.copies && !d.legacy);
    assert(d.fDirectDpuRefused[kPianoDpuFlipIndeterminate] == 1);
  }
  constexpr uint32_t pixel = 0xff3267a2;
  std::memcpy(decodedBytes.data() + 27340800 - sizeof pixel, &pixel, sizeof pixel);
  const SlotKind kinds[kLayers] = {SlotKind::base, SlotKind::cursor};
  const auto swap = [&](NativeGopDisplay &d) {
    LayerRoles roles;
    Pipeline pipe;
    IOSurface arrow;
    return present(d, roles, pipe, {.mask = 3, .surface = {&desktop, &arrow}, .dirty = {}}, kinds);
  };
  // A CPU reader gets decoded rows, once per frame however often it reads; never the tiles, never the flags.
  const auto expectDesktop = [&](NativeGopDisplay &d) {
    gGpu = {.rows = &rows};
    for (unsigned read = 0; read < 2; ++read) {
      RowSource source;
      NativeGopDisplay::Mapped mapped{};
      assert(d.openSource(&desktop, &source, &mapped, true) && !d.scratch.frameHeld);
      assert(source.format == kFormatBGRA && source.width == 3200 && source.height == 2136 && source.rowBytes == 12800);
      assert(source.bytes == decodedBytes.data() && mapped.memory == &rows.memory);
      uint32_t line[3200] = {};
      const Tables tables{};
      composeRow(line, nullptr, 2135, 3199, 3200, &source, nullptr, {}, {}, tables);
      assert(line[3199] == pixel);
    }
    assert(gGpu.offers == 1 && gGpu.decoded == &desktop && rows.refs == 1);
    assert(gGpu.tiles.modifier == 0x0500000000000001ull && gGpu.tiles.offset == 139264 && gGpu.tiles.pitch == 12800 &&
           gGpu.tiles.bytes == 27443200 && !gGpu.tiles.flagsOffset && gGpu.tiles.flagsPitch == 256 && gGpu.tiles.flagsBytes == 139264);
    // Drawn again: the old rows are dropped. No client: the frame is held, nothing is read.
    ++desktop.seed;
    gGpu.rows = nullptr;
    RowSource source;
    NativeGopDisplay::Mapped mapped{};
    assert(!d.openSource(&desktop, &source, &mapped, true) && d.scratch.frameHeld && !rows.refs);
    d.scratch.frameHeld = false;
  };
  for (uint32_t compression : {1u, 2u}) {
    desktop.compression = compression;
    gGpu = {.rows = &rows};
    NativeGopDisplay shown;
    assert(swap(shown) && shown.fLosslessFlips == 1 && shown.dpu.compressedFrames == 1 && !gGpu.offers);
    expectOwnTiles(shown.dpu, desktop);

    // Written again under the offer: neither shown nor read, and the job stays.
    NativeGopDisplay stale;
    stale.dpu.staleNext = true;
    assert(!swap(stale) && stale.scratch.frameHeld && !stale.dpu.scanned.surface && !gGpu.offers);

    NativeGopDisplay refused;
    refused.fDirectEnabled = true;
    refused.dpu.refuseNext = true;
    assert(!swap(refused) && refused.fLosslessFlips == 0 && !refused.scratch.frameHeld);
    expectDesktop(refused);

    gFlipLossless = 0;
    NativeGopDisplay disabled;
    assert(!swap(disabled) && disabled.dpu.calls.empty() && disabled.fLosslessFlips == 0);
    expectDesktop(disabled);
    disabled.fDirectEnabled = true;
    expectDesktop(disabled);
    gFlipLossless = 1;

    desktop.tiled = true;
    NativeGopDisplay tiled;
    RowSource source;
    NativeGopDisplay::Mapped mapped{};
    assert(!swap(tiled) && tiled.dpu.calls.empty() && !tiled.dpu.compressedFrames && tiled.fLosslessFlips == 0);
    assert(!tiled.openSource(&desktop, &source, &mapped, true));
    desktop.tiled = false;
  }
  {
    // Boot 1: old pre-UBWC userland drew rows into CA's lossless-tagged surface and left no marker (mode 0x400 alone
    // is not proof). Boot 2: the Direct plugin marked the surface and the allocation is write-combined (mode 0x400).
    desktop.compression = 2;
    for (const auto &[mode, marked, tiles] : {std::tuple{0x400u, false, false}, {0u, true, false}, {0x400u, true, true}}) {
      desktop.cacheMode = mode;
      desktop.ubwcInitialized = marked;
      gGpu = {};
      NativeGopDisplay shown;
      assert(swap(shown) && shown.fLosslessFlips == 1 && shown.dpu.compressedFrames == tiles && !gGpu.offers);
      if (tiles) expectOwnTiles(shown.dpu, desktop);
      else {
        assert(!shown.dpu.calls.empty());
        const auto &f = shown.dpu.calls.back().frame;
        assert(f.surface == &desktop && f.format == kFormatBGRA && f.planes == 1 && !f.offset && f.rowBytes == 12800);
      }
    }
    desktop.cacheMode = 0x400;
    desktop.ubwcInitialized = true;
  }
  {
    // The boot cover keeps the logo WindowServer drew in tiles: PianoDpu's read decodes them.
    std::vector<uint8_t> boot(27340800, 0);
    gGpu = {.rows = &rows};
    NativeGopDisplay d;
    d.fScanout = boot.data();
    const auto save = [&] {
      return NativeGopDisplay::decodeBootArtwork(&d, &desktop, &desktop.memory,
                                                 {3200, 2136, desktop.seed, 139264, 12800, 27443200, 0, 256, 139264});
    };
    const auto whole = decodedBytes;
    for (unsigned y = 1004; y < 1132; ++y) for (unsigned x = 1536; x < 1664; ++x)
      std::memset(decodedBytes.data() + y * 12800 + x * 4, 0xf0, 4);
    assert(!save() && boot == decodedBytes && !rows.refs);
    ++desktop.seed;
    assert(NativeGopDisplay::decodeBootArtwork(&d, &desktop, &desktop.memory,
                                               {3200, 2136, desktop.seed - 1, 139264, 12800, 27443200, 0, 256, 139264}) == EBUSY);
    decodedBytes = whole;
    gGpu = {};
    assert(save() == EBUSY);
  }

  NativeGopDisplay rejected;
  RowSource source;
  NativeGopDisplay::Mapped mapped{};
  desktop.format = kFormatBGRA;
  assert(!rejected.openSource(&desktop, &source, &mapped, true));
  desktop.format = kFormatB3A8;
  desktop.planes = 2;
  assert(!rejected.openSource(&desktop, &source, &mapped, true));
  desktop.compression = 0;
  desktop.compression1 = 1;
  desktop.format = '420v';
  assert(!ioSurfaceLinear(&desktop, 2));
  std::puts("NativeGopDisplay: the desktop's own tiles scanned with no conversion, one decode for CPU readers, held and tiled refusal passed for compression types 1 and 2");
}

static void directDesktopWithCursor()
{
  NativeGopDisplay d;
  d.fDirectEnabled = true;
  Pipeline pipe;
  LayerRoles roles;
  uint8_t active = 0, ready = 0;
  ScanoutSource source[2]{};
  IOSurface a{.width = 3200, .height = 2136, .rowBytes = 12800, .memory = {2136 * 12800}};
  IOSurface b = a;
  d.fRelbufInfo = true;
  IOSurface arrow{.width = 512, .height = 512, .rowBytes = 2048, .memory = {1048576}};
  IOSurface oversized{.width = 513, .rowBytes = 2064, .memory = {264192}};
  Job job;
  const auto swap = [&](uint8_t mask, IOSurface *base, IOSurface *cursor, int32_t x) {
    const SwapLayers input{.mask = mask, .surface = {base, cursor}, .x1 = x, .y1 = 100, .dirty = {}};
    const auto classify = [](unsigned slot, const IOSurface *surface) {
      return surface ? slotKind(slot, surface->format, surface->width, surface->height, 3200, 2136) : SlotKind::none;
    };
    const SlotKind kinds[kLayers] = {classify(0, base), classify(1, cursor)};
    auto view = roles.resolve(input, kinds, &pipe.layers, mask);
    view.mask &= 3u;
    const auto changed = trackDirectSlots(view, roles.readyRoles(), true, active, ready);
    LayerChange change;
    job = pipe.swapJob(view, true, 1, true, &change);
    job.scanoutActive = active;
    job.scanoutChanged = changed;
    job.scanoutFullscreen = (changed & 1u) && job.base;
    job.scanoutFamilyReady = (active & ~ready) == 0;
    for (unsigned i = 0; i < 2; ++i) {
      if (changed & (1u << i)) {
        const auto *surface = static_cast<const IOSurface *>(view.surface[i]);
        source[i] = surface ? ScanoutSource{d.producer, ioSurfaceMemory(surface), surface->seed} : ScanoutSource{};
      }
      job.scanout[i] = source[i];
    }
    bool flipped = false, shown = false;
    assert(d.runDirectJob(job, true, true, flipped, &shown) && shown);
    return flipped;
  };
  const auto cursorReason = unsigned(gopdirect::Reason::cursor);
  assert(swap(3, &a, &arrow, 1577) && active == 3);
  assert(d.fRelbufInfoLatch == clockUs - 100 && d.fFrameInfoFlipTime == clockUs + 400);
  assert(d.fDirectHits == 1 && d.dpu.directFrames == 1 && !d.fDirectRefused[cursorReason] && !d.fDirectFallbacks);
  assert(d.dpu.base == &a && d.dpu.visible && d.dpu.surface == &arrow && a.lease.refs == 2);
  assert(!swap(2, nullptr, &arrow, 1701) && active == 3);
  assert(d.fRelbufInfoLatch == clockUs - 50 && d.fFrameInfoFlipTime == clockUs + 400);
  assert(d.fPlaneMoves == 1 && d.dpu.x == 1701 && d.dpu.base == &a && a.lease.refs == 2);
  assert(!swap(2, nullptr, nullptr, 1701) && active == 1 && !d.dpu.visible);
  assert(d.dpu.base == &a && a.lease.refs == 2 && d.fDirectHits == 1 && !d.fDirectFallbacks);
  assert(swap(3, &b, &arrow, 1000) && active == 3);
  assert(d.fDirectHits == 2 && !d.fDirectRefused[cursorReason] && !a.lease.refs && b.lease.refs == 2);
  assert(d.gpu.acquisitions == 2 && d.dpu.directFrames == 2 && !d.dpu.shadowFrames && !d.legacy && !d.copies);

  assert(!swap(3, &a, &oversized, 1000));
  assert(d.fDirectRefused[cursorReason] == 1 && d.fDirectFallbacks == 1 && d.copies == 1);
  assert(!d.dpu.base && !d.dpu.visible && d.dpu.shadowFrames == 1 && !a.lease.refs && !b.lease.refs);

  assert(swap(3, &a, &arrow, 850) && d.fDirectHits == 3 && a.lease.refs == 2);
  d.fDirectClosedThrough = job.serial;  // the GPU's detach closes this producer's swap stream
  bool flipped = false;
  assert(d.runDirectJob(job, true, true, flipped, nullptr));
  assert(d.dpu.shadowFrames == 1 && d.dpu.keptFrames == 1 && d.dpu.base == &a && !a.lease.refs && !d.fDirectNeedsShadow);   // the frame stays
  std::puts("NativeGopDisplay direct cursor: 3 leased desktop hits, cursor=0 for valid glyphs, move/hide and both lease owners retired");
}

// A desktop of another size than the panel (150 % and so on): its own surface on the pipes, the pointer on its plane.
static void scaledDesktopDirect()
{
  constexpr uint32_t kPitch = 12800, kRows = 2136;
  const auto geometryRefused = unsigned(gopdirect::Reason::geometry), formatRefused = unsigned(gopdirect::Reason::format);
  for (const auto [w, h] : {std::pair{3600u, 2403u}, {2800u, 1869u}, {2400u, 1602u}, {2000u, 1335u}}) {
    const uint64_t pitch = (w * 4 + 63) & ~63u;
    std::vector<uint8_t> image(pitch * h), boot(size_t(kPitch) * kRows, 0x77);
    for (uint32_t y = 0; y < h; ++y)
      for (uint32_t x = 0; x < w; ++x) {
        const uint32_t p = 0xff000020u | (x * 255 / (w - 1)) << 16 | (y * 255 / (h - 1)) << 8;
        std::memcpy(image.data() + y * pitch + x * 4, &p, 4);
      }
    IOSurface a{.width = w, .height = h, .rowBytes = pitch, .memory = {image.size(), image.data()}}, b = a, c = a, arrow;
    NativeGopDisplay d;
    IOLock lock;
    d.fCopyLock = &lock;
    d.fDirectEnabled = d.scalerTakes = true;
    d.fScanout = boot.data();
    d.tables.init();
    const auto black = [&] { return std::all_of(boot.begin(), boot.end(), [](uint8_t v) { return !v; }); };
    Job job{};
    bool flipped = false, shown = false;
    const auto frame = [&](IOSurface &base, int32_t x) {
      job = {};
      job.kind = Job::kFull;
      job.serial = d.fDirectLastAttempt + 1;
      job.base = &base;
      job.overlay = &arrow;
      job.x1 = x;
      job.y1 = 40;
      job.fence = 1;
      job.scaledWidth = w;
      job.scaledHeight = h;
      job.flip = job.fenced = job.scanoutFamilyReady = job.scanoutFullscreen = job.overlayChanged = true;
      job.scanoutActive = job.scanoutChanged = 3;
      job.scanout[0] = {d.producer, &base.memory, base.seed};
      job.scanout[1] = {d.producer, &arrow.memory, arrow.seed};
      flipped = shown = false;
    };
    const auto move = [&](int32_t x) {
      ++job.serial;
      job.kind = Job::kCursor;
      job.scanoutChanged = 2;
      job.scanoutFullscreen = false;
      job.x1 = x;
      flipped = shown = false;
    };
    const auto run = [&] { return d.runDirectJob(job, true, true, flipped, &shown); };

    // One picture after another, and the pointer between them.
    frame(a, 1577);
    assert(run() && flipped && shown && d.dpu.base == &a && d.dpu.x == 1577 && d.dpu.visible && a.lease.refs == 2);
    assert(d.dpu.scanned.format == kFormatBGRA && d.dpu.scanned.rowBytes == pitch && !d.dpu.scanned.plane.modifier);
    move(1701);
    assert(run() && !flipped && shown && d.dpu.x == 1701 && d.dpu.base == &a && d.fPlaneMoves == 1);
    frame(b, 1702);
    assert(run() && flipped && d.dpu.base == &b && !a.lease.refs && d.fDirectHits == 2 && !d.packed && !d.copies && !d.fDirectFallbacks);

    // PianoDpu refuses one: that one is packed and says why, the next one is on the pipes again.
    frame(a, 1703);
    d.dpu.refuseDirect = kPianoDpuFlipScale;
    assert(run() && !flipped && shown && d.packed == 1 && !b.lease.refs && !a.lease.refs && d.fScaledPixels && !d.fCursorPlaneShown);
    assert(d.fDirectDpuRefused[kPianoDpuFlipScale] == 1 && d.fDirectFallbacks == 1 && d.fDirectHits == 2 && !d.copies);
    move(1704);
    assert(run() && shown && d.packed == 2 && !d.dpu.base);   // no surface on the pipes: the copy again, with the pointer
    frame(b, 1705);
    assert(run() && flipped && d.dpu.base == &b && d.dpu.visible && !d.fScaledPixels && d.fDirectHits == 3 && d.packed == 2);
    assert(black() && "a revert reads the boot framebuffer in the panel's own rows");

    // Other pixels than the scaler reads, and a part of the panel: packed, under their own names.
    frame(a, 1706);
    a.format = 'RGhA';
    assert(run() && d.packed == 3 && d.fDirectRefused[formatRefused] == 1);
    a.format = kFormatBGRA;
    frame(a, 1707);
    assert(run() && flipped && d.fDirectHits == 4 && !d.fDirectRefused[geometryRefused]);

    // A change of the rate: the lease ends and the frame stays, the pointer still moves on its plane, the next frame is direct.
    assert(d.keepDirect() && d.dpu.base == &a && !a.lease.refs && d.fPanel.flipped);
    move(1800);
    job.scanout[0].seed = a.seed;
    assert(run() && shown && !flipped && d.dpu.x == 1800 && d.dpu.base == &a && d.packed == 3);
    d.fRefreshPolicy = kRefreshOff;
    frame(c, 1801);
    assert(run() && flipped && d.dpu.base == &c && d.fDirectHits == 5 && d.packed == 3);

    // A frame the GPU has not finished: its producer gets the surface on the panel back, whose picture stays, in the panel's pixels.
    assert(d.releasePanelSurface() && !c.lease.refs && !d.dpu.base && !d.fPanel.flipped);
    for (uint32_t y : {0u, 700u, 1400u, kRows - 1})
      for (uint32_t x : {0u, 1599u, 1600u, 3199u}) {
        const uint8_t *p = boot.data() + size_t(y) * kPitch + x * 4;
        assert(std::abs(int(p[2]) - int(x * 255 / 3199)) <= 2 && std::abs(int(p[1]) - int(y * 255 / (kRows - 1))) <= 2 && p[0] == 0x20);
      }
    d.fDirectAwaitingBase = false;
    // The desktop goes back to the panel's own size while a packed one is shown: composed once, then direct.
    d.fScaledPixels = true;
    IOSurface own{.width = 3200, .height = 2136, .rowBytes = kPitch, .memory = {size_t(kPitch) * kRows}};
    frame(own, 1802);
    job.scaledWidth = job.scaledHeight = 0;
    const auto hits = d.fDirectHits;
    assert(run() && d.fDirectHits == hits);
    d.fScaledPixels = false;
    frame(own, 1803);
    job.scaledWidth = job.scaledHeight = 0;
    assert(run() && flipped && d.fDirectHits == hits + 1 && d.dpu.base == &own);
    assert(d.restoreDirect());
  }
  std::puts("NativeGopDisplay scaled desktops: 4 sizes direct with the pointer's plane, one refused frame packed and back, rate change, unfinished frame");
}

// The same desktops as the tiles Metal drew (W-463): the surface itself on the pipes, rows from the GPU for a CPU reader alone.
static void scaledDesktopTiles()
{
  struct Case { uint32_t w, h; uint64_t pitch, data, metaPitch, meta; };   // Linux's sizes of a UBWC frame (dpu_formats.c)
  goptiles::desktop.want(true);
  goptiles::desktop.connected(9001);
  for (const Case &c : {Case{3600, 2403, 14592, 35254272, 256, 155648}, {2800, 1869, 11264, 21086208, 192, 94208},
                        {2400, 1602, 9728, 15720448, 192, 81920}, {2000, 1335, 8192, 11010048, 128, 45056}})
    for (const bool room : {true, false}) {   // false: the surface is a page too small, and both ends see rows
      const uint64_t bytes = c.meta + c.data - (room ? 0 : 4096), pitch = c.w * 4ull;
      std::vector<uint8_t> image(bytes), decoded(pitch * c.h, 0x5a);
      IOSurface a{.format = kFormatBGRALossless, .width = c.w, .height = c.h, .rowBytes = pitch, .memory = {bytes, image.data()},
                  .planes = 1, .compression = 2, .plane = {c.w, c.h, 0, pitch, 4}}, b = a, arrow;
      IOSurface rows{.memory = {decoded.size(), decoded.data()}};
      gGpu = {.rows = &rows, .width = c.w, .height = c.h};
      NativeGopDisplay d;
      IOLock lock;
      d.fCopyLock = &lock;
      d.fDirectEnabled = d.scalerTakes = true;
      unsigned serial = 0;
      for (IOSurface *base : {&a, &b, &a}) {
        Job job{};
        job.kind = Job::kFull;
        job.serial = ++serial;
        job.base = base;
        job.overlay = &arrow;
        job.x1 = 1577;
        job.y1 = 40;
        job.fence = 1;
        job.scaledWidth = c.w;
        job.scaledHeight = c.h;
        job.flip = job.fenced = job.scanoutFamilyReady = job.scanoutFullscreen = job.overlayChanged = true;
        job.scanoutActive = job.scanoutChanged = 3;
        job.scanout[0] = {d.producer, &base->memory, base->seed};
        job.scanout[1] = {d.producer, &arrow.memory, arrow.seed};
        bool flipped = false, shown = false;
        assert(d.runDirectJob(job, true, true, flipped, &shown) && flipped && shown && d.dpu.base == base && d.dpu.visible);
        const auto &f = d.dpu.scanned;
        assert(f.surface == base && f.memory == &base->memory);
        if (room)
          assert(f.format == kFormatBGRALossless && f.planes == 2 && f.offset == c.meta && f.rowBytes == c.pitch && !f.plane.metaOffset &&
                 f.plane.modifier == 0x0500000000000001ull && f.plane.metaStride == c.metaPitch && f.plane.metaBytes == c.meta &&
                 f.plane.dataBytes == c.data && f.plane.seed == base->seed);
        else
          assert(f.format == kFormatBGRA && f.planes == 1 && !f.offset && f.rowBytes == pitch && !f.plane.modifier);
      }
      assert(d.fDirectHits == 3 && !d.fDirectFallbacks && !d.packed && !d.copies && !gGpu.offers);
      assert(d.fSwapTimeline->compressedShown == (room ? 3u : 0u) && d.keepDirect());
      // The packed copy, for a picture the pipes did not take, reads rows of the desktop's own size.
      RowSource source;
      NativeGopDisplay::Mapped mapped{};
      if (!room) image.assign(image.size(), 0x5a);
      assert(d.openSource(&b, &source, &mapped, true) && source.width == c.w && source.height == c.h && source.rowBytes == pitch);
      assert(source.format == kFormatBGRA && source.bytes == (room ? decoded.data() : image.data()) && gGpu.offers == (room ? 1u : 0u));
      if (room) {
        assert(gGpu.decoded == &b && gGpu.tiles.offset == c.meta && gGpu.tiles.pitch == c.pitch && gGpu.tiles.flagsPitch == c.metaPitch);
        gGpu.rows = nullptr;   // nobody decodes: the picture is held for another try, never read as rows
        ++b.seed;
        assert(!d.openSource(&b, &source, &mapped, true) && d.scratch.frameHeld);
        // The frame on the panel: it stays until its rows are there, then its copy fills the panel.
        assert(!d.releasePanelSurface() && d.dpu.base == &a && d.fPanel.flipped && !d.dpu.bootFlips);
        gGpu.rows = &rows;
      }
      assert(d.releasePanelSurface() && !d.dpu.base && !d.fPanel.flipped && d.dpu.bootFlips == 1);
      for (size_t at : {size_t(0), size_t(700) * 12800 + 6400, size_t(2135) * 12800 + 12796})
        assert(d.fScanout[at] == 0x5a && d.fScanout[at + 1] == 0x5a && d.fScanout[at + 2] == 0x5a);
      assert(d.restoreDirect());
    }
  gGpu = {};
  std::puts("NativeGopDisplay scaled desktops: the tiles of 4 sizes direct, rows where the surface has no room, one decode for a CPU reader");
}

// A frame that gets no lease is composed under the direct one before it, and the pointer moves on its plane meanwhile. The plane stays
// over the composed picture, which has no pointer of its own. The boot framebuffer has its last whole picture until the new one is whole.
static void pointerDuringFallback()
{
  enum class Frame { still, moves, image, ordered };      // what the frame's swap says of the pointer
  enum class During { nothing, move, write, writeMove, lose };   // what happens while its rows are copied
  enum Outcome { kept, baked, redrawn, refused, aborted };
  const struct Case {
    const char *name;
    Frame frame;
    During during;
    unsigned stale, abort;
    bool refuseMove, stall;
    Outcome outcome;
    bool owed;
    int32_t x;
  } cases[] = {
    {"still", Frame::still, During::nothing, 0, 0, false, false, kept, false, 400},
    {"moved meanwhile", Frame::still, During::move, 0, 0, false, false, kept, false, 900},
    {"the frame's own place, no look", Frame::moves, During::nothing, 0, 0, false, false, kept, false, 600},
    {"the frame's own place, then a look", Frame::moves, During::move, 0, 0, false, false, kept, false, 900},
    {"the picture waits for its latch", Frame::moves, During::move, 0, 0, false, true, kept, false, 900},
    {"another picture of the pointer", Frame::image, During::nothing, 0, 0, false, false, baked, false, 600},
    {"a swap with both", Frame::ordered, During::nothing, 0, 0, false, false, baked, false, 600},
    {"the plane went with the direct frame", Frame::still, During::lose, 0, 0, false, false, redrawn, true, 0},
    {"its place was refused", Frame::moves, During::nothing, 0, 0, true, false, redrawn, true, 0},
    {"written under the rows", Frame::still, During::write, 1, 0, false, false, refused, true, 400},
    {"written under the rows, moved", Frame::still, During::writeMove, 1, 0, false, false, refused, true, 900},
    {"a layer that cannot be read", Frame::still, During::move, 1, 0, false, false, refused, false, 900},
    {"no memory for the rows", Frame::still, During::move, 0, 1, false, false, aborted, false, 900},
  };
  constexpr uint8_t last = 0xa5;
  for (const Case &c : cases) {
    NativeGopDisplay d;
    d.fDirectEnabled = true;
    std::vector<uint8_t> panel(size_t(2136) * 12800, last);
    const auto untouched = panel;
    d.fScanout = panel.data();
    IOSurface a{.width = 3200, .height = 2136, .rowBytes = 12800, .memory = {2136 * 12800}};
    IOSurface b = a;
    IOSurface arrow{.width = 64, .height = 64, .rowBytes = 256, .memory = {16384}};
    a.seed = b.seed = arrow.seed = 3;
    Job job{};
    bool shown = false;
    const auto run = [&] {
      bool flipped = false;
      shown = false;
      const bool settled = d.runDirectJob(job, true, true, flipped, &shown);
      assert(!flipped || d.dpu.base == job.base);
      return settled;
    };
    const auto frame = [&](IOSurface &base, int32_t x) {
      job.kind = Job::kFull;
      ++job.serial;
      job.base = &base;
      job.overlay = &arrow;
      job.x1 = x;
      job.y1 = 300;
      job.flip = job.scanoutFamilyReady = job.scanoutFullscreen = true;
      job.scanoutActive = job.scanoutChanged = 3;
      job.scanout[0] = {d.producer, ioSurfaceMemory(&base), base.seed};
      job.scanout[1] = {d.producer, ioSurfaceMemory(&arrow), arrow.seed};
      return run();
    };
    job.overlayChanged = true;
    assert(frame(a, 400) && shown && d.dpu.directFrames == 1 && d.fDirectNeedsShadow && !d.copies);
    d.gpu.refusal = {pianodisplay::LeaseFailure::lockedRingBusy};
    d.staleCopy = c.stale;
    d.abortCopy = c.abort;
    d.dpu.refuseNext = c.refuseMove;
    d.dpu.stallShadow = c.stall;
    const bool live = c.outcome != baked;
    d.duringCopy = [&] {
      assert(panel == untouched && d.dpu.base == &a && d.dpu.visible && !d.dpu.shadowFrames);
      assert(d.scratch.composeCursor.active == live && bool(d.scratch.shadow.overlay) == !live);
      if (c.during == During::write || c.during == During::writeMove) ++b.seed;
      if (c.during == During::lose) d.dpu.visible = false;
      if (c.during == During::move || c.during == During::writeMove) {   // showWaitingCursor and acceptCursor: the plane, then the frame's job
        job.x1 = 900;
        auto move = job;
        move.kind = Job::kCursor;
        assert(d.runCursorPosition(move));
        job.overlayChanged = false;
      }
    };
    job.overlayChanged = c.frame != Frame::still;
    job.cursorPositionOnly = c.frame == Frame::moves || c.frame == Frame::ordered;
    job.ordered = c.frame == Frame::ordered;
    bool settled = frame(b, c.frame == Frame::still ? 400 : 600);
    assert(d.copies == 1 && d.pointerCouldMove == unsigned(live) && !d.scratch.composeCursor.active && !d.legacy && !b.lease.refs);
    if (c.stall || c.outcome == aborted) {   // the job comes again, the direct frame is still on the panel
      assert(!settled && !shown && d.fDirectNeedsShadow && d.dpu.base == &a && a.lease.refs && d.dpu.visible && d.dpu.x == c.x && !d.fUnfinished);
      assert(c.stall || panel == untouched);
      d.dpu.stallShadow = false;
      d.abortCopy = 0;
      d.duringCopy = nullptr;
      settled = run();
      assert(d.copies == (c.stall ? 1u : 2u) && !d.scratch.composeCursor.active);
    }
    if (!settled || shown != (c.outcome != refused) || d.fUnfinished != c.owed || d.fUnfinishedJobs != unsigned(c.owed)) {
      std::printf("pointer during a fallback, '%s': settled %d, shown %d, owed %d\n", c.name, settled, shown, d.fUnfinished);
      std::abort();
    }
    assert(!d.fDirectNeedsShadow && !a.lease.refs && !d.scratch.composeCursor.active);
    if (c.outcome == refused) {   // none of b's half-made rows: the last whole picture, or black where it cannot be had
      assert(!d.dpu.shadowFrames && d.dpu.bootFlips == 1 && !d.fPanel.current && d.fDirectAwaitingBase == !c.owed);
      assert(std::all_of(panel.begin(), panel.end(), [&](uint8_t v) { return v == 0 || v == last; }));
    } else {
      assert(d.dpu.shadowFrames == (c.stall ? 2u : 1u) && !d.fDirectAwaitingBase && d.fPanel.current == !c.owed);
      assert(std::all_of(panel.begin(), panel.end(), [&](uint8_t v) { return v == d.copies; }));
    }
    // One pointer at any time: the plane, or the one in the picture.
    const bool plane = c.outcome != baked && c.outcome != redrawn;
    assert(d.fCursorPlaneShown == plane && d.dpu.visible == (plane || c.refuseMove));
    assert(!plane || (d.dpu.x == c.x && d.fPanel.cursor.empty()));
    assert(c.outcome != baked || d.fPanel.cursor == (Rect{c.x, 300, 64, 64}));
  }
  std::printf("GOP pointer during a fallback: %zu cases (kept on its plane, moved, baked, lost, written, unreadable, late, no memory)\n",
              std::size(cases));
}

static void directBootCover()
{
  using gopbootcover::State;
  constexpr uint32_t width = 3200, height = 2136, row = width * 4;
  std::vector<uint8_t> artwork(row * height), dark(row * height), scene(row * height, 80), gop(row * height);
  for (uint32_t y = height / 2 - 64; y < height / 2 + 64; ++y)
    std::fill_n(artwork.data() + y * row + 4 * (width / 2 - 64), 128 * 4, 240);
  const auto surface = [](const std::vector<uint8_t> &bytes) {
    return IOSurface{.width = width, .height = height, .rowBytes = row, .memory = {bytes.size(), bytes.data()}};
  };
  auto logo = surface(artwork);
  auto blank = surface(dark);
  auto login = surface(scene);
  uint64_t serial = 0;
  const auto submit = [&](NativeGopDisplay &d, IOSurface &base, bool refresh = false) {
    Job job{};
    job.kind = Job::kFull;
    job.serial = ++serial;
    job.base = &base;
    job.fenced = !refresh;
    job.fence = static_cast<uint32_t>(serial);
    job.refresh = refresh;
    job.scanoutFullscreen = true;
    job.scanoutActive = job.scanoutChanged = 1;
    job.scanoutFamilyReady = true;
    job.scanout[0] = {d.producer, ioSurfaceMemory(&base), base.seed};
    bool flipped = false, shown = false;
    assert(d.runDirectJob(job, true, !refresh, flipped, &shown));
    assert(flipped == shown);
    return shown;
  };
  const auto arm = [&](NativeGopDisplay &d) {
    clockUs = 10000000;
    d.fScanout = gop.data();
    d.fDirectEnabled = pianoDpuDirectEnabled(kPianoDpuDirectDefault, false, false);
    assert(d.fDirectEnabled);
    d.scratch.bootCover.enabled = true;
  };
  const auto showLogo = [&](NativeGopDisplay &d) {
    arm(d);
    assert(submit(d, logo));
    assert(d.scratch.bootCover.beganUs == clockUs && !d.scratch.bootCover.coveredUs);
    assert(d.dpu.base == &logo && d.legacy == 1 && d.gpu.acquisitions == 0);
  };
  const auto hold = [&](NativeGopDisplay &d) {
    assert(!submit(d, blank));
    assert(d.scratch.bootCover.coveredUs == clockUs && d.fUnfinished);
    assert(d.fFrameCovered && d.fNeedFenced && d.scratch.needFence == serial);
    assert(d.dpu.base == nullptr && d.dpu.scanoutReads == 1 && d.dpu.bootFlips == 1 && gop == artwork);
    assert(!d.gpu.acquisitions && !d.fDirectHits && !d.fDirectFallbacks && !d.fDirectLastAttempt);
  };
  const auto expectDirect = [&](NativeGopDisplay &d, IOSurface &base, uint64_t hits = 1) {
    assert(submit(d, base));
    assert(!d.scratch.bootCover.enabled && !d.scratch.bootCover.coveredUs && !d.fUnfinished);
    assert(d.dpu.base == &base && d.gpu.acquisitions == hits && d.fDirectHits == hits && !d.fDirectFallbacks);
  };
  {
    NativeGopDisplay d;
    showLogo(d);
    ++clockUs;
    hold(d);
    const auto heldSince = clockUs++;
    assert(!submit(d, logo) && !submit(d, blank));
    assert(!d.gpu.acquisitions && d.dpu.scanoutReads == 1 && gop == artwork && d.scratch.bootCover.coveredUs == heldSince);
    expectDirect(d, login);
    expectDirect(d, blank, 2);
    assert(d.restoreDirect());
  }
  {
    NativeGopDisplay d;
    showLogo(d);
    ++clockUs;
    hold(d);
    clockUs += State::kCoverWindowUs - 1;
    assert(!submit(d, blank, true) && d.fUnfinished && !d.gpu.acquisitions);
    ++clockUs;
    assert(submit(d, blank, true) && !d.scratch.bootCover.enabled && !d.fUnfinished && d.legacy == 2);
    expectDirect(d, login);
    assert(d.restoreDirect());
  }
  {
    NativeGopDisplay d;
    showLogo(d);
    clockUs += State::kBootWindowUs - 2;
    hold(d);
    ++clockUs;
    assert(!submit(d, blank) && !d.gpu.acquisitions);
    ++clockUs;
    expectDirect(d, blank);
    assert(d.restoreDirect());
  }
  {
    NativeGopDisplay d;
    showLogo(d);
    ++clockUs;
    hold(d);
    d.scratch.bootCoverInterrupted = true;
    expectDirect(d, blank);
    assert(d.restoreDirect());
  }
  {
    NativeGopDisplay d;
    gop = artwork;
    arm(d);
    assert(!submit(d, blank) && d.scratch.bootCover.coveredUs == clockUs);
    assert(!d.dpu.scanoutReads && !d.dpu.bootFlips && !d.gpu.acquisitions);
    ++clockUs;
    assert(submit(d, logo) && d.scratch.bootCover.enabled && !d.scratch.bootCover.coveredUs);
    assert(d.dpu.base == &logo && !d.gpu.acquisitions);
    expectDirect(d, login);
    assert(d.restoreDirect());
  }
  std::puts("NativeGopDisplay direct boot cover: 5 scenarios passed (scene, hold expiry with refresh, boot deadline, display-off, artwork resumed)");
}

// The tick after a dropped direct frame draws the desktop: neither path waits for another base swap.
static void drawnByRetry(NativeGopDisplay &d, const Job &dropped)
{
  assert(d.fUnfinished && d.fUnfinishedJobs == 1 && !d.fPanel.current);
  Job retry = dropped;
  retry.refresh = retry.last = true;
  retry.fenced = false;
  d.fRefreshPolicy = kRefreshUncovered;
  bool flipped = false;
  const unsigned before = d.legacy;
  assert(d.runDirectJob(retry, true, false, flipped, nullptr) && d.legacy == before + 1 && !d.fUnfinished);
}

static void uncoveredCombinedFrame()
{
  NativeGopDisplay d;
  LayerRoles roles;
  Pipeline pipe;
  IOSurface desktop{.format = 'BGRA', .width = 3200, .height = 2136, .rowBytes = 12800}, arrow;
  const SlotKind kinds[kLayers] = {SlotKind::base, SlotKind::cursor};
  Job job;
  bool withheld = false;
  assert(!present(d, roles, pipe, {.mask = 3, .surface = {&desktop, &arrow}, .x1 = 10, .y1 = 10, .dirty = {}}, kinds,
                  &job, false, &withheld));
  assert(job.kind == Job::kFull && withheld && d.dpu.calls.empty() && !d.fPanel.flipped && !d.fLosslessFlips);
  for (bool direct : {false, true}) {
    NativeGopDisplay shown;
    IOLock lock;
    shown.fCopyLock = &lock;
    shown.fDirectEnabled = shown.fDirectNeedsShadow = direct;
    shown.fPanel.flipped = shown.fCursorPlaneShown = shown.dpu.visible = true;
    if (direct) {
      shown.dpu.lease = &desktop.lease;
      desktop.lease.retain();
    }
    shown.dpu.surface = &arrow;
    shown.dpu.seed = arrow.seed;
    shown.scratch.cursorHoldImage = {&arrow, &arrow.memory, arrow.seed, {0, 0, 64, 64}};
    job.fenced = job.cursorPositionOnly = true;
    job.fence = 7;
    bool flipped = false;
    assert(direct ? shown.runDirectJob(job, false, false, flipped, nullptr)
                  : shown.runJob(job, false, false, &flipped, nullptr));
    assert(!flipped && shown.fCursorPlaneShown && shown.dpu.visible && shown.scratch.cursorHoldImage.surface == &arrow);
    assert(shown.dpu.bootFlips == 1 && !shown.dpu.shadowFrames);
    auto move = job;
    move.kind = Job::kCursor;
    assert(shown.runCursorPosition(move) && shown.dpu.x == move.x1 && shown.dpu.y == move.y1 && shown.dpu.visible);
    drawnByRetry(shown, job);
  }
  std::puts("NativeGopDisplay cursor path: an uncovered combined frame is withheld before any DMA4/DPU call");
}

static void refusedFinalMove()
{
  NativeGopDisplay d;
  IOLock lock;
  d.fCopyLock = &lock;
  LayerRoles roles;
  Pipeline pipe;
  IOSurface desktop{.width = 3200, .height = 2136, .rowBytes = 12800}, arrow;
  const SlotKind kinds[kLayers] = {SlotKind::base, SlotKind::cursor};
  assert(present(d, roles, pipe, {.mask = 3, .surface = {&desktop, &arrow}, .x1 = 10, .y1 = 11, .dirty = {}}, kinds));
  assert(d.scratch.cursorHoldImage.surface == &arrow);

  LayerChange change;
  auto move = pipe.swapJob({.mask = 2, .surface = {nullptr, &arrow}, .x1 = 44, .y1 = 55, .dirty = {}},
                          false, 0, true, &change);
  move.cursorPositionOnly = true;
  const auto serial = move.serial;
  d.dpu.refuseNext = true;
  assert(!d.runCursorPosition(move));
  assert(d.dpu.x == 10 && d.dpu.y == 11 && !d.scratch.cursorHoldImage.surface);
  d.issuedFence = 7;
  d.prepareCursorRetry(move);
  assert(!move.cursorPositionOnly && move.kind == Job::kCursor && move.overlayChanged && move.serial == serial);
  assert(move.fenced && move.fence == 7 && move.x1 == pipe.layers.x1 && move.y1 == pipe.layers.y1);
  Overlay overlay;
  assert(d.overlayOf(&arrow, move.x1, move.y1, &overlay));
  bool flipped = false;
  assert(d.runCursorJob(move, &desktop, &arrow, overlay, overlayOnPanel(overlay, 3200, 2136), true, flipped));
  assert(!flipped && d.dpu.x == 44 && d.dpu.y == 55 && d.scratch.cursorHoldImage.surface == &arrow);
  std::puts("NativeGopDisplay cursor path: refused final move replayed at the pipe position");
}

// An invalidated combined job publishes neither the stale base nor its
// position. A subsequent valid move may still use the held image.
static void stalePairDoesNotMove()
{
  for (bool stale : {false, true}) {
    NativeGopDisplay d;
    IOLock lock;
    d.fCopyLock = &lock;
    d.fDirectEnabled = d.fCursorPlaneShown = d.dpu.visible = true;
    IOSurface base{.width = 3200, .height = 2136, .rowBytes = 12800, .memory = {2136 * 12800}}, arrow;
    d.dpu.surface = &arrow;
    d.dpu.seed = arrow.seed;
    d.scratch.cursorHoldImage = {&arrow, &arrow.memory, arrow.seed, {0, 0, 128, 128}};
    Job job{};
    job.kind = Job::kFull;
    job.base = &base;
    job.overlay = &arrow;
    job.x1 = 44;
    job.y1 = 55;
    job.flip = job.fenced = job.surfaceAcquire = job.scanoutFamilyReady = job.scanoutFullscreen = true;
    job.overlayChanged = job.cursorPositionOnly = true;
    job.scanoutActive = 3;
    job.scanoutChanged = 1;
    job.fence = 1;
    job.serial = 1;
    job.scanout[0] = {d.producer, ioSurfaceMemory(&base), base.seed};
    job.scanout[1] = {d.producer, ioSurfaceMemory(&arrow), arrow.seed};
    if (stale) ++base.seed;
    bool flipped = false;
    assert(d.runDirectJob(job, true, false, flipped, nullptr, true));
    assert(flipped == !stale && !d.ordinaryAcquires);
    if (stale) {
      assert(!d.dpu.directFrames && d.dpu.calls.empty() && d.scratch.cursorHoldImage.surface == &arrow);
      job.kind = Job::kCursor;
      assert(d.runCursorPosition(job));
    } else {
      assert(d.dpu.directFrames == 1);
    }
    assert(d.dpu.x == 44 && d.dpu.y == 55);
    if (stale) drawnByRetry(d, job);
    assert(stale || d.restoreDirect());
  }
}

// A recovery gave up the job that drew the surface. Its producer's fence passes, and no lease, flip or refresh shows the surface.
static void discardedWriterTakesNoLease()
{
  for (bool lost : {false, true}) {
    NativeGopDisplay d;
    IOLock lock;
    d.fCopyLock = &lock;
    d.fDirectEnabled = true;
    IOSurface base{.width = 3200, .height = 2136, .rowBytes = 12800, .memory = {2136 * 12800}};
    Job job{};
    job.kind = Job::kFull;
    job.base = &base;
    job.flip = job.fenced = job.surfaceAcquire = job.scanoutFamilyReady = job.scanoutFullscreen = true;
    job.scanoutActive = job.scanoutChanged = 1;
    job.fence = 1;
    job.serial = 1;
    job.scanout[0] = {d.producer, ioSurfaceMemory(&base), base.seed};
    d.discarded = lost;
    bool flipped = false;
    d.runDirectJob(job, true, false, flipped, nullptr, true);
    assert(flipped == !lost && d.dpu.directFrames == !lost);
    assert((d.scratch.acquiredFence == NativeAdrenoSurfaceFenceNever) == lost);
    assert(!d.legacy && (lost || d.restoreDirect()));
  }
}

static void shadowFallbackInvalidatesHeldCursor()
{
  {
    NativeGopDisplay d;
    IOLock lock;
    IOSurface arrow;
    d.fCopyLock = &lock;
    d.fCursorPlaneShown = d.dpu.visible = true;
    d.scratch.cursorHoldImage = {&arrow, &arrow.memory, arrow.seed, {0, 0, 64, 64}};
    d.fDirectNeedsShadow = true;
    assert(d.restoreDirect());
    assert(!d.fCursorPlaneShown && !d.scratch.cursorHoldImage.surface);
  }
}

static void scaledArrow()
{
  NativeGopDisplay d;
  IOLock lock;
  d.fCopyLock = &lock;
  d.fPanel.flipped = true;
  // The transparent blue next to an opaque red must not leak into the edge.
  uint32_t pixels[] = {0, 0xffff0000, 0x000000ff, 0};
  IOSurface arrow{.width = 4, .height = 1, .rowBytes = 16,
                  .memory = {sizeof pixels, reinterpret_cast<const uint8_t *>(pixels)}};
  Job j;
  j.kind = Job::kCursor;
  j.flip = j.overlayChanged = true;
  j.overlay = &arrow;
  j.x1 = 100;
  j.y1 = 20;
  j.cursor = {{1, 0, 2, 1}, 3, 5};
  Overlay o;
  bool flipped = false;
  auto draw = [&] {
    assert(d.overlayOf(&arrow, j.x1, j.y1, &o, j.cursor));
    return d.runCursorJob(j, nullptr, &arrow, o, overlayOnPanel(o, 3200, 2136), true, flipped);
  };
  assert(draw() && !flipped && d.tiles.size() == 1 && d.dpu.surface == &d.tiles.front());
  assert(d.scratch.cursorHoldImage.surface == &arrow && d.scratch.cursorHoldImage.geometry == j.cursor);
  const auto &tile = d.tiles.front();
  assert(tile.width == 3 && tile.height == 5 && tile.rowBytes == 64);
  auto sample = [&](unsigned y) { return reinterpret_cast<const uint32_t *>(tile.memory.bytes + y * tile.rowBytes); };
  assert(sample(0)[0] == 0xffff0000 && sample(3)[1] == 0x80ff0000 && sample(4)[2] == 0);
  j.x1 = 150;
  j.cursorPositionOnly = true;
  assert(d.runCursorPosition(j) && d.tiles.size() == 1 && d.dpu.x == 150);
  ++arrow.seed;
  pixels[1] = 0xff00ff00;
  assert(!d.runCursorPosition(j) && d.tiles.size() == 1);
  j.cursorPositionOnly = false;
  d.dpu.refuseNext = true;
  assert(!draw() && d.tiles.size() == 2 && sample(0)[0] == 0xffff0000);
  assert(draw() && sample(0)[0] == 0xffff0000 && d.dpu.surface == &d.tiles.back());
  j.cursor.width = 513;
  assert(!draw() && d.tiles.size() == 3);
  std::puts("DMA4 scaled pointer crop, alpha, reuse, changed seed, retained old tile and software fallback passed");
}

int main()
{
  scaledArrow();
  deferredOrdinaryAcquire();
  deferredCapture();
  retiredDesktopAfterGpuLoss();
  directLeaseDiagnostics();
  uncoveredCombinedFrame();
  refusedFinalMove();
  stalePairDoesNotMove();
  discardedWriterTakesNoLease();
  shadowFallbackInvalidatesHeldCursor();
  directDesktopWithCursor();
  pointerDuringFallback();
  scaledDesktopDirect();
  scaledDesktopTiles();
  directBootCover();
  windowServerLosslessDesktop();
  NativeGopDisplay d;
  LayerRoles roles;
  Pipeline pipe;
  IOSurface desktop{.format = 'BGRA', .width = 3200, .height = 2136, .rowBytes = 12800}, desktop2 = desktop;
  IOSurface arrow, beam;
  IOSurface lossless{.format = '&BGA', .width = 3200, .height = 2136, .rowBytes = 3200, .offset = 64,
                     .element = 1, .planes = 1, .plane = {3200, 2140, 4096, 12864, 4}};
  IOSurface video{.format = '420v', .width = 3200, .height = 2136};
  {
    PianoDpuFlipRequest r{};
    bool normalized = false;
    pianodpu::flip::UbwcFrame plane;
    assert(d.fillFlip(&desktop, r, normalized, plane) == &desktop.memory && !normalized);
    assert(r.surface == &desktop && r.format == 'BGRA' && !r.planes && r.offset == 0 && r.rowBytes == 12800);
    assert(d.fillFlip(&lossless, r, normalized, plane) == &lossless.memory && normalized);
    assert(r.surface == &lossless && r.format == 'BGRA' && r.planes == 1 && r.offset == 4096 && r.rowBytes == 12864);
    assert(r.width == 3200 && r.height == 2136);
    auto planar = lossless;
    planar.format = 'BGRA';
    assert(d.fillFlip(&planar, r, normalized, plane) == &planar.memory && !normalized);
    assert(r.format == 'BGRA' && r.offset == 4096 && r.rowBytes == 12864);
    gFlipLossless = 0;
    assert(!d.fillFlip(&lossless, r, normalized, plane) && r.result == kPianoDpuFlipFormat);
    assert(d.fillFlip(&planar, r, normalized, plane) == &planar.memory);
    gFlipLossless = 1;
    for (auto bad : {lossless, planar, desktop}) {
      bad.tiled = true;
      assert(!d.fillFlip(&bad, r, normalized, plane) && r.result == kPianoDpuFlipFormat);
    }
    planar.compression = 1;
    assert(!d.fillFlip(&planar, r, normalized, plane) && r.result == kPianoDpuFlipFormat);
    planar.compression = 0;
    planar.plane.width--;
    assert(!d.fillFlip(&planar, r, normalized, plane) && r.result == kPianoDpuFlipFormat);
    for (const uint32_t format : {'XR30', 'w30r', 'b3a8', 'RGhA', 'x420'}) {
      auto incompatible = lossless;
      incompatible.format = format;
      assert(!d.fillFlip(&incompatible, r, normalized, plane) && r.result == kPianoDpuFlipFormat);
    }
    for (const unsigned n : {0u, 2u}) {
      auto incompatible = lossless;
      incompatible.planes = n;
      assert(!d.fillFlip(&incompatible, r, normalized, plane) && r.result == kPianoDpuFlipFormat);
    }
    auto wideElement = lossless;
    wideElement.plane.element = 8;
    assert(!d.fillFlip(&wideElement, r, normalized, plane) && r.result == kPianoDpuFlipFormat);
    NativeGopDisplay rejected;
    LayerRoles rejectedRoles;
    Pipeline rejectedPipe;
    const SlotKind rejectedKinds[kLayers] = {SlotKind::base, SlotKind::cursor};
    planar = lossless;
    planar.tiled = true;
    assert(!present(rejected, rejectedRoles, rejectedPipe,
                    {.mask = 3, .surface = {&planar, &arrow}, .x1 = 12, .y1 = 12, .dirty = {}}, rejectedKinds));
    assert(rejected.dpu.calls.empty() && !rejected.fPlaneSwaps && rejected.fPlaneRefusals[unsigned(PianoDpuCursorResult::frame)] == 1);
  }
  auto kindsOf = [](const SwapLayers &s, SlotKind *k) {
    for (unsigned i = 0; i < kLayers; ++i) {
      const auto *surface = static_cast<const IOSurface *>(s.surface[i]);
      k[i] = surface ? slotKind(i, surface->format, surface->width, surface->height, 3200, 2136) : SlotKind::none;
    }
  };
  auto swap = [&](const SwapLayers &s) {
    SlotKind k[kLayers];
    kindsOf(s, k);
    return present(d, roles, pipe, s, k);
  };
  // A combined frame followed by 120 position updates shows one new glyph and 120 moves.
  assert(swap({.mask = 0x3, .surface = {&desktop, &arrow}, .x1 = 10, .y1 = 10, .dirty = {}}));
  assert(d.fPlaneSwaps == 1 && d.fPlaneMoves == 0 && d.fPlaneSurfaceChanges == 1 && d.fPanel.flipped && d.dpu.calls[0].flipFrame);
  for (int i = 1; i <= 120; ++i)
    assert(swap({.mask = 0x2, .surface = {nullptr, &arrow}, .x1 = 10 + i, .y1 = 10 + 2 * i, .dirty = {}}));
  assert(d.fPlaneSwaps == 121 && d.fPlaneMoves == 120 && d.fPlaneSurfaceChanges == 1);
  for (size_t i = 1; i < d.dpu.calls.size(); ++i) assert(!d.dpu.calls[i].flipFrame);
  // A glyph change (I-beam) is a new surface, not a move; a redraw of the same glyph a new seed.
  assert(swap({.mask = 0x2, .surface = {nullptr, &beam}, .x1 = 130, .y1 = 250, .dirty = {}}));
  beam.seed = 2;
  assert(swap({.mask = 0x2, .surface = {nullptr, &beam}, .x1 = 130, .y1 = 250, .dirty = {}}));
  assert(d.fPlaneSurfaceChanges == 2 && d.fPlaneSeedChanges == 1 && d.fPlaneMoves == 120);
  // Swap 1952's shape: slot 0 cleared, the '&BGA' desktop on slot 1, video on slot 2. The desktop is flipped as the base, the
  // DMA4 plane hides (never handed the desktop), nothing goes black.
  const size_t before = d.dpu.calls.size();
  assert(swap({.mask = 0x7, .surface = {nullptr, &lossless, &video}, .dirty = {}}));
  assert(d.dpu.calls.size() == before + 1 && d.dpu.calls.back().flipFrame && d.dpu.calls.back().frame.surface == &lossless &&
         d.dpu.calls.back().frame.format == 'BGRA' && d.dpu.calls.back().frame.offset == 4096 &&
         !d.dpu.calls.back().glyph.surface && !d.fCursorPlaneShown);
  // The desktop returns to slot 0 with the pointer on slot 1: moves resume.
  assert(swap({.mask = 0x3, .surface = {&desktop2, &arrow}, .x1 = 1, .y1 = 1, .dirty = {}}));
  assert(swap({.mask = 0x2, .surface = {nullptr, &arrow}, .x1 = 2, .y1 = 1, .dirty = {}}));
  assert(d.fPlaneMoves == 121 && d.fCursorPlaneShown);
  // GPLite can also reposition an already visible glyph in a combined desktop swap.
  assert(swap({.mask = 0x3, .surface = {&desktop2, &arrow}, .x1 = 3, .y1 = 1, .dirty = {}}));
  assert(d.dpu.calls.back().flipFrame && d.fPlaneMoves == 122);
  // The runtime switch off: the copy thread draws the pointer itself, the counters stay.
  gEnabled = false;
  const auto swaps = d.fPlaneSwaps;
  assert(!swap({.mask = 0x2, .surface = {nullptr, &arrow}, .x1 = 3, .y1 = 1, .dirty = {}}));
  assert(d.fPlaneSwaps == swaps);
  for (unsigned r = 0; r < unsigned(PianoDpuCursorResult::count); ++r) assert(!d.fPlaneRefusals[r]);
  gEnabled = true;

  // A real DMA4 route refusal takes the same automatic fallback: no plane counter advances, the current job becomes a full
  // single-plane composition with the pointer baked in, and the boot framebuffer returns to the panel.
  const SwapLayers refusedSwap{.mask = 0x2, .surface = {nullptr, &arrow}, .x1 = 4, .y1 = 1, .dirty = {}};
  SlotKind refusedKinds[kLayers];
  kindsOf(refusedSwap, refusedKinds);
  Job refusedJob;
  d.dpu.refuseNext = true;
  d.dpu.refuseReason = pianoDpuRouteReason(PianoDpuRouteCheck::pipeQseed, 1);   // what PianoDpu's cursorRoute names
  assert(!present(d, roles, pipe, refusedSwap, refusedKinds, &refusedJob));
  assert(d.fPlaneRefusals[unsigned(PianoDpuCursorResult::route)] == 1 && d.fPlaneSwaps == swaps);
  // The refusal's check is kept by its name for the flip-mode line ("route=N,route.pipe1-qseed=N"): the total still counts it
  // as one route, a second refusal of the check counts, another check takes the next slot, and a refusal without a named
  // check, or of another result, takes none.
  assert(gPlaneRouteRefusals[0].reason == d.dpu.refuseReason && gPlaneRouteRefusals[0].count == 1);
  char reason[32];
  assert(pianoDpuRouteReasonName(gPlaneRouteRefusals[0].reason, reason, sizeof reason) == 11 && !std::strcmp(reason, "pipe1-qseed"));
  d.cursorRefusal(PianoDpuCursorResult::route, d.dpu.refuseReason);
  d.cursorRefusal(PianoDpuCursorResult::route, pianoDpuRouteReason(PianoDpuRouteCheck::ctlFlush, 0));
  d.cursorRefusal(PianoDpuCursorResult::route, 0);
  d.cursorRefusal(PianoDpuCursorResult::paused, 99);
  assert(d.fPlaneRefusals[unsigned(PianoDpuCursorResult::route)] == 4 && d.fPlaneRefusals[unsigned(PianoDpuCursorResult::paused)] == 1);
  assert(gPlaneRouteRefusals[0].count == 2 && gPlaneRouteRefusals[1].reason == pianoDpuRouteReason(PianoDpuRouteCheck::ctlFlush, 0) &&
         gPlaneRouteRefusals[1].count == 1 && !gPlaneRouteRefusals[2].reason);
  assert(pianoDpuRouteReasonName(gPlaneRouteRefusals[1].reason, reason, sizeof reason) == 10 && !std::strcmp(reason, "ctl0-flush"));
  const Rect refusedCursor{4, 1, 128, 128};
  const auto fallback = planJob(d.fPanel, refusedJob, refusedCursor, Rect{0, 0, 3200, 2136});
  assert(fallback.full && fallback.cursorForced && fallback.bootBack && !fallback.tryFlip);
  commitJob(d.fPanel, fallback, false, refusedCursor);
  assert(!d.fPanel.flipped && d.fPanel.current && !d.fPanel.cursor.empty());

  // Review agy Diff B P1: a detached non-BGRA surface on slot 1 (video) is not the cursor.
  assert(slotKind(1, '420v', 1920, 1080, 3200, 2136) == SlotKind::other);
  assert(slotKind(1, 'RGhA', 64, 64, 3200, 2136) == SlotKind::other);
  assert(slotKind(1, kFormatBGRA, 128, 128, 3200, 2136) == SlotKind::cursor);
  {
    LayerRoles r;
    IOSurface clip{.format = '420v', .width = 1920, .height = 1080};
    SwapLayers s{.mask = 0x3, .surface = {&desktop, &clip}, .dirty = {}};
    SlotKind k[kLayers];
    kindsOf(s, k);
    const auto out = r.resolve(s, k);
    assert(out.surface[0] == &desktop && !out.surface[1]);
  }

  // Role resolution is by format and geometry, not CA's slot number: base and glyph may arrive reversed, and a glyph on a
  // high slot is still the pointer. A small non-BGRA surface is never promoted over the real desktop.
  {
    LayerRoles r;
    const SwapLayers reversed{.mask = 0x3, .surface = {&arrow, &desktop}, .x1 = 19, .y1 = 21, .dirty = {},
                              .destination = {{5, 6, 128, 128}}, .geometryMask = 1};
    SlotKind k[kLayers];
    kindsOf(reversed, k);
    const auto out = r.resolve(reversed, k);
    assert(k[0] == SlotKind::cursor && k[1] == SlotKind::base && r.baseSlot == 1);
    assert((out.mask & 3) == 3 && out.surface[0] == &desktop && out.surface[1] == &arrow && out.x1 == 5 && out.y1 == 6);
    const SwapLayers highGlyph{.mask = 0x4, .surface = {nullptr, nullptr, &beam}, .dirty = {},
                               .destination = {{}, {}, {22, 23, 128, 128}}, .geometryMask = 4};
    kindsOf(highGlyph, k);
    const auto high = r.resolve(highGlyph, k);
    assert(k[2] == SlotKind::cursor && (high.mask & 2) && high.surface[1] == &beam && high.x1 == 22 && high.y1 == 23);
    const SwapLayers wrongVideo{.mask = 0x3, .surface = {&video, &desktop2}, .dirty = {}};
    kindsOf(wrongVideo, k);
    const auto safe = r.resolve(wrongVideo, k);
    assert(k[0] == SlotKind::other && k[1] == SlotKind::base && safe.surface[0] == &desktop2);
  }

  // A desktop delivered before its slot becomes active is retained, then promoted when the old base clears. No third swap or
  // later B frame is required; the second swap must produce a full job for B with balanced taken/released references.
  {
    LayerRoles r;
    Pipeline p;
    IOSurface a{.format = 'BGRA', .width = 3200, .height = 2136, .rowBytes = 12800}, b = a;
    SlotKind k[kLayers];
    LayerChange change;
    const SwapLayers first{.mask = 0x1, .surface = {&a}, .dirty = {}};
    kindsOf(first, k);
    auto job = p.swapJob(r.resolve(first, k, &p.layers, 1), true, 1, true, &change);
    assert(job.kind == Job::kFull && job.base == &a && r.baseSlot == 0);
    const SwapLayers deliverB{.mask = 0x2, .surface = {nullptr, &b}, .dirty = {}};
    kindsOf(deliverB, k);
    job = p.swapJob(r.resolve(deliverB, k, &p.layers, 0), true, 1, true, &change);
    assert(job.kind == Job::kNone && r.baseSlot == 0 && p.layers.surface[0] == &a && p.layers.surface[2] == &b &&
           change.taken[2] == &b && !(uint8_t(r.kind[1]) & LayerRoles::kReady) && r.readyRoles() == 1 &&
           "the inactive desktop must be retained even though it is not shown yet");
    const SwapLayers clearA{.mask = 0x1, .surface = {}, .dirty = {}};
    kindsOf(clearA, k);
    job = p.swapJob(r.resolve(clearA, k, &p.layers, 2), true, 1, true, &change);
    assert(job.kind == Job::kFull && job.base == &b && p.layers.surface[0] == &b && r.baseSlot == 1 && r.readyRoles() == 1);
    assert(change.base && change.taken[0] == &b && change.released[0] == &a && change.released[2] == &b);
  }

  // Review agy Diff B P0: direct scanout must judge the role view, not CA's raw slots. Swap 1952 (slot 0 cleared, desktop on
  // slot 1, video on slot 2, family ready bits 0x6): the raw view is an unsupported layout (runDirectJob dropped the swap) and
  // names no source for the job's base (directSourcesCurrent false: native recovery retried forever).
  {
    LayerRoles r;
    const SwapLayers s{.mask = 0x7, .surface = {nullptr, &lossless, &video}, .dirty = {}};
    SlotKind k[kLayers];
    kindsOf(s, k);
    SwapLayers view = r.resolve(s, k);
    view.mask &= 3u;   // as program_hardware_gated: slots 2 and 3 are not part of the scanout view
    uint8_t rawActive = 0, active = 0, ready = 0;
    for (unsigned i = 0; i < kLayers; ++i)
      if (s.surface[i]) rawActive |= 1u << i;
    assert(!gopdirect::supportedShadow(rawActive, false) && "the raw slots are what dropped the swap");
    assert(rawActive == 0x6 && !s.surface[0]);
    const uint8_t changes = trackDirectSlots(view, roleReadySlots(0x6, r.baseSlot, r.cursorSlot()), true, active, ready);
    assert(changes == 1 && active == 1 && ready == 1 && "an unmasked slot-2 pointer must not poison direct state");
    assert(gopdirect::supportedShadow(active, view.surface[1] != nullptr));
    assert(view.surface[0] == &lossless && "the scanout source of layer 0 is the composed desktop");
    assert(roleReadySlots(0x6, r.baseSlot, r.cursorSlot()) == 0x1 && roleReadySlots(0x3, 1, 0) == 0x3 &&
           roleReadySlots(0x1, 0) == 0x1 && roleReadySlots(0x5, 2) == 0x1);
    // Clearing only the video cannot leave its high active/ready bits behind; an ordinary desktop swap then remains supported.
    const SwapLayers clearVideo{.mask = 0x4, .surface = {}, .dirty = {}};
    kindsOf(clearVideo, k);
    view = r.resolve(clearVideo, k);
    view.mask &= 3u;
    trackDirectSlots(view, roleReadySlots(0, r.baseSlot, r.cursorSlot()), true, active, ready);
    assert(active == 1 && ready == 1);
    const SwapLayers ordinary{.mask = 0x3, .surface = {&desktop2, &arrow}, .x1 = 7, .y1 = 8, .dirty = {}};
    kindsOf(ordinary, k);
    view = r.resolve(ordinary, k);
    view.mask &= 3u;
    trackDirectSlots(view, roleReadySlots(0x3, r.baseSlot, r.cursorSlot()), true, active, ready);
    assert(active == 3 && ready == 3 && gopdirect::supportedShadow(active, true));
    // With detached YUV refused by the published capabilities, a video-only follow-up reaches the driver as a new composed RGB
    // base on slot 0. It is a full presentation job, not an ignored reference-only update on slot 2.
    const SwapLayers videoOnly{.mask = 0x1, .surface = {&lossless}, .dirty = {}};
    kindsOf(videoOnly, k);
    auto next = r.resolve(videoOnly, k, nullptr, 1);
    next.mask &= 3u;
    LayerChange videoChange;
    Pipeline videoPipe;
    const auto videoJob = videoPipe.swapJob(next, true, 1, true, &videoChange);
    assert((next.mask & 1) && next.surface[0] == &lossless && videoJob.kind == Job::kFull && videoChange.base);
    // The driver's wiring of that view (masks, ready bits, sources, no handoff of a promoted or covered desktop).
    const std::string driver = DRIVER_SOURCE;
    for (const char *needle : {"trackDirectSlots(scanoutView, readySlots, roleMapped, fDirectSlots, fDirectReadySlots)",
                               "static_cast<const IOSurface *>(scanoutView.surface[i])",
                               "job.base && !fRoles.baseSlot && !detachedOther"})
      assert(driver.find(needle) != std::string::npos);
    assert(driver.find("composedJob = composed;   // retain pending/high-slot references") < driver.find("composed.mask &= 3u;") &&
           "production must retain pending surfaces before stripping the direct view's high mask bits");
  }
  std::puts("NativeGopDisplay cursor path: 120 cursor-only moves -> 120 plane_moves, glyph/seed changes, DMA4-refusal composition fallback (its check named and counted), swap-1952 desktop on slot 1, slot-1 video not a cursor, role scanout view passed");
}
'''
with tempfile.TemporaryDirectory() as temp:
    source = Path(temp) / 'cursor_path.cpp'
    program = driver.index('void NativeGopDisplay::program_hardware_gated(')
    source.write_text('#include "cursor_path_fixture.h"\n#include <sstream>\n#define DRIVER_SOURCE R"DRV(' + driver[program:program + 20000] + ')DRV"\n' + bodies + main)
    binary = source.with_suffix('')
    flags = shlex.split(os.environ.get('GOP_CURSOR_CXXFLAGS', '-O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all'))
    subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++20', '-Wall', '-Wextra', '-Werror', *flags,
                    '-DPIANO_GOP_IOSURFACE_LAYOUT=1', '-I', tests,
                    source, '-o', binary], check=True)
    subprocess.run([binary], check=True)
