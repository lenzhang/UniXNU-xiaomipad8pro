/* SPDX-License-Identifier: MIT */
// Front-end recorder (W-167): writes the Metal call stream a process makes into this plugin, in the PFR1 format of
// FrontendRecord.hpp, so the host can replay a tablet workload through the same front end and engine
// (FrontendReplayHost.mm, frontend-replay.sh). A diagnostic, never a behaviour switch: recording only observes.
//
// Trigger: the file piano-frontend-record.<program> (getprogname(), e.g. WindowServer, Maps) in /var/tmp or in the
// process's own temporary directory (TMPDIR, else confstr _CS_DARWIN_USER_TEMP_DIR: the place an app sandbox lets it
// see); both paths are logged at the first poll. Idle cost: one relaxed atomic load and one mach_absolute_time per
// command buffer; the trigger is stat'ed at most once a second from the command-buffer path (no thread, no timer).
// Optional contents: `seconds=N` (default 10, 1..120) and `max_mb=M` (default 32, 1..256). One capture per trigger
// mtime: touch the file again for another capture.
// Output: piano-frontend-record.<program>.<pid>.<n>.pfr next to the trigger, else in the other directory; the chosen
// path, the start and the end (lines, bytes, truncated) are logged (subsystem com.unixnu.piano.direct, category
// record). The capture ends after `seconds` or at `max_mb` (`eof ... truncated=1`). Command buffers that started
// before the end keep their lines until the end; later lines are dropped. The file is written at least every 250 ms
// while command buffers arrive and gets its `eof` line at process exit too. Host tests set PIANO_FRONTEND_RECORD_DIR
// to use that one directory instead.
//
// What is written: object shapes (lengths, storage options, texture type / format / size / mips / samples / usage,
// IOSurface backing yes or no, heap sizes, pipeline attachment formats), command buffer and encoder lifecycle, pass
// attachments with load / store actions, bindings by slot with offsets and byte lengths, draw / dispatch / blit
// arguments, fence and event operations, presents, commits (plain or commitAndWaitUntilSubmitted) with a microsecond
// time stamp. Never written: buffer or texture contents, setBytes payloads, labels, function names or any other app
// string, IOSurface / registry / GPU addresses. Objects are numbered in order of first sight.

#include <os/log.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>

#include "FrontendRecord.hpp"

static void directRecordDescribeRenderPipeline(id pipeline, char* out, size_t size);

namespace directrecord {

// Absolute time of the next trigger poll; kActive while a capture runs (every command buffer takes the slow path).
constexpr uint64_t kActive = 1;
[[clang::no_destroy]] static std::atomic<uint64_t> gGate{2};

class Recorder {
public:
    static Recorder& shared()
    {
        [[clang::no_destroy]] static Recorder recorder;
        return recorder;
    }

    // The command-buffer path: true when this command buffer is recorded (its `cb` line is written).
    bool attach(id commandBuffer, id queue)
    {
        std::lock_guard lock(mutex_);
        const uint64_t now = mach_absolute_time();
        if (active_ && (now >= end_ || bytes_ >= cap_))
            closeLocked(bytes_ >= cap_);
        else if (active_ && !buffer_.empty() && now - lastFlush_ >= flushInterval_)
            flushLocked(now);   // a process that crashes or stops submitting loses at most this interval
        if (!active_) {
            if (now < nextPoll_) {
                gGate.store(nextPoll_, std::memory_order_relaxed);
                return false;
            }
            pollLocked(now);
            if (!active_)
                return false;
        }
        const uint32_t q = refLocked(queue);
        const uint32_t cb = refLocked(commandBuffer);
        lineLocked("cb %u %u", cb, q);
        return true;
    }

    // Microseconds since the capture started (under the lock, inside with()).
    uint64_t microsUnlocked() const
    {
        return (mach_absolute_time() - start_) * timebase_.numer / timebase_.denom / 1000;
    }
    uint32_t encoderUnlocked() { return ++nextEncoder_; }

