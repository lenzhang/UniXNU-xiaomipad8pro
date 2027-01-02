// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Auto levels, Epba and colour extension entries: Copyright (c) 2026 OnePlus Pad 2 Pro macOS Port Contributors (UPSTREAM).
// The client's own rate control: Copyright (c) 2026 yzddmr6 and contributors (UPSTREAM-low-latency-0102).
// MaxFrameDelayCount property: Snapdragon8Elite-Hackintosh vt/PianoVideoVTEncoder.h (MIT), Copyright (c) 2026 mccding and contributors.
#pragma once
#ifdef KERNEL
#include <PianoRam.h>
#include <vm/memory_types.h>
extern "C" vm_offset_t phystokv(uint64_t);
extern "C" unsigned pmap_cache_attributes(ppnum_t);
#endif
#include "../VideoEncodeHEVC.h"
#include "PianoVideoVTContract.h"
#include "PianoVideoVTEncoderNames.h"

namespace pianovideo::vtencode {
using namespace vtwire;
using namespace enc;
constexpr char HostID[] = PIANO_VT_ENCODER_AVC;
constexpr char HevcHostID[] = PIANO_VT_ENCODER_HEVC;
constexpr int Unsupported = -12900, ReadOnly = -12901, Parameter = -12902, InvalidSession = -12903,
              Allocation = -12904, Malfunction = -12912, Busy = -12915;
constexpr uint32_t Version = 6, MessageLimit = 0x4000, Continuation = 0x10;
constexpr uint32_t PixelAttributesMessageLimit = 400;

// The live machdep.piano_video_enc_10bit gate exposes explicit HEVC Main10 with P010 input.
// Defined by PianoVideo.cpp in the kernel and by the host tests.
extern "C" volatile uint32_t piano_video_enc_10bit;
inline bool tenBitLane() { return __atomic_load_n(&piano_video_enc_10bit, __ATOMIC_ACQUIRE) != 0; }

inline bool operation(uint32_t type)
{
  switch (type) {
  case cc("encs"): case cc("+enc"): case cc("-enc"): case cc("esta"): case cc("epfr"): case cc("efrm"):
  case cc("ecfr"): case cc("einv"): case cc("ecop"): case cc("eset"): case cc("emul"): case cc("esup"):
  case cc("esav"): case cc("Epba"): case cc("Efds"): case cc("Eemt"): case cc("ebps"): case cc("eeps"):
    return true;
  default:
    return false;
  }
}

inline bool zeroUuid(const uint8_t *uuid)
{
  const uint8_t zero[16] = {};
  return !memcmp(zero, uuid, sizeof zero);
}

struct Message {
  Header h;
  const uint8_t *bytes;
  uint32_t size;
  // The transport bounds and deduplicates parameters. Operations read their
  // required keys by type and size, so extra metadata needs no field count.
  bool valid() const {
    if (!vtcontract::message(bytes, size) || be64(bytes + 40) || zeroUuid(h.uuid)) return false;
    if (h.type == cc("-enc")) {
      if (h.flags) return false;
    } else if (!h.request || h.flags != ((h.type == cc("Eemt") || h.type == cc("Epba")) ? FlagGuestReply : FlagRequest)) return false;
    return true;
  }
  bool has(uint32_t key) const {
    Param p;
    return param(bytes, size, key, p);
  }
  Param get(uint32_t key, uint32_t type) const {
    Param p;
    if (!param(bytes, size, key, p) || p.type != type) return {};
    return p;
  }
  const uint8_t *fixed(uint32_t key, uint32_t type, uint32_t length) const {
    const auto p = get(key, type);
    return p.size == length ? p.value : nullptr;
  }
};

struct Time {
  int64_t value = 0;
  int32_t scale = 0;
  uint32_t flags = 0;
  int64_t epoch = 0;
  bool numeric() const { return (flags & ~2u) == 1 && scale > 0; }
  bool nonnumeric() const {
    const auto kind = flags & ~2u;
    return kind == 0 || kind == 5 || kind == 9 || kind == 17;
  }
  bool validDuration() const {
    const auto kind = flags & ~2u;
    return numeric() ? value >= 0 && epoch == 0 : kind == 0 || kind == 17;
  }
  int64_t milliseconds() const {
    return scale > 0 ? int64_t(uint64_t(value / scale) * 1000 + uint64_t(value % scale * 1000 / scale)) : 0;
  }
  bool atOrBefore(Time t) const {
    return epoch == t.epoch ? __int128(value) * t.scale <= __int128(t.value) * scale : epoch < t.epoch;
  }
  bool read(const Message &m, uint32_t key) {
    const auto *p = m.fixed(key, cc("=tim"), 24);
    if (!p) return false;
    *this = {int64_t(be64(p)), int32_t(be32(p + 8)), be32(p + 12), int64_t(be64(p + 16))};
    return numeric() || nonnumeric();
  }
};

// Flat property lists only. Bound object and reference counts and constrain
// every read to its own object, including lists with unordered offsets.
// The list's length is the message's, which the transport has bounded: macOS's low-latency rate control puts a map with 16 bytes for
// each macroblock (UserQpMap) into the options of every H.264 frame, 130560 bytes at 1920x1080.
class PropertyList {
  const uint8_t *bytes = nullptr;
  uint32_t table = 0, count = 0, offsetWidth = 0, refWidth = 0;
  static uint64_t read(const uint8_t *p, unsigned n) {
    uint64_t v = 0;
    for (unsigned i = 0; i < n; ++i) v = v << 8 | p[i];
    return v;
  }
  uint64_t offset(unsigned i) const { return read(bytes + table + i * offsetWidth, offsetWidth); }
  Param object(unsigned id) const {
    if (id >= count) return {};
    const auto begin = offset(id);
    if (begin < 8 || begin >= table) return {};
    uint64_t end = table;
    for (unsigned i = 0; i < count; ++i) {
      const auto other = offset(i);
      if (other == begin && i != id) return {};
      if (other > begin && other < end) end = other;
    }
    return {bytes[begin], bytes + begin + 1, uint32_t(end - begin - 1)};
  }
  Param body(unsigned id, unsigned kind, unsigned unit) const {
    auto p = object(id);
    if (!p.value || p.type >> 4 != kind) return {};
    uint64_t len = p.type & 15;
    if (len == 15) {
      if (!p.size || p.value[0] < 0x10 || p.value[0] > 0x13) return {};
      const unsigned width = 1u << (p.value[0] & 15);
      if (p.size < 1 + width) return {};
      len = read(p.value + 1, width);
      p.value += 1 + width;
      p.size -= 1 + width;
    }
    return unit && len <= p.size / unit && len * unit == p.size ? p : Param{};
  }
public:
  unsigned top = 0;
  explicit PropertyList(Param p) {
    if (p.size < 42 || memcmp(p.value, "bplist00", 8)) return;
    const auto *trailer = p.value + p.size - 32;
    offsetWidth = trailer[6];
    refWidth = trailer[7];
    const uint64_t objects = be64(trailer + 8), root = be64(trailer + 16), offsets = be64(trailer + 24);
    if (!offsetWidth || offsetWidth > 8 || !refWidth || refWidth > 8 || root >= objects ||
        objects > Plist::MaxNodes || offsets < 9 || offsets > p.size - 32 ||
        objects * offsetWidth != p.size - 32 - offsets) return;
    bytes = p.value;
    table = uint32_t(offsets);
    count = unsigned(objects);
    top = unsigned(root);
  }
  bool isString(unsigned id) const { return body(id, 5, 1).value; }
  bool string(unsigned id, char *out, uint32_t cap) const {
    const auto p = body(id, 5, 1);
    if (!p.value || p.size >= cap) return false;
    for (unsigned i = 0; i < p.size; ++i)
      if (!p.value[i] || p.value[i] >= 128) return false;
    memcpy(out, p.value, p.size);
    out[p.size] = 0;
    return true;
  }
  bool integer(unsigned id, int64_t &out) const {
    const auto p = object(id);
    if (p.type < 0x10 || p.type > 0x13 || p.size != (1u << (p.type & 15))) return false;
    out = int64_t(read(p.value, p.size));
    return true;
  }
  // A non-negative integer or real scaled by `scale` and rounded, decoded
  // without floating point. Reals also return their IEEE-754 double bits.
  bool number(unsigned id, uint64_t scale, uint64_t &out, uint64_t *bits = nullptr, bool *real = nullptr) const {
    const auto p = object(id);
    if (real) *real = false;
    if (!p.value || !scale || scale > 1000000) return false;
    if (p.type >= 0x10 && p.type <= 0x13) {
      if (p.size != (1u << (p.type & 15))) return false;
      const auto v = int64_t(read(p.value, p.size));
      if (v < 0 || uint64_t(v) > uint64_t(INT64_MAX) / scale) return false;
      out = uint64_t(v) * scale;
      return true;
    }
    if ((p.type != 0x22 || p.size != 4) && (p.type != 0x23 || p.size != 8)) return false;
    const bool wide = p.size == 8;
    const uint64_t b = read(p.value, p.size);
    const unsigned mantissaBits = wide ? 52 : 23, exponentMask = wide ? 0x7ff : 0xff;
    const int bias = wide ? 1023 : 127;
    const unsigned exponent = unsigned(b >> mantissaBits) & exponentMask;
    const uint64_t mantissa = b & ((uint64_t(1) << mantissaBits) - 1);
    if (exponent == exponentMask || ((b >> (wide ? 63 : 31)) & 1)) return false; // NaN, infinity, negative
    uint64_t doubleBits = 0;
    if (!exponent) {
      if (mantissa) return false; // subnormal: no meaningful property value
      out = 0;
    } else {
      const int shift = int(exponent) - bias - int(mantissaBits);
      unsigned __int128 v = (unsigned __int128)(mantissa | (uint64_t(1) << mantissaBits)) * scale;
      if (shift >= 0) {
        if (shift > 62 || v > ((unsigned __int128)INT64_MAX >> shift)) return false;
        v <<= shift;
      } else {
        v = -shift >= 120 ? 0 : (v + ((unsigned __int128)1 << (-shift - 1))) >> -shift;
      }
      if (v > (unsigned __int128)INT64_MAX) return false;
      out = uint64_t(v);
      doubleBits = wide ? b : (uint64_t(exponent - 127 + 1023) << 52) | (mantissa << 29);
    }
    if (bits) *bits = doubleBits;
    if (real) *real = true;
    return true;
  }
  bool boolean(unsigned id, bool &out) const {
    const auto p = object(id);
    if (p.size || (p.type != 0x08 && p.type != 0x09)) return false;
    out = p.type == 0x09;
    return true;
  }
  int dictionary(unsigned id) const {
    const auto p = body(id, 13, 2 * refWidth);
    if (!p.value) return -1;
    for (unsigned at = 0; at < p.size; at += refWidth) {
      const auto ref = read(p.value + at, refWidth);
      if (ref >= count || !object(unsigned(ref)).value) return -1;
    }
    return int(p.size / (2 * refWidth));
  }
  unsigned reference(unsigned id, unsigned index) const {
    const auto p = body(id, 13, 2 * refWidth);
    if (!p.value || index >= p.size / refWidth) return Plist::MaxNodes;
    return unsigned(read(p.value + index * refWidth, refWidth));
  }
  int array(unsigned id) const {
    const auto p = body(id, 10, refWidth);
    return p.value ? int(p.size / refWidth) : -1;
  }
  unsigned element(unsigned id, unsigned index) const {
    const auto p = body(id, 10, refWidth);
    if (!p.value || index >= p.size / refWidth) return Plist::MaxNodes;
    return unsigned(read(p.value + index * refWidth, refWidth));
  }
};

// The options of one frame that change how it is coded. FrameOptions, CodedPicture, PictureReport, ReferencePictures and
// writePictures below are adapted from Sm8750VideoVTEncoder.h (UPSTREAM-low-latency-0102): macOS's low-latency rate control
// (VideoProcessing) runs in software on top of an encoder and chooses the type, the quantiser and the references of every picture.
struct FrameOptions {
  bool key = false, reportPictures = false, nonReference = false, longTerm = false;
  uint32_t qp = 0, temporalId = 0;
  int64_t replaces = -1;   // number of the long-term picture whose slot the new one takes
  int64_t references[4] = {};
  uint32_t referenceCount = 0;
  // HEVC: the place in output order, and the reference picture set as distances back from it.
  static constexpr uint32_t kMaxSet = 16;
  bool hasSet = false;
  uint32_t order = 0, setCount = 0, set[kMaxSet] = {};

