/* SPDX-License-Identifier: MIT */
#include "DirectShaderCache.hpp"
#include "DirectShaderCacheFormat.hpp"

#include <CommonCrypto/CommonDigest.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <list>
#include <mutex>
#include <pthread.h>
#include <pwd.h>
#include <sys/stat.h>
#include <thread>
#include <tuple>
#include <unistd.h>
#include <unordered_map>
#include <utility>
#include <vector>

namespace piano::a830 {

namespace detail {

struct DirectShaderCacheState {
    // One row per known entry: on disk while file_bytes is set, in memory while
    // memory is set.
    struct Entry {
        DirectShaderKey key;
        uint64_t file_bytes = 0;
        // Modification time of a file that this process has not used yet.
        int64_t mtime_ns = 0;
        // Last use in this process, 0 until the first one.
        uint64_t touch = 0;
        std::shared_ptr<const DirectCachedShader> memory;
        std::shared_ptr<const DirectCachedShader> pending;
        std::list<Entry*>::iterator lru;
    };

    struct KeyHash {
        size_t operator()(const DirectShaderKey& key) const
        {
            uint64_t prefix = 0;
            std::memcpy(&prefix, key.bytes.data(), sizeof(prefix));
            return std::hash<uint64_t>{}(prefix);
        }
    };

    explicit DirectShaderCacheState(DirectShaderCache::Options&& value);

