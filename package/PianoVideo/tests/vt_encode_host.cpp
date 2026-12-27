#include <algorithm>
#include <functional>
#include <type_traits>
// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Drive the real VT dispatcher, IOSurface-copy adapter, worker and serializer.
#define PIANO_VIDEO_VT_ENCODER_HOST_TEST
#include "vt_cancel_kernel_shim.h"
#include "VTEncodeE2Wire.h"
#include "VTEncodeSurfaceFixture.h"
#include "AvcEncodeFixture.h"
#include "HEVCFixture.h"
#include "../VideoOps.h"
#include <deque>

#define PIANO_VIDEO_VT_HOST_TEST
#include "../vt/PianoVideoVTHost.cpp"

// The 10-bit lane gate: the host tests run it closed (default 0).
extern "C" volatile uint32_t piano_video_enc_10bit;
volatile uint32_t piano_video_enc_10bit = 0;

namespace {
using namespace pianovideo;
using namespace vtwire;
using e2host::Bytes;
using e2host::EncoderSurfaceFixture;
using e2host::Message;
using e2host::Time;
using e2host::Uuid;
using e2host::integer64;
using e2host::messageBytes;
using e2host::parameter;
using e2host::plistBytes;
using e2host::timeParameter;
using e2host::word;

constexpr Uuid SessionID{1}, PixelID{2}, WrongID{3};
constexpr Time Pts{-1001, 30000, 3, 2}, Duration{1001, 30000, 1, 0};
constexpr int64_t Token = INT64_MIN;
constexpr uint32_t SurfaceID = 19;
static int task;
constexpr auto &geometry = enc::kAvc1080p;
const size_t YOffset = 32, YPitch = 2048, UVPitch = 2112, UVOffset = YOffset + YPitch * geometry.height + 16;
Bytes source(UVOffset + UVPitch * (geometry.height / 2), 0xca);
constexpr size_t BgraPitch = geometry.width * 4 + 16;
constexpr size_t BgraOffset = 128;
constexpr size_t PackedOffset = 512;              // a packed picture this far into its allocation
constexpr uint64_t PoolOffset = 16u << 20;        // a pool-backed allocation: this far into its descriptor
Bytes bgraSource(BgraOffset + BgraPitch * (geometry.height - 1) + geometry.width * 4, 0xca);
Bytes fullRangeSource(source.size(), 0xca);
std::atomic<bool> foreign{false}, shortLayout{false}, changedLayout{false};
// What selector 4 (IOSurfaceRootUserClient::lookup_surface) answers a surface the client did not admit. 27.3 answers
// every miss with kIOReturnBadArgument: find_surface has no rule for the surface (0xefc444) or the client already knows
// it (0xefc3fc), and both tails add 5 to 0xe00002bd at 0xefc4ec. That is what pad2 printed on every frame of s36p21
// ("lookup e00002c2"). kIOReturnNotPermitted (0xe00002e2) is never 27.3's answer; compatMiss keeps it modelled, the
// code the borrow ladder was first written for.
std::atomic<bool> compatMiss{false};
IOReturn lookupMiss() { return compatMiss ? kIOReturnNotPermitted : kIOReturnBadArgument; }
// When nonzero, our own client's selector 4 fails outright with it: a lookup that did not come back as a miss, so no
// rung of the ladder may take it.
std::atomic<int> ownError{0};
std::atomic<bool> bgraPlaneRecord{false}, changedFormat{false}, changedPlaneCount{false};
std::atomic<uint32_t> sourceFormat{cc("420v")};
std::atomic<unsigned> maps{0}, locks{0}, unlocks{0}, leases{0}, releases{0}, surfaceCloses{0}, stranded{0};   // stranded: leases a
// quarantined checkout keeps, on purpose
bool sourceLocked = false;
const EncoderSurfaceFixture *paddedSource = nullptr;
const EncoderSurfaceFixture::Record *paddedRecord = nullptr;

const Bytes &currentSource(uint32_t format) {
  if (paddedSource) return paddedSource->bytes;
  if (format == enc::kBgra) return bgraSource;
  return format == enc::k420f ? fullRangeSource : source;
}

// Every fake client's lookup and lock answer: the padded record under test, else the 1080p buffers above.
struct SurfaceLayout {
  static void describe(IOExternalMethodArguments *a) {
    assert(a->structureOutputSize == 0xc68);
    auto *p = static_cast<uint8_t *>(a->structureOutput);
    if (paddedRecord) {
      memcpy(p, paddedRecord->data(), paddedRecord->size());
      return;
    }
    memset(p, 0, a->structureOutputSize);
    auto put = [&](unsigned offset, uint64_t value, unsigned size = 8) { memcpy(p + offset, &value, size); };
    const uint32_t format = sourceFormat;
    const auto &buffer = currentSource(format);
    put(0, uintptr_t(buffer.data()));
    put(0x18, SurfaceID, 4);
    put(0x20, shortLayout ? buffer.size() - 1 - (format == enc::kBgra ? 0 : UVPitch) : buffer.size());
    put(0x48, sourceLocked && changedFormat ? enc::k420f : format, 4);
    if (format == enc::kBgra) {
      const bool planeRecord = bgraPlaneRecord != (sourceLocked && changedPlaneCount);
      const size_t stride = BgraPitch - (sourceLocked && changedLayout ? 4 : 0);
      put(0x58, planeRecord, 4);
      if (planeRecord) {
        put(0x88, geometry.width);
        put(0x90, geometry.height);
        put(0xa0, BgraOffset);
        put(0xa8, stride);
      } else {
        put(0x28, geometry.width);
        put(0x30, geometry.height);
        put(0x38, stride);
        put(0x40, BgraOffset);
      }
      return;
    }
    put(0x58, 2, 4);
    put(0x88, geometry.width);
    put(0x90, geometry.height);
    put(0xa0, YOffset);
    put(0xa8, YPitch);
    put(0x120, geometry.width / 2);
    put(0x128, geometry.height / 2);
    put(0x138, UVOffset - (sourceLocked && changedLayout ? 8 : 0));
    put(0x140, UVPitch);
  }
};

// A client the encoder opened for the service's task (IOSurfaceRoot::newUserClient from the kernel).
class SurfaceClient : public IOUserClient {
  bool held = false, invalidated = false;
public:
  bool failInvalidate = false;   // a lease this client will not take back
  IOReturn callExternalMethod(uint32_t selector, IOExternalMethodArguments *a) override {
    if (selector == 2 || selector == 3) {
      using vtsurface::WriteRequest;
      assert(a->structureInputSize == sizeof(WriteRequest));
      const auto &request = *static_cast<const WriteRequest *>(a->structureInput);
      assert(held && request.id == SurfaceID && request.options == 1 && !request.reserved);
      if (selector == 2) {
        assert(!sourceLocked);
        sourceLocked = true;
        ++locks;
        SurfaceLayout::describe(a);
      } else {
        assert(sourceLocked && a->structureOutputSize == 4);
        sourceLocked = false;
        ++unlocks;
      }
      return 0;
    }

    assert(a->scalarInputCount == 1);
    if (selector == 4) {
      // Another task owns the surface, this client was not told of it and it is not global: a miss.
      if (ownError) return ownError;
      if (foreign || a->scalarInput[0] != SurfaceID) return lookupMiss();
      assert(!held && !sourceLocked);
      held = true;
      invalidated = false;
      ++leases;
      SurfaceLayout::describe(a);
    } else if (selector == 56) {
      assert(held && !sourceLocked);
      if (failInvalidate) return kIOReturnNotPermitted;
      invalidated = true;
    } else {
      assert(selector == 1 && held && !sourceLocked);
      if (!invalidated) return kIOReturnNotPermitted;   // the handle of a lease whose invalidation was refused
      held = false;
      ++releases;
    }
    return 0;
  }
  IOReturn clientClose() override {
    assert((held && failInvalidate) || !held);   // a checkout kept out of circulation still owes its lease
    assert(!sourceLocked);
    ++surfaceCloses;
    return 0;
  }
};

// IOSurfaceRoot. The kext reads the 27.3 surface table, its count and the table lock at fixed offsets of this
// object (kernelSurfaceFor), so the fake carries the room, zeroed: nothing is found there until a case pins a
// surface. `attached` is the registry the borrow walk reads.
class SurfaceRoot : public IOService {
  std::vector<IOUserClient *> attached;
public:
  alignas(8) uint8_t fields[0x158] = {};
  unsigned opened = 0, walks = 0;
  IOReturn newUserClient(task_t owner, task_t caller, unsigned type, void *, IOUserClient **out) override {
    assert(owner == &task && caller == owner && type == 0);
    ++opened;
    *out = new SurfaceClient;
    return 0;
  }
  OSIterator *getClientIterator() override {
    ++walks;
    auto *it = new OSIterator;
    it->items.assign(attached.begin(), attached.end());
    return it;
  }
  void attach(IOUserClient *client) { attached.push_back(client); }
  void detach(IOUserClient *client) {
    attached.erase(std::remove(attached.begin(), attached.end(), client), attached.end());
  }
  template <typename Value> void pin(unsigned offset, const Value &value) {
    static_assert(std::is_trivially_copyable_v<Value>, "one raw field");
    memcpy(reinterpret_cast<uint8_t *>(this) + offset, &value, sizeof value);
  }
};
SurfaceRoot *root = nullptr;

// The encoder service's own IOSurfaceRoot client (the CoreVideo side that imported the application's pixel
// buffer). 27.3 find_surface admits it where a client opened for the same task is refused. The counters are its
// lease, lock and close protocol: the encoder never closes this client.
class ServiceClient : public IOUserClient {
  bool held = false, invalidated = false;
public:
  std::string creator = "pid 23, VTEncoderXPCService";
  std::atomic<bool> *destroyed = nullptr;
  bool admit = true, refuseLock = false, failInvalidate = false;
  // 27.3: a client that already holds the surface is not looked up through selector 4 again (lookup_surface's
  // known-surface tail, 0xefc3fc). The service's client imported the application's buffer, so on 26C5035r it answers
  // the same kIOReturnBadArgument as ours, and holds nothing.
  bool knownRefused = false;
  unsigned lookups = 0, locks = 0, unlocks = 0, invalidates = 0, releases = 0, closes = 0, knownMisses = 0;
  ~ServiceClient() override { if (destroyed) *destroyed = true; }
  OSObject *copyProperty(const char *key) override {
    return !strcmp(key, "IOUserClientCreator") ? new OSString(creator.c_str()) : nullptr;
  }
  IOReturn callExternalMethod(uint32_t selector, IOExternalMethodArguments *a) override {
    if (selector == 2 || selector == 3) {
      using vtsurface::WriteRequest;
      assert(a->structureInputSize == sizeof(WriteRequest));
      const auto &request = *static_cast<const WriteRequest *>(a->structureInput);
      assert(held && request.id == SurfaceID && request.options == 1 && !request.reserved);
      if (selector == 2) {
        assert(!sourceLocked);
        if (refuseLock) return kIOReturnNotPermitted;
        sourceLocked = true;
        ++locks;
        SurfaceLayout::describe(a);
      } else {
        assert(sourceLocked && a->structureOutputSize == 4);
        sourceLocked = false;
        ++unlocks;
      }
      return 0;
    }
    assert(a->scalarInputCount == 1 && a->scalarInput[0] == SurfaceID);
    if (selector == 4) {
      if (!admit || knownRefused) {
        if (knownRefused) ++knownMisses;
        return lookupMiss();
      }
      assert(!held && !sourceLocked);   // a client that still owes a lease is never asked again
      held = true;
      invalidated = false;
      ++lookups;
      SurfaceLayout::describe(a);
    } else if (selector == 56) {
      assert(held && !sourceLocked);
      if (failInvalidate) return kIOReturnNotPermitted;
      invalidated = true;
      ++invalidates;
    } else {
      assert(selector == 1 && held && !sourceLocked);
      if (!invalidated) return kIOReturnNotPermitted;
      held = false;
      ++releases;
    }
    return 0;
  }
  IOReturn clientClose() override {
    assert(!held && !sourceLocked);
    ++closes;
    return 0;
  }
};

// A client of another process in the same registry: the walk may read its creator, never its methods.
struct ForeignClient : IOUserClient {
  std::string creator = "pid 417, com.apple.WebKit.GPU";
  unsigned touched = 0;
  OSObject *copyProperty(const char *key) override {
    return !strcmp(key, "IOUserClientCreator") ? new OSString(creator.c_str()) : nullptr;
  }
  IOReturn callExternalMethod(uint32_t, IOExternalMethodArguments *) override {
    ++touched;
    return kIOReturnNotPermitted;
  }
};

// The surface's own descriptor. Its mapping is the one the kernel asked for: [offset, offset + bytes), so a wrong
// offset or length would reach the copy. `mappings` counts what the kext mapped. A read-only mapping is no map:
// 27.3 refuses kIOMapReadOnly on a pool-backed surface descriptor (s36p20: the staged read asked for one, and
// every frame was refused), so the model answers the same and counts the ask in `refusals`.
struct SurfaceDescriptor : IOMemoryDescriptor {
  unsigned mappings = 0, refusals = 0, denials = 0;
  bool deny = false;   // the kernel refuses to map this descriptor at all, flags or no flags
  SurfaceDescriptor(uintptr_t address, uint64_t bytes) { base = address; length = bytes; }
  IOMemoryMap *createMappingInTask(task_t task, uint64_t at, int options, uint64_t offset, uint64_t bytes) override {
    assert(task == kernel_task && prepared && !at && bytes && offset <= length && bytes <= length - offset);
    if (deny) {
      ++denials;
      return nullptr;
    }
    if (options != kIOMapAnywhere) {
      ++refusals;
      return nullptr;
    }
    ++mappings;
    return new IOMemoryMap(base + offset, bytes);
  }
};

// An IOSurface object in the 27.3 layout the kext pins (kernelSurfaceFor and the kernel copy): id +0x10, its
// descriptor +0x30, width +0x58, height +0x60, bytes per row +0x68, bytes per element +0x70, the pixel offset
// within the allocation +0x78, pixel format +0x80, alloc offset +0x88, alloc size +0x90, plane count +0x98, the
// flags word +0x3e8 (bit 9: tiled) and the plane records +0x180 (56 bytes each: width, height, .., offset +0x18,
// bytes per row +0x20, bytes per element +0x30). A packed surface has no record: plane count 0, nothing at +0x180.
class KernelSurface {
  struct Object : OSObject {
    alignas(8) uint8_t fields[0x400] = {};
    std::atomic<bool> *gone;
    explicit Object(std::atomic<bool> &flag) : gone(&flag) {}
    ~Object() { *gone = true; }
  };
  static constexpr uint32_t Capacity = 70;
  Object *object = nullptr;
  uint32_t id = 0;
  OSObject *table[Capacity] = {};
  uint64_t planes[21] = {};
  Bytes pool;   // a pool-backed surface's whole descriptor: other members, then this allocation
  Bytes drawn;  // its pixels, which the producer's GPU job writes no later than the surface's CPU lock returns
  uint64_t place = 0;
  IOLock tableLock;
public:
  SurfaceDescriptor *memory = nullptr;
  std::atomic<bool> released{false};
  unsigned refusals = 0;   // read-only mappings asked of the surface's descriptor, this fixture's lifetime
  unsigned locks = 0, held = 0;
  bool refuseLock = false;
  unsigned mappings() const { return memory ? memory->mappings : 0; }
  // The fixture's pixels stand in the table under `surface`, backed by their own descriptor. `allocOffset`: the
  // allocation's place inside a larger pool descriptor (the pixels are copied there, into `pool`). Every plane
  // offset, a packed picture's too, counts from the allocation, as it does on the object.
  void publish(uint32_t surface, const EncoderSurfaceFixture &pixels, uint64_t allocOffset = 0) {
    assert(!object && surface < Capacity);
    id = surface;
    object = new Object(released);
    const uint8_t *allocation = pixels.bytes.data();
    if (allocOffset) {   // what lies before the allocation is another member's
      pool.assign(size_t(allocOffset) + pixels.bytes.size(), 0x5a);
      drawn.assign(pixels.bytes.begin(), pixels.bytes.end());
      place = allocOffset;
      allocation = pool.data();
    }
    kernelSurfaceLockHook = [this](OSObject *which, bool lock, uint32_t options) -> IOReturn {
      assert(which == object && options == 1);   // kIOSurfaceLockReadOnly
      if (!lock) {
        assert(held--);
        return kIOReturnSuccess;
      }
      if (refuseLock) return kIOReturnBadArgument;
      ++locks;
      ++held;
      if (!drawn.empty()) memcpy(pool.data() + place, drawn.data(), drawn.size());
      return kIOReturnSuccess;
    };
    memory = new SurfaceDescriptor(uintptr_t(allocation), allocOffset + pixels.bytes.size());
    put(0x10, surface);
    put(0x30, static_cast<IOMemoryDescriptor *>(memory));
    put(0x80, pixels.format);
    put(0x88, allocOffset);
    put(0x90, uint64_t(pixels.bytes.size()));
    put(0x98, uint32_t(pixels.planeCount == 1 ? 0 : pixels.planeCount));
    for (unsigned p = 0; p < pixels.planeCount; ++p) {
      planes[7 * p] = p ? (pixels.width + 1) / 2 : pixels.width;
      planes[7 * p + 1] = pixels.rows(p);
      planes[7 * p + 3] = pixels.planes[p].offset;
      planes[7 * p + 4] = pixels.planes[p].stride;
      planes[7 * p + 6] = (pixels.planeCount == 1 ? 4 : pixels.bytesPerElement(p)) | 0x01010000;
    }
    if (pixels.planeCount == 1) {   // packed: the main record is the picture, and +0x180 is never set
      put(0x58, uint64_t(pixels.width));
      put(0x60, uint64_t(pixels.height));
      put(0x68, uint64_t(pixels.planes[0].stride));
      put(0x70, uint16_t(4));
      put(0x78, uint64_t(pixels.planes[0].offset));
      put(0x3e8, uint32_t(0x00400000));   // another flag of the word (disableMapping): not tiling
    } else {
      const uint64_t *records = planes;
      put(0x180, records);
    }
    table[surface] = object;
    OSObject *const *entries = table;
    IOLock *lock = &tableLock;
    root->pin(0xd0, entries);
    root->pin(0xd8, Capacity);
    root->pin(0x140, lock);
  }
  // Out of the table, and the root back to its zeroed state: nothing of this fixture stays pinned there.
  void withdraw() {
    if (!object) return;
    table[id] = nullptr;
    IOLock *noLock = nullptr;
    OSObject *const *noTable = nullptr;
    root->pin(0xd0, noTable);
    root->pin(0xd8, uint32_t(0));
    root->pin(0x140, noLock);
    assert(!held);
    kernelSurfaceLockHook = nullptr;
    drawn.clear();
    object->release();   // the registry's own reference
    object = nullptr;
    refusals += memory->refusals;
    memory->release();
    memory = nullptr;
  }
  template <typename Value> void put(unsigned offset, const Value &value) {
    memcpy(reinterpret_cast<uint8_t *>(object) + offset, &value, sizeof value);
  }
  void plane(unsigned p, unsigned field, uint64_t value) { planes[7 * p + field] = value; }
  // The records array at +0x180 of an object published packed (setLayoutFromDescriptor sets it for 1 to 3 planes).
  void withPlaneRecords() {
    const uint64_t *records = planes;
    put(0x180, records);
  }
};

struct NativeScript {
  std::mutex lock;
  std::condition_variable cv;
  stream::NativeSlots<int> slots;
  stream::Owner &legacySlot() { return slots.lease[0]; }
  const char *args = "";
  std::atomic<unsigned> reserves{0}, prepares{0}, submits{0}, polls{0}, drains{0}, resumes{0}, closes{0};
  std::atomic<unsigned> directSubmits{0}, copySubmits{0};
  std::atomic<bool> deferOutput{false}, malformed{false}, outputMain10{false};
  std::atomic<bool> directEnabled{true}, holdEbd{false}, refuseRetarget{false};
  enc::DirectInput *directInput = nullptr;
  bool holdClose = false, closing = false, failClose = false;
  std::atomic<bool> ignoreKeyFrame{false}, oversizeOutput{false};
  uint32_t bitrate = 0, gop = 0;
  uint32_t encoderCodec = 0;
  enc::Settings preparedSettings;
  enc::Geometry preparedGeometry;
  bool wideHevc = false, wideAvc = false;   // piano_video_native_wide_hevc / _avc: a size past 1920x1080 is admitted
  unsigned outputCount = 0;
  const hevcfixture::Fixture *probeSets = nullptr;
  Bytes *repeatRaw = nullptr;
  bool paused = false;
  struct Submission { uint64_t timestamp; bool forceKeyFrame; };
  std::deque<Submission> inputs;

