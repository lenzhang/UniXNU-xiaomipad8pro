/* SPDX-License-Identifier: MIT */
/* Extension cases use test_userclient's real client, SMMU and CP fixture. */
#ifndef PIANO_A830_ABI_EXTENSIONS_TESTS_H
#define PIANO_A830_ABI_EXTENSIONS_TESTS_H
#include "NativeAdrenoFenceSeq.h"

extern "C" {
extern uint32_t *native_adreno_pass_log,*native_adreno_pipe_log;
extern uint32_t native_adreno_pass_count,native_adreno_pipe_count;
}

static IOReturn abiCall(NativeAdrenoUserClient &client,uint32_t method,const void *input,size_t input_size,
                       void *output=nullptr,size_t output_size=0)
{
    return client.dispatch(method,input,input_size,output,output_size,&ringclock);
}

/* One SubmitJob as the IOKit wrapper runs it: the record read once into a pin table (NativeAdrenoPinTable::prepare), then dispatched. */
static IOReturn pinCall(NativeAdrenoUserClient &client,NativeAdrenoSubmit &submit,const void *input,size_t input_size,
                         void *output,size_t output_size)
{
    NativeAdrenoPinTable table;
    if(const auto status=table.prepare(input,input_size,submit,client.capacity()))return status;
    return client.dispatch(NativeAdrenoMethodSubmitJob,input,input_size,output,output_size,&ringclock,&table);
}

/* The packed record of a job (NativeAdrenoEncodeSubmitJob); empty when a count is out of range. */
static std::vector<uint8_t> jobRecord(const NativeAdrenoSubmitCommands &commands,const std::vector<uint64_t> &pins={},
                                      uint64_t transient=0)
{
    std::vector<uint8_t> record(NativeAdrenoAbiMaxSubmitJobBytes);
    record.resize(NativeAdrenoEncodeSubmitJob(commands,pins.data(),uint32_t(pins.size()),transient,record.data(),record.size()));
    return record;
}
static IOReturn jobCall(NativeAdrenoUserClient &client,NativeAdrenoSubmit &submit,const std::vector<uint8_t> &record,
                        void *output,size_t output_size)
{
    return pinCall(client,submit,record.data(),record.size(),output,output_size);
}
static void putWord(std::vector<uint8_t> &record,size_t offset,uint32_t value) {memcpy(record.data()+offset,&value,sizeof(value));}

static uint64_t surfaceGen(NativeAdrenoUserClient &client,uint64_t handle)
{
    const NativeAdrenoAbiSurfaceGenQuery query{handle};
    NativeAdrenoAbiSurfaceGenReply reply{UINT64_MAX};
    CHECK(!abiCall(client,20,&query,sizeof(query),&reply,sizeof(reply)));
    return reply.gen;
}

static void retireManifest(Path &p,uint64_t fence)
{
    const NativeAdrenoAbiWaitFence wait{fence,0};
    CHECK(abiCall(p.client,6,&wait,sizeof(wait))==kIOReturnTimeout);
    complete(uint32_t(fence));
    CHECK(!abiCall(p.client,6,&wait,sizeof(wait)) && !p.execbuf.outstanding());
    CHECK(p.execbuf.stats().references_held==p.execbuf.stats().references_retired);
}

/* ABI 6: the record's exact size against its counts, the pin bounds (zero, the connection's limit, one past it), a table past its
 * inline storage and a grown one, and the old fixed v5 record and open refused. */
