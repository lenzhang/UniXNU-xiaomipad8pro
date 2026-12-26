/* SPDX-License-Identifier: MIT */
/* Instructions of a Submit on the host model: the client, submit object, ring, fence and surface side of test_surfacesync.cpp, without
 * sanitizers. check_frameledger_cost.py builds this file against two trees and compares them; a tree without the frame ledger works too.
 * Prints per case the total of 30000 Submits, the best of five runs. */
#define main surfacesync_main
#include TEST
#undef main
#include <libproc.h>
#include <sys/resource.h>
#include <unistd.h>
static uint64_t instructions() {rusage_info_v4 r{};proc_pid_rusage(getpid(),RUSAGE_INFO_V4,(rusage_info_t *)&r);return r.ri_instructions;}
int main()
{
    __atomic_store_n(&adreno830_ext_inflight,6u,__ATOMIC_RELAXED);
    boot();
    const NativeAdrenoRingWaiter meter{&gpu->fence,A830Fence::ringWaiter,A830Fence::ringStamp};
    gpu->ring.setWaiter(&meter);
    HostSurface *s[12];
    for(unsigned i=0;i<12;++i)s[i]=hostSurfaces.create(90+i,{TaskA,TaskB});
    Process a(TaskA,0),b(TaskB,1);
    b.client.setRenderServer(true);
#if __has_include("NativeAdrenoFrameLedger.h")
    a.client.setFrameRow(native_adreno_frame_ledger.open(1,"Maps",false,0));b.client.setFrameRow(native_adreno_frame_ledger.open(2,"WindowServer",true,0));
#endif
    uint64_t draw[12],read[12];
    for(unsigned i=0;i<12;++i) {if(i<9)draw[i]=a.surface(90+i);read[i]=b.surface(90+i);}
    // warm: every surface written and read once
    const auto app=[&](unsigned i) {return a.submit({{draw[i%3],true},{draw[3],false},{draw[4],false}});};
    const auto ws=[&](unsigned i) {return b.submit({{read[9+i%3],true},{read[i%3],false},{read[3],false},{read[4],false},{read[5],false},{read[6],false},{read[7],false},{read[8],false}});};
    for(unsigned i=3;i<9;++i)gpu->complete(a.submit({{draw[i],true}}));
    for(unsigned i=0;i<12;++i) {gpu->complete(app(i));gpu->complete(ws(i));}
    // The CP's fence is stored without its interrupt: only the Submit is in the loop. The best of five long runs, one system call each.
    constexpr unsigned N=30000;
    const auto cost=[&](auto job) {
        uint64_t best=UINT64_MAX;
        for(unsigned run=0;run<5;++run) {
            const uint64_t before=instructions();
            for(unsigned i=0;i<N;++i) {
                const uint32_t f=job(i);
                __atomic_store_n(&gpu->fences[0],__atomic_load_n(&gpu->regs[0x0807],__ATOMIC_ACQUIRE),__ATOMIC_RELEASE);
                __atomic_store_n(&gpu->fences[1],f,__ATOMIC_RELEASE);
            }
            const uint64_t one=instructions()-before;
            if(one<best)best=one;
        }
        return best;
    };
    const uint64_t one=cost(app),two=cost(ws);
    // The job of the tablet's log: 19 buffers held besides its command buffer's, of which 3 or 8 are surfaces.
    uint64_t plain[2][16];
    Process *const both[2]={&a,&b};
    for(unsigned p=0;p<2;++p)for(auto &h:plain[p]) {
        NativeAdrenoAbiBoAlloc request{page,12,0};NativeAdrenoAbiBoAllocReply reply{};
        if(both[p]->client.allocBo(&request,&reply,&gpu->clock)) {std::puts("alloc failed");std::fflush(stdout);_exit(1);}
        h=reply.handle;both[p]->map(h,both[p]->base+0x10000*both[p]->next++,3);
    }
    const auto submit19=[&](Process &p,const uint64_t *surfaces,unsigned n,const uint64_t *rest) {
        NativeAdrenoSubmitCommands commands{};
        commands.buffer_count=1;commands.buffers[0]={p.ib,p.base,16};
        uint64_t pins[19];
        for(unsigned i=0;i<19;++i) {
            pins[i]=i<n?surfaces[i]:rest[i-n];
            commands.accesses[commands.access_count++]={pins[i],0,(i<n?2u:1u)|uint32_t(i?NativeAdrenoAccessFlagRead:NativeAdrenoAccessFlagWrite),0};
        }
        commands.manifest_flags=NativeAdrenoManifestFlagHasManifest|NativeAdrenoManifestFlagComplete;
        uint8_t wire[NativeAdrenoAbiSubmitJobHeaderBytes+sizeof(NativeAdrenoAbiSubmitBuffer)+19*sizeof(NativeAdrenoAbiSubmitAccess)+sizeof pins];
        const size_t bytes=size_t(NativeAdrenoEncodeSubmitJob(commands,pins,19,0,wire,sizeof wire));
        NativeAdrenoPinTable table;NativeAdrenoAbiSubmitReply reply{};
        IOReturn status=table.prepare(wire,bytes,gpu->submit,p.client.capacity());
        if(status)std::printf("prepare bytes %zu cap %zu\n",bytes,size_t(p.client.capacity()));else status=p.client.dispatch(NativeAdrenoMethodSubmitJob,wire,bytes,&reply,sizeof reply,&gpu->clock,&table);
        if(status) {std::printf("submit19 failed %x\n",status);std::fflush(stdout);_exit(1);}
        return uint32_t(reply.fence);
    };
    const auto app19=[&](unsigned i) {const uint64_t t[3]={draw[i%3],draw[3],draw[4]};return submit19(a,t,3,plain[0]);};
    const auto ws19=[&](unsigned i) {const uint64_t t[8]={read[9+i%3],read[i%3],read[3],read[4],read[5],read[6],read[7],read[8]};return submit19(b,t,8,plain[1]);};
    for(unsigned i=0;i<12;++i) {gpu->complete(app19(i));gpu->complete(ws19(i));}
    const uint64_t three=cost(app19),four=cost(ws19);
    std::printf("%u app3 %llu ws8 %llu app19 %llu ws19 %llu\n",N,one,two,three,four);
    std::fflush(stdout);_exit(0);
}
