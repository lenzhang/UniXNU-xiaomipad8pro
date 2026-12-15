/* SPDX-License-Identifier: MIT */
#pragma once

#include "../piano_a830_direct.hpp"
#include "../tex/DirectTextureDescriptors.hpp"

namespace piano::a830 {

Pipeline compile_tiled_mipmaps(Engine& engine);
Engine::Batch tiled_mipmaps(Engine& engine, const Pipeline& pipeline,
                            const tex::TextureLayout& layout, const Buffer& backing);

} // namespace piano::a830
