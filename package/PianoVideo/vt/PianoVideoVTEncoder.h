// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 OnePlus Pad 2 Pro macOS Port Contributors.
// Copyright (c) 2026 Leo Zhang.
// Copyright (c) 2026 OnePlus Pad 2 Pro macOS Port Contributors.
// Epba request lifetime adapted from Sm8750VideoVTEncHost.cpp (UPSTREAM-full-session-1227).
// Included by VTHost after the transport and IOSurface helpers. The worker is
// the only encoder HFI caller. The session lock covers dispatch, queue writes
// and ACK registration; it is dropped for surface copies and firmware waits.
#pragma once

namespace encoder {
using namespace pianovideo;
using namespace pianovideo::vtencode;

struct EncoderSession {
  Client *client;
  EncoderSession *next = nullptr;   // the client's other sessions, newest first (Client::encoderSession)
  IOLock *lock;
  uint8_t uuid[16];
  bool running = false, abandon = false, configured = false, invalid = false;
  bool prepared = false, draining = false, outputBlocked = false, finishWorker = false;
  bool streamFullRange = false;
  int fault = 0;
  enc::Settings settings;
  Hints hints;
  uint64_t estaRequest = 0, epbaRequest = 0;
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

  struct SourcePin : enc::DirectInput {
    EncoderSession *owner = nullptr;
    SourcePin *next = nullptr;
    IOMemoryDescriptor *memory = nullptr;
    IOMemoryMap *map = nullptr;
    uint64_t *physical = nullptr;
    OSObject *surface = nullptr;         // kernel-surface borrow
    IOUserClient *surfaceClient = nullptr; // client lookup and read-only lock
    vtsurface::Lease lease;
    vtcontract::Surface view;
  };
  SourcePin *activeSources = nullptr;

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
    bool sourceReady = false, fullRange = false;
    uint32_t format = 0;
    SourcePin *pin = nullptr;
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
  // What this stream really carried, for one log line at its first picture and one at its end. The numbers a screen
  // sender's preferences cannot tell: that the hardware encoded, from which input, and when the pictures left.
  struct Witness {
    uint32_t sid = 0, format = 0, formats = 0;   // the latest input format and how many times it changed
    uint64_t openedMs = 0, firstMs = 0, lastMs = 0, gapMs = 0;
    unsigned long long accepted = 0, delivered = 0, failed = 0;
    int64_t firstPts = 0, lastPts = 0;
  } witness;
  bool retune = false;     // the client's hints moved the running stream's rate or key frame distance
  uint32_t refusedKeys = 0, unknownKeys = 0;     // settings already named in the log: a bit per property, a few others
  uint64_t prepareRequest = 0, flushRequest = 0, flushDeadline = 0, invalidateRequest = 0, invalidateDeadline = 0;
  Time cutoff;

  bool isHevc() const { return settings.codec == enc::CodecEncodeHevc; }
  uint32_t sampleCapacity() const { return isHevc() ? HevcSampleCapacity : SampleCapacity; }

  // VT collapses native, framing and transport failures into the same status.
  // Keep the first cause without logging any sample data or guest identifiers.
  int malfunction(const char *operation, int rc = 0, uint32_t bytes = 0) {
    if (!fault)
      IOLog("PianoVideoVT encoder first-error %s rc %d session %08x codec %u submitted %llu bytes %u draining %u\n",
            operation, rc, sid, settings.codec, (unsigned long long)serial, bytes, unsigned(draining));
    return fault = Malfunction;
  }

