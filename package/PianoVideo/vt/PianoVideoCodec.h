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
  avc::Config avc; hevc::Config hevc; vp9::Config vp9; av1::Config av1; avc::Sps s;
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
// H.264 Table A-1: MaxFS (macroblocks a frame) and MaxDpbMbs. 6.0, 6.1 and 6.2 (MaxMBPS
// 4,177,920 / 8,355,840 / 16,711,680: an 8K picture at 30 / 60 / 120 fps) share MaxFS 139,264 and MaxDpbMbs 696,320.
inline uint32_t avcMaxFs(uint32_t level) {
  switch (level) {
    case 9: case 10: return 99; case 11: case 12: case 13: case 20: return 396; case 21: return 792; case 22: case 30: return 1620;
    case 31: return 3600; case 32: return 5120; case 40: case 41: return 8192; case 42: return 8704; case 50: return 22080;
    case 51: case 52: return 36864; case 60: case 61: case 62: return 139264; default: return 0;
  }
}
inline uint32_t avcMaxDpbMbs(uint32_t level) {
  switch (level) {
    case 9: case 10: return 396; case 11: return 900; case 12: case 13: case 20: return 2376; case 21: return 4752;
    case 22: case 30: return 8100; case 31: return 18000; case 32: return 20480; case 40: case 41: return 32768; case 42: return 34816;
    case 50: return 110400; case 51: case 52: return 184320; case 60: case 61: case 62: return 696320; default: return 0;
  }
}
// The AVC envelope (AVC-4K.md). The firmware asks for the stream's DPB plus two pictures (1080p High 4.0: DPB 4, PSC N 6), and
// the reserved layout holds AvcGeometry::MaxN pictures up to 1920x1088, kWideAvcMaxN above it. A stream whose DPB needs more is
// declined here, before the session exists; the PSC check (VideoSession.h pscSupported) bounds the firmware's real count again.
// Narrow: 1920x1080, coded 1088, level 4.2. Wide: any other picture whose frame size is inside its level's MaxFS and whose own
// references and max_dec_frame_buffering are inside the level's MaxDpbFrames (min(MaxDpbMbs / frame, 16)).
inline uint32_t avcLevelDpb(const avc::Sps &s) {
  const uint32_t frame = s.macroblocks(), fs = avcMaxFs(s.level);
  if (!frame || !fs || frame > fs) return 0;
  const uint32_t dpb = avcMaxDpbMbs(s.level) / frame;
  return dpb > 16 ? 16 : dpb;
}
inline bool avcPicturesFit(const avc::Sps &s) {
  const unsigned held = session::AvcGeometry::wide(s.codedWidth, s.codedHeight) ? session::kWideAvcMaxN : session::AvcGeometry::MaxN;
  // More references than were admitted before (four, eight from level 5.0) and no stated DPB: the firmware may take the level's.
  const uint32_t level = !s.restricted && s.refs > (s.level < 50 ? 4u : 8u) ? avcLevelDpb(s) : 0;
  return s.refs + 2 <= held && s.maxDpb + 2 <= held && level + 2 <= held;
}
inline bool avcNarrow(const avc::Sps &s) {
  return s.width <= session::kAvcWidth && s.height <= session::kAvcHeight && s.codedWidth <= session::kAvcWidth &&
    s.codedHeight <= session::kAvcCodedHeight && s.level <= session::kAvcLevel && avcPicturesFit(s);
}
inline bool avcWide(const avc::Sps &s) {
  const uint32_t dpb = avcLevelDpb(s);
  return !avcNarrow(s) && s.width <= session::kWideAvcWidth && s.height <= session::kWideAvcHeight &&
    s.codedWidth <= session::kWideAvcWidth && s.codedHeight <= session::kWideAvcCodedHeight &&
    s.level <= session::kWideAvcLevel && dpb && s.refs <= dpb && s.maxDpb <= dpb && avcPicturesFit(s);
}
// Keep exact rational rates. A full HEVC clock duration can be a product of
// two uint32_t values. Normalize before comparing independent VPS/SPS clocks.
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

