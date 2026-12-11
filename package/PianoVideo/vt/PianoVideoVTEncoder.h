// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Included by VTHost after the transport and IOSurface helpers. The worker is
// the only encoder HFI caller. The session lock covers dispatch, queue writes
// and ACK registration; it is dropped for surface copies and firmware waits.
#pragma once

namespace encoder {
using namespace pianovideo;
using namespace pianovideo::vtencode;

struct EncoderSession {
  Client *client;
  IOLock *lock;
  uint8_t uuid[16];
  bool running = false, abandon = false, configured = false, invalid = false;
  bool prepared = false, draining = false, outputBlocked = false, finishWorker = false;
  int fault = 0;
  enc::Settings settings;
  Hints hints;
  uint32_t width = 0, height = 0;   // esta's active dimensions; the full geometry closes at reserve
  enc::Geometry geometry;
  uint32_t sid = 0;
  uint64_t serial = 0;
  uint8_t *raw = nullptr, *annexB = nullptr, *sampleData = nullptr, *fragmentData = nullptr;
  Plist *samplePlist = nullptr;
  enc::AvcFraming avc;
  enc::HevcFraming *hevc = nullptr;
  IOUserClient *surfaces = nullptr;
  SurfaceConnection *surfaceConnection = nullptr;
  // piano-video-vt-borrow: a client of the transport's own task that already knows a surface our client is refused.
  // Retained from the first frame it admitted until the buffers go; never closed here (it is the service's).
  IOUserClient *borrowed = nullptr;
  uint8_t borrowNote = 0;   // the borrow outcomes this session has already named in the log (one line each)
  uint8_t *surfaceResult = nullptr;
  static constexpr uint32_t SurfaceBytes = 0xc68;
  static constexpr uint64_t QueueMs = 900, InvalidateMs = 1100, ProgressMs = 5000, ControlMs = 8000;

  struct FrameRecord {
    uint64_t timestamp = 0, deadline = 0;
    int64_t token = 0;
    uint8_t pixel[16] = {};
    Time pts, duration;
    bool forceKeyFrame = false;
  } frames[8];

  struct Submission {
    uint64_t request = 0, deadline = 0;
    uint32_t surface = 0;
    bool copied = false;
    FrameRecord frame;
  } input;
  struct Reply {
    uint32_t type = 0;
    uint64_t request = 0, deadline = 0;
    int error = 0;
    FrameRecord *publish = nullptr;
  } reply;
  struct Emission {
    FrameRecord *frame = nullptr;
    uint64_t request = 0, deadline = 0;
    uint32_t bytes = 0, offset = 0;
    int error = 0;
    bool final = false;
  } emission;
  uint64_t prepareRequest = 0, flushRequest = 0, flushDeadline = 0, invalidateRequest = 0, invalidateDeadline = 0;
  Time cutoff;

  bool isHevc() const { return settings.codec == enc::CodecEncodeHevc; }
  uint32_t sampleCapacity() const { return isHevc() ? HevcSampleCapacity : SampleCapacity; }

  bool send(const Writer &w, const uint8_t *bytes) {
    return w.ok() && client->send(client->transport, bytes, w.size());
  }
  bool answer(uint32_t type, uint64_t request, int error) {
    uint8_t bytes[96];
    Writer w(bytes, sizeof bytes);
    w.header(type, FlagReply, uuid, request);
    w.s32(cc(",err"), error);
    if (type == cc("efrm")) w.u32(cc(",inf"), error ? 0 : 1);
    return send(w, bytes);
  }
  void deferReply(uint32_t type, uint64_t request, int error, FrameRecord *publish = nullptr) {
    reply = {type, request, nowMs() + QueueMs, error, publish};
  }
  void sendReply() {
    if (!reply.request || abandon) return;
    if (answer(reply.type, reply.request, reply.error)) {
      reply = {}; // publication is complete before the next Eemt
    } else if (nowMs() >= reply.deadline) {
      if (reply.publish) *reply.publish = {};
      reply = {};
      fault = Malfunction;
    }
  }

