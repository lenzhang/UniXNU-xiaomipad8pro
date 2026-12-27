// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4, userland/bench/metal/Benchmark.mm
// Copyright (c) 2026 yzddmr6 and contributors. See LICENSE and UPSTREAM.
//
//   perf --out FILE [--run ID] [--rounds N] [--long-ms N] [--short-us N] [--clients N] [first | pipelines | record | wait | short]...
//
// The Metal work that the published numbers name, through the public API and the system's device, with every sample kept and every
// answer checked. FILE is one JSON document (schema/workload.schema.json). It appears only when all sections finished and every answer
// was right; a wrong answer ends the program with status 3 and the place of the first wrong word.
//
// `record` and `wait` keep the reference's shapes: 2,000 dispatches of 64 threads, 3,000 jobs back to back, 300 with a refresh between
// them. --rounds changes the repeats, and a file with other repeats says so.
#import <CommonCrypto/CommonDigest.h>
#import <Metal/Metal.h>

#include "Answers.h"

#include <algorithm>
#include <functional>
#include <mach/mach.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <string>
#include <sys/resource.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <vector>

extern char **environ;

namespace {

const char source[] = {
#embed "kernels.metal"
    , 0};

id<MTLDevice> device;
id<MTLCommandQueue> queue;
NSMutableArray *checked;                                   // what was verified, for perf.py to work out again

[[noreturn]] void quit(NSString *what, NSError *error = nil) {
    fprintf(stderr, "%s: %s\n", what.UTF8String, error.localizedDescription.UTF8String ?: "no reason given");
    exit(1);
}
[[noreturn]] void wrong(NSString *what, size_t at) {
    fprintf(stderr, "WRONG ANSWER: %s, word %zu\n", what.UTF8String, at);
    exit(3);
}

uint64_t nowNs() { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }        // the clock of GPUStartTime and of the kernel's exports
double now() { return double(nowNs()) / 1e9; }
double threadTime() { return double(clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID)) / 1e9; }
double processTime() {
    rusage usage;
    getrusage(RUSAGE_SELF, &usage);
    const auto seconds = [](timeval time) { return double(time.tv_sec) + double(time.tv_usec) / 1e6; };
    return seconds(usage.ru_utime) + seconds(usage.ru_stime);
}
uint64_t footprint() {
    task_vm_info_data_t info;
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    return task_info(mach_task_self(), TASK_VM_INFO, task_info_t(&info), &count) ? 0 : info.phys_footprint;
}
NSString *text(const char *name) {
    char value[256];
    size_t size = sizeof value;
    return sysctlbyname(name, value, &size, nullptr, 0) ? @"" : @(value);
}

// Microseconds with a nanosecond's digits, so that the file stays readable.
NSNumber *us(double seconds) { return @(round(seconds * 1e9) / 1e3); }

class Samples {
public:
    Samples() : values([NSMutableArray new]) {}
    void add(double seconds) { [values addObject:us(seconds)]; }
    NSMutableArray *values;
};

void check(NSString *what, NSString *kernel, id<MTLBuffer> words, size_t at, size_t count, NSDictionary *how) {
    if (at != count) wrong(what, at);
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(words.contents, CC_LONG(count * 4), digest);
    NSMutableString *hex = [NSMutableString new];
    for (unsigned char byte : digest) [hex appendFormat:@"%02x", byte];
    NSMutableDictionary *entry = [@{@"what": what, @"kernel": kernel, @"words": @(count), @"sha256": hex} mutableCopy];
    [entry addEntriesFromDictionary:how];
    [checked addObject:entry];
}

id<MTLLibrary> compile(NSString *extra = @"") {
    NSError *error;
    id<MTLLibrary> made = [device newLibraryWithSource:[@(source) stringByAppendingString:extra] options:nil error:&error];
    if (!made) quit(@"the shaders do not compile", error);
    return made;
}
id<MTLLibrary> library() {
    static id<MTLLibrary> made = compile();
    return made;
}