    // Writes under the lock with object references resolved first; `body` returns the line.
    template <class F>
    void with(F&& body)
    {
        std::lock_guard lock(mutex_);
        if (!active_)
            return;
        body(*this);
    }
    uint32_t refUnlocked(id object) { return refLocked(object); }
    // A command buffer or encoder of an earlier capture (still encoding when the next one started) writes nothing.
    bool currentUnlocked(id commandBuffer) const { return [ids_ objectForKey:commandBuffer] != nil; }
    bool currentEncoderUnlocked(uint32_t encoder) const { return encoder > firstEncoder_; }
    template <class... Args>
    void lineUnlocked(const char* format, Args... args) { lineLocked(format, args...); }

private:
    Recorder()
    {
        mach_timebase_info(&timebase_);
        flushInterval_ = uint64_t(250000000) * timebase_.denom / timebase_.numer;
        const char* program = getprogname();
        program_ = program && *program ? program : "unknown";
        for (auto& c : program_)
            if (!std::isalnum(static_cast<unsigned char>(c)) && c != '-' && c != '_' && c != '.')
                c = '_';
        // /var/tmp first; then the process's own temporary directory, the one place an app sandbox (Maps) lets it
        // stat a trigger and write a file.
        if (const char* dir = std::getenv("PIANO_FRONTEND_RECORD_DIR"); dir && *dir) {
            directories_.push_back(dir);
        } else {
            directories_.push_back("/var/tmp");
            char temp[PATH_MAX] = {};
            const char* env = std::getenv("TMPDIR");
            if (!(env && *env) && confstr(_CS_DARWIN_USER_TEMP_DIR, temp, sizeof(temp)) > 0)
                env = temp;
            std::string own = env && *env ? env : "";
            while (own.size() > 1 && own.back() == '/')
                own.pop_back();
            if (!own.empty() && own != "/var/tmp" && own != "/private/var/tmp")
                directories_.push_back(own);
        }
        log_ = os_log_create("com.unixnu.piano.direct", "record");
    }

    std::string triggerIn(const std::string& directory) const { return directory + "/piano-frontend-record." + program_; }