  bool allocateBuffers() {
    // The full geometry closes at reserve time: the rate control picks the stage
    // and the BIN size, and the 10-bit lane (Main10 + P010) doubles the raw stride.
    enc::Geometry next;
    if (!next.configure(width, height, settings.codec, settings.rc, settings.tenBit)) return false;
    if (geometry.rawBytes && (geometry.rawBytes != next.rawBytes || geometry.bitstreamBytes != next.bitstreamBytes))
      freeBuffers();
    geometry = next;
    if (!raw) raw = static_cast<uint8_t *>(IOMalloc(geometry.rawBytes));
    if (!annexB) annexB = static_cast<uint8_t *>(IOMalloc(geometry.bitstreamBytes));
    if (!sampleData) sampleData = static_cast<uint8_t *>(IOMalloc(sampleCapacity()));
    if (!fragmentData) fragmentData = static_cast<uint8_t *>(IOMalloc(MessageLimit));
    if (!surfaceResult) surfaceResult = static_cast<uint8_t *>(IOMalloc(SurfaceBytes));
    if (!samplePlist) samplePlist = new Plist();
    if (isHevc()) {
      if (!hevc) hevc = new enc::HevcFraming();
      if (hevc) {
        hevc->expect(settings.profile, settings.level, settings.fps, geometry);
        if (settings.transfer) hevc->expectColor(settings.transfer, settings.primaries, settings.matrixCoeff);
      }
    } else avc.expect(settings.profile, settings.level, geometry);
    return raw && annexB && sampleData && fragmentData && surfaceResult && samplePlist && (!isHevc() || hevc);
  }
  void closeSurfaces(bool clean = true) {
    if (!surfaces) return;
    if (surfaceConnection) {
      returnSurfaceConnection(client, surfaceConnection, surfaces, clean);
      return;
    }
    surfaces->clientClose();
    OSSafeReleaseNULL(surfaces);
  }
  void freeBuffers() {
    closeSurfaces();
    OSSafeReleaseNULL(borrowed);
    if (raw) IOFree(raw, geometry.rawBytes);
    if (annexB) IOFree(annexB, geometry.bitstreamBytes);
    if (sampleData) IOFree(sampleData, sampleCapacity());
    if (fragmentData) IOFree(fragmentData, MessageLimit);
    if (surfaceResult) IOFree(surfaceResult, SurfaceBytes);
    delete samplePlist;
    delete hevc;
    raw = annexB = sampleData = fragmentData = surfaceResult = nullptr;
    samplePlist = nullptr;
    hevc = nullptr;
  }

  // Stage the active rows of a record that has already passed the encoder rule, from a map the caller holds
  // across the call and releases itself.
  __attribute__((noinline)) bool stageSource(const vtcontract::Surface &view, const uint8_t *base) {
    const bool biPlanar = view.planes == 2;
    const enc::InputPlane planes[] = {
      {view.plane[0].offset, view.plane[0].stride},
      biPlanar ? enc::InputPlane{view.plane[1].offset, view.plane[1].stride} : enc::InputPlane{}
    };
    // The synchronized map stays held while the copy stages active rows
    // using the locked IOSurface's offsets and strides.
    const enc::InputView source{base, size_t(view.size), view.format, geometry.width, geometry.height, planes, biPlanar ? 2u : 1u};
    return enc::copyEncoderInput(source, raw, geometry.rawBytes, geometry);
  }

  __attribute__((noinline)) bool copyMappedSource(const vtcontract::Surface &view) {
    bool copied = false;
    IOMemoryDescriptor *mem = IOMemoryDescriptor::withAddressRange(view.base, view.size, kIODirectionOut, client->task);
    if (mem && !mem->prepare()) {
      IOMemoryMap *map = mem->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapReadOnly);
      if (map && map->getLength() >= view.size)
        copied = stageSource(view, reinterpret_cast<const uint8_t *>(map->getVirtualAddress()));
      OSSafeReleaseNULL(map);
      if (mem->complete()) copied = false;
    }
    OSSafeReleaseNULL(mem);
    return copied;
  }

  // What a read through one client came to. Refused: that client did not get as far as a copy, so another rung
  // may read the surface. Rejected: the record itself is not an encoder source. Unclean: the frame is refused
  // and its client keeps a lock or a lease it would not take back.
  enum class Read : uint8_t { Refused, Rejected, Unclean, Copied };

  // Selector 4 through one client of the transport's task. The record lands in surfaceResult and its byte count
  // in `bytes`; a refusal is the client's and says nothing about the record.
  IOReturn lookupSource(IOUserClient *surfaceClient, uint32_t id, uint32_t &bytes) {
    memset(surfaceResult, 0, SurfaceBytes);
    bytes = SurfaceBytes;
    return clientMethod(surfaceClient, 4, id, surfaceResult, &bytes);
  }

  bool validSource(uint32_t id, uint32_t bytes, vtcontract::Surface &view) const {
    return vtcontract::encoderSurfaceResult(surfaceResult, bytes, id, view, geometry.width, geometry.height, settings.tenBit);
  }

  // One read through a client whose lookup admitted the surface: the lease that lookup acquired and the read-only
  // lock held across the copy, both given back before return. The record is judged before a pixel is read, and
  // judged again under the lock against the mapping the lookup named.
  __attribute__((noinline)) Read readLockedSource(IOUserClient *surfaceClient, uint32_t id, uint32_t bytes) {
    vtsurface::Lease lease;
    lease.acquire(id);
    vtcontract::Surface view;
    bool locked = false, copied = false, clean = true;
    if (validSource(id, bytes, view)) {
      const vtcontract::EncoderSurfaceMapping before(view);
      memset(surfaceResult, 0, SurfaceBytes);
      bytes = SurfaceBytes;
      locked = !surfaceLockMethod(surfaceClient, vtsurface::WriteLock, id, vtsurface::LockReadOnly, surfaceResult, bytes);
      copied = locked && validSource(id, bytes, view) && before.matches(view) && copyMappedSource(view);
    }
    uint32_t seed = 0;
    bytes = sizeof seed;
    if (locked && surfaceLockMethod(surfaceClient, vtsurface::WriteUnlock, id, vtsurface::LockReadOnly, &seed, bytes)) clean = false;
    struct Methods {
      IOUserClient *client;
      int call(uint32_t selector, uint32_t surface) { return clientMethod(client, selector, surface, nullptr, nullptr); }
    } methods{surfaceClient};
    // The lookup stays alive while an unsuccessful unlock still owns the lock.
    if (clean && !lease.dispose(methods)) clean = false;
    if (!clean) return Read::Unclean;
    if (!copied) return locked ? Read::Rejected : Read::Refused;
    return bytes == sizeof seed ? Read::Copied : Read::Rejected;
  }

