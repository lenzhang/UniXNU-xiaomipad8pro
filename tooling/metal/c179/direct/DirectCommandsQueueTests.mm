/* SPDX-License-Identifier: MIT */
// Metal command queues of one process, from the plug-in's public classes to the kernel's submission queues
// (DirectCommandsQueueKernel.cpp). The four "fault." cases state what the sister project's conformance cases of those names ask of
// a device (tests/metal/conformance/cases/{Faults,Metal4}.mm); here the hang is the simulated kernel's.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "DirectBundleHost.hpp"
#include "DirectCommandsQueueKernel.hpp"
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>
#include <dlfcn.h>
#include <functional>
#include <set>
#include <stdexcept>
#include <string>
#include <unistd.h>
#include <vector>

@interface NSObject (PluginDevice)
- (instancetype)initWithAcceleratorPort:(mach_port_t)port;
@end

namespace {

void require(bool condition, const std::string& what)
{
    if (!condition)
        throw std::runtime_error(what);
}
template <class Fn>
Fn* symbol(const char* name)
{
    auto* found = reinterpret_cast<Fn*>(dlsym(RTLD_DEFAULT, name));
    require(found, std::string("missing ") + name);
    return found;
}
#define KERNEL(name) (*symbol<decltype(name)>(#name))

id<MTLDevice> device;
id<MTLComputePipelineState> kernel;

std::vector<QueueJob> jobs()
{
    std::vector<QueueJob> all(KERNEL(queueKernelJobs)(nullptr, 0));
    KERNEL(queueKernelJobs)(all.data(), all.size());
    return all;
}
bool settles(const std::function<bool()>& done, unsigned milliseconds = 5000)
{
    for (unsigned i = 0; i < milliseconds; ++i) {
        if (done())
            return true;
        usleep(1000);
    }
    return done();
}
void inFlight(size_t count) { require(settles([&] { return KERNEL(queueKernelInFlight)() == count; }), "jobs reach the ring"); }

struct Outcome {
    std::atomic<unsigned> scheduled{0}, completed{0};
};

// One command buffer and what became of it.
struct Work {
    id<MTLCommandBuffer> commands;
    id<MTLBuffer> source, target;
    std::shared_ptr<Outcome> outcome = std::make_shared<Outcome>();

