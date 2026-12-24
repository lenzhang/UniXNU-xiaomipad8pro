/* SPDX-License-Identifier: MIT */
#include "A830Perfctr.h"
#include "A830Regs.h"
#include <IOKit/IOLib.h>
#include <string.h>

/* Carried by the kernel collection only: tooling/k27/check-gpu-abi-match.py reports whether a KC offers the optional
 * NativeAdrenoMethodPerfCounters (not part of the ABI version; an older kernel answers kIOReturnUnsupported). */
extern "C" const char A830PerfctrMarker[] __attribute__((used))="piano-a830-perfctr=1";

uint32_t A830Perfctr::group(uint32_t counter)
{
    for(uint32_t g=0;g<A830_PERFCTR_GROUP_COUNT;++g) {
        const A830PerfctrGroup &info=A830PerfctrGroups[g];
        if(info.count && counter>=info.index && counter<uint32_t(info.index)+info.count)return g;
    }
    return A830_PERFCTR_GROUP_COUNT;
}
A830Perfctr::Owner *A830Perfctr::find(uint64_t id)
{
    for(Owner &o:owner_)if(o.id==id)return &o;
    return nullptr;
}
uint32_t A830Perfctr::owners() const
{
    uint32_t n=0;
    for(const Owner &o:owner_)n+=o.id!=0;
    return n;
}
uint8_t A830Perfctr::check(const A830PerfctrRequest &r) const
{
    if(r.group>=A830_PERFCTR_GROUP_COUNT)return A830PerfctrBadGroup;
    const A830PerfctrGroup &info=A830PerfctrGroups[r.group];
    if(!info.count)return A830PerfctrNotAllowed;
    if(r.countable>=info.countables)return A830PerfctrBadCountable;
    return A830PerfctrOk;
}
IOReturn A830Perfctr::get(uint64_t owner,const A830PerfctrRequest *requests,uint32_t n,A830PerfctrResult *result,
                          uint16_t *activated,uint32_t *activated_count)
{
    if(activated_count)*activated_count=0;
    if(!owner || !requests || !result || !n || n>MaxRequests)return kIOReturnBadArgument;
    for(uint32_t i=0;i<n;++i)result[i]={0,0,A830PerfctrSkipped,0};
    auto refuse=[&](uint32_t i,uint8_t why,IOReturn status) {result[i].status=why;++refusals_;return status;};
    for(uint32_t i=0;i<n;++i)
        if(const uint8_t why=check(requests[i]))return refuse(i,why,kIOReturnNotPermitted);
    Owner *o=find(owner);
    if(!o) {
        o=find(0);
        if(!o)return refuse(0,A830PerfctrOwnersFull,kIOReturnBusy);
    }
    /* Tentative assignment: the counters this call would start (at most MaxRequests; small, the kernel's 384-byte frame
     * cap), committed only when every entry found a counter. */
    uint16_t pick[MaxRequests],freshList[MaxRequests],freshCountable[MaxRequests];
    uint32_t fresh=0;
    for(uint32_t i=0;i<n;++i) {
        const A830PerfctrGroup &info=A830PerfctrGroups[requests[i].group];
        uint32_t chosen=Counters,empty=Counters;
        for(uint32_t c=info.index+info.first;c<uint32_t(info.index)+info.count;++c) {
            uint32_t f=0;
            while(f<fresh && freshList[f]!=c)++f;
            const bool counting=refs_[c]>0 || f<fresh;
            const uint16_t countable=refs_[c]?countable_[c]:f<fresh?freshCountable[f]:0;
            if(counting && countable==requests[i].countable) {chosen=c;break;}
            if(!counting && empty==Counters)empty=c;
        }
        if(chosen==Counters) {
            if(empty==Counters)return refuse(i,A830PerfctrGroupFull,kIOReturnBusy);
            if(active_+fresh>=MaxActive)return refuse(i,A830PerfctrActiveFull,kIOReturnBusy);
            chosen=empty;
            freshList[fresh]=uint16_t(chosen);freshCountable[fresh]=requests[i].countable;++fresh;
        }
        pick[i]=uint16_t(chosen);
        /* The owner's count of this counter is 16 bits: one more than 65,535 (this entry with the earlier ones of the call)
         * would wrap it, and release() would then leave the counter counting for nobody. */
        uint32_t held=o->id?o->refs[chosen]:0;
        for(uint32_t j=0;j<=i;++j)held+=pick[j]==chosen;
        if(held>UINT16_MAX)return refuse(i,A830PerfctrRefsFull,kIOReturnBusy);
    }
    if(!o->id)memset(o,0,sizeof *o);
    o->id=owner;
    for(uint32_t f=0;f<fresh;++f)countable_[freshList[f]]=freshCountable[f];
    for(uint32_t i=0;i<n;++i) {
        const uint32_t c=pick[i];
        ++refs_[c];++o->refs[c];++o->total;
        const A830PerfctrGroup &info=A830PerfctrGroups[requests[i].group];
        result[i]={A830PerfctrCounters[c].lo,uint16_t(A830PerfctrCounters[c].lo+1u),A830PerfctrOk,uint8_t(c-info.index)};
    }
    active_+=fresh;
    if(fresh)++generation_;
    if(activated)memcpy(activated,freshList,fresh*sizeof freshList[0]);
    if(activated_count)*activated_count=fresh;
    return kIOReturnSuccess;
}
IOReturn A830Perfctr::put(uint64_t owner,const A830PerfctrRequest *requests,uint32_t n,A830PerfctrResult *result)
{
    if(!owner || !requests || !result || !n || n>MaxRequests)return kIOReturnBadArgument;
    for(uint32_t i=0;i<n;++i)result[i]={0,0,A830PerfctrSkipped,0};
    auto refuse=[&](uint32_t i,uint8_t why,IOReturn status) {result[i].status=why;++refusals_;return status;};
    for(uint32_t i=0;i<n;++i)
        if(const uint8_t why=check(requests[i]))return refuse(i,why,kIOReturnNotPermitted);
    Owner *o=find(owner);
    uint16_t pick[MaxRequests];
    for(uint32_t i=0;i<n;++i) {
        const A830PerfctrGroup &info=A830PerfctrGroups[requests[i].group];
        uint32_t chosen=Counters;
        for(uint32_t c=info.index+info.first;o && c<uint32_t(info.index)+info.count;++c) {
            uint32_t taken=0;   /* references earlier entries of this call already drop */
            for(uint32_t j=0;j<i;++j)taken+=pick[j]==c;
            if(refs_[c] && countable_[c]==requests[i].countable && o->refs[c]>taken) {chosen=c;break;}
        }
        if(chosen==Counters)return refuse(i,A830PerfctrNotHeld,kIOReturnNotFound);
        pick[i]=uint16_t(chosen);
    }
    bool changed=false;
    for(uint32_t i=0;i<n;++i) {
        const uint32_t c=pick[i];
        --refs_[c];--o->refs[c];--o->total;
        if(!refs_[c]) {--active_;changed=true;}
        const A830PerfctrGroup &info=A830PerfctrGroups[requests[i].group];
        result[i]={A830PerfctrCounters[c].lo,uint16_t(A830PerfctrCounters[c].lo+1u),A830PerfctrOk,uint8_t(c-info.index)};
    }
    if(!o->total)o->id=0;
    if(changed)++generation_;
    return kIOReturnSuccess;
}
uint32_t A830Perfctr::release(uint64_t owner)
{
    Owner *o=owner?find(owner):nullptr;
    if(!o)return 0;
    uint32_t dropped=0;
    bool changed=false;
    for(uint32_t c=0;c<Counters;++c) {
        if(!o->refs[c])continue;
        dropped+=o->refs[c];
        refs_[c]-=o->refs[c];
        o->refs[c]=0;
        if(!refs_[c]) {--active_;changed=true;}
    }
    o->id=0;o->total=0;
    if(changed)++generation_;
    return dropped;
}
uint32_t A830Perfctr::emit(uint32_t counter,uint32_t *out) const
{
    const A830PerfctrGroup &info=A830PerfctrGroups[group(counter)];
    const A830PerfctrCounter &reg=A830PerfctrCounters[counter];
    const uint32_t aperture=A8XX_CP_APERTURE_CNTL_HOST_PIPE(info.pipe),value=countable_[counter];
    uint32_t n=0;
    out[n*3]=aperture;out[n*3+1]=reg.sel;out[n*3+2]=value;++n;
    for(uint16_t dep:reg.dep)
        if(dep) {out[n*3]=aperture;out[n*3+1]=dep;out[n*3+2]=value;++n;}
    return n;
}
static uint32_t controls(uint32_t *out)
{
    /* KGSL: GEN8_RBBM_PERFCTR_CNTL then GEN8_RBBM_SLICE_PERFCTR_CNTL, PIPE_NONE, value 1; the slice one must be last. */
    out[0]=A8XX_CP_APERTURE_CNTL_HOST_PIPE(A8XX_PIPE_NONE);out[1]=A8XX_RBBM_PERFCTR_CNTL;out[2]=A830_RBBM_PERFCTR_CNTL_VALUE;
    out[3]=A8XX_CP_APERTURE_CNTL_HOST_PIPE(A8XX_PIPE_NONE);out[4]=A8XX_RBBM_SLICE_PERFCTR_CNTL;out[5]=A830_RBBM_PERFCTR_CNTL_VALUE;
    return 2;
}
uint32_t A830Perfctr::image(uint32_t *out) const
{
    uint32_t n=0;
    for(uint32_t c=0;c<Counters;++c)
        if(refs_[c])n+=emit(c,out+n*3);
    return n?n+controls(out+n*3):0;
}
uint32_t A830Perfctr::writesFor(const uint16_t *counters,uint32_t count,uint32_t *out) const
{
    uint32_t n=0;
    for(uint32_t i=0;i<count;++i)
        if(counters[i]<Counters && refs_[counters[i]])n+=emit(counters[i],out+n*3);
    return n?n+controls(out+n*3):0;
}
size_t A830Perfctr::describe(char *out,size_t bytes) const
{
    if(!out || !bytes)return 0;
    size_t used=0;
    auto put=[&](const char *format,auto... values) {
        if(used>=bytes)return;
        const int n=snprintf(out+used,bytes-used,format,values...);
        if(n>0)used+=size_t(n)<bytes-used?size_t(n):bytes-used-1;
    };
    put("%s","groups=");
    bool any=false;
    for(uint32_t g=0;g<A830_PERFCTR_GROUP_COUNT;++g) {
        const A830PerfctrGroup &info=A830PerfctrGroups[g];
        uint32_t counting=0;
        for(uint32_t c=info.index;c<uint32_t(info.index)+info.count;++c)counting+=refs_[c]>0;
        if(counting) {put("%s%s:%u",any?",":"",info.name,counting);any=true;}
    }
    uint32_t refs=0;
    for(uint32_t c=0;c<Counters;++c)refs+=refs_[c];
    put("%s active=%u owners=%u refs=%u gen=%u refused=%u",any?"":"none",active_,owners(),refs,generation_,refusals_);
    return used;
}
