/* SPDX-License-Identifier: MIT */
/* The kernel half of the NativeAdreno stack on the host: the real GPU context bring-up (a permissive software SMMU programmer over a
 * register array), VM, ring, submit object and user-client core over the authored memory doubles, with a software "CP" that retires
 * every submission at once, on whichever of the four rings, and goes to another ring when asked. It runs no shader and touches no hardware; it exists so the Turnip darwin backend can be driven through
 * a real Vulkan instance before the userspace side ever runs on the device. Narrow C interface for the IOKit shim translation unit.
 * HOSTSIM_GPU=a830 (IMPLEMENTATION_PLAN 2.2, docs/inputs/userspace/patches/adreno830-hostsim-a830.diff) selects the A830 device
 * facts of ARCHITECTURE 6.4 {0x44050001, 12 MiB GMEM at 0x4000000, UCHE trap 0x1FFFFFFFFF000, VA 0x20000000 + 0xE0000000, HBB 16,
 * swizzle 6, macrotile 1, UBWC 5, ClientIova}, the 4 GiB aperture with slot 0's window (0x20000000 + 0x60000000, as the kernel
 * gives the render server), IDR2.OAS 36 and the GMU always-on counter; anything else (the default) keeps the A740 facts and the
 * 2 GiB aperture, so the a740 run is unchanged. Submissions take the kernel's path: a caller with nothing in flight whose
 * submission finds the ring full sleeps (here without the service lock) and submits again, never seeing the internal retry. */
#define task_t host_mach_task_t
#include <mach/mach.h>
#include <mach/mach_vm.h>
#undef task_t
#undef VM_LEDGER_FLAG_FROM_KERNEL
#include "XnuMemoryFixture.h"
#include "NativeAdrenoGpuContext.h"
#include "A830HostSched.h"
#include "A830Regs.h"
#include "A830Rings.h"
#include "NativeAdrenoFenceSeq.h"
#include "NativeAdrenoFrameLedger.h"
#include "NativeAdrenoUserClient.h"
#include "NativeAdrenoPublish.h"
#include "NativeAdrenoProgress.h"
#include "Adreno830Status.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <atomic>
#include <mutex>

IOReturn NativeAdrenoQueryCpu4K(NativeAdrenoCpuState *state) {*state={};return kIOReturnSuccess;}
IOReturn NativeAdrenoMaintainOwnedPages(void *,size_t,NativeAdrenoCacheOperation) {return kIOReturnSuccess;}
/* The kernel's process query the user client records with each import (BSD proc_selfpid). */
extern "C" int proc_selfpid(void);
extern "C" int proc_selfpid(void) {return 100;}
extern "C" {
volatile uint32_t adreno830_ext_inflight=0,adreno830_gap_jobs_peak=0;
NativeAdrenoFrameLedger native_adreno_frame_ledger;
}
NativeAdrenoFrameLedger native_adreno_frame_ledger;   /* Adreno830Status.cpp's, which is not linked here */

