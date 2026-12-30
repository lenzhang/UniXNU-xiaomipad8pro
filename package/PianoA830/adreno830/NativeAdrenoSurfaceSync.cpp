/* SPDX-License-Identifier: MIT */
/* The IOSurface side of NativeAdrenoSurfaceSync.h: one device cache per surface, as the system's own GPU family driver attaches it.
 *
 * Lock order: connection lock, gLock, the surface's lock (inside IOSurface). The control function never takes gLock: its last call
 * (DeviceCacheFree) arrives with the surface's lock held. gEventLock is taken alone, and no event is signalled under it. */
#include "NativeAdrenoSurfaceSync.h"
#include "NativeAdrenoFrameLedger.h"
#include "NativeAdrenoRing.h"
#include "NativeAdrenoScanout.h"
#include "A830Sched.h"
#include <IOKit/IOLib.h>

/* The calls into com.apple.iokit.IOSurface, non-virtual; tooling/k27/build-native-piano-a830.sh checks that they resolve. */
struct task;
extern "C" int proc_selfpid(void);
class IOSurface;
class IOSurfaceSharedEvent {
public:
    void signalCompleted(unsigned long long value);
    void retain() const;
    void release() const;
};
class IOSurfaceDeviceCache {
public:
    typedef void (*Control)(void *accelerator,IOSurfaceDeviceCache *,unsigned int operation,unsigned long long,unsigned long long);
    void setControlFunc(void *object,Control);
    unsigned int setCurrent();
    void processorDataUpdated(bool);
    void release() const;
};
class IOSurface {
public:
    IOSurfaceDeviceCache *deviceCacheForAccelerator(void *accelerator,unsigned int accelerator_id,unsigned int plane);
    IOSurfaceDeviceCache *getCurrentDeviceCache() const;
    void release() const;
};
class IOSurfaceRoot {
public:
    IOSurface *lookupSurface(unsigned int surface_id,task *);
    unsigned int generateUniqueAcceleratorID(void *);
};

