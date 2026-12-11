/* SPDX-License-Identifier: MIT */
#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

namespace piano::a830 {

inline constexpr unsigned queue_depth = 4;
inline constexpr unsigned buffer_slots = 31;

enum class Backend { mock, iokit, automatic };
using Size = std::array<uint32_t, 3>;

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

struct DeviceStatus {
    uint64_t faults;
    uint64_t suspends;
    uint64_t recoveries;
};

namespace detail {
struct Slice;
struct Program;
struct Completion;
struct EngineState;
} // namespace detail

class Buffer {
public:
    Buffer() = default;
    explicit operator bool() const { return bool(slice_); }
    // Synchronize GPU-written data with Engine::wait before reading it on the CPU.
    std::span<std::byte> contents() const;
    uint64_t gpu_address() const;

private:
    explicit Buffer(std::shared_ptr<detail::Slice> slice);
    std::shared_ptr<detail::Slice> slice_;
    friend struct detail::EngineState;
    friend class Engine;
};

struct Binding {
    unsigned index;
    Buffer buffer;
    size_t offset;
    size_t length;
};

class Pipeline {
public:
    Pipeline() = default;
    explicit operator bool() const { return bool(program_); }
    Size threads_per_threadgroup() const;
    unsigned thread_execution_width() const;
    size_t binary_bytes() const;
    size_t shared_memory_bytes() const;
    bool uses_physical_addresses() const;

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
    explicit Engine(Backend backend);
    ~Engine();
    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;

    Buffer allocate(size_t bytes);
    // Accepts validated logical-addressing compute SPIR-V with set-0 storage
    // buffers. The frontend owns source-language compilation and validation.
    Pipeline compile(std::span<const uint32_t> spirv, std::string_view entry = "main");
    // Translates .metallib or raw .air bytes in process. The threadgroup size
    // specializes the pipeline, while buffer addresses are supplied at dispatch.
    Pipeline compile_air(std::span<const std::byte> air, std::string_view entry, Size threads,
                         std::vector<uint32_t>* translated_spirv = nullptr);
    Fence dispatch(const Pipeline& pipeline, std::span<const Binding> bindings, Size groups);
    bool wait(const Fence& fence, std::chrono::nanoseconds timeout = std::chrono::seconds(5));

    uint32_t chip_id() const;
    Backend backend() const;
    DeviceStatus device_status() const;
    CacheStats cache_stats() const;
    QueueStats queue_stats() const;

private:
    explicit Engine(std::unique_ptr<detail::EngineState> state);
    Pipeline upload(std::shared_ptr<detail::Program> program);
    std::unique_ptr<detail::EngineState> state_;
    friend struct detail::EngineState;
};

} // namespace piano::a830
