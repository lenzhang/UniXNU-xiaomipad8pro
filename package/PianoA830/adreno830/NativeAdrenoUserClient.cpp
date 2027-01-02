/* SPDX-License-Identifier: MIT */
#include "NativeAdrenoUserClient.h"
#include "NativeAdrenoFrameLedger.h"
#include "NativeAdrenoMeter.h"
#include "NativeAdrenoPoolBypass.h"   /* UniXNU-piano: GPU-PAGED P0b */
#include <IOKit/IOLib.h>
#include <string.h>

namespace {
void siftHandles(uint64_t *handles,size_t root,size_t end)
{
    const uint64_t value=handles[root];
    while(root<end/2) {
        size_t child=root*2+1;
        if(child+1<end && handles[child]<handles[child+1])++child;
        if(value>=handles[child])break;
        handles[root]=handles[child];
        root=child;
    }
    handles[root]=value;
}
}
NativeAdrenoPinTable::~NativeAdrenoPinTable()
{
    if(allocated_bytes_)IOFreeData(handles_,allocated_bytes_);
    reset();
}
void NativeAdrenoPinTable::reset()
{
    if(job_)pool_->recycleHandles(job_);
    job_=nullptr;count_=0;ready_=false;
}
/* The one copy of a SubmitJob record: its header, then each array straight into its decoded place (the IBs and accesses into commands_,
 * the pins into the handle table), each read exactly once. The record's size must be what its counts say. */
IOReturn NativeAdrenoPinTable::prepare(uint64_t size,Read read,void *context,NativeAdrenoSubmit &pool,size_t limit)
{
    reset();
    NativeAdrenoAbiSubmitJob head{};
    if(!read || size<sizeof(head) || size>NativeAdrenoAbiMaxSubmitJobBytes || !read(context,0,&head,sizeof(head)))
        return kIOReturnBadArgument;
    const uint32_t commands=head.buffer_count,accesses=head.access_count,pins=head.pin_count;
    if(!commands || commands>NativeAdrenoAbiMaxBuffers || accesses>NativeAdrenoAbiMaxAccesses ||
       pins>limit || pins>NativeAdrenoAbiMaxPins || size!=NativeAdrenoAbiSubmitJobBytes(commands,accesses,pins))
        return kIOReturnBadArgument;
    const size_t count=size_t(pins)+commands,bytes=count*sizeof(uint64_t);   /* bounded above: no overflow */
    if(bytes>sizeof(inline_) && bytes>allocated_bytes_) {
        auto *storage=static_cast<uint64_t *>(IOMallocData(bytes));
        if(!storage)return kIOReturnNoMemory;
        if(allocated_bytes_)IOFreeData(handles_,allocated_bytes_);
        handles_=storage;allocated_bytes_=bytes;
    }
    commands_.buffer_count=commands;commands_.access_count=accesses;commands_.manifest_flags=head.manifest_flags;
    commands_.queue=head.queue;commands_.wait_fence=head.wait_fence;commands_.manifest_seq=head.manifest_seq;
    transient_bytes_=head.transient_bytes;
    uint64_t at=sizeof(head);
    if(!read(context,at,commands_.buffers,commands*sizeof(NativeAdrenoAbiSubmitBuffer)))return kIOReturnBadArgument;
    at+=commands*sizeof(NativeAdrenoAbiSubmitBuffer);
    if(accesses && !read(context,at,commands_.accesses,accesses*sizeof(NativeAdrenoAbiSubmitAccess)))return kIOReturnBadArgument;
    at+=accesses*sizeof(NativeAdrenoAbiSubmitAccess);
    if(pins && !read(context,at,handles_,pins*sizeof(uint64_t)))return kIOReturnBadArgument;
    for(size_t i=0;i<commands;++i)handles_[pins+i]=commands_.buffers[i].handle;
    /* Heapsort bounds duplicate detection even for adversarial orderings.
     * Keep only one reference for a BO named both as a command and a pin. */
    for(size_t i=count/2;i;--i)siftHandles(handles_,i-1,count);
    for(size_t i=count-1;i;--i) {
        const uint64_t greatest=handles_[0];
        handles_[0]=handles_[i];handles_[i]=greatest;
        siftHandles(handles_,0,i);
    }
    for(size_t i=0;i<count;++i)
        if(!count_ || handles_[i]!=handles_[count_-1])handles_[count_++]=handles_[i];
    if(count_>NativeAdrenoSubmitMaxBuffers) {
        pool_=&pool;
        job_=pool.takeHandles(count_);
        if(!job_)return kIOReturnNoMemory;
    }
    ready_=true;
    return kIOReturnSuccess;
}

static_assert(uint32_t(NativeAdrenoSubmitRangeQueues)==uint32_t(NativeAdrenoAbiMaxQueues),"one submit range per client's queues");
static_assert(size_t(NativeAdrenoAbiMaxPins)==NativeAdrenoClientMaxObjects,"the pin table can name every live object");
static_assert(NativeAdrenoClientMaxObjects<=UINT32_MAX-1,"tokens are slot + 1 in 32 bits");
extern "C" {volatile uint64_t native_adreno_contig_backoff[2];}
/* Write-combine user BOs on the non-coherent path unless disabled for diagnostics. */
extern "C" {volatile uint32_t native_adreno_wc_enabled=1;}
/* ARCHITECTURE 6.5 step 3: the slot encoding of handles stays off until the Turnip order fix and the FIFO quarantine ran on the device. */
extern "C" {volatile uint32_t native_adreno_slot_handles=0;}
/* BoImport record: [0] calls, [1] refused, [2..5] last refusal (status, stage, bytes, address), [6..9] first refusal. Stages 1..3 are
 * this file's checks, 4 the memory object's own import (importTask / importDevice), 5 a scanout import, 6 the IOSurface it names. */
extern "C" {volatile uint64_t native_adreno_import_diag[10];}
/* Imports and their release (int-233/234: Core Animation's render thread waited in vm_deallocate for pages a kernel wiring held): [0] imports
 * alive, [1] frees of an import refused, [2] last refusal status; then the 8 newest imports as {address, pid<<40|bytes, handle, state}, state
 * 1 alive, 2 released, 3 free refused, 4 scanout. */
extern "C" {volatile uint64_t native_adreno_import_live[3+8*4];}
/* Per ABI method: [0] calls, [1] calls that returned non-zero, [2] last status. */
extern "C" {volatile uint32_t native_adreno_method_stats[NativeAdrenoMethodSubmitJob+1][3];}
/* Why BoMap fails: up to five distinct statuses with their counts, then the last failed request's iova page and handle. */
extern "C" {volatile uint32_t native_adreno_map_fail[6][2];}
/* {count, last size KiB, last end MiB} of the mappings that fell outside their client's window. */
extern "C" {volatile uint32_t native_adreno_window_overflow[3];}
/* UniXNU-piano (2026-12-15, per-surface GPU fence): every client's write sets, one table (NativeAdrenoSurfaceFence.h),
 * allocated once before the service is published and never freed. */
