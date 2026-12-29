/* SPDX-License-Identifier: MIT */
#include "DirectShaderCache.hpp"
#include "DirectShaderCacheFormat.hpp"

#include <CommonCrypto/CommonDigest.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <list>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

namespace piano::a830 {

namespace detail {

struct DirectShaderCacheState {
    struct Entry {
        DirectShaderKey key;
        std::shared_ptr<const DirectCachedShader> shader;
    };

    struct KeyHash {
        size_t operator()(const DirectShaderKey& key) const
        {
            uint64_t prefix = 0;
            std::memcpy(&prefix, key.bytes.data(), sizeof(prefix));
            return std::hash<uint64_t>{}(prefix);
        }
    };

    DirectShaderCache::Options options;
    std::mutex mutex;
    std::list<Entry> lru; // most recently used first
    std::unordered_map<DirectShaderKey, std::list<Entry>::iterator, KeyHash> index;
    uint64_t memory_bytes = 0;
    DirectShaderCache::Stats stats;
};

} // namespace detail

namespace {

namespace format = direct_cache_format;
using format::FileHeader;
using State = detail::DirectShaderCacheState;

// Counters for the key path, read by direct_shader_key_stats(). Every key
// stream update feeds them, so seed creation and per-call tails both count.
std::atomic<uint64_t> shader_key_calls{0};
std::atomic<uint64_t> shader_key_bytes_hashed{0};

// Streams the key material straight into a SHA-256 context. The buffered build
// appended every field to one std::vector<std::byte> and hashed it in a single
// digest; with a whole library container as input.source that forced an
// allocation the size of the container plus a full copy of it, which crashed
// iconservicesagent on the pad. Feeding each piece into CC_SHA256_Update in
// bounded chunks hashes the same byte sequence - same field order, same length
// prefixes - without ever materialising it.
struct key_stream {
    CC_SHA256_CTX context;

    void update(std::span<const std::byte> data)
    {
        shader_key_bytes_hashed.fetch_add(data.size(), std::memory_order_relaxed);
        // CommonCrypto counts bytes in 32-bit units.
        const auto* next = reinterpret_cast<const uint8_t*>(data.data());
        size_t bytes = data.size();
        while (bytes) {
            const size_t chunk = std::min(bytes, size_t{1} << 20);
            CC_SHA256_Update(&context, next, static_cast<CC_LONG>(chunk));
            next += chunk;
            bytes -= chunk;
        }
    }

    void put_u32(uint32_t value)
    {
        std::byte word[4];
        for (unsigned shift = 0; shift < 32; shift += 8)
            word[shift / 8] = std::byte(value >> shift);
        update(std::as_bytes(std::span{word}));
    }

    void put_u64(uint64_t value)
    {
        put_u32(uint32_t(value));
        put_u32(uint32_t(value >> 32));
    }

    // Every variable-length field is length-prefixed, so no two inputs share bytes.
    void put_bytes(std::span<const std::byte> data)
    {
        put_u32(uint32_t(data.size()));
        put_u32(uint32_t(uint64_t(data.size()) >> 32));
        update(data);
    }

    void put_text(std::string_view text)
    {
        put_bytes(std::as_bytes(std::span{text}));
    }

    // The members of the compiler's ABI structs, one word each. The layout checks
    // in DirectShaderCacheFormat.hpp keep these lists complete.
    void put_spec(const piano_direct_spec& spec)
    {
        put_u32(spec.id);
        put_u32(spec.value);
        put_u32(spec.kind);
        put_u32(spec.index);
        put_u32(spec.mask);
    }

    void put_descriptor(const piano_direct_descriptor& descriptor)
    {
        put_u32(descriptor.binding);
        put_u32(descriptor.heap_index);
        put_u32(descriptor.flags);
        put_u32(descriptor.texture_slot);
        put_u32(descriptor.sample_type);
        put_u32(descriptor.sampler_slot);
        put_u32(descriptor.sampler_state);
        put_u32(descriptor.min_lod_bits);
        put_u32(descriptor.max_lod_bits);
        put_u32(descriptor.storage_levels);
    }

