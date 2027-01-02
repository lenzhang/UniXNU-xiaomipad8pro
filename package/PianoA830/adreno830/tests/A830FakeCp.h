/* SPDX-License-Identifier: MIT */
/* A command processor with one set of ring registers and four rings, which goes from ring to ring as the driver asks it to: from an
 * application's also within the IBs, else only at a yield. step() runs one submission, so a test decides when the GPU gets how far. The
 * machine is the sister project's (GpuRig.h); an IB here is only its address, which carries its tag, or the packets of a real one that a
 * test has for that tag (streams). What the CP does within those is from the sister project's measurements on this GPU (its Mesa patch
 * 0024) and Mesa's adreno_pm4.xml: between two workgroups of a dispatch it leaves, but not once it read past a CP_WAIT_FOR_IDLE and took
 * the dispatches behind it for begun, up to ten; of a render pass only where a tile ends, and there it keeps no registers: a program
 * that needs them has named a bin preamble that sets them again. */
#ifndef A830_FAKE_CP_H
#define A830_FAKE_CP_H
#include "A830HostSched.h"
#include "A830CpTiming.h"
#include "A830Regs.h"
#include "A830Rings.h"
#include "AdrenoPM4.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <vector>
#include <sys/mman.h>
#ifndef CHECK
#define CHECK(x) do {if(!(x)) {std::fprintf(stderr,"%s:%d: %s\n",__FILE__,__LINE__,#x);std::exit(1);}} while(0)
#endif

class FakeCp {
    enum : uint32_t {RingWords=GpuRingBytes/4};
    enum : uint64_t {Packet=100,Slice=100000,Pause=100000};   /* ns: one packet; how long a long IB runs per step; a settle() without work */
    struct Free {size_t bytes=0;void operator()(uint8_t *memory) const {munmap(memory,bytes);}};
    std::unique_ptr<uint8_t,Free> pages_[GpuBufferCount];
    NativeAdrenoGpuBuffer buffers_[GpuBufferCount]{};
    /* The CP: its registers, and what it knows of the ring it runs, or left. */
    struct Ring {
        uint32_t at=0,wptr=0;uint64_t save=0;bool inside=false;uint32_t opcode=0;uint64_t since=0,spent=0;
        size_t step=0,read=0;                          /* in an IB of streams: the packet it is at; the last dispatch the CP took for begun */
        uint32_t mode=0;bool preamble=false,bare=false;   /* its last CP_SET_MARKER; a bin preamble is named; it came back without registers */
    };
    Ring rings_[GpuRings];
    unsigned loaded_=0;
    uint32_t cntl_=0,keepalive_=0,dropped_=0;
    bool collapsed_=false;                             /* IFPC */
    uint64_t smmu_info_=0,restore_=0;
    uint64_t clock_=UINT64_C(1000000000);              /* ns; only the machine's work and settle() let time pass */

