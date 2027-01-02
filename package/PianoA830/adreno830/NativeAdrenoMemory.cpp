/* SPDX-License-Identifier: MIT */
#include "NativeAdrenoMemory.h"
#include "NativeAdrenoMeter.h"
/* Where a call that never returns is stuck: the free/unmap/release path stores a stage number here, the board page shows it.
 * Concurrent clients share this last-stage marker. It publishes no other state. */
extern "C" {volatile uint32_t native_adreno_trace_stage;}
/* pagani-gpu-kopt and the call meter's figures (NativeAdrenoKopt.h, NativeAdrenoMeter.h): here because every file that reads or writes
 * them links this one. */
extern "C" {
volatile uint32_t native_adreno_kopt=NativeAdrenoKoptAll;
volatile uint32_t native_adreno_meter_calls[Adreno830CallKinds],native_adreno_meter_waits[Adreno830WaitKinds];
volatile uint32_t native_adreno_meter_zero[2],native_adreno_meter_contig[3],native_adreno_meter_fence;
}
void NativeAdrenoMemory::setKopt(uint32_t bits) {native_adreno_kopt=bits;}
namespace {
NativeAdrenoPhysicalSpanMaintenance gPhysicalSpanMaintenance;
}
void NativeAdrenoMemory::setPhysicalSpanMaintenance(NativeAdrenoPhysicalSpanMaintenance maintain)
{
    __atomic_store_n(&gPhysicalSpanMaintenance,maintain,__ATOMIC_RELEASE);
}
bool NativeAdrenoMemory::physicalSpanMaintenanceEnabled()
{
    return __atomic_load_n(&gPhysicalSpanMaintenance,__ATOMIC_ACQUIRE)!=nullptr;
}
#include "NativeAdrenoPoolBypass.h"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <kern/task.h>
#include <string.h>
#ifdef ADRENO830_HOST_TEST
#include <stdio.h>
#include <condition_variable>
#include <mutex>
#include <thread>
#else
#include <libkern/libkern.h>   /* snprintf */
#include <IOKit/IOMultiMemoryDescriptor.h>
#include <IOKit/IOLocks.h>
#include <kern/thread.h>
#include <machine/machine_routines.h>
#include <mach/thread_policy.h>
#include <mach/vm_statistics.h>   /* VM_LEDGER_FLAG_FROM_KERNEL (memory policy A1) */
#endif
/* UniXNU-piano (2026-11-22, GPU-PAGED P0b): the pool bypass and its figures (NativeAdrenoPoolBypass.h). */
extern "C" {
uint64_t (*native_adreno_p0b_now_us)(void)=nullptr;
volatile uint64_t native_adreno_p0b_alloc[NativeAdrenoPaths][4];
volatile uint64_t native_adreno_p0b_alloc_us[NativeAdrenoPaths][NativeAdrenoP0bTimeWords];
volatile uint64_t native_adreno_p0b_wire_us[2][NativeAdrenoP0bTimeWords];
volatile uint64_t native_adreno_p0b_lookup[2][3];
volatile uint64_t native_adreno_p0b_map_us[NativeAdrenoP0bMapKinds][NativeAdrenoP0bTimeWords];
volatile uint64_t native_adreno_p0b_map_pages[NativeAdrenoP0bMapKinds];
NativeAdrenoImportPreflightStats native_adreno_import_preflight;
volatile uint64_t native_adreno_p0b_tlbi[4];
volatile uint64_t native_adreno_p0b_submit[3];
/* Memory policy A1 (NativeAdrenoMemory.h): the client BOs charged to their tasks and the refused setOwnership calls. */
volatile uint64_t native_adreno_ownership[4];
}

/* ---- UniXNU-piano (2026-11-23, GPU-PAGED P1b): the parallel wiring of a split user BO's parts --------------------------------------
 * One queue of batches (a BoAlloc's parts), worker threads started on first use (up to native_adreno_wire_workers), the calling thread
 * wiring parts of its own batch too and then waiting until every part answered. A batch lives on the caller's stack: it leaves the
 * queue (under the lock) before the caller returns, and a worker only touches it under the lock or between taking a part and
 * counting it done. */
extern "C" {volatile uint32_t native_adreno_wire_workers;volatile uint64_t native_adreno_wire_stats[6];
volatile uint32_t native_adreno_wire_priority=NativeAdrenoWirePriorityDefault;}
NativeAdrenoMemoryPressure native_adreno_pressure{};
/* perf lane B2b (NativeAdrenoMemory.h): the chunked backing's counts and the live bytes of its wiring, row 4 of
 * machdep.piano_gpu_pt. The live total is the bound on kernel-wired bytes memory policy A1 cannot charge to any task. */
extern "C" {volatile uint64_t native_adreno_chunk_stats[5];volatile uint64_t native_adreno_chunk_live;}
namespace {
struct WireBatch {
    IOBufferMemoryDescriptor **parts;
    IOReturn *results;
    const uint32_t *cancel;
    unsigned count,next,done;
    WireBatch *link;
};
WireBatch *wireHead;
unsigned wireThreads;
#ifdef ADRENO830_HOST_TEST
std::mutex wireMutex;
std::condition_variable &wireCv=*new std::condition_variable;   /* never destroyed: the detached workers wait on it past main() */
struct WireLocked {std::unique_lock<std::mutex> l{wireMutex};};
void wireWaitLocked(WireLocked &w) {wireCv.wait(w.l);}
void wireWakeLocked() {wireCv.notify_all();}
bool wireReady() {return true;}
#else
IOLock *wireLock;
struct WireLocked {WireLocked() {IOLockLock(wireLock);} ~WireLocked() {IOLockUnlock(wireLock);}};
void wireWaitLocked(WireLocked &) {IOLockSleep(wireLock,&wireHead,THREAD_UNINT);}
void wireWakeLocked() {IOLockWakeup(wireLock,&wireHead,false);}
bool wireReady()
{
    if(__atomic_load_n(&wireLock,__ATOMIC_ACQUIRE))return true;
    IOLock *lock=IOLockAlloc();
    if(!lock)return false;
    IOLock *none=nullptr;
    if(!__atomic_compare_exchange_n(&wireLock,&none,lock,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE))IOLockFree(lock);
    return true;
}
#endif
/* The first batch with a part nobody took (spent batches stay linked until their caller unlinks them). */
WireBatch *wireOpen()
{
    for(WireBatch *b=wireHead;b;b=b->link)if(b->next<b->count)return b;
    return nullptr;
}
void wireUnlink(WireBatch *batch)
{
    for(WireBatch **at=&wireHead;*at;at=&(*at)->link)if(*at==batch) {*at=batch->link;return;}
}
bool wireCancelled(const uint32_t *cancel)
{
    return cancel && __atomic_load_n(cancel,__ATOMIC_ACQUIRE);
}
/* A batch can stop taking parts, but still owns every prepare already running. */
void wireSkip(WireBatch &batch)
{
    while(batch.next<batch.count) {
        batch.results[batch.next++]=kIOReturnAborted;
        ++batch.done;
    }
    if(batch.done==batch.count)wireWakeLocked();
}
/* Under the lock: one part taken, wired without it, counted done under it again. */
void wireOne(WireLocked &w,WireBatch *b,bool worker)
{
    if(wireCancelled(b->cancel)) {wireSkip(*b);return;}
    const unsigned i=b->next++;
    IOBufferMemoryDescriptor *part=b->parts[i];
#ifdef ADRENO830_HOST_TEST
    w.l.unlock();
    const IOReturn r=part->prepare();
    w.l.lock();
#else
    (void)w;
    IOLockUnlock(wireLock);
    const IOReturn r=part->prepare();
    IOLockLock(wireLock);
#endif
    b->results[i]=r;
    if(worker)__atomic_fetch_add(&native_adreno_wire_stats[5],1u,__ATOMIC_RELAXED);
    ++b->done;
    if(r!=kIOReturnSuccess)wireSkip(*b);
    else if(b->done==b->count)wireWakeLocked();
}
/* The worker's own priority (P1d): THREAD_PRECEDENCE_POLICY's importance is relative to kernel_task's BASEPRI_KERNEL. */
uint32_t wireWanted()
{
    const uint32_t want=__atomic_load_n(&native_adreno_wire_priority,__ATOMIC_RELAXED);
    return !want || want>NativeAdrenoWirePriorityKernel?uint32_t(NativeAdrenoWirePriorityKernel):want;
}
uint32_t wireApplyPriority(uint32_t applied)
{
    const uint32_t want=wireWanted();
    if(want==applied)return applied;
#ifndef ADRENO830_HOST_TEST
    thread_precedence_policy_data_t policy={integer_t(want)-integer_t(NativeAdrenoWirePriorityKernel)};
    /* a refusal leaves the thread where it was; the wanted value is still recorded, so it is not retried part by part */
    (void)thread_policy_set(current_thread(),THREAD_PRECEDENCE_POLICY,reinterpret_cast<thread_policy_t>(&policy),
        THREAD_PRECEDENCE_POLICY_COUNT);
#endif
    return want;
}
void wireWorkerLoop()
{
    uint32_t applied=NativeAdrenoWirePriorityKernel;   /* kernel_thread_start's */
    applied=wireApplyPriority(applied);
    WireLocked w;
    for(;;) {
        WireBatch *b=wireOpen();
        if(!b) {wireWaitLocked(w);continue;}
        if(wireWanted()!=applied) {
            /* outside the lock: thread_policy_set may block */
#ifdef ADRENO830_HOST_TEST
            w.l.unlock();applied=wireApplyPriority(applied);w.l.lock();
#else
            IOLockUnlock(wireLock);applied=wireApplyPriority(applied);IOLockLock(wireLock);
#endif
            continue;
        }
        wireOne(w,b,true);
    }
}
#ifndef ADRENO830_HOST_TEST
void wireWorkerMain(void *,wait_result_t) {wireWorkerLoop();}
#endif
/* Up to `wanted` workers running (never fewer once started). */
void wireStart(unsigned wanted)
{
    if(wanted>NativeAdrenoWireMaxWorkers)wanted=NativeAdrenoWireMaxWorkers;
    for(;;) {
        unsigned have=__atomic_load_n(&wireThreads,__ATOMIC_ACQUIRE);
        if(have>=wanted)return;
        if(!__atomic_compare_exchange_n(&wireThreads,&have,have+1,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE))continue;
#ifdef ADRENO830_HOST_TEST
        std::thread(wireWorkerLoop).detach();
#else
        thread_t thread=nullptr;
        if(kernel_thread_start(wireWorkerMain,nullptr,&thread)!=KERN_SUCCESS) {__atomic_fetch_sub(&wireThreads,1u,__ATOMIC_ACQ_REL);return;}
        thread_deallocate(thread);
#endif
        __atomic_fetch_add(&native_adreno_wire_stats[4],1u,__ATOMIC_RELAXED);
    }
}
/* Report every part's result, including parts skipped after failure or close. */
void wireParts(IOBufferMemoryDescriptor **parts,IOReturn *results,unsigned count,unsigned workers,const uint32_t *cancel)
{
    if(!workers || !wireReady()) {
        bool stop=false;
        for(unsigned i=0;i<count;++i) {
            results[i]=stop || wireCancelled(cancel)?kIOReturnAborted:parts[i]->prepare();
            stop=results[i]!=kIOReturnSuccess;
        }
        return;
    }
    wireStart(workers);
    WireBatch b={parts,results,cancel,count,0,0,nullptr};
    WireLocked w;
    WireBatch **tail=&wireHead;while(*tail)tail=&(*tail)->link;
    *tail=&b;
    wireWakeLocked();
    while(b.next<b.count)wireOne(w,&b,false);
    while(b.done<b.count)wireWaitLocked(w);
    wireUnlink(&b);
}
}

