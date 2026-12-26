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
} // namespace cadence_test