namespace {
/* IOSurface calls through this pointer with the type discriminator of its own declaration of the function. */
#if __has_feature(ptrauth_calls)
static_assert(__builtin_ptrauth_type_discriminator(IOSurfaceDeviceCache::Control)==0xf8d7,"IOSurfaceDeviceCache control function type");
#endif
enum : unsigned int {DeviceCacheWait=2,DeviceCacheAccelRelease=3,DeviceCacheFree=4,DeviceCacheSignalEvent=9};
enum : size_t {ControlObjectOffset=0x20};   /* where setControlFunc keeps the object; its caller reads it back there */

struct Record {
    NativeAdrenoSurfaceFences fences;
    IOSurface *surface;     /* the cache holds the reference */
    uint32_t surface_id;
    int writer;             /* proc_selfpid() of the last Submit that writes it */
    NativeAdrenoScanoutUse scanout;   /* gLock */
    NativeAdrenoFrameSurface frames;  /* atomic */
    struct {uint32_t imports;NativeAdrenoGpuBudget::For payer;uint64_t bytes;NativeAdrenoGpuBudget *budget;} wired;   /* gLock */
};

/* DeviceCacheSignalEvent's argument. IOSurface returns `status` to the caller and sets an error there first. */
struct EventRequest {
    uint64_t operation,value;
    IOSurfaceSharedEvent *event;
    IOReturn status;
};
static_assert(offsetof(EventRequest,event)==0x10 && offsetof(EventRequest,status)==0x18);

/* An event that waits for a job. It outlives the surface. */
struct PendingEvent {
    PendingEvent *next;
    IOSurfaceSharedEvent *event;   /* retained */
    uint64_t value;
    uint32_t fence,surface_id;
    int writer;
};

IOLock *gLock;              /* gRoot, gAcceleratorId, the control object of a new cache, gScanout */
void *gAccelerator;
IOSurfaceRoot *gRoot;
IOSurfaceRoot *(*gFindRoot)(void);
unsigned int gAcceleratorId;
NativeAdrenoScanout gScanout;
const NativeAdrenoSurfaceWaiter *gWaiter;
NativeAdrenoSurfaceSyncStats gStats;
IOLock *gEventLock;         /* gEvents */
PendingEvent *gEvents;
A830Call *gEventCall;       /* signalEvents() */

void count(uint64_t &counter,uint64_t by=1) {__atomic_add_fetch(&counter,by,__ATOMIC_RELAXED);}

Record *recordOf(const IOSurfaceDeviceCache *cache)
{
    void *object;
    memcpy(&object,reinterpret_cast<const uint8_t *>(cache)+ControlObjectOffset,sizeof object);
    return static_cast<Record *>(object);
}

bool over(uint32_t fence)
{
    if(!fence)return true;
    const auto job=gWaiter->look(fence);
    return job==NativeAdrenoSurfaceJob::done || job==NativeAdrenoSurfaceJob::lost;
}

/* Signals the events whose jobs are over, or all of them. Returns a copy of the one with the oldest job left; fence 0: none. */
PendingEvent settleEvents(bool all)
{
    PendingEvent *ready=nullptr,oldest{};
    IOLockLock(gEventLock);
    for(PendingEvent **at=&gEvents;*at;) {
        PendingEvent *one=*at;
        if(all || over(one->fence)) {*at=one->next;one->next=ready;ready=one;continue;}
        if(!oldest.fence || int32_t(one->fence-oldest.fence)<0)oldest=*one;
        at=&one->next;
    }
    IOLockUnlock(gEventLock);
    while(ready) {
        PendingEvent *one=ready;
        ready=one->next;
        one->event->signalCompleted(one->value);
        one->event->release();
        IODelete(one,PendingEvent,1);
    }
    return oldest;
}

/* The thread call: runs while an event waits. A request made meanwhile runs it again. */
void signalEvents(void *,void *)
{
    NativeAdrenoSurfacePatience patience(*gWaiter);
    bool release=false;
    for(;;) {
        const PendingEvent oldest=settleEvents(release);
        if(!oldest.fence)break;
        release=patience.over(oldest.surface_id,oldest.fence,oldest.writer);
        if(release)count(gStats.released);
        else gWaiter->sleep(oldest.fence,gWaiter->look(oldest.fence));
    }
    if(patience.reported())count(gStats.stalls);
}

/* Signals the event when the writes submitted so far are over; does not wait. After an error the caller presents without waiting. */
IOReturn signalAfterWrites(const Record *record,const EventRequest &request)
{
    if(request.operation)return kIOReturnUnsupported;
    count(gStats.events);
    const uint32_t fence=record->fences.pending(true);
    if(over(fence)) {
        request.event->signalCompleted(request.value);
        return kIOReturnSuccess;
    }
    PendingEvent *one=IONew(PendingEvent,1);
    if(!one)return kIOReturnNoMemory;
    request.event->retain();
    *one={nullptr,request.event,request.value,fence,record->surface_id,__atomic_load_n(&record->writer,__ATOMIC_RELAXED)};
    count(gStats.events_waited);
    IOLockLock(gEventLock);
    one->next=gEvents;gEvents=one;
    IOLockUnlock(gEventLock);
    a830CallEnter(gEventCall);
    return kIOReturnSuccess;
}

/* A CPU lock of the surface or an event to signal after its writes (any process, any thread), without the surface's lock but for
 * DeviceCacheFree. The other operations concern a copy of the pixels in device memory; there is none here, the GPU works on the
 * surface's own pages. */
void control(void *,IOSurfaceDeviceCache *cache,unsigned int operation,unsigned long long argument,unsigned long long)
{
    Record *record=recordOf(cache);
    switch(operation) {
    case DeviceCacheWait: {
        const uint32_t fence=record->fences.pending(argument!=0);   /* 1: a read lock */
        const bool running=fence && gWaiter->look(fence)!=NativeAdrenoSurfaceJob::done;
        count(gStats.locks);
        if(!running)return;
        const auto waited=NativeAdrenoSurfaceWait(*gWaiter,record->surface_id,fence,__atomic_load_n(&record->writer,__ATOMIC_RELAXED));
        count(gStats.waits);count(gStats.waited_us,waited.us);
        uint64_t longest=__atomic_load_n(&gStats.longest_us,__ATOMIC_RELAXED);
        while(waited.us>longest &&
              !__atomic_compare_exchange_n(&gStats.longest_us,&longest,waited.us,true,__ATOMIC_RELAXED,__ATOMIC_RELAXED)) {}
        if(waited.stalled)count(gStats.stalls);
        if(waited.released)count(gStats.released);
        return;
    }
    case DeviceCacheSignalEvent: {
        auto *request=reinterpret_cast<EventRequest *>(argument);
        request->status=signalAfterWrites(record,*request);
        return;
    }
    case DeviceCacheAccelRelease:   /* the reference IOSurface took for this call */
        cache->release();
        return;
    case DeviceCacheFree:
        native_adreno_frame_ledger.freed(record->frames);
        IODelete(record,Record,1);
        return;
    default:return;
    }
}

/* gLock held. The one control object of a new cache. */
IOReturn install(IOSurfaceDeviceCache *cache,IOSurface *surface,uint32_t surface_id,uint64_t bytes)
{
    if(recordOf(cache))return kIOReturnSuccess;
    Record *record=IONew(Record,1);
    if(!record)return kIOReturnNoMemory;
    *record={{0,0},surface,surface_id,0,{},{0,nullptr,surface_id,uint32_t(bytes>>12)},{}};
    cache->setControlFunc(record,control);
    if(recordOf(cache)==record)return kIOReturnSuccess;
    cache->setControlFunc(nullptr,nullptr);
    IODelete(record,Record,1);
    IOLog("PianoA830: IOSurface keeps a device cache's control object elsewhere; surface imports refused\n");
    return kIOReturnUnsupported;
}

IOReturn attach(uint32_t surface_id,uint64_t bytes,void *task_,void **out)
{
    *out=nullptr;
    if(!__atomic_load_n(&gLock,__ATOMIC_ACQUIRE))return kIOReturnNotReady;
    IOLockLock(gLock);
    if(!gRoot && (gRoot=gFindRoot()))gAcceleratorId=gRoot->generateUniqueAcceleratorID(gAccelerator);
    IOSurface *surface=gRoot?gRoot->lookupSurface(surface_id,static_cast<task *>(task_)):nullptr;
    IOSurfaceDeviceCache *cache=surface?surface->deviceCacheForAccelerator(gAccelerator,gAcceleratorId,0):nullptr;
    IOReturn status=cache?install(cache,surface,surface_id,bytes):surface?kIOReturnNoMemory:gRoot?kIOReturnNotFound:kIOReturnNotReady;
    IOLockUnlock(gLock);
    if(status && cache) {cache->release();cache=nullptr;}
    if(surface)surface->release();   /* the cache keeps it */
    count(status?gStats.refused:gStats.attached);
    *out=cache;
    return status;
}

/* gLock held. Calls use(record) for the surface's record while a connection imports it; whether there is one. */
template<class Use> bool withRecord(IOSurface *surface,Use use)
{
    IOSurfaceDeviceCache *cache=surface->deviceCacheForAccelerator(gAccelerator,gAcceleratorId,0);
    if(!cache)return false;
    Record *record=recordOf(cache);   /* none: IOSurface made the cache for this call */
    if(record)use(*record);
    cache->release();
    return record!=nullptr;
}

/* These steps of a write have their own frames: a Submit that only reads surfaces does not save registers for them. */
__attribute__((noinline)) void writtenScanout(NativeAdrenoScanoutUse &use,bool same_writer)
{
    IOLockLock(gLock);
    gScanout.wrote(use,same_writer);
    IOLockUnlock(gLock);
}
__attribute__((noinline)) void makeCurrent(IOSurfaceDeviceCache *cache)
{
    cache->setCurrent();
    /* The pixels are in the surface's own memory. Without this a current cache means they are not, and IOSurface would empty that
     * memory when the surface becomes volatile. */
    cache->processorDataUpdated(false);
    count(gStats.made_current);
}
__attribute__((noinline)) void written(IOSurfaceDeviceCache *cache,Record *record,uint32_t fence,bool named,uint32_t source)
{
    const int self=proc_selfpid();
    const int last=__atomic_exchange_n(&record->writer,self,__ATOMIC_RELAXED);
    if(record->scanout.used())writtenScanout(record->scanout,!last || last==self);
    /* Becoming current moves the surface's seeds: once for each job that names it as written (NativeAdrenoSurfaceSync.h). A job that names
     * it twice (two planes, two imports) is one write. */
    const bool moves=named && __atomic_load_n(&record->fences.write,__ATOMIC_RELAXED)!=fence;
    record->fences.submitted(fence,true);
    if(moves || record->surface->getCurrentDeviceCache()!=cache)makeCurrent(cache);
    if(!source)return;
    /* The connection mount() marked is the reader (NativeAdrenoUserClient::setRenderServer): an app that reads its own surface is not. */
    if((source&NativeAdrenoRingSourceMask)==NativeAdrenoRingSourceRender)native_adreno_frame_ledger.covered(record->frames,fence);
    else native_adreno_frame_ledger.wrote(record->frames,source>>NativeAdrenoRingRowShift,fence);
}
/* A job holds many surfaces and writes one or two: holding one stays without a stack frame. */
void submitted(void *surface,uint32_t fence,NativeAdrenoSurfaceUse use,uint32_t source)
{
    auto *cache=static_cast<IOSurfaceDeviceCache *>(surface);
    Record *record=recordOf(cache);
    using Use=NativeAdrenoSurfaceUse;
    /* Nothing is left to say of a surface that this job has already named as written. */
    if(use==Use::Writes || (use==Use::MayWrite && __atomic_load_n(&record->fences.write,__ATOMIC_RELAXED)!=fence)) {
        written(cache,record,fence,use==Use::Writes,source);
        return;
    }
    record->fences.submitted(fence,false);
    if(source)native_adreno_frame_ledger.read(record->frames,fence);
}

bool wire(void *surface,uint64_t bytes,NativeAdrenoGpuBudget *budget,NativeAdrenoGpuBudget::For payer,bool promised)
{
    auto &wired=recordOf(static_cast<IOSurfaceDeviceCache *>(surface))->wired;
    IOLockLock(gLock);
    if(!wired.imports) {wired.payer=payer;wired.budget=budget;}
    const uint64_t more=bytes>wired.bytes?bytes-wired.bytes:0;   /* an import can be of a part of the surface */
    const bool ok=!more || promised || wired.budget->charge(more,wired.payer);
    if(more && promised)wired.budget->restore(more,wired.payer);
    if(ok) {++wired.imports;wired.bytes+=more;}
    IOLockUnlock(gLock);
    return ok;
}
void unwire(void *surface)
{
    auto &wired=recordOf(static_cast<IOSurfaceDeviceCache *>(surface))->wired;
    IOLockLock(gLock);
    if(!--wired.imports) {wired.budget->give(wired.bytes,wired.payer);wired.bytes=0;}
    IOLockUnlock(gLock);
}

void detach(void *surface)
{
    static_cast<IOSurfaceDeviceCache *>(surface)->release();
    count(gStats.detached);
}
uint32_t writer(void *surface) {return recordOf(static_cast<IOSurfaceDeviceCache *>(surface))->fences.pending(true);}
}