static bool userUnmapped;
static uint64_t ownedMapped,ownedUnmapped,importBytes,mappedPeak,backingAllocs,backingFrees;
static uint64_t ownedParked,ownedVolatile,purgedBytes;
void NativeAdrenoMemory::setUnmappedUser(bool enabled) {userUnmapped=enabled;}
bool NativeAdrenoMemory::unmappedUser() {return userUnmapped;}
/* perf lane B2b: the chunked backing is asked for by the user client's policy (NativeAdrenoUserClient::allocBoInner); 0 keeps
 * every large user BO on the page list. */
static bool chunkedBacking=true;
void NativeAdrenoMemory::setChunkedUser(bool enabled) {chunkedBacking=enabled;}
bool NativeAdrenoMemory::chunkedUser() {return chunkedBacking;}
#ifndef ADRENO830_HOST_TEST
IOMemoryDescriptor *NativeAdrenoMemory::retainCpuView()
{
    if(!unmapped_ || !prepared_ || quarantined_)return nullptr;
    if(multi_) {multi_->retain();return multi_;}
    if(!descriptor_)return nullptr;
    descriptor_->retain();return descriptor_;
}
#endif
IOBufferMemoryDescriptor *NativeAdrenoMemory::retainVmCpuDescriptor()
{
    if(!unmapped_ || !prepared_ || quarantined_ || !descriptor_)return nullptr;
    descriptor_->retain();return descriptor_;
}
NativeAdrenoBackingTotals NativeAdrenoMemory::backingTotals()
{
    return {__atomic_load_n(&ownedMapped,__ATOMIC_RELAXED),__atomic_load_n(&ownedUnmapped,__ATOMIC_RELAXED),
        __atomic_load_n(&importBytes,__ATOMIC_RELAXED),__atomic_load_n(&mappedPeak,__ATOMIC_RELAXED),
        __atomic_load_n(&backingAllocs,__ATOMIC_RELAXED),__atomic_load_n(&backingFrees,__ATOMIC_RELAXED),
        __atomic_load_n(&ownedParked,__ATOMIC_RELAXED),__atomic_load_n(&ownedVolatile,__ATOMIC_RELAXED),
        __atomic_load_n(&purgedBytes,__ATOMIC_RELAXED)};
}
static void accountBacking(size_t bytes,bool unmapped)
{
    const uint64_t current=__atomic_add_fetch(unmapped?&ownedUnmapped:&ownedMapped,bytes,__ATOMIC_RELAXED);
    if(!unmapped) {
        uint64_t peak=__atomic_load_n(&mappedPeak,__ATOMIC_RELAXED);
        while(current>peak && !__atomic_compare_exchange_n(&mappedPeak,&peak,current,false,__ATOMIC_RELAXED,__ATOMIC_RELAXED)) {}
    }
    __atomic_fetch_add(&backingAllocs,1ull,__ATOMIC_RELAXED);
}
static bool outputWidth(unsigned bits)
{return bits==32 || bits==36 || bits==40 || bits==42 || bits==44 || bits==48;}
/* UniXNU-piano (2026-12-08, memory policy A1): charge one named entry of a client BO to the client's task, so its pages count in that
 * task's graphics ledger, footprint and jetsam. Called once per descriptor of the BO (each part of a split BO) after prepare() succeeded,
 * which is when the descriptor's memory reference exists (before it setOwnership answers kIOReturnUnsupported). What XNU accepts
 * (k27 xnu-12377, IOMemoryDescriptor.cpp setOwnership -> memoryReferenceSetOwnership -> vm_memory_entry.c mach_memory_entry_ownership):
 * an IOGeneralMemoryDescriptor with a memory reference, an IOMultiMemoryDescriptor or an IOSubMemoryDescriptor; each named entry must be
 * fully owned (is_fully_owned). mach_make_memory_entry_named_create makes an entry fully owned only when it is created MAP_MEM_PURGABLE
 * or with a ledger tag, and IOKit's pageable factory passes MAP_MEM_PURGABLE only for kIOMemoryPurgeable: this line's BO entries carry
 * it (allocateBacking, allocateParts), so the call charges. The kernel-wired physical-mask descriptors of allocate() are never offered
 * (their entries are copies of kernel map ranges, never fully owned, and a kernel object is not a task's). A refusal (an entry that is not
 * purgeable, setOwnership disabled) is counted and is all: the BO goes on as before and no task reference is kept.
 *
 * Park, volatile, purge: the entry keeps its owner. XNU's owner is the VM object's vo_owner (vm_object_ownership_change), set once and
 * independent of wiring, so complete() in park() and prepare() in resume() do not move it; vm_purgeable.c moves the object's
 * pages from the owner's nonvolatile ledger lines to its volatile lines on setPurgeable(Volatile) and back on NonVolatile
 * (vm_purgeable_accounting, owner = vo_owner), and a purged (Empty) object has no pages left, so its bytes leave the footprint
 * while the owner pointer stays. charged_bytes_ and native_adreno_ownership[0] follow the BO's life (charge .. release), not its
 * residency: they are the bytes the BO was charged for, not what is resident. The task reference is taken with the first charge of a BO
 * (task_reference) and goes back in release(). */
IOReturn NativeAdrenoMemory::chargeOwnership(IOBufferMemoryDescriptor *descriptor,void *client)
{
    if(!descriptor || !client)return kIOReturnBadArgument;
    const IOReturn status=descriptor->setOwnership(static_cast<task_t>(client),kIOMemoryLedgerTagGraphics,VM_LEDGER_FLAG_FROM_KERNEL);
    if(status!=kIOReturnSuccess) {
        __atomic_fetch_add(&native_adreno_ownership[2],1ull,__ATOMIC_RELAXED);
        __atomic_store_n(&native_adreno_ownership[3],uint64_t(uint32_t(status)),__ATOMIC_RELAXED);
        return status;
    }
    if(!owner_task_) {
        task_reference(static_cast<task_t>(client));   /* one reference per BO, however many parts it has */
        owner_task_=client;
    }
    const size_t bytes=descriptor->getLength();
    charged_bytes_+=bytes;
    __atomic_fetch_add(&native_adreno_ownership[0],bytes,__ATOMIC_RELAXED);
    __atomic_fetch_add(&native_adreno_ownership[1],1ull,__ATOMIC_RELAXED);
    return kIOReturnSuccess;
}
/* Where the last import stopped (10..19, 19 = done), and for a refused page the physical address and offset: the board log shows them. */
enum : IOReturn {kNativeAdrenoProtectionFailure=2};   /* KERN_PROTECTION_FAILURE, as prepare() reports a range that cannot be wired for writing */
extern "C" {volatile uint32_t native_adreno_import_stage;volatile uint64_t native_adreno_import_fail_pa,native_adreno_import_fail_offset;}
static uint32_t liveImports;
void NativeAdrenoMemory::usage(uint32_t *pool_mib,uint32_t *used_mib,uint32_t *imports)
{
    if(pool_mib)*pool_mib=0;
    if(used_mib)*used_mib=0;
    if(imports)*imports=__atomic_load_n(&liveImports,__ATOMIC_RELAXED);
}
/* UniXNU-piano (2026-11-22, GPU-PAGED P0b): machdep.piano_gpu_paged's rows and the tick's summary (NativeAdrenoPoolBypass.h). Read
 * without any lock: each figure is one atomic word, a row may mix a figure of this instant with one of the next. */