static void submitJobBounds(Path &p,uint64_t ib)
{
    NativeAdrenoSubmitCommands commands{};
    commands.buffer_count=1;commands.buffers[0]={ib,Base,4};
    NativeAdrenoAbiSubmitReply reply{};
    /* A one-IB record whose header claims pin_count pins of handle, past any bound the encoder keeps. */
    auto rawRecord=[&](uint32_t pin_count,uint64_t handle) {
        std::vector<uint8_t> record(NativeAdrenoAbiSubmitJobBytes(1,0,pin_count));
        const NativeAdrenoAbiSubmitJob head{1,0,pin_count,0,0,0,0,0};
        memcpy(record.data(),&head,sizeof(head));
        memcpy(record.data()+sizeof(head),&commands.buffers[0],sizeof(commands.buffers[0]));
        for(uint32_t i=0;i<pin_count;++i)memcpy(record.data()+NativeAdrenoAbiSubmitJobBytes(1,0,i),&handle,sizeof(handle));
        return record;
    };
    auto refused=[&](const std::vector<uint8_t> &record) {
        uint64_t bits=0xfedcba9876543210;
        const uint32_t newest=p.execbuf.lastSubmitted();
        CHECK(!record.empty() && pinCall(p.client,p.execbuf,record.data(),record.size(),&bits,sizeof(bits))==kIOReturnBadArgument);
        CHECK(bits==0xfedcba9876543210 && p.execbuf.lastSubmitted()==newest && !p.execbuf.outstanding());
    };
    const auto zero=jobRecord(commands);
    CHECK(zero.size()==NativeAdrenoAbiSubmitJobBytes(1,0,0) && zero.size()==72);
    /* Header count against the bytes passed: one short, one over, a header alone, a count the bytes do not carry. */
    refused({zero.begin(),zero.end()-1});
    auto longer=zero;longer.push_back(0);refused(longer);
    refused({zero.begin(),zero.begin()+sizeof(NativeAdrenoAbiSubmitJob)});
    refused({zero.begin(),zero.begin()+sizeof(NativeAdrenoAbiSubmitJob)-1});
    auto claims=zero;putWord(claims,offsetof(NativeAdrenoAbiSubmitJob,pin_count),1);refused(claims);
    putWord(claims,offsetof(NativeAdrenoAbiSubmitJob,pin_count),0);putWord(claims,offsetof(NativeAdrenoAbiSubmitJob,access_count),1);
    refused(claims);
    /* Counts whose products would wrap 32 bits, and counts above the ABI's bounds with a size that matches them. */
    auto wraps=zero;putWord(wraps,offsetof(NativeAdrenoAbiSubmitJob,pin_count),UINT32_MAX);refused(wraps);
    putWord(wraps,offsetof(NativeAdrenoAbiSubmitJob,pin_count),0);putWord(wraps,offsetof(NativeAdrenoAbiSubmitJob,buffer_count),UINT32_MAX);
    refused(wraps);
    putWord(wraps,offsetof(NativeAdrenoAbiSubmitJob,buffer_count),0);refused(wraps);
    commands.access_count=NativeAdrenoAbiMaxAccesses+1;CHECK(jobRecord(commands).empty());
    std::vector<uint8_t> accesses(NativeAdrenoAbiSubmitJobBytes(1,NativeAdrenoAbiMaxAccesses+1,0));
    memcpy(accesses.data(),zero.data(),zero.size());
    putWord(accesses,offsetof(NativeAdrenoAbiSubmitJob,access_count),NativeAdrenoAbiMaxAccesses+1);refused(accesses);
    commands.access_count=0;
    /* Zero pins: the IB alone. */
    CHECK(!jobCall(p.client,p.execbuf,zero,&reply,sizeof(reply)) && reply.fence);
    retireManifest(p,reply.fence);
    /* The connection's pin limit (Query) exactly, by repeats of one BO, and one past it. */
    const size_t limit=p.client.capacity();
    CHECK(limit && limit<=NativeAdrenoAbiMaxPins);
    const std::vector<uint64_t> full(limit,ib);
    const auto at_limit=jobRecord(commands,full);
    CHECK(at_limit.size()==NativeAdrenoAbiSubmitJobBytes(1,0,uint32_t(limit)) && at_limit.size()>NativeAdrenoAbiInbandSubmitJobBytes);
    CHECK(!jobCall(p.client,p.execbuf,at_limit,&reply,sizeof(reply)) && reply.fence);
    CHECK(p.execbuf.stats().references_held-p.execbuf.stats().references_retired==1);   /* one BO, held once */
    retireManifest(p,reply.fence);
    refused(rawRecord(uint32_t(limit+1),ib));
    /* ABI's own bound with a matching size, whatever the connection allows. */
    refused(rawRecord(NativeAdrenoAbiMaxPins+1,ib));
    /* Growth: past the table's 16 inline handles, then past what it grew to, then back to a small table (the arena holds a few BOs, so
     * the tables repeat them); every distinct BO is held once. */
    std::vector<uint64_t> handles;
    for(unsigned i=1;i<=3;++i)handles.push_back(allocMapped(p.client,4096,Base+uint64_t(i)*0x1000));
    for(const size_t count:{size_t(20),size_t(400),size_t(2)}) {
        std::vector<uint64_t> pins;
        for(size_t i=0;i<count;++i)pins.push_back(handles[i%handles.size()]);
        const auto before=p.execbuf.stats().references_held;
        CHECK(!jobCall(p.client,p.execbuf,jobRecord(commands,pins),&reply,sizeof(reply)) && reply.fence);
        CHECK(p.execbuf.stats().references_held-before==std::min(count,handles.size())+1);
        retireManifest(p,reply.fence);
    }
    for(const uint64_t handle:handles) {const NativeAdrenoAbiBoFree drop{handle};CHECK(!p.client.freeBo(&drop));}
    /* A v5 client fails closed: its open type's version is refused, and its fixed 4088-byte record (manifest then a pin pointer) does
     * not match the counts its first words give (buffer_count 1, pin_count read as access_count 0). */
    NativeAdrenoUserClient old;
    CHECK(old.open(5,&p.vm,&p.execbuf,32,36)!=kIOReturnSuccess);
    std::vector<uint8_t> v5(4088);
    putWord(v5,0,1);
    const NativeAdrenoAbiSubmitBuffer v5ib{ib,Base,4};
    memcpy(v5.data()+32,&v5ib,sizeof(v5ib));
    refused(v5);
    CHECK(NativeAdrenoPluginOpenType==((6u<<16)|0x4147));
}

