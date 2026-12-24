/* SPDX-License-Identifier: MIT */
#pragma once

#include "DirectRenderC.h"
#include "DirectRenderEngine.hpp"

namespace piano::a830::render {

// The Metal frontend uses the C encoder ABI and shares its resources with
// the compute and blit engines through these private C++ handles.
struct MetalBackend {
    explicit MetalBackend(mach_port_t service);
    ~MetalBackend();
    MetalBackend(const MetalBackend&) = delete;
    MetalBackend& operator=(const MetalBackend&) = delete;

    std::shared_ptr<a830::detail::Transport> transport;
    std::unique_ptr<Engine> compute;
    piano_render_engine* render = nullptr;
};

int create_linked_pipeline(piano_render_engine* engine, const piano_render_pipeline_desc* desc,
                           piano_render_pipeline** out, std::span<const LinkedAirFunction> vertex,
                           std::span<const LinkedAirFunction> fragment);

void set_indirect_resources(piano_render_encoder* encoder, unsigned stage,
                           std::shared_ptr<const IndirectResources> arguments);
int draw(piano_render_encoder* encoder, const piano_render_draw_desc* desc, const BufferView* indices,
         bool runtime_index_bounds = false);
int draw_indexed_batch(piano_render_encoder* encoder, std::span<const IndexedDraw> batch);

RenderBuffer unwrap(const piano_render_buffer* buffer);
piano_render_buffer* wrap(RenderBuffer buffer);
DirectRenderEngine& unwrap(piano_render_engine* engine);
const RenderCommands& unwrap(const piano_render_commands* commands);
const RenderEncoder& unwrap(const piano_render_encoder* encoder);   // host tests

} // namespace piano::a830::render
