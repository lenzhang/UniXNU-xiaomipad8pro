/* SPDX-License-Identifier: MIT */
// The driver's side of the Direct compiler: every entry point that turns a shader into binding ABI or machine code
// writes a request, sends it to the compiler in Metal's service and reads the reply. Nothing here can compile.
#include "DirectTargetClient.h"
#include "DirectTargetCodec.hpp"
#include "DirectBuildTag.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <memory>

namespace {

using namespace piano::a830::target;

struct Connection {
    piano_target_transport transport;
    void* context;
};
std::atomic<const Connection*> connection;
std::atomic<uint32_t> device_chip;
std::atomic<uint64_t> device_trap;

const std::vector<std::string>& mesa_environment()
{
    // What DirectShaderCache::user_options() names: Mesa reads these from the environment of the process it runs in.
    static const std::vector<std::string> variables = [] {
        std::vector<std::string> values;
        for (const char* name : {"IR3_SHADER_OVERRIDE_PATH", "IR3_SHADER_DEBUG", "NIR_DEBUG", "IR3_SHADER_BISECT_LO",
                                 "IR3_SHADER_BISECT_HI", "NIR_SHADER_BISECT_LO", "NIR_SHADER_BISECT_HI",
                                 "FD_DEV_FEATURES", "GCM", "MESA_SPIRV_FORCE_UNSTRUCTURED",
                                 "MESA_SPIRV_READ_PATH", "MESA_SPIRV_DUMP_PATH", "MESA_SPIRV_DEBUG"})
            if (const char* value = std::getenv(name); value && *value)
                values.push_back(std::string(name) + "=" + value);
        return values;
    }();
    return variables;
}

Client client(uint32_t chip_id, uint64_t uche_trap)
{
    const char* label = piano_direct_compile_label();
    return {.chip_id = chip_id, .uche_trap = uche_trap,
            .options = {.pack_tile_payload = piano_direct_pack_tile_payload_enabled(),
                        .fold_tile_exports = piano_direct_fold_tile_exports_enabled(),
                        .mps_gemm = piano_direct_mps_gemm_enabled(), .dump_isa = piano_direct_dump_isa_enabled()},
            .ablate = gfx_get_compile_ablate_mask(), .label = label ? label : "", .mesa = mesa_environment()};
}

struct Refused : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// The answer in a reply. What it says about captured variants is done first: a refusal can follow some.
Bytes answer(std::span<const uint8_t> reply)
{
    Reader in(reply);
    check_contract(in);
    for (auto count = in.get<uint32_t>(); count; --count) {
        const auto key = in.get<uint64_t>();
        const auto replaces = in.get<uint32_t>();
        const auto isa = in.view(), stats = in.view(), row = in.view();
        const auto text = [](auto view) { return reinterpret_cast<const char*>(view.data()); };
        const piano_target_capture variant{key, bool(replaces), text(isa), isa.size(), text(stats), stats.size(),
                                           text(row), row.size()};
        piano_target_captured(&variant);
    }
    const auto status = in.get<Status>();
    if (status == Status::refused)
        throw Refused(in.text());
    auto body = in.array<uint8_t>();
    in.finish();
    return body;
}

Bytes send(const Bytes& request)
{
    const auto* to = connection.load(std::memory_order_acquire);
    if (!to)
        throw std::runtime_error("no connection to the Direct compiler");
    Bytes reply;
    std::array<char, 2048> error{};
    const auto receive = +[](void* context, const void* bytes, size_t size) {
        const auto* first = static_cast<const uint8_t*>(bytes);
        static_cast<Bytes*>(context)->assign(first, first + size);
    };
    if (!to->transport(to->context, request.data(), request.size(), receive, &reply, error.data(), error.size()))
        throw std::runtime_error(error.data());
    return reply;
}

// Machine code that came along with this thread's last translation. A pipeline asks for it next, on the same thread.
struct Arrival {
    Name name;
    Bytes reply;
};
thread_local std::vector<Arrival> arrivals;

void arrive(Reader& in)
{
    arrivals.clear();
    for (auto count = in.get<uint32_t>(); count; --count) {
        const auto name = in.get<Name>();
        arrivals.push_back({name, in.array<uint8_t>()});
    }
}

Bytes native(const Bytes& request)
{
    const auto name = name_of(request);
    for (auto it = arrivals.begin(); it != arrivals.end(); ++it) {
        if (it->name != name)
            continue;
        const auto reply = std::move(it->reply);
        arrivals.erase(it);
        return answer(reply);
    }
    return answer(send(request));
}

int fail(const std::exception& failure, char* error, size_t capacity)
{
    if (capacity)
        std::snprintf(error, capacity, "%s", failure.what());
    return -1;
}

thread_local std::string native_error; // outlives the call: the caller throws it after its own cleanup

void put_function(Writer& out, const uint8_t* input, size_t bytes, const char* entry)
{
    const auto library = function_library({input, bytes}, entry);
    out.array(library.data(), library.size());
    out.name(entry);
}

struct Specialization {
    Bytes stages;
};
thread_local std::optional<Specialization> specialization;

} // namespace