id<MTLFunction> function(NSString *name, uint32_t seed = 0, id<MTLLibrary> from = nil) {
    NSError *error;
    MTLFunctionConstantValues *values = [MTLFunctionConstantValues new];
    [values setConstantValue:&seed type:MTLDataTypeUInt atIndex:0];
    id<MTLFunction> made = [from ?: library() newFunctionWithName:name constantValues:values error:&error];
    if (!made) quit(name, error);
    return made;
}
id<MTLComputePipelineState> computePipeline(id<MTLFunction> kernel) {
    NSError *error;
    id<MTLComputePipelineState> made = [device newComputePipelineStateWithFunction:kernel error:&error];
    if (!made) quit(kernel.name, error);
    return made;
}
id<MTLRenderPipelineState> renderPipeline(id<MTLFunction> vertex, id<MTLFunction> fragment) {
    MTLRenderPipelineDescriptor *descriptor = [MTLRenderPipelineDescriptor new];
    descriptor.vertexFunction = vertex;
    descriptor.fragmentFunction = fragment;
    descriptor.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Float;
    NSError *error;
    id<MTLRenderPipelineState> made = [device newRenderPipelineStateWithDescriptor:descriptor error:&error];
    if (!made) quit(fragment.name, error);
    return made;
}

id<MTLBuffer> buffer(NSUInteger bytes) {
    id<MTLBuffer> made = [device newBufferWithLength:bytes options:MTLResourceStorageModeShared];
    if (!made) quit(@"no buffer");
    memset(made.contents, 0, bytes);
    return made;
}

void completed(id<MTLCommandBuffer> commands) {
    if (commands.status != MTLCommandBufferStatusCompleted) quit(@"a command buffer failed", commands.error);
}
void finish(id<MTLCommandBuffer> commands) {
    [commands commit];
    [commands waitUntilCompleted];
    completed(commands);
}
double gpuTime(id<MTLCommandBuffer> commands) { return commands.GPUEndTime - commands.GPUStartTime; }
// For a control or a calibration. A driver that could not relate the GPU's clock to the host's leaves both times 0, and a job
// that seems to take no time would be made longer without end.
double knownGpuTime(id<MTLCommandBuffer> commands) {
    if (!(gpuTime(commands) > 0)) quit(@"a completed job has no GPU time, so nothing can be sized by it");
    return gpuTime(commands);
}