namespace {
uint64_t p0b(const volatile uint64_t *word) {return __atomic_load_n(word,__ATOMIC_RELAXED);}
unsigned long long u(uint64_t v) {return (unsigned long long)v;}
int p0bTimes(char *out,size_t size,const char *head,const volatile uint64_t *row)
{
    return snprintf(out,size,"%s n=%llu us=%llu max=%llu h=%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu",head,u(p0b(&row[0])),u(p0b(&row[1])),
        u(p0b(&row[2])),u(p0b(&row[3])),u(p0b(&row[4])),u(p0b(&row[5])),u(p0b(&row[6])),u(p0b(&row[7])),u(p0b(&row[8])),u(p0b(&row[9])),
        u(p0b(&row[10])));
}
/* Where the next text of a row goes and how much room it has (none once the row is full or failed). */
char *p0bAt(char *out,size_t size,int at,size_t *room)
{
    *room=at>0 && size_t(at)<size?size-size_t(at):0;
    return *room?out+at:nullptr;
}
int p0bMore(int at,int more) {return more>0?at+more:at;}
const char *const p0bPathNames[NativeAdrenoPaths]={"contig","user","mapped"};
const char *const p0bMapNames[NativeAdrenoP0bMapKinds]={"own","import"};
}
int NativeAdrenoBackingLine(unsigned row,char *out,size_t size)
{
    if(!out || !size)return 0;
    out[0]=0;
    int n=0;
    if(row==0) {
        const auto totals=NativeAdrenoMemory::backingTotals();
        /* memory policy A1: the live client BO bytes charged to their tasks, and the setOwnership calls refused (cumulative) */
        n=snprintf(out,size,"owned-parked=%llu owned-volatile=%llu purged=%llu owned-unmapped=%llu owned-mapped=%llu imports=%llu "
            "charged=%lluM ownership-fails=%llu",
            u(totals.parked),u(totals.volatile_bytes),u(totals.purged),u(totals.unmapped),u(totals.mapped),u(totals.imports),
            u(p0b(&native_adreno_ownership[0])>>20),u(p0b(&native_adreno_ownership[2])));
    } else if(row<=NativeAdrenoPaths) {
        const unsigned path=row-1;
        char head[96];
        snprintf(head,sizeof head,"alloc %s kib=%llu fails=%llu fail-kib=%llu",p0bPathNames[path],u(p0b(&native_adreno_p0b_alloc[path][1])>>10),
            u(p0b(&native_adreno_p0b_alloc[path][2])),u(p0b(&native_adreno_p0b_alloc[path][3])>>10));
        n=p0bTimes(out,size,head,native_adreno_p0b_alloc_us[path]);
        /* The BOs backed (a failed attempt has no time row): normally equal to the time row's count, which needs the clock. */
        size_t room;char *at=p0bAt(out,size,n,&room);
        if(at)n=p0bMore(n,snprintf(at,room," backed=%llu",u(p0b(&native_adreno_p0b_alloc[path][0]))));
    } else if(row<=NativeAdrenoPaths+2) {
        const unsigned kind=row-NativeAdrenoPaths-1;
        n=p0bTimes(out,size,kind?"wire kernel":"wire user",native_adreno_p0b_wire_us[kind]);
        size_t room;char *at=p0bAt(out,size,n,&room);
        if(at)n=p0bMore(n,snprintf(at,room," walk-us=%llu lookups=%llu spans=%llu",u(p0b(&native_adreno_p0b_lookup[kind][0])),
            u(p0b(&native_adreno_p0b_lookup[kind][1])),u(p0b(&native_adreno_p0b_lookup[kind][2]))));
    } else if(row<=NativeAdrenoPaths+2+NativeAdrenoP0bMapKinds) {
        const unsigned kind=row-NativeAdrenoPaths-3;
        char head[64];
        snprintf(head,sizeof head,"map %s pages=%llu",p0bMapNames[kind],u(p0b(&native_adreno_p0b_map_pages[kind])));
        n=p0bTimes(out,size,head,native_adreno_p0b_map_us[kind]);
    } else if(row==NativeAdrenoPaths+3+NativeAdrenoP0bMapKinds) {
        n=snprintf(out,size,"tlbi trim-asid=%llu unmap-asid=%llu unmap-val=%llu val-pages=%llu",u(p0b(&native_adreno_p0b_tlbi[0])),
            u(p0b(&native_adreno_p0b_tlbi[1])),u(p0b(&native_adreno_p0b_tlbi[2])),u(p0b(&native_adreno_p0b_tlbi[3])));
    } else if(row==NativeAdrenoPaths+4+NativeAdrenoP0bMapKinds) {
        n=snprintf(out,size,"submit n=%llu maintained=%llu spans=%llu",u(p0b(&native_adreno_p0b_submit[0])),
            u(p0b(&native_adreno_p0b_submit[1])),u(p0b(&native_adreno_p0b_submit[2])));
    } else if(row==NativeAdrenoPaths+5+NativeAdrenoP0bMapKinds && NativeAdrenoKoptOn(NativeAdrenoKoptImportPreflight)) {
        const auto &s=native_adreno_import_preflight;
        n=snprintf(out,size,"import preflight indexed=%llu fallback=%llu degraded=%llu",
            u(p0b(&s.indexed)),u(p0b(&s.fallback)),u(p0b(&s.degraded)));
    } else return 0;
    if(n<0)return 0;
    return size_t(n)<size?n:int(size-1);
}
int NativeAdrenoBackingSummary(char *out,size_t size)
{
    static uint64_t printed=~UINT64_C(0);
    if(!out || !size)return 0;
    out[0]=0;
    uint64_t signature=0;
    for(unsigned path=0;path<NativeAdrenoPaths;++path)signature=signature*1000003u+p0b(&native_adreno_p0b_alloc[path][0])+
        p0b(&native_adreno_p0b_alloc[path][2]);
    for(unsigned kind=0;kind<NativeAdrenoP0bMapKinds;++kind)signature=signature*1000003u+p0b(&native_adreno_p0b_map_us[kind][0]);
    if(signature==printed)return 0;
    printed=signature;
    const auto avg=[](const volatile uint64_t *row) {const uint64_t n=p0b(&row[0]);return u(n?p0b(&row[1])/n:0);};
    uint64_t fails=0;
    for(unsigned path=0;path<NativeAdrenoPaths;++path)fails+=p0b(&native_adreno_p0b_alloc[path][2]);
    const int n=snprintf(out,size,"gpu backing: user %llu/%lluM %lluus wire %lluus map %llu/%lluus tlbi %llu/%llu/%llu fails %llu",
        u(p0b(&native_adreno_p0b_alloc[NativeAdrenoPathUser][0])),u(p0b(&native_adreno_p0b_alloc[NativeAdrenoPathUser][1])>>20),
        avg(native_adreno_p0b_alloc_us[NativeAdrenoPathUser]),avg(native_adreno_p0b_wire_us[0]),
        avg(native_adreno_p0b_map_us[0]),avg(native_adreno_p0b_map_us[1]),
        u(p0b(&native_adreno_p0b_tlbi[0])),u(p0b(&native_adreno_p0b_tlbi[1])),u(p0b(&native_adreno_p0b_tlbi[2])),u(fails));
    if(n<0)return 0;
    return size_t(n)<size?n:int(size-1);
}
IOReturn NativeAdrenoMemory::allocate(size_t bytes,unsigned bits,bool contiguous,size_t budget)
{return allocateBacking(bytes,bits,contiguous,budget,false,false);}
IOReturn NativeAdrenoMemory::allocateBacking(size_t bytes,unsigned bits,bool contiguous,size_t budget,bool vm,bool wc,
    const uint32_t *cancel,void *client)
{
    failure_={"validate",kIOReturnBadArgument};
    if(descriptor_ || parts_ || spans_ || quarantined_)return kIOReturnBusy;
    if(!bytes || (bytes&4095) || !outputWidth(bits) || !budget || budget>NativeAdrenoMemoryMaxBytes)
        return kIOReturnBadArgument;
    if(bytes>budget)return kIOReturnNoResources;
    if(wireCancelled(cancel)) {failure_={"prepare",kIOReturnAborted};return kIOReturnAborted;}
    NativeAdrenoCpuState cpu{};
    IOReturn status=NativeAdrenoQueryCpu4K(&cpu);if(status!=kIOReturnSuccess) {failure_={"cpu-abi",status};return status;}
    uint64_t limit=UINT64_C(1)<<bits;
    IOOptionBits options=static_cast<IOOptionBits>(kIODirectionInOut)|static_cast<IOOptionBits>(kIOMemoryMapperNone);
#ifdef ADRENO830_MACOS
    /* UniXNU-piano (2026-11-12): a contiguous BO the kernel map would refuse after taking its pages is not asked for
     * (NativeAdrenoContiguousMaxBytes); as XNU's refusal it is no memory. */
    if(contiguous && bytes>NativeAdrenoContiguousMaxBytes) {failure_={"contiguous-limit",kIOReturnNoMemory};return kIOReturnNoMemory;}
#endif
    if(contiguous)options|=kIOMemoryPhysicallyContiguous;
    failure_={vm?"vm-descriptor-create":"mapped-descriptor-create",kIOReturnNoMemory};
    /* UniXNU-piano (GPU-PAGED P0b): the wiring (descriptor + prepare) and the physical walk, timed (NativeAdrenoPoolBypass.h). */
    const unsigned p0bKind=vm?0:1;
    uint64_t p0bClock=NativeAdrenoP0bNow();
    /* UniXNU-piano (GPU-PAGED P1b): a large user BO as parts wired at the same time (P1-GATE.md section 7). */
    if(vm && !contiguous && bytes>=NativeAdrenoWireSplitBytes) {
        const unsigned workers=__atomic_load_n(&native_adreno_wire_workers,__ATOMIC_RELAXED);
        if(workers) {
            size_t parts=bytes/NativeAdrenoWirePartMin;
            if(parts>size_t(workers)+1)parts=size_t(workers)+1;
            if(parts>NativeAdrenoWireMaxParts)parts=NativeAdrenoWireMaxParts;
            if(parts>=2)return allocateParts(bytes,limit,unsigned(parts),wc,cancel,client);
        } else __atomic_fetch_add(&native_adreno_wire_stats[2],1u,__ATOMIC_RELAXED);
    }
    if(vm) {
        /* XNU's pageable/null-task factory creates a zero-fill named memory entry. prepare() faults and wires
         * those zeroed pages and applies the entry's cache mode; no cacheable aperture stores after publication. */
        options|=kIOMemoryPageable|kIOMemoryPurgeable;
        if(wc)options|=kIOMapWriteCombineCache;
        descriptor_=IOBufferMemoryDescriptor::inTaskWithOptions(nullptr,options,bytes,4096);
    } else descriptor_=IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,options,bytes,(limit-1)&~UINT64_C(4095));
    if(!descriptor_)return kIOReturnNoMemory;
    status=descriptor_->prepare();
    if(status!=kIOReturnSuccess) {failure_={"prepare",status};descriptor_->release();descriptor_=nullptr;return status;}
    if(p0bClock) {
        const uint64_t now=NativeAdrenoP0bNow();
        NativeAdrenoP0bTime(native_adreno_p0b_wire_us[p0bKind],now-p0bClock);
        p0bClock=now;
    }
    unmapped_=vm;write_combined_=vm && wc;
    accountBacking(bytes,vm);accounted_=true;
    prepared_=true;bytes_=bytes;mapping_=descriptor_->getBytesNoCopy();
    if(wireCancelled(cancel)) {failure_={"prepare",kIOReturnAborted};(void)release();return kIOReturnAborted;}
    status=kIOReturnUnsupported;
    failure_.stage="layout";
    if((vm?mapping_!=nullptr:(!mapping_ || ((uintptr_t)mapping_&4095) || bytes>UINTPTR_MAX-(uintptr_t)mapping_)) ||
        descriptor_->getLength()!=bytes)goto failed;
    failure_.stage="span-metadata";
    span_capacity_=bytes/4096;
    spans_=NativeAdrenoNewMeta(NativeAdrenoPhysicalSpan,span_capacity_);
    if(!spans_) {status=kIOReturnNoMemory;goto failed;}
    failure_.stage="physical-spans";
    for(size_t offset=0;offset<bytes;offset+=4096) {
        IOByteCount length=0;
        addr64_t physical=descriptor_->getPhysicalSegment(offset,&length,kIOMemoryMapperNone);
        if(!physical || (physical&4095) || length<4096 || physical>=limit || 4096>limit-physical)
            {status=kIOReturnUnsupported;goto failed;}
        if(contiguous && offset && physical!=spans_[0].physical+offset)
            {status=kIOReturnUnsupported;goto failed;}
        if(span_count_ && physical==spans_[span_count_-1].physical+spans_[span_count_-1].bytes)
            spans_[span_count_-1].bytes+=4096;
        else spans_[span_count_++]={offset,physical,4096};
    }
    NativeAdrenoP0bAdd(&native_adreno_p0b_lookup[p0bKind][1],bytes/4096);
    NativeAdrenoP0bAdd(&native_adreno_p0b_lookup[p0bKind][2],span_count_);
    if(p0bClock)NativeAdrenoP0bAdd(&native_adreno_p0b_lookup[p0bKind][0],NativeAdrenoP0bNow()-p0bClock);
    failure_.stage="zero-cache";
    if(vm) {
        /* VM provided the zeros, then set WCOMB if requested. Complete zero-fill publication before the GPU sees pages.
         * Cached mode still needs the physical cache path because mapping_ is deliberately null. */
        status=wc?kIOReturnSuccess:maintainImported(0,bytes,NativeAdrenoClean);
#if defined(__aarch64__)
        __asm__ volatile("dsb sy" ::: "memory");
#else
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
    } else {
        bzero(mapping_,bytes);
        status=NativeAdrenoMaintainOwnedPages(mapping_,bytes,NativeAdrenoClean);
    }
    if(status!=kIOReturnSuccess)goto failed;
    /* memory policy A1: a client BO's named entry is charged to the client's task before the BO is published; a refusal is counted and
     * nothing else (chargeOwnership). Only the named-entry (vm) path: the physical-mask descriptor of a kernel object has no such entry. */
    if(client && vm)(void)chargeOwnership(descriptor_,client);
    failure_={};
    return kIOReturnSuccess;
