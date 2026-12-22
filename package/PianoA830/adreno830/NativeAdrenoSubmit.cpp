/* SPDX-License-Identifier: MIT */
#include "NativeAdrenoSubmit.h"
#include "NativeAdrenoABI.h"
#include "NativeAdrenoFenceSeq.h"
#include "NativeAdrenoSurfaceFence.h"
#include "A830Regs.h"
#include "AdrenoPM4.h"
#include "Adreno830Status.h"
#include <IOKit/IOLib.h>

/* CP_INDIRECT_BUFFER is opcode 0x3f with a 3-word payload: 64-bit GPU address and IB_SIZE in dwords (bits 0..19), exactly as the
 * pinned adreno_pm4.xml domain states and Linux msm_gem_submit.c converts the userspace byte size. */
enum : uint32_t {SubmitIndirectBuffer=0x3f,SubmitIbWords=3,SubmitMaxBuffers=(uint32_t)NativeAdrenoSubmitMaxBuffers,
    SubmitMaxIbBytes=0xfffffu*4u,
    /* UniXNU-piano (2026-11-22): the hold packet, CP_WAIT_TIMESTAMP (0x14, A7XX-; adreno_pm4.xml: dword 0 = 0 is TS_WAIT_GE_32B on RAM,
     * "wait for the value at the address to be >= SRC_0", signed), the packet the ring's own context entry and framed fence use. */
    SubmitWaitTimestamp=0x14,
    /* Ring words a replay keeps free beyond the jobs and the gap (the restart's CP_ME_INIT and secure-mode packets). */
    SubmitReplayMarginWords=256,SubmitCancelledWords=2};
static_assert(NativeAdrenoSubmitJobWords>=SubmitMaxBuffers*(1+SubmitIbWords)+NativeAdrenoSubmitHoldWords,"a job's words");
static_assert(NativeAdrenoSubmitJobs==NativeAdrenoSubmitRanges+NativeAdrenoSubmitSharedJobs &&
              NativeAdrenoSubmitRanges<=sizeof(NativeAdrenoRangeMask)*8,
              "one reserved job slot per client range, the rest shared");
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
class BlockCommits {
    bool &halted_;
    bool previous_;
public:
    explicit BlockCommits(bool &halted):halted_(halted),previous_(__atomic_exchange_n(&halted,true,__ATOMIC_ACQ_REL)) {}
    ~BlockCommits() {__atomic_store_n(&halted_,previous_,__ATOMIC_RELEASE);}
};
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
uint32_t NativeAdrenoSubmit::completedValue() const
{
    /* memptrs + 4, the BR fence the CACHE_CLEAN timestamp writes (ARCHITECTURE 4.13.1): Normal-NC on both sides, so an acquire load
     * is the whole read; it orders this CPU's later accesses after the fence it saw. */
    const volatile uint32_t *memptrs=ring_?ring_->memptrs():nullptr;
    return memptrs?__atomic_load_n(const_cast<const uint32_t *>(&memptrs[1]),__ATOMIC_ACQUIRE):0;
}
NativeAdrenoRingFence NativeAdrenoSubmit::state(uint32_t fence,uint32_t *observed) const
{
    const uint32_t value=completedValue();
    if(observed)*observed=value;
    if(!ring_ || !ring_->issuedFence(fence))return NativeAdrenoRingFenceArgument;
    return atOrAfter(value,fence)?NativeAdrenoRingFenceComplete:NativeAdrenoRingFenceTimeout;
}
NativeAdrenoSubmit::Job *NativeAdrenoSubmit::findLocked(uint32_t fence)
{
    if(fence)for(auto &job:jobs_)if(job.active && job.fence==fence)return &job;
    return nullptr;
}
NativeAdrenoSubmit::Job *NativeAdrenoSubmit::slotLocked(uint32_t range)
{
    if(!jobs_[range].occupied())return &jobs_[range];
    /* Admission control (ARCHITECTURE 4.17, 5.4): the render server's range takes the shared slots oldest first; another range only
     * the external window's (gpu-gap B, extSharedLocked). */
    if(range)return extSharedLocked(range);
    for(uint32_t i=NativeAdrenoSubmitRanges;i<NativeAdrenoSubmitJobs;++i)if(!jobs_[i].occupied())return &jobs_[i];
    return nullptr;
}
/* gpu-gap B (machdep.piano_gpu_ext_inflight=N, 20261130-ui-perf/ANALYSIS.md; ext-inflight-6, 2026-12-13): an external range's
 * jobs past its reserved one, in the newest N - 1 shared slots (the ones the render server's admission reaches last), newest first.
 * Reached only with the range's reserved job active. The range's own jobs are counted over the whole external window (the newest
 * NativeAdrenoSubmitExtSharedJobs slots, whatever N is now, so a lowered N waits for the jobs admitted before it): with N in flight
 * the next submission gets Busy (the caller waits for its oldest fence), as does one that finds its window's slots taken by other
 * ranges. N = 2 looks at the newest shared slot alone: exactly the second-job admission before. 0/1: no shared slot for any range.
 * N above NativeAdrenoSubmitMaxExtInflight counts as it. One in-order ring: the fences, the completion order, the back-pressure and
 * a recovery's replay are as before. */
