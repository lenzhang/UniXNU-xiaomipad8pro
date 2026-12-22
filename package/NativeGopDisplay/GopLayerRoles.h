// GopLayerRoles.h: IOMFB swap slots -> composition roles (layer 0 the desktop, layer 1 the cursor). Portable (tests/gop_host.cpp).
//
// QuartzCore 27.3 (CA::WindowServer::AppleDisplay::update_display_limits) reads IOMFBNumLayers.MaxNumLayers only as "> 1": it is
// the display's supports-detaching bit (reset_supports_detaching, Display+0x428 bit 9), and IOMFBDisplay::set_cursor_surface /
// finish_update hand the cursor to the swap as its own layer only with that bit. So a cursor plane needs MaxNumLayers=2, and
// with it CA may also detach other layers: 20261117-flash2242 swap 1952 cleared slot 0, put the fullscreen '&BGA' desktop on
// slot 1 and '420v' video on slot 2, and the fixed slot mapping showed black. This resolver keeps the roles fixed whatever slot
// CA picks: a panel-sized RGB surface is the desktop and a DMA4-sized BGRA glyph can move between slots.
// Slot 1 also carries software-sized BGRA cursors, which must reach composition when DMA4 refuses them.
// slots 2 and 3 pass through as well so their surfaces stay referenced. Detached YUV is refused by the published capability
// contract (NativeGopDisplay.cpp), not silently treated as one of these roles.
#pragma once
#include <stdint.h>
#include "GopCompose.h"

