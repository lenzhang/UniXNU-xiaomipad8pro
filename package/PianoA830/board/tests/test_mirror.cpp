// SPDX-License-Identifier: MIT
// Host test of the mirror (W-663): what a request means, what the GPU's 2D engine is told, the surfaces and jobs in line, and the service
// itself (PianoA830Mirror.cpp) on its own thread, over doubles of IOKit, IOSurface and the GPU connection. decode(), the requests and the
// order of the events follow yzddmr6/onepluspad-2pro-macos f446e348, drivers/soc/gpu/tests/a830-scale.cpp (MIT).
// c++ -std=c++23 -O1 -Wall -Wextra -Werror -Wno-unused-private-field -fsanitize=address,undefined -fno-sanitize-recover=all -DADRENO830_MACOS -Imirror-kit -I.. -I../../adreno830 -I../../kits/AdrenoPM4 -I../../../include test_mirror.cpp -x c++ ../../kits/AdrenoPM4/AdrenoPM4.c -o /tmp/test_mirror && /tmp/test_mirror
#include "MirrorKit.h"
#include "../PianoA830Mirror.cpp"
#include <functional>
#include <set>
#include <utility>

constexpr uint64_t Page = 4096;

// ---- IOSurface -----------------------------------------------------------------------------------------------------------------------
struct Surface final : OSObject {
  MirrorFacts f{};
  IOMemoryDescriptor *memory = new IOMemoryDescriptor;
  ~Surface() override { memory->release(); }
};
static std::map<uint32_t, Surface *> surfaces; // those WindowServer knows
static const Surface *facts(const OSObject *o) { return static_cast<const Surface *>(o); }
void *NativeAdrenoSurfaceLookUp(uint32_t id, void *)
{
  const auto at = surfaces.find(id);
  if (at == surfaces.end()) return nullptr;
  at->second->retain();
  return static_cast<OSObject *>(at->second);
}
uint32_t mirrorPixelFormat(const OSObject *o) { return facts(o)->f.format; }
uint64_t mirrorWidth(const OSObject *o) { return facts(o)->f.width; }
uint64_t mirrorHeight(const OSObject *o) { return facts(o)->f.height; }
uint64_t mirrorBase(const OSObject *o) { return facts(o)->f.base; }
uint64_t mirrorPitch(const OSObject *o) { return facts(o)->f.pitch; }
uint32_t mirrorPlanes(const OSObject *o) { return facts(o)->f.planes; }
uint64_t mirrorPlaneOffset(const OSObject *o, uint32_t) { return facts(o)->f.planeOffset; }
uint64_t mirrorPlanePitch(const OSObject *o, uint32_t) { return facts(o)->f.planePitch; }
uint64_t mirrorPlaneWidth(const OSObject *o, uint32_t) { return facts(o)->f.planeWidth; }
uint64_t mirrorPlaneHeight(const OSObject *o, uint32_t) { return facts(o)->f.planeHeight; }
uint64_t mirrorElementBytes(const OSObject *o, uint32_t) { return facts(o)->f.elementBytes; }
uint32_t mirrorElementWidth(const OSObject *o, uint32_t) { return facts(o)->f.elementWidth; }
uint32_t mirrorElementHeight(const OSObject *o, uint32_t) { return facts(o)->f.elementHeight; }
uint32_t mirrorCompression(const OSObject *o, uint32_t) { return facts(o)->f.compression; }
uint64_t mirrorStart(const OSObject *o) { return facts(o)->f.start; }
uint64_t mirrorBytes(const OSObject *o) { return facts(o)->f.bytes; }
IOMemoryDescriptor *mirrorMemory(const OSObject *o) { return facts(o)->memory; }

struct Event final : OSObject {
  std::mutex lock;
  std::condition_variable wake;
  std::atomic<uint64_t> value{0};
};
static std::map<uint32_t, Event *> events;
OSObject *mirrorEvent(task_t, uint32_t port)
{
  const auto at = events.find(port);
  if (at == events.end()) return nullptr;
  at->second->retain();
  return at->second;
}
bool mirrorEventWait(OSObject *o, unsigned long long value, unsigned long long)
{
  auto *e = static_cast<Event *>(o);
  std::unique_lock<std::mutex> held(e->lock);
  e->wake.wait(held, [&] { return e->value >= value; });
  return true;
}
void mirrorEventSignal(OSObject *o, unsigned long long value)
{
  auto *e = static_cast<Event *>(o);
  std::lock_guard<std::mutex> held(e->lock);
  if (value > e->value) e->value = value;
  e->wake.notify_all();
}

static std::vector<std::string> notes;
void piano_a830_note(const char *format, ...)
{
  char line[256];
  va_list list;
  va_start(list, format);
  std::vsnprintf(line, sizeof line, format, list);
  va_end(list);
  notes.push_back(line);
}

// ---- the GPU connection ----------------------------------------------------------------------------------------------------------------
struct Blit { std::map<uint32_t, uint32_t> regs; };
// The registers as they are at each CP_BLIT.
static std::vector<Blit> decode(const uint32_t *words, size_t count)
{
  std::vector<Blit> blits;
  Blit now;
  size_t at = 0;
  while (at < count) {
    const uint32_t header = words[at], type = header >> 28, n = type == 4 ? header & 0x7f : header & 0x3fff;
    const uint32_t what = type == 4 ? header >> 8 & 0x3ffff : header >> 16 & 0x7f;
    uint32_t again = 0;
    CHECK((type == 4 ? AdrenoPM4Type4 : AdrenoPM4Type7)(what, n, &again) == AdrenoPM4Success && again == header);
    if (type == 4) for (uint32_t i = 0; i < n; ++i) now.regs[what + i] = words[at + 1 + i];
    if (type == 7 && what == A8XX_PM4_CP_BLIT) {
      CHECK(n == 1 && words[at + 1] == A8XX_CP_BLIT_OP_SCALE);
      blits.push_back(now);
    }
    at += 1 + n;
  }
  CHECK(at == count);
  return blits;
}
static uint64_t pair(const Blit &b, uint32_t reg) { return b.regs.at(reg) | uint64_t(b.regs.at(reg + 1)) << 32; }

