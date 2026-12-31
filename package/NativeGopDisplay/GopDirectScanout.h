// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <string.h>
#include "GopCompose.h"
#include "SurfacePixels.h"
#include "../PianoDpu/DpuOverlayPlan.h"
#include "../PianoDpu/DpuSmmu.h"
#include "../PianoDpu/PianoDpuFlipClient.h"

namespace gopdirect {

namespace dpu = pianodpu::overlay;
using dpu::Rect;
using pianodpu::kPanelHeight;
using pianodpu::kPanelWidth;
static_assert(SurfacePanelWidth == kPanelWidth && SurfacePanelHeight == kPanelHeight && SurfaceLosslessBgra == gopcompose::kFormatBGRALossless);
constexpr unsigned kSlots = gopcompose::kLayers, kNoSlot = kSlots;
constexpr uint32_t kSingleLayerDetach = 0x1000;  // CA detach flags, before IOMFB flag translation

struct SurfaceKey {
  uint64_t id = 0;
  uint32_t seed = 0;
};

enum class Content { unknown, composed, detached, cursor };
enum class Blend { unknown, opaque, premultiplied };
enum class Layout { unknown, linear, tiled, compressed };
enum class Color { unknown, matchingSdr, hdr };
enum class Fence { missing, pending, retired };
enum class CacheMode { unknown, writeCombined, writeBack };

// The caller supplies proofs for this allocation and seed after the producer fence retires.
struct Visibility {
  CacheMode mode = CacheMode::unknown;
  bool pagesVerified = false;
  bool cleanEpoch = false;
  bool barrierComplete = false;
  bool cleanedAfterFence = false;

