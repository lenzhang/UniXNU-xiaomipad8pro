/* SPDX-License-Identifier: MIT */
// dm-127: Direct statistics on demand (W-103, W-104, W-107, W-108, W-109). The case renders a few
// frames on a labelled queue, copies a shared texture through replaceRegion / getBytes and builds a
// pipeline, then posts com.unixnu.piano.direct.stats as notifyutil -p would. The process logs its
// block once: the dump count rises, and the block it formats holds one line per group with the
// queue's stage ring, the schedule order, the CPU copies by cause, the pipeline and the submit
// counts, each line tagged with this pid. The block goes to stdout as the sample dump.
#include <notify.h>
#include <sstream>
#include <string>

static void dm127(id<MTLDevice> device, char** argv)
{
    auto shaders = library(device, argv[2]);
    auto pipeline = renderPipeline(device, shaders, MTLPixelFormatBGRA8Unorm, false, false, false);
    auto queue = [device newCommandQueue];
    queue.label = @"dm127 stats";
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
    require(pipeline && queue && target && cpuTexture && vertex, "dm127 setup");

    NSString* executable = [@(argv[1]) stringByAppendingPathComponent:@"Contents/MacOS/NativeAdrenoMetal"];
    std::unique_ptr<void, decltype(&dlclose)> plugin(
        dlopen(executable.fileSystemRepresentation, RTLD_NOLOAD | RTLD_NOW | RTLD_LOCAL), dlclose);
    require(plugin != nullptr, "dm127 loaded Metal plugin");
    using Format = int (*)(char*, size_t);
    using Dumps = uint64_t (*)(void);
    const auto format = reinterpret_cast<Format>(dlsym(plugin.get(), "piano_direct_stats_format"));
    const auto dumps = reinterpret_cast<Dumps>(dlsym(plugin.get(), "piano_direct_stats_dumps"));
    require(format && dumps, "dm127 statistics entry points");

    constexpr unsigned kFrames = 6, kPasses = 2, kDraws = 12;
    for (unsigned frame = 0; frame < kFrames; ++frame) {
        auto cb = [queue commandBuffer];
        for (unsigned i = 0; i < kPasses; ++i) {
            auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture = target;
            pass.colorAttachments[0].loadAction = MTLLoadActionClear;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            auto enc = [cb renderCommandEncoderWithDescriptor:pass];
            require(enc != nil, "dm127 render encoder");
            [enc setRenderPipelineState:pipeline];
            [enc setVertexBuffer:vertex offset:0 atIndex:0];
            for (unsigned draw = 0; draw < kDraws; ++draw)
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding];
        }
        __block bool handled = false;
        [cb addCompletedHandler:^(id<MTLCommandBuffer>) { handled = true; }];
        [cb commit];
        [cb waitUntilCompleted];
        require(cb.status == MTLCommandBufferStatusCompleted && !cb.error, "dm127 frame completed");
        (void)handled;
    }
    std::vector<uint32_t> pixels(32 * 32, 0x11223344u), back(32 * 32, 0u);
    const MTLRegion region = MTLRegionMake2D(0, 0, 32, 32);
    [cpuTexture replaceRegion:region mipmapLevel:0 withBytes:pixels.data() bytesPerRow:32 * 4];
    [cpuTexture getBytes:back.data() bytesPerRow:32 * 4 fromRegion:region mipmapLevel:0];
    require(back == pixels, "dm127 CPU texture round trip");

    const uint64_t before = dumps();
    require(notify_post("com.unixnu.piano.direct.stats") == NOTIFY_STATUS_OK, "dm127 notify_post");
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (dumps() == before && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    require(dumps() > before, "dm127 the notification makes the process dump its statistics");

    const int sized = format(nullptr, 0);
    require(sized > 0, "dm127 formatted statistics");
    // The uptime can gain a digit between the calls.
    std::vector<char> block(size_t(sized) + 256);
    const int length = format(block.data(), block.size());
    require(length > 0 && size_t(length) < block.size(), "dm127 the block fits");
    // key=value lines: a value of the requested key on the first line of the group that matches.
    std::map<std::string, std::map<std::string, std::string>> groups;
    const std::string prefix = "direct_stats v=1 pid=" + std::to_string(getpid()) + " proc=";
    unsigned lines = 0;
    std::istringstream input(std::string(block.data(), size_t(length)));
    for (std::string line; std::getline(input, line);) {
        ++lines;
        require(line.starts_with(prefix), "dm127 every line is tagged with version, pid and process");
        std::map<std::string, std::string> keys;
        std::istringstream words(line.substr(std::string_view("direct_stats ").size()));
        for (std::string word; words >> word;) {
            const auto equals = word.find('=');
            require(equals != std::string::npos && equals > 0, "dm127 every field is key=value");
            require(keys.emplace(word.substr(0, equals), word.substr(equals + 1)).second, "dm127 keys are unique");
        }
        const std::string group = keys["group"];
        if (group == "queue" && keys["label"] != "dm127_stats")
            continue;
        require(groups.emplace(group, std::move(keys)).second || group == "queue", "dm127 one line per group");
    }
    for (const char* group : {"header", "queue", "schedule", "cpu_copy", "pipeline", "submit", "end"})
        require(groups.count(group), "dm127 every group is present");
    const auto number = [&](const char* group, const char* key, unsigned field = 0) {
        const auto& keys = groups.at(group);
        const auto found = keys.find(key);
        require(found != keys.end(), "dm127 key present");
        std::istringstream fields(found->second);
        std::string value;
        for (unsigned i = 0; i <= field; ++i)
            require(bool(std::getline(fields, value, ',')), "dm127 value field present");
        return std::stoull(value);
    };
    // Every buffer of the labelled queue completed; its record carries the passes and draws it encoded.
    require(number("queue", "recorded") == kFrames && number("queue", "records") == kFrames &&
                number("queue", "dropped") == 0 && number("queue", "errors") == 0,
            "dm127 one stage record per command buffer");
    require(number("queue", "passes", 1) == kPasses && number("queue", "draws", 1) == kPasses * kDraws,
            "dm127 the records carry the buffer's passes and draws");
    require(number("queue", "jobs", 1) >= 1, "dm127 the records carry the buffer's kernel submissions");
    require(number("queue", "total_us", 3) >= number("queue", "total_us", 0), "dm127 percentiles are ordered");
    require(number("schedule", "before_gpu_done") + number("schedule", "after_gpu_done") +
                    number("schedule", "unknown") >= kFrames,
            "dm127 each buffer's scheduled callback is ordered against its GPU end");
    require(number("cpu_copy", "replace") >= 1 && number("cpu_copy", "get_bytes") >= 1 &&
                number("cpu_copy", "replace", 1) >= sizeof(uint32_t) * pixels.size(),
            "dm127 replaceRegion and getBytes are counted with their bytes");
    require(number("pipeline", "render_created") >= 1 && number("pipeline", "render_failed") == 0,
            "dm127 the render pipeline creation is counted");
    require(number("end", "lines") == lines - 1, "dm127 the end line counts the group lines");
    require(number("submit", "command_buffers") >= kFrames && number("submit", "kernel_jobs") >= kFrames,
            "dm127 the command buffers and kernel jobs are counted");
    printf("dm-127: dumps=%llu lines=%u\n%s", (unsigned long long)dumps(), lines, block.data());
}
