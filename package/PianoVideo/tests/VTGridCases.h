// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Runs through the same decoder selector and native peer as vt_cancel_host.
#pragma once
namespace gridtest {
static void negotiation() {
  native.reset();
  Harness h(false);
  const hevcfixture::Fixture tile(8,true,320,240);
  assert(!h.createDecoder(cc("hvc1")) && replyStatus(h)==0);
  h.messages.clear();
  assert(!h.startAvc(320,240,tile.hvcc.data(),unsigned(tile.hvcc.size()),true,cc("dsts")));
  const int result=replyStatus(h);
  std::fprintf(stderr,"dsts status %d messages %zu native prepares %u\n",result,h.messages.size(),native.prepares.load());
  assert(!result && h.messages.size()==2 && native.prepares==1);
  const auto &wire=h.messages.front();
  Header hdr;
  assert(header(wire.data(),unsigned(wire.size()),hdr) && hdr.type==cc("TDsr") && !hdr.flags && !hdr.request);
  assert(!std::memcmp(hdr.uuid,h.session()->uuid,16));
  Param canvas,limits;
  assert(param(wire.data(),unsigned(wire.size()),cc(",cba"),canvas));
  assert(param(wire.data(),unsigned(wire.size()),cc(",tdr"),limits));
  std::printf("TDsr bytes %zu canvas %u requirements %u\n",wire.size(),canvas.size,limits.size);
  h.requestType(cc("dinv"),3);
  h.workerThread.join();
  assert(!replyStatus(h) && native.closes==1);
  native.reset();
}
}

