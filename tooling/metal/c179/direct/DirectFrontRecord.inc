/* SPDX-License-Identifier: MIT */
// Front-end recorder (W-167): writes the Metal call stream a process makes into this plugin, in the PFR1 format of
// FrontendRecord.hpp, so the host can replay a tablet workload through the same front end and engine
// (FrontendReplayHost.mm, frontend-replay.sh). A diagnostic, never a behaviour switch: recording only observes, and
// nothing in it can fail a command buffer or end the process (every entry point is noexcept and catches C++ and
// Objective-C exceptions; an error ends the capture with `eof ... error=1`).
//
// Directory: the process's own per-user temporary directory (TMPDIR when absolute, else confstr
// _CS_DARWIN_USER_TEMP_DIR; for WindowServer the _windowserver user's, for an app sandbox its container's). It must
// be a directory owned by the process's user or root and not writable by group or others, else the recorder stays off
// for the process. The path is logged once (subsystem com.unixnu.piano.direct, category record).
// Trigger: DIR/piano-frontend-record.<program> (getprogname()). It counts only when, opened relative to the directory
// with O_NOFOLLOW | O_NONBLOCK and checked with fstat on that descriptor, it is a regular file owned by root and not
// writable by group or others (mode 0644: the process must read it), and it names a capture token: `token=T [seconds=N] [max_mb=M]` (T: 1..32 of
// [A-Za-z0-9_-]; seconds 1..120, default 10; max_mb 1..256, default 32). Only root creates it (sudo).
// One capture per token: the output DIR/piano-frontend-record.<program>.<T>.pfr is created with
// O_CREAT | O_EXCL | O_NOFOLLOW, mode 0600, so a token already used (by this process or an earlier one), a planted
// file, FIFO or symlink means no capture. Budget: at most max_mb per capture and kBootBudgetBytes per directory and
// boot (the recordings in DIR born since boot count).
// Idle cost: one relaxed atomic load and one mach_absolute_time per command buffer; the trigger is looked up at most
// once a second from the command-buffer path (one openat; no thread, no timer). A capture runs a 250 ms timer that
// flushes the file and ends it at `seconds`; it also ends at the cap (`eof ... truncated=1`) and at exit(). Command
// buffers and encoders are recorded only when created during the capture; those of an earlier capture write nothing.
//
// What is written: object shapes (lengths, storage options, texture type / format / size / mips / samples / usage,
// IOSurface backing yes or no, heap sizes, pipeline attachment formats), command buffer and encoder lifecycle, pass
// attachments with load / store actions, bindings by slot with offsets and byte lengths, draw / dispatch / blit
// arguments, fence and event operations, presents, commits (plain or commitAndWaitUntilSubmitted) with a microsecond
// time stamp. Never written: buffer or texture contents, setBytes payloads, labels, function names or any other app
// string, IOSurface / registry / GPU addresses. Objects are numbered in order of first sight.

#include <dirent.h>
#include <dispatch/dispatch.h>
#include <fcntl.h>
#include <os/lock.h>
#include <os/log.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>

#include "FrontendRecord.hpp"

static void directRecordDescribeRenderPipeline(id pipeline, char* out, size_t size);

// The owner a trigger must have. Root on every device; the host unit test (tools/test-front-record.sh) compiles this
// file with its own uid because it cannot create a root-owned file.
#ifndef DIRECT_RECORD_TRIGGER_OWNER
#define DIRECT_RECORD_TRIGGER_OWNER uid_t(0)
#endif

namespace directrecord {

// Absolute time of the next trigger poll; kActive while a capture runs (every command buffer takes the slow path);
// kOff when the process has no usable directory (never polls again).
constexpr uint64_t kActive = 1;
constexpr uint64_t kOff = UINT64_MAX;
[[clang::no_destroy]] static std::atomic<uint64_t> gGate{2};

constexpr size_t kBufferBytes = 64 * 1024;
constexpr size_t kLineBytes = 512;
constexpr size_t kEofReserve = 64;   // the eof line always fits under the cap
constexpr uint64_t kBootBudgetBytes = piano::direct::record::kBootBudgetBytes;

class Recorder {
public:
    static Recorder& shared() noexcept
    {
        [[clang::no_destroy]] static Recorder recorder(getprogname(), nullptr);
        return recorder;
    }

