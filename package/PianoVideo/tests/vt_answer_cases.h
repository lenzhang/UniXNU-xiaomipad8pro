// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Included by vt_cancel_host.cpp: the production worker over the scripted firmware and guest.
// GitHub #65. VideoToolbox counts a picture as outstanding until its Demt, and WaitForAsynchronousFrames waits for that count
// without a limit. So whatever ends a session, every accepted frame has to get exactly one Demt. The full shape: four
// published frames, a fifth whose DecodeFrame is still held, and (stage 77) a synchronous call behind them that runs out.
enum class Ends {Firmware,Deadline,Invalidate};
static void lostAnswerCase(Ends how,bool direct){
  using pianovideo::stream::PublishedWindow;
  native.reset();native.direct=direct;native.plan=0;native.hold=true;native.submitLimit=1000;testClockMs=10000;
  {std::lock_guard<std::mutex> l(lookup.mutex);lookup.entered=false;lookup.proceed=true;lookup.locked=false;
   lookup.held=lookup.released=lookup.locks=lookup.unlocks=0;}
  Harness h(false);
  assert(!h.createDecoder(cc("avc1"))&&!h.startDecoder()&&replyStatus(h)==0);h.messages.clear();
  auto *s=h.session();auto *surfaces=new TestSurface;surfaces->pooled=true;h.serve(surfaces);h.distinctSurfaces=true;
  constexpr unsigned async=PublishedWindow+1;
  const unsigned frames=async+(how==Ends::Deadline);
  for(unsigned i=1;i<=frames;++i)assert(!h.submitFrame(s->uuid,h.token(i),i,i<=async));
  while(h.admissions<PublishedWindow)h.pump();
  awaitPipeline([&]{h.drain();return native.submits>=PublishedWindow&&(!direct||native.armed);});
  assert(h.admissions==PublishedWindow&&h.pending==frames);   // the fifth call is held
  h.invalidating=true;
  const auto stage70=droidvm_vthost_errors;
  if(how==Ends::Firmware)native.failPoll=1;
  else if(how==Ends::Deadline)testClockMs=18000;
  else h.requestType(cc("dinv"),115);
  h.requestType(cc("dfin"),116);   // what WaitForAsynchronousFrames sends first
  while(!h.dfinReplies||h.pending)h.pump();   // a lost answer stands here until the pump's own limit
  h.workerThread.join();h.drain();
  assert(h.errors==frames&&h.emitOrder.size()==frames&&!h.images);
  for(unsigned i=0;i<frames;++i)assert(h.emitOrder[i]==h.token(i+1)&&h.completions.at(h.token(i+1))==1);
  assert(h.admissions==async&&h.originalErrors==frames-async);
  assert(how==Ends::Invalidate?!h.dinvStatus&&h.dfinStatus==kBadState:h.dfinStatus==kDecodeError&&droidvm_vthost_errors==stage70+1&&
         droidvm_vthost_error_stage==(how==Ends::Firmware?70u:77u));
  assert(h.submitFrame(s->uuid,h.token(20),20)==kBadState);   // later ones: the transport error, which the guest completes itself
  assert(!native.loans&&!lookup.held&&!lookup.locked&&native.closes==1);
  testClockMs=0;native.reset();
}
// The held reply's 900 ms only pace the caller: when they are over the call returns and the stream goes on.
static void heldReplyCase(){
  using pianovideo::stream::PublishedWindow;
  const auto inFlight=gVt.inFlightMax;   // five here; the later cases read the boot's maximum
  native.reset();native.copyImages=true;native.copyFbdBudget=0;native.submitLimit=1000;testClockMs=10000;
  {std::lock_guard<std::mutex> l(lookup.mutex);lookup.proceed=true;lookup.locked=false;lookup.held=0;}
  Harness h(false);
  assert(!h.createDecoder(cc("avc1"))&&!h.startDecoder()&&replyStatus(h)==0);h.messages.clear();
  auto *s=h.session();auto *surfaces=new TestSurface;surfaces->pooled=true;h.serve(surfaces);h.distinctSurfaces=true;
  for(unsigned i=1;i<=PublishedWindow+1;++i)assert(!h.submitFrame(s->uuid,h.token(i),i));
  awaitPipeline([&]{h.drain();return native.submits>=PublishedWindow;});
  testClockMs=10899;
  const auto polls=native.polls.load();awaitPipeline([&]{return native.polls>=polls+3;});h.drain();
  assert(h.admissions==PublishedWindow);
  testClockMs=10900;
  while(h.admissions<=PublishedWindow)h.pump();
  assert(!s->firstError&&!native.closes);
  native.copyFbdBudget=UINT32_MAX;
  while(h.images<=PublishedWindow)h.pump();
  h.requestType(cc("dinv"),117);while(!h.dinvReplies)h.pump();h.workerThread.join();
  assert(!h.dinvStatus&&!h.errors&&!h.pending);
  gVt.inFlightMax=inFlight;
  testClockMs=0;native.reset();
}
// The firmware reports the format with a later input than the first. Linux iris goes on queueing meanwhile, without a limit.
enum class Wait {Report,Invalidate,Abandon,Finish};
static void lateFormatCase(unsigned inputs,bool direct,Wait what){
  native.reset();native.direct=direct;native.plan=0;native.copyImages=!direct;native.submitLimit=1000;native.formatAfter=inputs;
  testClockMs=10000;
  {std::lock_guard<std::mutex> l(lookup.mutex);lookup.entered=false;lookup.proceed=true;lookup.locked=false;
   lookup.held=lookup.released=lookup.locks=lookup.unlocks=0;}
  Harness h(false);
  assert(!h.createDecoder(cc("avc1"))&&!h.startDecoder()&&replyStatus(h)==0);h.messages.clear();
  auto *s=h.session();auto *surfaces=new TestSurface;surfaces->pooled=true;h.serve(surfaces);h.distinctSurfaces=true;
  for(unsigned i=1;i<inputs;++i)assert(!h.submitFrame(s->uuid,h.token(i),i));
  awaitPipeline([&]{h.drain();return native.accepted==inputs-1;});   // all of them are in, none has an output
  testClockMs=14000;   // four seconds on: nothing ends by itself
  const auto polls=native.polls.load();awaitPipeline([&]{h.drain();return native.polls>=polls+3;});
  assert(!native.arms&&!h.images&&!s->firstError&&!native.closes);
  const auto errors=droidvm_vthost_errors;
  if(what==Wait::Report){
    assert(!h.submitFrame(s->uuid,h.token(inputs),inputs));
    while(h.images<inputs)h.pump();
    for(unsigned i=0;i<inputs;++i)assert(h.emitOrder[i]==h.token(i+1));
    h.requestType(cc("dinv"),117);while(!h.dinvReplies)h.pump();h.workerThread.join();
    assert(!h.dinvStatus&&!h.errors&&!h.pending);
  }else if(what==Wait::Abandon){
    h.closeClient();h.workerThread.join();
  }else{
    h.invalidating=true;
    if(what==Wait::Invalidate)h.requestType(cc("dinv"),118);
    else{
      h.requestType(cc("dfin"),119);
      const auto from=native.polls.load();awaitPipeline([&]{return native.polls>=from+3;});
      testClockMs=14999;
      const auto before=native.polls.load();awaitPipeline([&]{return native.polls>=before+3;});
      h.drain();assert(!h.dfinReplies&&!s->firstError);
      testClockMs=15000;
    }
    while(h.pending||!(what==Wait::Finish?h.dfinReplies:h.dinvReplies))h.pump();
    h.workerThread.join();h.drain();
    assert(h.errors==inputs-1&&!h.images);
    if(what==Wait::Invalidate)assert(!h.dinvStatus&&droidvm_vthost_errors==errors);
    else assert(h.dfinStatus==kDecodeError&&droidvm_vthost_error_stage==70&&droidvm_vthost_error_value==pianovideo::kErrHfiTimeout);
  }
  assert(native.closes==1&&!native.loans&&!lookup.held&&!lookup.locked);
  testClockMs=0;native.reset();
}
// An H.264 stream is entered at a picture whose slices are all I, as on a Mac (measured: an I picture with and without the
// recovery point message plays, a P picture with that message does not). Anything else is refused at once.
static void avcEntryCase(){
  native.reset();native.copyImages=true;native.submitLimit=1000;
  {std::lock_guard<std::mutex> l(lookup.mutex);lookup.proceed=true;lookup.locked=false;lookup.held=0;}
  Harness h(false);
  const avcfixture::Stream clip(320,240,21);
  assert(!h.createDecoder(cc("avc1"))&&!h.startAvc(320,240,clip.avcc.data(),unsigned(clip.avcc.size()))&&replyStatus(h)==0);h.messages.clear();
  auto *s=h.session();auto *surfaces=new TestSurface;surfaces->pooled=true;h.serve(surfaces);h.distinctSurfaces=true;
  // first_mb ue, slice_type ue, then bytes nobody reads here.
  const std::vector<uint8_t> p0{0x61,0x9a,0x11,0x22},p5{0x61,0xe2,0x11,0x22},i2{0x61,0xb1,0x11,0x22},i7{0x61,0x88,0x80,0x22},
    recovery{0x06,0x06,0x01,0xc4,0x80},secondP{0x61,0x5d,0x11,0x22};
  const auto one=[&](unsigned i,std::initializer_list<std::vector<uint8_t>> units){
    return h.submitLargeFrame(s->uuid,h.token(i),i,avcfixture::lengthPrefixed(units));
  };
  std::vector<std::string> log;ioLogCapture=&log;
  assert(one(1,{p0})==kBadData&&one(2,{p5})==kBadData&&one(3,{recovery,p0})==kBadData&&one(4,{i7,secondP})==kBadData);
  ioLogCapture=nullptr;
  assert(std::count_if(log.begin(),log.end(),[](const std::string &l){return l.find("decision first-picture-not-intra status -12909")!=std::string::npos;})==4);
  assert(!s->frames.accepted&&!s->firstError&&!native.submits);
  assert(!one(5,{i7})&&!one(6,{p0}));   // the stream goes on behind it
  while(h.images<2)h.pump();
  h.requestType(cc("dinv"),117);while(!h.dinvReplies)h.pump();h.workerThread.join();
  assert(!h.dinvStatus&&!h.errors&&!h.pending);
  for(const auto &i:{i2,i7}){bool intra=false;uint32_t n=0;const auto au=avcfixture::lengthPrefixed({i});
    assert(pianovideo::decode::avc::accessUnit(au.data(),uint32_t(au.size()),s->config.avc,n,&intra)==1&&intra);}
  native.reset();
}
static void answersSuite(){
  for(bool direct:{false,true}){
    for(auto how:{Ends::Firmware,Ends::Deadline,Ends::Invalidate})lostAnswerCase(how,direct);
    for(unsigned inputs:{2u,3u})for(auto what:{Wait::Report,Wait::Invalidate,Wait::Abandon,Wait::Finish})lateFormatCase(inputs,direct,what);
  }
  heldReplyCase();avcEntryCase();
  std::puts("VT answers PASS: one Demt for every accepted frame at stage 70, 77 and invalidate; a held reply paces and ends nothing; "
    "a format report behind input 2 and 3, cancel, close and finish in the wait; AVC starts at an I picture");
}
