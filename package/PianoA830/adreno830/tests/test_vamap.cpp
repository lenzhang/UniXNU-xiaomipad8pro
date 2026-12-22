/* SPDX-License-Identifier: MIT */
/* UniXNU-piano (2026-11-12): the GPU address space as macOS uses it, from the first macOS desktop's failures (run attend4: WindowServer's
 * BoMap answered NoResources when the VM's table ranges ran out, and two processes' BoMaps BadArgument outside their window). The
 * ADRENO830_MACOS pass: the connections' places (NativeAdrenoPlaces.h: every window, every address attributed to its place, the choice of
 * a place and how many there are), the BoMap refusal line for every reason (which argument, which limit, with its figures) within the
 * ring's line, and the address-space lines (the VM's totals, a connection's mappings against its window). The upstream pass has none of it. */
#include "XnuMemoryFixture.h"
#include "NativeAdrenoPublish.h"
#ifdef ADRENO830_MACOS
#include "NativeAdrenoMapLines.h"
#include "NativeAdrenoSubmit.h"
#endif
#include <cstdio>
#include <cstring>
#include <vector>
#ifdef ADRENO830_MACOS
#define CHECK(x) do {++checks;if(!(x)){std::fprintf(stderr,"line %d: %s\n",__LINE__,#x);std::exit(1);}}while(0)
static unsigned checks;

static void failureSnapshots()
{
    NativeAdrenoFailureSnapshot s{};s.captured=true;s.sequence=UINT64_MAX;
    s.alloc={NativeAdrenoAllocWhyImport,NativeAdrenoMethodBoImport,UINT64_MAX,UINT64_MAX,UINT64_MAX,UINT64_MAX,UINT64_MAX};
    s.alloc.failure={"import-readonly-descriptor",kIOReturnNoMemory};
    s.map={NativeAdrenoMapWhyVm,UINT64_MAX,UINT64_MAX,UINT64_MAX,UINT64_MAX,
        {NativeAdrenoVmWhySpans,UINT64_MAX,UINT64_MAX,UINT64_MAX,nullptr,UINT64_MAX,UINT64_MAX,UINT64_MAX,UINT64_MAX,UINT64_MAX,UINT64_MAX},true};
    s.usage={UINT64_MAX,UINT64_MAX,UINT64_MAX,UINT64_MAX,UINT64_MAX,UINT64_MAX};
    s.objects=s.capacity=s.pool=s.other=s.imports=UINT64_MAX;
    s.backing={UINT64_MAX,UINT64_MAX,UINT64_MAX,UINT64_MAX,UINT64_MAX,UINT64_MAX,UINT64_MAX,UINT64_MAX,UINT64_MAX};
    char line[NativeAdrenoMapLineBytes];
    for(uint32_t method:{uint32_t(NativeAdrenoMethodBoAlloc),uint32_t(NativeAdrenoMethodBoImport),uint32_t(NativeAdrenoMethodBoMap)})
        for(unsigned row=0;row<NativeAdrenoFailureLines;++row) {
            const int n=NativeAdrenoFailureLine(line,sizeof line,row,s,31,2147483647,method,kIOReturnNoMemory);
            CHECK(n>0 && size_t(n)<sizeof line && std::strstr(line,"refusal n=18446744073709551615"));
        }
    s.map.why=NativeAdrenoMapWhyVmAccess;
    const int map_length=NativeAdrenoFailureLine(line,sizeof line,1,s,31,2147483647,NativeAdrenoMethodBoMap,kIOReturnNotReady);
    CHECK(map_length>0 && size_t(map_length)<sizeof line && std::strstr(line,"reason=NativeAdrenoMapWhyVmAccess"));
    s.map.why=NativeAdrenoMapWhyResumeConnection;
    CHECK(NativeAdrenoFailureLine(line,sizeof line,1,s,31,2147483647,NativeAdrenoMethodBoMap,kIOReturnNotReady)>0 &&
        !std::strstr(line,"reason=NativeAdrenoMapWhyVmAccess"));
    NativeAdrenoFailureRecord first{};
    CHECK(!first.line(line,sizeof line,0) && !line[0]);
    CHECK(!first.remember(s,2,2399,NativeAdrenoMethodBoImport,kIOReturnBadArgument));
    CHECK(first.remember(s,2,2399,NativeAdrenoMethodBoImport,kIOReturnNoMemory));
    s.sequence=2;s.alloc.failure.stage="overwritten";
    CHECK(!first.remember(s,7,159,NativeAdrenoMethodBoMap,kIOReturnNoResources));
    CHECK(first.line(line,sizeof line,0)>0 && std::strstr(line,"pid=2399 slot=2") && std::strstr(line,"n=18446744073709551615"));
    CHECK(first.line(line,sizeof line,1)>0 && std::strstr(line,"import-readonly-descriptor") && !std::strstr(line,"overwritten"));
    NativeAdrenoResidencyRecord residency{"1234567890123456789",UINT32_MAX,2147483647,
        {UINT64_MAX,UINT64_MAX,UINT64_MAX,UINT64_MAX,UINT64_MAX,UINT64_MAX}};
    char residency_line[NativeAdrenoResidencyLineBytes];
    const int n=residency.line(residency_line,sizeof(residency_line)-1,31,"closed",UINT64_MAX,UINT64_MAX);
    CHECK(n>0 && size_t(n)<sizeof(residency_line)-1);
    CHECK(std::strstr(residency_line,"largest-vm-hole=18446744073709551615"));
}

