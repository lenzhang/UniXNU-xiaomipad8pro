/* SPDX-License-Identifier: MIT */
// The messages between the Direct driver and its compiler in Metal's service: little-endian, without pointers and with
// a length before everything that varies. Both sides are the same build (PIANO_DIRECT_BUILD_TAG in every message), so a
// record of plain 32-bit members travels as it is; a structure with padding or pointers travels member by member.
#pragma once

#include "DirectTarget.h"
#include "DirectBuildTag.h"
#include "../cache/DirectShaderCacheFormat.hpp"
#include "../gfx/DirectGraphicsCompiler.h"

#include <array>
#include <cstring>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace piano::a830::target {

using Bytes = std::vector<uint8_t>;

enum class Kind : uint32_t {
    info = 1,      // compute AIR -> the limits of its pipeline (piano_direct_compute_info)
    compute,       // compute AIR -> SPIR-V, binding ABI and the machine code its pipeline starts with
    native,        // SPIR-V and binding ABI -> the machine code of one variant
    render,        // vertex and fragment AIR -> linked stages and the machine code of the pipeline as written
    render_native, // linked stages -> the machine code of one variant
};
// A refusal is the compiler's answer about its input: it has the text the caller reports, and is as cacheable as code.
enum class Status : uint32_t { ok, refused };

class Writer {
public:
    template<class T>
    void put(const T& value)
    {
        static_assert(std::has_unique_object_representations_v<T> && !std::is_pointer_v<T>);
        raw(&value, sizeof(value));
    }
    template<class T>
    void array(const T* values, size_t count)
    {
        static_assert(sizeof(T) == 1 || std::is_same_v<T, gfx_air_resource> || std::has_unique_object_representations_v<T>);
        put(uint64_t(count));
        if (count)
            raw(values, count * sizeof(T));
    }
    void text(std::string_view value) { array(value.data(), value.size()); }
    // A C string that may be absent, which differs from an empty one.
    void name(const char* value)
    {
        put(uint32_t(value != nullptr));
        if (value)
            text(value);
    }
    Bytes bytes;

private:
    void raw(const void* data, size_t size)
    {
        const auto* first = static_cast<const uint8_t*>(data);
        bytes.insert(bytes.end(), first, first + size);
    }
};

class Reader {
public:
    explicit Reader(std::span<const uint8_t> bytes) : rest_(bytes) {}

    template<class T>
    T get()
    {
        T value;
        std::memcpy(&value, take(sizeof(T)).data(), sizeof(T));
        return value;
    }
    template<class T>
    std::vector<T> array()
    {
        const auto count = get<uint64_t>();
        if (count > rest_.size() / sizeof(T))
            throw std::runtime_error("a Direct compiler message is truncated");
        const auto from = take(size_t(count) * sizeof(T));
        std::vector<T> values(from.size() / sizeof(T));
        if (count)
            std::memcpy(values.data(), from.data(), from.size());
        return values;
    }
    std::span<const uint8_t> view() { return take(checked(get<uint64_t>())); }
    std::string text()
    {
        const auto value = view();
        return {reinterpret_cast<const char*>(value.data()), value.size()};
    }
    std::optional<std::string> name()
    {
        if (!get<uint32_t>())
            return std::nullopt;
        return text();
    }
    void finish() const
    {
        if (!rest_.empty())
            throw std::runtime_error("a Direct compiler message has trailing bytes");
    }

private:
    size_t checked(uint64_t size) const
    {
        if (size > rest_.size())
            throw std::runtime_error("a Direct compiler message is truncated");
        return size_t(size);
    }
    std::span<const uint8_t> take(size_t size)
    {
        const auto value = rest_.first(checked(size));
        rest_ = rest_.subspan(size);
        return value;
    }
    std::span<const uint8_t> rest_;
};

// ---- what every message starts with

inline constexpr std::string_view build_tag = PIANO_DIRECT_BUILD_TAG;

