/* SPDX-License-Identifier: MIT */
/* What submit() admits, refuses and answers a client that comes too early, over the real VM and the four rings (SubmitRig.h). Who gets
 * which ring is test_preempt.cpp's, what a hang costs test_isolation.cpp's.
 * host-test: NativeAdrenoMemory.cpp NativeAdrenoSmmuMemory.cpp NativeAdrenoVm.cpp NativeAdrenoRing.cpp A830Rings.cpp NativeAdrenoSubmit.cpp Adreno830Status.cpp tests/A830HostSched.cpp */
#include "SubmitRig.h"
#include "NativeAdrenoKopt.h"
#include "NativeAdrenoSurfaceFence.h"
#include <atomic>
#include <string>
#include <thread>

namespace {
constexpr uint32_t Queues=NativeAdrenoSubmitRangeQueues;
NativeAdrenoRanges rangeSet(std::initializer_list<uint32_t> ranges) {NativeAdrenoRanges set;for(const uint32_t r:ranges)(void)set.add(r);return set;}
void extSetting(uint32_t value) {__atomic_store_n(&adreno830_ext_inflight,value,__ATOMIC_RELAXED);}
NativeAdrenoSubmitRetryInfo retries(const NativeAdrenoSubmit &submit)
{
    NativeAdrenoSubmitRetryInfo info;
    submit.retryInfo(info);
    return info;
}
bool onlyReason(const NativeAdrenoSubmitRetryInfo &info,NativeAdrenoSubmitRetryReason reason,uint64_t count)
{
    for(unsigned i=0;i<NativeAdrenoRetryReasons;++i)if(info.reasons[i]!=(i==reason?count:0))return false;
    return true;
}
/* microseconds of the machine's time; a pause lets a millisecond go by */
struct Pauses {SubmitRig &rig;unsigned count=0;};
NativeAdrenoRingClock clockOf(Pauses &pauses)
{
    return {&pauses,[](void *) {return a830Now()/1000;},[](void *c) {auto &p=*static_cast<Pauses *>(c);++p.count;p.rig.cp.pass(1000000);return 0;}};
}

/* A display lease begins while the GPU has work: nothing that may still write the surface is unfinished, whatever else is. */
void displayLeaseSeesWriters()
{
    SubmitRig p;
    NativeAdrenoSubmit &submit=*p.submit;
    NativeAdrenoMemory surface,other;
    uint64_t shown=0,drawn=0,named=0;
    CHECK(!surface.allocate(8192,40,false,8192) && !surface.makeWriteCombined() && !p.vm.map(&surface,0,SubmitRig::FreeVa,3,0,2,&shown));
    CHECK(!other.allocate(8192,40,false,8192) && !other.makeWriteCombined() && !p.vm.map(&other,0,SubmitRig::FreeVa+0x2000,3,0,2,&drawn));
    auto *memory=IOMemoryDescriptor::withAddressRange(0x8000,8192,kIODirectionInOut|kIOMemoryMapperNone,reinterpret_cast<void *>(2));
    CHECK(memory && !memory->prepare());
    memory->physical_base=surface.spans()[0].physical;
    (void)p.vm.beginDisplayLease(memory,nullptr,0,&named);   /* the page walk may refuse the rig's own memory: the handle is what counts */
    if(named) {CHECK(named==shown);p.vm.endDisplayLease(&surface);}
    const uint64_t page=surface.spans()[0].physical,next=other.spans()[0].physical;
    auto table=std::make_unique<NativeAdrenoSurfaceFenceTable>();
    const auto open=[&](const NativeAdrenoSurfaceFenceTable *with,uint64_t *blocker=nullptr) {
        NativeAdrenoSubmitGuard ring(&submit,NativeAdrenoSubmitLockRing);
        return submit.writerOpen(shown,page,with,blocker);
    };
    const NativeAdrenoSubmitBuffer ib{p.handle,SubmitRig::Va,4096},uses[3]={ib,{shown,SubmitRig::FreeVa,4096},{drawn,SubmitRig::FreeVa+0x2000,4096}};
    enum What {Reads,Writes,Unsaid,NoRecord};
    const auto job=[&](size_t names,What what) {   /* 3: the surface and the next one, 1: neither */
        const uint64_t pages[]={what==Writes?page:next};
        const NativeAdrenoSurfaceWrites writes{table.get(),pages,1,what!=Unsaid};
        uint32_t fence=0,retry=0;
        CHECK(!submit.submit(uses,names,0,&fence,&retry,0,0,
#ifdef ADRENO830_MACOS
                             nullptr,
#endif
                             nullptr,what==NoRecord?nullptr:&writes) && fence);
        return fence;
    };
    const auto finish=[&] {p.cp.run();CHECK(!submit.retireCompleted() && !submit.outstanding());};
    uint64_t blocker=99;
    CHECK(!open(table.get(),&blocker) && !blocker && !open(nullptr));
    /* Drawn, over, and shown while the next frame is drawn over it: the case of every frame of a drag. */
    const uint32_t first=job(3,Writes);
    const uint64_t firstSeq=submit.line().issuedSequence();
    CHECK(open(table.get(),&blocker) && blocker==firstSeq && uint32_t(blocker)==first && open(nullptr));
    const uint32_t second=job(3,Writes);
    const uint64_t secondSeq=submit.line().issuedSequence();
    CHECK(open(table.get(),&blocker) && blocker==secondSeq && uint32_t(blocker)==second);
    (void)job(1,Reads);   /* does not name the surface: must not replace the newest writer's sequence */
    CHECK(open(table.get(),&blocker) && blocker==secondSeq);
    finish();
    CHECK(!open(table.get(),&blocker) && !blocker);
    (void)job(3,Reads);
    CHECK(submit.outstanding() && !open(table.get()));
    CHECK(open(nullptr));   /* without the table a job that names it can be its writer */
    /* A job that does not say what it writes and does not name the surface cannot write it; for the reader before it the table no
     * longer tells the two apart. */
    (void)job(1,Unsaid);
    CHECK(open(table.get()));
    finish();
    (void)job(1,Unsaid);
    CHECK(submit.outstanding() && !open(table.get()));
    (void)job(3,Reads);
    CHECK(!open(table.get()));
    finish();
    for(const What what:{Writes,Unsaid,NoRecord}) {
        (void)job(3,what);
        CHECK(open(table.get()));
        p.cp.run();
        CHECK(!open(table.get()));   /* over, though nobody has taken its slot back yet */
        finish();
        CHECK(!open(table.get()));
    }
    memory->complete();memory->release();
    CHECK(!p.vm.unmap(shown) && !p.vm.unmap(drawn) && !surface.release() && !other.release());
}

void displayLeaseBlocksWriters()
{
    using F=pianodisplay::LeaseFailure;
    const auto savedKopt=native_adreno_kopt;
    NativeAdrenoMemory::setKopt(savedKopt|NativeAdrenoKoptImportPreflight);
    SubmitRig p;
    NativeAdrenoSubmit &submit=*p.submit;
    const auto now=[&] {return pianodisplay::Fence{2,1ull<<63,0,submit.lastSubmitted(),submit.line().lowWater()};};
    NativeAdrenoMemory backing,alias;
    constexpr uint64_t iova=SubmitRig::FreeVa, aliasIova=SubmitRig::FreeVa+0x2000;
    constexpr size_t bytes=8192;
    void *task=reinterpret_cast<void *>(2);
    CHECK(backing.importTask(task,0x4000,bytes,40,bytes)==kIOReturnSuccess);
    auto *surface=IOMemoryDescriptor::withAddressRange(0x8000,bytes,kIODirectionInOut|kIOMemoryMapperNone,task);
    CHECK(surface && surface->prepare()==kIOReturnSuccess);
    const auto refusal=[&](F expected,uint32_t usage=0) {
        pianodisplay::LeaseDiagnostic diagnostic;
        CHECK(!p.vm.beginDisplayLease(surface,&diagnostic));
        CHECK(diagnostic.failure==expected && diagnostic.usage==usage);
    };
    refusal(F::firstUnmapped);
    const auto original=surface->physical_base;
    surface->physical_base=0;
    refusal(F::firstMissing);
    surface->physical_base=original+1;
    refusal(F::firstAlign);
    surface->physical_base=backing.spans()[0].physical;
    uint64_t handle=0,aliasHandle=0;
    CHECK(p.vm.map(&backing,0,iova,1,0,2,&handle)==kIOReturnSuccess);
    refusal(F::mappingWritable,1);
    CHECK(p.vm.unmap(handle)==kIOReturnSuccess);
    CHECK(p.vm.map(&backing,0,iova,3,0,2,&handle)==kIOReturnSuccess);
    surface->bytes=4096;
    refusal(F::importLength,3);
    surface->bytes=bytes;
    const auto nextPhysical=fixture.next_physical;
    fixture.next_physical=surface->physical_base;
    CHECK(alias.importTask(task,0xa000,bytes,40,bytes)==kIOReturnSuccess);
    fixture.next_physical=nextPhysical;
    /* Compared once for one wiring, until another range of the VM takes one of the pages (the index of a VM without paged tables). */
    for(unsigned frame=0;frame<3;++frame) {
        const auto compared=native_adreno_lease_pages[1];
        CHECK(p.vm.beginDisplayLease(surface,nullptr,7)==&backing && native_adreno_lease_pages[1]-compared==!frame);
        p.vm.endDisplayLease(&backing);
    }
    NativeAdrenoMemory last;   /* the surface's second page alone */
    fixture.next_physical=backing.spans()[1].physical;
    CHECK(last.importTask(task,0xc000,4096,40,4096)==kIOReturnSuccess);
    fixture.next_physical=nextPhysical;
    CHECK(p.vm.map(&last,0,aliasIova,3,0,2,&aliasHandle)==kIOReturnSuccess);
    pianodisplay::LeaseDiagnostic shared;
    CHECK(!p.vm.beginDisplayLease(surface,&shared,7) && shared.failure==F::pageAlias);
    CHECK(p.vm.unmap(aliasHandle)==kIOReturnSuccess);
    CHECK(p.vm.map(&alias,0,aliasIova,3,0,2,&aliasHandle)==kIOReturnSuccess);
    refusal(F::firstAlias);  // somebody else can reach these pages
    CHECK(p.vm.unmap(aliasHandle)==kIOReturnSuccess);

    const pianodisplay::Fence target{2,1ull<<63,0,1,1};
    uint32_t fence=0,retry=7;
    const NativeAdrenoSubmitBuffer ib{p.handle,SubmitRig::Va,4096},leased{handle,iova,4096};   /* the second names the surface */
    CHECK(submit.submit(&ib,1,0,&fence)==kIOReturnSuccess && fence==1);
    CHECK(!now().covers(target));
    p.cp.run();
    CHECK(submit.attachLocks(nullptr)==kIOReturnSuccess);
    struct IssueLock {
        std::mutex locks[3];
        std::atomic<unsigned> attempts{0};
        NativeAdrenoVm *vm=nullptr;
        NativeAdrenoMemory *ending=nullptr;   /* its lease ends just before the Ring lock's attempt number endAt */
        unsigned endAt=0;
        IOMemoryDescriptor *beginning=nullptr;   /* or its lease begins there */
    } issue;
    const NativeAdrenoSubmitLocks locks{&issue,[](void *cookie,NativeAdrenoSubmitLock which) {
        auto &lock=*static_cast<IssueLock *>(cookie);
        if(which==NativeAdrenoSubmitLockRing && ++lock.attempts==lock.endAt) {
            if(lock.beginning)CHECK(lock.vm->beginDisplayLease(lock.beginning)==lock.ending);
            else lock.vm->endDisplayLease(lock.ending);
        }
        lock.locks[which].lock();
    },[](void *cookie,NativeAdrenoSubmitLock which) {
        static_cast<IssueLock *>(cookie)->locks[which].unlock();
    }};
    CHECK(submit.attachLocks(&locks)==kIOReturnSuccess);
    IOReturn blocked=kIOReturnSuccess;
    std::thread writer;
    {
        NativeAdrenoSubmitGuard ring(&submit,NativeAdrenoSubmitLockRing);
        CHECK(now().covers(target));
        const unsigned attempts=issue.attempts;
        writer=std::thread([&] {
            blocked=submit.submit(&leased,1,0,&fence,&retry);
        });
        while(issue.attempts==attempts)std::this_thread::yield();
        CHECK(submit.lastSubmitted()==1);
        CHECK(p.vm.beginDisplayLease(surface)==&backing && backing.displayLease().effective());
        refusal(F::bufferHeld,3);  // exactly one lease per backing
    }
    writer.join();
    CHECK(blocked==NativeAdrenoSubmitRetry);
    CHECK(backing.makeWriteCombined()==kIOReturnBusy && backing.release()==kIOReturnBusy);
    CHECK(!fence && !retry && submit.lastSubmitted()==1 && !backing.displayLease().effective());
    CHECK(p.vm.unmap(handle)==kIOReturnBusy && backing.deviceReferences()==1);
    CHECK(p.vm.map(&alias,0,aliasIova,3,0,2,&aliasHandle)==kIOReturnBusy && !aliasHandle);
    CHECK(submit.submit(&ib,1,0,&fence,&retry)==kIOReturnSuccess && fence==2);  // it does not name the surface
    p.vm.endDisplayLease(&backing);
    p.vm.endDisplayLease(&backing);
    CHECK(!backing.displayLease().held());
    /* The display takes its lease after the job's holds and before submit() is back under Ring: the hold goes back and the job waits. */
    issue.vm=&p.vm;issue.ending=&backing;issue.beginning=surface;issue.endAt=issue.attempts+2;
    const auto stats=submit.stats();
    CHECK(submit.submit(&leased,1,0,&fence,&retry)==NativeAdrenoSubmitRetry && !fence && !retry);
    CHECK(backing.displayLease().held() && submit.stats().retries==stats.retries+1 && submit.stats().busy==stats.busy);
    CHECK(onlyReason(retries(submit),NativeAdrenoRetryLease,2));   /* the writer's lease refusal above, then this one */
    CHECK(backing.deviceReferences()==1 && submit.stats().submissions==stats.submissions);
    /* And one that ends in the same place is in nobody's way. */
    issue.beginning=nullptr;issue.endAt=issue.attempts+2;
    CHECK(submit.submit(&leased,1,0,&fence,&retry)==kIOReturnSuccess && fence==3 && !backing.displayLease().held());
    CHECK(onlyReason(retries(submit),NativeAdrenoRetryLease,2));
    issue.endAt=0;
    CHECK(submit.submit(&ib,1,0,&fence)==kIOReturnSuccess && fence==4);
    p.cp.run();
    CHECK(!submit.outstanding() && submit.wait(4,nullptr,0)==kIOReturnSuccess && submit.attachLocks(nullptr)==kIOReturnSuccess);
    CHECK(p.vm.unmap(handle)==kIOReturnSuccess && backing.release()==kIOReturnSuccess && alias.release()==kIOReturnSuccess);
    CHECK(surface->complete()==kIOReturnSuccess);
    surface->release();
    NativeAdrenoMemory::setKopt(savedKopt);
}

void retryFields()
{
    NativeAdrenoSubmitRetryInfo info{};
    for(unsigned i=0;i<NativeAdrenoRetryReasons;++i)info.reasons[i]=10+i;
    info.transient_bytes=20;info.transient_peak=21;info.limit=22;info.pressure=NativeAdrenoPressureUrgent;
    std::string line;
    uint64_t value=0;
    for(unsigned field=0;field<NativeAdrenoSubmitRetryFields;++field) {
        const char *name=NativeAdrenoSubmitRetryField(info,field,value);
        CHECK(name);
        line+=(field?" ":"")+std::string(name)+"="+std::to_string(value);
    }
    CHECK(line=="transient=10 slot=11 power=12 recovery=13 lease=14 transient_bytes=20 transient_peak=21 limit=22 pressure=2");
    CHECK(!NativeAdrenoSubmitRetryField(info,NativeAdrenoSubmitRetryFields,value));
    /* The shell's own answers (a power transition, a recovery in progress) count through noteRetry. */
    NativeAdrenoSubmit submit;
    submit.noteRetry(NativeAdrenoRetryPower);submit.noteRetry(NativeAdrenoRetryPower);
    CHECK(onlyReason(retries(submit),NativeAdrenoRetryPower,2));
}

/* The memory of the jobs in flight, whichever rings they are on. */
void transientOverlap()
{
    SubmitRig p;
    NativeAdrenoSubmit &submit=*p.submit;
    constexpr uint64_t MiB=1u<<20;
    uint32_t pressure=NativeAdrenoPressureNormal,fence=0,retry=0;
    const NativeAdrenoSubmitBuffer buffer{p.handle,SubmitRig::Va,4096};
    const auto issue=[&](uint32_t range,uint64_t bytes) {
        return submit.submit(&buffer,1,range*Queues,&fence,&retry,range,NativeAdrenoRingSourceExternal
#ifdef ADRENO830_MACOS
            ,nullptr
#endif
            ,nullptr,nullptr,nullptr,bytes);
    };
    const auto info=[&](bool render_server=false) {
        NativeAdrenoAbiTransientInfo result{};
        submit.transientInfo(render_server,result);
        return result;
    };
    submit.configureTransientOverlap(100*MiB,nullptr);
    CHECK(info().pressure==NativeAdrenoPressureCritical && !info().overlap_bytes);
    submit.configureTransientOverlap(100*MiB,&pressure);
    extSetting(5);
    CHECK(info().job_slots==5 && info(true).job_slots==NativeAdrenoSubmitSharedJobs+1);
    extSetting(1);
    CHECK(info().job_slots==1);
    CHECK(issue(1,48*MiB)==kIOReturnSuccess && fence==1);
    CHECK(issue(2,48*MiB)==kIOReturnSuccess && fence==2 && info().inflight_bytes==96*MiB);
    CHECK(issue(3,48*MiB)==NativeAdrenoSubmitRetry && !fence && retry && submit.issued(retry) && info().inflight_bytes==96*MiB);
    {
        const auto r=retries(submit);
        CHECK(onlyReason(r,NativeAdrenoRetryTransient,1) && r.transient_bytes==96*MiB && r.transient_peak==96*MiB &&
              r.limit==100*MiB && r.pressure==NativeAdrenoPressureNormal);
    }
    /* The fence it was told to sleep on is the one that lets it in. */
    p.cp.settle();
    while(p.open(retry))CHECK(p.cp.stepped());
    CHECK(submit.outstanding()==1 && issue(3,48*MiB)==kIOReturnSuccess && fence==3 && info().inflight_bytes==96*MiB);
    pressure=NativeAdrenoPressureWarning;
    CHECK(info().overlap_bytes==50*MiB && issue(4,4*MiB)==NativeAdrenoSubmitRetry);
    CHECK(retries(submit).limit==50*MiB && retries(submit).pressure==NativeAdrenoPressureWarning);
    pressure=NativeAdrenoPressureCritical;
    CHECK(!info().overlap_bytes && issue(4,120*MiB)==NativeAdrenoSubmitRetry);
    CHECK(onlyReason(retries(submit),NativeAdrenoRetryTransient,3) && !retries(submit).limit);
    p.cp.run();
    CHECK(issue(4,120*MiB)==kIOReturnSuccess && fence==4 && info().inflight_bytes==120*MiB);
    CHECK(issue(5,MiB)==NativeAdrenoSubmitRetry && retry==4 && info().inflight_bytes==120*MiB);
    /* A recovery that runs the job again keeps its charge, and the job's end returns it. */
    p.recover(false);
    CHECK(info().inflight_bytes==120*MiB);
    p.cp.run();
    CHECK(p.ok(4) && !info().inflight_bytes && !retries(submit).transient_bytes && retries(submit).transient_peak==120*MiB);
    CHECK(onlyReason(retries(submit),NativeAdrenoRetryTransient,4) && p.settled());
}

/* One submission: its packet on the ring of its program, its references until it is over, and nothing written to the SMMU. */
void one()
{
    SubmitRig p;
    NativeAdrenoSubmit &submit=*p.submit;
    const NativeAdrenoSubmitBuffer buffer{p.handle,SubmitRig::Va,4096};
    uint32_t fence=0,retry=7;
    const std::vector<uint32_t> smmu(std::begin(p.smmu->mmio),std::end(p.smmu->mmio));
#ifdef ADRENO830_MACOS
    NativeAdrenoSubmitSpanTotals spans0,spans1,spans2;
    NativeAdrenoSpanRead(spans0);
#endif
    CHECK(submit.submit(&buffer,1,8,&fence,&retry,5)==kIOReturnSuccess && fence==1 && !retry);
#ifdef ADRENO830_MACOS
    NativeAdrenoSpanRead(spans1);
    const auto delta=[](const NativeAdrenoSubmitSpanTotals &a,const NativeAdrenoSubmitSpanTotals &b,NativeAdrenoSubmitSpan span,
                        uint64_t calls,uint64_t items) {
        return b.calls[span]-a.calls[span]==calls && b.items[span]-a.items[span]==items && b.ticks[span]>=a.ticks[span];
    };
    CHECK(delta(spans0,spans1,NativeAdrenoSpanPrepare,1,0) && delta(spans0,spans1,NativeAdrenoSpanHold,1,1) &&
          delta(spans0,spans1,NativeAdrenoSpanRelock,1,0) && delta(spans0,spans1,NativeAdrenoSpanRelease,0,0) &&
          delta(spans0,spans1,NativeAdrenoSpanCharge,0,0) && delta(spans0,spans1,NativeAdrenoSpanSurface,0,0));
    CHECK(spans1.ticks[NativeAdrenoSpanHold]-spans0.ticks[NativeAdrenoSpanHold]<=
          spans1.ticks[NativeAdrenoSpanPrepare]-spans0.ticks[NativeAdrenoSpanPrepare]);
#endif
    CHECK(!std::memcmp(smmu.data(),p.smmu->mmio,sizeof p.smmu->mmio));
    CHECK(p.cp.onRing()==1 && !p.cp.onRing(A830Rings::Desktop));
    const unsigned ring=p.cp.onRing(1)?1:p.cp.onRing(2)?2:3;
    const uint32_t *words=p.cp.ringWords(ring);
    unsigned found=0;
    for(uint32_t at=0;at<p.cp.rings[ring].writeIndex();at+=1+(words[at]>>28==4?words[at]&0x7f:words[at]&0x3fff))
        if(words[at]>>28==7 && (words[at]>>16&0x7f)==A8XX_PM4_CP_INDIRECT_BUFFER) {
            CHECK((words[at]&0x3fff)==3 && words[at+1]==SubmitRig::Va && !words[at+2] && words[at+3]==1024);++found;
        }
    CHECK(found==1);
    CHECK(p.object.deviceReferences()==p.idle+1 && submit.outstanding()==1 && submit.stats().references_held==1);
    CHECK(submit.issued(1) && !submit.issued(2) && !submit.completed(1) && !p.vm.idle(p.handle) && p.vm.unmap(p.handle)==kIOReturnBusy);
    CHECK(submit.detach()==kIOReturnBusy && submit.attachLocks(nullptr)==kIOReturnBusy);
    Pauses pauses{p};
    NativeAdrenoRingClock clock=clockOf(pauses);
    CHECK(submit.wait(1,nullptr,0)==kIOReturnTimeout && submit.stats().timeouts==1);
    p.cp.hang_at=SubmitRig::Tag;                       /* it is not over yet, however often the wait looks */
    CHECK(submit.wait(1,&clock,3000)==kIOReturnTimeout && submit.stats().timeouts==2 && pauses.count==3);
    p.cp.hang_at=0;
    p.cp.irq=[&] {p.cp.rings.look();};                 /* the waiter retires its own job */
    CHECK(p.cp.stepped() && submit.completed(1) && submit.wait(1,&clock,1000)==kIOReturnSuccess);
#ifdef ADRENO830_MACOS
    NativeAdrenoSpanRead(spans2);
    CHECK(delta(spans1,spans2,NativeAdrenoSpanRelease,1,1) && delta(spans1,spans2,NativeAdrenoSpanReleaseRelock,1,0) &&
          delta(spans1,spans2,NativeAdrenoSpanCharge,1,0) && delta(spans1,spans2,NativeAdrenoSpanPrepare,0,0));
    for(unsigned span=0;span<NativeAdrenoSpans;++span)CHECK(NativeAdrenoSpanName(span));
    CHECK(!NativeAdrenoSpanName(NativeAdrenoSpans) && std::string(NativeAdrenoSpanName(NativeAdrenoSpanReleaseRelock))=="release_relock");
#endif
    CHECK(p.settled() && submit.stats().completed==1 && submit.stats().references_retired==1 && p.vm.idle(p.handle));
    CHECK(submit.wait(1,nullptr,0)==kIOReturnSuccess && submit.wait(2,nullptr,0)==kIOReturnBadArgument);
}

/* Refusals come before references, packets and fences. */
void refusals()
{
    SubmitRig p;
    NativeAdrenoSubmit &submit=*p.submit;
    static NativeAdrenoSubmitBuffer many[NativeAdrenoSubmitMaxBuffers+1];
    for(auto &b:many)b={p.handle,SubmitRig::Va,4096};
    uint32_t fence=0;
    const auto refused=[&](NativeAdrenoSubmitBuffer b) {return submit.submit(&b,1,0,&fence)==kIOReturnBadArgument && !fence;};
    CHECK(submit.submit(nullptr,1,0,&fence)==kIOReturnBadArgument && submit.submit(many,1,0,nullptr)==kIOReturnBadArgument);
    CHECK(refused({p.handle,SubmitRig::Va,0}) && refused({p.handle,SubmitRig::Va,4098}));
    CHECK(refused({p.handle,SubmitRig::Va+SubmitRig::Bytes,4096}) && refused({p.handle,SubmitRig::Va,SubmitRig::Bytes+4}));
    CHECK(refused({p.handle+7,SubmitRig::Va,4096}));
    CHECK(submit.submit(many,1,NativeAdrenoSubmitRangeLimit*Queues,&fence)==kIOReturnBadArgument);
    CHECK(submit.submit(many,NativeAdrenoSubmitMaxBuffers+1,0,&fence)==kIOReturnBadArgument && !fence);
    CHECK(p.settled() && !p.cp.onRing() && !submit.lastSubmitted());
    /* The same buffer twice is one reference. */
    CHECK(submit.submit(many,2,0,&fence)==kIOReturnSuccess && fence==1 && p.object.deviceReferences()==p.idle+1);
    p.cp.run();
    CHECK(p.ok(1) && p.settled());

    NativeAdrenoSubmit idle;
    NativeAdrenoRanges ranges;
    CHECK(idle.attach(nullptr,&p.cp.rings)==kIOReturnBadArgument && idle.attach(&p.vm,nullptr)==kIOReturnBadArgument);
    CHECK(idle.detach()==kIOReturnNotReady && idle.halt()==kIOReturnNotReady && !idle.issued(1) && !idle.lastSubmitted());
    CHECK(idle.rangesInFlight(0,0,1,&ranges)==kIOReturnNotReady && !ranges);
}

/* A pool slot for the first job of any program, twelve shared ones. Only who has work in flight is told Busy. */
void slots()
{
    SubmitRig p;
    NativeAdrenoSubmit &submit=*p.submit;
    extSetting(1);
#ifdef ADRENO830_MACOS
    CHECK(NativeAdrenoSubmitPoolJobs==64 && NativeAdrenoSubmitSharedJobs==12 && NativeAdrenoSubmitJobs==76);
#else
    CHECK(NativeAdrenoSubmitPoolJobs==32 && NativeAdrenoSubmitSharedJobs==12 && NativeAdrenoSubmitJobs==44);
#endif
    const NativeAdrenoSubmitBuffer buffer{p.handle,SubmitRig::Va,256};
    uint32_t fence=0,retry=0;
    for(uint32_t n=1;n<=1+NativeAdrenoSubmitSharedJobs;++n)
        CHECK(submit.submit(&buffer,1,3,&fence,nullptr,5,NativeAdrenoRingSourceRender)==kIOReturnSuccess && fence==n);
    const uint32_t busy=submit.stats().busy;
    CHECK(submit.submit(&buffer,1,0,&fence)==kIOReturnBusy && !fence && submit.stats().busy==busy+1);
    CHECK(onlyReason(retries(submit),NativeAdrenoRetrySlot,1));
    CHECK(submit.rangeOutstanding(0,Queues) && submit.queueOutstanding(3) && !submit.queueOutstanding(0));
    const auto far=[](uint32_t n) {return n*433+n%7;};
    const auto queueOf=[&](uint32_t n) {return far(n)*Queues+n%Queues;};
    for(uint32_t n=1;n<NativeAdrenoSubmitPoolJobs;++n)CHECK(submit.submit(&buffer,1,queueOf(n),&fence,nullptr,5+n)==kIOReturnSuccess);
    CHECK(submit.outstanding()==NativeAdrenoSubmitJobs && p.cp.onRing()==A830Rings::Count-1+NativeAdrenoSubmitRingDepth);
    CHECK(submit.rangeOutstanding(far(NativeAdrenoSubmitPoolJobs-1)*Queues,Queues));
    CHECK(submit.submit(&buffer,1,queueOf(1),&fence,nullptr,6)==kIOReturnBusy);
    const uint32_t last=65535*Queues;
    CHECK(submit.submit(&buffer,1,last,&fence,&retry,99)==NativeAdrenoSubmitRetry && !fence && retry==1);
    CHECK(onlyReason(retries(submit),NativeAdrenoRetrySlot,3));
    /* The bounded loop around it sleeps on that fence, and gets in once another program's job is over, with no wait() of anyone's. */
    p.cp.irq=[&] {p.cp.rings.look();};
    unsigned sleeps=0;
    uint64_t now=0;
    const uint32_t sweeps=submit.stats().sweeps;
    CHECK(NativeAdrenoSubmitWithRetry([&](uint32_t *r) {return submit.submit(&buffer,1,last,&fence,r,99);},
        [&](uint32_t f,uint64_t deadline) {++sleeps;now+=100;CHECK(submit.issued(f) && deadline==NativeAdrenoSubmitRetryLimitUs);p.cp.stepped();},
        [&] {return now;})==kIOReturnSuccess);
    CHECK(sleeps && submit.stats().sweeps>sweeps && submit.rangeOutstanding(last,Queues));
    p.cp.irq=[&] {p.cp.rings.look();p.retire();};
    p.cp.run();
    CHECK(p.settled() && p.cp.ran.size()==NativeAdrenoSubmitJobs+1);
    /* With nothing that ends in 200 ms it becomes Busy; every other answer goes through at once. */
    unsigned calls=0;
    now=0;sleeps=0;
    CHECK(NativeAdrenoSubmitWithRetry([&](uint32_t *) {++calls;return NativeAdrenoSubmitRetry;},[&](uint32_t,uint64_t) {++sleeps;now+=50000;},
        [&] {return now;})==kIOReturnBusy && sleeps==4 && calls==5);
    calls=0;
    CHECK(NativeAdrenoSubmitWithRetry([&](uint32_t *) {++calls;return kIOReturnBadArgument;},[&](uint32_t,uint64_t) {CHECK(0);},
        [&] {return now;})==kIOReturnBadArgument && calls==1);
}

/* machdep.piano_gpu_ext_inflight: how many jobs an application has in flight, and what stays the desktop's. */
unsigned extInflight()
{
    unsigned cases=0;
    static_assert(NativeAdrenoSubmitMaxExtInflight==6 && NativeAdrenoSubmitExtSharedJobs==5 &&
                  NativeAdrenoSubmitSharedJobs-NativeAdrenoSubmitExtSharedJobs==7,"the external window is the newest five shared slots");
    for(const uint32_t setting:{0u,1u,2u,4u,6u,7u,100u}) {
        const uint32_t limit=setting<2?1:setting>6?6:setting;
        SubmitRig p;
        extSetting(setting);
        __atomic_store_n(&adreno830_gap_jobs_peak,0u,__ATOMIC_RELAXED);
        uint32_t fence=0;
        std::vector<uint32_t> nine;
        for(uint32_t n=0;n<limit;++n)nine.push_back(p.job(9,n%Queues,n));
        const uint32_t busy=p.submit->stats().busy;
        CHECK(p.trySubmit(9,0,0,&fence)==kIOReturnBusy && !fence && p.submit->stats().busy==busy+1);
        CHECK(p.submit->outstanding()==limit && __atomic_load_n(&adreno830_gap_jobs_peak,__ATOMIC_RELAXED)==limit);
        p.job(10,0,20);                                /* its own slot; its second finds the window as 9 left it */
        CHECK(p.trySubmit(10,1,21,&fence)==kIOReturnBusy);
        const uint32_t desktop=1+NativeAdrenoSubmitSharedJobs-(limit-1);
        for(uint32_t n=0;n<desktop;++n)p.job(0,n%Queues,30+n);
        CHECK(p.trySubmit(0,0,50,&fence)==kIOReturnBusy && p.submit->outstanding()==limit+1+desktop);
        while(p.open(nine[0]))CHECK(p.cp.stepped());
        CHECK(p.trySubmit(9,0,60,&fence)==kIOReturnSuccess);
        p.cp.run();
        CHECK(p.settled());
        ++cases;
    }
    /* A lowered limit holds a program that has more jobs than that until they drain. */
    {
        SubmitRig p;
        extSetting(6);
        uint32_t fence=0;
        std::vector<uint32_t> jobs;
        for(uint32_t n=0;n<6;++n)jobs.push_back(p.job(4,n,n));
        extSetting(2);
        p.cp.settle();
        while(p.open(jobs[2]))CHECK(p.cp.stepped());
        CHECK(p.submit->outstanding()==3);
        CHECK(p.trySubmit(4,0,6,&fence)==kIOReturnSuccess && p.trySubmit(4,1,7,&fence)==kIOReturnBusy);
        p.cp.run();
        CHECK(p.trySubmit(4,0,8,&fence)==kIOReturnSuccess && p.trySubmit(4,1,9,&fence)==kIOReturnSuccess &&
              p.trySubmit(4,2,10,&fence)==kIOReturnBusy);
        p.cp.run();
        CHECK(p.settled());
        ++cases;
    }
    /* Several programs share the window's five slots, and the desktop keeps eight whoever comes first. */
    {
        SubmitRig p;
        extSetting(6);
        uint32_t got[5]={},fence=0,total=0;
        for(uint32_t round=0;round<8;++round)
            for(uint32_t r=0;r<5;++r)
                if(p.trySubmit(1+r*9000,round,round,&fence)==kIOReturnSuccess)++got[r],++total;
        CHECK(total==5+NativeAdrenoSubmitExtSharedJobs);
        for(const uint32_t n:got)CHECK(n==2);
        for(uint32_t n=0;n<8;++n)p.job(0,n,n);
        CHECK(p.trySubmit(0,0,8,&fence)==kIOReturnBusy && p.submit->outstanding()==total+8);
        p.cp.run();
        CHECK(p.settled());
        for(uint32_t n=0;n<8;++n)p.job(0,n,n);
        for(uint32_t n=0;n<6;++n)p.job(7,n,n);
        CHECK(p.trySubmit(7,6,6,&fence)==kIOReturnBusy && p.trySubmit(8,0,0,&fence)==kIOReturnSuccess);
        CHECK(p.trySubmit(8,1,0,&fence)==kIOReturnBusy && p.trySubmit(0,0,0,&fence)==kIOReturnBusy && p.submit->outstanding()==15);
        p.cp.run();
        CHECK(p.settled());
        ++cases;
    }
    extSetting(0);
    return cases;
}

/* A closing connection waits for its own jobs, and only for them. */
void ranges()
{
    SubmitRig p;
    Pauses pauses{p};
    const NativeAdrenoRingClock clock=clockOf(pauses);
    const uint32_t one=p.job(0,0,1);
    p.cp.hang_at=SubmitRig::Tag+2;
    const uint32_t two=p.job(1,0,2);
    CHECK(p.submit->waitRange(Queues,Queues,&clock,3000)==kIOReturnTimeout && pauses.count==3);
    p.cp.run();
    CHECK(p.ok(one) && p.open(two) && p.submit->waitRange(0,Queues,&clock,3000)==kIOReturnSuccess && p.submit->outstanding()==1);
    CHECK(p.submit->waitRange(Queues,Queues,nullptr,3000)==kIOReturnTimeout);
    p.cp.hang_at=0;
    p.cp.run();
    CHECK(p.submit->waitRange(Queues,Queues,&clock,0)==kIOReturnSuccess && p.settled());
}

/* Whose jobs a ring had between two of its numbers: what a page fault is charged by. */
void history()
{
    SubmitRig p;
    NativeAdrenoSubmit &submit=*p.submit;
    NativeAdrenoRanges found;
    const auto in=[&](unsigned ring,uint32_t from,uint32_t to) {return submit.rangesInFlight(ring,from,to,&found);};
    p.job(3,0,1);p.job(5,0,2);
    unsigned three=0,five=0;
    for(unsigned ring=1;ring<A830Rings::Count;++ring) {
        if(!p.cp.onRing(ring))continue;
        const uint32_t to=p.cp.rings[ring].lastSubmitted();
        CHECK(in(ring,to-1,to)==kIOReturnSuccess);
        if(found==rangeSet({3}))three=ring;
        if(found==rangeSet({5}))five=ring;
        CHECK(in(ring,to,to)==kIOReturnSuccess && !found && in(ring,to,to-1)==kIOReturnUnsupported);
    }
    CHECK(three && five && three!=five);               /* the same numbers on two rings are two programs' */
    CHECK(in(A830Rings::Count,0,1)==kIOReturnBadArgument && submit.rangesInFlight(three,0,1,nullptr)==kIOReturnBadArgument);
    unsigned range=0;
    const uint32_t at=p.cp.rings[five].lastSubmitted();
    CHECK(submit.singleInFlightContext(five,at-1,at,range)==105 && range==5);
    p.cp.run();
    CHECK(in(five,at-1,at)==kIOReturnSuccess && found==rangeSet({5}));   /* it is remembered when it is over */
    const uint32_t first=p.cp.rings[A830Rings::Desktop].lastSubmitted();
    for(uint32_t n=0;n<=NativeAdrenoSubmitHistory;++n) {p.job(0,0,n%8);p.cp.run();}
    CHECK(in(A830Rings::Desktop,first+1,first+1+NativeAdrenoSubmitHistory)==kIOReturnSuccess && found==rangeSet({0}));
    CHECK(in(A830Rings::Desktop,first,first+1)==kIOReturnUnsupported && in(A830Rings::Desktop,first,first+1+NativeAdrenoSubmitHistory)==kIOReturnUnsupported);
    /* The kernel's own submission is nobody's. */
    const uint32_t nop=0x70100000;
    uint32_t own=0;
    CHECK(!p.cp.rings[A830Rings::Desktop].submit(&nop,1,&own) && in(A830Rings::Desktop,own-1,own)==kIOReturnUnsupported && !found);
    p.cp.run();
    /* The last place of the 48-bit address space, and the last range there is. */
    p.job(26207,7,1);p.job(65535,0,2);
    NativeAdrenoRanges both;
    for(unsigned ring=1;ring<A830Rings::Count;++ring)if(p.cp.onRing(ring)) {
        CHECK(in(ring,p.cp.rings[ring].lastSubmitted()-1,p.cp.rings[ring].lastSubmitted())==kIOReturnSuccess);
        (void)both.add(found.only());
    }
    CHECK(both==rangeSet({26207,65535}));
    p.cp.run();
    CHECK(p.settled());
}

/* Ring protects reservations and commits; nobody holds a lock twice, and none is held while a waiter pauses. */
void locking()
{
    SubmitRig p;
    struct Depth {int depth[3]{},taken[3]{};} state;
    const NativeAdrenoSubmitLocks locks={&state,
        [](void *c,NativeAdrenoSubmitLock w) {auto &s=*static_cast<Depth *>(c);CHECK(!s.depth[w]);++s.depth[w];++s.taken[w];},
        [](void *c,NativeAdrenoSubmitLock w) {auto &s=*static_cast<Depth *>(c);CHECK(s.depth[w]==1);--s.depth[w];}};
    CHECK(p.submit->attachLocks(&locks)==kIOReturnSuccess);
    NativeAdrenoSubmitLocks broken=locks;broken.unlock=nullptr;
    CHECK(p.submit->attachLocks(&broken)==kIOReturnBadArgument);
    const uint32_t fence=p.job(1,0,1);
    CHECK(state.taken[NativeAdrenoSubmitLockRing]==2 && !state.taken[NativeAdrenoSubmitLockMemory] && !state.taken[NativeAdrenoSubmitLockRetire]);
    const NativeAdrenoRingClock clock{&state,[](void *) {return a830Now()/1000;},[](void *c) {
        for(const int depth:static_cast<Depth *>(c)->depth)CHECK(!depth);
        return 1;
    }};
    CHECK(p.submit->wait(fence,&clock,2000)==kIOReturnTimeout);
    p.cp.run();
    CHECK(!p.submit->rangeOutstanding(Queues,Queues) && state.taken[NativeAdrenoSubmitLockRetire]);
    {NativeAdrenoSubmitGuard guard(p.submit.get(),NativeAdrenoSubmitLockMemory);CHECK(state.depth[NativeAdrenoSubmitLockMemory]==1);}
    for(const int depth:state.depth)CHECK(!depth);
    CHECK(p.submit->attachLocks(nullptr)==kIOReturnSuccess && p.settled() && p.submit->detach()==kIOReturnSuccess);
}
}

int main()
{
    displayLeaseSeesWriters();displayLeaseBlocksWriters();retryFields();transientOverlap();one();refusals();slots();ranges();history();locking();
    const unsigned cases=extInflight();
    std::printf("PASS: execbuf over four rings: display lease, transient memory, one submission's words, references and spans, refusals before "
        "any effect, job slots and the bounded retry, teardown waits, whose jobs a ring had, locks; %u in-flight limits\n",cases);
}