namespace gopcompose {

// video: a panel-fullscreen two-plane '420v' detached into one of the pass-through slots (2, 3), only with piano-dpu-yuv=1.
enum class SlotKind : uint8_t { none = 0, base = 1, cursor = 2, other = 3, video = 4 };

// A panel-sized RGB surface takes the desktop role in any slot. BGRA
// glyphs can also arrive in another slot at the hardware cursor size.
inline SlotKind slotKind(unsigned slot, uint32_t format, uint64_t width, uint64_t height, uint64_t panelWidth, uint64_t panelHeight)
{
  const bool rgb = baseFormat(format) || format == kFormatBGRALossless;
  if (rgb && width == panelWidth && height == panelHeight) return SlotKind::base;
  if (format == kFormatBGRA && width && height &&
      ((width <= 128 && height <= 128) || (slot == 1 && width <= 16384 && height <= 16384)))
    return SlotKind::cursor;
  return SlotKind::other;
}

// The detached two-plane video (docs/drivers/dpu.md, "YUV base plane, increment 2"). Only piano-dpu-yuv=1 gives it a role; with the
// switch at 0 slotKind is the function above, byte for byte, and the capability keys are the ones the image always published.
// 420v (video range) is the only fourcc the DPU's CSC table covers; 420f is classified `other` and the caller counts it.
constexpr uint32_t kFormat420v = '420v', kFormat420f = '420f';
constexpr unsigned kFirstPassThroughSlot = 2;   // slots 0 and 1 are the desktop and the cursor: CA put the video on slot 2 (swap 1952)

// The destination rectangle covers the whole panel (the fullscreen case: the VIG pair scales the source to it).
constexpr bool coversPanel(const Rect &dst, uint64_t panelWidth, uint64_t panelHeight)
{
  return dst.x == 0 && dst.y == 0 && uint64_t(dst.w) == panelWidth && uint64_t(dst.h) == panelHeight;
}

// slotKind with the video role. `yuv`: the live switch. A 420v in a pass-through slot whose destination is the whole panel is the
// video; any other 420v (windowed, in slot 0/1) stays `other` and videoUnshowable() says so, so it is never dropped without a trace.
inline SlotKind slotKind(unsigned slot, uint32_t format, uint64_t width, uint64_t height, uint64_t panelWidth, uint64_t panelHeight,
                         bool yuv, const Rect &destination)
{
  const SlotKind kind = slotKind(slot, format, width, height, panelWidth, panelHeight);
  if (yuv && kind == SlotKind::other && format == kFormat420v && slot >= kFirstPassThroughSlot &&
      coversPanel(destination, panelWidth, panelHeight))
    return SlotKind::video;
  return kind;
}

// A detached YUV surface the driver cannot show: it came in as `other` although it is a 420v/420f (windowed, 420f, or in slot 0/1).
constexpr bool videoUnshowable(SlotKind kind, uint32_t format)
{
  return kind == SlotKind::other && (format == kFormat420v || format == kFormat420f);
}

// The capability keys NativeGopDisplay publishes (IOMFBYUVSupportKey, IOMFBYUV420UnSupported, IOMFBYUVPackedUnSupported). Switch off:
// the values the image has always published. Switch on: CA may detach a 420v (packed stays unsupported).
struct YuvCapability {
  bool support, unsupported420, unsupportedPacked;
  constexpr bool operator==(const YuvCapability &) const = default;
};
constexpr YuvCapability yuvCapability(bool on)
{
  return on ? YuvCapability{true, false, true} : YuvCapability{false, true, true};
}

// The switch (boot-arg piano-dpu-yuv, machdep.piano_dpu_yuv) and what the driver does when CA detaches a 420v it cannot show.
// QuartzCore 27.3 AppleDisplay::update_display_limits() runs only once in AppleDisplay::AppleDisplay (never re-reading IORegistry on
// runtime setProperty()), and without YUVLayer_* scaling limits detaches every 1:1 unscaled windowed '420v' movie while punching
// (0, 0, 0, 0) into '&BGA'. Default boot therefore keeps piano-dpu-yuv=0 ({false, true, true}) until two-plane windowed 420v underlay
// exists; under explicit piano-dpu-yuv=1 opt-in, YuvState still withdraws the IORegistry keys on the first unshowable 420v.
// The slot role stays on while the switch is on, so a fullscreen video already in flight keeps showing.
class YuvState {
  bool live_ = false, withdrawn_ = false;
  uint32_t withdrawals_ = 0, unshowable_ = 0;

public:
  explicit constexpr YuvState(bool boot = false) : live_(boot) {}
  constexpr bool live() const { return live_; }
  constexpr bool withdrawn() const { return withdrawn_; }
  constexpr uint32_t withdrawals() const { return withdrawals_; }
  constexpr uint32_t unshowable() const { return unshowable_; }
  constexpr YuvCapability capability() const { return yuvCapability(live_ && !withdrawn_); }
  // A detached 420v that cannot be shown. True when the keys must be republished (the first one while the capability is on).
  constexpr bool noteUnshowable()
  {
    ++unshowable_;
    if (!live_ || withdrawn_) return false;
    withdrawn_ = true;
    ++withdrawals_;
    return true;
  }
  // The sysctl: a new decision. True when the published keys change.
  constexpr bool set(bool on)
  {
    const YuvCapability before = capability();
    live_ = on;
    withdrawn_ = false;
    return !(before == capability());
  }
};

inline unsigned cursorKindSlot(const SlotKind kinds[kLayers])
{
  unsigned pick = kLayers;
  for (unsigned i = 0; i < kLayers; ++i)
    if (kinds[i] == SlotKind::cursor) pick = i;   // CA's later slot is the upper glyph when more than one is present
  return pick;
}

// The family's per-slot ready bits in role form: layer 0's bit is the desktop's slot's, layer 1's the cursor slot's.
inline uint32_t roleReadySlots(uint32_t ready, unsigned baseSlot, unsigned cursorSlot = 1)
{
  return (baseSlot < kLayers ? (ready >> baseSlot & 1u) : 0u) |
         (cursorSlot < kLayers ? ((ready >> cursorSlot & 1u) << 1) : 0u);
}

// The direct-scanout slot state transition used by program_hardware_gated. Keeping it here lets the host test drive the same
// active/ready state as production instead of reimplementing the loop with a different mask rule.
inline uint8_t trackDirectSlots(const SwapLayers &view, uint32_t ready, bool roleMapped, uint8_t &active, uint8_t &readyActive)
{
  const uint8_t changes = uint8_t(view.mask & (roleMapped ? 3u : 0xffu));
  if (roleMapped) {
    active &= 3u;
    readyActive &= 3u;
  }
  active &= ~changes;
  readyActive = uint8_t((readyActive & ~changes) | (ready & changes));
  const unsigned count = roleMapped ? 2 : kLayers;
  for (unsigned i = 0; i < count; ++i)
    if (view.surface[i]) active |= 1u << i;
  return changes;
}

struct LayerRoles {
  static constexpr unsigned kNoSlot = kLayers;
  static constexpr uint8_t kReady = 0x80;   // per-slot fence readiness rides above the two-bit SlotKind, keeping this object 5 bytes
  SlotKind kind[kLayers] = {};     // low bits: what CA has on each slot (none: empty); kReady: its producer has retired
                                   // No surface pointers: the class is size-capped and only swap/pipeline surfaces are handed on
  uint8_t baseSlot = 0;            // the slot the composed desktop came from last (out.mask & 1 with baseSlot != 0: promoted)

  SlotKind role(unsigned slot) const { return SlotKind(uint8_t(kind[slot]) & ~kReady); }
  unsigned videoSlot() const   // the pass-through slot holding the fullscreen video (the surface keeps its raw index in role form)
  {
    unsigned pick = kNoSlot;
    for (unsigned i = kFirstPassThroughSlot; i < kLayers; ++i)
      if (role(i) == SlotKind::video) pick = i;
    return pick;
  }
  unsigned cursorSlot() const
  {
    unsigned pick = kNoSlot;
    for (unsigned i = 0; i < kLayers; ++i)
      if (role(i) == SlotKind::cursor) pick = i;
    return pick;
  }

  // The one changed slot keeps its existing role and references. ResolveInto
  // also writes the pass-through slot (or the pending low-slot desktop).
  bool keepsCursorImage(uint32_t mask, unsigned slot, const void *glyph, const LayerState &layers) const
  {
    if (slot == kNoSlot || mask != (1u << slot) || !glyph || glyph != layers.surface[1])
      return false;
    return slot >= kFirstPassThroughSlot ? glyph == layers.surface[slot] :
           role(kFirstPassThroughSlot) != SlotKind::none || !layers.surface[kFirstPassThroughSlot];
  }
  uint32_t readyRoles() const
  {
    uint32_t ready = 0;
    for (unsigned i = 0; i < kLayers; ++i)
      if (uint8_t(kind[i]) & kReady) ready |= 1u << i;
    return roleReadySlots(ready, baseSlot, cursorSlot());
  }

