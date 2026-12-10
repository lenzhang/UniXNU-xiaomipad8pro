// SPDX-License-Identifier: MIT
// Host fixture for the publish shell's Submit and clientClose methods.
#include "NativeAdrenoSubmit.h"
#include <cassert>
#include <condition_variable>
#include <cstdio>
#include <future>
#include <mutex>
#include <thread>

struct IOLock {
    std::mutex mutex;
    std::condition_variable changed;
    std::promise<void> sleeping;
    bool announced=false;
};
static void IOLockLock(IOLock *lock) {lock->mutex.lock();}
static void IOLockUnlock(IOLock *lock) {lock->mutex.unlock();}
static void IOLockSleep(IOLock *lock,void *,int)
{
    std::unique_lock guard(lock->mutex,std::adopt_lock);
    if(!lock->announced) {
        lock->announced=true;
        lock->sleeping.set_value();
    }
    lock->changed.wait(guard);
    guard.release();
}
static void IOLockWakeup(IOLock *lock,void *,bool) {lock->changed.notify_all();}
static constexpr int THREAD_UNINT=0,Adreno830WaitConnection=0;
static void lockMetered(IOLock *lock,int) {IOLockLock(lock);}

struct Ring {
    std::promise<void> retry;
    std::shared_future<void> resume;
    NativeAdrenoRingFence observeFence(uint32_t,const NativeAdrenoRingClock *,uint32_t,uint32_t *)
    {
        retry.set_value();
        resume.wait();
        return NativeAdrenoRingFenceTimeout;
    }
    bool poisoned() const {return false;}
    uint32_t lastSubmitted() const {return 0;}
    struct {unsigned failures=0;} stats;
    auto wptrStats() const {return stats;}
};
struct A830Fence {
    static A830Fence *instance() {static A830Fence fence;return &fence;}
    bool woken=false;
    void wakeAll() {woken=true;}
    void submitted(uint32_t) {assert(false);}
};
struct A830PowerState {
    IOReturn acquire() {return kIOReturnSuccess;}
    void release() {}
};
static A830PowerState *adreno830_power_state() {return nullptr;}
static uint64_t nowUs() {return 1;}
static bool lost() {return false;}
static bool recovering() {return false;}
static void IOSleep(unsigned) {assert(false);}
static constexpr int A830FaultWptrFence=0;
static void adreno830_recovery_report(int,unsigned) {assert(false);}
static uint64_t native_adreno_submit_outer[6];
static struct {uint64_t submits=0;} adreno830_status;
static void adreno830_status_add64(uint64_t *n,unsigned count) {*n+=count;}
static void adreno830_dcvs_submit() {assert(false);}
static constexpr unsigned NativeAdrenoClientCloseTimeoutUs=200000;
static struct {
    IOLock *lock;
    Ring *ring;
    NativeAdrenoRingClock clock{};
    struct {void change(bool,uint32_t) {}} displayProducer;
} g;

struct CoreBox {
    struct {
        unsigned submitting=0,begins=0,ends=0,attempts=0;
        void submitBegin() {++begins;++submitting;}
        void submitEnd() {assert(submitting);--submitting;++ends;}
        IOReturn dispatch(uint32_t,const void *,size_t,void *,size_t,const NativeAdrenoRingClock *)
        {++attempts;return NativeAdrenoSubmitRetry;}
        uint32_t retryFence() const {return 1;}
        NativeAdrenoSubmitRefusal lastSubmitRefusal() const {return {};}
    } core;
};
struct AGXDeviceUserClient {
    IOLock *lock_=nullptr;
    CoreBox *box_=nullptr;
    bool live_=false,displayProducer_=false;
    uint32_t closing_=0;
    unsigned active_submits_=0,closing_views_=0,releases=0;
    bool dropped=false;
    bool closing() const {return __atomic_load_n(&closing_,__ATOMIC_ACQUIRE)!=0;}
    void dropViews()
    {
        assert(!active_submits_ && box_ && !box_->core.submitting);
        dropped=true;
    }
    void closeCore(uint32_t)
    {
        assert(dropped && box_ && !box_->core.submitting);
        ++releases;
        live_=false;
        box_=nullptr;
    }
    void release() {assert(false);}
    void handoffClosed() {}
    void terminate() {}
    IOReturn clientClose();
    IOReturn submit(uint32_t,const void *,size_t,void *,size_t,NativeAdrenoSubmitRefusal * = nullptr);
};
static AGXDeviceUserClient *gMailboxOwner;
static bool gMailboxMapped;
#include "submit_close_methods.inc"

int main()
{
    IOLock connection,global;
    Ring ring;
    CoreBox box;
    AGXDeviceUserClient client;
    auto submit=[&]{return client.submit(0,nullptr,0,nullptr,0);};
    assert(submit()==kIOReturnNotReady);
    client.lock_=&connection;
    assert(submit()==kIOReturnNotReady);
    client.box_=&box;
    client.live_=true;
    g.lock=&global;
    g.ring=&ring;

    std::promise<void> resume;
    ring.resume=resume.get_future();
    auto retry=ring.retry.get_future();
    auto sleeping=connection.sleeping.get_future();
    auto worker=std::async(std::launch::async,submit);
    retry.wait();
    auto closer=std::async(std::launch::async,[&]{return client.clientClose();});
    sleeping.wait();
    {
        std::lock_guard guard(connection.mutex);
        assert(A830Fence::instance()->woken);
        assert(client.closing() && client.active_submits_==1 && box.core.submitting==1);
        assert(client.box_==&box && !client.dropped && client.releases==0);
    }
    assert(submit()==NativeAdrenoReturnAborted);   // admission closed while the first wrapper still holds the core
    resume.set_value();
    assert(worker.get()==NativeAdrenoReturnAborted);
    assert(closer.get()==kIOReturnSuccess);
    assert(!client.active_submits_ && !box.core.submitting && !client.box_);
    assert(client.releases==1 && box.core.begins==1 && box.core.ends==1 && box.core.attempts==1);
    assert(submit()==NativeAdrenoReturnAborted);   // no core remains after close
    std::puts("PASS submit/close: retry drained before view drop and core release; late submissions refused");
}