  void check(uint32_t sid) { assert(slots.find(sid, stream::Kind::Encode) >= 0); }
  void release(uint32_t sid, stream::Kind kind, bool failed = false) {
    const int slot = slots.find(sid, kind);
    assert(slot >= 0 && !slots.lease[slot].closing(sid, false));
    slots.closed(slot, failed, failed ? kErrHfi : 0);
  }
} iris;

Bytes accessUnit(bool first)
{
  Bytes output;
  auto nal = [&](const uint8_t *bytes, size_t count) {
    output.insert(output.end(), {0, 0, 0, 1});
    output.insert(output.end(), bytes, bytes + count);
  };
  // The session's picture names its own parameter sets: 720p and 4K carry the same High/5.0 with their size. A slice
  // header names its picture's sets and frame, never the picture's size, so the slices stay the 1080p fixture's.
  const auto &sets = iris.preparedGeometry.width == 3840 ? encfixture::sets4k
                     : iris.preparedGeometry.width == 1280 ? encfixture::sets720 : encfixture::sets1080p;
  const bool fullRange = iris.preparedSettings.fullRange;
  if (first) {
    nal(fullRange ? sets.fullRangeSps : sets.sps, fullRange ? sets.fullRangeBytes : sets.bytes);
    nal(encfixture::pps, sizeof encfixture::pps);
    nal(encfixture::idr0, sizeof encfixture::idr0);
    // Large synthetic NAL for fragmentation. This tests the wire and slice
    // header, without claiming the padded entropy decodes.
    output.resize(350000, 0x55);
  } else nal(encfixture::p0, sizeof encfixture::p0);
  return output;
}

const hevcfixture::Fixture hevcMain(8, false, 1920, 1088, 150, 8, 0);
const hevcfixture::Fixture hevcHd(8, false, 1280, 736, 150, 16, 0);   // 720p: coded 736 (a 32-row LCU), 16 luma rows cropped
const hevcfixture::Vui hevcFullRangeVui{.fullRange = true};
const hevcfixture::Fixture hevcFullRange(8, false, 1920, 1088, 150, 8, 0, &hevcFullRangeVui);
const hevcfixture::Fixture hevcHdFullRange(8, false, 1280, 736, 150, 16, 0, &hevcFullRangeVui);
Bytes hevcAccessUnit(bool first)
{
  static const hevcfixture::Fixture main10(10, false, 1920, 1088, 150, 8, 0);
  static const hevcfixture::Fixture uhd(8, false, 3840, 2176, 150, 16, 0);
  static const hevcfixture::Fixture uhdFullRange(8, false, 3840, 2176, 150, 16, 0, &hevcFullRangeVui);
  const bool fullRange = iris.preparedSettings.fullRange;
  const hevcfixture::Fixture *narrow = iris.preparedGeometry.width == 1280 ? (fullRange ? &hevcHdFullRange : &hevcHd)
                                                                          : (fullRange ? &hevcFullRange : &hevcMain);
  const auto &fixture = iris.probeSets ? *iris.probeSets : iris.outputMain10 ? main10 :
    iris.preparedGeometry.width == 3840 ? (fullRange ? uhdFullRange : uhd) : *narrow;
  Bytes output;
  const auto append = [&](const Bytes &nal) {
    output.insert(output.end(), {0, 0, 1});
    output.insert(output.end(), nal.begin(), nal.end());
  };
  if (first) {
    append(fixture.vps);
    append(fixture.sps);
    append(fixture.pps);
    append(fixture.slice(19, 2, 0, 0, 350000));
  } else append(fixture.slice(1, 1));
  return output;
}
} // namespace

extern "C" {
bool piano_video_native_ready(){return true;}
bool piano_video_native_wide_hevc(){return iris.wideHevc;}
bool piano_video_native_wide_avc(){return iris.wideAvc;}
int piano_video_native_open(uint32_t *sid){
  std::lock_guard guard(iris.lock);
  unsigned phase = 0;
  return iris.slots.acquire(sid, &phase);
}
unsigned piano_video_native_session_limit(){return iris.slots.sessionLimit();}
// The report tail (video-multi c): this model never refuses by load or IOVA and reads no stale packets, so the counters
// are 0 and every slot reads Idle.
unsigned long long piano_video_native_refused_load(){return 0;}
unsigned long long piano_video_native_refused_iova(){return 0;}
unsigned long long piano_video_native_hfi_stale(){return 0;}
unsigned piano_video_native_slot_count(){return pianovideo::stream::kMaxNativeSessions;}
unsigned piano_video_native_slot_phase(unsigned){return 0;}
int piano_video_native_prepare(uint32_t,const codec::Config *){std::abort();}
int piano_video_native_submit(uint32_t,const uint8_t *,uint32_t,uint64_t,const codec::Config *,pianovideo::timing::Submission){std::abort();}
int piano_video_native_poll(uint32_t,pianovideo::native::Frame *){std::abort();}
int piano_video_native_frame_release(uint32_t,pianovideo::native::Frame *){std::abort();}
bool piano_video_native_direct(uint32_t,pianovideo::CopyReason *){return false;}
pianovideo::CopyReason piano_video_native_direct_plan(uint32_t,uint64_t,const uint64_t *,const uint64_t *,uint64_t *,uint64_t *){std::abort();}
int piano_video_native_output_arm(uint32_t,uint64_t,IOMemoryDescriptor *,uint32_t,pianovideo::CopyReason *){std::abort();}
void piano_video_native_cancel(uint32_t){std::abort();}
int piano_video_native_close(uint32_t sid, bool *dmaStopped){
  std::lock_guard guard(iris.lock);
  iris.release(sid, stream::Kind::Decode);
  if(dmaStopped)*dmaStopped=true;
  return 0;
}
// K11 #32: the host model has no live IRQ line, so the wait is exactly the old one-millisecond poll.
uint32_t piano_video_native_arm(void){return 0;}
bool piano_video_native_wait(uint32_t,uint32_t,bool){IOSleep(1);return false;}
void piano_video_native_wake(void){}

int piano_video_native_drain(uint32_t){std::abort();}
int piano_video_native_drain_status(uint32_t,uint64_t *){std::abort();}

bool piano_video_native_encoder_enabled(){return enc::vtBootEnabled(iris.args);}
bool piano_video_native_encoder_hevc_enabled(){return enc::hevcBootEnabled(iris.args);}
bool piano_video_native_encoder_direct_enabled(){return iris.directEnabled;}
int piano_video_native_encoder_reserve(uint32_t codec, uint32_t *sid) {
  assert(piano_video_native_encoder_enabled());
  assert(codec == enc::CodecEncodeAvc || (codec == enc::CodecEncodeHevc && piano_video_native_encoder_hevc_enabled()));
  std::lock_guard guard(iris.lock);
  unsigned phase = 0;
  const int rc = iris.slots.acquire(sid, &phase, stream::Kind::Encode);
  if (!rc) {
    ++iris.reserves;
    iris.encoderCodec = codec;
  }
  return rc == -16 ? native::AdmissionCapacity : rc;
}
int piano_video_native_encoder_prepare(uint32_t sid,const enc::Settings *settings,uint32_t width,uint32_t height) {
  std::lock_guard guard(iris.lock);
  assert(settings->codec == iris.encoderCodec);
  // 1280x720 is narrow for both codecs; 3840x2160 only with the codec's wide flag (piano_video_native_wide_*).
  assert((width == geometry.width && height == geometry.height) || (width == 1280 && height == 720) ||
         (((settings->codec == enc::CodecEncodeHevc && iris.wideHevc) ||
           (settings->codec == enc::CodecEncodeAvc && iris.wideAvc)) && width == 3840 && height == 2160));
  if (!enc::admitted(*settings)) return kErrArgument;
  const int slot = iris.slots.find(sid, stream::Kind::Encode);
  assert(slot >= 0 && iris.slots.lease[slot].start(sid) && iris.inputs.empty() && !iris.paused);
  iris.outputCount = 0;
  iris.bitrate = settings->bitrate;
  iris.gop = settings->gop;
  iris.preparedSettings = *settings;
  assert(iris.preparedGeometry.configure(width, height, settings->codec, settings->rc, settings->tenBit));
  ++iris.prepares;
  return 0;
}
int piano_video_native_encoder_submit(uint32_t sid,const uint8_t *raw,uint32_t size,uint64_t timestamp,bool forceKeyFrame) {
  std::lock_guard guard(iris.lock);
  iris.check(sid);
  assert(!sourceLocked && !iris.paused && timestamp && size == iris.preparedGeometry.rawBytes);
  if (iris.repeatRaw && !iris.repeatRaw->empty()) {
    // Identical probe surface. Compare every byte to the independently checked first conversion.
    assert(iris.repeatRaw->size() == size && !memcmp(raw, iris.repeatRaw->data(), size));
  } else if (paddedSource) {
    paddedSource->checkRaw(raw, iris.preparedGeometry, iris.preparedSettings.fullRange);
    if (iris.repeatRaw) iris.repeatRaw->assign(raw, raw + size);
  } else if (sourceFormat == enc::kBgra || sourceFormat == enc::k420f) {
    const uint8_t bgraY[2][2] = {{63,173},{32,235}};
    const uint8_t fullY[] = {16,235}, bgraUV[] = {128,128}, fullUV[] = {16,240};
    const bool bgra = sourceFormat == enc::kBgra;
    for (unsigned row = 0; row < geometry.height; ++row)
      for (unsigned x = 0; x < geometry.width; ++x)
        assert(raw[row * geometry.stride + x] == (bgra ? bgraY[row % 2][x % 2] : fullY[x % 2]));
    const auto *expectedUV = bgra ? bgraUV : fullUV;
    for (unsigned row = 0; row < geometry.height / 2; ++row)
      for (unsigned x = 0; x < geometry.width; ++x)
        assert(raw[geometry.uvOffset + row * geometry.stride + x] == expectedUV[x % 2]);
  } else {
    for (unsigned row = 0; row < geometry.height; ++row)
      assert(!memcmp(raw + row * geometry.stride, source.data() + YOffset + row * YPitch, geometry.width));
    for (unsigned row = 0; row < geometry.height / 2; ++row)
      assert(!memcmp(raw + geometry.uvOffset + row * geometry.stride, source.data() + UVOffset + row * UVPitch, geometry.width));
  }
  assert(raw[iris.preparedGeometry.height * iris.preparedGeometry.stride] == 0 && raw[size - 1] == 0);
  iris.inputs.push_back({timestamp, forceKeyFrame});
  ++iris.copySubmits;
  ++iris.submits;
  return 0;
}
int piano_video_native_encoder_submit_direct(uint32_t sid,enc::DirectInput **source,uint32_t size,uint64_t timestamp,bool forceKeyFrame) {
  std::lock_guard guard(iris.lock);
  iris.check(sid);
  assert(!iris.directInput && paddedSource && source && *source && !iris.paused && timestamp);
  auto &pin = *static_cast<encoder::EncoderSession::SourcePin *>(*source);
  const auto &g = iris.preparedGeometry;
  assert(pin.memory->prepared == 1 && (pin.surface ? !sourceLocked : sourceLocked));
  assert(pin.count * 4096 == size && size == g.rawBytes && pin.cpu == paddedSource->bytes.data() + paddedSource->planes[0].offset);
  assert(pin.pages[0] == 0x10000000 + paddedSource->planes[0].offset && pin.pages[pin.count - 1] == pin.pages[0] + size - 4096);
  if (iris.refuseRetarget) return enc::kCopyRawInput;
  iris.directInput = std::exchange(*source, nullptr);
  iris.inputs.push_back({timestamp, forceKeyFrame});
  ++iris.directSubmits;
  ++iris.submits;
  return 0;
}
int piano_video_native_encoder_retune(uint32_t sid,uint32_t bitrate,uint32_t peak,uint32_t gop) {
  std::lock_guard guard(iris.lock);
  iris.check(sid);
  auto next = iris.preparedSettings;
  next.bitrate = bitrate;
  next.peak = peak;
  next.gop = gop;
  assert(!iris.paused && enc::admitted(next));
  iris.preparedSettings = next;
  iris.bitrate = bitrate;
  iris.gop = gop;
  return 0;
}
int piano_video_native_encoder_poll(uint32_t sid) {
  enc::DirectInput *retired = nullptr;
  {
    std::lock_guard guard(iris.lock);
    iris.check(sid);
    ++iris.polls;
    if (!iris.holdEbd) retired = std::exchange(iris.directInput, nullptr);
  }
  return !retired || retired->release(retired) ? 0 : kErrHfi;
}
int piano_video_native_encoder_take(uint32_t sid,uint8_t *data,uint32_t cap,uint32_t *bytes,uint64_t *timestamp) {
  std::lock_guard guard(iris.lock);
  iris.check(sid);
  if (iris.directInput || iris.inputs.empty() || (iris.deferOutput && !iris.paused)) return 1;
  const auto input = iris.inputs.front();
  iris.inputs.pop_front();
  const bool sync = iris.outputCount++ == 0 || (input.forceKeyFrame && !iris.ignoreKeyFrame);
  auto nal = iris.encoderCodec == enc::CodecEncodeHevc ? hevcAccessUnit(sync) : accessUnit(sync);
  if (iris.malformed) nal.resize(5);
  assert(nal.size() <= cap);
  *timestamp = input.timestamp;
  *bytes = iris.oversizeOutput ? cap + 1 : uint32_t(nal.size());
  memcpy(data, nal.data(), nal.size());
  return 0;
}
int piano_video_native_encoder_drain(uint32_t sid) {
  std::lock_guard guard(iris.lock);
  iris.check(sid);
  assert(!iris.paused);
  iris.paused = true;
  ++iris.drains;
  return 0;
}
int piano_video_native_encoder_drain_status(uint32_t sid) {
  std::lock_guard guard(iris.lock);
  iris.check(sid);
  assert(iris.paused);
  return iris.inputs.empty();
}
int piano_video_native_encoder_resume(uint32_t sid) {
  std::lock_guard guard(iris.lock);
  iris.check(sid);
  assert(iris.paused && iris.inputs.empty());
  iris.paused = false;
  ++iris.resumes;
  return 0;
}
int piano_video_native_encoder_close(uint32_t sid) {
  std::unique_lock guard(iris.lock);
  iris.closing = true;
  iris.cv.notify_all();
  assert(iris.cv.wait_for(guard, std::chrono::seconds(3), []{return !iris.holdClose;}));
  iris.release(sid, stream::Kind::Encode, iris.failClose);
  iris.closing = false;
  iris.paused = false;
  iris.inputs.clear();
  ++iris.closes;
  const bool failed = iris.failClose;
  auto *retired = failed ? nullptr : std::exchange(iris.directInput, nullptr);
  guard.unlock();
  return failed || (retired && !retired->release(retired)) ? kErrHfi : 0;
}
}

namespace {
// REA-vt-encode-12902: Apple's guest appends the pixel buffer's CV attachments (,pat), the IOSurface bulk block
// (,bat) and the IOSurface data properties (,dp0..,dp4) after the four core atoms. The keys are the measured ones
// (AppendPixelBufferAndIOSurfaceAttachments, sub_196ff86c0); the encoder never reads the payloads.
enum Attachment : unsigned { kPat = 1u << 0, kBat = 1u << 1, kDp0 = 1u << 2, kProbe = kPat, kGuest = kPat | kBat | kDp0,
                             kEvery = 0x7f };
static_assert(cc(",pat") == 0x2c706174 && cc(",bat") == 0x2c626174 && cc(",dp0") == 0x2c647030);
void attachments(Bytes &b, unsigned atoms) {
  if (atoms & kPat) { // the probe's only CV attachment: {IOSurfaceProperties: {}}
    Plist p;
    const int properties = p.dict(nullptr, nullptr, 0), key = p.string("IOSurfaceProperties");
    parameter(b, cc(",pat"), cc("=pls"), plistBytes(p, p.dict(&key, &properties, 1)));
  }
  if (atoms & kBat) parameter(b, cc(",bat"), cc("=dat"), Bytes(132, 0x5a));
  constexpr uint32_t data[] = {cc(",dp0"), cc(",dp1"), cc(",dp2"), cc(",dp3"), cc(",dp4")};
  for (unsigned i = 0; i < 5; ++i)
    if (atoms & (kDp0 << i)) parameter(b, data[i], cc("=dat"), Bytes(64 + 8 * i, uint8_t(0x11 * (i + 1))));
}

struct Harness {
  bool extraMetadata = false;
  std::mutex mutex;
  std::condition_variable cv;
  std::deque<Bytes> replies;
  size_t queued = 0, stallCount = 0;
  unsigned firstStallPoll = 0, lastStallPoll = 0;
  bool blockEmits = false;
  void *client = droidvm_vthost_client_open(this, enqueue, &task, 23, {});
  uint64_t rid = 1;

