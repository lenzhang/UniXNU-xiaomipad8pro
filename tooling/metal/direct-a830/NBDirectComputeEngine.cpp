/* SPDX-License-Identifier: MIT */
#include "NBDirectComputeEngine.hpp"
#include "NativeAdrenoDirectShared.h"

#include <atomic>

#include "compiler.h"

#include <sys/sysctl.h>

#include <cstdlib>
#include <cstring>
#include <sstream>
#include <stdexcept>
#include <string>

namespace {
std::atomic<io_connect_t> direct_connection;
}

extern "C" io_connect_t piano_direct_connection(void)
{
    return direct_connection.load();
}

namespace piano::a830 {
namespace {
constexpr char knob[] = "PIANO_METAL_DIRECT_COMPUTE";

std::string boot_arguments()
{
    size_t bytes = 0;
    if (sysctlbyname("kern.bootargs", nullptr, &bytes, nullptr, 0) != 0 || !bytes)
        return {};
    std::string args(bytes, '\0');
    if (sysctlbyname("kern.bootargs", args.data(), &bytes, nullptr, 0) != 0)
        return {};
    args.resize(strnlen(args.data(), bytes));
    return args;
}

} // namespace

bool NBDirectComputeEngine::compute_requested()
{
    const char* env = std::getenv(knob);
    return env ? NBDirectComputeEngine::enabled(std::string_view(env), {})
               : NBDirectComputeEngine::enabled(std::nullopt, boot_arguments());
}
bool NBDirectComputeEngine::raytracing_requested()
{
    const char* env = std::getenv("PIANO_METAL_DIRECT_RT");
    return env && std::string_view(env) == "1";
}

bool NBDirectComputeEngine::enabled(std::optional<std::string_view> environment, std::string_view boot_args)
{
    if (environment)
        return *environment == "1";
    std::istringstream tokens{std::string(boot_args)};
    const std::string prefix = std::string(knob) + '=';
    bool opt_in = false;
    for (std::string token; tokens >> token;)
        if (token.starts_with(prefix))
            opt_in = token.substr(prefix.size()) == "1";
    return opt_in;
}

std::unique_ptr<NBDirectComputeEngine> NBDirectComputeEngine::create_if_enabled(Backend backend)
{
    if (!compute_requested())
        return {};
    return std::unique_ptr<NBDirectComputeEngine>(new NBDirectComputeEngine(std::make_shared<Engine>(backend)));
}

std::unique_ptr<NBDirectComputeEngine> NBDirectComputeEngine::create_if_enabled(mach_port_t connection,
                                                                               IovaWindow aperture)
{
    if (!compute_requested() && !raytracing_requested())
        return {};
    if (!connection)
        throw std::invalid_argument("an open Turnip connection is required");
    io_connect_t expected = IO_OBJECT_NULL;
    if (!direct_connection.compare_exchange_strong(expected, connection))
        throw std::logic_error("the Turnip connection already has a direct IOVA allocator");
    try {
        auto engine = std::unique_ptr<NBDirectComputeEngine>(
            new NBDirectComputeEngine(std::make_shared<Engine>(connection, aperture)));
        engine->borrowed_connection_ = connection;
        return engine;
    } catch (...) {
        direct_connection.store(IO_OBJECT_NULL);
        throw;
    }
}

std::unique_ptr<NBDirectComputeEngine> NBDirectComputeEngine::create_if_enabled(SharedTransport transport,
                                                                               IovaWindow aperture)
{
    if (!compute_requested())
        return {};
    return std::unique_ptr<NBDirectComputeEngine>(
        new NBDirectComputeEngine(std::make_shared<Engine>(std::move(transport), aperture)));
}

NBDirectComputeEngine::NBDirectComputeEngine(std::shared_ptr<Engine> engine)
    : engine_(std::move(engine)) {}

NBDirectComputeEngine::~NBDirectComputeEngine()
{
    engine_.reset();
    if (borrowed_connection_)
        direct_connection.store(IO_OBJECT_NULL);
}

Buffer NBDirectComputeEngine::borrow_buffer(uint64_t address, size_t length, std::shared_ptr<const void> owner)
{
    return engine_->borrow_buffer(address, length, std::move(owner));
}

Texture2D NBDirectComputeEngine::borrow_texture_2d(PixelFormat format, const NativeAdrenoDirectImage& image,
                                                    std::shared_ptr<const void> owner)
{
    return engine_->borrow_texture_2d(format, image, std::move(owner));
}

void NBDirectComputeEngine::validate(const Engine::Batch::Dispatch& dispatch)
{
    engine_->validate(dispatch);
}

Fence NBDirectComputeEngine::submit(const Engine::Batch& batch)
{
    return engine_->submit(batch);
}

std::unique_ptr<rt::GpuBvhBuilder> NBDirectComputeEngine::new_gpu_bvh_builder(std::span<const std::byte> air)
{
    return std::make_unique<rt::GpuBvhBuilder>(*engine_, air);
}

bool NBDirectComputeEngine::supports_raytracing() const { return engine_->supports_raytracing(); }

rt::Scene NBDirectComputeEngine::build_scene(std::span<const rt::Geometry> geometry,
                                            std::span<const rt::Instance> instances)
{
    return rt::build_scene(*engine_, geometry, instances);
}

Buffer NBDirectComputeEngine::new_buffer(size_t length) { return engine_->allocate(length); }
Heap NBDirectComputeEngine::new_heap(size_t length) { return engine_->allocate_heap(length); }

Buffer NBDirectComputeEngine::import_host_buffer(void* bytes, size_t length, bool read_only)
{
    return engine_->import_host_buffer(bytes, length, read_only);
}

Texture2D NBDirectComputeEngine::new_texture_2d(PixelFormat format, uint32_t width, uint32_t height)
{
    return engine_->allocate_texture_2d(format, width, height);
}

Texture2D NBDirectComputeEngine::import_texture_2d(PixelFormat format, uint32_t width, uint32_t height,
                                                   void* bytes, size_t length, uint32_t row_bytes,
                                                   bool read_only)
{
    return engine_->import_texture_2d(format, width, height, bytes, length, row_bytes, read_only);
}

Pipeline NBDirectComputeEngine::new_pipeline(std::span<const uint32_t> spirv, std::string_view entry)
{
    return engine_->compile(spirv, entry);
}

Pipeline NBDirectComputeEngine::new_pipeline(std::span<const std::byte> air,
                                            std::string_view entry, Size threads)
{
    return engine_->compile_air(air, entry, threads);
}

Pipeline NBDirectComputeEngine::new_pipeline(std::span<const std::byte> air,
                                            std::string_view entry, Size threads,
                                            std::span<const FunctionConstant> constants)
{
    return engine_->compile_air(air, entry, threads, constants);
}

NBDirectComputeCommandEncoder NBDirectComputeEngine::new_encoder()
{
    return NBDirectComputeCommandEncoder(engine_);
}

bool NBDirectComputeEngine::wait(const Fence& fence, std::chrono::nanoseconds timeout)
{
    return !fence || engine_->wait(fence, timeout);
}

NBDirectComputeCommandEncoder::NBDirectComputeCommandEncoder(std::shared_ptr<Engine> engine)
    : engine_(std::move(engine))
{
    static_assert(std::tuple_size_v<decltype(bindings_)> == PIANO_DIRECT_BINDINGS);
}

void NBDirectComputeCommandEncoder::check_open() const
{
    if (!engine_ || committed_)
        throw std::logic_error("direct compute encoder already committed");
}

void NBDirectComputeCommandEncoder::set_pipeline(Pipeline pipeline)
{
    check_open();
    pipeline_ = std::move(pipeline);
}

void NBDirectComputeCommandEncoder::set_buffer(unsigned index, Buffer buffer, size_t offset, size_t length)
{
    check_open();
    if (index >= bindings_.size())
        throw std::invalid_argument("direct compute buffer slot is out of range");
    if (!buffer) {
        bindings_[index].reset();
        return;
    }
    bindings_[index] = Binding{index, std::move(buffer), offset, length};
}

void NBDirectComputeCommandEncoder::dispatch_threadgroups(Size groups, Size threads_per_threadgroup)
{
    record(groups, threads_per_threadgroup);
}

void NBDirectComputeCommandEncoder::set_bytes(unsigned index, const void* bytes, size_t length)
{
    check_open();
    if (index >= bindings_.size() || (!bytes && length))
        throw std::invalid_argument("invalid inline compute buffer binding");
    if (!length) {
        bindings_[index].reset();
        return;
    }
    auto buffer = engine_->allocate(length);
    std::memcpy(buffer.contents().data(), bytes, length);
    set_buffer(index, std::move(buffer), 0, length);
}

void NBDirectComputeCommandEncoder::set_acceleration_structure(
    unsigned index, std::shared_ptr<const rt::AccelerationStructure> structure)
{
    check_open();
    if (index >= bindings_.size())
        throw std::invalid_argument("direct compute buffer slot is out of range");
    if (structure)
        bindings_[index] = structure->bind(index);
    else
        bindings_[index].reset();
}

void NBDirectComputeCommandEncoder::set_threadgroup_memory_length(unsigned index, size_t length)
{
    check_open();
    if (index >= threadgroup_.size())
        throw std::invalid_argument("direct compute threadgroup memory slot is out of range");
    threadgroup_[index] = length;
}

void NBDirectComputeCommandEncoder::set_texture(unsigned index, Texture2D texture)
{
    check_open();
    if (index >= textures_.size())
        throw std::invalid_argument("compute texture slot is out of range");
    textures_[index] = std::move(texture);
}

void NBDirectComputeCommandEncoder::set_sampler(unsigned index, std::optional<Sampler> sampler)
{
    check_open();
    if (index >= samplers_.size())
        throw std::invalid_argument("compute sampler slot is out of range");
    samplers_[index] = sampler;
}

void NBDirectComputeCommandEncoder::dispatch_threads(Size grid, Size threads_per_threadgroup)
{
    record(grid, threads_per_threadgroup, {}, 0, true);
}

void NBDirectComputeCommandEncoder::dispatch_indirect(Buffer indirect_buffer, size_t indirect_offset,
                                                       Size threads_per_threadgroup)
{
    record({}, threads_per_threadgroup, std::move(indirect_buffer), indirect_offset);
}

void NBDirectComputeCommandEncoder::record(Size groups, Size threads_per_threadgroup,
                                            std::optional<Buffer> indirect, size_t indirect_offset,
                                            bool threads)
{
    check_open();
    if (!pipeline_ || threads_per_threadgroup != pipeline_.threads_per_threadgroup())
        throw std::invalid_argument("threadgroup size must match the compiled compute pipeline");

    if (!indirect && (!groups[0] || !groups[1] || !groups[2]))
        return;

    Engine::Batch::Dispatch dispatch{.pipeline = pipeline_, .groups = groups,
                                     .indirect = std::move(indirect), .indirect_offset = indirect_offset,
                                     .threads = threads};
    for (const auto& binding : bindings_)
        if (binding)
            dispatch.bindings.push_back(*binding);
    for (unsigned index = 0; index < threadgroup_.size(); ++index)
        if (threadgroup_[index])
            dispatch.threadgroup.push_back({index, threadgroup_[index]});
    for (unsigned index = 0; index < textures_.size(); ++index)
        if (textures_[index])
            dispatch.textures.push_back({index, textures_[index]});
    for (unsigned index = 0; index < samplers_.size(); ++index)
        if (samplers_[index])
            dispatch.samplers.push_back({index, *samplers_[index]});
    batch_.dispatches.push_back(std::move(dispatch));
}

Fence NBDirectComputeCommandEncoder::commit()
{
    check_open();
    committed_ = true;
    const auto batch = std::move(batch_);
    last_fence_ = engine_->submit(batch);
    return last_fence_;
}

} // namespace piano::a830