  // The caller holds the lock. `status` is the guest's or the encoder's verdict on the frame.
  void delivered(const FrameRecord &f, int status) {
    auto &w = witness;
    if (status) { ++w.failed; return; }
    const uint64_t now = nowMs();
    const int64_t pts = f.pts.milliseconds();
    if (!w.delivered++) {
      w.firstMs = w.lastMs = now;
      w.firstPts = pts;
      const auto c = [&](unsigned shift) { const int v = int(w.format >> shift & 255); return v >= 32 && v < 127 ? v : '?'; };
      // Every parameter set the framers admit is chroma_format_idc 1.
      piano_log::logf("PianoVideoVT encoder ", "stream %08x pid %d first picture after %llu ms: %s 4:2:0 %u-bit %s range %ux%u from %c%c%c%c, "
            "fps %u bitrate %u gop %u\n", w.sid, client->pid, (unsigned long long)(now - w.openedMs), isHevc() ? "HEVC" : "H.264",
            settings.tenBit ? 10u : 8u, streamFullRange ? "full" : "video", geometry.width, geometry.height,
            c(24), c(16), c(8), c(0), settings.fps, settings.bitrate, settings.gop);
    }
    if (now - w.lastMs > w.gapMs) w.gapMs = now - w.lastMs;
    w.lastMs = now;
    w.lastPts = pts;
  }
  void reportEnd() {
    const auto &w = witness;
    if (!w.accepted) return;
    piano_log::logf("PianoVideoVT encoder ", "stream %08x pid %d end: accepted %llu delivered %llu failed %llu longest gap %llu ms "
          "pts span %lld ms wall span %llu ms input changes %u\n", w.sid, client->pid, w.accepted, w.delivered, w.failed,
          (unsigned long long)w.gapMs, (long long)(w.lastPts - w.firstPts), (unsigned long long)(w.lastMs - w.firstMs), w.formats);
  }
  // Name each refused setting once: this is where a sender asks for something the encoder does not have.
  void noteRefusal(const char *key, unsigned index, const PropertyList &list, unsigned value, int status) {
    if (index < PropertyCount ? refusedKeys >> index & 1 : unknownKeys >= 8) return;
    if (index < PropertyCount) refusedKeys |= 1u << index;
    else ++unknownKeys;
    char name[80], text[48];
    const auto printable = [](char *s) { for (; *s; ++s) if (*s < 32 || *s == 127) *s = '?'; };
    snprintf(name, sizeof name, "%s", key);
    if (!list.string(value, text, sizeof text)) text[0] = 0;
    printable(name);
    printable(text);
    IOLog("PianoVideoVT encoder pid %d refused setting %s%s%s status %d\n", client->pid, name, *text ? " = " : "", text, status);
  }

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
      malfunction("reply-timeout");
    }
  }

  bool allocateBuffers() {
    // The full geometry closes at reserve time: the rate control picks the stage
    // and the BIN size, and the 10-bit lane (Main10 + P010) doubles the raw stride.
    enc::Geometry next;
    if (!next.configure(geometry.width, geometry.height, settings.codec, settings.rc, settings.tenBit, settings.fastCq)) return false;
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
        hevc->expectAutoLevel(settings.profile, settings.fps, geometry);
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
    if (input.pin) {
      releaseSource(input.pin);
      input.pin = nullptr;
    }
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
    const unsigned count = view.planes ? view.planes : 1;
    enc::InputPlane planes[3];
    for (unsigned i = 0; i < count; ++i) planes[i] = {view.plane[i].offset, view.plane[i].stride};
    // The synchronized map stays held while the copy stages active rows
    // using the locked IOSurface's offsets and strides.
    const enc::InputView source{base, size_t(view.size), view.format, geometry.width, geometry.height, planes, count};
    return enc::copyEncoderInput(source, raw, geometry.rawBytes, geometry, input.fullRange);
  }

  // What a read through one client came to. Refused: that client did not get as far as a read, so another rung
  // may read the surface. Rejected: the record itself is not an encoder source. Unclean: the frame is refused
  // and its client keeps a lock or a lease it would not take back.
  enum class Read : uint8_t { Refused, Rejected, Unclean, Ready };

  static Read releaseLookup(IOUserClient *surfaceClient, vtsurface::Lease &lease, bool locked) {
    uint32_t seed = 0, bytes = sizeof seed;
    if (locked && surfaceLockMethod(surfaceClient, vtsurface::WriteUnlock, lease.id, vtsurface::LockReadOnly, &seed, bytes))
      return Read::Unclean; // The lookup stays alive while an unsuccessful unlock still owns the lock.
    struct Methods {
      IOUserClient *client;
      int call(uint32_t selector, uint32_t surface) { return clientMethod(client, selector, surface, nullptr, nullptr); }
    } methods{surfaceClient};
    if (!lease.dispose(methods)) return Read::Unclean;
    return bytes == sizeof seed ? Read::Ready : Read::Rejected;
  }

  static void releaseSourceMap(SourcePin &pin) {
    OSSafeReleaseNULL(pin.map);
    if (pin.physical) IOFree(pin.physical, pin.count * sizeof(uint64_t));
    pin.physical = nullptr;
    pin.pages = nullptr;
    pin.cpu = nullptr;
  }

  static bool releaseSource(enc::DirectInput *source) {
    auto *pin = static_cast<SourcePin *>(source);
    auto *owner = pin->owner;
    if (owner) {
      auto **link = &owner->activeSources;
      while (*link && *link != pin) link = &(*link)->next;
      if (*link) *link = pin->next;
    }
    releaseSourceMap(*pin);
    const bool completed = !pin->memory->complete();
    OSSafeReleaseNULL(pin->memory);
    Read released = Read::Ready;
    if (pin->surfaceClient) {
      released = releaseLookup(pin->surfaceClient, pin->lease, true);
      if (owner && released == Read::Unclean) {
        if (pin->surfaceClient == owner->surfaces) owner->closeSurfaces(false);
        if (pin->surfaceClient == owner->borrowed) OSSafeReleaseNULL(owner->borrowed);
      }
      OSSafeReleaseNULL(pin->surfaceClient);
    }
    OSSafeReleaseNULL(pin->surface);
    delete pin;
    return completed && released == Read::Ready;
  }

  __attribute__((noinline)) bool captureDirect(const vtcontract::Surface &view, IOMemoryDescriptor *mem, uint64_t offset) {
    if (!piano_video_native_encoder_direct_enabled() || view.planes != 2) return false;
    const pianovideo::session::DirectSurface surface{view.size, {view.plane[0].offset, view.plane[1].offset},
                                                     {view.plane[0].stride, view.plane[1].stride}};
    const auto plan = enc::planRawInput(view.format, surface, geometry, input.fullRange);
    if (plan.refused) return false;
    const size_t bytes = plan.pages * sizeof(uint64_t);
    auto *physical = static_cast<uint64_t *>(IOMalloc(bytes));
    if (!physical) return false;
    for (unsigned i = 0; i < plan.pages; ++i) {
      IOByteCount length = 0;
      physical[i] = mem->getPhysicalSegment(offset + plan.offset + uint64_t(i) * 4096, &length, kIOMemoryMapperNone);
      if (length < 4096 || !physical[i] || (physical[i] & 4095)) {
        IOFree(physical, bytes);
        return false;
      }
    }
    auto *map = mem->createMappingInTask(kernel_task, 0, kIOMapAnywhere, offset, view.size);
    if (!map || !map->getVirtualAddress() || map->getLength() < view.size) {
      OSSafeReleaseNULL(map);
      IOFree(physical, bytes);
      return false;
    }
    auto *pin = new SourcePin;
    if (!pin) {
      map->release();
      IOFree(physical, bytes);
      return false;
    }
    mem->retain();
    pin->owner = this;
    pin->view = view;
    pin->memory = mem;
    pin->map = map;
    pin->physical = physical;
    pin->pages = physical;
    pin->count = plan.pages;
    pin->cpu = reinterpret_cast<const uint8_t *>(map->getVirtualAddress()) + plan.offset;
    pin->release = releaseSource;
    input.pin = pin;
    return true;
  }