/* The places (NativeAdrenoPlaces.h, W-091): a window follows from its number; every address names one place or none; the lowest free one is
 * taken; the number of places follows from the SMMU's input size, nothing of ours. */
static void places()
{
    constexpr uint64_t gib=UINT64_C(1)<<30,page=4096;
    using Map=NativeAdrenoPlaceMap;
    const Map wide(UINT64_C(1)<<48),narrow(UINT64_C(1)<<39);
    CHECK(wide.count()==26213 && narrow.count()==50 && !Map().count() && !Map(0).count() && !Map(256*gib).count() && !Map((UINT64_C(1)<<39)-1).count());
    /* what each input size of the SMMU gives (IDR2.UBS: 40, 42, 44 bits) */
    CHECK(Map(UINT64_C(1)<<40).count()==101 && Map(UINT64_C(1)<<42).count()==408 && Map(UINT64_C(1)<<44).count()==1637);
    /* DeviceInfo's aperture is va_start + va_size: the whole input */
    CHECK(Map(0x20000000ull+((UINT64_C(1)<<48)-0x20000000ull)).count()==26213);
    CHECK(wide.window(0).start==500*gib && wide.window(0).bytes==10*gib+gib/2 && wide.objectLimit(0)==gib*7/2);
    CHECK(wide.window(1).start==8*gib && wide.window(49).start+wide.window(49).bytes==498*gib && wide.window(50).start==512*gib);
    CHECK(!wide.window(26213).bytes && !wide.window(NativeAdrenoNoPlace).bytes && !wide.objectLimit(26213) && !narrow.window(50).bytes);
    CHECK(wide.windowsEnd()==wide.window(26212).start+10*gib && wide.windowsEnd()<=(UINT64_C(1)<<48)-Map::TopGuard &&
          (UINT64_C(1)<<48)-Map::TopGuard-wide.windowsEnd()<10*gib && narrow.windowsEnd()==500*gib+10*gib+gib/2);
    /* a place keeps its window whatever the input size */
    for(unsigned p=0;p<narrow.count();++p)CHECK(narrow.window(p).start==wide.window(p).start && narrow.window(p).bytes==wide.window(p).bytes);
    /* every window: page aligned, inside the client range, disjoint from its neighbours, and its edges name it and nobody else */
    uint64_t total=0,end=0;
    for(unsigned p=1;p<wide.count();++p) {
        const NativeAdrenoClientWindow w=wide.window(p);
        CHECK(w.bytes==10*gib && !(w.start&(page-1)) && w.start>=0x20000000ull && w.start>=end);
        CHECK(w.start+w.bytes<=500*gib || w.start>=500*gib+10*gib+gib/2);   /* never WindowServer's */
        CHECK(wide.at(w.start)==p && wide.at(w.start+w.bytes-1)==p && wide.objectLimit(p)==gib);
        CHECK(wide.at(w.start-1)==(w.start==end?p-1:unsigned(NativeAdrenoNoPlace)));
        end=w.start+w.bytes;total+=w.bytes;
    }
    CHECK(total==26212*(10*gib) && total/1024/gib==255);   /* 255.9 of the 256 TiB */
    for(const uint64_t nobody:{uint64_t(0),uint64_t(0x1fffffff),8*gib-1,498*gib,500*gib-1,500*gib+10*gib+gib/2,512*gib-1,wide.windowsEnd(),
                               (UINT64_C(1)<<48)-1,UINT64_C(1)<<48,UINT64_MAX})
        CHECK(wide.at(nobody)==NativeAdrenoNoPlace && Map().at(nobody)==NativeAdrenoNoPlace);
    CHECK(wide.at(500*gib)==0 && wide.at(500*gib+10*gib+gib/2-1)==0 && narrow.at(512*gib)==NativeAdrenoNoPlace && narrow.at(8*gib)==1);
    /* the choice: WindowServer 0, its second connection and anybody else the lowest free one of the others, whatever the name; nobody
     * but WindowServer gets 0; at the end none */
    std::vector<bool> taken(wide.count());
    const auto free=[&](unsigned p) {return !taken[p];};
    CHECK(wide.pick(true,"WindowServer",free)==0 && wide.pick(false,"Dock",free)==1);
    taken[0]=true;
    CHECK(wide.pick(true,"WindowServer",free)==1);
    for(unsigned p=1;p<wide.count();++p) {
        if(p<70 || p>wide.count()-3)CHECK(wide.pick(false,p&1?"System Settings":"Chess",free)==p);
        taken[p]=true;
    }
    CHECK(wide.pick(false,"Chess",free)==NativeAdrenoNoPlace && wide.pick(true,"WindowServer",free)==NativeAdrenoNoPlace);
    taken[17]=false;
    CHECK(wide.pick(false,"Chess",free)==17 && wide.pick(true,"WindowServer",free)==17);
    taken[17]=true;taken[0]=false;
    CHECK(wide.pick(false,"Chess",free)==NativeAdrenoNoPlace && wide.pick(true,"WindowServer",free)==0);
    CHECK(Map().pick(true,"WindowServer",free)==NativeAdrenoNoPlace);
}