// What NativeAdrenoPublish.cpp's side answers, and the rules of the kernel's own tables that a caller has to keep.
struct NativeAdrenoOwnClient {
  struct Bo { IOMemoryDescriptor *memory; uint64_t surface, iova; uint32_t permissions; };
  std::map<uint64_t, Bo> bos;
  uint64_t next = 1;
  std::vector<Blit> jobs; // fence n is jobs[n - 1]
  uint32_t imports = 0, frees = 0, timeouts = 0;
  std::mutex lock;
  std::condition_variable wake;
  uint64_t completed = 0;
  std::set<uint64_t> discarded;
  bool closed = false;
  void complete(uint64_t fence) { std::lock_guard<std::mutex> held(lock); completed = fence; wake.notify_all(); }
};
static NativeAdrenoOwnClient *gpu;
static IOReturn refuseOpen, refuseImport, refuseMap, refuseSubmit;
static unsigned refuseFrees;
static bool tiles = true, runs = true; // runs: a job is done as soon as it is in line
constexpr uint64_t Window = UINT64_C(8) << 30;

IOReturn native_adreno_own_open(IOService *provider, task_t owner, NativeAdrenoOwnClient **out)
{
  CHECK(provider && owner);
  if (refuseOpen) return refuseOpen;
  CHECK(!gpu);
  *out = gpu = new NativeAdrenoOwnClient;
  return kIOReturnSuccess;
}
IOReturn native_adreno_own_import(NativeAdrenoOwnClient *c, IOMemoryDescriptor *memory, const NativeAdrenoAbiBoImport *r, NativeAdrenoAbiBoAllocReply *reply)
{
  CHECK(r->bytes == memory->getLength() && r->bytes && !(r->bytes % Page));
  if (c->closed) return kIOReturnNotReady;
  if (refuseImport) return refuseImport;
  memory->retain();
  ++c->imports;
  reply->handle = c->next++;
  c->bos[reply->handle] = {memory, r->surface_id, 0, 0};
  return kIOReturnSuccess;
}
static IOReturn submitted(NativeAdrenoOwnClient *c, const void *input, size_t bytes, NativeAdrenoAbiSubmitReply *reply)
{
  std::vector<uint8_t> raw(static_cast<const uint8_t *>(input), static_cast<const uint8_t *>(input) + bytes);
  NativeAdrenoAbiSubmitJob job;
  std::memcpy(&job, raw.data(), sizeof job);
  CHECK(job.buffer_count == 1 && job.access_count == job.pin_count && job.access_count >= 1 && job.access_count <= 2);
  CHECK(bytes == NativeAdrenoAbiSubmitJobBytes(1, job.access_count, job.pin_count));
  CHECK(job.manifest_flags == (NativeAdrenoManifestFlagHasManifest | NativeAdrenoManifestFlagComplete) && !job.queue && !job.wait_fence);
  NativeAdrenoAbiSubmitBuffer words;
  std::memcpy(&words, raw.data() + sizeof job, sizeof words);
  const auto &w = c->bos.at(words.handle);
  CHECK((words.bytes & 3) == NativeAdrenoSubmitBufferBegins && words.iova >= w.iova && words.iova + words.bytes <= w.iova + w.memory->getLength());
  CHECK(w.permissions == 1);
  for (uint32_t i = 0; i < job.access_count; ++i) {
    NativeAdrenoAbiSubmitAccess a;
    uint64_t pin;
    std::memcpy(&a, raw.data() + sizeof job + sizeof words + i * sizeof a, sizeof a);
    std::memcpy(&pin, raw.data() + sizeof job + sizeof words + job.access_count * sizeof a + i * sizeof pin, sizeof pin);
    const auto &bo = c->bos.at(a.handle);
    const bool writes = i + 1 == job.access_count; // the source before the destination
    CHECK(pin == a.handle && !a.offset_pages);
    CHECK(a.pages_and_flags == (uint32_t(bo.memory->getLength() / Page) | (writes ? NativeAdrenoAccessFlagWrite : NativeAdrenoAccessFlagRead)));
    CHECK(bo.permissions == (writes ? 3u : 1u));
  }
  if (refuseSubmit) return refuseSubmit;
  auto *at = static_cast<IOBufferMemoryDescriptor *>(w.memory)->getBytesNoCopy();
  const auto blits = decode(static_cast<uint32_t *>(at) + (words.iova - w.iova) / 4, words.bytes / 4);
  CHECK(blits.size() == 1);
  std::lock_guard<std::mutex> held(c->lock);
  c->jobs.push_back(blits[0]);
  reply->fence = c->jobs.size();
  if (runs) c->completed = reply->fence;
  return kIOReturnSuccess;
}
IOReturn native_adreno_own_call(NativeAdrenoOwnClient *c, uint32_t method, const void *input, size_t input_size, void *output, size_t)
{
  if (method == NativeAdrenoMethodWaitFence) {
    const auto wait = *static_cast<const NativeAdrenoAbiWaitFence *>(input);
    std::unique_lock<std::mutex> held(c->lock);
    CHECK(wait.fence && wait.fence <= c->jobs.size() && wait.timeout_ns);
    // The time of a wait passes at once here: whoever asks has to ask again.
    if (c->completed < wait.fence && !c->closed) c->wake.wait_for(held, std::chrono::milliseconds(2));
    if (c->closed) return kIOReturnAborted;
    if (c->discarded.count(wait.fence)) return NativeAdrenoAbiFenceDiscarded;
    if (c->completed >= wait.fence) return kIOReturnSuccess;
    ++c->timeouts;
    return kIOReturnTimeout;
  }
  if (c->closed) return kIOReturnNotReady;
  switch (method) {
  case NativeAdrenoMethodGetDeviceInfo: {
    auto *info = static_cast<NativeAdrenoAbiDeviceInfo *>(output);
    info->va_start = Window + Page;
    info->va_size = UINT64_C(40) << 30;
    info->flags = tiles ? NativeAdrenoDeviceDesktopTiles | NativeAdrenoDeviceScaledTiles : 0;
    return kIOReturnSuccess;
  }
  case NativeAdrenoMethodBoMap: {
    const auto r = *static_cast<const NativeAdrenoAbiBoMap *>(input);
    if (refuseMap) return refuseMap;
    auto &bo = c->bos.at(r.handle);
    CHECK(!bo.permissions && r.iova >= Window + Page && !(r.iova % Page));
    for (const auto &[handle, other] : c->bos)
      CHECK(!other.permissions || r.iova >= other.iova + other.memory->getLength() || other.iova >= r.iova + bo.memory->getLength());
    bo.iova = r.iova;
    bo.permissions = r.permissions;
    return kIOReturnSuccess;
  }
  case NativeAdrenoMethodBoFree: {
    if (refuseFrees) { --refuseFrees; return kIOReturnBusy; }
    CHECK(input_size == sizeof(NativeAdrenoAbiBoFree));
    const auto at = c->bos.find(static_cast<const NativeAdrenoAbiBoFree *>(input)->handle);
    CHECK(at != c->bos.end());
    at->second.memory->release();
    c->bos.erase(at);
    ++c->frees;
    return kIOReturnSuccess;
  }
  case NativeAdrenoMethodSubmitJob: return submitted(c, input, input_size, static_cast<NativeAdrenoAbiSubmitReply *>(output));
  default: CHECK(!"method"); return kIOReturnUnsupported;
  }
}
void native_adreno_own_close(NativeAdrenoOwnClient *c)
{
  std::lock_guard<std::mutex> held(c->lock);
  c->closed = true;
  c->wake.notify_all();
}
void native_adreno_own_release(NativeAdrenoOwnClient *c)
{
  CHECK(c == gpu && c->closed);
  for (auto &[handle, bo] : c->bos) bo.memory->release();
  delete c;
  gpu = nullptr;
}
IOReturn NativeAdrenoMaintainOwnedPages(void *, size_t bytes, NativeAdrenoCacheOperation op)
{
  CHECK(bytes == Page && op == NativeAdrenoClean);
  return kIOReturnSuccess;
}

