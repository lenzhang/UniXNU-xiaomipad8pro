/* SPDX-License-Identifier: MIT */
#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

#include <mach/mach_types.h>

struct NativeAdrenoDirectImage;
struct piano_direct_air_abi;

namespace piano::a830 {

inline constexpr unsigned queue_depth = 4;
inline constexpr unsigned max_compute_depth = 6;
// Shared by the Metal worker and its backing engine. Defaults to two.
unsigned compute_window_depth();
inline constexpr size_t encoder_dispatch_limit = 320;

// Raised only during packet construction, before publication or submit.
struct ComputeIBTooLarge : std::length_error {
    using std::length_error::length_error;
};
inline constexpr unsigned buffer_slots = 31;
inline constexpr unsigned texture_slots = 128;
inline constexpr unsigned sampler_slots = 16;
inline constexpr uint32_t max_inline_blit_bytes = 32 * 1024;

enum class Backend { mock, iokit, automatic };
using Size = std::array<uint32_t, 3>;

// Exclusively reserved by the connection owner until the engine and all its
// resources are gone. The legacy allocator must exclude this entire range.
struct IovaWindow {
    uint64_t base;
    uint64_t bytes;
};

// The callbacks use the PianoA830 wire records and must be thread-safe.
// The lifetime token may keep the owning device/transport alive.
struct SharedTransport {
    void* context;
    kern_return_t (*call)(void*, unsigned, const void*, size_t, void*, size_t*);
    kern_return_t (*map_cpu)(void*, unsigned, bool, uintptr_t*, size_t*);
    kern_return_t (*unmap_cpu)(void*, unsigned, uintptr_t);
    std::shared_ptr<void> lifetime{};
};

struct ShaderCacheStats { uint64_t hits, misses; };

struct CacheStats {
    uint64_t allocations;
    uint64_t reuses;
    uint64_t backing_objects;
};

struct QueueStats {
    uint64_t submitted;
    unsigned in_flight;
    unsigned peak_in_flight;
    uint64_t backpressure;
};

// Logical bytes synchronized across CPU/GPU ownership transitions. Timings are cumulative host
// wall time in the corresponding calls, enabled by PIANO_METAL_DIRECT_STATS.
struct ComputeStats {
    QueueStats queue;
    uint64_t published_bytes;
    uint64_t acquired_bytes;
    uint64_t fence_waits;
    uint64_t publish_ns;
    uint64_t acquire_ns;
    uint64_t submit_ns;
    uint64_t wait_ns;
    uint64_t longest_wait_ns;
    uint32_t longest_wait_tag;
};

struct DeviceStatus {
    uint64_t faults;
    uint64_t suspends;
    uint64_t recoveries;
};

namespace rt { class AccelerationStructure; }

namespace detail {
class Transport;
struct Slice;
struct HostImport;
struct Program;
struct Completion;
struct EngineState;
struct ImageLayout;
struct ResourceBindings;
struct DispatchWork;
} // namespace detail

class Buffer {
public:
    Buffer() = default;
    explicit operator bool() const { return bool(slice_); }
    // Synchronize GPU-written data with Engine::wait before reading it on the CPU.
    std::span<std::byte> contents() const;
    uint64_t gpu_address() const;
    size_t size() const;
    // A bounded view of an already borrowed render heap. Keep its reservation
    // independent of all sibling views, including at identical GPU addresses.
    Buffer borrowed_view(size_t offset, size_t length, std::shared_ptr<const void> lease) const;

private:
    explicit Buffer(std::shared_ptr<detail::Slice> slice);
    std::shared_ptr<detail::Slice> slice_;
    friend struct detail::EngineState;
    friend class Engine;
    friend class Heap;
};

class Heap {
public:
    // Placement offsets are relative to the heap. Overlapping views alias.
    Buffer new_buffer(size_t offset, size_t length) const;
    size_t size() const { return backing_.contents().size(); }
    uint64_t gpu_address() const { return backing_.gpu_address(); }

private:
    explicit Heap(Buffer backing) : backing_(std::move(backing)) {}
    Buffer backing_;
    friend class Engine;
};

struct FunctionConstant {
    uint32_t index;
    uint32_t metal_data_type;
    // Packed component bytes (e.g. six for MTLDataTypeUShort3).
    std::span<const std::byte> bytes;
    // A name, when present, selects the constant instead of the index.
    std::string_view name{};
};

enum class LinkedAirVisibility : uint32_t { public_function, private_function, binary_function, dynamic_library };

struct LinkedAirFunction {
    std::span<const std::byte> air;
    std::string_view entry;
    std::string_view specialized_name;
    std::span<const FunctionConstant> constants;
    LinkedAirVisibility visibility;
};

uint32_t function_word(std::span<const LinkedAirFunction> linked, const LinkedAirFunction& candidate);

// Encoder-owned copy. Never expose a writable Buffer, CPU span or GPU
// address to the caller. Copies of this token share mutation history.
class InlineBytes {
public:
    explicit operator bool() const { return bool(slice_); }

private:
    std::shared_ptr<detail::Slice> slice_;
    friend struct detail::EngineState;
    friend class Engine;
};

struct Binding {
    unsigned index;
    Buffer buffer;
    size_t offset;
    size_t length;
    std::shared_ptr<const rt::AccelerationStructure> acceleration_structure{};
    InlineBytes inline_bytes{};
};

struct ThreadgroupMemory {
    unsigned index;
    size_t length;
};

enum class PixelFormat {
#define DIRECT_FORMAT(name, ...) name,
#include "tex/DirectFormats.inc"
#undef DIRECT_FORMAT
};

class Texture2D {
public:
    Texture2D() = default;
    explicit operator bool() const { return bool(buffer_); }
    std::span<std::byte> contents() const;
    uint32_t width() const;
    uint32_t height() const;
    uint32_t row_bytes() const;
    PixelFormat format() const;

private:
    Texture2D(Buffer buffer, std::shared_ptr<const detail::ImageLayout> layout);
    Buffer buffer_;
    std::shared_ptr<const detail::ImageLayout> layout_;
    friend class Engine;
    friend struct detail::EngineState;
};

enum class SamplerFilter { nearest, linear };
enum class SamplerAddress { clamp_to_edge, repeat, mirror_repeat, clamp_to_zero };

struct Sampler {
    SamplerFilter min_filter = SamplerFilter::nearest;
    SamplerFilter mag_filter = SamplerFilter::nearest;
    SamplerAddress address_s = SamplerAddress::clamp_to_edge;
    SamplerAddress address_t = SamplerAddress::clamp_to_edge;
    bool normalized_coordinates = true;
    SamplerAddress address_r = SamplerAddress::clamp_to_edge;
    unsigned mip_filter = 0;
    float min_lod = 0, max_lod = 4095.0f / 256;
    unsigned max_anisotropy = 1;
};

struct TextureBinding {
    unsigned index;
    Texture2D texture;
};

struct SamplerBinding {
    unsigned index;
    Sampler sampler;
};

// The application can write handles from either CPU or GPU. Resolve from
// declared residency, never by scanning the current argument-buffer bytes.
struct ArgumentResources {
    struct Image { uint64_t id; Texture2D texture; uint32_t flags; };
    struct State { uint64_t id; Sampler sampler; };
    std::vector<Buffer> buffers;
    std::vector<Image> images;
    std::vector<State> samplers;
    struct Table { uint64_t id; std::shared_ptr<const std::byte> storage; size_t length; };
    std::vector<Table> tables;
};

struct DispatchResources {
    std::span<const ThreadgroupMemory> threadgroup{};
    std::span<const TextureBinding> textures{};
    std::span<const SamplerBinding> samplers{};
    const ArgumentResources* arguments = nullptr;
};

struct ComputePipelineInfo {
    uint32_t static_threadgroup_bytes;
    uint32_t max_total_threads;
    uint32_t thread_execution_width;
};

class Pipeline {
public:
    Pipeline() = default;
    explicit operator bool() const { return bool(program_); }
    Size threads_per_threadgroup() const;
    unsigned thread_execution_width() const;
    size_t binary_bytes() const;
    size_t shared_memory_bytes() const;
    uint32_t buffer_mask() const;
    bool uses_texture(unsigned index) const;
    bool uses_sampler(unsigned index) const;
    bool uses_argument_table(unsigned table) const;
    bool uses_physical_addresses() const;
    bool uses_ray_intersection() const;

private:
    explicit Pipeline(std::shared_ptr<detail::Program> program);
    std::shared_ptr<detail::Program> program_;
    friend struct detail::EngineState;
    friend class Engine;
};

class Fence {
public:
    Fence() = default;
    explicit operator bool() const { return bool(completion_); }

private:
    explicit Fence(std::shared_ptr<detail::Completion> completion);
    std::shared_ptr<detail::Completion> completion_;
    friend struct detail::EngineState;
    friend class Engine;
};

class Engine {
public:
    struct Batch {
        struct Dispatch {
            Pipeline pipeline;
            std::vector<Binding> bindings;
            Size groups;
            std::optional<Buffer> indirect;
            size_t indirect_offset = 0;
            bool threads = false;
            std::vector<ThreadgroupMemory> threadgroup;
            std::vector<TextureBinding> textures;
            std::vector<SamplerBinding> samplers;
            bool barrier_before = false;
            std::shared_ptr<const ArgumentResources> arguments;
        };
        struct Blit {
            size_t before_dispatch;
            Binding source, destination;
            uint32_t row_bytes, rows, source_pitch, destination_pitch;
            uint8_t fill;
        };
        std::vector<Dispatch> dispatches;
        std::vector<Blit> blits;
        // Set by the Metal frontend only for one nonempty encoder.
        bool single_encoder = false;
    };