static void refusalLines()
{
    char line[NativeAdrenoMapLineBytes];
    auto says=[&](const NativeAdrenoMapRefusal &r,const char *text) {
        NativeAdrenoMapRefusalLine(line,sizeof line,r);
        if(std::strcmp(line,text))std::fprintf(stderr,"got  \"%s\"\nwant \"%s\"\n",line,text);
        return !std::strcmp(line,text) && std::strlen(line)<NativeAdrenoMapLineBytes;
    };
    CHECK(says({NativeAdrenoMapWhyWindow,0xE0001000ull,0x100000,0x100000000ull,0x11C000000ull,{},false},
               "BoMap refused: iova 0xe0001000 + 1024 KiB ends past this connection's window 0x100000000-0x11c000000"));
    CHECK(says({NativeAdrenoMapWhyRequest,2,0,1,0,{},false},
               "BoMap refused: the request: permissions 0x2 writeback 0 shareability 1, reserved/iova low bits 0"));
    CHECK(says({NativeAdrenoMapWhyHandle,0x55,0,0,0,{},false},"BoMap refused: handle 0x55 is no live object"));
    CHECK(says({NativeAdrenoMapWhyHandle,0x55,1,0,0,{},false},"BoMap refused: handle 0x55 is not ready (being made, or its release failed)"));
    CHECK(says({NativeAdrenoMapWhyMapped,7,0x21000000,0,0,{},false},"BoMap refused: handle 0x7 is mapped already, at 0x21000000"));
    CHECK(says({NativeAdrenoMapWhyScanout,1,0,0,0,{},false},"BoMap refused: the scanout asked without write (permissions 0x1)"));
    CHECK(says({NativeAdrenoMapWhyNotOpen,0,0,0,0,{},false},"BoMap refused: the connection is not open"));
    /* The VM's: the table ranges told apart from the records, with the run's figures. */
    CHECK(says({NativeAdrenoMapWhyVm,0x5A000000,64u<<20,16384,0,{NativeAdrenoVmWhySpans,16384,11200,524288,nullptr},true},
               "BoMap refused by the VM: table ranges full, 16384 needed, 11200 free of 524288 (iova 0x5a000000, 65536 KiB in 16384 ranges)"));
    CHECK(says({NativeAdrenoMapWhyVm,0x5A000000,4096,1,0,{NativeAdrenoVmWhyObjects,32768,32768,0,nullptr},false},
               "BoMap refused by the VM: mapping records full, 32768 of 32768, another call's (iova 0x5a000000, 4 KiB in 1 ranges)"));
    CHECK(says({NativeAdrenoMapWhyVm,0x2000,8192,2,0,{NativeAdrenoVmWhyOverlap,0x2000,0x1000,0,nullptr},true},
               "BoMap refused by the VM: overlaps the mapping at 0x1000 (iova 0x2000, 8 KiB in 2 ranges)"));
    CHECK(says({NativeAdrenoMapWhyVm,0x4000000,4096,1,0,{NativeAdrenoVmWhyReserved,0x4000000,4096,0,nullptr},true},
               "BoMap refused by the VM: a reserved window (null guard, GMEM) (iova 0x4000000, 4 KiB in 1 ranges)"));
    CHECK(says({NativeAdrenoMapWhyVm,0x30000000,4096,1,0,{NativeAdrenoVmWhyReserveSpans,1,30000,32768,nullptr},true},
               "BoMap refused by the VM: the render server's reserve, 1 ranges needed, 30000 free, 32768 kept (iova 0x30000000, 4 KiB in 1 ranges)"));
    CHECK(says({200,0,0,0,0,{},false},"BoMap refused: no reason recorded"));
    /* Every reason at its widest stays inside the ring's line. */
    for(uint8_t why=NativeAdrenoVmWhyNone;why<=NativeAdrenoVmWhyNotReady;++why) {
        NativeAdrenoMapRefusal r{NativeAdrenoMapWhyVm,UINT64_MAX,UINT64_MAX,UINT64_MAX,UINT64_MAX,{why,UINT64_MAX,UINT64_MAX,UINT64_MAX,nullptr},false};
        NativeAdrenoMapRefusalLine(line,sizeof line,r);
        CHECK(std::strlen(line)<NativeAdrenoMapLineBytes && !std::strncmp(line,"BoMap refused by the VM: ",25));
    }
}

