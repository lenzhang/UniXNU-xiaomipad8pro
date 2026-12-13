// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Independently implemented, bounded AV1 Main 8-bit av1C admission.
// AV1 has no parameter sets either: the configuration and active dimensions come
// from the av1C/ImageDescription at dsta, and the firmware's PSC re-checks them. An
// av1C is its four header bytes plus configOBUs, the sequence header OBU among them.
// A sample is one complete temporal unit; the host walks only the OBU headers and
// sizes (never coding syntax) — the firmware validates the bitstream. The walk
// refuses a temporal unit made of tile data alone (the incomplete-TU shape the
// third-party VA-API backend choked on) and a trailing partial OBU.
#pragma once
#include <stdint.h>
#include <string.h>
namespace pianovideo { namespace av1 {
constexpr uint32_t kAuNarrow = 1u << 20, kAuWide = 4u << 20;   // the AU caps in force, like AVC/HEVC/VP9
constexpr uint32_t MaxAu = kAuNarrow;
// The firmware's LEVEL_AV1 menu is the V4L2 av1_level enum, whose index equals the
// sequence header's seq_level_idx for the defined range: 2.0 is 0, 6.1 is 17.
constexpr uint32_t kMaxLevel = 17;
struct Config {
  uint32_t profile = 0, level = 0, bitDepth = 8, tier = 0, chromaSamplePosition = 0;
  uint32_t width = 0, height = 0;   // the active dimensions from the ImageDescription
  bool valid() const { return width && height && profile == 0 && bitDepth == 8 && !tier; }
  bool same(const Config &c) const { return profile == c.profile && level == c.level && bitDepth == c.bitDepth &&
    tier == c.tier && chromaSamplePosition == c.chromaSamplePosition && width == c.width && height == c.height; }
  uint32_t parameterBytes() const { return 0; }   // a TU goes to the bitstream slot unchanged
  uint32_t format() const { return 0x61763031u; } // av01
  uint32_t pixelFormat() const { return 0x34323076u; } // 420v (8-bit NV12 only)
  uint32_t hfiProfile() const { return profile; }      // V4L2 av1_profile MAIN = 0
  uint32_t hfiLevel() const { return level; }          // the V4L2 av1_level menu index
  uint32_t hfiTier() const { return tier; }            // the TIER_AV1 cap: main tier 0
};
// Bounds of an av1C's configOBUs tail and of the sequence header read from it.
constexpr uint32_t kMaxConfigObus = 4096, kMaxSequenceHeader = 128;
struct ObuHead { uint32_t type = 0, header = 0; uint64_t size = 0; };
// One OBU header: forbidden bit 7 refused, reserved bit 0 refused, the type one of
// SEQ(1) TD(2) FRAME_HEADER(3) TILE_GROUP(4) METADATA(5) FRAME(6) REDUNDANT_FRAME_HEADER(7)
// TILE_LIST(8) PADDING(15); the extension byte's reserved bits refused; obu_size a
// bounded leb128 and never past the unit (an open OBU without a size field must be
// the last one).
inline bool obuHeader(const uint8_t *p, uint32_t n, uint32_t at, ObuHead &h) {
  if (n - at < 2) return false;   // a header plus its size never fits a one-byte tail
  const uint32_t b0 = p[at];
  if (b0 & 0x80) return false;    // forbidden
  if (b0 & 0x01) return false;    // obu_reserved_1bit
  h.type = (b0 >> 3) & 15;
  if (!h.type || (h.type > 8 && h.type != 15)) return false;
  h.header = 1;
  if (b0 & 0x04) {                // extension_flag: temporal_id, spatial_id, reserved
    if (p[at + 1] & 0x07) return false;
    h.header = 2;
  }
  h.size = 0;
  if (b0 & 0x02) {                // has_size_field: leb128 obu_size, bounded by the sample
    uint32_t bytes = 0;
    for (;;) {
      if (bytes == 8 || at + h.header + bytes >= n) return false;
      const uint32_t b = p[at + h.header + bytes];
      h.size |= uint64_t(b & 0x7f) << (7 * bytes);
      ++bytes;
      if (!(b & 0x80)) break;
    }
    if (h.size > n - at - h.header - bytes) return false;
    h.header += bytes;
  } else h.size = n - at - h.header;     // an open OBU must end the unit
  return true;
}
// sequence_header_obu() through color_config() to the OBU's padding bits (AV1 specification
// 5.5.1), read for what the record repeats: seq_profile, seq_level_idx[0], the bit depth and
// mono_chrome must equal the record's (Main 8-bit 4:2:0, the record having refused every other
// profile and depth before the tail is read). The timing info and the decoder model (5.5.3,
// 5.5.4) are read in the specification's order and skipped, kept for nothing. More than one
// operating point, a header that ends early or whose padding is not one '1' bit is refused.
inline bool sequenceHeader(const uint8_t *p, uint32_t n, const Config &c) {
  if (!n || n > kMaxSequenceHeader) return false;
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
  if (read(3) != c.profile) return false;
  read(1);                                   // still_picture
  const bool reduced = read(1);
  if (!reduced) {
    bool model = false;                      // decoder_model_info_present_flag
    uint32_t delayBits = 0;                  // buffer_delay_length, once the decoder model is present
    if (read(1)) {                           // timing_info_present_flag
      read(32); read(32);                    // num_units_in_display_tick, time_scale
      if (read(1)) {                         // equal_picture_interval: disp_pt_offset is uvlc
        unsigned zeros = 0;
        while (good && !read(1)) if (++zeros > 31) good = false;
        if (zeros) read(zeros);
      }
      model = read(1);                        // decoder_model_info_present_flag
      if (model) {                           // decoder_model_info(): read, kept for nothing
        delayBits = read(5) + 1;             // buffer_delay_length_minus_1
        read(32);                            // num_units_in_decoding_tick
        read(5); read(5);                    // buffer_removal_time_length_minus_1, frame_presentation_time_length_minus_1
        // poc_threshold, or poc_threshold_for_layer[0..31] when the layers differ: 88 bits each
        for (uint32_t i = 0, e = read(1) ? 1u : 32u; i < e; ++i) { read(32); read(32); read(24); }
      }
    }
    const bool delay = read(1);              // initial_display_delay_present_flag
    if (read(5)) return false;               // operating_points_cnt_minus_1: one operating point
    read(12);                                // operating_point_idc[0]
    if (read(5) != c.level) return false;    // seq_level_idx[0]: the record's seq_level_idx_0
    if (c.level > 7) read(1);                // seq_tier[0], present above seq_level_idx 7
    if (model && read(1)) {                  // decoder_model_present_for_this_op[0]
      read(delayBits); read(delayBits);      // operating_parameters_info(): decoder_buffer_delay, encoder_buffer_delay
      read(1);                               // low_delay_mode_flag
    }
    if (delay && read(1)) read(4);           // initial_display_delay_present_for_this_op[0], _minus_1[0]
  }
  const uint32_t widthBits = read(4) + 1, heightBits = read(4) + 1;
  read(widthBits); read(heightBits);         // max_frame_width_minus_1, max_frame_height_minus_1
  if (!reduced && read(1)) { read(4); read(3); }   // frame_id_numbers_present_flag and its two lengths
  read(3);                                   // use_128x128_superblock, enable_filter_intra, enable_intra_edge_filter
  if (!reduced) {
    read(4);                                 // interintra, masked compound, warped motion, dual filter
    const bool orderHint = read(1);
    if (orderHint) read(2);                  // joint compound, reference frame MVs
    uint32_t tools;
    if (read(1)) tools = 2; else tools = read(2);   // chosen or forced screen content tools
    if (tools > 0 && !read(1)) read(1);      // chosen or forced integer motion vectors
    if (orderHint) read(3);                  // order_hint_bits_minus_1
  }
  read(3);                                   // enable_superres, enable_cdef, enable_restoration
  // color_config(): high_bitdepth is the bit depth for Main (8 or 10), then mono_chrome. Both
  // must be what the record says: 8-bit, not monochrome.
  const bool high = read(1);
  if ((high ? 10u : 8u) != c.bitDepth) return false;
  if (read(1)) return false;
  if (read(1)) read(24);                     // color_description_present_flag: primaries, transfer, matrix
  read(1);                                   // color_range
  read(2);                                   // chroma_sample_position (Main is 4:2:0: no subsampling bits)
  read(1);                                   // separate_uv_delta_q
  read(1);                                   // film_grain_params_present
  if (!good || !read(1)) return false;       // trailing_one_bit
  while (byte < n) if (read(1)) return false;
  return good;
}
// The configOBUs of an av1C: the sequence header OBU, with a temporal delimiter and
// metadata OBUs beside it, and nothing else - no frame or tile data, no padding, no
// OBU without its size field. Every sequence header must agree with the record.
inline bool configObus(const uint8_t *p, uint32_t n, const Config &c) {
  uint32_t at = 0;
  bool sequence = false;
  ObuHead h;
  while (at < n) {
    if (!obuHeader(p, n, at, h) || !(p[at] & 0x02)) return false;
    if (h.type == 1) {
      if (sequence || !sequenceHeader(p + at + h.header, uint32_t(h.size), c)) return false;
      sequence = true;
    } else if (h.type != 2 && h.type != 5) return false;
    at += h.header + uint32_t(h.size);
  }
  return sequence;
}
// AV1CodecConfigurationRecord v1: the four header bytes, then configOBUs when the record
// is longer (every real MP4 carries its sequence header there; the tail is walked by
// configObus). byte 0: marker(1)=1, version(7)=1. byte 1: seq_profile(3), seq_level_idx_0(5).
// byte 2: seq_tier_0(1), high_bitdepth(1), twelve_bit(1), monochrome(1), chroma_subsampling_x(1),
// chroma_subsampling_y(1), chroma_sample_position(2). byte 3: reserved(3),
// initial_presentation_delay_present(1), initial_presentation_delay_minus_one(4).
inline bool parseAv1C(const uint8_t *p, uint32_t n, Config &c) {
  c = Config{};
  if (!p || n < 4 || n > 4 + kMaxConfigObus) return false;
  if (p[0] != 0x81) return false;                       // marker 1, version 1
  c.profile = p[1] >> 5; c.level = p[1] & 31;
  c.tier = (p[2] >> 7) & 1;
  const uint32_t high = (p[2] >> 6) & 1, twelve = (p[2] >> 5) & 1, mono = (p[2] >> 4) & 1;
  const uint32_t subsX = (p[2] >> 3) & 1, subsY = (p[2] >> 2) & 1;
  c.chromaSamplePosition = p[2] & 3;
  if (p[3] & 0xe0) return false;                        // the reserved bits
  if (c.profile != 0 || c.level > kMaxLevel || c.tier) return false;
  if (high || twelve || mono || !subsX || !subsY || c.chromaSamplePosition > 2) return false;
  return n == 4 || configObus(p + 4, n - 4, c);
}
struct Picture {
  bool idr = false, reference = false;   // key frame / feeds the DPB
  bool showExisting = false;             // re-shows an existing DPB picture (no new decode)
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
  bool sawFrame = false, sawUnit = false;
  ObuHead h;
  while (at < n) {
    if (!obuHeader(p, n, at, h)) return false;
    const uint32_t type = h.type, size = uint32_t(h.size);
    const uint8_t *body = p + at + h.header;
    if (type == 1 && (!size || ((body[0] >> 5) & 7) != c.profile)) return false;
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
