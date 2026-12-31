/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The display's lease against everything else that moves: over the real submit object, VM and rings (SubmitRig.h), a display that takes
 * its lease beside unfinished work (NativeAdrenoSubmit::writerOpen), clients that write the shown buffer or another, hangs,
 * recoveries, exits, fences across 2^32. The rule under test: while the lease stands, no unfinished job writes the buffer.
 *   test_leaserace [--threads] [seed [runs]]
 * host-test: NativeAdrenoMemory.cpp NativeAdrenoSmmuMemory.cpp NativeAdrenoVm.cpp NativeAdrenoRing.cpp A830Rings.cpp NativeAdrenoSubmit.cpp Adreno830Status.cpp tests/A830HostSched.cpp */
#include "SubmitRig.h"
#include "NativeAdrenoSurfaceFence.h"
#include "NativeAdrenoKopt.h"
#include <atomic>
#include <cstring>
#include <functional>
#include <random>
#include <thread>

namespace {
enum Manifest {None,Partial,Complete};
/* One buffer on the panel in turns, one that is not, both imported surfaces, as WindowServer's. */
struct Rig : SubmitRig {
    enum : uint64_t {FrontVa=FreeVa,BackVa=FreeVa+0x2000};
    std::unique_ptr<NativeAdrenoSurfaceFenceTable> table=std::make_unique<NativeAdrenoSurfaceFenceTable>();
    NativeAdrenoMemory front,back;
    IOMemoryDescriptor *surface;
    uint64_t frontHandle=0,backHandle=0,frontPage,backPage;
    std::atomic<bool> certified{false};   /* the lease stands and no unfinished job writes the buffer, said under Ring */
    Rig()
    {
        std::memset(static_cast<void *>(table.get()),0,sizeof(*table));
        void *task=reinterpret_cast<void *>(2);
        CHECK(!front.importTask(task,0x4000,8192,40,8192) && !back.importTask(task,0xa000,8192,40,8192));
        surface=IOMemoryDescriptor::withAddressRange(0x4000,8192,kIODirectionInOut|kIOMemoryMapperNone,task);
        CHECK(surface && !surface->prepare());
        frontPage=front.spans()[0].physical;backPage=back.spans()[0].physical;
        surface->physical_base=frontPage;
        CHECK(!vm.map(&front,0,FrontVa,3,0,2,&frontHandle) && !vm.map(&back,0,BackVa,3,0,2,&backHandle));
    }
    ~Rig()
    {
        CHECK(!vm.unmap(frontHandle) && !vm.unmap(backHandle) && !front.release() && !back.release() && !surface->complete());
        surface->release();
    }
    /* Job n (its tag), of a client; what it names beside its commands and what it says it writes. */
    IOReturn draw(uint32_t client,uint32_t queue,uint32_t n,bool namesFront,bool namesBack,bool writesFront,Manifest manifest,uint32_t *fence)
    {
        NativeAdrenoSubmitBuffer ib[3]={{handle,Va+n*256,64}};
        size_t count=1;
        if(namesFront)ib[count++]={frontHandle,FrontVa,64};
        if(namesBack)ib[count++]={backHandle,BackVa,64};
        uint64_t pages[2];
        uint32_t written=0;
        if(namesBack)pages[written++]=backPage;
        if(writesFront && manifest==Complete)pages[written++]=frontPage;
        const NativeAdrenoSurfaceWrites writes{table.get(),pages,written,manifest==Complete};
        uint32_t retry=0;
        return submit->submit(ib,count,client*NativeAdrenoSubmitRangeQueues+queue,fence,&retry,100+client,
            client?NativeAdrenoRingSourceExternal:NativeAdrenoRingSourceRender,
#ifdef ADRENO830_MACOS
            nullptr,
#endif
            nullptr,manifest==None?nullptr:&writes);
    }
    /* The order of the shell's acquire(): the lease first and without Ring, then the question that decides, under it. between(n) runs
     * where the lock is free: 0 before the lease stands, 1 once it does. */
    bool lease(const std::function<void(unsigned)> &between={})
    {
        if(between)between(0);
        uint64_t named=0;
        CHECK(vm.beginDisplayLease(surface,nullptr,0,&named)==&front && named==frontHandle);
        if(between)between(1);
        {
            NativeAdrenoSubmitGuard ring(submit.get(),NativeAdrenoSubmitLockRing);
            certified=!submit->writerOpen(named,frontPage,table.get());
        }
        if(!certified)vm.endDisplayLease(&front);
        return certified;
    }
    void endLease() {certified=false;vm.endDisplayLease(&front);}
    /* As native_adreno_display_lease() does on a refusal: returns the newest unfinished matching writer's 64-bit sequence, or 0 if granted. */
    uint64_t shortLease()
    {
        uint64_t named=0,blocking=0;
        CHECK(vm.beginDisplayLease(surface,nullptr,0,&named)==&front && named==frontHandle);
        {
            NativeAdrenoSubmitGuard ring(submit.get(),NativeAdrenoSubmitLockRing);
            certified=!submit->writerOpen(named,frontPage,table.get(),&blocking);
        }
        if(!certified)vm.endDisplayLease(&front);
        return blocking;
    }
};

/* A writer of the buffer at both places where a lease being taken leaves the lock free: it is found, or it finds the lease. */
void writersBetween()
{
    for(unsigned place=0;place<2;++place)for(const Manifest manifest:{Complete,Partial,None})for(const uint32_t client:{0u,1u}) {
        Rig rig;
        /* One that is not in the way is on another ring all along, and older. */
        uint32_t other=0,fence=0;
        CHECK(!rig.draw(2,0,1,false,true,false,Complete,&other));
        IOReturn status=kIOReturnNotReady;
        const bool taken=rig.lease([&](unsigned at) {if(at==place)status=rig.draw(client,0,2,true,false,true,manifest,&fence);});
        if(place==0) {
            CHECK(!status && fence && !taken && !rig.front.displayLease().held());
            rig.cp.work();
            CHECK(rig.lease());
        } else {
            CHECK(status==NativeAdrenoSubmitRetry && !fence && taken);
            CHECK(rig.front.displayLease().held() && !rig.front.displayLease().effective());   /* the shell's last look refuses it */
        }
        rig.endLease();
        CHECK(!rig.draw(client,0,3,true,false,true,manifest,&fence));   /* nobody waits for a lease that is gone */
        rig.cp.work();
        CHECK(rig.settled());
    }
    /* More than one writer, on rings of their own, over in the wrong order: refused until the last of them is over. */
    Rig rig;
    uint32_t first=0,second=0,third=0;
    CHECK(!rig.draw(1,0,1,true,false,true,Complete,&first) && !rig.draw(2,0,2,true,false,true,Partial,&second) &&
          !rig.draw(3,0,3,true,false,true,None,&third));
    unsigned refusals=0;
    for(;!rig.lease();++refusals) {
        CHECK(refusals<10000);
        if(!rig.cp.stepped())rig.cp.pass(100000);
    }
    CHECK(refusals && rig.ok(first) && rig.ok(second) && rig.ok(third));
    rig.endLease();
    rig.cp.work();
}

/* What the display does with a refusal: it waits for the job named, alone, and asks again. Jobs pass in any order over the rings, and
 * the fences go around 2^32 meanwhile. A lease never stands beside an unfinished writer, whoever was waited for. */
void waitsForOneJob()
{
    constexpr uint32_t clients[]={0,2,3};
    unsigned overtook=0;
    for(uint32_t seed=1;seed<=64;++seed) {
        std::mt19937 random(seed);
        Rig rig;
        if(seed%2)rig.submit->line().skip((uint64_t(seed)<<32)-1-random()%4);
        /* A program's older, long job that has nothing to do with the buffer (the CP may leave it), then up to three that write it. */
        uint32_t fence=0;
        rig.cp.lasts[SubmitRig::Tag+1]=40000000;
        CHECK(!rig.trySubmit(1,0,1,&fence));
        const uint64_t older=rig.submit->line().issuedSequence();
        std::vector<uint64_t> writers;
        for(uint32_t n=0;n<1+seed%3;++n) {
            const uint32_t client=clients[(n+seed)%3];
            rig.cp.lasts[SubmitRig::Tag+2+n]=1000+random()%3000000;
            CHECK(!rig.draw(client,n%2,2+n,true,false,true,Manifest(random()%3),&fence));
            writers.push_back(rig.submit->line().issuedSequence());
        }
        const auto &line=rig.submit->line();
        uint64_t blocker=0;
        for(unsigned tries=0;(blocker=rig.shortLease());++tries) {
            CHECK(tries<8 && std::find(writers.begin(),writers.end(),blocker)!=writers.end());   /* never the older one */
            for(unsigned looks=0;!line.passedAt(blocker);++looks) {
                CHECK(looks<100000);
                if(!rig.cp.stepped())rig.cp.pass(100000);
            }
            /* That one is over. The others may not be, and then the next try says so. */
        }
        for(const uint64_t at:writers)CHECK(line.passedAt(at));
        overtook+=!line.passedAt(older) && line.passedSequence()<writers.front();
        rig.endLease();
        rig.cp.work();
        CHECK(rig.settled());
    }
    CHECK(overtook);   /* leases that a wait for everything up to the blocker would still be waiting for */
    /* A recovery between the wait and the next try: the writer runs again, and is found again until it is over. */
    Rig rig;
    uint32_t fence=0;
    CHECK(!rig.draw(1,0,1,true,false,true,Complete,&fence));
    const uint64_t blocker=rig.shortLease();
    CHECK(blocker==fence);
    (void)rig.recover(false);
    CHECK(rig.submit->line().passedAt(blocker) || rig.shortLease()==blocker);
    rig.cp.work();
    CHECK(rig.submit->line().passedAt(blocker) && !rig.shortLease());
    rig.endLease();
    std::printf("waits for one job: 64 seeds, %u leases before older work was over\n",overtook);
}

struct Totals {unsigned taken=0,beside=0,refused=0,writersStopped=0,hangs=0,recoveries=0,exits=0,wrapped=0;} totals;

void model(uint32_t seed,bool wrap)
{
    std::mt19937 random(seed);
    Rig rig;
    if(wrap)rig.submit->line().skip((uint64_t(1+seed%3)<<32)-1-random()%60);
    const uint64_t first=rig.submit->line().issuedSequence();
    struct Job {uint64_t sequence;bool names,writes;};
    std::vector<Job> jobs;
    bool held=false,closed[4]={};
    uint32_t n=0;
    const auto open=[&](uint64_t sequence) {return !rig.submit->line().passedAt(sequence);};
    const auto check=[&] {
        CHECK(held==rig.front.displayLease().held());
        if(held)for(const Job &job:jobs)CHECK(!(job.writes && open(job.sequence)));       /* the rule */
        if(held)CHECK(rig.vm.unmap(rig.frontHandle)==kIOReturnBusy && rig.front.release()==kIOReturnBusy);
        jobs.erase(std::remove_if(jobs.begin(),jobs.end(),[&](const Job &job) {return !open(job.sequence);}),jobs.end());
    };
    const auto recover=[&](bool blame) {const auto done=rig.recover(blame);++totals.recoveries;totals.hangs+=done.culprit_fence!=0;};
    for(unsigned step=0;step<400 && n+1<SubmitRig::Jobs;++step) {
        const unsigned what=random()%32;
        if(what<12) {
            const uint32_t client=random()%4;
            if(closed[client])continue;
            const bool names=random()%2,writes=names && random()%2,namesBack=random()%2;
            const Manifest manifest=random()%4?Complete:random()%2?Partial:None;
            if(random()%6==0)rig.cp.lasts[SubmitRig::Tag+n+1]=random()%3000000;
            uint32_t fence=0;
            const IOReturn status=rig.draw(client,random()%3,++n,names,namesBack,writes,manifest,&fence);
            if(status) {
                CHECK(!fence && (status==kIOReturnBusy || status==NativeAdrenoSubmitRetry));
                if(rig.front.displayLease().held() && !rig.front.displayLease().effective())++totals.writersStopped;
                check();
                continue;
            }
            CHECK(!(held && writes));
            const uint64_t sequence=rig.submit->line().issuedSequence();
            CHECK(uint32_t(sequence)==fence);
            jobs.push_back({sequence,names,writes});
        } else if(what<21) {
            for(unsigned i=random()%4;i;--i)if(!rig.cp.stepped())rig.cp.pass(100000);
        } else if(what<26) {
            if(held)continue;
            bool work=false,named=false,written=false;
            for(const Job &job:jobs)if(open(job.sequence)) {work=true;named|=job.names;written|=job.writes;}
            held=rig.lease();
            CHECK(!(held && written) && (held || named));   /* never refused for another buffer's work */
            if(held) {++totals.taken;totals.beside+=work;} else ++totals.refused;
        } else if(what<28) {
            if(held)rig.endLease();
            held=false;
        } else if(what==28 && !jobs.empty()) {
            rig.hangAt(n);
            for(unsigned i=0;i<8;++i)if(!rig.cp.stepped())rig.cp.pass(1000000);
            recover(true);
        } else if(what==29) {
            if(random()%3==0)recover(false);   /* the watchdog was wrong, or a doorbell was lost */
        } else {
            const uint32_t client=1+random()%3;
            if(random()%4 || closed[client])continue;
            closed[client]=true;++totals.exits;
            (void)rig.submit->cancelContext(100+client);
        }
        check();
    }
    rig.cp.work();
    check();
    CHECK(jobs.empty() && rig.settled());
    if(held)rig.endLease();
    CHECK(rig.lease());                 /* the end of it all is in nobody's way */
    rig.endLease();
    totals.wrapped+=first>>32!=rig.submit->line().issuedSequence()>>32;
}

/* Clients, the GPU and the display on threads of their own. What runs is the judge: the CP reaching a job that writes the buffer
 * while its lease stands is the tear, or the freed page, that the lease exists against. */
void threads(uint32_t seed,unsigned rounds)
{
    Rig rig;
    std::atomic<bool> stop{false};
    std::atomic<unsigned> submitted{0},stopped{0},leases{0},refused{0},beside{0},written{0};
    const auto writer=[](uint32_t n) {return n%4==0;};
    std::vector<std::thread> clients;
    for(uint32_t client=0;client<4;++client)clients.emplace_back([&,client] {
        std::mt19937 random(seed*8+client);
        while(!stop) {
            const uint32_t n=random()%SubmitRig::Jobs;
            const bool writes=writer(n),names=writes || n%4==1;
            const Manifest manifest=writes?Manifest(random()%3):Complete;
            uint32_t fence=0;
            const IOReturn status=rig.draw(client,random()%2,n,names,n%2,writes,manifest,&fence);
            CHECK(!status || status==kIOReturnBusy || status==NativeAdrenoSubmitRetry);
            if(status) {++stopped;std::this_thread::yield();} else ++submitted;
        }
    });
    std::thread gpu([&] {
        std::mt19937 random(seed*8+5);
        while(!stop) {
            {
                /* As the interrupt's thread: Retire before Ring. */
                NativeAdrenoSubmitGuard retire(rig.submit.get(),NativeAdrenoSubmitLockRetire);
                NativeAdrenoSubmitGuard ring(rig.submit.get(),NativeAdrenoSubmitLockRing);
                const size_t before=rig.cp.ran.size();
                if(!rig.cp.stepped())rig.cp.pass(100000);
                for(size_t i=before;i<rig.cp.ran.size();++i) {
                    const uint32_t n=rig.cp.ran[i]-SubmitRig::Tag;   /* past Jobs: the surfaces' own addresses, not a job's tag */
                    if(n<SubmitRig::Jobs && writer(n)) {++written;CHECK(!rig.certified);}
                }
                if(rig.cp.ran.size()>100000)rig.cp.ran.clear();
            }
            if(random()%4==0)std::this_thread::yield();
        }
    });
    std::thread display([&] {
        std::mt19937 random(seed*8+6);
        for(unsigned round=0;round<rounds;++round) {
            const bool busy=rig.submit->line().passedSequence()!=rig.submit->line().issuedSequence();
            if(!rig.lease()) {++refused;std::this_thread::yield();continue;}
            ++leases;beside+=busy;
            for(unsigned i=random()%64;i;--i)std::this_thread::yield();
            CHECK(rig.front.displayLease().held());
            if(random()%8) {rig.endLease();continue;}
            /* the last reference to it goes under Ring */
            NativeAdrenoSubmitGuard ring(rig.submit.get(),NativeAdrenoSubmitLockRing);
            rig.endLease();
        }
        stop=true;
    });
    display.join();gpu.join();
    for(std::thread &client:clients)client.join();
    rig.cp.work();
    CHECK(rig.settled() && submitted && leases && refused && stopped && beside && written);
    std::printf("threads, seed %u: %u jobs, %u refused; %u leases, %u with work on the rings, %u refused\n",seed,submitted.load(),
        stopped.load(),leases.load(),beside.load(),refused.load());
}
}

