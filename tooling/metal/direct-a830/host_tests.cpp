/* SPDX-License-Identifier: MIT */
#include "NBDirectComputeEngine.hpp"
#include "PianoGpuInputs.h"
#include "pm4.hpp"
#include "spirv_file.hpp"
#include "transport.hpp"

#include <mach-o/dyld.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <thread>

#include "AdrenoPM4.h"
#include "fd6_hw.h"
#include "adreno_pm4.xml.h"
#include "spirv.h"

namespace {
using namespace piano::a830;
using namespace piano::a830::detail;
using namespace std::chrono_literals;

#define REQUIRE(test) do { if (!(test)) throw std::runtime_error(#test); } while (false)

template<class Call>
void expect_error(Call call)
{
    try {
        call();
    } catch (const std::exception&) {
        return;
    }
    throw std::runtime_error("expected an error");
}

auto vector_args(Engine& engine, size_t bytes = 4096)
{
    return std::array{
        Binding{0, engine.allocate(bytes), 0, bytes},
        Binding{1, engine.allocate(bytes), 0, bytes},
        Binding{2, engine.allocate(bytes), 0, bytes},
    };
}

void queue_test(std::span<const uint32_t> spirv)
{
    Engine engine(Backend::mock);
    REQUIRE(engine.chip_id() == PIANO_GPU_CHIP_ID);
    auto pipeline = engine.compile(spirv);
    REQUIRE(pipeline.thread_execution_width() == 64);
    REQUIRE(pipeline.threads_per_threadgroup() == (Size{64, 1, 1}));

    // Each argument occupies a distinct backing BO, exercising the retention
    // IBs independently of the command, preamble, program and writeback.
    auto args = vector_args(engine, 32 * 1024);
    const auto pending_address = args[0].buffer.gpu_address();
    std::array<Fence, queue_depth> fences;
    for (auto& fence : fences)
        fence = engine.dispatch(pipeline, args, {16, 1, 1});
    REQUIRE(engine.queue_stats().in_flight == 4);
    REQUIRE(engine.queue_stats().peak_in_flight == 4);
    REQUIRE(engine.queue_stats().backpressure == 0);
    REQUIRE(!engine.wait(fences.back(), 0ns));

    args = {};
    pipeline = {};
    {
        auto another = engine.allocate(32 * 1024);
        REQUIRE(another.gpu_address() != pending_address);
    }
    REQUIRE(engine.wait(fences.back()));
    for (const auto& fence : fences)
        REQUIRE(engine.wait(fence, 0ns));
    REQUIRE(engine.queue_stats().in_flight == 0);

    auto reused = engine.allocate(32 * 1024);
    REQUIRE(reused.gpu_address() == pending_address);
    std::cout << "4 active submissions, wrapped native fences, retained and reused BOs\n";
}

void backpressure_test(std::span<const uint32_t> spirv)
{
    auto engine = make_mock_engine({.max_jobs = 1});
    const auto args = vector_args(*engine);
    const auto pipeline = engine->compile(spirv);
    std::array<Fence, 7> fences;
    for (auto& fence : fences)
        fence = engine->dispatch(pipeline, args, {1, 1, 1});
    REQUIRE(engine->queue_stats().backpressure == 6);
    REQUIRE(engine->queue_stats().peak_in_flight == 1);
    REQUIRE(engine->wait(fences.front(), 0ns));
    REQUIRE(engine->wait(fences.back()));

    Engine four(Backend::mock);
    const auto bindings = vector_args(four);
    const auto shader = four.compile(spirv);
    Fence last;
    for (unsigned i = 0; i < 19; ++i)
        last = four.dispatch(shader, bindings, {1, 1, 1});
    REQUIRE(four.queue_stats().submitted == 19);
    REQUIRE(four.queue_stats().in_flight == 4);
    REQUIRE(four.wait(last));
    REQUIRE(four.queue_stats().in_flight == 0);
}

void cache_test()
{
    Engine engine(Backend::mock);
    const auto base = engine.cache_stats();
    constexpr std::array<size_t, 8> sizes{128, 513, 1024, 3000, 8192, 16384, 32768, 1048576};
    for (unsigned i = 0; i < 8192; ++i) {
        const size_t size = sizes[i % sizes.size()];
        auto buffer = engine.allocate(size);
        REQUIRE(buffer.gpu_address() > UINT32_MAX);
        REQUIRE(buffer.gpu_address() % 256 == 0);
        REQUIRE(buffer.contents().size() == size);
        REQUIRE(buffer.contents().front() == std::byte{0});
        REQUIRE(buffer.contents().back() == std::byte{0});
        buffer.contents().front() = std::byte{0x62};
        buffer.contents().back() = std::byte{0x18};
    }
    const auto end = engine.cache_stats();
    const auto cycles = end.allocations - base.allocations;
    const auto hits = end.reuses - base.reuses;
    REQUIRE(cycles == 8192);
    REQUIRE(hits * 100 > cycles * 95);
    REQUIRE(end.backing_objects - base.backing_objects <= sizes.size());
    std::cout << hits << '/' << cycles << " reused (" << 100.0 * hits / cycles << "%)\n";
}

void concurrent_cache_test()
{
    Engine engine(Backend::mock);
    std::atomic_bool ok{true};
    const auto worker = [&] {
        for (unsigned i = 0; i < 256; ++i) {
            auto first = engine.allocate(768);
            auto second = engine.allocate(768);
            if (first.gpu_address() == second.gpu_address())
                ok = false;
            std::memset(first.contents().data(), 0x40, first.contents().size());
            std::memset(second.contents().data(), 0x81, second.contents().size());
            if (first.contents().back() != std::byte{0x40} || second.contents().back() != std::byte{0x81})
                ok = false;
        }
    };
    {
        std::array workers{std::jthread(worker), std::jthread(worker),
                           std::jthread(worker), std::jthread(worker)};
    }
    REQUIRE(ok);
}

void allocator_rollback_test()
{
    // Fail a map after the native BO was allocated. The next allocation must
    // reuse the extent once rollback frees the original handle.
    const std::array faults{MockFault::bo_map, MockFault::cpu_map};
    for (auto point : faults) {
        auto expected_engine = make_mock_engine({});
        const auto existing = unsigned(expected_engine->cache_stats().backing_objects);
        const auto expected = expected_engine->allocate(64 * 1024).gpu_address();
        auto engine = make_mock_engine({.fault = point, .fail_on = existing + 1});
        expect_error([&] { engine->allocate(64 * 1024); });
        auto retry = engine->allocate(64 * 1024);
        REQUIRE(retry.gpu_address() == expected);
    }

    auto engine = make_mock_engine({.fault = MockFault::free_bo});
    {
        auto large = engine->allocate(16 * 1024 * 1024);
        REQUIRE(large);
    }
    expect_error([&] { engine->allocate(4); });
}

void loss_test(std::span<const uint32_t> spirv)
{
    auto engine = make_mock_engine({.fault = MockFault::submit_reply});
    const auto args = vector_args(*engine);
    const auto pipeline = engine->compile(spirv);
    expect_error([&] { engine->dispatch(pipeline, args, {1, 1, 1}); });
    expect_error([&] { engine->allocate(4); });
    expect_error([&] { engine->dispatch(pipeline, args, {1, 1, 1}); });

    auto wait_error = make_mock_engine({.fault = MockFault::wait_error});
    const auto wait_args = vector_args(*wait_error);
    auto fence = wait_error->dispatch(wait_error->compile(spirv), wait_args, {1, 1, 1});
    expect_error([&] { wait_error->wait(fence); });
    expect_error([&] { wait_error->allocate(4); });
}

void range_test(std::span<const uint32_t> spirv)
{
    Engine engine(Backend::mock);
    Engine foreign(Backend::mock);
    auto args = vector_args(engine);
    const auto pipeline = engine.compile(spirv);

    expect_error([&] { engine.allocate(0); });
    expect_error([&] { engine.allocate(size_t(-1)); });
    expect_error([&] { engine.compile(spirv.first(4)); });
    expect_error([&] { engine.compile(spirv, "missing-entry"); });
    auto physical_spirv = std::vector(spirv.begin(), spirv.end());
    for (size_t i = 5; i < physical_spirv.size(); i += physical_spirv[i] >> 16) {
        if ((physical_spirv[i] & 0xffff) == SpvOpMemoryModel) {
            physical_spirv[i + 1] = SpvAddressingModelPhysicalStorageBuffer64;
            break;
        }
    }
    expect_error([&] { engine.compile(physical_spirv); });
    REQUIRE(engine.wait(engine.dispatch(pipeline, {}, {0, 1, 1}), 0ns));
    expect_error([&] { engine.dispatch(pipeline, std::span(args).first(2), {1, 1, 1}); });
    expect_error([&] { engine.dispatch(pipeline, args, {UINT32_MAX, 1, 1}); });
    expect_error([&] { foreign.dispatch(pipeline, args, {1, 1, 1}); });

    args[0].offset = 1;
    args[0].length = 4092;
    expect_error([&] { engine.dispatch(pipeline, args, {1, 1, 1}); });
    args[0].offset = 8;
    expect_error([&] { engine.dispatch(pipeline, args, {1, 1, 1}); });
    args[0].offset = 4;
    const auto fence = engine.dispatch(pipeline, args, {1, 1, 1});
    expect_error([&] { foreign.wait(fence); });
    REQUIRE(engine.wait(fence));
    REQUIRE(engine.queue_stats().submitted == 1);
}

void pm4_test(std::span<const uint32_t> spirv)
{
    piano_direct_shader shader{};
    const char* error = nullptr;
    REQUIRE(piano_direct_compile(PIANO_GPU_CHIP_ID, 0, spirv.data(), spirv.size(),
                                 "main", &shader, &error) == 0);
    std::unique_ptr<void, decltype(&std::free)> program(shader.binary, std::free);
    REQUIRE(shader.driver_ubo >= 0);
    REQUIRE(shader.subgroup_size == 64 && !shader.supports_double_threadsize);
    const auto preamble = build_preamble();
    REQUIRE(validate_preamble(preamble));

    Dispatch dispatch{
        shader, {7, 1, 1},
        {UINT64_C(0x612345000), preamble.size() * sizeof(uint32_t)},
        {UINT64_C(0x612346000), 8192},
        {UINT64_C(0x612348000), 256},
        {UINT64_C(0x612348100), 64},
        {UINT64_C(0x612349000), 4},
        {{{UINT64_C(0x61234a000), 4096}, {UINT64_C(0x61234b000), 4096},
          {UINT64_C(0x61234c000), 4096}}},
        13,
    };
    const auto table = pack_arguments(dispatch);
    const auto stream = build_dispatch(dispatch);
    REQUIRE(validate_dispatch(stream, dispatch, table));

    std::vector<AdrenoPM4Packet> decoded(stream.size());
    size_t packets = 0;
    REQUIRE(AdrenoPM4Plan(stream.data(), stream.size(), decoded.data(), decoded.size(), &packets) ==
            AdrenoPM4Success);
    decoded.resize(packets);
    REQUIRE(decoded.front().type == 7 && decoded.front().identifier == CP_INDIRECT_BUFFER);
    REQUIRE(stream[2] == 6);
    REQUIRE(decoded.back().identifier == CP_EVENT_WRITE7);

    unsigned buffer_address_packets = 0;
    for (const auto pkt : decoded) {
        const auto data = std::span(stream).subspan(pkt.header_word + 1, pkt.payload_words);
        if (pkt.type == 4 && pkt.identifier == REG_A6XX_SP_CS_BASE) {
            REQUIRE(data.size() == 2 && data[0] == 0x12346000 && data[1] == 6);
            ++buffer_address_packets;
        }
        if (pkt.type == 7 && pkt.identifier == CP_LOAD_STATE6_FRAG &&
            (data[0] & CP_LOAD_STATE6_0_DST_OFF__MASK) == PIANO_DIRECT_ARGUMENT_UBO) {
            REQUIRE(data.size() == 5 && data[3] == 0x12348000);
            REQUIRE((data[4] & A6XX_UBO_1_BASE_HI__MASK) == 6);
            REQUIRE((data[4] >> A6XX_UBO_1_SIZE__SHIFT) == 3);
            REQUIRE(table[0] == 0x1234a000 && table[1] == 6 && table[2] == 4096);
            REQUIRE(table[4] == 0x1234b000 && table[5] == 6 && table[6] == 4096);
            REQUIRE(table[8] == 0x1234c000 && table[9] == 6 && table[10] == 4096);
            ++buffer_address_packets;
        }
    }
    REQUIRE(buffer_address_packets == 2);

    // Every single-bit corruption of either IB must be rejected.
    const auto flip = [](const auto& original, auto validate) {
        auto changed = original;
        for (size_t i = 0; i < changed.size(); ++i) {
            for (unsigned bit = 0; bit < 32; ++bit) {
                changed[i] ^= uint32_t(1) << bit;
                REQUIRE(!validate(changed));
                changed[i] ^= uint32_t(1) << bit;
            }
        }
    };
    flip(preamble, validate_preamble);
    flip(stream, [&](auto words) { return validate_dispatch(words, dispatch, table); });
    flip(table, [&](auto words) { return validate_dispatch(stream, dispatch, words); });
    REQUIRE(!validate_dispatch(std::span(stream).first(stream.size() - 1), dispatch, table));

    // Exercise the FS instrlen workaround without relying on a particular
    // register allocation to make the test shader cross the cache threshold.
    shader.instruction_cache_units = 1;
    REQUIRE(validate_dispatch(build_dispatch(dispatch), dispatch, table));
    dispatch.arguments[0].address = UINT64_MAX - 3;
    expect_error([&] { build_dispatch(dispatch); });
    std::cout << (preamble.size() + stream.size() + table.size()) * 32 << " single-bit corruptions rejected\n";
}

void bridge_test(std::span<const uint32_t> spirv)
{
    REQUIRE(!NBDirectComputeEngine::enabled(std::nullopt, "debug=0x14e"));
    REQUIRE(NBDirectComputeEngine::enabled(std::nullopt, "debug=0x14e PIANO_METAL_DIRECT_COMPUTE=1"));
    REQUIRE(!NBDirectComputeEngine::enabled(std::nullopt, "PREFIX_PIANO_METAL_DIRECT_COMPUTE=1"));
    REQUIRE(!NBDirectComputeEngine::enabled("0", "PIANO_METAL_DIRECT_COMPUTE=1"));
    REQUIRE(NBDirectComputeEngine::enabled("1", "PIANO_METAL_DIRECT_COMPUTE=0"));
    setenv("PIANO_METAL_DIRECT_COMPUTE", "0", 1);
    REQUIRE(!NBDirectComputeEngine::create_if_enabled(Backend::mock));
    setenv("PIANO_METAL_DIRECT_COMPUTE", "1", 1);
    auto direct = NBDirectComputeEngine::create_if_enabled(Backend::mock);
    REQUIRE(direct);

    const auto pipeline = direct->new_pipeline(spirv);
    auto encoder = direct->new_encoder();
    encoder.set_pipeline(pipeline);
    std::array<Buffer, 3> buffers;
    for (unsigned i = 0; i < buffers.size(); ++i) {
        buffers[i] = direct->new_buffer(4096);
        encoder.set_buffer(i, buffers[i], 0, 4096);
    }

    expect_error([&] { encoder.dispatch_threadgroups({1, 1, 1}, {32, 1, 1}); });
    encoder.dispatch_threadgroups({1, 1, 1}, pipeline.threads_per_threadgroup());
    encoder.set_buffer(0, {}, 0, 0);
    encoder.dispatch_threadgroups({0, 1, 1}, pipeline.threads_per_threadgroup());
    auto fence = encoder.commit();
    REQUIRE(!direct->wait(fence, 0ns));
    REQUIRE(direct->wait(fence));
    expect_error([&] { encoder.commit(); });
    REQUIRE(direct->wait(direct->new_encoder().commit()));
}

void no_runtime_vulkan()
{
    for (uint32_t i = 0; i < _dyld_image_count(); ++i) {
        const std::string_view image = _dyld_get_image_name(i);
        REQUIRE(image.find("vulkan") == std::string_view::npos);
        REQUIRE(image.find("MoltenVK") == std::string_view::npos);
    }
}
} // namespace

int main(int argc, char** argv)
{
    if (argc != 3)
        return 2;
    const std::string_view name(argv[1]);
    try {
        no_runtime_vulkan();
        if (name == "cache")
            cache_test();
        else if (name == "concurrent-cache")
            concurrent_cache_test();
        else if (name == "allocator-rollback")
            allocator_rollback_test();
        else {
            const auto spirv = read_spirv(argv[2]);
            if (name == "depth-four")
                queue_test(spirv);
            else if (name == "backpressure")
                backpressure_test(spirv);
            else if (name == "loss")
                loss_test(spirv);
            else if (name == "ranges")
                range_test(spirv);
            else if (name == "pm4")
                pm4_test(spirv);
            else if (name == "frontend-bridge")
                bridge_test(spirv);
            else
                return 2;
        }
        no_runtime_vulkan();
    } catch (const std::exception& error) {
        std::cerr << name << " failed: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