  ~Harness(){close();}
  void close() {
    if (client) droidvm_vthost_client_close(std::exchange(client, nullptr));
  }
  static bool enqueue(void *arg,const uint8_t *data,uint32_t bytes) {
    auto &h = *static_cast<Harness *>(arg);
    std::lock_guard guard(h.mutex);
    assert(bytes <= 0x4000);
    if (h.queued + bytes > 0x8000 || (h.blockEmits && be32(data + 8) == cc("Eemt"))) {
      h.lastStallPoll = iris.polls;
      if (!h.stallCount) h.firstStallPoll = h.lastStallPoll;
      ++h.stallCount;
      h.cv.notify_one();
      return false;
    }
    h.queued += bytes;
    h.replies.emplace_back(data, data + bytes);
    h.cv.notify_one();
    return true;
  }
  Bytes receive() {
    std::unique_lock guard(mutex);
    assert(cv.wait_for(guard, std::chrono::seconds(3), [&]{return !replies.empty();}));
    auto b = std::move(replies.front());
    replies.pop_front();
    queued -= b.size();
    return b;
  }
  void empty() {
    std::lock_guard guard(mutex);
    assert(replies.empty());
  }
  void stalled() {
    std::unique_lock guard(mutex);
    assert(cv.wait_for(guard, std::chrono::seconds(3), [&]{return stallCount >= 2;}));
    assert(lastStallPoll > firstStallPoll);
  }
  Bytes request(uint32_t op,const Uuid &uuid = SessionID) {
    return messageBytes(op, FlagRequest, uuid, rid++);
  }
  int sendWithSlots(const Bytes &b, const uint64_t *input, unsigned count) {
    uint64_t status = 0;
    if (!vtcontract::sendScalars(input, count, &status, 1) || input[0] != b.size() || b.size() < HeaderBytes)
      return kIOReturnNotPermitted;
    uint32_t ids[vtcontract::kMaxSidebandSurfaces];
    unsigned used = 0;
    const bool strict = vtencode::operation(be32(b.data() + 8)) && piano_video_native_encoder_enabled();
    if (!vtcontract::sidebandSurfaces(input + 1, count - 1, strict, ids, used)) return kIOReturnNotPermitted;
    return droidvm_vthost_message(client, b.data(), uint32_t(b.size()), ids, used);
  }
  int send(const Bytes &original, uint32_t surface = 0) {
    Bytes extended;
    if (extraMetadata) {
      extended = original;
      word(extended, cc(",ext"), cc("=u32"), 77);
    }
    const auto &b = extraMetadata ? extended : original;
    const uint64_t input[6] = {b.size(), surface, 0, 0, 0, 0};
    return sendWithSlots(b, input, 6);
  }
  void expect(uint32_t op, int status, uint64_t request = 0) {
    const auto b = receive();
    Message m;
    assert(m.read(b) && m.h.type == op && m.h.flags == FlagReply && (!request || request == m.h.request));
    const auto *error = m.getFixed<4>(cc(",err"), cc("=s32"));
    assert(error && int32_t(be32(error)) == status);
    if (op == cc("efrm") && piano_video_native_encoder_enabled()) {
      const auto *info = m.getFixed<4>(cc(",inf"), cc("=u32"));
      assert(info && be32(info) == (status ? 0u : 1u));
    }
  }
  void control(uint32_t op, int status) {
    auto b = request(op);
    assert(!send(b));
    expect(op, status, be64(b.data() + 32));
  }
  Bytes createRequest(uint32_t codec = cc("avc1"), const char *id = vtencode::HostID) {
    auto b = request(cc("+enc"));
    word(b,cc(",cod"),cc("=s32"),codec);
    word(b,cc(",ver"),cc("=u32"),6);
    Plist p;
    parameter(b, cc(",cid"), cc("=pls"), plistBytes(p, p.string(id)));
    return b;
  }
  void create(bool hevc = false, const char *hostID = nullptr, uint32_t width = geometry.width, uint32_t height = geometry.height) {
    auto b = createRequest(hevc ? cc("hvc1") : cc("avc1"), hostID ? hostID : hevc ? vtencode::HevcHostID : vtencode::HostID);
    assert(!send(b));
    expect(cc("+enc"), 0);
    configure(width, height);
  }
  void configure(uint32_t width, uint32_t height, bool tenBit = false) {
    auto b = request(cc("esta"));
    Bytes dimensions(8);
    put32(dimensions.data(), width);
    put32(dimensions.data()+4, height);
    parameter(b, cc(",vdi"), cc("=wxh"), dimensions);
    assert(!send(b));
    expectAttributes(width, height, tenBit);
    expect(cc("esta"), 0);
  }
  void expectAttributes(uint32_t width, uint32_t height, bool tenBit) {
    auto attrs = receive();
    Message m;
    assert(m.read(attrs) && m.h.type == cc("Epba") && m.h.flags == 0 && m.uuid == SessionID);
    const auto pb = m.get(cc(",pba"), cc("=pls"));
    assert(pb);
    const e2host::PlistView p(*pb);
    const auto format = p.key(p.top, "PixelFormatType").value();
    if (tenBit) {
      const auto formats = p.references(format, false);
      assert(formats && formats->size() == 2);
      assert(p.integer((*formats)[0]) == enc::kX420 && p.integer((*formats)[1]) == enc::kXF20);
    } else {
      const auto formats = p.references(format, false);
      assert(formats && formats->size() == 4);
      assert(p.integer((*formats)[0]) == enc::k420v);
      assert(p.integer((*formats)[1]) == enc::k420f);
      assert(p.integer((*formats)[2]) == enc::kf420);
      assert(p.integer((*formats)[3]) == enc::kBgra);
    }
    assert(p.integer(p.key(p.top, "Width").value()) == width);
    assert(p.integer(p.key(p.top, "Height").value()) == height);
    if (iris.directEnabled) {
      assert(p.integer(p.key(p.top, "BytesPerRowAlignment").value()) == (tenBit ? 256 : 128));
      assert(p.integer(p.key(p.top, "PlaneAlignment").value()) == 4096);
      assert(p.integer(p.key(p.top, "ExtendedPixelsBottom").value()) == ((height + 31) & ~31u) - height);
    } else {
      assert(!p.key(p.top, "BytesPerRowAlignment") && !p.key(p.top, "PlaneAlignment") && !p.key(p.top, "ExtendedPixelsBottom"));
    }
  }
  Bytes frame(Time pts = Pts, const Uuid &uuid = SessionID, int64_t token = Token, unsigned atoms = 0, const Uuid &pixel = PixelID) {
    auto b = request(cc("efrm"), uuid);
    integer64(b, cc(",frm"), token);
    parameter(b, cc(",uui"), cc("=uui"), pixel);
    timeParameter(b, cc(",pts"), pts);
    timeParameter(b, cc(",dur"), Duration);
    attachments(b, atoms);
    return b;
  }
  void flush(Time cutoff) {
    auto b = request(cc("ecfr"));
    timeParameter(b, cc(",pts"), cutoff);
    assert(!send(b));
  }
  void destroySession() { assert(!send(messageBytes(cc("-enc"), 0, SessionID, 0))); }
  void waitWorker() {
    auto *s = static_cast<Client *>(client)->encoderSession;
    if (!s) return;
    IOLockLock(s->lock);
    while (s->running) IOLockSleep(s->lock, s, THREAD_UNINT);
    IOLockUnlock(s->lock);
  }

