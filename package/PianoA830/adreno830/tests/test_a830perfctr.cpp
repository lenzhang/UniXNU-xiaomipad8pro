/* SPDX-License-Identifier: MIT */
/* Client performance counters (A830Perfctr over A830PerfctrTable.h, A830Cp::setPerfctr/reapplyPerfctr; KGSL
 * adreno_perfcounter_get/put and gen8_perfcounter_update the reference): every refusal of the allowlist and its bounds, the
 * reference counting of two connections and a dying one, the re-application after a simulated power cycle, the power-up list
 * tail under the cpu_gpu_lock, the CP semaphore and list-lock refusals, and the MMIO writes against KGSL's sequence written
 * out here from the reference (not from A830Perfctr.cpp). No GPU access.
 * host-test: A830Perfctr.cpp A830Cp.cpp NativeAdrenoRing.cpp NativeAdrenoPwrup.cpp */
#include "XnuMemoryFixture.h"
#include "A830Cp.h"
#include "A830HwInit.h"
#include "A830Perfctr.h"
#include "A830Profile.h"
#include "A830Regs.h"
#include "NativeAdrenoABI.h"
#include "NativeAdrenoPwrup.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>
#define CHECK(x) do {if(!(x)){std::fprintf(stderr,"line %d: %s\n",__LINE__,#x);std::exit(1);}}while(0)
namespace {
/* Group ids (Mesa a8xx_perfcntr_groups order). */
enum {CP=0,RBBM=1,PC=2,VFD=3,HLSQ=4,VPC=5,TSE=6,RAS=7,UCHE=8,TP=9,SP=10,RB=11,VSC=12,CCU=13,LRZ=14,CMP=15,UFC=16,BV_CP=17,
      BV_PC=18,BV_VFD=19,BV_VPC=20,BV_TP=21,BV_SP=22,BV_UFC=23,BV_TSE=24,BV_RAS=25,BV_LRZ=26,BV_HLSQ=27};

/* ---- the register model: pipe-banked selects, the CP semaphore, the aperture, the MMIO lock ----------------------- */
struct Write {uint32_t reg,value,aperture;bool semaphore;};
struct Model {
    std::map<uint32_t,uint32_t> regs;
    std::map<std::pair<uint32_t,uint32_t>,uint32_t> piped;   /* (pipe, register) */
    std::set<uint32_t> pipeRegs;
    std::vector<Write> writes;
    uint32_t aperture=0,depth=0,semaphoreGrants=1,semaphoreAsks=0,reads=0;
    bool semaphore=false;
    uint64_t clock=0;
} m;
int write32(void *,uint32_t reg,uint32_t value)
{
    m.writes.push_back({reg,value,m.aperture,m.semaphore});
    if(reg==A8XX_CP_APERTURE_CNTL_HOST) {CHECK(m.depth==1 && !(value&~0xf000u));m.aperture=value;m.regs[reg]=value;return 0;}
    if(reg==A8XX_CP_SEMAPHORE_REG_0) {
        CHECK(m.depth==1);
        if(value==A8XX_CP_SEMAPHORE_REG_0_HOST) {++m.semaphoreAsks;m.semaphore=m.semaphoreGrants!=0;}
        else {CHECK(value==0);m.semaphore=false;}
        return 0;
    }
    if(m.pipeRegs.count(reg)) {CHECK(m.aperture);m.piped[{m.aperture>>12,reg}]=value;return 0;}
    CHECK(m.aperture==0);   /* a global register is written with the aperture back at 0 */
    m.regs[reg]=value;
    return 0;
}
int read32(void *,uint32_t reg,uint32_t *value)
{
    ++m.reads;
    if(reg==A8XX_CP_SEMAPHORE_REG_0) {*value=m.semaphore?1u:0u;return 0;}
    if(m.pipeRegs.count(reg)) {auto at=m.piped.find({m.aperture>>12,reg});*value=at==m.piped.end()?0:at->second;return 0;}
    auto at=m.regs.find(reg);
    *value=at==m.regs.end()?0:at->second;
    return 0;
}
uint32_t piped(uint32_t pipe,uint32_t reg) {auto at=m.piped.find({pipe,reg});return at==m.piped.end()?0:at->second;}
bool pipedSet(uint32_t pipe,uint32_t reg) {return m.piped.count({pipe,reg})!=0;}
std::pair<uint32_t,uint32_t> key(uint32_t pipe,uint32_t reg) {return {pipe,reg};}
int barrier(void *) {return 0;}
void sleepUs(void *,uint32_t us) {CHECK(m.depth==0);m.clock+=us;}
alignas(16) uint8_t page[4096];
uint32_t gpuReleaseUs=0;   /* the CP's side of the cpu_gpu_lock: gpu_req drops after this many microseconds of waiting */
void delayUs(void *,uint32_t us)
{
    m.clock+=us;
    if(gpuReleaseUs) {
        gpuReleaseUs=gpuReleaseUs>us?gpuReleaseUs-us:0;
        if(!gpuReleaseUs)std::memset(page,0,4);
    }
}
uint64_t now(void *) {return m.clock;}
void lock(void *) {CHECK(m.depth==0);++m.depth;}
void unlock(void *) {CHECK(m.depth==1);--m.depth;}
int fenceStatus(void *,int,uint32_t *status) {*status=0;return 0;}
A830CpIo cpio{&m,write32,read32,barrier,sleepUs,delayUs,now,lock,unlock};
uint32_t ringMem[8192],memptrs[1024];
NativeAdrenoRingIo ringio{&m,write32,read32,barrier,&m,fenceStatus,nullptr};
NativeAdrenoRingCache wc{&m,nullptr,nullptr};

void reset()
{
    m=Model{};
    adreno830_profile_value=A830ProfileAnnibale;   /* the default profile: the aperture writes are read back */
    for(uint32_t g=0;g<A830_PERFCTR_GROUP_COUNT;++g) {
        const A830PerfctrGroup &info=A830PerfctrGroups[g];
        if(!info.pipe)continue;
        for(uint32_t c=0;c<info.count;++c) {
            const A830PerfctrCounter &k=A830PerfctrCounters[info.index+c];
            m.pipeRegs.insert(k.sel);
            for(uint16_t d:k.dep)if(d)m.pipeRegs.insert(d);
        }
    }
    for(uint32_t i=0;i<A830_HWINIT_DYN_COUNT;++i)m.pipeRegs.insert(A830HwInitDynPwrup[i].offset);
}
struct Fixture {
    NativeAdrenoRing ring;
    A830Cp cp;
    Fixture()
    {
        reset();
        CHECK(ring.attach(&ringio,&wc,ringMem,sizeof ringMem,0x200000,memptrs,sizeof memptrs,0x300000)==kIOReturnSuccess);
        CHECK(cp.attach(&cpio,&ring)==kIOReturnSuccess);
    }
};
A830PerfctrRequest R(uint16_t group,uint16_t countable) {return {group,countable};}
/* Every (register, value) the image would program, keyed by (pipe, register). */
std::map<std::pair<uint32_t,uint32_t>,uint32_t> imageMap(const uint32_t *image,uint32_t count)
{
    std::map<std::pair<uint32_t,uint32_t>,uint32_t> out;
    for(uint32_t i=0;i<count;++i)out[{image[i*3]>>12,image[i*3+1]}]=image[i*3+2];
    return out;
}
bool allowlisted(uint32_t reg)
{
    if(reg==A8XX_RBBM_PERFCTR_CNTL || reg==A8XX_RBBM_SLICE_PERFCTR_CNTL)return true;
    for(uint32_t g=0;g<A830_PERFCTR_GROUP_COUNT;++g) {
        const A830PerfctrGroup &info=A830PerfctrGroups[g];
        for(uint32_t c=info.first;c<info.count;++c) {
            const A830PerfctrCounter &k=A830PerfctrCounters[info.index+c];
            if(reg==k.sel || reg==k.dep[0] || reg==k.dep[1])return true;
        }
    }
    return false;
}
/* KGSL's per-counter MMIO sequence (gen8_counter_{br,bv}_enable / gen8_counter_enable + gen8_perfcounter_update), written
 * out from the reference: for a BR/BV group the host aperture to the pipe, the select, each dependency with the same
 * countable, the aperture back to 0; for a regular group the select and dependencies with no aperture write. Then (this
 * driver: the annibale hw_init does not set them) RBBM_PERFCTR_CNTL = 1 and RBBM_SLICE_PERFCTR_CNTL = 1. */
struct Ref {uint32_t reg,value,pipe;};
std::vector<Ref> kgslSequence(const std::vector<std::pair<uint32_t,uint32_t>> &counters)   /* (global index, countable) */
{
    static const struct {uint32_t group;uint32_t pipe;} pipes[]={{PC,1},{VFD,1},{HLSQ,1},{VPC,1},{CCU,1},{CMP,1},{TSE,1},{RAS,1},
        {LRZ,1},{RB,1},{BV_PC,2},{BV_VFD,2},{BV_RAS,2},{BV_LRZ,2},{BV_HLSQ,2}};   /* adreno_gen8_perfcounter.c:1079-1124 */
    std::vector<Ref> out;
    for(auto [index,countable]:counters) {
        uint32_t group=0;
        for(uint32_t g=0;g<A830_PERFCTR_GROUP_COUNT;++g)
            if(A830PerfctrGroups[g].count && index>=A830PerfctrGroups[g].index && index<A830PerfctrGroups[g].index+A830PerfctrGroups[g].count)group=g;
        uint32_t pipe=0;
        for(auto &p:pipes)if(p.group==group)pipe=p.pipe;
        const A830PerfctrCounter &k=A830PerfctrCounters[index];
        out.push_back({k.sel,countable,pipe});
        for(uint16_t d:k.dep)if(d)out.push_back({d,countable,pipe});
    }
    out.push_back({0x460,1,0});out.push_back({0x500,1,0});
    return out;
}
bool sameAsReference(const std::vector<Write> &writes,const std::vector<Ref> &ref)
{
    std::vector<Ref> got;
    for(auto &w:writes) {
        if(w.reg==A8XX_CP_APERTURE_CNTL_HOST || w.reg==A8XX_CP_SEMAPHORE_REG_0)continue;
        if(!w.semaphore)return false;   /* every select is written while the host holds the CP semaphore */
        got.push_back({w.reg,w.value,w.aperture>>12});
    }
    if(got.size()!=ref.size())return false;
    for(size_t i=0;i<got.size();++i)if(got[i].reg!=ref[i].reg || got[i].value!=ref[i].value || got[i].pipe!=ref[i].pipe)return false;
    return true;
}
uint32_t image[A830Perfctr::MaxTriplets*3],writes[A830Perfctr::MaxTriplets*3];
uint32_t word(uint32_t index) {uint32_t v;std::memcpy(&v,page+4*index,4);return v;}
uint16_t dynamicLength() {uint16_t v;std::memcpy(&v,page+14,2);return v;}
}

