/* SPDX-License-Identifier: MIT */
/* UniXNU-piano (2026-12-22, W-006): a CPU lock of an IOSurface waits for the GPU jobs that write it.
 *
 * IOSurface has one mechanism for this, the device cache (IOSurface 403, IOGPUFamily 163; notes in host-checks 20261217-display/
 * rea-1222/ANALYSIS-sched-early-final-1222.md). The GPU driver attaches one cache per surface with a control function and makes it
 * the surface's current cache whenever it submits a write. IOSurfaceLock, in any process, finds a current cache, clears it and
 * calls the control function to wait. A read lock of a surface without a current cache does not wait at all.
 *
 * Here: BoImport names the surface, the import holds the cache until BoFree, Submit raises the surface's fences and makes the cache
 * current, and the control function waits for the fence it finds. Because of this, user space may report a command buffer as
 * scheduled as soon as its last Submit returned.
 *
 * Making the cache current also moves the surface's seeds (IOSurfaceGetSeed), by which a client that keeps what it made of a surface (Core
 * Animation, Core Image, a video preview, our display) learns that the pixels changed. The system's own driver moves the seed once for
 * each command buffer that writes the surface, when it is scheduled, and for none that reads it (measured on an M5 Pro, macOS 27.2:
 * render, blit and compute). So a job that names the surface as written does it even when the cache is current already: else the first of
 * several frames drawn without a CPU lock between them would be the last one such a client sees. A job that only may have written it
 * makes the cache current for the locker and no more: a program that just reads a surface in such jobs must not see it change.
 *
 * The same control function signals a shared event once the writes so far are over (IOSurfaceSignalEvent). Core Animation presents by
 * it: on a display that presents on finish every CAMetalDrawable has such an event, and present waits for its listener. An event that
 * is accepted and never signalled is a frame that never appears.
 *
 * Why no write is missed: Submit stores the fence, then looks at the surface's current cache; the locker clears the current cache,
 * then loads the fence (a full barrier between the two steps on both sides). Either the locker sees the new fence, or Submit sees
 * the cleared cache and makes it current again for the next locker. A lock that began before Submit returned has no order with it.
 *
 * The record of a surface also carries its part in the display's scanout (W-220, NativeAdrenoScanout.h): the render server asks here
 * whether the display is the reader of what it hands over.
 *
 * This header is free of IOKit: the fences, the wait and the interface to the user client core. NativeAdrenoSurfaceSync.cpp talks to
 * IOSurface; the publish shell supplies the waiter. */
#ifndef NATIVE_ADRENO_SURFACE_SYNC_H
#define NATIVE_ADRENO_SURFACE_SYNC_H
#include "NativeAdrenoGpuBudget.h"
#include <IOKit/IOTypes.h>
#include <stdint.h>

/* What a job does with a surface it holds. MayWrite: it did not say (no complete manifest), and its mapping lets it write. */
enum class NativeAdrenoSurfaceUse : uint8_t {Reads,MayWrite,Writes};

/* What the user client core calls, under its connection's lock. A surface is an opaque reference from attach() to detach(). */
struct NativeAdrenoSurfaceOps {
    /* The surface with this IOSurfaceID as `task` sees it. bytes: the import's, for the frame ledger's line. */
    IOReturn (*attach)(uint32_t surface_id,uint64_t bytes,void *task,void **surface);
    /* An import is about to wire (promised: wired again) the surface's pages, and no longer does. They are the same pages for every
     * connection, so they are charged to the budget while any import has them, for the first. False: the budget refused. */
    bool (*wire)(void *surface,uint64_t bytes,NativeAdrenoGpuBudget *budget,NativeAdrenoGpuBudget::For payer,bool promised);
    void (*unwire)(void *surface);
    /* A job with this fence was issued and uses the surface: Writes once per cache, before any Reads. Before the Submit that issued it returns. source: the
     * connection's (NativeAdrenoUserClient::source()), 0: nothing for the frame ledger (a job without a complete manifest, or a surface
     * another process than the render server only holds). */
    void (*submitted)(void *surface,uint32_t fence,NativeAdrenoSurfaceUse use,uint32_t source);
    void (*detach)(void *surface);
    /* The newest job that writes the surface, for a job that uses it: jobs of different programs run in any order. 0: none. */
    uint32_t (*writer)(void *surface);
};

