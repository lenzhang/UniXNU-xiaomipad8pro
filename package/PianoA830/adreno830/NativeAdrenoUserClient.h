/* SPDX-License-Identifier: MIT */
#ifndef NATIVE_ADRENO_USERCLIENT_H
#define NATIVE_ADRENO_USERCLIENT_H
#include "NativeAdrenoABI.h"
#include "NativeAdrenoGpuBudget.h"
#include "NativeAdrenoSubmit.h"
#include "NativeAdrenoStatus.h"
#include "NativeAdrenoBlocks.h"
#include "NativeAdrenoHandleIndex.h"
#include "NativeAdrenoSurfaceFence.h"
#include "NativeAdrenoSurfaceSync.h"
class IOMemoryDescriptor;

/* Connection-owned kernel snapshot of one SubmitJob record: its commands decoded and its pin table (the pins and the IBs' handles, sorted
 * and distinct). One preparer owns it through all retries. */
class NativeAdrenoPinTable {
    friend class NativeAdrenoUserClient;
    uint64_t inline_[16];
    uint64_t *handles_=inline_;
    size_t count_=0,allocated_bytes_=0;
    NativeAdrenoSubmitHandles *job_=nullptr;
    NativeAdrenoSubmit *pool_=nullptr;
    bool ready_=false;
    uint64_t transient_bytes_=0;
    NativeAdrenoSubmitCommands commands_;   /* 4.5 KiB: the kernel stack never holds it */
public:
    /* Copies bytes [offset, offset + bytes) of the record to target; false refuses the submit. */
    using Read=bool (*)(void *context,uint64_t offset,void *target,size_t bytes);
    NativeAdrenoPinTable()=default;
    ~NativeAdrenoPinTable();
    NativeAdrenoPinTable(const NativeAdrenoPinTable &)=delete;
    NativeAdrenoPinTable &operator=(const NativeAdrenoPinTable &)=delete;
    /* Reads a size-byte record through read (each byte once) and checks it; limit is the connection's pin limit. */
    IOReturn prepare(uint64_t size,Read read,void *context,NativeAdrenoSubmit &,size_t limit);
    /* A record already in kernel memory (an in-band structure input, a host test's buffer). */
    IOReturn prepare(const void *record,size_t size,NativeAdrenoSubmit &pool,size_t limit)
    {
        return prepare(size,[](void *context,uint64_t offset,void *target,size_t bytes) {
            __builtin_memcpy(target,static_cast<const uint8_t *>(context)+offset,bytes);return true;
        },const_cast<void *>(record),pool,limit);
    }
    const NativeAdrenoSubmitCommands &commands() const {return commands_;}
    uint64_t transientBytes() const {return transient_bytes_;}
    void reset();
};

/* Kernel-side body of the Adreno user client (one per connection), deliberately free of IOKit so it can be exercised on a host. The
 * IOKit wrapper (NativeAdrenoPublish.cpp) only copies one fixed ABI record in and out and calls these methods under the connection's
 * own lock; it adds no policy. Handles are this object's own identities, never VM, IOVA or pointer values. A mapping is retirable
 * only through freeBo, which unmaps first and then releases the backing object; both steps must succeed. The shared objects are
 * reached under their own serialisation, never this object's: the BO pool (a pooled BO's allocation and release) and imports under
 * the submit object's Memory lock (a BO outside the pool takes no lock: its pages are its own), the submit object under its Ring
 * lock (NativeAdrenoSubmitLocks), the VM under its own lock.
 * Up to NativeAdrenoClientMaxObjects live objects; the submit object's job-slot policy applies (ARCHITECTURE 5.4). */
/* open() takes the bound, a power of two; the tables grow to it by NativeAdrenoClientMinObjects objects at a time (UniXNU-piano 2026-12-23,
 * W-091: a connection held 5 MiB of wired tables for its 16384 objects from its open on, and most hold a few). */
enum : size_t {NativeAdrenoClientMinObjects=256,NativeAdrenoClientContiguousFirstBytes=65536};
/* With chunking disabled a mapped BO asks for one contiguous run from NativeAdrenoClientContiguousFirstBytes (scattered pages cost a span each) up to
 * NativeAdrenoClientContiguousMaxBytes, and after a failure no request of that size or larger asks for NativeAdrenoClientContiguousBackoffUs,
 * whichever connection failed (pagani-gpu-kopt bit 1; allocBoInner). Without the bit, 64 KiB through 2 MiB ask every time. */
enum : uint64_t {NativeAdrenoClientContiguousMaxBytes=131072,NativeAdrenoClientContiguousBackoffUs=5000000};
/* The backoff: [0] the smallest size that failed (0: none), [1] when, in the clock's microseconds. */
extern "C" volatile uint64_t native_adreno_contig_backoff[2];
/* Object slots are recycled first in, first out, and a freed slot is reused only after this many allocations of the connection
 * (ARCHITECTURE 6.5 step 2, M10): a token (slot + 1, the clientMemoryForType selector) and, once the slot encoding is on, a handle's
 * low word stay unused long after their object is gone. Only when no fresh slot is left is the oldest freed one taken earlier. */
