// SPDX-License-Identifier: MIT
// The real GPU fence and its interrupt behind the replay's C calls, in a library of its own.
#include "../../PianoA830/adreno830/tests/A830HostSched.cpp"
#include "../../PianoA830/adreno830/tests/A830FakeGpu.h"
#include "A830Fence.h"
#include "A830FrameTrace.h"
#include "A830Irq.h"
#if __has_include("NativeAdrenoFenceLine.h")   // one line of fences over several GPU rings: here all on the first
#include "NativeAdrenoFenceLine.h"
#define FENCE_LINE 1
#endif
#define EXPORT extern "C" __attribute__((visibility("default")))
static struct {
    FakeGpu gpu;
    uint32_t memptrs[1024]{};
#if FENCE_LINE
    NativeAdrenoFenceLine line;
#endif
    A830Fence fence;
    A830Irq irq;
} gpu;
EXPORT void replayGpuStart(uint32_t lastFence,void (*sink)(uint32_t,uint32_t,uint32_t,uint32_t))
{
    a830HostManualCalls(true);
    gpu.gpu.mask=A8XX_INT_MASK;
    gGic.level=[](uint32_t) {return gpu.gpu.asserted();};
    gpu.memptrs[1]=lastFence;
    A830FenceConfig fence{};
    fence.memptrs=gpu.memptrs;fence.irq=&gpu.irq;
#if FENCE_LINE
    gpu.line.bind(0,&gpu.memptrs[1]);gpu.line.seed(lastFence);
    fence.line=&gpu.line;
#endif
    CHECK(gpu.fence.start(fence)==kIOReturnSuccess);
    gpu.fence.stopWatchdog();
    A830IrqConfig irq{};
    irq.gpu=gpu.gpu.mmio();irq.fence=&gpu.fence;
    CHECK(gpu.irq.start(irq)==kIOReturnSuccess && gpu.irq.attach(A830_IRQ_GPU)==kIOReturnSuccess);
    a830TraceSink=sink;
}
EXPORT void replayGpuSubmit(uint32_t seq)
{
#if FENCE_LINE
    CHECK(gpu.line.issue()==seq);
    gpu.line.placed(seq,0,seq);
#endif
    A830Fence::ringStamp(&gpu.fence,seq,0);
}
EXPORT void replayGpuRetire(uint32_t seq)
{
    gpu.memptrs[1]=seq;
    gpu.gpu.raise(A8XX_RBBM_INT_0_CP_CACHE_FLUSH_TS);
    gGic.deliver(A830_IRQ_GPU);
    a830HostRunCalls(true);
}
