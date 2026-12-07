/* SPDX-License-Identifier: MIT */
/* The real NativeAdrenoMaintainPhysicalPages (the physical maintenance path, not a test double) against host doubles of
 * phystokv and of the kernel's PA-domain answers (PianoRam.h: isphysmem and piano_ram_page_managed, IMPL-WP3): the memory XNU
 * manages is the probed window with its holes and the adopted low runs, so a page at 0x9ee00000 (region0, adopted), 0x880000000
 * (region1 below the old window base) and 0xdff000000 (the 24 GB top) is maintained like any window page; firmware memory (the
 * splash framebuffer, a region1 hole, a refused run) has no linear mapping, so it is skipped silently as device memory and
 * phystokv is never asked; the attribute paths accept a span of managed pages and refuse one with a firmware page in it.
 * host-test: NativeAdrenoCpu.cpp */
#include "XnuMemoryFixture.h"
#include "Adreno830HostCpu.h"
#include "NativeAdrenoMemory.h"
#include "NativeAdrenoKopt.h"
#define PIANO_RAM_KERNEL_HALF 1   /* PianoRam.h's kernel half over the four doubles below */
#include "../../../include/PianoRam.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#define CHECK(x) do {if(!(x)){std::fprintf(stderr,"line %d: %s\n",__LINE__,#x);std::exit(1);}}while(0)

/* The unit the kernel answers for (the 24 GB model of tests/piano_ram_host.cpp): window 0x880000000..0xe00000000 with region1's
 * three holes excluded, and the adopted runs of region0 (the modem run's RAM at 0x89e00000, the 402 MiB run at 0x9ee00000). */
struct RamRange {uint64_t base,end;};
static const RamRange kWindow{0x880000000ull,0xe00000000ull};
static const RamRange kHoles[]={{0x8af6fd000ull,0x8b0000000ull},{0x8b5500000ull,0x8b5700000ull},{0x8b7500000ull,0x8c0000000ull}};
static const RamRange kAdopted[]={{0x89e00000ull,0x9b000000ull},{0x9ee00000ull,0xa3500000ull},{0xbd980000ull,0xd3c00000ull}};
/* The three fixture pages of the WP3 host-test row, and the firmware pages that must never be touched. */
static const uint64_t kFixtureRegion0=0x9ee00000ull,kFixtureRegion1=0x880000000ull,kFixtureTop=0xdff000000ull;
static const uint64_t kWindowHoleFree=0x8c0000000ull;   /* above region1's three holes: a long hole-free stretch of the window */
static uint64_t missing_aperture_page=0;
static const uint64_t kFirmware[] ={0xfc800000ull,0x9d200000ull,0x9c300000ull,0x8af700000ull,0x8b8000000ull,0x8bffffff000ull,0x100000000ull,0x400000000ull};
static bool inRanges(uint64_t pa,const RamRange *ranges,size_t count)
{
    for(size_t i=0;i<count;++i)if(pa>=ranges[i].base && pa<ranges[i].end)return true;
    return false;
}
/* The kernel's answers, doubled: managed = the window less its holes, plus the adopted runs; linear = managed (every managed page
 * is in an aperture on this kernel: the window's own, or the outside aperture k27 0131 maps page by page). */
extern "C" uint64_t gDramBase=0x80000000ull,gDramSize=0xd80000000ull;
extern "C" bool piano_ram_page_managed(ppnum_t pn)
{
    const uint64_t pa=uint64_t(pn)<<12;
    if(pa>=kWindow.base && pa<kWindow.end)return !inRanges(pa,kHoles,3);
    return inRanges(pa,kAdopted,3);
}
extern "C" int arm_aperture_contains_pa(unsigned long long pa)
{return pa!=missing_aperture_page && pianoram::pageManaged(pa);}
extern "C" int arm_is_dram_address(uint64_t pa) {return pa>=gDramBase && pa<gDramBase+gDramSize;}

/* The kernel's physical-to-virtual alias, doubled: every linear page maps into this host buffer, where the maintenance runs
 * the cache instructions for real (the host is arm64). The kernel's phystokv panics on a page without a mapping, so the double
 * fails the test if the driver asks for one. */