/* 2026-11-12: a BoAlloc's or BoImport's reason (lastAllocRefusal), every one within the ring's line at its widest. */
static void allocLines()
{
    char line[NativeAdrenoMapLineBytes];
    auto says=[&](const NativeAdrenoAllocRefusal &r,const char *text) {
        NativeAdrenoAllocRefusalLine(line,sizeof line,r);
        if(std::strcmp(line,text))std::fprintf(stderr,"got  \"%s\"\nwant \"%s\"\n",line,text);
        return !std::strcmp(line,text) && std::strlen(line)<NativeAdrenoMapLineBytes;
    };
    CHECK(says({NativeAdrenoAllocWhyLimit,NativeAdrenoMethodBoAlloc,(1025ull<<20)+4096,0x14000000ull,0x14000000ull,0,0},
               "BoAlloc refused: 1026 MiB is past this connection's per-object limit of 320 MiB (its GPU window)"));
    CHECK(says({NativeAdrenoAllocWhyLimit,NativeAdrenoMethodBoImport,4096ull<<20,0xFFFFF000ull,0,0,0},
               "BoImport refused: 4096 MiB is past the per-object limit of 4095 MiB"));
    CHECK(says({NativeAdrenoAllocWhyRequest,NativeAdrenoMethodBoAlloc,4097,12,0,0,0},
               "BoAlloc refused: the request: 4097 bytes (whole 4 KiB pages), alignment 2^12 (12..24), contiguous 0"));
    CHECK(says({NativeAdrenoAllocWhyRequest,NativeAdrenoMethodBoImport,8192,0x10000001,0,0,0},
               "BoImport refused: the request: 8192 bytes at 0x10000001 (both whole 4 KiB pages, nonzero)"));
    CHECK(says({NativeAdrenoAllocWhyObjects,NativeAdrenoMethodBoAlloc,1024,1024,0,0,0},"BoAlloc refused: no object slot free, 1024 live of 1024"));
    CHECK(says({NativeAdrenoAllocWhyMemory,NativeAdrenoMethodBoAlloc,1088ull<<20,0xe00002bdull,412ull<<20,96ull<<20,512ull<<20},
               "BoAlloc refused: 1088 MiB: pool 412 MiB free, largest 96, 512 kept for the render server; then no pages from XNU (0xe00002bd NoMemory)"));
    CHECK(says({NativeAdrenoAllocWhyMemory,NativeAdrenoMethodBoAlloc,64ull<<20,0xe00002bdull,0,0,0},
               "BoAlloc refused: 64 MiB: pool 0 MiB free, largest 0; then no pages from XNU (0xe00002bd NoMemory)"));
    CHECK(says({NativeAdrenoAllocWhyWriteCombine,NativeAdrenoMethodBoAlloc,32ull<<20,0xe00002c7ull,0,0,0},
               "BoAlloc refused: 32 MiB: its pages' write-combined attribute was refused (0xe00002c7)"));
    CHECK(says({NativeAdrenoAllocWhyImport,NativeAdrenoMethodBoImport,26ull<<20,0xe00002c8ull,18,0x104000000ull,0},
               "BoImport refused: 26 MiB at 0x104000000: the task's pages were not pinned (0xe00002c8 VMError, stage 18)"));
    CHECK(says({NativeAdrenoAllocWhySurface,NativeAdrenoMethodBoImport,26ull<<20,0xe00002f0ull,1234,0,0},
               "BoImport refused: 26 MiB: IOSurface 1234 gave no device cache (0xe00002f0 NotFound)"));
    CHECK(says({NativeAdrenoAllocWhyNotOpen,NativeAdrenoMethodBoAlloc,0,0,0,0,0},"BoAlloc refused: the connection is not open"));
    CHECK(says({200,NativeAdrenoMethodBoImport,0,0,0,0,0},"BoImport refused: no reason recorded"));
    for(uint8_t why=NativeAdrenoAllocWhyNone;why<=NativeAdrenoAllocWhySurface;++why)
        for(uint32_t method:{uint32_t(NativeAdrenoMethodBoAlloc),uint32_t(NativeAdrenoMethodBoImport)}) {
            const NativeAdrenoAllocRefusal r{why,method,UINT64_MAX,0xe00002c8ull,UINT64_MAX,UINT64_MAX,UINT64_MAX};
            NativeAdrenoAllocRefusalLine(line,sizeof line,r);
            CHECK(std::strlen(line)<NativeAdrenoMapLineBytes && (!std::strncmp(line,"BoAlloc refused: ",17) || !std::strncmp(line,"BoImport refused: ",18)));
        }
}