  // piano-video-vt-borrow=3, the decoder's copyFrameKernel: the surface object itself stands in for every refused
  // lookup. Its record takes the same rule as a lookup's before a pixel is read, and its own descriptor is mapped
  // read-only for the copy. There is no client here, so no lease and no lock (the decoder's qualified form). The
  // retained object and the mapping are released on every exit.
  __attribute__((noinline)) bool copyKernelSource(uint32_t id) {
    vtcontract::Surface view;
    OSObject *surface = kernelSurfaceFor(id, view);
    if (!surface) return false;
    bool copied = false;
    if (vtcontract::encoderSurface(view, id, geometry.width, geometry.height, settings.tenBit)) {
      const uint8_t *b = reinterpret_cast<const uint8_t *>(surface);
      IOMemoryDescriptor *mem = *reinterpret_cast<IOMemoryDescriptor *const *>(b + 0x30);
      const uint64_t offset = *reinterpret_cast<const uint64_t *>(b + 0x88);
      if (mem && offset <= mem->getLength() && view.size <= mem->getLength() - offset && !mem->prepare()) {
        IOMemoryMap *map = mem->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapReadOnly, offset, view.size);
        if (map && map->getLength() >= view.size)
          copied = stageSource(view, reinterpret_cast<const uint8_t *>(map->getVirtualAddress()));
        OSSafeReleaseNULL(map);
        if (mem->complete()) copied = false;
      }
    }
    surface->release();
    return copied;
  }

  // Caller holds no lock. The ladder leaves nothing held: every rung unwinds its own lease, lock, map and
  // reference before the next one is tried, on every path.
  bool copySource(uint32_t id) {
    // Use only a client created for the transport's owning task. Lookup
    // applies IOSurfaceRoot's authorization and pins the mapping on this
    // client. The writable decoder's borrowing path is deliberately separate:
    // this one only ever reads a source, and reads it under the decoder's ladder.
    if (!surfaces) {
      if (takeSurfaceConnection(client, surfaceConnection, surfaces)) return false;
    }
    uint32_t bytes = SurfaceBytes;
    const IOReturn own = lookupSource(surfaces, id, bytes);
    IOUserClient *through = own ? nullptr : surfaces;   // the client whose lookup admitted the surface
    // The walk's retained clients; owners[kept] is the reference the session keeps for its next frames.
    IOUserClient *owners[8] = {};
    unsigned count = 0, kept = 8;
    if (own == kIOReturnNotPermitted && pianoVtBorrow()) {
      // 27.3 find_surface admits the owner task, a client that already knows the surface, or a global surface.
      // The application's own pixel buffer, imported by the encoder service, is none of them for a client opened
      // here. Read it through one of the service's own clients, else (borrow 3) through the surface object.
      if (borrowed && lookupSource(borrowed, id, bytes)) OSSafeReleaseNULL(borrowed);   // gone with its owner, or it no longer knows this surface
      if (borrowed) through = borrowed;
      else if (client->pid > 0) count = ownerSurfaceClients(surfaces, client->pid, owners, 8);
      for (unsigned i = 0; i < count && !through; ++i)
        if (!lookupSource(owners[i], id, bytes)) { through = borrowed = owners[i]; kept = i; }
    }
    Read read = Read::Refused;
    if (through) read = readLockedSource(through, id, bytes);
    // No client read it, and ours was refused rather than failed: the surface object (borrow 3).
    const bool kernel = read == Read::Refused && own == kIOReturnNotPermitted && pianoVtBorrowMode() >= 3 && copyKernelSource(id);
    const bool copied = read == Read::Copied || kernel;
    for (unsigned i = 0; i < count; ++i) if (i != kept) owners[i]->release();
    if (read == Read::Unclean) {
      // A lock or a lease its client would not take back. Ours is kept out of circulation with it; the service's
      // is never asked again (the obligation stays visible on it for its owner).
      if (through == surfaces) closeSurfaces(false);
      else OSSafeReleaseNULL(borrowed);
    }
    const uint8_t bit = copied ? (kernel ? 2 : through == surfaces ? 0 : 1)
                      : read == Read::Rejected ? 8 : read == Read::Unclean ? 16 : 4;
    if (bit && !(borrowNote & bit)) {
      borrowNote |= bit;
      const char *outcome = bit == 1 ? "refused by the service client, read through a client of its own task"
                        : bit == 2 ? "refused by every client, read through the kernel surface object without a lock"
                        : bit == 8 ? "not an encoder source: record refused"
                        : bit == 16 ? "its client kept a lock or a lease" : "refused by every client and the kernel surface object";
      IOLog("PianoVideoVT V9k: encoder surface %u %s (lookup %08x, piano-video-vt-borrow %d)\n",
            id, outcome, unsigned(own), pianoVtBorrowMode());
    }
    return copied;
  }

  // Called with the session lock dropped. A canceled prepare stops waiting before it can retire another decoder.
  int startHardware(uint64_t deadline) {
    const auto wanted = [&] {
      IOLockLock(lock);
      const bool active = !abandon && !invalid && nowMs() < deadline;
      IOLockUnlock(lock);
      return active;
    };
    if (!wanted()) return Busy;
    const int rc = startEncoderHardware(settings, geometry.width, geometry.height, sid, wanted);
    if (rc == native::AdmissionCapacity) return Busy;
    if (rc == kErrNoMemory) return Allocation;
    return rc ? Malfunction : 0;
  }
  void closeHardware() {
    if (!sid) return;
    IOLockUnlock(lock);
    const int rc = closeEncoderLease(sid);
    IOLockLock(lock);
    sid = 0;
    prepared = draining = false;
    if (rc) fault = Malfunction;
  }
  int prepare() {
    const uint64_t deadline = nowMs() + ControlMs;
    IOLockUnlock(lock);
    const int rc = allocateBuffers() ? startHardware(deadline) : Allocation;
    IOLockLock(lock);
    if (invalid || abandon) closeHardware();
    if (rc == Malfunction) fault = rc;
    prepared = !rc && !invalid && !abandon;
    return invalid || abandon ? InvalidSession : rc;
  }
  void submitInput() {
    if (!input.request) return;
    int rc = invalid || abandon ? InvalidSession : fault;
    FrameRecord *slot = nullptr;
    for (auto &f : frames) {
      if (!f.timestamp) { if (!slot) slot = &f; }
      else if (f.token == input.frame.token || !memcmp(f.pixel, input.frame.pixel, sizeof f.pixel)) rc = Parameter;
    }
    if (!rc && (!slot || nowMs() >= input.deadline)) rc = Busy;
    if (!rc && !prepared) {
      // Validate and copy the first surface before starting a session or asking an aerials worker to retire.
      IOLockUnlock(lock);
      if (!allocateBuffers()) rc = Allocation;
      else if (!(input.copied = copySource(input.surface))) rc = Parameter;
      else rc = startHardware(input.deadline);
      IOLockLock(lock);
      if (rc == Malfunction) fault = rc;
      if (invalid || abandon) closeHardware();
      prepared = !rc && !invalid && !abandon;
    } else if (!rc && !input.copied) {
      IOLockUnlock(lock);
      input.copied = copySource(input.surface);
      IOLockLock(lock);
      if (!input.copied) rc = Parameter;
    }
    if (abandon || invalid) rc = InvalidSession;
    if (!rc && nowMs() >= input.deadline) rc = Busy;
    if (!rc && serial > UINT32_MAX) rc = fault = Malfunction;
    if (!rc) {
      const uint64_t timestamp = enc::frameNs(unsigned(serial), settings.fps) + 1;
      IOLockUnlock(lock);
      const int submitted = piano_video_native_encoder_submit(sid, raw, geometry.rawBytes, timestamp, input.frame.forceKeyFrame);
      IOLockLock(lock);
      if (submitted == 1) return; // retain the private snapshot until a RAW return
      if (submitted) rc = fault = Malfunction;
      else {
        ++serial;
        *slot = input.frame;
        slot->timestamp = timestamp;
        slot->deadline = nowMs() + ProgressMs;
      }
    }
    deferReply(cc("efrm"), input.request, rc, rc ? nullptr : slot);
    input = {};
  }

  void emit(FrameRecord &f, int error, uint32_t bytes) {
    emission = {&f, client->nextEncoderRequest++, nowMs() + QueueMs, bytes, 0, error, false};
  }
  void advanceEmission() {
    if (nowMs() >= emission.deadline) {
      // An incomplete fragment sequence cannot be followed by another frame.
      outputBlocked |= emission.offset && !emission.final;
      *emission.frame = {};
      emission = {};
      fault = Malfunction;
      return;
    }
    if (emission.final) return;
    // A fragment already visible to the guest must finish with the same
    // payload. Unpublished output can still be settled as a cancellation.
    if (!emission.offset && (invalid || fault)) {
      emission.bytes = 0;
      emission.error = Malfunction;
    }
    for (unsigned i = 0; i < 8 && !emission.final; ++i) {
      uint32_t used = 0;
      const auto bytes = fragment(fragmentData, uuid, emission.request, emission.frame->token, emission.frame->pixel,
                                  emission.error, sampleData, emission.bytes, emission.offset, used);
      if (!bytes || !client->send(client->transport, fragmentData, bytes)) break;
      emission.offset += used;
      emission.final = emission.offset == emission.bytes;
    }
  }
  void takeOutput() {
    uint32_t bytes = 0;
    uint64_t timestamp = 0;
    IOLockUnlock(lock);
    const int rc = piano_video_native_encoder_take(sid, annexB, geometry.bitstreamBytes, &bytes, &timestamp);
    IOLockLock(lock);
    if (rc == 1 || abandon || invalid) return;
    if (rc || !bytes || bytes > geometry.bitstreamBytes || !timestamp) { fault = Malfunction; return; }
    for (auto &f : frames) {
      if (!f.timestamp || f.timestamp != timestamp) continue;
      IOLockUnlock(lock);
      samplePlist->reset();
      const uint32_t n = hevc ?
        sample(sampleData, HevcSampleCapacity, *hevc, annexB, bytes, f.pts, f.duration, *samplePlist,
               geometry.width, geometry.height, f.forceKeyFrame) :
        sample(sampleData, SampleCapacity, avc, annexB, bytes, f.pts, f.duration, *samplePlist,
               geometry.width, geometry.height, f.forceKeyFrame);
      IOLockLock(lock);
      if (!n) fault = Malfunction;
      if (!abandon) emit(f, n && !invalid ? 0 : Malfunction, invalid ? 0 : n);
      return;
    }
    fault = Malfunction; // stale or duplicate FBD
  }
  bool pending(bool upToCutoff) const {
    for (const auto &f : frames)
      if (f.timestamp && (!upToCutoff || !cutoff.numeric() || f.pts.atOrBefore(cutoff))) return true;
    return false;
  }
  void advanceFlush() {
    if (!flushRequest || input.request || reply.request) return;
    if (nowMs() >= flushDeadline) fault = Malfunction;
    if (invalid || fault || (!draining && !pending(true))) {
      deferReply(cc("ecfr"), flushRequest, fault ? fault : invalid ? InvalidSession : 0);
      flushRequest = 0;
      return;
    }
    if (!draining) {
      IOLockUnlock(lock);
      const int rc = piano_video_native_encoder_drain(sid);
      IOLockLock(lock);
      if (rc) fault = Malfunction;
      else draining = true;
    } else if (!pending(false)) {
      const int status = piano_video_native_encoder_drain_status(sid);
      if (status < 0) fault = Malfunction;
      if (status != 1) return;
      // A firmware drain fences the submitted batch. The VT cutoff is the
      // minimum completion requirement; later submitted frames may retire too.
      IOLockUnlock(lock);
      const int rc = piano_video_native_encoder_resume(sid);
      IOLockLock(lock);
      if (rc) fault = Malfunction;
      else draining = false;
    }
  }

  void run() {
    IOLockLock(lock);
    while (!abandon) {
      const uint32_t irqSeen = piano_video_native_arm();   // the IRIS A2H wake word, armed before this pump
      if (prepared && !fault && !invalid) {
        IOLockUnlock(lock);
        const int rc = piano_video_native_encoder_poll(sid);
        IOLockLock(lock);
        if (rc) fault = Malfunction;
      }
      if (abandon) break;
      if ((invalid || fault) && sid) closeHardware();
      if (abandon) break;
      sendReply();
      if (finishWorker && !reply.request) break;
      if (!reply.request && prepareRequest) {
        int rc = invalid ? InvalidSession : fault;
        if (!rc && !prepared) rc = prepare();
        deferReply(cc("epfr"), prepareRequest, rc);
        prepareRequest = 0;
      }
      if (!reply.request) submitInput();
      // An unpublished frame has only a synchronous reply obligation.
      const bool invalidateExpired = invalidateRequest && nowMs() >= invalidateDeadline;
      if (!reply.publish && !abandon && !invalidateExpired) {
        if (!emission.frame && prepared && !fault && !invalid) takeOutput();
        const auto now = nowMs();
        if (!emission.frame && !fault && !invalid)
          for (const auto &f : frames)
            if (f.timestamp && now >= f.deadline) fault = Malfunction;
        if (!emission.frame && (fault || invalid)) {
          for (auto &f : frames) if (f.timestamp) {
            if (outputBlocked) f = {};
            else { emit(f, Malfunction, 0); break; }
          }
        }
        if (emission.frame) advanceEmission();
      }
      advanceFlush();
      if (invalidateRequest && !reply.request && !input.request && !prepareRequest && !sid &&
          (!pending(false) || invalidateExpired)) {
        if (invalidateExpired || outputBlocked) {
          for (auto &f : frames) f = {};
          emission = {};
          fault = Malfunction;
        }
        IOLockUnlock(lock);
        freeBuffers();
        IOLockLock(lock);
        deferReply(cc("einv"), invalidateRequest, fault);
        invalidateRequest = 0;
        finishWorker = true;
      }
      if (sid || emission.frame || reply.request || input.request || prepareRequest || flushRequest || invalidateRequest || pending(false)) {
        const bool awaitingHfi = prepared && !invalid && !fault && !emission.frame && !reply.publish &&
                                 (draining || pending(false));
        IOLockUnlock(lock);
        // K11 #32: the IRIS A2H kick or a wire kick ends this early; live, the bound is a frame-handoff watch (10
        // ms, the loop's deadline checks run at that cadence); not live, exactly the old one-millisecond poll.
        piano_video_native_wait(irqSeen, 10, awaitingHfi);
        IOLockLock(lock);
      } else if (!abandon) IOLockSleep(lock, this, THREAD_UNINT);
    }
    closeHardware();
    if (abandon) {
      IOLockUnlock(lock);
      freeBuffers();
      IOLockLock(lock);
    }
    running = false;
    IOLockWakeup(lock, this, false);
    IOLockUnlock(lock);
  }
  static void worker(void *arg, wait_result_t) {
    thread_set_thread_name(current_thread(), "piano-video-vt-enc");
    static_cast<EncoderSession *>(arg)->run();
    thread_terminate(current_thread());
  }
  bool startWorker() {
    if (running) return true;
    thread_t thread = nullptr;
    running = true;
    if (kernel_thread_start(worker, this, &thread) != KERN_SUCCESS) {
      running = false;
      return false;
    }
    thread_deallocate(thread);
    return true;
  }
};


