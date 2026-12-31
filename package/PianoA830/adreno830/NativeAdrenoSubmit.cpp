/* SPDX-License-Identifier: MIT */
#include "NativeAdrenoSubmit.h"
#include "NativeAdrenoABI.h"
#include "NativeAdrenoFenceSeq.h"
#include "NativeAdrenoSurfaceFence.h"
#include "A830Regs.h"
#include "AdrenoPM4.h"
#include "Adreno830Status.h"
#include <IOKit/IOLib.h>
#ifdef ADRENO830_MACOS
extern "C" {NativeAdrenoSubmitSpanTotals native_adreno_submit_spans;}   /* machdep.piano_adreno_submit_spans */
extern "C" uint64_t mach_absolute_time(void);
uint64_t NativeAdrenoSpanBegin() {return mach_absolute_time();}
void NativeAdrenoSpanEnd(NativeAdrenoSubmitSpan span,uint64_t began,uint64_t items)
{
    const uint64_t ticks=mach_absolute_time()-began;
    __atomic_fetch_add(&native_adreno_submit_spans.calls[span],1,__ATOMIC_RELAXED);
    __atomic_fetch_add(&native_adreno_submit_spans.ticks[span],ticks,__ATOMIC_RELAXED);
    if(items)__atomic_fetch_add(&native_adreno_submit_spans.items[span],items,__ATOMIC_RELAXED);
}
#endif

/* CP_INDIRECT_BUFFER is opcode 0x3f with a 3-word payload: 64-bit GPU address and IB_SIZE in dwords (bits 0..19), exactly as the
 * pinned adreno_pm4.xml domain states and Linux msm_gem_submit.c converts the userspace byte size. */
enum : uint32_t {SubmitIndirectBuffer=0x3f,SubmitIbWords=3,SubmitMaxBuffers=(uint32_t)NativeAdrenoSubmitMaxBuffers,
    SubmitMaxIbBytes=0xfffffu*4u,
    /* UniXNU-piano (2026-11-22): the hold packet, CP_WAIT_TIMESTAMP (0x14, A7XX-; adreno_pm4.xml: dword 0 = 0 is TS_WAIT_GE_32B on RAM,
     * "wait for the value at the address to be >= SRC_0", signed), the packet the ring's own context entry and framed fence use. */
    SubmitWaitTimestamp=0x14};
static_assert(NativeAdrenoSubmitJobWords>=SubmitMaxBuffers*(1+SubmitIbWords)+NativeAdrenoSubmitHoldWords,"a job's words");
static_assert(uint32_t(NativeAdrenoSubmitJobs)==uint32_t(NativeAdrenoSubmitPoolJobs)+uint32_t(NativeAdrenoSubmitSharedJobs),"the pool's job slots, the rest shared");
/* gpu-gap B (ext-inflight-6): the external ranges reach only the newest five shared slots, so at least seven shared slots (and its
 * reserved one) stay the render server's alone; the sysctl's bound is the submit object's. */
static_assert(NativeAdrenoSubmitSharedJobs>=12 && NativeAdrenoSubmitExtSharedJobs+1==NativeAdrenoSubmitMaxExtInflight &&
              NativeAdrenoSubmitSharedJobs-NativeAdrenoSubmitExtSharedJobs>=7,
              "seven shared slots no external range can take");
static_assert(uint32_t(Adreno830ExtInflightMax)==uint32_t(NativeAdrenoSubmitMaxExtInflight),
              "machdep.piano_gpu_ext_inflight's largest value is the submit object's");