#include "VTEncodeSurfaceFixture.h"
namespace gridtest {
using Bytes=std::vector<uint8_t>;
using Pixels=e2host::EncoderSurfaceFixture;
constexpr uint32_t ID=79;
static unsigned accepted,terminals,refused;
struct Pool : IOService {
  struct Target {
    Pixels pixels;
    Pixels::Record record;
    std::atomic<unsigned> held{0},locks{0},lookups{0},invalidates{0},releases{0};
    bool deny=false,change=false,failLock=false;
    unsigned pauseAt=0;
    WorkerSleepGate gate;
    explicit Target(unsigned depth=8):
      pixels(333,251,depth==8?cc("420v"):cc("x420"),64,depth==10,true),
      record(pixels.record(ID)){
      std::fill(pixels.bytes.begin(),pixels.bytes.end(),0x5c);
    }
    void drained() const {
      assert(!held&&!locks&&lookups==invalidates&&lookups==releases);
    }
    ~Target(){drained();}
  };
  struct Connection : IOUserClient {
    Target &t;
    bool handle=false,buffer=false,locked=false;
    explicit Connection(Target &target):t(target){}
    IOReturn callExternalMethod(uint32_t op,IOExternalMethodArguments *a) override {
      if(op==2||op==3){
        const auto &args=*static_cast<const pianovideo::vtsurface::WriteRequest *>(a->structureInput);
        assert(args.id==ID&&!args.options&&handle&&buffer);
        if(op==2){
          assert(!locked);
          if(t.failLock)return kIOReturnNoMemory;
          locked=true;++t.locks;
        }else{
          assert(locked&&a->structureOutputSize==4);
          locked=false;--t.locks;
        }
      }else{
        assert(a->scalarInputCount==1);
        if(op==4){
          if(t.deny||*a->scalarInput!=ID)return kIOReturnBadArgument;
          assert(!handle&&!buffer);
          handle=buffer=true;++t.held;++t.lookups;
        }else{
          assert(!locked&&*a->scalarInput==ID);
          if(op==56){assert(handle);handle=false;++t.invalidates;}
          else {assert(op==1&&buffer&&!handle);buffer=false;--t.held;++t.releases;}
        }
      }
      if(op==t.pauseAt)t.gate.pause();
      if(op==4||op==2){
        auto record=t.record;
        if(op==2&&t.change)Pixels::put(record,0x138,t.pixels.planes[1].offset+2);
        assert(a->structureOutputSize==record.size());
        memcpy(a->structureOutput,record.data(),record.size());
      }
      return 0;
    }
    IOReturn clientClose() override {assert(!buffer&&!handle&&!locked);return 0;}
  };
  IOReturn newUserClient(task_t task,task_t owner,unsigned,void *,IOUserClient **out) override {
    assert(task&&owner==task);
    *out=new Connection(*static_cast<Target *>(task));return 0;
  }
  Pool(){
    assert(!IOService::matchingService);
    IOService::matchingService=this;IOMemoryDescriptor::allowInOut=true;
  }
  ~Pool(){
    IOService::matchingService=nullptr;IOMemoryDescriptor::allowInOut=false;
    native.reset();nativeSessionLimit=1;
  }
};

struct Crop {
  unsigned x=4,y=6,w=308,h=230,dx=0,dy=0;
};
static std::array<uint8_t,16> canvasUuid(uint64_t token){
  std::array<uint8_t,16> v{0xe9,0x71,0x26,0x84};
  put64(v.data()+8,token);
  return v;
}
static Bytes request(const uint8_t *uuid,uint64_t token,const hevcfixture::Fixture &tile,Crop c,
                     int flags=1,bool extra=false){
  Bytes au;
  hevcfixture::append(au,tile.slice());
  const unsigned tag=tile.depth==10?cc("hev1"):cc("hvc1");
  auto fdsc=vtfixture::sampleFormatBody(tile.hvcc,false,false,tag,320,240,true);
  auto frame=vtfixture::frameRequest(au,1,1,0,72,extra?&fdsc:nullptr,extra?3:0);
  Param sb;
  assert(param(frame.data(),unsigned(frame.size()),cc(",sbf"),sb));
  uint8_t b[1024];
  Writer w(b,sizeof b);
  w.header(cc("dtil"),FlagRequest,uuid,token+400);
  w.s64(cc(",til"),int64_t(token));
  w.uuid(cc(",uui"),canvasUuid(token).data());
  if(flags>=0)w.u32(cc(",dfl"),unsigned(flags));
  if(extra){w.u32(cc(",usr"),257);w.s32(cc(",fop"),0);}
  w.sample(cc(",sbf"),sb.value,sb.size);
  assert(w.ok());
  Bytes result(b,b+w.size());
  auto add=[&](uint32_t key,uint32_t type,unsigned a,unsigned b){
    uint8_t data[16];
    put32(data,key);put32(data+4,type);put32(data+8,a);put32(data+12,b);
    vtfixture::appendAtom(result,cc("para"),data,sizeof data);
  };
  add(cc(",opb"),cc("=32p"),c.dx,c.dy);
  add(cc(",tcd"),cc("=32s"),c.w,c.h);
  add(cc(",tco"),cc("=32p"),c.x,c.y);
  return result;
}

struct Peer {
  Pool::Target target;
  Harness h{false};
  hevcfixture::Fixture tile;
  std::map<uint64_t,unsigned> counts;
  std::vector<uint64_t> pages;
  explicit Peer(unsigned depth=8):target(depth),tile(depth,true,320,240){
    h.client->task=&target;
    start();
  }
  void start(){
    const auto codec=tile.depth==10?cc("hev1"):cc("hvc1");
    assert(!h.createDecoder(codec)&&replyStatus(h)==0);
    h.messages.clear();
    assert(!h.startAvc(320,240,tile.hvcc.data(),unsigned(tile.hvcc.size()),true,cc("dsts"),nullptr,codec));
    assert(!replyStatus(h)&&h.messages.size()==2);
    h.messages.clear();
  }
  int submit(uint64_t token,Crop c={},int flags=1,bool extra=false,uint32_t id=ID,uint32_t secondID=0){
    auto wire=request(h.session()->uuid,token,tile,c,flags,extra);
    std::lock_guard<std::mutex> lock(h.selector);
    stubAdmissionHash=true;
    const uint32_t ids[]={id,secondID};
    int rc=droidvm_vthost_message(h.client,wire.data(),unsigned(wire.size()),ids,secondID?2:id?1:0);
    stubAdmissionHash=false;
    if(!rc){assert(counts.emplace(token,0).second);++accepted;}
    else ++refused;
    return rc;
  }
  Header receive(uint32_t type,int error=0,uint64_t token=0,int info=-1){
    Bytes b;
    {
      std::unique_lock<std::mutex> lock(h.queueMutex);
      assert(h.cv.wait_for(lock,std::chrono::seconds(4),[&]{return !h.messages.empty();}));
      b=std::move(h.messages.front());h.messages.pop_front();
    }
    Header msg;
    const auto n=uint32_t(b.size());
    int32_t actual=1;
    assert(header(b.data(),n,msg)&&paramS32(b.data(),n,cc(",err"),actual));
    if(msg.type!=type||actual!=error)
      std::fprintf(stderr,"wanted %08x/%d received %08x/%d\n",type,error,msg.type,actual);
    assert(msg.type==type&&actual==error);
    if(type==cc("TDem")){
      int64_t echo=0;
      Param canvas;
      assert(msg.flags==FlagHostRequest&&msg.request&&paramS64(b.data(),n,cc(",til"),echo));
      assert(uint64_t(echo)==token&&++counts.at(token)==1);
      assert(param(b.data(),n,cc(",uui"),canvas)&&canvas.type==cc("=uui")&&canvas.size==16);
      assert(!memcmp(canvas.value,canvasUuid(token).data(),16));
      assert(paramS32(b.data(),n,cc(",inf"),actual)&&actual==info);
      ++terminals;
    }else{
      assert(msg.flags==FlagReply);
      if(type==cc("dtil"))assert(msg.request==token+400);
    }
    return msg;
  }
  void terminal(uint64_t token,int error=0,int info=1){
    Header m=receive(cc("TDem"),error,token,info);
    assert(!h.acknowledge(m));
  }
  void drained(){
    for(auto &item:counts)assert(item.second==1);
    assert(h.messages.empty()&&!native.loans);
    if(h.client)assert(!h.session()->frames.pending&&!h.session()->maps);
    target.drained();
    assert(IOMemoryDescriptor::prepares==IOMemoryDescriptor::completes);
  }
  void stop(int status=0){
    h.requestType(cc("dinv"),5);receive(cc("dinv"),status);
    h.workerThread.join();drained();
  }
  // Synthetic RAW includes a nonzero PSC aperture. The checker below
  // computes expected samples directly from coordinates, without tileSpans.
  static uint8_t pattern(uint64_t token,unsigned plane,unsigned row,unsigned byte){
    return uint8_t(73*token+19*plane+11*row+5*byte);
  }
  void raw(Frame &f,bool paged=false){
    auto &l=f.layout;
    const unsigned bytes=tile.depth==10?2:1;
    l.codec=cc("hvc1");l.bitdepth=tile.depth;l.format=target.pixels.format;
    l.codedWidth=336;l.codedHeight=256;l.cropLeft=8;l.cropTop=4;
    l.stride=384*bytes;l.scanlines=256;
    const unsigned uv=l.stride*l.scanlines;
    l.yOffset=4*l.stride+8*bytes;l.uvOffset=uv+2*l.stride+8*bytes;l.bytes=uv+uv/2;
    native.raw.resize(l.bytes);
    for(unsigned p=0;p<2;++p)for(unsigned y=0;y<(256u>>p);++y)
      for(unsigned x=0;x<l.stride;++x)native.raw[(p?uv:0)+y*l.stride+x]=pattern(f.token,p,y,x);
    if(paged){
      pages.resize(l.bytes/4096);
      for(unsigned i=0;i<pages.size();++i)pages[i]=uintptr_t(native.raw.data()+4096*i);
      f.pages=pages.data();f.pageAddress=[](uint64_t page){return reinterpret_cast<const uint8_t *>(page);};
    }else f.deviceMemory=true;
  }
  void expect(Bytes &out,uint64_t token,Crop c) const {
    const auto &v=target.pixels;
    const unsigned unit=tile.depth==10?2:1;
    for(unsigned p=0;p<2;++p){
      const auto &layout=v.planes[p];
      const unsigned w=std::min(c.w,v.width-c.dx),h=std::min(c.h,v.height-c.dy);
      for(unsigned y=0;y<(p?(h+1)/2:h);++y)for(unsigned x=0;x<(p?w+(w&1):w)*unit;++x)
        out.at(layout.offset+(y+(c.dy>>p))*layout.stride+c.dx*unit+x)=
          pattern(token,p,y+((4+c.y)>>p),x+(8+c.x)*unit);
    }
  }
};

static void patterns(unsigned depth,bool arm){
  native.reset();native.submitLimit=10;native.direct=arm;native.copyImages=!arm;
  native.copyFbdBudget=0;native.hold=true;
  Peer p(depth);
  native.fillRaw=[&](Frame &f){p.raw(f,depth==10);};
  auto &target=p.target;
  Bytes expected=target.pixels.bytes;
  const Crop regions[]={{.dx=308,.dy=230},{.dy=230},{.dx=308},{}};
  const uint64_t tokens[]={42,17,88,6};
  for(unsigned i=0;i<4;++i){
    assert(!p.submit(tokens[i],regions[i],1,i%2));
    p.receive(cc("dtil"),0,tokens[i]);
    p.expect(expected,tokens[i],regions[i]);
  }
  assert(p.submit(42)!=0&&target.held==4);
  assert(p.h.submitFrame(p.h.session()->uuid,123,1)!=0);
  p.h.requestType(cc("dtfi"),31);
  assert(p.submit(123)!=0);
  native.hold=false;native.copyFbdBudget=4;
  for(auto token:tokens)p.terminal(token);
  assert(p.receive(cc("dtfi")).request==31);
  assert(target.pixels.bytes==expected);
  assert(native.releases==4&&native.arms==(arm?4u:0u)&&!native.armsDirect&&!native.plans);
  // With no decode flags the original reply follows the terminal ACK.
  Crop small{.w=5,.h=3,.dx=14,.dy=24};
  native.copyFbdBudget=1;
  assert(!p.submit(103,small,-1,true));
  p.terminal(103,0,0);p.receive(cc("dtil"),0,103);
  p.expect(expected,103,small);
  assert(target.pixels.bytes==expected);
  p.stop();
  assert(p.h.session()->directCopies==5);
}
static void badCanvases(unsigned depth){
  native.reset();native.submitLimit=4;native.copyImages=true;
  Peer p(depth);
  auto &t=p.target;
  const auto original=t.record;
  const auto clean=t.pixels.bytes;
  auto reject=[&](Crop c={},unsigned id=ID){
    assert(p.submit(1,c,1,false,id)!=0);
    assert(!native.submits&&p.h.messages.empty()&&t.pixels.bytes==clean);
    t.drained();t.record=original;
  };
  reject({},0);reject({},ID+1);
  assert(p.submit(1,{},1,false,ID,ID+1)!=0); // conflicting canvas IDs for a single UUID
  t.deny=true;reject();t.deny=false;
  for(Crop c:{Crop{.x=1},Crop{.y=1},Crop{.dx=1},Crop{.dy=1},Crop{.w=0},Crop{.h=0},
              Crop{.w=UINT32_MAX},Crop{.h=INT32_MAX},Crop{.dx=UINT32_MAX},Crop{.dy=252},
              Crop{.dx=334},Crop{.x=14},Crop{.y=12}})reject(c);
  auto corrupt=[&](unsigned offset,uint64_t value,unsigned size=8){
    Pixels::put(t.record,offset,value,size);reject();
  };
  corrupt(0,UINT64_MAX-32);corrupt(0x58,1,4);corrupt(0x18,ID+1,4);
  corrupt(0x48,depth==8?cc("x420"):cc("420v"),4);
  corrupt(0x20,clean.size()-1);corrupt(0x20,UINT64_MAX);
  corrupt(0x138,t.pixels.planes[0].offset);
  corrupt(0x120,166);corrupt(0x128,125);
  for(unsigned plane:{0x88,0x120}){
    corrupt(plane,UINT64_MAX);corrupt(plane+8,UINT64_MAX);
    corrupt(plane+0x18,UINT64_MAX-1);corrupt(plane+0x20,UINT64_MAX);
    corrupt(plane+0x20,depth==8?332:664);
    corrupt(plane+0x6c,1,1);corrupt(plane+0x30,8,2);
    if(depth==10){corrupt(plane+0x18,1);corrupt(plane+0x20,779);}
  }
  // Admission refusals leave a working decoder. A changed lock record,
  // a failed lock and a short source are errors with the original UUID.
  unsigned turn=0;
  native.fillRaw=[&](Frame &f){
    p.raw(f);if(++turn==3)f.layout.uvOffset+=2;
  };
  for(unsigned i=1;i<=4;++i){
    t.change=i==1;t.failLock=i==2;
    assert(!p.submit(i));p.receive(cc("dtil"),0,i);
    if(i<4){p.terminal(i,kDecodeError,3);assert(t.pixels.bytes==clean);}
    else p.terminal(i);
  }
  assert(t.pixels.bytes!=clean);p.stop();
}
static void waitSubmitted(unsigned count){
  for(unsigned i=0;i<3000&&native.accepted<count;++i)IOSleep(1);
  assert(native.accepted==count);
}
static void reversedReturns(){
  native.reset();native.copyImages=true;native.submitLimit=2;native.copyFbdBudget=0;
  Peer p;
  native.fillRaw=[&](Frame &f){p.raw(f);};
  Bytes expected=p.target.pixels.bytes;
  const Crop last{.dx=308,.dy=230};
  assert(!p.submit(1,{},1,false,ID,ID)&&!p.submit(2,last)); // repeated same ID is unambiguous
  p.receive(cc("dtil"),0,1);p.receive(cc("dtil"),0,2);
  waitSubmitted(2);
  // Both submissions have pushed their token. Poll cannot read until
  // copyFbdBudget is nonzero. Simulate HFI returning the second tile first.
  std::swap(native.copyTokens.front(),native.copyTokens.back());
  native.copyFbdBudget=2;
  p.terminal(2);p.terminal(1);
  p.expect(expected,2,last);p.expect(expected,1,{});
  assert(p.target.pixels.bytes==expected);
  p.stop();
}
static void lookupRace(){
  native.reset();
  Peer p;
  p.target.pauseAt=4;
  int rc=0;
  std::thread selector([&]{rc=p.submit(1);});
  p.target.gate.wait();
  native.failPoll=1;
  p.h.workerThread.join();
  assert(p.target.held==1);
  p.target.gate.resume();selector.join();
  assert(rc&&!native.submits&&p.counts.empty());
  p.drained();
}
static void transportErrors(){
  native.reset();
  {
    Harness h(false);
    const hevcfixture::Fixture tile(8,true,320,240);
    assert(!h.createDecoder(cc("hvc1"))&&!replyStatus(h));h.messages.clear();
    h.dropMessageType=cc("TDsr");
    assert(!h.startAvc(320,240,tile.hvcc.data(),unsigned(tile.hvcc.size()),true,cc("dsts")));
    h.workerThread.join();
    assert(h.messages.size()==1&&replyStatus(h)==kDecodeError&&native.closes==1&&!native.submits);
  }
  native.reset();
  {
    Peer p;
    p.h.dropMessageType=cc("dtil");
    assert(p.submit(8)==kDecodeError);
    p.h.workerThread.join();
    assert(!native.submits&&p.counts.empty());p.drained();
  }
  for(bool timeout:{true,false}){
    native.reset();native.submitLimit=1;native.copyImages=true;
    testClockMs=10000;
    Peer p;
    native.fillRaw=[&](Frame &f){p.raw(f);};
    p.h.failNextTile=!timeout;
    assert(!p.submit(5));p.receive(cc("dtil"),0,5);
    if(timeout){
      auto old=p.receive(cc("TDem"),0,5,1);
      testClockMs=12001;
      p.h.workerThread.join();
      assert(p.h.acknowledge(old)!=0);
    }else{
      p.terminal(5,kDecodeError,3);
      p.h.workerThread.join();
    }
    assert(p.h.session()->firstError&&native.releases==1);
    p.drained();testClockMs=0;
  }
}
static void ordinarySibling(){
  native.reset();nativeSessionLimit=2;native.routeTokens=true;
  native.submitLimit=2;native.copyImages=true;native.copyFbdBudget=0;
  Peer p;
  Harness h(false);
  assert(!h.createDecoder(cc("avc1"))&&!replyStatus(h));
  assert(!h.startDecoder()&&!replyStatus(h));
  h.messages.clear();
  auto *s=h.session();
  auto *surface=new TestSurface;
  surface->pooled=true;
  {std::lock_guard<std::mutex> lock(lookup.mutex);lookup.proceed=true;assert(!lookup.held);}
  IOLockLock(s->lock);s->surfaces=surface;s->surfaceOpens=1;IOLockUnlock(s->lock);
  const auto token=h.token(1);
  assert(!p.submit(token)&&!h.submitFrame(s->uuid,token,1));
  waitSubmitted(2);p.receive(cc("dtil"),0,token);
  p.h.requestType(cc("dinv"),33);
  p.terminal(token,kDecodeError,3);
  p.receive(cc("dinv"));p.h.workerThread.join();p.drained();
  native.copyFbdBudget=1;
  while(!h.images)h.pump();
  assert(h.dbufs==1&&!h.pending&&h.images==1&&native.releases==1);
  h.invalidating=true;h.requestType(cc("dinv"),34);
  while(!h.dinvReplies)h.pump();
  h.workerThread.join();
  assert(!h.dinvStatus&&!s->maps&&!native.loans&&native.closes==2);
  nativeSessionLimit=1;
}
static void pending(bool fault,bool deadline){
  native.reset();native.submitLimit=8;native.copyImages=true;native.copyFbdBudget=0;
  testClockMs=10000;
  Peer p;
  const auto before=p.target.pixels.bytes;
  for(unsigned i=1;i<=6;++i){
    assert(!p.submit(i,{},i==6?0:1));
    if(i<=4)p.receive(cc("dtil"),0,i);
  }
  waitSubmitted(4);
  assert(p.target.held==6);
  p.h.requestType(cc("dtfi"),31);
  if(fault)native.failPoll=1;
  else if(deadline)testClockMs=10901;
  else p.h.requestType(cc("dinv"),32);
  p.receive(cc("dtil"),kDecodeError,5); // deferred admission
  for(unsigned i=1;i<=6;++i)p.terminal(i,kDecodeError,3);
  p.receive(cc("dtil"),kDecodeError,6); // synchronous original
  p.receive(cc("dtfi"),kDecodeError);
  if(!fault&&!deadline)p.receive(cc("dinv"));
  p.h.workerThread.join();
  assert(before==p.target.pixels.bytes&&native.closes==1);
  p.drained();
  testClockMs=0;
}
// Pause after the loan, at write lock, unlock, invalidate and last release.
// Cancellation fences the callback even when the copy already finished.
static void cancelAt(unsigned op){
  native.reset();native.copyImages=true;native.submitLimit=1;
  Peer p;
  p.target.pauseAt=op;
  native.fillRaw=[&](Frame &f){p.raw(f);if(op==0)p.target.gate.pause();};
  Bytes expected=p.target.pixels.bytes;
  assert(!p.submit(8));p.receive(cc("dtil"),0,8);
  p.target.gate.wait();
  assert(p.target.held==unsigned(op!=1));
  p.h.requestType(cc("dinv"),20);
  p.target.gate.resume();
  p.terminal(8,kDecodeError,3);
  p.receive(cc("dinv"));p.h.workerThread.join();
  if(op!=0&&op!=2)p.expect(expected,8,{});
  assert(p.target.pixels.bytes==expected);
  p.drained();
}
static void loss(bool abandoned){
  native.reset();native.direct=true;native.hold=true;native.submitLimit=1;
  Peer p;
  assert(!p.submit(9));p.receive(cc("dtil"),0,9);
  for(unsigned i=0;i<3000&&!native.armed;++i)IOSleep(1);
  assert(native.armed&&!native.armsDirect&&p.target.held==1);
  if(abandoned)p.h.closeClient();
  else p.h.requestType(cc("-dec"),20);
  p.h.workerThread.join();
  p.receive(cc("TDem"),kDecodeError,9,3);
  p.drained();
}
static void reopen(){
  native.reset();native.copyImages=true;native.submitLimit=32;
  Peer p;
  native.fillRaw=[&](Frame &f){p.raw(f);};
  Header old;
  for(unsigned i=1;i<=30;++i){
    if(i>1){
      p.h.requestType(cc("-dec"),19);
      p.start();
    }
    assert(!p.submit(i));
    p.receive(cc("dtil"),0,i);
    auto m=p.receive(cc("TDem"),0,i,1);
    if(i>1){assert(m.request!=old.request&&p.h.acknowledge(old)!=0);}
    Header wrong=m;wrong.type=cc("Demt");
    assert(p.h.acknowledge(wrong)!=0);
    p.h.requestType(cc("dinv"),11);
    assert(!p.h.acknowledge(m));
    p.receive(cc("dinv"));p.h.workerThread.join();
    assert(p.h.acknowledge(m)!=0);
    p.drained();
    old=m;
  }
  assert(native.opens==30&&native.closes==30);
}
static void twoClients(){
  native.reset();nativeSessionLimit=2;native.routeTokens=true;
  native.submitLimit=3;native.copyImages=true;native.copyFbdBudget=0;
  Peer a,b;
  const auto original=a.target.pixels.bytes;
  Bytes expected=b.target.pixels.bytes;
  native.fillRaw=[&](Frame &f){b.raw(f);};
  // Same session UUID, tile token and ID on both transports.
  assert(!a.submit(77)&&!b.submit(77));waitSubmitted(2);
  a.receive(cc("dtil"),0,77);b.receive(cc("dtil"),0,77);
  assert(a.target.held==1&&b.target.held==1);
  a.h.requestType(cc("dinv"),44);
  a.terminal(77,kDecodeError,3);
  a.receive(cc("dinv"));a.h.workerThread.join();
  assert(a.target.pixels.bytes==original&&b.target.held==1);
  a.drained();
  native.copyFbdBudget=1;
  b.terminal(77);
  b.expect(expected,77,{});assert(b.target.pixels.bytes==expected);
  b.stop();nativeSessionLimit=1;
}
static void dropped(bool skip){
  native.reset();native.copyNoShow=true;native.submitLimit=1;
  Peer p;
  const auto clean=p.target.pixels.bytes;
  assert(!p.submit(1,{},skip?3:1));
  p.receive(cc("dtil"),0,1);
  p.terminal(1,skip?0:kDecodeError,3);p.stop();
  assert(p.target.pixels.bytes==clean);
}
static void suite(){
  Pool pool;
  for(unsigned depth:{8,10})for(bool direct:{false,true})patterns(depth,direct);
  for(unsigned depth:{8,10})badCanvases(depth);
  reversedReturns();lookupRace();transportErrors();ordinarySibling();
  pending(false,false);pending(true,false);pending(false,true);
  for(unsigned op:{0,2,3,56,1})cancelAt(op);
  loss(false);loss(true);
  reopen();twoClients();dropped(false);dropped(true);
  assert(accepted==terminals);
  std::printf("VT grid PASS accepted %u terminal %u refused %u zero residual wires\n",accepted,terminals,refused);
}
}