void destroy(EncoderSession *s)
{
  if (!s) return;
  IOLockLock(s->lock);
  s->abandon = true;
  IOLockWakeup(s->lock, s, false);
  while (s->running) IOLockSleep(s->lock, s, THREAD_UNINT);
  IOLockUnlock(s->lock);
  s->freeBuffers();
  IOLockFree(s->lock);
  delete s;
}

// The user-client selectors cannot join an encoder worker that is in an HFI
// wait. Keep the retiring session attached until the worker has quiesced.
void reapAbandoned(Client *c)
{
  auto *s = c->encoderSession;
  if (!s) return;
  IOLockLock(s->lock);
  const bool done = s->abandon && !s->running;
  IOLockUnlock(s->lock);
  if (done) {
    c->encoderSession = nullptr;
    destroy(s);
  }
}

void abandonSession(Client *c)
{
  auto *s = c->encoderSession;
  IOLockLock(s->lock);
  s->abandon = true;
  IOLockWakeup(s->lock, s, false);
  IOLockUnlock(s->lock);
  reapAbandoned(c);
}

bool pixelAttributes(EncoderSession &s, bool tenBit);

int propertyRequest(EncoderSession &s, const Message &m)
{
  const auto type = m.h.type;
  const bool frozen = s.prepared || s.prepareRequest || s.input.request;
  auto staged = s.settings;
  auto hints = s.hints;
  Plist *p = nullptr;
  int root = -1, error = 0;
  bool skipped = false;
  uint32_t key = 0;
  if (type == cc("ecop") || type == cc("eset")) {
    const bool set = type == cc("eset");
    const PropertyList name(m.get(cc(",key"), cc("=pls")));
    char text[80];
    if (m.fields != (set ? 2u : 1u) || !name.string(name.top, text, sizeof text)) error = Parameter;
    else {
      const auto index = property(text);
      if (index == PropertyCount || !available(Properties[index], s.settings)) error = Unsupported;
      else if (set) {
        const PropertyList value(m.get(cc(",val"), cc("=pls")));
        error = setProperty(index, value, value.top, staged, hints, frozen);
      } else {
        p = new Plist();
        if (p) root = propertyValue(*p, Properties[index], s.settings, s.hints, error);
        key = cc(",val");
      }
    }
  } else if (type == cc("emul")) {
    const PropertyList list(m.get(cc(",pro"), cc("=pls")));
    const int count = list.dictionary(list.top);
    // Applications send their whole dictionary, unknown keys included; the
    // property list reader already bounds the object count.
    if (m.fields != 1 || count < 0 || count > int(Plist::MaxNodes / 2)) error = Parameter;
    unsigned seen = 0;
    for (int i = 0; !error && i < count; ++i) {
      char text[80];
      if (!list.string(list.reference(list.top, unsigned(i)), text, sizeof text)) error = Parameter;
      else {
        const auto index = property(text);
        const unsigned bit = index < PropertyCount ? 1u << index : 0;
        const int rc = (seen & bit) ? Parameter :
          setProperty(index, list, list.reference(list.top, unsigned(count + i)), staged, hints, frozen);
        // Like VTSessionSetProperties on a stock encoder: an unknown key does
        // not discard the others, but the caller still sees NotSupported.
        if (rc == Unsupported) skipped = true;
        else error = rc;
        seen |= bit;
      }
    }
  } else if (m.fields) error = Parameter;
  else {
    p = new Plist();
    if (p) root = propertyDictionary(*p, s.settings, s.hints, type == cc("esup"));
    key = type == cc("esup") ? cc(",sup") : cc(",pro");
  }
  if (key && !p) error = Allocation;
  const bool setting = !frozen && (type == cc("eset") || type == cc("emul"));
  bool advertised = false;
  if (setting && !error && s.configured && staged.tenBit != s.settings.tenBit) {
    // ProfileLevel can arrive after esta. Publish the new pool attributes
    // before completing the property write, while the session is still idle.
    advertised = pixelAttributes(s, staged.tenBit);
    if (!advertised) error = Malfunction;
  }
  uint8_t bytes[3072];
  Writer w(bytes, sizeof bytes);
  w.header(type, FlagReply, s.uuid, m.h.request);
  w.s32(cc(",err"), error ? error : skipped ? Unsupported : 0);
  if (p && !error) w.plist(key, *p, root);
  const bool sent = s.send(w, bytes);
  // Once Epba is sent, keep the native settings coherent with it even if
  // the property reply could not be queued.
  if (setting && !error && (sent || advertised)) {
    s.settings = staged;
    s.hints = hints;
  }
  delete p;
  return sent ? 0 : Malfunction;
}