/* The newest job that writes a surface and the newest that uses it in any way; 0: none. Every connection that imported the surface
 * shares them. A job begins after the newest writer of each surface it uses, so with the newest write every write is over. Zero bytes
 * are the empty state. */
struct NativeAdrenoSurfaceFences {
    uint32_t write,use;

    /* Two connections can issue in one order and get here in the other, so the newer fence stays. A value further ahead than any
     * such race is left from before the sequence wrapped. */
    static constexpr uint32_t RaceWindow=1u<<24;
    static void raise(uint32_t *slot,uint32_t fence)
    {
        uint32_t old=__atomic_load_n(slot,__ATOMIC_RELAXED);
        while(!(old && old-fence<RaceWindow) &&
              !__atomic_compare_exchange_n(slot,&old,fence,true,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED)) {}
    }
    void submitted(uint32_t fence,bool writes)
    {
        raise(&use,fence);
        if(writes)raise(&write,fence);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);   /* before the caller looks at the surface's current cache */
    }
    /* The fence a locker waits for: a reader needs the writes, a writer everything. The locker cleared the current cache before. */
    uint32_t pending(bool reader) const
    {
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        return __atomic_load_n(reader?&write:&use,__ATOMIC_ACQUIRE);
    }
};

/* Where a job stands. Resetting: a recovery is in progress; it reseeds the completed fence before it replays jobs, so the number
 * says nothing until the reset is over. */
enum class NativeAdrenoSurfaceJob : uint8_t {done,running,resetting,lost};

/* One look at the job, valid across recoveries (epoch: pianodisplay::Epoch, odd during a reset). The epoch is read before and after:
 * a reset stores the restart value of the completed fence long before it replays the jobs that must still pass it. After a loss
 * that no recovery is working on, nothing will pass and nothing is written any more. passed(fence,&over): this job alone, whatever
 * the others do; false when that cannot be said. */
template<class Epoch,class Recovering,class Lost,class Passed>
NativeAdrenoSurfaceJob NativeAdrenoSurfaceLook(uint32_t fence,const Epoch &epoch,Recovering recovering,Lost lost,Passed passed)
{
    using J=NativeAdrenoSurfaceJob;
    const auto before=epoch.read();
    if(recovering())return J::resetting;
    if(lost())return J::lost;
    bool over=false;
    if((before&1u) || !passed(fence,&over))return J::resetting;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if(before!=epoch.read() || recovering())return J::resetting;
    return over?J::done:J::running;
}

/* What the recovery takes for progress: a reset began or ended, a fence passed, the command processor moved (A830Fence::progress). */
struct NativeAdrenoSurfaceProgress {
    uint64_t epoch;
    uint32_t completed,moved;
    bool operator==(const NativeAdrenoSurfaceProgress &o) const {return epoch==o.epoch && completed==o.completed && moved==o.moved;}
};

struct NativeAdrenoSurfaceStalled {
    uint32_t surface_id,fence;
    int writer;             /* the process that last submitted a write to the surface */
    uint64_t stuck_us;      /* since the GPU last got on */
    bool released;
};

struct NativeAdrenoSurfaceWaiter {
    NativeAdrenoSurfaceJob (*look)(uint32_t fence);
    NativeAdrenoSurfaceProgress (*progress)(void);
    /* Sleep until the job's state may have changed, at most some milliseconds. Never ended by a signal: the other lockers of the
     * surface sleep in IOSurface until this wait is over and then trust it. */
    void (*sleep)(uint32_t fence,NativeAdrenoSurfaceJob seen);
    uint64_t (*now_us)(void);
    void (*stalled)(const NativeAdrenoSurfaceStalled &);
};

/* The system's own wait has no limit: its GPU's restart ends it. So does ours: what a hang costs is over after it, and the GPU gets on
 * with the rest or is lost, which ends the wait too. These bounds are for a recovery that does neither: 5 s without any progress are
 * reported, and after 10 s the lock is given to the caller rather than hang the process for good.
 * Slow work never gets there. */