    // `directory` null: the process's own temporary directory (production); the host unit test passes its own.
    Recorder(const char* program, const char* directory) noexcept
    {
        mach_timebase_info(&timebase_);
        second_ = uint64_t(1000000000) * timebase_.denom / timebase_.numer;
        size_t n = 0;
        for (const char* p = program && *program ? program : "unknown"; *p && n + 1 < sizeof(program_); ++p, ++n)
            program_[n] = std::isalnum(static_cast<unsigned char>(*p)) || *p == '-' || *p == '_' || *p == '.' ? *p : '_';
        program_[n] = 0;
        std::snprintf(trigger_, sizeof(trigger_), "piano-frontend-record.%s", program_);
        const char* env = directory ? directory : std::getenv("TMPDIR");
        if (env && env[0] == '/')
            std::snprintf(directory_, sizeof(directory_), "%s", env);
        else if (confstr(_CS_DARWIN_USER_TEMP_DIR, directory_, sizeof(directory_)) == 0)
            directory_[0] = 0;
        for (size_t len = std::strlen(directory_); len > 1 && directory_[len - 1] == '/'; --len)
            directory_[len - 1] = 0;
        log_ = os_log_create("com.unixnu.piano.direct", "record");
    }

    // The command-buffer path: true when this command buffer is recorded (its `cb` line is written).
    bool attach(id commandBuffer, id queue) noexcept
    {
        Locked locked(lock_);
        try {
            const uint64_t now = mach_absolute_time();
            if (active_ && now >= end_)
                closeLocked(End::Time);
            if (!active_) {
                if (now < nextPoll_) {
                    gateLocked(nextPoll_);
                    return false;
                }
                pollLocked(now);
                if (!active_)
                    return false;
            }
            const uint32_t q = refLocked(queue);
            const uint32_t cb = refLocked(commandBuffer);
            lineLocked("cb %u %u", cb, q);
            return active_;
        } catch (...) {
            failLocked();
            return false;
        }
    }

    // Writes under the lock with object references resolved first. Never throws: an exception inside `body` (an
    // allocation, an Objective-C exception from a getter) ends the capture with `eof ... error=1`.
    template <class F>
    void with(F&& body) noexcept
    {
        Locked locked(lock_);
        if (!active_)
            return;
        try {
            if (mach_absolute_time() >= end_) {
                closeLocked(End::Time);
                return;
            }
            body(*this);
        } catch (...) {
            failLocked();
        }
    }

    // Inside with() only.
    uint64_t microsUnlocked() const
    {
        return (mach_absolute_time() - start_) * timebase_.numer / timebase_.denom / 1000;
    }
    uint32_t encoderUnlocked() { return ++nextEncoder_; }
    uint32_t refUnlocked(id object) { return refLocked(object); }
    // A command buffer or encoder of an earlier capture (still encoding when the next one started) writes nothing:
    // command buffers must be in this capture's map, encoder numbers keep counting across captures.
    bool currentUnlocked(id commandBuffer) const { return [ids_ objectForKey:commandBuffer] != nil; }
    bool currentEncoderUnlocked(uint32_t encoder) const { return encoder > firstEncoder_; }
    template <class... Args>
    void lineUnlocked(const char* format, Args... args) { lineLocked(format, args...); }

    // State the host unit test reads.
    bool activeForTest() noexcept { Locked locked(lock_); return active_; }
    const char* directoryForTest() const noexcept { return directory_; }
    uint32_t errorsForTest() noexcept { Locked locked(lock_); return errors_; }
    void pollSoonForTest() noexcept { Locked locked(lock_); nextPoll_ = 0; }
    void closeAtExitForTest() noexcept { closeAtExit(); }

private:
    enum class End { Time, Cap, Exit, Error };

    struct Locked {
        explicit Locked(os_unfair_lock& lock) : lock_(lock) { os_unfair_lock_lock(&lock_); }
        ~Locked() { os_unfair_lock_unlock(&lock_); }
        os_unfair_lock& lock_;
    };

    void gateLocked(uint64_t value) { gGate.store(value, std::memory_order_relaxed); }

    // Opens and checks the directory once; false keeps the recorder off for the process.
    bool openDirectoryLocked()
    {
        const int fd = directory_[0] ? open(directory_, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC) : -1;
        struct stat st {};
        const bool ok = fd >= 0 && fstat(fd, &st) == 0 && S_ISDIR(st.st_mode) &&
                        (st.st_uid == geteuid() || st.st_uid == 0) && (st.st_mode & (S_IWGRP | S_IWOTH)) == 0;
        if (!ok) {
            if (fd >= 0)
                close(fd);
            os_log(log_, "frontend-record: off: %{public}s is not a directory only root or this user can write",
                   directory_[0] ? directory_ : "(no temporary directory)");
            return false;
        }
        dirFd_ = fd;
        os_log(log_, "frontend-record: trigger %{public}s/%{public}s (root-owned, token=...)", directory_, trigger_);
        return true;
    }