  constexpr bool ready() const
  {
    if (!pagesVerified) return false;
    if (mode == CacheMode::writeCombined) return cleanEpoch && barrierComplete;
    return mode == CacheMode::writeBack && cleanedAfterFence;
  }
};

struct Surface {
  SurfaceKey key;
  uint32_t fourcc = 0, planes = 0, bytesPerElement = 0;
  uint32_t width = 0, height = 0;  // plane 0 extent
  uint64_t offset = 0, rowBytes = 0, allocation = 0;
  Layout layout = Layout::unknown;
  Fence fence = Fence::missing;
  Visibility visibility;
  uint64_t offset1 = 0, rowBytes1 = 0;  // plane 1 (the interleaved CbCr of a two-plane YUV): offset from the allocation start, pitch
  SurfacePixels ubwc{};  // Layout::compressed: flags and tiles as Direct drew them. offset and rowBytes are then the tiles'.
};

// Both the CPU and the VIG base fetch read little-endian B, G, R, A bytes.
// Packed 10-bit and float RGB require their own fetch and colour handling.
constexpr uint32_t bgraReadFormat(const Surface &s)
{
  const bool bgra = s.fourcc == gopcompose::kFormatBGRA && s.planes <= 1;
  const bool bga = s.fourcc == gopcompose::kFormatBGRALossless && s.planes == 1;
  return s.layout == Layout::linear && s.bytesPerElement == 4 && (bgra || bga) ? gopcompose::kFormatBGRA : 0;
}

constexpr uint32_t bgraFetchFormat(const Surface &s, bool losslessEnabled = true)
{
  if (!losslessEnabled && s.fourcc == gopcompose::kFormatBGRALossless) return 0;
  if (s.layout == Layout::compressed && s.ubwc.compressed()) return s.fourcc;   // the decoder's format, never a row format
  return bgraReadFormat(s);
}

inline void fillRgbFlip(PianoDpuFlipRequest &r, const Surface &s, uint32_t fetchFormat)
{
  r.offset = s.offset;
  r.rowBytes = s.rowBytes;
  r.width = s.width;
  r.height = s.height;
  r.format = fetchFormat;
  r.planes = s.ubwc.compressed() ? 2 : s.planes;   // flags and tiles
}

// The compressed plane of the surface itself, for the DPU's decoder. No modifier: the frame is rows.
inline pianodpu::flip::UbwcFrame compressedPlane(const Surface &s, uint32_t seed)
{
  if (!s.ubwc.compressed()) return {};
  return {s.ubwc.flagsOffset, s.ubwc.flagsBytesPerRow, pianodpu::flip::kQcomCompressed, s.ubwc.flagsBytes, s.ubwc.bytes, seed};
}

struct Layer {
  Surface surface;
  Rect src, dst;
  Content content = Content::unknown;
  Blend blend = Blend::unknown;
  Color color = Color::unknown;
  uint32_t detachFlags = 0;
  bool identityTransform = false;
  bool zKnown = false;
  int32_t z = 0;
};

struct Layers {
  Layer slot[kSlots] = {};
};
struct Swap {
  uint32_t changed = 0;
  Layers layers;  // a changed slot with id 0 clears it; all other changed slots replace their prior metadata
};
struct Policy {
  bool enabled = false;
  unsigned maxNumLayers = 1;
};

enum class Reason {
  none, disabled, layerCount, roles, zOrder, detachPolicy, geometry, color, format, bounds,
  missingFence, pendingFence, visibility, hardware, inFlight, serialExhausted,
  cursor, slotMove, seedChanged, lease, count
};
enum class Route { hold, composed, single, dual };

struct Presentation {
  Route route = Route::hold;
  unsigned baseSlot = kNoSlot, overlaySlot = kNoSlot;
  // Captured layout, identity and producer metadata for the presented surfaces.
  Surface base, overlay;
  dpu::Plan hardware;
};
struct Admission {
  Reason reason = Reason::none;
  Presentation frame;
};

constexpr dpu::Geometry geometry(const Layer &l)
{
  return {l.src, l.dst, l.surface.width, l.surface.height};
}
constexpr bool fullPanel(Rect r)
{
  return r.x == 0 && r.y == 0 && r.w == int32_t(kPanelWidth) && r.h == int32_t(kPanelHeight);
}

// A desktop of another size than the panel, all of it shown on all of it. Whether the DPU's scaler takes the size at the panel's rate
// is PianoDpu's answer (requestScale); the copy path stretches what it does not take (GopScale.h).
constexpr dpu::BaseSize scaledBase(Rect src, Rect dst, uint64_t width, uint64_t height)
{
  if (!fullPanel(dst) || src.x || src.y || src.w <= 0 || src.h <= 0 ||
      uint64_t(src.w) != width || uint64_t(src.h) != height)
    return {};
  if (width == kPanelWidth && height == kPanelHeight) return {};
  return {uint32_t(width), uint32_t(height)};
}
constexpr bool baseRole(const Layer &l)
{
  return (l.content == Content::composed || l.content == Content::detached) &&
         l.blend == Blend::opaque && fullPanel(l.dst);
}
constexpr bool overlayRole(const Layer &l)
{
  return l.blend == Blend::premultiplied &&
         (l.content == Content::cursor || l.content == Content::detached || l.content == Content::composed);
}

// Two-plane 4:2:0 video: 420v (video range) is the only fourcc with a CSC table (scaler::cscTable, BT.709/601 limited). 420f (full
// range) is recognised so it is refused as a format, never mistaken for something else. Reachable only with allowYuv: the live
// image publishes IOMFBYUVSupportKey=false, so CA never detaches one.
constexpr uint32_t kFormat420v = '420v', kFormat420f = '420f';
constexpr bool yuvFourcc(uint32_t fourcc) { return fourcc == kFormat420v || fourcc == kFormat420f; }
constexpr bool yuvHasCsc(uint32_t fourcc) { return fourcc == kFormat420v; }

constexpr Reason validateYuvPixels(const Layer &l, bool base)
{
  const Surface &s = l.surface;
  // A base only: the whole luma plane, taken to the whole panel by the VIG pair's scaler (every coordinate even, validYuvSize).
  if (!base) return Reason::format;  // increment 1: a YUV surface is only the fullscreen base, never an overlay on a DMA pair
  if (!l.identityTransform || !fullPanel(l.dst) || l.src.x || l.src.y || uint64_t(l.src.w) != s.width ||
      uint64_t(l.src.h) != s.height || !dpu::validYuvSize({s.width, s.height}))
    return Reason::geometry;
  if (l.color != Color::matchingSdr) return Reason::color;
  if (!yuvHasCsc(s.fourcc) || s.planes != 2 || s.layout != Layout::linear || s.bytesPerElement != 1) return Reason::format;

  // Same 64-byte pitch/offset policy and guarded 32 MiB window as the BGRA flip, applied to each plane. Plane 1 (CbCr pairs, half
  // height) starts after plane 0 ends.
  constexpr uint64_t guardGranule = 4096;
  constexpr uint64_t window = pianodpu::smmu::kSlotBytes - pianodpu::smmu::kGuardPages * guardGranule;
  if (s.rowBytes < s.width || s.rowBytes > 0xffff || s.rowBytes % 64 || s.offset % 64 ||
      s.rowBytes1 < s.width || s.rowBytes1 > 0xffff || s.rowBytes1 % 64 || s.offset1 % 64 ||
      s.offset >= s.allocation || s.allocation > window || s.offset >= window - guardGranule)
    return Reason::bounds;
  const uint64_t luma = uint64_t(s.height - 1) * s.rowBytes + s.width;
  const uint64_t chroma = uint64_t(s.height / 2 - 1) * s.rowBytes1 + s.width;
  if (luma > s.allocation - s.offset || s.offset1 < s.offset + luma || s.offset1 >= s.allocation ||
      chroma > s.allocation - s.offset1 || s.offset1 + chroma > window - guardGranule)
    return Reason::bounds;

  if (s.fence == Fence::missing) return Reason::missingFence;
  if (s.fence != Fence::retired) return Reason::pendingFence;
  return Reason::none;
}

constexpr Reason validatePixels(const Layer &l, bool base, bool allowYuv = false)
{
  if (allowYuv && yuvFourcc(l.surface.fourcc)) return validateYuvPixels(l, base);
  const Surface &s = l.surface;
  // The base is a whole desktop on the whole panel: one to one, or of a size the pipes' scaler takes there.
  const auto size = scaledBase(l.src, l.dst, s.width, s.height);
  const bool scaled = base && size.scaled() && dpu::validBaseSize(size);
  if (!l.identityTransform || (!scaled && (!dpu::valid(geometry(l)) ||
      (base && (!fullPanel(l.src) || s.width != kPanelWidth || s.height != kPanelHeight)))))
    return Reason::geometry;
  if (l.color != Color::matchingSdr) return Reason::color;
  if (!bgraFetchFormat(s) || (scaled && s.ubwc.compressed())) return Reason::format;   // the scaler reads rows (PianoDpu's plan)

  // Same 64-byte pitch/offset policy and guarded window as the current flip: 32 MiB, PianoDpu's wide view for a scaled desktop.
  constexpr uint64_t guardGranule = 4096;
  const uint64_t window = (scaled ? pianodpu::smmu::kWideBytes : pianodpu::smmu::kSlotBytes) - pianodpu::smmu::kGuardPages * guardGranule;
  const uint64_t rowPixels = uint64_t(s.width) * 4;
  if (s.ubwc.compressed()) {
    if (!base) return Reason::format;   // only the VIG pair decodes
    if (s.allocation > window || s.ubwc.offset + s.ubwc.bytes > s.allocation) return Reason::bounds;
  } else if (s.rowBytes < rowPixels || s.rowBytes > 0xffff || s.rowBytes % 64 || s.offset % 64 ||
      s.offset >= s.allocation || s.allocation > window || s.offset >= window - guardGranule)
    return Reason::bounds;
  const uint64_t bytes = s.ubwc.compressed() ? s.ubwc.bytes : uint64_t(s.height - 1) * s.rowBytes + rowPixels;
  if (bytes > s.allocation - s.offset || bytes > window - guardGranule - s.offset) return Reason::bounds;

  if (s.fence == Fence::missing) return Reason::missingFence;
  if (s.fence != Fence::retired) return Reason::pendingFence;
  return Reason::none;
}

constexpr Reason validate(const Layer &l, bool base, bool allowYuv = false)
{
  const Reason why = validatePixels(l, base, allowYuv);
  if (why != Reason::none) return why;
  return l.surface.visibility.ready() ? Reason::none : Reason::visibility;
}

// The detached fullscreen video (piano-dpu-yuv, docs/drivers/dpu.md "YUV base plane, increment 2"). The display reads the IOSurface's plane
// facts into a VideoSurface; videoLayer is the layer validatePixels(l, true, true) admits, fillVideoRequest the PianoDpu request for it.
// The decoder's frames carry no GPU fence: ready (the family's ready bit for the slot) stands for the producer's completion.
struct VideoSurface {
  uint32_t fourcc = 0, planes = 0, width = 0, height = 0, bytesPerElement = 0;   // plane 0's extent and element size
  uint64_t offset = 0, rowBytes = 0, offset1 = 0, rowBytes1 = 0, allocation = 0;
  bool linear = false, ready = false;
};
constexpr Layer videoLayer(const VideoSurface &v, uint64_t id, uint32_t seed)
{
  Layer l;
  l.surface.key = {id, seed};
  l.surface.fourcc = v.fourcc;
  l.surface.planes = v.planes;
  l.surface.bytesPerElement = v.bytesPerElement;
  l.surface.width = v.width;
  l.surface.height = v.height;
  l.surface.offset = v.offset;
  l.surface.rowBytes = v.rowBytes;
  l.surface.offset1 = v.offset1;
  l.surface.rowBytes1 = v.rowBytes1;
  l.surface.allocation = v.allocation;
  l.surface.layout = v.linear ? Layout::linear : Layout::unknown;
  l.surface.fence = v.ready ? Fence::retired : Fence::pending;
  l.src = {0, 0, int32_t(v.width), int32_t(v.height)};
  l.dst = {0, 0, int32_t(kPanelWidth), int32_t(kPanelHeight)};
  l.content = Content::detached;
  l.blend = Blend::opaque;
  l.color = Color::matchingSdr;
  l.identityTransform = true;
  return l;
}
// 0 BT.709 limited, 1 BT.601 limited (scaler::Matrix). IOSurface colour attachments are not read: HD sizes are 709, the rest 601.
constexpr uint32_t videoMatrix(uint32_t width, uint32_t height) { return width >= 1280 || height >= 720 ? 0 : 1; }
inline void fillVideoRequest(PianoDpuVideoRequest &r, const Layer &l)
{
  r = {};
  const Surface &s = l.surface;
  r.flip.size = sizeof r;
  r.flip.version = kPianoDpuVideoVersion;
  r.flip.offset = s.offset;
  r.flip.rowBytes = s.rowBytes;
  r.flip.width = s.width;
  r.flip.height = s.height;
  r.flip.format = s.fourcc;
  r.flip.planes = s.planes;
  r.offset1 = s.offset1;
  r.rowBytes1 = s.rowBytes1;
  r.matrix = videoMatrix(s.width, s.height);
  r.producerComplete = s.fence == Fence::retired;
}

// BufferTileMode says whether tiling is active. BufferTileFormat describes
// the scheme for tiled access. A zero-plane allocation has no plane record.
constexpr Layout storageLayout(bool tiled, uint32_t compression)
{
  if (tiled) return Layout::tiled;
  return compression ? Layout::compressed : Layout::linear;
}

// Tiles need the desktop switch, the Direct plugin's marker (old pre-UBWC userland drew rows into CA's lossless-tagged
// surface; its metadata is identical) and a write-combined allocation (IOSurface cache mode 0x400).
constexpr uint32_t kSurfaceWriteCombinedCacheMode = 0x400;
constexpr bool ubwcTiles(bool desktopTiles, uint32_t cacheMode, bool initialized)
{
  return desktopTiles && cacheMode == kSurfaceWriteCombinedCacheMode && initialized;
}

// An '&BGA' surface advertises Apple's lossless compression. What Direct drew there is surfacePixels' answer, which both ends
// evaluate: UBWC in the panel's own frames, else BGRA rows in plane 0 (any aux data lies beyond the visible pixels).
constexpr void placeLossless(Surface &s, uint32_t compressionType, uint64_t surfaceBytes, bool tiles)
{
  if (s.layout != Layout::compressed) return;
  s.ubwc = surfacePixels({s.fourcc, s.planes, compressionType, s.offset, s.width, s.height, s.bytesPerElement, surfaceBytes}, tiles);
  if (!s.ubwc.compressed()) return;
  s.offset = s.ubwc.offset;
  s.rowBytes = s.ubwc.bytesPerRow;
}
constexpr Layout packedRgbLayout(Layout layout, const Surface &s)
{
  if (s.ubwc.compressed()) return Layout::compressed;
  if (layout == Layout::compressed && s.fourcc == gopcompose::kFormatBGRALossless && s.planes == 1 &&
      s.bytesPerElement == 4 && s.width &&
      gopcompose::surfaceRowsFit(s.allocation, s.offset, s.rowBytes, uint64_t(s.width) * 4, s.height))
    return Layout::linear;
  return layout;
}

constexpr bool supportedShadow(uint32_t active, bool hasCursor)
{
  return !(active & ~3u) && (!active || (active & 1u)) && (!(active & 2u) || hasCursor);
}

// The bands have joined. Transfer only their completed rectangles, and
// only if the producer and backing are still current.
template <class Current>
bool publishShadow(const gopcompose::Plan &plan, uint8_t *shadow, const uint8_t *staged, size_t stride, Current current)
{
  if (!current()) return false;
  for (unsigned i = 0; i < plan.count; ++i) {
    const auto &r = plan.rect[i];
    size_t offset = size_t(r.y) * stride + size_t(r.x) * 4;
    for (int32_t y = r.y; y < r.bottom(); ++y, offset += stride)
      memcpy(shadow + offset, staged + offset, size_t(r.w) * 4);
  }
  return true;
}

enum class ShadowResult { complete, unsupported, aborted };

// Used by the copy worker before it can finish a swap. An abort is retried
// with the same job and swap serial. A refused revision can keep the prior
// shadow image once its handoff has retired the live lease.
template <class Compose, class Restore, class Commit>
bool settleShadow(Compose compose, Restore restore, Commit commit)
{
  const auto result = compose();
  if (result == ShadowResult::aborted || !restore()) return false;
  if (result == ShadowResult::complete) commit();
  return true;
}

// The live compositor can prove this handoff independently of
// the CA detach contract. DPU proves backing and cache visibility after wiring.
constexpr Reason compositorHandoff(bool enabled, uint32_t active, uint32_t changed, const Layer &base,
                                   bool losslessEnabled = true, bool hardwareCursor = false)
{
  if (!enabled) return Reason::disabled;
  if ((active & ~3u) || (active && !(active & 1u))) return Reason::slotMove;
  if ((active & 2u) && !hardwareCursor) return Reason::cursor;
  if (!dpu::singleBaseSwap(active, changed, hardwareCursor)) return Reason::roles;
  if (!losslessEnabled && base.surface.fourcc == gopcompose::kFormatBGRALossless) return Reason::format;
  return validatePixels(base, true);
}

struct LeaseOutcome {
  Reason refusal;
  uint32_t result = kPianoDpuFlipOff;
  bool needsShadow() const { return result == kPianoDpuFlipShown || result == kPianoDpuFlipIndeterminate; }
};

template <class Acquire, class Present>
LeaseOutcome leasedHandoff(uint32_t active, uint32_t changed, const Layer &layer, Acquire acquire, Present present,
                           bool losslessEnabled = true, bool hardwareCursor = false)
{
  if (!acquire()) return {Reason::lease};
  const auto reason = compositorHandoff(true, active, changed, layer, losslessEnabled, hardwareCursor);
  if (reason != Reason::none) return {reason};
  const uint32_t result = present();
  return {result == kPianoDpuFlipCursorRefused ? Reason::cursor : Reason::none, result};
}

constexpr Admission admit(const Layers &layers, Policy policy, dpu::Topology path, uint32_t freeFetch = 0)
{
  if (!policy.enabled) return {Reason::disabled, {}};
  if (policy.maxNumLayers != 1 && policy.maxNumLayers != 2) return {Reason::layerCount, {}};

  unsigned count = 0, base = kNoSlot, top = kNoSlot;
  for (unsigned i = 0; i < kSlots; ++i) {
    const Layer &l = layers.slot[i];
    if (!l.surface.key.id) continue;
    ++count;
    if (baseRole(l)) base = i;
    if (overlayRole(l)) top = i;
  }
  if (count == 0 || count > policy.maxNumLayers) return {Reason::layerCount, {}};
  if (base == kNoSlot || (count == 2 && top == kNoSlot)) return {Reason::roles, {}};

  const Layer &bottom = layers.slot[base];
  if (count == 1 && (bottom.content != Content::detached ||
                    (policy.maxNumLayers == 1 && !(bottom.detachFlags & kSingleLayerDetach))))
    return {Reason::detachPolicy, {}};
  if (const Reason why = validate(bottom, true); why != Reason::none) return {why, {}};

  Presentation out;
  out.route = Route::single;
  out.baseSlot = base;
  out.base = bottom.surface;
  out.base.fourcc = bgraFetchFormat(bottom.surface);
  if (count == 2) {
    const Layer &upper = layers.slot[top];
    if (!bottom.zKnown || !upper.zKnown || bottom.z >= upper.z) return {Reason::zOrder, {}};
    if (bottom.content != Content::detached && upper.content != Content::detached) return {Reason::detachPolicy, {}};
    if (upper.surface.key.id == bottom.surface.key.id) return {Reason::roles, {}};
    if (const Reason why = validate(upper, false); why != Reason::none) return {why, {}};
    const dpu::Geometry g = geometry(upper);
    out.hardware = dpu::makePlan(path, freeFetch, &g);
    out.route = Route::dual;
    out.overlaySlot = top;
    out.overlay = upper.surface;
    out.overlay.fourcc = gopcompose::kFormatBGRA;
  } else {
    out.hardware = dpu::makePlan(path);
  }
  if (!out.hardware.ok) return {Reason::hardware, {}};
  return {Reason::none, out};
}

struct ComposedFrame {
  // A ready, complete image of this revision, including layers that direct admission refused.
  uint64_t revision = 0;
  SurfaceKey key;
};
struct Decision {
  Reason reason = Reason::none;
  uint64_t transaction = 0;  // zero means keep displaying the last confirmed frame
  uint64_t revision = 0;
  Presentation frame;
  dpu::Transition hardware;
};
enum class Latch { confirmed, restored, unknown };

// The caller serializes calls, retains shown/pending scanout backing, and owns the initial visible target.
// A new swap may replace requested state while the current transaction awaits a latch.
class State {
  Layers requested_;
  Presentation shown_;
  Decision pending_;
  uint64_t revision_ = 0, serial_ = 0;

public:
  const Layers &requested() const { return requested_; }
  const Presentation &shown() const { return shown_; }
  uint64_t revision() const { return revision_; }