void dispatch(id<MTLCommandBuffer> commands, id<MTLComputePipelineState> state, id<MTLBuffer> words, NSUInteger threads, const uint32_t *count = nullptr) {
    id<MTLComputeCommandEncoder> encoder = [commands computeCommandEncoder];
    [encoder setComputePipelineState:state];
    [encoder setBuffer:words offset:0 atIndex:0];
    if (count) [encoder setBytes:count length:4 atIndex:1];
    [encoder dispatchThreads:MTLSizeMake(threads, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    [encoder endEncoding];
}

// One fixed piece of arithmetic. It moves when the GPU's clock does.
NSArray *clockCheck() {
    static id<MTLComputePipelineState> state = computePipeline(function(@"arithmetic"));
    static id<MTLBuffer> words = buffer(65536 * 4);
    Samples times;
    for (int i = 0; i < 12; i++) {
        @autoreleasepool {
            id<MTLCommandBuffer> commands = [queue commandBuffer];
            dispatch(commands, state, words, 65536);
            finish(commands);
            if (i >= 4) times.add(knownGpuTime(commands)); // the first ones wake the clock
        }
    }
    const auto *got = static_cast<const uint32_t *>(words.contents);
    check(@"clock", @"turns", words, answers::firstWrongTurns(got, 65536, 4096), 65536, @{@"count": @4096});
    return times.values;
}

// ---- another process of this program

struct Child {
    pid_t pid;
    int in, out;                                           // its standard input and output
    uint64_t began;
};
Child start(std::vector<std::string> arguments) {
    static const std::string program = NSBundle.mainBundle.executablePath.UTF8String;
    arguments.insert(arguments.begin(), program);
    std::vector<char *> pointers;
    for (std::string &argument : arguments) pointers.push_back(argument.data());
    pointers.push_back(nullptr);
    int in[2], out[2];
    if (pipe(in) || pipe(out)) quit(@"no pipe");
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, in[0], 0);
    posix_spawn_file_actions_adddup2(&actions, out[1], 1);
    for (int end : {in[0], in[1], out[0], out[1]}) posix_spawn_file_actions_addclose(&actions, end);
    Child child{0, in[1], out[0], nowNs()};
    if (posix_spawn(&child.pid, program.c_str(), &actions, nullptr, pointers.data(), environ)) quit(@"no second process");
    posix_spawn_file_actions_destroy(&actions);
    close(in[0]);
    close(out[1]);
    fcntl(in[1], F_SETFD, FD_CLOEXEC);                     // a later child must not hold the end that stops this one
    fcntl(out[0], F_SETFD, FD_CLOEXEC);
    return child;
}
id collect(const Child &child, NSString *what) {
    close(child.in);
    NSMutableData *data = [NSMutableData new];
    char part[65536];
    for (ssize_t n; (n = read(child.out, part, sizeof part)) > 0;) [data appendBytes:part length:NSUInteger(n)];
    close(child.out);
    int status;
    if (waitpid(child.pid, &status, 0) != child.pid) quit(@"a process is gone");
    if (WIFEXITED(status) && WEXITSTATUS(status) == 3) exit(3);              // it has said which answer was wrong
    if (status) quit([NSString stringWithFormat:@"%@: the second process ended with status %d", what, status]);
    id made = [NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
    if (!made) quit([what stringByAppendingString:@": no report from the second process"]);
    return made;
}
void report(id value) {
    NSData *data = [NSJSONSerialization dataWithJSONObject:value options:0 error:nil];
    fwrite(data.bytes, 1, data.length, stdout);
    fflush(stdout);
}

// ---- first: a new process until the CPU has read the right answer of its first GPU job

// fill: no shader of the program's own. built: from the metallib beside the program. new, seen: from source text that no process has
// compiled before, or that the process before this one has.
int firstHere(const std::string &how, const std::string &tag) {
    const uint64_t entered = nowNs();
    NSMutableDictionary *at = [@{@"entered": @(entered)} mutableCopy];
    const auto stamp = [&](NSString *name) { at[name] = @(nowNs()); };
    device = MTLCreateSystemDefaultDevice();
    if (!device) quit(@"the system has no Metal device");
    queue = [device newCommandQueue];
    stamp(@"device");
    id<MTLBuffer> words = buffer(256);
    id<MTLCommandBuffer> commands;
    if (how == "fill") {
        stamp(@"library");
        stamp(@"pipeline");
        commands = [queue commandBuffer];
        id<MTLBlitCommandEncoder> encoder = [commands blitCommandEncoder];
        [encoder fillBuffer:words range:NSMakeRange(0, 256) value:0x5a];
        [encoder endEncoding];
    } else {
        id<MTLLibrary> made;
        if (how == "built") {
            NSError *error;
            NSString *path = [NSBundle.mainBundle.executablePath.stringByDeletingLastPathComponent stringByAppendingPathComponent:@"kernels.metallib"];
            made = [device newLibraryWithURL:[NSURL fileURLWithPath:path] error:&error];
            if (!made) quit(path, error);
        } else {
            made = compile([NSString stringWithFormat:@"\nkernel void tag%s(device uint *w [[buffer(0)]]) { w[0] = %s; }\n", tag.c_str(), tag.c_str()]);
        }
        stamp(@"library");
        id<MTLComputePipelineState> state = computePipeline(function(@"touch", 0, made));
        stamp(@"pipeline");
        commands = [queue commandBuffer];
        dispatch(commands, state, words, 64);
    }
    [commands commit];
    stamp(@"committed");
    [commands waitUntilCompleted];
    completed(commands);
    const auto *got = static_cast<const uint32_t *>(words.contents);
    size_t bad = 0;
    if (how == "fill") while (bad < 64 && got[bad] == 0x5a5a5a5a) bad++;
    else bad = answers::firstWrongTouch(got, 1, 1);
    if (bad != 64) wrong(@"first GPU use", bad);
    stamp(@"answered");
    report(at);
    return 0;
}

NSDictionary *first(int rounds) {
    NSMutableDictionary *cases = [NSMutableDictionary new];
    uint32_t tag = uint32_t(clock_gettime_nsec_np(CLOCK_REALTIME) / 1000);  // which nothing compiled before had
    for (int i = 0; i < rounds; i++, tag++)
        for (const char *how : {"fill", "built", "new", "seen"}) {
            Child child = start({"--first", how, std::to_string(tag)});
            NSMutableDictionary *at = [collect(child, @"first") mutableCopy];
            at[@"spawned"] = @(child.began);
            at[@"pid"] = @(child.pid);
            NSMutableArray *list = cases[@(how)] ?: (cases[@(how)] = [NSMutableArray new]);
            [list addObject:at];
        }
    return cases;
}

// ---- pipelines: made for the first time, again in this process, and again in another one

void verify(id<MTLComputePipelineState> state, uint32_t seed, id<MTLTexture> white) {
    static id<MTLBuffer> values = buffer(64 * 16), mark = buffer(64 * 4);
    memset(mark.contents, 0, 64 * 4);
    id<MTLCommandBuffer> commands = [queue commandBuffer];
    id<MTLComputeCommandEncoder> encoder = [commands computeCommandEncoder];
    [encoder setComputePipelineState:state];
    [encoder setBuffer:values offset:0 atIndex:0];
    [encoder setBuffer:mark offset:0 atIndex:1];
    [encoder setTexture:white atIndex:0];
    [encoder dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    [encoder endEncoding];
    finish(commands);
    check(@"compute pipeline", @"seededKernel", mark, answers::firstWrongMark(static_cast<const uint32_t *>(mark.contents), 64, seed), 64,
          @{@"seed": @(seed)});
}
void verify(id<MTLRenderPipelineState> state, uint32_t seed, id<MTLTexture> white) {
    static id<MTLBuffer> pixels = buffer(16 * 4 * 16);
    static id<MTLTexture> target = [] {
        MTLTextureDescriptor *descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float width:16 height:4 mipmapped:NO];
        descriptor.usage = MTLTextureUsageRenderTarget;
        descriptor.storageMode = MTLStorageModePrivate;
        return [device newTextureWithDescriptor:descriptor];
    }();
    id<MTLCommandBuffer> commands = [queue commandBuffer];
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:pass];
    [encoder setRenderPipelineState:state];
    [encoder setFragmentTexture:white atIndex:0];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [encoder endEncoding];
    id<MTLBlitCommandEncoder> copy = [commands blitCommandEncoder];
    [copy copyFromTexture:target sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(16, 4, 1)
                 toBuffer:pixels destinationOffset:0 destinationBytesPerRow:16 * 16 destinationBytesPerImage:16 * 16 * 4];
    [copy endEncoding];
    finish(commands);
    // A filter may weigh four white texels to a little less than one: half a unit tells two seeds apart.
    const auto *got = static_cast<const float *>(pixels.contents);
    for (size_t i = 0; i < 16 * 4 * 4; i++)
        if (!(fabsf(got[i] - float(seed & 0xffff)) < 0.5f)) wrong(@"render pipeline", i);
}

id<MTLTexture> whiteImage() {
    MTLTextureDescriptor *descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:64 height:64 mipmapped:NO];
    descriptor.usage = MTLTextureUsageShaderRead;
    descriptor.storageMode = MTLStorageModeShared;
    id<MTLTexture> made = [device newTextureWithDescriptor:descriptor];
    std::vector<uint32_t> white(64 * 64, 0xffffffff);
    [made replaceRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0 withBytes:white.data() bytesPerRow:64 * 4];
    return made;
}