static void accounting()
{
    char line[NativeAdrenoMapLineBytes];
    NativeAdrenoVaTotalsLine(line,sizeof line,5316,32768,231002,524288,1795,936,1024,701);
    CHECK(!std::strcmp(line,"va/map: VM 5316/32768 records, 231002/524288 ranges (44.0%), 1795 MiB mapped; pool 936/1024 MiB, 701 MiB outside it"));
    NativeAdrenoVaTotalsLine(line,sizeof line,UINT64_MAX,UINT64_MAX,UINT64_MAX,UINT64_MAX,UINT64_MAX,UINT32_MAX,UINT32_MAX,UINT32_MAX);
    CHECK(std::strlen(line)<NativeAdrenoMapLineBytes);
    NativeAdrenoVaTotalsLine(line,sizeof line,0,32768,0,0,0,0,0,0);
    CHECK(!std::strncmp(line,"va/map: VM 0/32768 records, 0/0 ranges (0.0%)",45));
    char entry[64];
    NativeAdrenoMapUsage ws{3120,150123,1153ull<<20,0x20000000ull,0xE0000000ull,0x20000000ull+(1290ull<<20)};
    CHECK(NativeAdrenoVaClientEntry(entry,sizeof entry,0,"WindowServer",ws)>0 && !std::strcmp(entry," 0:WindowServer 1153/3584M pk1290 3120o 150kr"));
    NativeAdrenoMapUsage small{12,40,(1u<<20)+1,0x190000000ull,0x14000000ull,0x190000000ull+0x101000};
    CHECK(NativeAdrenoVaClientEntry(entry,sizeof entry,4,"com.apple.dock.extra",small)>0 && !std::strcmp(entry," 4:com.apple.dock 2/320M pk2 12o 40r"));
    NativeAdrenoMapUsage none{};
    CHECK(NativeAdrenoVaClientEntry(entry,sizeof entry,31,nullptr,none)>0 && !std::strcmp(entry," 31: 0/0M pk0 0o 0r"));
}