    void pollLocked(uint64_t now)
    {
        nextPoll_ = now + second_;
        gateLocked(nextPoll_);
        if (dirFd_ < 0 && (directoryFailed_ || !openDirectoryLocked())) {
            directoryFailed_ = true;
            gateLocked(kOff);
            return;
        }
        const int fd = openat(dirFd_, trigger_, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) {
            // None (ENOENT), or not one: a symlink (ELOOP), unreadable for this user (EACCES); said once per cause.
            if (errno != ENOENT && errno != openErrno_)
                os_log(log_, "frontend-record: ignored %{public}s: cannot open it (errno %d; a symlink, or not "
                             "readable for this user: create it mode 0644)", trigger_, errno);
            openErrno_ = errno == ENOENT ? 0 : errno;
            return;
        }
        openErrno_ = 0;
        struct stat st {};
        char text[256] = {};
        const bool regular = fstat(fd, &st) == 0 && S_ISREG(st.st_mode);
        const uint64_t key = uint64_t(st.st_ino) ^ (uint64_t(st.st_mtimespec.tv_sec) << 32) ^
                             uint64_t(st.st_mtimespec.tv_nsec) ^ (uint64_t(st.st_size) << 48);
        if (regular && key == seenKey_) {
            close(fd);
            return;   // judged already: one look per trigger change
        }
        seenKey_ = key;
        const bool trusted = regular && st.st_uid == DIRECT_RECORD_TRIGGER_OWNER && (st.st_mode & (S_IWGRP | S_IWOTH)) == 0;
        const ssize_t got = trusted ? read(fd, text, sizeof(text) - 1) : -1;
        close(fd);
        if (!trusted) {
            os_log(log_, "frontend-record: ignored %{public}s: not a regular root-owned file", trigger_);
            return;
        }
        text[got > 0 ? got : 0] = 0;
        char token[33] = {};
        if (const char* t = std::strstr(text, "token=")) {
            size_t n = 0;
            for (t += 6; n + 1 < sizeof(token) && (std::isalnum(static_cast<unsigned char>(*t)) || *t == '_' || *t == '-'); ++t)
                token[n++] = *t;
        }
        if (!token[0]) {
            os_log(log_, "frontend-record: ignored %{public}s: no token=", trigger_);
            return;
        }
        if (std::strcmp(token, usedToken_) == 0)
            return;   // this token's capture is done
        std::memcpy(usedToken_, token, sizeof(token));
        unsigned seconds = piano::direct::record::kDefaultSeconds;
        uint64_t cap = piano::direct::record::kDefaultMaxBytes;
        if (const char* s = std::strstr(text, "seconds="))
            seconds = unsigned(std::clamp(std::atol(s + 8), 1L, long(piano::direct::record::kMaxSeconds)));
        if (const char* m = std::strstr(text, "max_mb="))
            cap = uint64_t(std::clamp(std::atol(m + 7), 1L, long(piano::direct::record::kMaxBytes >> 20))) << 20;
        const uint64_t spent = bootBytesLocked();
        if (spent >= kBootBudgetBytes || kBootBudgetBytes - spent < (1ull << 20)) {
            os_log(log_, "frontend-record: no capture for token %{public}s: this boot's budget of %llu bytes is spent",
                   token, (unsigned long long)kBootBudgetBytes);
            return;
        }
        cap = std::min(cap, kBootBudgetBytes - spent);
        std::snprintf(name_, sizeof(name_), "%s.%s.pfr", trigger_, token);
        fd_ = openat(dirFd_, name_, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0600);
        struct stat out {};
        if (fd_ >= 0 && (fstat(fd_, &out) != 0 || !S_ISREG(out.st_mode))) {
            close(fd_);
            fd_ = -1;
        }
        if (fd_ < 0) {
            os_log(log_, "frontend-record: no capture for token %{public}s: %{public}s (errno %d)", token,
                   errno == EEXIST ? "its file exists (token used)" : "cannot create the file", errno);
            return;
        }
        start_ = now;
        end_ = now + seconds * second_;
        cap_ = cap;
        bytes_ = used_ = 0;
        lines_ = 0;
        firstEncoder_ = nextEncoder_;   // encoder numbers keep counting across captures
        nextObject_ = 0;
        active_ = true;
        ids_ = [NSMapTable mapTableWithKeyOptions:NSPointerFunctionsWeakMemory | NSPointerFunctionsObjectPointerPersonality
                                     valueOptions:NSPointerFunctionsStrongMemory];
        if (!ids_) {
            failLocked();
            return;
        }
        if (!exitHook_) {
            exitHook_ = true;
            gExitRecorder = this;
            std::atexit([] {
                if (gExitRecorder)
                    gExitRecorder->closeAtExit();
            });
        }
        gExitRecorder = this;
        startTimerLocked();
        lineLocked("pfr %d program=%s seconds=%u source=record", piano::direct::record::kVersion, program_, seconds);
        gateLocked(kActive);
        os_log(log_, "frontend-record: start %{public}s/%{public}s seconds=%u max_bytes=%llu", directory_, name_, seconds,
               (unsigned long long)cap);
    }

