/* SPDX-License-Identifier: MIT */
#pragma once

// On-disk and in-memory LRU cache for compiled ir3 compute shaders
// (struct piano_direct_shader). Entries are keyed by SHA-256 over the complete
// compile input, written atomically and verified by two digests before a load
// returns them. A damaged or stale entry is a miss: load() returns null and
// removes it. Bad data and a failing filesystem never throw; only memory
// exhaustion can. The digests show that an entry is intact, not who wrote it:
// the cache directory has to be as trusted as the compiler.
//
// Calls may come from any thread. They serialize on one mutex, and a memory
// hit does no I/O.

#include "../compiler.h"

#include <CommonCrypto/CommonDigest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace piano::a830 {

namespace detail {
struct DirectShaderCacheState;

// The directory a process uses for its cache: <configured> when this process can
// use it, otherwise the first per-user fallback directory that it can use, and
// empty when none is, which leaves the cache in memory only. A fallback tree is
// private like the configured one: created with mode 0700, owned by the caller,
// and never below a group- or other-writable directory.
std::filesystem::path usable_cache_directory(const std::filesystem::path& configured, bool render);
} // namespace detail

enum class DirectSourceKind : uint32_t { logical_spirv = 0, physical_air = 1 };

// Everything that selects one compiled variant: the arguments of the compiler
// entry points in compiler.h, field for field. Each field is hashed separately.
struct DirectShaderKeyInput {
    DirectSourceKind kind = DirectSourceKind::physical_air;
    uint32_t chip_id = 0;
    uint64_t uche_trap = 0;
    // Identifies the compiler build (Mesa and translator pins, cache format).
    // Change it whenever the compiler or its ABI changes. Required.
    std::string_view build_tag;
    // SPIR-V words, or AIR / .metallib bytes.
    std::span<const std::byte> source;
    std::string_view entry;
    // Threadgroup size that specializes an AIR entry. {0, 0, 0} for logical SPIR-V.
    std::array<uint32_t, 3> local_size{0, 0, 0};
    // Linked functions, constants and translation capabilities, length framed.
    piano_direct_compute_caps caps{};
    uint32_t max_threads = 0; // Optional pipeline descriptor constraint before local-size selection.
    std::span<const piano_direct_function_constant> constants;
    std::span<const piano_direct_linked_function> links;
    // The raytracing argument of piano_direct_translate_air.
    bool raytracing = false;
    // struct piano_direct_air_abi as the compiler sees it. The defaults suit
    // logical SPIR-V; set_air_abi copies a complete ABI.
    uint32_t allowed_isam = UINT32_MAX;
    bool pack_tile_payload = false;
    bool fold_tile_exports = false;
    uint32_t bindings = 0;
    uint32_t writes = 0;
    uint32_t root_offset = UINT32_MAX;
    uint32_t region_offset = UINT32_MAX;
    uint32_t threadgroup_mask = 0;
    uint32_t static_threadgroup_bytes = 0;
    uint32_t blob_binding = UINT32_MAX;
    // The AIR data blob length, which the compiler builds into the shader, and
    // the blob bytes when they are known at compile time.
    uint64_t blob_bytes = 0;
    std::span<const std::byte> blob;
    // Specialization constants in any order; IDs must be unique.
    std::span<const piano_direct_spec> specs;
    std::span<const piano_direct_descriptor> descriptors;
    std::span<const piano_direct_push_word> push_words;
    std::span<const piano_direct_rt_slot> rt_slots;
    std::array<uint32_t, PIANO_DIRECT_BINDINGS> storage_bindings{};
};

struct DirectShaderKey {
    std::array<uint8_t, 32> bytes{};
    bool operator==(const DirectShaderKey&) const = default;
};

// Archive lookups use the same keys as compilation. With a matcher, an
// unlisted key or a missing artifact fails before compilation.
struct DirectShaderArchiveAccess {
    std::function<bool(const DirectShaderKey&)> contains;
    DirectShaderKey* recorded = nullptr;
};

// The SHA-256 state after the fixed key prefix (domain text, format version,
// kind, chip, trap and build tag) and the source bytes of one key stream,
// plus the identity of what was hashed. An object that owns immutable AIR
// bytes stores one serialized seed per key site, computed once, and hands it
// back for every key of that site. make_direct_shader_key continues from a
// copy of the stored state when the input's identity fields and source
// (pointer and length) match it, and hashes the full prefix otherwise; the
// resulting key is byte-identical either way. The state lives and dies with
// the owning object.
struct DirectShaderKeySeed {
    DirectSourceKind kind = DirectSourceKind::physical_air;
    uint32_t chip_id = 0;
    uint64_t uche_trap = 0;
    std::string build_tag;
    const std::byte* source = nullptr;
    size_t source_length = 0;
    CC_SHA256_CTX context{};
};

// The serialized seed length for a build tag. compute_direct_shader_key_seed
// writes exactly this many bytes.
size_t direct_shader_key_seed_size(size_t build_tag_length);