    DirectShaderCache::Options options;
    std::mutex mutex;
    // Serializes final rename, corrupt-file removal and disk eviction in this
    // instance. Reads, validation and the writer's fsync run outside both locks.
    std::mutex disk_mutations;
    std::unordered_map<DirectShaderKey, std::unique_ptr<Entry>, KeyHash> index;
    std::list<Entry*> lru; // memory-resident entries, most recently used first
    bool persistent = true;
    uint64_t disk_bytes = 0;
    uint64_t disk_entries = 0;
    uint64_t memory_bytes = 0;
    uint64_t clock = 0;
    std::condition_variable queue_changed;
    std::deque<DirectShaderKey> queue;
    std::atomic<uint64_t> queue_depth{0};
    uint64_t queue_bytes = 0; // Includes the active write.
    std::thread writer;
    bool stopping = false;
    DirectShaderCache::Stats stats;
};

} // namespace detail

namespace {

namespace format = direct_cache_format;
using format::FileHeader;
using State = detail::DirectShaderCacheState;
using Entry = State::Entry;

// A temporary file that a crashed writer left behind is removed once it is this old.
constexpr auto abandoned_temp_age = std::chrono::hours(1);

// The directory below a per-user cache root that holds every cache of this
// product: below the configured cache directory for user_options(), and below
// the user's own directories for the fallbacks.
constexpr const char cache_directory_name[] = "com.unixnu.piano.direct-a830";

bool owned_directory(const std::filesystem::path& path, bool create = false)
{
    if (create && ::mkdir(path.c_str(), 0700) && errno != EEXIST)
        return false;
    struct stat st {};
    return ::lstat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode) &&
           st.st_uid == ::geteuid() && !(st.st_mode & 0022);
}

// True when <root> is a directory that neither group nor other may write, or
// does not exist yet, in which case its creator makes it private. A root that
// is group- or other-writable is shared, so no tree below it is used.
bool private_root(const std::filesystem::path& root)
{
    struct stat st {};
    if (::lstat(root.c_str(), &st) != 0)
        return true;
    return S_ISDIR(st.st_mode) && !(st.st_mode & 0022);
}

// Creates the missing components of <path> with private permissions and returns
// <path> when this process owns it in the end; empty when a component cannot be
// made or the result is not private.
std::filesystem::path private_directory(std::filesystem::path path)
{
    // Strip trailing separators and "." so lstat cannot follow a final symlink.
    path = path.lexically_normal();
    while (!path.empty() && path != path.root_path() && !path.has_filename())
        path = path.parent_path();
    if (path.empty())
        return {};
    std::vector<std::filesystem::path> missing;
    struct stat st {};
    for (auto dir = path.parent_path(); !dir.empty() && dir != dir.root_path(); dir = dir.parent_path()) {
        if (::lstat(dir.c_str(), &st) == 0)
            break;
        if (errno != ENOENT)
            return {};
        missing.push_back(dir);
    }
    for (auto it = missing.rbegin(); it != missing.rend(); ++it)
        if (!owned_directory(*it, true))
            return {};
    if (!owned_directory(path, true))
        return {};
    return path;
}

// The per-user directories to fall back to when a process cannot use its
// configured cache directory, most preferred first. The user's Library/Caches
// outlives a reboot; the temporary directory is cleaned, so it comes second.
std::vector<std::filesystem::path> user_cache_fallbacks(bool render)
{
    const char* const kind = render ? "render" : "compute";
    std::filesystem::path home;
    if (const char* value = std::getenv("HOME"); value && *value)
        home = value;
    if (home.empty()) {
        if (const passwd* user = ::getpwuid(::geteuid()); user && user->pw_dir)
            home = user->pw_dir;
    }
    std::vector<std::filesystem::path> fallbacks;
    if (!home.empty() && private_root(home))
        fallbacks.push_back(home / "Library/Caches" / cache_directory_name / kind);
    if (const char* value = std::getenv("TMPDIR"); value && *value && private_root(value))
        fallbacks.push_back(std::filesystem::path(value) / cache_directory_name / kind);
    return fallbacks;
}

bool write_all(int fd, const void* data, size_t bytes)
{
    const auto* next = static_cast<const uint8_t*>(data);
    while (bytes) {
        const ssize_t written = ::write(fd, next, bytes);
        if (written < 0) {
            if (errno == EINTR)
                continue;
            return false;
        }
        if (!written)
            return false;
        next += written;
        bytes -= size_t(written);
    }
    return true;
}

int hex_digit(char digit)
{
    if (digit >= '0' && digit <= '9')
        return digit - '0';
    if (digit >= 'a' && digit <= 'f')
        return digit - 'a' + 10;
    return -1;
}

std::optional<DirectShaderKey> key_from_hex(std::string_view hex)
{
    if (hex.size() != 64)
        return std::nullopt;
    DirectShaderKey key;
    for (size_t i = 0; i < key.bytes.size(); ++i) {
        const int high = hex_digit(hex[2 * i]);
        const int low = hex_digit(hex[2 * i + 1]);
        if (high < 0 || low < 0)
            return std::nullopt;
        key.bytes[i] = uint8_t(high << 4 | low);
    }
    return key;
}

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

std::filesystem::path entry_path(const std::filesystem::path& root, const DirectShaderKey& key)
{
    const std::string hex = to_string(key);
    return root / std::string_view(hex).substr(0, 2) / (hex + std::string(format::entry_suffix));
}

constexpr uint64_t file_bytes_of(uint32_t binary_bytes)
{
    return sizeof(FileHeader) + uint64_t(binary_bytes);
}

Entry* find_entry(State& state, const DirectShaderKey& key)
{
    const auto it = state.index.find(key);
    return it == state.index.end() ? nullptr : it->second.get();
}

void touch(State& state, Entry& entry)
{
    entry.touch = ++state.clock;
    if (entry.memory)
        state.lru.splice(state.lru.begin(), state.lru, entry.lru);
}

// Releases a shader from memory. An entry that is not on disk leaves the index,
// which destroys entry: callers must not use it afterwards.
void forget_memory(State& state, Entry& entry)
{
    if (!entry.memory)
        return;
    state.memory_bytes -= entry.memory->binary().size();
    state.lru.erase(entry.lru);
    entry.memory.reset();
    if (!entry.file_bytes && !entry.pending)
        state.index.erase(entry.key);
}

void set_file_bytes(State& state, Entry& entry, uint64_t bytes)
{
    state.disk_entries += bool(bytes);
    state.disk_entries -= bool(entry.file_bytes);
    state.disk_bytes -= entry.file_bytes;
    state.disk_bytes += bytes;
    entry.file_bytes = bytes;
    entry.mtime_ns = 0;
}

Entry& ensure_entry(State& state, const DirectShaderKey& key)
{
    if (auto* entry = find_entry(state, key))
        return *entry;
    auto entry = std::make_unique<Entry>();
    entry->key = key;
    return *state.index.emplace(key, std::move(entry)).first->second;
}

void remember(State& state, Entry& entry, const std::shared_ptr<const DirectCachedShader>& shader)
{
    if (!entry.memory) {
        entry.lru = state.lru.insert(state.lru.begin(), &entry);
        state.memory_bytes += shader->binary().size();
        entry.memory = shader;
    }
    touch(state, entry);
}

enum class ReadResult { ok, missing, corrupt };

// Reads the whole entry, never more than the largest one, and reports the file
// it read in status. missing leaves an absent path or a foreign object alone;
// corrupt marks a regular file that can never parse.
ReadResult read_file(const std::filesystem::path& path, std::vector<std::byte>& out, struct stat& status)
{
    if (!owned_directory(path.parent_path()))
        return ReadResult::missing;
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0)
        return ReadResult::missing;
    ReadResult result = ReadResult::missing;
    if (::fstat(fd, &status) == 0 && S_ISREG(status.st_mode) && status.st_uid == ::geteuid() && !(status.st_mode & 0022)) {
        result = ReadResult::corrupt;
        if (status.st_size >= 0 && status.st_size <= off_t(file_bytes_of(format::max_binary_bytes))) {
            try {
                out.resize(size_t(status.st_size));
            } catch (...) {
                ::close(fd);
                throw;
            }
            size_t filled = 0;
            while (filled < out.size()) {
                const ssize_t count = ::read(fd, out.data() + filled, out.size() - filled);
                if (count < 0 && errno == EINTR)
                    continue;
                if (count <= 0)
                    break;
                filled += size_t(count);
            }
            result = filled == out.size() ? ReadResult::ok : ReadResult::corrupt;
        }
    }
    ::close(fd);
    return result;
}