/* The transient charge rides the same record as the pins: the distinct bytes the job holds bound it (repeats and IBs counted once, an
 * unpinned BO not at all), and the ring-wide charge lasts from the commit until the job retires, released in fence order. */
static void transientJobCharge(Path &p,uint64_t ib,uint64_t imported,NativeAdrenoUserClient &peer,uint64_t peer_ib,uint64_t peer_base)
{
    const uint32_t pressure=NativeAdrenoPressureNormal;
    p.execbuf.configureTransientOverlap(16*4096,&pressure);
    const uint64_t spare=allocMapped(p.client,4096,Base+0x2000);
    NativeAdrenoSubmitCommands commands{};
    commands.buffer_count=2;
    commands.buffers[0]=commands.buffers[1]={ib,Base,4};
    auto info=[&] {
        NativeAdrenoAbiTransientInfo reply{};
        CHECK(!abiCall(p.client,NativeAdrenoMethodGetTransientInfo,nullptr,0,&reply,sizeof(reply)) && reply.overlap_bytes==16*4096);
        return reply.inflight_bytes;
    };
    auto charge=[&](const std::vector<uint64_t> &pins,uint64_t claimed) {
        NativeAdrenoAbiSubmitReply reply{};
        CHECK(!jobCall(p.client,p.execbuf,jobRecord(commands,pins,claimed),&reply,sizeof(reply)) && reply.fence);
        return reply.fence;
    };
    auto refuse=[&](const std::vector<uint64_t> &pins,uint64_t claimed) {
        NativeAdrenoAbiSubmitReply reply{};
        CHECK(jobCall(p.client,p.execbuf,jobRecord(commands,pins,claimed),&reply,sizeof(reply))==kIOReturnBadArgument && !reply.fence);
#ifdef ADRENO830_MACOS
        const NativeAdrenoSubmitRefusal r=p.client.lastSubmitRefusal();
        CHECK(r.why==NativeAdrenoSubmitWhyTransient && r.a==claimed);
#endif
        CHECK(!info());
    };
    /* The IB twice is 4096 distinct bytes; the imported BO pinned three times adds its 8192 once. */
    refuse({},4097);
    uint64_t fence=charge({},4096);
    CHECK(info()==4096);
    retireManifest(p,fence);
    CHECK(!info());
    refuse({imported,imported,imported},4096+8192+1);
    /* Pins and the charge in one submit; a second connection's job (this one has a single job slot) adds its own; retirement releases
     * each in fence order. */
    const uint64_t first=charge({imported,imported,imported},4096+8192);
    NativeAdrenoSubmitCommands other{};
    other.buffer_count=1;other.buffers[0]={peer_ib,peer_base,4};
    NativeAdrenoAbiSubmitReply peer_reply{};
    CHECK(!jobCall(peer,p.execbuf,jobRecord(other,{peer_ib},4096),&peer_reply,sizeof(peer_reply)) && peer_reply.fence==first+1);
    const uint64_t second=peer_reply.fence;
    CHECK(info()==4096+8192+4096);
    const NativeAdrenoAbiWaitFence wait_first{first,0};
    CHECK(abiCall(p.client,6,&wait_first,sizeof(wait_first))==kIOReturnTimeout && info()==4096+8192+4096);
    complete(uint32_t(first));
    CHECK(!abiCall(p.client,6,&wait_first,sizeof(wait_first)) && info()==4096 && p.execbuf.outstanding()==1);
    const NativeAdrenoAbiWaitFence wait_second{second,0};
    CHECK(peer.dispatch(6,&wait_second,sizeof(wait_second),nullptr,0,&ringclock)==kIOReturnTimeout && info()==4096);
    complete(uint32_t(second));
    CHECK(!peer.dispatch(6,&wait_second,sizeof(wait_second),nullptr,0,&ringclock) && !info() && !p.execbuf.outstanding());
    /* An unpinned BO's bytes are not the job's: a charge naming the spare BO's size without pinning it is refused; pinned, it is not. */
    refuse({},4096+4096);
    retireManifest(p,charge({spare},4096+4096));
    const NativeAdrenoAbiBoFree drop{spare};
    CHECK(!p.client.freeBo(&drop));
    p.execbuf.configureTransientOverlap(0,nullptr);
}

