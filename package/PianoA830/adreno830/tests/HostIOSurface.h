/* SPDX-License-Identifier: MIT */
/* Host model of the part of com.apple.iokit.IOSurface that NativeAdrenoSurfaceSync.cpp talks to: device caches, the current cache
 * and what a CPU lock does with them. Authored from our notes on IOSurface 403 (host-checks 20261217-display/rea-1222/
 * ANALYSIS-sched-early-final-1222.md, section 1); every rule the driver depends on is modelled, nothing else.
 *
 * Include after ../NativeAdrenoSurfaceSync.cpp, whose class declarations this file implements. */
#ifndef HOST_IOSURFACE_H
#define HOST_IOSURFACE_H
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <map>
#include <mutex>
#include <set>
#include <vector>

/* A device cache's key is an IORegistryEntry; its entry ID is what surfaces report as their device. */
struct HostRegistryEntry {uint64_t id;};

/* IOSurfaceSharedEvent: its value only grows. */
struct HostEvent {
    std::atomic<uint64_t> value{0};
    std::atomic<int> references{1};
    IOSurfaceSharedEvent *asEvent() {return reinterpret_cast<IOSurfaceSharedEvent *>(this);}
};

struct HostSurface;
struct HostCache {
    void *vtable=nullptr;
    uint64_t retain_count=0;
    HostSurface *surface;                      /* +0x10 */
    void *accelerator;                         /* +0x18 */
    void *control_object=nullptr;              /* +0x20 */
    IOSurfaceDeviceCache::Control control=nullptr;
    unsigned references=1;
    IOSurfaceDeviceCache *asCache() {return reinterpret_cast<IOSurfaceDeviceCache *>(this);}
    void call(unsigned operation,unsigned long long arg=0) {if(control)control(accelerator,asCache(),operation,arg,0);}
};
static_assert(offsetof(HostCache,control_object)==0x20 && offsetof(HostCache,control)==0x28);

struct HostSurface {
    uint32_t id;
    std::set<const void *> known;              /* the tasks whose IOSurface client knows it */
    std::mutex lock;
    std::condition_variable wake;
    std::vector<HostCache *> caches;
    std::atomic<HostCache *> current{nullptr};
    unsigned syncing=0,references=1,seed=0;
    uint64_t registry_id=0;                    /* IOSurfaceGetRegistryID */
    bool system_memory_valid=true;             /* flag bit 3: a volatile surface keeps its pixels */
    IOSurface *asSurface() {return reinterpret_cast<IOSurface *>(this);}

    /* IOSurface::lockSurface: the reader or writer returns when synchronize_device_caches did. */
    void cpuLock(bool reader)
    {
        std::unique_lock<std::mutex> held(lock);
        while(syncing)wake.wait(held);
        std::vector<HostCache *> ask;
        if(HostCache *cache=current) {ask.push_back(cache);current=nullptr;}
        else if(!reader)ask=caches;
        if(ask.empty())return;
        for(auto *cache:ask)++cache->references;
        ++syncing;
        held.unlock();
        for(auto *cache:ask) {cache->call(0);cache->call(2,reader);cache->call(3);}
        held.lock();
        --syncing;
        wake.notify_all();
    }
    /* IOSurface::signalSharedEventOperation, IOSurfaceSignalEvent of any process: 0 or the error the caller gets. The current cache
     * stays; without one there is nothing to wait for. */
    int signalEvent(HostEvent *event,uint64_t value,uint64_t operation=0)
    {
        std::unique_lock<std::mutex> held(lock);
        while(syncing)wake.wait(held);
        HostCache *cache=current;
        if(cache)++cache->references;
        held.unlock();
        if(!cache) {event->asEvent()->signalCompleted(value);return 0;}
        struct {uint64_t operation,value;HostEvent *event;int status;} request{operation,value,event,Unsupported};
        cache->call(9,reinterpret_cast<unsigned long long>(&request));
        cache->call(3);
        return request.status;
    }
    enum : int {Unsupported=int(0xe00002c7)};
    /* IOSurface::setPurgeable(Volatile): whether the pixels survive. */
    bool volatileKeepsPixels()
    {
        std::lock_guard<std::mutex> held(lock);
        return !current || system_memory_valid;
    }
};

struct HostRoot {
    std::mutex lock;
    std::map<uint32_t,HostSurface *> surfaces;
    unsigned live_caches=0,live_surfaces=0,accelerators=0;
    IOSurfaceRoot *asRoot() {return reinterpret_cast<IOSurfaceRoot *>(this);}
    HostSurface *create(uint32_t id,std::initializer_list<const void *> tasks)
    {
        auto *surface=new HostSurface;
        surface->id=id;surface->known=tasks;
        std::lock_guard<std::mutex> held(lock);
        ++live_surfaces;
        return surfaces[id]=surface;
    }
};
inline HostRoot hostSurfaces;

