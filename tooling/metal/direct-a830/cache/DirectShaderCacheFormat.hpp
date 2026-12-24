/* SPDX-License-Identifier: MIT */
#pragma once

// On-disk layout of one DirectShaderCache entry: a fixed 1341-byte header followed
// by the ir3 binary. Integers are little-endian and every field is encoded
// separately, so the layout never depends on the padding of struct
// piano_direct_shader. Two SHA-256 digests cover the payload and the header.
//
//   offset   size   field
//        0      8   magic "PIR3CACH"
//        8      4   header_bytes, always sizeof(FileHeader)
//       12      4   format_version
//       16     32   SHA-256 cache key
//       48    1229   piano_direct_shader metadata, binary_bytes first
//      1277     32   payload_digest, SHA-256 of the ir3 binary
//      1309     32   header_digest, SHA-256 of the 1309 bytes before it
//      1341   ...   ir3 binary, binary_bytes long

#include "../pm4.hpp"

#include <CommonCrypto/CommonDigest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>

namespace piano::a830::direct_cache_format {

inline constexpr std::string_view magic = "PIR3CACH";
inline constexpr uint32_t format_version = 14;
inline constexpr uint32_t max_binary_bytes = 16u << 20;
inline constexpr std::string_view entry_suffix = ".ir3cache";
inline constexpr std::string_view temp_prefix = "tmp.";
inline constexpr unsigned shards = 256;

using Digest = std::array<uint8_t, 32>;

inline Digest sha256(const void* data, size_t bytes)
{
    static_assert(std::endian::native == std::endian::little, "the entry layout is little-endian");
    Digest digest{};
    CC_SHA256_CTX context;
    CC_SHA256_Init(&context);
    // CommonCrypto counts bytes in 32-bit units.
    while (bytes) {
        const size_t chunk = std::min(bytes, size_t{1} << 30);
        CC_SHA256_Update(&context, data, static_cast<CC_LONG>(chunk));
        data = static_cast<const uint8_t*>(data) + chunk;
        bytes -= chunk;
    }
    CC_SHA256_Final(digest.data(), &context);
    return digest;
}

inline Digest sha256(std::span<const std::byte> data) { return sha256(data.data(), data.size()); }

// The entry layout and the cache key list the members of the compiler's structs
// by hand. A header that adds or changes a member has to fail the checks below
// instead of leaving the member out of the cache: extend encode(), decode(),
// metadata_is_valid() and DirectShaderKeyInput, then raise format_version.
struct any_member {
    template<class T>
    operator T() const;
};

template<class T, class... Args>
concept accepts = requires { T{std::declval<Args>()...}; };

// True when T takes count brace initializers. An aggregate takes one per scalar
// member and array element, and no more, which counts the members of the
// compiler's structs without listing them. A retyping that keeps both the count
// and the size is not seen here; the -Wconversion build in test_cache.sh is.
template<class T, size_t count, class = std::make_index_sequence<count>>
struct takes : std::false_type {};

template<class T, size_t count, size_t... index>
struct takes<T, count, std::index_sequence<index...>>
    : std::bool_constant<accepts<T, decltype((void)index, any_member())...>> {};

template<class T, size_t scalars, size_t bytes>
concept unchanged = takes<T, scalars>::value && !takes<T, scalars + 1>::value && sizeof(T) == bytes;

static_assert(unchanged<piano_direct_shader, 51 + PIANO_DIRECT_BINDINGS, 1240>, "piano_direct_shader changed");
static_assert(unchanged<piano_interval_term, 5, 8>);
static_assert(unchanged<piano_direct_intervals, 160, 1056>);
static_assert(unchanged<piano_direct_spec, 5, 20>, "piano_direct_spec changed");
static_assert(unchanged<piano_direct_descriptor, 10, 40>, "piano_direct_descriptor changed");
static_assert(unchanged<piano_direct_push_word, 4, 16>, "piano_direct_push_word changed");
static_assert(unchanged<piano_direct_rt_slot, 4, 16>, "piano_direct_rt_slot changed");
static_assert(unchanged<piano_direct_air_abi, 17 + PIANO_DIRECT_BINDINGS, 240>, "piano_direct_air_abi changed");

#pragma pack(push, 1)
struct FileHeader {
    char magic[8];
    uint32_t header_bytes;
    uint32_t format_version;
    uint8_t key[32];
    uint32_t binary_bytes;
    uint32_t instruction_units;
    uint32_t instruction_cache_units;
    uint32_t subgroup_size;
    uint32_t local[3];
    uint32_t bindings;
    uint32_t writes;
    uint32_t isam_bindings;
    uint32_t isam_byte_bindings;
    uint32_t storage_dwords;
    uint32_t root_dwords;
    uint32_t constlen;
    uint32_t constant_data_offset;
    uint32_t constant_data_bytes;
    uint32_t argument_dwords;
    uint32_t air_data_dwords;
    uint32_t region_offset;
    int32_t constant_ubo;
    int32_t driver_ubo;
    uint32_t driver_dwords;
    uint32_t shared_bytes;
    uint32_t branchstack;
    uint32_t full_regs;
    uint32_t half_regs;
    uint32_t workgroup_id;
    uint32_t local_id;
    uint32_t blas_slots;
    uint32_t tlas_slots;
    uint8_t double_threadsize;
    uint8_t supports_double_threadsize;
    uint8_t merged_regs;
    uint8_t early_preamble;
    uint8_t round_robin;
    uint8_t linear_dispatch;
    uint8_t physical_spirv;
    uint8_t uses_root_table;
    uint8_t uses_ray_intersection;
    uint8_t uses_air_blob;
    uint8_t bindless_textures;
    uint8_t bindless_samplers;
    uint8_t bindless_images;
    uint8_t private_item_units;
    uint8_t private_per_wave;
    uint8_t partition_axis;
    uint32_t unused_bindings;
    uint8_t roots[PIANO_DIRECT_BINDINGS];
    uint8_t term_count;
    struct Term {
        uint32_t value;
        uint8_t op, a, b, aux;
    } terms[PIANO_INTERVAL_TERMS];
    uint8_t isam_prefix_words[PIANO_DIRECT_BINDINGS];
    uint8_t drain_tile_exports;
    uint8_t writes_3d_image;
    uint8_t payload_digest[32];
    uint8_t header_digest[32];
};
#pragma pack(pop)

static_assert(sizeof(FileHeader) == 1341);
static_assert(offsetof(FileHeader, payload_digest) == 1277);
static_assert(offsetof(FileHeader, header_digest) == 1309);

// Everything the dispatch path reads from the shader must stay representable and
// inside the binary. These are the guarantees of the compiler in compiler.c.
inline bool metadata_is_valid(const FileHeader& header)
{
    if (!header.binary_bytes || header.binary_bytes > max_binary_bytes)
        return false;
    if (uint64_t(header.constant_data_offset) + header.constant_data_bytes > header.binary_bytes)
        return false;
    for (const uint32_t extent : header.local)
        if (!extent || extent > std::numeric_limits<uint16_t>::max())
            return false;
    if (!header.subgroup_size || std::popcount(header.subgroup_size) != 1)
        return false;
    if (header.term_count > PIANO_INTERVAL_TERMS)
        return false;
    for (uint8_t root : header.roots)
        if (root != UINT8_MAX && root > header.term_count)
            return false;
    for (unsigned i = 0; i < header.term_count; ++i) {
        const auto& t = header.terms[i];
        if (t.op > PIANO_CHECKED_WORD || t.a > i || t.b > i)
            return false;
    }
    if (header.partition_axis > 3)
        return false;
    if (header.unused_bindings & (~header.bindings | header.writes | header.blas_slots | header.tlas_slots))
        return false;
    if (header.bindings >> PIANO_DIRECT_BINDINGS)
        return false;
    if ((header.isam_bindings & (~header.bindings | header.writes)) ||
        (header.isam_byte_bindings & ~header.isam_bindings) ||
        header.storage_dwords > std::tuple_size_v<detail::ArgumentTable> ||
        header.root_dwords > sizeof(detail::RootTable) / sizeof(uint32_t))
        return false;
    for (unsigned i = 0; i < PIANO_DIRECT_BINDINGS; ++i)
        if (header.isam_prefix_words[i] && !(header.isam_bindings & (1u << i)))
            return false;
    if (header.driver_dwords > 16)
        return false;
    if ((header.private_item_units && !std::has_single_bit(header.private_item_units)) ||
        header.private_per_wave > 1 || (header.private_per_wave && !header.private_item_units))
        return false;
    // The engine indexes the AIR data block with region_offset / 4 without
    // checking it again. The compiler rejects any other offset than this.
    if (header.region_offset != UINT32_MAX &&
        (header.region_offset % 4 || header.region_offset > PIANO_DIRECT_AIR_PUSH_BYTES - 32))
        return false;
    for (const uint8_t flag : {header.double_threadsize, header.supports_double_threadsize,
                               header.merged_regs, header.early_preamble, header.round_robin,
                               header.linear_dispatch, header.writes_3d_image,
                               header.physical_spirv, header.uses_root_table,
                               header.uses_ray_intersection, header.uses_air_blob,
                               header.bindless_textures, header.bindless_samplers, header.bindless_images})
        if (flag > 1)
            return false;
    return true;
}

inline FileHeader encode(const piano_direct_shader& shader, std::span<const uint8_t, 32> key)
{
    FileHeader header{};
    std::memcpy(header.magic, magic.data(), magic.size());
    header.header_bytes = sizeof(FileHeader);
    header.format_version = format_version;
    std::memcpy(header.key, key.data(), key.size());
    header.binary_bytes = shader.binary_bytes;
    header.instruction_units = shader.instruction_units;
    header.instruction_cache_units = shader.instruction_cache_units;
    header.subgroup_size = shader.subgroup_size;
    for (size_t axis = 0; axis < 3; ++axis)
        header.local[axis] = shader.local[axis];
    header.bindings = shader.bindings;
    header.writes = shader.writes;
    header.isam_bindings = shader.isam_bindings;
    header.isam_byte_bindings = shader.isam_byte_bindings;
    std::memcpy(header.isam_prefix_words, shader.isam_prefix_words, sizeof(header.isam_prefix_words));
    header.storage_dwords = shader.storage_dwords;
    header.root_dwords = shader.root_dwords;
    header.constlen = shader.constlen;
    header.constant_data_offset = shader.constant_data_offset;
    header.constant_data_bytes = shader.constant_data_bytes;
    header.argument_dwords = shader.argument_dwords;
    header.air_data_dwords = shader.air_data_dwords;
    header.region_offset = shader.region_offset;
    header.constant_ubo = shader.constant_ubo;
    header.driver_ubo = shader.driver_ubo;
    header.driver_dwords = shader.driver_dwords;
    header.shared_bytes = shader.shared_bytes;
    header.branchstack = shader.branchstack;
    header.full_regs = shader.full_regs;
    header.half_regs = shader.half_regs;
    header.workgroup_id = shader.workgroup_id;
    header.local_id = shader.local_id;
    header.blas_slots = shader.blas_slots;
    header.tlas_slots = shader.tlas_slots;
    header.double_threadsize = shader.double_threadsize;
    header.supports_double_threadsize = shader.supports_double_threadsize;
    header.merged_regs = shader.merged_regs;
    header.early_preamble = shader.early_preamble;
    header.round_robin = shader.round_robin;
    header.linear_dispatch = shader.linear_dispatch;
    header.writes_3d_image = shader.writes_3d_image;
    header.physical_spirv = shader.physical_spirv;
    header.uses_root_table = shader.uses_root_table;
    header.uses_ray_intersection = shader.uses_ray_intersection;
    header.uses_air_blob = shader.uses_air_blob;
    header.bindless_textures = shader.bindless_textures;
    header.bindless_samplers = shader.bindless_samplers;
    header.bindless_images = shader.bindless_images;
    header.private_item_units = shader.private_item_units;
    header.private_per_wave = shader.private_per_wave;
    header.partition_axis = shader.partition_axis;
    header.drain_tile_exports = shader.drain_tile_exports;
    header.unused_bindings = shader.unused_bindings;
    const auto& intervals = shader.intervals;
    std::memcpy(header.roots, intervals.root, sizeof(header.roots));
    header.term_count = intervals.count;
    for (unsigned i = 0; i < PIANO_INTERVAL_TERMS; ++i) {
        const auto& t = intervals.terms[i];
        header.terms[i] = {t.value, t.op, t.a, t.b, t.aux};
    }
    return header;
}

inline piano_direct_shader decode(const FileHeader& header)
{
    piano_direct_shader shader{}; /* binary stays null until the caller attaches the payload */
    shader.binary_bytes = header.binary_bytes;
    shader.instruction_units = header.instruction_units;
    shader.instruction_cache_units = header.instruction_cache_units;
    shader.subgroup_size = header.subgroup_size;
    for (size_t axis = 0; axis < 3; ++axis)
        shader.local[axis] = uint16_t(header.local[axis]);
    shader.bindings = header.bindings;
    shader.writes = header.writes;
    shader.isam_bindings = header.isam_bindings;
    shader.isam_byte_bindings = header.isam_byte_bindings;
    std::memcpy(shader.isam_prefix_words, header.isam_prefix_words, sizeof(shader.isam_prefix_words));
    shader.storage_dwords = header.storage_dwords;
    shader.root_dwords = header.root_dwords;
    shader.constlen = header.constlen;
    shader.constant_data_offset = header.constant_data_offset;
    shader.constant_data_bytes = header.constant_data_bytes;
    shader.argument_dwords = header.argument_dwords;
    shader.air_data_dwords = header.air_data_dwords;
    shader.region_offset = header.region_offset;
    shader.constant_ubo = header.constant_ubo;
    shader.driver_ubo = header.driver_ubo;
    shader.driver_dwords = header.driver_dwords;
    shader.shared_bytes = header.shared_bytes;
    shader.branchstack = header.branchstack;
    shader.full_regs = header.full_regs;
    shader.half_regs = header.half_regs;
    shader.workgroup_id = header.workgroup_id;
    shader.local_id = header.local_id;
    shader.blas_slots = header.blas_slots;
    shader.tlas_slots = header.tlas_slots;
    shader.double_threadsize = header.double_threadsize;
    shader.supports_double_threadsize = header.supports_double_threadsize;
    shader.merged_regs = header.merged_regs;
    shader.early_preamble = header.early_preamble;
    shader.round_robin = header.round_robin;
    shader.linear_dispatch = header.linear_dispatch;
    shader.writes_3d_image = header.writes_3d_image;
    shader.physical_spirv = header.physical_spirv;
    shader.uses_root_table = header.uses_root_table;
    shader.uses_ray_intersection = header.uses_ray_intersection;
    shader.uses_air_blob = header.uses_air_blob;
    shader.bindless_textures = header.bindless_textures;
    shader.bindless_samplers = header.bindless_samplers;
    shader.bindless_images = header.bindless_images;
    shader.private_item_units = header.private_item_units;
    shader.private_per_wave = header.private_per_wave;
    shader.partition_axis = header.partition_axis;
    shader.drain_tile_exports = header.drain_tile_exports;
    shader.unused_bindings = header.unused_bindings;
    auto& intervals = shader.intervals;
    std::memcpy(intervals.root, header.roots, sizeof(header.roots));
    intervals.count = header.term_count;
    for (unsigned i = 0; i < PIANO_INTERVAL_TERMS; ++i) {
        const auto& t = header.terms[i];
        intervals.terms[i] = {t.value, t.op, t.a, t.b, t.aux};
    }
    return shader;
}

// Fills both digests. payload must hold exactly header.binary_bytes bytes.
inline void seal(FileHeader& header, std::span<const std::byte> payload)
{
    const Digest payload_digest = sha256(payload);
    std::memcpy(header.payload_digest, payload_digest.data(), payload_digest.size());
    // The header digest covers the payload digest, which is already in place.
    const Digest header_digest = sha256(&header, offsetof(FileHeader, header_digest));
    std::memcpy(header.header_digest, header_digest.data(), header_digest.size());
}

} // namespace piano::a830::direct_cache_format