/* A connection's live objects by size (2026-11-12, desk-dev): the classes' bounds and the line within the ring's. */
static void sizeLines()
{
    CHECK(NativeAdrenoSizeClass(4096,false)==0 && NativeAdrenoSizeClass((1u<<20)-4096,false)==0 && NativeAdrenoSizeClass(1u<<20,false)==1);
    CHECK(NativeAdrenoSizeClass((16u<<20)-4096,false)==1 && NativeAdrenoSizeClass(16u<<20,false)==2 && NativeAdrenoSizeClass(64u<<20,false)==3);
    CHECK(NativeAdrenoSizeClass(UINT64_C(1)<<30,false)==3 && NativeAdrenoSizeClass(4096,true)==4 && NativeAdrenoSizeClass(UINT64_C(1)<<30,true)==4);
    char line[NativeAdrenoMapLineBytes];
    const NativeAdrenoSizeUsage ws{{900,100,25,3,300},{60ull<<20,300ull<<20,520ull<<20,240ull<<20,(150ull<<20)-1}};
    CHECK(NativeAdrenoVaSizesLine(line,sizeof line,0,"WindowServer",ws)>0);
    CHECK(!std::strcmp(line,"va/sizes: 0:WindowServer <1M 900/60M 1-16M 100/300M 16-64M 25/520M 64M+ 3/240M imp 300/150M"));
    const NativeAdrenoSizeUsage most{{UINT64_MAX,UINT64_MAX,UINT64_MAX,UINT64_MAX,UINT64_MAX},
                                     {UINT64_MAX/2,UINT64_MAX/2,UINT64_MAX/2,UINT64_MAX/2,UINT64_MAX/2}};
    NativeAdrenoVaSizesLine(line,sizeof line,31,"com.apple.WebKit.GPU",most);
    CHECK(std::strlen(line)<NativeAdrenoMapLineBytes && !std::strncmp(line,"va/sizes: 31:com.apple.WebK <1M ",32));
}

/* The failure lines' counts (2026-11-12, desk-dev): a process's own first failure is written although an earlier process of its name
 * failed the same way 10000 times; the same process keeps counting by decades. */
static void eventCounts()
{
    static NativeAdrenoEventTable table;
    const uint32_t kind=1|2u<<8,status=0xe00002bd;
    CHECK(NativeAdrenoEventNote(&table,"WindowServer",kind,status,98)==1);
    for(uint32_t i=2;i<=10000;++i)CHECK(NativeAdrenoEventNote(&table,"WindowServer",kind,status,98)==(NativeAdrenoEventDecade(i)?i:0));
    CHECK(NativeAdrenoEventNote(&table,"WindowServer",kind,status,1463)==1);   /* the next WindowServer: its first time */
    CHECK(!NativeAdrenoEventNote(&table,"WindowServer",kind,status,1463));
    CHECK(NativeAdrenoEventNote(&table,"WindowServer",kind,status,98)==1);
    CHECK(NativeAdrenoEventNote(&table,"",3,0)==1 && !NativeAdrenoEventNote(&table,"",3,0));   /* no process: never restarts */
    CHECK(table.keys[0].pid==98 && table.keys[1].pid==0 && !table.others);
}

/* 2026-11-21 (20261121-ws-crash: "WindowServer[102] slot 0 Submit -> BadArgument" said nothing more): a Submit's reason
 * (lastSubmitRefusal), the entry's figures for the entry checks, every reason within the ring's line at its widest. */