    static FakeCp *self(void *context) {return static_cast<FakeCp *>(context);}
    static int barrier(void *) {return 0;}
    static int ringWrite(void *c,uint32_t reg,uint32_t value)
    {
        FakeCp *r=self(c);
        CHECK(!r->asleep);                             /* nobody touches a register of a GPU that sleeps */
        if(reg==A8XX_GMUCX_PWR_COL_PREEMPTION_KEEPALIVE) {r->keepalive_=value;return 0;}
        if(r->collapsed_ && !r->drops)r->drops=1;      /* what wakes GX is lost */
        if(r->drops) {--r->drops;r->collapsed_=false;r->dropped_=reg==A8XX_CP_RB_WPTR?A830_AHB_FENCE_STATUS_WRITEDROPPED0:A830_AHB_FENCE_STATUS_WRITEDROPPED1;return 0;}
        r->dropped_=0;
        r->collapsed_=false;
        const auto half=[&](uint64_t &to,bool high) {to=high?uint32_t(to)|uint64_t(value)<<32:to>>32<<32|value;};
        if(reg==A8XX_CP_RB_WPTR) {
            CHECK(!r->leaving() && !r->keepalive_ && value==r->rings[r->loaded_].writeIndex());
            r->rings_[r->loaded_].wptr=value;++r->doorbells;
        }
        if(reg-A8XX_CP_CONTEXT_SWITCH_SMMU_INFO<2)half(r->smmu_info_,reg!=A8XX_CP_CONTEXT_SWITCH_SMMU_INFO);
        if(reg-A8XX_CP_CONTEXT_SWITCH_PRIV_NON_SECURE_RESTORE_ADDR<2)half(r->restore_,reg!=A8XX_CP_CONTEXT_SWITCH_PRIV_NON_SECURE_RESTORE_ADDR);
        if(reg==A8XX_CP_CONTEXT_SWITCH_CNTL) {
            CHECK(!r->leaving() && value==A830_CP_CONTEXT_SWITCH_CNTL_VALUE && r->keepalive_ && r->smmu_info_==GpuSmmuInfoIova);
            r->cntl_=value;
        }
        return 0;
    }
    static int ringRead(void *c,uint32_t reg,uint32_t *value)
    {
        CHECK(!self(c)->asleep);
        *value=reg==A8XX_CP_CONTEXT_SWITCH_CNTL?self(c)->cntl_:0;
        return 0;
    }
    static int fenceStatus(void *c,int,uint32_t *status) {*status=self(c)->dropped_;return 0;}
    /* The head of a record as the CP has it: a6xx_gpu.h, struct a6xx_preempt_record. */
    struct Record {uint32_t magic,info,error,data,cntl,rptr,wptr,pad;uint64_t rptr_addr,rbase,counter,bv_rptr_addr;};
    uint8_t &lastByte(unsigned ring) {return pages_[GpuBufferRecord+ring].get()[A830_PREEMPT_RECORD_BYTES-1];}
    static uint32_t tagOf(uint64_t iova) {return uint32_t(iova>>8);}
    /* Within the IBs BR leaves only while BV waits for it on the ring; BV may be ahead, and wait in the IB that begins the next command buffer. */
    bool mayLeave(const Ring &r,const uint32_t *words) const
    {
        if(r.at==r.wptr || !r.inside)return r.at==r.wptr;
        if(r.step && !(r.mode==Compute?r.step>=r.read:r.mode==TileEnd))return false;
        for(uint32_t at=r.at;;) {
            at=(at+1+(words[at]>>28==4?words[at]&0x7f:words[at]&0x3fff))%RingWords;
            const uint32_t opcode=words[at]>>28==7?words[at]>>16&0x7f:0;
            if(at==r.wptr || opcode==A8XX_PM4_CP_THREAD_CONTROL)return true;
            if(opcode==A8XX_PM4_CP_INDIRECT_BUFFER &&
               !(tagOf(words[(at+1)%RingWords]|uint64_t(words[(at+2)%RingWords])<<32)&Continued))return false;
        }
    }
    bool leaving() const {return cntl_&0x11;}
    void interrupt() {if(!lose_irqs && irq)irq();else ++lost_irqs;}
    /* The ring asked for takes the other's place, and says so. */
    void change()
    {
        unsigned next=0;
        while(next<GpuRings-1 && buffers_[GpuBufferRecord+next].iova!=restore_)++next;
        Ring &from=rings_[loaded_],&to=rings_[next];
        auto *left=reinterpret_cast<Record *>(pages_[GpuBufferRecord+loaded_].get()),
             *taken=reinterpret_cast<Record *>(pages_[GpuBufferRecord+next].get());
        CHECK(next!=loaded_ && from.save==buffers_[GpuBufferRecord+loaded_].iova && restore_==buffers_[GpuBufferRecord+next].iova);
        CHECK(left->magic==0xAE399D6E);
        left->rptr=from.at;left->wptr=from.wptr;lastByte(loaded_)=1;
        from.bare=from.step && from.mode==TileEnd && !from.preamble;
        handed[next]+=from.at!=from.wptr;
        loaded_=next;to.since=0;
        CHECK(taken->magic==0xAE399D6E && taken->cntl==A830_CP_RB_CNTL_VALUE && taken->rbase==buffers_[GpuBufferRing+loaded_].iova &&
            taken->rptr_addr==buffers_[GpuBufferMemptrs+loaded_].iova && taken->bv_rptr_addr==taken->rptr_addr+8);
        CHECK(taken->rptr==to.at);
        to.wptr=taken->wptr;
        cntl_=0x340;++changes;
        interrupt();
    }
    /* RM6_COMPUTE, RM6_BIN_RENDER_END; CP_WAIT_FOR_ME, CP_DRAW_AUTO, CP_EXEC_CS, CP_DRAW_INDX_OFFSET, CP_EXEC_CS_INDIRECT */
    enum : uint32_t {Compute=8,TileEnd=7,WaitForMe=0x13,DrawAuto=0x24,Exec=0x33,DrawIndexed=0x38,ExecIndirect=0x41};
    static bool works(uint32_t opcode)
    {
        return opcode==Exec || opcode==ExecIndirect || opcode==DrawAuto || opcode==DrawIndexed || opcode==A8XX_PM4_CP_INDIRECT_BUFFER;
    }
public:
    /* The packets of an IB, opcode and the word that says what it does, and how long each of its dispatches or draws takes. */
    struct Stream {const uint32_t (*steps)[2];size_t count;uint64_t work;};
private:
    /* One step of it; true at its end. */
    bool runs(Ring &r,const Stream &stream,uint32_t tag)
    {
        while(r.step<stream.count) {
            if(r.bare) {bare.push_back(tag);r.bare=false;}
            const uint32_t opcode=stream.steps[r.step][0],word=stream.steps[r.step][1];
            if(works(opcode)) {
                if(!leaving()) {                       /* asked to leave, it reads no further */
                    r.read=r.step;
                    bool waits=false;
                    unsigned begun=0;
                    for(size_t i=r.step+1;i<stream.count && begun<10 && stream.steps[i][0]!=WaitForMe;++i) {
                        waits|=stream.steps[i][0]==A8XX_PM4_CP_WAIT_FOR_IDLE;
                        if(waits && works(stream.steps[i][0])) {r.read=i+1;++begun;}
                    }
                }
                r.spent+=r.since?clock_-r.since:0;r.since=clock_;
                if(r.spent<stream.work) {
                    const uint64_t left=stream.work-r.spent;
                    clock_+=left<Slice?left:Slice;
                    return false;
                }
                r.since=r.spent=0;
                ++worked[tag];
            }
            if(opcode==A8XX_PM4_CP_SET_AMBLE && (word>>20&3)==1)r.preamble=word&0xfffff;
            if(opcode==A8XX_PM4_CP_SET_MARKER)r.mode=word&0xf;
            ++r.step;
            if(opcode==A8XX_PM4_CP_SET_MARKER && r.mode==TileEnd && leaving())return false;
        }
        r.step=r.read=0;r.mode=0;r.preamble=false;
        return true;
    }
public:
    enum : uint32_t {Continued=1u<<31};                /* in a tag: not the first IB of its command buffer */
    A830Rings rings;
    std::function<void()> irq=[this] {rings.look();};  /* of a fence, or of the end of a switch */
    bool asleep=false;
    uint32_t hang_at=0;                                /* the CP stops in a submission that runs an IB with this tag */
    uint32_t pause_at=0;                               /* a step ends in this IB, and the next one goes on from there */
    std::map<uint32_t,uint64_t> lasts;                 /* ns on the CP that the IBs with these tags take; the steps end in them */
    std::map<uint32_t,Stream> streams;                 /* the IBs with these tags are these packets */
    std::map<uint32_t,unsigned> worked;                /* how many dispatches or draws of them are done */
    std::vector<uint32_t> bare;                        /* the tag of each that went on without the registers it had set */
    bool slow_switch=false;                            /* no switch is done yet */
    bool lose_irqs=false;
    unsigned drops=0,changes=0,doorbells=0,lost_irqs=0,barriers=0;   /* drops: writes that do not reach the GPU; changes: switches done */
    unsigned handed[GpuRings]={};                      /* times a ring got the CP from another that had work left */
    std::vector<uint32_t> ran;                         /* the tag of every IB, in the order the CP ran them */

