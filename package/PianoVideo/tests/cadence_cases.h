// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Included by vt_cancel_host.cpp. Actual selector, worker and guest ACK path,
// scripted native resources and images. No wall-clock playback assumptions.
namespace cadence_test {
constexpr vtclient::Identity webKit{vtclient::Kind::WebKitGpu,true};

static void finish(Harness &h) {
  const unsigned previous=h.dfinReplies;
  h.requestType(cc("dfin"),700+previous);
  while(h.dfinReplies==previous)h.pump();
  assert(!h.dfinStatus&&!h.pending&&!h.errors&&!h.originalErrors);
}

static void seek() {
  native.reset();native.direct=true;native.plan=0;native.submitLimit=500;
  wideHeld=true;lastMediaMbps=0;
  const auto allow=IOMemoryDescriptor::allowInOut;
  IOMemoryDescriptor::allowInOut=true;
  {std::lock_guard<std::mutex> lock(lookup.mutex);lookup.proceed=true;}
  Harness h(false,webKit);
  const auto before=h.client->stats();
  const hevcfixture::Fixture clip(8,true,3840,2160,150);
  const auto au=avcfixture::lengthPrefixed({clip.slice()});
  assert(!h.createDecoder(cc("hev1"))&&!replyStatus(h));
  assert(!h.startAvc(3840,2160,clip.hvcc.data(),unsigned(clip.hvcc.size()),true)&&!replyStatus(h));
  h.messages.clear();
  auto *s=h.session();
  IOLockLock(s->lock);s->surfaces=new TestSurface(3840,2160);s->surfaceOpens=1;IOLockUnlock(s->lock);
  unsigned sent=0;
  for(unsigned jump=0;jump<10;++jump){
    // Alternate forward/backward seeks. Swap adjacent PTS within the DPB.
    // Even runs average 300 fps, odd runs 30. Durations are hints only.
    const int64_t base=jump%2 ? jump*24000 : (20-jump)*24000;
    const unsigned step=jump%2 ? 800 : 80;
    for(unsigned i=0;i<40;++i){
      const unsigned index=i^1u;
      const int64_t pts=base+index*step+(index%2)*step/2;
      ++sent;
      const int rc=h.submitLargeFrame(s->uuid,h.token(sent),sent,au,1,pts,24000,1);
      if(rc)std::fprintf(stderr,"seek %u frame %u status %d\n",jump,sent,rc);
      assert(!rc);
      while(h.pending>1)h.pump();
      // The first post-seek AU has reached native submit. Its new window
      // is far too short to measure, so the last run's vote must be gone.
      if(jump&&i==3)assert(lastMediaMbps==pianovideo::codec::sessionMbps(s->config));
    }
    finish(h);
    assert(h.images==sent&&h.client->stats().frames==before.frames+sent);
    assert(!s->admissionDecline&&nativeLive()==1&&native.opens==1&&!native.closes);
    const unsigned expected=jump%2 ? 30000 : 300000;
    assert(s->cadenceMilliFps>=expected-10&&s->cadenceMilliFps<=expected+10);
    assert((lastMediaMbps>pianovideo::codec::kCoreMbps)==(jump%2==0));
  }
  h.requestType(cc("dinv"),900);while(!h.dinvReplies)h.pump();
  h.workerThread.join();h.drain();
  assert(!h.dinvStatus&&native.closes==1&&!native.loans&&native.releases==sent);
  assert(h.client->stats().declined==before.declined&&h.admissions==sent);
  for(unsigned i=1;i<=sent;++i)assert(h.emitOrder.at(i-1)==h.token(i)&&h.completions.at(h.token(i))==1);
  IOMemoryDescriptor::allowInOut=allow;
  wideHeld=false;native.reset();
  std::puts("Cadence seek PASS: 10 VFR runs, 400 ordered images, 10 joins, one lease");
}

// A changed sequence cannot write into the old pool. After the retired
// worker has closed, ask again on the same client without advancing time.
static void reopen() {
  native.reset();native.copyNoShow=true;native.submitLimit=10;
  wideHeld=true;testClockMs=2000;
  Harness h(false,webKit);h.allowEmpty=true;
  const auto before=h.client->stats();
  const hevcfixture::Fixture small(8,true,320,240),large(8,true,3840,2160,183);
  const auto au=avcfixture::lengthPrefixed({small.slice()});
  for(unsigned cycle=0;cycle<4;++cycle){
    if(cycle%2)++h.epoch; // cover both fresh UUIDs and reuse
    assert(!h.createDecoder(cc("hvc1")));
    const int result=replyStatus(h);
    if(result)std::fprintf(stderr,"reopen %u live %u status %d\n",cycle,nativeLive(),result);
    assert(!result&&!nativeLive());
    assert(!h.startAvc(320,240,small.hvcc.data(),unsigned(small.hvcc.size()),true)&&!replyStatus(h));
    h.messages.clear();auto *s=h.session();
    assert(!h.submitLargeFrame(s->uuid,h.token(cycle+1),cycle+1,au,11));
    while(h.pending)h.pump();
    auto format=vtfixture::sampleFormatBody(large.hvcc,false,false,cc("hvc1"),3840,2160);
    auto wire=vtfixture::frameRequest(avcfixture::lengthPrefixed({large.slice()}),1,1,0,72,&format,3,false,s->uuid);
    assert(h.ingress(wire.data(),unsigned(wire.size()))==kBadState);
    h.workerThread.join();
    assert(!nativeLive()&&native.closes==cycle+1&&native.submits==cycle+1);
    assert(s->config.s.width==320&&s->config.s.height==240&&s->admissionDecline);
    assert(!h.startAvc(320,240,small.hvcc.data(),unsigned(small.hvcc.size()),true,cc("dcan")));
    int32_t can=1;
    const auto &reply=h.messages.back();
    assert(paramS32(reply.data(),unsigned(reply.size()),cc(",can"),can)&&!can);
    finish(h);
    h.requestType(cc("dinv"),900+cycle);h.drain();assert(!h.dinvStatus);
  }
  assert(h.client->stats().declined==before.declined+4&&h.client->stats().admitted==before.admitted+4);
  assert(h.empties==4&&native.releases==4&&!native.loans);
  testClockMs=0;wideHeld=false;native.reset();
  std::puts("Cadence flush PASS: 4 genuine changes, 3 immediate WebKit reopens");
}

static void capacity() {
  native.reset();native.loadAdmission=true;native.copyNoShow=true;native.routeTokens=true;
  native.submitLimit=100;nativeSessionLimit=2;wideHeld=true;lastMediaMbps=0;
  Harness portrait(false),player(false,webKit);
  portrait.allowEmpty=player.allowEmpty=true;
  // Padded descriptor, portrait aperture and an extra coded row of MBs.
  const avcfixture::Stream clip(1080,1920,51,4,4,100,1936,60,1,false);
  const auto au=avcfixture::lengthPrefixed({clip.idr()});
  assert(!portrait.createDecoder(cc("avc1"))&&!replyStatus(portrait));
  assert(!portrait.startAvc(1088,1936,clip.avcc.data(),unsigned(clip.avcc.size()))&&!replyStatus(portrait));
  portrait.messages.clear();
  auto *s=portrait.session();
  assert(s->config.s.width==1080&&s->config.s.height==1920);
  assert(s->config.s.codedWidth==1088&&s->config.s.codedHeight==1936);
  assert(pianovideo::codec::sessionMbps(s->config)==68*121*30);
  const auto feed=[&](unsigned i){
    assert(!portrait.submitLargeFrame(s->uuid,portrait.token(i),i,au,11,i*1000,1200000));
    while(portrait.pending)portrait.pump();
  };
  for(unsigned i=1;i<=48;++i)feed(i);
  finish(portrait);
  assert(lastMediaMbps>68*120*1200&&lastMediaMbps<=68*121*1200);
  const hevcfixture::Vui rate{.scale=240,.ticks=1};
  const hevcfixture::Fixture full(8,true,3840,2160,153,0,2,&rate);
  const auto start=[&](){
    assert(!player.startAvc(3840,2160,full.hvcc.data(),unsigned(full.hvcc.size()),true));
    return replyStatus(player);
  };
  assert(!player.createDecoder(cc("hvc1"))&&!replyStatus(player));
  assert(start()==kDecoderUnavailable&&native.refusedLoad==1&&!player.session()->native);
  assert(nativeLive()==1&&nativeHolder()==s&&!s->retireWanted);
  feed(49);finish(portrait);
  portrait.removeUuid(s->uuid);portrait.workerThread.join();
  assert(!nativeLive()&&portrait.empties==49);
  assert(!start()&&nativeLive()==1&&native.refusedLoad==1);
  player.messages.clear();
  assert(!player.submitLargeFrame(player.session()->uuid,player.token(1),1,avcfixture::lengthPrefixed({full.slice()}),11));
  finish(player);
  player.removeUuid(player.session()->uuid);player.workerThread.join();
  assert(player.empties==1&&native.opens==3&&native.closes==3&&native.releases==50&&!native.loans);
  nativeSessionLimit=1;wideHeld=false;native.reset();
  std::puts("Cadence capacity PASS: packed portrait, busy prepare, sibling progress and immediate retry");
}

static void siblings() {
  native.reset();native.direct=true;native.plan=0;native.submitLimit=4;
  nativeSessionLimit=2;wideHeld=true;testClockMs=1000;
  const auto allow=IOMemoryDescriptor::allowInOut;
  IOMemoryDescriptor::allowInOut=true;
  {std::lock_guard<std::mutex> lock(lookup.mutex);lookup.proceed=true;}
  Harness h(false,webKit);h.twoLive=true;
  const hevcfixture::Fixture clip(8,true,320,240);
  const auto au=avcfixture::lengthPrefixed({clip.slice()});
  const auto start=[&](unsigned slot){
    assert(!h.createDecoder(cc("hvc1"))&&!replyStatus(h));
    auto *s=h.client->live[slot];assert(s);
    assert(!h.startAvc(320,240,clip.hvcc.data(),unsigned(clip.hvcc.size()),true,cc("dsta"),s->uuid)&&!replyStatus(h));
    h.messages.clear();
    IOLockLock(s->lock);s->surfaces=new TestSurface;s->surfaceOpens=1;IOLockUnlock(s->lock);
    return s;
  };
  auto *first=start(0);
  ++h.epoch;h.joinTarget=&h.secondWorker;
  auto *second=start(1);
  testClockMs=2000; // sibling qualifies for idle parking
  h.holdAck=true;
  assert(!h.submitLargeFrame(second->uuid,h.token(1),1,au,1));
  while(!h.images)h.pump();
  const auto ack=h.lastImageAck;
  // A change to the coded picture really does require another allocation.
  const hevcfixture::Fixture replacement(8,true,640,480);
  const auto format=vtfixture::sampleFormatBody(replacement.hvcc,false,false,cc("hvc1"),640,480);
  const auto wire=vtfixture::frameRequest(au,1,1,0,72,&format,3,false,second->uuid);
  assert(h.ingress(wire.data(),unsigned(wire.size()))==kBadState);
  ++h.epoch;
  assert(!h.createDecoder(cc("hvc1"))&&replyStatus(h)==kDecoderUnavailable);
  assert(nativeLive()==2&&h.session()==first&&!first->parked&&!native.closes);
  h.drain();h.holdAck=false;assert(!h.acknowledge(ack));
  h.secondWorker.join();
  --h.epoch; // reuse the withdrawn UUID while the unrelated decoder is idle
  auto *fresh=start(1);
  assert(h.session()==first&&nativeLive()==2&&native.closes==1&&!h.client->parked[0]);
  assert(h.acknowledge(ack)==-1);
  assert(!h.submitLargeFrame(fresh->uuid,h.token(2),2,au,1));
  while(h.images<2)h.pump();
  h.removeUuid(fresh->uuid);h.secondWorker.join();
  --h.epoch;
  assert(!h.submitLargeFrame(first->uuid,h.token(3),3,au,1));
  finish(h);
  h.removeUuid(first->uuid);h.workerThread.join();
  assert(h.images==3&&native.opens==3&&native.closes==3&&!nativeLive()&&!native.loans);
  IOMemoryDescriptor::allowInOut=allow;
  nativeSessionLimit=1;testClockMs=0;wideHeld=false;native.reset();
  std::puts("Cadence siblings PASS: held ACK, busy create, UUID reuse, stale ACK and sibling images");
}

static void vp9Reopen() {
  using namespace vtfixture;
  native.reset();native.copyNoShow=true;native.submitLimit=1;wideHeld=true;
  Harness h(false,webKit);h.allowEmpty=true;
  const auto before=h.client->stats();
  assert(!h.createDecoder(cc("vp09"))&&!replyStatus(h));
  assert(!h.startVp9(320,240)&&!replyStatus(h));
  h.messages.clear();
  // An indexed vpcC with an actual out-of-envelope dimension.
  uint8_t bytes[128],vpcc[12]={1,0,0,0,0,21,0x82,1,1,1,0,0};
  Plist plist;
  const auto n=plist.write(plist.data(vpcc,sizeof vpcc),bytes,sizeof bytes);
  assert(n);
  const auto config=entry(999,cc("datv"),{bytes,bytes+n});
  const auto atoms=entry(49,cc("dict"),config);
  std::vector<uint8_t> ext,format;
  appendAtom(ext,cc("dict"),atoms.data(),unsigned(atoms.size()));
  const uint32_t media=cc("vide"),codec=cc("vp09"),dims[]={8194,240};
  appendAtom(format,cc("mdia"),&media,4);appendAtom(format,cc("codc"),&codec,4);
  appendAtom(format,cc("vdim"),dims,8);appendAtom(format,cc("extn"),ext.data(),unsigned(ext.size()));
  const std::vector<uint8_t> key={0x80,0x49,0x83,0x42};
  const auto wire=frameRequest(key,1,1,0,72,&format,3,false,h.session()->uuid);
  assert(h.ingress(wire.data(),unsigned(wire.size()))==kBadState);
  h.workerThread.join();
  assert(!nativeLive()&&!native.submits&&h.client->stats().declined==before.declined+1);
  ++h.epoch;
  assert(!h.createDecoder(cc("vp09"))&&!replyStatus(h));
  assert(!h.startVp9(320,240)&&!replyStatus(h));
  h.messages.clear();
  assert(!h.submitLargeFrame(h.session()->uuid,h.token(1),1,key,11));
  finish(h);
  h.removeUuid(h.session()->uuid);h.workerThread.join();
  assert(h.empties==1&&native.closes==2&&!native.loans);
  wideHeld=false;native.reset();
  std::puts("Cadence VP9 PASS: real envelope withdrawal and immediate WebKit start");
}

static void run() {
  seek();reopen();capacity();siblings();vp9Reopen();
}
} // namespace cadence_test