constexpr size_t kFramePages=(3200*2136*4+4095)/4096;   /* packed BGRA at the panel's dimensions */
constexpr size_t kAliasBytes=2*kFramePages*4096;
namespace {
char *alias=nullptr;
unsigned phystokv_calls=0,barriers=0;
uint64_t invalid_alias_page=0;
size_t line_bytes=64;
std::vector<std::pair<unsigned,uintptr_t>> cache_lines;
}
/* Where a linear page's alias lies in the host buffer: its page number counted from region1's first page, wrapped into the
 * buffer. Two adjacent pages stay adjacent except across the wrap; a region0 page lands elsewhere than a region1 page. */
static uintptr_t aliasOf(uint64_t pa)
{
    constexpr uint64_t first=kFixtureRegion1>>12;
    const uint64_t index=(uint64_t(pa>>12)+kAliasBytes/4096-first)%(kAliasBytes/4096);
    return reinterpret_cast<uintptr_t>(alias)+index*4096;
}
extern "C" vm_offset_t phystokv(uint64_t pa)
{
    CHECK(arm_aperture_contains_pa(pa));   /* the kernel panics on a page without a linear mapping: so does the double */
    ++phystokv_calls;
    if(pa==invalid_alias_page)return 0;
    return vm_offset_t(aliasOf(pa));
}
extern "C" uint64_t mach_absolute_time(void) {static uint64_t now;return ++now;}
/* DminLine defaults to 64 bytes. A line larger than 4 KiB tests refusal before any cache instruction. */
extern "C" uint64_t host_ctr_el0(void) {return uint64_t(__builtin_ctzl(line_bytes/4))<<16;}
extern "C" void pmap_set_cache_attributes(ppnum_t,unsigned) {}
extern "C" unsigned pmap_cache_attributes(ppnum_t) {return VM_WIMG_WCOMB;}
extern "C" volatile uint32_t native_adreno_kopt=NativeAdrenoKoptAll;   /* NativeAdrenoKoptOn reads it; defined elsewhere on the tablet */
extern "C" volatile uint64_t native_adreno_cache_stats[5];             /* defined by NativeAdrenoCpu.cpp: time, bytes, longest, passes, WC pages */

static void traceStart();
static void traceStop();