bool pixelAttributes(EncoderSession &s, bool tenBit)
{
  Plist *p = new Plist();
  if (!p) return false;
  uint8_t bytes[PixelAttributesMessageLimit];
  Writer w(bytes, sizeof bytes);
  w.header(cc("Epba"), 0, s.uuid, 0);
  w.plist(cc(",pba"), *p, attributes(*p, s.width, s.height, tenBit, piano_video_native_encoder_direct_enabled()));
  const bool sent = s.send(w, bytes);
  delete p;
  return sent;
}

int sessionMessage(EncoderSession &s, const Message &m, const uint32_t *ids, unsigned surfaces)
{
  const auto type = m.h.type;
  const auto request = m.h.request;
  auto answer = [&](int error) { return s.answer(type, request, error) ? 0 : Malfunction; };
  if (type == cc("Eemt")) {
    const auto *error = m.fixed(cc(",err"), cc("=s32"), 4);
    auto &e = s.emission;
    if (!error || m.fields != 1 || surfaces || !e.frame || !e.final || e.request != request ||
        nowMs() >= e.deadline) return Parameter;
    *e.frame = {};
    e = {};
    if (be32(error)) s.fault = Malfunction;
    return 0;
  }
  if (surfaces && type != cc("efrm")) return answer(Parameter);
  if (request == s.prepareRequest || request == s.input.request || request == s.reply.request ||
      request == s.flushRequest || request == s.invalidateRequest) return Parameter;
  if (s.invalid) return answer(InvalidSession);
  switch (type) {
  case cc("esta"): {
    const auto *dimensions = m.fixed(cc(",vdi"), cc("=wxh"), 8);
    if (s.configured) return answer(InvalidSession);
    if (!dimensions || m.fields != 1) return answer(Parameter);
    enc::Geometry g;
    const int rc = admitDimensions(s.settings.codec, be32(dimensions), be32(dimensions + 4),
                                   s.isHevc() ? piano_video_native_wide_hevc() : piano_video_native_wide_avc(), g);
    if (rc) return answer(rc);
    s.width = g.width;
    s.height = g.height;
    if (!pixelAttributes(s, s.settings.tenBit)) return answer(Malfunction);
    const int answered = answer(0);
    if (!answered) s.configured = true;
    return answered;
  }
  case cc("epfr"):
    if (m.fields) return answer(Parameter);
    if (!s.configured) return answer(InvalidSession);
    if (s.fault) return answer(s.fault);
    if (s.prepared) return answer(0);
    if (s.prepareRequest || s.input.request) return answer(Busy);
    if (!s.startWorker()) return answer(Allocation);
    s.prepareRequest = request;
    break;
  case cc("efrm"): {
    const auto *token = m.fixed(cc(",frm"), cc("=s64"), 8);
    const auto *pixel = m.fixed(cc(",uui"), cc("=uui"), 16);
    const bool options = m.has(cc(",fpr"));
    // The transport bounds and deduplicates atoms. Pixel-buffer and
    // IOSurface attachments are opaque to the encoder.
    Time pts, duration;
    if (!token || !pixel || zeroUuid(pixel) || surfaces != 1 || !ids || !ids[0] ||
        !pts.read(m, cc(",pts")) || !pts.numeric() ||
        !duration.read(m, cc(",dur")) || !duration.validDuration()) return answer(Parameter);
    bool forceKeyFrame = false;
    if (options) {
      const int rc = frameOptions(m.get(cc(",fpr"), cc("=pls")), forceKeyFrame);
      if (rc) return answer(rc);
    }
    if (!s.configured) return answer(InvalidSession);
    if (s.fault) return answer(s.fault);
    if (s.prepareRequest || s.input.request || s.flushRequest || (s.reply.request && s.reply.type == cc("ecfr")))
      return answer(Busy);
    if (!s.startWorker()) return answer(Allocation);
    auto &job = s.input;
    job.request = request;
    job.deadline = nowMs() + EncoderSession::ControlMs;
    job.surface = ids[0];
    job.frame.token = int64_t(be64(token));
    memcpy(job.frame.pixel, pixel, sizeof job.frame.pixel);
    job.frame.pts = pts;
    job.frame.duration = duration;
    job.frame.forceKeyFrame = forceKeyFrame;
    break;
  }
  case cc("ecfr"): {
    Time cutoff;
    if (m.fields != 1 || !cutoff.read(m, cc(",pts"))) return answer(Parameter);
    if (!s.configured) return answer(InvalidSession);
    if (s.flushRequest || (s.reply.request && s.reply.type == cc("ecfr"))) return answer(Busy);
    if (!s.running) return answer(0);
    s.cutoff = cutoff;
    s.flushRequest = request;
    s.flushDeadline = nowMs() + EncoderSession::ControlMs;
    break;
  }
  case cc("einv"):
    if (m.fields) return answer(Parameter);
    s.invalid = true;
    if (!s.running) return answer(0);
    s.invalidateRequest = request;
    s.invalidateDeadline = nowMs() + EncoderSession::InvalidateMs;
    break;
  case cc("ecop"): case cc("eset"): case cc("emul"): case cc("esup"): case cc("esav"):
    return propertyRequest(s, m);
  default:
    return answer(Unsupported);
  }
  IOLockWakeup(s.lock, &s, false);
  return 0;
}