NSDictionary *pipelinesOnce(uint32_t seed, int count) {
    NSMutableDictionary *kinds = [NSMutableDictionary new];
    static id<MTLTexture> white = whiteImage();
    static id<MTLFunction> sheet = function(@"sheet");
    for (bool render : {false, true}) {
        Samples specializing, building;
        for (uint32_t i = 0; i < uint32_t(count); i++) {
            @autoreleasepool {
                const double began = now();
                id<MTLFunction> made = function(render ? @"seeded" : @"seededKernel", seed + i);
                const double specialized = now();
                if (render) {
                    id<MTLRenderPipelineState> state = renderPipeline(sheet, made);
                    building.add(now() - specialized);
                    verify(state, seed + i, white);
                } else {
                    id<MTLComputePipelineState> state = computePipeline(made);
                    building.add(now() - specialized);
                    verify(state, seed + i, white);
                }
                specializing.add(specialized - began);
            }
        }
        kinds[render ? @"render" : @"compute"] = @{@"specialize_us": specializing.values, @"build_us": building.values};
    }
    return kinds;
}

NSDictionary *pipelines(int rounds) {
    const uint32_t seed = uint32_t(clock_gettime_nsec_np(CLOCK_REALTIME) / 1000);   // which nothing compiled before had
    NSDictionary *cold = pipelinesOnce(seed, rounds), *hot = pipelinesOnce(seed, rounds);
    return @{@"seed": @(seed), @"cold": cold, @"hot": hot,
             @"new_process": collect(start({"--pipelines", std::to_string(seed), std::to_string(rounds)}), @"pipelines")};
}