const NativeAdrenoSurfaceOps native_adreno_surface_ops={attach,wire,unwire,submitted,detach,writer};

void NativeAdrenoSurfaceScanout(void *surface,uint32_t lane)
{
    if(!__atomic_load_n(&gLock,__ATOMIC_ACQUIRE))return;
    if(surface)native_adreno_frame_ledger.admitted(lane);
    IOLockLock(gLock);
    if(!surface)gScanout.end(lane);
    else if(!gRoot || !withRecord(static_cast<IOSurface *>(surface),[lane](Record &record) {gScanout.admit(lane,&record.scanout);}))
        gScanout.admit(lane,nullptr);
    IOLockUnlock(gLock);
}

IOReturn NativeAdrenoSurfaceShown(uint32_t surface_id,void *task_,bool *shown)
{
    *shown=false;
    if(!__atomic_load_n(&gLock,__ATOMIC_ACQUIRE))return kIOReturnNotReady;
    IOLockLock(gLock);
    IOSurface *surface=gRoot?gRoot->lookupSurface(surface_id,static_cast<task *>(task_)):nullptr;
    const bool known=surface && withRecord(surface,[shown](Record &record) {
        const int writer=__atomic_load_n(&record.writer,__ATOMIC_RELAXED);
        *shown=(!writer || writer==proc_selfpid()) && gScanout.handOver(record.scanout);
    });
    IOLockUnlock(gLock);
    if(surface)surface->release();
    return known?kIOReturnSuccess:kIOReturnNotFound;
}

IOReturn NativeAdrenoSurfaceSyncStart(void *accelerator,IOSurfaceRoot *(*root)(void),const NativeAdrenoSurfaceWaiter *waiter)
{
    if(!accelerator || !root || !waiter)return kIOReturnBadArgument;
    if(gLock)return kIOReturnBusy;
    if(!gEventLock)gEventLock=IOLockAlloc();
    if(!gEventCall)gEventCall=a830CallAllocate(signalEvents,nullptr);
    IOLock *lock=gEventLock && gEventCall?IOLockAlloc():nullptr;
    if(!lock)return kIOReturnNoMemory;
    gAccelerator=accelerator;gFindRoot=root;gWaiter=waiter;
    __atomic_store_n(&gLock,lock,__ATOMIC_RELEASE);
    return kIOReturnSuccess;
}

extern "C" void native_adreno_surface_sync_stats(NativeAdrenoSurfaceSyncStats *out)
{
    const uint64_t *from=reinterpret_cast<const uint64_t *>(&gStats);
    uint64_t *to=reinterpret_cast<uint64_t *>(out);
    for(size_t i=0;i<sizeof gStats/sizeof *from;++i)to[i]=__atomic_load_n(from+i,__ATOMIC_RELAXED);
}