extern "C" {NativeAdrenoSurfaceFenceTable *native_adreno_surface_fence_table=nullptr;}
extern "C" int proc_selfpid(void);
/* Adreno740 a8a41de (MIT): bounded per-kind rows of {word count, caller PID, payload}. Allocate on first use. */
extern "C" {
uint32_t *native_adreno_pass_log=nullptr,*native_adreno_pipe_log=nullptr;
uint32_t native_adreno_pass_count=0,native_adreno_pipe_count=0;
}
/* UniXNU-piano: a BoMap refusal records why (NativeAdrenoMapWhy, lastMapRefusal) in macOS builds; elsewhere the status alone, as before. */
#ifdef ADRENO830_MACOS
#define MAP_REFUSE(why,status,a,b,c,d) refuseMap(NativeAdrenoMapWhy##why,status,a,b,c,d)
/* UniXNU-piano (2026-11-12): a BoAlloc's or BoImport's refusal records why (NativeAdrenoAllocWhy, lastAllocRefusal) the same way. */
#define ALLOC_REFUSE(why,method,status,a,b,c) refuseAlloc(NativeAdrenoAllocWhy##why,NativeAdrenoMethod##method,status,a,b,c)
extern "C" volatile uint32_t native_adreno_import_stage;   /* NativeAdrenoMemory.cpp: where the last import stopped */
/* UniXNU-piano (2026-11-21): a Submit's own refusal records why (NativeAdrenoSubmitWhy, lastSubmitRefusal); an entry's with its figures. */
#define SUBMIT_REFUSE(why,status,a) refuseSubmit(NativeAdrenoSubmitWhy##why,status,UINT32_MAX,nullptr,0,0,a)
#define SUBMIT_REFUSE_CHARGE(status,charged,pinned) refuseSubmit(NativeAdrenoSubmitWhyTransient,status,UINT32_MAX,nullptr,0,0,charged,pinned)
#define SUBMIT_REFUSE_ENTRY(why,status,i,wire,mapped,mapped_bytes,a) \
    refuseSubmit(NativeAdrenoSubmitWhy##why,status,i,&(wire),mapped,mapped_bytes,a)
#else
#define MAP_REFUSE(why,status,a,b,c,d) (status)
#define ALLOC_REFUSE(why,method,status,a,b,c) (status)
#define SUBMIT_REFUSE(why,status,a) (status)
#define SUBMIT_REFUSE_CHARGE(status,charged,pinned) (status)
#define SUBMIT_REFUSE_ENTRY(why,status,i,wire,mapped,mapped_bytes,a) (status)
#endif
namespace {
IOReturn recordNote(const NativeAdrenoSubmit *submit,const NativeAdrenoAbiNote &note)
{
    if((note.kind!=NativeAdrenoNotePass && note.kind!=NativeAdrenoNotePipeline) || note.count>NativeAdrenoNoteWords)
        return kIOReturnBadArgument;
    constexpr unsigned rows=512,row_words=2+NativeAdrenoNoteWords;
    const bool pass=note.kind==NativeAdrenoNotePass;
    NativeAdrenoSubmitGuard lock(submit,NativeAdrenoSubmitLockMemory);
    uint32_t *&log=pass?native_adreno_pass_log:native_adreno_pipe_log;
    uint32_t &next=pass?native_adreno_pass_count:native_adreno_pipe_count;
    if(!log)log=static_cast<uint32_t *>(IOMallocZero(rows*row_words*sizeof(*log)));
    if(!log)return kIOReturnNoMemory;
    uint32_t *row=log+(next%rows)*row_words;
    row[0]=note.count;row[1]=uint32_t(proc_selfpid());
    for(unsigned i=0;i<NativeAdrenoNoteWords;++i)row[2+i]=i<note.count?note.words[i]:0;
    ++next;
    return kIOReturnSuccess;
}

unsigned gImportNext;
void noteImportState(uint64_t handle,uint64_t state)
{
    for(unsigned i=0;i<8;++i)if(native_adreno_import_live[3+i*4+2]==handle) {native_adreno_import_live[3+i*4+3]=state;return;}
}
void noteImport(IOReturn status,uint32_t stage,uint64_t bytes,uint64_t address)
{
    if(!status)return;
    native_adreno_import_diag[1]=native_adreno_import_diag[1]+1;
    native_adreno_import_diag[2]=(uint32_t)status;native_adreno_import_diag[3]=stage;native_adreno_import_diag[4]=bytes;
    native_adreno_import_diag[5]=address;
    if(native_adreno_import_diag[1]==1) {
        native_adreno_import_diag[6]=(uint32_t)status;native_adreno_import_diag[7]=stage;native_adreno_import_diag[8]=bytes;
        native_adreno_import_diag[9]=address;
    }
}
}
/* The contiguous attempt of a BO outside the pool (upstream Adreno740 01ed692; pagani-gpu-kopt bit 1). A request the free memory cannot
 * serve scans every free page before it gives up, under the VM's page-queue and free-page locks (vm_page_find_contiguous), so a failed
 * search delays every page allocation of the system, not only this call. Upstream's 124 searches took 163 ms each at the median, and
 * every success was 64 to 128 KiB: so larger BOs never ask, and after a failure no request of that size or larger asks for 5 s. The
 * free memory is everyone's, so the backoff is too; the connections get here without a common lock and a race between its two words
 * costs at most one search more or fewer. */
static bool contiguousAllowed(uint64_t bytes,const NativeAdrenoRingClock *clock)
{
    if(bytes<NativeAdrenoClientContiguousFirstBytes || bytes>NativeAdrenoBlockBytes)return false;
    if(!NativeAdrenoKoptOn(NativeAdrenoKoptContiguous))return true;
    if(bytes>NativeAdrenoClientContiguousMaxBytes)return false;
    const uint64_t failed=__atomic_load_n(&native_adreno_contig_backoff[0],__ATOMIC_RELAXED);
    if(!failed)return true;
    if(clock && clock->now_us && clock->now_us(clock->cookie)-__atomic_load_n(&native_adreno_contig_backoff[1],__ATOMIC_RELAXED)>=
        NativeAdrenoClientContiguousBackoffUs) {
        __atomic_store_n(&native_adreno_contig_backoff[0],uint64_t(0),__ATOMIC_RELAXED);
        return true;
    }
    return bytes<failed;
}
static void contiguousFailed(uint64_t bytes,const NativeAdrenoRingClock *clock)
{
    __atomic_fetch_add(&native_adreno_meter_contig[1],1u,__ATOMIC_RELAXED);
    if(!NativeAdrenoKoptOn(NativeAdrenoKoptContiguous) || !clock || !clock->now_us)return;
    __atomic_store_n(&native_adreno_contig_backoff[1],clock->now_us(clock->cookie),__ATOMIC_RELAXED);
    __atomic_store_n(&native_adreno_contig_backoff[0],bytes,__ATOMIC_RELAXED);
}

NativeAdrenoUserClient::Entry *NativeAdrenoUserClient::find(uint64_t handle)
{
    const uint32_t index=index_.find(handle);
    if(index>=fresh_)return nullptr;
    Entry &entry=entries_[index];
    return entry.used && entry.handle==handle?&entry:nullptr;
}
const NativeAdrenoUserClient::Entry *NativeAdrenoUserClient::find(uint64_t handle) const
{
    return const_cast<NativeAdrenoUserClient *>(this)->find(handle);
}
/* A slot for a new object (ARCHITECTURE 6.5 step 2): the oldest freed slot once NativeAdrenoClientSlotQuarantine allocations passed
 * since it was freed, else a slot never handed out, else (no fresh slot left, or no memory or budget for one) the oldest freed one
 * anyway. Null with every slot in use or without memory or budget for the tables (*why says which); nothing changed then. */
NativeAdrenoUserClient::Entry *NativeAdrenoUserClient::free(IOReturn *why)
{
    *why=kIOReturnNoResources;
    if(!open_)return nullptr;
    if(!index_.reserve<NativeAdrenoClientMinObjects>(live_+1)) {
        if(live_<entry_count_ && !index_.overBudget())*why=kIOReturnNoMemory;
        return nullptr;
    }
    const bool quarantined=free_oldest_ && allocations_-entries_[free_oldest_-1].freed_at<NativeAdrenoClientSlotQuarantine;
    if(!free_oldest_ || quarantined) {
        if(fresh_<entry_count_ && entries_.reach(uint32_t(fresh_+1))) {
            Entry &entry=entries_[fresh_];
            entry.index=uint32_t(fresh_++);entry.fresh=true;
            return &entry;
        }
        if(!free_oldest_) {
            if(fresh_<entry_count_ && !entries_.overBudget())*why=kIOReturnNoMemory;
            return nullptr;
        }
        ++early_reuses_;
    }
    Entry &entry=entries_[free_oldest_-1];
    free_oldest_=entry.next_free;entry.next_free=0;
    if(!free_oldest_)free_newest_=0;
    return &entry;
}
bool NativeAdrenoUserClient::chargeEntry(Entry &entry,uint64_t bytes,bool own)
{
    if(!gpu_budget_)return true;
    entry.payer=payer(own);
    if(!(entry.surface?surface_ops_->wire(entry.surface,bytes,gpu_budget_,entry.payer,false):gpu_budget_->charge(bytes,entry.payer)))
        return false;
    entry.charged=bytes;
    return true;
}
void NativeAdrenoUserClient::giveEntry(Entry &entry)
{
    if(!entry.charged)return;
    if(entry.surface)surface_ops_->unwire(entry.surface);else gpu_budget_->give(entry.charged,entry.payer);
    entry.charged=0;
}
IOReturn NativeAdrenoUserClient::refuseBudget(uint32_t method,uint64_t bytes)
{
#ifdef ADRENO830_MACOS
    return refuseAlloc(NativeAdrenoAllocWhyBudget,method,kIOReturnNoResources,bytes,gpu_budget_->inUse(),gpu_budget_->most(),
        budget_render_?0:gpu_budget_->kept());
#else
    (void)method;(void)bytes;
    return kIOReturnNoResources;
#endif
}
IOReturn NativeAdrenoUserClient::resumeMemory(Entry &entry)
{
    if(!entry.memory.parked())return kIOReturnSuccess;
    const IOReturn status=entry.memory.resume(output_bits_,allocation_cancel_);
    if(!status && gpu_budget_ && !entry.charged) {
        entry.charged=entry.memory.bytes();
        if(entry.surface)(void)surface_ops_->wire(entry.surface,entry.charged,gpu_budget_,entry.payer,true);
        else gpu_budget_->restore(entry.charged,entry.payer);
    }
    return status;
}
/* A new live entry with a handle: counted and findable. */
void NativeAdrenoUserClient::publish(Entry &entry)
{
    const uint32_t index=entry.index;
    ++allocations_;entry.fresh=false;
    if(!++entry.generation)entry.generation=1;
    entry.used=true;
    entry.handle=native_adreno_slot_handles?(uint64_t)entry.generation<<32|(index+1):next_handle_++;
    entry.token=index+1;++live_;
    index_.insert(entry.handle,index);
    account(entry,true);
}
/* The live bytes by kind, from the backing object itself (valid from a successful allocate/import until its release). */
void NativeAdrenoUserClient::account(const Entry &entry,bool add)
{
    const NativeAdrenoMemory &memory=entry.memory;
    if(memory.sparse())return;   /* addresses, not memory */
    uint64_t *counter=memory.imported() || memory.scanout()?&import_bytes_:&other_bytes_;
    const uint64_t bytes=memory.bytes(),now=__atomic_load_n(counter,__ATOMIC_RELAXED);
    __atomic_store_n(counter,add?now+bytes:now>=bytes?now-bytes:0,__ATOMIC_RELAXED);
#ifdef ADRENO830_MACOS
    if(counter==&import_bytes_) {
        const uint64_t count=__atomic_load_n(&imports_,__ATOMIC_RELAXED);
        __atomic_store_n(&imports_,add?count+1:count?count-1:0,__ATOMIC_RELAXED);
        if(add && count+1>__atomic_load_n(&peak_imports_,__ATOMIC_RELAXED))
            __atomic_store_n(&peak_imports_,count+1,__ATOMIC_RELAXED);
        if(add && now+bytes>__atomic_load_n(&peak_import_bytes_,__ATOMIC_RELAXED))
            __atomic_store_n(&peak_import_bytes_,now+bytes,__ATOMIC_RELAXED);
    }
    const unsigned cls=NativeAdrenoSizeClass(bytes,counter==&import_bytes_);
    const uint64_t count=__atomic_load_n(&size_count_[cls],__ATOMIC_RELAXED),held=__atomic_load_n(&size_bytes_[cls],__ATOMIC_RELAXED);
    __atomic_store_n(&size_count_[cls],add?count+1:count?count-1:0,__ATOMIC_RELAXED);
    __atomic_store_n(&size_bytes_[cls],add?held+bytes:held>=bytes?held-bytes:0,__ATOMIC_RELAXED);
#endif
}
#ifdef ADRENO830_MACOS
/* UniXNU-piano: the live mappings' figures (mapBo adds, freeBo's unmap takes away). */
void NativeAdrenoUserClient::noteMapped(const Entry &entry,bool add)
{
    const uint64_t spans=entry.memory.spanCount(),bytes=entry.memory.bytes();
    auto step=[add](uint64_t *counter,uint64_t by) {
        const uint64_t now=__atomic_load_n(counter,__ATOMIC_RELAXED);
        __atomic_store_n(counter,add?now+by:now>=by?now-by:0,__ATOMIC_RELAXED);
    };
    step(&mapped_objects_,1);step(&mapped_spans_,spans);step(&mapped_bytes_,bytes);
    const uint64_t mapped=__atomic_load_n(&mapped_bytes_,__ATOMIC_RELAXED);
    if(add && mapped>__atomic_load_n(&peak_mapped_bytes_,__ATOMIC_RELAXED))
        __atomic_store_n(&peak_mapped_bytes_,mapped,__ATOMIC_RELAXED);
}
NativeAdrenoResidencyUsage NativeAdrenoUserClient::residencyUsage() const
{
    return {__atomic_load_n(&mapped_bytes_,__ATOMIC_RELAXED),__atomic_load_n(&peak_mapped_bytes_,__ATOMIC_RELAXED),
        __atomic_load_n(&import_bytes_,__ATOMIC_RELAXED),__atomic_load_n(&peak_import_bytes_,__ATOMIC_RELAXED),
        __atomic_load_n(&imports_,__ATOMIC_RELAXED),__atomic_load_n(&peak_imports_,__ATOMIC_RELAXED)};
}
void NativeAdrenoUserClient::mapUsage(NativeAdrenoMapUsage *out) const
{
    if(!out)return;
    out->objects=__atomic_load_n(&mapped_objects_,__ATOMIC_RELAXED);
    out->spans=__atomic_load_n(&mapped_spans_,__ATOMIC_RELAXED);
    out->bytes=__atomic_load_n(&mapped_bytes_,__ATOMIC_RELAXED);
    out->window_start=window_start_;out->window_bytes=window_bytes_;out->window_peak=window_peak_;
}
void NativeAdrenoUserClient::sizeUsage(NativeAdrenoSizeUsage *out) const
{
    if(!out)return;
    for(unsigned i=0;i<NativeAdrenoSizeClasses;++i) {
        out->count[i]=__atomic_load_n(&size_count_[i],__ATOMIC_RELAXED);
        out->bytes[i]=__atomic_load_n(&size_bytes_[i],__ATOMIC_RELAXED);
    }
}
#endif
void NativeAdrenoUserClient::usage(uint64_t *pool,uint64_t *other,uint64_t *imported) const
{
    if(pool)*pool=__atomic_load_n(&pool_bytes_,__ATOMIC_RELAXED);
    if(other)*other=__atomic_load_n(&other_bytes_,__ATOMIC_RELAXED);
    if(imported)*imported=__atomic_load_n(&import_bytes_,__ATOMIC_RELAXED);
}
/* Back to the free state, at the tail of the FIFO. */
void NativeAdrenoUserClient::clear(Entry &entry)
{
    if(entry.surface) {surface_ops_->detach(entry.surface);entry.surface=nullptr;}
    if(entry.used && live_)--live_;
    index_.erase(entry.handle);
    entry.handle=0;entry.mapped=0;entry.iova=0;entry.used=false;
    entry.mapped_state=false;entry.unreleasable=false;entry.orphan=false;entry.imported=false;entry.scanout=false;entry.metadata_bytes=0;
    entry.token=0;entry.mapping_leases=0;entry.freed_at=allocations_;entry.retire_fence=0;
    entry.next_free=0;
    if(free_newest_)entries_[free_newest_-1].next_free=entry.index+1;else free_oldest_=entry.index+1;
    free_newest_=entry.index+1;
}
/* A slot whose allocation or import failed (never published): released, or kept out of circulation for good when even that fails.
 * Released, it goes back where free() took it: no handle, token or generation of it was ever seen, so it needs no quarantine, and the
 * next call takes it again. W-091 review P1: it went to the tail of the freed slots, still quarantined at the next call because only
 * a publish counts as an allocation, so every failed BoImport took a fresh slot, up to the whole 5 MiB table of a connection. */
void NativeAdrenoUserClient::releaseEntry(Entry &entry)
{
    const bool fresh=entry.fresh;
    entry.fresh=false;
    if(entry.memory.release()!=kIOReturnSuccess) {
        entry.used=true;entry.unreleasable=true;entry.handle=0;++live_;
        return;
    }
    giveEntry(entry);
    if(entry.surface) {surface_ops_->detach(entry.surface);entry.surface=nullptr;}
    entry.used=false;
    if(fresh && entry.index+1==fresh_) {--fresh_;return;}   /* the newest of the slots never used: it is one of them again */
    /* From the freed slots (free() took their oldest): first again, with the time it was freed. */
    entry.next_free=free_oldest_;free_oldest_=entry.index+1;
    if(!free_newest_)free_newest_=free_oldest_;
}
size_t NativeAdrenoUserClient::liveObjects() const
{
    return live_;
}
bool NativeAdrenoUserClient::mapped(uint64_t handle)
{
    Entry *entry=find(handle);return entry && entry->mapped_state;
}
NativeAdrenoMemory *NativeAdrenoUserClient::memoryOf(uint64_t handle)
{
    Entry *entry=find(handle);return entry && !entry->unreleasable?&entry->memory:nullptr;
}
IOReturn NativeAdrenoUserClient::open(uint32_t abi_version,NativeAdrenoVm *vm,
    NativeAdrenoSubmit *submit,uint32_t input_bits,uint32_t output_bits,size_t objects)
{
    if(open_ || vm_ || submit_)return kIOReturnBusy;
    if(abi_version!=NativeAdrenoAbiVersion)return kIOReturnUnsupported;
    if(!vm || !submit || input_bits<31 || input_bits>48 ||
        output_bits<32 || output_bits>48 || vm->poisoned() || submit->poisoned() ||
        objects<NativeAdrenoClientMinObjects || objects>NativeAdrenoClientMaxObjects ||
        (objects&(objects-1)))return kIOReturnBadArgument;
    /* UniXNU-piano (2026-11-23, GPU-PAGED P1c, private P1-GATE.md section 8): the connection's tables from kmem's shared data range
     * (NativeAdrenoNewMeta), as the GPU's other metadata since gpu/daily3c: on RAM boots the private range also carries the volatile
     * Data disk, and gpu-p1b's holders' opens failed with NoMemory once its chunks had taken the range (NativeRamBlock: 65 chunk
     * failures before the first refused open). */
    if(!entries_.prepare(uint32_t(objects)))return entries_.overBudget()?kIOReturnNoResources:kIOReturnNoMemory;
    entry_count_=objects;free_oldest_=free_newest_=0;fresh_=live_=0;allocations_=early_reuses_=0;
    __atomic_store_n(&pool_bytes_,uint64_t(0),__ATOMIC_RELAXED);__atomic_store_n(&other_bytes_,uint64_t(0),__ATOMIC_RELAXED);
    __atomic_store_n(&import_bytes_,uint64_t(0),__ATOMIC_RELAXED);
#ifdef ADRENO830_MACOS
    mapped_bytes_=mapped_objects_=mapped_spans_=0;
    peak_mapped_bytes_=peak_import_bytes_=imports_=peak_imports_=0;
    for(unsigned i=0;i<NativeAdrenoSizeClasses;++i)
        {__atomic_store_n(&size_count_[i],uint64_t(0),__ATOMIC_RELAXED);__atomic_store_n(&size_bytes_[i],uint64_t(0),__ATOMIC_RELAXED);}
#endif
    vm_=vm;submit_=submit;input_bits_=input_bits;output_bits_=output_bits;
    next_handle_=1;open_=true;retry_fence_=0;scanout_={};setSource(NativeAdrenoRingSourceExternal);
    queues_[0]=1;
    /* Each client is a new GPU context for the CP (the ring's context entry when the submitting client changes). */
    static uint32_t contexts;
    do context_=__atomic_add_fetch(&contexts,1,__ATOMIC_RELAXED); while(!context_);
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoUserClient::setScope(uint32_t queue_base,uint64_t window_start,uint64_t window_bytes)
{
    if(!open_)return kIOReturnNotReady;
    if(queue_base%NativeAdrenoAbiMaxQueues || queue_base/NativeAdrenoAbiMaxQueues>=NativeAdrenoSubmitRangeLimit ||
        (window_start&4095) || (window_bytes&4095) ||
        (window_bytes && (window_start+window_bytes<window_start || window_start+window_bytes>(UINT64_C(1)<<input_bits_))))
        return kIOReturnBadArgument;
    /* A client that owns no range yet has none to drain: its queue_base_ is the default 0, the render server's range, and the render server
     * nearly always has a job in flight, so every other process was refused here with kIOReturnBusy (int-200: WidgetRenderer_Default). */
    if(liveObjects() || ownRangeOutstanding() || submit_->rangeOutstanding(queue_base,NativeAdrenoAbiMaxQueues))return kIOReturnBusy;
    queue_base_=queue_base;scoped_=true;window_start_=window_start;window_bytes_=window_bytes;window_peak_=0;
    return kIOReturnSuccess;
}
bool NativeAdrenoUserClient::ownRangeOutstanding() const
{
    return used_ && submit_->rangeOutstanding(queue_base_,NativeAdrenoAbiMaxQueues,context_);
}
IOReturn NativeAdrenoUserClient::close()
{
    if(!open_)return kIOReturnNotReady;
    if(liveObjects() || ownRangeOutstanding())return kIOReturnBusy;
    if(queues_[0]>>1)return kIOReturnBusy;
    for(size_t i=1;i<sizeof(queues_)/sizeof(*queues_);++i)if(queues_[i])return kIOReturnBusy;
    entries_.release();entry_count_=0;index_.release();
    free_oldest_=free_newest_=0;fresh_=0;
    retiring_oldest_=retiring_newest_=0;accepted_=reclaimed_=0;orphans_=0;
    residency_failed_=false;suspended_maps_=resume_maps_=0;   /* every object left through freeBo, which balanced them */
    queue_base_=0;scoped_=used_=false;window_start_=window_bytes_=window_peak_=0;scanout_={};retry_fence_=0;
    setSource(NativeAdrenoRingSourceExternal);
    priority_={1,3};
    open_=false;queues_[0]=0;vm_=nullptr;submit_=nullptr;timestamp_={};status_=nullptr;info_=nullptr;desktop_tiles_=false;
    surface_ops_=nullptr;gpu_budget_=nullptr;budget_render_=false;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoUserClient::releaseAll(const NativeAdrenoRingClock *clock,uint32_t timeout_us)
{
    if(!open_)return kIOReturnNotReady;
    if(!clock)return kIOReturnBadArgument;
    IOReturn status=used_?submit_->waitRange(queue_base_,NativeAdrenoAbiMaxQueues,clock,timeout_us,context_):kIOReturnSuccess;
    if(status)return status;
    /* Every object that can go goes; the first refusal is the answer. Objects never handed out (unreleasable, handle 0) and objects
     * whose release failed before stay, so the connection stays an orphan, but it no longer keeps everything after them. */
    IOReturn first=kIOReturnSuccess;
    retiring_oldest_=retiring_newest_=0;   /* the accepted frees are among the objects below */
    /* Sparse objects first: they hold the others' pages. */
    for(size_t pass=0;pass<2;++pass)for(size_t index=0;index<fresh_;++index) {
        Entry &entry=entries_[index];
        if(!entry.used || entry.memory.sparse()==bool(pass))continue;
        if(entry.unreleasable || !entry.handle) {if(!first)first=kIOReturnBusy;continue;}
        entry.mapping_leases=0;
        status=releaseBo(entry);
        if(status && !first)first=status;
    }
    if(first)return first;
    for(uint64_t &queues:queues_)queues=0;
    queues_[0]=1;
    return close();
}
NativeAdrenoMemory *NativeAdrenoUserClient::memoryForToken(uint32_t token)
{
    if(!open_ || !token || token>fresh_)return nullptr;
    Entry &entry=entries_[token-1];
    return entry.used && !entry.unreleasable && entry.token==token && entry.mapping_leases?&entry.memory:nullptr;
}
uint32_t NativeAdrenoUserClient::mappingLeases(uint32_t token) const
{
    if(!open_ || !token || token>fresh_)return 0;
    const Entry &entry=entries_[token-1];
    return entry.used && entry.token==token?entry.mapping_leases:0;
}
uint32_t NativeAdrenoUserClient::tokenOf(uint64_t handle) const
{
    if(!open_)return 0;
    const Entry *entry=find(handle);
    return entry && !entry->unreleasable?entry->token:0;
}
IOReturn NativeAdrenoUserClient::query(NativeAdrenoAbiParams *params)
{
    if(!params)return kIOReturnBadArgument;
    *params={};
    if(!open_)return kIOReturnNotReady;
    params->abi_version=NativeAdrenoAbiVersion;
    params->input_bits=input_bits_;params->output_bits=output_bits_;
    params->flags=NativeAdrenoParamsHostImport|NativeAdrenoParamsBufferBegins|NativeAdrenoParamsBufferLeave;
    params->flags|=NativeAdrenoParamsSubmitManifestSeed|(uint32_t(capacity())<<NativeAdrenoParamsPinLimitShift);
    /* The connection's capability: BoSetPurgeable is accepted on this connection. It is not a per-BO answer - the ABI has no
     * query for one - and the truth per BO is NativeAdrenoMemory::purgeable(), false for a chunked BO whose pages the kernel
     * wires and cannot give back (review P1; Volatile and Empty are unsupported for it, KeepCurrent and NonVolatile succeed). */
    if(vm_->paged() && window_bytes_)params->flags|=NativeAdrenoParamsPurgeable;
    if(vm_->sparse())params->flags|=NativeAdrenoParamsSparse;
    params->max_bo_bytes=maxObjectBytes();   /* UniXNU-piano: the window's in macOS builds */
    return kIOReturnSuccess;
}
#ifdef ADRENO830_MACOS
/* A BoAlloc whose VM backing could not be allocated. */
IOReturn NativeAdrenoUserClient::refuseAllocMemory(uint64_t bytes,IOReturn status)
{
    return refuseAlloc(NativeAdrenoAllocWhyMemory,NativeAdrenoMethodBoAlloc,status,bytes,uint32_t(status));
}
#endif
IOReturn NativeAdrenoUserClient::allocBo(const NativeAdrenoAbiBoAlloc *request,
    NativeAdrenoAbiBoAllocReply *reply,const NativeAdrenoRingClock *clock)
{
    const IOReturn status=allocBoInner(request,reply,clock);
#ifdef ADRENO830_MACOS
    if(status && !alloc_refusal_.why)refuseAlloc(NativeAdrenoAllocWhyRequest,NativeAdrenoMethodBoAlloc,status,request?request->bytes:0);
#endif
    return status;
}
IOReturn NativeAdrenoUserClient::allocBoInner(const NativeAdrenoAbiBoAlloc *request,
    NativeAdrenoAbiBoAllocReply *reply,const NativeAdrenoRingClock *clock)
{
    if(!request || !reply)return kIOReturnBadArgument;reply->handle=0;
#ifdef ADRENO830_MACOS
    alloc_refusal_={};   /* UniXNU-piano: this call's refusal only */
#endif
    if(!open_)return ALLOC_REFUSE(NotOpen,BoAlloc,kIOReturnNotReady,0,0,0);
    const uint64_t limit=maxObjectBytes();
    const bool gpuPrivate=request->contiguous==NativeAdrenoBoAllocGpuPrivate;
    const bool contiguous=request->contiguous==1;
    const bool sparse=request->contiguous==NativeAdrenoBoAllocSparse;
    if(!request->bytes || (request->bytes&4095) || request->align_log2<12 || request->align_log2>24 ||
        (request->contiguous>1 && !gpuPrivate && !sparse))
        return ALLOC_REFUSE(Request,BoAlloc,kIOReturnBadArgument,request->bytes,request->align_log2,request->contiguous);
    if(request->bytes>limit)return ALLOC_REFUSE(Limit,BoAlloc,kIOReturnBadArgument,request->bytes,limit,window_bytes_);
    reclaimRetired();   /* what is due first: the retire pass skips a connection whose lock is taken */
    IOReturn none;
    Entry *entry=free(&none);
    if(!entry)return ALLOC_REFUSE(Objects,BoAlloc,none,live_,entry_count_,0);
    const uint64_t charge=sparse?NativeAdrenoMemory::sparseBytes(request->bytes):request->bytes;
    if(!chargeEntry(*entry,charge,true)) {releaseEntry(*entry);return refuseBudget(NativeAdrenoMethodBoAlloc,charge);}
    if(sparse) {
        uint64_t zeros=0;
        IOReturn made=vm_->sparsePage(&zeros);
        if(!made)made=entry->memory.allocateSparse(size_t(request->bytes),zeros);
        if(made) {releaseEntry(*entry);return ALLOC_REFUSE(Memory,BoAlloc,made,request->bytes,uint32_t(made),0);}
        publish(*entry);
        reply->handle=entry->handle;
        return kIOReturnSuccess;
    }
    const uint64_t p0b_began=NativeAdrenoP0bNow();
    unsigned p0b_path=NativeAdrenoPathMapped;
    IOReturn status=kIOReturnUnsupported;
    /* Named entries choose their cache mode at allocation, before BoMap or BoCpuMap.
     * Match the client CPU view and the S8 policy on both allocation paths. */
    const bool wc=native_adreno_wc_enabled && NativeAdrenoVm::coherence()<NativeAdrenoCoherenceCached;
    bool pageable=vm_->paged() || NativeAdrenoMemory::unmappedUser();
    /* The request's alignment is the client's word that its address can use a 64 KiB run (NativeAdrenoMemory.h). */
    if(!contiguous && NativeAdrenoMemory::chunkedUser() && request->bytes>=NativeAdrenoChunkBytes &&
        request->bytes<=NativeAdrenoChunkMaxBoBytes && request->align_log2>=NativeAdrenoChunkAlignLog2) {
        p0b_path=NativeAdrenoPathUser;
        /* A 64 KiB run the system could not give is the same failed search as below, so the same 5 s without asking follow it. */
        status=kIOReturnNoMemory;
        if(contiguousAllowed(NativeAdrenoChunkBytes,clock)) {
            __atomic_fetch_add(&native_adreno_meter_contig[0],1u,__ATOMIC_RELAXED);
            status=entry->memory.allocateChunked(size_t(request->bytes),output_bits_,size_t(request->bytes),wc,allocation_cancel_);
            if(entry->memory.chunkMissed())contiguousFailed(NativeAdrenoChunkBytes,clock);
        }
        /* A pressure stop must also avoid the legacy kernel-wired fallback. */
        if(status==kIOReturnNoResources)pageable=true;
        if(status)__atomic_fetch_add(&native_adreno_chunk_stats[3],1u,__ATOMIC_RELAXED);
    } else if(!pageable && !contiguous && contiguousAllowed(request->bytes,clock)) {
        __atomic_fetch_add(&native_adreno_meter_contig[0],1u,__ATOMIC_RELAXED);
        p0b_path=NativeAdrenoPathContiguous;
        status=entry->memory.allocate(size_t(request->bytes),output_bits_,true,size_t(request->bytes));
        if(status)contiguousFailed(request->bytes,clock);
    }
    __atomic_fetch_add(&native_adreno_meter_contig[2],1u,__ATOMIC_RELAXED);
    if(status && status!=kIOReturnAborted && !entry->memory.quarantined()) {
        if(contiguous && request->bytes>NativeAdrenoBlockBytes) {
            /* The explicit single-run ABI cannot be satisfied by a list of segments. */
            status=kIOReturnNoMemory;
        } else if(pageable && !contiguous) {
            p0b_path=NativeAdrenoPathUser;
            /* Memory policy A1: the BO is this connection's client's, and its named entries are charged to that task. */
            status=entry->memory.allocateUser(size_t(request->bytes),output_bits_,size_t(request->bytes),wc,
                allocation_cancel_,owner_task_);
        } else {
            p0b_path=NativeAdrenoPathMapped;
            status=entry->memory.allocate(size_t(request->bytes),output_bits_,contiguous,size_t(request->bytes));
        }
    }
#ifdef ADRENO830_MACOS
    const bool backed=!status;
#endif
    if(!status && wc)status=entry->memory.makeWriteCombined();
    if(!status && allocation_cancel_ && __atomic_load_n(allocation_cancel_,__ATOMIC_ACQUIRE))status=kIOReturnAborted;
    if(status) {
        NativeAdrenoP0bAdd(&native_adreno_p0b_alloc[p0b_path][2],1);
        NativeAdrenoP0bAdd(&native_adreno_p0b_alloc[p0b_path][3],request->bytes);
#ifdef ADRENO830_MACOS
        const NativeAdrenoMemoryFailure failure=entry->memory.lastFailure();
#endif
        releaseEntry(*entry);
#ifdef ADRENO830_MACOS
        if(backed)refuseAlloc(NativeAdrenoAllocWhyWriteCombine,NativeAdrenoMethodBoAlloc,status,request->bytes,uint32_t(status));
        else refuseAllocMemory(request->bytes,status);
        alloc_refusal_.failure=backed?NativeAdrenoMemoryFailure{"write-combine",status}:failure;
#endif
        return status;
    }
    publish(*entry);
    entry->mapped=0;entry->iova=0;entry->mapped_state=false;
    reply->handle=entry->handle;
    NativeAdrenoP0bAdd(&native_adreno_p0b_alloc[p0b_path][0],1);
    NativeAdrenoP0bAdd(&native_adreno_p0b_alloc[p0b_path][1],request->bytes);
    if(p0b_began)NativeAdrenoP0bTime(native_adreno_p0b_alloc_us[p0b_path],NativeAdrenoP0bNow()-p0b_began);
    return kIOReturnSuccess;
}
void NativeAdrenoUserClient::setScanout(const NativeAdrenoScanoutMapping *mapping)
{
    const bool valid=mapping && mapping->task && mapping->memory && mapping->bytes && !((mapping->start|mapping->bytes)&4095) &&
        mapping->start+mapping->bytes>mapping->start;
    scanout_=valid?*mapping:NativeAdrenoScanoutMapping{};
}
bool NativeAdrenoUserClient::isScanoutAddress(void *task,uint64_t address,uint64_t bytes,uint64_t *offset) const
{
    if(offset)*offset=0;
    if(!task || task!=scanout_.task || !scanout_.memory || !bytes)return false;
    if(address<scanout_.start || address-scanout_.start>scanout_.bytes || bytes>scanout_.bytes-(address-scanout_.start))return false;
    if(offset)*offset=address-scanout_.start;
    return true;
}
IOReturn NativeAdrenoUserClient::importBo(const NativeAdrenoAbiBoImport *request,void *task,
    NativeAdrenoAbiBoAllocReply *reply,IOMemoryDescriptor *whole)
{
    if(!request || !reply)return kIOReturnBadArgument;reply->handle=0;
#ifdef ADRENO830_MACOS
    alloc_refusal_={};   /* UniXNU-piano: this call's refusal only */
#endif
    if(!open_)return ALLOC_REFUSE(NotOpen,BoImport,kIOReturnNotReady,0,0,0);
    native_adreno_import_diag[0]=native_adreno_import_diag[0]+1;
    const uint64_t limit=maxObjectBytes();
    if(!task || (!request->address && !whole) || ((request->address|request->bytes)&4095) || !request->bytes || request->bytes>limit) {
        noteImport(kIOReturnBadArgument,1,request->bytes,request->address);
        if(task && request->address && !((request->address|request->bytes)&4095) && request->bytes)
            return ALLOC_REFUSE(Limit,BoImport,kIOReturnBadArgument,request->bytes,limit,window_bytes_);
        return ALLOC_REFUSE(Request,BoImport,kIOReturnBadArgument,request->bytes,request->address,0);
    }
    if(request->surface_id && (!surface_ops_ || request->surface_id>UINT32_MAX)) {
        noteImport(kIOReturnUnsupported,6,request->bytes,request->address);
        return ALLOC_REFUSE(Surface,BoImport,kIOReturnUnsupported,request->bytes,uint32_t(kIOReturnUnsupported),request->surface_id);
    }
    /* M9: the hand-off scanout lies outside the XNU memory window and has no managed pages to wire: its BO is the presenter's own
     * physical range (ARCHITECTURE 5.3.2). */
    uint64_t offset=0;
    const bool scanout=isScanoutAddress(task,request->address,request->bytes,&offset);
    reclaimRetired();   /* what is due first: the retire pass skips a connection whose lock is taken */
    IOReturn refused;
    Entry *entry=free(&refused);
    if(!entry) {
        noteImport(refused,2,request->bytes,request->address);
        return ALLOC_REFUSE(Objects,BoImport,refused,live_,entry_count_,0);
    }
    IOReturn status;
    if(request->surface_id && (status=surface_ops_->attach(uint32_t(request->surface_id),request->bytes,task,&entry->surface))) {
        releaseEntry(*entry);
        noteImport(status,6,request->bytes,request->address);
        return ALLOC_REFUSE(Surface,BoImport,status,request->bytes,uint32_t(status),request->surface_id);
    }
    if(!scanout && !chargeEntry(*entry,request->bytes,false)) {
        releaseEntry(*entry);
        noteImport(kIOReturnNoResources,7,request->bytes,request->address);
        return refuseBudget(NativeAdrenoMethodBoImport,request->bytes);
    }
#ifdef ADRENO830_MACOS
    NativeAdrenoMemoryFailure failure{};uint32_t import_stage=0;
#endif
    {
        NativeAdrenoSubmitGuard memory(submit_,NativeAdrenoSubmitLockMemory);
        status=whole?entry->memory.importDescriptor(whole,(size_t)request->bytes,output_bits_):
            scanout?entry->memory.importDevice(scanout_.memory,offset,(size_t)request->bytes):
            entry->memory.importTask(task,request->address,(size_t)request->bytes,output_bits_,(size_t)request->bytes);
#ifdef ADRENO830_MACOS
        /* The stage is shared by all connections: copy it before dropping the Memory lock, and before cleanup. */
        if(status) {failure=entry->memory.lastFailure();import_stage=scanout?5u:native_adreno_import_stage;}
#endif
        if(status)releaseEntry(*entry);
    }
    if(status) {
        noteImport(status,scanout?5:4,request->bytes,request->address);
#ifdef ADRENO830_MACOS
        refuseAlloc(NativeAdrenoAllocWhyImport,NativeAdrenoMethodBoImport,status,request->bytes,uint32_t(status),
                    import_stage,request->address);
        alloc_refusal_.failure=scanout?NativeAdrenoMemoryFailure{"scanout-import",status}:failure;
#endif
        return status;
    }
    publish(*entry);
    entry->mapped=0;entry->iova=0;entry->mapped_state=false;entry->imported=true;entry->scanout=scanout;
    reply->handle=entry->handle;
    native_adreno_import_live[0]=native_adreno_import_live[0]+1;
    {
        const unsigned slot=3+(gImportNext++%8)*4;
        native_adreno_import_live[slot]=request->address;native_adreno_import_live[slot+1]=(uint64_t)proc_selfpid()<<40|request->bytes;
        native_adreno_import_live[slot+2]=entry->handle;native_adreno_import_live[slot+3]=scanout?4:1;
    }
    return kIOReturnSuccess;
}
void NativeAdrenoUserClient::suspendMapping(Entry &entry)
{
    if(!entry.mapped)return;
#ifdef ADRENO830_MACOS
    noteMapped(entry,false);
#endif
    entry.mapped=0;
    ++suspended_maps_;
    ++resume_maps_;
}

IOReturn NativeAdrenoUserClient::parkEntries(Entry *only)
{
    if(!open_ || !vm_->paged() || !window_bytes_)return kIOReturnUnsupported;
    if(!deviceReady())return kIOReturnBusy;
    /* A refused park leaves the handle live, so every attempt needs an idle window.
     * A Submit in progress counts as work: its job may land before this pass ends. */
    if(submit_->retireCompleted() || ownRangeOutstanding() || __atomic_load_n(&submitting_,__ATOMIC_ACQUIRE))return kIOReturnBusy;

    struct Candidates {
        const decltype(entries_) &entries;Entry *only;size_t count;
        Entry &operator[](size_t i) const {return only?*only:entries[i];}
    };
    Candidates candidates{entries_,only,only?1:fresh_};
    const auto next=[](void *cookie,size_t &i) -> uint64_t {
        const auto &batch=*static_cast<const Candidates *>(cookie);
        while(i<batch.count) {
            Entry &entry=batch[i++];
            if(entry.used && !entry.mapping_leases && entry.memory.parkable() && entry.mapped)
                return entry.mapped;
        }
        return 0;
    };
    if(const IOReturn status=vm_->unmapForPark(&candidates,next))return status;
    IOReturn first=kIOReturnSuccess;
    for(size_t i=0;i<candidates.count;++i) {
        auto &entry=candidates[i];
        if(!entry.used || entry.mapping_leases || !entry.memory.parkable() || entry.memory.deviceReferences())
            continue;
        suspendMapping(entry);
        if(const IOReturn status=entry.memory.park()) {
            if(entry.mapped_state && !entry.mapped)residency_failed_=true;
            if(!first)first=status;
        }
        if(entry.memory.parked())giveEntry(entry);
    }
    return first;
}

bool NativeAdrenoUserClient::hasParkable() const
{
    if(!open_ || !vm_->paged() || !window_bytes_)return false;
    for(size_t i=0;i<fresh_;++i) {
        const Entry &entry=entries_[i];
        if(entry.used && !entry.mapping_leases && entry.memory.parkable())return true;
    }
    return false;
}

void NativeAdrenoUserClient::reclaim(bool discard_volatile)
{
    if(!open_)return;
    if(!discard_volatile) {
        (void)parkEntries(nullptr);
        return;
    }
    for(size_t i=0;i<fresh_;++i) {
        auto &entry=entries_[i];
        if(entry.used && entry.memory.volatileBacking()) {
            uint32_t previous=0;
            (void)entry.memory.setPurgeable(NativeAdrenoPurgeableEmpty,&previous);
        }
    }
}

IOReturn NativeAdrenoUserClient::resumeEntry(Entry &entry)
{
    if(entry.memory.volatileBacking() || entry.memory.quarantined())return kIOReturnNotReady;
    if(const IOReturn status=resumeMemory(entry))return status;
    if(!entry.mapped_state || entry.mapped)return kIOReturnSuccess;
    const IOReturn status=vm_->mapClient(&entry.memory,entry.iova,entry.permissions,entry.writeback,entry.shareability,
        &entry.mapped);
    if(status)return status;
    --suspended_maps_;
    --resume_maps_;
#ifdef ADRENO830_MACOS
    noteMapped(entry,true);
#endif
    return kIOReturnSuccess;
}

/* Keep the loop in mapBo and submit so only resumeEntry adds a frame to the walk. */
inline __attribute__((always_inline)) IOReturn NativeAdrenoUserClient::resumeConnection()
{
    if(residency_failed_)return kIOReturnNotReady;
    if(!resume_maps_)return kIOReturnSuccess;
    if(!deviceReady())return kIOReturnNotReady;
    for(size_t i=0;i<fresh_ && resume_maps_;++i) {
        auto &entry=entries_[i];
        if(entry.used && entry.mapped_state && !entry.mapped && !entry.memory.volatileBacking()) {
            if(const IOReturn status=resumeEntry(entry))return status;
        }
    }
    return kIOReturnSuccess;
}

IOReturn NativeAdrenoUserClient::boSetPurgeable(const NativeAdrenoAbiBoSetPurgeable &request,
    NativeAdrenoAbiBoSetPurgeableReply &reply)
{
    if(request.reserved || request.state<NativeAdrenoPurgeableKeepCurrent ||
        request.state>NativeAdrenoPurgeableEmpty)return kIOReturnBadArgument;
    if(!open_)return kIOReturnNotReady;
    Entry *entry=find(request.handle);
    if(!entry || entry->unreleasable)return kIOReturnBadArgument;
    if(!entry->memory.unmapped() || !vm_->paged() || !window_bytes_)return kIOReturnUnsupported;
    const bool wasVolatile=entry->memory.volatileBacking();
    if(!wasVolatile && request.state>=NativeAdrenoPurgeableVolatile) {
        if(entry->mapping_leases || entry->memory.displayLease().held())return kIOReturnBusy;
        /* the per-BO truth (review P1): a chunked BO's pages are wired by the kernel and cannot be given back, so the volatile
         * and empty states are unsupported for it - answered before the park below, which would say kIOReturnBusy instead */
        if(!entry->memory.purgeable())return kIOReturnUnsupported;
        if(!entry->memory.parked()) {
            if(const IOReturn status=parkEntries(entry))return status;
        }
    }
    const IOReturn status=entry->memory.setPurgeable(request.state,&reply.previous_state);
    if(!status && entry->mapped_state && !entry->mapped && wasVolatile!=entry->memory.volatileBacking()) {
        if(wasVolatile)++resume_maps_;
        else --resume_maps_;
    }
    return status;
}

IOReturn NativeAdrenoUserClient::mapBo(const NativeAdrenoAbiBoMap *request,
    NativeAdrenoAbiBoMapReply *reply)
{
    if(!request || !reply)return kIOReturnBadArgument;reply->iova=0;
#ifdef ADRENO830_MACOS
    map_refusal_={};   /* UniXNU-piano: this call's refusal only */
#endif
    if(!open_)return MAP_REFUSE(NotOpen,kIOReturnNotReady,0,0,0,0);
    if(!(request->permissions&1) || (request->permissions&~3u) || request->writeback>1 ||
        (request->shareability!=2 && request->shareability!=3) || request->reserved ||
        (request->iova&4095))return MAP_REFUSE(Request,kIOReturnBadArgument,request->permissions,request->writeback,request->shareability,
                                                request->reserved?uint64_t(request->reserved):(request->iova&4095));
    Entry *entry=find(request->handle);
    if(!entry || entry->unreleasable)return MAP_REFUSE(Handle,kIOReturnBadArgument,request->handle,entry?1:0,0,0);
    if(entry->mapped_state)return MAP_REFUSE(Mapped,kIOReturnBusy,request->handle,entry->iova,0,0);
    const uint64_t end=request->iova+entry->memory.bytes();
    if(window_bytes_ && (request->iova<window_start_ || end<request->iova || end>window_start_+window_bytes_)) {
        __atomic_fetch_add(&native_adreno_window_overflow[0],1u,__ATOMIC_RELAXED);
        native_adreno_window_overflow[1]=uint32_t(entry->memory.bytes()>>10);
        native_adreno_window_overflow[2]=uint32_t(end>>20);
        return MAP_REFUSE(Window,kIOReturnBadArgument,request->iova,entry->memory.bytes(),window_start_,window_start_+window_bytes_);
    }
    /* The scanout is a GPU write target (the hand-off copy): it must be mapped writable; the VM maps it non-cacheable. */
    if(entry->scanout && !(request->permissions&2u))return MAP_REFUSE(Scanout,kIOReturnBadArgument,request->permissions,0,0,0);
    /* Memory the owner maps read-only could only be pinned for reading: the GPU gets the read half of what was asked. */
    const unsigned permissions=entry->memory.readOnly()?(request->permissions&~2u):request->permissions;
    /* The VM chooses the attributes of ARCHITECTURE 4.14.1 for this memory at the current coherence level (NativeAdrenoVm::attributes):
     * GPU-read-only imports write-back inner-shareable from level 1, GPU-written imports and cached own BOs from
     * level 2, the scanout and everything else non-cacheable. */
    uint64_t handle=0;
#ifdef ADRENO830_MACOS
    NativeAdrenoVmRefusal vm{};
#endif
    if(!deviceReady())return MAP_REFUSE(VmAccess,kIOReturnNotReady,request->handle,request->iova,0,0);
    if(const IOReturn status=resumeConnection())
        return MAP_REFUSE(ResumeConnection,status,request->handle,resume_maps_,residency_failed_,0);
    if(suspended_maps_) {
        for(size_t i=0;i<fresh_;++i) {
            const Entry &suspended=entries_[i];
            if(suspended.mapped_state && !suspended.mapped && request->iova<suspended.iova+suspended.memory.bytes() &&
                suspended.iova<end)return kIOReturnBusy;
        }
    }
    if(const IOReturn status=resumeEntry(*entry))
        return MAP_REFUSE(ResumeBacking,status,request->handle,entry->memory.parked(),
            entry->memory.volatileBacking(),entry->memory.quarantined());
    const IOReturn status=vm_->mapClient(&entry->memory,request->iova,permissions,request->writeback,request->shareability,&handle
#ifdef ADRENO830_MACOS
        ,&vm
#endif
        );
#ifdef ADRENO830_MACOS
    /* The VM copied this call's reason and usage before releasing its own lock. */
    if(status) {
        map_refusal_={NativeAdrenoMapWhyVm,request->iova,entry->memory.bytes(),entry->memory.spanCount(),0,vm,vm.memory==&entry->memory};
        return status;
    }
#else
    if(status)return status;
#endif
    entry->mapped=handle;entry->iova=request->iova;entry->mapped_state=true;
    entry->permissions=permissions;entry->writeback=request->writeback;entry->shareability=request->shareability;
    if(entry->imported)submit_->surfaceMappingChanged();
#ifdef ADRENO830_MACOS
    noteMapped(*entry,true);   /* UniXNU-piano */
#endif
    if(end>window_peak_)window_peak_=end;
    reply->iova=request->iova;
    return kIOReturnSuccess;
}
static void noteFreeRefused(bool imported,uint64_t handle,IOReturn status)
{
    if(!imported)return;
    native_adreno_import_live[1]=native_adreno_import_live[1]+1;native_adreno_import_live[2]=(uint32_t)status;noteImportState(handle,3);
}
IOReturn NativeAdrenoUserClient::freeBo(const NativeAdrenoAbiBoFree *request,NativeAdrenoAbiBoFreeReply *reply)
{
    if(!request)return kIOReturnBadArgument;
    if(reply)*reply={};
    if(!open_)return kIOReturnNotReady;
    Entry *entry=find(request->handle);
    if(!entry)return kIOReturnBadArgument;
    if(entry->unreleasable || entry->mapping_leases) {noteFreeRefused(entry->imported,entry->handle,kIOReturnBusy);return kIOReturnBusy;}
    const IOReturn status=releaseBo(*entry);
    if(status==kIOReturnBusy && !entry->mapped && entry->memory.deviceReferences()) {orphan(*entry);return kIOReturnSuccess;}
    if(status!=kIOReturnBusy || !entry->mapped)return status;
    if(!reply) {
        /* Busy leaves the handle live. The next attempt (even one asking
         * for acceptance) must include intervening indirect uses. */
        entry->retire_fence=0;
        return status;
    }
    /* Jobs in flight (or the display's last use, or a reset) hold the mapping: the kernel keeps object and address until they let
     * go. The client can name neither again. */
    index_.erase(entry->handle);
    entry->next_free=0;
    if(retiring_newest_)entries_[retiring_newest_-1].next_free=entry->index+1;else retiring_oldest_=entry->index+1;
    retiring_newest_=entry->index+1;
    reply->sequence=accepted_+1;
    __atomic_store_n(&accepted_,reply->sequence,__ATOMIC_RELAXED);
    return kIOReturnSuccess;
}
void NativeAdrenoUserClient::reclaimRetired()
{
    if(!open_ || !retiring_oldest_)return;
    uint64_t reclaimed=reclaimed_;
    while(retiring_oldest_) {
        Entry &entry=entries_[retiring_oldest_-1];
        const uint32_t next=entry.next_free;   /* a released slot joins the freed ones */
        if(const IOReturn status=releaseBo(entry)) {
            if(entry.mapped)break;
            /* Off the GPU, so its address is free, but the backing would not go: out of circulation, as a failed allocation is. */
            (void)status;
            entry.next_free=0;
            if(entry.memory.deviceReferences())orphan(entry);else entry.unreleasable=true;
        }
        retiring_oldest_=next;
        if(!next)retiring_newest_=0;
        ++reclaimed;
    }
    if(reclaimed==reclaimed_)return;
    __atomic_store_n(&reclaimed_,reclaimed,__ATOMIC_RELAXED);
    if(status_)status_->noteReclaimed(reclaimed);
}
/* Off the GPU and without a handle, but a sparse object still has pages of it. */
void NativeAdrenoUserClient::orphan(Entry &entry)
{
    index_.erase(entry.handle);
    entry.orphan=true;++orphans_;
}
/* Orphans are unmapped, non-sparse backings. Releasing one cannot drop another
 * backing's page reference, so a single pass suffices even after a bulk unbind. */
void NativeAdrenoUserClient::releaseOrphans()
{
    for(size_t i=0;orphans_ && i<fresh_;++i) {
        Entry &entry=entries_[i];
        if(!entry.used || !entry.orphan || entry.memory.deviceReferences())continue;
        entry.orphan=false;--orphans_;
        if(releaseBacking(entry))entry.unreleasable=true;
    }
}
IOReturn NativeAdrenoUserClient::bindBo(const NativeAdrenoAbiBoBind *request)
{
    if(!open_)return kIOReturnNotReady;
    if(request->reserved || !request->count || request->count>NativeAdrenoAbiMaxBindRanges)return kIOReturnBadArgument;
    Entry *const entry=find(request->handle);
    if(!entry || entry->unreleasable || !entry->memory.sparse() || !entry->mapped)return kIOReturnBadArgument;
    NativeAdrenoMemory *source=nullptr;
    if(request->memory) {
        Entry *const from=find(request->memory);
        if(!from || from->unreleasable || from->memory.sparse() || from->imported)return kIOReturnBadArgument;
        if(!deviceReady())return kIOReturnNotReady;
        if(const IOReturn status=resumeEntry(*from))return status;
        source=&from->memory;
    }
    if(__atomic_load_n(&submitting_,__ATOMIC_ACQUIRE))return kIOReturnBusy;
    const IOReturn status=submit_->changeSparse([&] {
        return vm_->bindPages(entry->mapped,source,request->ranges,request->count);
    });
    releaseOrphans();
    return status;
}
IOReturn NativeAdrenoUserClient::unmapBo(Entry &entry)
{
    if(!deviceReady())return kIOReturnBusy;
    const bool submitting=__atomic_load_n(&submitting_,__ATOMIC_ACQUIRE);
    if(entry.memory.sparse()) {
        /* A peer can use the address even after this handle is gone.
         * This includes deferred reclamation and connection teardown. */
        if(submitting)return kIOReturnBusy;
        return submit_->changeSparse([&] {return vm_->unmap(entry.mapped);});
    }
    if(window_bytes_) {
        /* Jobs list their IBs. An indirect reference may reach other
         * mappings in the window, just as it can when parking a BO. */
        bool outstanding=false;uint64_t newest=0;
        if(submit_->retireRangeSince(queue_base_,NativeAdrenoAbiMaxQueues,context_,entry.retire_fence,
            &outstanding,&newest))return kIOReturnBusy;
        /* A Submit in progress may still land a job begun before this
         * free. Only an accepted free can keep a cutoff across retries. */
        if(submitting && !entry.retire_fence)return kIOReturnBusy;
        if(outstanding) {
            if(!entry.retire_fence)entry.retire_fence=newest;
            return kIOReturnBusy;
        }
        entry.retire_fence=0;
    } else
        (void)submit_->retireCompleted();
    return vm_->unmap(entry.mapped);
}
/* The unmap and release of one object. */
IOReturn NativeAdrenoUserClient::releaseBo(Entry &object)
{
    Entry *const entry=&object;
    if(entry->mapped) {
        const IOReturn unmap=unmapBo(object);
        if(unmap) {noteFreeRefused(entry->imported,entry->handle,unmap);return unmap;}
#ifdef ADRENO830_MACOS
        noteMapped(*entry,false);   /* UniXNU-piano */
#endif
        entry->mapped_state=false;entry->mapped=0;entry->iova=0;
    }
    const IOReturn status=releaseBacking(object);
    if(!status)releaseOrphans();
    return status;
}
IOReturn NativeAdrenoUserClient::releaseBacking(Entry &object)
{
    Entry *const entry=&object;
    const bool suspended=entry->mapped_state && !entry->mapped;
    const bool wasVolatile=entry->memory.volatileBacking();
    IOReturn release;
    account(*entry,false);   /* while the backing object still describes itself */
    {
        /* Imports update their shared diagnostics under the Memory lock. */
        NativeAdrenoSubmitGuard memory(entry->imported?submit_:nullptr,NativeAdrenoSubmitLockMemory);
        release=entry->memory.release();
    }
    if(release) {account(*entry,true);noteFreeRefused(entry->imported,entry->handle,release);return release;}
    giveEntry(*entry);
    if(suspended) {
        --suspended_maps_;
        if(!wasVolatile)--resume_maps_;
    }
    if(entry->imported) {native_adreno_import_live[0]=native_adreno_import_live[0]-1;noteImportState(entry->handle,2);}
    clear(*entry);
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoUserClient::validateWaitFence(uint64_t fence) const
{
    if(!fence)return kIOReturnSuccess;
    if(!open_)return kIOReturnNotReady;
    return submit_->issued(fence)?kIOReturnSuccess:kIOReturnBadArgument;
}
IOReturn NativeAdrenoUserClient::submitJob(NativeAdrenoAbiSubmitReply *reply,const NativeAdrenoRingClock *clock,NativeAdrenoPinTable &pins)
{
    if(!open_)return kIOReturnNotReady;
    if(allocation_cancel_ && __atomic_load_n(allocation_cancel_,__ATOMIC_ACQUIRE))return kIOReturnAborted;
    const NativeAdrenoSubmitCommands &request=pins.commands_;
    const uint32_t flags=request.manifest_flags;
    const bool unknown=(flags&~NativeAdrenoManifestFlagKnownMask)!=0;
    /* The write set for the per-surface fence: the page of every Write access's BO base (the identity a display asks by) and of
     * its first page when that differs. A write that cannot be resolved, or does not fit, makes the manifest incomplete: that
     * submit is then recorded as unmanifested (any write anywhere). prepare() bounded access_count. */
    surface_count_=0;surface_write_count_=0;
    bool resolved=true;
    for(uint32_t i=0;i<request.access_count;++i) {
        const NativeAdrenoAbiSubmitAccess &access=request.accesses[i];
        const Entry *entry=find(access.handle);
        const uint64_t offset=uint64_t(access.offset_pages)<<12;
        const uint64_t bytes=uint64_t(access.pages_and_flags&NativeAdrenoAccessPageCountMask)<<12;
        if(!entry || !entry->mapped_state || !bytes || !(access.pages_and_flags&(NativeAdrenoAccessFlagRead|NativeAdrenoAccessFlagWrite)) ||
           offset>entry->memory.bytes() || bytes>entry->memory.bytes()-offset)
            return kIOReturnBadArgument;
        if(access.pages_and_flags&NativeAdrenoAccessFlagWrite) {
            /* Two planes may share one cache. Deduplicate within the job, under the connection lock: a newer
             * writer on another connection can already have raised the shared fence when we notify IOSurface. */
            if(entry->surface && (entry->permissions&2u) && !namesSurfaceWrite(entry->surface))
                surface_writes_[surface_write_count_++]=entry->surface;
            uint64_t base=0,first=0;
            if(!pageAddress(entry->memory,0,&base) || !pageAddress(entry->memory,offset,&first) ||
               surface_count_+2>NativeAdrenoSurfaceFenceMaxWrites)resolved=false;
            else {
                surface_pas_[surface_count_++]=base;
                if(first!=base)surface_pas_[surface_count_++]=first;
            }
        }
    }
    /* The write set is recorded with the fence at the ring commit. */
    surface_complete_=resolved && !unknown && (flags&NativeAdrenoManifestFlagHasManifest) && (flags&NativeAdrenoManifestFlagComplete);
    surface_manifest_=true;
    const IOReturn status=submit(&request,reply,clock,&pins,pins.transient_bytes_);
    surface_manifest_=false;surface_count_=0;
    return status;
}
/* The physical address of the page holding `offset` of the object, from the spans its allocation or import recorded. */
bool NativeAdrenoUserClient::pageAddress(const NativeAdrenoMemory &memory,uint64_t offset,uint64_t *physical)
{
    const NativeAdrenoPhysicalSpan *spans=memory.spans();
    size_t low=0,high=memory.spanCount();
    if(!spans || !high || offset>=memory.bytes())return false;
    while(low<high) {   /* the span with the greatest offset <= the page's */
        const size_t mid=low+(high-low)/2;
        if(spans[mid].offset<=offset)low=mid+1;else high=mid;
    }
    if(!low)return false;
    const NativeAdrenoPhysicalSpan &span=spans[low-1];
    if(offset-span.offset>=span.bytes)return false;
    *physical=(span.physical+(offset-span.offset))&~uint64_t(4095);
    return true;
}
IOReturn NativeAdrenoUserClient::submit(const NativeAdrenoSubmitCommands *request,NativeAdrenoAbiSubmitReply *reply,
    const NativeAdrenoRingClock *,NativeAdrenoPinTable *pins,uint64_t transient_bytes)
{
#ifdef ADRENO830_MACOS
    submit_refusal_={};submit_refusal_.index=UINT32_MAX;
#endif
    if(!request || !reply)return SUBMIT_REFUSE(Other,kIOReturnBadArgument,0);
#ifdef ADRENO830_MACOS
    submit_refusal_.count=request->buffer_count;
#endif
    reply->fence=0;retry_fence_=0;
    if(!open_)return SUBMIT_REFUSE(NotOpen,kIOReturnNotReady,0);
    if(!request->buffer_count || request->buffer_count>NativeAdrenoAbiMaxBuffers)
        return SUBMIT_REFUSE(Count,kIOReturnBadArgument,request->buffer_count);
    if(!queueOpen(request->queue))
        return SUBMIT_REFUSE(Queue,kIOReturnBadArgument,request->queue);
    /* No CPU wait for an earlier fence: the job waits in line for it (after_), as it does for the newest writer of each surface it uses.
     * WaitFence on the CPU separately checks exact recovery outcomes. */
    const IOReturn waitable=validateWaitFence(request->wait_fence);
    if(waitable)return SUBMIT_REFUSE(WaitFence,waitable,request->wait_fence);
    if(const IOReturn status=resumeConnection())return status;
    return submitResumed(request,reply,pins,transient_bytes);
}
/* Keep the submission's pin and refusal state off the paged SMMU stack while
 * resumeConnection rebuilds mappings. */
__attribute__((noinline)) IOReturn NativeAdrenoUserClient::submitResumed(const NativeAdrenoSubmitCommands *request,
    NativeAdrenoAbiSubmitReply *reply,NativeAdrenoPinTable *pins,uint64_t transient_bytes)
{
    NativeAdrenoSubmitBuffer *buffers=submit_buffers_;
    for(uint32_t i=0;i<request->buffer_count;++i) {
        const NativeAdrenoAbiSubmitBuffer &wire=request->buffers[i];
        const uint64_t ib_bytes=wire.bytes&~(uint64_t(NativeAdrenoSubmitBufferBegins)|NativeAdrenoSubmitBufferLeave);
        if(!ib_bytes)return SUBMIT_REFUSE_ENTRY(Bytes,kIOReturnBadArgument,i,wire,0,0,0);
        Entry *entry=find(wire.handle);
        if(!entry)return SUBMIT_REFUSE_ENTRY(Handle,kIOReturnBadArgument,i,wire,0,0,next_handle_);
        if(!entry->mapped)return SUBMIT_REFUSE_ENTRY(NotMapped,kIOReturnBadArgument,i,wire,0,entry->memory.bytes(),0);
        buffers[i]={entry->mapped,wire.iova,(size_t)ib_bytes,(wire.bytes&NativeAdrenoSubmitBufferBegins)!=0,
            (wire.bytes&NativeAdrenoSubmitBufferLeave)!=0};
    }
    NativeAdrenoSubmitHandles *unused=nullptr;
    NativeAdrenoSubmit::Pins resolved{nullptr,0,pins?pins->job_:unused,after_,0};
    const auto follow=[&](uint32_t fence) {
        if(!fence || !submit_->line().open(fence))return;
        for(uint32_t i=0;i<resolved.after_count;++i)if(after_[i]==fence)return;
        if(resolved.after_count<sizeof after_/sizeof *after_)after_[resolved.after_count++]=fence;
    };
    follow(uint32_t(request->wait_fence));
    Entry *surfaces=nullptr;
    /* The distinct bytes of every BO the job holds: the transient charge names temporary memory of these BOs only, so a charge above
     * it (one that counts a BO twice, or one the job does not pin) is refused. */
    uint64_t pinned_bytes=0;
    if(pins) {
        uint64_t *handles=pins->job_?pins->job_->data():submit_pin_handles_;
        for(size_t i=0;i<pins->count_;++i) {
            const uint64_t handle=pins->handles_[i];
            Entry *entry=find(handle);
#ifdef ADRENO830_MACOS
            const NativeAdrenoAbiSubmitBuffer wire{handle,0,0};
#endif
            if(!entry || !entry->mapped || entry->unreleasable)
                return SUBMIT_REFUSE_ENTRY(Handle,kIOReturnBadArgument,UINT32_MAX,wire,0,0,handle);
            handles[i]=entry->mapped;
            pinned_bytes+=entry->memory.bytes();   /* every pin is in the table once */
            if(entry->surface) {entry->next_surface=surfaces;surfaces=entry;follow(surface_ops_->writer(entry->surface));}
        }
        resolved.handles=handles;
        resolved.count=pins->count_;
    }
    if(transient_bytes>pinned_bytes)return SUBMIT_REFUSE_CHARGE(kIOReturnBadArgument,transient_bytes,pinned_bytes);
    uint32_t fence=0,retry=0;
    used_=true;
    const NativeAdrenoSurfaceWrites writes{__atomic_load_n(&native_adreno_surface_fence_table,__ATOMIC_ACQUIRE),surface_pas_,surface_count_,
        surface_manifest_ && surface_complete_};
#ifdef ADRENO830_MACOS
    NativeAdrenoSubmitRefusal refused{};refused.index=UINT32_MAX;
#endif
    const IOReturn status=submit_->submit(buffers,request->buffer_count,queue_base_+static_cast<uint32_t>(request->queue),&fence,&retry,
        context_,source_
#ifdef ADRENO830_MACOS
        ,&refused
#endif
        ,status_,&writes,pins?&resolved:nullptr,transient_bytes);
    if(status==NativeAdrenoSubmitRetry)retry_fence_=retry;
#ifdef ADRENO830_MACOS
    if(status) {
        /* The submit object's view: its entry carries the VM's mapping handle, the request's BO handle goes back in (b keeps the VM's). */
        const uint32_t index=refused.index;
        submit_refusal_=refused;submit_refusal_.count=request->buffer_count;
        if(!refused.why)submit_refusal_.why=NativeAdrenoSubmitWhyOther;
        submit_refusal_.status=status;
        if(index<request->buffer_count) {submit_refusal_.b=refused.handle;submit_refusal_.handle=request->buffers[index].handle;}
    }
#endif
    if(status)return status;
#ifdef ADRENO830_MACOS
    if(surfaces || (surface_manifest_ && surface_write_count_)) {
        uint64_t count=surface_manifest_?surface_write_count_:0;
        for(const Entry *entry=surfaces;entry;entry=entry->next_surface)++count;
        const uint64_t noted=NativeAdrenoSpanBegin();
        noteSurfaces(surfaces,fence);
        NativeAdrenoSpanEnd(NativeAdrenoSpanSurface,noted,count);
    }
#else
    noteSurfaces(surfaces,fence);
#endif
    reply->fence=fence;
    return kIOReturnSuccess;
}
/* The job is in the ring; its caller may tell another process so as soon as this Submit returned. The writes are the ones it named, and
 * without a complete manifest every other surface it may write. The connection's lock keeps the entries from the pin check until here. */
void NativeAdrenoUserClient::noteSurfaces(const Entry *pinned,uint32_t fence)
{
    const bool complete=surface_manifest_ && surface_complete_;
    /* What an incomplete manifest leaves is what the job may write: right for a locker, no evidence of a picture. */
    if(!complete && pinned)native_adreno_frame_ledger.unlisted(source_>>NativeAdrenoRingRowShift);
    const uint32_t reader=complete?reader_:0;
    using Use=NativeAdrenoSurfaceUse;
    if(surface_manifest_)for(uint32_t i=0;i<surface_write_count_;++i)
        surface_ops_->submitted(surface_writes_[i],fence,Use::Writes,complete?source_:0);
    for(;pinned;pinned=pinned->next_surface) {
        const bool uncertain=!complete && (pinned->permissions&2u) && !(surface_manifest_ && namesSurfaceWrite(pinned->surface));
        surface_ops_->submitted(pinned->surface,fence,uncertain?Use::MayWrite:Use::Reads,reader);
    }
}
IOReturn NativeAdrenoUserClient::attachTimestamp(const NativeAdrenoTimestamp &timestamp)
{
    if(!open_)return kIOReturnNotReady;
    if(!timestamp.read || timestamp_.read)return kIOReturnBadArgument;
    timestamp_=timestamp;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoUserClient::timestamp(NativeAdrenoAbiTimestamp *reply)
{
    if(!reply)return kIOReturnBadArgument;*reply={};
    if(!open_)return kIOReturnNotReady;
    if(!timestamp_.read)return kIOReturnUnsupported;
    return timestamp_.read(timestamp_.cookie,&reply->ticks);
}
IOReturn NativeAdrenoUserClient::attachDeviceInfo(const NativeAdrenoAbiDeviceInfo *info)
{
    if(!open_)return kIOReturnNotReady;
    if(!info || info_ || info->reserved || !info->chip_id || !info->va_size)return kIOReturnBadArgument;
    info_=info;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoUserClient::deviceInfo(NativeAdrenoAbiDeviceInfo *reply)
{
    if(!reply)return kIOReturnBadArgument;*reply={};
    if(!open_)return kIOReturnNotReady;
    if(!info_)return kIOReturnUnsupported;
    *reply=*info_;
    if(window_bytes_){reply->va_start=window_start_;reply->va_size=window_bytes_;}
    if(reader_)reply->flags|=NativeAdrenoDeviceRenderServer;
    if(desktop_tiles_)reply->flags|=NativeAdrenoDeviceDesktopTiles|NativeAdrenoDeviceScaledTiles;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoUserClient::attachStatus(const NativeAdrenoStatus *status)
{
    if(!open_)return kIOReturnNotReady;
    if(!status || status_)return kIOReturnBadArgument;
    status_=status;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoUserClient::status(NativeAdrenoAbiStatus *reply)
{
    if(!reply)return kIOReturnBadArgument;*reply={};
    if(!open_)return kIOReturnNotReady;
    if(!status_)return kIOReturnUnsupported;
    const NativeAdrenoStatusCounts counts=status_->counts();
    reply->faults=counts.faults;reply->suspends=counts.suspends;
    return kIOReturnSuccess;
}
size_t NativeAdrenoUserClient::inputSize(uint32_t method)
{
    switch(method) {
    case NativeAdrenoMethodQuery:
    case NativeAdrenoMethodGetTimestamp:
    case NativeAdrenoMethodGetStatus:
    case NativeAdrenoMethodGetDeviceInfo:
    case NativeAdrenoMethodGetTransientInfo:return 0;
    case NativeAdrenoMethodBoAlloc:return sizeof(NativeAdrenoAbiBoAlloc);
    case NativeAdrenoMethodBoMap:return sizeof(NativeAdrenoAbiBoMap);
    case NativeAdrenoMethodBoImport:return sizeof(NativeAdrenoAbiBoImport);
    case NativeAdrenoMethodSetPriority:return sizeof(NativeAdrenoAbiPriority);
    case NativeAdrenoMethodNote:return sizeof(NativeAdrenoAbiNote);
    case NativeAdrenoMethodBoFree:return sizeof(NativeAdrenoAbiBoFree);
    case NativeAdrenoMethodBoBind:return sizeof(NativeAdrenoAbiBoBind);
    case NativeAdrenoMethodBoSetPurgeable:return sizeof(NativeAdrenoAbiBoSetPurgeable);
    case NativeAdrenoMethodSubmitJob:return 0;   /* variable: NativeAdrenoPinTable::prepare read the record */
    case NativeAdrenoMethodGetSurfaceGen:return sizeof(NativeAdrenoAbiSurfaceGenQuery);
    case NativeAdrenoMethodSetMetadata:
    case NativeAdrenoMethodGetMetadata:return sizeof(NativeAdrenoAbiMetadata);
    case NativeAdrenoMethodCreateQueue:
    case NativeAdrenoMethodCloseQueue:return sizeof(NativeAdrenoAbiQueue);
    case NativeAdrenoMethodBoCpuMap:return sizeof(NativeAdrenoAbiBoCpuMap);
    case NativeAdrenoMethodBoCpuUnmap:return sizeof(NativeAdrenoAbiBoCpuUnmap);
    case NativeAdrenoMethodWaitFence:return sizeof(NativeAdrenoAbiWaitFence);
    default:return SIZE_MAX;
    }
}
size_t NativeAdrenoUserClient::outputSize(uint32_t method)
{
    switch(method) {
    case NativeAdrenoMethodQuery:return sizeof(NativeAdrenoAbiParams);
    case NativeAdrenoMethodBoAlloc:return sizeof(NativeAdrenoAbiBoAllocReply);
    case NativeAdrenoMethodBoMap:return sizeof(NativeAdrenoAbiBoMapReply);
    case NativeAdrenoMethodBoFree:
    case NativeAdrenoMethodBoBind:return 0;
    case NativeAdrenoMethodBoSetPurgeable:return sizeof(NativeAdrenoAbiBoSetPurgeableReply);
    case NativeAdrenoMethodNote:
    case NativeAdrenoMethodSetPriority:return 0;
    case NativeAdrenoMethodSubmitJob:return sizeof(NativeAdrenoAbiSubmitReply);
    case NativeAdrenoMethodGetTransientInfo:return sizeof(NativeAdrenoAbiTransientInfo);
    case NativeAdrenoMethodGetSurfaceGen:return sizeof(NativeAdrenoAbiSurfaceGenReply);
    case NativeAdrenoMethodWaitFence:return 0;
    case NativeAdrenoMethodGetTimestamp:return sizeof(NativeAdrenoAbiTimestamp);
    case NativeAdrenoMethodGetStatus:return sizeof(NativeAdrenoAbiStatus);
    case NativeAdrenoMethodGetDeviceInfo:return sizeof(NativeAdrenoAbiDeviceInfo);
    case NativeAdrenoMethodGetMetadata:return sizeof(NativeAdrenoAbiMetadata);
    case NativeAdrenoMethodSetMetadata:return 0;
    case NativeAdrenoMethodCreateQueue:return sizeof(NativeAdrenoAbiQueueReply);
    case NativeAdrenoMethodCloseQueue:return 0;
    case NativeAdrenoMethodBoCpuMap:return sizeof(NativeAdrenoAbiBoCpuMapReply);
    case NativeAdrenoMethodBoCpuUnmap:return 0;
    case NativeAdrenoMethodBoImport:return sizeof(NativeAdrenoAbiBoAllocReply);
    default:return SIZE_MAX;
    }
}
IOReturn NativeAdrenoUserClient::dispatch(uint32_t method,const void *input,
    size_t input_size,void *output,size_t output_size,const NativeAdrenoRingClock *clock,NativeAdrenoPinTable *pins)
{
#ifdef ADRENO830_MACOS
    if(method==NativeAdrenoMethodBoAlloc)alloc_refusal_={};
    if(method==NativeAdrenoMethodBoMap)map_refusal_={};
    if(isSubmit(method))submit_refusal_={};
#endif

    const size_t expected_in=inputSize(method),expected_out=outputSize(method);
    if(expected_in==SIZE_MAX || expected_out==SIZE_MAX)return kIOReturnUnsupported;
    IOReturn status=kIOReturnSuccess;
    /* SubmitJob's record is variable and was read once into the pin table (NativeAdrenoPinTable::prepare); its input is not read here. */
    const bool job=method==NativeAdrenoMethodSubmitJob;
    /* BoFree's reply is optional: a client that passes none gets kIOReturnBusy for an object in use, and asks again. */
    const bool accepts=method==NativeAdrenoMethodBoFree && output_size==sizeof(NativeAdrenoAbiBoFreeReply);
    if((!job && input_size!=expected_in) || (output_size!=expected_out && !accepts) || (accepts && !output))status=kIOReturnBadArgument;
    else if((expected_in && !input) || (expected_out && !output))status=kIOReturnBadArgument;
    else switch(method) {
    case NativeAdrenoMethodQuery: {
        NativeAdrenoAbiParams reply{};
        status=query(&reply);
        if(!status)memcpy(output,&reply,sizeof(reply));
        break;
    }
    case NativeAdrenoMethodBoAlloc: {
        NativeAdrenoAbiBoAlloc request{};
        memcpy(&request,input,sizeof(request));
        NativeAdrenoAbiBoAllocReply reply{};
        status=allocBo(&request,&reply,clock);
        if(!status)memcpy(output,&reply,sizeof(reply));
        break;
    }
    case NativeAdrenoMethodBoImport:
        status=kIOReturnUnsupported;   /* needs the calling task: the IOKit wrapper calls importBo itself */
        break;
    case NativeAdrenoMethodBoSetPurgeable: {
        NativeAdrenoAbiBoSetPurgeable request{};
        NativeAdrenoAbiBoSetPurgeableReply reply{};
        memcpy(&request,input,sizeof(request));
        status=boSetPurgeable(request,reply);
        if(!status)memcpy(output,&reply,sizeof(reply));
        break;
    }
    case NativeAdrenoMethodSetPriority: {
        NativeAdrenoAbiPriority request{};
        memcpy(&request,input,sizeof(request));
        if(!open_)status=kIOReturnNotReady;
        else if(request.foreground>5 || request.background>5 || request.foreground==3)status=kIOReturnBadArgument;
        else priority_=request;    /* Kept for the ABI: the rings' order goes by who submits and how much of the GPU it has had (A830Rings.h). */
        break;
    }
    case NativeAdrenoMethodNote: {
        NativeAdrenoAbiNote request{};
        memcpy(&request,input,sizeof(request));
        status=open_?recordNote(submit_,request):kIOReturnNotReady;
        break;
    }
    case NativeAdrenoMethodBoMap: {
        NativeAdrenoAbiBoMap request{};
        memcpy(&request,input,sizeof(request));
        NativeAdrenoAbiBoMapReply reply{};
        status=mapBo(&request,&reply);
        if(!status)memcpy(output,&reply,sizeof(reply));
        else {
            /* Why maps fail (int-135: 55 of 191, and the translator answers each as a device out-of-memory). */
            unsigned at=0;while(at<4 && native_adreno_map_fail[at][0] && native_adreno_map_fail[at][0]!=(uint32_t)status)++at;
            native_adreno_map_fail[at][0]=(uint32_t)status;native_adreno_map_fail[at][1]=native_adreno_map_fail[at][1]+1;
            native_adreno_map_fail[5][0]=(uint32_t)(request.iova>>12);native_adreno_map_fail[5][1]=(uint32_t)(request.handle);
        }
        break;
    }
    case NativeAdrenoMethodBoFree: {
        NativeAdrenoAbiBoFree request{};
        memcpy(&request,input,sizeof(request));
        NativeAdrenoAbiBoFreeReply reply{};
        status=freeBo(&request,accepts?&reply:nullptr);
        if(!status && accepts)memcpy(output,&reply,sizeof(reply));
        break;
    }
    case NativeAdrenoMethodBoBind:
        status=bindBo(static_cast<const NativeAdrenoAbiBoBind *>(input));   /* the caller's own copy, too large for this frame */
        break;
    case NativeAdrenoMethodSubmitJob: {
        if(!pins || !pins->ready_ || (pins->count_>NativeAdrenoSubmitMaxBuffers && !pins->job_)) {
            status=kIOReturnBadArgument;break;
        }
        NativeAdrenoAbiSubmitReply reply{};
        status=submitJob(&reply,clock,*pins);
        if(!status)memcpy(output,&reply,sizeof(reply));
        break;
    }
    case NativeAdrenoMethodGetTransientInfo: {
        if(!open_) {status=kIOReturnNotReady;break;}
        NativeAdrenoAbiTransientInfo reply{};
        submit_->transientInfo(queue_base_==0,reply);
        memcpy(output,&reply,sizeof(reply));
        break;
    }
    case NativeAdrenoMethodGetSurfaceGen: {
        if(!open_) {status=kIOReturnNotReady;break;}
        NativeAdrenoAbiSurfaceGenQuery request{};
        memcpy(&request,input,sizeof(request));
        const Entry *entry=find(request.handle);
        const NativeAdrenoAbiSurfaceGenReply reply{
            entry && entry->imported && entry->mapped_state && !entry->unreleasable?submit_->querySurfaceGen():0};
        memcpy(output,&reply,sizeof(reply));
        break;
    }
    case NativeAdrenoMethodWaitFence: {
        NativeAdrenoAbiWaitFence request{};
        memcpy(&request,input,sizeof(request));
        status=waitFence(&request,clock);
        break;
    }
    case NativeAdrenoMethodGetDeviceInfo: {
        NativeAdrenoAbiDeviceInfo reply{};
        status=deviceInfo(&reply);
        if(!status)memcpy(output,&reply,sizeof(reply));
        break;
    }
    case NativeAdrenoMethodGetTimestamp: {
        NativeAdrenoAbiTimestamp reply{};
        status=timestamp(&reply);
        if(!status)memcpy(output,&reply,sizeof(reply));
        break;
    }
    case NativeAdrenoMethodBoCpuMap: {
        NativeAdrenoAbiBoCpuMap request{};
        memcpy(&request,input,sizeof(request));
        NativeAdrenoAbiBoCpuMapReply reply{};
        status=cpuMap(&request,&reply);
        if(!status)memcpy(output,&reply,sizeof(reply));
        break;
    }
    case NativeAdrenoMethodBoCpuUnmap: {
        NativeAdrenoAbiBoCpuUnmap request{};
        memcpy(&request,input,sizeof(request));
        status=cpuUnmap(&request);
        break;
    }
    case NativeAdrenoMethodCreateQueue: {
        NativeAdrenoAbiQueueReply reply{};
        status=createQueue(&reply);
        if(!status)memcpy(output,&reply,sizeof(reply));
        break;
    }
    case NativeAdrenoMethodCloseQueue: {
        NativeAdrenoAbiQueue request{};
        memcpy(&request,input,sizeof(request));
        status=closeQueue(&request);
        break;
    }
    case NativeAdrenoMethodSetMetadata: {
        NativeAdrenoAbiMetadata request{};
        memcpy(&request,input,sizeof(request));
        status=setMetadata(&request);
        break;
    }
    case NativeAdrenoMethodGetMetadata: {
        NativeAdrenoAbiMetadata request{};
        memcpy(&request,input,sizeof(request));
        NativeAdrenoAbiMetadata reply{};
        status=getMetadata(&request,&reply);
        if(!status)memcpy(output,&reply,sizeof(reply));
        break;
    }
    case NativeAdrenoMethodGetStatus: {
        NativeAdrenoAbiStatus reply{};
        status=this->status(&reply);
        if(!status)memcpy(output,&reply,sizeof(reply));
        break;
    }
    default:return kIOReturnUnsupported;
    }
    if(method<=NativeAdrenoMethodSubmitJob) {
        native_adreno_method_stats[method][0]=native_adreno_method_stats[method][0]+1;
        if(status)native_adreno_method_stats[method][1]=native_adreno_method_stats[method][1]+1;
        native_adreno_method_stats[method][2]=(uint32_t)status;
    }
    return status;
}
IOReturn NativeAdrenoUserClient::cpuMap(const NativeAdrenoAbiBoCpuMap *request,
    NativeAdrenoAbiBoCpuMapReply *reply)
{
    if(!request || !reply)return kIOReturnBadArgument;*reply={};
    if(!open_)return kIOReturnNotReady;
    Entry *entry=find(request->handle);
    if(!entry || entry->unreleasable)return kIOReturnBadArgument;
    /* An imported BO (and the scanout) is the caller's own memory, already mapped where it came from. */
    if(entry->memory.imported() || entry->imported || entry->memory.sparse())return kIOReturnUnsupported;
    if(entry->mapping_leases==UINT32_MAX)return kIOReturnNoResources;
    if(entry->memory.volatileBacking() || entry->memory.quarantined())return kIOReturnNotReady;
    if(const IOReturn status=resumeMemory(*entry))return status;
    ++entry->mapping_leases;
    reply->token=entry->token;reply->bytes=entry->memory.bytes();
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoUserClient::cpuUnmap(const NativeAdrenoAbiBoCpuUnmap *request)
{
    if(!request)return kIOReturnBadArgument;
    if(!open_)return kIOReturnNotReady;
    if(request->reserved)return kIOReturnBadArgument;
    Entry *entry=find(request->handle);
    if(!entry || entry->unreleasable || !entry->token)return kIOReturnBadArgument;
    if(request->token!=entry->token)return kIOReturnBadArgument;
    if(!entry->mapping_leases)return kIOReturnBusy;
    --entry->mapping_leases;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoUserClient::createQueue(NativeAdrenoAbiQueueReply *reply)
{
    if(!reply)return kIOReturnBadArgument;
    if(!open_)return kIOReturnNotReady;
    (void)submit_->retireCompleted();   /* whether or not anybody waited for them */
    for(uint32_t id=1;id<NativeAdrenoAbiMaxQueues;++id) {
        /* A closed queue's jobs run on: its id is no other queue's until they are over, for a recovery discards by id what a queue put
         * behind its culprit. */
        if(queueOpen(id) || submit_->queueOutstanding(queue_base_+id))continue;
        queues_[id/64]|=UINT64_C(1)<<id%64;
        reply->queue=id;
        return kIOReturnSuccess;
    }
    return kIOReturnNoResources;
}
IOReturn NativeAdrenoUserClient::closeQueue(const NativeAdrenoAbiQueue *request)
{
    if(!request)return kIOReturnBadArgument;
    if(!open_)return kIOReturnNotReady;
    if(!request->queue || !queueOpen(request->queue))return kIOReturnBadArgument;
    /* As Linux msm_submitqueue_remove and the donor's CloseQueue: no wait and no Busy. The jobs in flight finish and keep their
     * fences; the id stays taken until then (createQueue). */
    queues_[request->queue/64]&=~(UINT64_C(1)<<request->queue%64);
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoUserClient::setMetadata(const NativeAdrenoAbiMetadata *request)
{
    if(!request)return kIOReturnBadArgument;
    if(!open_)return kIOReturnNotReady;
    if(request->reserved || request->bytes>NativeAdrenoAbiMetadataBytes)return kIOReturnBadArgument;
    Entry *entry=find(request->handle);
    if(!entry || entry->unreleasable)return kIOReturnBadArgument;
    if(request->bytes)memcpy(entry->metadata,request->text,request->bytes);
    entry->metadata_bytes=request->bytes;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoUserClient::getMetadata(const NativeAdrenoAbiMetadata *request,
    NativeAdrenoAbiMetadata *reply)
{
    if(!request || !reply)return kIOReturnBadArgument;
    /* Snapshot the request so an in/out alias is still well defined. */
    const uint64_t handle=request->handle;
    const uint32_t asked=request->bytes;
    const uint32_t reserved=request->reserved;
    *reply={};
    if(!open_)return kIOReturnNotReady;
    if(reserved || asked>NativeAdrenoAbiMetadataBytes)return kIOReturnBadArgument;
    Entry *entry=find(handle);
    if(!entry || entry->unreleasable)return kIOReturnBadArgument;
    if(asked<entry->metadata_bytes)return kIOReturnBadArgument;
    reply->handle=entry->handle;reply->bytes=entry->metadata_bytes;
    if(entry->metadata_bytes)memcpy(reply->text,entry->metadata,entry->metadata_bytes);
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoUserClient::waitFence(const NativeAdrenoAbiWaitFence *request,
    const NativeAdrenoRingClock *clock)
{
    if(!request || !clock)return kIOReturnBadArgument;
    if(!open_)return kIOReturnNotReady;
    if(!request->fence || request->fence>UINT32_MAX)return kIOReturnBadArgument;
    const uint32_t timeout_us=request->timeout_ns==0?0:
        (request->timeout_ns>UINT64_C(0xffffffff)*1000u?0xffffffffu:
        (uint32_t)(request->timeout_ns/1000));
    return submit_->wait((uint32_t)request->fence,clock,timeout_us,status_);
}
