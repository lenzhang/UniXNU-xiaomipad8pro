/* SPDX-License-Identifier: MIT */
#ifndef NATIVE_ADRENO_MEMORY_H
#define NATIVE_ADRENO_MEMORY_H
#include "NativeAdrenoDisplayLease.h"
#include "NativeAdrenoABI.h"
#include <IOKit/IOTypes.h>
#include <stddef.h>
#include <stdint.h>
class IOBufferMemoryDescriptor;
class IOMemoryDescriptor;
class IOMultiMemoryDescriptor;
/* UniXNU-piano (2026-11-23, GPU-PAGED P1b, private P1-GATE.md section 7): a user BO (the pageable named entry) of at least
 * NativeAdrenoWireSplitBytes is made of up to NativeAdrenoWireMaxParts named entries wired at the same time by
 * native_adreno_wire_workers kernel threads and the calling thread (XNU wires each fresh page in the BoAlloc thread: 0.5-3 us per 4 KiB
 * page, 96 % of a cold launch's BoAlloc time). Part boundaries lie on 64 KiB; the GPU spans are the parts' pages in order; the CPU view
 * is an IOMultiMemoryDescriptor of the parts. 0 workers (the default) = one named entry wired by the caller, as before. */
enum : size_t {NativeAdrenoWireSplitBytes=size_t(1)<<20,NativeAdrenoWirePartMin=size_t(256)<<10,NativeAdrenoWireMaxParts=8,
               NativeAdrenoWireMaxWorkers=7,NativeAdrenoWirePartAlign=size_t(64)<<10};
extern "C" volatile uint32_t native_adreno_wire_workers;
/* UniXNU-piano (GPU-PAGED P1d, P1-GATE.md section 9): the scheduling priority the workers wire at (0: kernel_thread_start's
 * BASEPRI_KERNEL 81, above WindowServer's compositing threads, gpu-p1b/p1c's; else that absolute priority, NativeAdrenoWirePriorityDefault
 * 47 = the user-interactive band below the compositor); a worker applies a change before its next part. */
enum : uint32_t {NativeAdrenoWirePriorityDefault=47,NativeAdrenoWirePriorityKernel=81};
extern "C" volatile uint32_t native_adreno_wire_priority;
/* [0] BOs split, [1] their parts, [2] BOs over the split size wired whole (no workers), [3] split BOs a part's prepare failed,
 * [4] worker threads started, [5] parts a worker (not the caller) wired. */
extern "C" volatile uint64_t native_adreno_wire_stats[6];
/* UniXNU-piano (perf lane B2b, TLB reach for Direct buffers): the chunked backing of a large user BO - each chunk a kernel-wired,
 * physically contiguous 64 KiB block, so a run of 16 pages is adjacent in PA and the page table can hint it (ArmSmmu4KContiguous).
 * [0] BOs backed by chunks, [1] their chunks, [2] chunks whose physical start is not 64 KiB aligned (the leaf run stays unhinted:
 * a fallback, never a refusal), [3] chunked BOs that fell back to the page list, [4] chunked BOs the bound below turned away (also
 * a fallback to the page list, never a refusal to the client). Row 4 of machdep.piano_gpu_pt prints them with the live bytes.
 * The bound (review P1): these bytes cannot be charged to the client's task. Memory policy A1 charges a named entry through
 * IOMemoryDescriptor::setOwnership, which needs the descriptor's _memRef - and an IOBufferMemoryDescriptor never gets one (XNU
 * creates it only for a kIOMemoryPersistent descriptor, IOMemoryDescriptor.cpp), so the call returns kIOReturnNotReady here before
 * it tries; even with a memRef mach_memory_entry_ownership refuses, because a kernel_map range's VM object has no task owner
 * (vm_memory_entry.c, is_fully_owned). The budget is therefore the only bound on bytes the graphics ledger, the footprint and
 * jetsam cannot see: NativeAdrenoChunkBudgetBytes caps the live total, NativeAdrenoChunkMaxBoBytes the per-BO total (a 1 GiB BO
 * would otherwise take 16,384 serial contiguous allocations, a 3 GiB BO 49,152). Either limit falls back to the page list, which
 * memory policy A1 does charge. The kext's own pressure signal (NativeAdrenoPublish.cpp's pressureLevel, the memorystatus level
 * its reclaim pass reads) has internal linkage there, so this module cannot read it; the budget is the bound today. */