namespace {
/* Ring fences are 32-bit sequence numbers: a is at or after b. */
bool atOrAfter(uint32_t a,uint32_t b) {return a-b<0x80000000u;}
/* machdep.piano_gpu_ext_inflight within 1..NativeAdrenoSubmitMaxExtInflight: an external range's job slots. */
uint32_t externalJobSlots()
{
    const uint32_t slots=__atomic_load_n(&adreno830_ext_inflight,__ATOMIC_RELAXED);
    return slots<1?1:slots>NativeAdrenoSubmitMaxExtInflight?NativeAdrenoSubmitMaxExtInflight:slots;
}
}
#ifdef ADRENO830_MACOS
/* UniXNU-piano (2026-11-21): submit()'s refusal reason into its record (null: none), the status returned unchanged. */
static IOReturn refuseSubmit(NativeAdrenoSubmitRefusal *out,uint8_t why,IOReturn status,size_t index=UINT32_MAX,
    const NativeAdrenoSubmitBuffer *buffer=nullptr,uint64_t mapped=0,uint64_t mapped_bytes=0,uint64_t a=0)
{
    if(out)*out={why,uint32_t(index),0,buffer?buffer->handle:0,buffer?buffer->iova:0,buffer?uint64_t(buffer->bytes):0,mapped,mapped_bytes,
                 a,0,status};
    return status;
}
#define SUBMIT_REFUSE(why,status) refuseSubmit(refusal,NativeAdrenoSubmitWhy##why,status)
#define SUBMIT_REFUSE_ENTRY(why,status,i,buffer,mapped,mapped_bytes,a) \
    refuseSubmit(refusal,NativeAdrenoSubmitWhy##why,status,i,&(buffer),mapped,mapped_bytes,a)
#else
#define SUBMIT_REFUSE(why,status) (status)
#define SUBMIT_REFUSE_ENTRY(why,status,i,buffer,mapped,mapped_bytes,a) (status)
#endif

IOReturn NativeAdrenoSubmit::poison()
{
    poisoned_=true;return kIOReturnIOError;
}
NativeAdrenoSubmit::Job *NativeAdrenoSubmit::findLocked(uint32_t fence,const NativeAdrenoStatus *owner)
{
    Job *own=nullptr,*last=nullptr;
    if(fence)for(auto &job:jobs_) {
        if(!job.active || job.fence!=fence)continue;
        if(owner && job.owner==owner && (!own || older(job,*own)))own=&job;
        if(job.sequence==sequenceOf(fence))last=&job;
    }
    return own?own:last;
}
NativeAdrenoSubmit::Job *NativeAdrenoSubmit::slotLocked(uint32_t range)
{
    /* Admission control (ARCHITECTURE 4.17, 5.4): the render server's range takes slot 0, then the shared slots oldest first. Another
     * range takes any free pool slot while it has no job in one, then only the external window's (gpu-gap B, extSharedLocked). */
    if(range) {
        Job *free=nullptr;
        for(uint32_t i=1;i<NativeAdrenoSubmitPoolJobs;++i) {
            if(!jobs_[i].occupied()) {if(!free)free=&jobs_[i];}
            else if(jobs_[i].queue/NativeAdrenoSubmitRangeQueues==range)return extSharedLocked(range);
        }
        return free;
    }
    if(!jobs_[0].occupied())return &jobs_[0];
    for(uint32_t i=NativeAdrenoSubmitPoolJobs;i<NativeAdrenoSubmitJobs;++i)if(!jobs_[i].occupied())return &jobs_[i];
    return nullptr;
}
uint32_t NativeAdrenoSubmit::nextFenceLocked() const
{
    auto *self=const_cast<NativeAdrenoSubmit *>(this);
    const Job *job=self->headLocked(A830Rings::Desktop);
    if(!job)job=self->headLocked(rings_->current());
    if(job)return job->fence;
    const uint64_t done=line_.passedSequence(),newest=line_.issuedSequence();
    return done==newest?uint32_t(newest):NativeAdrenoNextFence(uint32_t(done));
}
/* gpu-gap B (machdep.piano_gpu_ext_inflight=N, 20261130-ui-perf/ANALYSIS.md; ext-inflight-6, 2026-12-13): an external range's
 * jobs past its pool one, in the newest N - 1 shared slots (the ones the render server's admission reaches last), newest first.
 * Reached only with the range's pool job active. The range's own jobs are counted over the whole external window (the newest
 * NativeAdrenoSubmitExtSharedJobs slots, whatever N is now, so a lowered N waits for the jobs admitted before it): with N in flight
 * the next submission gets Busy (the caller waits for its oldest fence), as does one that finds its window's slots taken by other
 * ranges. N = 2 looks at the newest shared slot alone: exactly the second-job admission before. 0/1: no shared slot for any range.
 * N above NativeAdrenoSubmitMaxExtInflight counts as it. */
NativeAdrenoSubmit::Job *NativeAdrenoSubmit::extSharedLocked(uint32_t range)
{
    const uint32_t limit=externalJobSlots();
    if(limit<2)return nullptr;
    uint32_t own=1;   /* the pool job */
    for(uint32_t i=NativeAdrenoSubmitJobs-NativeAdrenoSubmitExtSharedJobs;i<NativeAdrenoSubmitJobs;++i)
        if(jobs_[i].occupied() && jobs_[i].queue/NativeAdrenoSubmitRangeQueues==range)++own;
    if(own>=limit)return nullptr;
    for(uint32_t i=NativeAdrenoSubmitJobs;i>NativeAdrenoSubmitJobs-(limit-1);--i)
        if(!jobs_[i-1].occupied())return &jobs_[i-1];
    return nullptr;
}
bool NativeAdrenoSubmit::rangeOutstandingLocked(uint32_t first,uint32_t count,uint32_t context) const
{
    for(const auto &job:jobs_)if(job.active && job.queue-first<count && (!context || job.context==context))return true;
    return false;
}
size_t NativeAdrenoSubmit::outstandingLocked() const
{
    size_t count=0;for(const auto &job:jobs_)if(job.active)++count;return count;
}
NativeAdrenoSubmitHandles *NativeAdrenoSubmitHandles::allocate(size_t count)
{
    size_t bytes=0;
    if(__builtin_mul_overflow(count,sizeof(uint64_t),&bytes) ||
       __builtin_add_overflow(bytes,sizeof(NativeAdrenoSubmitHandles),&bytes))return nullptr;
    auto *storage=static_cast<NativeAdrenoSubmitHandles *>(IOMallocData(bytes));
    if(storage) {*storage={nullptr,bytes};}
    return storage;
}
void NativeAdrenoSubmitHandles::free(NativeAdrenoSubmitHandles *storage)
{
    if(storage)IOFreeData(storage,storage->bytes);
}
NativeAdrenoSubmitHandles *NativeAdrenoSubmit::takeHandles(size_t count)
{
    if(count>NativeAdrenoAbiMaxPins+NativeAdrenoAbiMaxBuffers)return nullptr;
    NativeAdrenoSubmitHandles *replace=nullptr;
    {
        NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
        for(auto **link=&free_handles_;*link;link=&(*link)->next) {
            if((*link)->capacity()<count)continue;
            auto *storage=*link;
            *link=storage->next;
            return storage;
        }
        if(free_handles_) {
            replace=free_handles_;
            free_handles_=replace->next;
        } else {
            if(handle_tables_==MaxHandleTables)return nullptr;
            ++handle_tables_;
        }
    }
    NativeAdrenoSubmitHandles::free(replace);
    auto *storage=NativeAdrenoSubmitHandles::allocate(count);
    if(!storage) {
        NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
        --handle_tables_;
    }
    return storage;
}
void NativeAdrenoSubmit::recycleHandlesLocked(NativeAdrenoSubmitHandles *storage)
{
    storage->next=free_handles_;
    free_handles_=storage;
}
void NativeAdrenoSubmit::recycleHandles(NativeAdrenoSubmitHandles *storage)
{
    if(!storage)return;
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    recycleHandlesLocked(storage);
}
size_t NativeAdrenoSubmit::releaseReferences(uint64_t *handles,size_t count,uint32_t fence)
{
    return vm_->retireJobs(handles,count,fence);   /* one records-lock acquisition for the job */
}
void NativeAdrenoSubmit::attachTiming(const volatile uint32_t *slots)
{
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    timing_=slots;
}
void NativeAdrenoSubmit::chargeLocked(const Job &job)
{
    if(!job.owner)return;
    /* The job's slot is rewritten only for a fence Slots later (Slots - 1 across the hole at the wrap). Jobs go on a ring under this
     * lock, so with fewer issued since, the stamps cannot change under the read; with more the slot may hold a later job's, and the job
     * counts untimed. */
    uint64_t ticks=0;
    if(timing_ && job.fence && line_.issuedSequence()-job.sequence<a830cptiming::Slots &&
       NativeAdrenoFenceDistance(job.fence,line_.lastSubmitted())<a830cptiming::Slots-1 &&
       a830cptiming::Busy(timing_,job.fence,&ticks)) {
        uint64_t ns=a830cptiming::TicksToNs(ticks);
        if(job.placed && job.ring!=A830Rings::Desktop && job.turn==turns_[job.ring]) {
            /* From its first packet to its last the CP may have been on other rings, too: no more than its own ring was at work. */
            const uint64_t used=rings_->used(job.ring),had=a830AbsToNs(used-charged_[job.ring]);
            if(ns>had)ns=had;
            charged_[job.ring]=depthLocked(job.ring)?charged_[job.ring]+a830NsToAbs(ns):used;
        }
        job.owner->noteGpuTime(ns);
    } else
        job.owner->noteUntimed();
}
IOReturn NativeAdrenoSubmit::releaseLocked(Job &job)
{
    // Retire owns the job until this finishes. Its slot stays active, so a
    // concurrent submit cannot reuse it and its pins still protect the BOs.
    uint64_t *handles=job.extended?job.extended->data():job.handles;
    unlock(NativeAdrenoSubmitLockRing);
#ifdef ADRENO830_MACOS
    const uint64_t released=NativeAdrenoSpanBegin();
#endif
    const size_t pending=releaseReferences(handles,job.count,job.fence);
#ifdef ADRENO830_MACOS
    const uint64_t relock=NativeAdrenoSpanBegin();
    NativeAdrenoSpanEnd(NativeAdrenoSpanRelease,released,job.count);
#endif
    lock(NativeAdrenoSubmitLockRing);
#ifdef ADRENO830_MACOS
    NativeAdrenoSpanEnd(NativeAdrenoSpanReleaseRelock,relock);
#endif
    stats_.references_retired+=job.count-pending;
    job.count=uint32_t(pending);
    if(pending)return poison();
    if(job.extended) {
        recycleHandlesLocked(job.extended);
        job.extended=nullptr;
    }
#ifdef ADRENO830_MACOS
    const uint64_t charged=NativeAdrenoSpanBegin();
    chargeLocked(job);   /* W-097: the job's GPU time to the connection that submitted it */
    NativeAdrenoSpanEnd(NativeAdrenoSpanCharge,charged);
#else
    chargeLocked(job);   /* W-097: the job's GPU time to the connection that submitted it */
#endif
    transient_bytes_-=job.transient_bytes;   /* the pins are released: the job's temporary memory may be reused */
    line_.done(job.sequence);
    const size_t slot=size_t(&job-jobs_);
    for(auto &other:jobs_)other.after[slot/64]&=~(uint64_t(1)<<slot%64);
    job.clear();
    return kIOReturnSuccess;
}
NativeAdrenoSubmit::~NativeAdrenoSubmit()
{
    /* Destruction requires a quiesced device and no concurrent users. The
     * lock cookie may already have been destroyed by the caller. */
    while(free_handles_) {
        auto *entry=free_handles_;
        free_handles_=entry->next;
        NativeAdrenoSubmitHandles::free(entry);
    }
    for(auto &job:jobs_)NativeAdrenoSubmitHandles::free(job.extended);
    clearDiscardedLocked(UINT64_MAX);
}
void NativeAdrenoSubmit::clearDiscardedLocked(uint64_t oldest_valid)
{
    for(auto **link=&discarded_;*link;) {
        auto *entry=*link;
        if(entry->newest>=oldest_valid)link=&entry->older;
        else {
            *link=entry->older;
            IOFree(entry,sizeof(*entry));
        }
    }
}
IOReturn NativeAdrenoSubmit::discardLocked(Job &job)
{
    if(job.fence) {
        const uint64_t issued=line_.issuedSequence();
        const uint64_t sequence=job.sequence;
        /* Discarded fences lie between ones that passed. They are kept exactly, for a caller can wait again at any time. */
        if(!discarded_ || discarded_->count==sizeof discarded_->jobs/sizeof discarded_->jobs[0]) {
            if(issued>INT32_MAX)clearDiscardedLocked(issued-INT32_MAX);
            auto *entry=static_cast<DiscardedFences *>(IOMallocZero(sizeof(DiscardedFences)));
            if(!entry)return poison();   /* never let a discarded fence look complete */
            entry->older=discarded_;
            entry->oldest=entry->newest=sequence;
            discarded_=entry;
        }
        if(sequence<discarded_->oldest)discarded_->oldest=sequence;
        if(sequence>discarded_->newest)discarded_->newest=sequence;
        discarded_->jobs[discarded_->count++]={sequence,job.owner};
        if(sequence>newest_discarded_)__atomic_store_n(&newest_discarded_,sequence,__ATOMIC_RELEASE);   /* before its fence passes */
        if(job.owner)job.owner->noteDiscarded(job.queue%NativeAdrenoSubmitRangeQueues,sequence);
    }
    ++stats_.abandoned;
    return releaseLocked(job);
}
bool NativeAdrenoSubmit::discardedLocked(uint64_t sequence,const NativeAdrenoStatus *owner) const
{
    if(!discarded_)return false;
    // Sequences are unique, also across connections. Newer jobs take the usual completion path. Once the fences began anew, one can be
    // of a job that was unfinished all the way around.
    const bool again=owner && line_.issuedSequence()>UINT32_MAX;
    if(sequence>newest_discarded_ && !again)return false;
    for(auto *entry=discarded_;entry;entry=entry->older) {
        if(!again && (sequence<entry->oldest || sequence>entry->newest))continue;
        for(uint32_t i=0;i<entry->count;++i) {
            const auto &job=entry->jobs[i];
            if(job.sequence==sequence || (again && job.owner==owner && uint32_t(job.sequence)==uint32_t(sequence)))return true;
        }
    }
    return false;
}
bool NativeAdrenoSubmit::discarded(uint64_t sequence) const
{
    if(sequence>__atomic_load_n(&newest_discarded_,__ATOMIC_ACQUIRE))return false;
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    return discardedLocked(sequence);
}
bool NativeAdrenoSubmit::writerOpen(uint64_t handle,uint64_t first_page,const NativeAdrenoSurfaceFenceTable *table,uint64_t *blocker) const
{
    if(blocker)*blocker=0;
    const uint64_t issued=line_.issuedSequence();
    NativeAdrenoSurfaceFenceReply written{};   /* target: the newest job that wrote the page or did not say what it
                                                * writes; every job for a page the table does not know */
    NativeAdrenoSurfaceFenceQuery(table,first_page,issued,&written);
    uint64_t newest=0;
    for(const auto &job:jobs_) {
        if(!job.active || line_.passedAt(job.sequence))continue;
        if(job.recorded && job.sequence>written.target)continue;
        const uint64_t *handles=job.extended?job.extended->data():job.handles;
        for(uint32_t i=0;i<job.count;++i) {
            if(handles[i]!=handle)continue;
            if(!blocker)return true;
            if(job.sequence>newest)newest=job.sequence;
            break;
        }
    }
    if(blocker)*blocker=newest;
    return newest!=0;
}
/* A job that passed. */
IOReturn NativeAdrenoSubmit::retireLocked(Job &job)
{
    noteUsedLocked(job);
    if(job.cancelled)return discardLocked(job);
    if(job.owner) {
        /* On the client's page this covers all its queue has before it: what of that is given up is there first. */
        for(const auto &other:jobs_)
            if(other.active && other.fence && other.cancelled && other.queue==job.queue && sameProgram(other,job) && older(other,job))
                job.owner->noteDiscarded(job.queue%NativeAdrenoSubmitRangeQueues,other.sequence);
        job.owner->noteCompleted(job.queue%NativeAdrenoSubmitRangeQueues,job.sequence);
    }
    ++stats_.completed;
    return releaseLocked(job);
}
bool NativeAdrenoSubmit::skippableLocked(const Job &job) const
{
    if(!waiting(job) || !job.cancelled)return false;
    for(uint32_t i=0;i<NativeAdrenoSubmitJobs;++i) {
        const Job &other=jobs_[i];
        if(&other==&job || !other.active)continue;
        /* Whoever waits for this one relies on what it would have waited for. */
        if((job.after[i/64]>>i%64&1 || (other.queue==job.queue && sameProgram(other,job) && older(other,job))) && !line_.passedAt(other.sequence))
            return false;
    }
    return true;
}
IOReturn NativeAdrenoSubmit::retireCompletedLocked()
{
    for(auto &job:jobs_) {
        if(!job.active || !line_.passedAt(job.sequence))continue;
        if(const IOReturn status=retireLocked(job))return status;
    }
    for(bool again=true;again;) {
        again=false;
        for(auto &job:jobs_) {
            if(!skippableLocked(job))continue;
            if(const IOReturn status=discardLocked(job))return status;
            again=true;
        }
    }
    placeLocked();
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoSubmit::attach(NativeAdrenoVm *vm,A830Rings *rings)
{
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    if(attached_ || poisoned_ || vm_ || rings_)return kIOReturnBusy;
    if(!vm || !rings || vm->poisoned())return kIOReturnBadArgument;
    for(unsigned ring=0;ring<A830Rings::Count;++ring) {
        if(!(*rings)[ring].attached() || (*rings)[ring].poisoned())return kIOReturnBadArgument;
        line_.bind(ring,(*rings)[ring].memptrs()+1);
    }
    vm_=vm;rings_=rings;attached_=true;stats_={};
    clearDiscardedLocked(UINT64_MAX);
    newest_discarded_=0;
    for(auto &job:jobs_)job.clear();
    transient_bytes_=0;stopping_=false;
    for(auto &ring:history_)for(auto &entry:ring)entry=0;
    for(auto &fence:ticked_)fence=0;
    hold_ranges_=NativeAdrenoRanges{};held_fence_=0;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoSubmit::detach()
{
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    if(poisoned_ || sparse_change_ || preparing_jobs_ || outstandingLocked())return kIOReturnBusy;
    if(!attached_)return kIOReturnNotReady;
    attached_=false;vm_=nullptr;rings_=nullptr;return kIOReturnSuccess;
}
IOReturn NativeAdrenoSubmit::attachLocks(const NativeAdrenoSubmitLocks *locks)
{
    /* No lock is held here: the hooks change only while nothing can be using them (no job outstanding, before publication). */
    if(sparse_change_ || preparing_jobs_ || outstandingLocked())return kIOReturnBusy;
    if(locks && (!locks->lock || !locks->unlock))return kIOReturnBadArgument;
    locks_=locks?*locks:NativeAdrenoSubmitLocks{};
    return kIOReturnSuccess;
}
void NativeAdrenoSubmit::advanceSurfaceEpochLocked()
{
    if(surface_epoch_ && ++surface_epoch_==0)surface_epoch_=1;
}
void NativeAdrenoSubmit::enableSurfaceGeneration()
{
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    if(!surface_epoch_)surface_epoch_=1;
}
void NativeAdrenoSubmit::surfaceMappingChanged()
{
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    advanceSurfaceEpochLocked();
}
uint64_t NativeAdrenoSubmit::querySurfaceGen() const
{
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    if(!attached_ || halted_ || poisoned_ || rings_->failed() || line_.passedSequence()!=line_.issuedSequence())
        return 0;
    /* Upstream's upper generation word represents a write with unknown coverage. On the shared A830 VM, a manifest
     * cannot prove that another physical range, including a partial alias, escaped a write. */
    return uint64_t(surface_epoch_)<<32;
}
bool NativeAdrenoSubmit::queueOutstanding(uint32_t queue) const
{
    return rangeOutstanding(queue,1);
}
bool NativeAdrenoSubmit::rangeOutstanding(uint32_t first,uint32_t count,uint32_t context) const
{
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    return rangeOutstandingLocked(first,count,context);
}
size_t NativeAdrenoSubmit::outstanding() const
{
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    return outstandingLocked();
}
void NativeAdrenoSubmit::configureTransientOverlap(uint64_t limit,const uint32_t *pressure)
{
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    transient_limit_=limit;
    transient_pressure_=pressure;
}
uint64_t NativeAdrenoSubmit::transientLimitLocked(uint32_t pressure) const
{
    return pressure>=NativeAdrenoPressureCritical?0:transient_limit_>>pressure;
}
bool NativeAdrenoSubmit::transientOverLocked(uint64_t bytes) const
{
    if(!bytes || !transient_bytes_)return false;
    const uint32_t pressure=transient_pressure_?__atomic_load_n(transient_pressure_,__ATOMIC_RELAXED):NativeAdrenoPressureCritical;
    const uint64_t limit=transientLimitLocked(pressure);
    return transient_bytes_>limit || bytes>limit-transient_bytes_;
}
void NativeAdrenoSubmit::transientInfo(bool render_server,NativeAdrenoAbiTransientInfo &info) const
{
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    const uint32_t pressure=transient_pressure_?__atomic_load_n(transient_pressure_,__ATOMIC_RELAXED):NativeAdrenoPressureCritical;
    info={transientLimitLocked(pressure),transient_bytes_,
        render_server?uint32_t(NativeAdrenoSubmitSharedJobs+1):externalJobSlots(),pressure};
}
void NativeAdrenoSubmit::retryInfo(NativeAdrenoSubmitRetryInfo &info) const
{
    info={};
    for(unsigned i=0;i<NativeAdrenoRetryReasons;++i)info.reasons[i]=__atomic_load_n(&retry_reasons_[i],__ATOMIC_RELAXED);
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    info.pressure=transient_pressure_?__atomic_load_n(transient_pressure_,__ATOMIC_RELAXED):NativeAdrenoPressureCritical;
    info.limit=transientLimitLocked(info.pressure);
    info.transient_bytes=transient_bytes_;
    info.transient_peak=transient_peak_;
}
IOReturn NativeAdrenoSubmit::checkAdmissionLocked(uint32_t range,const NativeAdrenoStatus *owner)
{
    if(owner && owner->contextLost())return NativeAdrenoReturnNotResponding;
    if(!attached_ || poisoned_ || !store_)return kIOReturnNotReady;
    if(sparse_change_) {++stats_.retries;return NativeAdrenoSubmitRetry;}
    if(!halted_)return kIOReturnSuccess;
    noteRetry(NativeAdrenoRetryRecovery);
    if(rangeOutstandingLocked(range*NativeAdrenoSubmitRangeQueues,NativeAdrenoSubmitRangeQueues)) {
        ++stats_.busy;
        return kIOReturnBusy;
    }
    ++stats_.retries;
    return NativeAdrenoSubmitRetry;
}

IOReturn __attribute__((noinline)) NativeAdrenoSubmit::prepareJob(const NativeAdrenoSubmitBuffer *buffers,size_t count,
    uint64_t *handles,size_t &handle_count,size_t &held,bool &maintained,bool pins
#ifdef ADRENO830_MACOS
    ,NativeAdrenoSubmitRefusal *refusal
#endif
)
{
    for(size_t i=0;i<count;++i) {
        const NativeAdrenoSubmitBuffer &buffer=buffers[i];
        if(!buffer.handle)return SUBMIT_REFUSE_ENTRY(NotMapped,kIOReturnBadArgument,i,buffer,0,0,0);
        if(!buffer.bytes || (buffer.bytes&3) || buffer.bytes>SubmitMaxIbBytes)return SUBMIT_REFUSE_ENTRY(Bytes,kIOReturnBadArgument,i,buffer,0,0,0);
        uint64_t iova=0;size_t bytes=0;unsigned permissions=0;
        const IOReturn status=vm_->describe(buffer.handle,&iova,&bytes,&permissions);
        if(status)return SUBMIT_REFUSE_ENTRY(NotMapped,status,i,buffer,iova,bytes,permissions);
        if(!(permissions&ArmSmmu4KRead) || buffer.iova<iova || buffer.iova-iova>bytes || buffer.bytes>bytes-(buffer.iova-iova))
            return SUBMIT_REFUSE_ENTRY(Range,kIOReturnBadArgument,i,buffer,iova,bytes,permissions);
        if(!pins) {
            bool known=false;
            for(size_t j=0;j<handle_count;++j)if(handles[j]==buffer.handle) {known=true;break;}
            if(!known)handles[handle_count++]=buffer.handle;
        }
    }
#ifdef ADRENO830_MACOS
    const uint64_t holding=NativeAdrenoSpanBegin();
    const size_t first=held;
#endif
    size_t taken=0;
    IOReturn status=vm_->holdJobs(handles+held,handle_count-held,&taken);   /* one records-lock acquisition for the job */
    held+=taken;
#ifdef ADRENO830_MACOS
    NativeAdrenoSpanEnd(NativeAdrenoSpanHold,holding,held-first);
#endif
    if(status)return SUBMIT_REFUSE(Other,status);
    status=vm_->settle();
    if(!status)status=vm_->cleanForSubmission(&maintained);
    return status?SUBMIT_REFUSE(Other,status):kIOReturnSuccess;
}
void NativeAdrenoSubmit::keepJobLocked(Job &job,const uint64_t *handles,size_t kept,uint64_t sequence,NativeAdrenoSubmitHandles **storage)
{
    job.sequence=sequence;job.fence=uint32_t(sequence);job.count=uint32_t(kept);job.active=true;
    if(storage && *storage) {
        job.extended=*storage;
        *storage=nullptr;
    } else if(storage) {
        for(size_t i=0;i<kept;++i)job.handles[i]=handles[i];
    }
    job.preparing=false;
    --preparing_jobs_;
}
IOReturn NativeAdrenoSubmit::submit(const NativeAdrenoSubmitBuffer *buffers,size_t count,uint32_t queue,uint32_t *fence,
    uint32_t *retry_fence,uint32_t context,uint32_t source
#ifdef ADRENO830_MACOS
    ,NativeAdrenoSubmitRefusal *refusal
#endif
    ,const NativeAdrenoStatus *owner,const NativeAdrenoSurfaceWrites *writes,const Pins *pins,uint64_t transient_bytes)
{
    if(!fence)return SUBMIT_REFUSE(Other,kIOReturnBadArgument);
    *fence=0;
    if(retry_fence)*retry_fence=0;
    if(!buffers || !count || count>SubmitMaxBuffers)return SUBMIT_REFUSE(Count,kIOReturnBadArgument);
    const uint32_t range=queue/NativeAdrenoSubmitRangeQueues;
    if(range>=NativeAdrenoSubmitRangeLimit)return SUBMIT_REFUSE(Queue,kIOReturnBadArgument);
    NativeAdrenoSubmitGuard ring_lock(this,NativeAdrenoSubmitLockRing);
    IOReturn status=checkAdmissionLocked(range,owner);
    if(status)return SUBMIT_REFUSE(QueueFull,status);
    // The transient budget before any hold: a job that must wait for memory to retire does not pin its table on every retry. No
    // slot is taken yet, so the sweep (Retire before Ring) can drop Ring. The check that admits the job is the one after
    // prepareJob, in the Ring hold that gives it its fence.
    if(transientOverLocked(transient_bytes)) {
        ++stats_.sweeps;
        ring_lock.unlock();
        status=retireCompleted();
        ring_lock.lock();
        if(status)return SUBMIT_REFUSE(Other,status);
        status=checkAdmissionLocked(range,owner);
        if(status)return SUBMIT_REFUSE(QueueFull,status);
        if(transientOverLocked(transient_bytes)) {
            /* Every connection shares this budget: even a caller with nothing in flight sleeps on the next completion. */
            if(retry_fence)*retry_fence=nextFenceLocked();
            ++stats_.retries;noteRetry(NativeAdrenoRetryTransient);
            return SUBMIT_REFUSE(QueueFull,NativeAdrenoSubmitRetry);
        }
    }
    Job *job=slotLocked(range);
    if(!job) {
        ++stats_.sweeps;
        ring_lock.unlock();
        status=retireCompleted();
        ring_lock.lock();
        if(status)return SUBMIT_REFUSE(Other,status);
        status=checkAdmissionLocked(range,owner);
        if(status)return SUBMIT_REFUSE(QueueFull,status);
        job=slotLocked(range);
        if(!job) {
            /* The caller has work in flight and waits for its oldest fence; or other ranges' jobs hold every pool slot, and it sleeps
             * until the next one completes. */
            noteRetry(NativeAdrenoRetrySlot);
            if(rangeOutstandingLocked(range*NativeAdrenoSubmitRangeQueues,NativeAdrenoSubmitRangeQueues)) {
#ifdef ADRENO830_MACOS
                __atomic_fetch_add(&job_slot_refusals_,1u,__ATOMIC_RELAXED);
#endif
                ++stats_.busy;return SUBMIT_REFUSE(QueueFull,kIOReturnBusy);
            }
            if(retry_fence)*retry_fence=nextFenceLocked();
            ++stats_.retries;
            return SUBMIT_REFUSE(QueueFull,NativeAdrenoSubmitRetry);
        }
    }

    // A reserved slot owns its inline scratch while VM validation and holds
    // run without Ring. It is invisible to fence retirement and replay.
    job->preparing=true;
    job->queue=queue;
    job->context=context;job->source=source;   /* read only once the job is active */
    ++preparing_jobs_;
    const uint64_t epoch=recovery_epoch_;
    uint64_t *handles=pins?pins->handles:job->handles;
    size_t handle_count=pins?pins->count:0,held=0;
    bool maintained=false;
    ring_lock.unlock();
#ifdef ADRENO830_MACOS
    uint64_t span=NativeAdrenoSpanBegin();
#endif
    status=prepareJob(buffers,count,handles,handle_count,held,maintained,pins!=nullptr
#ifdef ADRENO830_MACOS
        ,refusal
#endif
    );
#ifdef ADRENO830_MACOS
    NativeAdrenoSpanEnd(NativeAdrenoSpanPrepare,span);
    span=NativeAdrenoSpanBegin();
#endif
    ring_lock.lock();
#ifdef ADRENO830_MACOS
    NativeAdrenoSpanEnd(NativeAdrenoSpanRelock,span);
#endif
    stats_.references_held+=held;

    NativeAdrenoSubmitHandles **storage=pins?&pins->storage:nullptr;
    const auto rollback=[&](IOReturn result) {
        ring_lock.unlock();
        const size_t remaining=releaseReferences(handles,held);
        ring_lock.lock();
        stats_.references_retired+=held-remaining;
        if(!remaining) {
            job->preparing=false;
            --preparing_jobs_;
            return result;
        }
        keepJobLocked(*job,handles,remaining,0,storage);
        ++stats_.poisoned_jobs;
        return poison();
    };
    if(status)return rollback(status);
    // A display lease is decided under Ring. It keeps writers off the buffer on the panel and nobody else: a client draws its
    // next frame, and the copy the display itself waits for, while its last one is shown. The job names every BO it uses.
    if(vm_->requestDisplayRetire(handles,held,writes && writes->complete?writes->pages:nullptr,writes?writes->count:0)) {
        ++stats_.retries;noteRetry(NativeAdrenoRetryLease);
        return SUBMIT_REFUSE(QueueFull,rollback(NativeAdrenoSubmitRetry));
    }
    status=checkAdmissionLocked(range,owner);
    if(status)return SUBMIT_REFUSE(QueueFull,rollback(status));
    if(epoch!=recovery_epoch_) {
        ++stats_.retries;noteRetry(NativeAdrenoRetryRecovery);
        return SUBMIT_REFUSE(QueueFull,rollback(NativeAdrenoSubmitRetry));
    }
    // Another submitter may have committed a charge while Ring was dropped for prepareJob: decide again, in the hold that commits.
    if(transientOverLocked(transient_bytes)) {
        if(retry_fence)*retry_fence=nextFenceLocked();
        ++stats_.retries;noteRetry(NativeAdrenoRetryTransient);
        return SUBMIT_REFUSE(QueueFull,rollback(NativeAdrenoSubmitRetry));
    }
    uint32_t *words=keptWords(*job);
    size_t word_count=0;
    /* UniXNU-piano (test only, armHold): a held range's submission starts with the wait nothing ever satisfies. */
    const bool hold=hold_ranges_.has(range);
    if(hold) {
        const uint64_t at=(*rings_)[A830Rings::Desktop].memptrsIova()+NativeAdrenoSubmitHoldOffset;
        (void)AdrenoPM4Type7(SubmitWaitTimestamp,4,&words[0]);
        words[1]=0;words[2]=(uint32_t)at;words[3]=(uint32_t)(at>>32);words[4]=1;
        word_count=NativeAdrenoSubmitHoldWords;
    }
    job->begins[0]=job->begins[1]=job->leave[0]=job->leave[1]=0;
    for(size_t i=0;i<count;++i) {
        const auto &buffer=buffers[i];
        if(i && buffer.begins)job->begins[i/64]|=uint64_t(1)<<i%64;
        if(buffer.leave)job->leave[i/64]|=uint64_t(1)<<i%64;
        (void)AdrenoPM4Type7(SubmitIndirectBuffer,SubmitIbWords,&words[word_count++]);
        words[word_count++]=uint32_t(buffer.iova);
        words[word_count++]=uint32_t(buffer.iova>>32);
        words[word_count++]=uint32_t(buffer.bytes/4);
    }
    job->word_count=uint32_t(word_count);job->cache_barrier=maintained;
    if(pins)for(uint32_t i=0;i<pins->after_count;++i)
        for(size_t slot=0;slot<NativeAdrenoSubmitJobs;++slot)   /* each that has the number, from whichever time around */
            if(jobs_[slot].active && jobs_[slot].fence && jobs_[slot].fence==pins->after[i])job->after[slot/64]|=uint64_t(1)<<slot%64;
    /* A reader of the surfaces that finds this fence issued has to find the record of its writes. */
    if(writes && writes->table)writes->table->record(writes->pages,writes->count,writes->complete,line_.nextSequence());
    const uint64_t sequence=line_.issue();
    const uint32_t value=uint32_t(sequence);
    static_assert(uint32_t(NativeAdrenoFenceLine::Entries)>uint32_t(NativeAdrenoSubmitJobs)+8,"every job slot has its entry, and the driver's own");
    if(!value)return SUBMIT_REFUSE(Other,rollback(poison()));
    keepJobLocked(*job,handles,held,sequence,storage);
    job->recorded=writes && writes->table;
    job->owner=owner;   /* W-097: charged this job's GPU time when it retires (chargeLocked) */
    if(owner)owner->noteIssued(sequence);
    chargeTransientLocked(*job,transient_bytes);   /* W-002: held until the job retires */
    if(hold) {hold_ranges_=NativeAdrenoRanges{};held_fence_=value;++stats_.holds;}
    ++stats_.submissions;
    advanceSurfaceEpochLocked();
    const size_t now_outstanding=outstandingLocked();
    if(now_outstanding>stats_.peak_jobs)stats_.peak_jobs=now_outstanding;
    /* gpu-gap B's in-flight peak, since boot (Adreno830Status.h; the board's piano_gpu_busy shows it). */
    {
        uint32_t seen=__atomic_load_n(&adreno830_gap_jobs_peak,__ATOMIC_RELAXED);
        const uint32_t value32=uint32_t(now_outstanding);
        while(value32>seen &&
              !__atomic_compare_exchange_n(&adreno830_gap_jobs_peak,&seen,value32,true,__ATOMIC_RELAXED,__ATOMIC_RELAXED)) {}
    }
    *fence=value;
    /* What a ring does with it is the recovery's when it fails: the job has its fence. */
    placeLocked();
    return kIOReturnSuccess;
}
NativeAdrenoSubmit::Job *NativeAdrenoSubmit::headLocked(unsigned ring)
{
    Job *head=nullptr;
    for(auto &job:jobs_)
        if(running(job) && job.ring==ring && (!head || int32_t(job.number-head->number)<0))head=&job;
    return head;
}
unsigned NativeAdrenoSubmit::depthLocked(unsigned ring) const
{
    unsigned depth=0;
    for(const auto &job:jobs_)depth+=job.placed && job.ring==ring && running(job);
    return depth;
}
/* A ring runs its jobs in order, so what waits for one may follow it there. The other rings' have to be over. */
bool NativeAdrenoSubmit::metLocked(const Job &job,unsigned ring) const
{
    for(unsigned word=0;word<2;++word)
        for(uint64_t left=job.after[word];left;left&=left-1) {
            const Job &before=jobs_[word*64+unsigned(__builtin_ctzll(left))];
            if(before.active && !(before.placed && before.ring==ring) && !line_.passedAt(before.sequence))return false;
        }
    return true;
}
/* Where it may go now: the desktop's ring, the ring its process has, a free one, or none yet. */
unsigned NativeAdrenoSubmit::ringForLocked(const Job &job) const
{
    unsigned ring=(job.source&NativeAdrenoRingSourceMask)==NativeAdrenoRingSourceRender?unsigned(A830Rings::Desktop):unsigned(FreeRing);
    for(const auto &other:jobs_) {
        if(&other==&job || !other.active || !sameProcess(other,job) || line_.passedAt(other.sequence))continue;
        if(!other.placed) {if(sameProgram(other,job) && older(other,job))return NotYet;}   /* in the order it submitted them */
        else if(ring==FreeRing && other.ring!=A830Rings::Desktop)ring=other.ring;
    }
    if(ring!=FreeRing && depthLocked(ring)>=NativeAdrenoSubmitRingDepth)return NotYet;
    return metLocked(job,ring)?ring:unsigned(NotYet);
}
/* The one the CP is on, if it can be: there is no switch to wait for. */
unsigned NativeAdrenoSubmit::freeRingLocked() const
{
    const unsigned current=rings_->current();
    if(current!=A830Rings::Desktop && !depthLocked(current))return current;
    for(unsigned ring=1;ring<A830Rings::Count;++ring)if(!depthLocked(ring))return ring;
    return NotYet;
}
uint64_t NativeAdrenoSubmit::usedLocked(const Job &job) const
{
    const uint64_t process=processOf(job);
    if(!process)return job.owner?job.owner->ringUsed():0;
    const Account &account=accounts_[NativeAdrenoFrameRowOf(process)];
    return account.process==process?account.used:0;
}
void NativeAdrenoSubmit::noteUsedLocked(const Job &job)
{
    if(!job.placed || job.ring==A830Rings::Desktop || !job.owner || job.turn!=turns_[job.ring])return;
    const uint64_t used=rings_->used(job.ring),process=processOf(job);
    if(!process) {job.owner->noteRingUsed(used);return;}
    Account &account=accounts_[NativeAdrenoFrameRowOf(process)];
    if(account.process!=process)account={process,0};   /* the row was another's */
    if(used>account.used)account.used=used;
}
IOReturn NativeAdrenoSubmit::emitLocked(Job &job,unsigned on)
{
    NativeAdrenoRing &ring=(*rings_)[on];
    const uint32_t number=NativeAdrenoNextFence(ring.lastSubmitted());
    /* First: the CP can be done with it before submitFramed returns, and its interrupt has to find it. */
    line_.placed(job.sequence,on,number);
    ring.useContext(job.context);
    uint32_t given=0;
    /* What another ring's jobs left in the caches, too. Asked once for each submission. */
    const bool barrier=rings_->mixed(on)|job.cache_barrier;
    const uint32_t *words=keptWords(job);
    size_t count=job.word_count;
    if(job.leave[0] | job.leave[1]) {
        uint32_t *const framed=store_+size_t(NativeAdrenoSubmitJobs)*NativeAdrenoSubmitJobWords;
        const auto is=[](const uint64_t *of,size_t ib) {return bool(of[ib/64]>>ib%64&1);};
        const size_t first=count%(1+SubmitIbWords)?size_t(NativeAdrenoSubmitHoldWords):0;   /* armHold's packet */
        for(count=0;count<first;++count)framed[count]=words[count];
        /* open: the CP may leave what comes now. apart: it was so since the threads last waited for each other, and BV can be ahead. */
        bool open=false,apart=false;
        for(size_t ib=0,at=first;at<job.word_count;++ib) {
            const bool leave=is(job.leave,ib),sync=is(job.begins,ib) && (leave || apart);
            count+=ring.between(framed+count,(open && (sync || !leave)?NativeAdrenoRingStop:0u)|(sync?NativeAdrenoRingSync:0u)|
                                             (leave && (sync || !open)?NativeAdrenoRingStart:0u));
            apart=leave || (apart && !sync);
            open=leave;
            for(size_t end=at+1+SubmitIbWords;at<end;)framed[count++]=words[at++];
        }
        if(open)count+=ring.between(framed+count,NativeAdrenoRingStop);
        words=framed;
    }
    const IOReturn status=ring.submitFramed(words,count,&given,job.source,barrier,job.fence);
    if(status && ring.lastSubmitted()!=number) {   /* it is not in the ring */
        line_.waiting(job.sequence);
        job.cache_barrier=barrier;   /* mixed() does not say it again */
        return status;
    }
    job.placed=true;job.ring=uint8_t(on);job.number=number;job.turn=turns_[on];
    /* Whose job this is, for a page fault's attribution (rangesInFlight): kept after the job retires. */
    history_[on][number%NativeAdrenoSubmitHistory]=uint64_t(number)|uint64_t(job.queue/NativeAdrenoSubmitRangeQueues)<<32|uint64_t(1)<<63;
    history_context_[on][number%NativeAdrenoSubmitHistory]=job.context;
    return status;
}
/* A ring that fails says so itself (A830Rings::failed), and the recovery that follows places what is left. */
void NativeAdrenoSubmit::placeLocked()
{
    if(!attached_ || halted_ || stopping_ || poisoned_)return;
    IOReturn status=kIOReturnSuccess;
    bool placed=false;
    while(!status) {                                   /* a job placed can be what another waits for */
        Job *best=nullptr;
        unsigned on=NotYet;
        /* The desktop's, then what needs a ring, the program that has had the least first, and only then more for the rings that have
         * work, for one that always got more would never be free. */
        const auto kind=[](unsigned to) {return to==FreeRing?1:to==A830Rings::Desktop?0:2;};
        for(auto &job:jobs_) {
            if(!waiting(job) || job.cancelled || !job.fence)continue;
            const unsigned ring=ringForLocked(job);
            if(ring==NotYet)continue;
            bool sooner=!best;
            if(!sooner) {
                if(kind(ring)!=kind(on))sooner=kind(ring)<kind(on);
                else if(ring==FreeRing && usedLocked(job)!=usedLocked(*best))sooner=usedLocked(job)<usedLocked(*best);
                else sooner=older(job,*best);
            }
            if(sooner) {best=&job;on=ring;}
        }
        if(!best)break;
        if(on==FreeRing) {
            if((on=freeRingLocked())==NotYet)break;
            /* What the ring's last process had is its own from here on. */
            for(const auto &job:jobs_)if(job.active && job.ring==on)noteUsedLocked(job);
            ++turns_[on];
            rings_->enter(on,usedLocked(*best));
            charged_[on]=rings_->used(on);
        }
        status=emitLocked(*best,on);                   /* Busy: a full ring, and its next completion places more */
        placed|=best->placed;
    }
    if(placed && locks_.placed)locks_.placed(locks_.cookie);
}
void NativeAdrenoSubmit::place()
{
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    placeLocked();
}
IOReturn NativeAdrenoSubmit::wait(uint32_t fence,const NativeAdrenoRingClock *clock,uint32_t timeout_us,const NativeAdrenoStatus *owner)
{
    const uint64_t began=clock && clock->now_us?clock->now_us(clock->cookie):0;
    for(;;) {
        {
            NativeAdrenoSubmitGuard retire(this,NativeAdrenoSubmitLockRetire);
            NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
            if(owner && owner->contextLost())return NativeAdrenoReturnNotResponding;
            if(!attached_ || poisoned_)return kIOReturnNotReady;
            Job *const job=findLocked(fence,owner);
            if(!job && !line_.issuedFence(fence))return kIOReturnBadArgument;
            const uint64_t sequence=job?job->sequence:sequenceOf(fence);
            /* The owner's own job was given up, and somebody else's has its number by now. */
            if(job && owner && job->owner!=owner && discardedLocked(sequence,owner))return NativeAdrenoAbiFenceDiscarded;
            if(line_.passedAt(sequence)) {
                if(job) {
                    if(const IOReturn status=retireLocked(*job))return status;
                    placeLocked();
                }
                return discardedLocked(sequence,owner)?NativeAdrenoAbiFenceDiscarded:kIOReturnSuccess;
            }
            if(!timeout_us || !clock || !clock->now_us || clock->now_us(clock->cookie)-began>=timeout_us) {
                ++stats_.timeouts;
                return kIOReturnTimeout;
            }
        }
        /* The pause is the clock's (until the next GPU interrupt or a short sleep), with no lock held. */
        if(!clock->idle || clock->idle(clock->cookie)) {
            NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
            ++stats_.timeouts;
            return kIOReturnTimeout;
        }
    }
}
IOReturn NativeAdrenoSubmit::waitRange(uint32_t first,uint32_t count,const NativeAdrenoRingClock *clock,uint32_t timeout_us,uint32_t context)
{
    const uint64_t began=clock && clock->now_us?clock->now_us(clock->cookie):0;
    for(;;) {
        {
            NativeAdrenoSubmitGuard retire(this,NativeAdrenoSubmitLockRetire);
            NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
            if(!attached_ || poisoned_)return kIOReturnNotReady;
            const IOReturn swept=retireCompletedLocked();
            if(swept)return swept;
            if(!rangeOutstandingLocked(first,count,context))return kIOReturnSuccess;
            if(!clock || !clock->now_us || clock->now_us(clock->cookie)-began>=timeout_us) {
                ++stats_.timeouts;
                return kIOReturnTimeout;
            }
        }
        if(!clock->idle || clock->idle(clock->cookie)) {
            NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
            ++stats_.timeouts;
            return kIOReturnTimeout;
        }
    }
}
IOReturn NativeAdrenoSubmit::waitAll(const NativeAdrenoRingClock *clock,uint32_t timeout_us)
{
    return waitRange(0,UINT32_MAX,clock,timeout_us);
}
IOReturn NativeAdrenoSubmit::retireCompleted()
{
    NativeAdrenoSubmitGuard retire(this,NativeAdrenoSubmitLockRetire);
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    if(!attached_ || poisoned_)return kIOReturnNotReady;
    return retireCompletedLocked();
}
bool NativeAdrenoSubmit::beginSparseChange()
{
    NativeAdrenoSubmitGuard retire(this,NativeAdrenoSubmitLockRetire);
    NativeAdrenoSubmitGuard ring(this,NativeAdrenoSubmitLockRing);
    if(!attached_ || poisoned_ || sparse_change_ || retireCompletedLocked())return false;
    /* Retirement can drop Ring. Test both reserved and committed slots
     * after the sweep, in the same critical section that stops admission. */
    if(preparing_jobs_ || outstandingLocked())return false;
    sparse_change_=true;
    return true;
}
void NativeAdrenoSubmit::endSparseChange()
{
    NativeAdrenoSubmitGuard ring(this,NativeAdrenoSubmitLockRing);
    sparse_change_=false;
}
IOReturn NativeAdrenoSubmit::retireRangeSince(uint32_t first,uint32_t count,uint32_t context,uint64_t since,bool *blocked,uint64_t *newest)
{
    if(blocked)*blocked=true;
    if(newest)*newest=0;
    NativeAdrenoSubmitGuard retire(this,NativeAdrenoSubmitLockRetire);
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    if(!attached_ || poisoned_)return kIOReturnNotReady;
    /* One lock: the sweep, then the range's remaining jobs (halted: nothing retires, so the jobs keep the BO, as before). */
    const IOReturn swept=retireCompletedLocked();
    if(swept)return swept;
    bool outstanding=false;uint64_t top=0;
    for(const auto &job:jobs_) {
        if(!job.active || !(job.queue-first<count) || (context && job.context!=context))continue;
        if(job.sequence>top)top=job.sequence;
        /* A job without a fence (a poisoned commit) never completes: it keeps the BO and nothing can be waited for. */
        if(!since || job.sequence<=since)outstanding=true;
    }
    if(blocked)*blocked=outstanding;
    if(newest)*newest=top;
    return kIOReturnSuccess;
}
bool NativeAdrenoSubmit::issued(uint64_t fence) const
{
    return attached_ && fence<=UINT32_MAX && (line_.issuedFence(uint32_t(fence)) || line_.open(uint32_t(fence)));
}
bool NativeAdrenoSubmit::completed(uint32_t fence) const
{
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    return attached_ && !poisoned_ && line_.passed(fence) && !discardedLocked(sequenceOf(fence));
}
uint32_t NativeAdrenoSubmit::standing()
{
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    const Job *head=attached_?headLocked(rings_->current()):nullptr;
    return head?head->fence:0;
}
IOReturn NativeAdrenoSubmit::rangesInFlight(unsigned ring,uint32_t completed,uint32_t issued,NativeAdrenoRanges *ranges) const
{
    if(!ranges || ring>=A830Rings::Count)return kIOReturnBadArgument;
    *ranges=NativeAdrenoRanges{};
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    if(!attached_)return kIOReturnNotReady;
    if(!atOrAfter(issued,completed))return kIOReturnUnsupported;
    const uint32_t count=NativeAdrenoFenceDistance(completed,issued);
    if(count>NativeAdrenoSubmitHistory)return kIOReturnUnsupported;   /* also a completed fence past the issued one */
    uint32_t fence=completed;
    for(uint32_t i=0;i<count;++i) {
        fence=NativeAdrenoNextFence(fence);
        const uint64_t entry=history_[ring][fence%NativeAdrenoSubmitHistory];
        if(!(entry>>63) || uint32_t(entry)!=fence) {*ranges=NativeAdrenoRanges{};return kIOReturnUnsupported;}
        (void)ranges->add(uint32_t(entry>>32)&(NativeAdrenoSubmitRangeLimit-1));
    }
    return kIOReturnSuccess;
}
uint32_t NativeAdrenoSubmit::singleInFlightContext(unsigned ring,uint32_t completed,uint32_t issued,unsigned &range) const
{
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    if(!attached_ || ring>=A830Rings::Count || !atOrAfter(issued,completed))return 0;
    const uint32_t count=NativeAdrenoFenceDistance(completed,issued);
    if(!count || count>NativeAdrenoSubmitHistory)return 0;
    uint32_t context=0,fence=completed;
    for(uint32_t i=0;i<count;++i) {
        fence=NativeAdrenoNextFence(fence);
        const unsigned index=fence%NativeAdrenoSubmitHistory;
        const uint64_t entry=history_[ring][index];
        if(!(entry>>63) || uint32_t(entry)!=fence)return 0;
        const uint32_t owner=history_context_[ring][index];
        if(!owner || (i && owner!=context))return 0;
        context=owner;
        range=uint32_t(entry>>32)&(NativeAdrenoSubmitRangeLimit-1);
    }
    return context;
}
IOReturn NativeAdrenoSubmit::halt()
{
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    if(!attached_)return kIOReturnNotReady;
    ++recovery_epoch_;
    __atomic_store_n(&halted_,true,__ATOMIC_RELEASE);
    rings_->stop();
    return kIOReturnSuccess;
}
void NativeAdrenoSubmit::resume()
{
    NativeAdrenoSubmitGuard retire(this,NativeAdrenoSubmitLockRetire);
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    __atomic_store_n(&halted_,false,__ATOMIC_RELEASE);
    stopping_=false;
    if(attached_ && !poisoned_)(void)retireCompletedLocked();
}
/* The rest of its queue may be as bad, and everybody would wait for each of them. The program's other queues go on. */
void NativeAdrenoSubmit::skipQueueLocked(const Job &culprit)
{
    for(auto &job:jobs_)if(job.active && job.queue==culprit.queue && sameProgram(job,culprit))job.cancelled=true;
}
IOReturn NativeAdrenoSubmit::rewind(bool blame,NativeAdrenoSubmitRewind *out,uint32_t faulted)
{
    if(!out)return kIOReturnBadArgument;
    *out={};
    NativeAdrenoSubmitGuard retire(this,NativeAdrenoSubmitLockRetire);
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    if(!attached_)return kIOReturnNotReady;
    advanceSurfaceEpochLocked();
    /* What the GPU was done with. halt() keeps the rest where it is. */
    for(auto &job:jobs_)if(!poisoned_ && job.active && line_.passedAt(job.sequence)) {
        if(!retireLocked(job))++out->retired;
    }
    if(poisoned_) {
        for(auto &job:jobs_)if(job.active) {job.placed=false;++out->skipped;(void)discardLocked(job);}
        line_.settle();
        const bool left=outstandingLocked();
        poisoned_=left;
        return kIOReturnIOError;
    }
    line_.settle();
    Job *const head=headLocked(rings_->current());
    struct {uint32_t context=0,queue=0;} culprit;      /* what of it the rest is compared with: a Job is too large for the stack */
    if(head && (blame || head->stood || (faulted && head->fence==faulted))) {
        culprit.context=head->context;culprit.queue=head->queue;
        out->culprit_fence=head->fence;out->culprit_context=head->context;
        out->culprit_range=head->queue/NativeAdrenoSubmitRangeQueues;out->culprit_queue=head->queue%NativeAdrenoSubmitRangeQueues;
        skipQueueLocked(*head);
        for(const auto &job:jobs_)out->skipped+=job.active && job.queue==culprit.queue && sameProgram(job,culprit);
    } else if(head) {
        head->stood=true;
        if(!head->cancelled) {out->rerun=head->fence;++stats_.reruns;}
    }
    for(auto &job:jobs_) {
        if(!running(job))continue;
        line_.waiting(job.sequence);
        job.placed=false;
        if(job.cancelled)continue;
        ++stats_.replayed;
        ++(out->culprit_fence && sameProgram(job,culprit)?out->siblings:out->others);
    }
    stats_.skipped+=out->skipped;
    /* Nothing is placed yet; the culprit's fence and those behind it are over now. */
    return retireCompletedLocked();
}
bool NativeAdrenoSubmit::tick()
{
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    if(!attached_ || halted_ || poisoned_)return true;
    if(stopping_)return false;
    const unsigned current=rings_->current();
    bool alone=true;
    const Job *left=nullptr;
    for(unsigned ring=0;ring<A830Rings::Count;++ring) {
        const Job *head=headLocked(ring);
        alone&=ring==current?head && head->fence==ticked_[ring]:!head;
        if(ring==current)left=head;
        ticked_[ring]=head?head->fence:0;
    }
    if(!alone)return true;
    if((stopping_=left->cancelled))return false;
    uint32_t nop[2]={},number=0;
    (void)AdrenoPM4Type7(A8XX_PM4_CP_NOP,1,nop);
    const unsigned other=current==A830Rings::Desktop?1:unsigned(A830Rings::Desktop);
    NativeAdrenoRing &ring=(*rings_)[other];
    if(const uint64_t fence=line_.issue()) {
        line_.placed(fence,other,NativeAdrenoNextFence(ring.lastSubmitted()));
        if(ring.submitFramed(nop,2,&number,NativeAdrenoRingSourceKernel,false,uint32_t(fence)) && !number)line_.done(fence);
    }
    return true;
}
bool NativeAdrenoSubmit::cancelContext(uint32_t context)
{
    if(!context)return false;
    NativeAdrenoSubmitGuard retire(this,NativeAdrenoSubmitLockRetire);
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    if(!cancelContextLocked(context))return false;
    /* Those that have not begun are over at once; one on a ring can have passed since. */
    if(!poisoned_)(void)retireCompletedLocked();
    for(const auto &job:jobs_)if(job.active && job.context==context)return true;
    return false;
}
bool NativeAdrenoSubmit::cancelContextLocked(uint32_t context)
{
    bool cancelled=false;
    for(auto &job:jobs_)if(job.active && job.context==context) {
        job.cancelled=true;cancelled=true;
    }
    return cancelled;
}
bool NativeAdrenoSubmit::hasCancelledJobs()
{
    NativeAdrenoSubmitGuard retire(this,NativeAdrenoSubmitLockRetire);
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    if(!stopping_)return false;
    /* It can finish before the recovery's thread asks. */
    if(!poisoned_)(void)retireCompletedLocked();
    for(const auto &job:jobs_)if(job.active && job.cancelled)return true;
    stopping_=false;
    placeLocked();
    return false;
}
IOReturn NativeAdrenoSubmit::armHold(const NativeAdrenoRanges &ranges)
{
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    if(!attached_)return kIOReturnNotReady;
    if(ranges && (*rings_)[A830Rings::Desktop].memptrsBytes()<NativeAdrenoSubmitHoldOffset+4)return kIOReturnUnsupported;
    hold_ranges_=ranges;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoSubmit::attachReplayStore(uint32_t *words,size_t count)
{
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    if(sparse_change_ || preparing_jobs_ || outstandingLocked())return kIOReturnBusy;
    if(words && count<NativeAdrenoSubmitReplayStoreWords)return kIOReturnBadArgument;
    store_=words;
    return kIOReturnSuccess;
}
NativeAdrenoRanges NativeAdrenoSubmit::holdArmed() const
{
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    return hold_ranges_;
}
uint32_t NativeAdrenoSubmit::heldFence() const
{
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    return held_fence_;
}
