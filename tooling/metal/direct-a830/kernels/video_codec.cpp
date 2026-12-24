/* SPDX-License-Identifier: MIT */
#include "video_codec.hpp"

namespace piano::a830 {

std::span<const std::byte> video_codec_library()
{
    alignas(4) static constexpr unsigned char library[] = {
#include "video_codec_metallib.h"
    };
    return std::as_bytes(std::span(library));
}

} // namespace piano::a830
