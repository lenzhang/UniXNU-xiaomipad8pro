/* SPDX-License-Identifier: MIT */
/* W-133 (fix-v6-kernel-ool-submit-1224): the user client's entry routing (NativeAdrenoEntry.h, the code AGXDeviceUserClient::externalMethod
 * runs) under XNU's real structure-input rule, the out-of-line record's bounds, the Submit entry's counters, and the in-band cost before and
 * after (the deleted entry's tunnel check against NativeAdrenoEntryRouteOf plus its one counter). The record's own copy (sizes 4096, 4097,
 * 64 KiB, the maximum, a lying size, pages rewritten during the copy) is tested over the real NativeAdrenoPinTable in test_p1vm.cpp. */
#include "NativeAdrenoEntry.h"
#include <chrono>
#include <cstdio>
#include <cstring>
#include <vector>

static int failures;
#define CHECK(x) do {if(!(x)) {std::printf("FAIL %s:%d %s\n",__FILE__,__LINE__,#x);++failures;}} while(0)

/* What is_io_connect_method (k27 iokit/Kernel/IOUserClient.cpp) hands the driver for an IOConnectCallStructMethod of `bytes` bytes: up to
 * sizeof(io_struct_inband_t) in band; above, a descriptor of the caller's range while structureInput stays the (empty) MIG buffer. */
struct XnuArguments {
    const void *structureInput;
    uint32_t structureInputSize;
    bool descriptor;
    uint64_t descriptorLength;
};
static unsigned char migInband[4096];
static XnuArguments xnuArguments(const std::vector<unsigned char> &input)
{
    if(input.size()<=sizeof migInband) {
        std::memcpy(migInband,input.data(),input.size());
        return {migInband,uint32_t(input.size()),false,0};
    }
    return {migInband,0,true,input.size()};
}
static std::vector<unsigned char> tunneled(uint32_t method,uint64_t payload)
{
    std::vector<unsigned char> bytes(NativeAdrenoTunnelHeaderBytes+payload);
    const uint32_t header[2]={NativeAdrenoTunnelMagic,method};
    std::memcpy(bytes.data(),header,sizeof header);
    if(payload>=4) {const uint32_t buffers=1;std::memcpy(bytes.data()+8,&buffers,sizeof buffers);}
    return bytes;
}
/* The entry's whole decision for one call, as externalMethod and outOfLine() make it. */
struct Decision {
    NativeAdrenoEntryRoute route;
    uint32_t method;
    NativeAdrenoEntryCounter refusal;
    NativeAdrenoOutOfLineSpan span;
};
static Decision decide(uint32_t selector,const std::vector<unsigned char> &input)
{
    const XnuArguments a=xnuArguments(input);
    Decision d{};
    d.refusal=NativeAdrenoEntryNone;
    d.route=NativeAdrenoEntryRouteOf(selector,a.structureInput,a.structureInputSize,a.descriptor,&d.method);
    if(d.route==NativeAdrenoRouteOutOfLine) {
        uint32_t header[2]={};
        if(input.size()>=sizeof header)std::memcpy(header,input.data(),sizeof header);   /* the descriptor's readBytes(0, 8) */
        d.refusal=NativeAdrenoEntrySpan(selector,a.descriptorLength,header,&d.span);
    }
    return d;
}