// ---- surfaces as WindowServer has them --------------------------------------------------------------------------------------------------
enum : uint32_t { Bgra = 0x42475241, L10r = 0x6c313072, W30r = 0x77333072, Half = 0x52476841, LosslessBgra = 0x26424741, LosslessL10r = 0x266c3172,
                  LosslessW30r = 0x26773372, LosslessHalf = 0x26526841 };
static MirrorFacts rows(uint32_t format, uint32_t width, uint32_t height)
{
  const uint32_t each = format == Half || format == LosslessHalf ? 8 : 4;
  MirrorFacts f{};
  f.format = format;
  f.width = width;
  f.height = height;
  f.pitch = surfaceAlign(width * each, 64);
  f.bytes = f.memoryBytes = surfaceAlign(f.pitch * height, 16384);
  if (format >> 24 == '&') {
    f.planes = f.elementWidth = f.elementHeight = 1;
    f.compression = 2;
    f.elementBytes = each;
    f.planePitch = f.pitch;
    f.planeWidth = width;
    f.planeHeight = height;
  }
  return f;
}
// The desktop: room as Core Animation makes it (SurfacePixels.h).
static MirrorFacts desktop() { auto f = rows(LosslessBgra, 3200, 2136); f.bytes = f.memoryBytes = surfaceAlign(27983872, 16384); return f; }
static Surface *surface(uint32_t id, const MirrorFacts &f)
{
  auto *s = new Surface;
  s->f = f;
  s->memory->bytes = f.memoryBytes;
  if (surfaces.count(id)) surfaces[id]->release();
  return surfaces[id] = s;
}
static void forget()
{
  for (auto &[id, s] : surfaces) s->release();
  for (auto &[port, e] : events) e->release();
  surfaces.clear();
  events.clear();
}

// WindowServer's requests (26C91): every copy has option bits 12, 13 and 53, the border of a picture of another shape 13, 49 and 53.
constexpr uint64_t bits(auto... at) { return ((UINT64_C(1) << at) | ...); }
constexpr uint64_t Copy = bits(12, 13, 53), Fill = bits(13, 49, 53);
static MirrorRequest request(uint64_t options = Copy)
{
  unsigned char raw[0x1b0] = {};
  auto put = [&](unsigned at, auto value) { std::memcpy(raw + at, &value, sizeof value); };
  put(0, 1); put(4, 2); put(8, 13ull); put(16, 17ull); put(24, 19ull); put(32, options);
  put(0x28, 4ull << 16); put(0x38, 600ull << 16); put(0x40, 360ull << 16); put(0x48, 640); put(0x4c, 360);
  put(0x60, 12); put(0x64, 8); put(0x68, 280); put(0x6c, 160); put(0x70, 320); put(0x74, 180);
  if (options & MirrorWriteOnly) put(0xcc, uint16_t(0xff));
  MirrorRequest q;
  std::memcpy(&q, raw, sizeof raw);
  return q;
}
static MirrorJob job(uint64_t options = Copy) { MirrorJob j{}; j.q = request(options); return j; }

