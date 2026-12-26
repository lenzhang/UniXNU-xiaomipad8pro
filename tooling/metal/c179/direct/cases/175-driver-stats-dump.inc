/* SPDX-License-Identifier: MIT */
// dm-175: Direct statistics on demand (W-103, W-104, W-107, W-108, W-109). The case renders a few
// frames, copies a shared texture through replaceRegion / getBytes and builds a pipeline, then
// posts com.unixnu.piano.direct.stats as notifyutil -p would. The process logs its block once: the
// dump count rises, and the block it formats holds one line per group with the queue's stage ring,
// the schedule order, the CPU copies by cause, the pipeline and the submit counts, each line tagged
// with this pid. The block goes to stdout as the sample dump. Three checks from the 12-24 review:
//  - a queue's label never reaches the block, even one that names a user and is replaced while the
//    process dumps: queues are numbered (the label is client text; its setter is nonatomic);
//  - a failed allocation while the block is formatted, on the notification's queue or through
//    piano_direct_stats_format, costs the dump, not the process: the block still ends, truncated=1;
//  - worker_jobs counts only the jobs a buffer's own worker run submitted: replaceRegion / getBytes
//    on another thread while frames run (each submits a transfer job) leave it unchanged.
#include <new>
#include <notify.h>
#include <sstream>
#include <string>