extern "C" const void* piano_target_carrier(size_t* bytes)
{
    alignas(4) static constexpr unsigned char library[] = {
#include "piano_direct_carrier_metallib.h"
    };
    *bytes = sizeof library;
    return library;
}

extern "C" void piano_target_connect(piano_target_transport transport, void* context)
{
    // A connection is never freed: a compile on another thread may be using the one it replaces.
    connection.store(new Connection{transport, context}, std::memory_order_release);
}

extern "C" void piano_target_device(uint32_t chip_id, uint64_t uche_trap)
{
    device_trap.store(uche_trap, std::memory_order_relaxed);
    device_chip.store(chip_id, std::memory_order_relaxed);
}

extern "C" int piano_target_linked_air_info(const uint8_t* input, size_t bytes, const char* entry, bool raytracing,
                                            const piano_direct_function_constant* constants, size_t constant_count,
                                            const piano_direct_linked_function* linked, size_t linked_count,
                                            uint32_t max_threads, piano_direct_compute_caps caps,
                                            piano_direct_compute_info* info, char* error, size_t capacity)
{
    try {
        Writer out;
        put_contract(out);
        out.put(uint32_t(Kind::info));
        put_client(out, client(0, 0));
        put_function(out, input, bytes, entry);
        out.put(uint32_t(raytracing));
        put_constants(out, constants, constant_count);
        put_links(out, linked, linked_count);
        out.put(max_threads);
        out.put(caps);
        const auto body = answer(send(out.bytes));
        Reader in(body);
        *info = in.get<piano_direct_compute_info>();
        in.finish();
        return 0;
    } catch (const std::exception& failure) {
        return fail(failure, error, capacity);
    }
}

extern "C" int piano_target_translate_linked_air(const uint8_t* input, size_t bytes, const char* entry,
                                                 const uint32_t local[3], bool raytracing,
                                                 const piano_direct_function_constant* constants, size_t constant_count,
                                                 const piano_direct_linked_function* linked, size_t linked_count,
                                                 piano_direct_compute_caps caps,
                                                 piano_direct_air_consumer consume, void* context,
                                                 char* error, size_t capacity)
{
    try {
        Writer out;
        put_contract(out);
        out.put(uint32_t(Kind::compute));
        // The code comes along with the translation when the device it is for is known.
        put_client(out, client(device_chip.load(std::memory_order_relaxed), device_trap.load(std::memory_order_relaxed)));
        put_function(out, input, bytes, entry);
        out.put(std::array{local[0], local[1], local[2]});
        out.put(uint32_t(raytracing));
        put_constants(out, constants, constant_count);
        put_links(out, linked, linked_count);
        out.put(caps);
        const auto body = answer(send(out.bytes));
        Reader in(body);
        const auto words = in.array<uint32_t>();
        const auto name = in.text();
        const Abi abi(in);
        arrive(in);
        in.finish();
        return consume(context, words.data(), words.size(), name.c_str(), &abi.abi);
    } catch (const std::exception& failure) {
        return fail(failure, error, capacity);
    }
}