// ---- record: what one more dispatch costs

NSDictionary *record(int rounds) {
    constexpr int count = 2000, warm = 5;
    id<MTLComputePipelineState> touch = computePipeline(function(@"touch"));
    NSMutableDictionary *cases = [NSMutableDictionary new];
    // `independent` goes round 256 places in a serial encoder, as the reference does. Dispatches of the concurrent encoder may overlap,
    // so there each has a place of its own (the reference lets the 257th race with the first).
    const struct {
        NSString *name;
        NSUInteger slots;
        MTLDispatchType type;
    } kinds[] = {{@"dependent", 1, MTLDispatchTypeSerial}, {@"independent", 256, MTLDispatchTypeSerial}, {@"concurrent", count, MTLDispatchTypeConcurrent}};
    for (const auto &kind : kinds) {
        id<MTLBuffer> words = buffer(kind.slots * 256);
        Samples thread, process, gpu;
        for (int i = 0; i < rounds + warm; i++) {
            @autoreleasepool {
                const double cpuBefore = processTime(), before = threadTime();
                id<MTLCommandBuffer> commands = [queue commandBuffer];
                id<MTLComputeCommandEncoder> encoder = [commands computeCommandEncoderWithDispatchType:kind.type];
                [encoder setComputePipelineState:touch];
                [encoder setBuffer:words offset:0 atIndex:0];
                for (int d = 0; d < count; d++) {
                    if (kind.slots > 1) [encoder setBufferOffset:NSUInteger(d) % kind.slots * 256 atIndex:0];
                    [encoder dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
                }
                [encoder endEncoding];
                [commands commit];
                const double recorded = threadTime() - before;
                [commands waitUntilCompleted];
                completed(commands);
                if (i < warm) continue;
                thread.add(recorded / count);
                process.add((processTime() - cpuBefore) / count);
                gpu.add(gpuTime(commands) / count);
            }
        }
        // Every round starts at the first place again.
        const auto *got = static_cast<const uint32_t *>(words.contents);
        size_t bad = 0;
        const uint32_t all = uint32_t(rounds + warm), full = count / kind.slots, extra = count % kind.slots;
        while (bad < kind.slots * 64 && got[bad] == all * (full + (bad / 64 < extra))) bad++;
        check([@"record " stringByAppendingString:kind.name], @"touch", words, bad, kind.slots * 64,
              @{@"slots": @(kind.slots), @"dispatches": @(count), @"rounds": @(all)});
        cases[kind.name] = @{@"dispatches": @(count), @"thread_us": thread.values, @"process_us": process.values, @"gpu_us": gpu.values};
    }
    return cases;
}

// ---- wait: one small job, committed and waited for

NSDictionary *waits(int rounds) {
    id<MTLComputePipelineState> state = computePipeline(function(@"touch"));
    NSMutableDictionary *cases = [NSMutableDictionary new];
    for (useconds_t pause : {0u, 8333u}) {                 // back to back, and once a refresh at 120 Hz
        id<MTLBuffer> words = buffer(256);
        Samples total, encode, commit, begin, busy, wake;
        const int count = pause ? std::max(1, rounds / 10) : rounds;
        const double cpuBefore = processTime();
        for (int i = 0; i < count; i++) {
            @autoreleasepool {
                const double began = now();
                id<MTLCommandBuffer> commands = [queue commandBuffer];
                dispatch(commands, state, words, 64);
                const double recorded = now();
                [commands commit];
                const double committed = now();
                [commands waitUntilCompleted];
                const double ended = now();
                completed(commands);
                total.add(ended - began);
                encode.add(recorded - began);
                commit.add(committed - recorded);
                begin.add(commands.GPUStartTime - recorded);
                busy.add(gpuTime(commands));
                wake.add(ended - commands.GPUEndTime);
            }
            if (pause) usleep(pause);
        }
        const double cpu = (processTime() - cpuBefore) / count;
        const auto *got = static_cast<const uint32_t *>(words.contents);
        check(pause ? @"wait each_refresh" : @"wait back_to_back", @"touch", words, answers::firstWrongTouch(got, 1, uint64_t(count)), 64,
              @{@"slots": @1, @"dispatches": @1, @"rounds": @(count)});
        cases[pause ? @"each_refresh" : @"back_to_back"] =
            @{@"total_us": total.values, @"record_us": encode.values, @"commit_us": commit.values, @"to_gpu_start_us": begin.values,
              @"gpu_us": busy.values, @"gpu_end_to_return_us": wake.values, @"process_cpu_us": us(cpu)};
    }
    return cases;
}

// ---- short: a job of 0.16 ms, alone and beside another process that computes without a break

// The turns that make a job of 4,096 threads last `seconds` on the GPU, from two measured lengths.
uint32_t turnsFor(double seconds, id<MTLComputePipelineState> state, id<MTLBuffer> words) {
    uint32_t count = 4096;
    for (int i = 0; i < 12; i++) {
        double least = 1e9;
        for (int k = 0; k < 3; k++) {
            @autoreleasepool {
                id<MTLCommandBuffer> commands = [queue commandBuffer];
                dispatch(commands, state, words, 4096, &count);
                finish(commands);
                least = std::min(least, knownGpuTime(commands));
            }
        }
        if (fabs(least / seconds - 1) < 0.05) break;
        count = uint32_t(std::clamp(double(count) * std::clamp(seconds / least, 0.1, 10.0), 16.0, 4e9));
    }
    return count;
}

NSArray *times(id<MTLCommandBuffer> commands, uint64_t committed, uint64_t done) {
    return @[@(committed), @(uint64_t(commands.GPUStartTime * 1e9)), @(uint64_t(commands.GPUEndTime * 1e9)), @(done)];
}

// The other process: keeps four jobs in flight until its standard input closes, then reports when each ran.
int computeHere(double seconds) {
    constexpr int depth = 4;
    device = MTLCreateSystemDefaultDevice();
    if (!device) quit(@"the system has no Metal device");
    queue = [device newCommandQueue];
    id<MTLComputePipelineState> state = computePipeline(function(@"turns"));
    id<MTLBuffer> words[depth];
    for (id<MTLBuffer> __strong &one : words) one = buffer(4096 * 4);
    const uint32_t count = turnsFor(seconds, state, words[0]);
    NSMutableArray *jobs = [NSMutableArray new];
    id<MTLCommandBuffer> flight[depth] = {};
    uint64_t committed[depth] = {};
    pollfd input{0, POLLIN, 0};
    bool stop = false;
    for (uint64_t i = 0;; i++) {
        @autoreleasepool {
            const int at = int(i % depth);
            if (flight[at]) {
                [flight[at] waitUntilCompleted];
                completed(flight[at]);
                [jobs addObject:times(flight[at], committed[at], nowNs())];
                const size_t bad = answers::firstWrongTurns(static_cast<const uint32_t *>(words[at].contents), 4096, count);
                if (bad != 4096) wrong(@"long compute", bad);
                flight[at] = nil;
            }
            stop = stop || poll(&input, 1, 0) != 0;        // the other end closed
            if (stop) {
                if (std::none_of(flight, flight + depth, [](id one) { return one != nil; })) break;
                continue;
            }
            flight[at] = [queue commandBuffer];
            dispatch(flight[at], state, words[at], 4096, &count);
            committed[at] = nowNs();
            [flight[at] commit];
            if (i == depth - 1) {                          // all places are taken: the other side may begin
                write(1, "\n", 1);
            }
        }
    }
    report(@{@"pid": @(getpid()), @"turns": @(count), @"in_flight": @(depth), @"jobs": jobs});
    return 0;
}

NSArray *shortJobs(int rounds, uint32_t count, id<MTLComputePipelineState> state) {
    id<MTLBuffer> words = buffer(4096 * 4);
    NSMutableArray *jobs = [NSMutableArray new];
    for (int i = 0; i < rounds; i++) {
        @autoreleasepool {
            memset(words.contents, 0, 4096 * 4);
            id<MTLCommandBuffer> commands = [queue commandBuffer];
            dispatch(commands, state, words, 4096, &count);
            const uint64_t committed = nowNs();
            [commands commit];
            [commands waitUntilCompleted];
            const uint64_t done = nowNs();
            completed(commands);
            const size_t bad = answers::firstWrongTurns(static_cast<const uint32_t *>(words.contents), 4096, count);
            if (bad != 4096) wrong(@"short job", bad);
            [jobs addObject:times(commands, committed, done)];
        }
        usleep(8333);                                      // one a refresh, as something on the screen asks
    }
    check(@"short job", @"turns", words, 4096, 4096, @{@"count": @(count)});
    return jobs;
}

NSDictionary *interactive(int rounds, double shortSeconds, double longSeconds, int clients) {
    id<MTLComputePipelineState> state = computePipeline(function(@"turns"));
    const uint32_t count = turnsFor(shortSeconds, state, buffer(4096 * 4));
    NSArray *alone = shortJobs(rounds, count, state);
    std::vector<Child> others;
    for (int i = 0; i < clients; i++) {
        others.push_back(start({"--compute", std::to_string(longSeconds)}));
        char ready;
        if (read(others.back().out, &ready, 1) != 1) quit(@"the computing process did not start");
    }
    NSArray *beside = shortJobs(rounds, count, state);
    NSMutableArray *reports = [NSMutableArray new];
    for (const Child &child : others) close(child.in);     // all stop at once
    for (Child &child : others) {
        child.in = -1;
        [reports addObject:collect(child, @"long compute")];
    }
    return @{@"fields": @[@"committed_ns", @"gpu_start_ns", @"gpu_end_ns", @"done_ns"], @"turns": @(count), @"wanted_us": us(shortSeconds),
             @"alone": alone, @"beside": beside, @"long": reports};
}

}  // namespace

