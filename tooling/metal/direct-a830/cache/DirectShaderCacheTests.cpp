/* SPDX-License-Identifier: MIT */
// Host tests of DirectShaderCache. test_cache.sh builds and runs this file.

#include "DirectShaderCache.hpp"
#include "DirectShaderCacheFormat.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <iostream>
#include <new>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

// Test-only allocation counter for the key build. The streaming key must not
// allocate a buffer the size of its source: the largest allocation made while
// key_build_counting is set lands in key_build_peak. Replacing the global
// allocation functions is the only way to see what make_direct_shader_key
// allocates from this binary.
bool key_build_counting = false;
size_t key_build_peak = 0;

void* operator new(std::size_t size)
{
    if (key_build_counting && size > key_build_peak)
        key_build_peak = size;
    void* pointer = std::malloc(size);
    if (!pointer)
        throw std::bad_alloc();
    return pointer;
}

void operator delete(void* pointer) noexcept { std::free(pointer); }
void operator delete(void* pointer, std::size_t) noexcept { std::free(pointer); }

namespace {

using namespace piano::a830;
namespace format = piano::a830::direct_cache_format;
using format::FileHeader;

unsigned checks = 0;
unsigned failures = 0;
std::string context; // names the case that a failing CHECK belongs to

#define CHECK(condition)                                                                       \
    do {                                                                                       \
        ++checks;                                                                              \
        if (!(condition)) {                                                                    \
            ++failures;                                                                        \
            std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << ": " << context            \
                      << #condition << '\n';                                                   \
        }                                                                                      \
    } while (false)

// A compiler output with every field distinct, so that a swap or a lost field
// is visible after a round trip.
struct Shader {
    piano_direct_shader meta{};
    std::vector<std::byte> bytes;
};

uint8_t pattern_byte(size_t index, uint32_t seed) { return uint8_t((index * 131 + seed * 7) ^ (index >> 8)); }

Shader make_shader(uint32_t seed, size_t bytes)
{
    Shader shader;
    shader.bytes.resize(bytes);
    for (size_t i = 0; i < bytes; ++i)
        shader.bytes[i] = std::byte(pattern_byte(i, seed));
    piano_direct_shader& meta = shader.meta;
    meta.binary = shader.bytes.data();
    meta.binary_bytes = uint32_t(bytes);
    meta.instruction_units = 300 + seed;
    meta.instruction_cache_units = 512;
    meta.subgroup_size = 64;
    meta.local[0] = 8;
    meta.local[1] = uint16_t(8 + seed);
    meta.local[2] = 1;
    meta.bindings = 0x40000081u; // the sparse fixture: slots 0, 7 and 30
    meta.writes = 0x81;
    meta.isam_bindings = 1u << 30;
    meta.isam_byte_bindings = 1u << 30;
    meta.isam_prefix_words[30] = 255;
    meta.storage_dwords = 124;
    meta.root_dwords = 160;
    meta.constlen = 12 + seed;
    meta.constant_data_offset = bytes ? 16 : 0;
    meta.constant_data_bytes = bytes >= 32 ? 16 : 0;
    meta.argument_dwords = 2;
    meta.air_data_dwords = 36 + seed;
    meta.region_offset = 64;
    meta.constant_ubo = 1;
    meta.driver_ubo = 2;
    meta.driver_dwords = 16;
    meta.shared_bytes = 32768;
    meta.branchstack = 2 + seed;
    meta.full_regs = 40 + seed;
    meta.half_regs = 10 + seed;
    meta.workgroup_id = 12;
    meta.local_id = 20;
    meta.double_threadsize = 1;
    meta.supports_double_threadsize = 1;
    meta.merged_regs = 1;
    meta.early_preamble = 0;
    meta.round_robin = 1;
    meta.linear_dispatch = 0;
    meta.writes_3d_image = uint8_t(seed & 1);
    meta.physical_spirv = 1;
    meta.uses_root_table = 1;
    meta.uses_ray_intersection = uint8_t(seed & 1);
    meta.blas_slots = 2 + seed;
    meta.tlas_slots = 3 + seed;
    meta.uses_air_blob = 1;
    meta.bindless_textures = 0;
    meta.bindless_samplers = 1;
    meta.bindless_images = 1;
    meta.partition_axis = 3;
    meta.drain_tile_exports = 1;
    meta.intervals.count = 3;
    meta.intervals.root[7] = 3;
    meta.intervals.root[2] = UINT8_MAX;
    meta.intervals.terms[0] = {4, PIANO_PUSH_WORD, 0, 0, 0};
    meta.intervals.terms[1] = {1u << 8, PIANO_INLINE_WORD, 1, 0, 6};
    meta.intervals.terms[2] = {16, PIANO_ACCESS, 2, 0, 2};
    meta.private_item_units = 2;
    meta.private_per_wave = 1;
    return shader;
}

// Every field of the metadata; binary is compared by the caller.
bool same_meta(const piano_direct_shader& a, const piano_direct_shader& b)
{
    return a.drain_tile_exports == b.drain_tile_exports &&
           a.partition_axis == b.partition_axis && a.unused_bindings == b.unused_bindings &&
           !std::memcmp(a.isam_prefix_words, b.isam_prefix_words, sizeof(a.isam_prefix_words)) &&
           !std::memcmp(&a.intervals, &b.intervals, sizeof(a.intervals)) &&
           a.binary_bytes == b.binary_bytes && a.instruction_units == b.instruction_units &&
           a.instruction_cache_units == b.instruction_cache_units &&
           a.subgroup_size == b.subgroup_size && std::equal(a.local, a.local + 3, b.local) &&
           a.bindings == b.bindings && a.writes == b.writes && a.constlen == b.constlen &&
           a.isam_bindings == b.isam_bindings && a.isam_byte_bindings == b.isam_byte_bindings &&
           a.storage_dwords == b.storage_dwords &&
           a.root_dwords == b.root_dwords &&
           a.constant_data_offset == b.constant_data_offset &&
           a.constant_data_bytes == b.constant_data_bytes &&
           a.argument_dwords == b.argument_dwords && a.air_data_dwords == b.air_data_dwords &&
           a.region_offset == b.region_offset && a.constant_ubo == b.constant_ubo &&
           a.driver_ubo == b.driver_ubo && a.driver_dwords == b.driver_dwords &&
           a.shared_bytes == b.shared_bytes && a.branchstack == b.branchstack &&
           a.full_regs == b.full_regs && a.half_regs == b.half_regs &&
           a.workgroup_id == b.workgroup_id && a.local_id == b.local_id &&
           a.blas_slots == b.blas_slots && a.tlas_slots == b.tlas_slots &&
           a.double_threadsize == b.double_threadsize &&
           a.supports_double_threadsize == b.supports_double_threadsize &&
           a.merged_regs == b.merged_regs && a.early_preamble == b.early_preamble &&
           a.round_robin == b.round_robin && a.linear_dispatch == b.linear_dispatch &&
           a.writes_3d_image == b.writes_3d_image &&
           a.physical_spirv == b.physical_spirv && a.uses_root_table == b.uses_root_table &&
           a.uses_ray_intersection == b.uses_ray_intersection && a.uses_air_blob == b.uses_air_blob &&
           a.bindless_textures == b.bindless_textures && a.bindless_samplers == b.bindless_samplers &&
           a.bindless_images == b.bindless_images && a.private_item_units == b.private_item_units &&
           a.private_per_wave == b.private_per_wave;
}

bool exact(const DirectCachedShader& hit, const Shader& shader)
{
    return same_meta(hit.meta(), shader.meta) &&
           std::equal(hit.binary().begin(), hit.binary().end(), shader.bytes.begin());
}

std::vector<std::byte> source_bytes(uint32_t seed, size_t bytes)
{
    std::vector<std::byte> source(bytes);
    for (size_t i = 0; i < bytes; ++i)
        source[i] = std::byte(pattern_byte(i, seed));
    return source;
}

constexpr uint32_t chip_id = 0x44050001u; // PIANO_GPU_CHIP_ID; opaque to the cache

// A physical AIR input: the ABI that the direct engine passes for a kernel with
// a texture, a push word and one BLAS slot.
DirectShaderKeyInput air_input(std::span<const std::byte> source, std::string_view entry = "main")
{
    const static piano_direct_spec specs[] = {
        {3, 64, PIANO_DIRECT_SPEC_FIXED, 0, 0},
        {7, 1, PIANO_DIRECT_SPEC_FIXED, 0, 0},
    };
    const static piano_direct_descriptor descriptors[] = {
        {5, 2, PIANO_DIRECT_TEX_SAMPLED, 0, PIANO_DIRECT_TEX_FLOAT, 31, 0, 0, 0, 0},
    };
    const static piano_direct_push_word words[] = {{96, PIANO_DIRECT_PUSH_TEXTURE_LEVELS, 0, 0xffffffffu}};
    const static piano_direct_rt_slot slots[] = {{0, 9, 12, 2}};
    DirectShaderKeyInput input;
    input.kind = DirectSourceKind::physical_air;
    input.chip_id = chip_id;
    input.uche_trap = 0x123456789abcdef0ull;
    input.build_tag = "tests/mesa-cecc0e96/translator-c179";
    input.source = source;
    input.entry = entry;
    input.local_size = {8, 8, 1};
    input.raytracing = true;
    input.bindings = 0x81;
    input.writes = 0x1;
    input.root_offset = 16;
    input.region_offset = 96;
    input.threadgroup_mask = 0x3f;
    input.static_threadgroup_bytes = 2048;
    input.blob_binding = 30;
    input.blob_bytes = 4096; // the blob is bound at dispatch, so there are no bytes here
    input.specs = specs;
    input.descriptors = descriptors;
    input.push_words = words;
    input.rt_slots = slots;
    return input;
}

DirectShaderKey key_of(uint32_t seed) { return *make_direct_shader_key(air_input(source_bytes(seed, 48))); }

// The buffered key build this suite replaced, kept here as the golden
// reference: every field appended to one std::vector<std::byte>, hashed in a
// single digest. The streaming build must produce byte-identical keys.
namespace legacy_key_build {

void put_u32(std::vector<std::byte>& out, uint32_t value)
{
    for (unsigned shift = 0; shift < 32; shift += 8)
        out.push_back(std::byte(value >> shift));
}

// Every variable-length field is length-prefixed, so no two inputs share bytes.
void put_bytes(std::vector<std::byte>& out, std::span<const std::byte> data)
{
    put_u32(out, uint32_t(data.size()));
    put_u32(out, uint32_t(uint64_t(data.size()) >> 32));
    out.insert(out.end(), data.begin(), data.end());
}

void put_text(std::vector<std::byte>& out, std::string_view text)
{
    put_bytes(out, std::as_bytes(std::span{text}));
}

void put_u64(std::vector<std::byte>& out, uint64_t value)
{
    put_u32(out, uint32_t(value));
    put_u32(out, uint32_t(value >> 32));
}

// The members of the compiler's ABI structs, one word each.
void put_spec(std::vector<std::byte>& out, const piano_direct_spec& spec)
{
    put_u32(out, spec.id);
    put_u32(out, spec.value);
    put_u32(out, spec.kind);
    put_u32(out, spec.index);
    put_u32(out, spec.mask);
}

void put_descriptor(std::vector<std::byte>& out, const piano_direct_descriptor& descriptor)
{
    put_u32(out, descriptor.binding);
    put_u32(out, descriptor.heap_index);
    put_u32(out, descriptor.flags);
    put_u32(out, descriptor.texture_slot);
    put_u32(out, descriptor.sample_type);
    put_u32(out, descriptor.sampler_slot);
    put_u32(out, descriptor.sampler_state);
    put_u32(out, descriptor.min_lod_bits);
    put_u32(out, descriptor.max_lod_bits);
    put_u32(out, descriptor.storage_levels);
}

void put_push_word(std::vector<std::byte>& out, const piano_direct_push_word& word)
{
    put_u32(out, word.offset);
    put_u32(out, word.kind);
    put_u32(out, word.index);
    put_u32(out, word.mask);
}

void put_rt_slot(std::vector<std::byte>& out, const piano_direct_rt_slot& slot)
{
    put_u32(out, slot.set);
    put_u32(out, slot.binding);
    put_u32(out, slot.slot);
    put_u32(out, slot.kind);
}

std::optional<DirectShaderKey> make(const DirectShaderKeyInput& input)
{
    if (input.build_tag.empty())
        return std::nullopt;
    std::vector<piano_direct_spec> specs(input.specs.begin(), input.specs.end());
    std::sort(specs.begin(), specs.end(), [](const piano_direct_spec& a, const piano_direct_spec& b) {
        return std::tie(a.id, a.value, a.kind, a.index, a.mask) <
               std::tie(b.id, b.value, b.kind, b.index, b.mask);
    });
    for (size_t i = 1; i < specs.size(); ++i)
        if (specs[i - 1].id == specs[i].id)
            return std::nullopt;

    std::vector<std::byte> material;
    put_text(material, "piano-a830-ir3-cache-key");
    put_u32(material, format::format_version);
    put_u32(material, uint32_t(input.kind));
    put_u32(material, input.chip_id);
    put_u32(material, uint32_t(input.uche_trap));
    put_u32(material, uint32_t(input.uche_trap >> 32));
    put_text(material, input.build_tag);
    put_bytes(material, input.source);
    put_text(material, input.entry);
    for (const uint32_t extent : input.local_size)
        put_u32(material, extent);
    put_u32(material, input.raytracing ? 1 : 0);
    put_u32(material, input.caps.shared_bytes);
    put_u32(material, input.caps.native_subgroup_size);
    put_u32(material, input.caps.max_subgroups);
    put_u32(material, input.max_threads);
    const auto constants = [&](std::span<const piano_direct_function_constant> values) {
        put_u64(material, values.size());
        for (const auto& value : values) {
            put_u32(material, value.index);
            put_u32(material, value.metal_data_type);
            put_bytes(material, std::as_bytes(std::span(value.bytes, value.length)));
            put_text(material, value.name ? std::string_view(value.name, value.name_length) : std::string_view{});
        }
    };
    constants(input.constants);
    put_u64(material, input.links.size());
    for (const auto& link : input.links) {
        put_bytes(material, std::as_bytes(std::span(link.input, link.bytes)));
        put_text(material, link.entry ? link.entry : "");
        put_text(material, link.specialized_name ? link.specialized_name : "");
        put_u32(material, link.visibility);
        constants({link.constants, link.constant_count});
    }
    put_u32(material, input.allowed_isam);
    put_u32(material, input.pack_tile_payload ? 1 : 0);
    put_u32(material, input.fold_tile_exports ? 1 : 0);
    put_u32(material, input.bindings);
    put_u32(material, input.writes);
    put_u32(material, input.root_offset);
    put_u32(material, input.region_offset);
    put_u32(material, input.threadgroup_mask);
    put_u32(material, input.static_threadgroup_bytes);
    put_u32(material, input.blob_binding);
    put_u64(material, input.blob_bytes);
    put_bytes(material, input.blob);
    put_u64(material, specs.size());
    for (const piano_direct_spec& spec : specs)
        put_spec(material, spec);
    put_u64(material, input.descriptors.size());
    for (const piano_direct_descriptor& descriptor : input.descriptors)
        put_descriptor(material, descriptor);
    put_u64(material, input.push_words.size());
    for (const piano_direct_push_word& word : input.push_words)
        put_push_word(material, word);
    put_u64(material, input.rt_slots.size());
    for (const piano_direct_rt_slot& slot : input.rt_slots)
        put_rt_slot(material, slot);
    for (const uint32_t binding : input.storage_bindings)
        put_u32(material, binding);

    DirectShaderKey key;
    const format::Digest digest = format::sha256(material.data(), material.size());
    std::copy(digest.begin(), digest.end(), key.bytes.begin());
    return key;
}

} // namespace legacy_key_build

void test_key_identity()
{
    const std::vector<std::byte> air = source_bytes(5, 48);
    DirectShaderKeyInput input = air_input(air);
    const std::optional<DirectShaderKey> key = make_direct_shader_key(input);
    CHECK(key && to_string(*key).size() == 64);
    CHECK(make_direct_shader_key(input) == key);

    // set_air_abi copies every member of the compiler's ABI into the key input.
    const piano_direct_spec specs[] = {{3, 64, PIANO_DIRECT_SPEC_FIXED, 0, 0},
                                       {7, 1, PIANO_DIRECT_SPEC_FIXED, 0, 0}};
    const piano_direct_descriptor descriptors[] = {
        {5, 2, PIANO_DIRECT_TEX_SAMPLED, 0, PIANO_DIRECT_TEX_FLOAT, 31, 0, 0, 0, 0},
    };
    const piano_direct_push_word words[] = {{96, PIANO_DIRECT_PUSH_TEXTURE_LEVELS, 0, 0xffffffffu}};
    const piano_direct_rt_slot slots[] = {{0, 9, 12, 2}};
    const std::vector<std::byte> blob = source_bytes(7, 64);
    piano_direct_air_abi abi{};
    abi.bindings = input.bindings;
    abi.writes = input.writes;
    abi.root_offset = input.root_offset;
    abi.region_offset = input.region_offset;
    abi.threadgroup_mask = input.threadgroup_mask;
    abi.static_threadgroup_bytes = input.static_threadgroup_bytes;
    abi.blob_binding = input.blob_binding;
    abi.blob = reinterpret_cast<const uint8_t*>(blob.data());
    abi.blob_bytes = blob.size();
    abi.specs = specs;
    abi.spec_count = std::size(specs);
    abi.descriptors = descriptors;
    abi.descriptor_count = std::size(descriptors);
    abi.push_words = words;
    abi.push_word_count = std::size(words);
    abi.rt_slots = slots;
    abi.rt_count = std::size(slots);
    DirectShaderKeyInput by_hand = input;
    by_hand.blob = blob;
    by_hand.blob_bytes = blob.size();
    DirectShaderKeyInput from_abi = input;
    set_air_abi(from_abi, abi);
    const std::optional<DirectShaderKey> copied = make_direct_shader_key(from_abi);
    CHECK(copied && copied == make_direct_shader_key(by_hand));
    // Every member of the ABI reaches the key through set_air_abi.
    using Member = void (*)(piano_direct_air_abi&);
    const std::pair<const char*, Member> members[] = {
        {"bindings", [](piano_direct_air_abi& a) { a.bindings ^= 1; }},
        {"writes", [](piano_direct_air_abi& a) { a.writes ^= 1; }},
        {"root_offset", [](piano_direct_air_abi& a) { a.root_offset ^= 1; }},
        {"region_offset", [](piano_direct_air_abi& a) { a.region_offset ^= 1; }},
        {"threadgroup_mask", [](piano_direct_air_abi& a) { a.threadgroup_mask ^= 1; }},
        {"static_threadgroup_bytes", [](piano_direct_air_abi& a) { a.static_threadgroup_bytes ^= 1; }},
        {"blob_binding", [](piano_direct_air_abi& a) { a.blob_binding ^= 1; }},
        {"blob", [](piano_direct_air_abi& a) { a.blob = nullptr; }},
        {"blob_bytes", [](piano_direct_air_abi& a) { a.blob_bytes -= 16; }},
        {"specs", [](piano_direct_air_abi& a) { a.specs = nullptr; }},
        {"spec_count", [](piano_direct_air_abi& a) { a.spec_count = 0; }},
        {"descriptors", [](piano_direct_air_abi& a) { a.descriptors = nullptr; }},
        {"descriptor_count", [](piano_direct_air_abi& a) { a.descriptor_count = 0; }},
        {"push_words", [](piano_direct_air_abi& a) { a.push_words = nullptr; }},
        {"push_word_count", [](piano_direct_air_abi& a) { a.push_word_count = 0; }},
        {"rt_slots", [](piano_direct_air_abi& a) { a.rt_slots = nullptr; }},
        {"rt_count", [](piano_direct_air_abi& a) { a.rt_count = 0; }},
        {"storage_bindings", [](piano_direct_air_abi& a) { a.storage_bindings[7] = 8; }},
    };
    for (const auto& [name, damage] : members) {
        context = std::string("set_air_abi left out ") + name + ": ";
        piano_direct_air_abi damaged = abi;
        damage(damaged);
        set_air_abi(from_abi, damaged);
        CHECK(make_direct_shader_key(from_abi) != copied);
    }
    context.clear();

    // The order of the specialization pairs does not select a different variant.
    const piano_direct_spec shuffled[] = {{7, 1, PIANO_DIRECT_SPEC_FIXED, 0, 0},
                                          {3, 64, PIANO_DIRECT_SPEC_FIXED, 0, 0}};
    input.specs = shuffled;
    CHECK(make_direct_shader_key(input) == key);

    // Duplicate IDs never compile, and nothing identifies the compiler without a build tag.
    const piano_direct_spec duplicate[] = {{3, 64, PIANO_DIRECT_SPEC_FIXED, 0, 0},
                                           {3, 64, PIANO_DIRECT_SPEC_FIXED, 0, 0}};
    input.specs = duplicate;
    CHECK(!make_direct_shader_key(input));
    input.specs = shuffled;
    input.build_tag = {};
    CHECK(!make_direct_shader_key(input));

    // Length prefixes keep neighboring fields from sharing bytes.
    input.build_tag = "tests/mesa-cecc0e96/translator-c179";
    const std::vector<std::byte> shorter = source_bytes(5, 47);
    input.source = shorter;
    input.entry = "main";
    const std::optional<DirectShaderKey> split = make_direct_shader_key(input);
    const char moved[] = {char(air[47]), 'm', 'a', 'i', 'n'};
    input.source = std::span(air).first(46);
    input.entry = std::string_view(moved, 5);
    CHECK(split && make_direct_shader_key(input) && *make_direct_shader_key(input) != *split);
}

void test_key_sensitivity()
{
    std::vector<std::byte> air = source_bytes(6, 32);
    const DirectShaderKeyInput base = air_input(air);
    const DirectShaderKey key = *make_direct_shader_key(base);
    std::set<std::string> keys{to_string(key)};
    const auto distinct = [&](const DirectShaderKeyInput& changed) {
        const std::optional<DirectShaderKey> other = make_direct_shader_key(changed);
        CHECK(other && *other != key);
        CHECK(keys.insert(to_string(*other)).second);
    };

    // Any one bit of the AIR bytes.
    for (size_t i = 0; i < air.size(); ++i)
        for (unsigned bit = 0; bit < 8; ++bit) {
            air[i] ^= std::byte(1u << bit);
            distinct(base);
            air[i] ^= std::byte(1u << bit);
        }

    DirectShaderKeyInput changed = base;
    changed.kind = DirectSourceKind::logical_spirv;
    distinct(changed);
    changed = base;
    changed.chip_id ^= 1;
    distinct(changed);
    changed = base;
    changed.uche_trap ^= uint64_t(1) << 63;
    distinct(changed);
    changed = base;
    changed.build_tag = "tests/mesa-cecc0e96/translator-c17a";
    distinct(changed);
    changed = base;
    changed.entry = "Main";
    distinct(changed);
    changed = base;
    changed.entry = std::string_view("main\0", 5);
    distinct(changed);
    changed = base;
    changed.source = {};
    distinct(changed);
    for (unsigned axis = 0; axis < 3; ++axis) {
        changed = base;
        changed.local_size[axis] ^= 1;
        distinct(changed);
    }
    changed = base;
    changed.bindings ^= 1u << 30;
    distinct(changed);
    changed = base;
    changed.root_offset ^= 1;
    distinct(changed);
    changed = base;
    changed.root_offset = UINT32_MAX;
    distinct(changed);
    changed = base;
    changed.local_size = {64, 1, 1};
    distinct(changed);

    changed = base;
    changed.max_threads = 256;
    distinct(changed);
    changed = base;
    changed.fold_tile_exports = true;
    distinct(changed);
    changed = base;
    changed.pack_tile_payload = true;
    distinct(changed);
    changed = base;
    changed.allowed_isam &= ~1u;
    distinct(changed);
    for (const auto caps : {piano_direct_compute_caps{32768, 0, 0}, {0, 64, 0}, {0, 0, 8}}) {
        changed = base;
        changed.caps = caps;
        distinct(changed);
    }
    uint8_t data[] = {1, 2, 3, 4};
    piano_direct_function_constant constant{7, 33, data, sizeof(data), "flag", 4};
    changed = base;
    changed.constants = {&constant, 1};
    distinct(changed);
    constant.index++;
    distinct(changed);
    constant.metal_data_type++;
    distinct(changed);
    constant.name_length--;
    distinct(changed);
    data[2]++;
    distinct(changed);
    piano_direct_linked_function link{data, sizeof(data), "fn", nullptr, nullptr, 0, 1};
    changed = base;
    changed.links = {&link, 1};
    distinct(changed);
    link.specialized_name = "instance";
    distinct(changed);
    link.visibility++;
    distinct(changed);
    link.entry = "fn2";
    distinct(changed);
    data[0]++;
    distinct(changed);
    link.constants = &constant;
    link.constant_count = 1;
    distinct(changed);
    constant.name = "xyz";
    distinct(changed);

    // The specialization constants: value, ID, and each of the three newer members.
    const piano_direct_spec fixed_a[] = {{3, 64, PIANO_DIRECT_SPEC_FIXED, 0, 0}};
    const piano_direct_spec fixed_b[] = {{7, 1, PIANO_DIRECT_SPEC_FIXED, 0, 0}};
    const piano_direct_spec value[] = {{3, 32, PIANO_DIRECT_SPEC_FIXED, 0, 0}, fixed_b[0]};
    changed = base;
    changed.specs = value;
    distinct(changed);
    const piano_direct_spec id[] = {{4, 64, PIANO_DIRECT_SPEC_FIXED, 0, 0}, fixed_b[0]};
    changed = base;
    changed.specs = id;
    distinct(changed);
    const piano_direct_spec kind[] = {{3, 64, PIANO_DIRECT_SPEC_LOCAL_X, 0, 0}, fixed_b[0]};
    changed = base;
    changed.specs = kind;
    distinct(changed);
    const piano_direct_spec index[] = {{3, 64, PIANO_DIRECT_SPEC_FIXED, 1, 0}, fixed_b[0]};
    changed = base;
    changed.specs = index;
    distinct(changed);
    const piano_direct_spec mask[] = {{3, 64, PIANO_DIRECT_SPEC_FIXED, 0, 0xffu}, fixed_b[0]};
    changed = base;
    changed.specs = mask;
    distinct(changed);
    changed = base;
    changed.specs = fixed_a;
    distinct(changed);
    changed = base;
    changed.specs = {};
    distinct(changed);

    // The rest of the compiler's AIR ABI and the translator's raytracing flag.
    changed = base;
    changed.raytracing = false;
    distinct(changed);
    changed = base;
    changed.writes = 0;
    distinct(changed);
    changed = base;
    changed.region_offset = UINT32_MAX;
    distinct(changed);
    changed = base;
    changed.threadgroup_mask = 0;
    distinct(changed);
    changed = base;
    changed.static_threadgroup_bytes = 0;
    distinct(changed);
    changed = base;
    changed.blob_binding = UINT32_MAX;
    distinct(changed);
    changed = base;
    changed.blob_bytes = 0;
    distinct(changed);
    changed = base;
    changed.blob = air;
    distinct(changed);
    // Each list without its elements, then every member of each element.
    changed = base;
    changed.descriptors = {};
    distinct(changed);
    changed = base;
    changed.push_words = {};
    distinct(changed);
    changed = base;
    changed.rt_slots = {};
    distinct(changed);
    const auto every_member = [&](auto item, auto set, auto... member) {
        using T = decltype(item);
        const auto flip = [&](uint32_t T::* pointer) {
            item.*pointer ^= 1u;
            DirectShaderKeyInput varied = base;
            set(varied, &item);
            distinct(varied);
            item.*pointer ^= 1u;
        };
        (flip(member), ...);
    };
    every_member(
        piano_direct_descriptor{5, 2, PIANO_DIRECT_TEX_SAMPLED, 0, PIANO_DIRECT_TEX_FLOAT, 31, 0, 0, 0, 0},
        [](DirectShaderKeyInput& varied, const piano_direct_descriptor* item) {
            varied.descriptors = std::span(item, 1);
        },
        &piano_direct_descriptor::binding, &piano_direct_descriptor::heap_index,
        &piano_direct_descriptor::flags, &piano_direct_descriptor::texture_slot,
        &piano_direct_descriptor::sample_type, &piano_direct_descriptor::sampler_slot,
        &piano_direct_descriptor::sampler_state, &piano_direct_descriptor::min_lod_bits,
        &piano_direct_descriptor::max_lod_bits, &piano_direct_descriptor::storage_levels);
    every_member(piano_direct_push_word{96, PIANO_DIRECT_PUSH_TEXTURE_LEVELS, 0, 0xffffffffu},
                 [](DirectShaderKeyInput& varied, const piano_direct_push_word* item) {
                     varied.push_words = std::span(item, 1);
                 },
                 &piano_direct_push_word::offset, &piano_direct_push_word::kind,
                 &piano_direct_push_word::index, &piano_direct_push_word::mask);
    every_member(piano_direct_rt_slot{0, 9, 12, 2},
                 [](DirectShaderKeyInput& varied, const piano_direct_rt_slot* item) {
                     varied.rt_slots = std::span(item, 1);
                 },
                 &piano_direct_rt_slot::set, &piano_direct_rt_slot::binding,
                 &piano_direct_rt_slot::slot, &piano_direct_rt_slot::kind);
}

void test_round_trip()
{
    for (const DirectSourceKind kind : {DirectSourceKind::physical_air, DirectSourceKind::logical_spirv}) {
        // The vector_add size, and an odd size that no copy or digest rounds up.
        for (const size_t bytes : {size_t(1536), size_t(65536) + 601}) {
            const bool physical = kind == DirectSourceKind::physical_air;
            Shader shader = make_shader(physical ? 1 : 2, bytes);
            shader.meta.physical_spirv = uint8_t(physical);
            shader.meta.uses_root_table = uint8_t(physical);
            const std::vector<std::byte> source = source_bytes(20, 96);
            DirectShaderKeyInput input = air_input(source);
            input.kind = kind;
            const DirectShaderKey key = *make_direct_shader_key(input);
            DirectShaderCache cache;
            CHECK(cache.store(key, shader.meta));
            const std::shared_ptr<const DirectCachedShader> hit = cache.load(key);
            CHECK(hit && exact(*hit, shader));
            // The shader borrows the cache's copy, not the compiler's buffer.
            CHECK(hit && hit->meta().binary == hit->binary().data());
            CHECK(hit && hit->meta().binary != shader.bytes.data());
            // Storing the same key again keeps the first shader.
            CHECK(cache.store(key, make_shader(9, bytes).meta));
            CHECK(cache.load(key) == hit);
            CHECK(cache.stats().stored == 1 && cache.stats().memory_entries == 1);

            // What an archive keeps is the same shader under the same key, and entries follow each other.
            std::vector<std::byte> file = pack_shader(key, *hit);
            const Shader second = make_shader(3, 100);
            const std::vector<std::byte> next =
                pack_shader(key_of(3), DirectCachedShader(second.meta, second.bytes.data(), second.bytes.size()));
            file.insert(file.end(), next.begin(), next.end());
            std::span<const std::byte> rest(file);
            DirectShaderKey restored_key;
            std::shared_ptr<const DirectCachedShader> restored = unpack_shader(rest, restored_key);
            CHECK(restored && exact(*restored, shader) && restored_key == key);
            CHECK(restored && restored->meta().binary == restored->binary().data());
            restored = unpack_shader(rest, restored_key);
            CHECK(restored && exact(*restored, second) && restored_key == key_of(3) && rest.empty());
        }
    }
    // An unknown key is a miss.
    DirectShaderCache cache;
    CHECK(!cache.load(key_of(99)));
    CHECK(cache.stats().misses == 1);
}

void test_rejects_malformed()
{
    DirectShaderCache cache;
    const DirectShaderKey key = key_of(11);
    const std::pair<const char*, void (*)(piano_direct_shader&)> damages[] = {
        {"no binary", [](piano_direct_shader& s) { s.binary = nullptr; }},
        {"empty binary", [](piano_direct_shader& s) { s.binary_bytes = 0; }},
        {"constant data past the binary",
         [](piano_direct_shader& s) { s.constant_data_offset = s.binary_bytes - 8; }},
        {"constant data offset wrapping",
         [](piano_direct_shader& s) { s.constant_data_offset = 0xfffffff0u; s.constant_data_bytes = 0x20; }},
        {"zero local x", [](piano_direct_shader& s) { s.local[0] = 0; }},
        {"zero local y", [](piano_direct_shader& s) { s.local[1] = 0; }},
        {"zero local z", [](piano_direct_shader& s) { s.local[2] = 0; }},
        {"zero subgroup", [](piano_direct_shader& s) { s.subgroup_size = 0; }},
        {"subgroup not a power of two", [](piano_direct_shader& s) { s.subgroup_size = 48; }},
        {"binding 31", [](piano_direct_shader& s) { s.bindings = 1u << 31; }},
        {"17 driver dwords", [](piano_direct_shader& s) { s.driver_dwords = 17; }},
        {"region offset past the push data", [](piano_direct_shader& s) { s.region_offset = 100; }},
        {"unaligned region offset", [](piano_direct_shader& s) { s.region_offset = 98; }},
        {"double_threadsize 2", [](piano_direct_shader& s) { s.double_threadsize = 2; }},
        {"supports_double_threadsize 2", [](piano_direct_shader& s) { s.supports_double_threadsize = 2; }},
        {"merged_regs 2", [](piano_direct_shader& s) { s.merged_regs = 2; }},
        {"early_preamble 2", [](piano_direct_shader& s) { s.early_preamble = 2; }},
        {"round_robin 2", [](piano_direct_shader& s) { s.round_robin = 2; }},
        {"linear_dispatch 2", [](piano_direct_shader& s) { s.linear_dispatch = 2; }},
        {"writes_3d_image 2", [](piano_direct_shader& s) { s.writes_3d_image = 2; }},
        {"physical_spirv 2", [](piano_direct_shader& s) { s.physical_spirv = 2; }},
        {"uses_root_table 2", [](piano_direct_shader& s) { s.uses_root_table = 2; }},
        {"uses_ray_intersection 2", [](piano_direct_shader& s) { s.uses_ray_intersection = 2; }},
        {"uses_air_blob 2", [](piano_direct_shader& s) { s.uses_air_blob = 2; }},
        {"bindless_textures 2", [](piano_direct_shader& s) { s.bindless_textures = 2; }},
        {"bindless_samplers 2", [](piano_direct_shader& s) { s.bindless_samplers = 2; }},
        {"bindless_images 2", [](piano_direct_shader& s) { s.bindless_images = 2; }},
    };
    for (const auto& [name, damage] : damages) {
        context = std::string(name) + ": ";
        Shader shader = make_shader(3, 4096);
        damage(shader.meta);
        CHECK(!cache.store(key, shader.meta));
        CHECK(!cache.load(key));
    }
    context.clear();
    // One byte over the sanity cap; the cap itself is accepted.
    Shader oversized = make_shader(4, format::max_binary_bytes + 1);
    CHECK(!cache.store(key, oversized.meta));
    CHECK(cache.stats().rejected == std::size(damages) + 1);
    CHECK(!cache.load(key));
    const Shader limit = make_shader(5, format::max_binary_bytes);
    CHECK(cache.store(key, limit.meta));
    const std::shared_ptr<const DirectCachedShader> hit = cache.load(key);
    CHECK(hit && exact(*hit, limit));
}

// Damaged archive bytes give no shader and are not consumed.
void expect_refused(std::span<const std::byte> bytes)
{
    std::span<const std::byte> rest = bytes;
    DirectShaderKey key;
    CHECK(!unpack_shader(rest, key));
    CHECK(rest.data() == bytes.data() && rest.size() == bytes.size());
}

void test_corruption()
{
    const Shader shader = make_shader(6, 96);
    const DirectCachedShader entry(shader.meta, shader.bytes.data(), shader.bytes.size());
    const std::vector<std::byte> original = pack_shader(key_of(30), entry);
    CHECK(original.size() == sizeof(FileHeader) + 96);
    // Every single bit of the header and of the payload.
    std::vector<std::byte> damaged = original;
    for (size_t i = 0; i < damaged.size(); ++i)
        for (unsigned bit = 0; bit < 8; ++bit) {
            damaged[i] ^= std::byte(1u << bit);
            expect_refused(damaged);
            damaged[i] ^= std::byte(1u << bit);
        }
    // Every truncation, the empty file included.
    for (size_t length = 0; length < original.size(); ++length)
        expect_refused(std::span(original).first(length));
}

// Entries whose digests are correct but whose metadata is not. Bit flips cannot
// produce them; a broken writer could.
void test_forged_entries()
{
    const DirectShaderKey key = key_of(32);
    const Shader shader = make_shader(8, 96);
    const auto forge = [&](void (*damage)(FileHeader&)) {
        FileHeader header = format::encode(shader.meta, key.bytes);
        damage(header);
        format::seal(header, shader.bytes);
        std::vector<std::byte> bytes(sizeof(FileHeader) + shader.bytes.size());
        std::memcpy(bytes.data(), &header, sizeof(header));
        std::copy(shader.bytes.begin(), shader.bytes.end(), bytes.begin() + sizeof(FileHeader));
        expect_refused(bytes);
    };
    const std::pair<const char*, void (*)(FileHeader&)> damages[] = {
        {"old interval layout", [](FileHeader& h) { h.format_version = 3; }},
        {"pre-guard interval semantics", [](FileHeader& h) { h.format_version = 4; }},
        {"pre-vector prefix", [](FileHeader& h) { h.format_version = 6; }},
        {"unconditional single-group folding", [](FileHeader& h) { h.format_version = 8; }},
        {"pre-native half", [](FileHeader& h) { h.format_version = 7; }},
        {"no slice order", [](FileHeader& h) { h.format_version = 11; }},
        {"searched handle tables", [](FileHeader& h) { h.format_version = 14; }},
        {"vector prefix on streaming binding", [](FileHeader& h) { h.isam_prefix_words[0] = 2; }},
        {"byte ISAM requirement on streaming binding", [](FileHeader& h) { h.isam_byte_bindings |= 1u; }},
        {"previous native lowering", [](FileHeader& h) { h.format_version = 5; }},
        {"interval count", [](FileHeader& h) { h.term_count = 255; }},
        {"interval root", [](FileHeader& h) { h.roots[0] = 254; }},
        {"recursive interval", [](FileHeader& h) { h.terms[0].a = 1; }},
        {"unknown interval operation", [](FileHeader& h) { h.terms[0].op = 255; }},
        {"newer format", [](FileHeader& h) { ++h.format_version; }},
        {"longer header", [](FileHeader& h) { h.header_bytes += 4; }},
        {"zero magic", [](FileHeader& h) { std::memset(h.magic, 0, sizeof(h.magic)); }},
        {"zero local y", [](FileHeader& h) { h.local[1] = 0; }},
        {"local beyond uint16", [](FileHeader& h) { h.local[0] = 0x10000; }},
        {"zero subgroup", [](FileHeader& h) { h.subgroup_size = 0; }},
        {"constant data past the binary", [](FileHeader& h) { h.constant_data_offset = h.binary_bytes - 8; }},
        {"binding 31", [](FileHeader& h) { h.bindings = 1u << 31; }},
        {"ISAM binding missing from bindings", [](FileHeader& h) { h.bindings &= ~h.isam_bindings; }},
        {"written ISAM binding", [](FileHeader& h) { h.writes |= h.isam_bindings; }},
        {"125 storage dwords", [](FileHeader& h) { h.storage_dwords = 125; }},
        {"521 root dwords", [](FileHeader& h) { h.root_dwords = 521; }},
        {"17 driver dwords", [](FileHeader& h) { h.driver_dwords = 17; }},
        // The engine writes AirData at region_offset / 4 without checking it again.
        {"region offset past the push data", [](FileHeader& h) { h.region_offset = 400; }},
        {"unaligned region offset", [](FileHeader& h) { h.region_offset = 98; }},
        {"dead write", [](FileHeader& h) { h.unused_bindings = h.writes; }},
        {"invalid partition axis", [](FileHeader& h) { h.partition_axis = 4; }},
        {"flag 2", [](FileHeader& h) { h.uses_root_table = 2; }},
        {"bindless flag 2", [](FileHeader& h) { h.bindless_images = 2; }},
    };
    for (const auto& [name, damage] : damages) {
        context = std::string(name) + ": ";
        forge(damage);
    }

    // Recreate v1's wire layout and seal it with v1's digest offsets.
    context = "232-byte v1 header: ";
    FileHeader legacy = format::encode(shader.meta, key.bytes);
    legacy.format_version = 1;
    legacy.header_bytes = 232;
    format::seal(legacy, shader.bytes);
    const auto wire = std::as_bytes(std::span(&legacy, 1));
    std::vector<std::byte> v1(wire.begin(), wire.begin() + offsetof(FileHeader, isam_bindings));
    v1.insert(v1.end(), wire.begin() + offsetof(FileHeader, constlen),
              wire.begin() + offsetof(FileHeader, unused_bindings));
    v1.insert(v1.end(), wire.begin() + offsetof(FileHeader, payload_digest),
              wire.begin() + offsetof(FileHeader, header_digest));
    const auto header_digest = format::sha256(v1.data(), v1.size());
    const auto digest_bytes = std::as_bytes(std::span(header_digest));
    v1.insert(v1.end(), digest_bytes.begin(), digest_bytes.end());
    CHECK(v1.size() == legacy.header_bytes);
    v1.insert(v1.end(), shader.bytes.begin(), shader.bytes.end());
    expect_refused(v1);
    context.clear();
}

void test_budgets()
{
    DirectShaderCache cache({.max_memory_bytes = 2048});
    const auto store = [&](uint32_t seed, size_t bytes) { CHECK(cache.store(key_of(seed), make_shader(seed, bytes).meta)); };
    const auto loads = [&](uint32_t seed, size_t bytes) {
        const std::shared_ptr<const DirectCachedShader> hit = cache.load(key_of(seed));
        return hit && exact(*hit, make_shader(seed, bytes));
    };
    for (uint32_t i = 0; i < 3; ++i)
        store(80 + i, 1024);
    CHECK(cache.stats().memory_entries == 2 && cache.stats().memory_bytes == 2048);
    // The least recently used shader went first, and using the oldest survivor keeps it.
    CHECK(!cache.load(key_of(80)) && loads(81, 1024));
    store(83, 1024);
    CHECK(loads(81, 1024) && loads(83, 1024) && !cache.load(key_of(82)));
    // A shader larger than the whole budget stays until something newer arrives.
    store(84, 8192);
    CHECK(cache.stats().memory_entries == 1 && loads(84, 8192));
    store(85, 1024);
    CHECK(cache.stats().memory_entries == 1 && loads(85, 1024) && !cache.load(key_of(84)));
}

void test_concurrent()
{
    constexpr unsigned threads = 8;
    constexpr unsigned operations = 1000;
    constexpr unsigned keyspace = 32;
    std::vector<Shader> shaders;
    std::vector<DirectShaderKey> keys;
    for (unsigned i = 0; i < keyspace; ++i) {
        shaders.push_back(make_shader(200 + i, 256 + 16 * i));
        keys.push_back(key_of(200 + i));
    }
    for (const uint64_t limit : {uint64_t(0), uint64_t(8 * 1024)}) {
        DirectShaderCache cache({.max_memory_bytes = limit});
        for (unsigned i = 0; i < keyspace; ++i)
            CHECK(cache.store(keys[i], shaders[i].meta));
        std::atomic<bool> sound{true};
        std::atomic<uint64_t> hits{0};
        std::vector<std::thread> workers;
        for (unsigned worker = 0; worker < threads; ++worker)
            workers.emplace_back([&, worker] {
                uint32_t random = (worker + 1) * 2654435761u;
                for (unsigned operation = 0; operation < operations; ++operation) {
                    random = random * 1664525u + 1013904223u;
                    const unsigned slot = random >> 7 & (keyspace - 1);
                    // A hit is always the complete shader of its key.
                    if (const std::shared_ptr<const DirectCachedShader> hit = cache.load(keys[slot])) {
                        sound = exact(*hit, shaders[slot]) && sound;
                        ++hits;
                    }
                    if (random & 1)
                        sound = cache.store(keys[slot], shaders[slot].meta) && sound;
                    if (limit && (operation & 63) == 0)
                        sound = cache.stats().memory_bytes <= limit && sound;
                }
            });
        for (std::thread& worker : workers)
            worker.join();
        CHECK(sound);
        CHECK(limit ? hits > 0 : hits == threads * operations);
    }
}

// Mesa debugging substitutes code behind a fixed key: nothing is kept.
void test_bypass()
{
    CHECK(!setenv("IR3_SHADER_OVERRIDE_PATH", "/nonexistent", 1));
    DirectShaderCache debug(DirectShaderCache::user_options());
    CHECK(!debug.store(key_of(17), make_shader(7, 4096).meta));
    CHECK(!debug.load(key_of(17)));
    CHECK(!unsetenv("IR3_SHADER_OVERRIDE_PATH"));
    DirectShaderCache cache(DirectShaderCache::user_options());
    CHECK(cache.store(key_of(17), make_shader(7, 4096).meta) && cache.load(key_of(17)));
}

// The streaming key build must produce the same keys as the buffered build it
// replaced, on empty, small, constants-bearing, link-bearing, blob-bearing and
// >16 MB inputs alike.
void test_key_stream_golden()
{
    context = "key-stream golden: ";
    const std::string tag = "tests/mesa-cecc0e96/translator-c179";

    DirectShaderKeyInput empty;
    empty.build_tag = tag;
    CHECK(legacy_key_build::make(empty) == make_direct_shader_key(empty));

    const std::vector<std::byte> air = source_bytes(5, 48);
    DirectShaderKeyInput small = air_input(air);
    CHECK(legacy_key_build::make(small) == make_direct_shader_key(small));

    const uint8_t const_bytes[] = {1, 2, 3, 4};
    const piano_direct_function_constant constants[] = {
        {7, 2, const_bytes, sizeof(const_bytes), "value", 5},
        {3, 1, nullptr, 0, nullptr, 0},
    };
    DirectShaderKeyInput with_constants = air_input(air);
    with_constants.constants = constants;
    CHECK(legacy_key_build::make(with_constants) == make_direct_shader_key(with_constants));

    const std::vector<std::byte> container = source_bytes(9, 64);
    const piano_direct_function_constant link_constants[] = {{1, 1, const_bytes, sizeof(const_bytes), "k", 1}};
    const piano_direct_linked_function links[] = {
        {reinterpret_cast<const uint8_t*>(container.data()), container.size(), "aux", "aux_spec",
         link_constants, std::size(link_constants), 3},
    };
    DirectShaderKeyInput with_links = air_input(air);
    with_links.links = links;
    CHECK(legacy_key_build::make(with_links) == make_direct_shader_key(with_links));

    const std::vector<std::byte> blob = source_bytes(7, 64);
    DirectShaderKeyInput with_blob = air_input(air);
    with_blob.blob = blob;
    with_blob.blob_bytes = blob.size();
    CHECK(legacy_key_build::make(with_blob) == make_direct_shader_key(with_blob));

    // A source larger than any library container the cache has ever seen.
    const std::vector<std::byte> big = source_bytes(11, size_t{17} << 20);
    DirectShaderKeyInput huge = air_input(big);
    CHECK(legacy_key_build::make(huge) == make_direct_shader_key(huge));
    context.clear();
}

// The streaming key build never allocates a buffer the size of its source.
void test_key_stream_allocation()
{
    context = "key-stream allocation: ";
    const std::vector<std::byte> big = source_bytes(11, size_t{17} << 20);
    DirectShaderKeyInput huge = air_input(big);

    // The harness sees the allocations it must see: the buffered build really
    // does allocate a material vector the size of the source.
    key_build_counting = true;
    key_build_peak = 0;
    legacy_key_build::make(huge);
    const size_t buffered_peak = key_build_peak;
    key_build_counting = false;
    CHECK(buffered_peak >= big.size());

    key_build_counting = true;
    key_build_peak = 0;
    const std::optional<DirectShaderKey> streamed = make_direct_shader_key(huge);
    key_build_counting = false;
    CHECK(streamed);
    // No single allocation reaches 1 MiB: the material vector is gone, only
    // the digest state and small framing words remain.
    CHECK(key_build_peak < (size_t{1} << 20));
    context.clear();
}

std::optional<DirectShaderKeySeed> seed_for(const DirectShaderKeyInput& input)
{
    unsigned char buffer[512];
    size_t written = 0;
    if (!compute_direct_shader_key_seed(input.build_tag, input.kind, input.chip_id, input.uche_trap,
                                        input.source, buffer, sizeof(buffer), &written))
        return std::nullopt;
    return parse_direct_shader_key_seed(std::span(buffer, written));
}

// air_input with a thread limit, the shape the pipeline-limits query uses.
DirectShaderKeyInput rich_input(std::span<const std::byte> source)
{
    DirectShaderKeyInput input = air_input(source);
    input.max_threads = 1024;
    return input;
}

void test_key_seed_equality()
{
    // Sizes around the 64-byte SHA-256 block boundary and across a chunk edge.
    for (const size_t size : {size_t(0), size_t(1), size_t(63), size_t(64), size_t(65), size_t(128),
                             (size_t(1) << 20) + 7}) {
        context = "key-seed-equality size=" + std::to_string(size) + ": ";
        const std::vector<std::byte> air = source_bytes(uint32_t(size) + 1, size);
        const std::vector<std::byte> link_air = source_bytes(77, 40);
        const std::uint8_t constant_payload[] = {9, 8, 7, 6, 5};
        const piano_direct_function_constant constants[] = {
            {7, 33, constant_payload, sizeof(constant_payload), "scale", 5},
            {0, 41, nullptr, 0, nullptr, 0},
        };
        const piano_direct_linked_function links[] = {
            {reinterpret_cast<const std::uint8_t*>(link_air.data()), link_air.size(), "helper",
             "specialized", constants, std::size(constants), 1},
            {nullptr, 0, nullptr, nullptr, nullptr, 0, 3},
        };
        for (const bool logical : {false, true}) {
            for (const std::string_view entry :
                 {std::string_view("main"), std::string_view("kernel_42"), std::string_view("ma\0in", 5)}) {
                for (const uint32_t max_threads : {uint32_t(0), 1024u, 4096u}) {
                    DirectShaderKeyInput input = rich_input(air);
                    input.kind = logical ? DirectSourceKind::logical_spirv : DirectSourceKind::physical_air;
                    input.entry = entry;
                    input.max_threads = max_threads;
                    input.build_tag = logical ? "tests/translator-c17a" : input.build_tag;
                    input.constants = constants;
                    input.links = links;
                    const std::optional<DirectShaderKeySeed> seed = seed_for(input);
                    CHECK(seed.has_value());
                    const std::optional<DirectShaderKey> full = make_direct_shader_key(input);
                    const std::optional<DirectShaderKey> seeded = make_direct_shader_key(input, &*seed);
                    CHECK(seeded && full && *seeded == *full);
                    // The same stored state serves a repeated key of the input.
                    CHECK(make_direct_shader_key(input, &*seed) == seeded);
                }
            }
        }
    }

    // An identity mismatch falls back to the full hash and keeps the key.
    context = "key-seed-equality mismatch: ";
    const std::vector<std::byte> air = source_bytes(9, 64);
    const std::vector<std::byte> other = source_bytes(10, 64);
    const DirectShaderKeyInput input = rich_input(air);
    std::optional<DirectShaderKeySeed> seed = seed_for(input);
    CHECK(seed.has_value());
    const std::optional<DirectShaderKey> full = make_direct_shader_key(input);
    CHECK(full.has_value());
    DirectShaderKeyInput changed = input;
    changed.source = other;
    const std::optional<DirectShaderKey> changed_full = make_direct_shader_key(changed);
    CHECK(changed_full && *changed_full != *full);
    for (int damage = 0; damage < 5; ++damage) {
        DirectShaderKeySeed copy = *seed;
        switch (damage) {
        case 0: copy.chip_id ^= 1; break;
        case 1: copy.uche_trap ^= 1; break;
        case 2: copy.build_tag = "tests/other-tag"; break;
        case 3: copy.kind = DirectSourceKind::logical_spirv; break;
        case 4: copy.source_length = input.source.size() - 1; break;
        }
        // An identity mismatch falls back to the full hash and keeps the key.
        CHECK(make_direct_shader_key(input, &copy) == full);
        CHECK(make_direct_shader_key(changed, &copy) == changed_full);
    }
    // The stored state belongs to one owner's library bytes; a different
    // source pointer never reuses it.
    CHECK(make_direct_shader_key(changed, &*seed) == changed_full);
    context.clear();
}

void test_key_seed_counter()
{
    context = "key-seed-counter: ";
    constexpr size_t library_bytes = 16u * 1024 * 1024;
    constexpr unsigned pipelines = 60;
    const std::vector<std::byte> air = source_bytes(3, library_bytes);
    DirectShaderKeyInput base = rich_input(air);

    // Known positive: the full path hashes the whole library on every call.
    const auto cold = direct_shader_key_stats();
    for (unsigned i = 0; i < 3; ++i) {
        DirectShaderKeyInput input = base;
        input.entry = "main";
        CHECK(make_direct_shader_key(input));
    }
    const auto warmed = direct_shader_key_stats();
    CHECK(warmed.calls - cold.calls == 3);
    CHECK(warmed.bytes_hashed - cold.bytes_hashed >= 3 * library_bytes);

    // Full-path keys for every entry, collected before opening the counter window.
    const std::uint8_t payload = 7;
    const piano_direct_function_constant constants[] = {{5, 33, &payload, 1, "value", 5}};
    base.constants = constants;
    char name[16];
    std::vector<std::optional<DirectShaderKey>> full;
    for (unsigned i = 0; i < pipelines; ++i) {
        DirectShaderKeyInput input = base;
        std::snprintf(name, sizeof(name), "kernel_%u", i);
        input.entry = name;
        const std::optional<DirectShaderKey> key = make_direct_shader_key(input);
        CHECK(key.has_value());
        full.push_back(key);
    }
    // With a stored seed the library is hashed once; the calls add only tails.
    const auto before_seed = direct_shader_key_stats();
    const std::optional<DirectShaderKeySeed> seed = seed_for(base);
    CHECK(seed.has_value());
    const auto after_seed = direct_shader_key_stats();
    CHECK(after_seed.bytes_hashed - before_seed.bytes_hashed >= library_bytes);
    for (unsigned i = 0; i < pipelines; ++i) {
        DirectShaderKeyInput input = base;
        std::snprintf(name, sizeof(name), "kernel_%u", i);
        input.entry = name;
        const std::optional<DirectShaderKey> key = make_direct_shader_key(input, &*seed);
        CHECK(key && full[i] && *key == *full[i]);
    }
    const auto done = direct_shader_key_stats();
    CHECK(done.calls - after_seed.calls == pipelines);
    const uint64_t hashed = done.bytes_hashed - after_seed.bytes_hashed;
    CHECK(hashed > 0);                       // every call still hashed a tail
    CHECK(hashed < pipelines * 4096);         // but never the library again
    context.clear();
}

void test_key_seed_content_change()
{
    context = "key-seed-content-change: ";
    std::vector<std::byte> first = source_bytes(11, 1000);
    std::vector<std::byte> second = first;
    second[500] ^= std::byte(1); // one changed byte: a different library
    const DirectShaderKeyInput input = rich_input(first);
    const std::optional<DirectShaderKeySeed> seed = seed_for(input);
    CHECK(seed.has_value());
    const std::optional<DirectShaderKey> key = make_direct_shader_key(input, &*seed);
    CHECK(key && *key == make_direct_shader_key(input));

    // The changed content keys differently and its fresh state matches.
    DirectShaderKeyInput changed = input;
    changed.source = second;
    const std::optional<DirectShaderKeySeed> fresh = seed_for(changed);
    CHECK(fresh.has_value());
    const std::optional<DirectShaderKey> changed_key = make_direct_shader_key(changed, &*fresh);
    CHECK(changed_key && changed_key != key);
    CHECK(changed_key == make_direct_shader_key(changed));

    // Neither stored state applies to the other source: both fall back.
    CHECK(make_direct_shader_key(changed, &*seed) == make_direct_shader_key(changed));
    CHECK(make_direct_shader_key(input, &*fresh) == make_direct_shader_key(input));
    context.clear();
}

void test_key_seed_concurrent()
{
    context = "key-seed-concurrent: ";
    const std::vector<std::byte> air = source_bytes(13, 4096);
    DirectShaderKeyInput input = rich_input(air);
    const std::optional<DirectShaderKeySeed> seed = seed_for(input);
    CHECK(seed.has_value());
    const std::optional<DirectShaderKey> full = make_direct_shader_key(input);
    CHECK(full.has_value());

    constexpr unsigned threads = 4;
    constexpr unsigned iterations = 2000;
    std::atomic<bool> sound{true};
    std::vector<std::thread> workers;
    for (unsigned worker = 0; worker < threads; ++worker)
        workers.emplace_back([&, worker] {
            uint32_t random = (worker + 1) * 2246822519u;
            for (unsigned i = 0; i < iterations; ++i) {
                random = random * 2654435761u + 13u;
                DirectShaderKeyInput copy = input;
                if (random & 1)
                    copy.entry = "kernel_7";
                const std::optional<DirectShaderKey> key = make_direct_shader_key(copy, &*seed);
                sound = key && *key == make_direct_shader_key(copy) && sound;
            }
        });
    for (std::thread& worker : workers)
        worker.join();
    CHECK(sound);
    CHECK(make_direct_shader_key(input, &*seed) == full);
    context.clear();
}

struct TestCase {
    std::string_view name;
    void (*run)();
};

constexpr TestCase tests[] = {
    {"key-identity", test_key_identity},
    {"key-sensitivity", test_key_sensitivity},
    {"key-stream-golden", test_key_stream_golden},
    {"key-stream-allocation", test_key_stream_allocation},
    {"round-trip", test_round_trip},
    {"rejects-malformed", test_rejects_malformed},
    {"corruption", test_corruption},
    {"forged-entries", test_forged_entries},
    {"budgets", test_budgets},
    {"bypass", test_bypass},
    {"concurrent", test_concurrent},
    {"key-seed-equality", test_key_seed_equality},
    {"key-seed-counter", test_key_seed_counter},
    {"key-seed-content-change", test_key_seed_content_change},
    {"key-seed-concurrent", test_key_seed_concurrent},
};

} // namespace

int main(int argc, char** argv)
{
    const std::vector<std::string_view> selected(argv + 1, argv + argc);
    try {
        for (const TestCase& test : tests) {
            if (!selected.empty() &&
                std::find(selected.begin(), selected.end(), test.name) == selected.end())
                continue;
            const unsigned before = failures;
            test.run();
            std::cout << (failures == before ? "PASS " : "FAIL ") << test.name << '\n';
        }
    } catch (const std::exception& error) {
        std::cerr << "FAIL exception: " << error.what() << '\n';
        ++failures;
    }
    std::cout << checks << " checks, " << failures << " failed\n";
    return failures ? 1 : 0;
}
