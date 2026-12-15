/* SPDX-License-Identifier: MIT */
/* The WaitFence round trip split's own logic (NativeAdrenoMeter.h's NativeAdrenoWaitSplitCall; fix-waitfence-timer-1215): what a
 * call that found its fence already passed contributes (the call and the hit only), what a call that slept sums into [2] and
 * keeps longest in [3], which notice (the retire path's stamp of the completion) lets the round trip [4]/[5] count and which
 * leaves them out, the inclusive bounds, the figures over two calls, and the counters under racing callers. The counters are
 * defined here; on the device in Adreno830Status.cpp. No kernel code runs. */
#include "XnuMemoryFixture.h"
#include "NativeAdrenoMeter.h"
#include <cstdio>
#include <thread>
#define CHECK(x) do {if(!(x)){std::fprintf(stderr,"line %d: %s\n",__LINE__,#x);std::exit(1);}}while(0)
extern "C" {
volatile uint64_t native_adreno_wait_split[6];
}
static void zero() {for(unsigned i=0;i<6;++i)native_adreno_wait_split[i]=0;}
/* The fence had already passed (the first zero-timeout poll answered): the call and the hit, nothing else — also a call that
 * neither slept nor was flagged fast. */
static unsigned fastPath()
{
    zero();
    {NativeAdrenoWaitSplitCall call;call.fast();call.finished(1000,1250);}
    CHECK(native_adreno_wait_split[0]==1 && native_adreno_wait_split[1]==1 && !native_adreno_wait_split[2] &&
          !native_adreno_wait_split[3] && !native_adreno_wait_split[4] && !native_adreno_wait_split[5]);
    {NativeAdrenoWaitSplitCall call;call.finished(1000,0);}
    CHECK(native_adreno_wait_split[0]==2 && native_adreno_wait_split[1]==1 && !native_adreno_wait_split[2]);
    return 2;
}
/* A call that slept: the spans sum into [2], the call's whole sleep is [3]'s so far; two calls add the sums and keep the
 * longest of each figure. */
static unsigned sleeps()
{
    zero();
    /* One sleep of 300 us; the notice lands 50 us into it; the caller is back 100 us after the notice. */
    {NativeAdrenoWaitSplitCall call;call.slept(1000,1300);call.finished(1400,1250);}
    CHECK(native_adreno_wait_split[0]==1 && !native_adreno_wait_split[1] && native_adreno_wait_split[2]==300 &&
          native_adreno_wait_split[3]==300 && native_adreno_wait_split[4]==150 && native_adreno_wait_split[5]==150);
    /* Two sleeps of one call (a slice ended by a signal, the next): [2] their sum, [3] the call's whole sleep. */
    zero();
    {NativeAdrenoWaitSplitCall call;call.slept(1000,1100);call.slept(1200,1500);call.finished(1600,1450);}
    CHECK(native_adreno_wait_split[2]==400 && native_adreno_wait_split[3]==400 && native_adreno_wait_split[4]==150 &&
          native_adreno_wait_split[5]==150);
    zero();
    {NativeAdrenoWaitSplitCall call;call.slept(0,300);call.finished(450,300);}    /* slept 300, notice-to-return 150 */
    {NativeAdrenoWaitSplitCall call;call.slept(0,100);call.finished(600,100);}    /* slept 100, notice-to-return 500 */
    CHECK(native_adreno_wait_split[0]==2 && native_adreno_wait_split[2]==400 && native_adreno_wait_split[3]==300 &&
          native_adreno_wait_split[4]==650 && native_adreno_wait_split[5]==500);
    return 3;
}
/* The notice's guards: one before the first sleep's start (a later completion's stamp), one after the return, and none all
 * leave [4]/[5] out — the time slept still counts. The bounds are inclusive. */
static unsigned notices()
{
    zero();
    {NativeAdrenoWaitSplitCall call;call.slept(1000,1300);call.finished(1400,900);}
    CHECK(native_adreno_wait_split[2]==300 && native_adreno_wait_split[3]==300 && !native_adreno_wait_split[4] &&
          !native_adreno_wait_split[5]);
    zero();
    {NativeAdrenoWaitSplitCall call;call.slept(1000,1300);call.finished(1400,2000);}
    CHECK(!native_adreno_wait_split[4] && !native_adreno_wait_split[5]);
    zero();
    {NativeAdrenoWaitSplitCall call;call.slept(1000,1300);call.finished(1400,0);}
    CHECK(!native_adreno_wait_split[4] && !native_adreno_wait_split[5]);
    zero();
    {NativeAdrenoWaitSplitCall call;call.slept(1000,1300);call.finished(1400,1000);}   /* at the first sleep's start */
    CHECK(native_adreno_wait_split[4]==400 && native_adreno_wait_split[5]==400);
    zero();
    {NativeAdrenoWaitSplitCall call;call.slept(1000,1300);call.finished(1400,1400);}   /* at the return: nothing to add */
    CHECK(!native_adreno_wait_split[4] && !native_adreno_wait_split[5]);
    return 5;
}
/* Eight callers at once: every call counts, every hit counts, the sums are exact and the longest-so-far whole. */
static unsigned races()
{
    zero();
    std::thread writers[8];
    for(unsigned t=0;t<8;++t)writers[t]=std::thread([&,t] {
        for(uint32_t i=0;i<10000;++i) {
            NativeAdrenoWaitSplitCall call;
            call.fast();
            call.finished(uint64_t(i)*8+t,0);
        }
        for(uint32_t i=0;i<10000;++i)NativeAdrenoWaitSplitAdd(2,uint64_t(i)*8+t);
        for(uint32_t i=0;i<10000;++i)NativeAdrenoWaitSplitMax(3,uint64_t(i)*8+t);
    });
    for(auto &writer:writers)writer.join();
    uint64_t total=0;
    for(unsigned t=0;t<8;++t)for(uint32_t i=0;i<10000;++i)total+=uint64_t(i)*8+t;
    CHECK(native_adreno_wait_split[0]==80000 && native_adreno_wait_split[1]==80000 &&
          native_adreno_wait_split[2]==total && native_adreno_wait_split[3]==9999u*8+7);
    return 1;
}
int main()
{
    const unsigned fasts=fastPath(),slept=sleeps(),guards=notices(),raced=races();
    std::printf("PASS: wait split: %u fast-path shapes (the call and the hit only), %u sleep figures (a call's sum and "
                "longest, two calls' maxima), %u notice guards (stale, later and missing leave the round trip out, the bounds "
                "inclusive), %u racing callers (80000 calls and hits, the sum exact, the longest-so-far whole)\n",
                fasts,slept,guards,raced);
}