failed:
    /* release() deliberately retains descriptor/metadata if complete fails.
     * Preserve the allocation's original failure instead of reporting cleanup
     * as success. No object has been exposed to a GPU or userspace yet. */
    failure_.status=status;
    (void)release();return status;
}
/* An import holds the pages through a memory entry of its own (kIOMemoryPersistent), which references the VM object: the owner may unmap
 * its range while the GPU still uses it (Core Animation frees an image's Shmem once its no-copy buffer is released, before the runtime frees
 * the import), and the object then lives on until the import completes instead of being torn down under a wired UPL (int-233..235: the render
 * thread stuck in vm_deallocate). A range no memory entry can be made of is imported as before; [0] counts the persistent imports, [1] those. */
extern "C" {volatile uint32_t native_adreno_import_persistent[2];}
static IOMemoryDescriptor *importRange(uint64_t address,size_t bytes,IODirection direction,void *task,bool &persistent)
{
    const IOOptionBits options=static_cast<IOOptionBits>(direction)|static_cast<IOOptionBits>(kIOMemoryMapperNone);
    IOMemoryDescriptor *range=IOMemoryDescriptor::withAddressRange(address,bytes,options|kIOMemoryPersistent,static_cast<task_t>(task));
    persistent=range!=nullptr;
    if(persistent) {native_adreno_import_persistent[0]=native_adreno_import_persistent[0]+1;return range;}
    range=IOMemoryDescriptor::withAddressRange(address,bytes,options,static_cast<task_t>(task));
    if(range)native_adreno_import_persistent[1]=native_adreno_import_persistent[1]+1;
    return range;
}
IOReturn NativeAdrenoMemory::importTask(void *task,uint64_t address,size_t bytes,unsigned bits,size_t budget)
{
    native_adreno_import_stage=10;
    failure_={"import-busy",kIOReturnBusy};
    if(descriptor_ || parts_ || imported_ || spans_ || quarantined_)return kIOReturnBusy;
    native_adreno_import_stage=11;
    failure_={"import-validate",kIOReturnBadArgument};
    if(!task || !address || (address&4095) || !bytes || (bytes&4095) || address>UINT64_MAX-bytes || !outputWidth(bits) ||
        !budget || budget>NativeAdrenoMemoryMaxBytes)return kIOReturnBadArgument;
    native_adreno_import_stage=12;
    if(bytes>budget) {failure_={"import-budget",kIOReturnNoResources};return kIOReturnNoResources;}
    NativeAdrenoCpuState cpu{};
    native_adreno_import_stage=13;
    IOReturn status=NativeAdrenoQueryCpu4K(&cpu);
    if(status!=kIOReturnSuccess) {failure_={"import-cpu-abi",status};return status;}
    const uint64_t limit=UINT64_C(1)<<bits;
    bool persistent=false;
    imported_=importRange(address,bytes,kIODirectionInOut,task,persistent);
    native_adreno_import_stage=14;
    failure_={"import-descriptor-create",kIOReturnNoMemory};
    if(!imported_)return kIOReturnNoMemory;
    native_adreno_import_stage=15;
    failure_.stage="import-prepare";
    status=imported_->prepare();
    if(status==kNativeAdrenoProtectionFailure) {
        /* Read-only memory of the owner (a mapped file, constant data): cannot be pinned for writing. Pin it for reading only; the GPU then maps it
         * read-only. Metal's no-copy buffers over such memory are only ever read by shaders. */
        imported_->release();imported_=nullptr;
        imported_=importRange(address,bytes,kIODirectionOut,task,persistent);
        if(!imported_) {failure_={"import-readonly-descriptor",kIOReturnNoMemory};return kIOReturnNoMemory;}
        failure_.stage="import-readonly-prepare";
        status=imported_->prepare();
        if(status==kIOReturnSuccess)read_only_=true;
    }
    if(status!=kIOReturnSuccess) {failure_.status=status;imported_->release();imported_=nullptr;return status;}
    persistent_import_=persistent;
    return importSpans(bytes,limit);
}
IOReturn NativeAdrenoMemory::importDescriptor(IOMemoryDescriptor *memory,size_t bytes,unsigned bits)
{
    native_adreno_import_stage=10;
    failure_={"import-busy",kIOReturnBusy};
    if(descriptor_ || parts_ || imported_ || spans_ || quarantined_)return kIOReturnBusy;
    native_adreno_import_stage=11;
    failure_={"import-validate",kIOReturnBadArgument};
    if(!memory || !bytes || (bytes&4095) || bytes>NativeAdrenoMemoryMaxBytes || memory->getLength()!=bytes || !outputWidth(bits))
        return kIOReturnBadArgument;
    native_adreno_import_stage=15;
    failure_.stage="import-prepare";
    IOReturn status=memory->prepare();
    if(status==kNativeAdrenoProtectionFailure) {   /* as in importTask() */
        failure_.stage="import-readonly-prepare";
        status=memory->prepare(kIODirectionOut);
        if(status==kIOReturnSuccess)read_only_=true;
    }
    if(status!=kIOReturnSuccess) {failure_.status=status;return status;}
    memory->retain();
    imported_=memory;own_import_=true;
    return importSpans(bytes,UINT64_C(1)<<bits);
}
/* The rest of an import: imported_ is prepared. */
IOReturn NativeAdrenoMemory::importSpans(size_t bytes,uint64_t limit)
{
    prepared_=true;bytes_=bytes;
    IOReturn status=kIOReturnUnsupported;
    native_adreno_import_stage=16;
    failure_.stage="import-layout";
    if(imported_->getLength()!=bytes)goto failed;
    native_adreno_import_stage=17;
    failure_.stage="import-span-metadata";
    span_capacity_=bytes/4096;
    spans_=NativeAdrenoNewMeta(NativeAdrenoPhysicalSpan,span_capacity_);
    if(!spans_) {status=kIOReturnNoMemory;goto failed;}
    failure_.stage="import-physical-spans";
    for(size_t offset=0;offset<bytes;offset+=4096) {
        IOByteCount length=0;
        addr64_t physical=imported_->getPhysicalSegment(offset,&length,kIOMemoryMapperNone);
        if(!physical || (physical&4095) || length<4096 || physical>=limit || 4096>limit-physical)
            {native_adreno_import_stage=18;native_adreno_import_fail_pa=physical;native_adreno_import_fail_offset=offset;
             status=kIOReturnUnsupported;goto failed;}
        if(span_count_ && physical==spans_[span_count_-1].physical+spans_[span_count_-1].bytes)
            spans_[span_count_-1].bytes+=4096;
        else spans_[span_count_++]={offset,physical,4096};
    }
    native_adreno_import_stage=19;
    __atomic_fetch_add(&liveImports,1u,__ATOMIC_RELAXED);__atomic_fetch_add(&importBytes,bytes,__ATOMIC_RELAXED);live_import_=true;
    failure_={};return kIOReturnSuccess;
failed:
    failure_.status=status;(void)release();return status;
}
IOReturn NativeAdrenoMemory::importDevice(IOMemoryDescriptor *scanout,uint64_t offset,size_t bytes)
{
    if(descriptor_ || parts_ || imported_ || spans_ || device_ || quarantined_)return kIOReturnBusy;
    if(!scanout || (offset&4095) || !bytes || (bytes&4095) || offset>UINT64_MAX-bytes || bytes>NativeAdrenoMemoryMaxBytes ||
        offset+bytes>(uint64_t)scanout->getLength())return kIOReturnBadArgument;
    span_capacity_=bytes/4096;
    spans_=NativeAdrenoNewMeta(NativeAdrenoPhysicalSpan,span_capacity_);
    if(!spans_) {span_capacity_=0;return kIOReturnNoMemory;}
    for(size_t at=0;at<bytes;at+=4096) {
        IOByteCount length=0;
        const addr64_t physical=scanout->getPhysicalSegment(offset+at,&length,kIOMemoryMapperNone);
        if(!physical || (physical&4095) || length<4096 || physical>UINT64_MAX-4096) {
            NativeAdrenoDeleteMeta(spans_,NativeAdrenoPhysicalSpan,span_capacity_);
            spans_=nullptr;span_count_=span_capacity_=0;
            return kIOReturnUnsupported;
        }
        if(span_count_ && physical==spans_[span_count_-1].physical+spans_[span_count_-1].bytes)spans_[span_count_-1].bytes+=4096;
        else spans_[span_count_++]={at,physical,4096};
    }
    /* Device memory: no wiring, no kernel mapping, no cache maintenance; the GPU writes it non-cacheable. */
    device_=true;prepared_=true;bytes_=bytes;mapping_=nullptr;read_only_=false;
    __atomic_fetch_add(&liveImports,1u,__ATOMIC_RELAXED);__atomic_fetch_add(&importBytes,bytes,__ATOMIC_RELAXED);live_import_=true;
    return kIOReturnSuccess;
}
pianodisplay::LeaseFailure NativeAdrenoMemory::displayBackingFailure(IOMemoryDescriptor *memory,bool pages) const
{
    using F=pianodisplay::LeaseFailure;
    if(!memory)return F::vmMemory;
    if(!live_import_)return F::importLive;
    if(!imported_)return F::importDescriptor;
    if(!prepared_)return F::importPrepared;
    if(quarantined_)return F::importQuarantined;
    if(memory->getLength()!=bytes_)return F::importLength;
    if(memory==imported_ || !pages)return F::none;

    // NAM's task-range import normally has a different descriptor. Compare
    // every wired page so that matching endpoints cannot certify an alias.
    for(size_t i=0;i<span_count_;++i) {
        const auto &span=spans_[i];
        for(size_t off=0;off<span.bytes;) {
            IOByteCount length=0;
            const auto pa=memory->getPhysicalSegment(span.offset+off,&length,kIOMemoryMapperNone);
            if(pa!=span.physical+off)return F::importPage;
            if(length<4096)return F::importSegmentShort;
            if(length&4095)return F::importSegmentAlign;
            const size_t left=span.bytes-off;
            off+=length<left?length:left;
        }
    }
    return span_count_ ? F::none : F::importSpans;
}

