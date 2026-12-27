/* SPDX-License-Identifier: GPL-2.0-or-later */
/* W-258: how the kernel's own user client tells an empty request, a bad range and a full object table apart. The real
 * NativeAdrenoUserClient over test_userclient.cpp's software peers (its main renamed). */
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wreturn-type"   /* its main ends without a return */
#define main userclient_main
#include "test_userclient.cpp"
#undef main
#pragma clang diagnostic pop
extern "C" volatile uint64_t native_adreno_import_diag[10];   /* NativeAdrenoUserClient.cpp */

int main()
{
    void *task=reinterpret_cast<void *>(0x77);
    Path p;CHECK(exposed(p)==kIOReturnSuccess);
    NativeAdrenoAbiBoAllocReply reply{};
    const auto import=[&](uint64_t address,uint64_t bytes) {
        NativeAdrenoAbiBoImport request_{address,bytes,0};reply.handle=1;return p.client.importBo(&request_,task,&reply);};
    const auto alloc=[&](uint64_t bytes) {
        NativeAdrenoAbiBoAlloc request_{bytes,12,0};reply.handle=1;return p.client.allocBo(&request_,&reply);};
    const auto why=[&] {return p.client.lastAllocRefusal().why;};
    const uint64_t at=0x10000000,limit=p.client.maxObjectBytes();

    /* Empty, unaligned and overflowing requests: BadArgument "request" (or "limit"), no object, no pages wired. */
    const size_t live=p.client.liveObjects();const unsigned wired=fixture.imports_live;
    const uint64_t calls=native_adreno_import_diag[0],refused=native_adreno_import_diag[1];
    CHECK(import(at,0)==kIOReturnBadArgument && !reply.handle && why()==NativeAdrenoAllocWhyRequest);
    CHECK(native_adreno_import_diag[3]==1 && native_adreno_import_diag[4]==0 && native_adreno_import_diag[5]==at);
    CHECK(import(0,0)==kIOReturnBadArgument && import(0,4096)==kIOReturnBadArgument && why()==NativeAdrenoAllocWhyRequest);
    CHECK(alloc(0)==kIOReturnBadArgument && !reply.handle && why()==NativeAdrenoAllocWhyRequest);
    for(uint64_t bytes:{UINT64_C(1),UINT64_C(4095),UINT64_C(4097)})
        CHECK(import(at,bytes)==kIOReturnBadArgument && why()==NativeAdrenoAllocWhyRequest &&
              alloc(bytes)==kIOReturnBadArgument && why()==NativeAdrenoAllocWhyRequest);
    CHECK(import(at,limit+4096)==kIOReturnBadArgument && why()==NativeAdrenoAllocWhyLimit);
    CHECK(import(at,UINT64_MAX&~UINT64_C(4095))==kIOReturnBadArgument && why()==NativeAdrenoAllocWhyLimit);
    CHECK(alloc(limit+4096)==kIOReturnBadArgument && why()==NativeAdrenoAllocWhyLimit);
    CHECK(p.client.liveObjects()==live && fixture.imports_live==wired);
    CHECK(native_adreno_import_diag[0]==calls+8 && native_adreno_import_diag[1]==refused+8);
    std::printf("empty import, empty alloc -> BadArgument why=request, 0 objects, 0 pages wired\n");
    /* The neighbour: one page is served, and given back. */
    CHECK(import(at,4096)==kIOReturnSuccess && reply.handle);
    NativeAdrenoAbiBoFree one{reply.handle};CHECK(p.client.freeBo(&one)==kIOReturnSuccess);
    CHECK(alloc(4096)==kIOReturnSuccess && reply.handle);
    one={reply.handle};CHECK(p.client.freeBo(&one)==kIOReturnSuccess && p.client.liveObjects()==live);

    /* A full object table: NoResources "objects", stage 2. An empty request to the same table is still BadArgument "request". */
    Path q;
    CHECK(exposed(q)==kIOReturnSuccess);
    CHECK(q.client.close()==kIOReturnSuccess);
    CHECK(q.client.open(NativeAdrenoAbiVersion,&q.vm,&q.execbuf,&q.ring,32,36,NativeAdrenoClientMinObjects)==kIOReturnSuccess);
    std::vector<uint64_t> held;
    for(unsigned i=0;i<NativeAdrenoClientMinObjects;++i) {
        NativeAdrenoAbiBoAlloc request_{4096,12,0};
        CHECK(q.client.allocBo(&request_,&reply)==kIOReturnSuccess && reply.handle);held.push_back(reply.handle);
    }
    NativeAdrenoAbiBoImport page{at,4096,0},empty{at,0,0};
    CHECK(q.client.importBo(&page,task,&reply)==kIOReturnNoResources && !reply.handle);
    CHECK(q.client.lastAllocRefusal().why==NativeAdrenoAllocWhyObjects && q.client.lastAllocRefusal().a==held.size() &&
          native_adreno_import_diag[3]==2);
    CHECK(q.client.importBo(&empty,task,&reply)==kIOReturnBadArgument &&
          q.client.lastAllocRefusal().why==NativeAdrenoAllocWhyRequest && native_adreno_import_diag[3]==1);
    CHECK(q.client.liveObjects()==held.size());
    std::printf("full table of %zu -> NoResources why=objects; an empty request there -> BadArgument why=request\n",held.size());
    for(uint64_t handle:held) {NativeAdrenoAbiBoFree back{handle};CHECK(q.client.freeBo(&back)==kIOReturnSuccess);}
    CHECK(q.client.importBo(&page,task,&reply)==kIOReturnSuccess && reply.handle);
    NativeAdrenoAbiBoFree last{reply.handle};CHECK(q.client.freeBo(&last)==kIOReturnSuccess && !q.client.liveObjects());
    std::puts("PASS: kernel replay");
}