    void pollLocked(uint64_t now)
    {
        const uint64_t second = uint64_t(1000000000) * timebase_.denom / timebase_.numer;
        nextPoll_ = now + second;
        if (!announced_) {
            announced_ = true;
            os_log(log_, "frontend-record: trigger %{public}s%{public}s%{public}s", triggerIn(directories_[0]).c_str(),
                   directories_.size() > 1 ? " or " : "",
                   directories_.size() > 1 ? triggerIn(directories_[1]).c_str() : "");
        }
        struct stat st {};
        size_t found = 0;
        while (found < directories_.size() && stat(triggerIn(directories_[found]).c_str(), &st) != 0)
            ++found;
        if (found == directories_.size()) {
            armedMtime_ = 0;   // removing the trigger re-arms the same mtime
            gGate.store(nextPoll_, std::memory_order_relaxed);
            return;
        }
        const uint64_t mtime = uint64_t(st.st_mtimespec.tv_sec) * 1000000000ull + uint64_t(st.st_mtimespec.tv_nsec);
        if (mtime == armedMtime_) {
            gGate.store(nextPoll_, std::memory_order_relaxed);
            return;
        }
        armedMtime_ = mtime;
        unsigned seconds = piano::direct::record::kDefaultSeconds;
        uint64_t cap = piano::direct::record::kDefaultMaxBytes;
        if (FILE* file = std::fopen(triggerIn(directories_[found]).c_str(), "r")) {
            char text[256] = {};
            const size_t got = std::fread(text, 1, sizeof(text) - 1, file);
            std::fclose(file);
            text[got] = 0;
            if (const char* s = std::strstr(text, "seconds="))
                seconds = unsigned(std::clamp(std::atol(s + 8), 1L, 120L));
            if (const char* m = std::strstr(text, "max_mb="))
                cap = uint64_t(std::clamp(std::atol(m + 7), 1L, 256L)) << 20;
        }
        ++captures_;
        const std::string name = "/piano-frontend-record." + program_ + "." + std::to_string(getpid()) + "." +
                                 std::to_string(captures_) + ".pfr";
        // Next to the trigger, else in the other directory.
        for (size_t i = 0; fd_ < 0 && i < directories_.size(); ++i) {
            path_ = directories_[(found + i) % directories_.size()] + name;
            fd_ = open(path_.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        }
        if (fd_ < 0) {
            os_log_error(log_, "frontend-record: cannot open an output file (errno %d); no capture", errno);
            gGate.store(nextPoll_, std::memory_order_relaxed);
            return;
        }
        active_ = true;
        start_ = now;
        end_ = now + seconds * second;
        cap_ = cap;
        bytes_ = 0;
        lines_ = 0;
        firstEncoder_ = nextEncoder_;   // encoder numbers keep counting across captures
        nextObject_ = 0;
        ids_ = [NSMapTable mapTableWithKeyOptions:NSPointerFunctionsWeakMemory | NSPointerFunctionsObjectPointerPersonality
                                     valueOptions:NSPointerFunctionsStrongMemory];
        buffer_.clear();
        lastFlush_ = now;
        static std::once_flag exitHook;
        std::call_once(exitHook, [] { std::atexit([] { Recorder::shared().closeAtExit(); }); });
        lineLocked("pfr %d program=%s seconds=%u source=record", piano::direct::record::kVersion, program_.c_str(), seconds);
        gGate.store(kActive, std::memory_order_relaxed);
        os_log(log_, "frontend-record: start %{public}s seconds=%u max_bytes=%llu", path_.c_str(), seconds,
               (unsigned long long)cap);
    }

    // A process that exits during a capture still ends its file with the `eof` line.
    void closeAtExit()
    {
        std::lock_guard lock(mutex_);
        if (active_)
            closeLocked(bytes_ >= cap_);
    }

    void closeLocked(bool truncated)
    {
        char tail[96];
        const int n = std::snprintf(tail, sizeof(tail), "eof %llu%s\n", (unsigned long long)(lines_ + 1),
                                    truncated ? " truncated=1" : "");
        buffer_.append(tail, size_t(std::max(n, 0)));
        flushLocked(mach_absolute_time());
        close(fd_);
        fd_ = -1;
        active_ = false;
        ids_ = nil;
        os_log(log_, "frontend-record: end %{public}s lines=%llu bytes=%llu truncated=%d", path_.c_str(),
               (unsigned long long)lines_, (unsigned long long)bytes_, truncated ? 1 : 0);
        gGate.store(nextPoll_, std::memory_order_relaxed);
    }

    void flushLocked(uint64_t now)
    {
        lastFlush_ = now;
        size_t done = 0;
        while (done < buffer_.size() && fd_ >= 0) {
            const ssize_t n = write(fd_, buffer_.data() + done, buffer_.size() - done);
            if (n <= 0) {
                if (n < 0 && errno == EINTR)
                    continue;
                break;   // a full disk ends the capture's output, never the frame
            }
            done += size_t(n);
        }
        buffer_.clear();
    }

    template <class... Args>
    void lineLocked(const char* format, Args... args)
    {
        if (bytes_ >= cap_)
            return;
        char line[512];
        int n;
        if constexpr (sizeof...(Args) == 0)
            n = std::snprintf(line, sizeof(line), "%s", format);
        else
            n = std::snprintf(line, sizeof(line), format, args...);
        if (n <= 0)
            return;
        const size_t length = std::min(size_t(n), sizeof(line) - 2);
        line[length] = '\n';
        buffer_.append(line, length + 1);
        bytes_ += length + 1;
        ++lines_;
        if (buffer_.size() >= 64 * 1024)
            flushLocked(mach_absolute_time());
    }

    uint32_t refLocked(id object)
    {
        if (!object)
            return 0;
        if (NSNumber* known = [ids_ objectForKey:object])
            return known.unsignedIntValue;
        const uint32_t key = ++nextObject_;
        [ids_ setObject:@(key) forKey:object];
        declareLocked(object, key);
        return key;
    }

    void declareLocked(id object, uint32_t key)
    {
        if ([object conformsToProtocol:@protocol(MTLCommandBuffer)])
            return;   // the `cb` line declares it
        if ([object conformsToProtocol:@protocol(MTLCommandQueue)]) {
            lineLocked("queue %u", key);
        } else if ([object conformsToProtocol:@protocol(MTLBuffer)]) {
            id<MTLBuffer> buffer = object;
            id<MTLHeap> heap = [buffer respondsToSelector:@selector(heap)] ? buffer.heap : nil;
            const uint32_t h = heap ? refLocked(heap) : 0;
            if (h)
                lineLocked("hbuf %u %u %llu %llu", key, h, (unsigned long long)buffer.length,
                           (unsigned long long)buffer.resourceOptions);
            else
                lineLocked("buf %u %llu %llu", key, (unsigned long long)buffer.length,
                           (unsigned long long)buffer.resourceOptions);
        } else if ([object conformsToProtocol:@protocol(MTLTexture)]) {
            id<MTLTexture> t = object;
            id<MTLHeap> heap = [t respondsToSelector:@selector(heap)] ? t.heap : nil;
            const uint32_t h = heap ? refLocked(heap) : 0;
            const int surface = t.iosurface != nullptr ? 1 : 0;
            char shape[256];
            std::snprintf(shape, sizeof(shape), "%lu %lu %lu %lu %lu %lu %lu %lu %lu %lu %d",
                          (unsigned long)t.textureType, (unsigned long)t.pixelFormat, (unsigned long)t.width,
                          (unsigned long)t.height, (unsigned long)t.depth, (unsigned long)t.mipmapLevelCount,
                          (unsigned long)t.arrayLength, (unsigned long)t.sampleCount, (unsigned long)t.usage,
                          (unsigned long)t.storageMode, surface);
            if (h)
                lineLocked("htex %u %u %s", key, h, shape);
            else
                lineLocked("tex %u %s", key, shape);
        } else if ([object conformsToProtocol:@protocol(MTLHeap)]) {
            id<MTLHeap> heap = object;
            lineLocked("heap %u %llu %lu %lu", key, (unsigned long long)heap.size, (unsigned long)heap.storageMode,
                       (unsigned long)heap.type);
        } else if ([object conformsToProtocol:@protocol(MTLFence)]) {
            lineLocked("fence %u", key);
        } else if ([object conformsToProtocol:@protocol(MTLEvent)]) {
            lineLocked("event %u %d", key, [object conformsToProtocol:@protocol(MTLSharedEvent)] ? 1 : 0);
        } else if ([object conformsToProtocol:@protocol(MTLRenderPipelineState)]) {
            char shape[160] = "1 0 0 80";
            directRecordDescribeRenderPipeline(object, shape, sizeof(shape));
            lineLocked("rpso %u %s", key, shape);
        } else if ([object conformsToProtocol:@protocol(MTLComputePipelineState)]) {
            lineLocked("cpso %u", key);
        } else {
            lineLocked("# object %u of another kind", key);
        }
    }

    std::mutex mutex_;
    mach_timebase_info_data_t timebase_{};
    std::string program_, path_;
    std::vector<std::string> directories_;
    bool announced_ = false;
    os_log_t log_ = nullptr;
    bool active_ = false;
    int fd_ = -1;
    uint64_t nextPoll_ = 0, start_ = 0, end_ = 0, cap_ = 0, bytes_ = 0, lines_ = 0, armedMtime_ = 0;
    uint64_t lastFlush_ = 0, flushInterval_ = 0;
    uint32_t captures_ = 0, nextEncoder_ = 0, firstEncoder_ = 0, nextObject_ = 0;
    NSMapTable* ids_ = nil;
    std::string buffer_;
};

// The per-command-buffer check: one relaxed load; the slow path polls the trigger at most once a second.
inline bool commandBufferRecords(id commandBuffer, id queue)
{
    const uint64_t gate = gGate.load(std::memory_order_relaxed);
    if (__builtin_expect(gate != kActive && mach_absolute_time() < gate, 1))
        return false;
    return Recorder::shared().attach(commandBuffer, queue);
}

inline bool active() { return gGate.load(std::memory_order_relaxed) == kActive; }

// Set while the front end itself signals an event (GPU retirement of encodeSignalEvent, GL fences): those values are
// the replay's to produce, not app CPU calls.
inline thread_local bool tInternalSignal = false;
struct InternalSignal {
    bool previous = std::exchange(tInternalSignal, true);
    ~InternalSignal() { tInternalSignal = previous; }
};

} // namespace directrecord

// The render pass of a recorded render encoder: `render E CB W H cN=TEX,LOAD,STORE[,RESOLVE] d=... s=... vis=BUF`.
static uint32_t directRecordRenderPass(id commandBuffer, MTLRenderPassDescriptor* descriptor)
{
    uint32_t encoder = 0;
    directrecord::Recorder::shared().with([&](directrecord::Recorder& r) {
        if (!r.currentUnlocked(commandBuffer))
            return;
        encoder = r.encoderUnlocked();
        const uint32_t cb = r.refUnlocked(commandBuffer);
        std::string fields;
        char item[96];
        const auto attachment = [&](const char* name, MTLRenderPassAttachmentDescriptor* a) {
            if (!a.texture)
                return;
            const uint32_t t = r.refUnlocked(a.texture);
            const uint32_t resolve = a.resolveTexture ? r.refUnlocked(a.resolveTexture) : 0;
            std::snprintf(item, sizeof(item), resolve ? " %s=%u,%lu,%lu,%u" : " %s=%u,%lu,%lu", name, t,
                          (unsigned long)a.loadAction, (unsigned long)a.storeAction, resolve);
            fields += item;
        };
        for (unsigned i = 0; i < 8; ++i) {
            char name[8];
            std::snprintf(name, sizeof(name), "c%u", i);
            attachment(name, descriptor.colorAttachments[i]);
        }
        attachment("d", descriptor.depthAttachment);
        attachment("s", descriptor.stencilAttachment);
        if (descriptor.visibilityResultBuffer) {
            std::snprintf(item, sizeof(item), " vis=%u", r.refUnlocked(descriptor.visibilityResultBuffer));
            fields += item;
        }
        r.lineUnlocked("render %u %u %lu %lu%s", encoder, cb, (unsigned long)descriptor.renderTargetWidth,
                       (unsigned long)descriptor.renderTargetHeight, fields.c_str());
    });
    return encoder;
}

static uint32_t directRecordEncoder(id commandBuffer, const char* kind, long dispatchType = -1)
{
    uint32_t encoder = 0;
    directrecord::Recorder::shared().with([&](directrecord::Recorder& r) {
        if (!r.currentUnlocked(commandBuffer))
            return;
        encoder = r.encoderUnlocked();
        const uint32_t cb = r.refUnlocked(commandBuffer);
        if (dispatchType >= 0)
            r.lineUnlocked("%s %u %u %ld", kind, encoder, cb, dispatchType);
        else
            r.lineUnlocked("%s %u %u", kind, encoder, cb);
    });
    return encoder;
}

// One field of an encoder line: an object (its id, declared on first sight) or a number.
struct DirectRecordField {
    __unsafe_unretained id object;
    unsigned long long value;
    bool isObject;
};
static inline DirectRecordField directRecObject(id object) { return {object, 0, true}; }
static inline DirectRecordField directRecValue(unsigned long long value) { return {nil, value, false}; }

// `eN OP FIELD...` in the order FrontendRecord.hpp lists for the op.
static void directRecordOp(uint32_t encoder, const char* op, std::initializer_list<DirectRecordField> fields)
{
    if (!encoder)
        return;
    directrecord::Recorder::shared().with([&](directrecord::Recorder& r) {
        if (!r.currentEncoderUnlocked(encoder))
            return;
        char line[384];
        int n = std::snprintf(line, sizeof(line), "e%u %s", encoder, op);
        for (const auto& field : fields)
            if (n > 0 && size_t(n) < sizeof(line))
                n += field.isObject ? std::snprintf(line + n, sizeof(line) - size_t(n), " %u", r.refUnlocked(field.object))
                                    : std::snprintf(line + n, sizeof(line) - size_t(n), " %llu", field.value);
        r.lineUnlocked("%s", line);
    });
}

// A command-buffer level line: `OP CB [OBJ] [values]`.
static void directRecordBufferOp(id commandBuffer, const char* op, id object, std::initializer_list<unsigned long long> values)
{
    directrecord::Recorder::shared().with([&](directrecord::Recorder& r) {
        if (!r.currentUnlocked(commandBuffer))
            return;
        char line[256];
        int n = std::snprintf(line, sizeof(line), "%s %u", op, r.refUnlocked(commandBuffer));
        if (object && n > 0 && size_t(n) < sizeof(line))
            n += std::snprintf(line + n, sizeof(line) - size_t(n), " %u", r.refUnlocked(object));
        for (unsigned long long value : values)
            if (n > 0 && size_t(n) < sizeof(line))
                n += std::snprintf(line + n, sizeof(line) - size_t(n), " %llu", value);
        r.lineUnlocked("%s", line);
    });
}