inline void put_contract(Writer& out)
{
    out.put(uint32_t(PIANO_TARGET_MAGIC));
    out.put(uint32_t(PIANO_TARGET_VERSION));
    out.put(uint32_t(sizeof(piano_direct_shader)));
    out.text(build_tag);
}

inline void check_contract(Reader& in)
{
    if (in.get<uint32_t>() != PIANO_TARGET_MAGIC)
        throw std::runtime_error("this is not a message of the Direct compiler");
    const auto version = in.get<uint32_t>();
    if (version != PIANO_TARGET_VERSION)
        throw std::runtime_error("the Direct compiler and driver speak versions " +
                                 std::to_string(PIANO_TARGET_VERSION) + " and " + std::to_string(version));
    const auto shader = in.get<uint32_t>();
    if (const auto tag = in.text(); shader != sizeof(piano_direct_shader) || tag != build_tag)
        throw std::runtime_error("the Direct compiler and driver are of different builds: " + std::string(build_tag) +
                                 " and " + tag);
}

// The facts and choices of the client that a compile depends on besides its input.
struct Client {
    uint32_t chip_id = 0;
    uint64_t uche_trap = 0;
    piano_target_scope options{};
    uint32_t ablate = 0;
    std::string label;
    // The Mesa variables of the client's environment, NAME=VALUE.
    std::vector<std::string> mesa;
};

inline void put_client(Writer& out, const Client& client)
{
    const auto& o = client.options;
    out.put(client.chip_id);
    out.put(uint32_t(o.pack_tile_payload | o.fold_tile_exports << 1 | o.mps_gemm << 2 | o.dump_isa << 3));
    out.put(client.uche_trap);
    out.put(client.ablate);
    out.text(client.label);
    out.put(uint32_t(client.mesa.size()));
    for (const auto& variable : client.mesa)
        out.text(variable);
}

inline Client get_client(Reader& in)
{
    Client client;
    client.chip_id = in.get<uint32_t>();
    const auto options = in.get<uint32_t>();
    client.options = {.pack_tile_payload = bool(options & 1), .fold_tile_exports = bool(options & 2),
                      .mps_gemm = bool(options & 4), .dump_isa = bool(options & 8)};
    client.uche_trap = in.get<uint64_t>();
    client.ablate = in.get<uint32_t>();
    client.label = in.text();
    for (auto count = in.get<uint32_t>(); count; --count)
        client.mesa.push_back(in.text());
    return client;
}

// ---- function constants and linked functions

inline void put_constants(Writer& out, const piano_direct_function_constant* values, size_t count)
{
    out.put(uint64_t(count));
    for (size_t i = 0; i < count; ++i) {
        out.put(values[i].index);
        out.put(values[i].metal_data_type);
        out.array(values[i].bytes, values[i].length);
        out.array(values[i].name, values[i].name_length);
    }
}

inline std::vector<piano_direct_function_constant> get_constants(Reader& in)
{
    std::vector<piano_direct_function_constant> values;
    for (auto count = in.get<uint64_t>(); count; --count) {
        piano_direct_function_constant value{};
        value.index = in.get<uint32_t>();
        value.metal_data_type = in.get<uint32_t>();
        const auto bytes = in.view(), name = in.view();
        value.bytes = bytes.data();
        value.length = bytes.size();
        value.name = reinterpret_cast<const char*>(name.data());
        value.name_length = name.size();
        values.push_back(value);
    }
    return values;
}

// One function of a metallib as a metallib of its own (DirectTargetSource.cpp); the whole input where it is anything else.
Bytes function_library(std::span<const uint8_t> library, std::string_view function);

inline void put_links(Writer& out, const piano_direct_linked_function* links, size_t count)
{
    out.put(uint64_t(count));
    for (size_t i = 0; i < count; ++i) {
        const auto& link = links[i];
        out.put(link.visibility);
        const std::span input(link.input, link.bytes);
        // 3 names a dynamic library, which the caller links against as a whole.
        const auto library = link.visibility == 3 || !link.entry ? Bytes(input.begin(), input.end())
                                                                  : function_library(input, link.entry);
        out.array(library.data(), library.size());
        out.name(link.entry);
        out.name(link.specialized_name);
        put_constants(out, link.constants, link.constant_count);
    }
}

