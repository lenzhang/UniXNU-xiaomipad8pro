/* SPDX-License-Identifier: MIT */
/* The IOSurface side of NativeAdrenoSurfaceSync.h: one device cache per surface, as the system's own GPU family driver attaches it.
 *
 * Lock order: connection lock, gLock, the surface's lock (inside IOSurface). The control function never takes gLock: its last call
 * (DeviceCacheFree) arrives with the surface's lock held. */
#include "NativeAdrenoSurfaceSync.h"
#include <IOKit/IOLib.h>

/* The calls into com.apple.iokit.IOSurface, non-virtual; tooling/k27/build-native-piano-a830.sh checks that they resolve. */
struct task;
extern "C" int proc_selfpid(void);
class IOSurface;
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
enum : unsigned int {DeviceCacheWait=2,DeviceCacheAccelRelease=3,DeviceCacheFree=4};
enum : size_t {ControlObjectOffset=0x20};   /* where setControlFunc keeps the object; its caller reads it back there */

struct Record {
    NativeAdrenoSurfaceFences fences;
    IOSurface *surface;     /* the cache holds the reference */
    uint32_t surface_id;
    int writer;             /* proc_selfpid() of the last Submit that writes it */
};

IOLock *gLock;              /* attach(): gRoot, gAcceleratorId, the control object of a new cache */
void *gAccelerator;
IOSurfaceRoot *gRoot;
IOSurfaceRoot *(*gFindRoot)(void);
unsigned int gAcceleratorId;
const NativeAdrenoSurfaceWaiter *gWaiter;
NativeAdrenoSurfaceSyncStats gStats;

void count(uint64_t &counter,uint64_t by=1) {__atomic_add_fetch(&counter,by,__ATOMIC_RELAXED);}

Record *recordOf(const IOSurfaceDeviceCache *cache)
{
    void *object;
    memcpy(&object,reinterpret_cast<const uint8_t *>(cache)+ControlObjectOffset,sizeof object);
    return static_cast<Record *>(object);
}

/* A CPU lock of the surface (any process, any thread), without the surface's lock but for DeviceCacheFree. The other operations
 * concern a copy of the pixels in device memory; there is none here, the GPU works on the surface's own pages. */
void control(void *,IOSurfaceDeviceCache *cache,unsigned int operation,unsigned long long reader,unsigned long long)
{
    Record *record=recordOf(cache);
    switch(operation) {
    case DeviceCacheWait: {
        const uint32_t fence=record->fences.pending(reader!=0);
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
    case DeviceCacheAccelRelease:   /* the reference IOSurface took for this lock */
        cache->release();
        return;
    case DeviceCacheFree:
        IODelete(record,Record,1);
        return;
    default:return;
    }
}

/* gLock held. The one control object of a new cache. */
IOReturn install(IOSurfaceDeviceCache *cache,IOSurface *surface,uint32_t surface_id)
{
    if(recordOf(cache))return kIOReturnSuccess;
    Record *record=IONew(Record,1);
    if(!record)return kIOReturnNoMemory;
    *record={{0,0},surface,surface_id,0};
    cache->setControlFunc(record,control);
    if(recordOf(cache)==record)return kIOReturnSuccess;
    cache->setControlFunc(nullptr,nullptr);
    IODelete(record,Record,1);
    IOLog("PianoA830: IOSurface keeps a device cache's control object elsewhere; surface imports refused\n");
    return kIOReturnUnsupported;
}

IOReturn attach(uint32_t surface_id,void *task_,void **out)
{
    *out=nullptr;
    if(!__atomic_load_n(&gLock,__ATOMIC_ACQUIRE))return kIOReturnNotReady;
    IOLockLock(gLock);
    if(!gRoot && (gRoot=gFindRoot()))gAcceleratorId=gRoot->generateUniqueAcceleratorID(gAccelerator);
    IOSurface *surface=gRoot?gRoot->lookupSurface(surface_id,static_cast<task *>(task_)):nullptr;
    IOSurfaceDeviceCache *cache=surface?surface->deviceCacheForAccelerator(gAccelerator,gAcceleratorId,0):nullptr;
    IOReturn status=cache?install(cache,surface,surface_id):surface?kIOReturnNoMemory:gRoot?kIOReturnNotFound:kIOReturnNotReady;
    IOLockUnlock(gLock);
    if(status && cache) {cache->release();cache=nullptr;}
    if(surface)surface->release();   /* the cache keeps it */
    count(status?gStats.refused:gStats.attached);
    *out=cache;
    return status;
}

void submitted(void *surface,uint32_t fence,bool write)
{
    auto *cache=static_cast<IOSurfaceDeviceCache *>(surface);
    Record *record=recordOf(cache);
    if(write)__atomic_store_n(&record->writer,proc_selfpid(),__ATOMIC_RELAXED);
    record->fences.submitted(fence,write);
    /* Only on a change: becoming current moves the surface's seeds, which the display compares before it scans a surface out. */
    if(!write || record->surface->getCurrentDeviceCache()==cache)return;
    cache->setCurrent();
    /* The pixels are in the surface's own memory. Without this a current cache means they are not, and IOSurface would empty that
     * memory when the surface becomes volatile. */
    cache->processorDataUpdated(false);
    count(gStats.made_current);
}

void detach(void *surface)
{
    static_cast<IOSurfaceDeviceCache *>(surface)->release();
    count(gStats.detached);
}
}

const NativeAdrenoSurfaceOps native_adreno_surface_ops={attach,submitted,detach};

IOReturn NativeAdrenoSurfaceSyncStart(void *accelerator,IOSurfaceRoot *(*root)(void),const NativeAdrenoSurfaceWaiter *waiter)
{
    if(!accelerator || !root || !waiter)return kIOReturnBadArgument;
    if(gLock)return kIOReturnBusy;
    IOLock *lock=IOLockAlloc();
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