    // Bytes of this directory's recordings born since boot; the whole budget when it cannot be read.
    uint64_t bootBytesLocked()
    {
        struct timeval boot {};
        size_t size = sizeof(boot);
        int mib[2] = {CTL_KERN, KERN_BOOTTIME};
        if (sysctl(mib, 2, &boot, &size, nullptr, 0) != 0)
            return kBootBudgetBytes;
        const int fd = dup(dirFd_);
        DIR* dir = fd >= 0 ? fdopendir(fd) : nullptr;
        if (!dir) {
            if (fd >= 0)
                close(fd);
            return kBootBudgetBytes;
        }
        rewinddir(dir);
        uint64_t total = 0;
        while (struct dirent* entry = readdir(dir)) {
            const size_t len = std::strlen(entry->d_name);
            if (len < 4 || std::strncmp(entry->d_name, "piano-frontend-record.", 22) != 0 ||
                std::strcmp(entry->d_name + len - 4, ".pfr") != 0)
                continue;
            struct stat st {};
            if (fstatat(dirFd_, entry->d_name, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(st.st_mode) &&
                st.st_birthtimespec.tv_sec >= boot.tv_sec)
                total += uint64_t(st.st_size);
        }
        closedir(dir);
        return total;
    }

    // The capture's timer: flushes every 250 ms and ends the capture at its time even when no command buffer comes.
    // Created once (no allocation per capture); parked at DISPATCH_TIME_FOREVER between captures.
    void startTimerLocked()
    {
        const uint64_t tick = 250 * NSEC_PER_MSEC;
        if (!timer_) {
            dispatch_queue_t queue = dispatch_queue_create("com.unixnu.piano.direct.record", DISPATCH_QUEUE_SERIAL);
            timer_ = queue ? dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, queue) : nullptr;
            if (!timer_)
                return;   // flushes at 64 KiB and the end checks of attach / with / exit still hold
            dispatch_set_context(timer_, this);
            dispatch_source_set_event_handler_f(timer_, [](void* self) { static_cast<Recorder*>(self)->tick(); });
            dispatch_source_set_timer(timer_, dispatch_time(DISPATCH_TIME_NOW, tick), tick, tick / 10);
            dispatch_resume(timer_);
            return;
        }
        dispatch_source_set_timer(timer_, dispatch_time(DISPATCH_TIME_NOW, tick), tick, tick / 10);
    }

    void tick() noexcept
    {
        Locked locked(lock_);
        if (!active_)
            return;
        try {
            if (mach_absolute_time() >= end_)
                closeLocked(End::Time);
            else if (!flushLocked())
                closeLocked(End::Error);
        } catch (...) {
            failLocked();
        }
    }

    // At exit(): ends a running capture with its eof line. A thread holding the lock (inside a hook) is waited for
    // at most 50 ms; after that the 250 ms flushes bound what is lost.
    void closeAtExit() noexcept
    {
        for (int i = 0; i < 50; ++i) {
            if (os_unfair_lock_trylock(&lock_)) {
                if (active_)
                    closeLocked(End::Exit);
                os_unfair_lock_unlock(&lock_);
                return;
            }
            usleep(1000);
        }
    }