// Linked functions that point into the message, and into the strings they own.
struct Links {
    explicit Links(Reader& in)
    {
        const auto count = in.get<uint64_t>();
        for (uint64_t i = 0; i < count; ++i) {
            auto& row = rows.emplace_back();
            row.visibility = in.get<uint32_t>();
            row.input = in.view();
            row.entry = in.name();
            row.specialized = in.name();
            row.constants = get_constants(in);
        }
        for (const auto& row : rows)
            links.push_back({row.input.data(), row.input.size(), row.entry ? row.entry->c_str() : nullptr,
                             row.specialized ? row.specialized->c_str() : nullptr, row.constants.data(),
                             row.constants.size(), row.visibility});
    }
    Links(const Links&) = delete;
    Links& operator=(const Links&) = delete;

    struct Row {
        uint32_t visibility;
        std::span<const uint8_t> input;
        std::optional<std::string> entry, specialized;
        std::vector<piano_direct_function_constant> constants;
    };
    std::vector<Row> rows;
    std::vector<piano_direct_linked_function> links;
};

// ---- the binding ABI of a compute function

inline void put_abi(Writer& out, const piano_direct_air_abi& abi)
{
    out.put(std::array{abi.bindings, abi.writes, abi.root_offset, abi.region_offset, abi.threadgroup_mask,
                       abi.static_threadgroup_bytes, abi.blob_binding});
    out.put(abi.storage_bindings);
    out.array(abi.specs, abi.spec_count);
    out.array(abi.descriptors, abi.descriptor_count);
    out.array(abi.push_words, abi.push_word_count);
    out.array(abi.rt_slots, abi.rt_count);
    out.array(abi.blob, abi.blob_bytes);
}

struct Abi {
    explicit Abi(Reader& in)
    {
        const auto fields = in.get<std::array<uint32_t, 7>>();
        const auto storage = in.get<std::array<uint32_t, PIANO_DIRECT_BINDINGS>>();
        specs = in.array<piano_direct_spec>();
        descriptors = in.array<piano_direct_descriptor>();
        push = in.array<piano_direct_push_word>();
        slots = in.array<piano_direct_rt_slot>();
        blob = in.array<uint8_t>();
        abi = {fields[0], fields[1], fields[2], fields[3], fields[4], fields[5], fields[6],
               blob.data(), blob.size(), specs.data(), specs.size(), descriptors.data(), descriptors.size(),
               push.data(), push.size(), slots.data(), slots.size(), {}};
        std::copy(storage.begin(), storage.end(), abi.storage_bindings);
    }
    Abi(const Abi&) = delete;
    Abi& operator=(const Abi&) = delete;

    std::vector<piano_direct_spec> specs;
    std::vector<piano_direct_descriptor> descriptors;
    std::vector<piano_direct_push_word> push;
    std::vector<piano_direct_rt_slot> slots;
    std::vector<uint8_t> blob;
    piano_direct_air_abi abi{};
};

// ---- the linked stages of a graphics pipeline

inline void put_stages(Writer& out, const gfx_air_stage* const* stages)
{
    uint32_t present = 0;
    for (unsigned i = 0; i < GFX_STAGE_COUNT; ++i)
        present |= uint32_t(stages[i] != nullptr) << i;
    out.put(present);
    for (unsigned i = 0; i < GFX_STAGE_COUNT; ++i) {
        if (!stages[i])
            continue;
        const auto& s = *stages[i];
        out.array(s.words, s.word_count);
        out.text(s.entry);
        out.array(s.resources, s.resource_count);
        out.array(s.push, s.push_count);
        out.array(s.arguments, s.argument_count);
        out.array(s.spec, s.spec_count);
        out.array(s.blob, s.blob_bytes);
        out.put(std::array{s.bindings, s.writes, s.heap_slots, s.force_sample_shading, s.amplification,
                           s.no_memory_writes, s.second_output, s.negative_one_to_one, s.patch_type, s.control_points,
                           s.push_base, s.tail_buffers, s.export_flags});
        out.put(s.attributes);
        out.array(s.extended, GFX_COLOR_SLOTS);
    }
}