IOReturn NativeAdrenoMemory::makeWriteCombined()
{
    if(display_lease_.held())return kIOReturnBusy;
    /* A VM object owns its cache attribute, including its user mappings. It was chosen before prepare(). */
    if(unmapped_)return prepared_ && !quarantined_ && write_combined_?kIOReturnSuccess:kIOReturnNotReady;
    if(!descriptor_ || imported_ || !prepared_ || quarantined_ || device_references_ || write_combined_ || !mapping_ || !span_count_)
        return kIOReturnNotReady;
    IOReturn status=NativeAdrenoMaintainOwnedPages(mapping_,bytes_,NativeAdrenoCleanInvalidate);
    if(status)return status;
    status=NativeAdrenoSetPagesCacheMode(spans_,span_count_,true);
    if(status)return status;
    write_combined_=true;return kIOReturnSuccess;
}

IOReturn NativeAdrenoMemory::completeUser()
{
    const unsigned count=parts_?part_count_:1;
    for(unsigned i=0;i<count;++i) {
        auto *descriptor=parts_?parts_[i]:descriptor_;
        const IOReturn status=descriptor->complete();
        if(status) {
            quarantine();
            return status;
        }
    }
    prepared_=false;
    span_count_=0;
    return kIOReturnSuccess;
}

IOReturn NativeAdrenoMemory::walkUserSpans(uint64_t limit)
{
    if(imported_) {   /* Revalidate the retained VM object's pages before remapping, coalescing contiguous segments as in importTask. */
        if(imported_->getLength()!=bytes_)return kIOReturnUnsupported;
        for(size_t offset=0;offset<bytes_;offset+=4096) {
            IOByteCount length=0;
            const addr64_t physical=imported_->getPhysicalSegment(offset,&length,kIOMemoryMapperNone);
            if(!physical || (physical&4095) || length<4096 || physical>=limit || 4096>limit-physical)
                return kIOReturnUnsupported;
            if(span_count_ && physical==spans_[span_count_-1].physical+spans_[span_count_-1].bytes)
                spans_[span_count_-1].bytes+=4096;
            else spans_[span_count_++]={offset,physical,4096};
        }
        return kIOReturnSuccess;
    }
    size_t base=0;
    const unsigned count=parts_?part_count_:1;
    for(unsigned i=0;i<count;++i) {
        auto *descriptor=parts_?parts_[i]:descriptor_;
        const size_t size=descriptor->getLength();
        if(!size || (size&4095) || size>bytes_-base)return kIOReturnUnsupported;
        for(size_t offset=0;offset<size;offset+=4096) {
            IOByteCount length=0;
            const addr64_t physical=descriptor->getPhysicalSegment(offset,&length,kIOMemoryMapperNone);
            if(!physical || (physical&4095) || length<4096 || physical>=limit || 4096>limit-physical)
                return kIOReturnUnsupported;
            if(span_count_ && physical==spans_[span_count_-1].physical+spans_[span_count_-1].bytes)
                spans_[span_count_-1].bytes+=4096;
            else spans_[span_count_++]={base+offset,physical,4096};
        }
        base+=size;
    }
    return base==bytes_?kIOReturnSuccess:kIOReturnUnsupported;
}

IOReturn NativeAdrenoMemory::park()
{
    if(!parkable() || device_references_)return kIOReturnBusy;
    if(imported_) {   /* The task import's descriptor is not a kernel allocation: complete() returns its wired pages alone, and
                      * ownedParked stays untouched (release() subtracts that only under accounted_, which imports never set). */
        const IOReturn status=imported_->complete();
        if(status) {quarantine();return status;}
        prepared_=false;span_count_=0;
        return kIOReturnSuccess;
    }
    const IOReturn status=completeUser();
    if(status)return status;
    park_accounted_=true;
    __atomic_fetch_add(&ownedParked,bytes_,__ATOMIC_RELAXED);
    return kIOReturnSuccess;
}

IOReturn NativeAdrenoMemory::resume(unsigned bits,const uint32_t *cancel)
{
    if(quarantined_ || volatileBacking())return kIOReturnNotReady;
    if(!parked())return prepared_?kIOReturnSuccess:kIOReturnNotReady;
    if(!outputWidth(bits))return kIOReturnBadArgument;
    if(imported_) {
        const IOReturn status=imported_->prepare();
        if(status)return status;
        prepared_=true;
        const IOReturn walked=walkUserSpans(UINT64_C(1)<<bits);
        if(walked) {
            if(imported_->complete())quarantine();
            else prepared_=false;
            span_count_=0;
        }
        return walked;
    }
    IOBufferMemoryDescriptor **list=parts_?parts_:&descriptor_;
    const unsigned count=parts_?part_count_:1;
    IOReturn results[NativeAdrenoWireMaxParts];
    wireParts(list,results,count,__atomic_load_n(&native_adreno_wire_workers,__ATOMIC_RELAXED),cancel);
    IOReturn status=kIOReturnSuccess;
    for(unsigned i=0;i<count;++i)if(results[i] && !status)status=results[i];
    if(!status && wireCancelled(cancel))status=kIOReturnAborted;
    if(!status)status=walkUserSpans(UINT64_C(1)<<bits);
    if(status) {
        // Roll back precisely the successful prepares. A failing complete leaves the backing quarantined.
        for(unsigned i=0;i<count;++i)if(!results[i] && list[i]->complete())quarantine();
        span_count_=0;
        return status;
    }
    prepared_=true;
    park_accounted_=false;
    __atomic_fetch_sub(&ownedParked,bytes_,__ATOMIC_RELAXED);
    return kIOReturnSuccess;
}