    FakeCp()
    {
        a830HostManualCalls(true);
        a830HostClock(&clock_);
        const auto make=[&](unsigned buffer,uint64_t iova,uint64_t bytes) {
            void *const memory=mmap(nullptr,bytes,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANON,-1,0);   /* zero, and there once touched */
            CHECK(memory!=MAP_FAILED);
            pages_[buffer]=std::unique_ptr<uint8_t,Free>(static_cast<uint8_t *>(memory),Free{size_t(bytes)});
            buffers_[buffer]={0,bytes,iova,pages_[buffer].get()};
        };
        make(GpuBufferSmmuInfo,GpuSmmuInfoIova,GpuPageBytes);
        make(GpuBufferPostamble,GpuPostambleIova,GpuPageBytes);
        make(GpuBufferScratch,GpuScratchIova,GpuPageBytes);
        for(unsigned ring=0;ring<GpuRings;++ring) {
            make(GpuBufferRing+ring,GpuRingIova+ring*GpuRingBytes,GpuRingBytes);
            make(GpuBufferMemptrs+ring,GpuMemptrsIova+ring*GpuPageBytes,GpuPageBytes);
            make(GpuBufferRecord+ring,GpuRecordIova+ring*GpuRecordStride,(A830_PREEMPT_RECORD_BYTES+4095)&~4095u);
        }
        const NativeAdrenoRingIo io={this,ringWrite,ringRead,barrier,this,fenceStatus,nullptr};
        const uint64_t ttbr0=UINT64_C(1)<<48|0x81234000;
        CHECK(!rings.attach(io,NativeAdrenoRingCache{},buffers_,ttbr0));
        a830HostKeepManual();                          /* the machine is made for one thread */
        const auto *info=reinterpret_cast<const uint32_t *>(pages_[GpuBufferSmmuInfo].get());
        CHECK(info[0]==0x241350D5 && (info[2]|uint64_t(info[3])<<32)==ttbr0);
        restart();
    }
    ~FakeCp() {rings.stop();while(a830HostRunCalls(true)) {}a830HostClock(nullptr);}   /* no call comes later */