// HEVC Annex A picture/DPB limits, indexed by the HFI level menu. Rate is
// budgeted in hardware macroblocks/s for all codecs.
inline bool hevcPicture(const Config &c) {
  constexpr uint32_t samples[] = {36864,122880,245760,552960,983040,2228224,2228224,
    8912896,8912896,8912896,35651584,35651584,35651584};
  const unsigned level = hevc::level(c.s.level);
  if (level >= sizeof(samples) / sizeof(samples[0])) return false;
  const uint32_t frame = c.s.codedWidth * c.s.codedHeight;
  const uint32_t lim = samples[level];
  const unsigned dpb = frame <= lim / 4 ? 16 : frame <= lim / 2 ? 12 : frame <= 3 * lim / 4 ? 8 : 6;
  return frame && frame <= lim && c.s.maxDpb <= dpb;
}

inline Admission avcHevcAdmission(const Config &c, bool wide, Rate &rate, bool hevcL61 = false) {
  const auto &s = c.s;
  const bool hevc = c.isHevc();
  const bool narrow = hevc ? hevcNarrow(s) : avcNarrow(s);
  if (!narrow && !wide) return Admission::Envelope;
  if (hevc) {
    if (s.profile != 1 && s.profile != 2) return Admission::Envelope;
    if (!rate.add(c.hevc.s.timing, "sps") || !rate.add(c.hevc.v.timing, "vps")) {
      rate = {}; rate.source = "conflict";
      return Admission::Timing;
    }
  } else {
    rate.add(s.timeScale, uint64_t(2) * s.fixedTick, "fixed-vui");
  }
  // Coded timing supplies the initial reservation. hvcC average frame rate
  // is optional metadata, with neither exact precision nor playback cadence.
  if (!rate.fitsWorkload(frameMacroblocks(c), kCoreMbps)) return Admission::Workload;
  if (narrow) return Admission::Narrow;
  if (s.level > (hevc ? hevcMaxLevel(wide, hevcL61) : avcMaxLevel(wide))) return Admission::Level;
  if (hevc) {
    if (s.width > session::kMaxDecodeWidth || s.height > session::kMaxDecodeHeight ||
        s.codedWidth > session::kMaxDecodeWidth || s.codedHeight > session::kMaxDecodeHeight) return Admission::Envelope;
    if (!hevcPicture(c)) return Admission::Workload;
  } else if (!avcWide(s)) return Admission::Envelope;
  // The production layout reserves both banks before any page allocation.
  return Admission::Wide;
}
// The VP9 HFI level constrains picture area. The shared core limit bounds throughput.
inline uint32_t vp9MaxSamples(const vp9::Config &v) {
  constexpr uint32_t samples[] = {36864,73728,122880,245760,552960,983040,2228224,2228224,
                                  8912896,8912896,8912896,35651584};
  const uint32_t level = v.hfiLevel();
  return level < sizeof(samples) / sizeof(samples[0]) ? samples[level] : 0;
}
inline Admission vp9Admission(const vp9::Config &v, bool wide, Rate &rate) {
  if (!v.valid() || v.width < kVp9MinSize || v.height < kVp9MinSize ||
      ((v.width | v.height) & 1) || v.width > kVp9WideWidth || v.height > kVp9WideHeight)
    return Admission::Envelope;
  const bool narrow = v.width <= kVp9MaxWidth && v.height <= kVp9MaxHeight;
  if (!narrow && !wide) return Admission::Envelope;
  if (!rate.fitsWorkload(macroblocks(v.width, v.height), kCoreMbps)) return Admission::Workload;
  if (narrow) return Admission::Narrow;
  if (uint64_t(v.width) * v.height > vp9MaxSamples(v)) return Admission::Workload;
  return Admission::Wide;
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
  const uint64_t demand = mbs * rate.num;
  return rate.den && rate.num ? demand / rate.den + (demand % rate.den != 0) : mbs * kDefaultFps;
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
inline bool nativeAdmitted(const Config &c, bool wide = false) {
  if (!c.valid()) return false;
  if (c.isAv1()) {
    if (c.av1.width < kAv1MinSize || c.av1.height < kAv1MinSize || ((c.av1.width | c.av1.height) & 1)) return false;
    if (c.av1.width <= kAv1MaxWidth && c.av1.height <= kAv1MaxHeight) return true;
    return wide && c.av1.width <= kAv1WideWidth && c.av1.height <= kAv1WideHeight;
  }
  Rate rate;
  if (c.isVp9()) return allowed(vp9Admission(c.vp9,wide,rate));
  return allowed(avcHevcAdmission(c, wide, rate, c.hevcHighLevel));
}
inline bool parseAvc(const uint8_t *p, uint32_t n, Config &c, bool wide = false, const char **why = nullptr) {
  memset(&c, 0, sizeof(c)); c.depth = 8;
  // The widest AVC syntax (avc::kEightK: 7680x4320, levels to 6.2), so that a stream outside the envelope in force is
  // reported as such; the narrow one is V8's.
  if (!avc::config(p, n, c.avc, wide ? avc::kEightK : avc::kNarrow, why)) return false; c.s = c.avc.s; return true;
}
inline bool parseVp9(const uint8_t *p, uint32_t n, Config &c) {
  memset(&c, 0, sizeof(c)); c.vp9Mode = true; c.depth = 8;
  if (!vp9::parseVpcC(p, n, c.vp9)) return false;
  c.depth = c.vp9.bitDepth;
  c.s.rangeStated = c.vp9.rangeStated;
  if (c.vp9.fullRange) c.s.color = 0x14000003u | avc::kSignalType | avc::kFullRange;
  c.s.width = c.vp9.width; c.s.height = c.vp9.height;
  c.s.codedWidth = c.vp9.width; c.s.codedHeight = c.vp9.height;
  c.s.profile = c.vp9.profile; c.s.level = c.vp9.hfiLevel(); return true;
}
inline bool parseAv1(const uint8_t *p, uint32_t n, Config &c) {
  memset(&c, 0, sizeof(c)); c.av1Mode = true; c.depth = 8;
  if (!av1::parseAv1C(p, n, c.av1)) return false;
  c.depth = c.av1.bitDepth;
  c.s.rangeStated = c.av1.rangeStated;
  if (c.av1.fullRange) c.s.color = 0x14000003u | avc::kSignalType | avc::kFullRange;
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
  c.s.profile = s.pt.profile; c.s.level = s.pt.level; c.s.color = s.color; c.s.rangeStated = s.color & avc::kSignalType; c.s.maxReorder = s.maxReorder;
  c.s.maxDpb = s.maxDpb; c.s.refs = s.maxDpb - 1; c.s.pocType = 0; c.s.pocBits = s.pocBits; return true;
}
struct Picture {
  bool idr = false, reference = false, showExisting = false, hiddenOnly = false, hasHidden = false;
  uint32_t nalType = 0, temporalId = 0, decodeFrames = 1;
};
inline bool accessUnit(const uint8_t *p, uint32_t n, const Config &c, Picture *picture = nullptr, uint32_t cap = avc::MaxAu) {
  Picture out;
  if (c.isAv1()) {
    av1::Picture v; if (!av1::accessUnit(p, n, c.av1, &v, cap)) return false;
    out.idr = v.idr; out.reference = v.reference; out.showExisting = v.showExisting;
    out.hiddenOnly = v.hiddenOnly; out.hasHidden = v.hasHidden;
    out.decodeFrames = !v.showExisting;
  } else if (c.isVp9()) {
    vp9::Picture v; if (!vp9::accessUnit(p, n, c.vp9, &v, cap)) return false;
    out.decodeFrames = v.decodeFrames;
    out.idr = v.idr; out.reference = v.reference; out.showExisting = v.showExisting;
    out.hiddenOnly = v.hiddenOnly; out.hasHidden = v.hasHidden;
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
    out.hiddenOnly = v.hiddenOnly; out.hasHidden = v.hasHidden;
    out.decodeFrames = !v.showExisting;
  } else if (c.isVp9()) {
    vp9::Picture v; if (!vp9::normalized(p, n, c.vp9, &v, cap)) return false;
    out.decodeFrames = v.decodeFrames;
    out.idr = v.idr; out.reference = v.reference; out.showExisting = v.showExisting;
    out.hiddenOnly = v.hiddenOnly; out.hasHidden = v.hasHidden;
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