    void put_push_word(const piano_direct_push_word& word)
    {
        put_u32(word.offset);
        put_u32(word.kind);
        put_u32(word.index);
        put_u32(word.mask);
    }

    void put_rt_slot(const piano_direct_rt_slot& slot)
    {
        put_u32(slot.set);
        put_u32(slot.binding);
        put_u32(slot.slot);
        put_u32(slot.kind);
    }
};

// The fixed fields before the source bytes: identical for every key of one
// site, so a stored seed can carry their hashed state. One definition serves
// both the full key path and seed creation; they must not drift apart.
void put_key_prefix(key_stream& out, DirectSourceKind kind, uint32_t chip_id, uint64_t uche_trap,
                    std::string_view build_tag)
{
    out.put_text("piano-a830-ir3-cache-key");
    out.put_u32(format::format_version);
    out.put_u32(uint32_t(kind));
    out.put_u32(chip_id);
    out.put_u32(uint32_t(uche_trap));
    out.put_u32(uint32_t(uche_trap >> 32));
    out.put_text(build_tag);
}

void prune_memory(State& state)
{
    while (state.options.max_memory_bytes && state.memory_bytes > state.options.max_memory_bytes &&
           state.lru.size() > 1) {
        state.memory_bytes -= state.lru.back().shader->binary().size();
        state.index.erase(state.lru.back().key);
        state.lru.pop_back();
    }
}

} // namespace

DirectShaderCache::Options DirectShaderCache::user_options()
{
    Options options;
    // Mesa's own settings are in no key. These may replace the compiler's input or
    // output, change device features or optimizations, or require per-invocation diagnostics.
    for (const char* name : {"IR3_SHADER_OVERRIDE_PATH", "IR3_SHADER_DEBUG", "NIR_DEBUG",
                             "IR3_SHADER_BISECT_LO", "IR3_SHADER_BISECT_HI",
                             "NIR_SHADER_BISECT_LO", "NIR_SHADER_BISECT_HI",
                             "FD_DEV_FEATURES", "GCM", "MESA_SPIRV_FORCE_UNSTRUCTURED",
                             "MESA_SPIRV_READ_PATH", "MESA_SPIRV_DUMP_PATH", "MESA_SPIRV_DEBUG"}) {
        if (const char* value = std::getenv(name); value && *value) {
            options.bypass = true;
            return options;
        }
    }
    return options;
}

std::optional<DirectShaderKey> make_direct_shader_key(const DirectShaderKeyInput& input,
                                                      const DirectShaderKeySeed* seed)
{
    shader_key_calls.fetch_add(1, std::memory_order_relaxed);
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

    key_stream out;
    // A stored seed replaces hashing the fixed prefix and the source only when
    // every identity field and the source bytes it describes match the input.
    const bool reuse = seed && seed->kind == input.kind && seed->chip_id == input.chip_id &&
                       seed->uche_trap == input.uche_trap && seed->build_tag == input.build_tag &&
                       seed->source == input.source.data() && seed->source_length == input.source.size();
    if (reuse) {
        std::memcpy(&out.context, &seed->context, sizeof(out.context));
    } else {
        CC_SHA256_Init(&out.context);
        put_key_prefix(out, input.kind, input.chip_id, input.uche_trap, input.build_tag);
        out.put_bytes(input.source);
    }
    out.put_text(input.entry);
    for (const uint32_t extent : input.local_size)
        out.put_u32(extent);
    out.put_u32(input.raytracing ? 1 : 0);
    out.put_u32(input.caps.shared_bytes);
    out.put_u32(input.caps.native_subgroup_size);
    out.put_u32(input.caps.max_subgroups);
    out.put_u32(input.max_threads);
    const auto constants = [&](std::span<const piano_direct_function_constant> values) {
        out.put_u64(values.size());
        for (const auto& value : values) {
            out.put_u32(value.index);
            out.put_u32(value.metal_data_type);
            out.put_bytes(std::as_bytes(std::span(value.bytes, value.length)));
            out.put_text(value.name ? std::string_view(value.name, value.name_length) : std::string_view{});
        }
    };
    constants(input.constants);
    out.put_u64(input.links.size());
    for (const auto& link : input.links) {
        out.put_bytes(std::as_bytes(std::span(link.input, link.bytes)));
        out.put_text(link.entry ? link.entry : "");
        out.put_text(link.specialized_name ? link.specialized_name : "");
        out.put_u32(link.visibility);
        constants({link.constants, link.constant_count});
    }
    out.put_u32(input.allowed_isam);
    out.put_u32(input.pack_tile_payload ? 1 : 0);
    out.put_u32(input.fold_tile_exports ? 1 : 0);
    out.put_u32(input.bindings);
    out.put_u32(input.writes);
    out.put_u32(input.root_offset);
    out.put_u32(input.region_offset);
    out.put_u32(input.threadgroup_mask);
    out.put_u32(input.static_threadgroup_bytes);
    out.put_u32(input.blob_binding);
    out.put_u64(input.blob_bytes);
    out.put_bytes(input.blob);
    out.put_u64(specs.size());
    for (const piano_direct_spec& spec : specs)
        out.put_spec(spec);
    out.put_u64(input.descriptors.size());
    for (const piano_direct_descriptor& descriptor : input.descriptors)
        out.put_descriptor(descriptor);
    out.put_u64(input.push_words.size());
    for (const piano_direct_push_word& word : input.push_words)
        out.put_push_word(word);
    out.put_u64(input.rt_slots.size());
    for (const piano_direct_rt_slot& slot : input.rt_slots)
        out.put_rt_slot(slot);
    for (const uint32_t binding : input.storage_bindings)
        out.put_u32(binding);

    DirectShaderKey key;
    format::Digest digest{};
    CC_SHA256_Final(digest.data(), &out.context);
    std::copy(digest.begin(), digest.end(), key.bytes.begin());
    return key;
}

std::array<uint8_t, 32> direct_library_hash(std::span<const std::byte> bytes)
{
    key_stream out;
    CC_SHA256_Init(&out.context);
    out.update(bytes);
    std::array<uint8_t, 32> digest;
    CC_SHA256_Final(digest.data(), &out.context);
    return digest;
}

DirectShaderKeyStats direct_shader_key_stats()
{
    return {shader_key_calls.load(std::memory_order_relaxed),
            shader_key_bytes_hashed.load(std::memory_order_relaxed)};
}

size_t direct_shader_key_seed_size(size_t build_tag_length)
{
    // kind, chip_id, uche_trap, tag length, tag, source pointer, source length, context.
    return 4 + 4 + 8 + 4 + build_tag_length + 8 + 8 + sizeof(CC_SHA256_CTX);
}

bool compute_direct_shader_key_seed(std::string_view build_tag, DirectSourceKind kind,
                                    uint32_t chip_id, uint64_t uche_trap,
                                    std::span<const std::byte> source,
                                    unsigned char* out, size_t out_capacity, size_t* written)
{
    if (!out || !written)
        return false;
    const size_t total = direct_shader_key_seed_size(build_tag.length());
    if (out_capacity < total) {
        *written = 0;
        return false;
    }
    key_stream stream;
    CC_SHA256_Init(&stream.context);
    put_key_prefix(stream, kind, chip_id, uche_trap, build_tag);
    stream.put_bytes(source);

    unsigned char* next = out;
    auto put = [&next](const void* data, size_t bytes) { std::memcpy(next, data, bytes); next += bytes; };
    auto put_le = [&put](uint64_t value, unsigned bytes) {
        unsigned char word[8]{};
        for (unsigned i = 0; i < bytes; ++i)
            word[i] = static_cast<unsigned char>(value >> (8 * i));
        put(word, bytes);
    };
    put_le(uint64_t(uint32_t(kind)), 4);
    put_le(chip_id, 4);
    put_le(uche_trap, 8);
    put_le(build_tag.length(), 4);
    put(build_tag.data(), build_tag.length());
    put_le(uint64_t(reinterpret_cast<uintptr_t>(source.data())), 8);
    put_le(uint64_t(source.size()), 8);
    put(&stream.context, sizeof(stream.context));
    *written = total;
    return true;
}

std::optional<DirectShaderKeySeed> parse_direct_shader_key_seed(std::span<const unsigned char> bytes)
{
    struct reader {
        std::span<const unsigned char> bytes;
        size_t pos = 0;

        std::optional<uint64_t> take(unsigned width)
        {
            if (pos + width > bytes.size())
                return std::nullopt;
            uint64_t value = 0;
            for (unsigned i = 0; i < width; ++i)
                value |= uint64_t(bytes[pos + i]) << (8 * i);
            pos += width;
            return value;
        }
    } in{bytes};

    const auto kind = in.take(4);
    const auto chip = in.take(4);
    const auto trap = in.take(8);
    const auto tag_length = in.take(4);
    if (!kind || !chip || !trap || !tag_length || in.pos + *tag_length > bytes.size())
        return std::nullopt;
    const std::string_view tag(reinterpret_cast<const char*>(bytes.data() + in.pos), *tag_length);
    in.pos += *tag_length;
    const auto source_address = in.take(8);
    const auto source_length = in.take(8);
    if (!source_address || !source_length || bytes.size() - in.pos != sizeof(CC_SHA256_CTX))
        return std::nullopt;

    DirectShaderKeySeed seed;
    seed.kind = DirectSourceKind(uint32_t(*kind));
    seed.chip_id = uint32_t(*chip);
    seed.uche_trap = *trap;
    seed.build_tag.assign(tag.begin(), tag.end());
    seed.source = reinterpret_cast<const std::byte*>(uintptr_t(*source_address));
    seed.source_length = *source_length;
    std::memcpy(&seed.context, bytes.data() + in.pos, sizeof(seed.context));
    return seed;
}

void set_air_abi(DirectShaderKeyInput& input, const piano_direct_air_abi& abi)
{
    // A missing array has no elements, whatever its count says.
    const auto array = [](const auto* items, size_t count) { return std::span(items, items ? count : 0); };
    input.bindings = abi.bindings;
    input.writes = abi.writes;
    input.root_offset = abi.root_offset;
    input.region_offset = abi.region_offset;
    input.threadgroup_mask = abi.threadgroup_mask;
    input.static_threadgroup_bytes = abi.static_threadgroup_bytes;
    input.blob_binding = abi.blob_binding;
    input.blob_bytes = abi.blob_bytes;
    input.blob = std::as_bytes(array(abi.blob, abi.blob_bytes));
    input.specs = array(abi.specs, abi.spec_count);
    input.descriptors = array(abi.descriptors, abi.descriptor_count);
    input.push_words = array(abi.push_words, abi.push_word_count);
    input.rt_slots = array(abi.rt_slots, abi.rt_count);
    std::ranges::copy(abi.storage_bindings, input.storage_bindings.begin());
}

std::string to_string(const DirectShaderKey& key)
{
    static constexpr char digits[] = "0123456789abcdef";
    std::string hex(key.bytes.size() * 2, '0');
    for (size_t i = 0; i < key.bytes.size(); ++i) {
        hex[2 * i] = digits[key.bytes[i] >> 4];
        hex[2 * i + 1] = digits[key.bytes[i] & 15];
    }
    return hex;
}

DirectCachedShader::DirectCachedShader(const piano_direct_shader& meta, const std::byte* binary, size_t bytes)
    : meta_(meta), bytes_(binary, binary + bytes)
{
    meta_.binary = bytes_.data();
}

DirectShaderCache::DirectShaderCache() : DirectShaderCache(Options{}) {}

DirectShaderCache::DirectShaderCache(Options options) : state_(std::make_unique<State>(std::move(options))) {}

DirectShaderCache::~DirectShaderCache() = default;

DirectShaderCache::Stats DirectShaderCache::stats() const
{
    std::lock_guard lock(state_->mutex);
    Stats stats = state_->stats;
    stats.memory_entries = state_->lru.size();
    stats.memory_bytes = state_->memory_bytes;
    return stats;
}

std::shared_ptr<const DirectCachedShader> DirectShaderCache::load(const DirectShaderKey& key)
{
    State& state = *state_;
    std::lock_guard lock(state.mutex);
    const auto found = state.index.find(key);
    if (found == state.index.end()) {
        ++state.stats.misses;
        return nullptr;
    }
    state.lru.splice(state.lru.begin(), state.lru, found->second);
    ++state.stats.hits;
    return found->second->shader;
}

bool DirectShaderCache::store(const DirectShaderKey& key, const piano_direct_shader& shader)
{
    State& state = *state_;
    if (state.options.bypass)
        return false;
    const FileHeader header = format::encode(shader, key.bytes);
    if (!shader.binary || !format::metadata_is_valid(header)) {
        std::lock_guard lock(state.mutex);
        ++state.stats.rejected;
        return false;
    }
    auto copy = std::make_shared<DirectCachedShader>(
        shader, static_cast<const std::byte*>(shader.binary), shader.binary_bytes);

    std::lock_guard lock(state.mutex);
    if (const auto found = state.index.find(key); found != state.index.end()) {
        state.lru.splice(state.lru.begin(), state.lru, found->second);
        return true;
    }
    state.memory_bytes += copy->binary().size();
    state.lru.push_front({key, std::move(copy)});
    state.index.emplace(key, state.lru.begin());
    ++state.stats.stored;
    prune_memory(state);
    return true;
}

std::vector<std::byte> pack_shader(const DirectShaderKey& key, const DirectCachedShader& shader)
{
    FileHeader header = format::encode(shader.meta(), key.bytes);
    format::seal(header, shader.binary());
    const auto head = std::as_bytes(std::span(&header, 1));
    std::vector<std::byte> bytes(head.begin(), head.end());
    bytes.insert(bytes.end(), shader.binary().begin(), shader.binary().end());
    return bytes;
}

// Accepts an entry only when its two digests and its metadata agree.
std::shared_ptr<const DirectCachedShader> unpack_shader(std::span<const std::byte>& file, DirectShaderKey& key)
{
    FileHeader header;
    if (file.size() < sizeof(header))
        return nullptr;
    std::memcpy(&header, file.data(), sizeof(header));
    if (std::memcmp(header.magic, format::magic.data(), format::magic.size()) ||
        header.header_bytes != sizeof(FileHeader) || header.format_version != format::format_version ||
        !format::metadata_is_valid(header) || header.binary_bytes > file.size() - sizeof(header))
        return nullptr;
    const auto payload = file.subspan(sizeof(header), header.binary_bytes);
    const format::Digest payload_digest = format::sha256(payload);
    const format::Digest header_digest = format::sha256(file.first(offsetof(FileHeader, header_digest)));
    if (std::memcmp(payload_digest.data(), header.payload_digest, payload_digest.size()) ||
        std::memcmp(header_digest.data(), header.header_digest, header_digest.size()))
        return nullptr;
    std::memcpy(key.bytes.data(), header.key, key.bytes.size());
    file = file.subspan(sizeof(header) + payload.size());
    return std::make_shared<DirectCachedShader>(format::decode(header), payload.data(), payload.size());
}

} // namespace piano::a830