#if defined(KERNEL) || defined(PIANO_VIDEO_VT_ENCODER_HOST_TEST)
  // PhysicalReadWindow and copySurfaceSegmentsToRaw, adapted from
  // Sm8750VideoVTEncHost.cpp and Sm8750VideoVTEncoder.h. Piano maps adopted
  // pages individually. Never assume adjacent pages share a virtual run.
  // The surface is validated and locked, and its descriptor prepared.
  __attribute__((noinline)) bool stagePages(const vtcontract::Surface &view, IOMemoryDescriptor *mem, uint64_t base) {
    if (view.planes != 2) return false;
    const bool src10 = enc::isP010(view.format);
    uint64_t start = 0, end = 0;
    const uint8_t *window = nullptr;
    for (unsigned i = 0; i < 2; ++i) {
      const auto &plane = view.plane[i];
      const unsigned rows = i ? enc::chromaSamples(geometry.height) : geometry.height;
      const unsigned bytes = (i ? 2 * enc::chromaSamples(geometry.width) : geometry.width) * (src10 ? 2 : 1);
      for (unsigned row = 0; row < rows; ++row) {
        uint8_t *dst = raw + (i ? geometry.uvOffset : 0) + row * geometry.stride;
        const auto rowOffset = plane.offset + row * plane.stride;
        for (unsigned done = 0; done < bytes;) {
          const auto at = rowOffset + done;
          if (at < start || at >= end) {
            IOByteCount length = 0;
            const uint64_t pa = mem->getPhysicalSegment(base + at, &length, kIOMemoryMapperNone);
            const auto within = pa & (pianoram::kPage - 1);
            const auto page = pa - within;
            if (!pa || !length || !pianoram::linearMapped(page) || !pianoram::pageManaged(page)) return false;
            // WindowServer and GPU pages can be write-combined. A cacheable
            // alias would violate their attributes. Map those via the descriptor.
            const auto attr = pmap_cache_attributes(pianoram::pageOf(page)) & VM_WIMG_MASK;
            if (attr != VM_WIMG_USE_DEFAULT && attr != VM_WIMG_COPYBACK) return false;
            const auto addr = phystokv(page);
            if (!addr) return false;
            window = reinterpret_cast<const uint8_t *>(addr) + within;
            start = at;
            const auto remaining = pianoram::kPage - within;
            end = start + (length < remaining ? length : remaining);
          }
          const unsigned n = end - at < bytes - done ? unsigned(end - at) : bytes - done;
          enc::copyRawSpan(dst, window + (at - start), done, n, src10, geometry.tenBit);
          done += n;
        }
      }
    }
    enc::clearRawPadding(raw, geometry);
    enc::convertRawRange(raw, geometry, view.format, input.fullRange);
    return true;
  }