static void requests()
{
  for (const uint64_t options : {Copy, Copy | bits(8), Copy | bits(52), Copy | bits(7), Copy | bits(15), Copy | bits(16, 17), Fill, Fill | bits(52)}) {
    MirrorJob j = job(options);
    CHECK(!mirrorGeometry(j) && j.fill == !!(options & MirrorWriteOnly) && j.nearest == !!(options & MirrorNearest));
    CHECK(j.source.x == 4 && !j.source.y && j.source.w == 600 && j.source.h == 360);
    CHECK(j.destination.x == 12 && j.destination.y == 8 && j.destination.w == 280 && j.destination.h == 160);
  }
  // A rotation, a custom filter, a rectangle of zeros, a colour conversion and the scaler's other work.
  for (const unsigned bit : {0, 1, 2, 6, 18, 28, 30, 36, 40, 54}) { MirrorJob j = job(Copy | bits(bit)); CHECK(mirrorGeometry(j)); }
  const auto refused = [](auto change, uint64_t options = Copy) { MirrorJob j = job(options); change(j.q); CHECK(mirrorGeometry(j)); };
  refused([](MirrorRequest &q) { q.swap[1] = 1; });
  for (int i = 0; i < 4; ++i) {
    refused([i](MirrorRequest &q) { q.colors[i].type = 1; });
    refused([i](MirrorRequest &q) { q.colors[i].second = 1; });
  }
  refused([](MirrorRequest &q) { q.green = 1; }, Fill);
  refused([](MirrorRequest &q) { q.from[0] = 41 << 16; });
  refused([](MirrorRequest &q) { q.from[3] = UINT64_MAX; });
  refused([](MirrorRequest &q) { q.to[0] = 41; }, Fill);
  refused([](MirrorRequest &q) { q.targetWidth = 0; });
  refused([](MirrorRequest &q) { q.height = 16385; });
  MirrorJob all = job(); // no rectangles: all of both
  for (auto &v : all.q.from) v = 0;
  for (auto &v : all.q.to) v = 0;
  CHECK(!mirrorGeometry(all) && all.source.w == 640 && all.source.h == 360 && all.destination.w == 320 && all.destination.h == 180);
  MirrorJob half = job(); // from half a pixel on to the last one: whole pixels, none past the end
  half.q.from[0] = 0x8000;
  half.q.from[2] = (640ull << 16) - 0x8000;
  CHECK(!mirrorGeometry(half) && half.source.x == 1 && half.source.w == 639);
}

// Where a surface's pixels are: the Metal driver's rule (SurfacePixels.h), and nothing outside the memory.
static void places()
{
  MirrorSurface s{};
  const auto place = [&](const MirrorFacts &f, bool t = true) { s = {}; return mirrorPlace(s, f, uint32_t(f.width), uint32_t(f.height), t); };
  CHECK(!place(desktop()) && s.pixels.compressed() && !s.pixels.flagsOffset && s.pixels.offset == s.pixels.flagsBytes && s.pixels.bytesPerRow == 12800);
  CHECK(!place(desktop(), false) && !s.pixels.compressed() && !s.pixels.offset && s.pixels.bytesPerRow == 12800 && s.format == Bgra);
  auto packed = desktop(); // no room for the tiles: rows, as the Metal driver has it
  packed.bytes = packed.memoryBytes = 12800 * 2136 / 16384 * 16384 + 16384;
  CHECK(!place(packed) && !s.pixels.compressed());
  CHECK(!place(rows(LosslessBgra, 1920, 1080)) && !s.pixels.compressed() && s.pixels.bytesPerRow == 7680);
  for (const auto [lossless, plain] : {std::pair{LosslessBgra, Bgra}, {LosslessL10r, L10r}, {LosslessW30r, W30r}, {LosslessHalf, Half}}) {
    CHECK(!place(rows(lossless, 640, 360)) && s.format == plain && !s.pixels.compressed());
    CHECK(!place(rows(plain, 640, 360)) && s.format == plain);
  }
  auto inner = rows(Bgra, 640, 360); // one of several surfaces in one memory
  inner.start = 16384 + 64;
  inner.memoryBytes = inner.bytes + 32768;
  CHECK(!place(inner) && s.start == inner.start && s.memoryBytes == inner.memoryBytes);
  const auto refused = [&](const MirrorFacts &base, auto change) { auto f = base; change(f); s = {}; CHECK(mirrorPlace(s, f, uint32_t(base.width), uint32_t(base.height), true)); };
  for (const auto &base : {rows(Bgra, 640, 360), rows(LosslessBgra, 640, 360), desktop()}) {
    refused(base, [](auto &f) { ++f.width; });
    refused(base, [](auto &f) { --f.height; });
    refused(base, [](auto &f) { f.planes = 2; });
    refused(base, [](auto &f) { f.format = 0x34323076; }); // '420v'
    refused(base, [](auto &f) { f.bytes = f.memoryBytes + 1; });
    refused(base, [](auto &f) { f.start = Page; });        // past the end
    refused(base, [](auto &f) { f.memoryBytes += 512; });
    refused(base, [](auto &f) { f.memoryBytes = MirrorMemoryBytes + Page; });
  }
  refused(rows(Bgra, 640, 360), [](auto &f) { f.pitch -= 64; });
  refused(rows(Bgra, 640, 360), [](auto &f) { f.pitch += 4; });
  refused(rows(Bgra, 640, 360), [](auto &f) { f.pitch = 16384 * 8 + 64; f.bytes = f.memoryBytes = f.pitch * 360 / Page * Page + Page; });
  refused(rows(Bgra, 640, 360), [](auto &f) { f.base = 16384; });
  refused(rows(Bgra, 640, 360), [](auto &f) { f.base = UINT64_MAX - 63; });
  refused(rows(LosslessBgra, 640, 360), [](auto &f) { f.planes = 0; });
  refused(rows(LosslessBgra, 640, 360), [](auto &f) { f.elementWidth = 2; });
  refused(rows(LosslessBgra, 640, 360), [](auto &f) { f.elementBytes = 8; });
  refused(rows(LosslessBgra, 640, 360), [](auto &f) { f.planeHeight = 359; });
  refused(desktop(), [](auto &f) { f.start = 64; f.memoryBytes += Page; });
}