// True when path no longer names the file whose status this is.
bool replaced(const std::filesystem::path& path, const struct stat& status)
{
    struct stat current {};
    return ::stat(path.c_str(), &current) != 0 || current.st_dev != status.st_dev ||
           current.st_ino != status.st_ino;
}

// Accepts an entry only when its two digests, its key and its metadata agree.
std::shared_ptr<const DirectCachedShader> parse_entry(std::span<const std::byte> file,
                                                      const DirectShaderKey& key)
{
    if (file.size() < sizeof(FileHeader))
        return nullptr;
    FileHeader header;
    std::memcpy(&header, file.data(), sizeof(header));
    if (std::memcmp(header.magic, format::magic.data(), format::magic.size()) ||
        header.header_bytes != sizeof(FileHeader) || header.format_version != format::format_version ||
        std::memcmp(header.key, key.bytes.data(), key.bytes.size()) || !format::metadata_is_valid(header) ||
        file.size() != file_bytes_of(header.binary_bytes))
        return nullptr;
    const std::span<const std::byte> payload = file.subspan(sizeof(FileHeader));
    const format::Digest payload_digest = format::sha256(payload);
    const format::Digest header_digest = format::sha256(file.first(offsetof(FileHeader, header_digest)));
    if (std::memcmp(payload_digest.data(), header.payload_digest, payload_digest.size()) ||
        std::memcmp(header_digest.data(), header.header_digest, header_digest.size()))
        return nullptr;
    return std::make_shared<DirectCachedShader>(format::decode(header), payload.data(), payload.size());
}

// Errors that will repeat for every later write switch the cache to read-only.
bool lasting_write_error(int error)
{
    return error == EACCES || error == EPERM || error == EROFS || error == ENOTDIR;
}

// Writes <shard>/tmp.XXXXXXXX, flushes it and renames it over the entry, so a
// reader finds the previous file, the complete new one or nothing. Returns 0 or errno.
int write_entry(State& state, const std::filesystem::path& path, const FileHeader& header,
                std::span<const std::byte> payload)
{
    if (!owned_directory(path.parent_path(), true))
        return EACCES;
    std::string temporary =
        (path.parent_path() / (std::string(format::temp_prefix) + "XXXXXXXX")).string();
    temporary.push_back('\0');
    const int fd = ::mkstemp(temporary.data());
    if (fd < 0)
        return errno;
    errno = 0;
    int failure = 0;
    if (!write_all(fd, &header, sizeof(header)) || !write_all(fd, payload.data(), payload.size()))
        failure = errno ? errno : EIO;
    else if (::fsync(fd) != 0)
        failure = errno;
    if (::close(fd) != 0 && !failure)
        failure = errno;
    if (!failure) {
        std::lock_guard lock(state.disk_mutations);
        if (::rename(temporary.data(), path.c_str()) != 0)
            failure = errno;
    }
    if (failure)
        ::unlink(temporary.data());
    return failure;
}