#endif

  __attribute__((noinline)) bool readMappedSource(const vtcontract::Surface &view, IOMemoryDescriptor *mem, uint64_t offset = 0) {
    if (!mem || offset > mem->getLength() || view.size > mem->getLength() - offset || mem->prepare()) return false;
    // One range decision for direct, staged and pre-install fallback submissions.
    input.fullRange = serial ? streamFullRange : enc::isFullRange(view.format);
    input.format = view.format;
    if (captureDirect(view, mem, offset)) return true; // The pin owns the outstanding prepare.
#if defined(KERNEL) || defined(PIANO_VIDEO_VT_ENCODER_HOST_TEST)
    if (stagePages(view, mem, offset)) return !mem->complete();
#endif
    // kIOMapAnywhere alone, as copyFrameKernel and captureDirect map: 27.3 refuses a read-only mapping of a
    // pool-backed surface's own descriptor (every frame of s36p20 was refused here). The copy only reads.
    auto *map = mem->createMappingInTask(kernel_task, 0, kIOMapAnywhere, offset, view.size);
    const bool copied = map && map->getLength() >= view.size &&
                        stageSource(view, reinterpret_cast<const uint8_t *>(map->getVirtualAddress()));
    OSSafeReleaseNULL(map);
    return !mem->complete() && copied;
  }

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
  // lock held across the read. A staged source releases both here; a direct source transfers both to its pin.
  // The record is judged before a pixel is read and again under the lock against the mapping the lookup named.
  __attribute__((noinline)) Read readLockedSource(IOUserClient *surfaceClient, uint32_t id, uint32_t bytes) {
    vtsurface::Lease lease;
    lease.acquire(id);
    vtcontract::Surface view;
    bool locked = false, ready = false;
    if (validSource(id, bytes, view)) {
      const vtcontract::EncoderSurfaceMapping before(view);
      memset(surfaceResult, 0, SurfaceBytes);
      bytes = SurfaceBytes;
      locked = !surfaceLockMethod(surfaceClient, vtsurface::WriteLock, id, vtsurface::LockReadOnly, surfaceResult, bytes);
      if (locked && validSource(id, bytes, view) && before.matches(view)) {
        auto *mem = IOMemoryDescriptor::withAddressRange(view.base, view.size, kIODirectionOut, client->task);
        ready = readMappedSource(view, mem);
        OSSafeReleaseNULL(mem);
        if (input.pin) {
          surfaceClient->retain();
          input.pin->surfaceClient = surfaceClient;
          input.pin->lease = lease;
          return Read::Ready;
        }
      }
    }
    const auto released = releaseLookup(surfaceClient, lease, locked);
    if (released == Read::Unclean || ready) return released;
    return locked ? Read::Rejected : Read::Refused;
  }

  // piano-video-vt-borrow=3, the decoder's copyFrameKernel: the surface object itself stands in for every refused
  // lookup. The retained object and prepared descriptor provide the backing lifetime on this rung. Its read lock is
  // taken for the read, as a client's is: the producer's GPU job may still be writing the frame.
  // Refused: no object of that id is in the table, or its bytes were not mapped and staged. Rejected: the object is
  // there, and its record is not an encoder source.
  __attribute__((noinline)) Read readKernelSource(uint32_t id) {
    vtcontract::Surface view;
    OSObject *surface = kernelSurfaceFor(id, view);
    if (!surface) return Read::Refused;
    Read read = Read::Refused;
    if (vtcontract::encoderSurface(view, id, geometry.width, geometry.height, settings.tenBit)) {
      const uint8_t *b = reinterpret_cast<const uint8_t *>(surface);
      IOMemoryDescriptor *mem = *reinterpret_cast<IOMemoryDescriptor *const *>(b + 0x30);
      const uint64_t offset = *reinterpret_cast<const uint64_t *>(b + 0x88);
      uint32_t seed = 0;
      const bool locked = !ioSurfaceLock(surface, vtsurface::LockReadOnly, &seed);
      const bool ready = locked && readMappedSource(view, mem, offset);
      if (locked) ioSurfaceUnlock(surface, vtsurface::LockReadOnly, &seed);
      if (ready) {
        if (input.pin) {
          input.pin->surface = surface;
          return Read::Ready;
        }
        read = Read::Ready;
      }
    } else read = Read::Rejected;
    surface->release();
    return read;
  }

  // Caller holds no lock. Each unsuccessful rung unwinds before the next one is tried.
  bool readSource(uint32_t id) {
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
    if (surfaceLookupMiss(own) && pianoVtBorrowMode() >= 3) {
      // 27.3 find_surface admits the owner task, a client that already knows the surface, or a global surface. The
      // application's own pixel buffer, imported by the encoder service, is none of them for a client opened here, and
      // the lookup answers kIOReturnBadArgument (surfaceLookupMiss). Read it through one of the service's own clients,
      // else (borrow 3) through the surface object.
      if (borrowed && lookupSource(borrowed, id, bytes)) OSSafeReleaseNULL(borrowed);   // gone with its owner, or it no longer knows this surface
      if (borrowed) through = borrowed;
      else if (client->pid > 0) count = ownerSurfaceClients(surfaces, client->pid, owners, 8);
      for (unsigned i = 0; i < count && !through; ++i)
        if (!lookupSource(owners[i], id, bytes)) { through = borrowed = owners[i]; kept = i; }
    }
    Read read = Read::Refused;
    if (through) read = readLockedSource(through, id, bytes);
    // No client read it, and ours was refused rather than failed: the surface object (borrow 3). Its verdict is the
    // frame's whenever no client gave one: a record the object's rung refused (8) is not a lookup nobody answered (4).
    Read object = Read::Refused;
    if (read == Read::Refused && surfaceLookupMiss(own) && pianoVtBorrowMode() >= 3) object = readKernelSource(id);
    const bool kernel = object == Read::Ready;
    const bool ready = read == Read::Ready || kernel;
    const Read verdict = read == Read::Refused ? object : read;
    for (unsigned i = 0; i < count; ++i) if (i != kept) owners[i]->release();
    if (read == Read::Unclean) {
      // A lock or a lease its client would not take back. Ours is kept out of circulation with it; the service's
      // is never asked again (the obligation stays visible on it for its owner).
      if (through == surfaces) closeSurfaces(false);
      else OSSafeReleaseNULL(borrowed);
    }
    const uint8_t bit = ready ? (kernel ? 2 : through == surfaces ? 0 : 1)
                      : verdict == Read::Rejected ? 8 : verdict == Read::Unclean ? 16 : 4;
    if (bit && !(borrowNote & bit)) {
      borrowNote |= bit;
      const char *outcome = bit == 1 ? "refused by the service client, read through a client of its own task"
                        : bit == 2 ? "refused by every client, read through the kernel surface object"
                        : bit == 8 ? "not an encoder source: record refused"
                        : bit == 16 ? "its client kept a lock or a lease" : "refused by every client and the kernel surface object";
      IOLog("PianoVideoVT V9k: encoder surface %u %s (lookup %08x, piano-video-vt-borrow %d)\n",
            id, outcome, unsigned(own), pianoVtBorrowMode());
    }
    return ready;
  }

  // Called with the session lock dropped. A canceled prepare stops waiting before it can retire another decoder.
  int startHardware(uint64_t deadline, bool fullRange = false) {
    const auto wanted = [&] {
      IOLockLock(lock);
      const bool active = !abandon && !invalid && nowMs() < deadline;
      IOLockUnlock(lock);
      return active;
    };
    if (!wanted()) return Busy;
    auto nativeSettings = settings;
    nativeSettings.fullRange = fullRange;
    const int rc = startEncoderHardware(nativeSettings, geometry.width, geometry.height, sid, wanted);
    if (rc == native::AdmissionCapacity) return Busy;
    if (rc == kErrNoMemory) return Allocation;
    if (rc) return Malfunction;
    streamFullRange = fullRange;
    if (hevc) hevc->expectColor(settings.transfer, settings.primaries, settings.matrixCoeff, fullRange);
    else avc.expectFullRange(fullRange);
    return 0;
  }
  void closeHardware() {
    if (!sid) return;
    IOLockUnlock(lock);
    const int rc = closeEncoderLease(sid);
    if (activeSources) {
      // An unconfirmed CLOSE/restore leaves these pins owned by the quarantined native transaction.
      // Its checkout must not be reused while one of its surface locks is outstanding.
      closeSurfaces(false);
      for (auto *pin = activeSources; pin; pin = pin->next) pin->owner = nullptr;
      activeSources = nullptr;
    }
    IOLockLock(lock);
    if (rc) malfunction("close", rc);
    sid = 0;
    prepared = draining = false;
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
  int submitCaptured(uint64_t timestamp) {
    if (auto *pin = input.pin) {
      enc::DirectInput *source = pin;
      const int rc = piano_video_native_encoder_submit_direct(sid, &source, geometry.rawBytes, timestamp, input.frame.forceKeyFrame);
      if (!source) {
        releaseSourceMap(*pin); // Only the descriptor and IOSurface ownership are needed after install.
        pin->next = activeSources;
        activeSources = pin;
        input.pin = nullptr;
      }
      if (!rc) __atomic_fetch_add(&gVt.encoderDirect, 1, __ATOMIC_RELAXED);
      if (rc != enc::kCopyRawInput) return rc;
      const bool copied = stageSource(pin->view, reinterpret_cast<const uint8_t *>(pin->map->getVirtualAddress()));
      input.pin = nullptr;
      if (!releaseSource(pin) || !copied) return kErrArgument;
    }
    const int rc = piano_video_native_encoder_submit(sid, raw, geometry.rawBytes, timestamp, input.frame.forceKeyFrame);
    if (!rc) __atomic_fetch_add(&gVt.encoderStaged, 1, __ATOMIC_RELAXED);
    return rc;
  }
  void submitInput() {
    if (!input.request) return;
    int rc = invalid || abandon ? InvalidSession : fault;
    FrameRecord *slot = nullptr;
    // The token names the frame. A still screen sends one pixel buffer again and again, so its UUID may repeat.
    for (auto &f : frames) {
      if (!f.timestamp) { if (!slot) slot = &f; }
      else if (f.token == input.frame.token) rc = Parameter;
    }
    if (!rc && nowMs() >= input.deadline) rc = Busy;
    // A large sample can still be crossing the VT queue after its RAW
    // slot was returned. Keep this request pending, without mapping its
    // surface, while run() pumps output and the guest ACK frees a record.
    if (!rc && !slot) return;
    // Another request can name the same IOSurface under a different VT pixel UUID. Wait for the existing lookup/lock
    // to retire before acquiring it again; IOSurface's invalidate selector is keyed by surface ID.
    if (!rc)
      for (auto *pin = activeSources; pin; pin = pin->next)
        if (pin->view.id == input.surface) return;
    if (!rc && !input.sourceReady) {
      // Validate and acquire the first surface before starting a session or asking an aerials worker to retire.
      IOLockUnlock(lock);
      if (!prepared && !allocateBuffers()) rc = Allocation;
      else if (!(input.sourceReady = readSource(input.surface))) rc = Parameter;
      IOLockLock(lock);
    }
    if (!rc && !serial && prepared && input.fullRange != streamFullRange) {
      // An explicit prepare can precede the first surface. Select the stream's range before its first RAW submission.
      closeHardware();
      rc = fault;
    }
    if (!rc && !prepared) {
      IOLockUnlock(lock);
      rc = startHardware(input.deadline, input.fullRange);
      IOLockLock(lock);
      if (rc == Malfunction) fault = rc;
      if (invalid || abandon) closeHardware();
      prepared = !rc && !invalid && !abandon;
    }
    if (abandon || invalid) rc = InvalidSession;
    if (!rc && nowMs() >= input.deadline) rc = Busy;
    if (!rc && serial > UINT32_MAX) rc = fault = Malfunction;
    if (!rc && retune) {
      auto next = settings;
      derive(hints, next);
      retune = false;
      IOLockUnlock(lock);
      const int tuned = piano_video_native_encoder_retune(sid, next.bitrate, next.peak, next.gop);
      IOLockLock(lock);
      if (tuned) rc = malfunction("retune", tuned);
      else {
        settings.bitrate = next.bitrate;
        settings.peak = next.peak;
        settings.gop = next.gop;
      }
    }
    if (!rc) {
      const uint64_t timestamp = enc::frameNs(unsigned(serial), settings.fps) + 1;
      IOLockUnlock(lock);
      const int submitted = submitCaptured(timestamp);
      IOLockLock(lock);
      if (submitted == 1) return; // hold the source pin or staged snapshot until a RAW return
      if (submitted) rc = malfunction("submit", submitted);
      else {
        ++serial;
        *slot = input.frame;
        slot->timestamp = timestamp;
        slot->deadline = nowMs() + ProgressMs;
        if (witness.format && witness.format != input.format) ++witness.formats;
        witness.format = input.format;
        witness.sid = sid;
        ++witness.accepted;
      }
    }
    if (input.pin) {
      IOLockUnlock(lock);
      const bool released = releaseSource(input.pin);
      IOLockLock(lock);
      if (!released && !rc) rc = fault = Malfunction;
    }
    deferReply(cc("efrm"), input.request, rc, rc ? nullptr : slot);
    input = {};
  }

  void emit(FrameRecord &f, int error, uint32_t bytes) {
    // The client's encoder sessions count together.
    emission = {&f, __atomic_fetch_add(&client->nextEncoderRequest, 1, __ATOMIC_RELAXED), nowMs() + QueueMs, bytes, 0, error, false};
  }
  void advanceEmission() {
    if (nowMs() >= emission.deadline) {
      // An incomplete fragment sequence cannot be followed by another frame.
      outputBlocked |= emission.offset && !emission.final;
      *emission.frame = {};
      malfunction("emission-timeout", 0, emission.bytes);
      emission = {};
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
    if (rc || !bytes || bytes > geometry.bitstreamBytes || !timestamp) { malfunction("take", rc, bytes); return; }
    for (auto &f : frames) {
      if (!f.timestamp || f.timestamp != timestamp) continue;
      const ColorNames color = hints.color;   // the client may describe its content anew while the sample is written
      IOLockUnlock(lock);
      samplePlist->reset();
      const uint32_t n = hevc ?
        sample(sampleData, HevcSampleCapacity, *hevc, annexB, bytes, f.pts, f.duration, *samplePlist,
               geometry.width, geometry.height, f.forceKeyFrame, color) :
        sample(sampleData, SampleCapacity, avc, annexB, bytes, f.pts, f.duration, *samplePlist,
               geometry.width, geometry.height, f.forceKeyFrame, color);
      IOLockLock(lock);
      if (!n) malfunction("sample", 0, bytes);
      if (!abandon) emit(f, n && !invalid ? 0 : Malfunction, invalid ? 0 : n);
      return;
    }
    malfunction("unmatched-fbd", 0, bytes);
  }
  bool pending(bool upToCutoff) const {
    for (const auto &f : frames)
      if (f.timestamp && (!upToCutoff || !cutoff.numeric() || f.pts.atOrBefore(cutoff))) return true;
    return false;
  }
  void advanceFlush() {
    if (!flushRequest || input.request || reply.request) return;
    if (nowMs() >= flushDeadline) malfunction("flush-timeout");
    if (invalid || fault || (!draining && !pending(true))) {
      deferReply(cc("ecfr"), flushRequest, fault ? fault : invalid ? InvalidSession : 0);
      flushRequest = 0;
      return;
    }
    if (!draining) {
      // A published sample still occupies its frame record through the
      // final guest ACK. Draining Iris cannot advance that obligation.
      // Let takeOutput() exhaust ready samples before asking for LAST.
      if (emission.frame) return;
      IOLockUnlock(lock);
      const int rc = piano_video_native_encoder_drain(sid);
      IOLockLock(lock);
      if (rc) malfunction("drain", rc);
      else draining = true;
    } else if (!pending(false)) {
      const int status = piano_video_native_encoder_drain_status(sid);
      if (status < 0) malfunction("drain-status", status);
      if (status != 1) return;
      // A firmware drain fences the submitted batch. The VT cutoff is the
      // minimum completion requirement; later submitted frames may retire too.
      IOLockUnlock(lock);
      const int rc = piano_video_native_encoder_resume(sid);
      IOLockLock(lock);
      if (rc) malfunction("resume", rc);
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
        if (rc) malfunction("poll", rc);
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
            if (f.timestamp && now >= f.deadline) malfunction("output-timeout");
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
    reportEnd();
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


// Join and free a session and every one behind it.
void destroy(EncoderSession *s)
{
  while (s) {
    auto *next = s->next;
    IOLockLock(s->lock);
    s->abandon = true;
    IOLockWakeup(s->lock, s, false);
    while (s->running) IOLockSleep(s->lock, s, THREAD_UNINT);
    IOLockUnlock(s->lock);
    s->freeBuffers();
    IOLockFree(s->lock);
    delete s;
    s = next;
  }
}

// The newest session of that UUID: a client may name its next session like the one still closing.
EncoderSession *encoderFor(const Client *c, const uint8_t *uuid)
{
  auto *s = c->encoderSession;
  while (s && memcmp(s->uuid, uuid, sizeof s->uuid)) s = s->next;
  return s;
}

// The user-client selectors cannot join an encoder worker that is in an HFI
// wait. Keep a retiring session listed until its worker has quiesced.
void reapAbandoned(Client *c)
{
  for (auto **link = &c->encoderSession; *link;) {
    auto *s = *link;
    IOLockLock(s->lock);
    const bool done = s->abandon && !s->running;
    IOLockUnlock(s->lock);
    if (done) {
      *link = s->next;
      s->next = nullptr;
      destroy(s);
    } else link = &s->next;
  }
}

void abandonSession(Client *c, EncoderSession *s)
{
  IOLockLock(s->lock);
  s->abandon = true;
  IOLockWakeup(s->lock, s, false);
  IOLockUnlock(s->lock);
  reapAbandoned(c);
}

bool pixelAttributes(EncoderSession &s, bool tenBit, uint64_t request = 0);

int propertyRequest(EncoderSession &s, const Message &m)
{
  const auto type = m.h.type;
  const bool frozen = s.prepared || s.prepareRequest || s.input.request;
  const bool setting = type == cc("eset") || type == cc("emul");
  auto staged = s.settings;
  auto hints = s.hints;
  Plist *p = nullptr;
  int root = -1, error = 0;
  uint32_t key = 0;
  if (type == cc("ecop") || type == cc("eset")) {
    const PropertyList name(m.get(cc(",key"), cc("=pls")));
    char text[80];
    if (!name.string(name.top, text, sizeof text)) error = Parameter;
    else {
      const auto index = property(text);
      if (setting) {
        const PropertyList value(m.get(cc(",val"), cc("=pls")));
        error = setProperty(index, value, value.top, staged, hints, frozen);
        if (error) s.noteRefusal(text, index, value, value.top, error);
      } else if (index == PropertyCount || !available(Properties[index], s.settings)) error = Unsupported;
      else {
        p = new Plist();
        if (p) root = propertyValue(*p, Properties[index], s.settings, s.hints, error);
        key = cc(",val");
      }
    }
  } else if (type == cc("emul")) {
    const PropertyList list(m.get(cc(",pro"), cc("=pls")));
    const int count = list.dictionary(list.top);
    // Applications send their whole dictionary. As on a stock encoder a key this one does not have is passed over and
    // one bad value does not discard the others; its error is still the reply. The profile goes first, because the
    // dictionary has no order and other values are judged against it.
    if (count < 0) error = Parameter;
    uint32_t seen = 0;
    for (int i = 0; i < 2 * count; ++i) {
      const unsigned at = unsigned(i % count), value = list.reference(list.top, unsigned(count) + at);
      char text[80];
      if (!list.string(list.reference(list.top, at), text, sizeof text)) continue;
      const auto index = property(text);
      const bool profile = index < PropertyCount && Properties[index].kind == Kind::Profile;
      if (profile != (i < count)) continue;
      const uint32_t bit = index < PropertyCount ? 1u << index : 0;
      const int rc = (seen & bit) ? Parameter : setProperty(index, list, value, staged, hints, frozen);
      seen |= bit;
      if (!rc) continue;
      s.noteRefusal(text, index, list, value, rc);
      if (rc != Unsupported && !error) error = rc;
    }
  } else {
    p = new Plist();
    if (p) root = propertyDictionary(*p, s.settings, s.hints, type == cc("esup"));
    key = type == cc("esup") ? cc(",sup") : cc(",pro");
  }
  if (key && !p) error = Allocation;
  bool advertised = false, commit = setting;
  if (setting && s.configured && staged.tenBit != s.settings.tenBit) {
    // ProfileLevel can arrive after esta. Publish the new pool attributes
    // before completing the property write, while the session is still idle.
    commit = advertised = pixelAttributes(s, staged.tenBit);
    if (!advertised) error = Malfunction;
  }
  uint8_t bytes[3072];
  Writer w(bytes, sizeof bytes);
  w.header(type, FlagReply, s.uuid, m.h.request);
  w.s32(cc(",err"), error);
  if (p && !error) w.plist(key, *p, root);
  const bool sent = s.send(w, bytes);
  // Once Epba is sent, keep the native settings coherent with it even if
  // the property reply could not be queued.
  if (commit && (sent || advertised)) {
    if (!frozen) s.settings = staged;   // else the worker reads them, and setProperty left them alone
    s.hints = hints;
    s.retune |= frozen;
  }
  delete p;
  return sent ? 0 : Malfunction;
}

bool pixelAttributes(EncoderSession &s, bool tenBit, uint64_t request)
{
  Plist *p = new Plist();
  if (!p) return false;
  uint8_t bytes[PixelAttributesMessageLimit];
  Writer w(bytes, sizeof bytes);
  w.header(cc("Epba"), request ? FlagHostRequest : 0, s.uuid, request);
  w.plist(cc(",pba"), *p, attributes(*p, s.hints.width, s.hints.height, tenBit, s.isHevc() && tenBitLane()));
  const bool sent = s.send(w, bytes);
  delete p;
  return sent;
}

int sessionMessage(EncoderSession &s, const Message &m, const uint32_t *ids, unsigned surfaces)
{
  const auto type = m.h.type;
  const auto request = m.h.request;
  auto answer = [&](int error) { return s.answer(type, request, error) ? 0 : Malfunction; };
  if (type == cc("Epba")) {
    // The selector cannot block waiting for another call on this client.
    if (!s.estaRequest || s.epbaRequest != request || surfaces) return Parameter;
    const auto *error = m.fixed(cc(",err"), cc("=s32"), 4);
    const int status = error ? int32_t(be32(error)) : 0;
    const uint64_t start = s.estaRequest;
    s.estaRequest = s.epbaRequest = 0;
    if (!s.answer(cc("esta"), start, status)) return Malfunction;
    s.configured = !status;
    return 0;
  }
  if (type == cc("Eemt")) {
    const auto *error = m.fixed(cc(",err"), cc("=s32"), 4);
    auto &e = s.emission;
    if (!error || surfaces || !e.frame || !e.final || e.request != request ||
        nowMs() >= e.deadline) return Parameter;
    s.delivered(*e.frame, e.error ? e.error : int32_t(be32(error)));
    *e.frame = {};
    e = {};
    if (be32(error)) s.malfunction("guest-ack", int32_t(be32(error)));
    return 0;
  }
  if (surfaces && type != cc("efrm")) return answer(Parameter);
  if (request == s.prepareRequest || request == s.input.request || request == s.reply.request ||
      request == s.flushRequest || request == s.invalidateRequest) return Parameter;
  if (s.invalid) return answer(InvalidSession);
  switch (type) {
  case cc("esta"): {
    const auto *dimensions = m.fixed(cc(",vdi"), cc("=wxh"), 8);
    if (s.configured || s.estaRequest) return answer(InvalidSession);
    if (!dimensions) return answer(Parameter);
    enc::Geometry g;
    const int rc = admitDimensions(s.settings.codec, be32(dimensions), be32(dimensions + 4),
                                   s.isHevc() ? piano_video_native_wide_hevc() : piano_video_native_wide_avc(), g);
    if (rc) return answer(rc);
    s.geometry = g;
    s.hints.width = g.width;
    s.hints.height = g.height;
    derive(s.hints, s.settings);
    const uint64_t id = __atomic_fetch_add(&s.client->nextEncoderRequest, 1, __ATOMIC_RELAXED);
    if (!pixelAttributes(s, s.settings.tenBit, id)) return answer(Malfunction);
    s.estaRequest = request;
    s.epbaRequest = id;
    return 0;
  }
  case cc("epfr"):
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
    if (!s.witness.openedMs) s.witness.openedMs = nowMs();
    break;
  }
  case cc("ecfr"): {
    Time cutoff;
    if (!cutoff.read(m, cc(",pts"))) return answer(Parameter);
    if (!s.configured) return answer(InvalidSession);
    if (s.flushRequest || (s.reply.request && s.reply.type == cc("ecfr"))) return answer(Busy);
    if (!s.running) return answer(0);
    s.cutoff = cutoff;
    s.flushRequest = request;
    s.flushDeadline = nowMs() + EncoderSession::ControlMs;
    break;
  }
  case cc("einv"):
    s.invalid = true;
    if (s.estaRequest) {
      const bool sent = s.answer(cc("esta"), s.estaRequest, InvalidSession);
      s.estaRequest = s.epbaRequest = 0;
      if (!sent) return Malfunction;
    }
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
    if (!codec) return answer(Parameter);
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
    // The transport is the client process's. It may open its next session, for a new size or a reconnected receiver, while
    // the last one still runs or is closing, or encode for two applications at once. The native layer admits by load.
    bool same = decoderSame;
    if (auto *old = encoderFor(c, h.uuid)) {
      IOLockLock(old->lock);
      same |= !old->abandon;
      IOLockUnlock(old->lock);
    }
    if (same) return answer(InvalidSession);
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
    s->next = c->encoderSession;
    c->encoderSession = s;
    return 0;
  }
  auto *s = encoderFor(c, m.h.uuid);
  if (!s) return h.flags == FlagRequest ? answer(InvalidSession) : InvalidSession;
  if (h.type == cc("-enc")) {
    if (surfaces) return Parameter;
    abandonSession(c, s);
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