// What the engine is told. The destination's word, the engine's control and output words, and black: eight bits a colour as such, the
// others through half floats.
static void words()
{
  const struct { uint32_t from, source, to, format, control, made, black, opaque; } kinds[] = {
      {Bgra, 0x510430, Bgra, 0x430, 0x0f03000, 0xf180, 0, 0xff},         {LosslessBgra, 0x510430, Half, 0x62, 0x3f06200, 0xf310, 0, 0x3c00},
      {L10r, 0x510436, L10r, 0x437, 0x3f03700, 0xf310, 0, 0x3c00},       {W30r, 0x510436, LosslessW30r, 0x437, 0x3f03700, 0xf310, 0x3602, 0x3c00},
      {Half, 0x510062, Bgra, 0x430, 0x0f03000, 0xf180, 0, 0xff},         {LosslessHalf, 0x510062, Half, 0x62, 0x3f06200, 0xf310, 0, 0x3c00}};
  constexpr uint64_t from = UINT64_C(0x1234500000), to = UINT64_C(0x2987600000);
  Surface one, two;
  const auto look = [&](MirrorJob &j, const MirrorFacts &a, const MirrorFacts &b) {
    CHECK(!mirrorGeometry(j));
    j.from.object = &one; j.from.memory = one.memory;
    j.to.object = &two; j.to.memory = two.memory;
    CHECK(!mirrorPlace(j.from, a, j.q.width, j.q.height, true) && !mirrorPlace(j.to, b, j.q.targetWidth, j.q.targetHeight, true));
  };
  uint32_t out[MirrorWords];
  for (const auto &kind : kinds) for (const uint64_t options : {Copy, Copy | bits(7), Fill}) {
    MirrorJob j = job(options);
    auto target = rows(kind.to, 320, 180);
    if (!target.planes) { target.base = 64; target.bytes = target.memoryBytes += 16384; }
    look(j, rows(kind.from, 640, 360), target);
    CHECK(!mirrorFormats(j));
    const size_t count = mirrorWords(j, from, to, out);
    CHECK(count <= MirrorWords);
    const auto blits = decode(out, count);
    CHECK(blits.size() == 1);
    const auto &r = blits[0].regs;
    CHECK(r.at(0x8c17) == kind.format && r.at(0x8c00) == (kind.control | (j.fill ? 0x80 : 0)) && r.at(0x8500) == r.at(0x8c00) && r.at(0xa9bf) == kind.made);
    CHECK(pair(blits[0], 0x8c18) == to + j.to.pixels.offset && r.at(0x8c1a) == j.to.pixels.bytesPerRow / 64 && !pair(blits[0], 0x8c20) && !r.at(0x8c22));
    CHECK(r.at(0x8505) == A8XX_REG_XY(12, 8) && r.at(0x8506) == A8XX_REG_XY(291, 167));
    if (j.fill) {
      for (int i = 0; i < 3; ++i) CHECK(r.at(0x8c2c + i) == kind.black);
      CHECK(r.at(0x8c2f) == kind.opaque && !r.count(0xb2c0));
    } else {
      CHECK(r.at(0xb2c0) == (j.nearest ? kind.source & ~0x10000u : kind.source) && r.at(0xb2c1) == (640 | 360 << 15));
      CHECK(pair(blits[0], 0xb2c2) == from && r.at(0xb2c4) == j.from.pixels.bytesPerRow * 8 && !pair(blits[0], 0xb2ca));
      CHECK(r.at(0x8501) == 4 << 8 && r.at(0x8502) == 603 << 8 && !r.at(0x8503) && r.at(0x8504) == 359 << 8 && !r.count(0x8c2c));
    }
  }
  // The desktop's tiles, read and written: red first, the flags in front of the pixels.
  MirrorJob j = job();
  for (auto &v : j.q.from) v = 0;
  for (auto &v : j.q.to) v = 0;
  j.q.width = j.q.targetWidth = 3200;
  j.q.height = j.q.targetHeight = 2136;
  look(j, desktop(), desktop());
  CHECK(!mirrorFormats(j));
  const auto blits = decode(out, mirrorWords(j, from, to, out));
  const auto &r = blits[0].regs;
  const auto &p = j.from.pixels;
  const uint32_t pitches = uint32_t(p.flagsBytesPerRow / 64 | (p.flagsBytes / 512) << 11);
  CHECK(r.at(0xb2c0) == 0x511330 && pair(blits[0], 0xb2c2) == from + p.offset && pair(blits[0], 0xb2ca) == from && r.at(0xb2cc) == pitches);
  CHECK(r.at(0x8c17) == 0x1330 && pair(blits[0], 0x8c18) == to + p.offset && pair(blits[0], 0x8c20) == to && r.at(0x8c22) == pitches);
  CHECK(r.at(0x8c00) == 0x0f03000 && r.at(0x8506) == A8XX_REG_XY(3199, 2135) && r.at(0x8502) == 3199 << 8 && r.at(0x8504) == 2135 << 8);
  const auto refused = [&](uint32_t a, uint32_t b, auto change) {
    MirrorJob k = job();
    look(k, rows(a, 640, 360), rows(b, 320, 180));
    change(k);
    CHECK(mirrorFormats(k));
  };
  refused(W30r, Bgra, [](auto &) {});
  refused(Bgra, W30r, [](auto &) {});
  refused(Bgra, Bgra, [](auto &k) { k.to.object = k.from.object; });
  refused(Bgra, Bgra, [](auto &k) { k.to.memory = k.from.memory; });
}