static void routing()
{
    constexpr uint32_t admitted=4;   /* the tunnel rides any admitted selector */
    /* The largest in-band record: 4088 bytes behind the header, 4096 in all, stays in band and tunneled. */
    auto d=decide(admitted,tunneled(NativeAdrenoMethodSubmitJob,NativeAdrenoAbiInbandSubmitJobBytes));
    CHECK(d.route==NativeAdrenoRouteTunnel && d.method==NativeAdrenoMethodSubmitJob);
    /* One byte more goes out of line. XNU's arguments then carry a non-NULL structureInput of size 0: the deleted entry's test
     * (!structureInput && descriptor) is false for it, which is the W-133 failure; the descriptor alone routes it now. */
    const auto over=tunneled(NativeAdrenoMethodSubmitJob,NativeAdrenoAbiInbandSubmitJobBytes+1);
    const XnuArguments a=xnuArguments(over);
    CHECK(a.structureInput && !a.structureInputSize && a.descriptor);
    CHECK(!(!a.structureInput && a.descriptor));   /* KC 678a9098's out-of-line condition never held */
    d=decide(admitted,over);
    CHECK(d.route==NativeAdrenoRouteOutOfLine && d.refusal==NativeAdrenoEntryNone && d.span.method==NativeAdrenoMethodSubmitJob &&
          d.span.offset==8 && d.span.bytes==NativeAdrenoAbiInbandSubmitJobBytes+1);
    for(const uint64_t payload:{uint64_t(64)*1024,uint64_t(NativeAdrenoAbiMaxSubmitJobBytes)}) {
        d=decide(admitted,tunneled(NativeAdrenoMethodSubmitJob,payload));
        CHECK(d.route==NativeAdrenoRouteOutOfLine && d.refusal==NativeAdrenoEntryNone && d.span.offset==8 && d.span.bytes==payload);
    }
    /* Past the largest record the format describes: refused on the length alone, before anything would be wired. */
    d=decide(admitted,tunneled(NativeAdrenoMethodSubmitJob,uint64_t(NativeAdrenoAbiMaxSubmitJobBytes)+1));
    CHECK(d.route==NativeAdrenoRouteOutOfLine && d.refusal==NativeAdrenoEntryOolSize);
    CHECK(!NativeAdrenoEntryOutOfLineLength(7) && NativeAdrenoEntryOutOfLineLength(8) &&
          NativeAdrenoEntryOutOfLineLength(8+uint64_t(NativeAdrenoAbiMaxSubmitJobBytes)) &&
          !NativeAdrenoEntryOutOfLineLength(9+uint64_t(NativeAdrenoAbiMaxSubmitJobBytes)) && !NativeAdrenoEntryOutOfLineLength(UINT64_MAX));
    /* A header with less than a record behind it. */
    const uint32_t shortHeader[2]={NativeAdrenoTunnelMagic,NativeAdrenoMethodSubmitJob};
    NativeAdrenoOutOfLineSpan span{};
    CHECK(NativeAdrenoEntrySpan(admitted,8+NativeAdrenoAbiSubmitJobHeaderBytes-1,shortHeader,&span)==NativeAdrenoEntryOolSize);
    CHECK(NativeAdrenoEntrySpan(admitted,8+NativeAdrenoAbiSubmitJobHeaderBytes,shortHeader,&span)==NativeAdrenoEntryNone);
    /* Nothing but a SubmitJob record is ever larger than in band: another tunneled method, the probe, a fixed selector. */
    for(const uint32_t method:{uint32_t(NativeAdrenoMethodBoAlloc),uint32_t(NativeAdrenoMethodSetMetadata),uint32_t(NativeAdrenoTunnelProbe),0x7100u})
        CHECK(decide(admitted,tunneled(method,8192)).refusal==NativeAdrenoEntryOolMethod);
    std::vector<unsigned char> plain(8192);
    const uint32_t buffers=1;
    std::memcpy(plain.data(),&buffers,sizeof buffers);
    CHECK(decide(admitted,plain).refusal==NativeAdrenoEntryOolMethod);
    /* On selector 23 itself the record starts at byte 0 (its first word is buffer_count, never the magic). */
    d=decide(NativeAdrenoMethodSubmitJob,plain);
    CHECK(d.refusal==NativeAdrenoEntryNone && d.span.offset==0 && d.span.bytes==plain.size());
    /* A lying record (its counts say less or more than the descriptor holds) is not decided here: the span is the descriptor's whole
     * length and the record's copy refuses a size its counts do not give (test_p1vm). The decision reads no count. */
    std::vector<unsigned char> lying=tunneled(NativeAdrenoMethodSubmitJob,8192);
    const uint32_t hugeCounts[3]={UINT32_MAX,UINT32_MAX,UINT32_MAX};
    std::memcpy(lying.data()+8,hugeCounts,sizeof hugeCounts);
    d=decide(admitted,lying);
    CHECK(d.refusal==NativeAdrenoEntryNone && d.span.bytes==8192);
    /* In band: the probe, an unknown selector (the table answers Unsupported, counted as "selector"), selector 23 untunneled. */
    CHECK(decide(admitted,tunneled(NativeAdrenoTunnelProbe,0)).route==NativeAdrenoRouteProbe);
    CHECK(decide(0,std::vector<unsigned char>(16)).route==NativeAdrenoRouteTable);
    CHECK(decide(NativeAdrenoMethodSubmitJob,std::vector<unsigned char>(48)).route==NativeAdrenoRouteSubmit);
    uint32_t method=0;
    CHECK(NativeAdrenoEntryRouteOf(2,nullptr,0,false,&method)==NativeAdrenoRouteTable && method==2);
    CHECK(NativeAdrenoEntryRouteOf(2,migInband,7,false,&method)==NativeAdrenoRouteTable);
}