  int ack(uint64_t id, const Uuid &uuid = SessionID) {
    auto b = messageBytes(cc("Eemt"), FlagGuestReply, uuid, id);
    word(b, cc(",err"), cc("=s32"), 0);
    return send(b);
  }
  bool anyFragments = false;   // the sample's size, not its fragment count, is under test
  std::pair<uint64_t,Bytes> emission(int error, bool fragmentExpected = false, int64_t token = Token, const Uuid &pixel = PixelID) {
    e2host::FragmentReader reader;
    uint64_t id = 0;
    unsigned fragments = 0;
    for (;;) {
      auto b = receive();
      Message msg;
      assert(msg.read(b) && msg.h.type == cc("Eemt") && msg.uuid == SessionID);
      if (!fragments) {
        id = msg.h.request;
        const auto *frameError = msg.getFixed<4>(cc(",err"), cc("=s32"));
        assert(frameError && int32_t(be32(frameError)) == error);
      }
      assert(id == msg.h.request && reader.receive(b, SessionID));
      ++fragments;
      if (msg.h.flags == FlagHostRequest) break;
      assert(msg.h.flags == 0x10);
      if (fragments == 1) assert(ack(id) == vtencode::Parameter);
    }
    assert(anyFragments || (fragments > 1) == fragmentExpected);
    assert(reader.frame.token == token && reader.frame.pixel == pixel);
    return {id, std::move(reader.sample)};
  }
};

constexpr char Enabled[] = "piano-video-enc=1 piano-video-vt-enc=1";
constexpr char HevcEnabled[] = "piano-video-enc=1 piano-video-vt-enc=1 piano-video-enc-hevc=1";

Bytes inventory(Harness &h, unsigned count)
{
  auto b = h.request(cc("encs"));
  word(b, cc(",ver"), cc("=u32"), 6);
  assert(!h.send(b));
  const auto reply = h.receive();
  Message m;
  assert(m.read(reply) && m.h.type == cc("encs") && m.h.flags == FlagReply);
  const auto *version = m.getFixed<4>(cc(",ver"), cc("=u32"));
  assert(version && be32(version) == 6);
  const auto val = m.get(cc(",enc"), cc("=pls"));
  assert(val);
  e2host::PlistView p(*val);
  const auto list = p.references(p.top, false);
  assert(list && list->size() == count);
  if (count) {
    const auto entry = list->front();
    assert(p.integer(p.key(entry, "VTCodecType").value()) == cc("avc1"));
    assert(p.string(p.key(entry, "CMClassImplementationID").value()) == vtencode::HostID);
    assert(p.string(p.key(entry, "VTHostEncoderID").value()) == vtencode::HostID);
    // E2 row 4: the truthful profile array, so VideoToolbox filters before selection.
    const auto profiles = p.references(p.key(entry, "VTSupportedProfileArray").value(), false);
    assert(profiles && profiles->size() == vtencode::AvcProfileLevelCount);
    bool haveHigh = false, haveBaseline13 = false;
    for (const auto ref : *profiles) {
      const auto name = *p.string(ref);
      haveHigh |= name == "H264_High_AutoLevel";
      haveBaseline13 |= name == "H264_Baseline_1_3";
    }
    assert(haveHigh && haveBaseline13);
  }
  if (count == 2) {
    const auto entry = (*list)[1];
    assert(p.integer(p.key(entry, "VTCodecType").value()) == cc("hvc1"));
    assert(p.string(p.key(entry, "CMClassImplementationID").value()) == vtencode::HevcHostID);
    assert(p.string(p.key(entry, "VTHostEncoderID").value()) == vtencode::HevcHostID);
    assert(p.string(p.key(entry, "VTCodecName").value()) == "HEVC Main (8-bit)");
    const auto profiles = p.references(p.key(entry, "VTSupportedProfileArray").value(), false);
    assert(profiles && profiles->size() == 2);
    assert(*p.string(profiles->front()) == "HEVC_Main_AutoLevel");
  }
  return reply;
}

Bytes decoders()
{
  Harness h;
  const auto b = h.request(cc("decs"));
  assert(!h.send(b));
  return h.receive();
}

void defaultOff()
{
  const auto before = decoders();
  for (const char *args : {"", "piano-video-enc=0 piano-video-vt-enc=1",
                           "piano-video-enc=1 piano-video-vt-enc=0", "piano-video-enc=1",
                           "piano-video-enc=1 piano-video-enc=0 piano-video-vt-enc=1",
                           "piano-video-enc=1 piano-video-enc-vt=1",
                           "piano-video-enc-hevc=1",
                           "piano-video-enc=0 piano-video-vt-enc=1 piano-video-enc-hevc=1",
                           "piano-video-enc=1 piano-video-vt-enc=0 piano-video-enc-hevc=1"}) {
    iris.args = args;
    Harness h;
    inventory(h, false);
    assert(!h.send(h.createRequest()));
    h.expect(cc("+enc"), vtencode::InvalidSession);
    assert(!h.send(h.createRequest(cc("hvc1"), vtencode::HevcHostID)));
    h.expect(cc("+enc"), vtencode::InvalidSession);
    h.control(cc("epfr"), vtencode::InvalidSession);
    assert(!h.send(h.frame(), SurfaceID));
    h.expect(cc("efrm"), vtencode::InvalidSession);
    h.empty();
    assert(!iris.reserves && !iris.prepares && !iris.polls && !maps && !locks && !leases);
    assert(decoders() == before);
  }
  iris.args = Enabled;
  assert(decoders() == before);
  Harness baseline;
  const auto avcInventory = inventory(baseline, 1);
  for (const char *args : {Enabled, "piano-video-enc=1 piano-video-vt-enc=1 piano-video-enc-hevc=0",
                          "piano-video-enc=1 piano-video-vt-enc=1 piano-video-enc-hevc",
                          "piano-video-enc=1 piano-video-vt-enc=1 piano-video-enc-hevc=01",
                          "piano-video-enc=1 piano-video-vt-enc=1 piano-video-enc-hevc=1 piano-video-enc-hevc=0"}) {
    iris.args = args;
    Harness h;
    assert(inventory(h, 1) == avcInventory);
    assert(decoders() == before);
    assert(!h.send(h.createRequest(cc("hvc1"), vtencode::HevcHostID)));
    h.expect(cc("+enc"), vtencode::Unsupported);
    assert(!iris.reserves && !iris.prepares && !iris.polls);
  }
  {
    iris.args = "piano-video-enc=1 piano-video-vt-enc=1 piano-video-enc-hevc=1 "
                "piano-video-enc=1 piano-video-vt-enc=1 piano-video-enc-hevc=1";
    Harness merged;
    inventory(merged, 2);
    assert(!iris.reserves && !iris.prepares);
  }
  iris.args = Enabled;
  Harness h;
  assert(!h.send(h.createRequest(cc("avc1"), "paravirtualized:com.unixnu.pianovideo.encoder.avc")));
  h.expect(cc("+enc"), vtencode::Unsupported);
}

Bytes setNumber(Harness &h, const char *name, int64_t number)
{
  auto b = h.request(cc("eset"));
  Plist key, value;
  parameter(b, cc(",key"), cc("=pls"), plistBytes(key, key.string(name)));
  parameter(b, cc(",val"), cc("=pls"), plistBytes(value, value.integer(number)));
  return b;
}

void appendKeyFrameOption(Bytes &b, bool force, bool wrongType = false)
{
  Plist p;
  const int key = p.string("ForceKeyFrame");
  const int value = wrongType ? p.integer(force) : p.boolean(force);
  parameter(b, cc(",fpr"), cc("=pls"), plistBytes(p, p.dict(&key, &value, 1)));
}

Atom child(Atom parent, uint32_t type)
{
  Atom result;
  assert(vtcontract::unique(parent.body, parent.size, type, result));
  return result;
}

void validateSample(const Bytes &bytes, Time pts, bool sync)
{
  Atom sample = child({0, bytes.data(), uint32_t(bytes.size())}, cc("sbuf"));
  const auto timing = child(sample, cc("stia"));
  assert(timing.size == 72);
  const Time times[] = {Duration, pts, pts};
  for (unsigned i = 0; i < 3; ++i) {
    const auto *p = timing.body + 24 * i;
    assert(e2host::little(p, 8) == uint64_t(times[i].value) && e2host::little(p + 8, 4) == unsigned(times[i].scale));
    assert(e2host::little(p + 12, 4) == times[i].flags && e2host::little(p + 16, 8) == unsigned(times[i].epoch));
  }
  const auto format = child(sample, cc("fdsc"));
  const auto dims = child(format, cc("vdim"));
  assert(dims.size == 8 && e2host::little(dims.body, 4) == 1920 && e2host::little(dims.body + 4, 4) == 1080);
  const auto codec = child(format, cc("codc"));
  assert(codec.size == 4 && e2host::little(codec.body, 4) == cc("avc1"));
  const auto ext = child(child(format, cc("extn")), cc("dict"));
  Atom desc, config;
  assert(vtcontract::dictionaryEntry(ext.body, ext.size, 49, "", desc) && desc.type == cc("dict"));
  assert(vtcontract::dictionaryEntry(desc.body, desc.size, 105, "", config) && config.type == cc("datv"));
  const uint8_t *avcC = nullptr;
  uint32_t n = 0;
  assert(vtcontract::plistData(config.body, config.size, avcC, n));
  assert(n == 15 + sizeof encfixture::sps + sizeof encfixture::pps && avcC[1] == 100 && avcC[3] == 50 && avcC[4] == 0xff);
  assert(be16(avcC + 6) == sizeof encfixture::sps && !memcmp(avcC + 8, encfixture::sps, sizeof encfixture::sps));
  const auto *pps = avcC + 8 + sizeof encfixture::sps;
  assert(pps[0] == 1 && be16(pps + 1) == sizeof encfixture::pps && !memcmp(pps + 3, encfixture::pps, sizeof encfixture::pps));
  const auto data = child(sample, cc("sdat"));
  assert(data.size >= 5 && be32(data.body) == data.size - 4 && (data.body[4] & 31) == (sync ? 5 : 1));
  const auto dict = child(child(child(sample, cc("sary")), cc("aray")), cc("dict"));
  Atom depends, notSync;
  assert(vtcontract::dictionaryEntry(dict.body, dict.size, UINT16_MAX, "DependsOnOthers", depends) && depends.type == cc("bulv"));
  e2host::PlistView p({depends.body, depends.size});
  assert(p.boolean(p.top) == !sync);
  assert(vtcontract::dictionaryEntry(dict.body, dict.size, UINT16_MAX, "NotSync", notSync) == !sync);
}

Bytes setValue(Harness &h, const char *name, const std::function<int(Plist &)> &make)
{
  auto b = h.request(cc("eset"));
  Plist key, value;
  parameter(b, cc(",key"), cc("=pls"), plistBytes(key, key.string(name)));
  parameter(b, cc(",val"), cc("=pls"), plistBytes(value, make(value)));
  return b;
}

std::optional<Bytes> copyValue(Harness &h, const char *name, int status = 0)
{
  auto b = h.request(cc("ecop"));
  Plist key;
  parameter(b, cc(",key"), cc("=pls"), plistBytes(key, key.string(name)));
  assert(!h.send(b));
  const auto reply = h.receive();
  Message m;
  assert(m.read(reply) && m.h.type == cc("ecop"));
  const auto *error = m.getFixed<4>(cc(",err"), cc("=s32"));
  assert(error && int32_t(be32(error)) == status);
  if (status) return {};
  const auto value = m.get(cc(",val"), cc("=pls"));
  assert(value);
  return Bytes(value->begin(), value->end());
}

uint64_t doubleBits(double v)
{
  uint64_t bits;
  memcpy(&bits, &v, sizeof bits);
  return bits;
}

// The property set AVAssetWriter / capture style clients apply after
// VTCompressionSessionCreate: each value the native session honours is
// accepted, the native settings are derived, and the rest is refused.
void appProperties()
{
  // Later checks count native closes along the shared sequence.
  const auto closes = iris.closes.load();
  Harness h;
  h.extraMetadata = true;
  h.create();
  auto set = [&](const char *name, const std::function<int(Plist &)> &make, int status) {
    assert(!h.send(setValue(h, name, make)));
    h.expect(cc("eset"), status);
  };
  set("RealTime", [](Plist &p) { return p.boolean(true); }, 0);
  set("AllowFrameReordering", [](Plist &p) { return p.boolean(true); }, 0);
  set("ProfileLevel", [](Plist &p) { return p.string("H264_Main_AutoLevel"); }, 0);
  set("ProfileLevel", [](Plist &p) { return p.string("H264_Baseline_1_3"); }, 0);
  set("ProfileLevel", [](Plist &p) { return p.string("H264_ConstrainedHigh_AutoLevel"); }, 0);
  set("ProfileLevel", [](Plist &p) { return p.string("H264_High_AutoLevel"); }, 0);
  set("H264EntropyMode", [](Plist &p) { return p.string("CAVLC"); }, vtencode::Parameter);
  set("H264EntropyMode", [](Plist &p) { return p.string("CABAC"); }, 0);
  assert(!copyValue(h, "ColorPrimaries", vtencode::Unsupported));
  set("ColorPrimaries", [](Plist &p) { return p.string("ITU_R_2020"); }, 0);
  for (const char *key : {"ColorPrimaries", "TransferFunction", "YCbCrMatrix"})
    set(key, [](Plist &p) { return p.string("ITU_R_709_2"); }, 0);
  set("FieldCount", [](Plist &p) { return p.integer(2); }, vtencode::Parameter);
  set("FieldCount", [](Plist &p) { return p.integer(1); }, 0);
  // Quality 0..1 rides HFI_RC_CQ with the quality mode property (0.75 -> 75).
  set("Quality", [](Plist &p) { return p.real(doubleBits(0.75)); }, 0);
  set("UsingHardwareAcceleratedVideoEncoder", [](Plist &p) { return p.boolean(false); }, vtencode::ReadOnly);
  set("ExpectedFrameRate", [](Plist &p) { return p.integer(0); }, vtencode::Parameter);
  set("ExpectedFrameRate", [](Plist &p) { return p.real(doubleBits(-30.0)); }, vtencode::Parameter);
  // 29.97 runs at the nearest integral rate (30), exactly as the fixed-rate sessions did.
  set("ExpectedFrameRate", [](Plist &p) { return p.real(doubleBits(29.97)); }, 0);
  const auto fps = copyValue(h, "ExpectedFrameRate");
  const e2host::PlistView fpsView(*fps);
  assert(fpsView.real(fpsView.top) == doubleBits(29.97));
  assert(e2host::PlistView(*copyValue(h, "ProfileLevel")).string(0) == "H264_High_AutoLevel");
  assert(e2host::PlistView(*copyValue(h, "Quality")).real(0) == doubleBits(0.75));
  assert(e2host::PlistView(*copyValue(h, "AllowFrameReordering")).boolean(0) == true);
  assert(e2host::PlistView(*copyValue(h, "YCbCrMatrix")).string(0) == "ITU_R_709_2");

  // One unknown key does not discard the others.
  auto multi = h.request(cc("emul"));
  Plist p;
  const int names[] = {p.string("Quality"), p.string("AverageBitRate"), p.string("ExpectedFrameRate"),
                       p.string("MaxKeyFrameInterval"), p.string("MaxKeyFrameIntervalDuration")};
  const int values[] = {p.real(doubleBits(0.5)), p.integer(8000000), p.real(doubleBits(60.0)), p.integer(0),
                        p.real(doubleBits(2.0))};
  parameter(multi, cc(",pro"), cc("=pls"), plistBytes(p, p.dict(names, values, 5)));
  assert(!h.send(multi));
  // Every key in the batch is known now (Quality included), so the batch applies.
  h.expect(cc("emul"), 0);
  assert(e2host::PlistView(*copyValue(h, "AverageBitRate")).integer(0) == 8000000);
  assert(e2host::PlistView(*copyValue(h, "Quality")).real(0) == doubleBits(0.5));
  // More keys than the encoder knows, as a whole application dictionary.
  {
    auto wide = h.request(cc("emul"));
    Plist q;
    int k[20], v[20];
    static char names[20][16];
    for (int i = 0; i < 20; ++i) {
      snprintf(names[i], sizeof names[i], "Unknown%02d", i);
      k[i] = q.string(i == 19 ? "RealTime" : names[i]);
      v[i] = q.boolean(true);
    }
    parameter(wide, cc(",pro"), cc("=pls"), plistBytes(q, q.dict(k, v, 20)));
    assert(!h.send(wide));
    h.expect(cc("emul"), 0);
    assert(e2host::PlistView(*copyValue(h, "RealTime")).boolean(0) == true);
  }

  auto sup = h.request(cc("esup"));
  assert(!h.send(sup));
  const auto supReply = h.receive();
  Message sm;
  assert(sm.read(supReply));
  const auto supported = sm.get(cc(",sup"), cc("=pls"));
  assert(supported);
  const e2host::PlistView sv(*supported);
  assert(sv.references(sv.top, true)->size() == 2 * vtencode::PropertyCount);
  for (const char *key : {"RealTime", "ProfileLevel", "AllowFrameReordering", "MaxKeyFrameIntervalDuration", "YCbCrMatrix"}) {
    const auto entry = sv.key(sv.top, key);
    assert(entry && sv.string(*sv.key(*entry, "ReadWriteStatus")) == "ReadWrite");
  }
  const auto rate = sv.key(sv.top, "ExpectedFrameRate");
  assert(rate && sv.integer(*sv.key(*rate, "SupportedValueMaximum")) == 60);

  // 60 fps runs the client's rate: the bitrate programs directly, and a 2 s
  // key frame limit at 60 fps is 120 frames.
  h.control(cc("epfr"), 0);
  assert(iris.bitrate == 8000000 && iris.gop == 120);
  set("RealTime", [](Plist &p) { return p.boolean(false); }, 0);
  set("ProfileLevel", [](Plist &p) { return p.string("H264_Main_AutoLevel"); }, vtencode::ReadOnly);
  h.control(cc("einv"), 0);
  h.waitWorker();

  // All-intra and HEVC-only refusals.
  Harness intra;
  intra.create();
  assert(!intra.send(setValue(intra, "AllowTemporalCompression", [](Plist &q) { return q.boolean(false); })));
  intra.expect(cc("eset"), 0);
  intra.control(cc("epfr"), 0);
  assert(iris.gop == 1 && iris.bitrate == 2000000);
  intra.control(cc("einv"), 0);
  intra.waitWorker();
  assert(iris.closes == closes + 2 && iris.legacySlot().phase == stream::Owner::Idle);
  iris.closes = closes;
}

// The RC table over the wire: ConstantBitRate -> CBR (peak at the target, incompatible with
// AverageBitRate), Quality 0..1 -> CQ, AverageBitRate -> VBR. The 10-bit gate
// (machdep.piano_video_enc_10bit) moves live HEVC sessions to P010/Main10 and signals the PQ/HLG
// transfers natively; without it Main10 is refused and the names only describe the samples.
// AIR1 control. Compare the published PixelFormatType graph with the
// admission function used for both client lookup and locked input.
void senderFormats() {
  unsigned accepts=0,refusals=0;
  for (bool ten : {false,true}) {
    Plist tree;
    const auto data=plistBytes(tree,vtencode::attributes(tree,320,240,ten));
    e2host::PlistView view(data);
    const auto fmt=view.key(view.top,"PixelFormatType").value();
    std::vector<uint32_t> offered;
    const auto list=view.references(fmt,false);
    assert(list);
    for (auto id:*list) offered.push_back(uint32_t(view.integer(id).value()));
    for (auto pixel:{enc::k420v,enc::k420f,enc::kf420,enc::kBgra,enc::kX420,enc::kXF20,cc("v308"),cc("x444")}) {
      const bool advertised=std::find(offered.begin(),offered.end(),pixel)!=offered.end();
      const bool supported=ten ? enc::isP010(pixel) :
          pixel==enc::k420v || pixel==enc::k420f || pixel==enc::kf420 || pixel==enc::kBgra;
      const EncoderSurfaceFixture fixture(320,240,supported?pixel:enc::k420v,64);
      auto bytes=fixture.record(SurfaceID);
      EncoderSurfaceFixture::put(bytes,0x48,pixel,4);
      vtcontract::Surface surface;
      const bool admitted=vtcontract::encoderSurfaceResult(bytes.data(),bytes.size(),SurfaceID,surface,320,240,ten);
      assert(admitted==advertised && advertised==supported);
      admitted ? ++accepts : ++refusals;
    }
  }
  std::printf("AIR1 local format matrix %u admits %u refusals\n",accepts,refusals);
}
void rateControlAndTenBit()
{
  const auto closes = iris.closes.load();
  {
    // ConstantBitRate runs CBR at its target; AverageBitRate is incompatible with it.
    Harness h;
    h.create();
    assert(!h.send(setNumber(h, "ConstantBitRate", 5000000)));
    h.expect(cc("eset"), 0);
    assert(e2host::PlistView(*copyValue(h, "ConstantBitRate")).integer(0) == 5000000);
    assert(!h.send(setNumber(h, "AverageBitRate", 3000000)));
    h.expect(cc("eset"), vtencode::Unsupported);
    h.control(cc("epfr"), 0);
    assert(iris.bitrate == 5000000 && iris.prepares >= 1);
    h.control(cc("einv"), 0);
    h.waitWorker();
  }
  {
    // Quality 0..1 runs CQ with the quality mode property; the bitrate keeps programming.
    Harness h;
    h.create();
    assert(!h.send(setValue(h, "Quality", [](Plist &p) { return p.real(doubleBits(0.5)); })));
    h.expect(cc("eset"), 0);
    assert(e2host::PlistView(*copyValue(h, "Quality")).real(0) == doubleBits(0.5));
    assert(!h.send(setNumber(h, "AverageBitRate", 3000000)));
    h.expect(cc("eset"), 0);
    assert(e2host::PlistView(*copyValue(h, "Quality")).real(0) == doubleBits(0.5));
    h.control(cc("epfr"), 0);
    assert(iris.bitrate == 3000000 && iris.prepares >= 2);
    h.control(cc("einv"), 0);
    h.waitWorker();
  }
  // Main10 is refused while the capability is disabled.
  {
    Harness h;
    h.create();
    assert(!h.send(setValue(h, "ProfileLevel", [](Plist &p) { return p.string("HEVC_Main10_AutoLevel"); })));
    h.expect(cc("eset"), vtencode::Parameter);
    h.control(cc("einv"), 0);
    h.waitWorker();
  }
  // The HEVC inventory names Main10 and an explicit Main10 profile negotiates both P010 ranges.
  piano_video_enc_10bit = 1;
  {
    iris.args = HevcEnabled;
    Harness h;
    auto b = h.request(cc("encs"));
    e2host::word(b, cc(",ver"), cc("=u32"), 6);
    assert(!h.send(b));
    const auto reply = h.receive();
    Message m;
    assert(m.read(reply) && m.h.type == cc("encs"));
    const e2host::PlistView p(*m.get(cc(",enc"), cc("=pls")));
    const auto list = p.references(p.top, false);
    assert(list && list->size() == 2);   // AVC publishes alongside HEVC whenever the switches are on
    const auto entry = (*list)[1];
    assert(p.integer(p.key(entry, "VTCodecType").value()) == cc("hvc1"));
    assert(*p.string(p.key(entry, "VTCodecName").value()) == "HEVC Main (8/10-bit)");
    const auto profiles = p.references(p.key(entry, "VTSupportedProfileArray").value(), false);
    assert(profiles && profiles->size() == 3 && *p.string((*profiles)[2]) == "HEVC_Main10_AutoLevel");
    assert(!h.send(h.createRequest(cc("hvc1"), vtencode::HevcHostID)));
    h.expect(cc("+enc"), 0);
    assert(!h.send(setValue(h, "ProfileLevel", [](Plist &q) { return q.string("HEVC_Main444_AutoLevel"); })));
    h.expect(cc("eset"), vtencode::Parameter);
    assert(!h.send(setValue(h, "ProfileLevel", [](Plist &q) { return q.string("HEVC_Main10_AutoLevel"); })));
    h.expect(cc("eset"), 0);
    h.configure(geometry.width, geometry.height, true);
    for (const bool tenBit : {false, true}) {
      const char *profile = tenBit ? "HEVC_Main10_AutoLevel" : "HEVC_Main_AutoLevel";
      assert(!h.send(setValue(h, "ProfileLevel", [&](Plist &q) { return q.string(profile); })));
      h.expectAttributes(geometry.width, geometry.height, tenBit);
      h.expect(cc("eset"), 0);
    }
    // PQ/HLG ride this lane: the session carries the described BT.2020 container
    // (transfer 16/18, primaries/matrix 9) in its packed SIGNAL_COLOR_INFO.
    assert(!h.send(setValue(h, "TransferFunction", [](Plist &q) { return q.string("SMPTE_ST_2084_PQ"); })));
    h.expect(cc("eset"), 0);
    assert(*e2host::PlistView(*copyValue(h, "TransferFunction")).string(0) == "SMPTE_ST_2084_PQ");
    assert(!h.send(setValue(h, "TransferFunction", [](Plist &q) { return q.string("ITU_R_2100_HLG"); })));
    h.expect(cc("eset"), 0);
    assert(!h.send(setValue(h, "TransferFunction", [](Plist &q) { return q.string("ITU_R_709_2"); })));
    h.expect(cc("eset"), 0);
    assert(*e2host::PlistView(*copyValue(h, "TransferFunction")).string(0) == "ITU_R_709_2");
    assert(!h.send(setValue(h, "TransferFunction", [](Plist &q) { return q.string("SMPTE_ST_2084_PQ"); })));
    h.expect(cc("eset"), 0);
    h.control(cc("epfr"), 0);
    assert(iris.preparedSettings.profile == enc::HevcMain10 && iris.preparedSettings.tenBit);
    assert(iris.preparedSettings.transfer == enc::TransferPq && iris.preparedSettings.primaries == enc::PrimariesBt2020);
    h.control(cc("einv"), 0);
    h.waitWorker();
  }
  {
    // AVC with the gate open has no HDR container to signal.
    iris.args = Enabled;
    Harness h;
    h.create();
    assert(!h.send(setValue(h, "ProfileLevel", [](Plist &q) { return q.string("H264_Main_AutoLevel"); })));
    h.expect(cc("eset"), 0);
    assert(!h.send(setValue(h, "TransferFunction", [](Plist &q) { return q.string("SMPTE_ST_2084_PQ"); })));
    h.expect(cc("eset"), 0);
    h.control(cc("epfr"), 0);
    assert(!iris.preparedSettings.transfer);
    h.control(cc("einv"), 0);
    h.waitWorker();
  }
  piano_video_enc_10bit = 0;
  iris.args = Enabled;
  assert(iris.closes == closes + 4 && iris.legacySlot().phase == stream::Owner::Idle);
  iris.closes = closes;
}

void hevcDefaultPrepare()
{
  const auto prepares = iris.prepares.load(), closes = iris.closes.load();
  iris.args = HevcEnabled;
  iris.wideHevc = true;
  for (const unsigned gate : {0u, 1u}) {
    piano_video_enc_10bit = gate;
    for (const bool wide : {false, true}) {
      Harness h;
      h.create(true, nullptr, wide ? 3840 : 1920, wide ? 2160 : 1080);
      // No property writes between creation, negotiation and PrepareToEncodeFrames.
      h.control(cc("epfr"), 0);
      h.control(cc("epfr"), 0);
      const auto &settings = iris.preparedSettings;
      assert(settings.profile == enc::HevcMain && settings.level == enc::LevelHevc50 && !settings.tenBit);
      assert(settings.fps == 30 && settings.bitrate == 2000000);
      h.control(cc("einv"), 0);
      h.waitWorker();
      assert(iris.legacySlot().phase == stream::Owner::Idle);
    }
  }
  piano_video_enc_10bit = 0;
  iris.wideHevc = false;
  iris.args = Enabled;
  assert(iris.prepares == prepares + 4 && iris.closes == closes + 4);
  iris.closes = closes;
  puts("VT HEVC default prepare PASS: 1080p and UHD, with and without Main10 capability");
}

void encodeAndFlush()
{
  Harness h;
  h.create();
  assert(!h.send(setNumber(h, "AverageBitRate", 3000000)));
  h.expect(cc("eset"), 0);
  assert(!h.send(setNumber(h, "AverageBitRate", -1)));
  h.expect(cc("eset"), vtencode::Parameter);
  // 0 is "no limit" and a larger limit than the native maximum is met by the
  // native GOP: both are accepted. A negative interval is not a number here.
  for (int gop : {0, 301, -1, 17}) {
    assert(!h.send(setNumber(h, "MaxKeyFrameInterval", gop)));
    h.expect(cc("eset"), gop >= 0 ? 0 : vtencode::Parameter);
  }
  auto multi = h.request(cc("emul"));
  Plist p;
  const int names[] = {p.string("AverageBitRate"), p.string("ExpectedFrameRate")};
  const int values[] = {p.integer(4000000), p.integer(-61)};
  parameter(multi, cc(",pro"), cc("=pls"), plistBytes(p, p.dict(names,values,2)));
  assert(!h.send(multi));
  h.expect(cc("emul"), vtencode::Parameter);
  auto copy = h.request(cc("ecop"));
  p.reset();
  parameter(copy, cc(",key"), cc("=pls"), plistBytes(p,p.string("AverageBitRate")));
  assert(!h.send(copy));
  auto reply = h.receive();
  Message m;
  assert(m.read(reply));
  const auto value = m.get(cc(",val"), cc("=pls"));
  assert(value);
  e2host::PlistView v(*value);
  assert(v.integer(v.top) == 4000000);   // the good value of the batch stays

  uint32_t decode = 0;
  assert(!piano_video_native_open(&decode) && iris.legacySlot().start(decode));
  const auto before = iris.legacySlot();
  h.control(cc("epfr"), vtencode::Busy);
  assert(!h.send(h.frame(), SurfaceID));
  h.expect(cc("efrm"), vtencode::Busy);
  assert(iris.legacySlot().id == before.id && iris.legacySlot().phase == before.phase && iris.legacySlot().serial == before.serial);
  assert(!iris.reserves && !iris.prepares && !iris.polls && maps == 1);
  assert(!piano_video_native_close(decode));

  h.control(cc("epfr"), 0);
  assert(iris.bitrate == 4000000 && iris.gop == 17 && iris.prepares == 1);
  assert(!h.send(setNumber(h, "AverageBitRate", 2000000)));
  h.expect(cc("eset"), 0);

  auto bad = h.frame();
  bad.pop_back();
  assert(h.send(bad, SurfaceID));
  bad = h.frame();
  bad[47] = 1;
  assert(h.send(bad, SurfaceID) == vtencode::Parameter);
  assert(!h.send(h.frame(Pts, WrongID), SurfaceID));
  h.expect(cc("efrm"), vtencode::InvalidSession);
  assert(!h.send(h.frame()));
  h.expect(cc("efrm"), vtencode::Parameter);
  bad = h.frame();
  const uint64_t hole[6] = {bad.size(), 0, SurfaceID};
  const uint64_t high[6] = {bad.size(), uint64_t(UINT32_MAX) + SurfaceID};
  const uint64_t extra[6] = {bad.size(), SurfaceID, SurfaceID + 1};
  assert(h.sendWithSlots(bad, hole, 6) == kIOReturnNotPermitted);
  assert(h.sendWithSlots(bad, high, 6) == kIOReturnNotPermitted);
  assert(h.sendWithSlots(bad, extra, 7) == kIOReturnNotPermitted);
  assert(!h.sendWithSlots(bad, extra, 6));
  h.expect(cc("efrm"), vtencode::Parameter);
  bad = h.frame();
  appendKeyFrameOption(bad, true, true);
  assert(!h.send(bad, SurfaceID));
  h.expect(cc("efrm"), vtencode::Parameter);
  foreign = true;
  assert(!h.send(h.frame(), SurfaceID));
  h.expect(cc("efrm"), vtencode::Parameter);
  foreign = false;
  shortLayout = true;
  assert(!h.send(h.frame(), SurfaceID));
  h.expect(cc("efrm"), vtencode::Parameter);
  shortLayout = false;
  sourceFormat = cc("RGBA");
  assert(!h.send(h.frame(), SurfaceID));
  h.expect(cc("efrm"), vtencode::Parameter);
  sourceFormat = cc("420v");
  changedLayout = true;
  assert(!h.send(h.frame(), SurfaceID));
  h.expect(cc("efrm"), vtencode::Parameter);
  changedLayout = false;
  assert(!iris.submits && maps == 1 && locks == 2 && unlocks == locks && releases == leases);

  iris.deferOutput = true;
  assert(!h.send(h.frame(), SurfaceID));
  h.expect(cc("efrm"), 0);
  assert(iris.submits == 1 && maps == 2 && releases == leases);
  h.flush({-1002, 30000, 1, 2}); // The earlier cutoff does not require a drain.
  h.expect(cc("ecfr"), 0);
  assert(!iris.drains);
  h.flush({-2002, 60000, 1, 2}); // Equal rational time, with a negative PTS and nonzero epoch.
  h.stalled();
  assert(iris.drains == 1 && !iris.resumes);
  const auto [first, idr] = h.emission(0, true);
  validateSample(idr, Pts, true);
  assert(h.ack(first, WrongID) == vtencode::InvalidSession);
  h.empty();
  assert(!h.ack(first) && h.ack(first) == vtencode::Parameter);
  h.expect(cc("ecfr"), 0);
  assert(iris.resumes == 1 && !iris.closes && iris.prepares == 1);

  iris.deferOutput = false;
  const Time after{11, 90, 1, 3};
  auto deltaFrame = h.frame(after);
  appendKeyFrameOption(deltaFrame, false);
  assert(!h.send(deltaFrame, SurfaceID)); // same token and source UUID may be used again after ACK
  h.expect(cc("efrm"), 0);
  const auto [second, delta] = h.emission(0);
  assert(second > first && !h.ack(second));
  validateSample(delta, after, false);
  iris.deferOutput = true;
  assert(!h.send(h.frame(after), SurfaceID));
  h.expect(cc("efrm"), 0);
  const auto invalidate = h.request(cc("einv"));
  assert(!h.send(invalidate));
  const auto [dropped, noSample] = h.emission(vtencode::Malfunction);
  assert(noSample.empty() && iris.closes == 1);
  h.empty();
  assert(!h.ack(dropped));
  h.expect(cc("einv"), 0);
  assert(surfaceCloses == 0 && maps == 4);
  h.destroySession();
  assert(iris.closes == 1 && iris.legacySlot().phase == stream::Owner::Idle);
  h.close();
  assert(surfaceCloses == 1);
}

void badOutputAndDeath()
{
  {
    Harness h;
    h.create();
    iris.deferOutput = false;
    iris.malformed = true;
    assert(!h.send(h.frame(), SurfaceID));
    h.expect(cc("efrm"), 0);
    const auto [id, bytes] = h.emission(vtencode::Malfunction);
    assert(bytes.empty() && !h.ack(id));
    h.control(cc("einv"), vtencode::Malfunction);
    h.destroySession();
    assert(iris.legacySlot().phase == stream::Owner::Idle && iris.closes == 2);
  }
  iris.malformed = false;
  {
    Harness h;
    h.create();
    assert(!h.send(h.frame(), SurfaceID));
    h.expect(cc("efrm"), 0);
    // Client death during fragment backpressure joins the worker, returns Iris
    // and releases the IOSurface client without requiring a guest ACK.
    h.stalled();
    h.close();
    assert(iris.legacySlot().phase == stream::Owner::Idle && iris.closes == 3 && surfaceCloses == 3);
  }
  {
    Harness h;
    h.create();
    h.control(cc("epfr"), 0);
    droidvm_vthost_uuid_removed(h.client, WrongID.data());
    assert(iris.legacySlot().phase != stream::Owner::Idle);
    droidvm_vthost_uuid_removed(h.client, SessionID.data());
    h.waitWorker();
    assert(iris.legacySlot().phase == stream::Owner::Idle && iris.closes == 4);
    h.control(cc("epfr"), vtencode::InvalidSession);
    h.create();
    h.control(cc("epfr"), 0);
    h.destroySession();
    h.waitWorker();
    assert(iris.legacySlot().phase == stream::Owner::Idle && iris.closes == 5);
  }
}

Bytes profileRequest(Harness &h, uint32_t op, const char *name = nullptr)
{
  auto b = h.request(op);
  Plist key, value;
  parameter(b, cc(",key"), cc("=pls"), plistBytes(key, key.string("ProfileLevel")));
  if (name) parameter(b, cc(",val"), cc("=pls"), plistBytes(value, value.string(name)));
  return b;
}

void validateHevcSample(const Bytes &bytes, bool sync)
{
  const auto sample = child({0, bytes.data(), uint32_t(bytes.size())}, cc("sbuf"));
  const auto fdsc = child(sample, cc("fdsc"));
  const auto ext = child(child(fdsc, cc("extn")), cc("dict"));
  Atom desc, config;
  assert(vtcontract::dictionaryEntry(ext.body, ext.size, 49, "", desc));
  assert(vtcontract::dictionaryEntry(desc.body, desc.size, 112, "", config) && config.type == cc("datv"));
  const uint8_t *hvcC = nullptr;
  uint32_t n = 0;
  assert(vtcontract::plistData(config.body, config.size, hvcC, n) && n == hevcMain.hvcc.size());
  assert(!memcmp(hvcC, hevcMain.hvcc.data(), n));
  codec::Config parsed;
  assert(codec::parseHevc(hvcC, n, parsed) && parsed.depth == 8 && vtcontract::sampleFormat(fdsc, parsed));
  const auto data = child(sample, cc("sdat"));
  hevc::Picture picture;
  assert(hevc::accessUnit(data.body, data.size, parsed.hevc, &picture) && picture.idr == sync);
  assert(be32(data.body) == data.size - 4); // parameter sets are out-of-band
  const auto timing = child(sample, cc("stia"));
  assert(timing.size == 72);
  assert(e2host::little(timing.body, 8) == uint64_t(Duration.value));
  assert(!memcmp(timing.body + 24, timing.body + 48, 24));
  assert(e2host::little(timing.body + 24, 8) == uint64_t(Pts.value));
  assert(e2host::little(timing.body + 32, 4) == unsigned(Pts.scale));
  assert(e2host::little(timing.body + 40, 8) == unsigned(Pts.epoch));
  const auto dict = child(child(child(sample, cc("sary")), cc("aray")), cc("dict"));
  Atom dependency;
  assert(vtcontract::dictionaryEntry(dict.body, dict.size, UINT16_MAX, "NotSync", dependency) == !sync);
}

void hevcEncode()
{
  const auto before = decoders();
  iris.args = HevcEnabled;
  assert(decoders() == before);
  Harness h, avc;
  inventory(h, 2);
  assert(!h.send(h.createRequest(cc("hvc1"), vtencode::HostID)));
  h.expect(cc("+enc"), vtencode::Unsupported);
  assert(!h.send(h.createRequest(cc("avc1"), vtencode::HevcHostID)));
  h.expect(cc("+enc"), vtencode::Unsupported);
  h.create(true);
  avc.create();
  for (const char *profile : {"HEVC_Main10_AutoLevel", "HEVC_Main42210_AutoLevel", "H264_High_5_0", "HEVC_Main_AutoLevel"}) {
    assert(!h.send(profileRequest(h, cc("eset"), profile)));
    h.expect(cc("eset"), !strcmp(profile, "HEVC_Main_AutoLevel") ? 0 : vtencode::Parameter);
  }
  assert(!h.send(profileRequest(h, cc("ecop"))));
  Message copy;
  const auto rawReply = h.receive();
  assert(copy.read(rawReply));
  const auto value = copy.get(cc(",val"), cc("=pls"));
  assert(value);
  const e2host::PlistView profile(*value);
  assert(profile.string(profile.top) == "HEVC_Main_AutoLevel");
  assert(!h.send(setNumber(h, "AverageBitRate", 25000001)));
  h.expect(cc("eset"), 0);

  uint32_t decoder = 0, unused = 0;
  assert(!piano_video_native_open(&decoder) && iris.legacySlot().start(decoder));
  const auto reserves = iris.reserves.load(), prepares = iris.prepares.load(), mapsBefore = maps.load();
  h.control(cc("epfr"), vtencode::Busy);
  assert(!h.send(h.frame(), SurfaceID));
  h.expect(cc("efrm"), vtencode::Busy);
  assert(iris.legacySlot().owns(decoder) && iris.reserves == reserves && iris.prepares == prepares && maps == mapsBefore + 1);
  assert(!piano_video_native_close(decoder));
  avc.control(cc("epfr"), 0);
  h.control(cc("epfr"), vtencode::Busy);
  assert(iris.encoderCodec == enc::CodecEncodeAvc && iris.reserves == reserves + 1 && iris.prepares == prepares + 1);
  avc.control(cc("einv"), 0);
  avc.destroySession();
  avc.create();
  const auto closes = iris.closes.load();

  assert(!h.send(h.frame(), SurfaceID));
  h.expect(cc("efrm"), 0);
  assert(iris.encoderCodec == enc::CodecEncodeHevc && piano_video_native_open(&unused) == -16);
  avc.control(cc("epfr"), vtencode::Busy);
  const auto [firstId, first] = h.emission(0, true);
  validateHevcSample(first, true);
  assert(!h.ack(firstId));
  iris.deferOutput = true;
  assert(!h.send(h.frame(), SurfaceID));
  h.expect(cc("efrm"), 0);
  h.flush(Pts);
  const auto [secondId, second] = h.emission(0);
  validateHevcSample(second, false);
  assert(!h.ack(secondId));
  h.expect(cc("ecfr"), 0);
  assert(iris.closes == closes);
  iris.deferOutput = false;
  assert(!h.send(h.frame(), SurfaceID));
  h.expect(cc("efrm"), 0);
  h.close(); // joins while the output ACK is still outstanding
  assert(iris.closes == closes + 1 && iris.legacySlot().phase == stream::Owner::Idle);
  avc.control(cc("epfr"), 0);
  avc.destroySession();
  avc.waitWorker();
  assert(!piano_video_native_open(&decoder) && !piano_video_native_close(decoder));

  Harness bad;
  bad.create(true);
  sourceFormat = cc("x420");
  const auto preparesBefore = iris.prepares.load(), submitsBefore = iris.submits.load();
  assert(!bad.send(bad.frame(), SurfaceID));
  bad.expect(cc("efrm"), vtencode::Parameter);
  assert(iris.prepares == preparesBefore && iris.submits == submitsBefore && iris.legacySlot().phase == stream::Owner::Idle);
  sourceFormat = cc("420v");
  iris.outputMain10 = true;
  assert(!bad.send(bad.frame(), SurfaceID));
  bad.expect(cc("efrm"), 0);
  const auto [failedId, bytes] = bad.emission(vtencode::Malfunction);
  assert(bytes.empty() && !bad.ack(failedId));
  bad.control(cc("einv"), vtencode::Malfunction);
  bad.destroySession();
  assert(iris.legacySlot().phase == stream::Owner::Idle);
  iris.outputMain10 = false;
}

void forcedKeyFrames()
{
  for (bool hevc : {false, true}) {
    Harness h;
    h.create(hevc);
    for (bool force : {false, true}) {
      auto frame = h.frame();
      appendKeyFrameOption(frame, force);
      assert(!h.send(frame, SurfaceID));
      h.expect(cc("efrm"), 0);
      const auto [id, bytes] = h.emission(0, true);
      if (hevc) validateHevcSample(bytes, true);
      else validateSample(bytes, Pts, true);
      assert(!h.ack(id));
    }
    auto forced = h.frame();
    appendKeyFrameOption(forced, true);
    iris.ignoreKeyFrame = !hevc;
    iris.oversizeOutput = hevc;
    assert(!h.send(forced, SurfaceID));
    h.expect(cc("efrm"), 0);
    const auto [id, bytes] = h.emission(vtencode::Malfunction);
    assert(bytes.empty() && !h.ack(id));
    h.control(cc("einv"), vtencode::Malfunction);
    h.destroySession();
    iris.ignoreKeyFrame = iris.oversizeOutput = false;
  }
}

void convertedInput() {
  iris.args = HevcEnabled;
  for (bool hevc : {false, true}) {
    Harness h;
    const auto reply = inventory(h, 2);
    Message m;
    assert(m.read(reply));
    const e2host::PlistView p(*m.get(cc(",enc"), cc("=pls")));
    const auto entries = p.references(p.top, false);
    const auto hostID = p.string(p.key((*entries)[hevc], "VTHostEncoderID").value());
    assert(hostID);
    h.create(hevc, std::string(*hostID).c_str());
    h.control(cc("epfr"), 0);

    const auto rejected = [&] {
      const auto mappedBefore = maps.load(), submittedBefore = iris.submits.load();
      assert(!h.send(h.frame(), SurfaceID));
      h.expect(cc("efrm"), vtencode::Parameter);
      assert(maps == mappedBefore && iris.submits == submittedBefore && locks == unlocks && leases == releases);
    };
    changedFormat = true;
    rejected(); // 420v lookup followed by a valid but different 420f record
    changedFormat = false;
    sourceFormat = enc::kBgra;
    shortLayout = true;
    rejected(); // one byte missing from the final active BGRA row
    shortLayout = false;
    changedPlaneCount = true;
    rejected(); // equivalent packed/explicit layouts still disagree on the raw plane count
    changedPlaneCount = false;
    changedLayout = true;
    rejected();
    changedLayout = false;

    for (unsigned frame = 0; frame < 3; ++frame) {
      sourceFormat = frame < 2 ? enc::kBgra : enc::k420f;
      bgraPlaneRecord = frame == 1;
      assert(!h.send(h.frame(), SurfaceID));
      h.expect(cc("efrm"), 0);
      const auto [id, sample] = h.emission(0, frame == 0);
      assert(!sample.empty() && !h.ack(id));
    }
    bgraPlaneRecord = false;
    sourceFormat = enc::k420v;
    h.control(cc("einv"), 0);
    h.destroySession();
  }
}

// Measure the mapped-source staging operation alone. Use the probe's packed layout,
// poison RAW before the first pass, and check the full padding and allocation tail.
// Timing is diagnostic only. Contention and sanitizer builds change the rate.
void stagingThroughput() {
  using Clock = std::chrono::steady_clock;
  for (const auto [w, h] : {std::pair{1280u, 720u}, std::pair{1920u, 1080u}, std::pair{3840u, 2160u}}) {
    enc::Geometry g;
    assert(g.configure(w, h));
    for (auto format : {enc::k420v, enc::k420f, enc::kBgra}) {
      const auto pixels = EncoderSurfaceFixture::probe(w, h, format);
      const enc::InputView view{pixels.bytes.data(), pixels.activeEnd(), format, w, h, pixels.planes, pixels.planeCount};
      Bytes raw(g.rawBytes + 2, 0xa5);
      const auto stage = [&] {
        assert(enc::copyEncoderInput(view, raw.data() + 1, g.rawBytes, g));
        std::atomic_signal_fence(std::memory_order_seq_cst);
      };
      stage();
      pixels.checkRaw(raw.data() + 1, g, enc::isFullRange(format));
      std::array<double, 5> times{};
      for (auto &ns : times) {
        const auto start = Clock::now();
        stage();
        ns = std::chrono::duration<double, std::nano>(Clock::now() - start).count();
      }
      assert(raw.front() == 0xa5 && raw.back() == 0xa5);
      std::sort(times.begin(), times.end());
      const double ns = times[times.size() / 2];
      const char *name = format == enc::kBgra ? "BGRA" : format == enc::k420v ? "420v" : "420f";
      printf("VT_STAGE %ux%u %s RAW=%u median-us=%.1f active-input-MB/s=%.1f\n",
             w, h, name, g.rawBytes, ns / 1000, (pixels.activeEnd() - pixels.planes[0].offset) * 1000.0 / ns);
    }
  }
}

void directIOSurfaceSize(unsigned width, unsigned height) {
  for (const auto format : {enc::k420v, enc::k420f, enc::kX420, enc::kXF20}) {
    const bool tenBit = enc::isP010(format);
    if (tenBit && width != geometry.width) continue; // Main10 fixture uses the 1080p stream
    iris.args = HevcEnabled;
    piano_video_enc_10bit = tenBit;
    Harness h;
    h.create(tenBit, nullptr, width, height);
    if (tenBit) {
      assert(!h.send(setValue(h, "ProfileLevel", [](Plist &p) { return p.string("HEVC_Main10_AutoLevel"); })));
      h.expectAttributes(width, height, true);
      h.expect(cc("eset"), 0);
    }
    h.control(cc("epfr"), 0);
    const auto &g = iris.preparedGeometry;
    assert(g.width == width && g.height == height && g.tenBit == tenBit);
    const EncoderSurfaceFixture pixels(g.width, g.height, format, 128, false, false, &g);
    const auto record = pixels.record(SurfaceID);
    paddedSource = &pixels;
    paddedRecord = &record;
    KernelSurface kernel;
    if (tenBit) {
      foreign = true;
      kernel.publish(SurfaceID, pixels);
    }
    auto *session = static_cast<Client *>(h.client)->encoderSession;
    memset(session->raw, 0xb5, g.rawBytes);
    const unsigned prepares = IOMemoryDescriptor::prepares, completes = IOMemoryDescriptor::completes;
    const unsigned beforeDirect = iris.directSubmits, beforeCopy = iris.copySubmits, beforeUnlock = unlocks;
    iris.holdEbd = true;
    assert(!h.send(h.frame(), SurfaceID));
    h.expect(cc("efrm"), 0);
    assert(iris.directSubmits == beforeDirect + 1 && iris.copySubmits == beforeCopy);
    assert(iris.preparedSettings.fullRange == enc::isFullRange(format));
    assert(IOMemoryDescriptor::prepares == prepares + 1 && IOMemoryDescriptor::completes == completes);
    assert(unlocks == beforeUnlock && sourceLocked == !tenBit);
    assert(std::all_of(session->raw, session->raw + g.rawBytes, [](uint8_t b) { return b == 0xb5; }));
    h.empty();
    if (tenBit) {
      // The kernel rung holds the IOSurface object's own backing when its registration disappears before close.
      kernel.withdraw();
      assert(!kernel.released);
      h.close();
      assert(kernel.released && !sourceLocked);
    } else {
      iris.holdEbd = false;
      const auto [id, sample] = h.emission(0, true);
      assert(!sample.empty() && !h.ack(id));
      assert(!sourceLocked && unlocks == beforeUnlock + 1);
      // Matching range stays direct. A change in either direction needs
      // conversion to the signaled range even with a perfect DMA layout.
      const auto other = format == enc::k420f ? enc::k420v : enc::k420f;
      const EncoderSurfaceFixture changed(g.width, g.height, other, 128, false, false, &g);
      for (const auto *next : {&pixels, &changed}) {
        const auto nextRecord = next->record(SurfaceID);
        paddedSource = next;
        paddedRecord = &nextRecord;
        assert(!h.send(h.frame(), SurfaceID));
        h.expect(cc("efrm"), 0);
        const auto [request, bytes] = h.emission(0);
        assert(!bytes.empty() && !h.ack(request));
        assert(iris.preparedSettings.fullRange == enc::isFullRange(format));
        assert(iris.directSubmits == beforeDirect + 2 && iris.copySubmits == beforeCopy + (next == &changed));
      }
      h.control(cc("einv"), 0);
      h.waitWorker();
    }
    assert(IOMemoryDescriptor::completes == completes + (tenBit ? 1 : 3));
    paddedSource = nullptr;
    paddedRecord = nullptr;
    foreign = iris.holdEbd = false;
  }
}

void directIOSurfaceInput() {
  const bool wide = iris.wideAvc;
  iris.wideAvc = true;
  directIOSurfaceSize(1280, 720);
  directIOSurfaceSize(1920, 1080);
  directIOSurfaceSize(3840, 2160);
  iris.wideAvc = wide;
  piano_video_enc_10bit = 0;

  enum class Fallback { Bgra, FullRetarget, FullF420, Stride, ShortSegment, UnalignedSegment, Retarget, Rollback };
  for (const auto reason : {Fallback::Bgra, Fallback::FullRetarget, Fallback::FullF420, Fallback::Stride,
                            Fallback::ShortSegment, Fallback::UnalignedSegment, Fallback::Retarget, Fallback::Rollback}) {
    iris.args = Enabled;
    iris.directEnabled = reason != Fallback::Rollback;
    iris.refuseRetarget = reason == Fallback::Retarget || reason == Fallback::FullRetarget;
    IOMemoryDescriptor::shortSourceSegment = reason == Fallback::ShortSegment;
    IOMemoryDescriptor::unalignedSourceSegment = reason == Fallback::UnalignedSegment;
    Harness h;
    h.create();
    const uint32_t format = reason == Fallback::Bgra ? enc::kBgra : reason == Fallback::FullRetarget ? enc::k420f
                           : reason == Fallback::FullF420 ? enc::kf420 : enc::k420v;
    const auto *layout = reason == Fallback::Bgra || reason == Fallback::FullF420 || reason == Fallback::Stride ? nullptr : &geometry;
    const EncoderSurfaceFixture pixels(geometry.width, geometry.height, format, 64, false, false, layout);
    const auto record = pixels.record(SurfaceID);
    paddedSource = &pixels;
    paddedRecord = &record;
    const unsigned beforeCopy = iris.copySubmits, beforeDirect = iris.directSubmits;
    const unsigned completes = IOMemoryDescriptor::completes;
    assert(!h.send(h.frame(), SurfaceID));
    h.expect(cc("efrm"), 0);
    assert(iris.copySubmits == beforeCopy + 1 && iris.directSubmits == beforeDirect && !sourceLocked);
    assert(IOMemoryDescriptor::completes == completes + 1);
    const auto [id, sample] = h.emission(0, true);
    assert(!sample.empty() && !h.ack(id));
    h.control(cc("einv"), 0);
    h.waitWorker();
  }
  paddedSource = nullptr;
  paddedRecord = nullptr;
  iris.directEnabled = true;
  puts("VT direct IOSurface input PASS: 420v/420f 720p/1080p/UHD through EBD, x420/xf20 through CLOSE, eight staging fallbacks");
}

void planarFullRangeInput() {
  iris.args = HevcEnabled;
  for (const bool hevc : {false, true}) {
    Harness h;
    h.create(hevc);
    if (hevc) h.control(cc("epfr"), 0);
    const auto copySubmits = iris.copySubmits.load(), directSubmits = iris.directSubmits.load();
    const EncoderSurfaceFixture planar(geometry.width, geometry.height, enc::kf420, 64, true, true);
    const EncoderSurfaceFixture limited(geometry.width, geometry.height, enc::k420v, 128, false, false, &geometry);
    for (const auto *pixels : {&planar, &limited}) {
      const auto record = pixels->record(SurfaceID);
      paddedSource = pixels;
      paddedRecord = &record;
      assert(!h.send(h.frame(), SurfaceID));
      h.expect(cc("efrm"), 0);
      const auto [id, bytes] = h.emission(0, pixels == &planar);
      assert(iris.preparedSettings.fullRange && iris.directSubmits == directSubmits);
      const auto sample = child({0, bytes.data(), uint32_t(bytes.size())}, cc("sbuf"));
      const auto ext = child(child(child(sample, cc("fdsc")), cc("extn")), cc("dict"));
      Atom desc, config;
      assert(vtcontract::dictionaryEntry(ext.body, ext.size, 49, "", desc));
      assert(vtcontract::dictionaryEntry(desc.body, desc.size, hevc ? 112 : 105, "", config));
      const uint8_t *data = nullptr;
      uint32_t size = 0;
      assert(vtcontract::plistData(config.body, config.size, data, size));
      if (hevc) {
        assert(size == hevcFullRange.hvcc.size() && !memcmp(data, hevcFullRange.hvcc.data(), size));
        pianovideo::hevc::Vps vps;
        pianovideo::hevc::Sps sps;
        assert(pianovideo::hevc::vps(hevcFullRange.vps.data(), hevcFullRange.vps.size(), vps));
        assert(pianovideo::hevc::sps(hevcFullRange.sps.data(), hevcFullRange.sps.size(), vps, sps, true));
        assert(sps.color & enc::kColorFullRange);
      } else {
        avc::Sps sps;
        assert(size > 8 && be16(data + 6) <= size - 8);
        assert(avc::sps(data + 8, be16(data + 6), sps, avc::kWide) && (sps.color & enc::kColorFullRange));
      }
      assert(!h.ack(id));
      paddedSource = nullptr;
      paddedRecord = nullptr;
    }
    assert(iris.copySubmits == copySubmits + 2 && !sourceLocked);
    h.control(cc("einv"), 0);
    h.waitWorker();
  }
  puts("VT f420 full-range PASS: AVC and HEVC samples, mixed-range input staged, direct RAW untouched");
}

void paddedIOSurfaceInput() {
  iris.args = HevcEnabled;
  iris.wideHevc = true;
  unsigned accepted = 0, rejected = 0;
  for (const auto [width, height] : {std::pair{1920u, 1080u}, std::pair{3840u, 2160u}}) {
    Harness h;
    const bool hevc = width > 1920;
    h.create(hevc, nullptr, width, height);
    if (hevc) h.control(cc("epfr"), 0);
    h.anyFragments = true;

    const auto submit = [&](const EncoderSurfaceFixture &input, bool faults) {
      auto record = input.record(SurfaceID);
      paddedSource = &input;
      paddedRecord = &record;
      const auto sendFrame = [&] {
        assert(!h.send(h.frame(Pts, SessionID, Token, kEvery), SurfaceID));
      };
      const auto refuse = [&](size_t at, uint64_t value) {
        EncoderSurfaceFixture::put(record, at, value);
        const auto mappedBefore = maps.load(), submittedBefore = iris.submits.load(), reservedBefore = iris.reserves.load();
        sendFrame();
        h.expect(cc("efrm"), vtencode::Parameter);
        assert(maps == mappedBefore && iris.submits == submittedBefore && iris.reserves == reservedBefore);
        assert(locks == unlocks && leases == releases);
        record = input.record(SurfaceID);
        ++rejected;
      };

      if (faults) {
        const bool bgra = input.planeCount == 1;
        refuse(bgra ? 0x38 : 0xa8, input.rowBytes(0) - (bgra ? 4 : 1));
        refuse(0x20, input.activeEnd() - 1);
        if (bgra) {
          refuse(0x38, input.planes[0].stride + 1);
        } else {
          refuse(0x140, input.rowBytes(1) - 1);
          refuse(0x138, input.planes[0].offset);
        }
      }
      sendFrame();
      h.expect(cc("efrm"), 0);
      const auto [id, sample] = h.emission(0);
      assert(!sample.empty() && !h.ack(id));
      paddedSource = nullptr;
      paddedRecord = nullptr;
      ++accepted;
    };

    for (const auto format : {enc::k420v, enc::k420f, enc::kf420, enc::kBgra}) {
      for (const unsigned alignment : {64u, 128u}) {
        const bool uvFirst = alignment == 128 && format != enc::kBgra;
        submit(EncoderSurfaceFixture(width, height, format, alignment, uvFirst), alignment == 64);
      }
      submit(EncoderSurfaceFixture(width, height, format, 128, false, true), false);
    }
    h.control(cc("einv"), 0);
    h.waitWorker();
    h.destroySession();
  }
  iris.wideHevc = false;
  printf("VT IOSurface staging PASS: %u accepted frames, %u rejected with -12902\n", accepted, rejected);
}

// The guest's per-frame token (the VTVideoEncoderFrame token of the efrm) comes back unchanged on that frame's Eemt, in
// submit order, including the failed frame's own error emission. Never a host counter: VideoToolbox claims the frame by it
// (live pad2 15:52: "Unrecognised VTVideoEncoderFrame token 0x1" for a host-side count).
void frameTokenEcho()
{
  const int64_t tokens[] = {0x1000, 0x2001, 0x3002, 1, 0x3c, INT64_MAX, -7, 0x7ff0000000000001};
  for (bool hevc : {false, true}) {
    Harness h;
    h.create(hevc);
    h.anyFragments = true;
    for (const int64_t token : tokens) {
      assert(!h.send(h.frame(Pts, SessionID, token), SurfaceID));
      h.expect(cc("efrm"), 0);
      const auto [id, bytes] = h.emission(0, true, token);
      assert(!bytes.empty());
      assert(!h.ack(id));
    }
    // A failed frame carries its own token with the error, and the next frame's token is unaffected.
    iris.oversizeOutput = true;
    assert(!h.send(h.frame(Pts, SessionID, 0x4003), SurfaceID));
    h.expect(cc("efrm"), 0);
    const auto [failedId, failed] = h.emission(vtencode::Malfunction, false, 0x4003);
    assert(failed.empty() && !h.ack(failedId));
    h.control(cc("einv"), vtencode::Malfunction);
    h.destroySession();
    iris.oversizeOutput = false;
  }
}

// The guest can append CVPixelBuffer and IOSurface metadata to required frame atoms.
// Only the transport interprets the outer framing of metadata the encoder doesn't use.
void frameAttachmentAtoms()
{
  iris.args = HevcEnabled;
  for (bool hevc : {false, true}) {
    // Per round: the refusals below must leave the encoder, the surface and the lease untouched.
    const auto submits = iris.submits.load(), mapsBefore = maps.load(), reserves = iris.reserves.load(), prepares = iris.prepares.load();
    Harness h;
    h.extraMetadata = true;
    auto missing = h.request(cc("+enc"));
    word(missing, cc(",ver"), cc("=u32"), 6);
    assert(!h.send(missing));
    h.expect(cc("+enc"), vtencode::Parameter);
    h.create(hevc);
    auto refused = [&](const Bytes &bad) {
      assert(!h.send(bad, SurfaceID));
      h.expect(cc("efrm"), vtencode::Parameter);
    };
    auto extra = [](Bytes &b, uint32_t key, uint32_t type, size_t bytes) { parameter(b, key, type, Bytes(bytes, 0x5a)); };
    // An attachment never stands in for a bad core atom: the count matches and the core check refuses.
    auto made = [&](const Uuid &pixel, Time pts, Time duration) {
      auto b = h.request(cc("efrm"));
      integer64(b, cc(",frm"), Token);
      parameter(b, cc(",uui"), cc("=uui"), pixel);
      timeParameter(b, cc(",pts"), pts);
      timeParameter(b, cc(",dur"), duration);
      attachments(b, kPat);
      return b;
    };
    refused(made(Uuid{}, Pts, Duration));                  // a zero pixel UUID
    refused(made(PixelID, Time{0, 0, 0, 0}, Duration));    // an invalid PTS
    refused(made(PixelID, Pts, Time{-1001, 30000, 1, 0})); // a negative duration
    // ,fpr beside the attachments is judged by its dictionary, exactly as without them.
    auto bad = h.frame(Pts, SessionID, Token, kGuest);
    appendKeyFrameOption(bad, true, true);
    refused(bad);
    bad = h.frame(Pts, SessionID, Token, kGuest);
    {
      Plist p;
      const int keys[] = {p.string("ForceKeyFrame"), p.string("ForceKeyFrame")};
      const int values[] = {p.boolean(true), p.boolean(false)};
      parameter(bad, cc(",fpr"), cc("=pls"), plistBytes(p, p.dict(keys, values, 2)));
    }
    refused(bad);
    // Two ,pat never reach the session: the transport's duplicate-key rule refuses the message without an answer.
    bad = h.frame(Pts, SessionID, Token, kProbe);
    attachments(bad, kPat);
    assert(h.send(bad, SurfaceID));
    h.empty();
    assert(iris.submits == submits && maps == mapsBefore && iris.reserves == reserves && iris.prepares == prepares);
    // The bare frame, the guest's formats and new metadata all reach the encoder.
    const struct { unsigned atoms; bool force; } shapes[] = {
        {0, false}, {kProbe, false}, {kGuest, false}, {kEvery, false}, {kGuest, true}};
    unsigned count = 0;
    for (const auto &[atoms, force] : shapes) {
      auto b = h.frame(Pts, SessionID, Token, atoms);
      if (!atoms) extra(b, cc(",pat"), cc("=dat"), 132);
      Plist options;
      const int keys[] = {options.string("NewFrameHint"), options.string("ForceKeyFrame")};
      const int values[] = {options.integer(42), options.boolean(true)};
      parameter(b, cc(",fpr"), cc("=pls"), plistBytes(options, options.dict(keys, values, force ? 2 : 1)));
      if (force) {
        extra(b, cc(",dp5"), cc("=dat"), 64);
        extra(b, cc(",zzz"), cc("=dat"), 8);
      }
      assert(!h.send(b, SurfaceID));
      h.expect(cc("efrm"), 0);
      const bool sync = !count || force;
      const auto [id, bytes] = h.emission(0, sync);
      if (hevc) validateHevcSample(bytes, sync);
      else validateSample(bytes, Pts, sync);
      ++count;
      assert(!h.ack(id) && iris.submits == submits + count);
    }
    h.destroySession();
    h.waitWorker();
    assert(iris.legacySlot().phase == stream::Owner::Idle);
  }
}

void invalidateBeforeEmission()
{
  for (bool expires : {false, true}) {
    testClockMs = 1000;
    Harness h;
    h.create();
    h.blockEmits = true;
    assert(!h.send(h.frame(), SurfaceID));
    h.expect(cc("efrm"), 0);
    h.stalled();
    assert(!h.send(h.request(cc("einv"))));
    if (expires) testClockMs += encoder::EncoderSession::InvalidateMs + 1;
    {
      std::lock_guard guard(h.mutex);
      h.blockEmits = false;
    }
    if (!expires) {
      const auto [id, bytes] = h.emission(vtencode::Malfunction);
      assert(bytes.empty() && !h.ack(id));
    }
    h.expect(cc("einv"), expires ? vtencode::Malfunction : 0);
    h.destroySession();
    h.empty();
  }
  testClockMs = 0;
}

void concurrentDecodeAndEncode()
{
  iris.slots.limit = 2;
  iris.args = HevcEnabled;
  for (bool hevc : {false, true}) {
    Harness h;
    h.create(hevc);
    uint32_t decoder = 0;
    // Exercise both orders using the real VT worker and shared native reservations.
    if (!hevc) assert(!piano_video_native_open(&decoder));
    h.control(cc("epfr"), 0);
    if (hevc) assert(!piano_video_native_open(&decoder));
    const int slot = iris.slots.find(decoder);
    assert(slot >= 0 && iris.slots.lease[slot].start(decoder));
    assert(iris.slots.live() == 2);
    assert(!h.send(h.frame(), SurfaceID));
    h.expect(cc("efrm"), 0);
    const auto [id, sample] = h.emission(0, true);
    assert(!sample.empty() && !h.ack(id));
    h.control(cc("einv"), 0);
    assert(iris.slots.find(decoder) == slot && iris.slots.live() == 1);
    assert(!piano_video_native_close(decoder));
  }
  iris.slots.limit = 1;
  std::puts("VT encode/decode PASS: AVC starts beside a decoder, decoder starts beside HEVC, both encoders emit and close independently");
}

// Put the first eight unacknowledged records at indices 12..19. A ninth request
// must wait without borrowing its source. Receiving the guest ACK, not FBD,
// releases the record. Run the real staging and wire paths for all sixty frames.
void probePressure(bool concurrent)
{
  iris.args = HevcEnabled;
  iris.wideHevc = iris.wideAvc = true;
  iris.slots.limit = 2;
  foreign = true;
  testClockMs = 100;
  for (bool hevc : {false, true})
    for (auto [width, height] : {std::pair{3840u, 2160u}, std::pair{1920u, 1080u}})
      for (auto format : {enc::kBgra, enc::k420v, enc::k420f}) {
        uint32_t decoder = 0;
        if (concurrent) {
          assert(!piano_video_native_open(&decoder));
          assert(iris.slots.lease[iris.slots.find(decoder)].start(decoder));
        }
        const auto input = EncoderSurfaceFixture::probe(width, height, format);
        paddedSource = &input;
        Bytes reference;
        iris.repeatRaw = &reference;
        const hevcfixture::Vui vui{.fullRange = format == enc::k420f, .describe = true, .color = 0x010101};
        const hevcfixture::Fixture sets(8, false, width, height, width == 1920 ? 120 : 150, 0, 0, &vui);
        if (hevc) iris.probeSets = &sets;
        KernelSurface kernel;
        kernel.publish(SurfaceID, input, PoolOffset);
        Harness h;
        h.create(hevc, nullptr, width, height);
        const auto set = [&](const char *key, auto value) {
          assert(!h.send(setValue(h, key, value)));
          h.expect(cc("eset"), 0);
        };
        set("RealTime", [](Plist &p) { return p.boolean(true); });
        set("ProfileLevel", [&](Plist &p) { return p.string(hevc ? "HEVC_Main_AutoLevel" : "H264_High_AutoLevel"); });
        set("AllowFrameReordering", [](Plist &p) { return p.boolean(false); });
        set("AverageBitRate", [&](Plist &p) { return p.integer(width * height * 30 / 8 * 3 / 5); });
        set("ExpectedFrameRate", [](Plist &p) { return p.integer(30); });
        set("MaxKeyFrameInterval", [](Plist &p) { return p.integer(60); });
        for (auto key : {"ColorPrimaries", "TransferFunction", "YCbCrMatrix"})
          set(key, [](Plist &p) { return p.string("ITU_R_709_2"); });
        set("Quality", [](Plist &p) { return p.real(doubleBits(0.75)); });
        h.control(cc("epfr"), 0);
        assert(iris.preparedSettings.rc == enc::RcCq && iris.preparedSettings.quality == 75);
        const unsigned staged = iris.copySubmits;
        const auto pixel = [](unsigned i) { return Uuid{2, uint8_t(i)}; };
        const auto send = [&](unsigned i) {
          assert(!h.send(h.frame({i, 30, 1, 0}, SessionID, i, kProbe, pixel(i)), SurfaceID));
        };
        const auto output = [&](unsigned i) {
          auto [id, sample] = h.emission(0, !i, i, pixel(i));
          assert(!sample.empty());
          return id;
        };
        for (unsigned i = 0; i < 12; ++i) {
          send(i);
          h.expect(cc("efrm"), 0);
          assert(!h.ack(output(i)));
        }
        iris.deferOutput = true;
        for (unsigned i = 12; i < 20; ++i) {
          send(i);
          h.expect(cc("efrm"), 0);
        }
        iris.deferOutput = false;
        for (unsigned i = 20; i < 60; ++i) {
          const auto id = output(i - 8);
          send(i);
          const unsigned polls = iris.polls;
          for (unsigned wait = 0; iris.polls < polls + 2 && wait < 1000; ++wait) IOSleep(1);
          assert(iris.polls >= polls + 2 && iris.copySubmits == staged + i && kernel.mappings() == i);
          h.empty();
          assert(!h.ack(id));
          h.expect(cc("efrm"), 0);
        }
        const unsigned drains = iris.drains;
        h.flush({});
        for (unsigned i = 52; i < 60; ++i) assert(!h.ack(output(i)));
        h.expect(cc("ecfr"), 0);
        h.control(cc("einv"), 0);
        h.waitWorker();
        h.destroySession();
        assert(iris.drains == drains); // only wire ACKs outstanding, no delayed firmware output
        assert(iris.copySubmits == staged + 60 && kernel.mappings() == 60 && !kernel.refusals);
        kernel.withdraw();
        assert(kernel.released);
        iris.probeSets = nullptr;
        iris.repeatRaw = nullptr;
        paddedSource = nullptr;
        if (concurrent) assert(iris.slots.live() == 1 && !piano_video_native_close(decoder));
      }
  testClockMs = 0;
  foreign = false;
  iris.wideHevc = iris.wideAvc = false;
  iris.slots.limit = 1;
  printf("VT encoder pressure PASS: 12 x 60 packed sources, delayed ACK at 20..59, decoder slot %s\n", concurrent ? "held" : "idle");
}

// One unusable first FBD explains a whole run of Malfunction replies.
// The session must still report an incompatible output depth, even in AutoLevel.
void rejectedHevcOutput()
{
  iris.args = HevcEnabled;
  iris.outputMain10 = true;
  const unsigned before = iris.submits;
  std::vector<std::string> log;
  workerLogCapture = &log;
  Harness h;
  h.create(true);
  h.control(cc("epfr"), 0);
  assert(!h.send(h.frame(), SurfaceID));
  h.expect(cc("efrm"), 0);
  const auto [id, sample] = h.emission(vtencode::Malfunction);
  assert(sample.empty() && !h.ack(id));
  for (unsigned i = 1; i < 60; ++i) {
    assert(!h.send(h.frame(Pts, SessionID, i), SurfaceID));
    h.expect(cc("efrm"), vtencode::Malfunction);
  }
  h.flush({});
  h.expect(cc("ecfr"), vtencode::Malfunction);
  h.control(cc("einv"), vtencode::Malfunction);
  h.waitWorker();
  h.destroySession();
  workerLogCapture = nullptr;
  iris.outputMain10 = false;
  assert(iris.submits == before + 1);
  assert(std::count_if(log.begin(), log.end(), [](const auto &line) {
    return line.find("encoder first-error sample") != std::string::npos;
  }) == 1);
}

void abortAndQuarantine()
{
  Harness retiring, next;
  retiring.create();
  next.create(true);
  iris.deferOutput = true;
  assert(!retiring.send(retiring.frame(), SurfaceID));
  retiring.expect(cc("efrm"), 0);
  {
    std::lock_guard guard(iris.lock);
    iris.holdClose = true;
  }
  retiring.destroySession(); // returns even while the native CLOSE is pending
  {
    std::unique_lock guard(iris.lock);
    assert(iris.cv.wait_for(guard, std::chrono::seconds(3), []{return iris.closing;}));
  }
  droidvm_vthost_uuid_removed(retiring.client, SessionID.data());
  retiring.control(cc("epfr"), vtencode::InvalidSession);
  retiring.empty();
  next.control(cc("epfr"), vtencode::Busy);
  {
    std::lock_guard guard(iris.lock);
    iris.holdClose = false;
    iris.cv.notify_all();
  }
  retiring.waitWorker();
  retiring.empty();
  retiring.close();
  assert(iris.legacySlot().phase == stream::Owner::Idle);
  iris.deferOutput = false;

  next.control(cc("epfr"), 0);
  {
    std::lock_guard guard(iris.lock);
    iris.failClose = true;
  }
  next.control(cc("einv"), vtencode::Malfunction);
  next.destroySession();
  next.close();
  assert(iris.legacySlot().phase == stream::Owner::Poisoned);
  uint32_t unused = 0;
  assert(piano_video_native_open(&unused) == -45);
  Harness blocked;
  blocked.create();
  blocked.control(cc("epfr"), vtencode::Malfunction);
  assert(iris.legacySlot().phase == stream::Owner::Poisoned && !iris.legacySlot().id);
}

// The application's own pixel buffer: a private IOSurface owned by the application's task and imported by the
// encoder service. 27.3 find_surface refuses it to the client the encoder opens for the service, so on pad2 (s36p18)
// every EncodeFrame of every format answered -12902 before the hardware saw a frame. The encoder reads it
// through one of the service's own clients or the surface object. A refusal is -12902 with nothing mapped,
// nothing staged and nothing held.
// `compat`: our client answers kIOReturnNotPermitted (0xe00002e2), the code the ladder was first written for, where
// 27.3 answers kIOReturnBadArgument. Both are misses (surfaceLookupMiss): the ladder must come out the same.
struct BorrowTally {
  unsigned clients = 0, objects = 0, refused = 0;
  bool operator==(const BorrowTally &) const = default;
};
BorrowTally borrowedSourceInput(bool compat) {
  compatMiss = compat;
  iris.args = HevcEnabled;
  iris.wideHevc = true;
  BorrowTally tally;
  unsigned &throughClients = tally.clients, &throughObjects = tally.objects, &refused = tally.refused;
  for (const auto [width, height] : {std::pair{1920u, 1080u}, std::pair{3840u, 2160u}}) {
    const bool hevc = width > 1920;
    for (const auto format : {enc::k420v, enc::k420f, enc::kf420, enc::kBgra}) {
      const bool packed = format == enc::kBgra;
      for (const unsigned alignment : {64u, 128u}) {
        std::atomic<bool> gone{false};
        auto *coreVideo = new ServiceClient;   // the service's own client: it imported the application's surface
        coreVideo->destroyed = &gone;
        ForeignClient foreignProcess;
        root->attach(&foreignProcess);
        root->attach(coreVideo);
        KernelSurface kernel;
        EncoderSurfaceFixture input(width, height, format, alignment, alignment == 128 && !packed, false, nullptr,
                                    packed ? PackedOffset : EncoderSurfaceFixture::Page);
        auto record = input.record(SurfaceID);
        paddedSource = &input;
        paddedRecord = &record;
        foreign = true;   // our client of the service's task: not the owner, does not know the surface, not global
        Harness h;
        h.create(hevc, nullptr, width, height);
        if (hevc) h.control(cc("epfr"), 0);
        h.anyFragments = true;
        const std::pair<unsigned, unsigned> byClient{1, 0}, byObject{0, 1}, byNothing{0, 0};
        // One frame, and what it was allowed to do: (mappings of the service's task, mappings of the object).
        const auto frame = [&](int status) {
          const auto mapped = maps.load(), staged = iris.submits.load(), objects = kernel.mappings();
          assert(!h.send(h.frame(Pts, SessionID, Token, kEvery), SurfaceID));
          h.expect(cc("efrm"), status);
          assert(iris.submits == staged + unsigned(!status));
          if (status) {
            assert(maps == mapped && kernel.mappings() == objects);   // refused before a pixel was read
            h.empty();
          } else {
            const auto [id, sample] = h.emission(0);
            assert(!sample.empty() && !h.ack(id));
          }
          return std::pair{unsigned(maps.load() - mapped), kernel.mappings() - objects};
        };

        // Through a client of the service's own task: one lease, one lock and one unlock per frame, the registry
        // walked once (the client is kept), the other process's client never asked.
        const auto walks = root->walks, ownLeases = leases.load(), ownLocks = locks.load();
        assert(frame(0) == byClient && frame(0) == byClient);
        throughClients += 2;
        assert(coreVideo->lookups == 2 && coreVideo->locks == 2 && coreVideo->unlocks == 2 && coreVideo->invalidates == 2 &&
               coreVideo->releases == 2 && !coreVideo->closes);
        assert(root->walks == walks + 1 && !foreignProcess.touched && leases == ownLeases && locks == ownLocks);
        // A record that is not an encoder source is judged through that client too: no lock, no mapping, the
        // lease it acquired still given back.
        for (const unsigned damage : {0u, 1u, 2u}) {
          auto bad = input.record(SurfaceID);
          if (damage == 0) EncoderSurfaceFixture::put(bad, 0x20, input.activeEnd() - 1);   // the last active byte is missing
          else if (damage == 1)   // a stride that cannot hold a row (BGRA: not even one sample)
            EncoderSurfaceFixture::put(bad, packed ? 0x38 : 0xa8, input.rowBytes(0) - (packed ? 4 : 1));
          else if (packed) EncoderSurfaceFixture::put(bad, 0x30, height - 2);             // not the session's picture
          else EncoderSurfaceFixture::put(bad, 0x140, input.rowBytes(1) - 1);              // a chroma row too narrow
          paddedRecord = &bad;
          assert(frame(vtencode::Parameter) == byNothing);
          ++refused;
        }
        paddedRecord = &record;
        assert(coreVideo->lookups == 5 && coreVideo->invalidates == 5 && coreVideo->releases == 5 && coreVideo->locks == 2);

        coreVideo->admit = false;   // no client of the service knows this surface any more
        if (!packed) {
          // Through the surface object itself: no client, so no lease and no lock; its own descriptor, mapped once
          // per frame; the object back in the table's hands afterwards.
          kernel.publish(SurfaceID, input);
          assert(frame(0) == byObject && frame(0) == byObject);
          throughObjects += 2;
          assert(coreVideo->lookups == 5 && coreVideo->locks == 2 && !coreVideo->closes);
          const unsigned objectMaps = kernel.mappings();
          kernel.withdraw();
          assert(kernel.released && objectMaps == 2);
          // The object's record takes the same rule. Each is refused before a pixel is read, object released.
          using Damage = void (*)(KernelSurface &, const EncoderSurfaceFixture &);
          const Damage damages[] = {
            [](KernelSurface &k, const EncoderSurfaceFixture &f) { k.plane(0, 4, f.rowBytes(0) - 1); },        // luma row too narrow
            [](KernelSurface &k, const EncoderSurfaceFixture &f) { k.plane(1, 3, f.bytes.size() + 1); },        // chroma outside the allocation
            [](KernelSurface &k, const EncoderSurfaceFixture &f) { k.plane(1, 0, f.width / 2 + 2); },          // chroma is not the session's
            [](KernelSurface &k, const EncoderSurfaceFixture &f) { k.put(0x90, uint64_t(f.activeEnd() - 1)); }, // last active row outside
            [](KernelSurface &k, const EncoderSurfaceFixture &) { k.put(0x88, uint64_t(1)); },                 // record past its descriptor
            [](KernelSurface &k, const EncoderSurfaceFixture &f) { k.put(0x98, uint32_t(f.planeCount == 3 ? 2 : 3)); },
            [](KernelSurface &k, const EncoderSurfaceFixture &) { k.put(0x80, cc("y420")); },                  // a format the encoder has not
            [](KernelSurface &k, const EncoderSurfaceFixture &) { k.put(0x80, cc("x420")); },                  // 10-bit on an 8-bit session
          };
          for (const auto damage : damages) {
            kernel.publish(SurfaceID, input);
            damage(kernel, input);
            assert(frame(vtencode::Parameter) == byNothing);
            kernel.withdraw();
            assert(kernel.released && !kernel.mappings());
            ++refused;
          }
        } else {
          // Through the surface object, a packed one has no plane record (plane count 0, nothing at +0x180): its
          // picture is the object's main record. Pool-backed, as the probe's surfaces are: the allocation 16 MiB
          // into a larger descriptor, the pixels 512 bytes into the allocation. No client, so no lease and no lock;
          // the object's own descriptor mapped once per frame from the allocation; the same pixels as through the
          // client.
          kernel.publish(SurfaceID, input, PoolOffset);
          assert(frame(0) == byObject && frame(0) == byObject);
          throughObjects += 2;
          assert(coreVideo->lookups == 5 && coreVideo->locks == 2 && !coreVideo->closes);
          const unsigned objectMaps = kernel.mappings();
          kernel.withdraw();
          assert(kernel.released && objectMaps == 2 && !kernel.refusals);
          // The object's main record takes the same rule. Each is refused before a pixel is read, the object
          // released, nothing mapped.
          using Damage = void (*)(KernelSurface &, const EncoderSurfaceFixture &);
          const Damage damages[] = {
              // the pixel offset at the allocation's end: not one row of the picture inside it
              [](KernelSurface &k, const EncoderSurfaceFixture &f) { k.put(0x78, uint64_t(f.bytes.size())); },
              // the picture's last row four bytes past the allocation's end
              [](KernelSurface &k, const EncoderSurfaceFixture &f) {
                k.put(0x78, uint64_t(f.bytes.size() - (f.activeEnd() - f.planes[0].offset) + 4));
              },
              // two bytes an element: no 'BGRA' row, so no picture record at all
              [](KernelSurface &k, const EncoderSurfaceFixture &) { k.put(0x70, uint16_t(2)); },
              // tiled: the flags word's bit 9, alone and beside another flag
              [](KernelSurface &k, const EncoderSurfaceFixture &) { k.put(0x3e8, uint32_t(0x200)); },
              [](KernelSurface &k, const EncoderSurfaceFixture &) { k.put(0x3e8, uint32_t(0x400200)); },
              [](KernelSurface &k, const EncoderSurfaceFixture &f) { k.put(0x58, uint64_t(f.width + 2)); },     // not the session's picture
              [](KernelSurface &k, const EncoderSurfaceFixture &f) { k.put(0x60, uint64_t(f.height - 2)); },
              [](KernelSurface &k, const EncoderSurfaceFixture &f) { k.put(0x68, uint64_t(f.rowBytes(0) - 4)); }, // a row too narrow
              [](KernelSurface &k, const EncoderSurfaceFixture &f) { k.put(0x68, uint64_t(f.rowBytes(0) + 2)); }, // not four bytes a row
              // the allocation one byte past its descriptor
              [](KernelSurface &k, const EncoderSurfaceFixture &) { k.put(0x88, PoolOffset + 1); },
              // the allocation one byte short of the picture's last byte
              [](KernelSurface &k, const EncoderSurfaceFixture &f) { k.put(0x90, uint64_t(f.activeEnd() - 1)); },
              // a planar format on an object that has no plane record
              [](KernelSurface &k, const EncoderSurfaceFixture &) { k.put(0x80, cc("420v")); },
              // one plane, its record in the object: no packed record, and not one the rung reads
              [](KernelSurface &k, const EncoderSurfaceFixture &) { k.put(0x98, uint32_t(1)); k.withPlaneRecords(); },
              // two planes claimed, none recorded
              [](KernelSurface &k, const EncoderSurfaceFixture &) { k.put(0x98, uint32_t(2)); },
          };
          for (const auto damage : damages) {
            kernel.publish(SurfaceID, input, PoolOffset);
            damage(kernel, input);
            assert(frame(vtencode::Parameter) == byNothing);
            kernel.withdraw();
            assert(kernel.released && !kernel.mappings() && !kernel.refusals);
            ++refused;
          }
        }
        // Nothing admits the surface: the frame is refused exactly as before the ladder, and nothing is held.
        assert(frame(vtencode::Parameter) == byNothing);
        ++refused;

        // A client that will not take its lease back is let go of: the session drops it, and its owner's client is
        // never closed. Out of the registry afterwards, a session still holding it would be the abort in its
        // selector 4. The record is not an encoder source, so the lease is all this frame ever took.
        coreVideo->admit = true;
        coreVideo->failInvalidate = true;
        auto unclean = input.record(SurfaceID);
        EncoderSurfaceFixture::put(unclean, 0x20, input.activeEnd() - 1);
        paddedRecord = &unclean;
        assert(frame(vtencode::Parameter) == byNothing);
        paddedRecord = &record;
        ++refused;
        root->detach(coreVideo);
        // The object is still in the table after the client leaves the registry.
        kernel.publish(SurfaceID, input);
        assert(frame(0) == byObject);
        kernel.withdraw();
        assert(kernel.released);
        ++throughObjects;

        // Our own client keeping its lease: the copy was made and the frame is still refused; the checkout leaves
        // circulation with the obligation on it, the next frame opens a fresh client, and the transport, never a
        // frame, closes both.
        foreign = false;
        auto *session = static_cast<Client *>(h.client)->encoderSession;
        auto *own = static_cast<SurfaceClient *>(session->surfaces);
        const auto opened = root->opened, closes = surfaceCloses.load(), staged = iris.submits.load();
        own->failInvalidate = true;
        assert(!h.send(h.frame(Pts, SessionID, Token, kEvery), SurfaceID));
        h.expect(cc("efrm"), vtencode::Parameter);
        assert(iris.submits == staged && !session->surfaces && !session->surfaceConnection);
        ++stranded;
        assert(frame(0) == byClient && root->opened == opened + 1);
        ++throughClients;

        // A client of the service still borrowed when the session ends: the session's own reference goes with
        // its buffers, and nothing else (the walk's reference was the session's).
        foreign = true;
        std::atomic<bool> laterGone{false};
        auto *later = new ServiceClient;   // the service opened another client for a later import
        later->destroyed = &laterGone;
        root->attach(later);
        assert(frame(0) == byClient);
        ++throughClients;

        paddedSource = nullptr;
        paddedRecord = nullptr;
        h.control(cc("einv"), 0);
        h.waitWorker();
        h.destroySession();
        h.close();
        assert(surfaceCloses == closes + 2 && iris.legacySlot().phase == stream::Owner::Idle);
        const unsigned serviceCloses = coreVideo->closes;
        root->detach(coreVideo);
        coreVideo->release();
        assert(gone && !serviceCloses);   // the session's own reference is gone with its buffers
        root->detach(&foreignProcess);
        const unsigned laterCloses = later->closes;
        root->detach(later);
        later->release();
        assert(laterGone && !laterCloses);
        foreign = false;   // the sessions after this one's open their own clients again
      }
    }
  }
  iris.wideHevc = false;
  compatMiss = false;
  printf("VT encoder borrow PASS (piano-video-vt-borrow 3, lookup miss %08x): %u frames through a client of the service, "
         "%u through the surface object, %u refused with -12902\n",
         unsigned(compat ? kIOReturnNotPermitted : kIOReturnBadArgument), throughClients, throughObjects, refused);
  return tally;
}

// The session's V9k line of one outcome, byte for byte as the kernel formats it: pad2's window log carries the same.
unsigned v9k(const std::vector<std::string> &log, const char *outcome) {
  const std::string line = std::string("PianoVideoVT V9k: encoder surface ") + std::to_string(SurfaceID) + " " + outcome +
                           " (lookup e00002c2, piano-video-vt-borrow 3)\n";
  return unsigned(std::count(log.begin(), log.end(), line));
}

// 26C5035r on pad2 (s36p21, 06-vtenc-probe-12configs.log): the application's own pool-backed pixel buffer answers
// selector 4 with kIOReturnBadArgument on every client - ours (find_surface has no rule: another task owns it, this
// client was not told of it, it is not global) and the service's own that imported it (a client that knows a surface
// is not looked up through selector 4 again). Gated on kIOReturnNotPermitted alone, the ladder died at its first
// lookup: 60 frames of 60 answered -12902, and its one V9k line, "refused by every client and the kernel surface
// object (lookup e00002c2 ...)", named a rung that was never reached. With the gate admitting the real code, the
// twelve configurations of the probe (avc1 and hvc1; 420v, 420f and BGRA; 1280x720 and 1920x1080) and their six
// 3840x2160 runs all land on the surface object, each on the probe's own record: every plane packed behind the last,
// a row the picture's own width, the picture 512 bytes into its allocation and the allocation 16 MiB into a pool.
void siliconMissSourceInput() {
  iris.args = HevcEnabled;
  iris.wideHevc = iris.wideAvc = true;
  unsigned throughObjects = 0, refused = 0, configurations = 0;
  for (const bool hevc : {false, true})
    for (const auto [width, height] : {std::pair{1280u, 720u}, std::pair{1920u, 1080u}, std::pair{3840u, 2160u}})
      for (const auto format : {enc::k420v, enc::k420f, enc::kBgra}) {
        ++configurations;
        std::atomic<bool> gone{false};
        auto *coreVideo = new ServiceClient;   // the service's own client: it imported the application's buffer
        coreVideo->destroyed = &gone;
        coreVideo->knownRefused = true;
        ForeignClient foreignProcess;
        root->attach(&foreignProcess);
        root->attach(coreVideo);
        KernelSurface kernel;
        const auto input = EncoderSurfaceFixture::probe(width, height, format);
        paddedSource = &input;
        foreign = true;   // our client of the service's task: not the owner, does not know the surface, not global
        std::vector<std::string> log;
        workerLogCapture = &log;   // readSource runs on the session's worker
        Harness h;
        h.create(hevc, nullptr, width, height);
        if (hevc) h.control(cc("epfr"), 0);
        h.anyFragments = true;
        const std::pair<unsigned, unsigned> byObject{0, 1}, byNothing{0, 0};
        // One frame, and what it was allowed to do: (mappings of the service's task, mappings of the object).
        const auto frame = [&](int status) {
          const auto mapped = maps.load(), staged = iris.submits.load(), objects = kernel.mappings();
          assert(!h.send(h.frame(Pts, SessionID, Token, kEvery), SurfaceID));
          h.expect(cc("efrm"), status);
          assert(iris.submits == staged + unsigned(!status));
          if (status) {
            assert(maps == mapped && kernel.mappings() == objects);   // refused before a pixel was read
            h.empty();
          } else {
            const auto [id, sample] = h.emission(0);
            assert(!sample.empty() && !h.ack(id));
          }
          return std::pair{unsigned(maps.load() - mapped), kernel.mappings() - objects};
        };

        // The frame pad2 logged, sixty times over: the object is not in the table, so no rung reads it. Ours refuses,
        // the registry is walked, the service's client is asked and refuses too, and the log says so - once.
        const auto leases0 = leases.load(), locks0 = locks.load(), walks0 = root->walks;
        assert(frame(vtencode::Parameter) == byNothing);
        ++refused;
        assert(coreVideo->knownMisses == 1 && root->walks == walks0 + 1 && leases == leases0 && locks == locks0);
        assert(v9k(log, "refused by every client and the kernel surface object") == 1);

        // Three frames through the object: the same refusals on every one, then its own descriptor mapped once - no
        // lease, no lock, no map of the service's task - and the RAW the hardware submits is the record's own samples
        // (checkRaw, every active byte; the rows below the picture zero: 720 on 736 scanlines, 1080 on 1088).
        kernel.publish(SurfaceID, input, PoolOffset);
        const auto maps0 = maps.load();
        for (unsigned n = 0; n < 3; ++n) assert(frame(0) == byObject);
        throughObjects += 3;
        assert(coreVideo->knownMisses == 4 && !coreVideo->lookups && !coreVideo->closes && root->walks == walks0 + 4);
        assert(!foreignProcess.touched && leases == leases0 && locks == locks0 && maps == maps0);
        assert(iris.preparedGeometry.height == height && iris.preparedGeometry.scanlines == ((height + 31) & ~31u));
        assert(v9k(log, "refused by every client, read through the kernel surface object") == 1 &&
               v9k(log, "refused by every client and the kernel surface object") == 1);
        assert(kernel.mappings() == 3 && !kernel.refusals && kernel.locks == 3);   // checkRaw saw the pixels the lock waited for
        // A surface that cannot be locked is not read.
        kernel.refuseLock = true;
        assert(frame(vtencode::Parameter) == byNothing);
        ++refused;
        kernel.refuseLock = false;
        kernel.withdraw();
        assert(kernel.released);

        // The object is there, and its record is not an encoder source: the frame is refused the same way, but the log
        // now tells which - bit 8, the record judged, not bit 4, a lookup nobody answered.
        kernel.publish(SurfaceID, input, PoolOffset);
        kernel.put(0x80, cc("y420"));   // a format the encoder has not
        assert(frame(vtencode::Parameter) == byNothing);
        ++refused;
        assert(v9k(log, "not an encoder source: record refused") == 1 && coreVideo->knownMisses == 6);
        kernel.withdraw();
        assert(kernel.released && !kernel.mappings() && !kernel.refusals);

        paddedSource = nullptr;
        h.control(cc("einv"), 0);
        h.waitWorker();
        h.destroySession();
        h.close();
        assert(iris.legacySlot().phase == stream::Owner::Idle);
        const unsigned serviceCloses = coreVideo->closes;
        root->detach(coreVideo);   // out of the walk's reach; the test still holds its reference
        assert(gone.load() == false && !serviceCloses);   // never borrowed
        root->detach(&foreignProcess);

        // A fresh session (the outcomes are named once each): the object is there, its record is an encoder source,
        // and the kernel refuses the map. Nothing was read and no record was judged: bit 4 again.
        std::vector<std::string> later;
        workerLogCapture = &later;
        KernelSurface denied;
        denied.publish(SurfaceID, input, PoolOffset);
        denied.memory->deny = true;
        Harness g;
        g.create(hevc, nullptr, width, height);
        if (hevc) g.control(cc("epfr"), 0);
        const auto staged = iris.submits.load();
        assert(!g.send(g.frame(Pts, SessionID, Token, kEvery), SurfaceID));
        g.expect(cc("efrm"), vtencode::Parameter);
        assert(iris.submits == staged && !denied.mappings() && denied.memory->denials == 1);
        assert(v9k(later, "refused by every client and the kernel surface object") == 1);
        g.empty();
        ++refused;
        denied.withdraw();
        assert(denied.released);
        g.control(cc("einv"), 0);
        g.waitWorker();
        g.destroySession();
        g.close();
        assert(iris.legacySlot().phase == stream::Owner::Idle);

        // And a lookup of ours that failed outright (kIOReturnNoMemory, not a miss): the gates take the two miss codes
        // and nothing else. The service's client is in the registry and the object is in the table, both good to read;
        // neither is asked, and the frame is refused with nothing mapped.
        std::vector<std::string> failed;
        workerLogCapture = &failed;
        kernel.publish(SurfaceID, input, PoolOffset);
        auto *laterClient = new ServiceClient;
        laterClient->knownRefused = true;
        root->attach(laterClient);
        ownError = kIOReturnNoMemory;
        Harness k;
        k.create(hevc, nullptr, width, height);
        if (hevc) k.control(cc("epfr"), 0);
        const auto stagedAgain = iris.submits.load(), misses = laterClient->knownMisses, walked = root->walks;
        assert(!k.send(k.frame(Pts, SessionID, Token, kEvery), SurfaceID));
        k.expect(cc("efrm"), vtencode::Parameter);
        assert(iris.submits == stagedAgain && !kernel.mappings());
        assert(laterClient->knownMisses == misses && root->walks == walked && !laterClient->lookups);
        k.empty();
        ++refused;
        kernel.withdraw();
        assert(kernel.released);
        ownError = 0;
        k.control(cc("einv"), 0);
        k.waitWorker();
        k.destroySession();
        k.close();
        assert(iris.legacySlot().phase == stream::Owner::Idle);
        assert(!laterClient->closes);
        root->detach(laterClient);
        laterClient->release();
        coreVideo->release();
        assert(gone && !serviceCloses);   // never borrowed: the test's own reference was its last
        workerLogCapture = nullptr;
        foreign = false;   // the sessions after this one's open their own clients again
      }
  iris.wideHevc = iris.wideAvc = false;
  printf("VT encoder silicon miss PASS (26C5035r: every client answers lookup e00002c2): %u configurations, %u frames "
         "through the surface object, %u refused with -12902\n", configurations, throughObjects, refused);
}
} // namespace