// What was not sent with the request is once its events came. Whoever waits for the two surfaces goes on, also after a picture that failed.
static void eventOrder()
{
  for (const IOReturn result : {kIOReturnSuccess, kIOReturnIOError}) for (const bool sent : {false, true}) for (const int has : {0, 1, 2, 3}) {
    if (sent && has) continue;
    Event event[2];
    MirrorJob j = job();
    j.sent = sent;
    std::vector<uint64_t> seen, due;
    for (int i = 0; i < 2; ++i) if (has >> i & 1) {
      j.events[i] = &event[i];
      j.q.events[i] = {1, 0, 10u + i, 20u + i};
      due.push_back(10 + i);
    }
    if (!sent) due.push_back(1);
    due.push_back(5);
    for (int i = 0; i < 2; ++i) if (has >> i & 1) due.push_back(20 + i);
    const auto note = [&](OSObject *, uint64_t value) { seen.push_back(value); };
    const auto send = [&](MirrorJob &) { seen.push_back(1); };
    const auto finish = [&](const MirrorJob &) { seen.push_back(5); return result; };
    CHECK(mirrorRun(j, note, send, finish, note) == result && seen == due);
    j.sent = true;
    j.status = kIOReturnNoMemory;
    seen.clear();
    CHECK(mirrorRun(j, note, send, finish, note) == kIOReturnNoMemory && seen.size() == size_t(has & 1) + (has >> 1));
  }
}

// ---- the engine ------------------------------------------------------------------------------------------------------------------------
struct Engine {
  IOService provider;
  A830Mirror mirror;
  Engine() { CHECK(!mirror.start(&provider, kernel_task) && mirror.ready() && mirror.tiles() == tiles); }
  ~Engine() { mirror.stop(); CHECK(!gpu); forget(); }
  MirrorJob look(uint32_t from, uint32_t to, uint64_t options = Copy)
  {
    MirrorJob j = job(options);
    j.q.source = from;
    j.q.destination = to;
    for (const uint32_t id : {from, to}) if (!surfaces.count(id)) surface(id, id == from ? rows(Bgra, 640, 360) : rows(Bgra, 320, 180));
    CHECK(!mirrorGeometry(j) && (j.fill || !mirrorLookUp(j.from, kernel_task, from, 640, 360, true)) && !mirrorLookUp(j.to, kernel_task, to, 320, 180, true) &&
          !mirrorFormats(j));
    return j;
  }
  void over(MirrorJob &j)
  {
    mirror.done(j);
    if (j.from.object) j.from.object->release();
    if (j.to.object) j.to.object->release();
  }
  IOReturn draw(uint32_t from, uint32_t to)
  {
    MirrorJob j = look(from, to);
    IOReturn status = mirror.send(j);
    if (!status) status = mirror.finish(j);
    over(j);
    return status;
  }
};