enum : uint64_t {NativeAdrenoSurfaceStallReportUs=5000000,NativeAdrenoSurfaceStallReleaseUs=10000000};

/* The clock of one wait. */
class NativeAdrenoSurfacePatience {
    const NativeAdrenoSurfaceWaiter &waiter_;
    NativeAdrenoSurfaceProgress seen_;
    uint64_t since_;
    bool reported_=false;
public:
    explicit NativeAdrenoSurfacePatience(const NativeAdrenoSurfaceWaiter &waiter)
        : waiter_(waiter),seen_(waiter.progress()),since_(waiter.now_us()) {}
    bool reported() const {return reported_;}
    /* The job is not over yet. True: stop waiting for it. */
    bool over(uint32_t surface_id,uint32_t fence,int writer)
    {
        const auto progress=waiter_.progress();
        const uint64_t now=waiter_.now_us(),stuck=now-since_;
        if(!(progress==seen_)) {seen_=progress;since_=now;return false;}
        const bool release=stuck>=NativeAdrenoSurfaceStallReleaseUs;
        if(release || (stuck>=NativeAdrenoSurfaceStallReportUs && !reported_)) {
            reported_=true;
            waiter_.stalled({surface_id,fence,writer,stuck,release});
        }
        return release;
    }
};

struct NativeAdrenoSurfaceWaited {
    uint64_t us;
    bool stalled,released;
};

/* Waits for `fence` alone: jobs submitted meanwhile do not extend it. */
inline NativeAdrenoSurfaceWaited NativeAdrenoSurfaceWait(const NativeAdrenoSurfaceWaiter &waiter,uint32_t surface_id,uint32_t fence,int writer)
{
    if(!fence)return {};
    const uint64_t began=waiter.now_us();
    NativeAdrenoSurfacePatience patience(waiter);
    bool released=false;
    for(;;) {
        const auto seen=waiter.look(fence);
        if(seen==NativeAdrenoSurfaceJob::done || seen==NativeAdrenoSurfaceJob::lost)break;
        if((released=patience.over(surface_id,fence,writer)))break;
        waiter.sleep(fence,seen);
    }
    return {waiter.now_us()-began,patience.reported(),released};
}

/* Since boot (machdep.piano_surface_sync). waits: locks that found a job to wait for; the rest of the locks cost nothing. */
struct NativeAdrenoSurfaceSyncStats {
    uint64_t attached,refused,detached;   /* imports that named a surface, those refused, those freed */
    uint64_t made_current;                /* times a job made a cache current: at least one for each surface a job names as written */
    uint64_t locks,waits,waited_us,longest_us,stalls,released;
    uint64_t events,events_waited;        /* shared events to signal, those whose job was still running */
};

/* NativeAdrenoSurfaceSync.cpp. Once. root: IOSurfaceRoot, looked up at the first import. accelerator: the IORegistryEntry that names
 * this GPU to IOSurface, the one MTLDevice.registryID identifies; it and the waiter live as long as the system. */
class IOSurfaceRoot;
IOReturn NativeAdrenoSurfaceSyncStart(void *accelerator,IOSurfaceRoot *(*root)(void),const NativeAdrenoSurfaceWaiter *waiter);
extern const NativeAdrenoSurfaceOps native_adreno_surface_ops;
/* The display driver admitted a swap that puts this IOSurface on the lane (NativeAdrenoScanout::admit); the caller keeps the surface.
 * nullptr: the lane's chain ended (NativeAdrenoScanout::end). */
void NativeAdrenoSurfaceScanout(void *surface,uint32_t lane);
/* The calling process hands over what it drew into the surface with this IOSurfaceID as `task` sees it. *shown: to the display
 * (NativeAdrenoScanout::handOver). NotFound: no such surface, or no connection imported it. */
IOReturn NativeAdrenoSurfaceShown(uint32_t surface_id,void *task,bool *shown);
/* The IOSurface with this IOSurfaceID as `task` sees it, with a reference; nullptr: none, or no accelerator yet. */
void *NativeAdrenoSurfaceLookUp(uint32_t surface_id,void *task);
extern "C" void native_adreno_surface_sync_stats(NativeAdrenoSurfaceSyncStats *out);
#endif