static void crossSpanBatches()
{
    std::vector<NativeAdrenoPhysicalSpan> spans;
    for(size_t page=0;page<kFramePages;++page)spans.push_back({page*4096,kWindowHoleFree+page*8192,4096});
    traceStart();
    for(const auto &span:spans)
        CHECK(NativeAdrenoMaintainPhysicalPages(span.physical,span.bytes,NativeAdrenoCleanInvalidate)==kIOReturnSuccess);
    CHECK(barriers==2*kFramePages && cache_lines.size()==kFramePages*4096/line_bytes);
    const auto legacy=cache_lines;
    const unsigned legacy_barriers=barriers;
    traceStart();
    CHECK(NativeAdrenoMaintainPhysicalSpans(spans.data(),spans.size(),0,kFramePages*4096,NativeAdrenoCleanInvalidate)==kIOReturnSuccess);
    CHECK(cache_lines==legacy && barriers==2*((kFramePages+63)/64));
    std::printf("Physical cache ops per fragmented surface pass: dc %zu -> %zu, dsb %u -> %u (one 3200x2136 BGRA frame)\n",
                legacy.size(),cache_lines.size(),legacy_barriers,barriers);

    /* A subrange starts inside the first span, crosses a contiguous alias at its boundary, and ends before the last page. */
    const NativeAdrenoPhysicalSpan adjacent[]={{0,kFixtureRegion1,8192},{8192,kFixtureRegion1+8192,8192}};
    for(auto op:{NativeAdrenoClean,NativeAdrenoCleanInvalidate,NativeAdrenoInvalidate}) {
        traceStart();
        CHECK(NativeAdrenoMaintainPhysicalSpans(adjacent,2,4096,8192,op)==kIOReturnSuccess);
        CHECK(barriers==2 && cache_lines.size()==8192/line_bytes);
        for(size_t i=0;i<cache_lines.size();++i)
            CHECK(cache_lines[i]==std::make_pair(unsigned(op),reinterpret_cast<uintptr_t>(alias)+4096+i*line_bytes));
    }

    /* A managed page of region0 (adopted) and one of region1 maintain as one contiguous alias: the aperture question is the
     * kernel's, not a window compare. */
    const NativeAdrenoPhysicalSpan lowLow[]={{0,kFixtureRegion0,4096},{4096,kFixtureRegion0+4096,4096}};
    traceStart();
    CHECK(NativeAdrenoMaintainPhysicalSpans(lowLow,2,0,8192,NativeAdrenoClean)==kIOReturnSuccess);
    CHECK(barriers==2 && cache_lines.size()==8192/line_bytes);

    /* A span list with the firmware framebuffer in the middle: the two managed pages are maintained, the device page skipped. */
    const NativeAdrenoPhysicalSpan mixed[]={{0,kFixtureRegion1,4096},{4096,0xfc800000ull,4096},{8192,kFixtureRegion1+8192,4096}};
    traceStart();
    CHECK(NativeAdrenoMaintainPhysicalSpans(mixed,3,0,12288,NativeAdrenoClean)==kIOReturnSuccess);
    CHECK(barriers==2 && cache_lines.size()==8192/line_bytes);
    CHECK(cache_lines[4096/line_bytes].second==aliasOf(kFixtureRegion1+8192));
    traceStart();
    CHECK(NativeAdrenoMaintainPhysicalSpans(mixed+1,1,4096,4096,NativeAdrenoClean)==kIOReturnSuccess);
    CHECK(barriers==2 && cache_lines.empty());

    /* A region1 hole in the middle of the list is device memory too: skipped, the rest maintained. */
    const NativeAdrenoPhysicalSpan holed[]={{0,kFixtureRegion1,4096},{4096,0x8b8000000ull,4096},{8192,kFixtureRegion1+8192,4096}};
    traceStart();
    CHECK(NativeAdrenoMaintainPhysicalSpans(holed,3,0,12288,NativeAdrenoClean)==kIOReturnSuccess);
    CHECK(barriers==2 && cache_lines.size()==8192/line_bytes);
    invalid_alias_page=kFixtureRegion1+8192;
    traceStart();
    CHECK(NativeAdrenoMaintainPhysicalSpans(mixed,3,0,12288,NativeAdrenoClean)==kIOReturnUnsupported);
    CHECK(cache_lines.size()==4096/line_bytes);
    invalid_alias_page=0;
    line_bytes=8192;
    traceStart();
    CHECK(NativeAdrenoMaintainPhysicalSpans(mixed,3,0,12288,NativeAdrenoClean)==kIOReturnUnsupported);
    CHECK(barriers==0 && cache_lines.empty());
    line_bytes=64;
    traceStop();
    const NativeAdrenoPhysicalSpan broken[]={{0,kFixtureRegion1,4096},{8192,kFixtureRegion1+4096,4096}};
    CHECK(NativeAdrenoMaintainPhysicalSpans(broken,2,0,12288,NativeAdrenoClean)==kIOReturnBadArgument);
    CHECK(NativeAdrenoMaintainPhysicalSpans(adjacent,2,0,20480,NativeAdrenoClean)==kIOReturnBadArgument);
    CHECK(NativeAdrenoMaintainPhysicalSpans(adjacent,2,SIZE_MAX-4095,8192,NativeAdrenoClean)==kIOReturnBadArgument);
    std::puts("PASS: 14 cross-span cache cases (identical line trace, barrier count, subranges, adopted region0 pages, device and hole pages skipped)");
}

/* One span of device memory: skipped silently, phystokv never asked, the CPU left unpinned, nothing counted as a refusal. */
static void expectSkip(uint64_t pa,size_t bytes,NativeAdrenoCacheOperation op)
{
    phystokv_calls=0;
    CHECK(NativeAdrenoMaintainPhysicalPages(pa,bytes,op)==kIOReturnSuccess);
    CHECK(phystokv_calls==0);
    CHECK(host_preemption_pins==0);
    CHECK(pianoram::refusals().unmanaged==0 && pianoram::refusals().managed==0);
}
/* A managed span: the path answers as it does today; the doubles show what it touched. */
static unsigned maintain(uint64_t pa,size_t bytes,NativeAdrenoCacheOperation op,IOReturn expected)
{
    phystokv_calls=0;
    const uint64_t passes_before=__atomic_load_n(&native_adreno_cache_stats[3],__ATOMIC_RELAXED);
    const uint64_t bytes_before=__atomic_load_n(&native_adreno_cache_stats[1],__ATOMIC_RELAXED);
    CHECK(NativeAdrenoMaintainPhysicalPages(pa,bytes,op)==expected);
    CHECK(host_preemption_pins==0);
    const uint64_t passes=__atomic_load_n(&native_adreno_cache_stats[3],__ATOMIC_RELAXED);
    const bool success=expected==kIOReturnSuccess;
    CHECK(passes==passes_before+success);
    CHECK(__atomic_load_n(&native_adreno_cache_stats[1],__ATOMIC_RELAXED)==bytes_before+(success?bytes:0));
    return phystokv_calls;
}