// The newest entry may exceed the configured budget on its own.
void prune_disk(State& state, const DirectShaderKey& keep)
{
    for (;;) {
        std::lock_guard disk_lock(state.disk_mutations);
        std::unique_lock lock(state.mutex);
        if ((!state.options.max_entries || state.disk_entries <= state.options.max_entries) &&
            (!state.options.max_disk_bytes || state.disk_bytes <= state.options.max_disk_bytes))
            return;
        Entry* victim = nullptr;
        for (const auto& row : state.index) {
            Entry& candidate = *row.second;
            if (!candidate.file_bytes || candidate.key == keep)
                continue;
            if (victim && std::pair(candidate.touch, candidate.mtime_ns) >=
                              std::pair(victim->touch, victim->mtime_ns))
                continue;
            victim = &candidate;
        }
        if (!victim)
            return;
        const auto path = entry_path(state.options.directory, victim->key);
        set_file_bytes(state, *victim, 0);
        if (victim->memory)
            forget_memory(state, *victim);
        else if (!victim->pending)
            state.index.erase(victim->key);
        lock.unlock();
        ::unlink(path.c_str());
    }
}

void prune_memory(State& state)
{
    while (state.options.max_memory_bytes && state.memory_bytes > state.options.max_memory_bytes) {
        if (state.lru.size() <= 1)
            break;
        forget_memory(state, *state.lru.back());
    }
}

constexpr uint64_t disk_queue_budget = 32u << 20;

uint64_t queue_charge(const DirectCachedShader& shader)
{
    return sizeof(shader) + shader.binary().size() + sizeof(DirectShaderKey);
}

void drain_writes(State& state)
{
#ifdef __APPLE__
    pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
#endif
    std::unique_lock lock(state.mutex);
    for (;;) {
        state.queue_changed.wait(lock, [&] { return state.stopping || !state.queue.empty(); });
        if (state.queue.empty())
            return;
        const auto key = state.queue.front();
        state.queue.pop_front();
        auto& entry = *find_entry(state, key); // pending pins its index row
        const auto shader = entry.pending;
        const bool indexed = entry.file_bytes != 0;
        const bool writable = state.persistent;
        lock.unlock();

        uint64_t file_bytes = 0;
        int failure = 0;
        bool replaced_missing = false;
        try {
            if (writable) {
                const auto path = entry_path(state.options.directory, key);
                if (indexed) {
                    std::vector<std::byte> file;
                    struct stat status {};
                    if (read_file(path, file, status) == ReadResult::ok && parse_entry(file, key))
                        file_bytes = file.size();
                }
                if (!file_bytes) {
                    replaced_missing = indexed;
                    auto header = format::encode(shader->meta(), key.bytes);
                    format::seal(header, shader->binary());
                    failure = write_entry(state, path, header, shader->binary());
                    if (!failure)
                        file_bytes = file_bytes_of(header.binary_bytes);
                }
            }
        } catch (...) {
            // Loss of an optional disk write must not terminate the process.
        }
        lock.lock();
        if (file_bytes)
            set_file_bytes(state, entry, file_bytes);
        else if (replaced_missing)
            set_file_bytes(state, entry, 0);
        if (replaced_missing && !entry.memory) {
            try {
                remember(state, entry, shader);
                prune_memory(state);
                ++state.stats.stored;
            } catch (...) {
                // The caller still owns its compiled result.
            }
        }
        if (lasting_write_error(failure))
            state.persistent = false;
        lock.unlock();
        try {
            if (file_bytes)
                prune_disk(state, key);
        } catch (...) {
            // A later successful write can retry pruning.
        }
        lock.lock();
        entry.pending.reset();
        if (!entry.memory && !entry.file_bytes)
            state.index.erase(key);
        state.queue_bytes -= queue_charge(*shader);
        state.queue_depth.fetch_sub(1, std::memory_order_relaxed);
        state.queue_changed.notify_all();
    }
}

int64_t nanoseconds(std::filesystem::file_time_type when)
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(when.time_since_epoch()).count();
}