    explicit Work(id<MTLCommandQueue> queue) : commands([queue commandBuffer])
    {
        auto counts = outcome;
        [commands addScheduledHandler:^(id<MTLCommandBuffer>) { ++counts->scheduled; }];
        [commands addCompletedHandler:^(id<MTLCommandBuffer>) { ++counts->completed; }];
        source = [device newBufferWithLength:4096 options:MTLResourceStorageModeShared];
        target = [device newBufferWithLength:4096 options:MTLResourceStorageModeShared];
        memset(source.contents, 0x42, 4096);
    }
    Work& blit(id<MTLFence> update = nil, id<MTLFence> wait = nil)
    {
        auto encoder = [commands blitCommandEncoder];
        if (wait)
            [encoder waitForFence:wait];
        [encoder copyFromBuffer:source sourceOffset:0 toBuffer:target destinationOffset:0 size:4096];
        if (update)
            [encoder updateFence:update];
        [encoder endEncoding];
        return *this;
    }
    Work& compute()
    {
        auto encoder = [commands computeCommandEncoder];
        [encoder setComputePipelineState:kernel];
        [encoder setBuffer:target offset:0 atIndex:0];
        [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [encoder endEncoding];
        return *this;
    }
    Work& render()
    {
        auto* descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                              width:64 height:64 mipmapped:NO];
        descriptor.storageMode = MTLStorageModePrivate;
        descriptor.usage = MTLTextureUsageRenderTarget;
        auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = [device newTextureWithDescriptor:descriptor];
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        [[commands renderCommandEncoderWithDescriptor:pass] endEncoding];
        return *this;
    }
    Work& commit()
    {
        [commands commit];
        return *this;
    }
    bool copied() const { return !memcmp(source.contents, target.contents, 4096); }
    void ends(MTLCommandBufferStatus status, const std::string& what)
    {
        [commands waitUntilCompleted];
        require(commands.status == status, what + ": status " + std::to_string(commands.status) + ", " +
                (commands.error.localizedDescription.UTF8String ?: "no error"));
        require((commands.error != nil) == (status == MTLCommandBufferStatusError), what + ": its error");
        require(settles([&] { return outcome->completed == 1; }), what + ": its completed handler");
        usleep(2000);
        require(outcome->completed == 1 && outcome->scheduled == 1, what + ": each handler once");
    }
    void completes(const std::string& what) { ends(MTLCommandBufferStatusCompleted, what); }
    void fails(const std::string& what) { ends(MTLCommandBufferStatusError, what); }
};

// The donor's works(): a small job on a new queue.
void works()
{
    Work small([device newCommandQueue]);
    small.blit().commit().completes("a new queue's work");
    require(small.copied(), "a new queue's bytes");
}

void identity()
{
    id<MTLCommandQueue> queues[] = {[device newCommandQueue], [device newCommandQueue]};
    std::set<uint64_t> ids[2];
    KERNEL(queueKernelHold)(true);
    std::vector<Work> all;
    for (unsigned i = 0; i < 4; ++i) {
        auto& work = all.emplace_back(queues[i & 1]);
        (i < 2 ? work.blit() : work.render()).commit();
        inFlight(i + 1);
        ids[i & 1].insert(jobs().back().queue);
    }
    KERNEL(queueKernelHold)(false); // the worker lets render work finish before a compute job
    for (unsigned i = 0; i < 2; ++i) {
        const auto before = jobs().size();
        all.emplace_back(queues[i]).compute().commit().completes("a compute buffer");
        require(jobs().size() == before + 1, "a compute job");
        ids[i].insert(jobs().back().queue);
    }
    for (auto& work : all)
        work.completes("a queue's buffer");
    require(ids[0].size() == 1 && ids[1].size() == 1, "a queue's blit, render and compute jobs have one id");
    require(*ids[0].begin() != *ids[1].begin(), "two command queues, two kernel queues");
    require(*ids[0].begin() && *ids[1].begin(), "neither is the connection's own");
}

void siblingRecovery()
{
    id<MTLCommandQueue> a = [device newCommandQueue], b = [device newCommandQueue];
    KERNEL(queueKernelHold)(true);
    KERNEL(queueKernelHang)();
    Work hung(a), sibling(b), behind(a), later(b);
    hung.blit().commit();
    inFlight(1);
    sibling.blit().commit();
    inFlight(2);
    behind.blit().commit();
    inFlight(3);
    later.render().commit();
    inFlight(4);
    KERNEL(queueKernelHold)(false);
    hung.fails("the hung buffer");
    behind.fails("the buffer behind it on its queue");
    sibling.completes("the other queue's buffer");
    later.completes("the other queue's next buffer");
    require(sibling.copied(), "the other queue's bytes");
    Work again(a);
    again.blit().commit().completes("the failed queue's next buffer");
    require(again.copied(), "the failed queue's next bytes");
}

void failedProducer()
{
    id<MTLCommandQueue> a = [device newCommandQueue], b = [device newCommandQueue];
    // A shared event, committed first by the consumer.
    {
        auto event = [device newSharedEvent];
        Work consumer(b), producer(a);
        [consumer.commands encodeWaitForEvent:event value:9];
        consumer.blit().commit();
        KERNEL(queueKernelHang)();
        producer.blit();
        [producer.commands encodeSignalEvent:event value:9];
        producer.commit();
        producer.fails("the producer");
        const auto began = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        consumer.completes("the consumer of its event");
        require(consumer.copied() && event.signaledValue == 9, "the event is signalled all the same");
        require(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - began < 1000000000, "without waiting for a time limit");
    }
    // A fence.
    {
        auto fence = [device newFence];
        KERNEL(queueKernelHold)(true);
        KERNEL(queueKernelHang)();
        Work producer(a), consumer(b);
        producer.blit(fence).commit();
        inFlight(1);
        consumer.blit(nil, fence).commit();
        usleep(20000);
        KERNEL(queueKernelHold)(false);
        producer.fails("the producer of a fence");
        consumer.completes("the consumer of its fence");
        require(consumer.copied(), "the consumer's bytes");
    }
}

void releasedQueue()
{
    Work sibling([device newCommandQueue]);
    std::unique_ptr<Work> last;
    __weak id<MTLCommandQueue> gone;
    @autoreleasepool {
        id<MTLCommandQueue> queue = [device newCommandQueue];
        gone = queue;
        KERNEL(queueKernelHold)(true);
        KERNEL(queueKernelHang)();
        last = std::make_unique<Work>(queue);
        last->blit().commit();
        inFlight(1);
    }
    sibling.blit().commit();
    inFlight(2);
    KERNEL(queueKernelHold)(false);
    last->fails("a released queue's buffer");
    sibling.completes("the sibling");
    last.reset();
    require(settles([&] { return gone == nil; }), "the queue goes with its last buffer");
    works();
}

void manyQueues()
{
    for (unsigned i = 0; i < 64; ++i) @autoreleasepool {
        works();
    }
    // More queues at once than the kernel has.
    std::vector<Work> all;
    for (unsigned i = 0; i < 12; ++i) {
        auto& work = all.emplace_back([device newCommandQueue]);
        work.blit().commit();
    }
    for (auto& work : all) {
        work.completes("one of twelve queues");
        require(work.copied(), "its bytes");
    }
}

void endlessKernel()
{
    auto event = [device newSharedEvent];
    KERNEL(queueKernelHang)();
    Work hung([device newCommandQueue]);
    hung.compute();
    [hung.commands encodeSignalEvent:event value:9];
    hung.commit().fails("the endless kernel");
    require([hung.commands.error.domain isEqualToString:MTLCommandBufferErrorDomain], "the error's domain");
    require([event waitUntilSignaledValue:9 timeoutMS:2000], "its event is never signalled");
    works();
}

void bystanders()
{
    // Small jobs all along on their own queue, in the ring before and behind each of twenty hangs of another.
    id<MTLCommandQueue> hangs = [device newCommandQueue], own = [device newCommandQueue];
    for (unsigned i = 0; i < 20; ++i) @autoreleasepool {
        Work before(own), victim(hangs), after(own);
        KERNEL(queueKernelHold)(true);
        before.blit().commit();
        inFlight(1);
        KERNEL(queueKernelHang)();
        victim.blit().commit();
        inFlight(2);
        after.blit().commit();
        inFlight(3);
        KERNEL(queueKernelHold)(false);
        before.completes("the bystander's job before the hang");
        victim.fails("the hung job");
        after.completes("the bystander's job behind the hang");
        require(before.copied() && after.copied(), "the bystander's bytes");
    }
}

void wildPointer()
{
    // A context fault ends in the same recovery: the buffer fails with an error, and the device goes on.
    KERNEL(queueKernelHang)();
    Work wild([device newCommandQueue]);
    wild.compute().commit().fails("the wild write");
    works();
}

void metal4Feedback()
{
    if (@available(macOS 26.0, *)) {
        id<MTL4CommandQueue> queue = [device newMTL4CommandQueue];
        id<MTLCommandQueue> classic = [device newCommandQueue];
        require(queue != nil, "a Metal 4 queue");
        struct Feedback {
            NSError* __strong error = nil;
            std::atomic<unsigned> count{0};
        };
        const auto commit = [&](id<MTLBuffer> from, id<MTLBuffer> to) {
            auto result = std::make_shared<Feedback>();
            id<MTL4CommandBuffer> buffer = [device newCommandBuffer];
            [buffer beginCommandBufferWithAllocator:[device newCommandAllocator]];
            auto encoder = [buffer computeCommandEncoder];
            [encoder copyFromBuffer:from sourceOffset:0 toBuffer:to destinationOffset:0 size:4096];
            [encoder endEncoding];
            [buffer endCommandBuffer];
            auto* options = [MTL4CommitOptions new];
            [options addFeedbackHandler:^(id<MTL4CommitFeedback> feedback) {
                result->error = feedback.error;
                ++result->count;
            }];
            [queue commit:&buffer count:1 options:options];
            return result;
        };
        const auto memory = [&](int value) {
            auto buffer = [device newBufferWithLength:4096 options:MTLResourceStorageModeShared];
            memset(buffer.contents, value, 4096);
            return buffer;
        };
        auto event = [device newSharedEvent];
        auto from = memory(0x33), lost = memory(0), to = memory(0);
        KERNEL(queueKernelHold)(true);
        KERNEL(queueKernelHang)();
        auto failed = commit(from, lost);
        [queue signalEvent:event value:3];
        inFlight(1);
        const auto id4 = jobs().back().queue;
        Work sibling(classic);
        sibling.blit().commit();
        inFlight(2);
        const auto id = jobs().back().queue;
        KERNEL(queueKernelHold)(false);
        require(settles([&] { return failed->count == 1; }) && failed->error, "the failed commit's feedback has the error");
        sibling.completes("the classic queue beside it");
        require(sibling.copied(), "the classic queue's bytes");
        require([event waitUntilSignaledValue:3 timeoutMS:2000], "the queue's signal behind the failed commit");
        auto next = commit(from, to);
        require(settles([&] { return next->count == 1; }) && !next->error, "the next commit is not affected");
        require(!memcmp(from.contents, to.contents, 4096), "the next commit's bytes");
        usleep(2000);
        require(failed->count == 1 && next->count == 1, "each commit's feedback comes once");
        require(id && id4 && id != id4, "a Metal 4 queue has a kernel queue of its own");
    }
}

} // namespace

