// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Shared, codec-aware native admission. The proven AVC parser stays unchanged.
#pragma once
#include "PianoVideoAVC.h"
#include "PianoVideoHEVC.h"
#include "PianoVideoVP9.h"
#include "PianoVideoAV1.h"
#include "../VideoGeometry.h"
#include "../VideoBuffers.h"
namespace pianovideo { namespace codec {
// Wider codec envelopes are enabled by the native endpoint and its codec policy.
constexpr uint32_t kHevcMaxLevel = 120, kHevcMaxWidth = 1920, kHevcMaxHeight = 1080, kHevcMaxCodedHeight = 1088;
// The 1080p envelope retains profile 2. The wider envelope is profile 0 only.
constexpr uint32_t kVp9MinSize = 96, kVp9MaxWidth = 1920, kVp9MaxHeight = 1080, kVp9MaxCodedHeight = 1088;
// The 8K envelope (session::kWideHevc*): active 7680x4320, coded 7680x4352.
constexpr uint32_t kVp9WideWidth = 7680, kVp9WideHeight = 4320, kVp9WideCodedHeight = 4352;
// AV1 wide admission allows 7680x4320 (coded 4352) when the layout fits the IOVA aperture.
constexpr uint32_t kAv1MinSize = 96, kAv1MaxWidth = 1920, kAv1MaxHeight = 1080, kAv1MaxCodedHeight = 1088;
constexpr uint32_t kAv1WideWidth = 7680, kAv1WideHeight = 4320, kAv1WideCodedHeight = 4352;
inline bool hevcNarrow(const avc::Sps &s) {
  return s.width <= kHevcMaxWidth && s.height <= kHevcMaxHeight && s.codedWidth <= kHevcMaxWidth &&
         s.codedHeight <= kHevcMaxCodedHeight && s.level <= kHevcMaxLevel;
}
struct Config {
  avc::Config avc; hevc::Config hevc; vp9::Config vp9; av1::Config av1; avc::Sps s;
  bool hevcMode = false, vp9Mode = false, av1Mode = false;
  bool hevcHighLevel = false; // Set by VT start-format admission and carried through native prepare and submit.
  uint32_t depth = 8;
  bool isHevc() const { return hevcMode; }
  bool isVp9() const { return vp9Mode; }
  bool isAv1() const { return av1Mode; }
  bool valid() const { return av1Mode ? av1.valid() : vp9Mode ? vp9.valid() : hevcMode ? hevc.valid() : avc.valid(); }
  // The session's admission policy is independent of bitstream identity.
  bool same(const Config &c) const { return hevcMode == c.hevcMode && vp9Mode == c.vp9Mode && av1Mode == c.av1Mode &&
    (av1Mode ? av1.same(c.av1) : vp9Mode ? vp9.same(c.vp9) : hevcMode ? hevc.same(c.hevc) &&
      (hevcNarrow(s) || hevc.constantRate256 == c.hevc.constantRate256) : avc.same(c.avc)); }
  uint32_t parameterBytes() const { return av1Mode ? av1.parameterBytes() : vp9Mode ? vp9.parameterBytes() : hevcMode ? hevc.parameterBytes() : avc.parameterBytes(); }
  uint32_t hfiProfile() const { return av1Mode ? av1.hfiProfile() : vp9Mode ? vp9.hfiProfile() : hevcMode ? hevc.hfiProfile() : avc.hfiProfile(); }
  uint32_t hfiLevel() const { return av1Mode ? av1.hfiLevel() : vp9Mode ? vp9.hfiLevel() : hevcMode ? hevc.hfiLevel() : avc.hfiLevel(); }
  uint32_t hfiTier() const { return hevcMode ? hevc.hfiTier() : av1Mode ? av1.hfiTier() : 0; }
  uint32_t format() const { return av1Mode ? 0x61763031u : vp9Mode ? 0x76703039u : hevcMode ? 0x68766331u : 0x61766331u; } // av01 / vp09 / hvc1 / avc1
  uint32_t pixelFormat() const { return depth == 10 ? 0x78343230u : 0x34323076u; } // x420 / 420v
};
inline uint32_t hevcMaxLevel(bool wide, bool hevcL61 = false) {
  if (!wide) return kHevcMaxLevel;
  return hevcL61 ? session::kWideHevcLevelMax : session::kWideHevcLevel;
}
// What VT is told (VTMaxDecodeLevel / VTMaxPlaybackLevel, the level times ten) is the ceiling of the admission table below,
// never a second constant: the wide envelope's is session::kWideAvcLevel (6.2), the narrow one's session::kAvcLevel (4.2).
// avcWide and avcHevcAdmission read the same two levels. HEVC's are hevcMaxLevel's.
inline uint32_t avcMaxLevel(bool wide) { return wide ? session::kWideAvcLevel : session::kAvcLevel; }
// H.264 Table A-1 for the wide levels: MaxFS (macroblocks a frame) and MaxDpbMbs. 6.0, 6.1 and 6.2 (MaxMBPS
// 4,177,920 / 8,355,840 / 16,711,680: an 8K picture at 30 / 60 / 120 fps) share MaxFS 139,264 and MaxDpbMbs 696,320.
inline uint32_t avcMaxFs(uint32_t level) {
  return level == 50 ? 22080 : level == 51 || level == 52 ? 36864 : level >= 60 && level <= 62 ? 139264 : 0;
}
inline uint32_t avcMaxDpbMbs(uint32_t level) {
  return level == 50 ? 110400 : level == 51 || level == 52 ? 184320 : level >= 60 && level <= 62 ? 696320 : 0;
}
// The AVC envelope (AVC-4K.md). Narrow: what V8 qualified (1920x1080, coded 1088, level 4.2, four references).
// Wide: only a stream the narrow envelope does not hold,
// level 5.0-6.2 with its frame size inside MaxFS, and a DPB the reserved pictures hold whatever the firmware derives it from:
// the level's MaxDpbFrames (min(MaxDpbMbs / frame, 16)) plus the two pictures the firmware adds (1080p High 4.0: DPB 4, PSC
// N 6) must fit kWideAvcMaxN, and the stream's own references and max_dec_frame_buffering must fit that DPB.
inline bool avcNarrow(const avc::Sps &s) {
  return s.width <= session::kAvcWidth && s.height <= session::kAvcHeight && s.codedWidth <= session::kAvcWidth &&
    s.codedHeight <= session::kAvcCodedHeight && s.level <= session::kAvcLevel && s.refs <= avc::kNarrow.refs;
}
inline uint32_t avcLevelDpb(const avc::Sps &s) {
  const uint32_t frame = s.macroblocks(), fs = avcMaxFs(s.level);
  if (!frame || !fs || frame > fs) return 0;
  const uint32_t dpb = avcMaxDpbMbs(s.level) / frame;
  return dpb > 16 ? 16 : dpb;
}
inline bool avcWide(const avc::Sps &s) {
  const uint32_t dpb = avcLevelDpb(s);
  return !avcNarrow(s) && s.width <= session::kWideAvcWidth && s.height <= session::kWideAvcHeight &&
    s.codedWidth <= session::kWideAvcWidth && s.codedHeight <= session::kWideAvcCodedHeight &&
    s.level >= 50 && s.level <= session::kWideAvcLevel && dpb && dpb + 2 <= session::kWideAvcMaxN &&
    s.refs <= avc::kWide.refs && s.refs <= dpb && s.maxDpb <= dpb;
}
// Keep exact rational rates. A full HEVC clock duration can be a product of
// two uint32_t values. Normalize before comparing independent VPS/SPS clocks.
struct Rate {
  uint32_t num = 0;
  uint64_t den = 0;
  const char *source = "none";
  uint64_t workload = 0;   // start estimate in macroblocks/s (AVC) or luma samples/s (HEVC)
  bool add(uint32_t scale, uint64_t duration, const char *from) {
    if (!duration) return true;
    uint64_t a = scale, b = duration;
    while (b) { const uint64_t r = a % b; a = b; b = r; }
    const uint32_t n = uint32_t(scale / a);
    const uint64_t d = duration / a;
    if (den) return n == num && d == den;
    num = n; den = d; source = from;
    return true;
  }
  bool add(const hevc::Timing &t, const char *from) {
    return add(t.scale, uint64_t(t.units) * t.ticksPerPoc, from) &&
           add(t.scale, uint64_t(t.units) * t.hrdTicks, from);
  }
  bool exceeds(uint32_t perFrame, uint32_t perSecond) const {
    // ceil(num * perFrame / perSecond) > den avoids overflowing perSecond * den.
    return den && (uint64_t(num) * perFrame + perSecond - 1) / perSecond > den;
  }
  bool fitsWorkload(uint32_t frame, uint32_t limit) {
    if (!frame) return false;
    if (den) {
      const uint64_t demand = uint64_t(num)*frame;
      workload = demand/den + (demand%den != 0);
    } else {
      const uint64_t defaultDemand = uint64_t(30)*frame;
      workload = defaultDemand < limit ? defaultDemand : limit;
    }
    return workload <= limit;
  }
};
enum class Admission { Narrow, Wide, Envelope, Timing, RateLimit, Level, Workload };
inline bool allowed(Admission a) { return a == Admission::Narrow || a == Admission::Wide; }

// HEVC Annex A Table A.1, MaxLumaPs and MaxLumaSr for Main/Main10, indexed by hevc::level(): levels 1, 2, 2.1, 3, 3.1,
// 4, 4.1, 5, 5.1, 5.2, 6, 6.1. 5.2 is 8,912,896 / 1,069,547,520; 6 is 35,651,584 / 1,069,547,520 (an 8K30 picture);
// 6.1 is 35,651,584 / 2,139,095,040. 6.2 is beyond kWideHevcLevelMax and hevc::level()'s table.
inline bool hevcWorkload(const Config &c, Rate &rate, bool highLevel) {
  struct Limit { uint32_t samples, perSecond; };
  constexpr Limit limits[] = {{36864,552960}, {122880,3686400}, {245760,7372800}, {552960,16588800},
    {983040,33177600}, {2228224,66846720}, {2228224,133693440}, {8912896,267386880}, {8912896,534773760},
    {8912896,1069547520}, {35651584,1069547520}, {35651584,2139095040}};
  const unsigned count = sizeof(limits)/sizeof(limits[0]);
  const uint32_t frame = c.s.codedWidth * c.s.codedHeight;
  // A high-level stream keeps the 5.1 reference row while that row holds its picture (the 4K decisions are unchanged);
  // a picture above the 5.1 MaxLumaPs, 8K, is judged by its own level's row.
  unsigned level = hevc::level(highLevel ? session::kWideHevcLevel : c.s.level);
  if (level >= count) return false;
  if (highLevel && frame > limits[level].samples) level = hevc::level(c.s.level);
  if (level >= count) return false;
  const Limit lim = limits[level];
  const unsigned dpb = frame <= lim.samples / 4 ? 16 : frame <= lim.samples / 2 ? 12 :
                       frame <= 3 * lim.samples / 4 ? 8 : 6;
  if (!frame || frame > lim.samples || c.s.maxDpb > dpb) return false;
  if (!highLevel) return rate.fitsWorkload(frame, lim.perSecond);
  // Keep the 60 fps reference workload in the start diagnostic. VT paces
  // actual decode work using geometry and AU size when input arrives.
  rate.workload = uint64_t(frame) * 60;
  return true;
}
// Placement (VideoArena.h ArenaIova::placeLayout): a layout wider than session::kWideLayoutWidth may be placed as TWO runs, the
// non-pixel buffers then the DPB/RAW pairs, each inside ONE IOVA range, together inside the window. So a wide layout is
// admitted when its pixel run fits one range and its whole span fits the window; at 4096 wide and below it must fit one range
// as before. A layout that can never be placed is refused here (software), never left to the arena refusal path, which
// would hold the stream lease-pending for a release that cannot help it.
inline uint64_t wideSlot(uint64_t bytes) { return ((bytes + 16383) & ~16383ull) + 16384; }
template <class G> inline uint64_t widePixelRun(const G &g, unsigned n) { return uint64_t(n) * (wideSlot(g.dpb) + wideSlot(g.raw)); }
inline bool layoutPlaceable(uint32_t width, uint64_t span, uint64_t pixelRun) {
  if (width <= session::kWideLayoutWidth) return session::roundedArenaBytes(span) != 0;
  return span && pixelRun && session::roundedSpanBytes(span) != 0 && session::roundedArenaBytes(pixelRun) != 0;
}
inline Admission avcHevcAdmission(const Config &c, bool wide, Rate &rate, bool hevcL61 = false) {
  const auto &s = c.s;
  const bool hevc = c.isHevc();
  const bool narrow = hevc ? hevcNarrow(s) : avcNarrow(s);
  if (narrow) return Admission::Narrow;
  if (!wide) return Admission::Envelope;
  if (hevc) {
    if (s.profile != 1 && s.profile != 2) return Admission::Envelope;
    if (!rate.add(c.hevc.s.timing, "sps") || !rate.add(c.hevc.v.timing, "vps")) {
      rate = {}; rate.source = "conflict";
      return Admission::Timing;
    }
  } else {
    rate.add(s.timeScale, uint64_t(2) * s.fixedTick, "fixed-vui");
  }
  // Without a fixed clock, use the level's per-picture / DPB limits and
  // budget up to its maximum work per second. VT meters actual wide input.
  // Conflicting explicit clocks remain malformed.
  // hvcC avgFrameRate has only 1/256-fps precision. It can corroborate a
  // fixed coded clock, but cannot establish an exact rate at the 60-fps edge.
  if (rate.den && hevc && c.hevc.constantRate256) {
    const uint64_t scaled = uint64_t(rate.num) * 256;
    const uint64_t rounded = scaled / rate.den + (scaled % rate.den > (rate.den - 1) / 2);
    if (rounded != c.hevc.constantRate256) {
      rate = {}; rate.source = "conflict";
      return Admission::Timing;
    }
  }
  const uint32_t maxLevel = hevc ? hevcMaxLevel(wide, hevcL61) : avcMaxLevel(wide);
  const bool highLevel = hevc && s.level > session::kWideHevcLevel && s.level <= maxLevel;
  if (!highLevel && rate.exceeds(1, 60)) return Admission::RateLimit;
  if (s.level > maxLevel) return Admission::Level;
  if (hevc) {
    if (s.width > session::kWideHevcWidth || s.height > session::kWideHevcHeight ||
        s.codedWidth > session::kWideHevcWidth || s.codedHeight > session::kWideHevcCodedHeight) return Admission::Envelope;
    if (!hevcWorkload(c, rate, highLevel)) return Admission::Workload;
    if (s.codedWidth > session::kWideLayoutWidth) {   // 8K: the pixel run must fit one IOVA range (Main10 8K does not)
      session::HevcGeometry g;
      if (!g.configure(s.codedWidth, s.codedHeight, c.depth) ||
          !layoutPlaceable(s.codedWidth, 1, widePixelRun(g, session::HevcGeometry::MaxN))) return Admission::Envelope;
    }
  } else {
    if (!avcWide(s)) return Admission::Envelope;
    const uint32_t maxMbs = 3888000;  // Vendor c2.qti.avc.decoder throughput in 16x16 macroblocks/s (2x 4K60).
    if (!rate.fitsWorkload(s.macroblocks(), maxMbs)) return Admission::Workload;
    if (s.width > session::kWideLayoutWidth) {   // 8K: the pixel run must fit one IOVA range
      session::AvcGeometry g;
      if (!g.configure(s.width, (s.height + 31) & ~31u) ||
          !layoutPlaceable(s.width, 1, widePixelRun(g, session::kWideAvcMaxN))) return Admission::Envelope;
    }
  }
  return Admission::Wide;
}
// VP9 levels specify maximum luma picture area and samples/second. WebKit's
// WebM parser synthesizes L1.0 irrespective of dimensions (VP9UtilitiesCocoa.mm,
// createVideoInfoFromVP9HeaderParser). Bound that placeholder like level zero.
// The VP9 level table (the VP9 Bitstream Specification's level limits; WebM Project, "VP9 Levels"), indexed by
// hfiLevel(): 5.2 is 8,912,896 / 1,176,502,272; 6 is 35,651,584 / 1,176,502,272 (an 8K30 picture; its 6.1 and 6.2 double
// and quadruple the sample rate but are outside the firmware's level menu and are declined as level-high).
struct Vp9Limit { uint32_t samples, perSecond; };
inline Vp9Limit vp9Limit(const vp9::Config &v) {
  constexpr Vp9Limit limits[] = {{36864,829440}, {73728,2764800}, {122880,4608000},
    {245760,9216000}, {552960,20736000}, {983040,36864000}, {2228224,83558400},
    {2228224,160432128}, {8912896,311951360}, {8912896,588251136}, {8912896,1176502272}, {35651584,1176502272}};
  // An unspecified or placeholder level is 5.1, and 6.0 above 4096 wide (vp9::Config::hfiLevel sends the same).
  if (!v.levelByte || v.levelByte == 10) return limits[v.width > 4096 ? 11 : 9];
  return v.hfiLevel() < sizeof(limits)/sizeof(limits[0]) ? limits[v.hfiLevel()] : Vp9Limit{};
}
inline Admission vp9RateBudget(Rate &rate, uint32_t samples, uint32_t perSecond) {
  if (rate.exceeds(1,60)) return Admission::RateLimit;
  return rate.fitsWorkload(samples,perSecond) ? Admission::Wide : Admission::Workload;
}
inline Admission vp9Admission(const vp9::Config &v, bool wide, Rate &rate) {
  if (!v.valid() || v.width < kVp9MinSize || v.height < kVp9MinSize ||
      ((v.width | v.height) & 1)) return Admission::Envelope;
  if (v.width <= kVp9MaxWidth && v.height <= kVp9MaxHeight)
    return v.levelByte <= 50 ? Admission::Narrow : Admission::Level;
  if (!wide || v.profile != 0 || v.width > kVp9WideWidth || v.height > kVp9WideHeight)
    return Admission::Envelope;
  if (v.levelByte > vp9::kMaxLevelByte) return Admission::Level;
  const uint32_t w = (v.width + 31) & ~31u, h = (v.height + 31) & ~31u;
  const auto limit = vp9Limit(v);
  if (w*h > limit.samples) return Admission::Workload;
  const auto budget = vp9RateBudget(rate,w*h,limit.perSecond);
  if (!allowed(budget)) return budget;
  const uint64_t bytes = session::Vp9Geometry::arenaBytes(w,h,session::Vp9Geometry::MaxN);
  session::Vp9Geometry g;
  const uint64_t pixel = g.configure(w,h,8) ? widePixelRun(g, session::Vp9Geometry::MaxN) : 0;
  return layoutPlaceable(w, bytes, w > session::kWideLayoutWidth ? pixel : bytes) ? Admission::Wide : Admission::Envelope;
}
// Core load admission (Linux iris_drv.h, the mbpf/mbps vbounds the iris_get_mbpf style check reads): the core budgets the
// macroblocks of one frame summed over the live sessions (MBPF) and that sum per second (MBPS). A frame's macroblocks are
// the picture size rounded up to 16x16 blocks - the SPS picture, the larger of the format and its crop (the conformance
// window only shrinks it): 3840x2160 = 32400, NOT the CTB-aligned coded height 2176.
constexpr uint32_t kCoreMbpf = 278528;   // iris_drv.h MBPF
constexpr uint32_t kCoreMbps = 7776000;  // iris_drv.h MBPS: (7680*4320/256)*60
constexpr uint32_t kDefaultFps = 30;     // iris_drv.h DEFAULT_FPS for a stream with no fixed clock
inline uint64_t frameMacroblocks(const Config &c) {
  return uint64_t((c.s.width + 15) / 16) * ((c.s.height + 15) / 16);
}
// The session's clock as an exact rational: the HEVC VPS/SPS fixed clock, the AVC fixed VUI, nothing for VP9/AV1.
inline Rate admittedRate(const Config &c) {
  Rate rate;
  if (c.isHevc()) { rate.add(c.hevc.s.timing, "sps"); rate.add(c.hevc.v.timing, "vps"); }
  else if (!c.isVp9() && !c.isAv1()) rate.add(c.s.timeScale, uint64_t(2) * c.s.fixedTick, "fixed-vui");
  return rate;
}
inline uint64_t sessionMbpf(const Config &c) { return frameMacroblocks(c); }
// The session's share of the MBPS budget at its admitted rate; an unknown rate counts as DEFAULT_FPS as Linux does.
// ceil(MBs * num / den) with the exact rational - 8x 4K30 lands exactly on the 7776000 budget and passes (`<=`).
inline uint64_t sessionMbps(const Config &c) {
  const uint64_t mbs = frameMacroblocks(c);
  const Rate rate = admittedRate(c);
  return rate.den && rate.num ? (mbs * rate.num + rate.den - 1) / rate.den : mbs * kDefaultFps;
}
inline bool nativeAdmitted(const Config &c, bool wide = false) {
  if (!c.valid()) return false;
  if (c.isAv1()) {
    // Test the full AV1 layout, including both scratch generations and MaxN
    // DPB/RAW pairs, against the firmware aperture for wide pictures.
    if (c.av1.width < kAv1MinSize || c.av1.height < kAv1MinSize || ((c.av1.width | c.av1.height) & 1)) return false;
    if (c.av1.width <= kAv1MaxWidth && c.av1.height <= kAv1MaxHeight) return true;
    if (!wide || c.av1.width > kAv1WideWidth || c.av1.height > kAv1WideHeight) return false;
    const uint32_t w = (c.av1.width + 31) & ~31u, h = (c.av1.height + 31) & ~31u;
    if (w > kAv1WideWidth || h > kAv1WideCodedHeight) return false;
    const uint64_t span = session::Av1Geometry::arenaBytes(w, h, session::Av1Geometry::MaxN);
    session::Av1Geometry g;
    const uint64_t pixel = g.configure(w, h, 8) ? widePixelRun(g, session::Av1Geometry::MaxN) : 0;
    return layoutPlaceable(w, span, w > session::kWideLayoutWidth ? pixel : span);
  }
  Rate rate;
  if (c.isVp9()) return allowed(vp9Admission(c.vp9,wide,rate));
  return allowed(avcHevcAdmission(c, wide, rate, c.hevcHighLevel));
}
inline bool parseAvc(const uint8_t *p, uint32_t n, Config &c, bool wide = false) {
  memset(&c, 0, sizeof(c)); c.depth = 8;
  // The widest AVC syntax (avc::kEightK: 7680x4320, levels to 6.2), so that a stream outside the envelope in force is
  // reported as such; the narrow one is V8's.
  if (!avc::config(p, n, c.avc, wide ? avc::kEightK : avc::kNarrow)) return false; c.s = c.avc.s; return true;
}
inline bool parseVp9(const uint8_t *p, uint32_t n, Config &c) {
  memset(&c, 0, sizeof(c)); c.vp9Mode = true; c.depth = 8;
  if (!vp9::parseVpcC(p, n, c.vp9)) return false;
  c.depth = c.vp9.bitDepth;
  c.s.width = c.vp9.width; c.s.height = c.vp9.height;
  c.s.codedWidth = c.vp9.width; c.s.codedHeight = c.vp9.height;
  c.s.profile = c.vp9.profile; c.s.level = c.vp9.hfiLevel(); return true;
}
inline bool parseAv1(const uint8_t *p, uint32_t n, Config &c) {
  memset(&c, 0, sizeof(c)); c.av1Mode = true; c.depth = 8;
  if (!av1::parseAv1C(p, n, c.av1)) return false;
  c.depth = c.av1.bitDepth;
  c.s.width = c.av1.width; c.s.height = c.av1.height;
  c.s.codedWidth = c.av1.width; c.s.codedHeight = c.av1.height;
  c.s.profile = c.av1.profile; c.s.level = c.av1.hfiLevel(); return true;
}
inline bool parseHevc(const uint8_t *p, uint32_t n, Config &c) {
  memset(&c, 0, sizeof(c)); c.hevcMode = true; c.depth = 8;
  if (!hevc::config(p, n, c.hevc)) return false;
  const hevc::Sps &s = c.hevc.s; c.depth = s.depth;
  c.s.id = s.id; c.s.width = s.width; c.s.height = s.height; c.s.codedWidth = s.codedWidth; c.s.codedHeight = s.codedHeight;
  c.s.left = s.left; c.s.top = s.top; c.s.right = s.right; c.s.bottom = s.bottom;
  c.s.profile = s.pt.profile; c.s.level = s.pt.level; c.s.color = s.color; c.s.maxReorder = s.maxReorder;
  c.s.maxDpb = s.maxDpb; c.s.refs = s.maxDpb - 1; c.s.pocType = 0; c.s.pocBits = s.pocBits; return true;
}
struct Picture { bool idr = false, reference = false, showExisting = false; uint32_t nalType = 0, temporalId = 0, decodeFrames = 1; };
inline bool accessUnit(const uint8_t *p, uint32_t n, const Config &c, Picture *picture = nullptr, uint32_t cap = avc::MaxAu) {
  Picture out;
  if (c.isAv1()) {
    av1::Picture v; if (!av1::accessUnit(p, n, c.av1, &v, cap)) return false;
    out.idr = v.idr; out.reference = v.reference; out.showExisting = v.showExisting;
  } else if (c.isVp9()) {
    vp9::Picture v; if (!vp9::accessUnit(p, n, c.vp9, &v, cap)) return false;
    out.decodeFrames = v.decodeFrames;
    out.idr = v.idr; out.reference = v.reference; out.showExisting = v.showExisting;
  } else if (c.isHevc()) {
    hevc::Picture v; if (!hevc::accessUnit(p, n, c.hevc, &v, cap)) return false;
    out.idr = v.idr; out.reference = v.reference; out.nalType = v.nalType; out.temporalId = v.temporalId;
  } else {
    avc::Picture v; if (!avc::accessUnit(p, n, c.avc, &v, cap)) return false;
    out.idr = v.idr; out.reference = v.reference; out.nalType = v.idr ? 5 : 1;
  }
  if (picture) *picture = out; return true;
}
inline bool normalized(const uint8_t *p, uint32_t n, const Config &c, Picture *picture = nullptr, uint32_t cap = avc::MaxAu) {
  Picture out;
  if (c.isAv1()) {
    av1::Picture v; if (!av1::normalized(p, n, c.av1, &v, cap)) return false;
    out.idr = v.idr; out.reference = v.reference; out.showExisting = v.showExisting;
  } else if (c.isVp9()) {
    vp9::Picture v; if (!vp9::normalized(p, n, c.vp9, &v, cap)) return false;
    out.decodeFrames = v.decodeFrames;
    out.idr = v.idr; out.reference = v.reference; out.showExisting = v.showExisting;
  } else if (c.isHevc()) {
    hevc::Picture v; if (!hevc::normalized(p, n, c.hevc, &v, cap)) return false;
    out.idr = v.idr; out.reference = v.reference; out.nalType = v.nalType; out.temporalId = v.temporalId;
  } else {
    avc::Picture v; if (!avc::normalized(p, n, c.avc, &v, cap)) return false;
    out.idr = v.idr; out.reference = v.reference; out.nalType = v.idr ? 5 : 1;
  }
  if (picture) *picture = out; return true;
}
inline uint32_t normalize(const uint8_t *p, uint32_t n, uint8_t *out, uint32_t cap, const Config &c, bool prepend) {
  return c.isAv1() ? av1::normalize(p, n, out, cap, c.av1, prepend)
    : c.isVp9() ? vp9::normalize(p, n, out, cap, c.vp9, prepend)
    : c.isHevc() ? hevc::normalize(p, n, out, cap, c.hevc, prepend) : avc::normalize(p, n, out, cap, c.avc, prepend);
}
} }