IOReturn NativeAdrenoMemory::setPurgeable(uint32_t state,uint32_t *previous)
{
    if(!previous || state<NativeAdrenoPurgeableKeepCurrent || state>NativeAdrenoPurgeableEmpty)
        return kIOReturnBadArgument;
    if(!unmapped_ || quarantined_)return kIOReturnUnsupported;
    if(chunked_) {
        /* a contiguous chunk is wired by the kernel: it has no volatile or empty state (B2b) and complete() of a contiguous buffer
         * unmaps it without giving its pages back. Keeping the current state and asking for NonVolatile change nothing and must
         * succeed (review P1: the selector must not fail on a BO the connection advertises as purgeable); only Volatile and Empty
         * are unsupported here, and purgeable() is where a chunked BO says it is not purgeable. */
        if(state==NativeAdrenoPurgeableKeepCurrent || state==NativeAdrenoPurgeableNonVolatile) {
            *previous=NativeAdrenoPurgeableNonVolatile;
            return kIOReturnSuccess;
        }
        return kIOReturnUnsupported;
    }
    if(!volatileBacking() &&
        (state==NativeAdrenoPurgeableKeepCurrent || state==NativeAdrenoPurgeableNonVolatile)) {
        *previous=NativeAdrenoPurgeableNonVolatile;
        return kIOReturnSuccess;
    }
    if(prepared_ || device_references_ || display_lease_.held())return kIOReturnBusy;
    static_assert(NativeAdrenoPurgeableKeepCurrent==unsigned(kIOMemoryPurgeableKeepCurrent) &&
                  NativeAdrenoPurgeableNonVolatile==unsigned(kIOMemoryPurgeableNonVolatile) &&
                  NativeAdrenoPurgeableVolatile==unsigned(kIOMemoryPurgeableVolatile) &&
                  NativeAdrenoPurgeableEmpty==unsigned(kIOMemoryPurgeableEmpty),"purgeable state values");
    const unsigned count=parts_?part_count_:1;
    const bool wasVolatile=volatileBacking();
    // Keep Empty sticky until NonVolatile, even if a caller repeats Volatile.
    const uint32_t request=wasVolatile && state==NativeAdrenoPurgeableVolatile?
        NativeAdrenoPurgeableKeepCurrent:state;
    IOOptionBits oldState=0;
    bool empty=false;
    for(unsigned i=0;i<count;++i) {
        auto *descriptor=parts_?parts_[i]:descriptor_;
        IOOptionBits old=0;
        const IOReturn status=descriptor->setPurgeable(request,&old);
        if(status) {
            // A descriptor can contain multiple XNU memory entries. A failed
            // update may already have changed some entries in this part.
            if(request!=NativeAdrenoPurgeableKeepCurrent)quarantine();
            return status;
        }
        oldState=old;
        empty|=old==NativeAdrenoPurgeableEmpty;
    }
    *previous=empty?NativeAdrenoPurgeableEmpty:oldState;
    if((empty || state==NativeAdrenoPurgeableEmpty) && !empty_reported_) {
        __atomic_fetch_add(&purgedBytes,bytes_,__ATOMIC_RELAXED);
        empty_reported_=true;
    }
    if(state==NativeAdrenoPurgeableNonVolatile) {
        volatile_=false;
        empty_reported_=false;
        park_accounted_=true;
        __atomic_fetch_sub(&ownedVolatile,bytes_,__ATOMIC_RELAXED);
        __atomic_fetch_add(&ownedParked,bytes_,__ATOMIC_RELAXED);
    } else if(!wasVolatile) {
        volatile_=true;
        park_accounted_=false;
        __atomic_fetch_sub(&ownedParked,bytes_,__ATOMIC_RELAXED);
        __atomic_fetch_add(&ownedVolatile,bytes_,__ATOMIC_RELAXED);
    }
    return kIOReturnSuccess;
}

