/* SPDX-License-Identifier: MIT */
/* UniXNU-piano (2026-12-10, gpu/va512): the 512 GiB GPU aperture of the real GPU context (pagani-gpu-va=512, paged mode only) over the
 * model of the hypervisor-emulated SM8750 GPU SMMU (tests/A830SmmuModel.h): the 39-bit input with its level-1 root of 512 entries (the
 * kit's start level for 39 bits, the annibale TCR's T0SZ 25 unchanged), and the fallback chain 512 -> 256 -> 64 -> 16 -> 4 GiB:
 * without paged mode, or on an SMMU with a smaller input (IDR2.UBS codes are 32/36/40/42/44/48 bits), it is the request the smaller
 * apertures make. Existing apertures stay what they were.
 * host-test: A830Smmu.cpp NativeAdrenoSmmuContext.cpp NativeAdrenoGmuContext.cpp NativeAdrenoGpuContext.cpp NativeAdrenoVm.cpp NativeAdrenoMemory.cpp NativeAdrenoSmmuMemory.cpp */
#include "XnuMemoryFixture.h"
#include "A830SmmuModel.h"
#include "NativeAdrenoGpuContext.h"
#include "A830Regs.h"
#include "ArmSmmu4KPaged.h"
#include <cstdio>
#include <cstdlib>
#include <vector>
#define CHECK(x) do {++checks;if(!(x)){std::fprintf(stderr,"line %d: %s\n",__LINE__,#x);std::exit(1);}}while(0)
static unsigned checks;
IOReturn NativeAdrenoQueryCpu4K(NativeAdrenoCpuState *state) {CHECK(state);*state={};return kIOReturnSuccess;}
IOReturn NativeAdrenoMaintainOwnedPages(void *mapping,size_t bytes,NativeAdrenoCacheOperation op)
{CHECK(mapping && bytes && op<=NativeAdrenoInvalidate);return kIOReturnSuccess;}
IOReturn NativeAdrenoSetPagesCacheMode(const NativeAdrenoPhysicalSpan *spans,size_t count,bool) {return spans && count?kIOReturnSuccess:kIOReturnBadArgument;}
IOReturn NativeAdrenoReassertWriteCombined(const NativeAdrenoPhysicalSpan *spans,size_t count,uint32_t *reset)
{return spans && count && reset?kIOReturnSuccess:kIOReturnBadArgument;}
IOReturn NativeAdrenoMaintainPhysicalPages(uint64_t physical,size_t bytes,NativeAdrenoCacheOperation op)
{
    if(!physical || !bytes || ((physical|bytes)&4095) || op>NativeAdrenoInvalidate)std::abort();
    return kIOReturnSuccess;
}

static A830SmmuModel model;

/* (b) The kit: a 39-bit input starts at level 1 with all 512 root entries; 38 bits uses 256 of them; 40 bits starts at level 0. */
struct Pool {
    static constexpr uint64_t Base=0xF00000000ull;
    alignas(4096) uint64_t page[4][512];
    unsigned used=0;
};
static int poolAllocate(void *c,uint64_t *pa,volatile uint64_t **cpu)
{
    auto *p=static_cast<Pool *>(c);
    if(p->used>=4)return 1;
    *pa=Pool::Base+uint64_t(p->used)*4096;*cpu=p->page[p->used++];
    return 0;
}
static void poolRelease(void *,uint64_t,volatile uint64_t *) {}
static volatile uint64_t *poolCpu(void *c,uint64_t pa)
{
    auto *p=static_cast<Pool *>(c);
    return pa>=Pool::Base && pa<Pool::Base+uint64_t(p->used)*4096?p->page[(pa-Pool::Base)/4096]:nullptr;
}
static int poolPublish(void *,volatile uint64_t *,size_t bytes) {return bytes==4096?0:1;}
static void kitStartLevels()
{
    static Pool pool;
    const struct {unsigned bits,level,entries;} rows[]={{38,1,256},{39,1,512},{40,0,2}};
    for(const auto &row:rows) {
        pool.used=0;
        ArmSmmu4KPagedSpace space{};
        const ArmSmmu4KPagedConfig config={row.bits,36,0,0};
        const ArmSmmu4KPagedPages pages={&pool,poolAllocate,poolRelease,poolCpu,poolPublish,nullptr};
        CHECK(ArmSmmu4KPagedInit(&space,&config,&pages)==ArmSmmu4KSuccess);
        CHECK(space.start_level==row.level && space.root_entries==row.entries);
        CHECK(ArmSmmu4KPagedTeardown(&space)==ArmSmmu4KSuccess);
    }
}

