// SPDX-License-Identifier: BSD-2-Clause-Patent
// A window server that draws a frame per refresh, a GPU that takes work / clock for it, and a panel (120 Hz unless told) that shows a frame at
// the first refresh after the GPU finished it, around a DCVS that sees what the driver tells it. Time goes in steps of 50 us. The display
// reports a frame's fence and refresh when it takes the frame up; when the GPU did the work comes from the fence accountant's record.
// Adapted from yzddmr6/onepluspad-2pro-macos drivers/soc/gpu/tests/GpuDesk.h (../A830Governor.UPSTREAM).
#pragma once
#include "A830PowerFakes.h"
#include <deque>

struct Desk {
    static constexpr uint64_t Step=50000,Margin=500000;
    struct Load {
        double kcycles;            // of a frame
        double fixedMs=0;          // of a frame, whatever the clock
        double startMs=0.5;        // after the refresh
        unsigned everyRefresh=1;
        unsigned ahead=2;          // frames drawn or waiting to be shown at most
        double compute=0;          // kcycles of another client's jobs, one always in the ring
    };
    struct Work {double kcycles,fixedNs;uint32_t fence;};
    struct Frame {uint32_t fence;uint64_t begun,done;};
    A830Dcvs &dcvs;
    std::deque<Work> gpu;          // the ring
    std::deque<Frame> shown;       // to be shown
    uint64_t period=8333333;
    uint64_t tick=0,busySince=0,taken=0,due=0,refresh=0;
    unsigned frames=0,late=0,ticks=0;          // shown, of them after the refresh they were for; looks of the service thread
    double khzNs=0,highNs=0,ns=0,busyNs=0;     // clock over time, time at 900 MHz or more, time with work
    uint64_t firstShown=0;                     // ns from its begin to the refresh that showed the first frame since count()
    uint32_t votes=0;
    double busyTicks=0;
    bool fresh=true;
    std::function<void(uint64_t waited)> waitedFor;   // the display's fence wait of a frame, ns

    explicit Desk(A830Dcvs &d):dcvs(d) {}
    void count() {frames=late=ticks=0;khzNs=highNs=ns=busyNs=0;firstShown=0;votes=dcvs.stats().votes;}
    double fps() const {return frames*1e9/ns;}
    double mhz() const {return khzNs/ns/1000;}
    double high() const {return highNs/ns;}
    unsigned voted() const {return dcvs.stats().votes-votes;}

    uint32_t submit(double kcycles,double fixedNs)
    {
        if(gpu.empty())busySince=gEnv.now;
        gpu.push_back({kcycles,fixedNs,++gOps.lastSubmitted});
        dcvs.noteSubmit();
        if(gEnv.wakes!=wakes) {wakes=gEnv.wakes;tick=gEnv.now;}
        return gOps.lastSubmitted;
    }
    void report(uint32_t fence)
    {
        dcvs.noteFenceDeadline(fence,due);
        if(gEnv.wakes!=wakes) {wakes=gEnv.wakes;tick=gEnv.now;}
    }
    void run(const Load *load,double ms)
    {
        const uint64_t end=gEnv.now+uint64_t(ms*1e6);
        for(;gEnv.now<end;gEnv.now+=Step) {
            const uint64_t now=gEnv.now;
            if(now/period!=refresh) {
                refresh=now/period;fresh=true;
                if(taken && !shown.empty() && shown.front().done && shown.front().done+Margin/2<=now) {
                    if(shown.front().done>due)++late;
                    if(waitedFor)waitedFor(shown.front().done>taken?shown.front().done-taken:0);
                    if(!frames++)firstShown=now-shown.front().begun;
                    shown.pop_front();taken=0;
                }
            }
            if(load && load->compute>0 && gpu.size()<2)submit(load->compute,0);
            if(load && load->everyRefresh && fresh && refresh%load->everyRefresh==0 && now%period>=uint64_t(load->startMs*1e6)) {
                fresh=false;
                if(shown.size()<load->ahead) {const uint32_t fence=submit(load->kcycles,load->fixedMs*1e6);shown.push_back({fence,now,0});}
            }
            if(!taken && !shown.empty()) {
                taken=now;due=(now/period+1)*period-Margin;
                report(shown.front().fence);
            }
            const double khz=dcvs.khz(dcvs.level());
            khzNs+=khz*Step;ns+=Step;
            if(khz>=900000)highNs+=Step;
            if(!gpu.empty()) {
                Work &w=gpu.front();
                busyNs+=Step;
                busyTicks+=double(A830_XO_HZ)*Step/1e9;gHw.busyTicks=uint64_t(busyTicks);
                if(w.fixedNs>0)w.fixedNs-=Step;
                else w.kcycles-=khz*Step/1e9;
                if(w.fixedNs<=0 && w.kcycles<=0) {
                    gOps.retired=w.fence;gOps.runs[w.fence]={busySince,now+Step};gOps.runs.erase(w.fence-64);
                    for(Frame &f:shown)if(f.fence==w.fence)f.done=now+Step;
                    gpu.pop_front();
                }
            }
            if(now>=tick) {++ticks;tick=dcvs.serviceTick(now);wakes=gEnv.wakes;}
        }
    }
    /* Work that is not shown and that the CPU waits for: it takes cpuMs to begin the next piece. How many a second. */
    double waited(double kcycles,double cpuMs,double ms)
    {
        unsigned pieces=0;
        double left=0;
        uint64_t next=gEnv.now;
        const uint64_t end=gEnv.now+uint64_t(ms*1e6);
        for(;gEnv.now<end;gEnv.now+=Step) {
            const uint64_t now=gEnv.now;
            if(left<=0 && now>=next) {left=kcycles;++gOps.lastSubmitted;dcvs.noteSubmit();tick=now;}
            const double khz=dcvs.khz(dcvs.level());
            khzNs+=khz*Step;ns+=Step;
            if(left>0) {
                busyNs+=Step;
                busyTicks+=double(A830_XO_HZ)*Step/1e9;gHw.busyTicks=uint64_t(busyTicks);
                left-=khz*Step/1e9;
                if(left<=0) {++gOps.retired;++pieces;next=now+Step+uint64_t(cpuMs*1e6);}
            }
            if(now>=tick) {++ticks;tick=dcvs.serviceTick(now);wakes=gEnv.wakes;}
        }
        return pieces*1e3/ms;
    }
private:
    unsigned wakes=0;
};