enum : uint32_t {NativeAdrenoClientSlotQuarantine=4096};
/* Handle encoding (ARCHITECTURE 6.5): 0 (default) monotonic handles 1, 2, 3, ... as Turnip's darwin_bo_finish order requires today;
 * 1 = low 32 bits slot + 1 (<= 16384), high 32 bits the slot's generation. Switch it on only after the Turnip fix (user-space patch
 * M10) and the FIFO quarantine ran on the device (M10 step 3). Read at each allocation. */
extern "C" volatile uint32_t native_adreno_slot_handles;
/* Below full coherence, 1 (default) write-combines user BOs. At level 2 the CPU view stays cached. */
extern "C" volatile uint32_t native_adreno_wc_enabled;
/* {count, last size KiB, last end MiB} of the BoMaps refused for falling outside a client's window, for the ramoops meter line (M14 P0). */
extern "C" volatile uint32_t native_adreno_window_overflow[3];
/* Per-surface GPU fence (NativeAdrenoSurfaceFence.h): the write sets of every client's submits; PianoA830's "native-adreno-surface-fences-v2" reads it. */
extern "C" NativeAdrenoSurfaceFenceTable *native_adreno_surface_fence_table;
/* GetTimestamp's source: the counter that jobs write (CP_REG_TO_MEM of CP_ALWAYS_ON_COUNTER), at the time of the call (A830Clock.h). */
struct NativeAdrenoTimestamp {
    const void *cookie;
    IOReturn (*read)(const void *cookie,uint64_t *ticks);
};
/* The display hand-off scanout (memory type 0x5343) as one task maps it (M9, ARCHITECTURE 5.3.2): [start, start + bytes) in task,
 * backed by memory (the presenter's IODeviceMemory; outside the XNU memory window, so its pages cannot be wired as user pages). */
struct NativeAdrenoScanoutMapping {
    void *task;
    uint64_t start,bytes;
    IOMemoryDescriptor *memory;
};
#ifdef ADRENO830_MACOS
/* UniXNU-piano (2026-11-12): why this connection's last BoMap was refused (lastMapRefusal), for the console's detail line: a check of
 * mapBo's own, with up to four figures (named per code), or the VM's (code NativeAdrenoMapWhyVm, its NativeAdrenoVmRefusal in vm). */
enum NativeAdrenoMapWhy : uint8_t {
    NativeAdrenoMapWhyNone,
    NativeAdrenoMapWhyNotOpen,
    NativeAdrenoMapWhyRequest,   /* a permissions, b writeback, c shareability, d reserved (or the iova's low bits when only those) */
    NativeAdrenoMapWhyHandle,    /* no live object: a the handle; b 1 when the object exists but cannot be released yet */
    NativeAdrenoMapWhyMapped,    /* already mapped: a the handle, b its iova */
    NativeAdrenoMapWhyWindow,    /* a iova, b bytes, c the window's start, d its end */
    NativeAdrenoMapWhyScanout,   /* the scanout asked without write permission (a the permissions) */
    NativeAdrenoMapWhyVm,        /* the VM's refusal (vm); vm.memory is this object's when it was captured, else another call's */
    NativeAdrenoMapWhyVmAccess,  /* a handle, b requested iova */
    NativeAdrenoMapWhyResumeConnection, /* a handle, b pending maps, c failed residency */
    NativeAdrenoMapWhyResumeBacking, /* a handle, b parked, c volatile, d quarantined */
};
struct NativeAdrenoMapRefusal {uint8_t why;uint64_t a,b,c,d;NativeAdrenoVmRefusal vm;bool vm_captured;};
/* The mappings one connection holds: count, table ranges, bytes, its window and the highest end any mapping reached. */
struct NativeAdrenoMapUsage {uint64_t objects,spans,bytes,window_start,window_bytes,window_peak;};
/* UniXNU-piano (2026-11-12, desk-dev: WindowServer held 1.2 GiB of own BOs and nothing said what they were): the live objects by kind
 * and size, [0] own BOs below 1 MiB, [1] 1 to 16 MiB, [2] 16 to 64 MiB, [3] 64 MiB and more, [4] imports; counts and bytes. */
enum : unsigned {NativeAdrenoSizeClasses=5};
struct NativeAdrenoSizeUsage {uint64_t count[NativeAdrenoSizeClasses],bytes[NativeAdrenoSizeClasses];};
static inline unsigned NativeAdrenoSizeClass(uint64_t bytes,bool imported)
{
    if(imported)return 4;
    return bytes<(UINT64_C(1)<<20)?0:bytes<(UINT64_C(16)<<20)?1:bytes<(UINT64_C(64)<<20)?2:3;
}
/* UniXNU-piano (2026-11-12): why this connection's last BoAlloc or BoImport was refused (lastAllocRefusal), for the console's detail
 * line after its "call failed" line: the first macOS desktops said "BoAlloc -> BadArgument" for a BO past 256 MiB and "NoMemory" with
 * no figure. method is the ABI method (NativeAdrenoMethodBoAlloc or NativeAdrenoMethodBoImport); the figures are named per code. */