    // Ends the capture: eof line, flush, close. No allocation, no exception.
    void closeLocked(End reason) noexcept
    {
        if (!active_)
            return;
        active_ = false;
        char tail[96];
        const int n = std::snprintf(tail, sizeof(tail), "eof %llu%s%s\n", (unsigned long long)(lines_ + 1),
                                    reason == End::Cap ? " truncated=1" : "", reason == End::Error ? " error=1" : "");
        if (used_ + size_t(std::max(n, 0)) > kBufferBytes)
            flushLocked();
        if (n > 0 && used_ + size_t(n) <= kBufferBytes) {
            std::memcpy(buffer_ + used_, tail, size_t(n));
            used_ += size_t(n);
            bytes_ += uint64_t(n);
        }
        flushLocked();
        close(fd_);
        fd_ = -1;
        ids_ = nil;
        if (timer_)
            dispatch_source_set_timer(timer_, DISPATCH_TIME_FOREVER, DISPATCH_TIME_FOREVER, 0);
        gateLocked(nextPoll_);
        static const char* const names[] = {"time", "cap", "exit", "error"};
        os_log(log_, "frontend-record: end %{public}s/%{public}s lines=%llu bytes=%llu reason=%{public}s", directory_,
               name_, (unsigned long long)lines_, (unsigned long long)bytes_, names[int(reason)]);
    }

    // An exception or failed step inside the recorder: the capture ends (error=1), the Metal call goes on.
    void failLocked() noexcept
    {
        ++errors_;
        os_log_error(log_, "frontend-record: recorder error %u; capture ended", errors_);
        closeLocked(End::Error);
    }

    // Writes the buffer; false when the file refuses bytes (a full disk ends the capture's output, never the frame).
    bool flushLocked() noexcept
    {
        size_t done = 0;
        bool ok = true;
        while (done < used_ && fd_ >= 0) {
            const ssize_t n = write(fd_, buffer_ + done, used_ - done);
            if (n <= 0) {
                if (n < 0 && errno == EINTR)
                    continue;
                ok = false;
                break;
            }
            done += size_t(n);
        }
        used_ = 0;
        return ok;
    }

    template <class... Args>
    void lineLocked(const char* format, Args... args)
    {
        if (!active_)
            return;
        char line[kLineBytes];
        int n;
        if constexpr (sizeof...(Args) == 0)
            n = std::snprintf(line, sizeof(line), "%s", format);
        else
            n = std::snprintf(line, sizeof(line), format, args...);
        if (n <= 0)
            return;
        size_t length = std::min(size_t(n), sizeof(line) - 2);
        line[length++] = '\n';
        if (bytes_ + length + kEofReserve > cap_) {
            closeLocked(End::Cap);
            return;
        }
        if (used_ + length > kBufferBytes && !flushLocked()) {
            closeLocked(End::Error);
            return;
        }
        std::memcpy(buffer_ + used_, line, length);
        used_ += length;
        bytes_ += length;
        ++lines_;
    }