int main(int argc,char **argv)
{
    const bool threaded=argc>1 && !std::strcmp(argv[1],"--threads");
    if(threaded) {--argc;++argv;}
    const uint32_t seed=argc>1?uint32_t(std::strtoul(argv[1],nullptr,0)):1;
    const unsigned runs=argc>2?unsigned(std::atoi(argv[2])):threaded?3:120;
    NativeAdrenoMemory::setKopt(native_adreno_kopt|NativeAdrenoKoptImportPreflight);
    if(!threaded) {
        writersBetween();
        waitsForOneJob();
        for(unsigned run=0;run<runs;++run)model(seed+run,run%2);
        std::printf("%u seeds: %u leases (%u beside work), %u refusals, %u writers held back, %u recoveries (%u hangs), %u exits, "
            "%u times across 2^32\n",runs,totals.taken,totals.beside,totals.refused,totals.writersStopped,
            totals.recoveries,totals.hangs,totals.exits,totals.wrapped);
        if(runs>=60)CHECK(totals.beside>100 && totals.refused>100 && totals.writersStopped>100 && totals.hangs>10 && totals.exits>10 &&
            totals.wrapped>10);
    }
    for(unsigned run=0;run<(threaded?runs:1);++run)threads(seed+run,threaded?1500:4000);
    std::printf("PASS: while the display's lease stands no unfinished job writes its buffer; other buffers' work goes on\n");
    return 0;
}