// Allocation failure injection for the stats queue only (not under a sanitizer, which owns
// operator new): armed, the dm175FailAt-th allocation made on a queue labelled as the driver's
// statistics queue throws std::bad_alloc. Every other allocation of the host is malloc, as the
// default operator new is.
#if !__has_feature(address_sanitizer) && !__has_feature(thread_sanitizer)
#define DM175_INJECT 1
static std::atomic<int> dm175FailAt{0}, dm175Seen{0}, dm175Fired{0};
static bool dm175OnStatsQueue() noexcept
{
    const char* label = dispatch_queue_get_label(DISPATCH_CURRENT_QUEUE_LABEL);
    return label && std::strcmp(label, "org.droidvm.NativeAdrenoMetal.stats") == 0;
}
} // namespace: the host includes its cases in an anonymous namespace; a replacement operator new is global
void* operator new(std::size_t size)
{
    const int failAt = dm175FailAt.load(std::memory_order_relaxed);
    if (failAt && dm175OnStatsQueue() && dm175Seen.fetch_add(1, std::memory_order_relaxed) + 1 == failAt) {
        dm175Fired.fetch_add(1, std::memory_order_relaxed);
        throw std::bad_alloc();
    }
    for (;;) {
        if (void* memory = std::malloc(size ? size : 1))
            return memory;
        auto handler = std::get_new_handler();
        if (!handler)
            throw std::bad_alloc();
        handler();
    }
}
namespace {
#else
#define DM175_INJECT 0
#endif

namespace {
using DM175Groups = std::map<std::string, std::map<std::string, std::string>>;
struct DM175Block {
    std::string text;
    DM175Groups groups; // the queue entry is the line of the newest queue
    unsigned lines = 0;
};

DM175Block dm175Parse(const char* text, size_t length)
{
    DM175Block block{std::string(text, length), {}, 0};
    const std::string prefix = "direct_stats v=1 pid=" + std::to_string(getpid()) + " proc=";
    unsigned long long newestQueue = 0;
    std::istringstream input(block.text);
    for (std::string line; std::getline(input, line);) {
        ++block.lines;
        require(line.starts_with(prefix), "dm175 every line is tagged with version, pid and process");
        std::map<std::string, std::string> keys;
        std::istringstream words(line.substr(std::string_view("direct_stats ").size()));
        for (std::string word; words >> word;) {
            const auto equals = word.find('=');
            require(equals != std::string::npos && equals > 0, "dm175 every field is key=value");
            require(keys.emplace(word.substr(0, equals), word.substr(equals + 1)).second, "dm175 keys are unique");
        }
        const std::string group = keys["group"];
        if (group == "queue") {
            const auto id = std::stoull(keys["queue"]);
            if (id < newestQueue)
                continue;
            newestQueue = id;
            block.groups[group] = std::move(keys);
            continue;
        }
        require(block.groups.emplace(group, std::move(keys)).second, "dm175 one line per group");
    }
    return block;
}

unsigned long long dm175Number(const DM175Block& block, const char* group, const char* key, unsigned field = 0)
{
    const auto line = block.groups.find(group);
    require(line != block.groups.end(), "dm175 group present");
    const auto found = line->second.find(key);
    require(found != line->second.end(), "dm175 key present");
    std::istringstream fields(found->second);
    std::string value;
    for (unsigned i = 0; i <= field; ++i)
        require(bool(std::getline(fields, value, ',')), "dm175 value field present");
    return std::stoull(value);
}

// The texture_transfer group: every replaceRegion is counted once in an upload counter and every
// getBytes once in a readback counter.
struct DM175Transfers {
    unsigned long long uploads = 0, readbacks = 0, uploadBytes = 0, readbackBytes = 0, waited = 0;
};

DM175Transfers dm175Transfers(const DM175Block& block)
{
    const auto n = [&](const char* key) { return dm175Number(block, "texture_transfer", key); };
    DM175Transfers t;
    t.uploads = n("uploads_direct") + n("uploads_staged_busy") + n("uploads_staged_ubwc") + n("uploads_waited");
    t.readbacks = n("readbacks_cpu") + n("readbacks_waited") + n("readbacks_gpu");
    t.uploadBytes = n("upload_bytes_direct") + n("upload_bytes_staged");
    t.readbackBytes = n("readback_bytes");
    t.waited = n("uploads_waited") + n("readbacks_waited");
    return t;
}

// True when the other thread's transfers made progress while the frames ran: between two frame
// boundaries before the last frame ended, more transfers had finished. boundaries[0] is before the
// first frame and boundaries.back() after the last; transfers blocked until the frames end leave
// every boundary equal and fail this check.
bool dm175Progressed(const std::vector<unsigned long long>& boundaries)
{
    for (size_t i = 1; i + 1 < boundaries.size(); ++i)
        if (boundaries[i] > boundaries[i - 1])
            return true;
    return false;
}
} // namespace

static void dm175(id<MTLDevice> device, char** argv)
{
    auto shaders = library(device, argv[2]);
    auto pipeline = renderPipeline(device, shaders, MTLPixelFormatBGRA8Unorm, false, false, false);
    auto queue = [device newCommandQueue];
    // A label as an application may choose it: a user and a document. It must never be logged.
    queue.label = @"alice: Secret Plans.key";
    auto* targetDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                          width:64 height:64 mipmapped:NO];
    targetDesc.storageMode = MTLStorageModePrivate;
    targetDesc.usage = MTLTextureUsageRenderTarget;
    auto target = [device newTextureWithDescriptor:targetDesc];
    auto* sharedDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                          width:32 height:32 mipmapped:NO];
    sharedDesc.storageMode = MTLStorageModeShared;
    auto cpuTexture = [device newTextureWithDescriptor:sharedDesc];
    auto vertex = [device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared];
    require(pipeline && queue && target && cpuTexture && vertex, "dm175 setup");

    NSString* executable = [@(argv[1]) stringByAppendingPathComponent:@"Contents/MacOS/NativeAdrenoMetal"];
    std::unique_ptr<void, decltype(&dlclose)> plugin(
        dlopen(executable.fileSystemRepresentation, RTLD_NOLOAD | RTLD_NOW | RTLD_LOCAL), dlclose);
    require(plugin != nullptr, "dm175 loaded Metal plugin");
    using Format = int (*)(char*, size_t);
    using Dumps = uint64_t (*)(void);
    const auto format = reinterpret_cast<Format>(dlsym(plugin.get(), "piano_direct_stats_format"));
    const auto dumps = reinterpret_cast<Dumps>(dlsym(plugin.get(), "piano_direct_stats_dumps"));
    require(format && dumps, "dm175 statistics entry points");
    const auto snapshot = [&] {
        std::vector<char> text(65536);
        const int length = format(text.data(), text.size());
        require(length > 0 && size_t(length) < text.size(), "dm175 the block fits");
        return dm175Parse(text.data(), size_t(length));
    };
    const auto waitForDump = [&](uint64_t before) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (dumps() == before && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        require(dumps() > before, "dm175 the notification makes the process dump its statistics");
    };

    constexpr unsigned kFrames = 6, kBusyFrames = 12, kPasses = 2, kDraws = 12;
    const auto frame = [&] {
        auto cb = [queue commandBuffer];
        for (unsigned i = 0; i < kPasses; ++i) {
            auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture = target;
            pass.colorAttachments[0].loadAction = MTLLoadActionClear;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            auto enc = [cb renderCommandEncoderWithDescriptor:pass];
            require(enc != nil, "dm175 render encoder");
            [enc setRenderPipelineState:pipeline];
            [enc setVertexBuffer:vertex offset:0 atIndex:0];
            for (unsigned draw = 0; draw < kDraws; ++draw)
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding];
        }
        [cb addCompletedHandler:^(id<MTLCommandBuffer>) {}];
        [cb commit];
        [cb waitUntilCompleted];
        require(cb.status == MTLCommandBufferStatusCompleted && !cb.error, "dm175 frame completed");
    };
    for (unsigned i = 0; i < kFrames; ++i)
        frame();
    std::vector<uint32_t> pixels(32 * 32, 0x11223344u), back(32 * 32, 0u);
    const MTLRegion region = MTLRegionMake2D(0, 0, 32, 32);
    [cpuTexture replaceRegion:region mipmapLevel:0 withBytes:pixels.data() bytesPerRow:32 * 4];
    [cpuTexture getBytes:back.data() bytesPerRow:32 * 4 fromRegion:region mipmapLevel:0];
    require(back == pixels, "dm175 CPU texture round trip");

    // 1. The block of a quiet queue, through the notification and through the formatter.
    uint64_t before = dumps();
    require(notify_post("com.unixnu.piano.direct.stats") == NOTIFY_STATUS_OK, "dm175 notify_post");
    waitForDump(before);
    const auto quiet = snapshot();
    for (const char* group : {"header", "queue", "schedule", "cpu_copy", "texture_transfer", "pipeline", "submit", "reach", "end"})
        require(quiet.groups.count(group), "dm175 every group is present");
    require(dm175Number(quiet, "queue", "recorded") == kFrames && dm175Number(quiet, "queue", "records") == kFrames &&
                dm175Number(quiet, "queue", "dropped") == 0 && dm175Number(quiet, "queue", "errors") == 0,
            "dm175 one stage record per command buffer");
    require(dm175Number(quiet, "queue", "passes", 1) == kPasses &&
                dm175Number(quiet, "queue", "draws", 1) == kPasses * kDraws,
            "dm175 the records carry the buffer's passes and draws");
    const auto workerJobs = dm175Number(quiet, "queue", "worker_jobs", 1);
    require(workerJobs >= 1 && dm175Number(quiet, "queue", "worker_jobs", 0) == workerJobs,
            "dm175 each buffer's worker run submitted its render");
    require(dm175Number(quiet, "queue", "total_us", 3) >= dm175Number(quiet, "queue", "total_us", 0),
            "dm175 percentiles are ordered");
    require(dm175Number(quiet, "schedule", "before_gpu_done") + dm175Number(quiet, "schedule", "after_gpu_done") +
                    dm175Number(quiet, "schedule", "unknown") >= kFrames,
            "dm175 each buffer's scheduled callback is ordered against its GPU end");
    require(dm175Number(quiet, "cpu_copy", "replace") >= 1 && dm175Number(quiet, "cpu_copy", "get_bytes") >= 1 &&
                dm175Number(quiet, "cpu_copy", "replace", 1) >= sizeof(uint32_t) * pixels.size(),
            "dm175 replaceRegion and getBytes are counted with their bytes");
    require(dm175Number(quiet, "pipeline", "render_created") >= 1 &&
                dm175Number(quiet, "pipeline", "render_failed") == 0,
            "dm175 the render pipeline creation is counted");
    require(dm175Number(quiet, "end", "lines") == quiet.lines - 1 && dm175Number(quiet, "end", "truncated") == 0,
            "dm175 the end line counts the group lines, nothing truncated");
    require(dm175Number(quiet, "submit", "command_buffers") >= kFrames &&
                dm175Number(quiet, "submit", "kernel_jobs") >= kFrames,
            "dm175 the command buffers and kernel jobs are counted");

    // 2. worker_jobs under transfers on another thread: each replaceRegion / getBytes on the shared
    // texture is counted in texture_transfer (uploads + readbacks = issued, bytes equal, none
    // waited) and advances at frame boundaries while the frames run; the queued copies' kernel jobs
    // may batch (a pair can share one job, or join a frame's), never fewer than the frames + one.
    std::atomic<bool> stop{false};
    std::atomic<unsigned> transfers{0};
    std::thread transferer([&] {
        @autoreleasepool {
            std::vector<uint32_t> mine(32 * 32, 0x55667788u);
            while (!stop.load()) {
                [cpuTexture replaceRegion:region mipmapLevel:0 withBytes:mine.data() bytesPerRow:32 * 4];
                [cpuTexture getBytes:mine.data() bytesPerRow:32 * 4 fromRegion:region mipmapLevel:0];
                transfers += 2;
            }
        }
    });
    std::vector<unsigned long long> boundaries;
    boundaries.reserve(kBusyFrames + 1);
    {
        const auto t = dm175Transfers(snapshot());
        boundaries.push_back(t.uploads + t.readbacks);
    }
    for (unsigned i = 0; i < kBusyFrames; ++i) {
        frame();
        const auto t = dm175Transfers(snapshot());
        boundaries.push_back(t.uploads + t.readbacks);
    }
    stop = true;
    transferer.join();
    const auto busy = snapshot();
    const auto counted = dm175Transfers(busy);
    boundaries.back() = counted.uploads + counted.readbacks;
    const auto transferJobs = dm175Number(busy, "submit", "kernel_jobs") - dm175Number(quiet, "submit", "kernel_jobs");
    printf("dm-175: concurrent transfers=%u kernel_jobs_delta=%llu worker_jobs=%llu,%llu (quiet max %llu) "
           "uploads=%llu readbacks=%llu upload_bytes=%llu readback_bytes=%llu waited=%llu\n",
           transfers.load(), transferJobs, dm175Number(busy, "queue", "worker_jobs", 0),
           dm175Number(busy, "queue", "worker_jobs", 1), workerJobs, counted.uploads, counted.readbacks,
           counted.uploadBytes, counted.readbackBytes, counted.waited);
    constexpr unsigned long long pixelBytes = 32 * 32 * sizeof(uint32_t);
    const auto expected = 1 + transfers.load() / 2; // the initial pair, then one pair per loop
    require(transfers.load() % 2 == 0 && transfers.load() >= 2 &&
                counted.uploads == expected && counted.readbacks == expected &&
                counted.uploads + counted.readbacks == 2 + transfers.load(),
            "dm175 every transfer is counted: uploads + readbacks = the transfers issued");
    require(counted.waited == 0 && counted.uploadBytes == expected * pixelBytes &&
                counted.readbackBytes == expected * pixelBytes,
            "dm175 every transferred byte is accounted and none waited");
    require(dm175Progressed(boundaries),
            "dm175 the transfers on the other thread advanced between frame boundaries");
    require(transferJobs >= kBusyFrames * workerJobs + 1,
            "dm175 the transfers on the other thread submitted jobs while the frames ran");
    // Negative check: transfers blocked until the frames end leave every in-frame boundary where
    // it was and finish only at the end, so the same progress check fails.
    auto blocked = boundaries;
    for (size_t i = 1; i + 1 < blocked.size(); ++i)
        blocked[i] = blocked.front();
    blocked.back() = boundaries.back();
    require(!dm175Progressed(blocked), "dm175 transfers blocked until the frames end still fail");
    require(dm175Number(busy, "queue", "records") == kFrames + kBusyFrames &&
                dm175Number(busy, "queue", "worker_jobs", 1) == workerJobs,
            "dm175 another thread's transfer jobs are not charged to a command buffer");

    // 3. The label: replaced while the process dumps, and never in the block.
    std::atomic<bool> relabel{true};
    std::thread labeller([&] {
        @autoreleasepool {
            for (unsigned i = 0; relabel.load(); ++i)
                queue.label = [NSString stringWithFormat:@"alice: Secret Plans %u.key", i];
        }
    });
    for (unsigned i = 0; i < 4; ++i) {
        before = dumps();
        require(notify_post("com.unixnu.piano.direct.stats") == NOTIFY_STATUS_OK, "dm175 notify_post");
        waitForDump(before);
    }
    const auto labelled = snapshot();
    relabel = false;
    labeller.join();
    for (const auto* text : {&quiet.text, &busy.text, &labelled.text})
        require(text->find("Secret") == std::string::npos && text->find("alice") == std::string::npos &&
                    text->find("label=") == std::string::npos,
                "dm175 a queue label never reaches the block");

    // 4. Failed allocations while formatting: the block still ends and says truncated=1, through
    // the formatter on a queue labelled as the stats queue and through the notification itself.