// Indexes the entries that earlier runs left below the root and removes
// abandoned temporary files.
void scan(State& state)
{
    const std::filesystem::path root = state.options.directory;
    std::error_code error;
    std::filesystem::create_directories(root, error);
    if (error || ::access(root.c_str(), W_OK) != 0)
        state.persistent = false;
    const auto now = std::filesystem::file_time_type::clock::now();
    static constexpr char digits[] = "0123456789abcdef";
    for (unsigned shard = 0; shard < format::shards; ++shard) {
        const std::string name{digits[shard >> 4], digits[shard & 15]};
        if (!owned_directory(root / name))
            continue;
        std::error_code step;
        std::filesystem::directory_iterator it(root / name, step), end;
        for (; !step && it != end; it.increment(step)) {
            const std::string file = it->path().filename().string();
            std::error_code attribute;
            const auto modified = it->last_write_time(attribute);
            if (file.starts_with(format::temp_prefix)) {
                if (!attribute && now - modified > abandoned_temp_age)
                    std::filesystem::remove(it->path(), attribute);
                continue;
            }
            const bool named =
                file.size() == 64 + format::entry_suffix.size() && file.ends_with(format::entry_suffix) &&
                std::string_view(file).substr(0, 2) == name;
            const std::optional<DirectShaderKey> key =
                named ? key_from_hex(std::string_view(file).substr(0, 64)) : std::nullopt;
            const uint64_t bytes = it->file_size(attribute);
            if (!key || attribute || !it->is_regular_file(attribute) || attribute || state.index.count(*key))
                continue;
            auto entry = std::make_unique<Entry>();
            entry->key = *key;
            entry->file_bytes = bytes;
            entry->mtime_ns = nanoseconds(modified);
            state.disk_bytes += bytes;
            ++state.disk_entries;
            state.index.emplace(*key, std::move(entry));
        }
    }
}

} // namespace

namespace detail {

std::filesystem::path usable_cache_directory(const std::filesystem::path& configured, bool render)
{
    if (owned_directory(configured, true))
        return configured;
    for (const std::filesystem::path& candidate : user_cache_fallbacks(render)) {
        const std::filesystem::path made = private_directory(candidate);
        if (!made.empty() && ::access(made.c_str(), W_OK) == 0)
            return made;
    }
    return {};
}

} // namespace detail

DirectShaderCache::Options DirectShaderCache::user_options(bool render)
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
    const char* enabled = std::getenv("PIANO_DIRECT_SHADER_CACHE");
    if (enabled && std::string_view(enabled) == "0")
        return options;
    std::filesystem::path path;
    if (const char* override_path = std::getenv(render ? "PIANO_DIRECT_RENDER_CACHE_DIR"
                                                       : "PIANO_DIRECT_SHADER_CACHE_DIR")) {
        path = override_path;
    } else {
#ifdef _CS_DARWIN_USER_CACHE_DIR
        const auto size = ::confstr(_CS_DARWIN_USER_CACHE_DIR, nullptr, 0);
        std::vector<char> base(size);
        if (!size || ::confstr(_CS_DARWIN_USER_CACHE_DIR, base.data(), size) != size)
            return options;
        // A process that cannot use the configured directory - a daemon whose
        // cache folder belongs to another user - takes the first private
        // per-user tree it can write, instead of losing the cache to memory.
        const std::filesystem::path configured = std::filesystem::path(base.data()) / cache_directory_name;
        path = detail::usable_cache_directory(configured, render);
        if (path.empty())
            return options;
        // A fallback already names the render/compute tree; only the configured root needs it.
        if (path == configured)
            path /= render ? "render" : "compute";
#endif
    }
    path = private_directory(std::move(path));
    if (!path.empty())
        options.directory = std::move(path);
    return options;
}