__attribute__((noinline)) bool sendCreated(EncoderSession &s, const Header &h, Plist &p)
{
  uint8_t out[256];
  Writer w(out, sizeof out);
  const int key = p.string("VTHostBuildVersion"), value = p.string(s.isHevc() ? "PianoVideo VT HEVC" : "PianoVideo VT AVC");
  w.header(h.type, FlagReply, h.uuid, h.request);
  w.s32(cc(",err"), 0);
  w.u32(cc(",ver"), Version);
  w.plist(cc(",hin"), p, p.dict(&key, &value, 1));
  return s.send(w, out);
}

int dispatch(Client *c, const Header &h, const uint8_t *bytes, uint32_t size, const uint32_t *ids, unsigned surfaces)
{
  Message m{h, bytes, size};
  if (!m.valid()) return Parameter;
  reapAbandoned(c);
  auto answer = [&](int error) {
    uint8_t out[96];
    Writer w(out, sizeof out);
    w.header(h.type, FlagReply, h.uuid, h.request);
    w.s32(cc(",err"), error);
    if (h.type == cc("efrm")) w.u32(cc(",inf"), 0);
    return w.ok() && c->send(c->transport, out, w.size()) ? 0 : Malfunction;
  };
  if (h.type == cc("encs") || h.type == cc("+enc")) {
    const auto *version = m.fixed(cc(",ver"), cc("=u32"), 4);
    if (surfaces || !version || be32(version) != Version) return answer(Parameter);
  }
  if (h.type == cc("encs")) {
    if (m.fields != 1) return answer(Parameter);
    Plist *p = new Plist();
    if (!p) return answer(Allocation);
    const bool enabled = piano_video_native_encoder_enabled();
    int entries[2];
    unsigned count = 0;
    if (enabled) {
      entries[count++] = inventoryEntry(*p);
      if (piano_video_native_encoder_hevc_enabled()) entries[count++] = inventoryEntry(*p, true);
    }
    // The full profile inventory fits in 2048 bytes. Keep that scratch
    // space on the heap alongside the plist.
    constexpr uint32_t inventoryCapacity = 2048;
    auto *out = static_cast<uint8_t *>(IOMalloc(inventoryCapacity));
    if (!out) { delete p; return answer(Allocation); }
    Writer w(out, inventoryCapacity);
    w.header(h.type, FlagReply, h.uuid, h.request);
    w.plist(cc(",enc"), *p, p->array(entries, count));
    w.u32(cc(",ver"), Version);
    const bool sent = w.ok() && c->send(c->transport, out, w.size());
    IOFree(out, inventoryCapacity);
    delete p;
    return sent ? 0 : Malfunction;
  }
  if (h.type == cc("+enc")) {
    if (!piano_video_native_encoder_enabled()) return answer(Unsupported);
    const auto *codec = m.fixed(cc(",cod"), cc("=s32"), 4);
    const bool hostID = m.has(cc(",cid")), guestInfo = m.has(cc(",gin"));
    if (!codec || m.fields != 2u + unsigned(hostID) + unsigned(guestInfo)) return answer(Parameter);
    const bool hevc = be32(codec) == cc("hvc1");
    if (hevc ? !piano_video_native_encoder_hevc_enabled() : be32(codec) != cc("avc1")) return answer(Unsupported);
    if (hostID) {
      const PropertyList info(m.get(cc(",cid"), cc("=pls")));
      char id[sizeof HevcHostID];
      if (!info.string(info.top, id, sizeof id) || strcmp(id, hevc ? HevcHostID : HostID)) return answer(Unsupported);
    }
    if (guestInfo) {
      const PropertyList info(m.get(cc(",gin"), cc("=pls")));
      if (info.dictionary(info.top) < 0) return answer(Parameter);
    }
    // Video multi-session (c/4): the encoder shares the client's UUID space with every live decoder slot, not just the
    // first one - an +enc whose UUID belongs to any live decoder is the same InvalidSession answer.
    bool decoderSame = false;
    for (auto *d : c->live) if (d && !memcmp(d->uuid, h.uuid, 16)) { decoderSame = true; break; }
    if (c->encoderSession || decoderSame) return answer(InvalidSession);
    auto *s = new EncoderSession();
    auto *p = new Plist();
    if (s) s->lock = IOLockAlloc();
    if (!p || !s || !s->lock) {
      if (s && s->lock) IOLockFree(s->lock);
      delete s;
      delete p;
      return answer(Allocation);
    }
    s->client = c;
    s->settings.codec = hevc ? enc::CodecEncodeHevc : enc::CodecEncodeAvc;
    derive(s->hints, s->settings);   // the built-in Hints are admitted in both codecs
    memcpy(s->uuid, h.uuid, sizeof s->uuid);
    const bool sent = sendCreated(*s, h, *p);
    delete p;
    if (!sent) { destroy(s); return Malfunction; }
    c->encoderSession = s;
    return 0;
  }
  auto *s = c->encoderSession;
  if (!s || memcmp(s->uuid, m.h.uuid, 16)) return h.flags == FlagRequest ? answer(InvalidSession) : InvalidSession;
  if (h.type == cc("-enc")) {
    if (m.fields || surfaces) return Parameter;
    abandonSession(c);
    return 0;
  }
  IOLockLock(s->lock);
  // One-way release and UUID removal settle locally. Dispatch only an error
  // for a later request, and never acknowledge stale completions.
  if (s->abandon) {
    IOLockUnlock(s->lock);
    return h.flags == FlagRequest ? answer(InvalidSession) : InvalidSession;
  }
  const auto rc = sessionMessage(*s, m, ids, surfaces);
  IOLockUnlock(s->lock);
  return rc;
}
} // namespace encoder