static void engine()
{
  {
    Engine e; // two pictures of the same surfaces bring them to the GPU once, an idle mirror lets go of them
    CHECK(!e.draw(1, 2) && !e.draw(1, 2) && gpu->imports == 3 && !gpu->frees && gpu->jobs.size() == 2);
    CHECK(pair(gpu->jobs[0], 0xb2c2) != pair(gpu->jobs[0], 0x8c18) && gpu->jobs[0].regs == gpu->jobs[1].regs);
    Surface *const one = surfaces[1];
    CHECK(one->held() == 2 && one->memory->held() == 2);
    refuseFrees = 1; // a finished job's hold is not always gone yet: the surface stays, and goes the next time
    CHECK(!e.mirror.rest() && gpu->frees == 1 && e.mirror.rest() && gpu->frees == 2);
    CHECK(one->held() == 1 && one->memory->held() == 1 && !e.draw(1, 2) && gpu->imports == 5);
  }
  {
    Engine e; // a display's three buffers, then others: a surface nobody asks for any more goes, those in use stay
    for (uint32_t n = 0; n < 60; ++n) CHECK(!e.draw(1, 10 + n % 3));
    CHECK(gpu->imports == 5 && !gpu->frees);
    for (uint32_t n = 0; n < 40; ++n) CHECK(!e.draw(1, 20));
    CHECK(gpu->imports == 6 && gpu->frees == 3 && surfaces[10]->held() == 1 && surfaces[1]->held() == 2);
    for (uint32_t n = 0; n < 30; ++n) CHECK(!e.draw(1, 100 + n)); // more than there is room for
    CHECK(gpu->bos.size() <= 1 + A830Mirror::Imports && surfaces[1]->held() == 2 && surfaces[129]->held() == 2 && surfaces[100]->held() == 1);
  }
  {
    Engine e; // the line: eight, each with its words until it is over; an import in use is nobody else's
    runs = false;
    std::vector<MirrorJob> line;
    for (uint32_t i = 0; i < A830Mirror::Jobs; ++i) {
      CHECK(e.mirror.room());
      line.push_back(e.look(200 + i, 300 + i));
      CHECK(!e.mirror.send(line.back()));
    }
    CHECK(!e.mirror.room());
    MirrorJob more = e.look(1, 2);
    CHECK(e.mirror.send(more) == kIOReturnNoResources);
    e.over(more);
    std::set<uint32_t> targets;
    for (const Blit &b : gpu->jobs) targets.insert(b.regs.at(0x8c19) << 4 | b.regs.at(0x8c18) >> 28);
    CHECK(targets.size() == A830Mirror::Jobs);
    gpu->discarded = {2};
    gpu->complete(8);
    for (uint32_t i = 0; i < A830Mirror::Jobs; ++i) {
      CHECK(e.mirror.finish(line[i]) == (i == 1 ? kIOReturnIOError : kIOReturnSuccess)); // a reset threw the second one away
      e.over(line[i]);
      CHECK(e.mirror.room());
    }
    runs = true;
    CHECK(!e.draw(1, 2));
  }
  {
    Engine e; // longer than one wait: it asks again
    runs = false;
    MirrorJob j = e.look(1, 2);
    CHECK(!e.mirror.send(j));
    std::thread later([] {
      for (;;) {
        { std::lock_guard<std::mutex> held(gpu->lock); if (gpu->timeouts > 1) break; }
        std::this_thread::yield();
      }
      gpu->complete(1);
    });
    CHECK(!e.mirror.finish(j));
    later.join();
    e.over(j);
    runs = true;
  }
  {
    Engine e; // a refusal anywhere leaves nothing behind, and the next picture is drawn
    for (IOReturn *refuse : {&refuseImport, &refuseMap, &refuseSubmit}) {
      *refuse = kIOReturnNoMemory;
      CHECK(e.draw(1, 2) == kIOReturnNoMemory && e.mirror.room());
      *refuse = 0;
      CHECK(!e.draw(1, 2) && e.mirror.rest() && gpu->bos.size() == 1 && surfaces[1]->held() == 1 && surfaces[2]->held() == 1);
    }
    MirrorJob fill = e.look(1, 2, Fill);
    CHECK(!e.mirror.send(fill) && !e.mirror.finish(fill) && gpu->bos.size() == 2);
    e.over(fill);
    e.mirror.close();
    CHECK(e.draw(1, 2));
  }
  IOService provider;
  A830Mirror none;
  for (IOReturn *refuse : {&refuseOpen, &refuseImport, &refuseMap}) {
    *refuse = kIOReturnNoResources;
    CHECK(none.start(&provider, kernel_task) == kIOReturnNoResources && !none.ready() && !gpu);
    *refuse = 0;
  }
  none.close();
  none.stop();
}

// ---- the service -----------------------------------------------------------------------------------------------------------------------
static Task windowServer{true, "com.apple.WindowServer"};
static bool eventually(const std::function<bool()> &what)
{
  for (int i = 0; i < 20000; ++i) {
    if (what()) return true;
    std::this_thread::sleep_for(std::chrono::microseconds(100));
  }
  return false;
}
struct Service {
  IOService published;
  AppleM2ScalerCSCDriver *driver = new AppleM2ScalerCSCDriver;
  IOUserClient *client = nullptr;
  uint64_t copied = gMirror.copied, failed = gMirror.failed, refused = gMirror.refused;
  Service()
  {
    running = &windowServer;
    told.clear();
    portsReleased = 0;
    CHECK(driver->attach(&published) && driver->start(&published) && driver->registered);
    CHECK(!driver->newUserClient(&windowServer, nullptr, 0, nullptr, &client) && client);
    surface(1, rows(Bgra, 640, 360));
    surface(2, rows(Bgra, 320, 180));
  }
  void port() { CHECK(!client->registerNotificationPort(mach_port_t(1), 0, 0)); }
  ~Service()
  {
    if (client) close();
    driver->detach(&published);
    driver->release();
    forget();
    running = nullptr;
  }
  // The task ends: everything it had is gone, whatever was in line.
  void close()
  {
    CHECK(!client->clientClose() && client->terminated);
    client->detach(driver);
    client->release();
    client = nullptr;
    CHECK(eventually([] { return !threads && !gpu; }));
  }
  IOReturn ask(const MirrorRequest &q, uint32_t selector = 1)
  {
    IOExternalMethodArguments a{};
    a.structureInput = &q;
    a.structureInputSize = sizeof q;
    return client->externalMethod(selector, &a, nullptr, nullptr, nullptr);
  }
  uint64_t count(const char *key) { driver->serializeProperties(nullptr); return driver->properties.at(key); }
  bool done(uint64_t pictures) { return eventually([&] { return count("Copied") + count("Failed") == copied + failed + pictures; }); }
};
static bool heard(size_t n) { return eventually([=] { std::lock_guard<std::mutex> held(toldLock); return told.size() == n; }); }