int main(int argc, char **argv)
{
  if (argc == 2 && !strcmp(argv[1], "stage")) { stagingThroughput(); return 0; }
  assert(argc == 1);
  iris.slots.limit = 1;
  root = new SurfaceRoot;
  IOService::matchingService = root;
  IOMemoryDescriptor::readSource = [](uint64_t address, uint64_t bytes, task_t owner) {
    const auto &buffer = currentSource(sourceFormat);
    assert(sourceLocked && address == uintptr_t(buffer.data()) && bytes == buffer.size() && owner == &task);
    ++maps;
    return true;
  };
  const uint8_t pixels[2][8] = {{0,0,255,0, 0,255,0,255}, {255,0,0,31, 255,255,255,127}};
  for (unsigned row = 0; row < geometry.height; ++row) {
    memset(source.data() + YOffset + row * YPitch, uint8_t(row), geometry.width);
    for (unsigned x = 0; x < geometry.width; x += 2) {
      memcpy(bgraSource.data() + BgraOffset + row * BgraPitch + x * 4, pixels[row % 2], sizeof pixels[0]);
      fullRangeSource[YOffset + row * YPitch + x] = 0;
      fullRangeSource[YOffset + row * YPitch + x + 1] = 255;
    }
  }
  for (unsigned row = 0; row < geometry.height / 2; ++row) {
    memset(source.data() + UVOffset + row * UVPitch, uint8_t(row + 128), geometry.width);
    for (unsigned x = 0; x < geometry.width; x += 2) {
      fullRangeSource[UVOffset + row * UVPitch + x] = 1;
      fullRangeSource[UVOffset + row * UVPitch + x + 1] = 255;
    }
  }
  senderFormats();
  defaultOff();
  encodeAndFlush();
  appProperties();
  rateControlAndTenBit();
  hevcDefaultPrepare();
  badOutputAndDeath();
  hevcEncode();
  forcedKeyFrames();
  frameTokenEcho();
  frameAttachmentAtoms();
  invalidateBeforeEmission();
  concurrentDecodeAndEncode();
  stagingThroughput();
  convertedInput();
  paddedIOSurfaceInput();
  directIOSurfaceInput();
  planarFullRangeInput();
  // Both rungs under either miss code: 27.3's kIOReturnBadArgument and the first ladder's kIOReturnNotPermitted come
  // out the same. Then the s36p21 frames themselves, every client refusing, on the object rung.
  const auto silicon = borrowedSourceInput(false), compat = borrowedSourceInput(true);
  assert(silicon == compat && !compatMiss);
  siliconMissSourceInput();   // before abortAndQuarantine, which leaves the model's Iris slot poisoned
  probePressure(false);
  probePressure(true);
  rejectedHevcOutput();
  assert(gVt.encoderDirect == iris.directSubmits && gVt.encoderStaged == iris.copySubmits);
  abortAndQuarantine();
  assert(unlocks == locks && releases + stranded == leases && !sourceLocked);
  IOService::matchingService = nullptr;
  root->release();
  puts("vt_encode_host: production dispatch, AVC and HEVC samples, flush/resume, contention and teardown PASS");
}
