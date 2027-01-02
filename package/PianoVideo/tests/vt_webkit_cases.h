// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Included by vt_cancel_host.cpp: the calls of WebKit 7626 (VideoMediaSampleRenderer, WebCoreDecompressionSession,
// VideoDecoderVTB) for Media Source video, on the production host over the scripted firmware and guest. WebKit decodes one
// sample at a time for a video and hands over the next one only behind its answer, on one queue for all videos of the page's
// GPU process: an answer that waits for anything else stops every picture while the sound goes on. So the clock stands still
// in these cases, and a step that needs time to pass runs into the pump's own limit.
struct WebKitPage {
  Harness h{false,{vtclient::Kind::WebKitGpu,true}};
  unsigned next=0,request=400;
  WebKitPage(){
    h.allowEmpty=h.twoLive=true;
    {std::lock_guard<std::mutex> l(lookup.mutex);lookup.entered=false;lookup.proceed=true;lookup.locked=false;lookup.held=0;}
  }
  static std::vector<uint8_t> picture(const avcfixture::Stream &v){return avcfixture::lengthPrefixed({v.idr()});}
  static std::vector<uint8_t> later(){return avcfixture::lengthPrefixed({{0x61,0x9a,0x11,0x22}});}
  // +dec and dsta, as VTDecompressionSessionCreate sends them.
  Session *open(const avcfixture::Stream &v,std::thread &worker){
    if(h.session())++h.epoch;
    assert(!h.createDecoder(cc("avc1"))&&replyStatus(h)==0);
    Session *s=nullptr;
    for(auto *at:h.client->live)if(at&&!at->started)s=at;
    assert(s);
    h.joinTarget=&worker;
    assert(!h.startAvc(v.width,v.height,v.avcc.data(),unsigned(v.avcc.size()),false,cc("dsta"),s->uuid)&&replyStatus(h)==0);
    h.joinTarget=&h.workerThread;h.messages.clear();
    return s;
  }
  // One sample, and its answer before anything else is sent.
  void decode(Session *s,const std::vector<uint8_t> &sample,uint32_t flags=9){
    const auto before=h.empties,admitted=h.admissions;const auto t=h.token(++next);
    assert(!h.submitLargeFrame(s->uuid,t,next,sample,flags));
    while(h.empties==before||h.admissions==admitted)h.pump();
    assert(h.empties==before+1&&h.completions.at(t)==1&&!h.errors);
  }
  void send(Session *s,uint32_t type){
    uint8_t b[128];Writer w(b,sizeof b);w.header(type,FlagRequest,s->uuid,++request);assert(!h.ingress(w,b));
  }
  bool canAccept(Session *s,const avcfixture::Stream &v){
    assert(!h.startAvc(v.width,v.height,v.avcc.data(),unsigned(v.avcc.size()),false,cc("dcan"),s->uuid)&&replyStatus(h)==0);
    int32_t can=0;const auto reply=h.messages.back();h.messages.pop_back();
    assert(paramS32(reply.data(),uint32_t(reply.size()),cc(",can"),can));return can;
  }
  // VTDecompressionSessionWaitForAsynchronousFrames.
  void flush(Session *s){const auto before=h.dfinReplies;send(s,cc("dfin"));while(h.dfinReplies==before)h.pump();assert(!h.dfinStatus);}
  // The last release of the session object.
  void release(Session *s,std::thread &worker){
    const auto before=h.dinvReplies;send(s,cc("dinv"));while(h.dinvReplies==before)h.pump();
    assert(!h.dinvStatus);worker.join();send(s,cc("-dec"));h.target=true;
  }
};
static std::string videoState(){char text[4096];piano_video_vt_report(text,sizeof text);return text;}
static void webKitReset(bool direct){
  native.reset();native.copyNoShow=true;native.routeTokens=!direct;native.submitLimit=1000;testClockMs=10000;
}
// The stream's size changes at a key frame, while the page's second video plays: canAccept says no, WebKit waits for the old
// session's frames, makes the new session and lets go of the old one. The other video gets a picture between all steps.
static void webKitSizeCase(){
  struct Limit {Limit(){nativeSessionLimit=4;} ~Limit(){nativeSessionLimit=1;}} limit;
  webKitReset(false);
  const avcfixture::Stream small(320,240,21),large(640,368,30);
  WebKitPage page;auto &h=page.h;
  auto *a=page.open(small,h.workerThread),*b=page.open(small,h.secondWorker);
  const auto other=[&]{page.decode(b,page.later());};
  page.decode(b,page.picture(small));
  page.decode(a,page.picture(small));
  for(unsigned i=0;i<3;++i){page.decode(a,page.later());other();}
  assert(page.canAccept(a,small)&&!page.canAccept(a,large));
  page.flush(a);other();
  auto *c=page.open(large,h.extraWorker[0]);other();
  page.release(a,h.workerThread);other();
  page.decode(c,page.picture(large));
  for(unsigned i=0;i<3;++i){page.decode(c,page.later());other();}
  page.release(c,h.extraWorker[0]);other();
  page.release(b,h.secondWorker);
  assert(native.opens==3&&native.closes==3&&!h.pending&&!native.loans);
  testClockMs=0;native.reset();
}
// A seek or a layer that comes back (shown again): the session stays. WebKit starts at the key frame in front of the place and
// marks the pictures up to it do-not-output. Each of them is answered without an image and without a wait.
static void webKitSeekCase(){
  webKitReset(false);
  const avcfixture::Stream clip(320,240,21);
  WebKitPage page;auto &h=page.h;
  auto *s=page.open(clip,h.workerThread);
  page.decode(s,page.picture(clip));
  for(unsigned seek=0;seek<3;++seek){
    page.flush(s);
    page.decode(s,page.picture(clip),9|2);
    for(unsigned i=0;i<20;++i)page.decode(s,page.later(),9|2);
    for(unsigned i=0;i<5;++i)page.decode(s,page.later());
  }
  assert(s->frames.accepted==79&&!s->firstError&&native.opens==1);
  page.release(s,h.workerThread);
  testClockMs=0;native.reset();
}
// A picture with one to three bytes behind its last unit, less than a length field: Apple's decoder on a Mac takes it (measured,
// H.264 and HEVC), and -12909 ends the video in WebKit for good. Without a picture, or cut off, both refuse it.
static void webKitTailCase(){
  webKitReset(false);
  const avcfixture::Stream clip(320,240,21);
  WebKitPage page;auto &h=page.h;
  auto *s=page.open(clip,h.workerThread);
  std::vector<size_t> sizes;native.observe=[&](const uint8_t *,uint32_t bytes,const pianovideo::codec::Picture &){sizes.push_back(bytes);};
  page.decode(s,page.picture(clip));
  page.decode(s,page.later());
  for(unsigned tail=1;tail<4;++tail)for(uint8_t fill:{uint8_t(0),uint8_t(0xff)}){
    auto sample=page.later();sample.insert(sample.end(),tail,fill);page.decode(s,sample);
    assert(sizes.back()==page.later().size());   // the firmware gets the picture without them
  }
  native.observe=nullptr;
  // A refused sample is in the report with its reason: nothing else there tells it from a video that was never asked for.
  const auto refused=[&](std::vector<uint8_t> sample){return h.submitLargeFrame(s->uuid,h.token(900),900,sample);};
  auto cut=page.later();cut.pop_back();
  const auto before=videoState();
  assert(refused(cut)==kBadData&&refused(avcfixture::lengthPrefixed({{0x09,0xf0}}))==kBadData&&refused({0,0,1})==kBadData);
  const auto state=videoState();
  const auto count=[](const std::string &text){unsigned n=0;const auto at=text.find("refused-samples ");
    if(at!=std::string::npos)assert(std::sscanf(text.c_str()+at,"refused-samples %u",&n)==1);return n;};
  assert(count(state)==count(before)+3);
  assert(state.find(" last avc1 320x240 decision sample-not-qualified status -12909 bytes 3 behind 8 pid 1\n")!=std::string::npos);
  assert(!s->firstError);
  page.decode(s,page.later());
  page.release(s,h.workerThread);
  for(bool hevc:{false,true})for(unsigned tail=0;tail<5;++tail){
    const hevcfixture::Fixture main8(8,true,320,240,63);
    pianovideo::codec::Config c;
    assert(hevc?pianovideo::codec::parseHevc(main8.hvcc.data(),uint32_t(main8.hvcc.size()),c):
                pianovideo::codec::parseAvc(clip.avcc.data(),uint32_t(clip.avcc.size()),c));
    auto au=hevc?avcfixture::lengthPrefixed({main8.slice()}):page.picture(clip);const auto whole=au.size();
    au.insert(au.end(),tail,0x55);
    pianovideo::codec::Picture p;std::vector<uint8_t> out(whole);
    const bool taken=pianovideo::codec::accessUnit(au.data(),uint32_t(au.size()),c,&p);
    assert(taken==(tail<4));
    if(taken)assert(pianovideo::codec::normalize(au.data(),uint32_t(au.size()),out.data(),uint32_t(out.size()),c,false)==whole);
  }
  testClockMs=0;native.reset();
}
static void webKitSuite(){
  webKitSizeCase();std::puts("VT WebKit size PASS");webKitSeekCase();std::puts("VT WebKit seek PASS");webKitTailCase();
  std::puts("VT WebKit PASS: a size change beside a second video, seeks with do-not-output pictures, a picture with a short tail; refused samples are in the state");
}