static void counters()
{
    uint64_t c[NativeAdrenoEntryCounters]={};
    NativeAdrenoEntryNote(c,NativeAdrenoEntryInBand);
    NativeAdrenoEntryNote(c,NativeAdrenoEntryNone);   /* an answer that is no refusal counts nothing */
    NativeAdrenoEntryNote(c,NativeAdrenoEntrySelector);
    NativeAdrenoEntryNoteBytes(c,4097);
    NativeAdrenoEntryNoteBytes(c,1000);
    NativeAdrenoEntryNoteBytes(c,NativeAdrenoAbiMaxSubmitJobBytes);
    CHECK(c[NativeAdrenoEntryInBand]==1 && c[NativeAdrenoEntrySelector]==1 && c[NativeAdrenoEntryOutOfLineMax]==NativeAdrenoAbiMaxSubmitJobBytes);
    uint64_t sum=0;
    for(unsigned i=0;i<NativeAdrenoEntryCounters;++i)if(i!=NativeAdrenoEntryOutOfLineMax)sum+=c[i];
    CHECK(sum==2);
    /* machdep.piano_adreno_submit_entry's text, as board/PianoA830.cpp prints it. */
    char line[512]={};
    size_t at=0;
    for(unsigned i=0;i<NativeAdrenoEntryCounters;++i)
        at+=std::snprintf(line+at,sizeof line-at,"%s%s=%llu",i?" ":"",NativeAdrenoEntryCounterName(i),(unsigned long long)c[i]);
    CHECK(!std::strcmp(line,"inband=1 ool=0 ool_max=135632 selector=1 ool_size=0 ool_method=0 ool_read=0 shape=0 record=0 no_memory=0 "
                            "closed=0 busy=0 refused=0"));
    CHECK(!NativeAdrenoEntryCounterName(NativeAdrenoEntryCounters));
}

/* The deleted in-band entry, as KC 678a9098 ran it before its table: the tunnel test on structureInput (the reference for the cost). */
__attribute__((noinline)) static unsigned oldEntry(uint32_t selector,const void *input,uint32_t size,const void *descriptor)
{
    if(input && size>=8 && static_cast<const uint32_t *>(input)[0]==NativeAdrenoTunnelMagic)
        return static_cast<const uint32_t *>(input)[1];
    if(!input && descriptor)return 0;
    return selector;
}
static uint64_t benchCounters[NativeAdrenoEntryCounters];
__attribute__((noinline)) static unsigned newEntry(uint32_t selector,const void *input,uint32_t size,const void *descriptor)
{
    uint32_t method=0;
    const auto route=NativeAdrenoEntryRouteOf(selector,input,size,descriptor!=nullptr,&method);
    NativeAdrenoEntryNote(benchCounters,NativeAdrenoEntryInBand);   /* submitJob's one arrival count */
    return route==NativeAdrenoRouteOutOfLine?0:method;
}
using EntryFn=unsigned (*)(uint32_t,const void *,uint32_t,const void *);
static double nsPerCall(EntryFn entry,const void *input,uint32_t size)
{
    constexpr unsigned calls=4000000;
    EntryFn volatile f=entry;   /* one real call per iteration, as the kernel's externalMethod is */
    double best=1e9;
    for(unsigned round=0;round<5;++round) {
        unsigned sink=0;
        const auto t0=std::chrono::steady_clock::now();
        for(unsigned i=0;i<calls;++i) {
            const void *in=input;
            asm volatile("" : "+r"(in));
            sink+=f(4,in,size,nullptr);
        }
        const auto t1=std::chrono::steady_clock::now();
        asm volatile("" : : "r"(sink));
        best=std::min(best,std::chrono::duration<double,std::nano>(t1-t0).count()/calls);
    }
    return best;
}

int main()
{
    routing();
    counters();
    const auto record=tunneled(NativeAdrenoMethodSubmitJob,NativeAdrenoAbiSubmitJobBytes(1,0,4));   /* a 1 IB + 4 pins Submit */
    std::memcpy(migInband,record.data(),record.size());
    const double before=nsPerCall(oldEntry,migInband,uint32_t(record.size())),after=nsPerCall(newEntry,migInband,uint32_t(record.size()));
    CHECK(oldEntry(4,migInband,uint32_t(record.size()),nullptr)==newEntry(4,migInband,uint32_t(record.size()),nullptr));
    std::printf("entry in band, ns per call (best of 5 x 4M): before %.2f after %.2f\n",before,after);
    if(failures)return 1;
    std::printf("PASS: entry routing under XNU's rule (4096 in band, 4097 / 64 KiB / %u B out of line, past it and short refused, "
                "only SubmitJob out of line), counters and the sysctl text\n",unsigned(8+NativeAdrenoAbiMaxSubmitJobBytes));
    return 0;
}