extern "C" int piano_direct_compile_grid_partition_entry(uint32_t chip_id, uint64_t uche_trap, const uint32_t* words,
                                                         size_t count, const char* entry, const char* metal_entry,
                                                         const piano_direct_air_abi* abi, uint32_t allowed_isam,
                                                         piano_grid_part part, piano_direct_shader* out,
                                                         const char** error)
{
    try {
        const auto body = native(native_request(client(chip_id, uche_trap), {words, count}, entry, metal_entry, abi,
                                                allowed_isam, part));
        Reader in(body);
        const auto header = in.get<piano::a830::direct_cache_format::FileHeader>();
        const auto code = in.view();
        in.finish();
        if (code.size() != header.binary_bytes)
            throw std::runtime_error("a Direct compiler reply has not the code it states");
        *out = piano::a830::direct_cache_format::decode(header);
        out->binary = std::malloc(code.size());
        if (!out->binary)
            throw std::bad_alloc();
        std::memcpy(out->binary, code.data(), code.size());
        *error = nullptr;
        return 0;
    } catch (const std::exception& failure) {
        native_error = failure.what();
        *error = native_error.c_str();
        return -1;
    }
}

extern "C" bool piano_target_specialize(const piano_direct_function_constant* vertex, size_t vertex_count,
                                        const piano_direct_function_constant* fragment, size_t fragment_count,
                                        const piano_direct_linked_function* vertex_links, size_t vertex_link_count,
                                        const piano_direct_linked_function* fragment_links, size_t fragment_link_count)
{
    // The caller's constants end with this call, so they are written into the request now. The service reads them.
    Writer out;
    put_constants(out, vertex, vertex_count);
    put_links(out, vertex_links, vertex_link_count);
    put_constants(out, fragment, fragment_count);
    put_links(out, fragment_links, fragment_link_count);
    specialization = {std::move(out.bytes)};
    return true;
}

extern "C" void piano_target_clear_specialization() { specialization.reset(); }

extern "C" int piano_target_translate_render(const uint8_t* vs, size_t vs_bytes, const uint8_t* fs, size_t fs_bytes,
                                             const char* vertex, const char* fragment, const gfx_air_options* options,
                                             gfx_air_consumer consume, void* context, char* error, size_t capacity)
{
    const auto special = std::exchange(specialization, std::nullopt);
    try {
        Writer out;
        put_contract(out);
        out.put(uint32_t(Kind::render));
        put_client(out, client(0, 0));
        put_function(out, vs, vs_bytes, vertex);
        out.put(uint32_t(fs != nullptr));
        if (fs)
            put_function(out, fs, fs_bytes, fragment);
        out.put(options->samples);
        out.put(options->color_formats);
        out.put(std::array{options->depth_format, options->amplification_max, options->amplification_count});
        out.put(uint32_t(options->tessellation != nullptr));
        if (options->tessellation)
            out.put(*options->tessellation);
        out.put(uint32_t(special.has_value()));
        if (special)
            out.bytes.insert(out.bytes.end(), special->stages.begin(), special->stages.end());
        const auto body = answer(send(out.bytes));
        Reader in(body);
        const Stages stages(in);
        arrive(in);
        in.finish();
        return consume(context, stages.stages.data());
    } catch (const std::exception& failure) {
        return fail(failure, error, capacity);
    }
}

extern "C" bool piano_target_render_native(const gfx_air_stage* const* air, const gfx_texture_classes classes[2],
                                           piano_target_receiver receive, void* receiver, const char** error)
{
    try {
        const auto body = native(render_native_request(client(0, 0), air, classes));
        receive(receiver, body.data(), body.size());
        return true;
    } catch (const std::exception& failure) {
        native_error = failure.what();
        *error = native_error.c_str();
        return false;
    }
}

extern "C" void piano_target_identity(uint8_t identity[32])
{
    for (unsigned i = 0; i < 32; ++i) {
        const char byte[] = {PIANO_DIRECT_BUILD_TAG[2 * i], PIANO_DIRECT_BUILD_TAG[2 * i + 1], 0};
        identity[i] = static_cast<uint8_t>(std::strtoul(byte, nullptr, 16));
    }
}