static void traceStart()
{
    barriers=0;
    cache_lines.clear();
    host_cache_barrier=[] {CHECK(host_preemption_pins==1);++barriers;};
    host_cache_line=[](unsigned op,uintptr_t at) {CHECK(host_preemption_pins==1);cache_lines.emplace_back(op,at);};
}
static void traceStop()
{
    CHECK(host_preemption_pins==0);
    host_cache_line=nullptr;
    host_cache_barrier=nullptr;
}

int main()
{
    if(posix_memalign(reinterpret_cast<void **>(&alias),4096,kAliasBytes))std::abort();
    std::memset(alias,0xa5,kAliasBytes);
    /* The kernel's answers on this model: the three fixture pages are managed and linear; no firmware page is. */
    CHECK(pianoram::pageManaged(kFixtureRegion0) && pianoram::pageManaged(kFixtureRegion1) && pianoram::pageManaged(kFixtureTop));
    CHECK(!pianoram::pageManaged((1ull<<44)+kFixtureRegion0));
    for(uint64_t pa:kFirmware)CHECK(!pianoram::pageManaged(pa) && !pianoram::linearMapped(pa));
    CHECK(pianoram::linearMapped(kFixtureRegion0) && pianoram::linearMapped(kFixtureTop));

    /* The fixture pages of the WP3 host-test row, maintained: phystokv is asked for every page, the cache operations run on the
     * alias, the pass counters move. Region0 (adopted), region1 below the old window base, the 24 GB top. */
    CHECK(maintain(kFixtureRegion0,2*4096ull,NativeAdrenoClean,kIOReturnSuccess)==2);
    CHECK(maintain(kFixtureRegion1,4096ull,NativeAdrenoCleanInvalidate,kIOReturnSuccess)==1);
    CHECK(maintain(kFixtureTop,4096ull,NativeAdrenoCleanInvalidate,kIOReturnSuccess)==1);
    /* The last page of the 24 GB window and one past it (device: skipped). */
    CHECK(maintain(0xdfffff000ull,2*4096ull,NativeAdrenoClean,kIOReturnSuccess)==1);
    CHECK(maintain(0xe00000000ull,4096ull,NativeAdrenoClean,kIOReturnSuccess)==0);
    /* The page before the first adopted run and the page after it (nothing's: skipped), its first and last pages (maintained). */
    CHECK(maintain(0x9edff000ull,4096ull,NativeAdrenoClean,kIOReturnSuccess)==0);
    CHECK(maintain(0x9ee00000ull,2*4096ull,NativeAdrenoClean,kIOReturnSuccess)==2);
    CHECK(maintain(0xa34ff000ull,2*4096ull,NativeAdrenoClean,kIOReturnSuccess)==1);
    /* The adopted modem run's RAM around the disabled mpss reservation: the DT's RAM rows 0x89e00000..0x8ba00000 and
     * 0x8b000000..0x9b000000 minus what is held; the pages just inside are maintained. */
    CHECK(maintain(0x89e00000ull,4096ull,NativeAdrenoClean,kIOReturnSuccess)==1);
    /* 70 pages is two runs of the 64-page cap: the pin balances across the runs. */
    CHECK(maintain(kFixtureRegion0+0x100000,70*4096ull,NativeAdrenoCleanInvalidate,kIOReturnSuccess)==70);

    /* Firmware memory: skipped silently, phystokv never asked, nothing maintained (the splash framebuffer the display
     * hand-off imports, the cdsp carve-out, the video load area, region1's holes, the gap between the DDR regions). */
    for(uint64_t pa:kFirmware)expectSkip(pa,2*4096ull,NativeAdrenoClean);
    expectSkip(0x9d200000ull,2*4096ull,NativeAdrenoCleanInvalidate);   /* the cdsp carve-out between two adopted runs */
    CHECK(maintain(0x8b54ff000ull,2*4096ull,NativeAdrenoClean,kIOReturnSuccess)==1);   /* the window page before a hole, then the hole */

    /* Argument controls unchanged: zero and unaligned, the op range, the address width, physical 0. */
    CHECK(NativeAdrenoMaintainPhysicalPages(kFixtureRegion0,0,NativeAdrenoClean)==kIOReturnBadArgument);
    CHECK(NativeAdrenoMaintainPhysicalPages(kFixtureRegion0+1,4096,NativeAdrenoClean)==kIOReturnBadArgument);
    CHECK(NativeAdrenoMaintainPhysicalPages(kFixtureRegion0,4095,NativeAdrenoClean)==kIOReturnBadArgument);
    CHECK(NativeAdrenoMaintainPhysicalPages(kFixtureRegion0,4096,NativeAdrenoCacheOperation(NativeAdrenoInvalidate+1))==kIOReturnBadArgument);
    CHECK(NativeAdrenoMaintainPhysicalPages(0,4096,NativeAdrenoClean)==kIOReturnBadArgument);
    CHECK(NativeAdrenoMaintainPhysicalPages(0xFFFFFFFFFFFFF000ull,8192,NativeAdrenoClean)==kIOReturnBadArgument);   /* address width */
    CHECK(maintain(0xFFFFFFFFFFFFE000ull,4096ull,NativeAdrenoClean,kIOReturnSuccess)==0);                          /* far device PA: skipped */

    /* The attribute paths accept a span of managed pages wherever they lie (the adopted region0 page, the 24 GB top page), and
     * refuse one with a firmware page in it (the pmap cannot re-attribute a page it does not manage); each refusal is counted. */
    const NativeAdrenoPhysicalSpan device[]={{0,0xfc800000ull,2*4096}};
    const NativeAdrenoPhysicalSpan hole[]={{0,0x8b8000000ull,2*4096}};
    const NativeAdrenoPhysicalSpan straddle[]={{0,0x8b54ff000ull,2*4096}};
    const NativeAdrenoPhysicalSpan carveout[]={{0,0x9d200000ull,2*4096}};
    const NativeAdrenoPhysicalSpan low[]={{0,kFixtureRegion0,2*4096}};
    const NativeAdrenoPhysicalSpan top[]={{0,kFixtureTop,4096}};
    const NativeAdrenoPhysicalSpan region1[]={{0,kFixtureRegion1,2*4096}};
    uint32_t reset=0;
    const uint64_t refused_before=pianoram::refusals().unmanaged;
    for(const NativeAdrenoPhysicalSpan *bad:{device,hole,straddle,carveout}) {
        CHECK(NativeAdrenoSetPagesCacheMode(bad,1,true)==kIOReturnBadArgument);
        CHECK(NativeAdrenoReassertWriteCombined(bad,1,&reset)==kIOReturnBadArgument);
    }
    CHECK(pianoram::refusals().unmanaged==refused_before+8 && pianoram::refusals().managed==0);
    for(const NativeAdrenoPhysicalSpan *good:{low,top,region1}) {
        CHECK(NativeAdrenoSetPagesCacheMode(good,1,true)==kIOReturnSuccess);
        CHECK(NativeAdrenoReassertWriteCombined(good,1,&reset)==kIOReturnSuccess);
    }

    crossSpanBatches();
    missing_aperture_page=kFixtureRegion0;
    CHECK(maintain(kFixtureRegion0,4096,NativeAdrenoClean,kIOReturnUnsupported)==0);
    CHECK(NativeAdrenoMaintainPhysicalSpans(low,1,0,4096,NativeAdrenoClean)==kIOReturnUnsupported);
    CHECK(pianoram::refusals().managed==2);
    std::free(alias);
    std::printf("PASS: physical maintenance on the probed PA domain: pages at 0x9ee00000 (adopted), 0x880000000 (region1 below "
                "the old base) and 0xdff000000 (the 24 GB top) maintained through phystokv; 8 firmware addresses skipped as device "
                "memory (splash, cdsp, video, region1 holes, the DDR gap) with phystokv never asked; the window's last page and the "
                "page past it split; 6 argument controls; the attribute paths accept managed spans and refuse 4 with a firmware page\n");
    std::puts("Host doubles only: no tablet window, no real phystokv, no real IOLog.");
    return 0;
}
