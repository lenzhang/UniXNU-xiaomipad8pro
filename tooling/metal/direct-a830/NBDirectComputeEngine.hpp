/* SPDX-License-Identifier: MIT */
#pragma once

#include "piano_a830_direct.hpp"
#include "rt/bvh.hpp"

#include <array>
#include <optional>
#include <vector>

namespace piano::a830 {

class NBDirectComputeCommandEncoder;

// The compute-only route owns its Engine and buffers from device creation
// through command-buffer completion. Both AIR and logical SPIR-V keep Metal's
// buffer indices through dispatch.
class NBDirectComputeEngine {
public:
    static bool enabled(std::optional<std::string_view> environment, std::string_view boot_args);
    static std::unique_ptr<NBDirectComputeEngine> create_if_enabled(Backend backend = Backend::iokit);
    static std::unique_ptr<NBDirectComputeEngine> create_if_enabled(mach_port_t connection,
                                                                   IovaWindow aperture);
    static std::unique_ptr<NBDirectComputeEngine> create_if_enabled(SharedTransport transport,
                                                                   IovaWindow aperture);

    bool supports_raytracing() const;
    rt::Scene build_scene(std::span<const rt::Geometry> geometry,
                          std::span<const rt::Instance> instances = {});
    Buffer new_buffer(size_t length);
    Heap new_heap(size_t length);
    Buffer import_host_buffer(void* bytes, size_t length, bool read_only = false);
    Texture2D new_texture_2d(PixelFormat format, uint32_t width, uint32_t height);
    Texture2D import_texture_2d(PixelFormat format, uint32_t width, uint32_t height,
                                void* bytes, size_t length, uint32_t row_bytes,
                                bool read_only = false);
    Pipeline new_pipeline(std::span<const uint32_t> spirv, std::string_view entry = "main");
    Pipeline new_pipeline(std::span<const std::byte> air, std::string_view entry, Size threads,
                          std::span<const FunctionConstant> constants = {});
    NBDirectComputeCommandEncoder new_encoder();
    bool wait(const Fence& fence, std::chrono::nanoseconds timeout = std::chrono::seconds(5));

private:
    explicit NBDirectComputeEngine(std::shared_ptr<Engine> engine);
    std::shared_ptr<Engine> engine_;
};

class NBDirectComputeCommandEncoder {
public:
    NBDirectComputeCommandEncoder(const NBDirectComputeCommandEncoder&) = delete;
    NBDirectComputeCommandEncoder& operator=(const NBDirectComputeCommandEncoder&) = delete;
    NBDirectComputeCommandEncoder(NBDirectComputeCommandEncoder&&) noexcept = default;
    NBDirectComputeCommandEncoder& operator=(NBDirectComputeCommandEncoder&&) noexcept = default;

    void set_pipeline(Pipeline pipeline);
    void set_buffer(unsigned index, Buffer buffer, size_t offset, size_t length);
    void set_bytes(unsigned index, const void* bytes, size_t length);
    void set_acceleration_structure(unsigned index,
                                    std::shared_ptr<const rt::AccelerationStructure> structure);
    void set_threadgroup_memory_length(unsigned index, size_t length);
    void set_texture(unsigned index, Texture2D texture);
    void set_sampler(unsigned index, std::optional<Sampler> sampler);
    void dispatch_threadgroups(Size groups, Size threads_per_threadgroup);
    void dispatch_threads(Size grid, Size threads_per_threadgroup);
    void dispatch_indirect(Buffer indirect_buffer, size_t indirect_offset, Size threads_per_threadgroup);

    // Called by NBCommandBuffer commit. last_fence() also covers the accepted
    // prefix if a later dispatch fails during commit.
    Fence commit();
    Fence last_fence() const { return last_fence_; }

private:
    explicit NBDirectComputeCommandEncoder(std::shared_ptr<Engine> engine);
    friend class NBDirectComputeEngine;

    struct RecordedDispatch {
        Pipeline pipeline;
        std::vector<Binding> bindings;
        Size groups;
        std::optional<Buffer> indirect;
        size_t indirect_offset = 0;
        bool threads = false;
        std::vector<ThreadgroupMemory> threadgroup;
        std::vector<TextureBinding> textures;
        std::vector<SamplerBinding> samplers;
    };

    void check_open() const;
    void record(Size groups, Size threads_per_threadgroup, std::optional<Buffer> indirect = {},
                size_t indirect_offset = 0, bool threads = false);
    std::shared_ptr<Engine> engine_;
    Pipeline pipeline_;
    std::array<std::optional<Binding>, buffer_slots> bindings_{};
    std::array<size_t, buffer_slots> threadgroup_{};
    std::array<Texture2D, texture_slots> textures_{};
    std::array<std::optional<Sampler>, sampler_slots> samplers_{};
    std::vector<RecordedDispatch> recorded_;
    Fence last_fence_;
    bool committed_ = false;
};

} // namespace piano::a830