/* One GPU context over a fresh model: the aperture it builds for a pagani-gpu-va request, the input size and the TCR written. */
struct Built {IOReturn status;uint64_t aperture;unsigned input_bits;uint32_t tcr;bool paged;};
static Built build(uint32_t aperture_gib,bool paged,unsigned ubs_code=5)
{
    model.boot(400+aperture_gib+(paged?1:0)+ubs_code,0x2,false);
    Adreno830Status status{};
    A830SmmuHostPlatform host;
    A830Smmu smmu;
    CHECK(smmu.init(A830SmmuBoardConfig(model,host,&status))==kIOReturnSuccess && smmu.survey(nullptr)==kIOReturnSuccess);
    CHECK(smmu.clearGlobalFault()==kIOReturnSuccess && smmu.resetBank(0)==kIOReturnSuccess);
    NativeAdrenoSmmuProgrammer programmer=*smmu.programmer();
    CHECK(programmer.id2==0x5511);
    programmer.id2=(programmer.id2&~0xF00u)|(ubs_code<<8);   /* IDR2.UBS: 0 32 bits, 1 36, 2 40, 3 42, 4 44, 5 48 */
    static NativeAdrenoGpuContext *gpu;
    delete gpu;
    gpu=new NativeAdrenoGpuContext;
    NativeAdrenoGmuContextReport report;
    NativeAdrenoGpuContextConfig config{&programmer,0,1,smmu.gpuStream().slot,smmu.lpacStream().slot,0,1,0,aperture_gib,paged};
    Built built{};
    built.status=gpu->bringUp(config,nullptr,&report);
    built.aperture=gpu->apertureBytes();built.input_bits=gpu->inputBits();built.paged=gpu->paged();
    built.tcr=model.at(A830SmmuModel::cb(0)+0x30);
    if(!built.status)CHECK(gpu->ready() && gpu->vm());
    return built;
}
int main()
{
    CHECK(adreno830_annibale());   /* the default profile: T0SZ 25 for every aperture */
    kitStartLevels();
    constexpr uint64_t gib=UINT64_C(1)<<30;
    /* (b) a 512 GiB paged context: a 39-bit input, the same TCR as the 256 GiB one (T0SZ 25 walks a level-1 root of 512 entries). */
    const Built wide=build(512,true);
    CHECK(wide.status==kIOReturnSuccess && wide.paged && wide.aperture==512*gib && wide.aperture==0x8000000000ull &&
          wide.aperture==A830_GPU_VA_CLIENT_END_512G && wide.input_bits==39 && (wide.tcr&63)==25 && wide.tcr==0x00803519u);
    const Built narrow=build(256,true);
    CHECK(narrow.status==kIOReturnSuccess && narrow.aperture==256*gib && narrow.input_bits==38 && narrow.tcr==wide.tcr);
    /* (d) fallbacks: no paged mode: the 64 GiB request (a 256 GiB table is not preallocated either); IDR2.UBS of 36 bits: 64 GiB; 32 bits: 4 GiB. */
    const Built flat=build(512,false);
    CHECK(flat.status==kIOReturnSuccess && !flat.paged && flat.aperture==64*gib && flat.input_bits==36);
    const Built flat256=build(256,false);
    CHECK(flat256.status==kIOReturnSuccess && flat256.aperture==flat.aperture && flat256.input_bits==flat.input_bits);
    const Built ubs36=build(512,true,1);
    CHECK(ubs36.status==kIOReturnSuccess && ubs36.paged && ubs36.aperture==64*gib && ubs36.input_bits==36);
    const Built ubs32=build(512,true,0);
    CHECK(ubs32.status==kIOReturnSuccess && ubs32.aperture==4*gib && ubs32.input_bits==32);
    /* UBS 40 bits and up is wide enough for 39 (the codes between 36 and 40 do not exist). */
    const Built ubs40=build(512,true,2);
    CHECK(ubs40.status==kIOReturnSuccess && ubs40.aperture==512*gib && ubs40.input_bits==39);
    /* the other apertures are unchanged */
    const Built a64=build(64,true);
    CHECK(a64.status==kIOReturnSuccess && a64.aperture==64*gib && a64.input_bits==36);
    const Built a16=build(16,true);
    CHECK(a16.status==kIOReturnSuccess && a16.aperture==16*gib && a16.input_bits==34);
    /* nothing else is an aperture: 128 and 1024 are refused */
    CHECK(build(128,true).status==kIOReturnBadArgument && build(1024,true).status==kIOReturnBadArgument);
    std::printf("PASS: 512 GiB GPU aperture of the real context over the SMMU model: kit start level 1 with 256/512 root entries for 38/39 bits "
                "(level 0 at 40), paged 512 GiB = 39-bit input with the annibale TCR (T0SZ 25) as the 256 GiB one, fallbacks to 64 GiB without "
                "paged mode or UBS 36 and to 4 GiB at UBS 32, 64/16 GiB unchanged, 128/1024 refused (%u checks)\n",checks);
    return 0;
}