// Hashes the fixed prefix and the source once and serializes the resulting
// state into out, at most out_capacity bytes; *written receives the length.
// False when out is null or too small, leaving *written = 0.
bool compute_direct_shader_key_seed(std::string_view build_tag, DirectSourceKind kind,
                                    uint32_t chip_id, uint64_t uche_trap,
                                    std::span<const std::byte> source,
                                    unsigned char* out, size_t out_capacity, size_t* written);

// Parses what compute_direct_shader_key_seed serialized. A malformed or
// truncated buffer is nullopt; the identity fields are checked by
// make_direct_shader_key against the key input.
std::optional<DirectShaderKeySeed> parse_direct_shader_key_seed(std::span<const unsigned char> bytes);

// The SHA-256 of one library's bytes, read in place. An object that keeps a
// parsed library already holds this value (piano_nam_air_library_hash).
std::array<uint8_t, 32> direct_library_hash(std::span<const std::byte> bytes);

// Counters for the key path: make_direct_shader_key calls, and the bytes
// hashed for keys (the full prefix and source on a cold path, the stored
// prefix once on a warm one, plus the per-call tail; and the libraries
// direct_library_hash reads).
struct DirectShaderKeyStats {
    uint64_t calls = 0;
    uint64_t bytes_hashed = 0;
};
DirectShaderKeyStats direct_shader_key_stats();

// nullopt for input the compiler refuses: duplicate specialization IDs or no build tag.
// With a seed whose identity matches the input, the stored prefix+source state
// replaces hashing those bytes; the key is unchanged.
std::optional<DirectShaderKey> make_direct_shader_key(const DirectShaderKeyInput& input,
                                                      const DirectShaderKeySeed* seed = nullptr);
// Copies every member of the compiler's AIR ABI into the key input.
void set_air_abi(DirectShaderKeyInput& input, const piano_direct_air_abi& abi);
// The 64 lowercase hex digits of a key, also its file name without the suffix.
std::string to_string(const DirectShaderKey& key);

// One cached shader. meta().binary points into the cache's own copy of the ir3
// binary: read it, never free() or modify it. Not copyable, so the pointer
// always refers to the object's own bytes.
class DirectCachedShader {
public:
    // Copies bytes of ir3 code and points meta().binary at the copy.
    DirectCachedShader(const piano_direct_shader& meta, const std::byte* binary, size_t bytes);
    DirectCachedShader(const DirectCachedShader&) = delete;
    DirectCachedShader& operator=(const DirectCachedShader&) = delete;

    const piano_direct_shader& meta() const { return meta_; }
    std::span<const std::byte> binary() const { return std::span<const std::byte>(bytes_); }

private:
    piano_direct_shader meta_{};
    std::vector<std::byte> bytes_;
};

class DirectShaderCache {
public:
    struct Options {
        // Cache root. Empty disables the disk: memory only.
        std::filesystem::path directory;
        // Limits of the entries on disk. 0 leaves a limit unset.
        uint64_t max_disk_bytes = 256u << 20;
        uint64_t max_entries = 4096;
        // Limit of the shader binaries held in memory. 0 leaves it unset.
        uint64_t max_memory_bytes = 64u << 20;
        // Mesa debugging can substitute mutable code behind a fixed input key.
        bool bypass = false;
    };

    static Options user_options(bool render);

    struct Stats {
        uint64_t hits = 0;
        uint64_t misses = 0;
        // Shaders store() accepted, and the ones it refused as malformed.
        uint64_t stored = 0;
        uint64_t rejected = 0;
        // Entries removed because they failed verification.
        uint64_t corrupt = 0;
        // Entries on disk and the bytes they occupy.
        uint64_t entries = 0;
        uint64_t disk_bytes = 0;
        // Shaders held in memory and the bytes of their ir3 binaries.
        uint64_t memory_entries = 0;
        uint64_t memory_bytes = 0;
        uint64_t disk_queue_depth = 0, disk_queue_peak = 0, disk_queue_dropped = 0;
    };

    // Layout below the root: <first two key digits>/<key>.ir3cache.
    DirectShaderCache();
    explicit DirectShaderCache(Options options);
    ~DirectShaderCache();

    // Returns the cached shader for the key, or null on a miss.
    std::shared_ptr<const DirectCachedShader> load(const DirectShaderKey& key);
    // Retains the output in memory and queues best-effort disk publication.
    // Returns false when bypassed or when the shader is malformed.
    bool store(const DirectShaderKey& key, const piano_direct_shader& shader);
    // Wait for queued writes. Compilation and lookup never call this.
    void flush();
    uint64_t disk_queue_depth() const noexcept;

    // false while entries are not written: no directory was configured, or the
    // directory could not be created or written. Reads then still use memory
    // and any disk entries that are readable.
    bool persistent() const;
    Stats stats() const;

private:
    std::unique_ptr<detail::DirectShaderCacheState> state_;
};

} // namespace piano::a830