enum : size_t {NativeAdrenoChunkBytes=size_t(64)<<10,NativeAdrenoChunkBudgetBytes=size_t(256)<<20,
               NativeAdrenoChunkMaxBoBytes=size_t(32)<<20};
extern "C" volatile uint64_t native_adreno_chunk_stats[5];
/* Live bytes of chunked backing counted against the budget: RESERVED with a compare/exchange at admission, before the first chunk
 * is taken (allocateChunks), so concurrent BoAlloc calls cannot all pass one read of the total and overshoot the budget; taken back
 * exactly once when the BO's chunks are given back or a failure unwinds them (NativeAdrenoMemory.cpp releaseChunks); a quarantined
 * BO's chunks stay retained and stay counted (still wired). */
extern "C" volatile uint64_t native_adreno_chunk_live;
/* UniXNU-piano (2026-12-08, memory policy A1): every CLIENT BO's named entries are charged to the client's task at BoAlloc with
 * IOMemoryDescriptor::setOwnership(task, kIOMemoryLedgerTagGraphics, VM_LEDGER_FLAG_FROM_KERNEL), so their pages count in that task's
 * graphics ledger, its footprint and jetsam (until then 0.9-3 GiB per GPU app was invisible to all three). The kernel's own objects
 * (rings, page tables, firmware) and the firmware tier are never charged. XNU takes the call only on a named entry that is fully owned,
 * which mach_make_memory_entry_named_create makes only for an entry created purgeable or ledger-tagged: this line's BO entries are
 * kIOMemoryPageable|kIOMemoryPurgeable, so the call charges here (it is refused on a line whose entries are not purgeable, counted and
 * otherwise harmless). Park, volatile and purge keep the owner (NativeAdrenoMemory.cpp chargeOwnership).
 * [0] bytes of live client BOs charged, [1] entries charged, [2] calls refused, [3] the last refusal's status; the first row of
 * machdep.piano_gpu_paged prints [0] and [2], the publish tick logs the first charge and the first refusal. */
extern "C" volatile uint64_t native_adreno_ownership[4];
/* A factory returning null does not export its inner kern_return_t. Never invent one. */
struct NativeAdrenoMemoryFailure {const char *stage="none";IOReturn status=0;};
struct NativeAdrenoBackingTotals {uint64_t mapped,unmapped,imports,mapped_peak,allocs,frees,parked,volatile_bytes,purged;};
struct NativeAdrenoPhysicalSpan {uint64_t offset,physical,bytes;};
/* UniXNU-piano (2026-11-22, gpu/daily3c, GPU-DAILY.md "gpu-daily3b result"): the GPU's metadata arrays (every BO's span list, the VM's
 * range table and mapping records) come from kmem's shared data range (KHEAP_DATA_SHARED, IONewDataShareable), where the GPU's other
 * kernel buffers and the BO pool are, not from the private one (IONewData: KHEAP_DATA_PRIVATE -> kalloc_large KMA_DATA ->
 * KMEM_RANGE_ID_DATA_PRIVATE). On RAM boots the private range also carries the volatile Data disk (NativeRamBlock's IOMallocData
 * chunks, up to 2 GiB) and decmpfs's page-in buffers; gpu-daily3b ran it out (span metadata NoMemory, decmpfs error 12, WindowServer
 * died). Allocation and free must use the same heap: always through these two. */
#if defined(ADRENO830_MACOS) && !defined(ADRENO830_HOST_TEST)
#define NativeAdrenoNewMeta(type,count) IONewDataShareable(type,count)
#define NativeAdrenoDeleteMeta(ptr,type,count) IODeleteDataShareable(ptr,type,count)
#else
#define NativeAdrenoNewMeta(type,count) IONewData(type,count)
#define NativeAdrenoDeleteMeta(ptr,type,count) IODeleteData(ptr,type,count)
#endif
struct NativeAdrenoCpuState {
    uint64_t tcr,ttbr0,ttbr1,sctlr;
    uint64_t kernel_page_bytes,kernel_map_page_bytes;
};
IOReturn NativeAdrenoQueryCpu4K(NativeAdrenoCpuState *);
enum NativeAdrenoCacheOperation {NativeAdrenoClean,NativeAdrenoCleanInvalidate,NativeAdrenoInvalidate};
IOReturn NativeAdrenoMaintainOwnedPages(void *,size_t,NativeAdrenoCacheOperation);
/* dsb ishst: orders stores to cacheable page-table memory before a coherent table walker reads them (ARCHITECTURE 4.6.1, M10:
 * once V4 proved the walk coherent, a changed table page takes this instead of a clean to PoC). */