detail::DirectShaderCacheState::DirectShaderCacheState(DirectShaderCache::Options&& value)
    : options(std::move(value))
{
    if (options.bypass || options.directory.empty())
        persistent = false;
    else
        scan(*this);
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

DirectShaderCache::~DirectShaderCache()
{
    auto& state = *state_;
    {
        std::lock_guard lock(state.mutex);
        state.stopping = true;
    }
    state.queue_changed.notify_all();
    if (state.writer.joinable())
        state.writer.join();
}

void DirectShaderCache::flush()
{
    auto& state = *state_;
    std::unique_lock lock(state.mutex);
    state.queue_changed.wait(lock, [&] { return !disk_queue_depth(); });
}

uint64_t DirectShaderCache::disk_queue_depth() const noexcept
{
    return state_->queue_depth.load(std::memory_order_relaxed);
}

bool DirectShaderCache::persistent() const
{
    std::lock_guard lock(state_->mutex);
    return state_->persistent;
}

DirectShaderCache::Stats DirectShaderCache::stats() const
{
    std::lock_guard lock(state_->mutex);
    Stats stats = state_->stats;
    stats.entries = state_->disk_entries;
    stats.disk_bytes = state_->disk_bytes;
    stats.memory_entries = state_->lru.size();
    stats.memory_bytes = state_->memory_bytes;
    stats.disk_queue_depth = disk_queue_depth();
    return stats;
}

std::shared_ptr<const DirectCachedShader> DirectShaderCache::load(const DirectShaderKey& key)
{
    State& state = *state_;
    const auto memory_hit = [&](Entry* entry) -> std::shared_ptr<const DirectCachedShader> {
        if (!entry || (!entry->memory && (entry->file_bytes || !entry->pending)))
            return {};
        touch(state, *entry);
        ++state.stats.hits;
        return entry->memory ? entry->memory : entry->pending;
    };
    {
        std::lock_guard lock(state.mutex);
        if (auto hit = memory_hit(find_entry(state, key)))
            return hit;
        if (state.options.bypass || state.options.directory.empty()) {
            ++state.stats.misses;
            return nullptr;
        }
    }
    // Read even on an index miss: another cache may have published this key.
    const std::filesystem::path path = entry_path(state.options.directory, key);
    std::vector<std::byte> file;
    struct stat status {};
    const ReadResult read = read_file(path, file, status);
    const auto shader = read == ReadResult::ok ? parse_entry(file, key) : nullptr;
    std::lock_guard disk_lock(state.disk_mutations);
    // Only delete the invalid file we read. A writer may have replaced it.
    const bool current = read != ReadResult::missing && !replaced(path, status);
    if (current && !shader)
        ::unlink(path.c_str());
    const bool absent = read == ReadResult::missing && ::lstat(path.c_str(), &status) != 0 && errno == ENOENT;
    std::lock_guard lock(state.mutex);
    auto* entry = find_entry(state, key);
    if (auto hit = memory_hit(entry))
        return hit;
    if (shader) {
        auto& kept = ensure_entry(state, key);
        remember(state, kept, shader);
        if (current)
            set_file_bytes(state, kept, file.size());
        prune_memory(state);
        ++state.stats.hits;
        return shader;
    }
    if (read != ReadResult::missing)
        ++state.stats.corrupt;
    if (entry && (current || absent)) {
        set_file_bytes(state, *entry, 0);
        if (auto hit = memory_hit(entry))
            return hit;
        state.index.erase(key);
    }
    ++state.stats.misses;
    return nullptr;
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
    const auto copy = std::make_shared<DirectCachedShader>(
        shader, static_cast<const std::byte*>(shader.binary), shader.binary_bytes);

    std::lock_guard lock(state.mutex);
    Entry& entry = ensure_entry(state, key);
    if (entry.memory || entry.pending) {
        touch(state, entry);
        return true;
    }
    // If an indexed file exists, let the writer check whether it wins. Until
    // then a load can still check disk. New keys are available immediately.
    if (!entry.file_bytes) {
        remember(state, entry, copy);
        prune_memory(state);
        ++state.stats.stored;
    } else {
        touch(state, entry);
    }
    if (state.persistent) {
        const auto bytes = queue_charge(*copy);
        if (bytes <= disk_queue_budget - state.queue_bytes) {
            try {
                if (!state.writer.joinable())
                    state.writer = std::thread([&state] { drain_writes(state); });
                state.queue.push_back(key);
                entry.pending = copy;
                state.queue_bytes += bytes;
                const auto depth = state.queue_depth.fetch_add(1, std::memory_order_relaxed) + 1;
                state.stats.disk_queue_peak = std::max(state.stats.disk_queue_peak, depth);
                state.queue_changed.notify_all();
            } catch (...) {
                ++state.stats.disk_queue_dropped;
            }
        } else {
            ++state.stats.disk_queue_dropped;
        }
    }
    return true;
}

} // namespace piano::a830