NativeAdrenoSubmit::Job *NativeAdrenoSubmit::extSharedLocked(uint32_t range)
{
    uint32_t limit=__atomic_load_n(&adreno830_ext_inflight,__ATOMIC_RELAXED);
    if(limit>NativeAdrenoSubmitMaxExtInflight)limit=NativeAdrenoSubmitMaxExtInflight;
    if(limit<2)return nullptr;
    uint32_t own=1;   /* jobs_[range] */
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
    size_t pending=0;
    for(size_t i=0;i<count;++i)
        if(vm_->retireJobAfterCompletion(handles[i],fence))handles[pending++]=handles[i];
    return pending;
}
IOReturn NativeAdrenoSubmit::releaseLocked(Job &job)
{
    // Retire owns the job until this finishes. Its slot stays active, so a
    // concurrent submit cannot reuse it and its pins still protect the BOs.
    uint64_t *handles=job.extended?job.extended->data():job.handles;
    unlock(NativeAdrenoSubmitLockRing);
    const size_t pending=releaseReferences(handles,job.count,job.fence);
    lock(NativeAdrenoSubmitLockRing);
    stats_.references_retired+=job.count-pending;
    job.count=uint32_t(pending);
    if(pending)return poison();
    if(job.extended) {
        recycleHandlesLocked(job.extended);
        job.extended=nullptr;
    }
    job.active=false;job.count=0;job.fence=0;job.queue=0;job.word_count=0;job.context=0;job.source=0;job.kept=job.cancelled=false;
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
IOReturn NativeAdrenoSubmit::discardLocked(Job &job,DiscardedFences *&episode)
{
    if(job.fence) {
        const uint64_t issued=ring_->issuedSequence();
        const uint64_t sequence=issued-uint32_t(issued-job.fence);
        if(!episode) {
            /* A reset can leave interleaved discarded and replayed fences. Keep exact holes below
             * the recovery watermark, even if the caller re-waits after another recovery. */
            if(issued>INT32_MAX)clearDiscardedLocked(issued-INT32_MAX);
            episode=static_cast<DiscardedFences *>(IOMallocZero(sizeof(*episode)));
            if(!episode)return poison();   /* never reopen with a discarded fence that can look complete */
            episode->older=discarded_;
            episode->oldest=episode->newest=sequence;
            discarded_=episode;
        }
        if(sequence<episode->oldest)episode->oldest=sequence;
        if(sequence>episode->newest)episode->newest=sequence;
        if(sequence>newest_discarded_)newest_discarded_=sequence;
        episode->fences[episode->count++]=job.fence;
    }
    return releaseLocked(job);
}
bool NativeAdrenoSubmit::discardedLocked(uint32_t fence) const
{
    if(!discarded_)return false;
    const uint64_t issued=ring_->issuedSequence();
    const uint64_t sequence=issued-uint32_t(issued-fence);
    // Fences are unique across the shared ring, including different
    // connections. Newer jobs take the usual completion path.
    if(sequence>newest_discarded_)return false;
    for(auto *entry=discarded_;entry;entry=entry->older) {
        if(sequence<entry->oldest || sequence>entry->newest)continue;
        for(uint32_t i=0;i<entry->count;++i)if(entry->fences[i]==fence)return true;
    }
    return false;
}
IOReturn NativeAdrenoSubmit::retireCompletedLocked()
{
    if(halted_)return kIOReturnSuccess;   /* plan/replay owns retirement while S6 resets the timestamps */
    /* One read of the fence decides every job: the ring completes in order. */
    const uint32_t observed=completedValue();
    for(auto &job:jobs_) {
        if(!job.active || !job.fence || !atOrAfter(observed,job.fence))continue;
        const IOReturn status=releaseLocked(job);
        if(status)return status;
        ++stats_.completed;
    }
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoSubmit::attach(NativeAdrenoVm *vm,NativeAdrenoRing *ring)
{
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    if(attached_ || poisoned_ || vm_ || ring_)return kIOReturnBusy;
    if(!vm || !ring || vm->poisoned() || ring->poisoned())return kIOReturnBadArgument;
    vm_=vm;ring_=ring;attached_=true;stats_={};
    clearDiscardedLocked(UINT64_MAX);
    newest_discarded_=0;
    for(auto &job:jobs_) {job.active=false;job.count=0;job.fence=0;job.queue=0;job.word_count=0;job.context=0;job.source=0;job.kept=job.cancelled=false;}
    for(auto &entry:history_)entry=0;
    hold_ranges_=0;held_fence_=0;plan_=NativeAdrenoSubmitPlan{};
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoSubmit::detach()
{
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    if(poisoned_ || preparing_jobs_ || outstandingLocked())return kIOReturnBusy;
    if(!attached_)return kIOReturnNotReady;
    attached_=false;vm_=nullptr;ring_=nullptr;return kIOReturnSuccess;
}
IOReturn NativeAdrenoSubmit::attachLocks(const NativeAdrenoSubmitLocks *locks)
{
    /* No lock is held here: the hooks change only while nothing can be using them (no job outstanding, before publication). */
    if(preparing_jobs_ || outstandingLocked())return kIOReturnBusy;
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
    if(!attached_ || halted_ || poisoned_ || ring_->poisoned() || !atOrAfter(completedValue(),ring_->lastSubmitted()))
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
IOReturn NativeAdrenoSubmit::checkAdmissionLocked(uint32_t range,const NativeAdrenoStatus *owner)
{
    if(owner && owner->contextLost())return NativeAdrenoReturnNotResponding;
    if(!attached_ || poisoned_)return kIOReturnNotReady;
    if(!halted_ && (!owner || !owner->recoveryPending()))return kIOReturnSuccess;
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
    for(;held<handle_count;++held) {
        const IOReturn status=vm_->holdJob(handles[held]);
        if(status)return SUBMIT_REFUSE(Other,status);
    }
    const IOReturn status=vm_->cleanForSubmission(&maintained);
    return status?SUBMIT_REFUSE(Other,status):kIOReturnSuccess;
}
IOReturn NativeAdrenoSubmit::submit(const NativeAdrenoSubmitBuffer *buffers,size_t count,uint32_t queue,uint32_t *fence,
    uint32_t *retry_fence,uint32_t context,uint32_t source
#ifdef ADRENO830_MACOS
    ,NativeAdrenoSubmitRefusal *refusal
#endif
    ,const NativeAdrenoStatus *owner,NativeAdrenoSubmitScope scope,const SurfaceWrites *writes,const Pins *pins)
{
    if(!fence)return SUBMIT_REFUSE(Other,kIOReturnBadArgument);
    *fence=0;
    if(retry_fence)*retry_fence=0;
    if(!buffers || !count || count>SubmitMaxBuffers)return SUBMIT_REFUSE(Count,kIOReturnBadArgument);
    const uint32_t range=queue/NativeAdrenoSubmitRangeQueues;
    if(range>=NativeAdrenoSubmitRanges)return SUBMIT_REFUSE(Queue,kIOReturnBadArgument);
    NativeAdrenoSubmitGuard ring_lock(this,NativeAdrenoSubmitLockRing);
    IOReturn status=checkAdmissionLocked(range,owner);
    if(status)return SUBMIT_REFUSE(QueueFull,status);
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
            ++stats_.busy;
            return SUBMIT_REFUSE(QueueFull,kIOReturnBusy);
        }
    }

    // A reserved slot owns its inline scratch while VM validation and holds
    // run without Ring. It is invisible to fence retirement and replay.
    job->preparing=true;
    job->queue=queue;
    ++preparing_jobs_;
    const uint64_t epoch=recovery_epoch_;
    uint64_t *handles=pins?pins->handles:job->handles;
    size_t handle_count=pins?pins->count:0,held=0;
    bool maintained=false;
    ring_lock.unlock();
    status=prepareJob(buffers,count,handles,handle_count,held,maintained,pins!=nullptr
#ifdef ADRENO830_MACOS
        ,refusal
#endif
    );
    ring_lock.lock();
    stats_.references_held+=held;

    const auto finishPreparation=[&] {
        job->preparing=false;
        --preparing_jobs_;
    };
    const auto keepHandles=[&](size_t kept,uint32_t value) {
        job->fence=value;job->count=uint32_t(kept);job->active=true;
        job->context=context;job->source=source;
        if(pins && pins->storage) {
            job->extended=pins->storage;
            pins->storage=nullptr;
        } else if(pins) {
            for(size_t i=0;i<kept;++i)job->handles[i]=handles[i];
        }
        finishPreparation();
    };
    const auto rollback=[&](IOReturn result) {
        ring_lock.unlock();
        const size_t remaining=releaseReferences(handles,held);
        ring_lock.lock();
        stats_.references_retired+=held-remaining;
        if(!remaining) {
            finishPreparation();
            return result;
        }
        keepHandles(remaining,0);
        ++stats_.poisoned_jobs;
        return poison();
    };
    // A display lease is acquired under Ring, including for BOs reachable
    // through a scoped IB but omitted from its explicit access declarations.
    // Preparation itself is Busy only for a lease, which may have ended since.
    const bool lease=vm_->requestDisplayRetire(scope.start,scope.bytes) || status==kIOReturnBusy;
    if(lease && (!status || status==kIOReturnBusy)) {
        ++stats_.retries;
        return SUBMIT_REFUSE(QueueFull,rollback(NativeAdrenoSubmitRetry));
    }
    if(status)return rollback(status);
    status=checkAdmissionLocked(range,owner);
    if(status)return SUBMIT_REFUSE(QueueFull,rollback(status));
    if(epoch!=recovery_epoch_) {
        ++stats_.retries;
        return SUBMIT_REFUSE(QueueFull,rollback(NativeAdrenoSubmitRetry));
    }
    uint32_t *words=scratch_words_;size_t word_count=0;
    static_assert(sizeof(scratch_words_)/sizeof(scratch_words_[0])>=SubmitMaxBuffers*(1+SubmitIbWords)+NativeAdrenoSubmitHoldWords,
                  "ring words");
    /* UniXNU-piano (test only, armHold): a held range's submission starts with the wait nothing ever satisfies. */
    const bool hold=(hold_ranges_&NativeAdrenoRangeBit(range))!=0;
    if(hold) {
        const uint64_t at=ring_->memptrsIova()+NativeAdrenoSubmitHoldOffset;
        (void)AdrenoPM4Type7(SubmitWaitTimestamp,4,&words[0]);
        words[1]=0;words[2]=(uint32_t)at;words[3]=(uint32_t)(at>>32);words[4]=1;
        word_count=NativeAdrenoSubmitHoldWords;
    }
    for(size_t i=0;i<count;++i) {
        const auto &buffer=buffers[i];
        (void)AdrenoPM4Type7(SubmitIndirectBuffer,SubmitIbWords,&words[word_count++]);
        words[word_count++]=uint32_t(buffer.iova);
        words[word_count++]=uint32_t(buffer.iova>>32);
        words[word_count++]=uint32_t(buffer.bytes/4);
    }
    const auto *gate=pins?pins->gate:nullptr;
    uint32_t ignored_retry=0;
    if(gate && !gate->reserve(gate->cookie,retry_fence?*retry_fence:ignored_retry)) {
        ++stats_.retries;
        return SUBMIT_REFUSE(QueueFull,rollback(NativeAdrenoSubmitRetry));
    }
    ring_->useContext(context);
    uint32_t value=0;
    status=ring_->submitFramed(words,word_count,&value,source,maintained);
    if(status==kIOReturnBusy) {
        if(!rangeOutstandingLocked(range*NativeAdrenoSubmitRangeQueues,NativeAdrenoSubmitRangeQueues)) {
            const uint32_t done=completedValue(),newest=ring_->lastSubmitted();
            if(retry_fence)*retry_fence=atOrAfter(done,newest)?newest:NativeAdrenoNextFence(done);
            ++stats_.retries;
            status=NativeAdrenoSubmitRetry;
        } else {
            ++stats_.busy;
        }
        if(gate)gate->finish(gate->cookie,0,status==NativeAdrenoSubmitRetry);
        return SUBMIT_REFUSE(QueueFull,rollback(status));
    }
    if(status) {
        if(gate)gate->finish(gate->cookie,0,false);
        if(!ring_->poisoned())return SUBMIT_REFUSE(Other,rollback(status));
        /* A poisoned ring may already have consumed the WPTR write. Keep its
         * references through reset, with no fence so it cannot replay. */
        keepHandles(held,0);
        ++stats_.poisoned_jobs;
        return SUBMIT_REFUSE(Other,poison());
    }
    keepHandles(held,value);
    /* The packets as the ring got them, for a recovery's replay (2 KiB at most, into the replay store; the ring copied them already). */
    job->word_count=(uint32_t)word_count;job->context=context;job->source=source;job->kept=store_!=nullptr;job->cache_barrier=maintained;
    if(store_) {uint32_t *kept=keptWords(*job);for(size_t i=0;i<word_count;++i)kept[i]=words[i];}
    if(hold) {hold_ranges_=0;held_fence_=value;++stats_.holds;}
    /* Whose job this fence is, for a page fault's attribution (rangesInFlight): kept after the job retires. */
    history_[value%NativeAdrenoSubmitHistory]=uint64_t(value)|uint64_t(range)<<32|uint64_t(1)<<63;
    history_context_[value%NativeAdrenoSubmitHistory]=context;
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
    /* Publish the display write record before another submit or recovery can acquire this ring's lock. The entries are
     * page keys and fence values only. Their lifetime does not extend the lifetime of any import or VM mapping. */
    if(writes)writes->table->record(writes->pages,writes->count,writes->complete,value);
    *fence=value;
    if(gate)gate->finish(gate->cookie,value,false);
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoSubmit::wait(uint32_t fence,const NativeAdrenoRingClock *clock,uint32_t timeout_us,const NativeAdrenoStatus *owner)
{
    const uint64_t began=clock && clock->now_us?clock->now_us(clock->cookie):0;
    for(;;) {
        {
            NativeAdrenoSubmitGuard retire(this,NativeAdrenoSubmitLockRetire);
            NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
            if(owner && owner->contextLost())return NativeAdrenoReturnNotResponding;
            if(halted_)return kIOReturnTimeout;   /* S6 may be reseeding the shared fence */
            if(!attached_ || poisoned_)return kIOReturnNotReady;
            const NativeAdrenoRingFence result=state(fence,nullptr);
            if(result==NativeAdrenoRingFenceArgument)return kIOReturnBadArgument;
            if(discardedLocked(fence))return NativeAdrenoAbiFenceDiscarded;
            if(result==NativeAdrenoRingFenceComplete) {
                if(Job *job=findLocked(fence)) {
                    const IOReturn status=releaseLocked(*job);
                    if(status)return status;
                    ++stats_.completed;
                }
                return kIOReturnSuccess;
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
IOReturn NativeAdrenoSubmit::retireRangeSince(uint32_t first,uint32_t count,uint32_t context,uint32_t since,bool *blocked,uint32_t *newest)
{
    if(blocked)*blocked=true;
    if(newest)*newest=0;
    NativeAdrenoSubmitGuard retire(this,NativeAdrenoSubmitLockRetire);
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    if(!attached_ || poisoned_)return kIOReturnNotReady;
    /* One lock: the sweep, then the range's remaining jobs (halted: nothing retires, so the jobs keep the BO, as before). */
    const IOReturn swept=retireCompletedLocked();
    if(swept)return swept;
    bool outstanding=false;uint32_t top=0;
    for(const auto &job:jobs_) {
        if(!job.active || !(job.queue-first<count) || (context && job.context!=context))continue;
        if(job.fence && (!top || atOrAfter(job.fence,top)))top=job.fence;
        /* A job without a fence (a poisoned commit) never completes: it keeps the BO and nothing can be waited for. */
        if(!since || !job.fence || atOrAfter(since,job.fence))outstanding=true;
    }
    if(blocked)*blocked=outstanding;
    if(newest)*newest=top;
    return kIOReturnSuccess;
}
bool NativeAdrenoSubmit::issued(uint64_t fence) const
{
    return attached_ && ring_ && fence<=UINT32_MAX && ring_->issuedFence(uint32_t(fence));
}
bool NativeAdrenoSubmit::completed(uint32_t fence) const
{
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    return attached_ && !halted_ && !poisoned_ && state(fence,nullptr)==NativeAdrenoRingFenceComplete && !discardedLocked(fence);
}
uint32_t NativeAdrenoSubmit::lastSubmitted() const
{
    return attached_ && ring_?ring_->lastSubmitted():0;
}
IOReturn NativeAdrenoSubmit::rangesInFlight(uint32_t completed,uint32_t issued,NativeAdrenoRangeMask *ranges) const
{
    if(!ranges)return kIOReturnBadArgument;
    *ranges=0;
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    if(!attached_)return kIOReturnNotReady;
    if(!atOrAfter(issued,completed))return kIOReturnUnsupported;
    const uint32_t count=NativeAdrenoFenceDistance(completed,issued);
    if(count>NativeAdrenoSubmitHistory)return kIOReturnUnsupported;   /* also a completed fence past the issued one */
    NativeAdrenoRangeMask mask=0;
    uint32_t fence=completed;
    for(uint32_t i=0;i<count;++i) {
        fence=NativeAdrenoNextFence(fence);
        const uint64_t entry=history_[fence%NativeAdrenoSubmitHistory];
        if(!(entry>>63) || uint32_t(entry)!=fence)return kIOReturnUnsupported;
        mask|=NativeAdrenoRangeBit(uint32_t(entry>>32)&(NativeAdrenoSubmitRanges-1));
    }
    *ranges=mask;
    return kIOReturnSuccess;
}
uint32_t NativeAdrenoSubmit::singleInFlightContext(uint32_t completed,uint32_t issued,unsigned &range) const
{
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    if(!attached_ || !atOrAfter(issued,completed))return 0;
    const uint32_t count=NativeAdrenoFenceDistance(completed,issued);
    if(!count || count>NativeAdrenoSubmitHistory)return 0;
    uint32_t context=0,fence=completed;
    for(uint32_t i=0;i<count;++i) {
        fence=NativeAdrenoNextFence(fence);
        const unsigned index=fence%NativeAdrenoSubmitHistory;
        const uint64_t entry=history_[index];
        if(!(entry>>63) || uint32_t(entry)!=fence)return 0;
        const uint32_t owner=history_context_[index];
        if(!owner || (i && owner!=context))return 0;
        context=owner;
        range=uint32_t(entry>>32)&(NativeAdrenoSubmitRanges-1);
    }
    return context;
}
IOReturn NativeAdrenoSubmit::halt(NativeAdrenoRangeMask *ranges_in_flight,uint32_t *oldest_range)
{
    if(ranges_in_flight)*ranges_in_flight=0;
    if(oldest_range)*oldest_range=UINT32_MAX;
    NativeAdrenoSubmitGuard retire(this,NativeAdrenoSubmitLockRetire);
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    if(!attached_)return kIOReturnNotReady;
    /* Jobs the CP already passed are not lost: retire them first (a poisoned object has nothing to retire safely). */
    if(!poisoned_)(void)retireCompletedLocked();
    ++recovery_epoch_;
    __atomic_store_n(&halted_,true,__ATOMIC_RELEASE);
    NativeAdrenoRangeMask ranges=0;
    uint32_t oldest=UINT32_MAX,distance=UINT32_MAX;
    const uint32_t done=completedValue();
    for(const auto &job:jobs_) {
        if(!job.active)continue;
        ranges|=NativeAdrenoRangeBit(job.queue/NativeAdrenoSubmitRangeQueues);
        /* Fences are sequence numbers: the job the CP stands in is the one nearest after the completed fence. A job the CP already
         * passed (a poisoned object retires nothing) and a poisoned commit's job (fence 0, never issued) are not in flight on the CP:
         * never chosen, and with no other job there is no culprit. */
        if(!job.fence || atOrAfter(done,job.fence))continue;
        const uint32_t ahead=job.fence-done;
        if(ahead<distance) {distance=ahead;oldest=job.queue/NativeAdrenoSubmitRangeQueues;}
    }
    if(ranges_in_flight)*ranges_in_flight=ranges;
    if(oldest_range)*oldest_range=oldest;
    return kIOReturnSuccess;
}
void NativeAdrenoSubmit::resume()
{
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    __atomic_store_n(&halted_,false,__ATOMIC_RELEASE);
}
IOReturn NativeAdrenoSubmit::dropAllLocked(NativeAdrenoRangeMask *ranges,DiscardedFences *&episode)
{
    for(auto &job:jobs_) {
        if(!job.active)continue;
        *ranges|=NativeAdrenoRangeBit(job.queue/NativeAdrenoSubmitRangeQueues);
        const IOReturn status=discardLocked(job,episode);
        if(status)return status;
        ++stats_.abandoned;
    }
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoSubmit::recover(NativeAdrenoRangeMask *abandoned_ranges)
{
    if(abandoned_ranges)*abandoned_ranges=0;
    NativeAdrenoSubmitGuard retire(this,NativeAdrenoSubmitLockRetire);
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    if(!attached_)return kIOReturnNotReady;
    BlockCommits block(halted_);
    ++recovery_epoch_;
    advanceSurfaceEpochLocked();
    NativeAdrenoRangeMask ranges=0;
    DiscardedFences *episode=nullptr;
    const IOReturn result=dropAllLocked(&ranges,episode);
    plan_=NativeAdrenoSubmitPlan{};
    if(abandoned_ranges)*abandoned_ranges=ranges;
    if(result)return poison();
    poisoned_=false;
    return kIOReturnSuccess;
}
bool NativeAdrenoSubmit::cancelContext(uint32_t context)
{
    if(!context)return false;
    NativeAdrenoSubmitGuard retire(this,NativeAdrenoSubmitLockRetire);
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    /* The fence can pass after the closing client stops waiting. */
    if(!poisoned_)(void)retireCompletedLocked();
    return cancelContextLocked(context);
}
bool NativeAdrenoSubmit::cancelContextLocked(uint32_t context)
{
    bool cancelled=false;
    for(auto &job:jobs_)if(job.active && job.context==context) {
        job.cancelled=true;cancelled=true;
    }
    return cancelled;
}
bool NativeAdrenoSubmit::cancelFaultedContext(uint32_t context,uint32_t completed,uint32_t issued,NativeAdrenoStatus &status)
{
    if(!context || !issued || !atOrAfter(issued,NativeAdrenoNextFence(completed)))return false;
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    if(!attached_ || halted_ || poisoned_ || status.contextLost() || status.recoveryPending() ||
       completedValue()!=completed)return false;
    for(const auto &job:jobs_) {
        if(!job.active || job.cancelled || job.context!=context || !job.fence ||
           atOrAfter(completed,job.fence) || !atOrAfter(issued,job.fence))continue;
        status.pauseForRecovery();
        return cancelContextLocked(context);
    }
    return false;
}
bool NativeAdrenoSubmit::hasCancelledJobs()
{
    NativeAdrenoSubmitGuard retire(this,NativeAdrenoSubmitLockRetire);
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    /* A cancelled job can finish before the recovery worker checks it. */
    if(!poisoned_)(void)retireCompletedLocked();
    for(const auto &job:jobs_)if(job.active && job.cancelled)return true;
    return false;
}
uint32_t NativeAdrenoSubmit::orderLocked(uint32_t from,uint8_t *order) const
{
    /* Insertion by distance from `from` (at most NativeAdrenoSubmitJobs jobs; fences are sequence numbers). */
    uint32_t n=0;
    for(uint32_t i=0;i<NativeAdrenoSubmitJobs;++i) {
        const Job &job=jobs_[i];
        if(!job.active || !job.fence || atOrAfter(from,job.fence))continue;
        const uint32_t ahead=job.fence-from;
        uint32_t at=n++;
        while(at && jobs_[order[at-1]].fence-from>ahead) {order[at]=order[at-1];--at;}
        order[at]=uint8_t(i);
    }
    return n;
}
IOReturn NativeAdrenoSubmit::plan(bool charge,NativeAdrenoSubmitPlan *out,uint32_t faulted_fence)
{
    if(!out)return kIOReturnBadArgument;
    NativeAdrenoSubmitPlan p{};
    p.culprit_range=UINT32_MAX;
    NativeAdrenoSubmitGuard retire(this,NativeAdrenoSubmitLockRetire);
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    if(!attached_) {*out=p;return kIOReturnNotReady;}
    BlockCommits block(halted_);
    ++recovery_epoch_;
    p.done=completedValue();p.issued=ring_->lastSubmitted();
    /* The GPU stopped: the jobs the CP passed completed (a poisoned object retires nothing: it falls back below). */
    if(!poisoned_)
        for(auto &job:jobs_) {
            if(!job.active || !job.fence || !atOrAfter(p.done,job.fence))continue;
            if(releaseLocked(job))break;   /* poisons: the fallback below */
            ++stats_.completed;++p.retired;
        }
    static_assert(NativeAdrenoSubmitJobs<=256,"job slot fits in a byte");
    uint8_t order[NativeAdrenoSubmitJobs];
    const uint32_t n=poisoned_?0:orderLocked(p.done,order);
    // If the fence moved between the snapshot and DMA stop, the fault observation cannot name the new head.
    // Keep this an exact discarded fence, so later work from the same live connection can still complete.
    if(n && faulted_fence==NativeAdrenoNextFence(p.done) && jobs_[order[0]].fence==faulted_fence)
        jobs_[order[0]].cancelled=true;
    /* The culprit, for a client's cause only: the job the CP stood in, the one right after the completed fence (the one ring runs in
     * order); never a job the CP passed, never a kernel fence (then the plan falls back). */
    // A close can cancel the job after a watchdog report. The stopped CP still identifies its owner.
    if(charge && n && jobs_[order[0]].fence==NativeAdrenoNextFence(p.done)) {
        p.culprit_range=jobs_[order[0]].queue/NativeAdrenoSubmitRangeQueues;
        p.culprit_fence=jobs_[order[0]].fence;
        p.culprit_context=jobs_[order[0]].context;
        /* Keep the original fence sequence, but never run another IB owned by the lost device. */
        for(uint32_t i=1;i<n;++i) {
            Job &later=jobs_[order[i]];
            if(p.culprit_context && later.context==p.culprit_context)later.cancelled=true;
        }
    }
    const uint32_t skip=p.culprit_fence?1u:0u;
    if(poisoned_)p.fallback=NativeAdrenoSubmitFallbackPoisoned;
    /* Every fence in (done, issued] must be a job of this object: the replayed jobs complete them, the last one the newest. */
    else if(!atOrAfter(p.issued,p.done) || NativeAdrenoFenceDistance(p.done,p.issued)!=n)p.fallback=NativeAdrenoSubmitFallbackGap;
    else {
        for(uint32_t i=skip;i<n;++i)if(!jobs_[order[i]].kept && !jobs_[order[i]].cancelled)p.fallback=NativeAdrenoSubmitFallbackNoStore;
    }
    if(!p.fallback) {
        /* The words the replay writes: as the ring frames them, a context entry for the first job and at each change of context
         * (and the CP-side timing's words when the ring carries it: NativeAdrenoRing::timingWords). */
        uint64_t words=0;
        uint32_t context=0;
        for(uint32_t i=skip;i<n;++i) {
            const Job &job=jobs_[order[i]];
            const bool reset=i==skip || job.context!=context;
            context=job.context;
            words+=NativeAdrenoRing::framedWords(job.cancelled?SubmitCancelledWords:job.word_count,reset,
                                                !context || (!job.cancelled && job.cache_barrier))+ring_->timingWords();
        }
        if(words+NativeAdrenoRingGapWords+SubmitReplayMarginWords>ring_->ringBytes()/4)p.fallback=NativeAdrenoSubmitFallbackRoom;
        else p.replay_words=uint32_t(words);
    }
    if(p.fallback) {
        /* The behaviour before: the CP restarts at the newest fence, every job in flight fails and its range is faulted. */
        p.mode=NativeAdrenoSubmitPlanFailAll;p.restart=p.issued;
        for(const auto &job:jobs_)
            if(job.active) {
                if(!job.cancelled)p.fault_ranges|=NativeAdrenoRangeBit(job.queue/NativeAdrenoSubmitRangeQueues);
                ++p.failed;
            }
        ++stats_.fallbacks;
    } else {
        p.mode=NativeAdrenoSubmitPlanReplay;
        p.restart=p.culprit_fence?p.culprit_fence:p.done;
        if(p.culprit_fence) {p.fault_ranges=NativeAdrenoRangeBit(p.culprit_range);p.failed=1;}
        for(uint32_t i=skip;i<n;++i) {
            const Job &job=jobs_[order[i]];
            if(job.cancelled) {++p.failed;continue;}
            const uint32_t range=job.queue/NativeAdrenoSubmitRangeQueues;
            p.replay_ranges|=NativeAdrenoRangeBit(range);
            if(p.replay_count[range]<UINT8_MAX)++p.replay_count[range];
            ++p.replay_jobs;
            if(!p.first_replay)p.first_replay=job.fence;
            p.last_replay=job.fence;
        }
    }
    plan_=p;
    *out=p;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoSubmit::replay(uint32_t *replayed)
{
    if(replayed)*replayed=0;
    NativeAdrenoSubmitGuard retire(this,NativeAdrenoSubmitLockRetire);
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    if(!attached_)return kIOReturnNotReady;
    BlockCommits block(halted_);
    ++recovery_epoch_;
    advanceSurfaceEpochLocked();
    const NativeAdrenoSubmitPlan p=plan_;
    plan_=NativeAdrenoSubmitPlan{};
    DiscardedFences *episode=nullptr;
    if(p.mode!=NativeAdrenoSubmitPlanReplay) {
        /* FailAll, or no plan: recover()'s drop (the CP restarted at the newest fence). */
        NativeAdrenoRangeMask ranges=0;
        const IOReturn result=dropAllLocked(&ranges,episode);
        if(result)return poison();
        poisoned_=false;
        return kIOReturnSuccess;
    }
    /* The CP restarted at p.restart: the culprit's job (at it) is done for, its references go; no other job ran yet. */
    for(auto &job:jobs_) {
        if(!job.active || !job.fence || !atOrAfter(p.restart,job.fence))continue;
        const IOReturn status=discardLocked(job,episode);
        if(status)return status;   /* poisoned */
        ++stats_.skipped;
    }
    static_assert(NativeAdrenoSubmitJobs<=256,"job slot fits in a byte");
    uint8_t order[NativeAdrenoSubmitJobs];
    const uint32_t n=orderLocked(p.restart,order);
    uint32_t after=p.restart;
    for(uint32_t i=0;i<n;++i) {
        Job &job=jobs_[order[i]];
        ring_->useContext(job.context);
        if(job.cancelled) {
            /* Keep both pipe timestamps in order, including a dead job at the tail. The restarted CP never sees its IBs. */
            uint32_t nop[SubmitCancelledWords]={};
            (void)AdrenoPM4Type7(A8XX_PM4_CP_NOP,1,&nop[0]);
            const uint32_t fence=job.fence;
            IOReturn status=discardLocked(job,episode);
            if(!status)status=ring_->replayFramed(nop,SubmitCancelledWords,fence,after,NativeAdrenoRingSourceKernel);
            if(status)return poison();
            after=fence;
            ++stats_.abandoned;
            continue;
        }
        if(!job.kept) {poisoned_=true;return kIOReturnNotReady;}   /* the plan saw every one kept; a store detached since */
        const IOReturn status=ring_->replayFramed(keptWords(job),job.word_count,job.fence,after,job.source,job.cache_barrier);
        if(status) {poisoned_=true;return status;}   /* the device is lost then (A830Recovery) */
        after=job.fence;
        ++stats_.replayed;
        if(replayed)++*replayed;
    }
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoSubmit::armHold(NativeAdrenoRangeMask ranges)
{
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    if(!attached_)return kIOReturnNotReady;
    if(ranges && ring_->memptrsBytes()<NativeAdrenoSubmitHoldOffset+4)return kIOReturnUnsupported;
    hold_ranges_=ranges;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoSubmit::attachReplayStore(uint32_t *words,size_t count)
{
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    if(preparing_jobs_ || outstandingLocked())return kIOReturnBusy;
    if(words && count<NativeAdrenoSubmitReplayStoreWords)return kIOReturnBadArgument;
    store_=words;
    return kIOReturnSuccess;
}
NativeAdrenoRangeMask NativeAdrenoSubmit::holdArmed() const
{
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    return hold_ranges_;
}
uint32_t NativeAdrenoSubmit::heldFence() const
{
    NativeAdrenoSubmitGuard guard(this,NativeAdrenoSubmitLockRing);
    return held_fence_;
}