enum NativeAdrenoAllocWhy : uint8_t {
    NativeAdrenoAllocWhyNone,
    NativeAdrenoAllocWhyNotOpen,
    NativeAdrenoAllocWhyRequest,       /* a bytes, b align_log2 (BoImport: the address), c contiguous */
    NativeAdrenoAllocWhyLimit,         /* a bytes, b the per-object limit (maxObjectBytes), c the window's bytes (0: no window) */
    NativeAdrenoAllocWhyObjects,       /* no free object slot: a live objects, b the connection's capacity */
    NativeAdrenoAllocWhyMemory,        /* a bytes, b status, c the pool's free bytes, d its largest free extent, e bytes the pool keeps for
                                        * the render server (0: none kept); no pool room and XNU gave no (contiguous) pages, or the fill */
    NativeAdrenoAllocWhyWriteCombine,  /* a bytes, b status: the pages' write-combined attribute */
    NativeAdrenoAllocWhyImport,        /* a bytes, b status, c the import's stage (native_adreno_import_stage), d the address */
    NativeAdrenoAllocWhySurface,       /* a bytes, b status, c the IOSurfaceID the import named */
    NativeAdrenoAllocWhyBudget,        /* a bytes, b in use, c the limit, d kept for the render server (NativeAdrenoGpuBudget) */
};
struct NativeAdrenoAllocRefusal {uint8_t why;uint32_t method;uint64_t a,b,c,d,e;NativeAdrenoMemoryFailure failure{};};
struct NativeAdrenoResidencyUsage {
    uint64_t resident_bytes=0,peak_resident_bytes=0,import_bytes=0,peak_import_bytes=0;
    uint64_t imports=0,peak_imports=0;
};
#endif
class NativeAdrenoUserClient final {
    struct Entry {
        NativeAdrenoMemory memory;
        uint64_t handle=0;
        uint64_t mapped=0;
        uint64_t iova=0;
        uint64_t freed_at=0;          /* allocation count when the slot was last freed (FIFO quarantine) */
        uint32_t generation=0;        /* times the slot was handed out */
        bool used=false;
        bool mapped_state=false;
        bool unreleasable=false;
        bool imported=false;
        bool orphan=false;            /* freed and off the GPU, kept only by the sparse objects that have its pages (releaseOrphans) */
        bool scanout=false;           /* imported from the hand-off scanout (GPU writes it non-cacheable, never coherent) */
        uint64_t charged=0;           /* its bytes in the GPU memory budget now: 0 while parked */
        NativeAdrenoGpuBudget::For payer=NativeAdrenoGpuBudget::For::App;
        void *surface=nullptr;        /* the IOSurface the import named (NativeAdrenoSurfaceOps::attach), held until the free */
        Entry *next_surface=nullptr;  /* the next pinned surface of the job being submitted */
        bool fresh=false;             /* handed out by free() from the slots never used, and not published yet */
        uint32_t metadata_bytes=0;
        uint32_t token=0;
        uint32_t mapping_leases=0;
        /* UniXNU-piano (2026-12-11, bounded indirect retirement): while an accepted free waits for the jobs that were
         * in flight when the user asked, the newest fence among them (NativeAdrenoSubmit::retireRangeSince). Once the CP passed it
         * the free goes through although later jobs are outstanding. 0: no free waiting. A refused park keeps none: the object
         * stays its user's (parkEntries). */
        uint64_t retire_fence=0;
        uint32_t index=0,next_free=0;   /* this entry's place in entries_; the next freed (or retiring) slot's index + 1 (0: the newest) */
        unsigned permissions=0,writeback=0,shareability=0;
        char metadata[NativeAdrenoAbiMetadataBytes]{};
    };
    /* All-zero is the free state. entry_count_ is the bound open() was given; the blocks come as fresh_ reaches them. */
    NativeAdrenoBlocks<Entry,uint32_t(NativeAdrenoClientMinObjects)> entries_;
    size_t entry_count_=0;
    NativeAdrenoHandleIndex<NativeAdrenoClientMaxObjects> index_;   /* live handle -> its entries_ index */
    /* FIFO of freed slots, linked through the entries (index + 1, 0: none), and the slots never handed out yet: fresh_ is the first. */
    uint32_t free_oldest_=0,free_newest_=0;
    /* Accepted frees (freeBo with a reply): the client gave the object up while a job could still reach it, and reclaimRetired
     * finishes it. FIFO linked like the freed slots; no handle finds these entries. accepted_-reclaimed_ of them wait. */
    uint32_t retiring_oldest_=0,retiring_newest_=0;
    uint64_t accepted_=0,reclaimed_=0;
    IOReturn unmapBo(Entry &);
    IOReturn releaseBo(Entry &);
    IOReturn releaseBacking(Entry &);
    uint32_t orphans_=0;
    void orphan(Entry &);
    void releaseOrphans();
    IOReturn bindBo(const NativeAdrenoAbiBoBind *);
    size_t fresh_=0,live_=0;
    uint64_t allocations_=0,early_reuses_=0;
    /* Bytes of the live objects by kind (ARCHITECTURE 8.4, the MEM row's client figures): own BOs from the BO pool, own BOs outside it
     * (contiguous or scattered fallbacks), imports (task pages and the scanout). Written under the connection's lock, read by the
     * publish shell's once-a-second tick without it (relaxed atomics). */
    uint64_t pool_bytes_=0,other_bytes_=0,import_bytes_=0;
    void account(const Entry &,bool add);
#ifdef ADRENO830_MACOS
    /* UniXNU-piano: the live mappings (relaxed atomics, written under the connection's lock) and the last BoMap refusal. */
    uint64_t mapped_objects_=0,mapped_spans_=0,mapped_bytes_=0;
    uint64_t peak_mapped_bytes_=0,peak_import_bytes_=0,imports_=0,peak_imports_=0;
    /* UniXNU-piano (2026-11-12): the live objects by size class (account() adds and takes away; relaxed atomics, as the bytes above). */
    uint64_t size_count_[NativeAdrenoSizeClasses]={},size_bytes_[NativeAdrenoSizeClasses]={};
    NativeAdrenoMapRefusal map_refusal_{};
    void noteMapped(const Entry &,bool add);
    IOReturn refuseMap(uint8_t why,IOReturn status,uint64_t a=0,uint64_t b=0,uint64_t c=0,uint64_t d=0)
    {map_refusal_={why,a,b,c,d,{},false};return status;}
    /* The last BoAlloc or BoImport refusal (refuseAlloc), and the BoAlloc that found no memory: the pool's figures, under the Memory lock. */
    NativeAdrenoAllocRefusal alloc_refusal_{};
    IOReturn refuseAlloc(uint8_t why,uint32_t method,IOReturn status,uint64_t a=0,uint64_t b=0,uint64_t c=0,uint64_t d=0,uint64_t e=0)
    {alloc_refusal_={why,method,a,b,c,d,e};return status;}
    IOReturn refuseAllocMemory(uint64_t bytes,IOReturn status);
    /* UniXNU-piano (2026-11-21): the last Submit refusal (NativeAdrenoSubmitRefusal): this object's own checks, or the submit object's
     * with the entry's BO handle put back in (its VM mapping handle in b). count is the request's buffer_count. */
    NativeAdrenoSubmitRefusal submit_refusal_{};
    IOReturn refuseSubmit(uint8_t why,IOReturn status,uint32_t index=UINT32_MAX,const NativeAdrenoAbiSubmitBuffer *wire=nullptr,
        uint64_t mapped=0,uint64_t mapped_bytes=0,uint64_t a=0,uint64_t b=0)
    {
        submit_refusal_={why,index,submit_refusal_.count,wire?wire->handle:0,wire?wire->iova:0,wire?wire->bytes:0,mapped,mapped_bytes,a,b,
                         status};
        return status;
    }
#endif
    uint64_t queues_[(NativeAdrenoAbiMaxQueues+63)/64]{};   /* the open ones */
    bool queueOpen(uint64_t queue) const {return queue<NativeAdrenoAbiMaxQueues && queues_[queue/64]>>queue%64&1;}
    NativeAdrenoVm *vm_=nullptr;
    NativeAdrenoSubmit *submit_=nullptr;
    NativeAdrenoTimestamp timestamp_{};
    const NativeAdrenoStatus *status_=nullptr;
    const NativeAdrenoAbiDeviceInfo *info_=nullptr;
    bool desktop_tiles_=false;
    NativeAdrenoScanoutMapping scanout_{};
    uint32_t input_bits_=0,output_bits_=0;
    /* Scope on the shared ring and GPU space: this client's queues are the submit object's queues [queue_base_, +MaxQueues), and with a
     * window (window_bytes_ nonzero) every mapping must lie inside [window_start_, +window_bytes_), which GetDeviceInfo reports as the
     * VA and the publish shell uses to attribute a GPU page fault to this connection. */
    uint32_t queue_base_=0;
    uint32_t context_=0;   /* this client's GPU context for NativeAdrenoRing::useContext */
    uint32_t source_=NativeAdrenoRingSourceExternal;   /* whose jobs the queue meter counts them as (setRenderServer, setFrameRow) */
    uint32_t reader_=0;   /* the same for the render server, else 0: the surfaces its jobs only hold are read by it */
    void setSource(uint32_t source)
    {source_=source;reader_=(source&NativeAdrenoRingSourceMask)==NativeAdrenoRingSourceRender?source:0;}
    /* A client owns a queue range once setScope() gave it one or it has submitted into the default one (a single client that never scopes
     * owns range 0). Before either, queue_base_ is only the default 0, which a scoped client may own, so a check of "this client's own
     * range" would test someone else's jobs. */
    bool scoped_=false,used_=false;
    NativeAdrenoAbiPriority priority_{1,3};
    NativeAdrenoSubmitBuffer submit_buffers_[NativeAdrenoAbiMaxBuffers]{};   /* submit()'s list: too large for the kernel stack */
    uint64_t submit_pin_handles_[NativeAdrenoAbiMaxBuffers];   /* VM handles of a job of up to that many distinct BOs */
    /* The write set of the manifest being submitted (submitJob fills it, submit() records it with the fence and clears it).
     * surface_manifest_ false: a direct submit() (host tests), recorded as unmanifested. */
    uint64_t surface_pas_[NativeAdrenoSurfaceFenceMaxWrites]{};
    uint32_t surface_count_=0;
    bool surface_manifest_=false,surface_complete_=false;
    /* CPU locks of imported IOSurfaces (NativeAdrenoSurfaceSync.h): the surfaces the manifest being submitted names as written. */
    const NativeAdrenoSurfaceOps *surface_ops_=nullptr;
    void *surface_writes_[NativeAdrenoAbiMaxAccesses]{};
    uint32_t surface_write_count_=0;
    bool namesSurfaceWrite(const void *surface) const
    {
        for(uint32_t i=0;i<surface_write_count_;++i)if(surface_writes_[i]==surface)return true;
        return false;
    }
    void noteSurfaces(const Entry *pinned,uint32_t fence);
    static bool pageAddress(const NativeAdrenoMemory &memory,uint64_t offset,uint64_t *physical);
    IOReturn submitJob(NativeAdrenoAbiSubmitReply *,const NativeAdrenoRingClock *,NativeAdrenoPinTable &pins);
    uint32_t after_[NativeAdrenoFenceLine::Entries]{};   /* the unfinished jobs the one being submitted follows */
    uint32_t retry_fence_=0;   /* after a submit answered NativeAdrenoSubmitRetry: the fence to sleep on */
    uint64_t window_start_=0,window_bytes_=0,window_peak_=0;
    uint64_t next_handle_=1;
    bool open_=false;
    size_t suspended_maps_=0,resume_maps_=0;
    bool residency_failed_=false;
    /* UniXNU-piano (2026-12-11): Submit calls of this connection in progress, the wrapper's ring-space retries included. The
     * wrapper brackets each with submitBegin/submitEnd. The connection's own lock already keeps a free off a Submit in progress,
     * but that lock is dropped between two tries of a full ring, and a job landing from such a try began before a free that ran
     * in between: no free takes its snapshot while one is in progress. Any thread (atomic). */
    uint32_t submitting_=0;
    void suspendMapping(Entry &);
    IOReturn resumeEntry(Entry &);
    IOReturn resumeConnection();
    IOReturn parkEntries(Entry *only);
    IOReturn boSetPurgeable(const NativeAdrenoAbiBoSetPurgeable &,NativeAdrenoAbiBoSetPurgeableReply &);
    Entry *find(uint64_t);
    const Entry *find(uint64_t) const;
    /* why (when null): kIOReturnNoResources with every slot in use or the table budget spent, kIOReturnNoMemory without memory. */
    Entry *free(IOReturn *why);
    void clear(Entry &);
    void publish(Entry &);
    const uint32_t *allocation_cancel_=nullptr;
    /* UniXNU-piano (2026-12-08, memory policy A1): the task that opened this connection, which its client BOs are charged to
     * (setOwnerTask). Borrowed: the IOKit wrapper holds the reference for the connection's life, and each charged BO takes its own. */
    void *owner_task_=nullptr;
    bool (*device_ready_)()=nullptr;
    bool deviceReady() const {return !device_ready_ || device_ready_();}
    NativeAdrenoGpuBudget *gpu_budget_=nullptr;
    bool budget_render_=false;
    /* Before its pages are wired. A surface's go through surface_ops_: other connections may hold them already. */
    bool chargeEntry(Entry &,uint64_t bytes,bool own);
    void giveEntry(Entry &);
    IOReturn refuseBudget(uint32_t method,uint64_t bytes);
    IOReturn resumeMemory(Entry &);
    NativeAdrenoGpuBudget::For payer(bool own) const
    {
        return !budget_render_?NativeAdrenoGpuBudget::For::App:own?NativeAdrenoGpuBudget::For::RenderOwn:NativeAdrenoGpuBudget::For::Render;
    }
    IOReturn submitResumed(const NativeAdrenoSubmitCommands *,NativeAdrenoAbiSubmitReply *,NativeAdrenoPinTable *,uint64_t);
    IOReturn allocBoInner(const NativeAdrenoAbiBoAlloc *,NativeAdrenoAbiBoAllocReply *,const NativeAdrenoRingClock *);
    void releaseEntry(Entry &);   /* a failed allocation/import: release what it left, and the slot is free() 's again at once */
public:
    NativeAdrenoUserClient()=default;
    ~NativeAdrenoUserClient()=default;
    NativeAdrenoUserClient(const NativeAdrenoUserClient &)=delete;
    NativeAdrenoUserClient &operator=(const NativeAdrenoUserClient &)=delete;
    /* Mounts one already-qualified context. input/output bits describe the GPU address space and the SMMU output range (IDR2.OAS, 36
     * on SM8750) and are reported, never guessed; output_bits also bounds every BO's physical address. objects: the most live objects
     * (a power of two from NativeAdrenoClientMinObjects to NativeAdrenoClientMaxObjects; the tables grow to it as objects come). */
    IOReturn open(uint32_t abi_version,NativeAdrenoVm *,NativeAdrenoSubmit *,
        uint32_t input_bits,uint32_t output_bits,size_t objects=NativeAdrenoClientMaxObjects);
    /* The objects this connection can hold (0 while closed). */
    size_t capacity() const {return entry_count_;}
    /* Bytes of the object table and the handle index now. */
    size_t tableBytes() const {return entries_.bytes()+index_.bytes();}
    /* One client of several on the same VM, submit object and ring: its queue range (queue_base a multiple of NativeAdrenoAbiMaxQueues) and
     * GPU address window (4 KiB aligned, inside the input range; bytes 0 = unrestricted). Only while open with no live object or job. */
    IOReturn setScope(uint32_t queue_base,uint64_t window_start,uint64_t window_bytes);
    /* The publish shell names the render server's connections (whatever slot they got): their submissions go to the ring as the
     * render server's, every other client's as an external process's (the queue meter's attribution, ARCHITECTURE 4.13.5; nothing
     * else changes). Only while open; open() starts every connection as external. */
    void setRenderServer(bool render_server)
    {if(open_)setSource(render_server?NativeAdrenoRingSourceRender:NativeAdrenoRingSourceExternal);}
    /* Who the process is in the frame ledger (NativeAdrenoFrameLedger::open()); goes with the source, its row also to the ring's stamp.
     * The applications share the GPU by process. */
    void setFrameRow(uint64_t who)
    {
        if(!open_)return;
        setSource((source_&NativeAdrenoRingSourceMask)|(uint32_t(who)&0xff)<<NativeAdrenoRingRowShift);
        if(status_)status_->setProcess(NativeAdrenoFrameRowOf(who)>=NativeAdrenoFrameFirst?who:0);
    }
    uint32_t source() const {return source_;}
    /* Highest end address (exclusive) any mapping of this client has reached, 0 before the first. */
    uint64_t windowPeak() const {return window_peak_;}
    uint64_t windowStart() const {return window_start_;}
    uint64_t windowBytes() const {return window_bytes_;}
    uint32_t queueBase() const {return queue_base_;}
    /* Whether a GPU address lies in this client's window (never without a window): the page-fault attribution of ARCHITECTURE 4.12.3. */
    bool windowContains(uint64_t iova) const {return window_bytes_ && iova>=window_start_ && iova-window_start_<window_bytes_;}
    /* Whether any job is unobserved in the range this client owns (never, while it owns none). */
    bool ownRangeOutstanding() const;
    /* Refuses while any object is live or any of this client's jobs is unobserved. */
    IOReturn close();
    /* A Submit of this connection began and ended (the IOKit wrapper, around its whole retry loop). */
    void submitBegin() {__atomic_add_fetch(&submitting_,1u,__ATOMIC_ACQ_REL);}
    void submitEnd() {__atomic_sub_fetch(&submitting_,1u,__ATOMIC_ACQ_REL);}
    /* Connection teardown: waits for every outstanding job, then unmaps and frees every object, closes every queue and
     * closes the client. An object that refuses (never released objects, a release that failed) stays live and the call answers the
     * first refusal, but every other object is still freed: one refusal no longer keeps every later object of the connection for
     * the rest of the boot. A refused wait frees nothing; nothing is forced. The
     * IOKit wrapper must close CPU view admission and detach its views first. */
    IOReturn releaseAll(const NativeAdrenoRingClock *,uint32_t timeout_us);
    uint32_t context() const {return context_;}
    bool cancelJobs() {return open_ && submit_->cancelContext(context_);}
    /* Backing object of a token returned by cpuMap while its lease is held (clientMemoryForType); null otherwise. */
    NativeAdrenoMemory *memoryForToken(uint32_t token);
    /* CPU mappings of the BO of this token that BoCpuMap handed out and BoCpuUnmap has not given back; 0 for no such BO. */
    uint32_t mappingLeases(uint32_t token) const;
    /* The token (clientMemoryForType selector) of a live handle, 0 for none.
     * The IOKit wrapper uses it to validate the owner of a view before closing it. */
    uint32_t tokenOf(uint64_t handle) const;
    /* Bytes of the live objects: own BOs from the BO pool, own BOs outside it, imports. Any thread (relaxed reads). */
    void usage(uint64_t *pool,uint64_t *other,uint64_t *imported) const;
#ifdef ADRENO830_MACOS
    /* UniXNU-piano: the mappings this connection holds (any thread, relaxed reads) and why its last BoMap was refused (read by the
     * IOKit wrapper right after that call, under the connection's lock). */
    void mapUsage(NativeAdrenoMapUsage *) const;
    /* GPU-mapped bytes and published import handles (including scanout), with lifetime high-water marks. */
    NativeAdrenoResidencyUsage residencyUsage() const;
    /* UniXNU-piano (2026-11-12): the live objects by size class (NativeAdrenoSizeUsage), for the console's va/sizes lines. */
    void sizeUsage(NativeAdrenoSizeUsage *) const;
    NativeAdrenoMapRefusal lastMapRefusal() const {return map_refusal_;}
    /* UniXNU-piano (2026-11-12): why the last BoAlloc or BoImport was refused (read as lastMapRefusal is). */
    NativeAdrenoAllocRefusal lastAllocRefusal() const {return alloc_refusal_;}
    /* UniXNU-piano (2026-11-21): why the last Submit was refused (why None: it was not, or before any check; read as lastMapRefusal is). */
    NativeAdrenoSubmitRefusal lastSubmitRefusal() const {return submit_refusal_;}
    /* The largest BO or import this connection can use, Query's max_bo_bytes: its GPU window (a larger object could never be mapped),
     * page aligned, at most NativeAdrenoMemoryMaxBytes; NativeAdrenoMemoryMaxBytes without a window. Upstream: 256 MiB
     * (NativeAdrenoAbiMaxBoBytesShift) whatever the window. */
    uint64_t maxObjectBytes() const
    {
        const uint64_t w=window_bytes_&~UINT64_C(4095);
        return w && w<NativeAdrenoMemoryMaxBytes?w:uint64_t(NativeAdrenoMemoryMaxBytes);
    }
#else
    uint64_t maxObjectBytes() const {return UINT64_C(1)<<NativeAdrenoAbiMaxBoBytesShift;}
#endif
    static bool isSubmit(uint32_t method) {return method==NativeAdrenoMethodSubmitJob;}
    NativeAdrenoAbiPriority priority() const {return priority_;}
    IOReturn query(NativeAdrenoAbiParams *);
    /* clock (dispatch's; optional): the contiguous backoff's time and the zero fill's. Without one nothing is remembered or timed. */
    IOReturn allocBo(const NativeAdrenoAbiBoAlloc *,NativeAdrenoAbiBoAllocReply *,const NativeAdrenoRingClock *clock=nullptr);
    void setAllocationCancel(const uint32_t *cancel) {allocation_cancel_=cancel;}
    /* UniXNU-piano (W-091 review P1): the budget this connection's object table and handle index are charged to (NativeAdrenoTableBudget.h;
     * null: none). Only while closed; it stays for later opens. close() gives back everything they hold. */
    IOReturn setTableBudget(NativeAdrenoTableBudget *budget)
    {return !open_ && entries_.chargeTo(budget) && index_.chargeTo(budget)?kIOReturnSuccess:kIOReturnBusy;}
    /* Memory policy A1: the task this connection's client BOs are charged to (their named entries, kIOMemoryLedgerTagGraphics), set by
     * the IOKit wrapper at mount from the opening task; null (the kernel's own client): no BO is charged. The kernel's own objects
     * (page tables, rings, firmware) are never charged, whoever allocates them. */
    void setOwnerTask(void *task) {owner_task_=task;}
    /* False while the device is lost: a loss does not prove that DMA stopped, so no mapping changes until a reset. */
    void setDeviceReady(bool (*ready)()) {device_ready_=ready;}
    /* The budget its buffers and imports are charged to, set at mount. None (the kernel's own client): not charged. */
    void setGpuBudget(NativeAdrenoGpuBudget *budget,bool render_server) {gpu_budget_=budget;budget_render_=render_server;}
    /* The IOSurface side of imports, set at mount. Without it an import that names a surface is refused. */
    void setSurfaceOps(const NativeAdrenoSurfaceOps *ops) {surface_ops_=ops;}
    void reclaim(bool discard_volatile);
    bool hasParkable() const;
    IOReturn mapBo(const NativeAdrenoAbiBoMap *,NativeAdrenoAbiBoMapReply *);
    /* BoImport: pins the caller's pages. Only the IOKit wrapper can call it, with the calling task; dispatch() refuses the method
     * because it has no task (the kernel mailbox path cannot import). An address range inside the task's scanout mapping (setScanout)
     * becomes a BO of the scanout's own physical range instead (M9): nothing is wired, the GPU maps it non-cacheable and writes it. */
    /* whole: the driver's own import (NativeAdrenoOwnClient.h) of all of this memory, of which the request has the size and the surface. */
    IOReturn importBo(const NativeAdrenoAbiBoImport *,void *task,NativeAdrenoAbiBoAllocReply *,IOMemoryDescriptor *whole=nullptr);
    /* M9: the scanout mapping of the calling task, as the wrapper found it right before an import (memory null or bytes 0: none). */
    void setScanout(const NativeAdrenoScanoutMapping *);
    /* Whether [address, address + bytes) of task lies inside its scanout mapping; *offset is then its offset in the scanout. */
    bool isScanoutAddress(void *task,uint64_t address,uint64_t bytes,uint64_t *offset) const;
    /* Unmaps if still mapped, then releases the backing object. A failure at
     * either step keeps the entry live and unmapped where possible. With a reply, an object that jobs in flight may reach is not
     * refused: the handle is gone at once and the kernel owns the rest (NativeAdrenoAbiBoFreeReply). */
    IOReturn freeBo(const NativeAdrenoAbiBoFree *,NativeAdrenoAbiBoFreeReply *reply=nullptr);
    /* Accepted frees not finished yet. Any thread. */
    uint64_t retiring() const {return __atomic_load_n(&accepted_,__ATOMIC_RELAXED)-__atomic_load_n(&reclaimed_,__ATOMIC_RELAXED);}
    /* Finishes the accepted frees whose jobs are done, oldest first, and publishes how many. Under the connection's lock; the GPU may
     * sleep (NativeAdrenoVm::settle). */
    void reclaimRetired();
    /* A submission. wait_fence is only validated (validateWaitFence): the ring orders it, there is no CPU wait. Besides the ABI's
     * answers it can return NativeAdrenoSubmitRetry (the caller has nothing in flight and the ring is full): the IOKit wrapper sleeps
     * on retryFence() without any lock and submits again (NativeAdrenoSubmitWithRetry); that status never reaches user space. */
    IOReturn submit(const NativeAdrenoSubmitCommands *,NativeAdrenoAbiSubmitReply *,const NativeAdrenoRingClock *,
        NativeAdrenoPinTable *pins=nullptr,uint64_t transient_bytes=0);
    uint32_t retryFence() const {return retry_fence_;}
    /* A submission's wait_fence: zero, or a fence the ring already issued (at most the newest handed out); anything else is refused. */
    IOReturn validateWaitFence(uint64_t fence) const;
    IOReturn cpuMap(const NativeAdrenoAbiBoCpuMap *,NativeAdrenoAbiBoCpuMapReply *);
    IOReturn cpuUnmap(const NativeAdrenoAbiBoCpuUnmap *);
    IOReturn createQueue(NativeAdrenoAbiQueueReply *);
    IOReturn closeQueue(const NativeAdrenoAbiQueue *);
    IOReturn setMetadata(const NativeAdrenoAbiMetadata *);
    IOReturn getMetadata(const NativeAdrenoAbiMetadata *,NativeAdrenoAbiMetadata *);
    /* Checks the fence (timeout 0: once) and retires its job when passed. The kernel calls it only with timeout 0, after its lock-free
     * sleep on the fence event (ARCHITECTURE 4.13.3); a nonzero timeout polls with the clock's idle hook (host tests). */
    IOReturn waitFence(const NativeAdrenoAbiWaitFence *,const NativeAdrenoRingClock *);
    /* One external-method entry: exact record sizes are required, unknown
     * methods are unsupported and no output byte is modified on failure. The
     * IOKit wrapper should only copy these buffers and call this function. */
    IOReturn dispatch(uint32_t method,const void *input,size_t input_size,
        void *output,size_t output_size,const NativeAdrenoRingClock *,NativeAdrenoPinTable *pins=nullptr);
    static size_t inputSize(uint32_t method);
    static size_t outputSize(uint32_t method);
    size_t liveObjects() const;
    /* Allocations so far and slot reuses that came before the quarantine passed (no fresh slot left). */
    uint64_t allocations() const {return allocations_;}
    uint64_t earlyReuses() const {return early_reuses_;}
    /* Optional GPU timestamp source; absent means the method stays unsupported. */
    IOReturn attachTimestamp(const NativeAdrenoTimestamp &);
    IOReturn timestamp(NativeAdrenoAbiTimestamp *);
    /* This connection's fault/suspend counters (the wrapper mounts one per connection); absent means the status method stays unsupported. */
    IOReturn attachStatus(const NativeAdrenoStatus *);
    IOReturn status(NativeAdrenoAbiStatus *);
    /* Optional constant device facts; absent means the method stays unsupported. */
    IOReturn attachDeviceInfo(const NativeAdrenoAbiDeviceInfo *);
    /* What the display said of the desktop's surfaces when this connection opened (NativeAdrenoDeviceDesktopTiles). Only while open. */
    void setDesktopTiles(bool tiles) {if(open_)desktop_tiles_=tiles;}
    IOReturn deviceInfo(NativeAdrenoAbiDeviceInfo *);
    bool mapped(uint64_t handle);
    /* Backing object of a live handle, for the IOKit wrapper's clientMemoryForType and for kernel self-tests;
     * null for an unknown or unreleasable handle. The client keeps ownership. */
    NativeAdrenoMemory *memoryOf(uint64_t handle);
};
#endif