static int abiExtensionsTests()
{
    static_assert(NativeAdrenoMethodSetPriority==17 && NativeAdrenoMethodNote==18 &&
                  NativeAdrenoMethodSubmitJob==23 && NativeAdrenoMethodGetTransientInfo==22 && NativeAdrenoMethodGetSurfaceGen==20);
    Path p;
    CHECK(!exposed(p));
    CHECK(!p.client.setScope(NativeAdrenoAbiMaxQueues,Base,ArenaBytes/2));

    const NativeAdrenoAbiDeviceInfo device{0x43050a01,2u<<20,0x100000,0x200000,Base,ArenaBytes,15,3,1,6,1,0};
    CHECK(!p.client.attachDeviceInfo(&device));
    NativeAdrenoAbiDeviceInfo expected_device=device,device_reply{};
    expected_device.va_size=ArenaBytes/2;
    const uint32_t flags=NativeAdrenoParamsHostImport|NativeAdrenoParamsSubmitManifestSeed|NativeAdrenoParamsBufferBegins|
        NativeAdrenoParamsBufferLeave|(uint32_t(p.client.capacity())<<NativeAdrenoParamsPinLimitShift);
    const NativeAdrenoAbiParams expected_params{NativeAdrenoAbiVersion,32,36,flags,p.client.maxObjectBytes()};
    NativeAdrenoAbiParams params{};
    CHECK(!abiCall(p.client,1,nullptr,0,&params,sizeof(params)) && !memcmp(&params,&expected_params,sizeof(params)));
    CHECK(!abiCall(p.client,15,nullptr,0,&device_reply,sizeof(device_reply)) &&
          !memcmp(&device_reply,&expected_device,sizeof(device_reply)));

    NativeAdrenoAbiPriority prio{5,3};
    NativeAdrenoAbiNote note{1,1,{0xabcd}};
    NativeAdrenoSubmitCommands manifest{};
    const NativeAdrenoAbiSurfaceGenQuery query{1};
    uint64_t reply_bits=0xfedcba9876543210;
    /* The retired submits (5: plain, 19: fixed manifest) are gone, whatever their payload. */
    const std::vector<uint8_t> old_payload(4088);
    for(const uint32_t method : {5u,19u})
        CHECK(abiCall(p.client,method,old_payload.data(),old_payload.size(),&reply_bits,sizeof(reply_bits))==kIOReturnUnsupported);
    CHECK(reply_bits==0xfedcba9876543210 && !native_adreno_pass_log && !native_adreno_pipe_log);
    p.execbuf.enableSurfaceGeneration();
    CHECK(p.client.priority().foreground==1 && p.client.priority().background==3);
    CHECK(!abiCall(p.client,17,&prio,sizeof(prio)));
    CHECK(p.client.priority().foreground==5 && p.client.priority().background==3);
    prio={3,0};CHECK(abiCall(p.client,17,&prio,sizeof(prio))==kIOReturnBadArgument);
    prio={0,6};CHECK(abiCall(p.client,17,&prio,sizeof(prio))==kIOReturnBadArgument);
    CHECK(abiCall(p.client,17,&prio,sizeof(prio)-1)==kIOReturnBadArgument);
    CHECK(p.client.priority().foreground==5 && p.client.priority().background==3);
    CHECK(!abiCall(p.client,18,&note,sizeof(note)));
    CHECK(native_adreno_pass_count==1 && native_adreno_pass_log[0]==1 && native_adreno_pass_log[1]==100 &&
          native_adreno_pass_log[2]==0xabcd && native_adreno_pass_log[3]==0);
    note={2,30,{}};note.words[29]=9;
    CHECK(!abiCall(p.client,18,&note,sizeof(note)));
    CHECK(native_adreno_pipe_count==1 && native_adreno_pipe_log[31]==9);
    note.count=31;CHECK(abiCall(p.client,18,&note,sizeof(note))==kIOReturnBadArgument);
    note={3,0,{}};CHECK(abiCall(p.client,18,&note,sizeof(note))==kIOReturnBadArgument);
    CHECK(abiCall(p.client,18,&note,sizeof(note)-1)==kIOReturnBadArgument);
    note={1,0,{}};
    for(unsigned i=0;i<512;++i)CHECK(!abiCall(p.client,18,&note,sizeof(note)));
    CHECK(native_adreno_pass_count==513 && native_adreno_pass_log[0]==0 && native_adreno_pass_log[2]==0);

    const uint64_t ib=allocMapped(p.client,4096,Base);
    CHECK(surfaceGen(p.client,ib)==0);
    const NativeAdrenoAbiBoImport import{0x10000000,8192,0};
    NativeAdrenoAbiBoAllocReply imported{};
    CHECK(!p.client.importBo(&import,reinterpret_cast<void *>(0x77),&imported));
    CHECK(surfaceGen(p.client,imported.handle)==0);
    NativeAdrenoAbiBoMap map{imported.handle,Base+0x4000,3,0,2,0};
    NativeAdrenoAbiBoMapReply mapped{};
    CHECK(!p.client.mapBo(&map,&mapped));
    uint64_t gen=surfaceGen(p.client,imported.handle);
    CHECK(gen && (gen&UINT32_MAX)==0 && surfaceGen(p.client,0)==0);
    CHECK(abiCall(p.client,20,&query,7,&reply_bits,sizeof(reply_bits))==kIOReturnBadArgument);

    /* The record's size follows its counts at 1 and 128 IBs. A 300-IB workload uses 128+128+44, keeping the fence chain. */
    uint64_t last=0;
    std::vector<uint8_t> request;
    auto submit=[&](uint32_t count,uint32_t start) {
        manifest.buffer_count=count;
        manifest.wait_fence=last;
        ++manifest.manifest_seq;
        for(uint32_t i=0;i<count;++i)manifest.buffers[i]={ib,Base+4*(start+i),4};
        request=jobRecord(manifest);
        CHECK(request.size()==NativeAdrenoAbiSubmitJobBytes(count,manifest.access_count,0));
        NativeAdrenoAbiSubmitReply reply{};
        /* IOKit tunnel payload need not have native C++ alignment. */
        std::vector<uint8_t> wire(request.size()+1);
        memcpy(wire.data()+1,request.data(),request.size());
        CHECK(!pinCall(p.client,p.execbuf,wire.data()+1,request.size(),&reply,sizeof(reply)));
        CHECK(reply.fence==NativeAdrenoNextFence(uint32_t(last)) || !last);
        CHECK(surfaceGen(p.client,imported.handle)==0);
        retireManifest(p,reply.fence);
        const uint64_t next=surfaceGen(p.client,imported.handle);
        CHECK(next>gen);
        gen=next;last=reply.fence;
    };
    manifest.manifest_flags=NativeAdrenoManifestFlagHasManifest|NativeAdrenoManifestFlagComplete;
    manifest.access_count=40;
    for(auto &access:manifest.accesses)access={imported.handle,0,1|NativeAdrenoAccessFlagWrite,UINT64_C(0x8000000000000012)};
    submit(1,0);
    submit(128,0);
    manifest.access_count=NativeAdrenoAbiMaxAccesses;
    const NativeAdrenoAbiSubmitAccess access{imported.handle,1,1|NativeAdrenoAccessFlagRead,0};
    for(auto &entry:manifest.accesses)entry=access;
    submit(128,0);submit(128,128);submit(44,256);
    CHECK(request.size()==NativeAdrenoAbiSubmitJobBytes(44,NativeAdrenoAbiMaxAccesses,0));
    CHECK(p.execbuf.stats().submissions==5 && p.execbuf.stats().completed==5);

    const uint32_t newest=p.execbuf.lastSubmitted();
    auto reject=[&](const std::vector<uint8_t> &record,size_t bytes,size_t reply_size,IOReturn status=kIOReturnBadArgument) {
        CHECK(pinCall(p.client,p.execbuf,record.data(),bytes,&reply_bits,reply_size)==status);
        CHECK(p.execbuf.lastSubmitted()==newest && reply_bits==0xfedcba9876543210 && !p.execbuf.outstanding());
    };
    auto rejectJob=[&](IOReturn status=kIOReturnBadArgument) {
        const auto record=jobRecord(manifest);
        CHECK(!record.empty());
        reject(record,record.size(),sizeof(reply_bits),status);
    };
    manifest.buffer_count=1;manifest.access_count=1;
    request=jobRecord(manifest);
    request.push_back(0);
    reject(request,request.size()-2,sizeof(reply_bits));
    reject(request,request.size(),sizeof(reply_bits));
    reject(request,request.size()-1,sizeof(reply_bits)-1);
    manifest.buffer_count=300;CHECK(jobRecord(manifest).empty());
    manifest.buffer_count=1;
    manifest.buffers[0].iova=Base+ArenaBytes/2;rejectJob();
    manifest.buffers[0].iova=Base;
    manifest.accesses[0]={imported.handle,2,1|NativeAdrenoAccessFlagWrite,0};rejectJob();
    manifest.accesses[0]=access;
    uint32_t cancelled=1;
    p.client.setAllocationCancel(&cancelled);
    rejectJob(kIOReturnAborted);
    p.client.setAllocationCancel(nullptr);
    CHECK(surfaceGen(p.client,imported.handle)==gen);

    /* The CP's zero fence is skipped, including for a dependency crossing the wrap. */
    p.execbuf.line().seed(UINT32_MAX-1);
    last=UINT32_MAX-1;
    submit(1,0);CHECK(last==UINT32_MAX);
    submit(1,0);CHECK(last==1);

    /* A job with an empty manifest hangs first. The innocent manifest job retains its IB and original fence through recovery. */
    NativeAdrenoUserClient culprit;
    CHECK(!culprit.open(NativeAdrenoAbiVersion,&p.vm,&p.execbuf,32,36));
    CHECK(!culprit.setScope(2*NativeAdrenoAbiMaxQueues,Base+ArenaBytes/2,ArenaBytes/2));
    const auto culprit_ib=allocMapped(culprit,4096,Base+ArenaBytes/2);
    NativeAdrenoSubmitCommands plain{};
    plain.buffer_count=1;plain.buffers[0]={culprit_ib,Base+ArenaBytes/2,4};
    NativeAdrenoAbiSubmitReply hung{},innocent{};
    request=jobRecord(manifest);
    CHECK(!jobCall(culprit,p.execbuf,jobRecord(plain),&hung,sizeof(hung)));
    CHECK(!jobCall(p.client,p.execbuf,request,&innocent,sizeof(innocent)));
    CHECK(innocent.fence==hung.fence+1);
    CHECK(jobCall(p.client,p.execbuf,request,&reply_bits,sizeof(reply_bits))==kIOReturnBusy);
    p.gpu.hang_at=uint32_t((Base+ArenaBytes/2)>>8);
    p.gpu.run();
    CHECK(p.execbuf.standing()==hung.fence);
    CHECK(!p.execbuf.halt());
    CHECK(surfaceGen(p.client,imported.handle)==0);
    NativeAdrenoSubmitRewind left{};
    CHECK(!p.execbuf.rewind(true,&left) && left.culprit_range==2 && left.culprit_fence==hung.fence && left.skipped==1 && left.others==1);
    p.gpu.hang_at=0;
    p.gpu.recover();
    p.execbuf.resume();
    CHECK(surfaceGen(p.client,imported.handle)==0);
    retireManifest(p,innocent.fence);
    CHECK(surfaceGen(p.client,imported.handle)>gen);

    transientJobCharge(p,ib,imported.handle,culprit,culprit_ib,Base+ArenaBytes/2);
    submitJobBounds(p,ib);

    const uint64_t retired_gen=surfaceGen(p.client,imported.handle);
    const NativeAdrenoAbiBoFree free_import{imported.handle};
    CHECK(!p.client.freeBo(&free_import) && surfaceGen(p.client,imported.handle)==0);
    CHECK(!p.client.importBo(&import,reinterpret_cast<void *>(0x77),&imported));
    map.handle=imported.handle;
    CHECK(!p.client.mapBo(&map,&mapped) && surfaceGen(p.client,imported.handle)>retired_gen);
    CHECK(!culprit.releaseAll(&ringclock,0) && !p.client.releaseAll(&ringclock,0));
    CHECK(p.client.open(3,&p.vm,&p.execbuf,32,36)!=kIOReturnSuccess);
    CHECK(!p.client.open(NativeAdrenoAbiVersion,&p.vm,&p.execbuf,32,36));
    CHECK(!p.client.query(&params) && params.abi_version==NativeAdrenoAbiVersion && params.flags==expected_params.flags);
    CHECK(!p.client.close());
    CHECK(!p.vm.objectCount() && !p.tables.retireAfterQuiescence() && !p.tables.release() && fixture.live.empty());

    std::puts("PASS: ABI v6 open, wire bytes, bounded Note log, SubmitJob record bounds (size vs counts, wrap, zero/limit/limit+1 pins, growth, v5 refused) and transient charges with pins, 1/128/300 IBs retired, malformed and cancelled requests, fence wrap, innocent replay, mapped-import generations");
    return 0;
}
#endif
