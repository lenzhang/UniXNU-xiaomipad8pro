// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "../SwapChainTimeline.h"
#include <cassert>
#include <cstdint>
#include <cstdio>

using IOReturn = int32_t;
struct IOMobileFramebufferUserClient;
struct OSObject {};
struct IOMFBSwapIORequest { uint32_t id; };
struct IOMFBSwapIORequestHeadName;
using IOMFBSwapCompletionState = unsigned;
constexpr int kIOReturnTimeout=-3, kIOReturnAborted=-4, THREAD_INTERRUPTED=2, THREAD_ABORTSAFE=1;
static uint64_t nowAbs;
static uint64_t mach_absolute_time() {return nowAbs;}
static void nanoseconds_to_absolutetime(uint64_t n,uint64_t *v){*v=n;}
static void absolutetime_to_nanoseconds(uint64_t n,uint64_t *v){*v=n;}
static uint64_t refreshAbsoluteTime(uint64_t n){return n;}
namespace goprefresh {static uint64_t periodNs(unsigned hz) {return 1000000000u/hz;}}
struct Timer {void wakeAtTime(uint64_t){}};
struct Gate {
    OSObject *owner;
    void (*onSleep)(OSObject *)=nullptr;
    int sleeps=0,wakes=0;
    bool interrupt=false;
    uint64_t deadline=0;
    template<class F> int runAction(F f,void *a,void *b,void *c){return f(owner,a,b,c,nullptr);}
    int commandSleep(void *,uint64_t until,int) {
        if(sleeps++)assert(deadline==until);
        deadline=until;
        nowAbs+=1000000;
        if(onSleep)onSleep(owner);
        return interrupt?THREAD_INTERRUPTED:0;
    }
    void commandWakeup(void *,bool){++wakes;}
};

static constexpr IOReturn kIOReturnSuccess = 0;
static constexpr IOReturn kIOReturnBusy = -1;
static constexpr IOReturn kIOReturnOffline = -2;

#define GOPLOG(...) ((void)0)

struct IOMobileFramebufferLegacy : OSObject {
    IOReturn abortResult=0;
    IOReturn abort_swap_gated(IOMFBSwapIORequest *,IOMFBSwapIORequestHeadName *,unsigned){return abortResult;}
    IOReturn swap_complete_gated(){return 0;}
    IOReturn familyResult = kIOReturnBusy;
    virtual IOReturn swap_wait(IOMobileFramebufferUserClient *, unsigned int, unsigned int, unsigned int)
    {
        return familyResult;
    }
};

struct NativeGopDisplay : IOMobileFramebufferLegacy {
    uint32_t lastCompleted = 0;
    bool fDirectMayFetch = false;
    bool online = true;
    struct SwapState : gopswap::SwapChainTimeline {unsigned submitting=0; uint64_t timeouts=0;} timeline;
    SwapState *fSwapTimeline=&timeline;
    Gate gate{this}, *fModeGate=&gate;
    bool fExternal=false,fModeClosing=false,fModeGateAttached=true,fVblIdle=false,fVblStopped=false;
    uint32_t powered=1,fRefreshHz=120;
    uint8_t started=1;
    Timer *fVBL=nullptr;
    uint64_t fVBLDue=0;
    IOMFBSwapIORequest *current=nullptr,*queue=nullptr,*fence=nullptr;
    bool swapActive_gated() const;
    void swapChanged_gated(uint32_t=0);
    void swapEdge_gated(uint64_t);
    IOReturn abort_swap_gated(IOMFBSwapIORequest *, IOMFBSwapIORequestHeadName *,unsigned);
    IOReturn swap_complete_gated();
    IOReturn waitForSwap_gated(uint32_t,uint32_t,uint64_t);
    uint64_t fWaitReleased = 0;

    bool presentationOnline() const { return online; }
    IOReturn swap_wait(IOMobileFramebufferUserClient *, unsigned int, unsigned int, unsigned int) override;
};

constexpr auto kCurrentSwap=&NativeGopDisplay::current,kSwapQueueFirst=&NativeGopDisplay::queue,kFenceQueueFirst=&NativeGopDisplay::fence;
constexpr auto kHardwareStarted=&NativeGopDisplay::started;
constexpr auto kHardwarePowered=&NativeGopDisplay::powered;
constexpr auto kSwapID=&IOMFBSwapIORequest::id;
template<class T> T &at(IOMFBSwapIORequest *s,T IOMFBSwapIORequest::*field){return s->*field;}
static constexpr auto kLastCompletedSwap = &NativeGopDisplay::lastCompleted;

template <typename T>
T &at(NativeGopDisplay *display, T NativeGopDisplay::*field)
{
    return display->*field;
}