int main(int argc, char **argv) {
    @autoreleasepool {
        const std::string mode = argc > 1 ? argv[1] : "";
        checked = [NSMutableArray new];
        if (mode == "--first" && argc == 4) return firstHere(argv[2], argv[3]);
        if (mode == "--compute" && argc == 3) return computeHere(atof(argv[2]));
        NSString *out, *run = NSUUID.UUID.UUIDString;
        int rounds = 0, clients = 1;
        double longMs = 200, shortUs = 160;
        std::vector<std::string> sections;
        const auto number = [&](const char *value) {
            char *end;
            const long got = strtol(value, &end, 10);
            if (*end || got < 1 || got > 1000000) quit([NSString stringWithFormat:@"%s is not a count", value]);
            return int(got);
        };
        for (int i = 1; i < argc && mode != "--pipelines"; i++) {
            const std::string argument = argv[i];
            if (argument == "--out" && i + 1 < argc) out = @(argv[++i]);
            else if (argument == "--run" && i + 1 < argc) run = @(argv[++i]);
            else if (argument == "--rounds" && i + 1 < argc) rounds = number(argv[++i]);
            else if (argument == "--long-ms" && i + 1 < argc) longMs = number(argv[++i]);
            else if (argument == "--short-us" && i + 1 < argc) shortUs = number(argv[++i]);
            else if (argument == "--clients" && i + 1 < argc) clients = number(argv[++i]);
            else sections.push_back(argument);
        }
        device = MTLCreateSystemDefaultDevice();
        if (!device) quit(@"the system has no Metal device");
        queue = [device newCommandQueue];
        if (mode == "--pipelines" && argc == 4) {
            report(pipelinesOnce(uint32_t(strtoul(argv[2], nullptr, 10)), number(argv[3])));
            return 0;
        }
        if (!out) quit(@"--out FILE is needed");
        if (sections.empty()) sections = {"first", "pipelines", "record", "wait", "short"};
        const std::vector<std::pair<std::string, std::function<NSDictionary *()>>> known = {
            {"first", [&] { return first(rounds ?: 20); }},
            {"pipelines", [&] { return pipelines(rounds ?: 20); }},
            {"record", [&] { return record(rounds ?: 20); }},
            {"wait", [&] { return waits(rounds ?: 3000); }},
            {"short", [&] { return interactive(rounds ?: 300, shortUs / 1e6, longMs / 1e3, clients); }}};
        for (const std::string &section : sections)
            if (std::none_of(known.begin(), known.end(), [&](const auto &one) { return one.first == section; }))
                quit([NSString stringWithFormat:@"there is no section %s", section.c_str()]);
        NSProcessInfo *info = NSProcessInfo.processInfo;
        NSMutableDictionary *document = [@{
            @"format": @"direct-perf-workload-1", @"run": run, @"pid": @(getpid()), @"device": device.name, @"model": text("hw.model"),
            @"os_build": text("kern.osversion"), @"boot": text("kern.bootsessionuuid"), @"started_ns": @(nowNs()),
            @"options": @{@"rounds": @(rounds), @"long_ms": @(longMs), @"short_us": @(shortUs), @"clients": @(clients)}} mutableCopy];
        const auto state = [&] {
            return @{@"low_power": @(info.lowPowerModeEnabled), @"thermal": @(info.thermalState), @"footprint": @(footprint()),
                     @"metal_allocated": @(device.currentAllocatedSize)};
        };
        document[@"before"] = state();
        NSMutableDictionary *results = [NSMutableDictionary new];
        NSMutableArray *clocks = [NSMutableArray new], *order = [NSMutableArray new];
        for (const std::string &section : sections) {
            [order addObject:@(section.c_str())];
            [clocks addObject:clockCheck()];
            for (const auto &[name, measure] : known)
                if (name == section) results[@(name.c_str())] = measure();
        }
        [clocks addObject:clockCheck()];
        document[@"clock_us"] = clocks;                    // before each section, and after the last
        document[@"order"] = order;
        document[@"sections"] = results;
        document[@"answers"] = checked;
        document[@"after"] = state();
        document[@"ended_ns"] = @(nowNs());
        NSError *error;
        NSData *data = [NSJSONSerialization dataWithJSONObject:document options:NSJSONWritingSortedKeys error:&error];
        if (![data writeToFile:out options:NSDataWritingAtomic error:&error]) quit(out, error);
        printf("%s: %lu answers right\n", out.lastPathComponent.UTF8String, (unsigned long)checked.count);
        return 0;
    }
}
