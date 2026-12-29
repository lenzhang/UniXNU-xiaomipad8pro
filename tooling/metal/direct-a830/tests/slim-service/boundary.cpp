/* SPDX-License-Identifier: MIT */
// The Direct compiler called here against the same compiler behind the driver's messages, function by function: limits,
// SPIR-V, binding ABI, linked stages, machine code and the text of a refusal are the same bytes. Then what a miss and a hit
// cost, and what the messages do with another build, a damaged request, a service that dies and many callers.
//   boundary [--corpus] METALLIB...      --corpus: only the comparison
// The compiler library links before the loopback library, so piano_direct_* here is the compiler itself and piano_target_* the
// driver's side of it.
#include "../../service/DirectTargetClient.h"
#include "../../service/DirectTargetCodec.hpp"
#include "../../service/DirectTargetService.h"
#include "PianoGpuInputs.h"
#include "loopback.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <dlfcn.h>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <thread>

extern "C" bool piano_air_functions(const void*, size_t, void*, void (*)(void*, const uint8_t*, size_t, uint32_t));
extern "C" bool piano_air_constant_indices_typed(const void*, size_t, const char*, void*, void (*)(void*, uint32_t, uint32_t, size_t));

namespace {

using namespace piano::a830::target;
constexpr uint64_t trap = 0x200000;

std::atomic<unsigned> checks, failures;
bool check(bool ok, const std::string& what)
{
    ++checks;
    if (!ok) {
        ++failures;
        std::printf("FAIL %s\n", what.c_str());
    }
    return ok;
}

struct Function {
    std::string name;
    uint32_t stage;
    std::vector<piano_direct_function_constant> constants;
};
struct Library {
    std::string path;
    Bytes bytes;
    std::vector<Function> functions;
};

Library load(const char* path)
{
    std::ifstream file(path, std::ios::binary);
    Library library{path, {std::istreambuf_iterator<char>(file), {}}, {}};
    const auto visit = +[](void* context, const uint8_t* name, size_t length, uint32_t stage) {
        static_cast<Library*>(context)->functions.push_back({{reinterpret_cast<const char*>(name), length}, stage, {}});
    };
    if (!piano_air_functions(library.bytes.data(), library.bytes.size(), &library, visit))
        check(false, "list the functions of " + library.path);
    for (auto& f : library.functions) {
        // Zeros, as piano-direct-batch-compile gives them; 125 is MPS's largest batch, where zero folds every texture slot into one.
        const auto zero = +[](void* context, uint32_t index, uint32_t type, size_t size) {
            static const uint8_t zeros[32]{}, one[32] = {1};
            if (size <= sizeof zeros)
                static_cast<Function*>(context)->constants.push_back({.index = index, .metal_data_type = type,
                                                                      .bytes = index == 125 ? one : zeros, .length = size});
        };
        piano_air_constant_indices_typed(library.bytes.data(), library.bytes.size(), f.name.c_str(), &f, zero);
    }
    return library;
}

// Either everything a compile gives, or the text of its refusal.
struct Result {
    Bytes bytes;
    std::string refusal;
    bool operator==(const Result&) const = default;
};
using Error = std::array<char, 2048>;

decltype(&piano_direct_compile_grid_partition_entry) client_native;

template<bool client>
Result compute(const Library& library, const Function& f, uint32_t width = 32)
{
    struct Kernel {
        const char* metal;
        Writer out;
        std::string refusal;
    } kernel{f.name.c_str(), {}, {}};
    const auto caps = piano_direct_compute_capabilities(PIANO_GPU_CHIP_ID);
    Error error{};
    piano_direct_compute_info info{};
    const auto limits = client ? piano_target_linked_air_info : piano_direct_linked_air_info;
    if (limits(library.bytes.data(), library.bytes.size(), kernel.metal, true, f.constants.data(), f.constants.size(), nullptr, 0,
               1024, caps, &info, error.data(), error.size()))
        return {{}, error.data()};
    kernel.out.put(info);
    // As Engine::compile_program: every binding as a texture, then none where the first used one.
    const auto consume = +[](void* context, const uint32_t* words, size_t count, const char* entry, const piano_direct_air_abi* abi) {
        auto& k = *static_cast<Kernel*>(context);
        k.out.array(words, count);
        k.out.text(entry);
        put_abi(k.out, *abi);
        const auto native = client ? client_native : piano_direct_compile_grid_partition_entry;
        for (const uint32_t mask : {UINT32_MAX, 0u}) {
            piano_direct_shader shader{};
            const char* why = nullptr;
            if (native(PIANO_GPU_CHIP_ID, trap, words, count, entry, k.metal, abi, mask, PIANO_GRID_WHOLE, &shader, &why)) {
                k.refusal = why;
                return -1;
            }
            k.out.put(piano::a830::direct_cache_format::encode(shader, Name{}));
            k.out.array(static_cast<const uint8_t*>(shader.binary), shader.binary_bytes);
            std::free(shader.binary);
            if (!shader.isam_bindings)
                break;
        }
        return 0;
    };
    const uint32_t local[3] = {width, 1, 1};
    const auto translate = client ? piano_target_translate_linked_air : piano_direct_translate_linked_air;
    if (translate(library.bytes.data(), library.bytes.size(), kernel.metal, local, true, f.constants.data(), f.constants.size(),
                  nullptr, 0, caps, consume, &kernel, error.data(), error.size()))
        return {{}, kernel.refusal.empty() ? error.data() : kernel.refusal};
    return {std::move(kernel.out.bytes), {}};
}

template<bool client>
Result render(const Library& library, const Function& vertex, const Function* fragment)
{
    struct Pipeline {
        Writer out;
        std::string refusal;
    } pipeline;
    gfx_air_options options{};
    options.samples = 1;
    options.color_formats[0] = 70; // MTLPixelFormatRGBA8Unorm
    const auto consume = +[](void* context, const gfx_air_stage* const* stages) {
        auto& p = *static_cast<Pipeline*>(context);
        put_stages(p.out, stages);
        const auto receive = +[](void* to, const void* bytes, size_t size) {
            static_cast<Pipeline*>(to)->out.array(static_cast<const uint8_t*>(bytes), size);
        };
        const gfx_texture_classes classes[2]{};
        const char* why = nullptr;
        if ((client ? piano_target_render_native : piano_target_pack_native)(stages, classes, receive, &p, &why))
            return 0;
        p.refusal = why;
        return -1;
    };
    const auto& none = vertex.constants;
    const auto& second = fragment ? fragment->constants : none;
    (client ? piano_target_specialize : piano_render_gfx_specialize)(vertex.constants.data(), vertex.constants.size(), second.data(),
                                                                     fragment ? second.size() : 0, nullptr, 0, nullptr, 0);
    Error error{};
    const auto translate = client ? piano_target_translate_render : piano_render_translate_air;
    const auto status = translate(library.bytes.data(), library.bytes.size(), fragment ? library.bytes.data() : nullptr,
                                  fragment ? library.bytes.size() : 0, vertex.name.c_str(), fragment ? fragment->name.c_str() : nullptr,
                                  &options, consume, &pipeline, error.data(), error.size());
    if (!client)
        piano_render_gfx_clear_specialization();
    if (status)
        return {{}, pipeline.refusal.empty() ? error.data() : pipeline.refusal};
    return {std::move(pipeline.out.bytes), {}};
}

struct Tally {
    std::atomic<unsigned> kernels, pipelines, refusals;
};

bool same(const Result& direct, const Result& client, const std::string& what, Tally& tally)
{
    tally.refusals += !direct.refusal.empty();
    if (direct == client)
        return check(true, what);
    return check(false, what + ": " + (direct.refusal.empty() ? std::to_string(direct.bytes.size()) + " bytes" : direct.refusal) +
                            " | " + (client.refusal.empty() ? std::to_string(client.bytes.size()) + " bytes" : client.refusal));
}

void compare(const Library& library, Tally& tally)
{
    std::vector<const Function*> vertices;
    for (const auto& f : library.functions)
        if (f.stage == 1)
            vertices.push_back(&f);
    std::atomic<size_t> next{0};
    const auto work = [&] {
        for (size_t i; (i = next++) < library.functions.size();) {
            const auto& f = library.functions[i];
            const auto what = library.path.substr(library.path.rfind('/') + 1) + " " + f.name;
            if (f.stage == 3) {
                ++tally.kernels;
                same(compute<false>(library, f), compute<true>(library, f), what, tally);
            } else if (f.stage == 1) {
                ++tally.pipelines;
                same(render<false>(library, f, nullptr), render<true>(library, f, nullptr), what, tally);
            } else if (f.stage == 2 && !vertices.empty()) {
                // With the first vertex function that it links to, or the last one's refusal.
                ++tally.pipelines;
                for (const auto* vertex : vertices)
                    if (const auto direct = render<false>(library, *vertex, &f); direct.refusal.empty() || vertex == vertices.back()) {
                        same(direct, render<true>(library, *vertex, &f), what + " after " + vertex->name, tally);
                        break;
                    }
            }
        }
    };
    std::vector<std::thread> threads;
    for (int i = 0; i < 4; ++i)
        threads.emplace_back(work);
    for (auto& thread : threads)
        thread.join();
}

std::atomic<size_t> damage_at;
std::atomic<int> damage_by;

void behaviour(const Library& library, const Function& kernel, const Function& other)
{
    const auto fresh = [] { piano_loopback_forget(); };
    const auto spent = [](auto&& call) {
        const auto before = piano_loopback_stats();
        const Result result = call();
        const auto after = piano_loopback_stats();
        return std::tuple{result, after.requests - before.requests, after.builds - before.builds};
    };
    const auto compile = [&] { return compute<true>(library, kernel); };

    piano_target_device(PIANO_GPU_CHIP_ID, trap);
    fresh();
    const auto [first, miss_requests, miss_builds] = spent(compile);
    const auto [again, hit_requests, hit_builds] = spent(compile);
    std::printf("a kernel: miss %llu requests %llu builds, hit %llu requests %llu builds\n", miss_requests, miss_builds, hit_requests,
                hit_builds);
    check(first.refusal.empty() && miss_requests == 2 && miss_builds == 2,
          "a new kernel is one request for its limits and one for its binding ABI and code together");
    check(first == again && hit_requests == 2 && !hit_builds, "a kernel Metal's cache has is compiled by no one");

    // Every fact that changes the code is part of the request.
    const auto count = [&](auto&& call) { return std::get<2>(spent(call)); };
    check(count([&] { return compute<true>(library, kernel, 16); }) == 1, "another threadgroup size is another variant");
    check(count([&] { return compute<true>(library, other); }) == 2, "another function is another variant");
    piano_target_device(0, 0);
    fresh();
    const auto [unbound, requests, builds] = spent(compile);
    check(unbound == first && requests > 2 && builds == requests, "without a device the translation comes alone, with the same code after it");
    piano_target_device(PIANO_GPU_CHIP_ID, trap + 0x1000);
    fresh();
    const auto [elsewhere, x, for_another] = spent(compile);
    check(elsewhere == first && for_another == builds, "code that came along for another device is not taken for this one's");
    piano_target_device(PIANO_GPU_CHIP_ID, trap);

    // Another build on the other side, and a request that was damaged on its way: said, not guessed, and not remembered.
    const auto damaged = [&](size_t at, int by, const char* expected, const char* what) {
        fresh();
        damage_at = at, damage_by = by;
        piano_loopback_set_intercept([](std::vector<uint8_t>* request, char*, size_t) {
            if (damage_by)
                (*request)[damage_at] ^= uint8_t(damage_by);
            else
                request->resize(request->size() - 1);
            return true;
        });
        const auto wrong = compile();
        piano_loopback_set_intercept(nullptr);
        check(wrong.bytes.empty() && wrong.refusal.find(expected) != std::string::npos, std::string(what) + ": " + wrong.refusal);
        check(compile() == first, std::string("compiles after ") + what);
    };
    damaged(0, 1, "this is not a message of the Direct compiler", "a foreign message");
    damaged(4, 3, "speak versions 1 and 2", "another version of the messages");
    damaged(8, 4, "of different builds", "another layout of a program");
    damaged(20, 1, "of different builds", "another build");
    damaged(0, 0, "truncated", "a short message");

    fresh();
    piano_loopback_set_intercept([](std::vector<uint8_t>*, char* error, size_t capacity) {
        std::snprintf(error, capacity, "Compiler encountered XPC_ERROR_CONNECTION_INTERRUPTED (is the OS shutting down?)");
        return false;
    });
    const auto interrupted = compile();
    piano_loopback_set_intercept(nullptr);
    check(interrupted.refusal == "Compiler encountered XPC_ERROR_CONNECTION_INTERRUPTED (is the OS shutting down?)",
          "the caller is told that the service died: " + interrupted.refusal);
    check(compile() == first, "the next compile after a service that died");

    // A refusal is an answer: the same text, and no second compile.
    Function missing = kernel;
    missing.name = "no_such_function";
    const auto direct = compute<false>(library, missing);
    const auto [refused, a, refusal_builds] = spent([&] { return compute<true>(library, missing); });
    const auto [repeated, b, repeat_builds] = spent([&] { return compute<true>(library, missing); });
    check(!refused.refusal.empty() && refused == direct && repeated == refused && refusal_builds == 1 && !repeat_builds,
          "a refusal keeps its text and is cached: " + refused.refusal);

    fresh();
    std::atomic<unsigned> equal{0};
    std::vector<std::thread> threads;
    const auto second = compute<false>(library, other);
    for (int i = 0; i < 8; ++i)
        threads.emplace_back([&, i] {
            for (int round = 0; round < 8; ++round)
                equal += (i + round) & 1 ? compute<true>(library, other) == second : compile() == first;
        });
    for (auto& thread : threads)
        thread.join();
    check(equal == 64, "64 compiles by 8 threads: " + std::to_string(equal.load()) + " right");
    piano_target_device(0, 0);
}

} // namespace