namespace {
constexpr size_t kSmmuBytes=0x40000;
alignas(8) uint32_t mmio[kSmmuBytes/4];
int sread32(void *,size_t at,uint32_t *v) {*v=mmio[at/4];return 0;}
int sread64(void *,size_t at,uint64_t *v) {std::memcpy(v,mmio+at/4,8);return 0;}
int swrite32(void *,size_t at,uint32_t v) {
    if((at&0xfff)==0x58 && at>=0x20000) {mmio[at/4]&=~v;return 0;}   /* context FSR is write-one-to-clear */
    if((at&0xfff)==0x7f0 && at>=0x20000)return 0;                     /* TLBSYNC: completes at once (TLBSTATUS stays 0) */
    mmio[at/4]=v;return 0;
}
int swrite64(void *,size_t at,uint64_t v) {std::memcpy(mmio+at/4,&v,8);return 0;}
int sbarrier(void *) {return 0;}
const ArmSmmu4KIo smmuIo{nullptr,kSmmuBytes,sread32,sread64,swrite32,swrite64,sbarrier};
/* A permissive programmer: the bank takes the kit's image as is, the routes are what was asked (the host has no hypervisor). */
IOReturn pclaim(void *,unsigned,const ArmSmmu4KStream *) {return kIOReturnSuccess;}
IOReturn pprogram(void *,unsigned bank,const ArmSmmu4KContextImage *image,uint64_t ttbr1,NativeAdrenoSmmuProgramReport *report)
{
    *report={};report->want=*image;report->want.ttbr1=ttbr1;report->got=report->want;report->step=14;
    report->context_offset=0x20000+uint64_t(bank)*0x1000;
    return kIOReturnSuccess;
}
IOReturn proute(void *,unsigned,const ArmSmmu4KStream *) {return kIOReturnSuccess;}
IOReturn pverify(void *,unsigned,const ArmSmmu4KStream *,size_t) {return kIOReturnSuccess;}
IOReturn pfault(void *,unsigned,const ArmSmmu4KStream *,size_t) {return kIOReturnSuccess;}
IOReturn pdisable(void *,unsigned) {return kIOReturnSuccess;}

bool a830()
{
    static const int chosen=[] {const char *gpu=std::getenv("HOSTSIM_GPU");return gpu && !std::strcmp(gpu,"a830")?1:0;}();
    return chosen!=0;
}
/* UniXNU-piano (2026-11-12): HOSTSIM_VA=16 (a830 only): the 16 GiB aperture (pagani-gpu-va 16: a 34-bit input) and its client window
 * table, instead of the 4 GiB one. With ADRENO830_MACOS neither exists (2026-12-23, W-091): the connections' places cut the SMMU's whole
 * 48-bit input (NativeAdrenoPlaceMap), and the setting changes nothing. */
bool va16()
{
    static const int chosen=[] {const char *va=std::getenv("HOSTSIM_VA");return va && !std::strcmp(va,"16")?1:0;}();
    return a830() && chosen!=0;
}
/* UniXNU-piano: HOSTSIM_RT=1 (a830 only): the device facts carry NativeAdrenoDeviceRaytracing, as Adreno830Start.cpp publishes it
 * when the saved SW fuse's raytracing bit is set. Unset, the bit is clear: the fuse-set and the fused-out A830 are both the host's. */
bool raytracing()
{
    static const int chosen=[] {const char *rt=std::getenv("HOSTSIM_RT");return rt && !std::strcmp(rt,"1")?1:0;}();
    return a830() && chosen!=0;
}

/* Software CP: whatever is on the ring it is on is over at once, unless a test holds completions. Asked to go to another ring it is there
 * with the next look. The fence can start near a sequence boundary. */
NativeAdrenoGpuContext *context;
NativeAdrenoGpuBuffer buffers[GpuBufferCount];
A830Rings rings;
NativeAdrenoSubmit execbuf;
bool attached=false;
unsigned loaded=0;
uint64_t firstFence=0;                                /* the line's sequence before the first job */
uint32_t switchControl=0;
uint64_t restoreAt=0;
std::atomic<bool> holdCompletion{false};
std::recursive_mutex serviceLock;
unsigned calls[32]={},successes[32]={};
uint32_t faultRemaining[32]={};
IOReturn faultStatus[32]={};
uint64_t lastMapIova=0;
void completeIfReleased() {
    if(holdCompletion.load(std::memory_order_acquire) || !attached)return;
    auto *memptrs=static_cast<uint32_t *>(const_cast<void *>(buffers[GpuBufferMemptrs+loaded].cpu));
    memptrs[0]=rings[loaded].writeIndex();
    memptrs[3]=rings[loaded].lastSubmitted();
    __atomic_store_n(&memptrs[1],memptrs[3],__ATOMIC_RELEASE);
}
int cwrite(void *,uint32_t reg,uint32_t v) {
    if(reg==A8XX_CP_CONTEXT_SWITCH_PRIV_NON_SECURE_RESTORE_ADDR)restoreAt=restoreAt>>32<<32|v;
    if(reg==A8XX_CP_CONTEXT_SWITCH_PRIV_NON_SECURE_RESTORE_ADDR+1)restoreAt=uint32_t(restoreAt)|uint64_t(v)<<32;
    if(reg==A8XX_CP_CONTEXT_SWITCH_CNTL) {
        for(unsigned ring=0;ring<A830Rings::Count;++ring)if(buffers[GpuBufferRecord+ring].iova==restoreAt)loaded=ring;
        switchControl=v&~(A8XX_CP_CONTEXT_SWITCH_CNTL_STOP|A8XX_CP_CONTEXT_SWITCH_CNTL_BUSY);
    }
    return 0;
}
int cread(void *,uint32_t reg,uint32_t *v) {*v=reg==A8XX_CP_CONTEXT_SWITCH_CNTL?switchControl:0;return 0;}
int cbarrier(void *) {return 0;}
int cpublish(void *,const volatile uint32_t *,size_t) {return 0;}
int cacquire(void *,volatile uint32_t *,size_t) {return 0;}
uint64_t cnow(void *) {
    return uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}
/* What the driver does at a fence or at the end of a switch, until nothing more comes of it. */
void interrupts() {
    if(!attached)return;
    for(unsigned i=0;i<=NativeAdrenoSubmitJobs;++i) {
        const uint32_t before=rings.retired();
        completeIfReleased();
        rings.look();
        (void)a830HostRunCalls(false);
        (void)execbuf.retireCompleted();
        if(rings.retired()==before && rings.submitted()==before)break;
    }
}
/* The kernel's idle hook sleeps until the next GPU interrupt: here a short sleep, after which a released CP completes. */
int cidle(void *) {std::this_thread::sleep_for(std::chrono::microseconds(50));interrupts();return 0;}
/* The counter that jobs write, 19.2 MHz. */
IOReturn timeread(const void *,uint64_t *value) {static uint64_t ticks=1000;*value=ticks+=1000;return kIOReturnSuccess;}
const NativeAdrenoAbiDeviceInfo infoA740={0x43050a01u,3u<<20,0x1000000ull,0x1fffffffff000ull,0x20000000ull,0x60000000ull,
    16,6,1,4,NativeAdrenoDeviceClientIova,0};
/* The A830 (gen8_0_1, SM8750) facts the kernel reports: 12 MiB GMEM (KGSL gen8_0_1 .gmem_size, msm a8xx_catalog .gmem), GMEM base at
 * the KGSL 64 MiB alignment, UCHE trap base, the 4 GiB aperture's client VA, highest bank bit 16, swizzle levels 2+3, 8-channel
 * macrotiles, UBWC 5. */
const NativeAdrenoAbiDeviceInfo infoA830={0x44050001u,12u<<20,0x4000000ull,0x1fffffffff000ull,0x20000000ull,0xE0000000ull,
    16,6,1,5,NativeAdrenoDeviceClientIova,0};
/* UniXNU-piano: the same facts with the 16 GiB aperture's client VA (HOSTSIM_VA=16). */
const NativeAdrenoAbiDeviceInfo infoA830Va16={0x44050001u,12u<<20,0x4000000ull,0x1fffffffff000ull,0x20000000ull,0x3E0000000ull,
    16,6,1,5,NativeAdrenoDeviceClientIova,0};
#ifdef ADRENO830_MACOS
/* The facts piano's kernel reports: the SMMU's whole 48-bit input (Adreno830Start.cpp stageMetal). */
constexpr uint64_t va48=(UINT64_C(1)<<48)-0x20000000ull;
const NativeAdrenoAbiDeviceInfo infoA830Va48={0x44050001u,12u<<20,0x4000000ull,0x1fffffffff000ull,0x20000000ull,va48,
    16,6,1,5,NativeAdrenoDeviceClientIova,0};
const NativeAdrenoAbiDeviceInfo infoA830Va48Rt={0x44050001u,12u<<20,0x4000000ull,0x1fffffffff000ull,0x20000000ull,va48,
    16,6,1,5,NativeAdrenoDeviceClientIova|NativeAdrenoDeviceRaytracing,0};
#endif
/* UniXNU-piano: the same two facts with the raytracing flag (HOSTSIM_RT=1): the fuse bit the kernel saved, nothing else changes. */
const NativeAdrenoAbiDeviceInfo infoA830Rt={0x44050001u,12u<<20,0x4000000ull,0x1fffffffff000ull,0x20000000ull,0xE0000000ull,
    16,6,1,5,NativeAdrenoDeviceClientIova|NativeAdrenoDeviceRaytracing,0};
const NativeAdrenoAbiDeviceInfo infoA830Va16Rt={0x44050001u,12u<<20,0x4000000ull,0x1fffffffff000ull,0x20000000ull,0x3E0000000ull,
    16,6,1,5,NativeAdrenoDeviceClientIova|NativeAdrenoDeviceRaytracing,0};
const NativeAdrenoAbiDeviceInfo &deviceInfoA830() {
#ifdef ADRENO830_MACOS
    return raytracing()?infoA830Va48Rt:infoA830Va48;
#endif
    if(raytracing())return va16()?infoA830Va16Rt:infoA830Rt;
    return va16()?infoA830Va16:infoA830;
}
/* UniXNU-piano: the successful BoAllocs' and BoImports' bytes, all and the largest, for the plugin's host checks of large resources. */
uint64_t allocBytes=0,allocLargest=0,importLargest=0;
const NativeAdrenoRingIo ringio{nullptr,cwrite,cread,cbarrier,nullptr,nullptr,nullptr};
const NativeAdrenoRingCache ringcache{nullptr,cpublish,cacquire};
const NativeAdrenoRingClock clock_{nullptr,cnow,cidle};

NativeAdrenoUserClient client;
NativeAdrenoPinTable pin_table;
bool preparing_pins=false;

/* The plugin's checks import the host's own IOSurfaces. There is no kernel IOSurface here to hold a locker: any id is accepted. The
 * wait itself is tested in test_surfacesync.cpp. */
const NativeAdrenoSurfaceOps surface_ops{
    [](uint32_t,uint64_t,void *,void **surface) {static char any;*surface=&any;return IOReturn(kIOReturnSuccess);},
    [](void *,uint64_t,NativeAdrenoGpuBudget *,NativeAdrenoGpuBudget::For,bool) {return true;},[](void *) {},   /* no budget here */
    [](void *,uint32_t,bool,uint32_t) {},[](void *) {}};
/* A connection's status and its progress page. A closed one stays: its client may still have the page mapped. */
struct Connection {NativeAdrenoStatus status;NativeAdrenoProgressPage page;};
Connection *connection=nullptr;
bool built=false,opened=false;
unsigned opens=0;

bool build() {
    if(built)return true;
    /* HOSTSIM_SCATTER=1: non-contiguous BOs come back one physical page per span, as on the device (int-070's bridge ran out of
     * device memory there while the contiguous host model passed). */
    if(const char *scatter=std::getenv("HOSTSIM_SCATTER");scatter && *scatter=='1')fixture.mode=ScatterUnlessContiguous;
    /* HOSTSIM_CONTIGUOUS_MAX=<bytes>: larger physically contiguous allocations fail, so they fall back to scattered pages. */
    if(const char *limit=std::getenv("HOSTSIM_CONTIGUOUS_MAX"))fixture.contiguous_limit=std::strtoull(limit,nullptr,0);
    std::memset(mmio,0,sizeof(mmio));
    /* SM8750's GPU SMMU identity (IDR0 0x4C017E18, IDR1 0x40000016, IDR2 0x5511: 36-bit output) for a830; the A740 run keeps 40 bits. */
    mmio[0]=0x002f0406;mmio[0x20/4]=0x4c017e18;mmio[0x24/4]=0x40000016;mmio[0x28/4]=a830()?0x5511:0x1433;
    for(unsigned i=0;i<24;++i)mmio[(0xc00+4*i)/4]=0x20000;
    static const NativeAdrenoSmmuProgrammer programmer{nullptr,&smmuIo,mmio[0x20/4],mmio[0x24/4],mmio[0x28/4],
        pclaim,pprogram,proute,pverify,pfault,pdisable};
    context=new NativeAdrenoGpuContext;
    NativeAdrenoGpuContextConfig config{};
    config.programmer=&programmer;
    config.bank=0;config.asid=1;config.slot=0;config.lpac_slot=3;config.sid=0;config.lpac_sid=1;
    config.output_bits=0;config.aperture_gib=va16()?16:a830()?4:2;
    config.paged=a830();
    NativeAdrenoGmuContextReport report;
    const IOReturn up=context->bringUp(config,nullptr,&report);
    if(up!=kIOReturnSuccess) {std::fprintf(stderr,"host gpu: context bring-up failed %d at step %u\n",up,report.step);return false;}
    a830HostManualCalls(true);                         /* interrupts() runs them: nothing here has a thread of its own */
    static std::vector<uint32_t> packets(NativeAdrenoSubmitReplayStoreWords);
    if(context->buffers(buffers)!=kIOReturnSuccess || rings.attach(ringio,ringcache,buffers,context->ttbr0())!=kIOReturnSuccess) {
        std::fprintf(stderr,"host gpu: ring attach failed\n");return false;
    }
    context->vm()->setFenceSource(&execbuf.line());
    if(execbuf.attachReplayStore(packets.data(),packets.size())!=kIOReturnSuccess || execbuf.attach(context->vm(),&rings)!=kIOReturnSuccess) {
        std::fprintf(stderr,"host gpu: submit attach failed\n");return false;
    }
    rings.restart();
    attached=true;
    execbuf.enableSurfaceGeneration();
    if(const char *start=std::getenv("HOSTSIM_FENCE_START"))execbuf.line().seed(std::strtoul(start,nullptr,0));
    firstFence=execbuf.line().issuedSequence();
    built=true;
    return true;
}
IOReturn translate(IOReturn status) {return status;}
}