    explicit Engine(Backend backend);
    // The caller owns the open connection and keeps it open through teardown.
    Engine(mach_port_t connection, IovaWindow aperture);
    Engine(SharedTransport transport, IovaWindow aperture);
    Engine(std::shared_ptr<detail::Transport> transport, IovaWindow aperture);
    ~Engine();
    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;

    Buffer allocate(size_t bytes);
    InlineBytes copy_inline(std::span<const std::byte> bytes);
    // Keep the owning Turnip resource alive through the native fence. These
    // bindings carry only the existing GPU address, never an extra BO mapping.
    Buffer borrow_buffer(uint64_t address, size_t bytes, std::shared_ptr<const void> owner,
                         bool read_only = false);
    Buffer borrow_mapped_buffer(uint64_t address, size_t bytes, std::shared_ptr<const void> owner,
                                void* imported_pages, bool read_only);
    Buffer borrow_host_buffer(uint64_t address, size_t bytes, std::shared_ptr<const void> owner,
                              std::shared_ptr<detail::HostImport> host, bool read_only);
    Texture2D borrow_texture_2d(PixelFormat format, const NativeAdrenoDirectImage& image,
                                std::shared_ptr<const void> owner);
    Texture2D borrow_texture_2d(PixelFormat format, const NativeAdrenoDirectImage& image,
                                Buffer buffer);
    Heap allocate_heap(size_t bytes);
    // The caller supplies a logical byte range and keeps its mapping
    // alive until the buffer and all dispatches referencing it are released.
    // CPU access to the pages must be synchronized with GPU use.
    Buffer import_host_buffer(void* bytes, size_t length, bool read_only = false);
    Texture2D allocate_texture_2d(PixelFormat format, uint32_t width, uint32_t height);
    Texture2D import_texture_2d(PixelFormat format, uint32_t width, uint32_t height,
                                void* bytes, size_t length, uint32_t row_bytes,
                                bool read_only = false);
    // Accepts validated logical-addressing compute SPIR-V with set-0 storage
    // buffers. The frontend owns source-language compilation and validation.
    Pipeline compile(std::span<const uint32_t> spirv, std::string_view entry = "main");
    // Translates .metallib or raw .air bytes in process. The threadgroup size
    // specializes the pipeline, while buffer addresses are supplied at dispatch.
    Pipeline compile_air(std::span<const std::byte> air, std::string_view entry, Size threads,
                         std::vector<uint32_t>* translated_spirv = nullptr);
    Pipeline compile_air(std::span<const std::byte> air, std::string_view entry, Size threads,
                         std::span<const FunctionConstant> constants,
                         std::vector<uint32_t>* translated_spirv = nullptr);
    Pipeline compile_linked_air(std::span<const std::byte> air, std::string_view entry, Size threads,
                                std::span<const FunctionConstant> constants,
                                std::span<const LinkedAirFunction> linked,
                                std::vector<uint32_t>* translated_spirv = nullptr,
                                bool allow_native_subgroups = false);
    uint32_t max_threadgroup_memory_length() const;
    ComputePipelineInfo linked_air_info(std::span<const std::byte> air, std::string_view entry,
                                        std::span<const FunctionConstant> constants,
                                        std::span<const LinkedAirFunction> linked, uint32_t max_threads) const;
    Fence dispatch(const Pipeline& pipeline, std::span<const Binding> bindings, Size groups,
                   DispatchResources resources = {});
    Fence dispatch_indirect(const Pipeline& pipeline, std::span<const Binding> bindings,
                            const Buffer& indirect_buffer, size_t indirect_offset,
                            DispatchResources resources = {});
    // `accepted`, when supplied, tracks the submitted prefix of a region dispatch.
    Fence dispatch_threads(const Pipeline& pipeline, std::span<const Binding> bindings, Size grid,
                           DispatchResources resources = {}, Fence* accepted = nullptr);
    // Validate a dispatch and compile any regional variants before choosing
    // between Vulkan and the direct path. Does not submit or change a fence.
    void validate(const Batch::Dispatch& dispatch);
    Fence submit(const Batch& batch);
    // Blit positions remain relative to the original batch.
    Fence submit(std::span<const Batch::Dispatch> dispatches, std::span<const Batch::Blit> blits,
                 size_t first_dispatch);
    bool wait(const Fence& fence);
    bool wait(const Fence& fence, std::chrono::nanoseconds timeout);
    bool has_unretired_work() const;

    uint32_t chip_id() const;
    bool supports_raytracing() const;
    Backend backend() const;
    DeviceStatus device_status() const;
    CacheStats cache_stats() const;
    ShaderCacheStats shader_cache_stats() const;
    QueueStats queue_stats() const;
    // Nonblocking for process exit, including when a GPU wait is stuck.
    std::optional<ComputeStats> try_compute_stats() const;
    // Process-lifetime Metal singletons have no Engine destructor at exit.
    void report_gpu_timing() const;

private:
    explicit Engine(std::unique_ptr<detail::EngineState> state);
    Pipeline compile_program(std::shared_ptr<detail::Program> program,
                             std::span<const uint32_t> spirv, const char* entry,
                             const piano_direct_air_abi* abi = nullptr);
    Pipeline variant(const Pipeline& pipeline, Size local, bool regional,
                     const detail::ResourceBindings& resources);
    void prepare_regions(std::vector<detail::DispatchWork>& work, const Pipeline& pipeline,
                         std::span<const Binding> bindings, Size grid,
                         const detail::ResourceBindings& resources);
    std::unique_ptr<detail::EngineState> state_;
    friend struct detail::EngineState;
};

} // namespace piano::a830
