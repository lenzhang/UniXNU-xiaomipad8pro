/* SPDX-License-Identifier: MIT */
#pragma once

#include <cstddef>
#include <span>

namespace piano::a830 {

// The metallib of video_codec.metal: video_codec_vs, video_decode_fs, video_encode_fs, pvrtc_decode_fs,
// depth_resolve_fs, depth_samples_fs.
std::span<const std::byte> video_codec_library();

} // namespace piano::a830