  // `in`: the swap as the family hands it (changed slots in mask). `kinds`: slotKind of each changed slot's surface.
  // `retained`: the pipeline's current surfaces; role 2 also retains a low-slot desktop that is pending behind the active one.
  // `ready`: the family's per-slot ready bits. Unchanged slots keep their state; a newly ready bit also applies to a pending slot.
  // Returns the swap in role form for Pipeline::swapJob.
  void resolveInto(SwapLayers &out, const SwapLayers &in, const SlotKind kinds[kLayers], const LayerState *retained, uint32_t ready)
  {
    const unsigned previousCursor = cursorSlot();
    for (unsigned i = 0; i < kLayers; ++i) {
      if (in.mask >> i & 1)
        kind[i] = in.surface[i] ? kinds[i] : SlotKind::none;
      if ((ready >> i & 1) && role(i) != SlotKind::none) kind[i] = SlotKind(uint8_t(kind[i]) | kReady);
    }
    out = {};
    out.x1 = in.x1;
    out.y1 = in.y1;
    unsigned pick = kNoSlot;
    if (baseSlot < kLayers && role(baseSlot) == SlotKind::base)
      pick = baseSlot;   // a second desktop stays pending until the current base's slot clears
    else
      for (unsigned i = 0; i < kLayers && pick == kNoSlot; ++i)
        if (role(i) == SlotKind::base) pick = i;
    if (pick != kNoSlot) {
      const bool moved = pick != baseSlot;
      const void *surface = nullptr;
      if (in.mask >> pick & 1)
        surface = in.surface[pick];
      else if (moved && retained)
        surface = pick < 2 ? retained->surface[2] : retained->surface[pick];
      if (surface && (moved || (in.mask >> pick & 1))) {
        out.mask |= 1;
        out.surface[0] = surface;
        if (pick == 0 && (in.mask & 1)) {
          out.dirty = in.dirty;
          out.scaledWidth = in.scaledWidth;
          out.scaledHeight = in.scaledHeight;
        }   // else: a promoted/pending frame has no slot-0 damage or scaler geometry: compose it whole
      }
      baseSlot = uint8_t(pick);
    } else if (in.mask >> baseSlot & 1) {   // the desktop's slot was cleared and no other slot holds one: layer 0 off
      out.mask |= 1;
      baseSlot = 0;
    }
    const unsigned cursor = cursorSlot();
    if (cursor != previousCursor || (cursor != kNoSlot && (in.mask >> cursor & 1))) {
      out.mask |= 2;
      if (cursor != kNoSlot) {
        out.surface[1] = in.surface[cursor];
        if (cursor != 1 && (in.geometryMask >> cursor & 1)) {
          out.x1 = in.destination[cursor].x;
          out.y1 = in.destination[cursor].y;
        }
      }
    }
    for (unsigned i = 2; i < kLayers; ++i)
      if (in.mask >> i & 1) {
        out.mask |= 1u << i;
        out.surface[i] = in.surface[i];
      }
    // A second low-slot desktop is not visible yet, but CA can clear the active slot without sending it again. Keep one
    // reference in the otherwise unused role-2 slot; on promotion resolve reads that pointer above. High raw slots win.
    if (role(2) == SlotKind::none)
      for (unsigned i = 0; i < 2; ++i)
        if (in.mask >> i & 1) {
          out.mask |= 4;
          out.surface[2] = role(i) == SlotKind::base ? in.surface[i] : nullptr;
        }
  }

  SwapLayers resolve(const SwapLayers &in, const SlotKind kinds[kLayers], const LayerState *retained = nullptr, uint32_t ready = 0)
  {
    SwapLayers out;
    resolveInto(out, in, kinds, retained, ready);
    return out;
  }
};

struct CursorHoldImage {
  const void *surface = nullptr, *memory = nullptr;
  uint32_t seed = 0;
  Rect glyph;

  bool permitsMove(const void *image, const void *backing, uint32_t unlockSeed, int32_t x, int32_t y, uint32_t width,
                   uint32_t height) const
  {
    // A clipped glyph can require source register writes or a mixer update.
    const int64_t left = int64_t(x) + glyph.x, top = int64_t(y) + glyph.y;
    return image && image == surface && backing && backing == memory && seed == unlockSeed &&
           !glyph.empty() && left >= 0 && top >= 0 && left + glyph.w <= width && top + glyph.h <= height;
  }
};
// NativeGopDisplay keeps one in the padding before its pointer-aligned members (the class is at the 16 KiB kalloc_type limit).
static_assert(sizeof(LayerRoles) == 5 && alignof(LayerRoles) == 1, "LayerRoles must stay byte-packed");

}  // namespace gopcompose