    uint32_t refLocked(id object)
    {
        if (!object || !active_)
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

    static inline Recorder* gExitRecorder = nullptr;

    os_unfair_lock lock_ = OS_UNFAIR_LOCK_INIT;
    mach_timebase_info_data_t timebase_{};
    uint64_t second_ = 0;
    char program_[64] = {};
    char trigger_[96] = {};
    char directory_[PATH_MAX] = {};
    char name_[160] = {};
    char usedToken_[33] = {};
    os_log_t log_ = nullptr;
    int dirFd_ = -1, fd_ = -1, openErrno_ = 0;
    bool active_ = false, directoryFailed_ = false, exitHook_ = false;
    uint64_t nextPoll_ = 0, start_ = 0, end_ = 0, cap_ = 0, bytes_ = 0, lines_ = 0, seenKey_ = 0;
    uint32_t nextEncoder_ = 0, firstEncoder_ = 0, nextObject_ = 0, errors_ = 0;
    NSMapTable* ids_ = nil;
    dispatch_source_t timer_ = nullptr;
    size_t used_ = 0;
    char buffer_[kBufferBytes];
};

// The per-command-buffer check: one relaxed load; the slow path polls the trigger at most once a second.
inline bool commandBufferRecords(id commandBuffer, id queue) noexcept
{
    const uint64_t gate = gGate.load(std::memory_order_relaxed);
    if (__builtin_expect(gate != kActive && mach_absolute_time() < gate, 1))
        return false;
    return Recorder::shared().attach(commandBuffer, queue);
}

inline bool active() noexcept { return gGate.load(std::memory_order_relaxed) == kActive; }

// Set while the front end itself signals an event (GPU retirement of encodeSignalEvent, GL fences): those values are
// the replay's to produce, not app CPU calls.
inline thread_local bool tInternalSignal = false;
struct InternalSignal {
    bool previous = std::exchange(tInternalSignal, true);
    ~InternalSignal() { tInternalSignal = previous; }
};

// Appends to a fixed line buffer (no allocation); silently stops at its end.
struct FixedLine {
    char text[kLineBytes] = {};
    size_t used = 0;
    template <class... Args>
    void add(const char* format, Args... args)
    {
        if (used + 1 >= sizeof(text))
            return;
        const int n = std::snprintf(text + used, sizeof(text) - used, format, args...);
        if (n > 0)
            used = std::min(used + size_t(n), sizeof(text) - 1);
    }
};

} // namespace directrecord

// The render pass of a recorded render encoder: `render E CB W H cN=TEX,LOAD,STORE[,RESOLVE] d=... s=... vis=BUF`.
static uint32_t directRecordRenderPass(id commandBuffer, MTLRenderPassDescriptor* descriptor,
                                       directrecord::Recorder& recorder = directrecord::Recorder::shared()) noexcept
{
    uint32_t encoder = 0;
    recorder.with([&](directrecord::Recorder& r) {
        if (!r.currentUnlocked(commandBuffer))
            return;
        encoder = r.encoderUnlocked();
        const uint32_t cb = r.refUnlocked(commandBuffer);
        directrecord::FixedLine fields;
        const auto attachment = [&](const char* name, MTLRenderPassAttachmentDescriptor* a) {
            if (!a.texture)
                return;
            const uint32_t t = r.refUnlocked(a.texture);
            const uint32_t resolve = a.resolveTexture ? r.refUnlocked(a.resolveTexture) : 0;
            if (resolve)
                fields.add(" %s=%u,%lu,%lu,%u", name, t, (unsigned long)a.loadAction, (unsigned long)a.storeAction, resolve);
            else
                fields.add(" %s=%u,%lu,%lu", name, t, (unsigned long)a.loadAction, (unsigned long)a.storeAction);
        };
        static const char* const colors[8] = {"c0", "c1", "c2", "c3", "c4", "c5", "c6", "c7"};
        for (unsigned i = 0; i < 8; ++i)
            attachment(colors[i], descriptor.colorAttachments[i]);
        attachment("d", descriptor.depthAttachment);
        attachment("s", descriptor.stencilAttachment);
        if (descriptor.visibilityResultBuffer)
            fields.add(" vis=%u", r.refUnlocked(descriptor.visibilityResultBuffer));
        r.lineUnlocked("render %u %u %lu %lu%s", encoder, cb, (unsigned long)descriptor.renderTargetWidth,
                       (unsigned long)descriptor.renderTargetHeight, fields.text);
    });
    return encoder;
}

static uint32_t directRecordEncoder(id commandBuffer, const char* kind, long dispatchType = -1,
                                    directrecord::Recorder& recorder = directrecord::Recorder::shared()) noexcept
{
    uint32_t encoder = 0;
    recorder.with([&](directrecord::Recorder& r) {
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
static void directRecordOp(uint32_t encoder, const char* op, std::initializer_list<DirectRecordField> fields,
                           directrecord::Recorder& recorder = directrecord::Recorder::shared()) noexcept
{
    if (!encoder)
        return;
    recorder.with([&](directrecord::Recorder& r) {
        if (!r.currentEncoderUnlocked(encoder))
            return;
        directrecord::FixedLine line;
        line.add("e%u %s", encoder, op);
        for (const auto& field : fields) {
            if (field.isObject)
                line.add(" %u", r.refUnlocked(field.object));
            else
                line.add(" %llu", field.value);
        }
        r.lineUnlocked("%s", line.text);
    });
}

// A command-buffer level line: `OP CB [OBJ] [values]`.
static void directRecordBufferOp(id commandBuffer, const char* op, id object,
                                 std::initializer_list<unsigned long long> values,
                                 directrecord::Recorder& recorder = directrecord::Recorder::shared()) noexcept
{
    recorder.with([&](directrecord::Recorder& r) {
        if (!r.currentUnlocked(commandBuffer))
            return;
        directrecord::FixedLine line;
        line.add("%s %u", op, r.refUnlocked(commandBuffer));
        if (object)
            line.add(" %u", r.refUnlocked(object));
        for (unsigned long long value : values)
            line.add(" %llu", value);
        r.lineUnlocked("%s", line.text);
    });
}
