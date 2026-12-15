/* SPDX-License-Identifier: MIT */
#pragma once

#include "DirectRenderEngine.hpp"
#include "DirectRenderCache.hpp"
#include "../transport.hpp"
#include "../HostImport.hpp"

#include <functional>
#include <map>
#include <mutex>
#include <stdexcept>

namespace piano::a830::render::detail {

struct Memory {
    Memory(std::shared_ptr<a830::detail::Transport> transport, IovaWindow aperture);
    uint64_t reserve(uint64_t length, bool single_ib);
    void release(uint64_t address, uint64_t length);

    std::shared_ptr<a830::detail::Transport> transport;
    NativeAdrenoAbiParams params{};
    NativeAdrenoAbiDeviceInfo gpu{};
    uint64_t max_bo_bytes = 0;
    std::mutex mutex;
    std::map<uint64_t, uint64_t> free_ranges;
};

struct Allocation {
    std::shared_ptr<Memory> memory;
    std::shared_ptr<const void> owner;
    std::shared_ptr<a830::detail::HostImport> host;
    std::byte* cpu = nullptr;
    uint64_t handle = 0, address = 0, mapped = 0, length = 0, tag = 0;
    uint32_t token = 0;
    bool imported = false, read_only = false;
    ~Allocation();
};

struct Access {
    std::shared_ptr<Allocation> allocation;
    uint32_t flags = 0;
};

struct Chunk {
    NativeAdrenoAbiSubmitManifest wire{};
    std::vector<Access> accesses;
    std::shared_ptr<Allocation> overflow;
};

struct ColorOutput {
    gfx::GpuRange range;
    rop::PixelFormat format;
    uint32_t row_pitch;
    bool tiled;
};

struct VisibilityOverflow : std::runtime_error {
    VisibilityOverflow() : std::runtime_error("GMEM visibility stream overflowed") {}
};

struct Commands {
    std::weak_ptr<Device> device;
    mutable std::vector<std::shared_ptr<const void>> suballocations;
    std::vector<Chunk> chunks;
    std::vector<CommandInfo> info;
    std::vector<ColorOutput> colors;
    std::vector<Access> transfer_accesses;
    std::vector<std::function<void()>> before, after;
    std::optional<RenderEncoder> replay;
    uint32_t width = 0, height = 0;
    Access access(const BufferView& view, uint32_t flags) const;
    const Pipeline& pipeline(const RenderPipeline& handle) const;
};

struct Device {
    explicit Device(std::shared_ptr<a830::detail::Transport> transport, IovaWindow aperture)
        : memory(std::make_shared<Memory>(std::move(transport), aperture)) {}
    ~Device();
    std::shared_ptr<Allocation> allocate(uint64_t count, std::span<std::byte> pages = {},
                                         std::shared_ptr<const void> owner = {},
                                         bool read_only = false, uint64_t tag = 0, bool single_ib = false,
                                         bool linear_image = false);
    uint32_t manifest_capacity() const;
    uint64_t execute(const std::shared_ptr<Commands>& commands);
    void retire_pending();
    uint64_t surface_generation(const Allocation& allocation);

    std::shared_ptr<Memory> memory;
    std::mutex presentation_order;
    std::mutex queue;
    std::shared_ptr<Commands> pending;
    size_t pending_chunk = 0;
    uint64_t pending_fence = 0;
    uint64_t sequence = 0;
    bool lost = false;

    mutable std::mutex cache_mutex;
    struct CacheEntry {
        std::shared_ptr<const gfx::DirectGraphicsPipeline> pipeline;
        uint64_t used;
    };
    std::map<std::array<uint8_t, 32>, CacheEntry> pipelines;
    PipelineCacheStats stats;
    DirectShaderCache shader_cache{render_cache_options()};
};

void append_packet(std::vector<uint32_t>& words, uint32_t opcode,
                   std::initializer_list<uint32_t> data);
void append_registers(std::vector<uint32_t>& words, uint32_t reg,
                      std::span<const uint32_t> data);
void verify_pm4(std::span<const uint32_t> words);
void finish_chunk(Chunk& chunk, const Memory& memory, const Access& primary, uint32_t words);
gfx::GpuRange range(const BufferView& view);

} // namespace piano::a830::render::detail