static void service()
{
  {
    Service s; // who may open it, and what for
    IOUserClient *other = nullptr;
    Task program{false, "com.apple.WindowServer"}, system{true, "com.apple.Safari"};
    for (Task *t : {&program, &system}) {
      running = t;
      CHECK(s.driver->newUserClient(t, nullptr, 0, nullptr, &other) == kIOReturnNotPermitted && !other);
      CHECK(s.ask(request()) == kIOReturnUnsupported && s.client->registerNotificationPort(mach_port_t(1), 0, 0) == kIOReturnNotPermitted);
    }
    running = &windowServer;
    CHECK(s.driver->newUserClient(&program, nullptr, 0, nullptr, &other) == kIOReturnNotPermitted);
    CHECK(s.driver->newUserClient(&windowServer, nullptr, 1, nullptr, &other) == kIOReturnUnsupported);
    CHECK(s.driver->children == 1 && !s.driver->properties.count("IOSurfaceAcceleratorCapabilitiesDict"));
    CHECK(s.ask(request(), 0) == kIOReturnUnsupported && s.ask(request(), 10) == kIOReturnUnsupported);
    IOExternalMethodArguments a{};
    CHECK(s.client->externalMethod(1, nullptr, nullptr, nullptr, nullptr) == kIOReturnBadArgument && s.client->externalMethod(1, &a, nullptr, nullptr, nullptr) == kIOReturnBadArgument);
    CHECK(!gpu); // nothing was mirrored: no connection
  }
  {
    Service s; // a picture: in line before the request returns, its callback told once it is there
    CHECK(s.ask(request()) == kIOReturnUnsupported); // no port to tell
    s.port();
    runs = false;
    CHECK(!s.ask(request()) && gpu->jobs.size() == 1 && told.empty());
    auto silent = request();
    silent.callback = silent.context = silent.info = 0; // one of Core Animation's kinds has nobody to tell
    CHECK(!s.ask(silent) && gpu->jobs.size() == 2);
    gpu->complete(1);
    CHECK(heard(1) && told[0].context == 17 && told[0].info == 19 && !told[0].status && s.done(1));
    gpu->complete(2);
    CHECK(s.done(2) && told.size() == 1 && s.count("Copied") == s.copied + 2 && s.count("Refused") == s.refused + 1);
    runs = true;
  }
  {
    Service s; // what is refused says why once, leaves nothing behind, and the session goes on
    s.port();
    notes.clear();
    auto turned = request(Copy | bits(0));
    for (int i = 0; i < 5; ++i) CHECK(s.ask(turned) == kIOReturnUnsupported);
    CHECK(notes.size() == 1 && notes[0].find("refused for options") != std::string::npos);
    auto missing = request();
    missing.source = 99;
    CHECK(s.ask(missing) == kIOReturnUnsupported && notes.size() == 2 && surfaces[2]->held() == 1);
    refuseSubmit = kIOReturnBusy;
    CHECK(s.ask(request()) == kIOReturnUnsupported && notes.size() == 3);
    refuseSubmit = 0;
    runs = false;
    for (uint32_t i = 0; i < A830Mirror::Jobs; ++i) CHECK(!s.ask(request()));
    CHECK(s.ask(request()) == kIOReturnUnsupported && notes.back().find("in line") != std::string::npos);
    gpu->discarded = {1}; // a hang: one picture is lost, the others come
    gpu->complete(A830Mirror::Jobs);
    CHECK(s.done(A830Mirror::Jobs) && s.count("Failed") == s.failed + 1 && heard(A830Mirror::Jobs) && told[0].status == kIOReturnIOError && !told[1].status);
    runs = true;
    CHECK(s.count("Refused") == s.refused + 8 && !s.ask(request()) && s.done(A830Mirror::Jobs + 1));
  }
  refuseOpen = kIOReturnNotReady; // the GPU is away: refused, and drawn once it is back
  {
    Service s;
    s.port();
    CHECK(s.ask(request()) == kIOReturnUnsupported);
    refuseOpen = 0;
    CHECK(!s.ask(request()) && s.done(1));
  }
  {
    Service s; // shared events: drawn once they came, and the requests behind it keep their order
    s.port();
    events[5] = new Event;
    events[6] = new Event;
    auto waits = request();
    waits.events[0] = {5, 0, 10, 11};
    waits.events[1] = {6, 0, 20, 21};
    CHECK(!s.ask(waits) && !s.ask(request()));
    CHECK(gpu->jobs.empty());
    mirrorEventSignal(events[5], 10);
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    { std::lock_guard<std::mutex> held(gpu->lock); CHECK(gpu->jobs.empty()); }
    mirrorEventSignal(events[6], 20);
    CHECK(s.done(2) && events[5]->value == 11 && events[6]->value == 21);
    waits.events[0].port = 77;
    CHECK(s.ask(waits) == kIOReturnUnsupported && events[6]->held() == 1);
  }
  {
    Service s; // the surfaces are WindowServer's again a second after the last picture, not before
    s.port();
    CHECK(!s.ask(request()) && s.done(1));
    const unsigned before = deadlines;
    CHECK(eventually([&] { return deadlines > before + 2; }) && surfaces[1]->held() == 2);
    secondPasses = true;
    CHECK(eventually([] { return surfaces[1]->held() == 1 && surfaces[2]->held() == 1; }));
    secondPasses = false;
    CHECK(!s.ask(request()) && s.done(2) && surfaces[1]->held() == 2);
  }
  // WindowServer ends while the GPU has a picture, and while one waits for its events: nobody waits for ever, and a surface freed by all
  // others lives as long as the job that uses it.
  for (const bool waiting : {false, true}) {
    Service s;
    s.port();
    runs = false;
    events[5] = new Event;
    auto q = request();
    if (waiting) q.events[0] = {5, 0, 10, 11};
    CHECK(!s.ask(q) && !s.ask(request()));
    forget();
    s.close();
    CHECK(portsReleased == 1);
    runs = true;
  }
}

int main()
{
  requests();
  places();
  words();
  eventOrder();
  engine();
  service();
  CHECK(!OSObject::live && !threads);
  std::puts("PASS: mirror: requests, where a surface's pixels are, the 2D engine's words, surfaces and jobs in line, the service");
}