int main()
{
    unsigned refusals=0,cases=0;
    /* ---- 1. The table: what the generator promised, checked independently ------------------------------------------ */
    {
        CHECK(A830_PERFCTR_GROUP_COUNT==28 && A830_PERFCTR_COUNTERS==196);
        for(uint32_t g:{RBBM,BV_VPC,BV_TSE})CHECK(A830PerfctrGroups[g].count==0);
        CHECK(A830PerfctrGroups[CP].first==1);   /* counter 0 is the kernel's CP_PERFCTR_CP_SEL[0] (Mesa reserved [0]) */
        CHECK(std::string(A830PerfctrGroups[SP].name)=="SP" && A830PerfctrGroups[SP].count==24 && A830PerfctrGroups[SP].countables==205);
        /* spot values from KGSL gen8_reg.h / adreno_gen8_perfcounter.c */
        CHECK(A830PerfctrCounters[A830PerfctrGroups[SP].index].lo==0x26e && A830PerfctrCounters[A830PerfctrGroups[SP].index].sel==0xae80);
        CHECK(A830PerfctrCounters[A830PerfctrGroups[TP].index].lo==0x256 && A830PerfctrCounters[A830PerfctrGroups[TP].index].sel==0xb620);
        CHECK(A830PerfctrCounters[A830PerfctrGroups[VPC].index].dep[0]==0x9750 && A830PerfctrCounters[A830PerfctrGroups[VPC].index].dep[1]==0x9670);
        CHECK(A830PerfctrCounters[A830PerfctrGroups[BV_CP].index].sel==0x8de && A830PerfctrCounters[A830PerfctrGroups[BV_CP].index].lo==0x2ee);
        CHECK(A830PerfctrGroups[RB].pipe==1 && A830PerfctrGroups[SP].pipe==0 && A830PerfctrGroups[BV_RAS].pipe==2);
        for(uint32_t g=0;g<A830_PERFCTR_GROUP_COUNT;++g) {
            const A830PerfctrGroup &info=A830PerfctrGroups[g];
            for(uint32_t c=0;c<info.count;++c) {
                const A830PerfctrCounter &k=A830PerfctrCounters[info.index+c];
                /* counters are in the read-only RBBM_PERFCTR block a command stream may read (CP_PROTECT: 0x1b0..0x379) */
                CHECK(k.lo>=0x1b0 && k.lo+1u<=0x379);
                CHECK(k.sel!=0 && k.sel!=A8XX_CP_APERTURE_CNTL_HOST && k.sel!=A8XX_CP_SEMAPHORE_REG_0);
            }
        }
        ++cases;
    }
    /* ---- 2. Allowlist and bounds: every refusal is a register write the kernel must not do ----------------------- */
    {
        A830Perfctr p;
        A830PerfctrResult res[A830Perfctr::MaxRequests+1];
        A830PerfctrRequest req[A830Perfctr::MaxRequests+1];
        for(auto &r:req)r=R(SP,1);
        /* the request shape: no owner, no entry, more than the ABI's 16 */
        CHECK(p.get(0,req,1,res)==kIOReturnBadArgument);++refusals;
        CHECK(p.get(1,req,0,res)==kIOReturnBadArgument);++refusals;
        CHECK(p.get(1,req,A830Perfctr::MaxRequests+1,res)==kIOReturnBadArgument);++refusals;
        CHECK(p.get(1,nullptr,1,res)==kIOReturnBadArgument && p.get(1,req,1,nullptr)==kIOReturnBadArgument);refusals+=2;
        /* a group id outside the table (would index past it) */
        for(uint16_t g:{uint16_t(28),uint16_t(29),uint16_t(0xffff)}) {
            A830PerfctrRequest r=R(g,0);
            CHECK(p.get(1,&r,1,res)==kIOReturnNotPermitted && res[0].status==A830PerfctrBadGroup);++refusals;
        }
        /* a group of the table the kernel never programs: RBBM (the power/busy accounting's), BV_VPC and BV_TSE (the
         * references disagree on the registers) */
        for(uint16_t g:{uint16_t(RBBM),uint16_t(BV_VPC),uint16_t(BV_TSE)}) {
            A830PerfctrRequest r=R(g,1);
            CHECK(p.get(1,&r,1,res)==kIOReturnNotPermitted && res[0].status==A830PerfctrNotAllowed);++refusals;
        }
        /* a countable at or above every allowed group's bound (a select value the hardware does not define) */
        for(uint32_t g=0;g<A830_PERFCTR_GROUP_COUNT;++g) {
            const A830PerfctrGroup &info=A830PerfctrGroups[g];
            if(!info.count)continue;
            for(uint32_t bad:{uint32_t(info.countables),0xffffu}) {
                A830PerfctrRequest r=R(uint16_t(g),uint16_t(bad));
                CHECK(p.get(1,&r,1,res)==kIOReturnNotPermitted && res[0].status==A830PerfctrBadCountable);++refusals;
            }
            A830PerfctrRequest last=R(uint16_t(g),uint16_t(info.countables-1));
            CHECK(p.get(1,&last,1,res)==kIOReturnSuccess && p.put(1,&last,1,res)==kIOReturnSuccess);
        }
        CHECK(p.active()==0 && p.image(image)==0 && p.owners()==0);
        /* all or nothing: a good entry before a refused one leaves nothing behind */
        const uint32_t generation=p.generation();
        req[0]=R(SP,3);req[1]=R(TP,2);req[2]=R(RBBM,1);
        CHECK(p.get(7,req,3,res)==kIOReturnNotPermitted && res[2].status==A830PerfctrNotAllowed && res[0].status==A830PerfctrSkipped);
        CHECK(p.active()==0 && p.generation()==generation && p.owners()==0);++refusals;
        /* the group full: CP has 13 counters for clients (counter 0 never handed out) */
        for(uint16_t c=1;c<=13;++c) {
            A830PerfctrRequest r=R(CP,c);
            CHECK(p.get(1,&r,1,res)==kIOReturnSuccess && res[0].counter>=1 && res[0].lo!=0x1b0);
        }
        A830PerfctrRequest r=R(CP,14);
        CHECK(p.get(1,&r,1,res)==kIOReturnBusy && res[0].status==A830PerfctrGroupFull);++refusals;
        r=R(CP,13);   /* a countable already counting is shared, not refused */
        CHECK(p.get(2,&r,1,res)==kIOReturnSuccess && res[0].counter==13);
        CHECK(p.release(1)==13 && p.release(2)==1 && p.active()==0);
        /* the owner table: 8 connections; a ninth is refused until one goes */
        for(uint64_t o=1;o<=8;++o) {A830PerfctrRequest q=R(SP,uint16_t(o));CHECK(p.get(o,&q,1,res)==kIOReturnSuccess);}
        A830PerfctrRequest q=R(SP,100);
        CHECK(p.get(9,&q,1,res)==kIOReturnBusy && res[0].status==A830PerfctrOwnersFull);++refusals;
        CHECK(p.release(3)==1 && p.get(9,&q,1,res)==kIOReturnSuccess && p.owners()==8);
        for(uint64_t o=1;o<=9;++o)p.release(o);
        CHECK(p.active()==0 && p.owners()==0);
        /* the active limit: 64 counting counters (the power-up list's room); the 65th is refused */
        uint32_t taken=0;
        for(uint32_t g=0;g<A830_PERFCTR_GROUP_COUNT && taken<A830Perfctr::MaxActive;++g) {
            const A830PerfctrGroup &info=A830PerfctrGroups[g];
            for(uint32_t c=info.first;c<info.count && taken<A830Perfctr::MaxActive;++c) {
                A830PerfctrRequest x=R(uint16_t(g),uint16_t(c));
                CHECK(p.get(1,&x,1,res)==kIOReturnSuccess);++taken;
            }
        }
        A830PerfctrRequest x=R(UCHE,150);
        CHECK(p.active()==64 && p.get(1,&x,1,res)==kIOReturnBusy && res[0].status==A830PerfctrActiveFull);++refusals;
        CHECK(p.image(image)<=A830Perfctr::MaxTriplets);
        p.release(1);
        /* put of something not held (another owner's, a countable not counting): nothing changes */
        A830PerfctrRequest a=R(SP,5);
        CHECK(p.get(1,&a,1,res)==kIOReturnSuccess);
        CHECK(p.put(2,&a,1,res)==kIOReturnNotFound && res[0].status==A830PerfctrNotHeld);++refusals;
        A830PerfctrRequest b[2]={R(SP,5),R(SP,6)};
        CHECK(p.put(1,b,2,res)==kIOReturnNotFound && res[1].status==A830PerfctrNotHeld && p.active()==1);++refusals;
        A830PerfctrRequest twice[2]={R(SP,5),R(SP,5)};   /* one reference held, two dropped: refused */
        CHECK(p.put(1,twice,2,res)==kIOReturnNotFound && p.active()==1);++refusals;
        CHECK(p.put(1,&a,1,res)==kIOReturnSuccess && p.active()==0 && p.owners()==0);
        /* every register any image can name is a table select/dependency or the two controls: fill every allowed counter
         * (in groups of 64) and check the image */
        for(uint32_t g=0;g<A830_PERFCTR_GROUP_COUNT;++g) {
            const A830PerfctrGroup &info=A830PerfctrGroups[g];
            for(uint32_t c=info.first;c<info.count;++c) {
                A830PerfctrRequest y=R(uint16_t(g),uint16_t(info.countables-1-c%info.countables));
                if(p.get(1,&y,1,res)==kIOReturnBusy) {
                    const uint32_t n=p.image(image);
                    for(uint32_t i=0;i<n;++i)CHECK(allowlisted(image[i*3+1]) && (image[i*3]>>12)<=2 && !(image[i*3]&~0xf000u));
                    p.release(1);
                    CHECK(p.get(1,&y,1,res)==kIOReturnSuccess);
                }
            }
        }
        const uint32_t n=p.image(image);
        for(uint32_t i=0;i<n;++i)CHECK(allowlisted(image[i*3+1]));
        CHECK(n>=2 && image[(n-2)*3+1]==0x460 && image[(n-1)*3+1]==0x500 && image[(n-1)*3]==0);   /* the controls last */
        p.release(1);
        CHECK(p.refusals()>0);
        ++cases;
    }
    /* ---- 3. Reference counting: two connections, sharing, a dying one --------------------------------------------- */
    {
        A830Perfctr p;
        A830PerfctrResult ra[4],rb[4];
        const uint64_t A=0xa000,B=0xb000;
        A830PerfctrRequest a[2]={R(SP,5),R(TP,10)};
        uint16_t fresh[16];uint32_t nf=0;
        CHECK(p.get(A,a,2,ra,fresh,&nf)==kIOReturnSuccess && nf==2 && p.active()==2);
        A830PerfctrRequest b[2]={R(SP,5),R(SP,6)};
        CHECK(p.get(B,b,2,rb,fresh,&nf)==kIOReturnSuccess && nf==1);   /* SP:5 shared (KGSL: same countable, same counter) */
        CHECK(rb[0].lo==ra[0].lo && rb[0].hi==ra[0].lo+1 && rb[1].lo!=ra[0].lo && p.active()==3 && p.owners()==2);
        CHECK(A830PerfctrCounters[fresh[0]].lo==rb[1].lo);
        auto map=imageMap(image,p.image(image));
        CHECK(map.size()==5 && map[key(0,0xae80)]==5 && map[key(0,0xae81)]==6 && map[key(0,0xb620)]==10 && map[key(0,0x460)]==1 && map[key(0,0x500)]==1);
        /* A dies: its references go; SP:5 still counts for B, TP:10 stops */
        CHECK(p.release(A)==2 && p.active()==2 && p.owners()==1);
        map=imageMap(image,p.image(image));
        CHECK(map.size()==4 && map.count(key(0,0xae80)) && !map.count(key(0,0xb620)));
        CHECK(p.release(A)==0);   /* twice: nothing */
        /* the counter A freed is reused for another countable */
        A830PerfctrRequest c=R(TP,11);
        CHECK(p.get(A,&c,1,ra)==kIOReturnSuccess && ra[0].lo==0x256);
        /* B puts one reference, then dies */
        CHECK(p.put(B,&b[1],1,rb)==kIOReturnSuccess && p.active()==2);
        CHECK(p.release(B)==1 && p.release(A)==1 && p.active()==0 && p.image(image)==0 && p.owners()==0);
        char line[256];
        CHECK(p.describe(line,sizeof line)>0 && std::strstr(line,"groups=none active=0 owners=0 refs=0"));
        A830PerfctrRequest d=R(SP,5);
        p.get(A,&d,1,ra);p.get(B,&d,1,rb);
        CHECK(p.describe(line,sizeof line)>0 && std::strstr(line,"groups=SP:1 active=1 owners=2 refs=2"));
        ++cases;
    }
    /* ---- 4. MMIO: KGSL's write sequence under the CP semaphore and the MMIO lock --------------------------------- */
    {
        Fixture f;
        A830Perfctr p;
        A830PerfctrResult res[16];
        uint16_t fresh[16];uint32_t nf=0;
        A830PerfctrRequest req[6]={R(SP,7),R(RB,3),R(VPC,9),R(BV_RAS,2),R(PC,4),R(UCHE,20)};
        CHECK(p.get(1,req,6,res,fresh,&nf)==kIOReturnSuccess && nf==6);
        const uint32_t count=p.image(image),n=p.writesFor(fresh,nf,writes);
        CHECK(f.cp.setPerfctr(image,count,writes,n)==kIOReturnSuccess);
        std::vector<std::pair<uint32_t,uint32_t>> order;
        for(uint32_t i=0;i<nf;++i)order.push_back({fresh[i],req[i].countable});
        CHECK(sameAsReference(m.writes,kgslSequence(order)));
        CHECK(m.writes.front().reg==A8XX_CP_SEMAPHORE_REG_0 && m.writes.front().value==A8XX_CP_SEMAPHORE_REG_0_HOST);
        CHECK(m.writes.back().reg==A8XX_CP_SEMAPHORE_REG_0 && m.writes.back().value==0 && !m.semaphore);
        CHECK(m.aperture==0 && m.depth==0 && f.cp.record().perf_writes==n && f.cp.perfTriplets()==count);
        /* the values landed where the hardware keeps them: BR registers in BR's bank, BV in BV's, the rest global */
        CHECK(piped(1,0x8e10)==3 && piped(1,0x9690)==9 && piped(1,0x9750)==9 && piped(1,0x9670)==9);
        CHECK(piped(2,0x8720)==2 && !pipedSet(1,0x8720) && piped(1,0x9e30)==4 && piped(1,0x9f00)==4);
        CHECK(m.regs[0xae80]==7 && m.regs[0xe20]==20 && m.regs[0x460]==1 && m.regs[0x500]==1);
        /* a second Get writes only its new counter (a shared one is not rewritten under a running reader) */
        m.writes.clear();
        A830PerfctrRequest more[2]={R(SP,7),R(TP,1)};
        CHECK(p.get(2,more,2,res,fresh,&nf)==kIOReturnSuccess && nf==1);
        CHECK(f.cp.setPerfctr(image,p.image(image),writes,p.writesFor(fresh,nf,writes))==kIOReturnSuccess);
        CHECK(sameAsReference(m.writes,kgslSequence({{fresh[0],1}})));
        /* a Put writes nothing (KGSL gen8_perfcounter_remove only edits the list) */
        m.writes.clear();
        CHECK(p.put(2,more,2,res)==kIOReturnSuccess && f.cp.setPerfctr(image,p.image(image),nullptr,0)==kIOReturnSuccess);
        CHECK(m.writes.empty() && f.cp.perfTriplets()==p.image(image));
        /* the CP semaphore not granted: kIOReturnBusy after KGSL's 10 tries and a last look, nothing written, nothing kept */
        m.writes.clear();m.semaphoreGrants=0;m.semaphoreAsks=0;
        const uint32_t kept=f.cp.perfTriplets();
        A830PerfctrRequest late=R(SP,8);
        CHECK(p.get(3,&late,1,res,fresh,&nf)==kIOReturnSuccess);
        CHECK(f.cp.setPerfctr(image,p.image(image),writes,p.writesFor(fresh,nf,writes))==kIOReturnBusy);
        CHECK(m.semaphoreAsks==10 && f.cp.record().perf_sem_timeouts==1 && f.cp.perfTriplets()==kept && m.depth==0);
        for(auto &w:m.writes)CHECK(w.reg==A8XX_CP_SEMAPHORE_REG_0);
        ++refusals;
        /* refused arguments: an aperture word that is not a pipe of the table, a count past the kept image */
        uint32_t bad[3]={0x3000,0xae80,1};
        CHECK(f.cp.setPerfctr(bad,1,nullptr,0)==kIOReturnBadArgument);++refusals;
        bad[0]=0x1001;
        CHECK(f.cp.setPerfctr(image,1,bad,1)==kIOReturnBadArgument);++refusals;
        CHECK(f.cp.setPerfctr(image,A830Cp::PerfTripletsMax+1,nullptr,0)==kIOReturnBadArgument);++refusals;
        ++cases;
    }
    /* ---- 5. The power-up list tail and the re-application after a power cycle ------------------------------------- */
    {
        Fixture f;
        A830Perfctr p;
        A830PerfctrResult res[16];
        uint16_t fresh[16];uint32_t nf=0;
        std::memset(page,0xee,sizeof page);
        CHECK(f.cp.patchPwrup(page)==kIOReturnSuccess && dynamicLength()==A830_HWINIT_DYN_TRIPLETS);
        const uint32_t tail=4+(A830_HWINIT_IFPC_COUNT+A830_HWINIT_PWRUP_COUNT)*2+A830_HWINIT_DYN_TRIPLETS*3;   /* in words */
        CHECK(word(tail)==0);
        A830PerfctrRequest req[3]={R(SP,7),R(HLSQ,12),R(BV_LRZ,3)};
        CHECK(p.get(1,req,3,res,fresh,&nf)==kIOReturnSuccess);
        const uint32_t count=p.image(image);
        CHECK(count==3+1+2);   /* SP, HLSQ + its HLSQ_SEL_2 dependency, BV_LRZ, the two controls */
        CHECK(f.cp.setPerfctr(image,count,writes,p.writesFor(fresh,nf,writes))==kIOReturnSuccess);
        /* KGSL's dynamic list: the driver's triplets, then {pipe << 12, select, countable} with dependencies, the controls last */
        CHECK(dynamicLength()==A830_HWINIT_DYN_TRIPLETS+count && f.cp.record().perf_list_updates==1);
        for(uint32_t i=0;i<count*3;++i)CHECK(word(tail+i)==image[i]);
        CHECK(word(tail+(count-1)*3)==0 && word(tail+(count-1)*3+1)==0x500 && word(tail+(count-1)*3+2)==1);
        CHECK(word(1)==0);   /* cpu_req released */
        /* the CP holds the list (gpu_req, turn = 0): the update waits; KGSL's 1 s bound, then kIOReturnBusy, nothing changed */
        uint32_t held=1;std::memcpy(page,&held,4);
        const uint64_t before=m.clock;
        A830PerfctrRequest x=R(TP,4);
        CHECK(p.get(2,&x,1,res,fresh,&nf)==kIOReturnSuccess);
        CHECK(f.cp.setPerfctr(image,p.image(image),writes,p.writesFor(fresh,nf,writes))==kIOReturnBusy);
        CHECK(m.clock-before>=1000000 && f.cp.record().perf_lock_timeouts==1 && dynamicLength()==A830_HWINIT_DYN_TRIPLETS+count);
        CHECK(word(1)==0 && !m.semaphore && f.cp.perfTriplets()==count);
        ++refusals;
        CHECK(p.put(2,&x,1,res)==kIOReturnSuccess);
        /* the CP finishes with the list after 50 us (gpu_req back to 0): the CPU waits for it, then updates */
        gpuReleaseUs=50;
        const uint64_t waited=m.clock;
        CHECK(f.cp.setPerfctr(image,p.image(image),nullptr,0)==kIOReturnSuccess);
        CHECK(word(0)==0 && m.clock-waited>=50 && m.clock-waited<1000 && f.cp.record().perf_lock_timeouts==1);
        /* simulated power collapse: every register back at its reset value; the CP start re-applies the kept image */
        m.regs.clear();m.piped.clear();m.writes.clear();
        CHECK(f.cp.reapplyPerfctr()==kIOReturnSuccess && f.cp.record().perf_reapplies==1);
        CHECK(m.regs[0xae80]==7 && piped(1,0xae60)==12 && piped(1,0xaec0)==12 && piped(2,0x8730)==3);
        CHECK(m.regs[0x460]==1 && m.regs[0x500]==1 && m.aperture==0 && !m.semaphore);
        /* the re-application is the image in order: KGSL adreno_perfcounter_start re-enables every active counter */
        std::vector<Ref> ref;
        for(uint32_t i=0;i<count;++i)ref.push_back({image[i*3+1],image[i*3+2],image[i*3]>>12});
        CHECK(sameAsReference(m.writes,ref));
        /* a second collapse after the client died: nothing kept, no access at all */
        p.release(1);
        CHECK(f.cp.setPerfctr(image,p.image(image),nullptr,0)==kIOReturnSuccess);
        CHECK(dynamicLength()==A830_HWINIT_DYN_TRIPLETS && word(tail)==0 && word(tail+count*3-1)==0);
        m.writes.clear();const uint32_t reads=m.reads;
        CHECK(f.cp.reapplyPerfctr()==kIOReturnSuccess && m.writes.empty() && m.reads==reads && f.cp.record().perf_reapplies==1);
        /* a list patched after counters were taken (first boot order: a client before the secure exit) carries them */
        Fixture g;
        A830Perfctr q;
        CHECK(q.get(1,req,3,res,fresh,&nf)==kIOReturnSuccess);
        CHECK(g.cp.setPerfctr(image,q.image(image),nullptr,0)==kIOReturnSuccess);
        std::memset(page,0xee,sizeof page);
        CHECK(g.cp.patchPwrup(page)==kIOReturnSuccess && dynamicLength()==A830_HWINIT_DYN_TRIPLETS+count);
        for(uint32_t i=0;i<count*3;++i)CHECK(word(tail+i)==image[i]);
        ++cases;
    }
    /* ---- 6. One owner's references to one counter stop at 65,535 (review P1-1): the 65,536th would wrap the owner's
     *         16-bit count, and the close would then leave the counter counting for nobody ----------------------------- */
    {
        A830Perfctr p;
        A830PerfctrResult res[16];
        uint16_t fresh[16];uint32_t nf=0;
        A830PerfctrRequest same[16];
        for(auto &r:same)r=R(SP,7);
        for(uint32_t i=0;i<4095;++i)CHECK(p.get(1,same,16,res,fresh,&nf)==kIOReturnSuccess);   /* 65,520 */
        CHECK(p.get(1,same,15,res,fresh,&nf)==kIOReturnSuccess && p.active()==1);                /* 65,535: the bound */
        const uint32_t gen=p.generation(),refused=p.refusals();
        CHECK(p.get(1,same,1,res,fresh,&nf)==kIOReturnBusy && res[0].status==A830PerfctrRefsFull && nf==0);
        CHECK(p.refusals()==refused+1 && p.generation()==gen && p.active()==1 && p.owners()==1);
        ++refusals;
        /* duplicates of one call count together: at 65,534, two more are refused whole, one is granted */
        CHECK(p.put(1,same,1,res)==kIOReturnSuccess);
        CHECK(p.get(1,same,2,res,fresh,&nf)==kIOReturnBusy && res[0].status==A830PerfctrSkipped && res[1].status==A830PerfctrRefsFull);
        CHECK(p.get(1,same,1,res,fresh,&nf)==kIOReturnSuccess);
        /* another owner is not limited by this one's count */
        CHECK(p.get(2,same,1,res,fresh,&nf)==kIOReturnSuccess && nf==0);
        CHECK(p.release(2)==1);
        /* the close drops every reference: nothing counts, no owner, an empty image */
        CHECK(p.release(1)==65535 && p.active()==0 && p.owners()==0 && p.image(image)==0);
        char line[256];
        CHECK(p.describe(line,sizeof line)>0 && std::strstr(line,"groups=none active=0 owners=0 refs=0"));
        ++cases;
    }
    /* ---- 7. A release whose power-up list update times out (review P1-3): the release stands, the kept image follows the
     *         references at once (a re-apply never writes a released select), the list catches up at the next update or CP
     *         start that gets the cpu_gpu_lock; an update that adds counters stays all-or-nothing --------------------------- */
    {
        Fixture f;
        A830Perfctr p;
        A830PerfctrResult res[16];
        uint16_t fresh[16];uint32_t nf=0;
        std::memset(page,0xee,sizeof page);
        CHECK(f.cp.patchPwrup(page)==kIOReturnSuccess);
        const uint32_t tail=4+(A830_HWINIT_IFPC_COUNT+A830_HWINIT_PWRUP_COUNT)*2+A830_HWINIT_DYN_TRIPLETS*3;
        A830PerfctrRequest req[3]={R(SP,7),R(HLSQ,12),R(BV_LRZ,3)};
        CHECK(p.get(1,req,3,res,fresh,&nf)==kIOReturnSuccess);
        const uint32_t count=p.image(image);
        CHECK(f.cp.setPerfctr(image,count,writes,p.writesFor(fresh,nf,writes))==kIOReturnSuccess);
        /* the CP holds the list for longer than the 1 s bound; a Put of HLSQ (its select and HLSQ_SEL_2 dependency) */
        uint32_t held=1;std::memcpy(page,&held,4);
        A830PerfctrRequest gone=R(HLSQ,12);
        CHECK(p.put(1,&gone,1,res)==kIOReturnSuccess);
        const uint32_t kept=p.image(image);
        CHECK(kept==count-2);
        CHECK(f.cp.setPerfctr(image,kept,nullptr,0)==kIOReturnSuccess);   /* the release stands: no Busy after it */
        CHECK(f.cp.perfTriplets()==kept && f.cp.record().perf_lock_timeouts==1 && word(1)==0);
        CHECK(dynamicLength()==A830_HWINIT_DYN_TRIPLETS+count);   /* the list itself waits for the lock */
        /* a power collapse while the CP still holds the list: the CP start re-applies the held selects only, and does not
         * wait for the list (one look) */
        m.regs.clear();m.piped.clear();m.writes.clear();
        uint64_t before=m.clock;
        CHECK(f.cp.reapplyPerfctr()==kIOReturnSuccess);
        CHECK(!pipedSet(1,0xae60) && !pipedSet(1,0xaec0) && m.regs[0xae80]==7 && piped(2,0x8730)==3 && m.regs[0x500]==1);
        CHECK(m.clock-before<1000 && dynamicLength()==A830_HWINIT_DYN_TRIPLETS+count && word(1)==0);
        /* the next CP start finds the list free: the re-apply also brings the list to the kept image */
        std::memset(page,0,4);
        m.regs.clear();m.piped.clear();
        CHECK(f.cp.reapplyPerfctr()==kIOReturnSuccess && !pipedSet(1,0xae60));
        CHECK(dynamicLength()==A830_HWINIT_DYN_TRIPLETS+kept && word(1)==0);
        for(uint32_t i=0;i<kept*3;++i)CHECK(word(tail+i)==image[i]);
        for(uint32_t i=kept*3;i<count*3;++i)CHECK(word(tail+i)==0);
        /* the close of the last holder under a held list: nothing kept, nothing re-applied; a later update reconciles the list */
        std::memcpy(page,&held,4);
        CHECK(p.release(1)==2 && p.image(image)==0);
        CHECK(f.cp.setPerfctr(image,0,nullptr,0)==kIOReturnSuccess && f.cp.perfTriplets()==0);
        m.writes.clear();
        CHECK(f.cp.reapplyPerfctr()==kIOReturnSuccess && m.writes.empty() && dynamicLength()==A830_HWINIT_DYN_TRIPLETS+kept);
        std::memset(page,0,4);
        A830PerfctrRequest next=R(TP,4);
        CHECK(p.get(2,&next,1,res,fresh,&nf)==kIOReturnSuccess);
        const uint32_t now=p.image(image);
        CHECK(f.cp.setPerfctr(image,now,writes,p.writesFor(fresh,nf,writes))==kIOReturnSuccess);
        CHECK(dynamicLength()==A830_HWINIT_DYN_TRIPLETS+now);
        for(uint32_t i=0;i<now*3;++i)CHECK(word(tail+i)==image[i]);
        for(uint32_t i=now*3;i<kept*3;++i)CHECK(word(tail+i)==0);
        /* adding under a held list is still refused whole (section 5): nothing kept changes */
        std::memcpy(page,&held,4);
        A830PerfctrRequest more=R(UCHE,20);
        CHECK(p.get(2,&more,1,res,fresh,&nf)==kIOReturnSuccess);
        CHECK(f.cp.setPerfctr(image,p.image(image),nullptr,0)==kIOReturnBusy && f.cp.perfTriplets()==now);
        ++refusals;
        ++cases;
    }
    /* ---- 8. The ABI record ----------------------------------------------------------------------------------------- */
    {
        CHECK(NativeAdrenoMethodPerfCounters==24 && sizeof(NativeAdrenoAbiPerfCounters)==80 && sizeof(NativeAdrenoAbiPerfCountersReply)==144);
        CHECK(uint32_t(A830Perfctr::MaxRequests)==uint32_t(NativeAdrenoAbiPerfMaxEntries) && std::string(NativeAdrenoAbiMarker)=="piano-a830-uc-abi="+std::to_string(NativeAdrenoAbiVersion));   /* unchanged by method 24 */
        ++cases;
    }
    std::printf("PASS: %u cases: 28 groups (25 allowed, CP counter 0 kept), %u refusals (shape, group, excluded group, countable "
                "bound per group, group full, owners, active limit, per-owner references, not held, CP semaphore, list lock, aperture words), two "
                "connections sharing a counter and one dying, the per-owner reference bound (65,535) and the close after it, KGSL's select sequence under the CP semaphore, the power-up list "
                "tail, re-application after a power cycle\n",cases,refusals);
    return 0;
}