IOReturn NativeAdrenoMemory::allocateSparse(size_t bytes,uint64_t zeros)
{
    if(backed() || spans_ || quarantined_)return kIOReturnBusy;
    if(!bytes || (bytes&4095) || bytes>NativeAdrenoMemoryMaxBytes || !zeros || (zeros&4095))return kIOReturnBadArgument;
    const size_t pages=bytes/4096;
    NativeAdrenoPhysicalSpan *spans=NativeAdrenoNewMeta(NativeAdrenoPhysicalSpan,pages);
    if(!spans)return kIOReturnNoMemory;
    /* Pointers do not go in a data heap. */
    NativeAdrenoMemory **sources=IONew(NativeAdrenoMemory *,pages);
    if(!sources) {NativeAdrenoDeleteMeta(spans,NativeAdrenoPhysicalSpan,pages);return kIOReturnNoMemory;}
    for(size_t i=0;i<pages;++i) {spans[i]={uint64_t(i)*4096,zeros,4096};sources[i]=nullptr;}
    spans_=spans;span_count_=span_capacity_=pages;bytes_=bytes;sources_=sources;prepared_=true;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoMemory::release()
{
    __atomic_store_n(&native_adreno_trace_stage,30,__ATOMIC_RELAXED);
    if(device_references_ || quarantined_ || display_lease_.held())return kIOReturnBusy;
    if(write_combined_ && !unmapped_) {
        /* The pages go back to the VM cacheable, as they came. */
        const IOReturn status=NativeAdrenoSetPagesCacheMode(spans_,span_count_,false);
        if(status) {quarantined_=true;return status;}
        write_combined_=false;
    }
    if(imported_) {
        if(prepared_) {
            IOReturn status=imported_->complete();
            if(status!=kIOReturnSuccess) {quarantined_=true;return status;}
            prepared_=false;
        }
        imported_->release();imported_=nullptr;persistent_import_=own_import_=false;
    }
    if(sources_) {IODelete(sources_,NativeAdrenoMemory *,span_count_);sources_=nullptr;prepared_=false;}
    /* The presenter's descriptor of a device import was never retained or wired: only the spans go. */
    if(device_) {device_=false;prepared_=false;}
    if(live_import_) {live_import_=false;__atomic_fetch_sub(&liveImports,1u,__ATOMIC_RELAXED);__atomic_fetch_sub(&importBytes,bytes_,__ATOMIC_RELAXED);}
    if(chunks_) {   /* UniXNU-piano (perf lane B2b): every chunk completed, then the view and the chunks given back */
        if(prepared_) {
            __atomic_store_n(&native_adreno_trace_stage,31,__ATOMIC_RELAXED);
            for(uint32_t i=0;i<chunk_count_;++i)if(chunks_[i]) {
                const IOReturn status=chunks_[i]->complete();
                if(status!=kIOReturnSuccess) {quarantined_=true;return status;}
            }
            prepared_=false;
        }
        releaseChunks();
    }
    if(parts_) {   /* UniXNU-piano (GPU-PAGED P1b): every part completed, the view and the parts released */
        if(prepared_) {
            __atomic_store_n(&native_adreno_trace_stage,31,__ATOMIC_RELAXED);
            for(uint32_t i=0;i<part_count_;++i)if(parts_[i]) {
                const IOReturn status=parts_[i]->complete();
                if(status!=kIOReturnSuccess) {quarantined_=true;return status;}
            }
            prepared_=false;
        }
        releaseParts();
    }
    if(descriptor_) {
        if(prepared_) {
            __atomic_store_n(&native_adreno_trace_stage,31,__ATOMIC_RELAXED);
            IOReturn status=descriptor_->complete();
            __atomic_store_n(&native_adreno_trace_stage,32,__ATOMIC_RELAXED);
            if(status!=kIOReturnSuccess) {quarantined_=true;return status;}
            prepared_=false;
        }
        __atomic_store_n(&native_adreno_trace_stage,33,__ATOMIC_RELAXED);
        descriptor_->release();descriptor_=nullptr;
        __atomic_store_n(&native_adreno_trace_stage,34,__ATOMIC_RELAXED);
    }
    if(accounted_) {
        if(unmapped_ && !span_count_) {
            if(volatileBacking())__atomic_fetch_sub(&ownedVolatile,bytes_,__ATOMIC_RELAXED);
            else if(park_accounted_)__atomic_fetch_sub(&ownedParked,bytes_,__ATOMIC_RELAXED);
        }
        __atomic_fetch_sub(unmapped_?&ownedUnmapped:&ownedMapped,bytes_,__ATOMIC_RELAXED);
        __atomic_fetch_add(&backingFrees,1ull,__ATOMIC_RELAXED);accounted_=false;
    }
    if(owner_task_) {
        /* memory policy A1: the charge went with the descriptor's pages (the task's own reference back with the BO) */
        __atomic_fetch_sub(&native_adreno_ownership[0],charged_bytes_,__ATOMIC_RELAXED);
        charged_bytes_=0;
        task_deallocate(static_cast<task_t>(owner_task_));owner_task_=nullptr;
    }
    unmapped_=false;write_combined_=false;park_accounted_=false;empty_reported_=false;
    volatile_=false;
    if(spans_)NativeAdrenoDeleteMeta(spans_,NativeAdrenoPhysicalSpan,span_capacity_);
    mapping_=nullptr;spans_=nullptr;bytes_=span_count_=span_capacity_=0;read_only_=false;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoMemory::holdForDevice()
{
    if(!backed() || !prepared_ || !span_count_ || quarantined_)return kIOReturnNotReady;
    if(device_references_==UINT32_MAX)return kIOReturnNoResources;
    ++device_references_;return kIOReturnSuccess;
}
IOReturn NativeAdrenoMemory::retireAfterQuiescence()
{
    if(!device_references_)return kIOReturnBadArgument;
    if(quarantined_)return kIOReturnNotReady;
    --device_references_;return kIOReturnSuccess;
}
IOReturn NativeAdrenoMemory::publishForDevice(size_t offset,size_t bytes,bool writes,bool include_write_combined)
{
    if(!backed() || !prepared_ || quarantined_)return kIOReturnNotReady;
    if(!bytes || ((offset|bytes)&4095) || offset>bytes_ || bytes>bytes_-offset)return kIOReturnBadArgument;
    if(device_ || sources_)return kIOReturnSuccess;   /* Device views are uncached; a sparse object's pages are maintained as they are bound. */
    if(imported_ || (unmapped_ && !write_combined_))return maintainImported(offset,bytes,writes?NativeAdrenoCleanInvalidate:NativeAdrenoClean);
    if(write_combined_)   /* no CPU mapping should cache these pages; if one does, reach its lines through the physical pages */
        return include_write_combined?maintainImported(offset,bytes,writes?NativeAdrenoCleanInvalidate:NativeAdrenoClean):kIOReturnSuccess;
    return NativeAdrenoMaintainOwnedPages(static_cast<unsigned char *>(mapping_)+offset,bytes,
        writes?NativeAdrenoCleanInvalidate:NativeAdrenoClean);
}
IOReturn NativeAdrenoMemory::acquireDeviceWrites(size_t offset,size_t bytes)
{
    if(!backed() || !prepared_ || quarantined_)return kIOReturnNotReady;
    if(!bytes || ((offset|bytes)&4095) || offset>bytes_ || bytes>bytes_-offset)return kIOReturnBadArgument;
    if(device_ || sources_)return kIOReturnSuccess;
    /* Imported pages may hold the owner's unrelated dirty lines next to the GPU's writes: clean as well as invalidate. */
    if(imported_)return maintainImported(offset,bytes,NativeAdrenoCleanInvalidate);
    if(unmapped_ && !write_combined_)return maintainImported(offset,bytes,NativeAdrenoInvalidate);
    if(write_combined_)return kIOReturnSuccess;
    return NativeAdrenoMaintainOwnedPages(static_cast<unsigned char *>(mapping_)+offset,bytes,NativeAdrenoInvalidate);
}
/* Imported pages have no kernel mapping here (and write-combined ones only a non-cacheable one); maintain each span's part of
 * [offset, offset+bytes) by physical address. */
IOReturn NativeAdrenoMemory::maintainImported(size_t offset,size_t bytes,NativeAdrenoCacheOperation op)
{
    const auto maintain=__atomic_load_n(&gPhysicalSpanMaintenance,__ATOMIC_ACQUIRE);
    if(maintain && span_count_>1)return maintain(spans_,span_count_,offset,bytes,op);
    for(size_t i=0;i<span_count_;++i) {
        const NativeAdrenoPhysicalSpan &span=spans_[i];
        const size_t begin=offset>span.offset?offset:span.offset;
        const size_t end=offset+bytes<span.offset+span.bytes?offset+bytes:span.offset+span.bytes;
        if(begin>=end)continue;
        const IOReturn status=NativeAdrenoMaintainPhysicalPages(span.physical+(begin-span.offset),end-begin,op);
        if(status)return status;
    }
    return kIOReturnSuccess;
}

/* ---- UniXNU-piano (2026-11-23, GPU-PAGED P1b): a split user BO ----------------------------------------------------------------- */
#ifdef ADRENO830_HOST_TEST
static IOMultiMemoryDescriptor *makePartsView(IOBufferMemoryDescriptor **parts,unsigned count)
{return IOMultiMemoryDescriptor::withBuffers(parts,count);}
#else
static IOMultiMemoryDescriptor *makePartsView(IOBufferMemoryDescriptor **parts,unsigned count)
{
    IOMemoryDescriptor *list[NativeAdrenoWireMaxParts];
    for(unsigned i=0;i<count;++i)list[i]=parts[i];
    return IOMultiMemoryDescriptor::withDescriptors(list,count,kIODirectionInOut,false);
}
#endif
void NativeAdrenoMemory::releaseParts()
{
    if(multi_) {multi_->release();multi_=nullptr;}
    for(uint32_t i=0;i<part_count_;++i)if(parts_[i])parts_[i]->release();
    IODelete(parts_,IOBufferMemoryDescriptor *,NativeAdrenoWireMaxParts);
    parts_=nullptr;part_count_=0;
}
/* allocateBacking's named-entry path for a large BO: `count` parts on 64 KiB boundaries (the last takes the rest), created here, wired
 * at once (wireParts), walked into spans in order; the CPU view their IOMultiMemoryDescriptor. Any failure gives everything back. */
IOReturn NativeAdrenoMemory::allocateParts(size_t bytes,uint64_t limit,unsigned count,bool wc,const uint32_t *cancel,void *client)
{
    const uint64_t p0bClock=NativeAdrenoP0bNow();
    failure_={"vm-parts",kIOReturnNoMemory};
    size_t each=(bytes/count)&~(NativeAdrenoWirePartAlign-1);
    if(!each)return kIOReturnBadArgument;
    parts_=IONew(IOBufferMemoryDescriptor *,NativeAdrenoWireMaxParts);
    if(!parts_)return kIOReturnNoMemory;
    for(unsigned i=0;i<NativeAdrenoWireMaxParts;++i)parts_[i]=nullptr;
    part_count_=count;
    IOOptionBits options=static_cast<IOOptionBits>(kIODirectionInOut)|static_cast<IOOptionBits>(kIOMemoryMapperNone)|
        kIOMemoryPageable|kIOMemoryPurgeable;
    if(wc)options|=kIOMapWriteCombineCache;
    IOReturn results[NativeAdrenoWireMaxParts];
    for(unsigned i=0;i<count;++i) {
        if(wireCancelled(cancel)) {failure_={"prepare",kIOReturnAborted};releaseParts();return kIOReturnAborted;}
        const size_t size=i+1<count?each:bytes-each*(count-1);
        parts_[i]=IOBufferMemoryDescriptor::inTaskWithOptions(nullptr,options,size,4096);
        if(!parts_[i]) {releaseParts();return kIOReturnNoMemory;}
        results[i]=kIOReturnSuccess;
    }
    wireParts(parts_,results,count,__atomic_load_n(&native_adreno_wire_workers,__ATOMIC_RELAXED),cancel);
    IOReturn status=kIOReturnSuccess;
    for(unsigned i=0;i<count;++i)if(results[i]!=kIOReturnSuccess && !status)status=results[i];
    if(!status && wireCancelled(cancel))status=kIOReturnAborted;
    if(status) {
        /* the parts that were wired are completed before they go */
        failure_={"prepare",status};
        for(unsigned i=0;i<count;++i)if(results[i]==kIOReturnSuccess && parts_[i]->complete()!=kIOReturnSuccess) {quarantined_=true;}
        __atomic_fetch_add(&native_adreno_wire_stats[3],1u,__ATOMIC_RELAXED);
        if(quarantined_)return status;   /* the parts stay retained (release() refuses a quarantined object) */
        releaseParts();return status;
    }
    if(p0bClock)NativeAdrenoP0bTime(native_adreno_p0b_wire_us[0],NativeAdrenoP0bNow()-p0bClock);
    const uint64_t walkClock=NativeAdrenoP0bNow();
    unmapped_=true;write_combined_=wc;
    accountBacking(bytes,true);accounted_=true;
    prepared_=true;bytes_=bytes;mapping_=nullptr;
    failure_.stage="span-metadata";
    span_capacity_=bytes/4096;
    spans_=NativeAdrenoNewMeta(NativeAdrenoPhysicalSpan,span_capacity_);
    if(!spans_) {status=kIOReturnNoMemory;failure_.status=status;(void)release();return status;}
    failure_.stage="physical-spans";
    size_t base=0;
    for(unsigned i=0;i<count;++i) {
        const size_t size=parts_[i]->getLength();
        for(size_t offset=0;offset<size;offset+=4096) {
            IOByteCount length=0;
            const addr64_t physical=parts_[i]->getPhysicalSegment(offset,&length,kIOMemoryMapperNone);
            if(!physical || (physical&4095) || length<4096 || physical>=limit || 4096>limit-physical)
                {status=kIOReturnUnsupported;failure_.status=status;(void)release();return status;}
            if(span_count_ && physical==spans_[span_count_-1].physical+spans_[span_count_-1].bytes)spans_[span_count_-1].bytes+=4096;
            else spans_[span_count_++]={base+offset,physical,4096};
        }
        base+=size;
    }
    if(base!=bytes) {status=kIOReturnUnsupported;failure_.status=status;(void)release();return status;}
    NativeAdrenoP0bAdd(&native_adreno_p0b_lookup[0][1],bytes/4096);
    NativeAdrenoP0bAdd(&native_adreno_p0b_lookup[0][2],span_count_);
    if(walkClock)NativeAdrenoP0bAdd(&native_adreno_p0b_lookup[0][0],NativeAdrenoP0bNow()-walkClock);
    failure_.stage="cpu-view";
    multi_=makePartsView(parts_,count);
    if(!multi_) {status=kIOReturnNoMemory;failure_.status=status;(void)release();return status;}
    failure_.stage="zero-cache";
    status=wc?kIOReturnSuccess:maintainImported(0,bytes,NativeAdrenoClean);
#if defined(__aarch64__)
    __asm__ volatile("dsb sy" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
    if(status) {failure_.status=status;(void)release();return status;}
    /* memory policy A1: each part's named entry is charged to the client's task (one task reference for the BO) */
    if(client)for(unsigned i=0;i<count;++i)(void)chargeOwnership(parts_[i],client);
    failure_={};
    __atomic_fetch_add(&native_adreno_wire_stats[0],1u,__ATOMIC_RELAXED);
    __atomic_fetch_add(&native_adreno_wire_stats[1],count,__ATOMIC_RELAXED);
    return kIOReturnSuccess;
}

/* XNU requires matching kIOMemoryBufferPageable flags across a multi-descriptor. Even the
 * scattered pieces of a mixed BO use the wired factory. A wholly scattered BO can instead
 * use the ordinary page list with task ownership and reclaim. */
static IOMultiMemoryDescriptor *makeChunksView(IOBufferMemoryDescriptor **chunks,unsigned count)
{
#ifdef ADRENO830_HOST_TEST
    return IOMultiMemoryDescriptor::withBuffers(chunks,count);
#else
    IOMemoryDescriptor **list=IONew(IOMemoryDescriptor *,count);
    if(!list)return nullptr;
    for(unsigned i=0;i<count;++i)list[i]=chunks[i];
    IOMultiMemoryDescriptor *view=IOMultiMemoryDescriptor::withDescriptors(list,count,kIODirectionInOut,false);
    IODelete(list,IOMemoryDescriptor *,count);
    return view;
#endif
}
void NativeAdrenoMemory::releaseChunks()
{
    if(multi_) {multi_->release();multi_=nullptr;}
    for(uint32_t i=0;i<chunk_count_;++i)if(chunks_[i])chunks_[i]->release();
    if(chunks_) {
        [[maybe_unused]] const size_t capacity=(chunk_counted_bytes_+NativeAdrenoChunkBytes-1)/NativeAdrenoChunkBytes;
        IODelete(chunks_,IOBufferMemoryDescriptor *,capacity);
    }
    /* the budget's bookkeeping (review P1): the reservation made at admission leaves the live total exactly once here - whether
     * the BO failed before its wiring succeeded (every failure path calls this) or wired and is now being released. A BO
     * quarantined in release() does not reach this path: its chunks stay wired and stay counted, so no path decrements twice
     * (chunk_counted_bytes_ is 0 once taken back). */
    if(chunk_counted_bytes_) {
        __atomic_fetch_sub(&native_adreno_chunk_live,chunk_counted_bytes_,__ATOMIC_RELAXED);
        chunk_counted_bytes_=0;
    }
    chunks_=nullptr;chunk_count_=0;chunked_=false;
}
IOReturn NativeAdrenoMemory::allocateChunked(size_t bytes,unsigned bits,size_t budget,bool wc,const uint32_t *cancel)
{
    chunk_missed_=false;
    failure_={"validate",kIOReturnBadArgument};
    if(backed() || spans_ || quarantined_)return kIOReturnBusy;
    if(!bytes || (bytes&4095) || !outputWidth(bits) || !budget || budget>NativeAdrenoMemoryMaxBytes)
        return kIOReturnBadArgument;
    if(bytes>budget || bytes<NativeAdrenoChunkBytes)return kIOReturnBadArgument;
    const IOReturn status=allocateChunks(bytes,UINT64_C(1)<<bits,wc,cancel);
    if(status) {
        failure_.status=status;
        (void)release();   /* complete only prepared descriptors, or retain the entire quarantine */
    }
    return status;
}

/* Only 64 KiB runs are asked for, and the first miss ends the asking for this BO. XNU keeps no free list by size: a run it
 * cannot give costs three scans of all of memory with two zone collections between them (vm_page_find_contiguous), 0.24 s on
 * the 16 GB tablet once its memory was fragmented. Asking for 2 MiB at every 2 MiB of a 54 MB render target took WindowServer
 * 5.8 s per allocation (W-412: 27 misses, one frame in 12 s). An aligned 2 MiB block still forms where the runs adjoin. */
IOReturn NativeAdrenoMemory::wireChunks(uint64_t limit,bool wc,const uint32_t *cancel)
{
    IOOptionBits options=static_cast<IOOptionBits>(kIODirectionInOut)|static_cast<IOOptionBits>(kIOMemoryMapperNone);
    if(wc)options|=kIOMapWriteCombineCache;
    /* A large BO may outlast a pressure transition. Stop before the next
     * descriptor, including a smaller retry or deferred scattered piece. */
    const auto take=[&](size_t bytes,size_t alignment) {
        return IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
            options|(alignment>4096?kIOMemoryPhysicallyContiguous:0),bytes,(limit-1)&~uint64_t(alignment-1));
    };
    const auto prepare=[&](IOBufferMemoryDescriptor *d,size_t size,IOBufferMemoryDescriptor *&slot) -> IOReturn {
        if(d->getLength()!=size) {d->release();return kIOReturnUnsupported;}
        const IOReturn status=d->prepare();
        if(status) {d->release();failure_.stage="prepare";return status;}
        slot=d;
        return kIOReturnSuccess;
    };
    /* Null slots denote a group without a run (or the tail). Defer scattered backing so a BO that gets no run at all
     * goes straight to the charged path without wiring twice. */
    for(size_t base=0;base<bytes_;) {
        if(wireCancelled(cancel))return kIOReturnAborted;
        const size_t left=bytes_-base,size=left<NativeAdrenoChunkBytes?left:NativeAdrenoChunkBytes;
        IOBufferMemoryDescriptor *d=nullptr;
        if(size==NativeAdrenoChunkBytes && !chunk_missed_) {
            if(!native_adreno_pressure.allowChunks())return kIOReturnNoResources;
            d=take(size,size);
            chunk_missed_=!d;
        }
        auto &slot=chunks_[chunk_count_++];
        slot=nullptr;
        if(d) {
            if(const IOReturn status=prepare(d,size,slot))return status;
            ++span_capacity_;
        }
        base+=size;
    }
    if(!span_capacity_)return kIOReturnNoMemory;
    if(span_capacity_==chunk_count_)return kIOReturnSuccess;
    const size_t tail=bytes_%NativeAdrenoChunkBytes;
    for(unsigned i=0;i<chunk_count_;++i)if(!chunks_[i]) {
        if(wireCancelled(cancel))return kIOReturnAborted;
        const size_t size=i+1==chunk_count_ && tail?tail:NativeAdrenoChunkBytes;
        if(!native_adreno_pressure.allowChunks())return kIOReturnNoResources;
        auto *d=take(size,4096);
        if(!d)return kIOReturnNoMemory;
        if(const IOReturn status=prepare(d,size,chunks_[i]))return status;
        span_capacity_+=size/4096;
    }
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoMemory::allocateChunks(size_t bytes,uint64_t limit,bool wc,const uint32_t *cancel)
{
    const uint64_t p0bClock=NativeAdrenoP0bNow();
    failure_.stage="chunks";
    uint64_t live=__atomic_load_n(&native_adreno_chunk_live,__ATOMIC_RELAXED);
    do {
        if(!native_adreno_pressure.allowChunks())return kIOReturnNoResources;
        if(live>NativeAdrenoChunkBudgetBytes || bytes>NativeAdrenoChunkBudgetBytes-live) {
            __atomic_fetch_add(&native_adreno_chunk_stats[4],1u,__ATOMIC_RELAXED);
            return kIOReturnNoMemory;
        }
    } while(!__atomic_compare_exchange_n(&native_adreno_chunk_live,&live,live+bytes,false,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED));
    chunk_counted_bytes_=bytes;
    NativeAdrenoCpuState cpu{};
    IOReturn status=NativeAdrenoQueryCpu4K(&cpu);
    if(status) {failure_.stage="cpu-abi";releaseChunks();return status;}
    /* At most one slot per 64 KiB, including a final partial group. The array is heap
     * allocated and only chunk_count_ slots need initialization or completion. */
    const size_t capacity=(bytes+NativeAdrenoChunkBytes-1)/NativeAdrenoChunkBytes;
    chunks_=IONew(IOBufferMemoryDescriptor *,capacity);
    if(!chunks_) {releaseChunks();return kIOReturnNoMemory;}
    bytes_=bytes;
    prepared_=chunked_=unmapped_=true;
    write_combined_=wc;
    status=wireChunks(limit,wc,cancel);
    if(status)return status;
    if(!native_adreno_pressure.allowChunks())return kIOReturnNoResources;
    if(p0bClock)NativeAdrenoP0bTime(native_adreno_p0b_wire_us[0],NativeAdrenoP0bNow()-p0bClock);
    const uint64_t walkClock=NativeAdrenoP0bNow();
    failure_.stage="span-metadata";
    spans_=NativeAdrenoNewMeta(NativeAdrenoPhysicalSpan,span_capacity_);
    if(!spans_)return kIOReturnNoMemory;
    failure_.stage="physical-spans";
    size_t base=0;
    for(unsigned i=0;i<chunk_count_;++i) {
        if(wireCancelled(cancel))return kIOReturnAborted;
        const size_t size=chunks_[i]->getLength();
        if(!size || (size&4095) || size>bytes-base)return kIOReturnUnsupported;
        for(size_t offset=0;offset<size;offset+=4096) {
            IOByteCount length=0;
            const addr64_t physical=chunks_[i]->getPhysicalSegment(offset,&length,kIOMemoryMapperNone);
            if(!physical || (physical&4095) || length<4096 || physical>=limit || 4096>limit-physical)
                return kIOReturnUnsupported;
            if(!offset && size==NativeAdrenoChunkBytes && (physical&(size-1)))
                __atomic_fetch_add(&native_adreno_chunk_stats[2],1u,__ATOMIC_RELAXED);
            if(span_count_ && physical==spans_[span_count_-1].physical+spans_[span_count_-1].bytes)
                spans_[span_count_-1].bytes+=4096;
            else {
                if(span_count_==span_capacity_)return kIOReturnUnsupported;
                spans_[span_count_++]={base+offset,physical,4096};
            }
        }
        base+=size;
    }
    if(base!=bytes)return kIOReturnUnsupported;
    NativeAdrenoP0bAdd(&native_adreno_p0b_lookup[0][1],bytes/4096);
    NativeAdrenoP0bAdd(&native_adreno_p0b_lookup[0][2],span_count_);
    if(walkClock)NativeAdrenoP0bAdd(&native_adreno_p0b_lookup[0][0],NativeAdrenoP0bNow()-walkClock);
    failure_.stage="cpu-view";
    multi_=makeChunksView(chunks_,chunk_count_);
    if(!multi_)return kIOReturnNoMemory;
    if(multi_->getLength()!=bytes)return kIOReturnUnsupported;
    failure_.stage="zero-cache";
    for(unsigned i=0;i<chunk_count_;++i) {
        if(wireCancelled(cancel))return kIOReturnAborted;
        void *view=chunks_[i]->getBytesNoCopy();
        if(!view || (uintptr_t(view)&4095))return kIOReturnUnsupported;
        bzero(view,chunks_[i]->getLength());
    }
    status=wc?kIOReturnSuccess:maintainImported(0,bytes,NativeAdrenoClean);
#if defined(__aarch64__)
    __asm__ volatile("dsb sy" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
    if(status)return status;
    accountBacking(bytes,true);accounted_=true;
    failure_={};
    __atomic_fetch_add(&native_adreno_chunk_stats[0],1u,__ATOMIC_RELAXED);
    __atomic_fetch_add(&native_adreno_chunk_stats[1],chunk_count_,__ATOMIC_RELAXED);
    return kIOReturnSuccess;
}