  bool update(const Swap &swap)
  {
    if (swap.changed >> kSlots) return false;
    if (!swap.changed) return true;
    if (revision_ == UINT64_MAX) return false;
    for (unsigned i = 0; i < kSlots; ++i) {
      if (!(swap.changed & (1u << i))) continue;
      const Layer &l = swap.layers.slot[i];
      requested_.slot[i] = l.surface.key.id ? l : Layer{};
    }
    ++revision_;
    return true;
  }

  Decision prepare(Policy policy, dpu::Topology path, uint32_t freeFetch = 0, ComposedFrame composed = {})
  {
    if (pending_.transaction) return {Reason::inFlight, 0, revision_, {}, {}};
    if (serial_ == UINT64_MAX) return {Reason::serialExhausted, 0, revision_, {}, {}};
    Admission a = admit(requested_, policy, path, freeFetch);
    if (shown_.hardware.ok && a.frame.hardware.ok && shown_.hardware.baseStage != a.frame.hardware.baseStage)
      a = {Reason::hardware, {}};
    if (a.reason != Reason::none) {
      if (!composed.key.id || composed.revision != revision_) return {a.reason, 0, revision_, {}, {}};
      a.frame.route = Route::composed;
      a.frame.base.key = composed.key;
      if (shown_.hardware.ok) a.frame.hardware = dpu::makePlan({true, shown_.hardware.baseStage});
    }
    pending_ = {a.reason, ++serial_, revision_, a.frame, dpu::transition(shown_.hardware, a.frame.hardware)};
    return pending_;
  }

  bool complete(uint64_t transaction, Latch latch)
  {
    if (!transaction || transaction != pending_.transaction) return false;
    if (latch == Latch::confirmed) shown_ = pending_.frame;
    else if (latch != Latch::restored) return false;
    pending_ = {};
    return true;
  }
};

}  // namespace gopdirect