#if DM175_INJECT
    std::this_thread::sleep_for(std::chrono::milliseconds(200)); // the last dump has finished
    dispatch_queue_t statsLike = dispatch_queue_create("org.droidvm.NativeAdrenoMetal.stats", DISPATCH_QUEUE_SERIAL);
    std::vector<char> text(65536);
    unsigned fired = 0, truncatedBlocks = 0;
    for (int failAt = 1; failAt < 64; ++failAt) {
        __block int length = 0;
        dm175Seen = 0;
        dm175Fired = 0;
        dm175FailAt = failAt;
        char* out = text.data();
        const size_t size = text.size();
        dispatch_sync(statsLike, ^{ length = format(out, size); });
        dm175FailAt = 0;
        require(length > 0 && size_t(length) < text.size(), "dm175 a failed allocation still yields a block");
        const auto block = dm175Parse(text.data(), size_t(length));
        require(block.groups.count("end") && dm175Number(block, "end", "lines") == block.lines - 1,
                "dm175 the block still ends with its end line");
        if (!dm175Fired.load())
            break;
        ++fired;
        truncatedBlocks += dm175Number(block, "end", "truncated") == 1;
    }
    require(fired >= 1 && truncatedBlocks == fired, "dm175 every failed allocation marks the block truncated");
    unsigned notified = 0;
    for (int failAt = 1; failAt <= 8; ++failAt) {
        dm175Seen = 0;
        dm175Fired = 0;
        dm175FailAt = failAt;
        before = dumps();
        require(notify_post("com.unixnu.piano.direct.stats") == NOTIFY_STATUS_OK, "dm175 notify_post");
        waitForDump(before);
        // The dump counts itself before it formats; give it the time to finish.
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        dm175FailAt = 0;
        notified += dm175Fired.load() != 0;
    }
    require(notified >= 1, "dm175 a failed allocation inside a notification dump leaves the process running");
    printf("dm-175: allocation failures injected: formatter %u (all truncated=1), notification dumps %u, process alive\n",
           fired, notified);
#else
    printf("dm-175: allocation failure injection skipped under a sanitizer\n");
#endif
    frame(); // the device still works after the failed dumps
    printf("dm-175: dumps=%llu lines=%u\n%s", (unsigned long long)dumps(), quiet.lines, quiet.text.c_str());
}