inline HostSurface *host(const IOSurface *s) {return const_cast<HostSurface *>(reinterpret_cast<const HostSurface *>(s));}
inline HostCache *host(const IOSurfaceDeviceCache *c) {return const_cast<HostCache *>(reinterpret_cast<const HostCache *>(c));}

IOSurface *IOSurfaceRoot::lookupSurface(unsigned int id,task *who)
{
    auto &root=*reinterpret_cast<HostRoot *>(this);
    std::lock_guard<std::mutex> held(root.lock);
    const auto at=root.surfaces.find(id);
    if(at==root.surfaces.end() || !at->second->known.count(who))return nullptr;
    std::lock_guard<std::mutex> surface(at->second->lock);
    ++at->second->references;
    return at->second->asSurface();
}
unsigned int IOSurfaceRoot::generateUniqueAcceleratorID(void *) {return ++reinterpret_cast<HostRoot *>(this)->accelerators;}

IOSurfaceDeviceCache *IOSurface::deviceCacheForAccelerator(void *accelerator,unsigned int id,unsigned int plane)
{
    if(!id || plane)std::abort();
    auto &s=*host(this);
    std::lock_guard<std::mutex> held(s.lock);
    for(auto *cache:s.caches)if(cache->accelerator==accelerator) {++cache->references;return cache->asCache();}
    auto *cache=new HostCache;
    cache->surface=&s;cache->accelerator=accelerator;
    ++s.references;
    s.caches.push_back(cache);
    {std::lock_guard<std::mutex> root(hostSurfaces.lock);++hostSurfaces.live_caches;}
    return cache->asCache();
}
IOSurfaceDeviceCache *IOSurface::getCurrentDeviceCache() const
{
    HostCache *cache=host(this)->current;   /* a plain load in the kernel, without the surface's lock */
    return cache?cache->asCache():nullptr;
}
void IOSurface::release() const
{
    auto *s=host(this);
    bool last;
    {
        std::lock_guard<std::mutex> held(s->lock);
        last=!--s->references;
    }
    if(!last)return;
    if(!s->caches.empty())std::abort();
    {
        std::lock_guard<std::mutex> root(hostSurfaces.lock);
        hostSurfaces.surfaces.erase(s->id);--hostSurfaces.live_surfaces;
    }
    delete s;
}

void IOSurfaceSharedEvent::signalCompleted(unsigned long long value)
{
    auto &event=*reinterpret_cast<HostEvent *>(this);
    if(event.references<1)std::abort();
    uint64_t old=event.value;
    while(old<value && !event.value.compare_exchange_weak(old,value)) {}
}
void IOSurfaceSharedEvent::retain() const
{
    if(const_cast<HostEvent *>(reinterpret_cast<const HostEvent *>(this))->references++<1)std::abort();
}
void IOSurfaceSharedEvent::release() const
{
    if(const_cast<HostEvent *>(reinterpret_cast<const HostEvent *>(this))->references--<1)std::abort();
}

void IOSurfaceDeviceCache::setControlFunc(void *object,Control function)
{
    host(this)->control_object=object;host(this)->control=function;
}
unsigned int IOSurfaceDeviceCache::setCurrent()
{
    auto *cache=host(this);
    auto &s=*cache->surface;
    std::lock_guard<std::mutex> held(s.lock);
    if(s.current && s.current!=cache)return s.seed;
    s.current=cache;
    s.registry_id=static_cast<const HostRegistryEntry *>(cache->accelerator)->id;
    s.system_memory_valid=false;
    return ++s.seed;
}
void IOSurfaceDeviceCache::processorDataUpdated(bool)
{
    std::lock_guard<std::mutex> held(host(this)->surface->lock);
    host(this)->surface->system_memory_valid=true;
}
void IOSurfaceDeviceCache::release() const
{
    auto *cache=host(this);
    auto *s=cache->surface;
    {
        std::lock_guard<std::mutex> held(s->lock);
        if(--cache->references)return;
        cache->call(4);
        std::erase(s->caches,cache);
        if(s->current==cache)s->current=nullptr;
    }
    {std::lock_guard<std::mutex> root(hostSurfaces.lock);--hostSurfaces.live_caches;}
    delete cache;
    s->asSurface()->release();
}
#endif