  bool keeps(uint32_t pictureOrder) const {
    for (uint32_t i = 0; i < setCount; ++i) if (order - set[i] == pictureOrder) return true;
    return false;
  }
  // 0, or Parameter: not a dictionary with string keys, or a key frame request that is no single boolean.
  int parse(Param param) {
    const PropertyList list(param);
    bool keySeen = false, keyValue = false, ok = true;
    const bool read = each(list, list.top, [&](const char *name, unsigned value) {
      int64_t v = 0;
      const auto is = [&](const char *want) { return !strcmp(name, want); };
      // The string behind kVTEncodeFrameOptionKey_ForceKeyFrame, which is not the constant's name.
      if (is("EncoderForceKeyframe")) {
        ok &= !keySeen && list.boolean(value, keyValue);
        keySeen = true;
      }
      // 3 = IDR, 0 = I, 1 = P, 2 = B. The firmware has no I picture that is not an IDR.
      else if (is("UserFrameType")) { if (list.integer(value, v) && (v == 3 || v == 0)) key = true; }
      else if (is("AttachDPB")) list.boolean(value, reportPictures);
      else if (is("RequestNonReferenceFrame")) list.boolean(value, nonReference);
      else if (is("MarkCurrentFrameAsLTR")) list.boolean(value, longTerm);
      else if (is("FrameNumForLTRToReplace")) list.integer(value, replaces);
      else if (is("SliceQP")) { if (list.integer(value, v) && v >= 1 && v <= 63) qp = uint32_t(v); }
      else if (is("TemporalID")) { if (list.integer(value, v) && v >= 0 && v < kMaxLayers) temporalId = uint32_t(v); }
      else if (is("POCLsb")) { if (list.integer(value, v)) order = uint32_t(v); }
      else if (is("RPSInfo")) parseSet(list, value);
      else if (is("ReferenceL0")) {
        const int n = list.array(value);
        for (int i = 0; i < n && i < 4; ++i)
          each(list, list.element(value, unsigned(i)), [&](const char *k, unsigned number) {
            if (referenceCount < 4 && !strcmp(k, "ReferenceFrameNumDriver") && list.integer(number, v)) references[referenceCount++] = v;
          });
      }
    });
    if (!read || !ok) return Parameter;
    key |= keyValue;
    return 0;
  }

private:
  template <class Fn> static bool each(const PropertyList &list, unsigned id, Fn fn) {
    const int count = list.dictionary(id);
    for (int i = 0; i < count; ++i) {
      char name[80];
      if (!list.isString(list.reference(id, unsigned(i)))) return false;
      if (list.string(list.reference(id, unsigned(i)), name, sizeof name)) fn(name, list.reference(id, unsigned(count + i)));
    }
    return count >= 0;
  }
  void parseSet(const PropertyList &list, unsigned info) {
    int64_t v = 0, count = -1;
    each(list, info, [&](const char *name, unsigned value) {
      // The rate control numbers its sets by length: set n is the last n + 1 pictures.
      if (!strcmp(name, "ShortTermRefPicSetIdx")) {
        if (list.integer(value, v) && v >= 0 && v < kMaxSet) count = v + 1;
        for (uint32_t i = 0; i < kMaxSet; ++i) set[i] = i + 1;
      } else if (!strcmp(name, "RPSData")) {
        each(list, value, [&](const char *k, unsigned data) {
          if (!strcmp(k, "NumNegativePics")) list.integer(data, count);
          else if (!strcmp(k, "DeltaPOCS0Minus1")) {
            const int n = list.array(data);
            uint32_t back = 0;
            for (int i = 0; i < n && i < int(kMaxSet); ++i)
              set[i] = back += list.integer(list.element(data, unsigned(i)), v) ? uint32_t(v) + 1 : 0;
          }
        });
      }
    });
    hasSet = count >= 0 && count <= kMaxSet;
    setCount = hasSet ? uint32_t(count) : 0;
  }
};

struct CodedPicture {
  int32_t number = -1;
  bool reference = false, longTerm = false;
  uint32_t order = 0;
};
struct PictureReport {
  // The coded picture and up to 15 before it, the most an HEVC picture buffer holds.
  static constexpr uint32_t kMax = 16;
  CodedPicture picture[kMax];
  uint32_t count = 0;
  void add(const CodedPicture &p) { if (p.number >= 0 && count < kMax) picture[count++] = p; }
  void push(const CodedPicture &p) {
    if (count < kMax) ++count;
    for (uint32_t i = count - 1; i; --i) picture[i] = picture[i - 1];
    picture[0] = p;
  }
  template <class Fn> void keep(Fn wanted) {
    uint32_t kept = 0;
    for (uint32_t i = 0; i < count; ++i) if (wanted(picture[i])) picture[kept++] = picture[i];
    count = kept;
  }
};

// The pictures the firmware can still predict from: the last reference picture and the long-term slots.
class ReferencePictures {
public:
  // False if the frame asks for a picture that is gone. The rate control then starts again with a key frame.
  bool code(const FrameOptions &o, uint32_t slots, enc::FrameControl &frame, PictureReport &report) {
    if (o.key) {
      const int32_t first = next;
      *this = ReferencePictures{};
      next = first;
    }
    bool useLast = o.key || !o.referenceCount;
    uint32_t mask = 0;
    for (uint32_t i = 0; !o.key && i < o.referenceCount; ++i) {
      if (o.references[i] == last) useLast = true;
      for (uint32_t l = 0; l < slots; ++l) if (slot[l] >= 0 && o.references[i] == slot[l]) mask |= 1u << l;
    }
    if (!useLast && !mask) return false;
    int32_t mark = -1;
    if (o.longTerm && slots) {
      mark = 0;
      for (uint32_t l = 1; l < slots; ++l) if (slot[l] < slot[mark]) mark = int32_t(l);
      for (uint32_t l = 0; o.replaces >= 0 && l < slots; ++l) if (slot[l] == o.replaces) mark = int32_t(l);
    }
    frame.useLtr = useLast ? 0 : mask;
    frame.markLtr = mark;
    const CodedPicture current{next++, !o.nonReference, o.longTerm, o.order};
    // The rate control wants to find every picture here that its own buffer holds: in HEVC those the set names, in H.264
    // all it has not replaced. It predicts from the last one, and only after a loss from an older one.
    if (o.longTerm) marked.keep([&](const CodedPicture &p) { return p.number != o.replaces; });
    if (o.hasSet) recent.keep([&](const CodedPicture &p) { return o.keeps(p.order); });
    report.count = 0;
    report.add(current);
    for (uint32_t i = 0; i < marked.count; ++i) report.add(marked.picture[i]);
    for (uint32_t i = 0; i < recent.count; ++i) report.add(recent.picture[i]);
    if (mark >= 0) slot[mark] = current.number;
    if (!o.nonReference && !o.temporalId) last = current.number;
    if (current.longTerm) marked.push(current);
    else if (current.reference) recent.push(current);
    return true;
  }

private:
  int32_t next = 0, last = -1, slot[enc::kMaxLtr] = {-1, -1};
  PictureReport marked, recent;   // since the last key frame, the newest first
};

// ------------------------------------------------------------------ the per-format surface (ANALYSIS.md 4.2)
// A VT profile-level name with the HFI payload it selects. The AVC names are
// 27.3's own H264_* vocabulary (profile AutoLevel strings plus the level-specific
// strings its encoders carry); the HFI side is the V4L2 menu enum.
struct ProfileLevel {
  const char *name;
  uint32_t profile, level;
};
inline uint32_t autoLevel(uint32_t w, uint32_t h, uint32_t fps)
{
  // HFI_H264_LEVEL_* enums (Linux iris_hfi_gen2_defines.h) & ITU-T H.264 Table A-1:
  // L3.1=9, L4.0=11, L4.2=13, L5.1=15, L5.2=16 (MaxMBPS 2,073,600), L6.0=17 (4K120).
  const uint64_t mbs = ((uint64_t(w) + 15) / 16) * ((uint64_t(h) + 15) / 16);
  const uint64_t mbps = mbs * (fps ? fps : 30);
  if (mbs <= 3600 && mbps <= 108000) return 9;     // Level 3.1 (720p30)
  if (mbs <= 8192 && mbps <= 245760) return 11;    // Level 4.0 (1080p30)
  if (mbs <= 8704 && mbps <= 522240) return 13;    // Level 4.2 (1080p60)
  if (mbs <= 36864 && mbps <= 983040) return 15;   // Level 5.1 (4K30)
  if (mbs <= 36864 && mbps <= 2073600) return 16;  // Level 5.2 (4K60)
  return 17;                                       // Level 6.0 (4K120)
}

inline uint32_t autoHevcLevel(uint32_t w, uint32_t h, uint32_t fps)
{
  // HFI HEVC level indices matching Sm8750VideoHEVC.h level():
  // L3.1=4, L4.0=5, L4.1=6, L5.0=7, L5.1=8, L5.2=9.
  const uint64_t px = uint64_t(w) * uint64_t(h);
  const uint64_t pps = px * (fps ? fps : 30);
  if (px <= 983040ull && pps <= 33423360ull) return 4;   // Level 3.1 (720p30)
  if (px <= 2228224ull && pps <= 66846720ull) return 5;  // Level 4.0 (1080p30)
  if (px <= 2228224ull && pps <= 133693440ull) return 6; // Level 4.1 (1080p60)
  if (px <= 8912896ull && pps <= 267386880ull) return 7; // Level 5.0 (4K30)
  if (px <= 8912896ull && pps <= 534773760ull) return 8; // Level 5.1 (4K60)
  return 9;                                              // Level 5.2
}

constexpr uint32_t AutoLevel = UINT32_MAX;
constexpr ProfileLevel AvcProfileLevels[] = {
  {"H264_Baseline_AutoLevel", AvcBaseline, AutoLevel},
  {"H264_Baseline_1_3", AvcBaseline, AvcLevel13},
  {"H264_Baseline_3_0", AvcBaseline, AvcLevel30},
  {"H264_Baseline_3_1", AvcBaseline, AvcLevel31},
  {"H264_Baseline_3_2", AvcBaseline, AvcLevel32},
  {"H264_Baseline_4_0", AvcBaseline, AvcLevel40},
  {"H264_Baseline_4_1", AvcBaseline, AvcLevel41},
  {"H264_Baseline_4_2", AvcBaseline, AvcLevel42},
  {"H264_Baseline_5_0", AvcBaseline, Level50},
  {"H264_Baseline_5_1", AvcBaseline, AvcLevel51},
  {"H264_Baseline_5_2", AvcBaseline, AvcLevel52},
  {"H264_ConstrainedBaseline_AutoLevel", AvcConstrainedBaseline, AutoLevel},
  {"H264_Main_AutoLevel", AvcMain, AutoLevel},
  {"H264_Main_3_0", AvcMain, AvcLevel30},
  {"H264_Main_3_1", AvcMain, AvcLevel31},
  {"H264_Main_3_2", AvcMain, AvcLevel32},
  {"H264_Main_4_0", AvcMain, AvcLevel40},
  {"H264_Main_4_1", AvcMain, AvcLevel41},
  {"H264_Main_4_2", AvcMain, AvcLevel42},
  {"H264_Main_5_0", AvcMain, Level50},
  {"H264_Main_5_1", AvcMain, AvcLevel51},
  {"H264_Main_5_2", AvcMain, AvcLevel52},
  {"H264_High_AutoLevel", AvcHigh, AutoLevel},
  {"H264_High_3_0", AvcHigh, AvcLevel30},
  {"H264_High_3_1", AvcHigh, AvcLevel31},
  {"H264_High_3_2", AvcHigh, AvcLevel32},
  {"H264_High_4_0", AvcHigh, AvcLevel40},
  {"H264_High_4_1", AvcHigh, AvcLevel41},
  {"H264_High_4_2", AvcHigh, AvcLevel42},
  {"H264_High_5_0", AvcHigh, Level50},
  {"H264_High_5_1", AvcHigh, AvcLevel51},
  {"H264_High_5_2", AvcHigh, AvcLevel52},
  {"H264_ConstrainedHigh_AutoLevel", AvcConstrainedHigh, AutoLevel},
};
constexpr unsigned AvcProfileLevelCount = sizeof AvcProfileLevels / sizeof AvcProfileLevels[0];
constexpr ProfileLevel HevcProfileLevels[] = {
  {"HEVC_Main_AutoLevel", HevcMain, AutoLevel},
  {"HEVC_MainStill_AutoLevel", HevcMainStill, AutoLevel},
  // Main10 joins only behind the live 10-bit gate (piano_video_enc_10bit).
  {"HEVC_Main10_AutoLevel", HevcMain10, AutoLevel},
};
constexpr unsigned HevcProfileLevelCount = 2;   // without Main10

// Accept explicit HEVC levels as well as the SDK AutoLevel inventory: the low-latency rate control names every level of
// H.265 table A.8.
constexpr ProfileLevel FixedHevcLevels[] = {
  {"HEVC_Main_1_0", HevcMain, 0}, {"HEVC_Main_2_0", HevcMain, 1}, {"HEVC_Main_2_1", HevcMain, 2}, {"HEVC_Main_3_0", HevcMain, 3}, {"HEVC_Main_3_1", HevcMain, 4},
  {"HEVC_Main_4_0", HevcMain, 5}, {"HEVC_Main_4_1", HevcMain, 6}, {"HEVC_Main_5_0", HevcMain, 7}, {"HEVC_Main_5_1", HevcMain, 8}, {"HEVC_Main_5_2", HevcMain, 9},
  {"HEVC_Main_6_0", HevcMain, 10}, {"HEVC_Main_6_1", HevcMain, 11}, {"HEVC_Main_6_2", HevcMain, 12},
  {"HEVC_Main10_1_0", HevcMain10, 0}, {"HEVC_Main10_2_0", HevcMain10, 1}, {"HEVC_Main10_2_1", HevcMain10, 2}, {"HEVC_Main10_3_0", HevcMain10, 3}, {"HEVC_Main10_3_1", HevcMain10, 4},
  {"HEVC_Main10_4_0", HevcMain10, 5}, {"HEVC_Main10_4_1", HevcMain10, 6}, {"HEVC_Main10_5_0", HevcMain10, 7}, {"HEVC_Main10_5_1", HevcMain10, 8}, {"HEVC_Main10_5_2", HevcMain10, 9},
  {"HEVC_Main10_6_0", HevcMain10, 10}, {"HEVC_Main10_6_1", HevcMain10, 11}, {"HEVC_Main10_6_2", HevcMain10, 12},
};
// With no client ProfileLevel, use AVC High or HEVC Main at the picture's level.
constexpr unsigned AvcDefaultProfileLevel = [] {
  for (unsigned i = 0; i < AvcProfileLevelCount; ++i)
    if (!__builtin_strcmp(AvcProfileLevels[i].name, "H264_High_AutoLevel")) return i;
  return 0u;
}();

constexpr unsigned defaultProfileLevel(uint32_t codec)
{
  return codec == enc::CodecEncodeAvc ? AvcDefaultProfileLevel : 0u;
}

inline unsigned profileLevelCount(const enc::Settings &s)
{
  return s.codec == enc::CodecEncodeAvc
           ? AvcProfileLevelCount
           : HevcProfileLevelCount + unsigned(tenBitLane());
}
inline const ProfileLevel &profileLevel(const enc::Settings &s, unsigned i)
{
  return s.codec == enc::CodecEncodeAvc ? AvcProfileLevels[i]
         : tenBitLane() || i < HevcProfileLevelCount ? HevcProfileLevels[i] : HevcProfileLevels[HevcProfileLevelCount];
}

inline int inventoryEntry(Plist &p, bool hevc = false)
{
  const enc::Settings codecSetting{.codec = hevc ? enc::CodecEncodeHevc : enc::CodecEncodeAvc};
  int profiles[40];
  unsigned count = 0;
  for (; count < profileLevelCount(codecSetting) && count < 40; ++count)
    profiles[count] = p.string(profileLevel(codecSetting, count).name);
  const int hostID = p.string(hevc ? HevcHostID : HostID);
  const int keys[] = {p.string("VTCodecType"), p.string("VTRating"), p.string("VTSupportedProfileArray"),
                      p.string("VTCodecName"), p.string("CMClassImplementationName"), p.string("CMClassImplementationID"),
                      p.string("VTHostEncoderID")};
  const int values[] = {p.integer(hevc ? cc("hvc1") : cc("avc1")), p.integer(400), p.array(profiles, count),
                        p.string(hevc ? (tenBitLane() ? "HEVC Main (8/10-bit)" : "HEVC Main (8-bit)") : "H.264"),
                        p.string(hevc ? "PianoVideo native HEVC encoder" : "PianoVideo native AVC encoder"),
                        hostID, hostID};
  return p.dict(keys, values, sizeof keys / sizeof *keys);
}

// Application property contract. VideoToolbox sets these after StartSession,
// so a refusal here cannot fall back to the software encoder: accept every
// value the native session honours (hints included) and refuse the rest.
// Values are kept as the client sent them; the native settings are derived.
constexpr uint32_t DefaultBitrate = 2000000;

// The CoreVideo colour names the client gave its content, "" when it gave none.
struct ColorNames {
  char primaries[32] = {}, transfer[32] = {}, matrix[32] = {};
  char *name(unsigned i) { return i == 0 ? primaries : i == 1 ? transfer : matrix; }
  const char *name(unsigned i) const { return i == 0 ? primaries : i == 1 ? transfer : matrix; }
};

struct Hints {
  uint32_t width = 0, height = 0;   // esta supplies the dimensions used for AutoLevel
  uint32_t bitrate = DefaultBitrate; // AverageBitRate target, bit/s, 0 = the encoder's choice
  uint32_t fpsMilli = 30000;         // ExpectedFrameRate x 1000
  uint32_t interval = 9;             // MaxKeyFrameInterval, 0 = no limit
  uint32_t intervalMs = 0;           // MaxKeyFrameIntervalDuration, 0 = no limit
  int32_t frameDelay = -1;           // MaxFrameDelayCount, -1 = unset (the stream never reorders; the hint is echoed)
  uint32_t cbrRate = 0;              // ConstantBitRate target, bit/s (CBR when set)
  uint32_t qualityPct = 0;           // Quality x 100, 0..100 (CQ when set)
  uint64_t fpsBits = 0, durationBits = 0, cbrBits = 0, qualityBits = 0; // client reals, echoed exactly
  bool fpsReal = false, durationReal = false, cbrReal = false, qualityReal = false, qualitySet = false;
  bool realTime = false, reorder = false, temporal = true, speed = false;
  bool clientControl = false, longTerm = false;   // the client is the low-latency rate control
  uint32_t layers = 0;                            // NumberOfTemporalLayers, 0 = unset
  uint64_t limitBytes = 0, limitBits = 0;   // DataRateLimits: the tightest pair, its seconds as the client's real
  uint32_t limitMs = 0;
  bool limitReal = false;
  ColorNames color;
  const ProfileLevel *profile = nullptr;   // entry in the static codec tables
};

enum class Kind : uint8_t { BitRate, FrameRate, Interval, IntervalDuration, FrameDelay, Profile, Reorder, Temporal, RealTime,
                            Entropy, Primaries, Transfer, Matrix, FieldCount, Hardware, ConstantBitRate, Quality,
                            DataRateLimits, Speed, ClientControl, LongTerm, Layers };
struct Property {
  const char *name;
  Kind kind;
};
inline constexpr Property Properties[] = {
  {"AverageBitRate", Kind::BitRate}, {"ExpectedFrameRate", Kind::FrameRate},
  {"MaxKeyFrameInterval", Kind::Interval}, {"MaxKeyFrameIntervalDuration", Kind::IntervalDuration},
  {"ProfileLevel", Kind::Profile}, {"AllowFrameReordering", Kind::Reorder},
  {"AllowTemporalCompression", Kind::Temporal}, {"RealTime", Kind::RealTime},
  {"H264EntropyMode", Kind::Entropy}, {"ColorPrimaries", Kind::Primaries},
  {"TransferFunction", Kind::Transfer}, {"YCbCrMatrix", Kind::Matrix},
  {"FieldCount", Kind::FieldCount}, {"UsingHardwareAcceleratedVideoEncoder", Kind::Hardware},
  {"ConstantBitRate", Kind::ConstantBitRate}, {"Quality", Kind::Quality},
  {"DataRateLimits", Kind::DataRateLimits}, {"PrioritizeEncodingSpeedOverQuality", Kind::Speed},
  {"MaxFrameDelayCount", Kind::FrameDelay},
  // The low-latency rate control's. VideoToolbox passes on only what the supported-property dictionary lists, and the rate
  // control goes on without what is refused.
  {"EnableUserRefForFacetime", Kind::ClientControl}, {"UseLongTermReference", Kind::LongTerm},
  {"NumberOfTemporalLayers", Kind::Layers}
};
constexpr unsigned PropertyCount = sizeof Properties / sizeof *Properties;
static_assert(PropertyCount <= 32);   // emul keeps one bit per key
constexpr const char *Bt709 = "ITU_R_709_2", *Bt2020 = "ITU_R_2020";
// The HDR transfer strings (the values of CoreVideo's kCVImageBufferTransferFunction_SMPTE_ST_2084_PQ and
// _ITU_R_2100_HLG) and the HFI payload each selects on the 10-bit HEVC lane.
struct TransferName { const char *name; uint32_t hfi; };
constexpr TransferName HdrTransfers[] = {{"SMPTE_ST_2084_PQ", TransferPq}, {"ITU_R_2100_HLG", TransferHlg}};

inline bool hevcSettings(const enc::Settings &s) { return s.codec == enc::CodecEncodeHevc; }
inline uint32_t maxBitrate(const enc::Settings &s) { return enc::maxHfiBitrate(s.codec, s.profile); }
inline bool available(const Property &p, const enc::Settings &s)
{
  return p.kind != Kind::Entropy || !hevcSettings(s);
}

inline unsigned property(const char *name)
{
  for (unsigned i = 0; i < PropertyCount; ++i)
    if (!strcmp(name, Properties[i].name)) return i;
  return PropertyCount;
}

// The session runs at the client's frame rate. Non-integral hints (29.97)
// run at the nearest integral rate, exactly as the fixed 30 fps sessions did;
// the FRAME_RATE property and the per-frame RC budget follow that rate. The key
// is a hint (VTCompressionProperties.h): a 120 Hz client gets the fastest rate the core has.
inline uint32_t derivedFps(const Hints &h)
{
  const uint32_t fps = uint32_t((uint64_t(h.fpsMilli) + 500) / 1000);
  return fps < enc::kMinFps ? enc::kMinFps : fps > enc::kMaxFps ? enc::kMaxFps : fps;
}
// The RC table over the wire (VTCompressionProperties.h): ConstantBitRate and
// AverageBitRate are incompatible (VT refuses the combination); a staged
// ConstantBitRate wins the lane, then Quality (CQ), then plain VBR.
// The low-latency rate control decides every picture itself.
inline uint32_t stagedRc(const Hints &h) { return h.clientControl ? enc::RcOff : h.cbrRate ? enc::RcCbrCfr : h.qualitySet ? enc::RcCq : enc::RcVbrCfr; }
inline uint64_t effectiveGop(const Hints &h)
{
  if (!h.temporal) return 1;
  if (h.clientControl) return enc::kClientGop;
  uint64_t gop = h.interval ? h.interval : 300;
  if (h.intervalMs) {
    const uint64_t frames = uint64_t(h.intervalMs) * h.fpsMilli / 1000000;
    if (frames < gop) gop = frames ? frames : 1;
  }
  return gop > enc::kMaxGop ? enc::kMaxGop : gop;
}
// The HDR container the native stream can describe: PQ or HLG in BT.2020, on the 10-bit HEVC lane. Every other
// description travels in the sample's format description alone.
inline uint32_t hdrTransfer(const ColorNames &c)
{
  if ((*c.primaries && strcmp(c.primaries, Bt2020)) || (*c.matrix && strcmp(c.matrix, Bt2020))) return 0;
  for (const auto &t : HdrTransfers)
    if (!strcmp(c.transfer, t.name)) return t.hfi;
  return 0;
}
inline void derive(const Hints &h, enc::Settings &s)
{
  s.fps = derivedFps(h);
  s.rc = stagedRc(h);
  s.fastCq = h.realTime || h.speed;
  s.quality = h.qualitySet ? h.qualityPct : 0;
  s.ltrCount = h.clientControl && h.longTerm ? enc::kMaxLtr : 0;
  s.layers = h.clientControl ? h.layers : 0;
  const auto &pl = h.profile ? *h.profile : profileLevel(s, defaultProfileLevel(s.codec));
  s.profile = pl.profile;
  s.level = pl.level != AutoLevel ? pl.level : hevcSettings(s) ? autoHevcLevel(h.width, h.height, s.fps)
                                                               : autoLevel(h.width, h.height, s.fps);
  s.tenBit = hevcSettings(s) && s.profile == enc::HevcMain10;
  s.transfer = s.tenBit ? hdrTransfer(h.color) : 0;
  s.primaries = s.transfer ? enc::PrimariesBt2020 : 0;
  s.matrixCoeff = s.transfer ? enc::MatrixBt2020NonConstant : 0;
  s.gop = uint32_t(effectiveGop(h));
  // The target meets the client's data rate limit, then the range the core can program.
  uint64_t target = h.cbrRate ? h.cbrRate : h.bitrate ? h.bitrate : DefaultBitrate;
  if (h.limitMs && h.limitBytes <= UINT64_MAX / 8000) {
    const uint64_t limit = h.limitBytes * 8000 / h.limitMs;
    if (limit < target) target = limit;
  }
  s.bitrate = target < enc::kMinBitrate ? enc::kMinBitrate : target > maxBitrate(s) ? maxBitrate(s) : uint32_t(target);
  s.peak = s.rc == enc::RcCbrCfr ? s.bitrate : 0;
}

inline int propertyValue(Plist &p, const Property &item, const enc::Settings &s, const Hints &h, int &error)
{
  error = 0;
  switch (item.kind) {
  case Kind::BitRate: return p.integer(h.bitrate);
  case Kind::FrameRate: return h.fpsReal ? p.real(h.fpsBits) : p.integer(h.fpsMilli / 1000);
  case Kind::Interval: return p.integer(h.interval);
  case Kind::IntervalDuration: return h.durationReal ? p.real(h.durationBits) : p.integer(h.intervalMs / 1000);
  case Kind::FrameDelay: return p.integer(h.frameDelay);
  case Kind::Profile: {
    return p.string(h.profile ? h.profile->name : profileLevel(s, defaultProfileLevel(s.codec)).name);
  }
  case Kind::Reorder: return p.boolean(h.reorder);
  case Kind::Temporal: return p.boolean(h.temporal);
  case Kind::RealTime: return p.boolean(h.realTime);
  case Kind::Entropy: return p.string(entropyCabac(s.codec, s.profile) ? "CABAC" : "CAVLC");
  case Kind::Primaries: case Kind::Transfer: case Kind::Matrix: {
    const char *name = h.color.name(unsigned(item.kind) - unsigned(Kind::Primaries));
    if (!*name) { error = Unsupported; return -1; }
    return p.string(name);
  }
  case Kind::FieldCount: return p.integer(1);
  case Kind::Hardware: return p.boolean(true);
  case Kind::ConstantBitRate: return h.cbrReal ? p.real(h.cbrBits) : p.integer(h.cbrRate);
  case Kind::Quality: return h.qualityReal ? p.real(h.qualityBits) : p.integer(h.qualityPct);
  case Kind::Speed: return p.boolean(h.speed);
  case Kind::ClientControl: return p.boolean(h.clientControl);
  case Kind::LongTerm: return p.boolean(h.longTerm);
  case Kind::Layers: return p.integer(h.layers ? h.layers : 1);
  case Kind::DataRateLimits: {
    if (!h.limitMs) { error = Unsupported; return -1; }
    const int pair[] = {p.integer(int64_t(h.limitBytes)), h.limitReal ? p.real(h.limitBits) : p.integer(h.limitMs / 1000)};
    return p.array(pair, 2);
  }
  }
  return -1;
}

inline int propertyDictionary(Plist &p, const enc::Settings &s, const Hints &h, bool supported)
{
  int keys[PropertyCount], values[PropertyCount];
  unsigned count = 0;
  const int typeKey = supported ? p.string("PropertyType") : -1, accessKey = supported ? p.string("ReadWriteStatus") : -1;
  const int minKey = supported ? p.string("SupportedValueMinimum") : -1, maxKey = supported ? p.string("SupportedValueMaximum") : -1;
  const int listKey = supported ? p.string("SupportedValueList") : -1;
  const int number = supported ? p.string("Number") : -1, boolean = supported ? p.string("Boolean") : -1;
  const int enumeration = supported ? p.string("Enumeration") : -1;
  const int readWrite = supported ? p.string("ReadWrite") : -1, readOnly = supported ? p.string("ReadOnly") : -1;
  for (unsigned i = 0; i < PropertyCount; ++i) {
    const auto &item = Properties[i];
    if (!available(item, s)) continue;
    const bool numeric = item.kind <= Kind::IntervalDuration || item.kind == Kind::FrameDelay ||
                         item.kind == Kind::ConstantBitRate || item.kind == Kind::Quality;
    if (!supported) {
      // esav: the numeric settings a multi-pass or resumed session restores.
      if (!numeric) continue;
      int error = 0;
      keys[count] = p.string(item.name);
      values[count++] = propertyValue(p, item, s, h, error);
      continue;
    }
    keys[count] = p.string(item.name);
    const int access = item.kind == Kind::Hardware ? readOnly : readWrite;
    if (numeric || item.kind == Kind::FieldCount || item.kind == Kind::Layers) {
      int64_t lo = 1, hi = 1;
      switch (item.kind) {
      case Kind::BitRate: case Kind::ConstantBitRate: lo = enc::kMinBitrate; hi = maxBitrate(s); break;
      case Kind::FrameRate: lo = enc::kMinFps; hi = enc::kMaxFps; break;
      case Kind::Interval: lo = 0; hi = INT32_MAX; break;
      case Kind::IntervalDuration: lo = 0; hi = UINT32_MAX / 1000; break;
      case Kind::FrameDelay: lo = -1; hi = 64; break;
      case Kind::Layers: hi = enc::kMaxLayers; break;
      case Kind::Quality: lo = 0; hi = enc::kMaxQuality; break;
      default: break;
      }
      const int names[] = {typeKey, accessKey, minKey, maxKey};
      const int fields[] = {number, access, p.integer(lo), p.integer(hi)};
      values[count++] = p.dict(names, fields, 4);
    } else if (item.kind == Kind::DataRateLimits || (item.kind >= Kind::Primaries && item.kind <= Kind::Matrix)) {
      values[count++] = p.dict(&accessKey, &access, 1);   // an array, or any CoreVideo name: VT has no type for either
    } else if (item.kind == Kind::Reorder || item.kind == Kind::Temporal || item.kind == Kind::RealTime ||
               item.kind == Kind::Speed || item.kind == Kind::Hardware ||
               item.kind == Kind::ClientControl || item.kind == Kind::LongTerm) {
      const int names[] = {typeKey, accessKey};
      const int fields[] = {boolean, access};
      values[count++] = p.dict(names, fields, 2);
    } else {
      int allowed[64];
      unsigned n = 0;
      if (item.kind == Kind::Profile)
        for (; n < profileLevelCount(s) && n < 64; ++n) allowed[n] = p.string(profileLevel(s, n).name);
      else {
        allowed[n++] = p.string("CABAC");
        if (!entropyCabac(s.codec, s.profile)) allowed[n++] = p.string("CAVLC");
      }
      const int names[] = {typeKey, accessKey, listKey};
      const int fields[] = {enumeration, access, p.array(allowed, n)};
      values[count++] = p.dict(names, fields, 3);
    }
  }
  return p.dict(keys, values, count);
}

// A running stream takes a new rate and key frame distance (piano_video_native_encoder_retune); the rest is its own.
inline bool sameStream(const enc::Settings &a, const enc::Settings &b)
{
  return a.rc == b.rc && a.quality == b.quality && a.profile == b.profile && a.level == b.level && a.tenBit == b.tenBit &&
         a.transfer == b.transfer && a.ltrCount == b.ltrCount && a.layers == b.layers;
}

// Stage one value; s and h change only when it is accepted. Once `started`, s describes the running stream and is
// read by its worker: a value that would need another stream is read-only, every other one only updates h.
inline int setProperty(unsigned index, const PropertyList &value, unsigned id, enc::Settings &s, Hints &h, bool started)
{
  if (index >= PropertyCount || !available(Properties[index], s)) return Unsupported;
  const auto kind = Properties[index].kind;
  if (kind == Kind::Hardware) return ReadOnly;
  auto staged = h;
  char text[48];
  bool flag = false;
  uint64_t scaled = 0, bits = 0;
  bool real = false;
  // Rates and intervals past what the core can program are met by the nearest one it has (derive).
  const auto saturated = [&] { return scaled > UINT32_MAX ? UINT32_MAX : uint32_t(scaled); };
  switch (kind) {
  case Kind::BitRate:
    if (!value.number(id, 1, scaled)) return Parameter;
    if (staged.cbrRate) return Unsupported;   // incompatible with ConstantBitRate (VTCompressionProperties.h)
    staged.bitrate = saturated();
    break;
  case Kind::FrameRate:
    if (!value.number(id, 1000, scaled, &bits, &real) || !scaled) return Parameter;
    staged.fpsMilli = saturated();
    staged.fpsBits = bits;
    staged.fpsReal = real;
    break;
  case Kind::Interval:
    if (!value.number(id, 1, scaled)) return Parameter;
    staged.interval = saturated();
    break;
  case Kind::IntervalDuration:
    if (!value.number(id, 1000, scaled, &bits, &real)) return Parameter;
    staged.intervalMs = saturated();
    staged.durationBits = bits;
    staged.durationReal = real;
    break;
  case Kind::FrameDelay: {
    int64_t delay = 0;
    if (value.integer(id, delay)) {
      if (delay < -1) return Parameter;
      staged.frameDelay = int32_t(delay > 64 ? 64 : delay);
    } else {
      if (!value.number(id, 1, scaled)) return Parameter;
      staged.frameDelay = int32_t(scaled > 64 ? 64 : scaled);
    }
    break;
  }
  case Kind::Profile: {
    if (!value.string(id, text, sizeof text)) return Parameter;
    staged.profile = nullptr;
    for (unsigned i = 0; i < profileLevelCount(s); ++i)
      if (!strcmp(text, profileLevel(s, i).name)) staged.profile = &profileLevel(s, i);
    if (!staged.profile && hevcSettings(s))
      for (const auto &p : FixedHevcLevels)
        if (!strcmp(text, p.name) && (p.profile != HevcMain10 || tenBitLane())) staged.profile = &p;
    if (!staged.profile) return Parameter;
    break;
  }
  case Kind::ConstantBitRate:
    if (!value.number(id, 1, scaled, &bits, &real)) return Parameter;
    staged.cbrRate = saturated();
    staged.cbrBits = bits;
    staged.cbrReal = real;
    break;
  case Kind::Quality:
    if (!value.number(id, 100, scaled, &bits, &real) || scaled > enc::kMaxQuality) return Parameter;
    staged.qualityPct = uint32_t(scaled);
    staged.qualityBits = bits;
    staged.qualityReal = real;
    staged.qualitySet = true;
    break;
  case Kind::DataRateLimits: {
    // Pairs of bytes and seconds, each a limit of its own. The tightest one is kept.
    const int count = value.array(id);
    if (count < 0 || count % 2) return Parameter;
    staged.limitMs = 0;
    for (int i = 0; i < count; i += 2) {
      uint64_t ms = 0;
      if (!value.number(value.element(id, unsigned(i)), 1, scaled) || !scaled ||
          !value.number(value.element(id, unsigned(i + 1)), 1000, ms, &bits, &real) || !ms || ms > UINT32_MAX) return Parameter;
      if (staged.limitMs && (unsigned __int128)(scaled) * staged.limitMs >= (unsigned __int128)(staged.limitBytes) * ms) continue;
      staged.limitBytes = scaled;
      staged.limitMs = uint32_t(ms);
      staged.limitBits = bits;
      staged.limitReal = real;
    }
    break;
  }
  case Kind::Layers:
    if (!value.number(id, 1, scaled) || !scaled || scaled > enc::kMaxLayers) return Parameter;
    staged.layers = uint32_t(scaled);
    break;
  case Kind::ClientControl: case Kind::LongTerm:
    if (!value.boolean(id, flag)) return Parameter;
    (kind == Kind::LongTerm ? staged.longTerm : staged.clientControl) = flag;
    break;
  case Kind::Reorder: case Kind::Temporal: case Kind::RealTime: case Kind::Speed:
    if (!value.boolean(id, flag)) return Parameter;
    // Reordering is a permission: the native stream never reorders (B0), which
    // satisfies both values. Temporal compression off means all-IDR.
    (kind == Kind::Reorder ? staged.reorder : kind == Kind::Temporal ? staged.temporal
     : kind == Kind::Speed ? staged.speed : staged.realTime) = flag;
    break;
  case Kind::Entropy: {
    if (!value.string(id, text, sizeof text)) return Parameter;
    // The entropy rule: CABAC by default; a Baseline profile may also pick CAVLC
    // (checked against the profile staged in this batch).
    const bool cavlc = !strcmp(text, "CAVLC");
    if (!cavlc && strcmp(text, "CABAC")) return Parameter;
    if (cavlc && staged.profile && entropyCabac(s.codec, s.profile)) return Parameter;
    break;
  }
  case Kind::Primaries: case Kind::Transfer: case Kind::Matrix:
    // The names describe the client's pixels and are never converted, so every one is kept as given.
    if (!value.string(id, staged.color.name(unsigned(kind) - unsigned(Kind::Primaries)), sizeof staged.color.primaries))
      return Parameter;
    break;
  case Kind::FieldCount:
    if (!value.number(id, 1, scaled) || scaled != 1) return Parameter;
    break;
  case Kind::Hardware:
    return ReadOnly;
  }
  auto native = s;
  derive(staged, native);
  // Live FPS hints can change the GOP, but the current SPS keeps its AutoLevel.
  if (started && (!staged.profile || staged.profile->level == AutoLevel) &&
      (!h.profile || h.profile->level == AutoLevel)) native.level = s.level;
  if (!enc::admitted(native)) return Parameter;
  if (started) {
    if (!sameStream(native, s)) return ReadOnly;
  } else s = native;
  h = staged;
  return 0;
}

// esta: check the session envelope. Narrow admits active 1920x1080.
// AVC and HEVC both carry DCI 4K, including 2176 coded HEVC rows.
inline int admitDimensions(uint32_t codec, uint32_t w, uint32_t h, bool wide, enc::Geometry &out)
{
  if (!enc::admittedDimension(codec, w, h)) return Parameter;
  if (w > enc::kStage1MaxWidth || h > enc::kStage1MaxHeight) return Parameter;   // stage 1's arena policy
  enc::Geometry g;
  if (!g.configure(w, h, codec)) return Parameter;
  const bool narrow = w <= enc::kNarrowWidth && h <= enc::kNarrowHeight;
  if (!narrow && !wide) return Busy;   // -12915: VideoToolbox falls back to software for this size
  out = g;
  return 0;
}

// A 4 KiB PlaneAlignment here forces VTPixelTransfer to copy ordinary 0x200-offset
// sources. The direct path checks the actual locked allocation independently.
inline int attributes(Plist &p, uint32_t width, uint32_t height, bool tenBit = false, bool hevc10 = false)
{
  int supported[6];
  unsigned n = 0;
  if (tenBit) {
    supported[n++] = p.integer(kX420);
    supported[n++] = p.integer(kXF20);
  }
  supported[n++] = p.integer(k420v);
  supported[n++] = p.integer(k420f);
  if (!tenBit) {
    supported[n++] = p.integer(kf420);
    supported[n++] = p.integer(kBgra);
    if (hevc10) {
      supported[n++] = p.integer(kX420);
      supported[n++] = p.integer(kXF20);
    }
  }
  const int keys[] = {p.string("Width"), p.string("Height"), p.string("PixelFormatType"),
                      p.string("BytesPerRowAlignment"), p.string("IOSurfaceProperties")};
  const int values[] = {p.integer(width), p.integer(height), p.array(supported, n),
                        p.integer(16), p.dict(nullptr, nullptr, 0)};
  return p.dict(keys, values, 5);
}

class Atoms {
  uint8_t *out;
  uint32_t cap, len = 0;
  bool good = true;
public:
  Atoms(uint8_t *p, uint32_t n) : out(p), cap(n) {}
  uint32_t size() const { return good ? len : 0; }
  uint32_t begin(uint32_t type) {
    uint32_t at = len;
    if (skip(8)) put32(out + at + 4, type);
    return at;
  }
  bool skip(uint32_t n) {
    if (!good || n > cap - len) return good = false;
    len += n;
    return true;
  }
  void end(uint32_t at) {
    if (good) put32(out + at, len - at);
  }
  void atom(uint32_t type, const void *p, uint32_t n) {
    const auto at = begin(type);
    if (skip(n)) memcpy(out + len - n, p, n);
    end(at);
  }
  void plist(uint32_t type, const Plist &p, int top) {
    const auto at = begin(type);
    if (good) {
      const auto n = p.write(top, out + len, cap - len);
      if (!n) good = false;
      else len += n;
    }
    end(at);
  }
};
inline void little(uint8_t *p, uint64_t value, unsigned bytes)
{
  for (unsigned i = 0; i < bytes; ++i) p[i] = uint8_t(value >> (8 * i));
}

constexpr uint32_t SamplePrefix = 120; // sbuf + stia, nsmp, ssiz and sdat headers
constexpr uint32_t PicturesCapacity = 16384; // the longest list of coded pictures takes 14.5 KiB
constexpr uint32_t SampleCapacity = enc::AvcFraming::MaxAvcc + 8192 + PicturesCapacity;
constexpr uint32_t HevcSampleCapacity = enc::HevcFraming::MaxHvcc + 8192 + PicturesCapacity;

// kVTSampleAttachment_GetDPB, without which the low-latency rate control drops the sample. It finds the pictures of its
// own list here by number and type, reads one more than NumberOfReferenceFrames (the coded picture itself), and needs
// the three dictionaries to exist, which describe data and buffers that stay in the firmware. VideoToolbox's reader
// refuses a sample with an empty dictionary (-12893), so each says so in one entry: no data, and no surface.
__attribute__((noinline)) inline void writePictures(Atoms &a, Plist &p, const PictureReport &r)
{
  const auto named = [&](const char *key) {
    const auto pair = a.begin(cc("keyv"));
    p.reset();
    a.plist(cc("strk"), p, p.string(key));
    return pair;
  };
  const auto number = [&](const char *key, int64_t value) {
    const auto pair = named(key);
    p.reset();
    a.plist(cc("nmbv"), p, p.integer(value));
    a.end(pair);
  };
  const auto entry = named("DecodedPictureBuffer"), held = a.begin(cc("dict"));
  const auto frames = named("DPBReferenceFrames"), list = a.begin(cc("aray"));
  for (uint32_t i = 0; i < r.count; ++i) {
    const auto &picture = r.picture[i];
    const auto one = a.begin(cc("dict"));
    number("FrameNumber", picture.number);
    number("ReferenceType", picture.longTerm ? 2 : picture.reference ? 1 : 0);
    static constexpr const char *kNone[][2] = {{"SWRCMetaData", "Reserved"}, {"OriginalBuffer", "IOSurfaceID"},
                                               {"RVRABuffer", "IOSurfaceID"}};
    for (const auto &none : kNone) {
      const auto pair = named(none[0]), empty = a.begin(cc("dict"));
      number(none[1], 0);
      a.end(empty);
      a.end(pair);
    }
    a.end(one);
  }
  a.end(list);
  a.end(frames);
  number("NumberOfReferenceFrames", int64_t(r.count) - 1);
  a.end(held);
  a.end(entry);
}

__attribute__((noinline)) inline uint32_t writeSample(uint8_t *out, uint32_t cap, enc::FramedSample payload, uint32_t codec,
                            const uint8_t *config, uint32_t configBytes, Time pts, Time dur, Plist &p,
                            uint32_t width, uint32_t height, const ColorNames &color, const PictureReport *pictures)
{
  if (!payload.bytes || !configBytes) return 0;
  Atoms a(out, cap);
  const auto sbuf = a.begin(cc("sbuf"));
  uint8_t timing[72];
  const Time times[] = {dur, pts, pts}; // B0
  for (unsigned i = 0; i < 3; ++i) {
    auto *t = timing + i * 24;
    little(t, uint64_t(times[i].value), 8);
    little(t + 8, uint32_t(times[i].scale), 4);
    little(t + 12, times[i].flags, 4);
    little(t + 16, uint64_t(times[i].epoch), 8);
  }
  a.atom(cc("stia"), timing, sizeof timing);
  const uint8_t one[] = {1, 0, 0, 0};
  uint8_t length[4];
  little(length, payload.bytes, 4);
  a.atom(cc("nsmp"), one, 4);
  a.atom(cc("ssiz"), length, 4);
  const auto data = a.begin(cc("sdat"));
  a.skip(payload.bytes); // The framer already wrote the payload.
  a.end(data);

  // Include the format in every sample so no unacknowledged format cache is needed.
  const auto format = a.begin(cc("fdsc"));
  uint8_t scalar[8];
  little(scalar, cc("vide"), 4);
  a.atom(cc("mdia"), scalar, 4);
  little(scalar, width, 4);
  little(scalar + 4, height, 4);
  a.atom(cc("vdim"), scalar, 8);
  little(scalar, codec, 4);
  a.atom(cc("codc"), scalar, 4);
  const auto extensions = a.begin(cc("extn"));
  const auto dictionary = a.begin(cc("dict"));
  const auto extensionPair = a.begin(cc("keyv"));
  const uint8_t sampleDescriptionKey[] = {49, 0};
  a.atom(cc("idxk"), sampleDescriptionKey, 2);
  const auto description = a.begin(cc("dict"));
  const auto configPair = a.begin(cc("keyv"));
  const uint8_t configKey[] = {uint8_t(codec == cc("hvc1") ? 112 : 105), 0};
  a.atom(cc("idxk"), configKey, 2);
  a.plist(cc("datv"), p, p.data(config, configBytes));
  a.end(configPair);
  a.end(description);
  a.end(extensionPair);
  // The parameter sets leave the colour unspecified, which reads as BT.709. Name anything else here, in the layout of
  // Sm8750VideoVTEncoder.h serializeSampleBuffer (UPSTREAM).
  bool described = false;
  for (unsigned i = 0; i < 3; ++i) described |= *color.name(i) && strcmp(color.name(i), Bt709);
  constexpr const char *colorKeys[] = {"CVImageBufferColorPrimaries", "CVImageBufferTransferFunction", "CVImageBufferYCbCrMatrix"};
  for (unsigned i = 0; described && i < 3; ++i) {
    if (!*color.name(i)) continue;
    const auto pair = a.begin(cc("keyv"));
    p.reset();
    a.plist(cc("strk"), p, p.string(colorKeys[i]));
    p.reset();
    a.plist(cc("strk"), p, p.string(color.name(i)));
    a.end(pair);
  }
  a.end(dictionary);
  a.end(extensions);
  a.end(format);

  const auto attachments = a.begin(cc("sary"));
  const auto array = a.begin(cc("aray"));
  const auto dependency = a.begin(cc("dict"));
  // Reinitialize the plist after the config data leaf to keep each encoded
  // object independent and avoid writing unreferenced data into attachments.
  p.reset();
  const char *keys[] = {"DependsOnOthers", "NotSync"};
  for (unsigned i = 0; i < (payload.sync ? 1u : 2u); ++i) {
    const auto pair = a.begin(cc("keyv"));
    a.plist(cc("strk"), p, p.string(keys[i]));
    p.reset();
    a.plist(cc("bulv"), p, p.boolean(!payload.sync));
    p.reset();
    a.end(pair);
  }
  if (pictures && pictures->count) writePictures(a, p, *pictures);
  a.end(dependency);
  a.end(array);
  a.end(attachments);
  a.end(sbuf);
  return a.size();
}

inline uint32_t sample(uint8_t *out, uint32_t cap, enc::AvcFraming &avc,
                       const uint8_t *input, uint32_t bytes, Time pts, Time dur, Plist &p,
                       uint32_t width, uint32_t height, bool requireSync, const ColorNames &color,
                       uint8_t *config, const PictureReport *pictures = nullptr)
{
  if (cap < SamplePrefix || !config) return 0;
  const auto payload = avc.convert(input, bytes, out + SamplePrefix, cap - SamplePrefix);
  if (!payload.bytes || (requireSync && !payload.sync)) return 0;
  const auto n = avc.writeAvcC(config, enc::AvcFraming::MaxAvcC);
  return writeSample(out, cap, payload, cc("avc1"), config, n, pts, dur, p, width, height, color, pictures);
}

inline uint32_t sample(uint8_t *out, uint32_t cap, enc::HevcFraming &hevc,
                       const uint8_t *input, uint32_t bytes, Time pts, Time dur, Plist &p,
                       uint32_t width, uint32_t height, bool requireSync, const ColorNames &color,
                       uint8_t *config, const PictureReport *pictures = nullptr)
{
  if (cap < SamplePrefix || !config) return 0;
  const auto payload = hevc.convert(input, bytes, out + SamplePrefix, cap - SamplePrefix);
  if (!payload.bytes || (requireSync && !payload.sync)) return 0;
  const auto n = hevc.writeHvcC(config, enc::HevcFraming::MaxHvcC);
  return writeSample(out, cap, payload, cc("hvc1"), config, n, pts, dur, p, width, height, color, pictures);
}

inline uint32_t fragment(uint8_t *out, const uint8_t *uuid, uint64_t request, int64_t token, const uint8_t *pixel,
                         int error, const uint8_t *sampleData, uint32_t size, uint32_t offset, uint32_t &used)
{
  if (offset > size || (size && !sampleData)) return 0;
  Writer w(out, MessageLimit);
  w.header(cc("Eemt"), FlagHostRequest, uuid, request);
  if (!offset) {
    w.s64(cc(",frm"), token);
    w.s32(cc(",err"), error);
    w.u32(cc(",efl"), error ? 3 : 1);
    w.uuid(cc(",uui"), pixel);
  }
  used = size - offset;
  if (used) {
    const uint32_t maximum = MessageLimit - w.size() - 16;
    if (used > maximum) {
      used = maximum;
      put32(out + 12, Continuation);
    }
    w.sample(cc(",sbf"), sampleData + offset, used);
  }
  return w.ok() ? w.size() : 0;
}
} // namespace pianovideo::vtencode