int main(int argc, char** argv)
{
    Dl_info driver{};
    dladdr(reinterpret_cast<const void*>(piano_target_translate_linked_air), &driver);
    client_native = reinterpret_cast<decltype(client_native)>(
        dlsym(dlopen(driver.dli_fname, RTLD_NOLOAD | RTLD_NOW), "piano_direct_compile_grid_partition_entry"));
    if (!check(client_native && client_native != piano_direct_compile_grid_partition_entry, "the driver has its own side of the compiler"))
        return 1;
    const bool corpus = argc > 1 && std::string_view(argv[1]) == "--corpus";
    Tally tally{};
    std::vector<Library> libraries;
    for (int i = corpus ? 2 : 1; i < argc; ++i)
        libraries.push_back(load(argv[i]));
    for (const bool device : {true, false}) { // with the machine code beside the translation, and asked for by itself
        piano_target_device(device ? PIANO_GPU_CHIP_ID : 0, device ? trap : 0);
        for (const auto& library : libraries)
            compare(library, tally);
        if (corpus)
            break;
    }
    std::printf("%u kernels and %u graphics pipelines compared, %u of them refusals\n", tally.kernels.load(), tally.pipelines.load(),
                tally.refusals.load());
    if (!corpus) {
        std::vector<const Function*> kernels;
        const Library* library = nullptr;
        for (const auto& l : libraries)
            for (const auto& f : l.functions)
                if (f.stage == 3 && (!library || library == &l) && kernels.size() < 2 && compute<false>(l, f).refusal.empty())
                    library = &l, kernels.push_back(&f);
        if (check(kernels.size() == 2, "two kernels to test with"))
            behaviour(*library, *kernels[0], *kernels[1]);
    }
    const auto stats = piano_loopback_stats();
    std::printf("%llu requests, %llu builds, %.0f bytes a request, %.0f a reply\n", stats.requests, stats.builds,
                double(stats.request_bytes) / double(std::max<uint64_t>(stats.requests, 1)),
                double(stats.reply_bytes) / double(std::max<uint64_t>(stats.builds, 1)));
    std::printf("%s: %u checks, %u failures\n", failures ? "FAIL" : "PASS", checks.load(), failures.load());
    return failures != 0;
}