extern "C" {
/* Return codes are the fixture's IOReturn values; the shim translates them. */
int host_gpu_open() {
    std::lock_guard<std::recursive_mutex> guard(serviceLock);
    if(!build() || opened)return kIOReturnBusy;
#ifdef ADRENO830_MACOS
    const uint32_t input_bits=a830()?context->inputBits():31;
#else
    const uint32_t input_bits=va16()?34:a830()?32:31;   /* UniXNU-piano: the 16 GiB aperture's 34 bits */
#endif
    /* HOSTSIM_SLOT=<n> (a830 only): the connection is mounted as NativeAdrenoPublish.cpp mounts a client in place n, with that place's
     * window: of the 4 GiB table, 4 is an app's 124 MiB small window, 1 a large client's 352 MiB (AdrenoMetal
     * bridge/texture_atlas_host.mm); with ADRENO830_MACOS every place but 0 is 10 GiB. Unset or 0: the render server's slot 0, as before. */
    unsigned slot=[] {const char *s=std::getenv("HOSTSIM_SLOT");return s?unsigned(std::strtoul(s,nullptr,0)):0u;}();
    /* UniXNU-piano: HOSTSIM_SLOT_REOPEN=<n>: every open after the first is mounted in slot n instead, as when a process's device
     * connection lands in another slot than its enumeration probe's did (run attend4: BoMap BadArgument outside the window). */
    if(const char *s=std::getenv("HOSTSIM_SLOT_REOPEN");s && opens)slot=unsigned(std::strtoul(s,nullptr,0));
    ++opens;
    const auto &info=deviceInfoA830();
    const NativeAdrenoPlaceMap places(info.va_start+info.va_size);
    IOReturn st=client.open(NativeAdrenoAbiVersion,context->vm(),&execbuf,input_bits,context->outputBits(),
        NativeAdrenoClientMaxObjects);
    if(st) {std::fprintf(stderr,"host gpu: client open failed %d\n",st);return kIOReturnNotReady;}
    std::setvbuf(stderr,nullptr,_IONBF,0);
    client.attachTimestamp({nullptr,timeread});
    client.setSurfaceOps(&surface_ops);
    if(a830()) {
        /* The render server's slot of the kernel (ARCHITECTURE 6.2): its window is the VA GetDeviceInfo reports. */
        client.attachDeviceInfo(&info);
        const NativeAdrenoClientWindow window=places.window(slot);
        if(!window.bytes) {
            std::fprintf(stderr,"host gpu: slot %u has no window\n",slot);client.releaseAll(&clock_,0);return kIOReturnNotReady;
        }

        if(slot)std::fprintf(stderr,"host gpu: slot %u window 0x%llx + 0x%llx\n",slot,(unsigned long long)window.start,
            (unsigned long long)window.bytes);
        st=client.setScope(slot*NativeAdrenoAbiMaxQueues,window.start,window.bytes);
#ifdef ADRENO830_MACOS
        client.setRenderServer(!slot);
#endif
        if(st) {std::fprintf(stderr,"host gpu: client scope failed %d\n",st);client.releaseAll(&clock_,0);return kIOReturnNotReady;}
    } else client.attachDeviceInfo(&infoA740);
    connection=new Connection;
    client.attachStatus(&connection->status);
    opened=true;
    return kIOReturnSuccess;
}
int host_gpu_close() {
    std::lock_guard<std::recursive_mutex> guard(serviceLock);
    if(!opened)return kIOReturnNotReady;
    connection->status.closeProgress();
    const IOReturn status=client.releaseAll(&clock_,2000000);
    if(!status)opened=false;
    return translate(status);
}
int host_gpu_call(uint32_t method,const void *in,size_t in_size,void *out,size_t out_size) {
    std::unique_lock<std::recursive_mutex> guard(serviceLock);
    if(!opened)return kIOReturnNotReady;
    interrupts();
    if(method<32)++calls[method];
    if(method<32 && faultRemaining[method]){--faultRemaining[method];return faultStatus[method];}
    /* As the IOKit wrapper does (NativeAdrenoPublish.cpp): an import is the calling task's pages, here a stand-in task. */
    if(method==NativeAdrenoMethodBoImport) {
        if(!in || in_size!=sizeof(NativeAdrenoAbiBoImport) || !out || out_size!=sizeof(NativeAdrenoAbiBoAllocReply))return kIOReturnBadArgument;
        NativeAdrenoAbiBoImport request{};std::memcpy(&request,in,sizeof(request));
        NativeAdrenoAbiBoAllocReply reply{};
        const IOReturn status=client.importBo(&request,reinterpret_cast<void *>(0x1000),&reply);
        if(!status)std::memcpy(out,&reply,sizeof(reply));
        if(!status)++successes[method];
        if(!status && request.bytes>importLargest)importLargest=request.bytes;   /* UniXNU-piano */
        return translate(status);
    }
    IOReturn status;
    if(NativeAdrenoUserClient::isSubmit(method)) {
        NativeAdrenoPinTable *pins=nullptr;
        {
            if(!out || out_size!=sizeof(NativeAdrenoAbiSubmitReply))return kIOReturnBadArgument;
            if(preparing_pins)return kIOReturnBusy;
            const IOReturn prepared=pin_table.prepare(in,in_size,execbuf,client.capacity());
            if(prepared)return translate(prepared);
            preparing_pins=true;
            pins=&pin_table;
        }
        const auto generation=opens;
        /* The kernel's bounded wait (ARCHITECTURE 5.4): the service lock is dropped while the caller sleeps for ring room. */
        status=NativeAdrenoSubmitWithRetry(
            [&](uint32_t *retry_fence) {
                if(!opened || opens!=generation)return kIOReturnNotReady;
                const IOReturn result=client.dispatch(method,in,in_size,out,out_size,&clock_,pins);
                if(result==NativeAdrenoSubmitRetry)*retry_fence=client.retryFence();
                return result;
            },
            [&](uint32_t,uint64_t) {
                guard.unlock();
                std::this_thread::sleep_for(std::chrono::microseconds(50));
                guard.lock();
                interrupts();
            },
            [] {return cnow(nullptr);});
        if(pins) {
            pins->reset();
            preparing_pins=false;
        }
    } else status=client.dispatch(method,in,in_size,out,out_size,&clock_);
    if(!status && method<32)++successes[method];
    if(!status && method==NativeAdrenoMethodBoAlloc && in) {   /* UniXNU-piano */
        const uint64_t bytes=static_cast<const NativeAdrenoAbiBoAlloc *>(in)->bytes;
        allocBytes+=bytes;if(bytes>allocLargest)allocLargest=bytes;
    }
    if(!status && method==NativeAdrenoMethodBoMap && in)
        lastMapIova=static_cast<const NativeAdrenoAbiBoMap *>(in)->iova;
    /* HOSTSIM_TRACE=1: every failing call, and every allocation size, on stderr. */
    static const bool trace=std::getenv("HOSTSIM_TRACE") && *std::getenv("HOSTSIM_TRACE")=='1';
    if(trace && method==NativeAdrenoMethodBoAlloc && in)
        std::fprintf(stderr,"hostgpu alloc %llu -> %d spans-live %zu\n",(unsigned long long)static_cast<const NativeAdrenoAbiBoAlloc *>(in)->bytes,
            status,context->vm()->spanCount());
    else if(trace && status)std::fprintf(stderr,"hostgpu method %u -> %d\n",method,status);
    return translate(status);
}
int host_gpu_map(uint32_t token,void **address,uint64_t *bytes) {
    std::lock_guard<std::recursive_mutex> guard(serviceLock);
    if(opened && token==NativeAdrenoProgressType) {
        IOOptionBits options=0;
        IOBufferMemoryDescriptor *page=connection->page.share(connection->status,&options);
        *address=page->getBytesNoCopy();*bytes=page->getLength();
        page->release();
        return kIOReturnSuccess;
    }
    NativeAdrenoMemory *memory=opened?client.memoryForToken(token):nullptr;
    if(!memory)return kIOReturnBadArgument;
    *address=memory->mapping();
    if(memory->chunked()) {
        *address=memory->partsView()->mapWiredParts();
        if(!*address)return kIOReturnNoMemory;
    } else if(memory->unmapped()) {
        // The host substitute vends the single named object's storage as the task view.
        auto *descriptor=memory->retainVmCpuDescriptor();
        if(!descriptor)return kIOReturnUnsupported;
        *address=descriptor->raw;
        descriptor->release();
    }
    *bytes=memory->bytes();return kIOReturnSuccess;
}
/* Jobs, not doorbells: a switch brings the CP to a ring's jobs without a write of its write pointer. */
unsigned host_gpu_submissions() {
    std::lock_guard<std::recursive_mutex> guard(serviceLock);
    return built?unsigned(execbuf.line().issuedSequence()-firstFence):0;
}
unsigned host_gpu_live_objects() {std::lock_guard<std::recursive_mutex> guard(serviceLock);return unsigned(client.liveObjects());}
unsigned host_gpu_live_imports() {uint32_t imports=0;NativeAdrenoMemory::usage(nullptr,nullptr,&imports);return imports;}
unsigned host_gpu_calls(uint32_t method) {std::lock_guard<std::recursive_mutex> guard(serviceLock);return method<32?calls[method]:0;}
unsigned host_gpu_successes(uint32_t method) {std::lock_guard<std::recursive_mutex> guard(serviceLock);return method<32?successes[method]:0;}
uint64_t host_gpu_last_map_iova() {std::lock_guard<std::recursive_mutex> guard(serviceLock);return lastMapIova;}
/* UniXNU-piano (2026-11-12): the open connection's per-object limit (Query's max_bo_bytes) and window, and the successful BoAllocs' bytes
 * (all of them and the largest) and the largest BoImport since the service started. */
uint64_t host_gpu_object_limit() {std::lock_guard<std::recursive_mutex> guard(serviceLock);return opened?client.maxObjectBytes():0;}
uint64_t host_gpu_window_bytes() {std::lock_guard<std::recursive_mutex> guard(serviceLock);return opened?client.windowBytes():0;}
uint64_t host_gpu_alloc_bytes() {std::lock_guard<std::recursive_mutex> guard(serviceLock);return allocBytes;}
uint64_t host_gpu_alloc_largest() {std::lock_guard<std::recursive_mutex> guard(serviceLock);return allocLargest;}
uint64_t host_gpu_import_largest() {std::lock_guard<std::recursive_mutex> guard(serviceLock);return importLargest;}
size_t host_gpu_vm_spans() {std::lock_guard<std::recursive_mutex> guard(serviceLock);return context?context->vm()->spanCount():0;}
void host_gpu_discard_volatile() {
    std::lock_guard<std::recursive_mutex> guard(serviceLock);
    if(opened)client.reclaim(true);
}
// Only the atomic peer-release flag changes off-thread. The next service call, idle wait or ring read/acquire publishes the
// software peer's completion under the service lock, like the existing CP model.
void host_gpu_hold_completion(int hold) {holdCompletion.store(hold!=0,std::memory_order_release);}
void host_gpu_inject_failure(uint32_t method,int status,uint32_t count) {
    std::lock_guard<std::recursive_mutex> guard(serviceLock);
    if(method<32){faultStatus[method]=status;faultRemaining[method]=count;}
    else std::memset(faultRemaining,0,sizeof faultRemaining);
}
}
/* Physical-page maintenance (imported BOs): record it; no host page is touched. */
/* Host double: the page attribute change of user BOs has no host equivalent (no host page is touched). */
IOReturn NativeAdrenoSetPagesCacheMode(const NativeAdrenoPhysicalSpan *spans,size_t count,bool){return spans && count?kIOReturnSuccess:kIOReturnBadArgument;}
IOReturn NativeAdrenoReassertWriteCombined(const NativeAdrenoPhysicalSpan *spans,size_t count,uint32_t *reset)
{return spans && count && reset?kIOReturnSuccess:kIOReturnBadArgument;}
IOReturn NativeAdrenoMaintainPhysicalPages(uint64_t physical,size_t bytes,NativeAdrenoCacheOperation op)
{
    if(!physical || !bytes || ((physical|bytes)&4095) || op>NativeAdrenoInvalidate)std::abort();
    ++fixture.physical_calls;fixture.physical_bytes+=bytes;return kIOReturnSuccess;
}