static void submitLines()
{
    char line[NativeAdrenoMapLineBytes];
    const IOReturn bad=IOReturn(0xe00002c2u);
    auto says=[&](const NativeAdrenoSubmitRefusal &r,const char *text) {
        NativeAdrenoSubmitRefusalLine(line,sizeof line,r);
        if(std::strcmp(line,text))std::fprintf(stderr,"got  \"%s\"\nwant \"%s\"\n",line,text);
        return !std::strcmp(line,text) && std::strlen(line)<NativeAdrenoMapLineBytes;
    };
    CHECK(says({NativeAdrenoSubmitWhyHandle,3,12,0,0x5d5b1000,8028,0,0,0x4d2,0,bad},
               "submit refused: handle unknown: entry 3/12 handle 0 iova 0x5d5b1000 bytes 8028 (not mapped), no live object, next handle 0x4d2"));
    CHECK(says({NativeAdrenoSubmitWhyNotMapped,1,2,0x56,0x21000000,64,0,16384,0,0,bad},
               "submit refused: not mapped: entry 1/2 handle 0x56 iova 0x21000000 bytes 64 (not mapped), object of 16 KiB"));
    CHECK(says({NativeAdrenoSubmitWhyNotMapped,1,2,0x56,0x21000000,64,0,0,0,0x99,bad},
               "submit refused: not mapped: entry 1/2 handle 0x56 iova 0x21000000 bytes 64 (not mapped), VM mapping 0x99: 0xe00002c2 BadArgument"));
    CHECK(says({NativeAdrenoSubmitWhyRange,0,1,0x55,0x5d5b1000,8192,0x5d5b0000,0x1000,3,0x99,bad},
               "submit refused: range: entry 0/1 handle 0x55 iova 0x5d5b1000 bytes 8192 (mapped 0x5d5b0000+0x1000), permissions 0x3"));
    CHECK(says({NativeAdrenoSubmitWhyBytes,5,6,0x57,0x21000000,6,0,0,0,0,bad},
               "submit refused: bytes: entry 5/6 handle 0x57 iova 0x21000000 bytes 6 (mapping not looked up)"));
    CHECK(says({NativeAdrenoSubmitWhyCount,UINT32_MAX,0,0,0,0,0,0,0,0,bad},"submit refused: count: 0 buffers (1..128), reserved 0"));
    CHECK(says({NativeAdrenoSubmitWhyQueue,UINT32_MAX,4,0,0,0,0,0,9,0,bad},
               "submit refused: queue: 9 is not an open queue of this connection (4 buffers)"));
    CHECK(says({NativeAdrenoSubmitWhyWaitFence,UINT32_MAX,1,0,0,0,0,0,3,0,bad},
               "submit refused: wait fence: 3 was never issued (0xe00002c2 BadArgument, 1 buffers)"));
    CHECK(says({NativeAdrenoSubmitWhyOther,UINT32_MAX,7,0,0,0,0,0,0,0,IOReturn(0xe00002bdu)},
               "submit refused: other: 0xe00002bd NoMemory (7 buffers)"));
    for(uint8_t why=NativeAdrenoSubmitWhyNone;why<=NativeAdrenoSubmitWhyOther;++why)
        for(uint32_t index:{0u,UINT32_MAX-1,UINT32_MAX}) {
            NativeAdrenoSubmitRefusal r{why,index,UINT32_MAX,UINT64_MAX,UINT64_MAX,UINT64_MAX,UINT64_MAX,UINT64_MAX,UINT64_MAX,UINT64_MAX,bad};
            NativeAdrenoSubmitRefusalLine(line,sizeof line,r);
            CHECK(std::strlen(line)<NativeAdrenoMapLineBytes && !std::strncmp(line,"submit refused: ",16));
        }
}
#endif

int main()
{
#ifdef ADRENO830_MACOS
    failureSnapshots();places();
    refusalLines();
    submitLines();
    allocLines();
    accounting();
    sizeLines();
    eventCounts();
    std::printf("PASS: macOS GPU address space: the places of the 48-bit input (26213: WindowServer 10.5 GiB, every other connection 10 GiB; "
                "50 at 39 bits), every window disjoint and its edges its own, the lowest free place taken, none past the end, "
                "BoMap, BoAlloc, BoImport and Submit refusal lines for every reason within the ring's line, the address-space totals and "
                "per-connection lines, the objects by size, failure counts per process (%u checks)\n",checks);
#else
    std::printf("PASS: macOS GPU address space: nothing in the upstream pass\n");
#endif
    return 0;
}