static inline void NativeAdrenoStoreBarrier(void)
{
#if defined(__aarch64__)
    __asm__ volatile("dsb ishst" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_RELEASE);
#endif
}
/* The same over whole physical pages of DRAM, through the kernel's physical aperture: data cache lines are physically tagged, so this
 * reaches lines another task's mapping left (an imported IOSurface). Apple's sys_dcache_flush is only a DSB, so user space cannot. */
IOReturn NativeAdrenoMaintainPhysicalPages(uint64_t physical,size_t bytes,NativeAdrenoCacheOperation);
using NativeAdrenoPhysicalSpanMaintenance = IOReturn (*)(const NativeAdrenoPhysicalSpan *,size_t,size_t,size_t,
    NativeAdrenoCacheOperation);
IOReturn NativeAdrenoMaintainPhysicalSpans(const NativeAdrenoPhysicalSpan *,size_t count,size_t offset,size_t bytes,
    NativeAdrenoCacheOperation);
/* NativeAdrenoMaintainOwnedPages' loop (pagani-gpu-kopt bit 3; upstream Adreno740 2c3df1e): whole pages in runs of at most run_bytes (a
 * multiple of 4096), each with the CPU pinned, its own line size and a barrier on either side, the closing one on the core that
 * issued the run completing it. Between two runs the thread may be preempted or migrate: the next run is whole on its own core.
 * Ops: pin(), unpin(), lineBytes(), barrier(), maintain(address). A line size above a page is refused with the CPU unpinned. */
enum : size_t {NativeAdrenoMaintainRunBytes=size_t(64)*4096};
template<class Ops>
static inline IOReturn NativeAdrenoMaintainRuns(uintptr_t address,size_t bytes,size_t run_bytes,Ops &ops)
{
    const uintptr_t end=address+bytes;
    while(address<end) {
        ops.pin();
        const size_t line=ops.lineBytes();
        if(line>4096) {ops.unpin();return kIOReturnUnsupported;}
        const uintptr_t stop=size_t(end-address)>run_bytes?address+run_bytes:end;
        ops.barrier();
        for(;address<stop;address+=line)ops.maintain(address);
        ops.barrier();
        ops.unpin();
    }
    return kIOReturnSuccess;
}
/* The largest backing object allocate(), importTask() and importDevice() take (their byte budget's bound). */
#ifdef ADRENO830_MACOS
/* UniXNU-piano (2026-11-12): 4 GiB less a page, the largest allocation Turnip's buffer size fields can describe (its
 * maxMemoryAllocationSize is at most 0xFFFFFFFF), instead of upstream's 256 MiB: Metal's 16384x16384 textures are 1 GiB at 4 bytes a
 * texel and more with UBWC metadata. What bounds a BO in practice is the connection's GPU window (NativeAdrenoUserClient::
 * maxObjectBytes: a BO the window cannot hold could never be mapped), the BO pool or the pages XNU gives, and the VM's table ranges,
 * each refused with its reason on the console. */
enum : uint64_t {NativeAdrenoMemoryMaxBytes=UINT64_C(0xFFFFF000)};
/* UniXNU-piano (2026-11-12, the 13 GiB boot's vm_resident.c:6226 "!mem->vmp_gobbled" panic): the largest physically contiguous block
 * reservePool and allocate ask XNU for. k27's kernel map refuses a single mapping above vm_map_kernel_max_simple_mappable_size() (2 GiB
 * less a page; vm_map_kernel_alloc_limit_mode REJECT), and kmem_alloc_contig() finds that out only after cpm_allocate() has taken the
 * contiguous pages: its error path gives them back to the free list still marked gobbled (k27 up to 0064; patches/k27/0065), and the
 * first such page an IOPL wires and later unwires stops the kernel. The pool's first request was 2048 MiB on every board since
 * 2026-11-12 (a quarter of the RAM, at most 2048): never granted, it now goes unasked and the halving starts at 1024. */