struct Stages {
    explicit Stages(Reader& in)
    {
        const auto present = in.get<uint32_t>();
        for (unsigned i = 0; i < GFX_STAGE_COUNT; ++i) {
            if (!(present >> i & 1))
                continue;
            auto& row = rows[i];
            row.words = in.array<uint32_t>();
            row.entry = in.text();
            row.resources = in.array<gfx_air_resource>();
            row.push = in.array<gfx_air_word>();
            row.arguments = in.array<gfx_air_word>();
            row.specs = in.array<gfx_air_spec>();
            row.blob = in.array<uint8_t>();
            const auto f = in.get<std::array<uint32_t, 13>>();
            const auto attributes = in.get<std::array<uint32_t, GFX_VERTEX_ATTRIBUTES>>();
            const auto extended = in.array<gfx_extended_output>();
            if (row.words.empty() || extended.size() != GFX_COLOR_SLOTS)
                throw std::runtime_error("a Direct compiler message has no shader stage where it states one");
            auto& s = row.stage;
            s.words = row.words.data(), s.word_count = row.words.size();
            s.entry = row.entry.c_str();
            s.resources = row.resources.data(), s.resource_count = row.resources.size();
            s.push = row.push.data(), s.push_count = row.push.size();
            s.arguments = row.arguments.data(), s.argument_count = row.arguments.size();
            s.spec = row.specs.data(), s.spec_count = row.specs.size();
            s.blob = row.blob.data(), s.blob_bytes = row.blob.size();
            s.bindings = f[0], s.writes = f[1], s.heap_slots = f[2], s.force_sample_shading = f[3];
            s.amplification = f[4], s.no_memory_writes = f[5], s.second_output = f[6], s.negative_one_to_one = f[7];
            s.patch_type = f[8], s.control_points = f[9], s.push_base = f[10], s.tail_buffers = f[11];
            s.export_flags = f[12];
            std::copy(attributes.begin(), attributes.end(), s.attributes);
            std::copy(extended.begin(), extended.end(), s.extended);
            stages[i] = &s;
        }
    }
    Stages(const Stages&) = delete;
    Stages& operator=(const Stages&) = delete;

    struct Row {
        std::vector<uint32_t> words;
        std::string entry;
        std::vector<gfx_air_resource> resources;
        std::vector<gfx_air_word> push, arguments;
        std::vector<gfx_air_spec> specs;
        std::vector<uint8_t> blob;
        gfx_air_stage stage{};
    };
    std::array<Row, GFX_STAGE_COUNT> rows;
    std::array<const gfx_air_stage*, GFX_STAGE_COUNT> stages{};
};

// ---- the requests both sides write: the service names the code it sends along by the request that would ask for it

inline Bytes native_request(const Client& client, std::span<const uint32_t> words, const char* entry,
                            const char* metal_entry, const piano_direct_air_abi* abi, uint32_t allowed_isam,
                            piano_grid_part part)
{
    Writer out;
    put_contract(out);
    out.put(uint32_t(Kind::native));
    put_client(out, client);
    out.array(words.data(), words.size());
    out.name(entry);
    out.name(metal_entry);
    out.put(uint32_t(abi != nullptr));
    if (abi)
        put_abi(out, *abi);
    out.put(allowed_isam);
    out.put(uint32_t(part));
    return std::move(out.bytes);
}

inline Bytes render_native_request(const Client& client, const gfx_air_stage* const* stages,
                                   const gfx_texture_classes classes[2])
{
    Writer out;
    put_contract(out);
    out.put(uint32_t(Kind::render_native));
    put_client(out, client);
    put_stages(out, stages);
    out.array(classes, 2);
    return std::move(out.bytes);
}

using Name = std::array<uint8_t, 32>;

inline Name name_of(const Bytes& request)
{
    return direct_cache_format::sha256(request.data(), request.size());
}

} // namespace piano::a830::target