int main(int argc, char** argv)
{
    const std::pair<const char*, void (*)()> cases[] = {
        {"identity", identity}, {"sibling-recovery", siblingRecovery}, {"failed-producer", failedProducer},
        {"released-queue", releasedQueue}, {"many-queues", manyQueues}, {"fault.endless-kernel", endlessKernel},
        {"fault.bystanders-live-on", bystanders}, {"fault.wild-pointer", wildPointer},
        {"fault.metal4-feedback", metal4Feedback},
    };
    if (argc == 2 && std::string(argv[1]) == "--list") {
        for (const auto& [name, run] : cases)
            puts(name);
        return 0;
    }
    if (argc != 4)
        return fprintf(stderr, "usage: %s BUNDLE KERNEL.metallib CASE | --list\n", argv[0]), 2;
    @autoreleasepool {
        try {
            // A coherent client window, as on the A830: render and blit jobs stay in flight behind the worker.
            KERNEL(piano_phase3_host_setup)(DirectHostMode::coherent_benchmark);
            NSString* executable = [@(argv[1]) stringByAppendingPathComponent:@"Contents/MacOS/NativeAdrenoMetal"];
            require(dlopen(executable.fileSystemRepresentation, RTLD_LOCAL | RTLD_NOW), dlerror() ?: "the plug-in");
            device = [[NSClassFromString(@"NativeAdrenoMetalDevice") alloc] initWithAcceleratorPort:hostService];
            require(device != nil, "the device");
            NSError* error = nil;
            auto library = [device newLibraryWithURL:[NSURL fileURLWithPath:@(argv[2])] error:&error];
            kernel = [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"run"] error:&error];
            require(kernel != nil, error.localizedDescription.UTF8String ?: "the kernel");
            for (const auto& [name, run] : cases)
                if (!strcmp(name, argv[3])) {
                    run();
                    printf("PASS %s\n", name);
                    fflush(stdout);
                    _exit(0);
                }
            fprintf(stderr, "no case %s\n", argv[3]);
        } catch (const std::exception& error) {
            printf("FAIL %s: %s\n", argv[3], error.what());
            fflush(stdout);
        }
    }
    _exit(1);
}
