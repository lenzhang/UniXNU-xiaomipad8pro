/* SPDX-License-Identifier: MIT */
#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>

namespace piano::a830 {

inline constexpr unsigned queue_depth = 4;

enum class Backend { mock, iokit };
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
    Fence dispatch(const Pipeline& pipeline, std::span<const Binding> bindings, Size groups);
    bool wait(const Fence& fence, std::chrono::nanoseconds timeout = std::chrono::seconds(5));

    uint32_t chip_id() const;
    CacheStats cache_stats() const;
    QueueStats queue_stats() const;

private:
    explicit Engine(std::unique_ptr<detail::EngineState> state);
    std::unique_ptr<detail::EngineState> state_;
    friend struct detail::EngineState;
};

} // namespace piano::a830