enum : uint64_t {NativeAdrenoContiguousMaxBytes=(UINT64_C(2)<<30)-4096};
#else
enum : uint64_t {NativeAdrenoMemoryMaxBytes=UINT64_C(256)*1024*1024};
#endif
/* Every CPU mapping of the spans' pages becomes write-combined (true) or takes the default cacheable attribute again (false). */
IOReturn NativeAdrenoSetPagesCacheMode(const NativeAdrenoPhysicalSpan *,size_t count,bool write_combined);
/* int-100 found a write-combined BO's page back at the default (cacheable) attribute with dirty IB lines: XNU's view machinery sets a page's
 * attribute when it populates or tears down a device-pager view. Every page of the spans no longer write-combined is made so again (the pmap
 * then rewrites every mapping it tracks and writes the page's cache lines back); *reset counts them. */
IOReturn NativeAdrenoReassertWriteCombined(const NativeAdrenoPhysicalSpan *,size_t count,uint32_t *reset);

/* Native XNU backing store, not a Metal device or user ABI. No IOMMU mapper,
 * Linux fd/ioctl, hardware address, guessed PA or implicit destructor cleanup.
 * Driver owns this object until release() succeeds; do not destroy/copy it
 * with outstanding memory. Serialize every call under the queue/resource gate.
 * Every published mapping/job must hold a device reference BEFORE publication,
 * and retire it only after actual DMA quiescence and completed native TLB unmap.
 * References are lifetime accounting, never fences or proof of quiescence. */
