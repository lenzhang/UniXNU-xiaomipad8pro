// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Independently implemented, bounded AV1 Main 8/10-bit av1C admission.
// AV1 has no parameter sets either: the configuration and active dimensions come
// from the av1C/ImageDescription at dsta, and the firmware's PSC re-checks them. An
// av1C is its four header bytes plus configOBUs, the sequence header OBU among them.
// A sample is one complete temporal unit; the host walks only the OBU headers and
// sizes (never coding syntax) — the firmware validates the bitstream. The walk
// refuses a temporal unit made of tile data alone (the incomplete-TU shape the
// third-party VA-API backend choked on) and a trailing partial OBU.
#pragma once
#include <stdint.h>
#include "PianoVideoRange.h"
#include <string.h>
namespace pianovideo { namespace av1 {
constexpr uint32_t kAuNarrow = 1u << 20, kAuWide = 4u << 20;   // the AU caps in force, like AVC/HEVC/VP9
constexpr uint32_t MaxAu = kAuNarrow;
// The firmware's LEVEL_AV1 menu is the V4L2 av1_level enum, whose index equals the
// sequence header's seq_level_idx for the defined range: 2.0 is 0, 6.1 is 17.
constexpr uint32_t kMaxLevel = 17, kMaximumParameters = 31;
struct Config {
  uint32_t profile = 0, level = 0, bitDepth = 8, tier = 0, chromaSamplePosition = 0;
  uint32_t width = 0, height = 0;   // the active dimensions from the ImageDescription
  bool reducedHeader = false;       // reduced_still_picture_header implies show_frame
  bool fullRange = false, rangeStated = false;
  bool valid() const { return width && height && profile == 0 && (bitDepth == 8 || bitDepth == 10) && !tier; }
  bool same(const Config &c) const { return profile == c.profile && level == c.level && bitDepth == c.bitDepth &&
    tier == c.tier && chromaSamplePosition == c.chromaSamplePosition && width == c.width && height == c.height; }
  uint32_t parameterBytes() const { return 0; }   // a TU goes to the bitstream slot unchanged
  uint32_t format() const { return 0x61763031u; } // av01
  uint32_t pixelFormat() const { return decodePixelFormat(bitDepth, fullRange); }
  uint32_t hfiProfile() const { return profile; }      // V4L2 av1_profile MAIN = 0
  // Keep the signalled index for operating point 0 and format identity.
  // Maximum parameters has no menu entry. Request the top HFI level.
  uint32_t hfiLevel() const { return level == kMaximumParameters ? kMaxLevel : level; }
  uint32_t hfiTier() const { return tier; }            // the TIER_AV1 cap: main tier 0
};
// Bounds of an av1C's configOBUs tail. A sequence header is one OBU inside it, so it is bounded by the same figure.
constexpr uint32_t kMaxConfigObus = 4096;
struct ObuHead { uint32_t type = 0, header = 0; uint64_t size = 0; };
// One OBU header (AV1 5.3.2, 6.2.2-6.2.3): forbidden bit 7 refused; the reserved bit 0 and the extension
// byte's reserved bits ignored ("The value is ignored by a decoder"). The type is SEQ(1) TD(2) FRAME_HEADER(3)
// TILE_GROUP(4) METADATA(5) FRAME(6) REDUNDANT_FRAME_HEADER(7) TILE_LIST(8) PADDING(15), or a reserved type
// (0, 9..14) when it carries its size field - one without it is the trailing 0x00 garbage byte and stays
// refused. obu_size is a bounded leb128 and never past the unit; an OBU without a size field is the last one.
// A size-less, extension-less OBU may be one byte (a trailing padding OBU). reason, when given, names the
// branch that refused.
inline bool obuHeader(const uint8_t *p, uint32_t n, uint32_t at, ObuHead &h, const char **reason = nullptr) {
  const auto refuse = [&](const char *why) { if (reason) *reason = why; return false; };
  if (!p || at >= n) return refuse("obu-bounds");
  const uint32_t b0 = p[at];
  if (b0 & 0x80) return refuse("obu-forbidden");
  h.type = (b0 >> 3) & 15;
  const bool sized = (b0 & 0x02) != 0;
  if (!sized && (!h.type || (h.type > 8 && h.type != 15))) return refuse("obu-type");   // reserved, unsized
  h.header = 1;
  if (b0 & 0x04) {                // extension_flag: temporal_id, spatial_id, reserved (ignored)
    if (at + 1 >= n) return refuse("obu-bounds");
    h.header = 2;
  }
  h.size = 0;
  if (sized) {                    // has_size_field: leb128 obu_size, bounded by the sample
    uint32_t bytes = 0;
    for (;;) {
      if (bytes == 8) return refuse("obu-size-leb128");
      if (at + h.header + bytes >= n) return refuse("obu-bounds");
      const uint32_t b = p[at + h.header + bytes];
      h.size |= uint64_t(b & 0x7f) << (7 * bytes);
      ++bytes;
      if (!(b & 0x80)) break;
    }
    if (h.size > n - at - h.header - bytes) return refuse("obu-size");
    h.header += bytes;
  } else h.size = n - at - h.header;     // an open OBU must end the unit
  return true;
}
// sequence_header_obu() through color_config() to the OBU's padding bits (AV1 specification 5.5.1-5.5.2),
// read in the specification's order for what the record repeats: seq_profile, seq_level_idx[0], the bit depth
// and mono_chrome must equal the record's (Main 8/10-bit 4:2:0, the record having refused every other profile and
// depth before the tail is read). The timing info and the decoder model (5.5.3, 5.5.4) are read and skipped,
// kept for nothing; so are the operating points beyond the first. A header that ends early or whose padding is
// not one '1' bit is refused.
inline bool sequenceHeader(const uint8_t *p, uint32_t n, Config &c, const char **reason = nullptr) {
  const auto refuse = [&](const char *why) { if (reason) *reason = why; return false; };
  if (!n) return refuse("seq-empty");
  uint32_t byte = 0, bit = 0;
  bool good = true;
  const auto read = [&](unsigned count) {
    uint32_t value = 0;
    for (unsigned i = 0; i < count; ++i) {
      if (byte >= n) { good = false; return 0u; }
      value = (value << 1) | ((p[byte] >> (7 - bit)) & 1);
      if (++bit == 8) { ++byte; bit = 0; }
    }
    return value;
  };
  if (read(3) != c.profile) return refuse("seq-profile");
  read(1);                                   // still_picture
  const bool reduced = read(1);
  bool model = false;                        // decoder_model_info_present_flag
  uint32_t delayBits = 0;                    // buffer_delay_length, once the decoder model is present
  if (reduced) {
    if (read(5) != c.level) return refuse("seq-level");   // seq_level_idx[0]: the record's seq_level_idx_0
  } else {
    if (read(1)) {                           // timing_info_present_flag
      read(32); read(32);                    // num_units_in_display_tick, time_scale
      if (read(1)) {                         // equal_picture_interval: disp_pt_offset is uvlc (4.10.3)
        unsigned zeros = 0;
        while (good && !read(1)) ++zeros;
        if (zeros < 32 && zeros) read(zeros);   // 32 leading zeros: the all-ones value, no value bits
      }
      model = read(1);                       // decoder_model_info_present_flag
      if (model) {                           // decoder_model_info(): 47 bits, read, kept for nothing
        delayBits = read(5) + 1;             // buffer_delay_length_minus_1
        read(32);                            // num_units_in_decoding_tick
        read(5); read(5);                    // buffer_removal_time_length_minus_1, frame_presentation_time_length_minus_1
      }
    }
    const bool delay = read(1);              // initial_display_delay_present_flag
    const uint32_t ops = read(5);            // operating_points_cnt_minus_1: 1..32 operating points
    if (!good) return refuse("seq-eof");
    for (uint32_t i = 0; i <= ops; ++i) {
      read(12);                              // operating_point_idc[i]
      const uint32_t level = read(5);        // seq_level_idx[i]
      if (!i && level != c.level) return refuse("seq-level");   // the record's seq_level_idx_0 is operating point 0's
      if (level > 7) read(1);                // seq_tier[i], present above seq_level_idx 7
      if (model && read(1)) {                // decoder_model_present_for_this_op[i]
        read(delayBits); read(delayBits);    // operating_parameters_info(): decoder_buffer_delay, encoder_buffer_delay
        read(1);                             // low_delay_mode_flag
      }
      if (delay && read(1)) read(4);         // initial_display_delay_present_for_this_op[i], _minus_1[i]
    }
  }
  const uint32_t widthBits = read(4) + 1, heightBits = read(4) + 1;
  read(widthBits); read(heightBits);         // max_frame_width_minus_1, max_frame_height_minus_1
  if (!reduced && read(1)) { read(4); read(3); }   // frame_id_numbers_present_flag and its two lengths
  read(3);                                   // use_128x128_superblock, enable_filter_intra, enable_intra_edge_filter
  if (!reduced) {
    read(4);                                 // interintra, masked compound, warped motion, dual filter
    const bool orderHint = read(1);
    if (orderHint) read(2);                  // joint compound, reference frame MVs
    const uint32_t tools = read(1) ? 2u : read(1);   // seq_choose_screen_content_tools, else the forced f(1) flag
    if (tools && !read(1)) read(1);          // seq_choose_integer_mv, else seq_force_integer_mv
    if (orderHint) read(3);                  // order_hint_bits_minus_1
  }
  read(3);                                   // enable_superres, enable_cdef, enable_restoration
  // color_config(): high_bitdepth is the bit depth for Main (8 or 10), then mono_chrome. Both
  // must be what the record says: 8- or 10-bit, not monochrome.
  const bool high = read(1);
  if ((high ? 10u : 8u) != c.bitDepth) return refuse("seq-bitdepth");
  if (read(1)) return refuse("seq-mono");
  if (read(1)) {                             // color_description_present_flag: primaries, transfer, matrix
    const uint32_t primaries = read(8), transfer = read(8), matrix = read(8);
    // sRGB identity carries no color_range or chroma position bits and is 4:4:4 RGB, not a Main 4:2:0 stream.
    if (primaries == 1 && transfer == 13 && matrix == 0) return refuse("seq-srgb");
  }
  c.fullRange = read(1); c.rangeStated = true; // color_range
  read(2);                                   // chroma_sample_position (Main is 4:2:0: no subsampling bits)
  read(1);                                   // separate_uv_delta_q
  read(1);                                   // film_grain_params_present
  if (!good) return refuse("seq-eof");
  if (!read(1)) return refuse("seq-trailing");   // trailing_one_bit
  while (byte < n) if (read(1)) return refuse("seq-trailing");
  return good;
}
// The configOBUs of an av1C: sequence header OBUs, each agreeing with the record, with temporal delimiter,
// metadata, padding and sized reserved OBUs beside them or alone (AV1-ISOBMFF 2.3.3: "zero or more OBUs,
// zero or one sequence header") - no frame or tile data. An OBU without its size field must be the last one;
// obuHeader bounds it to the rest of the tail and the sequence header's padding bits catch what follows it.
inline bool configObus(const uint8_t *p, uint32_t n, Config &c, const char **reason = nullptr, bool *reduced = nullptr) {
  uint32_t at = 0;
  ObuHead h;
  while (at < n) {
    if (!obuHeader(p, n, at, h, reason)) return false;
    const bool reserved = !h.type || (h.type >= 9 && h.type <= 14);
    if (h.type == 1) {
      if (!sequenceHeader(p + at + h.header, uint32_t(h.size), c, reason)) return false;
      if (reduced) *reduced = (p[at + h.header] & 0x08) != 0;
    } else if (h.type != 2 && h.type != 5 && h.type != 15 && !reserved) {
      if (reason) *reason = "obu-frame-in-config";
      return false;
    }
    at += h.header + uint32_t(h.size);
  }
  return true;
}
// AV1CodecConfigurationRecord v1: the four header bytes, then configOBUs when the record
// is longer (every real MP4 carries its sequence header there; the tail is walked by
// configObus). byte 0: marker(1)=1, version(7)=1. byte 1: seq_profile(3), seq_level_idx_0(5).
// byte 2: seq_tier_0(1), high_bitdepth(1), twelve_bit(1), monochrome(1), chroma_subsampling_x(1),
// chroma_subsampling_y(1), chroma_sample_position(2). byte 3: reserved(3) - "SHALL be ignored by
// readers" -, initial_presentation_delay_present(1), initial_presentation_delay_minus_one(4); neither
// is read, and chroma_sample_position is never sent to the firmware, so a reserved value (3) is admitted.
inline bool parseAv1C(const uint8_t *p, uint32_t n, Config &c, const char **reason = nullptr) {
  const auto refuse = [&](const char *why) { if (reason) *reason = why; return false; };
  c = Config{};
  if (!p || n < 4 || n > 4 + kMaxConfigObus) return refuse("bounds");
  if (p[0] != 0x81) return refuse("marker-version");   // marker 1, version 1
  c.profile = p[1] >> 5; c.level = p[1] & 31;
  c.tier = (p[2] >> 7) & 1;
  const uint32_t high = (p[2] >> 6) & 1, twelve = (p[2] >> 5) & 1, mono = (p[2] >> 4) & 1;
  const uint32_t subsX = (p[2] >> 3) & 1, subsY = (p[2] >> 2) & 1;
  c.chromaSamplePosition = p[2] & 3;
  if (c.profile != 0) return refuse("profile");       // the hardware lane is Main
  if (c.hfiLevel() > kMaxLevel) return refuse("level");
  if (c.tier) return refuse("tier");                  // main tier only
  if (twelve || mono || !subsX || !subsY) return refuse("bitdepth-or-chroma");   // 8/10-bit 4:2:0 only
  c.bitDepth = high ? 10u : 8u;
  return n == 4 || configObus(p + 4, n - 4, c, reason, &c.reducedHeader);
}
struct Picture {
  bool idr = false, reference = false;   // key frame / feeds the DPB
  bool showExisting = false;             // re-shows an existing DPB picture (no new decode)
  bool hiddenOnly = false;
  bool hasHidden = false;
  uint32_t obuType = 0;
};
inline bool obuPayload(uint32_t type) { return type == 1 || type == 3 || type == 6; }   // SEQ / FRAME_HEADER / FRAME
inline bool obuUnit(uint32_t type) { return type == 1 || type == 2 || type == 3 || type == 6; }
// The bounded temporal-unit walk, over obuHeader's OBU headers. The first FRAME/FRAME_HEADER
// OBU decides the picture: show_existing bit 7, frame_type bits 6-5 (0 = key). Every
// SEQUENCE_HEADER's profile byte must agree with the av1C. A unit with neither a
// sequence header, a temporal delimiter nor a frame is refused.
inline bool accessUnit(const uint8_t *p, uint32_t n, const Config &c, Picture *v = nullptr, uint32_t cap = MaxAu) {
  Picture out;
  if (!p || !c.valid() || n < 2 || n > cap) return false;
  uint32_t at = 0;
  bool sawFrame = false, sawUnit = false, sawShown = false, reduced = c.reducedHeader;
  ObuHead h;
  while (at < n) {
    if (!obuHeader(p, n, at, h)) return false;
    const uint32_t type = h.type, size = uint32_t(h.size);
    const uint8_t *body = p + at + h.header;
    if (type == 1 && (!size || ((body[0] >> 5) & 7) != c.profile)) return false;
    if (type == 1) reduced = (body[0] & 0x08) != 0;
    if (type == 3 || type == 6) {
      // show_existing_frame and show_frame both count as visible. An empty
      // optional header supplies no visibility evidence.
      if (!size || reduced || (body[0] & 0x90)) sawShown = true;
      else out.hasHidden = true;
    }
    if ((type == 3 || type == 6) && !sawFrame && size) {
      out.showExisting = (body[0] & 0x80) != 0;
      const uint32_t frameType = (body[0] >> 5) & 3;
      out.idr = !out.showExisting && frameType == 0;
      sawFrame = true;
    }
    if (obuUnit(type)) sawUnit = true;
    out.obuType = type;
    at += h.header + size;
  }
  if (!sawFrame || !sawUnit) return false;   // tile data (or padding) alone: not a picture
  out.hiddenOnly = out.hasHidden && !sawShown;
  out.reference = !out.showExisting;
  if (v) *v = out;
  return true;
}
inline bool normalized(const uint8_t *p, uint32_t n, const Config &c, Picture *v = nullptr, uint32_t cap = MaxAu) {
  return accessUnit(p, n, c, v, cap);
}
// No parameter prefix exists: the validated temporal unit goes to the bitstream slot unchanged.
inline uint32_t normalize(const uint8_t *p, uint32_t n, uint8_t *out, uint32_t cap, const Config &c, bool) {
  if (!out || !accessUnit(p, n, c, nullptr, cap) || n > cap) return 0;
  memcpy(out, p, n);
  return n;
}
} }