    static uint64_t iova(uint32_t tag) {return uint64_t(tag)<<8;}
    volatile uint32_t *memptrs(unsigned ring) {return reinterpret_cast<volatile uint32_t *>(pages_[GpuBufferMemptrs+ring].get());}
    volatile uint32_t *timing() {return reinterpret_cast<volatile uint32_t *>(pages_[GpuBufferScratch].get()+a830cptiming::OffsetInScratch);}
    const uint32_t *ringWords(unsigned ring) const {return reinterpret_cast<const uint32_t *>(pages_[GpuBufferRing+ring].get());}
    static uint64_t counter() {return a830Now()*12/625&a830cptiming::kCounterMask;}   /* 19.2 MHz against this host's nanoseconds */
    void pass(uint64_t ns) {clock_+=ns;settle();}
    uint32_t keepalive() const {return keepalive_;}
    unsigned loaded() const {return loaded_;}
    /* What a register the CP keeps for itself would show of the ring it is on. */
    uint32_t rptr() const {return rings_[loaded_].at;}

    uint8_t *cpu(uint64_t iova)
    {
        for(unsigned i=0;i<GpuBufferCount;++i)
            if(pages_[i] && iova>=buffers_[i].iova && iova-buffers_[i].iova<buffers_[i].bytes)return pages_[i].get()+(iova-buffers_[i].iova);
        CHECK(!"an address of the kernel's buffers");
        return nullptr;
    }
    /* The CP runs the next submission up to its fence; false when there is none, or it stopped before that. */
    bool step()
    {
        for(;;) {
            Ring &r=rings_[loaded_];
            volatile uint32_t *const shadow=memptrs(loaded_);
            const uint32_t *words=ringWords(loaded_);
            __atomic_store_n(&shadow[0],r.at,__ATOMIC_RELEASE);
            if(leaving() && mayLeave(r,words)) {
                cntl_=0x350;                           /* it takes the request and saves */
                if(slow_switch)return false;
                change();
                continue;
            }
            if(r.at==r.wptr)return false;
            uint32_t at=r.at;
            const auto next=[&] {const uint32_t w=words[at];at=(at+1)%RingWords;return w;};
            const uint32_t header=next(),opcode=header>>16&0x7f;
            CHECK(header>>28==4 || header>>28==7);
            if(header>>28==4) {for(uint32_t n=header&0x7f;n;--n)next();r.at=at;continue;}
            uint32_t payload[12]={},n=header&0x3fff;
            for(uint32_t i=0;i<n;++i) {const uint32_t w=next();if(i<12)payload[i]=w;}
            const auto address=[&](unsigned i) {return payload[i]|uint64_t(payload[i+1])<<32;};
            if(opcode==A8XX_PM4_CP_INDIRECT_BUFFER) {
                const uint32_t tag=tagOf(address(0));
                if(hang_at && tag==hang_at) {r.inside=false;return false;}   /* a shader without an end */
                if(pause_at && tag==pause_at) {pause_at=0;return false;}
                if(const auto it=streams.find(tag);it!=streams.end() && !runs(r,it->second,tag))return false;
                if(const auto it=lasts.find(tag);it!=lasts.end()) {
                    r.spent+=r.since?clock_-r.since:0;r.since=clock_;
                    if(r.spent<it->second) {
                        const uint64_t left=it->second-r.spent;
                        clock_+=left<Slice?left:Slice;
                        return false;
                    }
                    r.since=r.spent=0;
                }
                CHECK(!(tag&Continued) || r.opcode==opcode);   /* it goes on with the threads the one before left on */
                ran.push_back(tag);
            }
            r.at=at;r.opcode=opcode;clock_+=Packet;
            if(opcode==A8XX_PM4_CP_RESET_CONTEXT_STATE)r.save=0;
            if(opcode==A8XX_PM4_CP_WAIT_FOR_IDLE)++barriers;
            if(opcode==A8XX_PM4_CP_SET_PSEUDO_REG) {
                CHECK(n==12 && payload[3]==1);
                r.save=address(4);
            }
            if(opcode==A8XX_PM4_CP_SET_AMBLE)CHECK(address(0)==GpuPostambleIova && payload[2]==(11|3u<<20));
            if(opcode==A8XX_PM4_CP_SET_MARKER && (payload[0]==0xd || payload[0]==0xe)) {
                CHECK(loaded_!=A830Rings::Desktop);
                r.inside=payload[0]==0xd;
            }
            if(opcode==A8XX_PM4_CP_CONTEXT_SWITCH_YIELD && leaving() && !slow_switch)change();
            if(opcode==a830cptiming::Pm4RegToMem) {
                const uint64_t count=counter();
                std::memcpy(cpu(address(1)),&count,8);
            }
            if(opcode==a830cptiming::Pm4MemWrite)std::memcpy(cpu(address(0)),&payload[2],4);
            if(opcode==A8XX_PM4_CP_WAIT_TIMESTAMP) {
                uint32_t seen;
                std::memcpy(&seen,cpu(address(1)),4);
                CHECK(int32_t(seen-payload[3])>=0);    /* on the hardware it would wait for ever: nothing else runs on this ring */
            }
            if(opcode==A8XX_PM4_CP_EVENT_WRITE7 && payload[0]&A8XX_CP_EVENT_WRITE7_WRITE_ENABLED) {
                /* One store, as the CP's: the fence line reads it from any thread. */
                __atomic_store_n(reinterpret_cast<uint32_t *>(cpu(address(1))),payload[3],__ATOMIC_RELEASE);
                if(!(payload[0]&A8XX_CP_EVENT_WRITE7_IRQ))continue;
                CHECK(address(1)==buffers_[GpuBufferMemptrs+loaded_].iova+A830_MEMPTRS_FENCE);
                __atomic_store_n(&shadow[0],at,__ATOMIC_RELEASE);
                return true;
            }
        }
    }
    /* For a test that says itself how far the GPU got, and runs nothing: ring's submissions up to number are over. */
    void finished(unsigned ring,uint32_t number)
    {
        volatile uint32_t *const shadow=memptrs(ring);
        Ring &r=rings_[ring];
        r.save=buffers_[GpuBufferRecord+ring].iova;    /* each of them said where the ring is kept */
        if(number==rings[ring].lastSubmitted()) {
            r.at=rings[ring].writeIndex();
            if(ring==loaded_)r.wptr=r.at;
            else reinterpret_cast<Record *>(pages_[GpuBufferRecord+ring].get())->rptr=r.at;
            shadow[0]=r.at;
        }
        shadow[3]=number;
        __atomic_store_n(&shadow[1],number,__ATOMIC_RELEASE);
        if(leaving() && rings_[loaded_].at==rings_[loaded_].wptr)change();
        else interrupt();
    }
    void settle() {while(a830HostRunCalls(false)) {}}
    /* step() and the interrupt it raised. */
    bool stepped() {if(!step())return false;interrupt();settle();return true;}
    void run() {for(settle();stepped();) {}}
    /* Until the rings are empty, whatever the jobs take, or so many ns went by. */
    void work(uint64_t ns=UINT64_C(20000000000))
    {
        for(const uint64_t end=clock_+ns;onRing() && clock_<end;)if(!stepped()) {clock_+=Pause;settle();}
    }
    /* The CP starts, and gets ready to be asked to switch. */
    void restart()
    {
        for(Ring &r:rings_)r={};
        loaded_=0;cntl_=0;asleep=false;collapsed_=false;
        rings.restart();
        CHECK(!keepalive_ && !rings[A830Rings::Desktop].begin() && !step());
    }
    /* The GPU stopped for a recovery and starts again. */
    void recover()
    {
        rings.stop();
        rings.wipe();
        for(unsigned ring=0;ring<GpuRings;++ring)CHECK(!lastByte(ring));
        restart();
    }
    /* The GMU takes GX between two jobs, and the switch registers with it; the next write to the CP brings GX back. */
    void collapse() {collapsed_=true;smmu_info_=restore_=0;}
    uint32_t onRing(unsigned ring) {return rings[ring].lastSubmitted()-rings[ring].completed();}
    uint32_t onRing() {uint32_t all=0;for(unsigned ring=0;ring<GpuRings;++ring)all+=onRing(ring);return all;}
};
#endif