class NativeAdrenoMemory final {
    IOBufferMemoryDescriptor *descriptor_=nullptr;
    IOMemoryDescriptor *imported_=nullptr;
    bool read_only_=false,device_=false,live_import_=false,persistent_import_=false;
    bool unmapped_=false,accounted_=false;
    NativeAdrenoMemoryFailure failure_{};
    IOReturn allocateBacking(size_t,unsigned,bool,size_t,bool,bool,const uint32_t *cancel=nullptr,void *client=nullptr);
    void *mapping_=nullptr;
    NativeAdrenoPhysicalSpan *spans_=nullptr;
    size_t bytes_=0,span_count_=0,span_capacity_=0;
    uint32_t device_references_=0;
    bool prepared_=false,quarantined_=false,write_combined_=false;
    adrenodisplay::BackingLease display_lease_;
    IOReturn maintainImported(size_t offset,size_t bytes,NativeAdrenoCacheOperation);
    /* UniXNU-piano (2026-12-08, memory policy A1): the client this BO's named entries were charged to (a task reference, taken with the
     * first charge, given back in release()) and the bytes charged, subtracted from native_adreno_ownership[0] with them. */
    void *owner_task_=nullptr;
    size_t charged_bytes_=0;
    IOReturn chargeOwnership(IOBufferMemoryDescriptor *descriptor,void *client);
    /* UniXNU-piano (GPU-PAGED P1b): the parts of a split user BO (null: one descriptor_ or none) and their CPU view. */
    IOBufferMemoryDescriptor **parts_=nullptr;
    uint32_t part_count_=0;
    IOMultiMemoryDescriptor *multi_=nullptr;
    bool volatile_=false;
    bool park_accounted_=false,empty_reported_=false;
    IOReturn walkUserSpans(uint64_t limit);
    IOReturn completeUser();
    IOReturn allocateParts(size_t bytes,uint64_t limit,unsigned parts,bool wc,const uint32_t *cancel,void *client);
    void releaseParts();
    /* UniXNU-piano (perf lane B2b): the contiguous 64 KiB chunks of a Direct BO (null: no chunked backing) and their CPU view. */
    IOBufferMemoryDescriptor **chunks_=nullptr;
    uint32_t chunk_count_=0;
    bool chunked_=false;
    /* The bytes this BO reserved against native_adreno_chunk_live at admission (a compare/exchange before the first chunk is
     * taken), 0 when nothing is held; releaseChunks() takes them back exactly once on a failure that returns the backing or on
     * the final release, and a quarantined BO keeps them (its chunks stay wired). The reservation is what a successful BO keeps
     * instead of adding again, so the budget cannot double-count or double-release a BO. */
    size_t chunk_counted_bytes_=0;
    IOReturn allocateChunks(size_t bytes,uint64_t limit,unsigned count,bool wc,const uint32_t *cancel);
    void releaseChunks();
public:
    NativeAdrenoMemory()=default;
    ~NativeAdrenoMemory()=default;
    NativeAdrenoMemory(const NativeAdrenoMemory &)=delete;
    NativeAdrenoMemory &operator=(const NativeAdrenoMemory &)=delete;
    /* Explicit driver budget; bounded to 256MiB per backing object for now.
     * Error may retain quarantined allocation state if complete() fails.
     * Caller always keeps this object and checks quarantined(), even on error.
     * CPU native4K state and kernel page ABI are checked before allocation.
     * prepare(), raw unmapped physical segments, span/PA bounds and optional
     * physical contiguity are verified before zeroing/PoC publication. */
    IOReturn allocate(size_t bytes,unsigned output_bits,bool contiguous,size_t byte_budget);
    /* Only the user BO fallback opts in; kernel objects and explicit contiguous requests keep allocate().
     * Named VM object, no lifetime KVA, explicitly prepared until fences and CPU leases retire.
     * `client` (memory policy A1): the task the BO's named entries are charged to. Only the user client passes one, for a client BO;
     * the kernel's own objects (allocate(), which makes physical-mask descriptors) never do. */
    IOReturn allocateUser(size_t bytes,unsigned bits,size_t budget,bool write_combined,const uint32_t *cancel=nullptr,
        void *client=nullptr)
    {return allocateBacking(bytes,bits,false,budget,true,write_combined,cancel,client);}
    /* A Direct BO of at least one 64 KiB chunk, backed by physically contiguous 64 KiB blocks instead of a page list: every 4 KiB
     * page of a chunk is adjacent in PA, so the paged VM can write a 16-leaf run with the contiguous hint and the TLB holds the
     * block as one entry. Kernel-wired (no named entry, so memory policy A1 charges nothing, as the mapped path), no kernel KVA of
     * its own: the client gets the cacheable CPU view of the chunks and cache maintenance goes by physical spans. Not parkable,
     * not purgeable: complete() of a contiguous buffer unmaps it without giving its pages back. Refuses with kIOReturnBadArgument
     * for a BO below 64 KiB or over the byte_budget argument; a BO over NativeAdrenoChunkMaxBoBytes or over the live-byte budget
     * above is kIOReturnNoMemory, counted as the bound turning it away; a chunk the system cannot give is kIOReturnNoMemory and
     * every chunk already taken goes back. Every one of these is the fallback to allocateUser (no new refusal branch). */
    IOReturn allocateChunked(size_t bytes,unsigned bits,size_t budget,bool write_combined,const uint32_t *cancel=nullptr);
    bool chunked() const {return chunked_;}
    uint32_t chunkCount() const {return chunk_count_;}
    static void setChunkedUser(bool enabled);
    static bool chunkedUser();
    static void setUnmappedUser(bool enabled);
    static bool unmappedUser();
    static NativeAdrenoBackingTotals backingTotals();
    NativeAdrenoMemoryFailure lastFailure() const {return failure_;}
    bool unmapped() const {return unmapped_;}
    /* A persistent task import retains its VM object across complete()/prepare(). A fallback import stays wired because a new
     * prepare() would resolve the current task VA. Only own unmapped BOs and persistent task imports park; a chunked BO never
     * parks (its backing is the wired contiguous 64 KiB chunks, not a pageable VM object - smmu-64k B2b). */
    bool parkable() const {return (unmapped_ || persistent_import_) && prepared_ && !chunked_ && !quarantined_ && !display_lease_.held();}
    /* Whether this BO can take the Volatile or Empty state (review P1): a chunked BO's pages are wired by the kernel and cannot be
     * given back, so it is not purgeable however the connection advertises it (NativeAdrenoParamsPurgeable is the connection's
     * capability, this is the per-BO truth the user client answers with). */
    bool purgeable() const {return !chunked_ && unmapped_ && !quarantined_ && !display_lease_.held();}
    bool parked() const {return (unmapped_ || imported_) && !prepared_ && !quarantined_ && !volatileBacking();}
    bool volatileBacking() const {return volatile_;}
    IOReturn park();
    IOReturn resume(unsigned output_bits,const uint32_t *cancel=nullptr);
    IOReturn setPurgeable(uint32_t state,uint32_t *previous);
    IOBufferMemoryDescriptor *retainVmCpuDescriptor();
    /* Legacy status record keeps its two reserved pool fields. */
    static void usage(uint32_t *pool_mib,uint32_t *used_mib,uint32_t *imports);
    /* pagani-gpu-kopt (NativeAdrenoKopt.h): S0 stores the accepted bits, before anything reads them. */
    static void setKopt(uint32_t bits);
    static void setPhysicalSpanMaintenance(NativeAdrenoPhysicalSpanMaintenance);
    static bool physicalSpanMaintenanceEnabled();
    /* Pins bytes at address in task (a user task's own pages) instead of allocating; prepare() wires them until park() or release().
     * There is no kernel mapping: the owner keeps its CPU mapping and does its own cache maintenance around GPU use, so
     * publishForDevice/acquireDeviceWrites have nothing to do for this object. Spans and PA bounds are checked as for allocate. */
    IOReturn importTask(void *task,uint64_t address,size_t bytes,unsigned output_bits,size_t byte_budget);
    /* M9 (ARCHITECTURE 4.14.1, IMPLEMENTATION_PLAN M9): the scanout buffer of the display hand-off as a BO, from the physical
     * segments of the presenter's IODeviceMemory at [offset, offset + bytes) (page aligned). Device memory is not wired and has no
     * kernel mapping here; the descriptor is not retained (the presenter's scanout memory lives for the boot) and must outlive the
     * BO. The GPU maps it non-cacheable for writing (NativeAdrenoVm::attributes); no CPU cache maintenance applies to it. */
    IOReturn importDevice(IOMemoryDescriptor *scanout,uint64_t offset,size_t bytes);
    bool imported() const {return imported_!=nullptr;}
    bool scanout() const {return device_;}
    /* An import of memory the owner maps read-only (the kernel could pin it for reading only): the GPU may read it, never write it. */
    bool readOnly() const {return read_only_;}
    /* After allocate(), before any device or client mapping: cleans and invalidates the pages and makes every CPU mapping of them
     * write-combined, so publishForDevice/acquireDeviceWrites have nothing left to do. release() restores the default attribute. */
    IOReturn makeWriteCombined();
    bool writeCombined() const {return write_combined_;}
    pianodisplay::LeaseFailure displayBackingFailure(IOMemoryDescriptor *memory) const;
    adrenodisplay::BackingLease &displayLease() {return display_lease_;}
    /* Restore the write-combine attribute if creating a user view changed it. */
    IOReturn reassertWriteCombined(uint32_t *reset) const
    {return write_combined_ && span_count_ && !display_lease_.held()?
        NativeAdrenoReassertWriteCombined(spans_,span_count_,reset):kIOReturnSuccess;}
    bool backed() const {return descriptor_ || parts_ || chunks_ || imported_ || device_;}
    /* UniXNU-piano (GPU-PAGED P1b): named entries the BO is made of (1 for one descriptor, 0 for other backings). */
    size_t partCount() const {return parts_?part_count_:descriptor_?1:0;}
    const IOMultiMemoryDescriptor *partsView() const {return multi_;}
    /* The CPU view of a user BO (the named entry, or the parts' IOMultiMemoryDescriptor), retained; null as retainVmCpuDescriptor. */
    IOMemoryDescriptor *retainCpuView();
    /* Refuses device references/quarantine; only clears ownership after real
     * descriptor complete() succeeds. No automatic reset or resource recycling. */
    IOReturn release();
    IOReturn holdForDevice();
    IOReturn retireAfterQuiescence();
    void quarantine() {quarantined_=true;}
    /* Requires real CPU/device exclusion and retained ownership. Before GPU
     * writes, clean+invalidate; after genuine completion, invalidate only.
     * CPU must not dirty these pages while the device owns access. */
    /* A write-combined object is skipped unless include_write_combined: then its pages are maintained through the physical aperture,
     * for a client whose view turned out to be cacheable after all (NativeAdrenoVm::distrustWriteCombined). */
    IOReturn publishForDevice(size_t offset,size_t bytes,bool device_writes,bool include_write_combined=false);
    IOReturn acquireDeviceWrites(size_t offset,size_t bytes);
    bool quarantined() const {return quarantined_;}
    uint32_t deviceReferences() const {return device_references_;}
    size_t bytes() const {return bytes_;}
    size_t spanCount() const {return span_count_;}
    const NativeAdrenoPhysicalSpan *spans() const {return spans_;}
    void *mapping() const {return mapping_;}
    /* Borrowed descriptor, never release independently or expose table pools
     * through clientMemoryForType. Sharing requires a separate owner/task ABI. */
    IOBufferMemoryDescriptor *descriptor() const {return descriptor_;}
};
#endif
