// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro commit 3365412ecd7bfe63fd7a7c83e309a25c8bec6119
// Copyright (c) 2026 Leo Zhang.
// Session geometry and access-unit handling for the native VT decoder.
#pragma once
#include "PianoVideoAVC.h"
#include "PianoVideoHEVC.h"
#include "PianoVideoAVCStream.h"
#include "PianoVideoHEVCStream.h"
#include "PianoVideoVP9.h"
#include "PianoVideoAV1.h"
#include "../VideoGeometry.h"
#include "../VideoBuffers.h"
namespace pianovideo { namespace codec {
// Wider codec envelopes are enabled by the native endpoint and its codec policy.
constexpr uint32_t kHevcMaxLevel = 120, kHevcMaxWidth = 1920, kHevcMaxHeight = 1080, kHevcMaxCodedHeight = 1088;
// Both VP9 depths use the same picture limits. The arena is sized for the actual depth.
constexpr uint32_t kVp9MinSize = 96, kVp9MaxWidth = 1920, kVp9MaxHeight = 1080, kVp9MaxCodedHeight = 1088;
constexpr uint32_t kVp9WideWidth = session::kMaxDecodeWidth, kVp9WideHeight = session::kMaxDecodeHeight,
                   kVp9WideCodedHeight = session::kMaxDecodeHeight;
constexpr uint32_t kAv1MinSize = 96, kAv1MaxWidth = 1920, kAv1MaxHeight = 1080, kAv1MaxCodedHeight = 1088;
constexpr uint32_t kAv1WideWidth = session::kMaxDecodeWidth, kAv1WideHeight = session::kMaxDecodeHeight,
                   kAv1WideCodedHeight = session::kMaxDecodeHeight;
inline bool hevcNarrow(const avc::Sps &s) {
  return s.width <= kHevcMaxWidth && s.height <= kHevcMaxHeight && s.codedWidth <= kHevcMaxWidth &&
         s.codedHeight <= kHevcMaxCodedHeight && s.level <= kHevcMaxLevel;
}
struct Config {
  decode::avc::Config avc; decode::hevc::Config hevc; vp9::Config vp9; av1::Config av1; avc::Sps s;
  bool hevcMode = false, vp9Mode = false, av1Mode = false;
  bool hevcHighLevel = false; // Set by VT start-format admission and carried through native prepare and submit.
  uint32_t depth = 8;
  bool isHevc() const { return hevcMode; }
  // HEVC PSC reports the conformance window, including any rows that
  // the container crops from VT output. AVC already allows a smaller view.
  uint32_t pscWidth() const { return isHevc() ? hevc.s.width : s.width; }
  uint32_t pscHeight() const { return isHevc() ? hevc.s.height : s.height; }
  bool isVp9() const { return vp9Mode; }
  bool isAv1() const { return av1Mode; }
  bool valid() const { return av1Mode ? av1.valid() : vp9Mode ? vp9.valid() : hevcMode ? hevc.valid() : avc.valid(); }
  // The session's admission policy is independent of bitstream identity.
  bool same(const Config &c) const { return hevcMode == c.hevcMode && vp9Mode == c.vp9Mode && av1Mode == c.av1Mode &&
    (av1Mode ? av1.same(c.av1) : vp9Mode ? vp9.same(c.vp9) : hevcMode ? hevc.same(c.hevc) : avc.same(c.avc)); }
  uint32_t dpbFrames() const { return s.maxDpb ? s.maxDpb : 1; }
  uint32_t parameterBytes() const { return av1Mode ? av1.parameterBytes() : vp9Mode ? vp9.parameterBytes() : hevcMode ? hevc.parameterBytes() : avc.parameterBytes(); }
  uint32_t hfiProfile() const { return av1Mode ? av1.hfiProfile() : vp9Mode ? vp9.hfiProfile() : hevcMode ? hevc.hfiProfile() : avc.hfiProfile(); }
  uint32_t hfiLevel() const { return av1Mode ? av1.hfiLevel() : vp9Mode ? vp9.hfiLevel() : hevcMode ? hevc.hfiLevel() : avc.hfiLevel(); }
  uint32_t hfiTier() const { return hevcMode ? hevc.hfiTier() : av1Mode ? av1.hfiTier() : 0; }
  uint32_t format() const { return av1Mode ? 0x61763031u : vp9Mode ? 0x76703039u : hevcMode ? 0x68766331u : 0x61766331u; } // av01 / vp09 / hvc1 / avc1
  uint32_t pixelFormat() const { return decodePixelFormat(depth, s.color & avc::kFullRange); }
};
inline uint32_t hevcMaxLevel(bool wide, bool hevcL61 = false) {
  if (!wide) return kHevcMaxLevel;
  return hevcL61 ? session::kWideHevcLevelMax : session::kWideHevcLevel;
}
// What VT is told (VTMaxDecodeLevel / VTMaxPlaybackLevel, the level times ten) is the ceiling of the admission table below,
// never a second constant: the wide envelope's is session::kWideAvcLevel (6.2), the narrow one's session::kAvcLevel (4.2).
// avcWide and avcHevcAdmission read the same two levels. HEVC's are hevcMaxLevel's.
inline uint32_t avcMaxLevel(bool wide) { return wide ? session::kWideAvcLevel : session::kAvcLevel; }
inline bool avcNarrow(const avc::Sps &s) {
  return s.width <= session::kAvcWidth && s.height <= session::kAvcHeight && s.codedWidth <= session::kAvcWidth &&
    s.codedHeight <= session::kAvcCodedHeight && s.level <= session::kAvcLevel;
}
// Keep exact rational rates. A full HEVC clock duration can be a product of
// two uint32_t values. Normalize for the clock vote.
struct Rate {
  uint32_t num = 0;
  uint64_t den = 0;
  const char *source = "none";
  uint64_t workload = 0;   // start estimate in macroblocks/s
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
  bool fitsWorkload(uint32_t frame, uint32_t limit) {
    if (!frame) return false;
    if (den) {
      const uint64_t demand = uint64_t(num)*frame;
      workload = demand/den + (demand%den != 0);
    } else {
      workload = uint64_t(30) * frame;
    }
    return workload <= limit;
  }
};
enum class Admission { Narrow, Wide, Envelope, Timing, Level, Workload };
inline bool allowed(Admission a) { return a == Admission::Narrow || a == Admission::Wide; }

// Iris vpu3x shares these limits across every instance on the core.
constexpr uint32_t kCoreMbpf = 2 * session::kMaxDecodeMbpf;
constexpr uint32_t kCoreMbps = (7680 * 4320 / 256) * 60;
constexpr uint32_t kDefaultFps = 30;
inline uint32_t macroblocks(uint32_t width, uint32_t height) {
  return ((width + 15) / 16) * ((height + 15) / 16);
}
// The size a session's load counts. AVC: the coded picture, which the core decodes whole; s.width and s.height are the output's, and a
// container may ask for a small part.
inline uint32_t loadWidth(const Config &c) { return c.isHevc() || c.isVp9() || c.isAv1() ? c.pscWidth() : c.s.codedWidth; }
inline uint32_t loadHeight(const Config &c) { return c.isHevc() || c.isVp9() || c.isAv1() ? c.pscHeight() : c.s.codedHeight; }
inline uint32_t frameMacroblocks(const Config &c) { return macroblocks(loadWidth(c), loadHeight(c)); }
// What the measured-rate cut-off of a running session counts: the shown size, so that coded rows outside it never end a session.
inline uint32_t shownMacroblocks(const Config &c) { return macroblocks(c.s.width, c.s.height); }

// Only allocation facts determine whether the session fits. The stream's
// advertised level and clock need not describe its actual picture rate.
inline Rate admittedRate(const Config &c) {
  Rate rate;
  if (c.isHevc()) rate.add(c.hevc.s.timing, "sps");
  else if (!c.isVp9() && !c.isAv1()) rate.add(c.s.timeScale, uint64_t(2) * c.s.fixedTick, "fixed-vui");
  return rate;
}
inline bool geometry(const Config &c) {
  return c.valid() && caps::dimensionsSupported(c.s.width, c.s.height) &&
         caps::codedDimensionsSupported(c.s.codedWidth, c.s.codedHeight) &&
         (c.depth == 8 || (c.depth == 10 && (c.isHevc() || c.isVp9() || c.isAv1())));
}
inline Admission avcHevcAdmission(const Config &c, bool, Rate &rate, bool = false) {
  if (!geometry(c)) return Admission::Envelope;
  rate = admittedRate(c);
  rate.fitsWorkload(frameMacroblocks(c), kCoreMbps);
  return (c.isHevc() ? hevcNarrow(c.s) : avcNarrow(c.s)) ? Admission::Narrow : Admission::Wide;
}
inline Admission vp9Admission(const vp9::Config &v, bool, Rate &rate) {
  if (!v.valid() || !caps::dimensionsSupported(v.width, v.height)) return Admission::Envelope;
  rate.fitsWorkload(macroblocks(v.width, v.height), kCoreMbps);
  return v.width <= kVp9MaxWidth && v.height <= kVp9MaxHeight ? Admission::Narrow : Admission::Wide;
}
inline uint64_t sessionMbpf(const Config &c) { return frameMacroblocks(c); }
// The session's share of the MBPS budget at its admitted rate; an unknown rate counts as DEFAULT_FPS as Linux does.
// ceil(MBs * num / den) with the exact rational - 8x 4K30 lands exactly on the 7776000 budget and passes (`<=`).
inline uint64_t sessionMbps(const Config &c) {
  const uint64_t mbs = frameMacroblocks(c);
  const Rate rate = admittedRate(c);
  const uint64_t demand = mbs * rate.num;
  const uint64_t load = rate.den && rate.num ? demand / rate.den + (demand % rate.den != 0) : mbs * kDefaultFps;
  // An advisory VUI can request more than the entire core. Reserve at
  // most the core until the measured cadence is available for clock votes.
  return load > kCoreMbps ? kCoreMbps : load;
}
struct Workload {
  uint64_t mbpf = 0, mbps = 0;
  bool fits() const { return mbpf <= kCoreMbpf && mbps <= kCoreMbps; }
  void add(Workload stream) { mbpf += stream.mbpf; mbps += stream.mbps; }
};
// A live decoder's two rates. Its share of the MBPS budget is the admitted rate (sessionMbps: the stream's fixed clock,
// DEFAULT_FPS when it has none); the load admission sums the shares and a share never changes while the session lives.
// The media-clock measurement (PianoVideoCadence.h: macroblocks per second of sample time) is the clock vote only.
// Aerial switch, pad1 2026-12-13 22:14: a 3840x2160 240 fps aerial measures 7.77 M MB/s of sample time (a preroll
// decodes every layer from the IDR) while the core, paced by the wallpaper's synchronous completion, decodes ~30
// pictures/s. Counted as load, that measurement killed a live session mid-stream (stage 70 -16, then 15078 refused
// dfrm) and refused the next session's prepare (lease-pending, then 1136 first-picture-not-IDR) although the core
// decoded both. Linux iris refuses a decoder on MBPF alone (iris_check_session_supported); a demand above the core's
// rate runs the core at its top OPP and late, which is no hazard, so nothing is refused for it.
struct LiveRate {
  uint32_t admitted = 0, measured = 0;
  uint32_t share() const { return admitted; }
  uint32_t clock() const { return measured ? measured : admitted; }
  // One media-clock window; `baseline` is the fixed-clock rate (0 when the stream has none). True when the vote moved.
  bool measure(uint32_t mediaMbps, uint32_t baseline) {
    const uint32_t demand = mediaMbps > baseline ? mediaMbps : baseline;
    if (demand == measured) return false;
    measured = demand;
    return true;
  }
};
inline Workload encoderWorkload(uint32_t codedWidth, uint32_t codedHeight, uint32_t fps)
{
  const uint64_t mbpf = macroblocks(codedWidth, codedHeight);
  return {mbpf, mbpf * (fps ? fps : kDefaultFps)};
}
inline bool nativeAdmitted(const Config &c, bool = false) { return geometry(c); }

inline void setPicture(avc::Sps &to, const nal::Picture &from, uint32_t profile, uint32_t level,
                       uint32_t color, uint32_t held, uint32_t reorder) {
  to.width = from.width; to.height = from.height;
  to.codedWidth = from.codedWidth; to.codedHeight = from.codedHeight;
  to.left = from.left; to.top = from.top; to.right = from.right; to.bottom = from.bottom;
  to.profile = profile; to.level = level; to.color = color; to.rangeStated = color & avc::kSignalType;
  to.maxDpb = held; to.maxReorder = reorder;
}
inline bool parseAvc(const uint8_t *p, uint32_t n, Config &c, bool = false, const char **why = nullptr) {
  memset(&c, 0, sizeof(c)); c.depth = 8;
  if (!decode::avc::config(p, n, c.avc)) { if (why) *why = "avcC-configuration"; return false; }
  const auto &s = c.avc.s;
  setPicture(c.s, s, s.profile, s.level, s.color, c.avc.dpbFrames, s.maxReorder);
  c.s.refs = s.refs; c.s.constraints = s.constraints; c.s.pocType = s.pocType;
  c.s.timeScale = s.timeScale; c.s.fixedTick = s.fixedTick;
  return true;
}
inline bool parseVp9(const uint8_t *p, uint32_t n, Config &c) {
  memset(&c, 0, sizeof(c)); c.vp9Mode = true; c.depth = 8;
  if (!vp9::parseVpcC(p, n, c.vp9)) return false;
  c.depth = c.vp9.bitDepth;
  c.s.rangeStated = c.vp9.rangeStated;
  c.s.color = c.vp9.matrix | (c.vp9.transfer << 8) | (c.vp9.primaries << 16) | (1u << 24) |
              (c.vp9.fullRange ? avc::kFullRange : 0u) | (5u << 26) | (c.vp9.rangeStated ? avc::kSignalType : 0u);
  c.s.maxDpb = 11;
  c.s.width = c.vp9.width; c.s.height = c.vp9.height;
  c.s.codedWidth = c.vp9.width; c.s.codedHeight = c.vp9.height;
  c.s.profile = c.vp9.profile; c.s.level = c.vp9.hfiLevel(); return true;
}
inline bool parseAv1(const uint8_t *p, uint32_t n, Config &c, const char **why = nullptr) {
  memset(&c, 0, sizeof(c)); c.av1Mode = true; c.depth = 8;
  if (!av1::parseAv1C(p, n, c.av1, why)) return false;
  c.depth = c.av1.bitDepth;
  c.s.rangeStated = c.av1.rangeStated;
  c.s.color = c.av1.color; c.s.maxDpb = 11;
  c.s.width = c.av1.width; c.s.height = c.av1.height;
  c.s.codedWidth = c.av1.width; c.s.codedHeight = c.av1.height;
  c.s.profile = c.av1.profile; c.s.level = c.av1.hfiLevel(); return true;
}
inline bool parseHevc(const uint8_t *p, uint32_t n, Config &c) {
  memset(&c, 0, sizeof(c)); c.hevcMode = true; c.depth = 8;
  if (!decode::hevc::config(p, n, c.hevc)) return false;
  const auto &s = c.hevc.s;
  c.depth = s.depth;
  setPicture(c.s, s, s.profile, s.level, s.color, c.hevc.maxDpb, s.maxReorder);
  c.s.refs = c.hevc.maxDpb - 1;
  return true;
}
struct Picture {
  bool idr = false, reference = false, showExisting = false, hiddenOnly = false, hasHidden = false;
  uint32_t nalType = 0, temporalId = 0, decodeFrames = 1, annexBytes = 0, prefixBytes = 0;
};
inline bool accessUnit(const uint8_t *p, uint32_t n, const Config &c, Picture *picture = nullptr, uint32_t cap = nal::MaxAu) {
  if (!c.valid() || !p || !n || n > cap) return false;
  Picture out; out.annexBytes = n; out.prefixBytes = c.parameterBytes();
  if (c.isAv1()) {
    av1::Picture v; if (!av1::accessUnit(p, n, c.av1, &v, cap)) return false;
    out.idr = v.idr; out.reference = v.reference; out.showExisting = v.showExisting;
    out.hiddenOnly = v.hiddenOnly; out.hasHidden = v.hasHidden;
    out.decodeFrames = v.decodeFrames;
    if (v.hasSeqHdr) out.prefixBytes = 0;
  } else if (c.isVp9()) {
    vp9::Picture v; if (!vp9::accessUnit(p, n, c.vp9, &v, cap)) return false;
    out.decodeFrames = v.decodeFrames;
    out.idr = v.idr; out.reference = v.reference; out.showExisting = v.showExisting;
    out.hiddenOnly = v.hiddenOnly; out.hasHidden = v.hasHidden;
  } else if (c.isHevc()) {
    out.nalType = decode::hevc::accessUnit(p, n);
    if (out.nalType == decode::hevc::NoPicture) return false;
    out.idr = out.nalType == 19 || out.nalType == 20;
  } else {
    out.nalType = decode::avc::accessUnit(p, n, c.avc, out.annexBytes);
    if (!out.nalType) return false;
    out.idr = out.nalType == 5;
  }
  if (picture) *picture = out; return true;
}
inline bool normalized(const uint8_t *p, uint32_t n, const Config &c, Picture *picture = nullptr, uint32_t cap = nal::MaxAu) {
  if (c.isAv1() || c.isVp9()) return accessUnit(p, n, c, picture, cap);
  if (!p || n > cap || !c.valid()) return false;
  // Inspect normalized test output. Native submission uses the queued visibility.
  for (uint32_t i = 0; i + 4 < n; ++i) {
    if (nal::be32(p + i) != 1) continue;
    i += 4;
    const uint32_t t = c.isHevc() ? decode::hevc::type(p + i) : p[i] & 31;
    if (c.isHevc() ? (!decode::hevc::base(p + i, n - i) || (t > 9 && (t < 16 || t > 21))) : (t != 1 && t != 5)) continue;
    if (picture) {
      *picture = Picture{};
      picture->nalType = t;
      picture->idr = c.isHevc() ? (t == 19 || t == 20) : t == 5;
    }
    return true;
  }
  return false;
}
inline uint32_t normalize(const uint8_t *p, uint32_t n, uint8_t *out, uint32_t cap, const Config &c, bool prepend, bool restart = false) {
  return c.isAv1() ? av1::normalize(p, n, out, cap, c.av1, prepend)
    : c.isVp9() ? vp9::normalize(p, n, out, cap, c.vp9, prepend)
    : c.isHevc() ? decode::hevc::normalize(p, n, out, cap, c.hevc, prepend, restart)
                 : decode::avc::normalize(p, n, out, cap, c.avc, prepend);
}
} }
