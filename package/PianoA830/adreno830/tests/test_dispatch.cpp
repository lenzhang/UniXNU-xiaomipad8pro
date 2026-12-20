/* SPDX-License-Identifier: MIT */
#include "NativeAdrenoDispatch.h"
#include "NativeAdrenoFenceSeq.h"
#include <cassert>
#include <cstdio>
#include <initializer_list>

using Dispatch=NativeAdrenoDispatch;

static void publish(Dispatch &dispatch,Dispatch::Request &request,uint32_t completed,uint32_t fence)
{
    uint32_t blocked=0;
    assert(dispatch.select(request,completed,blocked)==Dispatch::Publish);
    dispatch.finish(fence,false);
}

int main()
{
    int app=0,scanout=0;
    {
        Dispatch queue;
        Dispatch::Request preparing{&app},display{&scanout};
        queue.setOwner(&scanout);
        queue.append(preparing);
        uint32_t blocked=0;
        assert(queue.select(preparing,0,blocked,false)==Dispatch::Publish && queue.next()==&preparing);
        queue.append(display);
        assert(queue.select(preparing,0,blocked)==Dispatch::Wait);
        publish(queue,display,0,1);
        publish(queue,preparing,0,2);
    }
    for(unsigned n=1;n<=16;++n) {
        Dispatch queue;
        Dispatch::Request running{&app},display{&scanout};
        Dispatch::Request waiting[16]{};
        queue.setOwner(&scanout);
        queue.append(running);
        publish(queue,running,0,1);
        for(unsigned i=0;i<n;++i) {
            waiting[i].task=&app;
            queue.append(waiting[i]);
        }
        uint32_t blocked=0;
        assert(queue.select(waiting[0],0,blocked)==Dispatch::WaitFence && blocked==1);
        queue.append(display);
        assert(queue.next()==&display);
        assert(queue.select(waiting[0],0,blocked)==Dispatch::Wait);
        publish(queue,display,0,2);
        assert(queue.next()==&waiting[0]);
        for(unsigned i=0;i<n;++i) {
            if(i+1<n)assert(queue.select(waiting[i+1],i+1,blocked)==Dispatch::Wait);
            publish(queue,waiting[i],i?i+2:1,i+3);
        }
        assert(!queue.pending() && queue.stats().overtakes==1);
    }

    // A continuously backlogged display gets four dispatches per ordinary
    // turn. A retry consumes no credit and another app cannot jump the FIFO.
    Dispatch queue;
    int otherApp=0;
    Dispatch::Request appA{&app,&app},appB{&otherApp,&otherApp},displayA{&scanout,&scanout},displayB{&scanout,&scanout};
    queue.setOwner(&scanout);
    queue.append(appA);
    queue.append(appB);
    queue.append(displayA);
    queue.append(displayB);
    unsigned wakes=0;
    queue.wakeConnection(&scanout,[&](auto *p) {assert(p==&displayA || p==&displayB);++wakes;});
    assert(wakes==2 && queue.next()==&displayA);
    uint32_t blocked=0,done=0,issued=0;
    assert(queue.select(displayA,done,blocked)==Dispatch::Publish);
    assert(!queue.next());
    assert(queue.select(displayB,done,blocked)==Dispatch::Wait);
    queue.finish(0,true);
    for(auto *ordinary : {&appA,&appB}) {
        for(unsigned i=0;i<Dispatch::DisplayBurst;++i) {
            auto &front=i%2==0?displayA:displayB;
            auto &back=i%2==0?displayB:displayA;
            assert(queue.select(back,done,blocked)==Dispatch::Wait);
            publish(queue,front,done,++issued);
            queue.append(front);
        }
        assert(queue.select(displayA,done,blocked)==Dispatch::Wait);
        if(ordinary==&appB) {
            assert(queue.select(appB,done,blocked)==Dispatch::WaitFence && blocked==issued-Dispatch::DisplayBurst);
            done=blocked;
        }
        publish(queue,*ordinary,done,++issued);
    }
    assert(queue.stats().display==8 && queue.stats().ordinary==2 && queue.stats().fair==2);
    assert(queue.remove(displayA) && queue.remove(displayB) && !queue.remove(displayA) && !queue.pending());

    // With no owner, keep the prior ability to publish ahead. An owner
    // appearing, changing or leaving reclassifies the pending FIFO.
    Dispatch::Request old{&app},recent{&app},later{&app},newOwner{&otherApp};
    queue.setOwner(nullptr);
    queue.append(old);
    publish(queue,old,0,UINT32_MAX);
    queue.append(recent);
    publish(queue,recent,0,NativeAdrenoNextFence(UINT32_MAX));
    queue.setOwner(&scanout);
    queue.append(later);
    queue.append(newOwner);
    assert(queue.select(later,UINT32_MAX,blocked)==Dispatch::WaitFence && blocked==1);
    queue.setOwner(&otherApp);
    publish(queue,newOwner,UINT32_MAX,2);
    queue.setOwner(nullptr);
    publish(queue,later,UINT32_MAX,3);
    assert(!queue.pending());
    std::puts("PASS: dispatch overtakes for 1–16 parked jobs and during preparation, FIFO per class, four-job fairness, retry, cancellation, owner change and fence rollover");
}
