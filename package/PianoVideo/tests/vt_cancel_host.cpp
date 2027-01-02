// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Execute the production worker/ingress/emitter with scripted IOKit and native
// ownership. The peer models the 27.3 Demt callback target and dinv reply race;
// it is not an Apple userspace or firmware integration test.
// c++ -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I. -I.. -I../vt -I../../common -I../../include vt_cancel_host.cpp -o /tmp/vt_cancel_host && /tmp/vt_cancel_host
#include "../VideoFixture.h"
#include "vt_cancel_kernel_shim.h"
#include "AvcFixture.h"
#include "VTFrameFixture.h"
#include "../VideoEncode.h"
#include <algorithm>
#include <deque>
#include <map>
#include <set>
#include <memory>
#include <source_location>
#include <vector>
#define PIANO_VIDEO_VT_HOST_TEST
#include "../vt/PianoVideoVTHost.cpp"

// The 10-bit lane gate: the host tests run it closed (default 0).
extern "C" volatile uint32_t piano_video_enc_10bit;
volatile uint32_t piano_video_enc_10bit = 0;
#undef PIANO_VIDEO_VT_HOST_TEST

#ifdef __APPLE__
#include <VideoToolbox/VTErrors.h>
static_assert(kBadState == kVTInvalidSessionErr);
static_assert(kDecoderUnavailable == kVTVideoDecoderNotAvailableNowErr);
static_assert(kUnsupported == kVTVideoDecoderUnsupportedDataFormatErr);
#endif

struct NativeScript {
  std::function<void(const uint8_t *,uint32_t,const pianovideo::codec::Picture &)> observe;
  std::atomic<unsigned> loans{0},releases{0},closes{0},submits{0},opens{0},openAsks{0},prepares{0},polls{0};
  std::atomic<int> failPoll{0};   // IRIS-LEASE: surface one picture-level HFI error (-19) through the next poll
  std::atomic<bool> cancelled{false};
  std::atomic<unsigned> copyFbdBudget{UINT32_MAX};
  bool copyNoShow=false,copyImages=false;
  std::vector<uint8_t> raw;
  std::function<void(Frame &)> fillRaw;
  std::function<void()> beforeClose;
  bool dmaStopped=true;
  int closeStatus=0, prepareStatus=0;
  std::atomic<unsigned> prepareRefusals{0},refusedPrepares{0};   // the next N prepares are refused kErrNoMemory (a modelled arena refusal), then prepareStatus
  // loadAdmission: the kernel's native_prepare load check (PianoVideo.cpp admitWorkload): the live owners' codec::sessionMbpf /
  // sessionMbps plus the new format's, refused with AdmissionCapacity when `mbpf > kCoreMbpf || mbps > kCoreMbps`.
  bool loadAdmission=false;
  std::atomic<unsigned> refusedLoad{0};
  std::deque<uint64_t> copyTokens;
  // Video multi-session (d): with routeTokens a session's pictures (its tokens) return to that native session only.
  // Index = sid - kFirstNativeId: each deque is touched by that session's own worker alone.
  std::deque<uint64_t> tokens[4];
  bool routeTokens=false;
  unsigned submitLimit=0;
  std::atomic<unsigned> formatAfter{0};   // the firmware reports the stream's format once it has this many inputs
  bool formatReported()const{return accepted>=formatAfter;}
  // Direct output (directCases): the model arms one picture and returns it on the next poll.
  std::atomic<bool> direct{false},noShow{false},armed{false},armedDirect{false},dbufAnswered{false},hold{false};
  std::atomic<bool> drop{false};   // the attributed corrupt drop: one memory-less no-output completion
  std::atomic<int> plan{1};
  std::atomic<unsigned> arms{0},armsDirect{0},plans{0};
  std::atomic<uint64_t> armedToken{0},lastSubmit{0};
  std::atomic<uint32_t> armedSid{0};
  bool writeDirectPixels=false;
  unsigned planScanlines=0;   // the adopted scanline count of a padded test pool whose stride does not name it
  // Direct run-ahead (directRunAheadCases): what the model was given and in which order. Submits count accepted ones only;
  // `refuse` models a full input ring (native submit answers 1, nothing changed). One worker touches these, the test reads.
  std::atomic<bool> refuse{false};
  std::atomic<unsigned> accepted{0};
  std::mutex orderMutex;
  std::deque<uint64_t> unarmed;                      // submitted, output not armed yet: armed strictly in submit order
  std::vector<uint64_t> submitOrder,armOrder;
  void reset(){refuse=false;formatAfter=0;accepted=0;{std::lock_guard<std::mutex> l(orderMutex);unarmed.clear();submitOrder.clear();armOrder.clear();}
    copyFbdBudget=UINT32_MAX;fillRaw={};beforeClose={};dmaStopped=true;closeStatus=prepareStatus=0;prepareRefusals=0;refusedPrepares=0;loans=0;releases=0;closes=0;submits=0;opens=0;openAsks=0;prepares=0;polls=0;failPoll=0;cancelled=false;submitLimit=0;copyNoShow=copyImages=false;copyTokens.clear();routeTokens=false;for(auto &q:tokens)q.clear();
    direct=false;noShow=false;armed=false;armedDirect=false;dbufAnswered=false;hold=false;drop=false;plan=1;arms=0;armsDirect=0;plans=0;armedSid=0;armedToken=0;lastSubmit=0;
    loadAdmission=false;refusedLoad=0;writeDirectPixels=false;planScanlines=0;}
} native;
static bool wideHeld = false;
static std::atomic<uint32_t> lastMediaMbps{0};   // the clock vote of the last measured window
static thread_local std::function<void()> beforeNativePoll;
// Video multi-session (d): the single-core shape the row 66 cases were written against. The one session holding or
// reserved the core, or nullptr when none does. Several live at once is the two-session cases' business (holderAt).
static Session *nativeHolder(){
  Session *found=nativeReservation();
  for(unsigned i=0;i<kVtHolders;++i)if(Session *holder=holderAt(i))found=holder;
  return found;
}
extern "C" {
bool piano_video_native_ready(){return true;}
bool piano_video_native_wide_hevc(){return wideHeld;}
bool piano_video_native_wide_avc(){return wideHeld;}
// Video multi-session (c) as the VT host sees it: the native layer answers its free-slot admission itself (-16 when
// piano_video_native_session_limit() sessions are live); only an admitted open counts as one. Ids are unique per open
// (the first after a reset keeps the id every single-session case was written against), so a session's pictures stay
// its own after another has come and gone.
constexpr uint32_t kFirstNativeId=0x56360021;
// The encoder takes one place in the model's shared slot budget.
std::atomic<bool> modelEncoderHeld{false};
int piano_video_native_open(uint32_t *s){
  ++native.openAsks;
  if(nativeLive()+unsigned(modelEncoderHeld.load())>=nativeSessionLimit.load()){*s=0;return -16;}
  *s=kFirstNativeId+native.opens;++native.opens;return 0;
}
// The state report's admission fields (video-multi c): this model refuses by its limit, never by load or IOVA, so the
// counters stay 0 unless a case writes them; the slots show Running (2) for the live ones, Idle (0) for the rest.
std::atomic<unsigned long long> nativeRefusedLoad{0},nativeRefusedIova{0},nativeStale{0};
unsigned long long piano_video_native_refused_load(){return nativeRefusedLoad.load();}
unsigned long long piano_video_native_refused_iova(){return nativeRefusedIova.load();}
unsigned long long piano_video_native_hfi_stale(){return nativeStale.load();}
unsigned piano_video_native_slot_count(){return pianovideo::stream::kMaxNativeSessions;}
unsigned piano_video_native_slot_phase(unsigned slot){
  return slot<pianovideo::stream::kMaxNativeSessions&&slot<nativeLive()?2u:0u;
}
// The queue a session's pictures come back from: its own with routeTokens, else the single-session one.
static std::deque<uint64_t> &tokenQueue(uint32_t sid){
  if(native.routeTokens&&sid>=kFirstNativeId&&sid<kFirstNativeId+4)return native.tokens[sid-kFirstNativeId];
  return native.copyTokens;
}
int piano_video_native_prepare(uint32_t sid,const pianovideo::codec::Config *format){
  ++native.prepares;
  for(unsigned n=native.prepareRefusals.load();n;)if(native.prepareRefusals.compare_exchange_weak(n,n-1)){++native.refusedPrepares;return pianovideo::kErrNoMemory;}
  if(native.loadAdmission){
    // As liveWorkload(except): the session being prepared is a VT holder already (holdNative ran) and is not summed.
    uint64_t mbpf=pianovideo::codec::sessionMbpf(*format),mbps=pianovideo::codec::sessionMbps(*format);
    for(unsigned i=0;i<kVtHolders;++i)if(const Session *holder=holderAt(i))if(holder->native!=sid){
      mbpf+=pianovideo::codec::sessionMbpf(holder->config);mbps+=pianovideo::codec::sessionMbps(holder->config);}
    if(mbpf>pianovideo::codec::kCoreMbpf||mbps>pianovideo::codec::kCoreMbps){++native.refusedLoad;return pianovideo::native::AdmissionCapacity;}
  }
  return native.prepareStatus;
}
int piano_video_native_submit(uint32_t sid,const uint8_t *au,uint32_t bytes,uint64_t token,pianovideo::stream::Visibility visibility,pianovideo::timing::Submission timing){
  if(native.refuse)return 1;
  if(timing.mediaMbps)lastMediaMbps=timing.mediaMbps;
  if(++native.submits>native.submitLimit)return 1;
  pianovideo::codec::Picture pic;
  assert(token&&au&&bytes&&bytes<=contract::auCapBytes());
  pic.hiddenOnly=visibility==pianovideo::stream::Visibility::HiddenOnly;
  pic.hasHidden=visibility!=pianovideo::stream::Visibility::Unknown;
  if(native.observe)native.observe(au,bytes,pic);   // G16: the cap in force
  if(native.copyNoShow||native.copyImages)tokenQueue(sid).push_back(token);
  native.lastSubmit=token;++native.accepted;
  {std::lock_guard<std::mutex> l(native.orderMutex);native.submitOrder.push_back(token);if(native.direct)native.unarmed.push_back(token);}
  return 0;
}
int piano_video_native_poll(uint32_t sid,pianovideo::native::Frame *f){
  ++native.polls;
  if(native.failPoll.exchange(0)>0)return -19;   // kErrHfi: the session's error register, exactly the tablet's stage-70 site
  if(beforeNativePoll)beforeNativePoll();
  if(!native.formatReported())return 2;
  if(!f||f->noOutput)return 1;
  const bool ownsDirect=native.direct&&native.armed&&native.armedSid==sid;
  if(native.drop&&!f->memory&&(native.direct?ownsDirect:native.submits>0)){
    // The attributed corrupt drop: the picture never comes back, so the completion is the memory-less
    // no-output record (no RAW loan behind it). Direct mode consumes the armed slot with it.
    native.drop=false;
    if(native.direct)native.armed=false;
    *f={};f->token=native.direct?native.armedToken:native.lastSubmit;f->noOutput=true;return 0;
  }
  if(native.copyImages&&native.copyFbdBudget&&!f->memory){
    std::deque<uint64_t> &queue=tokenQueue(sid);
    if(queue.empty())return 1;
    --native.copyFbdBudget;
    // Fill the modeled HFI RAW slot; the production row copy, write lock,
    // cache publication, disposal and Demt all run against this descriptor.
    *f={};f->fbdUs=nowUs();f->token=queue.front();
    queue.pop_front();
    if(native.fillRaw)native.fillRaw(*f);
    else native.raw.assign(f->layout.bytes,uint8_t(f->token));
    f->length=f->layout.bytes;
    f->cpu=native.raw.data();
    f->memory=IOMemoryDescriptor::over(uintptr_t(f->cpu),f->length);
    ++native.loans;return 0;
  }
  if(native.copyNoShow && !f->memory) {
    std::deque<uint64_t> &queue=tokenQueue(sid);
    if(queue.empty())return 1;
    *f={};f->memory=new IOMemoryDescriptor;f->token=queue.front();
    queue.pop_front();f->noOutput=true;++native.loans;return 0;
  }
  if(ownsDirect&&!native.hold&&!f->memory){
    native.armed=false;*f={};f->fbdUs=nowUs();f->token=native.armedToken;f->index=1;
    if(!native.armedDirect&&native.fillRaw){
      native.fillRaw(*f);f->length=f->layout.bytes;f->cpu=native.raw.data();
      f->memory=IOMemoryDescriptor::over(uintptr_t(f->cpu),f->length);
    }else f->memory=new IOMemoryDescriptor;
    f->direct=native.armedDirect&&!native.noShow;f->noOutput=native.noShow;++native.loans;return 0;
  }
  return 1;
}
int piano_video_native_frame_release(uint32_t,pianovideo::native::Frame *f){
  assert(f->memory&&(native.routeTokens||native.loans==1));--native.loans;++native.releases;   // routed: two sessions may each hold one
  f->memory->release();*f={};return 0;
}
bool piano_video_native_direct(uint32_t,pianovideo::CopyReason *reason){
  if(reason)*reason=native.direct?CopyReason::None:CopyReason::ExplicitCopy;
  return native.direct;
}
pianovideo::CopyReason piano_video_native_direct_plan(uint32_t,uint64_t size,const uint64_t *offset,const uint64_t *stride,uint64_t *planeOffset,uint64_t *bytes){
  ++native.plans;
  if(offset[0]){
    // Padded test pool, including one copy-only surface. Use the production planner.
    const unsigned pitch=unsigned(stride[0]);
    assert(native.planScanlines||pitch==1920||pitch==3840||pitch==7680);
    const unsigned rows=native.planScanlines?native.planScanlines:pitch==1920?1088:2176;
    const pianovideo::session::DirectSurface v{size,{offset[0],offset[1]},{pitch,stride[1]}};
    const auto plan=pianovideo::session::directPlan(v,pitch,rows,(pitch*rows*3/2+4095)&~4095u);
    if(plan.reason!=CopyReason::None)return plan.reason;
    *planeOffset=plan.offset;*bytes=uint64_t(plan.pages)*4096;return CopyReason::None;
  }
  assert(offset[0]==0 && stride[0]==stride[1] && size==offset[1]*3/2);
  assert((stride[0]==320 && offset[1]==76800) || (stride[0]==3840 && offset[1]==3840*2160) || (stride[0]==7680 && offset[1]==7680*2160));   // 7680: the aerial's 10-bit x420
  if(native.plan)return CopyReason::Stride;
  *planeOffset=0;*bytes=4096;return CopyReason::None;
}
int piano_video_native_output_arm(uint32_t sid,uint64_t token,IOMemoryDescriptor *memory,uint32_t id,pianovideo::CopyReason *){
  // After the picture's submit, never twice, and its destination was fetched before it entered the hardware.
  // The AU may have gone in earlier (run-ahead): the arm is for the oldest submitted AU without an output, one slot at a time.
  assert(native.direct&&!native.armed&&native.formatReported());
  {std::lock_guard<std::mutex> l(native.orderMutex);assert(!native.unarmed.empty()&&native.unarmed.front()==token);
   native.unarmed.pop_front();native.armOrder.push_back(token);}
  ++native.arms;if(memory){assert(id>=69&&native.dbufAnswered);++native.armsDirect;}
  if(memory&&native.writeDirectPixels){
    Frame frame;
    native.fillRaw(frame);
    assert(!memory->prepare());
    auto *view=memory->createMappingInTask(kernel_task,0,kIOMapAnywhere);
    assert(view->getLength()>=native.raw.size());
    std::memcpy(reinterpret_cast<void *>(view->getVirtualAddress()),native.raw.data(),native.raw.size());
    view->release();
    assert(!memory->complete());
  }
  native.armedSid=sid;native.armedToken=token;native.armedDirect=memory!=nullptr;native.armed=true;return memory?0:1;
}
void piano_video_native_cancel(uint32_t){native.cancelled=true;}
int piano_video_native_close(uint32_t sid,bool *dmaStopped){
  assert((native.cancelled||native.prepareStatus||native.refusedPrepares||native.refusedLoad)&&!native.loans);   // a refused prepare closes without a cancel
  if(native.beforeClose)native.beforeClose();
  if(dmaStopped)*dmaStopped=native.dmaStopped;
  if(native.routeTokens)tokenQueue(sid).clear();
  ++native.closes;return native.closeStatus;
}
// K11 #32: the model has no live IRQ line, so the wait is exactly the old one-millisecond poll.
uint32_t piano_video_native_arm(void){return 0;}
bool piano_video_native_wait(uint32_t,uint32_t,bool){IOSleep(1);return false;}
void piano_video_native_wake(void){}
}

// A task as IOSurfaceRoot knows it: the surfaces it may see.
struct SurfaceTask {
  virtual ~SurfaceTask()=default;
  virtual surfacemodel::Surface *surface(uint32_t id)=0;
};
static const bool tasksSeeTheirOwn=[]{
  surfacemodel::find=[](task_t task,uint32_t id){return static_cast<SurfaceTask *>(task)->surface(id);};return true;}();

struct LookupGate {
  std::mutex mutex;
  std::condition_variable cv;
  bool entered=false,proceed=false,locked=false;
  unsigned held=0,released=0,locks=0,unlocks=0;
} lookup;
struct TestSurface {
  uint32_t width=320, height=240;
  uint32_t lookupID=69;
  bool pooled=false,tenBit=false,uhdPool=false;
  unsigned vpuBytes=0;   // not 0: every surface has the VPU's 8-bit layout from byte 4096 on, in an allocation of this size
  unsigned first()const{return vpuBytes?4096:uhdPool?(lookupID==70?512:4096):0;}
  unsigned lines()const{return vpuBytes||(uhdPool&&lookupID!=70)?(height+31)&~31u:height;}
  unsigned allocation()const{return vpuBytes?vpuBytes:first()+stride()*lines()*3/2;}
  unsigned stride()const{return vpuBytes?(width+127)&~127u:width*(tenBit?2:1);}
  std::map<uint32_t,std::vector<uint8_t>> pixels;
  std::map<uint32_t,surfacemodel::Surface> kernel;
  TestSurface() = default;
  TestSurface(uint32_t w,uint32_t h) : width(w), height(h) {}
  surfacemodel::Surface *find(uint32_t id) {
    std::unique_lock<std::mutex> l(lookup.mutex);
    if(!pooled&&id!=lookupID)return nullptr;
    lookup.entered=true;lookup.cv.notify_all();
    assert(lookup.cv.wait_for(l,std::chrono::seconds(3),[]{return lookup.proceed;}));
    lookupID=id;
    if(pooled)pixels[id].resize(allocation());
    auto &s=kernel[id];
    s.back(pooled?pixels.at(id).data():reinterpret_cast<void *>(0x10000),allocation());   // not pooled: never mapped
    s.layout.format=tenBit?cc("x420"):cc("420v");s.layout.planes=2;
    s.layout.plane[0]={width,height,first(),stride()};
    s.layout.plane[1]={width/2,height/2,first()+stride()*lines(),stride()};
    s.step=[](surfacemodel::Step step){
      using surfacemodel::Step;
      std::lock_guard<std::mutex> l(lookup.mutex);
      if(step==Step::Lookup){assert(!lookup.held);++lookup.held;}
      else if(step==Step::Lock){assert(lookup.held==1&&!lookup.locked);lookup.locked=true;++lookup.locks;}
      else if(step==Step::Unlock){assert(lookup.locked);lookup.locked=false;++lookup.unlocks;}
      else if(step==Step::Release){assert(lookup.held==1&&!lookup.locked);--lookup.held;++lookup.released;}
      else std::abort();
    };
    return &s;
  }
};

struct WorkerSleepGate {
  std::mutex mutex;
  std::condition_variable cv;
  bool waiting=false,resumed=false;
  void pause(){
    std::unique_lock<std::mutex> lock(mutex);waiting=true;cv.notify_one();
    assert(cv.wait_for(lock,std::chrono::seconds(3),[&]{return resumed;}));
  }
  void wait(){
    std::unique_lock<std::mutex> lock(mutex);
    assert(cv.wait_for(lock,std::chrono::seconds(3),[&]{return waiting;}));
  }
  void resume(){std::lock_guard<std::mutex> lock(mutex);resumed=true;cv.notify_one();}
};

struct Harness : SurfaceTask {
  std::mutex queueMutex,selector;
  std::condition_variable cv;
  std::deque<std::vector<uint8_t>> messages;
  Client *client=nullptr;
  std::unique_ptr<TestSurface> surfaces;   // null: this task sees no surface
  std::map<uint64_t,unsigned> completions;
  std::set<uint64_t> syncTokens;   // submitted without the asynchronous bit, or by a client whose calls are all synchronous
  std::map<uint64_t,int> invalidateReplies;
  std::vector<Header> terminalHeaders;
  unsigned pending=0,admissions=0,images=0,errors=0,dinvReplies=0,dfinReplies=0,originalErrors=0;
  unsigned dbufs=0,empties=0;
  bool allowEmpty=false,distinctSurfaces=false;
  int dbufError=0;
  std::vector<uint64_t> emitOrder;
  Header lastImageAck{};
  int dinvStatus=999,dfinStatus=999;
  bool target=true,invalidating=false,holdAck=false,dropAck=false,failSend=false;
  // Row 66: synchronous originals (the aerials client's session). An image Demt then carries ,inf 0.
  bool syncOriginals=false;
  uint32_t dropMessageType=0;
  bool failNextTile=false;
  uint64_t epoch=20;
  std::thread workerThread;
  // Video multi-session (d, c): every live decoder of a client starts its own worker; each start parks its thread in
  // *joinTarget (workerThread for the first, secondWorker for the second, extraWorker for the third and fourth).
  // twoLive: a wire message may belong to any live decoder.
  std::thread secondWorker;
  std::thread extraWorker[2];   // the third and fourth live decoders (the four-live same-client case)
  std::thread *joinTarget=&workerThread;
  bool twoLive=false;
  explicit Harness(bool createSession=true, vtclient::Identity identity={}){
    client=static_cast<Client *>(droidvm_vthost_client_open(this,enqueue,static_cast<SurfaceTask *>(this),1,identity));assert(client);
    if(createSession)create();
  }
  ~Harness() override {assert(!workerThread.joinable()&&!secondWorker.joinable()&&
    !extraWorker[0].joinable()&&!extraWorker[1].joinable());droidvm_vthost_client_close(client);}
  Session *session(){return client->live[0];}
  void serve(TestSurface *t){surfaces.reset(t);}
  surfacemodel::Surface *surface(uint32_t id) override {return surfaces?surfaces->find(id):nullptr;}
  static bool enqueue(void *p,const uint8_t *b,uint32_t n){
    auto &h=*static_cast<Harness *>(p);Header header;assert(vtwire::header(b,n,header));
    if(h.failSend&&header.type==cc("Demt"))return false;
    if(h.dropMessageType==header.type)return false;
    if(header.type==cc("TDem")&&h.failNextTile){h.failNextTile=false;return false;}
    std::lock_guard<std::mutex> l(h.queueMutex);h.messages.emplace_back(b,b+n);h.cv.notify_all();return true;
  }
  int ingress(const uint8_t *b,uint32_t n){
    // Models Apple's global send mutex and the UC's selector lock. The real
    // dinv handler must return without waiting for worker/guest reentry.
    std::lock_guard<std::mutex> l(selector);return droidvm_vthost_message(client,b,n,nullptr,0);
  }
  int ingress(const Writer &w,const uint8_t *b){return ingress(b,w.size());}
  void requestType(uint32_t type,uint64_t id){
    uint8_t b[128];Writer w(b,sizeof b);w.header(type,FlagRequest,session()->uuid,id);assert(!ingress(w,b));
  }
  int createDecoder(){
    uint8_t b[128],uuid[16]={};std::memcpy(uuid,&epoch,sizeof epoch);Writer w(b,sizeof b);
    w.header(cc("+dec"),FlagRequest,uuid,1);w.s32(cc(",cod"),int32_t(cc("avc1")));return ingress(w,b);
  }
  int createDecoder(uint32_t codec){
    uint8_t b[128],uuid[16]={};std::memcpy(uuid,&epoch,sizeof epoch);Writer w(b,sizeof b);
    w.header(cc("+dec"),FlagRequest,uuid,1);w.s32(cc(",cod"),int32_t(codec));return ingress(w,b);
  }
  // The dcap ,cod query; the answer is the reply this call enqueues.
  void codecQuery(uint32_t codec,uint64_t id=10){
    uint8_t b[128],uuid[16]={};Writer w(b,sizeof b);
    w.header(cc("dcap"),FlagRequest,uuid,id);w.s32(cc(",cod"),int32_t(codec));w.u32(cc(",ver"),6);
    assert(!ingress(w,b));
  }
  // dsta for a stub fourcc: a bare image description (86-byte header, no configuration atom).
  int startStub(uint32_t codec,uint32_t width,uint32_t height){
    uint8_t b[256]={};Writer w(b,sizeof b);w.header(cc("dsta"),FlagRequest,session()->uuid,2);
    uint8_t *p=b+w.size(),*d=p+16;
    constexpr uint32_t bytes=86;
    put32(p,16+bytes);put32(p+4,cc("para"));put32(p+8,cc(",fds"));put32(p+12,cc("=fds"));
    put32(d,bytes);put32(d+4,codec);
    d[32]=uint8_t(width>>8);d[33]=uint8_t(width);d[34]=uint8_t(height>>8);d[35]=uint8_t(height);
    return ingress(b,uint32_t(w.size()+16+bytes));
  }
  // dsta for the native vp09 lane: a profile-0 8-bit limited-range 4:2:0 vpcC v1 (level 21) beside the dimensions.
  int startVp9(uint32_t width,uint32_t height,uint32_t profile=0,uint32_t depth=8,uint32_t levelByte=21,
               uint32_t request=cc("dsta")){
    uint8_t b[256]={};Writer w(b,sizeof b);w.header(request,FlagRequest,session()->uuid,2);
    uint8_t *p=b+w.size(),*d=p+16;
    const uint8_t vpcc[12]={1,0,0,0,uint8_t(profile),uint8_t(levelByte),uint8_t(depth<<4|2),1,1,1,0,0};
    constexpr uint32_t extBytes=8+sizeof vpcc,bytes=86+extBytes;
    put32(p,16+bytes);put32(p+4,cc("para"));put32(p+8,cc(",fds"));put32(p+12,cc("=fds"));
    put32(d,bytes);put32(d+4,cc("vp09"));
    d[32]=uint8_t(width>>8);d[33]=uint8_t(width);d[34]=uint8_t(height>>8);d[35]=uint8_t(height);
    put32(d+86,extBytes);put32(d+90,cc("vpcC"));std::memcpy(d+94,vpcc,sizeof vpcc);
    assert(!kernelThreadJoinTarget);kernelThreadJoinTarget=joinTarget;
    const int rc=ingress(b,uint32_t(w.size()+16+bytes));
    kernelThreadJoinTarget=nullptr;return rc;
  }

  // dsta for the native av01 lane: a Main-0 8-bit 4:2:0 main-tier av1C v1 (level byte) beside the dimensions.
  int startAv1(uint32_t width,uint32_t height,uint32_t level=12,uint32_t csp=0xc){
    uint8_t b[256]={0};Writer w(b,sizeof b);w.header(cc("dsta"),FlagRequest,session()->uuid,2);
    uint8_t *p=b+w.size(),*d=p+16;
    const uint8_t av1c[4]={0x81,uint8_t(level&31),uint8_t(csp),0};
    constexpr uint32_t extBytes=8+4,bytes=86+extBytes;
    put32(p,16+bytes);put32(p+4,cc("para"));put32(p+8,cc(",fds"));put32(p+12,cc("=fds"));
    put32(d,bytes);put32(d+4,cc("av01"));
    d[32]=uint8_t(width>>8);d[33]=uint8_t(width);d[34]=uint8_t(height>>8);d[35]=uint8_t(height);
    put32(d+86,extBytes);put32(d+90,cc("av1C"));std::memcpy(d+94,av1c,sizeof av1c);
    assert(!kernelThreadJoinTarget);kernelThreadJoinTarget=joinTarget;
    const int rc=ingress(b,uint32_t(w.size()+16+bytes));
    kernelThreadJoinTarget=nullptr;return rc;
  }
  static void avcConfig(uint8_t (&avcc)[38]){
    const uint8_t prefix[]={1,66,0xc0,13,0xff,0xe1,0,22};
    std::memset(avcc,0,sizeof avcc);std::memcpy(avcc,prefix,sizeof prefix);
    const auto *au=pianovideo::session::kAccessUnit;
    std::memcpy(avcc+8,au+4,22);
    avcc[30]=1;avcc[32]=5;std::memcpy(avcc+33,au+30,5);
  }
  void create(){
    assert(!createDecoder());
    auto *s=session();assert(s);s->started=true;s->native=0x56360020+uint32_t(epoch-20);
    // Video multi-session (d): a started session is a live holder, as every startNative leaves one.
    assert(holdNative(s));
    uint8_t avcc[38];avcConfig(avcc);
    assert(pianovideo::codec::parseAvc(avcc,sizeof avcc,s->config));
  }
  int startDecoder(){
    uint8_t avcc[38];avcConfig(avcc);
    return startAvc(320,240,avcc,sizeof avcc);
  }
  // `uuid`: the decoder to start, when it is not the client's first live one (video multi-session (d)).
  int startAvc(unsigned width,unsigned height,const uint8_t *avcc,unsigned configBytes,bool hevc=false,uint32_t request=cc("dsta"),
               const uint8_t *uuid=nullptr,uint32_t hevcTag=cc("hvc1")){
    uint8_t b[512]={};
    Writer w(b,sizeof b);w.header(request,FlagRequest,uuid?uuid:session()->uuid,2);
    uint8_t *p=b+w.size(),*d=p+16;
    const uint32_t bytes=86+8+configBytes;
    assert(w.size()+16+bytes<=sizeof b);
    put32(p,16+bytes);put32(p+4,cc("para"));put32(p+8,cc(",fds"));put32(p+12,cc("=fds"));
    put32(d,bytes);put32(d+4,hevc?hevcTag:cc("avc1"));put32(d+32,width<<16|height);
    put32(d+86,8+configBytes);put32(d+90,hevc?cc("hvcC"):cc("avcC"));std::memcpy(d+94,avcc,configBytes);
    assert(!kernelThreadJoinTarget);kernelThreadJoinTarget=joinTarget;
    const int rc=ingress(b,uint32_t(w.size()+16+bytes));
    kernelThreadJoinTarget=nullptr;return rc;
  }
  void removeUuid(const uint8_t *uuid){
    std::lock_guard<std::mutex> l(selector);droidvm_vthost_uuid_removed(client,uuid);
  }
  void closeClient(){
    std::lock_guard<std::mutex> l(selector);droidvm_vthost_client_close(std::exchange(client,nullptr));
  }
  uint64_t token(unsigned i)const{return (epoch<<32)|i;}
  // sizeDelta shifts the ssiz value off the sdat length (nonzero must be refused);
  // timingBytes sets the stia atom size (only 72 is byte-exact).
  int submitFrame(const uint8_t *uuid,uint64_t t,unsigned i,uint32_t flags=9,unsigned sizeDelta=0,unsigned timingBytes=72){
    uint8_t b[512];Writer w(b,sizeof b);
    w.header(cc("dfrm"),FlagRequest,uuid,100+i);w.s64(cc(",frm"),int64_t(t));w.u32(cc(",dfl"),flags);
    auto writeAtom=[](uint8_t *at,uint32_t type,uint32_t bytes){put32(at,bytes);put32(at+4,type);};
    uint8_t *para=b+w.size(),*sample=para+16,*out=sample+8;
    auto append=[&](uint32_t type,const void *data,uint32_t bytes){
      writeAtom(out,type,8+bytes);std::memcpy(out+8,data,bytes);out+=8+bytes;
    };
    const uint32_t count=1,bytes=252;
    uint8_t timing[72]={};timing[32]=timing[36]=1;
    uint8_t avc[bytes];put32(avc,bytes-4);
    std::memcpy(avc+4,pianovideo::session::kAccessUnit+38,bytes-4);
    const uint32_t ssiz=bytes+sizeDelta;
    append(cc("nsmp"),&count,sizeof count);append(cc("ssiz"),&ssiz,sizeof ssiz);
    append(cc("stia"),timing,timingBytes);append(cc("sdat"),avc,sizeof avc);
    writeAtom(sample,cc("sbuf"),uint32_t(out-sample));writeAtom(para,cc("para"),uint32_t(out-para));
    put32(para+8,cc(",sbf"));put32(para+12,cc("=sbf"));
    stubAdmissionHash=true;
    const int rc=ingress(b,uint32_t(out-b));
    stubAdmissionHash=false;
    if(!rc)track(t,flags);
    return rc;
  }
  // The VP9 lane's sample: one whole key frame, walked through the byte-0 prefix only.
  int submitFrameVp9(const uint8_t *uuid,uint64_t t,unsigned i,uint32_t flags=9){
    uint8_t b[512];Writer w(b,sizeof b);
    w.header(cc("dfrm"),FlagRequest,uuid,100+i);w.s64(cc(",frm"),int64_t(t));w.u32(cc(",dfl"),flags);
    auto writeAtom=[](uint8_t *at,uint32_t type,uint32_t bytes){put32(at,bytes);put32(at+4,type);};
    uint8_t *para=b+w.size(),*sample=para+16,*out=sample+8;
    auto append=[&](uint32_t type,const void *data,uint32_t bytes){
      writeAtom(out,type,8+bytes);std::memcpy(out+8,data,bytes);out+=8+bytes;
    };
    const uint32_t count=1,bytes=32;
    uint8_t timing[72]={};timing[32]=timing[36]=1;
    uint8_t vp9[bytes]={};vp9[0]=0x82;vp9[1]=0x49;vp9[2]=0x83;vp9[3]=0x42;
    append(cc("nsmp"),&count,sizeof count);append(cc("ssiz"),&bytes,sizeof bytes);
    append(cc("stia"),timing,sizeof timing);append(cc("sdat"),vp9,sizeof vp9);
    writeAtom(sample,cc("sbuf"),uint32_t(out-sample));writeAtom(para,cc("para"),uint32_t(out-para));
    put32(para+8,cc(",sbf"));put32(para+12,cc("=sbf"));
    stubAdmissionHash=true;
    const int rc=ingress(b,uint32_t(out-b));
    stubAdmissionHash=false;
    if(!rc)track(t,flags);
    return rc;
  }

  // The AV1 lane's sample: one complete temporal unit (TD, SEQ profile 0, FRAME key), OBU headers only.
  int submitFrameAv1(const uint8_t *uuid,uint64_t t,unsigned i,uint32_t flags=9){
    uint8_t b[512];Writer w(b,sizeof b);
    w.header(cc("dfrm"),FlagRequest,uuid,100+i);w.s64(cc(",frm"),int64_t(t));w.u32(cc(",dfl"),flags);
    auto writeAtom=[](uint8_t *at,uint32_t type,uint32_t bytes){put32(at,bytes);put32(at+4,type);};
    uint8_t *para=b+w.size(),*sample=para+16,*out=sample+8;
    auto append=[&](uint32_t type,const void *data,uint32_t bytes){
      writeAtom(out,type,8+bytes);std::memcpy(out+8,data,bytes);out+=8+bytes;
    };
    const uint32_t count=1,bytes=11;
    uint8_t timing[72]={0};timing[32]=timing[36]=1;
    const uint8_t tu[11]={0x12,0x00,0x0a,0x03,0x00,1,2,0x32,0x02,0x00,9};
    append(cc("nsmp"),&count,sizeof count);append(cc("ssiz"),&bytes,sizeof bytes);
    append(cc("stia"),timing,sizeof timing);append(cc("sdat"),tu,sizeof tu);
    writeAtom(sample,cc("sbuf"),uint32_t(out-sample));writeAtom(para,cc("para"),uint32_t(out-para));
    put32(para+8,cc(",sbf"));put32(para+12,cc("=sbf"));
    stubAdmissionHash=true;
    const int rc=ingress(b,uint32_t(out-b));
    stubAdmissionHash=false;
    if(!rc)track(t,flags);
    return rc;
  }
  // IINA.md: FFmpeg/mpv (libavcodec videotoolbox) build every sample buffer with 0 size and
  // 0 timing entries, so Apple's serializer sends nsmp+sdat only — no ssiz, no stia.
  int submitFrameNoTable(const uint8_t *uuid,uint64_t t,unsigned i,uint32_t flags=9){
    uint8_t b[512];Writer w(b,sizeof b);
    w.header(cc("dfrm"),FlagRequest,uuid,100+i);w.s64(cc(",frm"),int64_t(t));w.u32(cc(",dfl"),flags);
    auto writeAtom=[](uint8_t *at,uint32_t type,uint32_t bytes){put32(at,bytes);put32(at+4,type);};
    uint8_t *para=b+w.size(),*sample=para+16,*out=sample+8;
    auto append=[&](uint32_t type,const void *data,uint32_t bytes){
      writeAtom(out,type,8+bytes);std::memcpy(out+8,data,bytes);out+=8+bytes;
    };
    const uint32_t count=1,bytes=252;
    uint8_t avc[bytes];put32(avc,bytes-4);
    std::memcpy(avc+4,pianovideo::session::kAccessUnit+38,bytes-4);
    append(cc("nsmp"),&count,sizeof count);append(cc("sdat"),avc,sizeof avc);
    writeAtom(sample,cc("sbuf"),uint32_t(out-sample));writeAtom(para,cc("para"),uint32_t(out-para));
    put32(para+8,cc(",sbf"));put32(para+12,cc("=sbf"));
    stubAdmissionHash=true;
    const int rc=ingress(b,uint32_t(out-b));
    stubAdmissionHash=false;
    if(!rc)track(t,flags);
    return rc;
  }
  // G16 (au4mCases): the same dfrm layout carrying a caller-sized length-prefixed AU (a realistic 1.4 MiB IDR).
  int submitLargeFrame(const uint8_t *uuid,uint64_t t,unsigned i,const std::vector<uint8_t> &au,uint32_t flags=9,int64_t pts=0,int32_t scale=1,int64_t duration=0){
    std::vector<uint8_t> b(256+au.size());
    Writer w(b.data(),uint32_t(b.size()));
    w.header(cc("dfrm"),FlagRequest,uuid,100+i);w.s64(cc(",frm"),int64_t(t));w.u32(cc(",dfl"),flags);
    auto writeAtom=[](uint8_t *at,uint32_t type,uint32_t bytes){put32(at,bytes);put32(at+4,type);};
    uint8_t *para=b.data()+w.size(),*sample=para+16,*out=sample+8;
    auto append=[&](uint32_t type,const void *data,uint32_t bytes){
      writeAtom(out,type,8+bytes);std::memcpy(out+8,data,bytes);out+=8+bytes;
    };
    const uint32_t count=1,bytes=uint32_t(au.size());
    uint8_t timing[72]={};
    if(duration){std::memcpy(timing,&duration,8);std::memcpy(timing+8,&scale,4);timing[12]=1;}
    std::memcpy(timing+24,&pts,8);std::memcpy(timing+32,&scale,4);timing[36]=1;
    append(cc("nsmp"),&count,sizeof count);append(cc("ssiz"),&bytes,sizeof bytes);
    append(cc("stia"),timing,sizeof timing);append(cc("sdat"),au.data(),uint32_t(au.size()));
    writeAtom(sample,cc("sbuf"),uint32_t(out-sample));writeAtom(para,cc("para"),uint32_t(out-para));
    put32(para+8,cc(",sbf"));put32(para+12,cc("=sbf"));
    stubAdmissionHash=true;
    const int rc=ingress(b.data(),uint32_t(out-b.data()));
    stubAdmissionHash=false;
    if(!rc)track(t,flags);
    return rc;
  }
  void track(uint64_t t,uint32_t flags){
    assert(completions.emplace(t,0).second);++pending;
    if(!(flags&1)||(client->live[0]&&client->live[0]->syncCompletion))syncTokens.insert(t);
  }
  void admit(unsigned i,uint32_t flags=9,bool held=false){
    auto *s=session();IOLockLock(s->lock);auto *f=s->frames.accept(token(i),flags,false);assert(f);
    f->completion.begin(flags,100+i,nowMs());track(token(i),flags);
    if(flags&1){if(held){auto &in=s->inputs[unsigned(f-s->frames.frames)];in.reply=100+i;in.deadline=nowMs()+900;}
      else assert(answerAdmission(s,*f,100+i));}
    IOLockUnlock(s->lock);
  }
  int acknowledge(const Header &h,int error=0){
    uint8_t b[128];Writer w(b,sizeof b);w.header(h.type,FlagGuestReply,h.uuid,h.request);
    if(error!=INT32_MAX)w.s32(cc(",err"),error);return ingress(w,b);
  }
  bool pump(bool wait=true,int ackError=0){
    std::vector<uint8_t> b;
    {std::unique_lock<std::mutex> l(queueMutex);
      if(wait)assert(cv.wait_for(l,std::chrono::seconds(3),[&]{return !messages.empty();}));
      if(messages.empty())return false;b=std::move(messages.front());messages.pop_front();}
    Header h;assert(header(b.data(),uint32_t(b.size()),h));
    if(h.type==cc("Dbuf")){
      // Direct output asks for the destination while the picture is only pending: answer as the guest's pool would.
      int64_t t=0;assert(h.flags==FlagHostRequest&&paramS64(b.data(),uint32_t(b.size()),cc(",frm"),t));
      assert(completions.count(uint64_t(t))&&!completions[uint64_t(t)]);++dbufs;
      uint8_t r[128];Writer w(r,sizeof r);w.header(h.type,FlagGuestReply,h.uuid,h.request);
      const uint8_t uuid[16]={uint8_t(dbufs),0x44};const uint32_t ids[1]={distinctSurfaces?69+(dbufs-1)%4:69};
      w.s32(cc(",err"),dbufError);if(!dbufError)w.uuid(cc(",uui"),uuid);
      native.dbufAnswered=true;
      std::lock_guard<std::mutex> l(selector);
      assert(!droidvm_vthost_message(client,r,w.size(),dbufError?nullptr:ids,dbufError?0:1));return true;
    }
    int32_t status=0;assert(paramS32(b.data(),uint32_t(b.size()),cc(",err"),status));
    Param emptyProbe;
    if(h.type==cc("Demt")&&allowEmpty&&!invalidating&&(status||!param(b.data(),uint32_t(b.size()),cc(",uui"),emptyProbe))){
      // A picture without an image (do-not-output, firmware NOSHOW) or with a failed destination: completed once, no UUID.
      int64_t t=0;assert(paramS64(b.data(),uint32_t(b.size()),cc(",frm"),t));
      assert(completions.count(uint64_t(t))&&completions[uint64_t(t)]++==0&&pending);--pending;++empties;
      if(status)++errors;
      assert(!acknowledge(h));return true;
    }
    if(h.type==cc("Demt")){
      int64_t t=0;int32_t flags=0;Param uuid;
      assert(h.flags==FlagHostRequest&&paramS64(b.data(),uint32_t(b.size()),cc(",frm"),t));
      assert(paramS32(b.data(),uint32_t(b.size()),cc(",inf"),flags));
      emitOrder.push_back(uint64_t(t));
      const bool image=param(b.data(),uint32_t(b.size()),cc(",uui"),uuid);
      assert((twoLive?findSession(client,h.uuid)!=nullptr:!std::memcmp(h.uuid,session()->uuid,16))&&(uint64_t(t)>>32)==epoch);
      assert(target&&completions.count(uint64_t(t))&&completions[uint64_t(t)]++==0&&pending);--pending;
      if(status){
        assert(invalidating&&status==kDecodeError&&flags==(syncTokens.count(uint64_t(t))?2:3)&&!image&&b.size()==112);
        assert(native.cancelled&&native.closes&&!native.loans);
        {std::lock_guard<std::mutex> l(lookup.mutex);assert(!lookup.held);}
        ++errors;terminalHeaders.push_back(h);
      }else{assert(!invalidating&&image&&(flags==1||(syncOriginals&&!flags)));lastImageAck=h;++images;}
      if(holdAck||dropAck)return true;
      assert(!acknowledge(h,ackError));
    }else if(h.type==cc("dinv")){
      assert(h.flags==FlagReply);++dinvReplies;dinvStatus=status;
      assert(invalidateReplies.emplace(h.request,status).second);
      if(!status)assert(!pending);
      if(status!=kBadState)target=false; // A duplicate reply does not own the callback target.
    }else if(h.type==cc("dfin")){++dfinReplies;dfinStatus=status;}
    else if(h.type==cc("dfrm")){
      assert(h.flags==FlagReply&&(twoLive?findSession(client,h.uuid)!=nullptr:!std::memcmp(h.uuid,session()->uuid,16))&&h.request>100);
      if(status){
        // VideoToolbox 27.3: an error in a dfrm reply ends the DecodeFrame call and nothing else. The picture stays
        // outstanding until its Demt (docs/drivers/video-hevc-cancel.md), so the Demt has to be there first.
        assert(status==kDecodeError);
        const auto t=token(unsigned(h.request-100));assert(completions.count(t));
        assert(syncTokens.count(t)&&completions[t]==1);
        ++originalErrors;
      }else ++admissions;
    }
    return true;
  }
  void drain(){while(pump(false)){};}
  void prime(unsigned i){
    admit(i);auto *s=session();s->current=s->currentAccepted=true;s->currentToken=token(i);
    const uint8_t uuid[16]={1};emitFrame(s,0,uuid);drain();
    IOLockLock(s->lock);assert(s->frames.find(token(i))->completion.ack());IOLockUnlock(s->lock);settleCurrent(s);
  }
  void boundary(bool midLookup){
    native.reset();{std::lock_guard<std::mutex> l(lookup.mutex);lookup.entered=lookup.proceed=false;lookup.held=lookup.released=0;}
    for(unsigned i=1;i<=4;++i)prime(i);
    for(unsigned i=5;i<=8;++i)admit(i);
    auto *s=session();assert(s->frames.accepted==8&&s->frames.pending==4&&images==4&&pending==4);
    for(unsigned i=5;i<=7;++i)s->frames.find(token(i))->phase=pianovideo::stream::Phase::Submitted;
    // Token 8 is accepted/published but still queued in software, never ETBed.
    auto *f=s->frames.find(token(8));auto &in=s->inputs[unsigned(f-s->frames.frames)];
    in.storage=client->samples.sample(64);assert(in.storage.data());in.size=64;
    if(midLookup){
      serve(new TestSurface);s->current=s->currentAccepted=true;s->currentToken=token(5);
      s->frames.find(token(5))->phase=pianovideo::stream::Phase::Delivering;
      s->frame.memory=new IOMemoryDescriptor;s->frame.token=token(5);native.loans=1;
      assert(s->guest.begin(s->client->takeRequest(),cc("Dbuf"),nowMs()));
      assert(s->guest.reply(s->guest.request,cc("Dbuf")));s->replyError=0;s->replyHasSurface=true;s->replySurfaceID=69;
    }
  }
  void launch(){auto *s=session();s->workerRunning=true;workerThread=std::thread([s]{worker(s,0);});}
  void invalidate(bool midLookup){
    if(midLookup){launch();std::unique_lock<std::mutex> l(lookup.mutex);assert(lookup.cv.wait_for(l,std::chrono::seconds(3),[]{return lookup.entered;}));}
    invalidating=true;holdAck=true;
    if(!midLookup)session()->workerRunning=true; // queue dinv before worker runs
    requestType(cc("dinv"),115);assert(!dinvReplies);
    const uint8_t lateUuid[16]={1};emitFrame(session(),0,lateUuid); // fenced even during Dbuf
    // The selector is available even while invalidate is waiting on the guest.
    assert(selector.try_lock());selector.unlock();
    if(midLookup){std::lock_guard<std::mutex> l(lookup.mutex);lookup.proceed=true;lookup.cv.notify_all();}
    else workerThread=std::thread([this]{worker(session(),0);});
    while(terminalHeaders.empty())pump();
    drain();assert(!dinvReplies);holdAck=false;
    assert(!acknowledge(terminalHeaders.front()));
    while(!dinvReplies)pump();workerThread.join();drain();
    assert(dinvStatus==0&&!pending&&errors==4&&native.submits==0&&native.closes==1);
    assert(!session()->workerRunning&&session()->frames.pending==0&&session()->frames.cancelled==4);
    for(const auto &[t,n]:completions){(void)t;assert(n==1);}
    assert(acknowledge(terminalHeaders.front())==-1); // duplicate cannot re-retire
    requestType(cc("dfin"),116);drain();assert(dfinStatus==kBadState);
    requestType(cc("dinv"),117);drain();assert(dinvReplies==2&&errors==4); // repeat is idempotent
    if(midLookup){std::lock_guard<std::mutex> l(lookup.mutex);assert(lookup.released==1&&native.releases==1);}
  }
  void reopen(){
    const Header old=terminalHeaders.front();nextEpoch(118);
    assert(acknowledge(old)==-1);const unsigned before=images;prime(1);assert(images==before+1&&!pending);
    invalidating=true;session()->workerRunning=true;requestType(cc("dinv"),119);
    workerThread=std::thread([this]{worker(session(),0);});const unsigned beforeReplies=dinvReplies;
    while(dinvReplies==beforeReplies)pump();workerThread.join();assert(dinvStatus==0&&!pending);
  }
  void nextEpoch(uint64_t closeRequest){
    requestType(cc("-dec"),closeRequest);assert(!client->live[0]);
    ++epoch;target=true;invalidating=false;holdAck=false;native.reset();create();drain();
  }
};

static void samplePoolCases(){
  SamplePool pool;
  assert(pool.ready());
  std::vector<SamplePool::Lease> samples;
  for(unsigned i=0;i<SamplePool::SampleSlots;++i){
    auto lease=pool.sample(257);
    assert(lease.data());
    for(const auto &other:samples)assert(lease.data()!=other.data());
    lease.data()[0]=uint8_t(i);
    samples.push_back(std::move(lease));
    assert(!lease.data());
  }
  assert(!pool.sample(1).data());
  auto snapshot=pool.snapshot(4096);
  assert(snapshot.data()&&!pool.snapshot(1).data());
  auto *wire=snapshot.data();
  snapshot.reset();
  assert(pool.snapshot(500).data()==wire);
  pool.trimSamples();
  for(unsigned i=0;i<samples.size();++i)assert(samples[i].data()[0]==uint8_t(i));
  auto *first=samples[0].data();
  samples[0].reset();
  samples[0].reset();
  auto recycled=pool.sample(217);
  assert(recycled.data()==first&&!pool.sample(1).data());
  assert(!pool.sample(contract::kMaxAuBytes+1).data());
  std::puts("VT sample pool PASS: exclusive leases, reuse, full queue with reserved snapshot, trim with outstanding samples");
}

static void epochCases(){
  using pianovideo::stream::Credits;
  using pianovideo::stream::Phase;
  using pianovideo::stream::PublishedWindow;
  Harness h;native.reset();h.drain();
  auto beginInvalidate=[&](uint64_t id){
    h.invalidating=true;
    if(!h.workerThread.joinable())h.session()->workerRunning=true;
    h.requestType(cc("dinv"),id);
    assert(!h.invalidateReplies.count(id));
  };
  auto finishInvalidate=[&](uint64_t id,unsigned submitted=0){
    while(!h.invalidateReplies.count(id))h.pump();
    h.workerThread.join();h.drain();
    assert(h.invalidateReplies.at(id)==0&&!h.pending&&native.cancelled&&native.closes==1&&native.accepted==submitted);
    auto *s=h.session();assert(!s->workerRunning&&!s->native&&!s->frames.pending&&!s->guest.type);
    for(const auto &in:s->inputs)assert(!in.storage.data()&&!in.reply&&!in.deadline);
  };

  beginInvalidate(200);h.launch();finishInvalidate(200);
  assert(!h.errors&&!h.originalErrors&&!h.session()->frames.cancelled);

  h.nextEpoch(201);
  auto *s=h.session();
  for(unsigned i=1;i<=Credits;++i)assert(!h.submitFrame(s->uuid,h.token(i),i));
  h.drain();
  assert(s->frames.pending==Credits&&s->frames.highWater==Credits&&s->frames.published()==PublishedWindow&&h.admissions==PublishedWindow);
  assert(h.submitFrame(s->uuid,h.token(Credits+1),Credits+1)==kBadState);
  assert(s->frames.accepted==Credits&&h.pending==Credits);
  WorkerSleepGate gate;
  native.submitLimit=2;
  s->workerRunning=true;
  h.workerThread=std::thread([&]{
    beforeKernelSleep=[&]{if(native.accepted==2)gate.pause();};
    worker(s,0);
  });
  gate.wait();
  for(unsigned i=1;i<=2;++i){
    auto *record=s->frames.find(h.token(i));assert(record&&record->phase==Phase::Submitted);
    assert(!s->inputs[unsigned(record-s->frames.frames)].storage.data());
  }
  h.holdAck=true;
  beginInvalidate(202);h.requestType(cc("dinv"),203);h.drain();
  assert(h.invalidateReplies.at(203)==kBadState&&h.target&&s->invalidateRequest==202);
  gate.resume();while(h.terminalHeaders.empty())h.pump();
  const Header old=h.terminalHeaders.front();
  assert(!h.invalidateReplies.count(202)&&h.admissions==Credits&&!h.originalErrors&&h.pending==Credits-1);
  h.holdAck=false;assert(!h.acknowledge(old));finishInvalidate(202,2);
  assert(h.errors==Credits&&s->frames.cancelled==Credits);
  for(unsigned i=1;i<=Credits;++i)assert(h.completions.at(h.token(i))==1);
  const uint64_t oldToken=h.token(1);

  h.nextEpoch(204);s=h.session();
  assert(!s->frames.accepted&&!s->frames.find(oldToken));
  assert(h.submitFrame(old.uuid,oldToken,1)==kBadState);
  assert(!h.submitFrame(s->uuid,h.token(1),1));h.drain();
  assert(s->frames.accepted==1&&s->frames.pending==1&&h.pending==1&&h.admissions==Credits+1&&!s->frames.find(oldToken));
  h.holdAck=true;beginInvalidate(205);h.launch();
  while(h.terminalHeaders.size()==Credits)h.pump();
  const Header fresh=h.terminalHeaders.back();
    assert(old.request<fresh.request&&std::memcmp(old.uuid,fresh.uuid,16));
  assert(h.acknowledge(old)==-1);
  IOLockLock(s->lock);assert(s->guest.matches(fresh.request,fresh.type));IOLockUnlock(s->lock);
  assert(!h.invalidateReplies.count(205));
  h.holdAck=false;assert(!h.acknowledge(fresh));finishInvalidate(205);
  assert(h.errors==Credits+1&&s->frames.cancelled==1&&h.completions.at(h.token(1))==1);
}

static void sameUuidEpochCase(){
  Harness h;h.drain();
  const auto sendFrame=[&] {
    auto *s=h.session();s->native=0;s->current=true;s->currentToken=h.token(1);
    emitFrame(s,kDecodeError);
    Header reply={cc("Demt"),FlagGuestReply,{},s->guest.request};
    std::memcpy(reply.uuid,s->uuid,16);
    assert(reply.request);
    return reply;
  };
  const Header old=sendFrame();
  assert(!h.acknowledge(old));
  h.requestType(cc("-dec"),120);h.create();
  const Header fresh=sendFrame();
  assert(h.acknowledge(old)==-1);
  assert(!h.acknowledge(fresh));
}

// One client of the service, two of its decoders. Closing the first leaves nothing of the task behind and takes nothing
// from it: the second decoder still gets the task's surfaces, and the first can fetch them again.
static void siblingSurfaceLifetimeCase(){
  {std::lock_guard<std::mutex> lock(lookup.mutex);lookup.proceed=true;lookup.held=lookup.released=0;}
  Harness h;h.serve(new TestSurface);
  Session sibling;
  sibling.client=h.client;
  sibling.config=h.session()->config;
  assert(lookupSurface(&sibling,69)&&lookup.held==1&&sibling.directSurface.id==0);
  releaseSurface(&sibling);
  assert(lookupSurface(h.session(),69)&&h.session()->target.layout.plane[0].width==320);
  // Invalidated with its destination held: the surface goes with the decoder.
  h.invalidating=true;h.session()->workerRunning=true;h.requestType(cc("dinv"),115);
  h.workerThread=std::thread([&]{worker(h.session(),0);});
  while(!h.dinvReplies)h.pump();
  h.workerThread.join();
  assert(!h.session()->target.surface&&!lookup.held&&lookup.released==2);
  assert(lookupSurface(&sibling,69));releaseSurface(&sibling);
  assert(lookupSurface(h.session(),69));releaseSurface(h.session());releaseSurface(h.session());
  assert(!lookup.held&&lookup.released==4&&sibling.surfaceOpens==2&&sibling.surfaceCloses==2);
  std::puts("VT sibling surface lifetime PASS: a decoder close drops its surface once and leaves the task's lookups to its peer");
}

// A picture goes only into a surface the client's own task may see. The surface ID of another task ends the session with
// one refusal line; that surface is never held, locked, mapped or written, and its owner decodes into it as before.
static void foreignSurfaceCase(bool direct){
  native.reset();native.direct=direct;native.plan=1;native.copyImages=!direct;native.submitLimit=1;
  native.fillRaw=[](Frame &f){native.raw.assign(f.layout.bytes,0x69);};
  {std::lock_guard<std::mutex> lock(lookup.mutex);lookup.proceed=true;lookup.locked=false;lookup.held=lookup.released=lookup.locks=lookup.unlocks=0;}
  Harness owner;owner.drain();
  auto *mine=new TestSurface;mine->pooled=true;owner.serve(mine);
  assert(lookupSurface(owner.session(),69));releaseSurface(owner.session());   // the surface exists, in the owner's task
  auto &surface=mine->kernel.at(69);
  assert(surface.lookups==1&&lookup.released==1);
  const auto untouched=mine->pixels.at(69);

  Harness other;other.drain();   // its Dbuf reply names surface 69 as well
  auto *s=other.session();s->direct=direct;
  std::vector<std::string> workerLog;
  assert(!other.submitFrame(s->uuid,other.token(1),1));
  s->workerRunning=true;other.workerThread=std::thread([&]{ioLogCapture=&workerLog;worker(s,0);});
  const auto ask=[&]{std::lock_guard<std::mutex> l(other.queueMutex);if(other.messages.empty())return false;
    Header at;assert(header(other.messages.front().data(),uint32_t(other.messages.front().size()),at));return at.type!=cc("Demt");};
  const auto deadline=nowMs()+3000;
  while(!s->stopping){assert(nowMs()<deadline);if(ask())other.pump(false);else std::this_thread::yield();}
  other.workerThread.join();
  {std::lock_guard<std::mutex> l(other.queueMutex);other.messages.clear();}
  assert(s->firstError==kBadData&&!other.images&&!native.arms&&!s->target.surface&&!s->directHeld&&!s->surfaceOpens);
  assert(surface.lookups==1&&!surface.locks&&!lookup.held&&mine->pixels.at(69)==untouched);
  assert(std::count_if(workerLog.begin(),workerLog.end(),[](const std::string &line){
    return line.find("surface 69 refused to pid 1 session")!=std::string::npos;})==1);
  other.closeClient();

  native.reset();native.direct=direct;native.plan=1;native.copyImages=!direct;native.submitLimit=1;
  native.fillRaw=[](Frame &f){native.raw.assign(f.layout.bytes,0x69);};
  s=owner.session();s->direct=direct;
  assert(!owner.submitFrame(s->uuid,owner.token(1),1));
  owner.launch();
  while(owner.images<1)owner.pump();
  const auto &out=mine->pixels.at(69);
  assert(std::all_of(out.begin(),out.end(),[](uint8_t b){return b==0x69;}));
  assert(surface.lookups==2&&surface.locks==1&&surface.unlocks==1&&!surface.held&&!surface.options);
  owner.closeClient();owner.workerThread.join();
  std::printf("VT surface owner PASS: %s output, another task's surface refused untouched, its owner's picture whole\n",direct?"direct":"copied");
}

static unsigned abandonedDecoderCases(){
  // A lost create reply leaves the UUID free for retry and never takes Iris.
  {
    Harness h(false);native.reset();const uint32_t count=droidvm_vthost_sessions;
    h.dropMessageType=cc("+dec");
    for(unsigned i=0;i<2;++i)assert(h.createDecoder()==kDecodeError&&!h.session()&&h.messages.empty());
    assert(droidvm_vthost_sessions==count&&!native.opens);
    h.dropMessageType=0;
    assert(!h.createDecoder()&&h.session()&&droidvm_vthost_sessions==count+1);
  }
  // Removing an unstarted UUID is immediate. Another UUID leaves it alone.
  {
    Harness h(false);native.reset();assert(!h.createDecoder());
    uint8_t uuid[16],other[16]={};std::memcpy(uuid,h.session()->uuid,sizeof uuid);
    h.removeUuid(other);assert(h.session());
    h.removeUuid(uuid);h.removeUuid(uuid);assert(!h.session()&&!native.opens&&!native.closes);
    assert(!h.createDecoder()&&h.session()&&!std::memcmp(uuid,h.session()->uuid,sizeof uuid));
  }
  // UUID removal and wire finalization both return while lookup owns a RAW loan.
  // The same slot stays occupied until the worker releases both kinds of loan.
  for(bool finalize:{false,true}){
    Harness h;h.boundary(true);h.admit(9,9,true);h.admit(10,0);h.drain();
    auto *s=h.session();uint8_t uuid[16];std::memcpy(uuid,s->uuid,sizeof uuid);
    s->workerRunning=true;h.requestType(cc("dfin"),200);assert(s->finishWanted);h.launch();
    {
      std::unique_lock<std::mutex> l(lookup.mutex);
      assert(lookup.cv.wait_for(l,std::chrono::seconds(3),[]{return lookup.entered;}));
    }
    if(finalize)h.requestType(cc("-dec"),202);
    h.removeUuid(uuid);h.removeUuid(uuid);
    assert(h.session()==s&&native.loans==1&&!native.closes);
    assert(h.submitFrame(uuid,h.token(11),11)==kBadState);
    h.requestType(cc("dfin"),201);
    assert(!h.createDecoder()&&h.session()==s&&h.messages.size()==2);
    int32_t err=0;
    assert(paramS32(h.messages.front().data(),uint32_t(h.messages.front().size()),cc(",err"),err)&&err==kBadState);
    assert(paramS32(h.messages.back().data(),uint32_t(h.messages.back().size()),cc(",err"),err)&&err==kUnsupported);
    h.drain();
    {std::lock_guard<std::mutex> l(lookup.mutex);lookup.proceed=true;lookup.cv.notify_all();}
    h.workerThread.join();
    assert(native.cancelled&&native.closes==1&&native.releases==1&&!native.loans&&!native.submits);
    assert(!s->workerRunning&&!s->native&&!s->frames.pending&&!s->guest.type&&h.messages.empty());
    for(const auto &in:s->inputs)assert(!in.storage.data()&&!in.reply&&!in.deadline);
    assert(lookup.released==1&&!lookup.held);
    assert(!h.createDecoder()&&h.session()&&!h.session()->started&&h.messages.size()==1);
  }
  // A poll dispatched before removal can finish, but cannot start another AU.
  // Client close joins that worker while selectors for this transport are excluded.
  for(bool closeClient:{false,true}){
    Harness h;native.reset();auto *s=h.session();
    uint8_t uuid[16];std::memcpy(uuid,s->uuid,sizeof uuid);
    assert(!h.submitFrame(uuid,h.token(1),1));h.drain();
    WorkerSleepGate gate;
    s->workerRunning=true;
    h.workerThread=std::thread([&]{beforeNativePoll=[&]{gate.pause();};worker(s,0);});
    gate.wait();
    h.requestType(cc("dfin"),210);h.removeUuid(uuid);
    assert(h.submitFrame(uuid,h.token(2),2)==kBadState);
    std::thread closer;
    if(closeClient){
      closer=std::thread([&]{h.closeClient();});
      const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(3);
      while(std::unique_lock<std::mutex>(h.selector,std::try_to_lock).owns_lock()){
        assert(std::chrono::steady_clock::now()<deadline);IOSleep(1);
      }
    }
    assert(native.polls==1&&!native.closes&&!native.submits);
    gate.resume();h.workerThread.join();
    if(closeClient){closer.join();assert(!h.client);}
    else{assert(!h.createDecoder()&&h.session()&&!h.session()->started);h.drain();}
    assert(native.cancelled&&native.closes==1&&!native.submits&&h.messages.empty());
  }
  // A previously delivered terminal Demt can lose its ACK when the guest
  // removes the UUID. Drop the pending dinv reply and finish without a timeout.
  {
    Harness h;native.reset();testClockMs=1000;h.admit(1);h.drain();h.invalidating=true;h.holdAck=true;
    auto *s=h.session();s->workerRunning=true;h.requestType(cc("dinv"),115);
    WorkerSleepGate gate;
    h.workerThread=std::thread([&]{beforeKernelSleep=[&]{gate.pause();};worker(s,0);});
    while(h.terminalHeaders.empty())h.pump();
    gate.wait();const Header old=h.terminalHeaders.front();
    h.removeUuid(old.uuid);assert(h.acknowledge(old)==-1);gate.resume();h.workerThread.join();testClockMs=0;
    assert(!s->invalidateRequest&&!s->workerRunning&&!s->completionError&&h.messages.empty()&&native.closes==1);
    h.create();assert(h.acknowledge(old)==-1); // Reuse the UUID while the transport's request IDs advance.
    h.session()->native=0;
  }
  // A lost error reply still releases the unstarted slot for another create.
  {
    Harness h(false);native.reset();assert(!h.createDecoder());h.drain();
    h.dropMessageType=cc("dsta");
    uint8_t b[128];Writer w(b,sizeof b);w.header(cc("dsta"),FlagRequest,h.session()->uuid,2);
    assert(h.ingress(w,b)==kDecodeError&&!h.session()&&!native.opens&&h.messages.empty());
    assert(!h.createDecoder()&&h.session());
  }
  // Both startup messages are needed. A dropped Dpba can leave room for a
  // dsta reply, which must report failure and retire the native lease.
  for(uint32_t dropped:{0u,cc("dsta"),cc("Dpba")}){
    Harness h(false);native.reset();assert(!h.createDecoder());h.drain();
    h.dropMessageType=dropped;
    assert(h.startDecoder()==(dropped==cc("dsta")?kDecodeError:0));
    assert(native.opens==1&&native.prepares==1&&h.workerThread.joinable());
    if(!dropped){assert(!native.closes);h.removeUuid(h.session()->uuid);}
    if(dropped==cc("Dpba")){
      assert(h.messages.size()==1);
      const auto &b=h.messages.front();Header reply;int32_t error=0;
      assert(header(b.data(),uint32_t(b.size()),reply)&&reply.type==cc("dsta")&&reply.flags==FlagReply);
      assert(paramS32(b.data(),uint32_t(b.size()),cc(",err"),error)&&error==kDecodeError);
    }
    h.workerThread.join();
    assert(native.cancelled&&native.closes&&!native.loans);
    assert(h.messages.size()==(dropped?1u:2u));
    if(dropped)assert(!native.polls);
    assert(!h.createDecoder()&&h.session()&&!h.session()->started);
  }
  return 11;
}

// Direct output: Dbuf (the destination) before the AU enters the hardware, one armed slot, no copy, one Demt per picture.
static unsigned long long latencyCount(const timing::Histogram &latency,timing::Stage stage){
  timing::Histogram snapshot;
  latency.snapshot(snapshot);
  uint64_t total=0;
  for(auto n:snapshot.counts[stage]) total+=n;
  return total;
}
static void directCases(vtclient::Identity identity){
  Harness h(true,identity);
  const auto before=h.client->stats().frames;const auto images=gVt.images;native.reset();h.drain();
  native.direct=true;native.plan=0;native.submitLimit=1000;IOMemoryDescriptor::inOut=0;
  {std::lock_guard<std::mutex> l(lookup.mutex);lookup.entered=false;lookup.proceed=true;lookup.locked=false;
   lookup.held=lookup.released=lookup.locks=lookup.unlocks=0;}
  auto *s=h.session();s->direct=true;h.serve(new TestSurface);h.allowEmpty=true;
  auto held=[]{std::lock_guard<std::mutex> l(lookup.mutex);return lookup.held;};
  // 1: in place. The lookup, the lock and the arm all precede the picture; unlock and release precede Demt.
  assert(!h.submitFrame(s->uuid,h.token(1),1));
  h.launch();
  while(h.images<1)h.pump();
  assert(h.dbufs==1&&native.submits==1&&native.arms==1&&native.armsDirect==1&&native.plans==1&&IOMemoryDescriptor::inOut==1);
  {std::lock_guard<std::mutex> l(lookup.mutex);assert(lookup.locks==1&&lookup.unlocks==1&&lookup.released==1&&!lookup.held&&!lookup.locked);}
  assert(native.releases==1&&s->directPictures==1&&s->directCopies==0);
  // 2: the same surface again, a second complete cycle.
  assert(!h.submitFrame(s->uuid,h.token(2),2));
  while(h.images<2)h.pump();
  assert(h.dbufs==2&&native.arms==2&&native.armsDirect==2&&native.releases==2&&s->directPictures==2);
  // 3: do-not-output: no destination is fetched, the arena slot is armed, the picture completes without an image.
  assert(!h.submitFrame(s->uuid,h.token(3),3,11));
  while(h.empties<1)h.pump();
  assert(h.dbufs==2&&native.arms==3&&native.armsDirect==2&&native.plans==2&&native.releases==3&&!held());
  // 4: NOSHOW returns a RAW loan. End its write lock at FBD and keep the lookup for reuse.
  native.noShow=true;
  assert(!h.submitFrame(s->uuid,h.token(4),4));
  while(h.empties<2)h.pump();
  assert(h.dbufs==3&&native.arms==4&&native.armsDirect==3&&h.images==2&&held()==1&&s->directHeld);
  {std::lock_guard<std::mutex> l(lookup.mutex);assert(!lookup.locked&&lookup.locks==3&&lookup.unlocks==3);}
  // 5: the next picture takes that destination with a fresh write lock and no second Dbuf.
  native.noShow=false;
  assert(!h.submitFrame(s->uuid,h.token(5),5));
  while(h.images<3)h.pump();
  assert(h.dbufs==3&&native.arms==5&&native.armsDirect==4&&!held()&&!s->directHeld&&s->directPictures==3);
  {std::lock_guard<std::mutex> l(lookup.mutex);assert(!lookup.locked&&lookup.locks==4&&lookup.unlocks==4&&lookup.released==3);}
  // 6: the attributed corrupt drop: no FBD ever comes, so the completion is the memory-less no-output
  // record (no loan, frame_release never runs) and the armed slot is consumed with it. The held
  // destination and its write lock survive for the next picture.
  native.drop=true;
  assert(!h.submitFrame(s->uuid,h.token(6),6));
  while(h.empties<3)h.pump();
  assert(h.dbufs==4&&native.arms==6&&native.armsDirect==5&&native.releases==5&&!native.loans&&h.images==3);
  assert(s->directHeld&&held()==1);   // the drop keeps its fetched destination, exactly like NOSHOW
  {std::lock_guard<std::mutex> l(lookup.mutex);assert(lookup.locked&&lookup.locks==5&&lookup.unlocks==4);}
  // 7: the next picture takes that held destination: no second Dbuf, no second lock, arming proceeds.
  native.drop=false;
  assert(!h.submitFrame(s->uuid,h.token(7),7));
  while(h.images<4)h.pump();
  assert(h.dbufs==4&&native.arms==7&&native.armsDirect==6&&native.releases==6&&!held()&&!s->directHeld&&s->directPictures==4);
  {std::lock_guard<std::mutex> l(lookup.mutex);assert(!lookup.locked&&lookup.locks==5&&lookup.unlocks==5&&lookup.released==4);}
  // 8: the layout is refused: the arena slot is armed; this model has no pixels to copy, so stop before the FBD.
  native.plan=1;native.hold=true;   // the picture never comes back
  assert(!h.submitFrame(s->uuid,h.token(8),8));
  while(native.arms<8){h.pump(false);std::this_thread::yield();}
  assert(h.dbufs==5&&native.armsDirect==6&&native.plans==7);
  {std::lock_guard<std::mutex> l(lookup.mutex);assert(!lookup.locked&&lookup.held==1);}   // looked up for the copy, not locked
  // Invalidate with a destination held and a picture in the hardware: one terminal error, everything released.
  h.invalidating=true;h.allowEmpty=false;h.requestType(cc("dinv"),140);
  while(!h.dinvReplies){if(h.pump(false)){}else std::this_thread::yield();}
  h.workerThread.join();h.drain();
  assert(h.dinvStatus==0&&!h.pending&&h.errors==1&&native.closes==1&&!native.loans&&native.cancelled);
  {std::lock_guard<std::mutex> l(lookup.mutex);assert(!lookup.held&&!lookup.locked);}
  for(const auto &[t,n]:h.completions){(void)t;assert(n==1);}
  assert(h.client->stats().frames == before+4);
  assert(gVt.images.direct==images.direct+4&&gVt.images.copied==images.copied);
  assert(latencyCount(s->latency,timing::FbdDirect)==4 && latencyCount(s->latency,timing::FbdCopy)==0);
  assert(latencyCount(s->latency,timing::ReadyAck)==4);
  std::printf("VT direct host PASS real-worker Dbuf-before-submit in-place %u no-output %u kept-destination 1 refused-layout 1 "
              "cancel-with-destination 1 arms %u Dbuf %u\n",s->directPictures,s->directEmpty,unsigned(native.arms),h.dbufs);
}

// Direct run-ahead: the parser is fed the next AU while the picture before it still waits for its destination (Dbuf), decodes or
// awaits its guest Demt ACK, as the copy worker does; the output stays one armed destination at a time, armed in decode order when
// the AU becomes current. pipeline=false keeps the current picture through its Demt ACK (the serial worker); pipeline=true clears
// it at the Demt send, so the next picture's Dbuf and arm may overlap the ACK (distinct surfaces: the guest never reuses the
// unacknowledged destination).
static void directRunAheadCases(){
  using pianovideo::stream::Phase;
  struct Rig{
    Harness h;Session *s;
    explicit Rig(bool pipeline):h(){
      h.drain();native.reset();
      native.direct=true;native.plan=0;native.submitLimit=1000;IOMemoryDescriptor::inOut=0;
      {std::lock_guard<std::mutex> l(lookup.mutex);lookup.entered=false;lookup.proceed=true;lookup.locked=false;
       lookup.held=lookup.released=lookup.locks=lookup.unlocks=0;}
      s=h.session();s->direct=true;s->pipeline=pipeline;h.allowEmpty=true;
      auto *surfaces=new TestSurface;surfaces->pooled=true;h.serve(surfaces);h.distinctSurfaces=true;
    }
    [[noreturn]] void timedOut(std::source_location at){
      std::fprintf(stderr,"run-ahead wait timed out at line %u: images %u dbufs %u empties %u errors %u pending %u accepted %u arms %u\n",
        unsigned(at.line()),h.images,h.dbufs,h.empties,h.errors,h.pending,unsigned(native.accepted),unsigned(native.arms));
      std::abort();
    }
    // Pump the guest side until the condition holds.
    void until(const std::function<bool()> &cond,std::source_location at=std::source_location::current()){
      const auto deadline=nowMs()+3000;
      while(!cond()){if(nowMs()>=deadline)timedOut(at);h.pump(false);std::this_thread::yield();}
    }
    // Wait without answering the guest requests: only the worker runs.
    void spin(const std::function<bool()> &cond,std::source_location at=std::source_location::current()){
      const auto deadline=nowMs()+3000;
      while(!cond()){if(nowMs()>=deadline)timedOut(at);std::this_thread::sleep_for(std::chrono::milliseconds(1));}
    }
    // The guest that never answered: its pending destination requests are simply not delivered.
    void dropDbufs(){
      std::lock_guard<std::mutex> l(h.queueMutex);
      std::erase_if(h.messages,[](const std::vector<uint8_t> &m){Header x;return header(m.data(),uint32_t(m.size()),x)&&x.type==cc("Dbuf");});
    }
    void idle(unsigned ms){std::this_thread::sleep_for(std::chrono::milliseconds(ms));}
    Phase phase(unsigned i){IOLockLock(s->lock);auto *f=s->frames.find(h.token(i));const Phase p=f?f->phase:Phase::Free;IOLockUnlock(s->lock);return p;}
    std::vector<uint64_t> submits(){std::lock_guard<std::mutex> l(native.orderMutex);return native.submitOrder;}
    std::vector<uint64_t> arms(){std::lock_guard<std::mutex> l(native.orderMutex);return native.armOrder;}
    void queue(unsigned n){for(unsigned i=1;i<=n;++i)assert(!h.submitFrame(s->uuid,h.token(i),i));}
    // AU 1 delivered with its Demt ACK withheld, AU 2 admitted behind it.
    void startHeld(){h.holdAck=true;queue(2);h.launch();until([&]{return h.images==1;});}
    void release(){h.holdAck=false;assert(!h.acknowledge(h.lastImageAck));}
    std::vector<uint64_t> tokens(std::initializer_list<unsigned> ids){std::vector<uint64_t> v;for(auto i:ids)v.push_back(h.token(i));return v;}
    void finish(unsigned images){
      until([&]{return h.images==images&&!h.pending;});
      assert(native.accepted==images&&native.arms==images&&s->directPictures==images&&native.releases==images);
      h.closeClient();h.workerThread.join();h.drain();
      assert(native.closes==1&&!native.loans&&!h.errors);
      {std::lock_guard<std::mutex> l(lookup.mutex);assert(!lookup.held&&!lookup.locked);}
      for(const auto &[t,n]:h.completions){(void)t;assert(n==1);}
    }
  };
  for(bool pipeline:{false,true}){
    // 1: AU 2 is in the firmware while picture 1 waits for its ACK: two submitted, picture 1 armed, no second picture
    // delivered; decode order and ACK order are untouched.
    {
      Rig r(pipeline);auto &h=r.h;
      r.startHeld();
      r.spin([&]{return native.accepted==2;});
      assert(h.images==1&&h.emitOrder==r.tokens({1})&&native.lastSubmit==h.token(2)&&r.submits()==r.tokens({1,2}));
      if(!pipeline){
        // Serial: the current picture is kept until its ACK, so nothing of AU 2 but its AU moves: one armed output, one Dbuf.
        for(unsigned i=0;i<20;++i){h.pump(false);r.idle(1);}
        assert(native.arms==1&&native.armsDirect==1&&h.dbufs==1&&r.arms()==r.tokens({1})&&native.releases==1);
        assert(r.phase(2)==Phase::Submitted);
      }
      r.release();
      r.until([&]{return h.images==2;});
      // AU 2 is not submitted again: its output is armed (after its own Dbuf) and it completes in decode order.
      assert(native.accepted==2&&native.arms==2&&native.armsDirect==2&&h.dbufs==2&&native.releases==2);
      assert(r.submits()==r.tokens({1,2})&&r.arms()==r.tokens({1,2})&&h.emitOrder==r.tokens({1,2}));
      r.finish(2);
    }
    // 2: four AUs reach firmware while picture 1 still waits for its destination: nothing armed, no Dbuf
    // answered, only picture 1's request on the wire. Then the guest answers and the pictures come out in order.
    {
      Rig r(pipeline);auto &h=r.h;
      r.queue(4);h.launch();
      r.spin([&]{return native.accepted==4;});
      assert(native.arms==0&&h.dbufs==0&&h.images==0&&r.arms().empty()&&r.submits()==r.tokens({1,2,3,4}));
      {std::lock_guard<std::mutex> l(h.queueMutex);assert(h.messages.size()>=1);}
      r.until([&]{return h.images==4;});
      assert(native.accepted==4&&r.arms()==r.tokens({1,2,3,4})&&h.emitOrder==r.tokens({1,2,3,4})&&h.dbufs==4);
      r.finish(4);
    }
    // 3: a full input ring refuses the submit (nothing changes, the AU stays queued, no spinning state is lost); the next
    // free input lets both in, still before any destination is answered.
    {
      Rig r(pipeline);auto &h=r.h;
      native.refuse=true;
      r.queue(2);h.launch();
      r.idle(40);
      assert(native.accepted==0&&native.arms==0&&r.phase(1)==Phase::Queued&&r.phase(2)==Phase::Queued);
      native.refuse=false;
      r.spin([&]{return native.accepted==2;});
      assert(native.arms==0&&h.dbufs==0&&r.submits()==r.tokens({1,2}));
      r.until([&]{return h.images==2;});
      assert(h.emitOrder==r.tokens({1,2})&&r.arms()==r.tokens({1,2}));
      r.finish(2);
    }
    // 4: a rejected frame between: it completes (an error Demt, no image, no output) before the run-ahead AU takes its turn.
    {
      Rig r(pipeline);auto &h=r.h;
      r.startHeld();
      r.spin([&]{return native.accepted==2;});
      const uint64_t rejected=h.token(9);
      assert(h.completions.emplace(rejected,0).second);++h.pending;
      IOLockLock(r.s->lock);assert(r.s->rejected.push(int64_t(rejected),kDecodeError));IOLockUnlock(r.s->lock);
      r.release();
      r.until([&]{return h.images==2&&h.empties==1;});
      assert(h.errors==1&&native.accepted==2&&native.arms==2&&h.dbufs==2&&h.completions.at(rejected)==1);
      assert(h.emitOrder==r.tokens({1,2}));
      h.errors=0;   // the rejected frame's own error Demt, counted above
      r.finish(2);
    }
    // 5: finish with the run-ahead AU pending: dfin is a join, answered only after both pictures are delivered and acknowledged.
    {
      Rig r(pipeline);auto &h=r.h;
      r.startHeld();
      r.spin([&]{return native.accepted==2;});
      h.requestType(cc("dfin"),600);
      for(unsigned i=0;i<20;++i){h.pump(false);r.idle(1);}
      assert(!h.dfinReplies&&h.images<=2);
      r.release();
      r.until([&]{return h.dfinReplies==1;});
      assert(!h.dfinStatus&&h.images==2&&!h.pending&&native.arms==2&&native.releases==2);
      r.finish(2);
    }
    // 6: stop mid-flight with AU 2 in the firmware and (serial) unarmed: invalidate completes it with one terminal error,
    // releases everything, and closes natively once. The delivered picture 1 keeps its single ACK.
    if(!pipeline){
      Rig r(pipeline);auto &h=r.h;
      r.startHeld();
      r.spin([&]{return native.accepted==2;});
      h.invalidating=true;h.allowEmpty=false;h.requestType(cc("dinv"),700);
      r.release();
      r.until([&]{return h.dinvReplies==1;});
      h.workerThread.join();h.drain();
      assert(h.dinvStatus==0&&!h.pending&&h.errors==1&&h.images==1&&native.closes==1&&!native.loans&&native.cancelled);
      assert(native.arms==1&&native.accepted==2);
      {std::lock_guard<std::mutex> l(lookup.mutex);assert(!lookup.held&&!lookup.locked);}
      for(const auto &[t,n]:h.completions){(void)t;assert(n==1);}
    }
    // 7: stop with both AUs in the firmware before any destination was answered: nothing armed, each AU completes once
    // with a terminal error, one native close.
    {
      Rig r(pipeline);auto &h=r.h;
      r.queue(2);h.launch();
      r.spin([&]{return native.accepted==2;});
      r.dropDbufs();
      h.invalidating=true;h.allowEmpty=false;h.requestType(cc("dinv"),701);
      r.until([&]{return h.dinvReplies==1;});
      h.workerThread.join();h.drain();
      assert(h.dinvStatus==0&&!h.pending&&h.errors==2&&h.images==0&&native.closes==1&&!native.loans&&native.cancelled);
      assert(native.arms==0&&native.accepted==2);
      {std::lock_guard<std::mutex> l(lookup.mutex);assert(!lookup.held&&!lookup.locked);}
      for(const auto &[t,n]:h.completions){(void)t;assert(n==1);}
    }
  }
  std::puts("VT direct run-ahead PASS: AU N+1 submitted during N's Dbuf and before N's Demt ACK (serial and pipeline), one armed output, "
            "decode order, full-ring refusal, rejected frame, finish barrier, stop mid-flight");
}

static void retainedPoolCase(bool direct){
  Harness h;h.drain();native.reset();
  native.direct=direct;native.plan=0;native.copyImages=!direct;native.submitLimit=3;
  {
    std::lock_guard<std::mutex> l(lookup.mutex);
    lookup.proceed=true;lookup.locked=false;
    lookup.held=lookup.released=lookup.locks=lookup.unlocks=0;
  }
  auto *s=h.session();s->direct=direct;s->pipeline=true;
  auto *surfaces=new TestSurface;surfaces->pooled=true;h.serve(surfaces);
  h.allowEmpty=true;
  const auto pressure=__atomic_load_n(&piano_video_direct_pool_pressure,__ATOMIC_RELAXED);
  const auto unavailable=__atomic_load_n(&piano_video_direct_dbuf_unavailable,__ATOMIC_RELAXED);
  const auto missing=__atomic_load_n(&piano_video_direct_missing_destination,__ATOMIC_RELAXED);

  h.dbufError=kPoolAllocationThreshold;
  assert(!h.submitFrame(s->uuid,h.token(1),1));
  h.launch();
  // Empty completions ACK in Harness::pump, so pressure removes one credit normally.
  while(h.empties<1)h.pump();
  h.dbufError=kDecodeError;
  assert(!h.submitFrame(s->uuid,h.token(2),2));
  while(h.empties<2)h.pump();
  h.dbufError=0;
  assert(!h.submitFrame(s->uuid,h.token(3),3));
  while(!h.images)h.pump();
  h.closeClient();h.workerThread.join();

  assert(h.dbufs==3&&h.errors==2&&native.submits==3&&native.closes==1);
  assert(__atomic_load_n(&piano_video_direct_pool_pressure,__ATOMIC_RELAXED)==pressure+1);
  assert(__atomic_load_n(&piano_video_direct_dbuf_unavailable,__ATOMIC_RELAXED)==unavailable+2);
  assert(__atomic_load_n(&piano_video_direct_missing_destination,__ATOMIC_RELAXED)==missing+2);
  std::printf("VT retained pool PASS: %s, threshold 1, unavailable 2, missing 2, recovered 1 image\n",direct?"direct":"copy");
}

static void serialDirectCloseCase(bool confirmed=true,bool invalidate=false,bool restoreFailed=false){
  Harness h;h.drain();native.reset();
  native.direct=true;native.plan=0;native.hold=true;native.submitLimit=1;
  native.dmaStopped=confirmed;
  native.closeStatus=confirmed&&!restoreFailed?0:-1;
  {
    std::lock_guard<std::mutex> l(lookup.mutex);
    lookup.proceed=true;lookup.locked=false;
    lookup.held=lookup.released=lookup.locks=lookup.unlocks=0;
  }
  auto *s=h.session();s->direct=true;s->pipeline=false;h.serve(new TestSurface);
  native.beforeClose=[]{
    std::lock_guard<std::mutex> l(lookup.mutex);
    assert(native.armedDirect&&lookup.held==1&&lookup.locked&&lookup.unlocks==0);
  };
  assert(!h.submitFrame(s->uuid,h.token(1),1));
  h.launch();
  while(!h.dbufs)h.pump();
  const auto deadline=nowMs()+3000;
  while(!native.armed){assert(nowMs()<deadline);std::this_thread::yield();}
  if(invalidate){
    h.invalidating=true;h.requestType(cc("dinv"),140);
    while(!h.dinvReplies)h.pump();
    assert(h.dinvStatus==(restoreFailed?kDecodeError:0));
  }else h.closeClient();
  h.workerThread.join();
  assert(native.closes==1);
  if(confirmed){
    assert(lookup.unlocks==1&&!lookup.locked&&!lookup.held);
  }else{
    assert(quarantinedSurface.surface&&quarantinedSurface.locked&&!lookup.unlocks&&lookup.held==1&&lookup.locked);
    // The model ends at reboot and can discard its retained surface.
    vtsurface::release(quarantinedSurface);
  }
  std::printf("VT serial direct close PASS: %s mid-DMA, CLOSE confirmed %u, restore failed %u\n",
              invalidate?"invalidate":"client death",unsigned(confirmed),unsigned(restoreFailed));
}

// The attributed corrupt drop reaches the non-direct worker as the memory-less no-output completion:
// the NULL-image Demt completes the picture exactly once, frame_release never runs (no RAW loan exists),
// and the session ledger retires through the ordinary Demt ACK.
static void corruptDropCases(){
  Harness h;native.reset();native.submitLimit=1000;h.drain();
  auto *s=h.session();h.allowEmpty=true;
  assert(!h.submitFrame(s->uuid,h.token(1),1));
  h.drain();
  h.launch();
  while(native.submits<1){h.pump(false);std::this_thread::yield();}
  for(;;){IOLockLock(s->lock);auto *f=s->frames.find(h.token(1));const bool submitted=f&&f->phase==pianovideo::stream::Phase::Submitted;
    IOLockUnlock(s->lock);if(submitted)break;std::this_thread::yield();}
  native.drop=true;
  while(h.empties<1){h.pump(false);std::this_thread::yield();}
  assert(native.releases==0&&!native.loans&&h.dbufs==0&&h.images==0&&h.errors==0&&!h.pending);
  assert(h.completions.at(h.token(1))==1);
  // the Demt ACK round-trips before the ledger record retires
  for(;;){IOLockLock(s->lock);const bool retired=!s->frames.find(h.token(1));IOLockUnlock(s->lock);if(retired)break;std::this_thread::yield();}
  h.invalidating=true;
  h.requestType(cc("dinv"),310);
  while(!h.dinvReplies){h.pump(false);std::this_thread::yield();}
  h.workerThread.join();h.drain();
  assert(h.dinvStatus==0&&native.closes==1&&!native.loans);
  std::printf("VT corrupt-drop host PASS real-worker memory-less no-output non-direct release-skipped ack-retired\n");
}

// Parking (piano_video_vt_park_ms): a client that creates a second decoder while its first is open and idle gets the new
// one (the first stops its worker with the ordinary close and stays addressable); without the switch, or while the first
// has a picture pending, the new decoder is refused as before.
static void parkCases(){
  auto sendTo=[](Harness &h,const uint8_t *uuid,uint32_t type,uint64_t id){
    uint8_t b[128];Writer w(b,sizeof b);w.header(type,FlagRequest,uuid,id);return h.ingress(w,b);
  };
  {
    // Off (piano-video-vt-park=0 or the live switch at 0): refused, counted, the open decoder untouched.
    Harness h;native.reset();h.drain();piano_video_vt_park_ms=0;
    Session *first=h.session();const uint64_t refused=gVt.refusedBusy;
    ++h.epoch;assert(!h.createDecoder());h.drain();
    assert(h.client->live[0]==first&&gVt.refusedBusy==refused+1&&!h.client->parked[0]&&native.closes==0);
    --h.epoch;first->native=0;   // never started natively in this model: nothing to close
    h.requestType(cc("-dec"),160);assert(!h.client->live[0]);
  }
  {
    Harness h;native.reset();h.drain();piano_video_vt_park_ms=1;
    Session *first=h.session();uint8_t old[16];std::memcpy(old,first->uuid,16);
    h.launch();
    // A picture pending: not idle, so the new decoder is refused and the first keeps decoding.
    h.admit(1);const uint64_t refused=gVt.refusedBusy;
    ++h.epoch;assert(!h.createDecoder());
    assert(h.client->live[0]==first&&gVt.refusedBusy==refused+1&&!first->parked);
    --h.epoch;
    {auto *s=first;IOLockLock(s->lock);assert(s->frames.retire(h.token(1)));IOLockUnlock(s->lock);--h.pending;h.completions.erase(h.token(1));}
    h.drain();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    // Idle now: the first decoder parks (worker joined, native session closed once) and the new one is created.
    const uint64_t parked=gVt.parked,created=gVt.created;
    ++h.epoch;assert(!h.createDecoder());h.drain();
    assert(h.workerThread.joinable());h.workerThread.join();
    Session *second=h.client->live[0];
    assert(second&&second!=first&&h.client->parked[0]==first&&first->parked&&!first->workerRunning&&!first->native);
    assert(gVt.parked==parked+1&&gVt.created==created+1&&native.closes==1&&native.cancelled);
    // The parked decoder: a picture fails alone, capabilities say no, invalidate and -dec are answered and free it.
    const uint64_t frames=gVt.parkedFrames;
    assert(h.submitFrame(old,(uint64_t(h.epoch-1)<<32)|7,7)==kBadState&&gVt.parkedFrames==frames+1);
    h.invalidating=true;
    assert(!sendTo(h,old,cc("dinv"),161));h.drain();
    assert(h.invalidateReplies.count(161)&&h.invalidateReplies[161]==0&&h.client->parked[0]==first);
    assert(!sendTo(h,old,cc("-dec"),162));assert(!h.client->parked[0]&&h.client->live[0]==second);
    // The new decoder is an ordinary one.
    h.requestType(cc("-dec"),163);assert(!h.client->live[0]);
  }
  piano_video_vt_park_ms=0;
  char text[768];piano_video_vt_report(text,sizeof text);
  assert(std::strstr(text,"refused-client-busy")&&std::strstr(text,"parked"));
  std::printf("VT park host PASS off-refused pending-refused idle-parked parked-frame-fails dinv/-dec answered; %s",text);
}

// IRIS-2SESSION (b, machdep.piano_video_retire_wait_ms): a client's second +dec gives its healthy started predecessor up to
// retire-wait ms to go QUIET (nothing pending, owed or rejected, idle >= 100) and then takes the lease through the ordinary
// park; a predecessor that never goes quiet is refused -12910 after the budget; the switch at 0 is today's behaviour.
static void retireWaitCases(){
  auto sendTo=[](Harness &h,const uint8_t *uuid,uint32_t type,uint64_t id){
    uint8_t b[128];Writer w(b,sizeof b);w.header(type,FlagRequest,uuid,id);return h.ingress(w,b);
  };
  auto replyErr=[](Harness &h){
    int32_t err=-1;assert(paramS32(h.messages.back().data(),uint32_t(h.messages.back().size()),cc(",err"),err));return err;
  };
  constexpr uint64_t startMs=1000,budgetMs=250;
  auto pollQuiet=[] {testClockMs.fetch_add(kQuietPollMs);};
  {
    // QuickTime-like: the pre-roll decoder holds one pending picture when the second +dec arrives; it drains during
    // the wait, the park runs (worker joined, one close) and the new decoder takes the lease before the budget ends.
    testClockMs=startMs;   // the product's clock for this case: the poll hook advances it, not host time
    Harness h;native.reset();h.drain();piano_video_vt_park_ms=500;piano_video_vt_retire_wait_ms=budgetMs;
    Session *first=h.session();first->leased=first->native;uint8_t old[16];std::memcpy(old,first->uuid,16);
    h.launch();
    h.admit(1);h.drain();   // accepted, answered, pending 1 (the model never delivers it)
    const uint64_t t=h.token(1),parked=gVt.parked,retired2=gVt.retired2nd,quiet=gVt.quietTimeouts;
    IOLockLock(first->lock);first->lastFrameMs=startMs;IOLockUnlock(first->lock);
    bool retired=false;
    // Each product poll sleeps kQuietPollMs with the session lock released; the hook advances the virtual clock by
    // exactly that poll, so the recorded wait does not depend on host load. The pending picture drains during the
    // third sleep (30 ms after the +dec), then the quiet floor is reached and the park runs before the budget.
    beforeKernelSleep=[&]{
      pollQuiet();
      if(testClockMs==startMs+30){
        IOLockLock(first->lock);assert(first->frames.retire(t));IOLockUnlock(first->lock);retired=true;
      }
    };
    std::vector<std::string> captured;ioLogCapture=&captured;
    ++h.epoch;
    assert(!h.createDecoder());h.drain();
    beforeKernelSleep={};ioLogCapture=nullptr;
    assert(retired);
    // The wait earned the park before the budget expired: a quietTimeouts increment would mean the budget ended with
    // the predecessor not quiet.
    assert(gVt.quietTimeouts==quiet);
    assert(h.workerThread.joinable());h.workerThread.join();
    Session *second=h.client->live[0];
    assert(second&&second!=first&&h.client->parked[0]==first&&first->parked&&!first->workerRunning);
    assert(gVt.parked==parked+1&&gVt.retired2nd==retired2+1&&native.closes==1&&native.cancelled);
    bool withinBudget=false;
    for(const auto &line:captured){
      unsigned lease=0;unsigned long long wait=0;
      if(std::sscanf(line.c_str(),"vt: client 1 second +dec: retired quiet session %u after %llu ms",&lease,&wait)==2)
        withinBudget=lease==first->leased&&wait==kQuietIdleFloorMs&&wait<budgetMs;
    }
    assert(withinBudget&&testClockMs==startMs+kQuietIdleFloorMs);
    char report[1024];piano_video_vt_report(report,sizeof report);
    char expect[96];
    std::snprintf(expect,sizeof expect,"retired-on-second-dec %llu quiet-wait-timeouts %llu",
      (unsigned long long)gVt.retired2nd,(unsigned long long)gVt.quietTimeouts);
    assert(std::strstr(report,expect));
    // cleanup: the parked predecessor is -dec'd away, the new decoder is an ordinary one.
    assert(!sendTo(h,old,cc("-dec"),164));assert(!h.client->parked[0]);
    h.requestType(cc("-dec"),165);assert(!h.client->live[0]);
    testClockMs=0;
  }
  {
    // Never quiet: the pre-roll picture stays pending; the budget expires and the second +dec is refused -12910,
    // counted, with the predecessor untouched (it still owns the slot and the lease).
    testClockMs=startMs;
    Harness h;native.reset();h.drain();piano_video_vt_park_ms=500;piano_video_vt_retire_wait_ms=budgetMs;
    Session *first=h.session();first->leased=first->native;
    h.launch();h.admit(1);h.drain();
    const uint64_t t=h.token(1),refused=gVt.refusedBusy,timeouts=gVt.quietTimeouts,parked=gVt.parked;
    ++h.epoch;
    beforeKernelSleep=pollQuiet;
    assert(!h.createDecoder());
    beforeKernelSleep={};
    assert(testClockMs==startMs+budgetMs);
    assert(replyErr(h)==kUnsupported);
    assert(h.client->live[0]==first&&!first->parked&&!first->stopping&&
      gVt.refusedBusy==refused+1&&gVt.quietTimeouts==timeouts+1&&gVt.parked==parked&&native.closes==0);
    // cleanup: -dec fences the running worker; the removal reaps it once the worker has joined.
    h.removeUuid(first->uuid);assert(h.client->live[0]==first);
    h.workerThread.join();h.drain();
    h.removeUuid(first->uuid);assert(!h.client->live[0]);
    (void)t;
    testClockMs=0;
  }
  {
    // The switch at 0: today's behaviour exactly. While park-ms is unmet the second +dec is refused at once
    // Once the predecessor is idle past park-ms it parks through the ordinary path.
    testClockMs=startMs;
    Harness h;native.reset();h.drain();piano_video_vt_park_ms=60;piano_video_vt_retire_wait_ms=0;
    Session *first=h.session();first->leased=first->native;uint8_t old[16];std::memcpy(old,first->uuid,16);
    h.launch();h.admit(1);h.drain();
    const uint64_t t=h.token(1),refused=gVt.refusedBusy,timeouts=gVt.quietTimeouts,retired2=gVt.retired2nd;
    ++h.epoch;
    beforeKernelSleep=pollQuiet;
    assert(!h.createDecoder());
    beforeKernelSleep={};
    assert(testClockMs==startMs&&replyErr(h)==kUnsupported);
    assert(gVt.refusedBusy==refused+1&&gVt.quietTimeouts==timeouts&&gVt.retired2nd==retired2&&!first->parked);
    --h.epoch;
    {IOLockLock(first->lock);assert(first->frames.retire(t));IOLockUnlock(first->lock);}
    h.drain();
    testClockMs+=70;
    const uint64_t parked=gVt.parked;
    std::vector<std::string> captured;ioLogCapture=&captured;
    ++h.epoch;assert(!h.createDecoder());h.drain();
    ioLogCapture=nullptr;
    assert(h.workerThread.joinable());h.workerThread.join();
    assert(h.client->parked[0]==first&&gVt.parked==parked+1&&gVt.quietTimeouts==timeouts&&gVt.retired2nd==retired2);
    bool oldLine=false;
    for(const auto &l:captured)
      if(l.find("decoder parked after ")!=std::string::npos&&l.find("second +dec")==std::string::npos)oldLine=true;
    assert(oldLine);
    assert(!sendTo(h,old,cc("-dec"),166));assert(!h.client->parked[0]);
    h.requestType(cc("-dec"),167);assert(!h.client->live[0]);
    testClockMs=0;
  }
  piano_video_vt_park_ms=0;piano_video_vt_retire_wait_ms=0;   // the defaults the rest of the suite runs against
  std::printf("VT retire-wait host PASS drain-accepted-before-budget never-quiet-refused-%d-after-budget sysctl0-immediate-refuse-old-park-line; "
    "retired-on-second-dec %llu quiet-wait-timeouts %llu\n",kUnsupported,(unsigned long long)gVt.retired2nd,(unsigned long long)gVt.quietTimeouts);
}

// IRIS-LEASE: a decoder whose worker self-exited on a session error must not hold the client's
// one-decoder slot forever. The client's next +dec reclaims the dead session like an abandoned one
// (independent of park-ms, which is 0 here) and the new decoder is created against the freed lease.
static void erroredRetireCase(){
  Harness h;native.reset();h.drain();
  Session *first=h.session();first->leased=first->native;   // dsta records it in the real path
  first->selectedCodec=cc("hvc1");first->config.depth=8;   // the stream the report has to name (W-641)
  first->config.s.codedWidth=2560;first->config.s.codedHeight=1440;first->config.s.profile=1;first->config.s.level=150;first->config.s.maxDpb=2;
  first->firstNal=19;first->firstBytes=4096;
  const uint64_t retired=gVt.retired,created=gVt.created;
  h.launch();
  native.failPoll=1;   // one kErrHfi through the poll: the worker fails at stage 70 and runs its epilogue
  h.workerThread.join();
  IOLockLock(first->lock);
  assert(first->firstError==-19&&!first->workerRunning&&!first->native);
  IOLockUnlock(first->lock);
  assert(h.client->live[0]==first&&native.closes==1);   // the dead session still holds the slot
  ++h.epoch;
  assert(!h.createDecoder());h.drain();
  Session *second=h.client->live[0];
  // The freed first may be reused for second at the same address; the fresh fields prove the replacement.
  assert(second&&!second->started&&!second->leased&&!second->native&&second->firstError==0);
  assert(gVt.retired==retired+1&&gVt.created==created+1);
  char text[4096];piano_video_vt_report(text,sizeof text);
  assert(std::strstr(text,"\nlast-failed hvc1 coded 2560x1440 bits 8 profile 1 level 150 dpb 2 pictures 0 first-nal 19 first-bytes 4096 inputs 0\n"));
  assert(std::strstr(text,"lease-recovered 0"));   // the lease decision belongs to the kernel close; the stub never recovers one
  h.requestType(cc("-dec"),170);assert(!h.client->live[0]);
}

// The aerials client's second +dec is refused beside a live decoder (12-10 race fix), but a decoder that is over still frees the
// slot: one whose worker self-exited on an error is reclaimed by the next +dec, which is admitted natively (status 0).
static void aerialsErroredRetireCase(){
  Harness h;native.reset();h.drain();std::strcpy(h.client->name,"WallpaperAerials");
  Session *first=h.session();first->leased=first->native;
  const uint64_t retired=gVt.retired,created=gVt.created,busy=gVt.refusedBusy,handoffs=gVt.handoffs;
  h.launch();
  native.failPoll=1;
  h.workerThread.join();
  IOLockLock(first->lock);
  assert(first->firstError==-19&&!first->workerRunning&&!first->native);
  IOLockUnlock(first->lock);
  assert(h.client->live[0]==first);
  ++h.epoch;h.messages.clear();
  assert(!h.createDecoder());h.drain();
  Session *second=h.client->live[0];
  assert(second&&!second->started&&second->firstError==0);
  assert(gVt.retired==retired+1&&gVt.created==created+1&&gVt.refusedBusy==busy&&gVt.handoffs==handoffs);
  h.requestType(cc("-dec"),170);assert(!h.client->live[0]);
  std::puts("Row 66 aerials errored decoder PASS: a dead aerials decoder is reclaimed and the next +dec is admitted natively");
}

static void au4mCases(){
  Harness h;native.reset();
  auto *s=h.session();
  const auto au=avcfixture::lengthPrefixed({avcfixture::Stream(320,240,21).idr(0,1400000)});
  assert(au.size()>(1u<<20)&&au.size()<contract::kMaxAuBytes);
  const uint64_t overCap=gVt.refusedAuCap;
  assert(!h.submitLargeFrame(s->uuid,h.token(10),10,au));
  h.drain();assert(h.admissions==1);   // the selector returned the accept reply itself (window open, oldest admission)
  const unsigned submits=unsigned(native.submits);
  h.launch();
  while(unsigned(native.submits)==submits){h.pump(false);std::this_thread::yield();}
  h.invalidating=true;h.requestType(cc("dinv"),141);
  while(!h.dinvReplies)h.pump();
  h.workerThread.join();h.drain();
  assert(h.dinvStatus==0&&!h.pending&&h.errors==1&&native.closes==1&&!native.loans&&native.cancelled);
  assert(h.acknowledge(h.terminalHeaders.front())==-1);
  // The message-size gate is its own counter, counted before the header parse.
  const uint64_t messageRefused=gVt.refusedMessage;
  const std::vector<uint8_t> huge(size_t(contract::kMaxMessageBytes)+1,0);
  assert(h.ingress(huge.data(),uint32_t(huge.size()))==-1&&gVt.refusedMessage==messageRefused+1);
  char text[1024];piano_video_vt_report(text,sizeof text);
  assert(std::strstr(text,"au-cap 8388608")&&gVt.refusedAuCap==overCap&&gVt.largestAu==au.size());
  std::printf("VT au-4m host PASS largest-au %llu accepted worker-submitted-normalized cap-reported message-refused-counted; %s",
    (unsigned long long)gVt.largestAu,text);
}

// IINA.md: FFmpeg/mpv dfrms carry no ssiz/stia (their sample buffers have 0 size and 0 timing
// entries, so Apple's serializer sends nsmp+sdat only). They are admitted through the production
// ingress and taken by the worker like the QuickTime shape; the verbose acceptance note is logged once
// per session; present-but-wrong atoms keep their byte-exact refusals.
static void ffmpegSampleCases(){
  Harness h;native.reset();native.submitLimit=1000;h.drain();
  auto *s=h.session();
  std::vector<std::string> captured;ioLogCapture=&captured;
  auto noteCount=[&]{return unsigned(std::count(captured.begin(),captured.end(),
    "vt: dfrm without ssiz/stia (FFmpeg-style sample): accepted\n"));};
  assert(!h.submitFrameNoTable(s->uuid,h.token(1),1));
  assert(!h.submitFrameNoTable(s->uuid,h.token(2),2));
  h.drain();
  assert(s->frames.accepted==2&&s->frames.pending==2&&h.admissions==2&&h.pending==2);
  assert(noteCount()==0);   // quiet playback
  // The byte-exact ssiz refusal stays: ssiz above the sdat length.
  assert(h.submitFrame(s->uuid,h.token(3),3,9,1,72)==kBadData);
  assert(unsigned(std::count_if(captured.begin(),captured.end(),[](const std::string &l){
    return l.find("decision sample-metadata status -12909")!=std::string::npos;}))==1);
  // The scripted native peer takes both AUs: the worker submits them normalized at the cap
  // in force, exactly as it does for the QuickTime shape.
  h.launch();
  // Wait for the phases, not the submit count alone: the worker re-acquires the
  // session lock after the native call and marks Submitted, so a submit-count
  // wait can observe the window in between.
  for (;;) {
    IOLockLock(s->lock);
    const bool done = unsigned(native.submits)>=2 &&
      s->frames.find(h.token(1))->phase==pianovideo::stream::Phase::Submitted &&
      s->frames.find(h.token(2))->phase==pianovideo::stream::Phase::Submitted;
    IOLockUnlock(s->lock);
    if (done) break;
    h.pump(false);std::this_thread::yield();
  }
  IOLockLock(s->lock);
  assert(s->frames.find(h.token(1))->phase==pianovideo::stream::Phase::Submitted);
  assert(s->frames.find(h.token(2))->phase==pianovideo::stream::Phase::Submitted);
  IOLockUnlock(s->lock);
  h.invalidating=true;h.holdAck=true;
  h.requestType(cc("dinv"),200);
  while(h.terminalHeaders.empty())h.pump();
  assert(native.cancelled&&native.closes==1&&!native.loans&&native.submits==2);
  h.holdAck=false;
  assert(!h.acknowledge(h.terminalHeaders.front()));   // releases the worker; pump ACKs the rest
  while(!h.dinvReplies)h.pump();
  h.workerThread.join();h.drain();
  assert(h.dinvStatus==0&&!h.pending&&h.errors==2);
  for(const auto &[t,n]:h.completions){(void)t;assert(n==1);}
  // In detailed mode the new session reports the FFmpeg sample shape once.
  pianovideo::decodeQuiet=0;
  h.nextEpoch(220);
  assert(!h.submitFrameNoTable(h.session()->uuid,h.token(5),5));h.drain();
  assert(noteCount()==1&&h.session()->frames.accepted==1&&h.admissions==3);
  pianovideo::decodeQuiet=1;
  h.session()->native=0;   // the model's placeholder handle: nothing to close at teardown
  ioLogCapture=nullptr;
}

static void deadlineCases(){
  for(bool expired:{false,true}){
    Harness h;native.reset();testClockMs=1000;h.admit(1);h.drain();h.invalidating=true;h.holdAck=true;
    auto *s=h.session();s->workerRunning=true;h.requestType(cc("dinv"),115);
    assert(s->invalidateDeadline==1900);
    WorkerSleepGate gate;
    h.workerThread=std::thread([&]{
      beforeKernelSleep=[&]{gate.pause();};
      worker(s,0);
    });
    while(h.terminalHeaders.empty())h.pump();
    gate.wait();
    testClockMs=s->invalidateDeadline-(expired?0:1);
    assert(!h.acknowledge(h.terminalHeaders.front()));
    IOLockLock(s->lock);assert(s->guest.replied&&!s->replyError);IOLockUnlock(s->lock);
    gate.resume();
    while(!h.dinvReplies)h.pump();
    h.workerThread.join();h.drain();testClockMs=0;
    assert(h.dinvStatus==(expired?kDecodeError:0)&&h.errors==1&&!h.pending&&s->frames.cancelled==1);
    assert(h.acknowledge(h.terminalHeaders.front())==-1&&native.closes==1);
  }
}

static void failureCases(){
  // An image already delivered before the fence may still owe its ACK. Join
  // that ACK without replacing its successful Demt with a second completion.
  {Harness h;native.reset();h.admit(1);auto *s=h.session();s->current=s->currentAccepted=true;s->currentToken=h.token(1);
    h.holdAck=true;const uint8_t uuid[16]={1};emitFrame(s,0,uuid);h.drain();assert(h.images==1&&!h.pending);
    const Header delivered={cc("Demt"),FlagHostRequest,{},s->guest.request};
    Header ack=delivered;std::memcpy(ack.uuid,s->uuid,16);
    h.invalidating=true;s->workerRunning=true;h.requestType(cc("dinv"),115);
    h.workerThread=std::thread([&]{worker(s,0);});
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(3);
    while(!native.closes){assert(std::chrono::steady_clock::now()<deadline);IOSleep(1);}
    h.drain();assert(!h.dinvReplies);Header wrong=ack;++wrong.request;assert(h.acknowledge(wrong)==-1);
    wrong=ack;wrong.uuid[0]^=1;assert(h.acknowledge(wrong)==-1);
    assert(!h.acknowledge(ack));while(!h.dinvReplies)h.pump();h.workerThread.join();
    assert(h.dinvStatus==0&&h.images==1&&!h.errors&&!h.pending);
  }
  // A failed enqueue or a nonzero guest ACK cannot produce a successful dinv,
  // retry an already delivered message, or keep native/surface loans alive.
  for(int ackError:{kBadState,INT32_MAX,0}){
    const bool sendFailure=ackError==0;
    Harness h;native.reset();h.admit(1);h.drain();h.invalidating=true;h.failSend=sendFailure;
    h.session()->workerRunning=true;h.requestType(cc("dinv"),115);
    h.workerThread=std::thread([&]{worker(h.session(),0);});
    while(!h.dinvReplies)h.pump(true,ackError);h.workerThread.join();
    assert(h.dinvStatus==kDecodeError&&h.errors==(sendFailure?0u:1u)&&native.closes==1);
  }
  // A lost ACK is bounded by the aggregate invalidate deadline (900 ms, inside
  // Apple's 1.1 s timeout), even though the ordinary guest deadline is 2 s.
  {Harness h;native.reset();h.admit(1);h.drain();h.invalidating=true;h.dropAck=true;
    h.session()->workerRunning=true;h.requestType(cc("dinv"),115);
    h.workerThread=std::thread([&]{worker(h.session(),0);});
    while(!h.dinvReplies)h.pump();h.workerThread.join();assert(h.dinvStatus==kDecodeError&&h.errors==1);}
  // Client destruction abandons a lost peer instead of spending its ACK budget.
  {Harness h;native.reset();h.admit(1);h.drain();h.invalidating=true;h.holdAck=true;
    h.session()->workerRunning=true;h.requestType(cc("dinv"),115);
    h.workerThread=std::thread([&]{worker(h.session(),0);});
    while(h.terminalHeaders.empty())h.pump();teardown(h.session());h.workerThread.join();h.drain();assert(!h.dinvReplies);}
  // A held asynchronous admission is accepted first, so that its one error Demt completes it. A synchronous original gets
  // the Demt and then its reply: the error reply alone would leave the picture outstanding in the guest.
  for(uint32_t flags:{0u,9u}){
    Harness h;native.reset();h.admit(1,flags,true);h.drain();h.invalidating=true;
    h.session()->workerRunning=true;h.requestType(cc("dinv"),115);
    h.workerThread=std::thread([&]{worker(h.session(),0);});
    while(!h.dinvReplies)h.pump();h.workerThread.join();assert(h.dinvStatus==0&&h.errors==1&&h.originalErrors==unsigned(!flags)&&h.admissions==unsigned(!!flags)&&!h.pending);
  }
}
static void failedFinishCase(){
  using pianovideo::stream::PublishedWindow;
  Harness h;
  native.reset();
  for(unsigned i=1;i<=PublishedWindow;++i)h.admit(i);
  h.admit(PublishedWindow+1,9,true);
  h.drain();
  auto *s=h.session();
  s->current=s->currentAccepted=true;
  s->currentToken=h.token(1);
  const uint8_t image[16]={1};
  h.holdAck=true;
  emitFrame(s,0,image);
  h.drain();
  assert(h.images==1&&h.pending==PublishedWindow);
  h.invalidating=true; // Accept terminal error callbacks in the guest model.

  WorkerSleepGate close;
  native.beforeClose=[&]{close.pause();};
  native.failPoll=1;
  h.launch();
  close.wait();
  {
    std::lock_guard guard(h.queueMutex);
    assert(h.messages.size()==1);
    const auto &reply=h.messages.front();
    int32_t info=-1;
    assert(paramS32(reply.data(),uint32_t(reply.size()),cc(",inf"),info)&&info==1);
  }
  h.drain();
  assert(s->firstError==-19&&!h.originalErrors&&h.admissions==PublishedWindow+1&&h.pending==PublishedWindow);
  // The held DecodeFrame returned, its picture still owed, while the earlier
  // Demt ACK is still pending. Finish arriving during CLOSE remains owned.
  h.requestType(cc("dfin"),200);
  h.drain();
  assert(s->finishWanted&&!h.dfinReplies);
  h.holdAck=false;
  assert(!h.acknowledge(h.lastImageAck));
  close.resume();
  while(!h.dfinReplies)h.pump();
  h.workerThread.join();
  assert(!h.pending&&h.dfinStatus==kDecodeError&&h.errors==PublishedWindow&&native.closes==1&&!s->finishWanted);
  for(const auto &[token,count]:h.completions){(void)token;assert(count==1);}
  h.requestType(cc("dfin"),201);h.drain();
  assert(h.dfinReplies==2&&h.dfinStatus==kDecodeError);
  native.beforeClose=nullptr;

  // Host requests from different workers share a PV transport's sequence.
  std::vector<std::thread> workers;
  constexpr unsigned lanes=8, requests=256;
  std::vector<uint64_t> ids(lanes*requests);
  for(unsigned lane=0;lane<lanes;++lane)
    workers.emplace_back([&,lane]{for(unsigned i=0;i<requests;++i)ids[lane*requests+i]=h.client->takeRequest();});
  for(auto &thread:workers)thread.join();
  std::sort(ids.begin(),ids.end());
  assert(ids.front()>0&&ids.back()-ids.front()==ids.size()-1&&std::adjacent_find(ids.begin(),ids.end())==ids.end());
  std::puts("VT failed finish PASS: held admission released before ACK, late finish answered after terminal tokens, unique request IDs");
}
static void emptyEncoderInventory(){
  Harness h(false);
  const uint8_t uuid[16]={1};
  uint8_t bytes[128];Writer w(bytes,sizeof bytes);
  w.header(cc("encs"),FlagRequest,uuid,900);w.u32(cc(",ver"),6);
  assert(!h.ingress(w,bytes));
  assert(h.messages.size()==1);
  const auto &reply=h.messages.front();
  Header hdr;Param list;int32_t version=0;
  assert(header(reply.data(),uint32_t(reply.size()),hdr)&&hdr.type==cc("encs")&&hdr.flags==FlagReply&&hdr.request==900);
  assert(!memcmp(hdr.uuid,uuid,sizeof uuid)&&!h.session());
  assert(paramS32(reply.data(),uint32_t(reply.size()),cc(",ver"),version)&&version==6);
  assert(param(reply.data(),uint32_t(reply.size()),cc(",enc"),list)&&list.type==cc("=pls"));
  Plist plist;uint8_t empty[64];
  const auto size=plist.write(plist.array(nullptr,0),empty,sizeof empty);
  assert(size&&list.size==size&&!memcmp(list.value,empty,size));
}

static void encoderOffDispatch()
{
  for (const char *args : {"piano-video=6 piano-video-enc=0", "piano-video-enc=0 piano-video-enc-vt=1"})
    assert(!pianovideo::enc::bootEnabled(args));
  for (bool withDecoder : {false, true}) {
    native.reset();
    Harness h(withDecoder);
    Session *const decoder = h.session();
    const uint32_t decoderId = decoder ? decoder->native : 0;
    const uint8_t unrelated[16] = {1};
    const uint8_t *uuid = decoder ? decoder->uuid : unrelated;
    h.messages.clear();
    const uint32_t sessions = droidvm_vthost_sessions, framesIn = droidvm_vthost_frames_in;
    auto request = [&](uint32_t type, uint64_t id) {
      uint8_t bytes[256];
      Writer w(bytes, sizeof bytes);
      w.header(type, FlagRequest, uuid, id);
      if (type == cc("+enc")) {
        Plist plist;
        w.u32(cc(",ver"), 6);
        w.s32(cc(",cod"), int32_t(cc("avc1")));
        w.plist(cc(",cid"), plist, plist.string("com.unixnu.pianovideo.encoder"));
      }
      assert(!h.ingress(w, bytes) && h.messages.size() == 1);
      auto reply = std::move(h.messages.front());
      h.messages.pop_front();
      Header header;
      assert(vtwire::header(reply.data(), uint32_t(reply.size()), header) && header.type == type &&
             header.flags == FlagReply && header.request == id && !memcmp(header.uuid, uuid, 16));
      return reply;
    };
    const auto inventory = request(cc("decs"), 901);
    const auto properties = decoder ? request(cc("dsup"), 902) : std::vector<uint8_t>{};
    uint64_t id = 903;
    for (uint32_t type : {cc("+enc"), cc("esta"), cc("Epba"), cc("epfr"), cc("efrm"), cc("ecfr"), cc("einv")}) {
      const auto reply = request(type, id++);
      int32_t error = 0;
      assert(paramS32(reply.data(), uint32_t(reply.size()), cc(",err"), error));
      assert(error == (decoder ? -12900 : kBadState));   // Unknown request on an owned decoder UUID.
    }
    assert(request(cc("decs"), 901) == inventory);
    if (decoder) assert(request(cc("dsup"), 902) == properties);
    assert(h.session() == decoder && droidvm_vthost_sessions == sessions && droidvm_vthost_frames_in == framesIn);
    assert(!native.opens && !native.prepares && !native.submits && !native.closes && !native.loans && !native.cancelled);
    if (decoder) {
      assert(decoder->native == decoderId && decoder->started && !decoder->stopping &&
             !decoder->workerRunning && !decoder->frames.pending);
      // Retire the harness's pre-started native reservation after checking parity.
      piano_video_native_cancel(decoderId);
      const auto reply = request(cc("dinv"), id);
      int32_t error = 0;
      assert(paramS32(reply.data(), uint32_t(reply.size()), cc(",err"), error) && !error && native.closes == 1);
    }
  }
}

// Independent reader for the bplist the host emits: check the nested inventory graph, not string substrings.
struct InventoryView {
  const uint8_t *p;uint32_t n;uint64_t count,top,table;unsigned offsetBytes;
  InventoryView(const uint8_t *bytes,uint32_t size):p(bytes),n(size){
    assert(n>=40&&!memcmp(p,"bplist00",8));const uint8_t *t=p+n-32;
    offsetBytes=t[6];assert(offsetBytes&&offsetBytes<=8&&t[7]==1);
    count=vtwire::be64(t+8);top=vtwire::be64(t+16);table=vtwire::be64(t+24);
    assert(top<count&&table+count*offsetBytes<=n-32);
  }
  uint64_t offset(uint64_t id)const{assert(id<count);uint64_t at=0;for(unsigned i=0;i<offsetBytes;++i)at=(at<<8)|p[table+id*offsetBytes+i];assert(at<table);return at;}
  uint8_t marker(uint64_t id)const{assert(id<count);return p[offset(id)];}
  const uint8_t *body(uint64_t id,unsigned kind,uint64_t &length)const{
    uint64_t at=offset(id);const uint8_t tag=p[at++];assert((tag>>4)==kind);length=tag&15;
    if(length==15){const unsigned bytes=1u<<(p[at++]&15);length=0;for(unsigned i=0;i<bytes;++i)length=(length<<8)|p[at++];}
    assert(at+length<=table);return p+at;
  }
  bool string(uint64_t id,const char *value)const{uint64_t bytes;const uint8_t *b=body(id,5,bytes);return strlen(value)==bytes&&!memcmp(b,value,bytes);}
  bool has(uint64_t dict,const char *name)const{uint64_t size;const uint8_t *b=body(dict,13,size);for(uint64_t i=0;i<size;++i)if(string(b[i],name))return true;return false;}
  uint64_t members(uint64_t dict)const{uint64_t size;body(dict,13,size);return size;}   // the keys a dictionary carries
  uint64_t key(uint64_t dict,const char *name)const{assert(has(dict,name));uint64_t size;const uint8_t *b=body(dict,13,size);for(uint64_t i=0;i<size;++i)if(string(b[i],name))return b[size+i];return 0;}
  int64_t integer(uint64_t id)const{uint64_t at=offset(id);assert(p[at]==0x13);return int64_t(vtwire::be64(p+at+1));}
};

static void checkVp9Capabilities(const InventoryView &view, uint64_t caps) {
  uint64_t profiles;
  const auto *ids = view.body(view.key(caps, "VTSupportedProfiles"), 10, profiles);
  assert(profiles == 2 && view.integer(ids[0]) == 0 && view.integer(ids[1]) == 2);
  for (const char *id : {"0", "2"}) {
    const auto support = view.key(view.key(caps, "VTPerProfileSupport"), id);
    assert(view.marker(view.key(support, "VTIsHardwareAccelerated")) == 9);
    assert(!view.has(support, "VTMaxDecodeLevel") && !view.has(support, "VTMaxPlaybackLevel"));
  }
}

// piano-video-codecs=MASK (bit0 vp09, bit1 av01): the stub codec lane. mask 0 is exactly today's behaviour — the query
// is unsupported, nothing is logged, nothing is counted, and the decs inventory keeps the two qualified entries byte for byte.
// An offered fourcc is answered as supported by the codec query, advertised in the decs inventory (so VideoToolbox has a PV
// candidate to select), gets a decoder, and its session create (dsta) is logged once and refused with the unsupported-format
// status; the ask is counted in machdep.piano_video_vt_state. No native session is opened: VT falls back to software with the
// core untouched.
static void codecMaskCases(){
  struct Case{uint32_t mask,fourcc;bool offered;};
  const Case cases[]={
    {0,cc("vp09"),false},{0,cc("av01"),false},       // off: exactly today's behaviour, both fourccs refused
    {1,cc("vp09"),true},{1,cc("av01"),false},        // bit0 offers vp09 only
    {2,cc("vp09"),false},{2,cc("av01"),true},        // bit1 offers av01 only
    {3,cc("vp09"),true},{3,cc("av01"),true},         // both offered
  };
  for(const Case &c:cases){
    piano_video_codecs_mask=c.mask;
    Harness h(false);native.reset();
    std::vector<std::string> captured;ioLogCapture=&captured;
    const uint64_t vp09=gVt.vp09Asked,av01=gVt.av01Asked,created=gVt.created;
    // The codec query: supported for an offered fourcc (with the stub's metadata), unsupported otherwise.
    h.messages.clear();h.codecQuery(c.fourcc);
    const auto &reply=h.messages.back();int32_t err=0;Param caps;
    assert(paramS32(reply.data(),uint32_t(reply.size()),cc(",err"),err)&&err==(c.offered?0:kUnsupported));
    const bool hasCaps=param(reply.data(),uint32_t(reply.size()),cc(",dca"),caps);
    assert(hasCaps==c.offered);
    if(!c.offered)assert(std::none_of(captured.begin(),captured.end(),[](const std::string &l){return l.find("vid-vp9")!=std::string::npos;}));
    else{
      Header hdr;int32_t version=0;
      assert(header(reply.data(),uint32_t(reply.size()),hdr)&&hdr.type==cc("dcap")&&hdr.flags==FlagReply&&hdr.request==10);
      assert(paramS32(reply.data(),uint32_t(reply.size()),cc(",ver"),version)&&version==6);
      assert(param(reply.data(),uint32_t(reply.size()),cc(",dca"),caps)&&caps.type==cc("=pls"));
      // The offered fourcc gets a decoder, and its session create is logged once and refused cleanly.
      h.messages.clear();
      assert(!h.createDecoder(c.fourcc)&&h.session()&&h.session()->selectedCodec==c.fourcc);
      assert(!h.startStub(c.fourcc,1920,1080));
      const auto &start=h.messages.back();
      assert(paramS32(start.data(),uint32_t(start.size()),cc(",err"),err)&&err==kUnsupported);
      // The clean refusal is the unsupported-format one: the decoder stays attached but unstarted with no native lease,
      // and the client's -dec frees it (VideoToolbox has taken its software decoder for this session).
      assert(h.session()&&!h.session()->started&&!h.session()->native&&h.session()->selectedCodec==c.fourcc);
      assert(!native.opens&&!native.prepares&&!native.closes&&!native.cancelled);
      h.messages.clear();h.requestType(cc("-dec"),31);assert(!h.session());
      char line[160];
      std::snprintf(line,sizeof line,"vid-vp9: dsta request for %c%c%c%c 1920x1080 from pid 1 (stub: refused, piano-video-codecs=%u)\n",
        char(c.fourcc>>24),char((c.fourcc>>16)&255),char((c.fourcc>>8)&255),char(c.fourcc&255),c.mask);
      assert(std::find(captured.begin(),captured.end(),line)!=captured.end());
    }
    // A fourcc no mask offers never gets a decoder, whatever the mask.
    h.messages.clear();
    assert(!h.createDecoder(cc("jpeg"))&&!h.session());
    {int32_t err=0;assert(paramS32(h.messages.back().data(),uint32_t(h.messages.back().size()),cc(",err"),err)&&err==kUnsupported);}
    assert(!h.session()&&!native.opens&&gVt.created==created+(c.offered?1u:0u));   // one decoder created and retired per offered fourcc
    const unsigned asked=c.offered?1u:0u;
    assert(gVt.vp09Asked==vp09+(c.fourcc==cc("vp09")?asked:0u)&&gVt.av01Asked==av01+(c.fourcc==cc("av01")?asked:0u));
    char text[1024];piano_video_vt_report(text,sizeof text);   // the line grew by the encoder counters
    if(!c.mask)assert(!std::strstr(text,"vp09-asked")&&!std::strstr(text,"av01-asked"));
    else{
      char askedText[64];
      std::snprintf(askedText,sizeof askedText,"vp09-asked %llu av01-asked %llu",
        (unsigned long long)gVt.vp09Asked,(unsigned long long)gVt.av01Asked);
      assert(std::strstr(text,askedText));
    }
    ioLogCapture=nullptr;
  }
  piano_video_codecs_mask=0;   // the default the rest of the suite runs against
}

// The decs inventory behind piano-video-codecs. mask 0 is byte for byte today's reply; an offered fourcc becomes a
// candidate VT can register, with the same six keys and rating as the qualified entries, the class id +dec selects and
// the stub's hardware-only capability dictionary. encs never gains a stub entry.
static unsigned codecInventoryCases(){
  struct InvCase{uint32_t mask;uint64_t count;const char *const fourccs[4];};   // the software HEVC entry follows each list
  const InvCase cases[]={
    {0,2,{"avc1","hvc1",""}},                    // off: exactly the two qualified entries
    {1,3,{"avc1","hvc1","vp09",""}},             // bit0 advertises vp09 only
    {2,3,{"avc1","hvc1","av01",""}},             // bit1 advertises av01 only
    {3,4,{"avc1","hvc1","vp09","av01"}},         // both advertised
  };
  auto request=[](uint32_t type,uint64_t id){
    Harness h(false);native.reset();
    uint8_t b[256],uuid[16]={};Writer w(b,sizeof b);w.header(type,FlagRequest,uuid,id);assert(!h.ingress(w,b));
    auto reply=std::move(h.messages.front());h.messages.pop_front();return reply;
  };
  // The mask-0 reply, rebuilt here from the contract's own qualified entries rather than from the host's inventory():
  // a golden the driver can drift away from. Same uuid and request id as the requests below, so the bytes compare.
  auto golden=[]{
    uint8_t b[4096],uuid[16]={};vtwire::Plist p;
    const int items[]={pianovideo::vtcontract::inventoryEntry(p,false,false),pianovideo::vtcontract::inventoryEntry(p,true,false),
      pianovideo::vtcontract::softwareHevcEntry(p)};
    const int list=p.array(items,3);
    Writer w(b,sizeof b);w.header(cc("decs"),FlagReply,uuid,901);w.plist(cc(",dec"),p,list);w.u32(cc(",ver"),6);
    return std::vector<uint8_t>(b,b+w.size());
  };
  piano_video_codecs_mask=0;
  const auto qualified=request(cc("decs"),901);
  assert(qualified==golden());   // the two qualified codec entries without stubs
  for(const InvCase &c:cases){
    piano_video_codecs_mask=c.mask;
    const auto reply=request(cc("decs"),901);
    assert(reply.size()<=4096);   // the host's inventory buffer bound; a reply that does not fit fails the send
    int32_t version=0;
    assert(paramS32(reply.data(),uint32_t(reply.size()),cc(",ver"),version)&&version==6);
    Param list;assert(param(reply.data(),uint32_t(reply.size()),cc(",dec"),list)&&list.type==cc("=pls"));
    const InventoryView view(list.value,list.size);
    uint64_t count;const auto *items=view.body(view.top,10,count);
    assert(count==c.count+1);
    // W-668: last in the list and last by rating, so VideoToolbox asks it only when the decoders before it refused the stream. It says
    // that it is no hardware, and only for 4:4:4. Without it a program that insists on hardware had no picture (-12910, GitHub #71).
    {
      const uint64_t entry=items[c.count];uint64_t n;
      const auto *types=view.body(view.key(entry,"VTCodecType"),10,n);
      assert(n==1&&view.string(types[0],"hvc1")&&view.members(entry)==6&&view.integer(view.key(entry,"VTRating"))==-1&&
        view.marker(view.key(entry,"IsPreferredInternalPlugin"))==8&&
        view.string(view.key(entry,"CMClassImplementationID"),PIANO_VT_DECODER_HEVC_SOFTWARE));
      const auto cap=view.key(entry,"VTDecoderCapabilities"),per=view.key(cap,"VTPerProfileSupport");
      const auto *profiles=view.body(view.key(cap,"VTSupportedProfiles"),10,n);
      assert(n==1&&view.integer(profiles[0])==4&&view.members(per)==1&&
        view.marker(view.key(view.key(per,"4"),"VTIsHardwareAccelerated"))==8);
    }
    for(uint64_t i=0;i<c.count;++i){
      const uint64_t entry=items[i];
      uint64_t number;const auto *types=view.body(view.key(entry,"VTCodecType"),10,number);
      assert(number==(i==1?2u:1u)&&view.string(types[0],c.fourccs[i]));
      if(i==1)assert(view.string(types[1],"hev1"));
      assert(view.members(entry)==6&&view.integer(view.key(entry,"VTRating"))==400&&
        view.marker(view.key(entry,"IsPreferredInternalPlugin"))==8);
      assert(view.string(view.key(entry,"CMClassImplementationName"),
        !strcmp(c.fourccs[i],"hvc1")?"PianoVideo native bounded HEVC Main Main10":
        !strcmp(c.fourccs[i],"vp09")?"PianoVideo native stub VP9":
        !strcmp(c.fourccs[i],"av01")?"PianoVideo native stub AV1":"PianoVideo native bounded AVC High"));
      assert(view.string(view.key(entry,"CMClassImplementationID"),
        !strcmp(c.fourccs[i],"hvc1")?"com.unixnu.pianovideo.decoder.hevc":
        !strcmp(c.fourccs[i],"vp09")?"com.unixnu.pianovideo.decoder.vp9":
        !strcmp(c.fourccs[i],"av01")?"com.unixnu.pianovideo.decoder.av1":"com.unixnu.pianovideo.decoder.avc"));
      const auto cap=view.key(entry,"VTDecoderCapabilities"),per=view.key(cap,"VTPerProfileSupport");
      uint64_t profiles;const auto *profileIds=view.body(view.key(cap,"VTSupportedProfiles"),10,profiles);
      if(i<2){   // the qualified avc1/hvc1, unchanged by the mask
        const bool hevc=!strcmp(c.fourccs[i],"hvc1");
        assert(profiles==3u&&view.integer(profileIds[0])==(hevc?1:66)&&view.integer(profileIds[1])==(hevc?2:77)&&
          view.integer(profileIds[2])==(hevc?3:100));
        const int level=hevc?120:42;   // the narrow envelopes this driver is qualified for (no wide boot argument here)
        const char *const profiles_[]={hevc?"1":"66",hevc?"2":"77",hevc?"3":"100"};
        for(const char *profile:profiles_){
          const auto support=view.key(per,profile);
          assert(view.marker(view.key(support,"VTIsHardwareAccelerated"))==9&&view.integer(view.key(support,"VTMaxDecodeLevel"))==level);
        }
        continue;
      }
      // The stub's metadata: hardware accelerated on profile 0 and no level, since nothing is decoded and nothing is bounded.
      assert(profiles==1u&&view.integer(profileIds[0])==0);
      const auto support=view.key(per,"0");
      assert(view.marker(view.key(support,"VTIsHardwareAccelerated"))==9&&!view.has(support,"VTMaxDecodeLevel")&&
        !view.has(support,"VTMaxPlaybackLevel"));
    }
    if(!c.mask)assert(reply==golden());   // off: byte for byte the reply this driver produced before the stub lane existed
    else assert(reply.size()>qualified.size());   // on: the candidate is added, never replacing the qualified entries
    // The encoder inventory keeps its own gate: the mask only touches decs.
    const auto encs=request(cc("encs"),902);
    Param enc;assert(param(encs.data(),uint32_t(encs.size()),cc(",enc"),enc)&&enc.type==cc("=pls"));
    const InventoryView encView(enc.value,enc.size);
    uint64_t encCount;encView.body(encView.top,10,encCount);assert(encCount==0);
    piano_video_codecs_mask=0;
  }
  return unsigned(sizeof(cases)/sizeof(*cases));
}

// machdep.piano_video_vp9_native=1 (with piano-video-codecs bit0): the vp09 lane runs native. The codec query answers
// with the native profile-0 dictionary, the decs entry is the native candidate's, an in-envelope dsta opens the session
// (open/prepare/worker like avc1) and a VP9 frame is admitted through the byte-0 walk; an out-of-envelope dsta declines
// V9d-style before any native reservation, and a bare fds (no vpcC) stays a plain rejected format.
static void vp9NativeCases(){
  piano_video_codecs_mask=1;piano_video_vp9_native=1;
  {
    Harness h(false);native.reset();
    std::vector<std::string> captured;ioLogCapture=&captured;
    h.messages.clear();h.codecQuery(cc("vp09"));
    int32_t err=0;Param caps;
    assert(!paramS32(h.messages.back().data(),uint32_t(h.messages.back().size()),cc(",err"),err)||!err);
    assert(param(h.messages.back().data(),uint32_t(h.messages.back().size()),cc(",dca"),caps));
    // In envelope: the native open/prepare ran, the decoder started, and the client's -dec closed it cleanly.
    h.messages.clear();
    assert(!h.createDecoder(cc("vp09"))&&h.session());
    const uint64_t asked=gVt.vp09Asked;
    assert(!h.startVp9(320,240));
    assert(gVt.vp09Asked==asked+1&&h.session()->started&&native.opens==1&&native.prepares==1);
    // The dsta dimensions reached the config the native prepare consumed (active and coded).
    assert(h.session()->config.s.width==320&&h.session()->config.s.height==240&&
      h.session()->config.s.codedWidth==320&&h.session()->config.s.codedHeight==240);
    assert(std::any_of(captured.begin(),captured.end(),[](const auto &line){
      return line.find("dsta native session")!=std::string::npos &&
             line.find("320x240 coded 320x240 codec 76703039 profile 0")!=std::string::npos;
    }));
    // pump cannot consume the Dpba (no ,err): lift it out of the queue wherever it sits.
    {std::lock_guard<std::mutex> l(h.queueMutex);
     bool received=false;
     for(auto it=h.messages.begin();it!=h.messages.end();++it){
       Header m;assert(header(it->data(),uint32_t(it->size()),m));
       if(m.type==cc("Dpba")){h.messages.erase(it);received=true;break;}
     }
     assert(received);}
    // The shim already runs the session's worker (kernelThreadJoinTarget): one submit through the real pump.
    assert(!h.submitFrameVp9(h.session()->uuid,h.token(1),1)&&h.pending==1);
    for(unsigned i=0;i<2000&&native.submits==0;++i)std::this_thread::sleep_for(std::chrono::milliseconds(1));
    h.drain();
    assert(native.submits>=1);   // the shim counts attempts (submitLimit 0 back-pressures every one)
    h.invalidating=true;
    h.requestType(cc("dinv"),36);
    while(!h.invalidateReplies.count(36))h.pump();
    h.workerThread.join();h.drain();
    assert(h.invalidateReplies.at(36)==0&&native.cancelled&&native.closes==1);
    {auto *vp9s=h.session();assert(vp9s&&!vp9s->workerRunning&&!vp9s->native&&!vp9s->frames.pending);}
    h.invalidating=false;
    h.messages.clear();h.requestType(cc("-dec"),361);assert(!h.session());
    // Out of hardware bounds: declined before any native reservation.
    native.reset();
    h.messages.clear();
    assert(!h.createDecoder(cc("vp09"))&&h.session());
    assert(!h.startVp9(8194,2160));
    int32_t err2=0;
    assert(paramS32(h.messages.back().data(),uint32_t(h.messages.back().size()),cc(",err"),err2)&&err2==kUnsupported);
    assert(!native.opens&&!native.prepares);
    h.messages.clear();h.requestType(cc("-dec"),37);assert(!h.session());
    // A bare fds (no vpcC) is a rejected format, not an envelope decline; the core stays untouched.
    native.reset();
    h.messages.clear();
    assert(!h.createDecoder(cc("vp09"))&&h.session());
    const unsigned declined=gVt.declined,rejected=gVt.rejected;
    assert(!h.startStub(cc("vp09"),1280,720));
    assert(!native.opens&&gVt.declined==declined&&gVt.rejected==rejected+1);
    {char text[4096],line[160];piano_video_vt_report(text,sizeof text);
     std::snprintf(line,sizeof line,"\nlast-rejected vp09 1280x720 decision vpcC-missing-or-duplicate pid %d\n",h.client->pid);
     assert(std::strstr(text,line));}
    h.messages.clear();h.requestType(cc("-dec"),38);assert(!h.session());
    // The decs entry is the native candidate's; the switch alone changes nothing at mask 0.
    piano_video_codecs_mask=0;
    {Harness g(false);uint8_t b[256],uuid[16]={};Writer w(b,sizeof b);w.header(cc("decs"),FlagRequest,uuid,39);assert(!g.ingress(w,b));
     Param list;assert(param(g.messages.back().data(),uint32_t(g.messages.back().size()),cc(",dec"),list));
     const InventoryView view(list.value,list.size);uint64_t count;view.body(view.top,10,count);
     assert(count==3);}   // the two qualified entries and the software HEVC entry
    piano_video_codecs_mask=1;
    {Harness g(false);uint8_t b[4096],uuid[16]={};Writer w(b,sizeof b);w.header(cc("decs"),FlagRequest,uuid,40);assert(!g.ingress(w,b));
     Param list;assert(param(g.messages.back().data(),uint32_t(g.messages.back().size()),cc(",dec"),list));
     const InventoryView view(list.value,list.size);uint64_t count;const auto *items=view.body(view.top,10,count);
     assert(count==4);
     uint64_t number;const auto *types=view.body(view.key(items[2],"VTCodecType"),10,number);
     assert(number==1&&view.string(types[0],"vp09"));
     assert(view.string(view.key(items[2],"CMClassImplementationName"),"PianoVideo native bounded VP9 profiles 0/2"));
     assert(view.string(view.key(items[2],"CMClassImplementationID"),"com.unixnu.pianovideo.decoder.vp9"));
     checkVp9Capabilities(view,view.key(items[2],"VTDecoderCapabilities"));}
    ioLogCapture=nullptr;
  }
  piano_video_vp9_native=0;piano_video_codecs_mask=0;   // the defaults the rest of the suite runs against
}

// machdep.piano_video_av1_native: with the switch off, mask bit1's av01 lane stays byte for byte
// the stub refusal — the stub dictionary, the -12910 dsta refusal counted in av01-asked, no native session. With
// the switch on: the native profile-0 dictionary, the native decs entry, an in-envelope dsta opens the session
// (open/prepare/worker like avc1/vp09) and one complete temporal unit is admitted through the OBU walk; an
// out-of-envelope dsta declines V9d-style before any native reservation, and a bare fds (no av1C) stays a plain
// rejected format.
static void av1NativeCases(){
  piano_video_codecs_mask=2;
  {
    // The switch off: today's declined path, byte for byte.
    Harness h(false);native.reset();
    std::vector<std::string> captured;ioLogCapture=&captured;
    h.messages.clear();h.codecQuery(cc("av01"));
    int32_t err=0;Param caps;
    assert(!paramS32(h.messages.back().data(),uint32_t(h.messages.back().size()),cc(",err"),err)||!err);
    assert(param(h.messages.back().data(),uint32_t(h.messages.back().size()),cc(",dca"),caps));
    h.messages.clear();
    assert(!h.createDecoder(cc("av01"))&&h.session());
    const uint64_t asked=gVt.av01Asked;
    assert(!h.startStub(cc("av01"),320,240));
    assert(gVt.av01Asked==asked+1&&h.session()&&!h.session()->started&&!native.opens&&!native.prepares);
    int32_t err2=0;
    assert(paramS32(h.messages.back().data(),uint32_t(h.messages.back().size()),cc(",err"),err2)&&err2==kUnsupported);
    char line[160];
    std::snprintf(line,sizeof line,"vid-vp9: dsta request for av01 320x240 from pid 1 (stub: refused, piano-video-codecs=2)\n");
    assert(std::find(captured.begin(),captured.end(),line)!=captured.end());
    h.messages.clear();h.requestType(cc("-dec"),41);assert(!h.session());
  }
  piano_video_av1_native=1;
  {
    Harness h(false);native.reset();
    std::vector<std::string> captured;ioLogCapture=&captured;
    h.messages.clear();h.codecQuery(cc("av01"));
    int32_t err=0;Param caps;
    assert(!paramS32(h.messages.back().data(),uint32_t(h.messages.back().size()),cc(",err"),err)||!err);
    assert(param(h.messages.back().data(),uint32_t(h.messages.back().size()),cc(",dca"),caps));
    // In envelope: the native open/prepare ran, the decoder started, and the client's dinv closed it cleanly.
    h.messages.clear();
    assert(!h.createDecoder(cc("av01"))&&h.session());
    const uint64_t asked=gVt.av01Asked;
    assert(!h.startAv1(320,240));
    assert(gVt.av01Asked==asked+1&&h.session()->started&&native.opens==1&&native.prepares==1);
    // The dsta dimensions reached the config the native prepare consumed (active and coded).
    assert(h.session()->config.s.width==320&&h.session()->config.s.height==240&&
      h.session()->config.s.codedWidth==320&&h.session()->config.s.codedHeight==240&&
      h.session()->config.s.profile==0&&h.session()->config.s.level==12&&h.session()->config.depth==8);
    assert(std::any_of(captured.begin(),captured.end(),[](const auto &line){
      return line.find("dsta native session")!=std::string::npos &&
             line.find("320x240 coded 320x240 codec 61763031 profile 0")!=std::string::npos;
    }));
    {std::lock_guard<std::mutex> l(h.queueMutex);
     bool received=false;
     for(auto it=h.messages.begin();it!=h.messages.end();++it){
       Header m;assert(header(it->data(),uint32_t(it->size()),m));
       if(m.type==cc("Dpba")){h.messages.erase(it);received=true;break;}
     }
     assert(received);}
    // The shim already runs the session's worker (kernelThreadJoinTarget): one TU through the real pump.
    assert(!h.submitFrameAv1(h.session()->uuid,h.token(1),1)&&h.pending==1);
    for(unsigned i=0;i<2000&&native.submits==0;++i)std::this_thread::sleep_for(std::chrono::milliseconds(1));
    h.drain();
    assert(native.submits>=1);   // the shim counts attempts (submitLimit 0 back-pressures every one)
    h.invalidating=true;
    h.requestType(cc("dinv"),46);
    while(!h.invalidateReplies.count(46))h.pump();
    h.workerThread.join();h.drain();
    assert(h.invalidateReplies.at(46)==0&&native.cancelled&&native.closes==1);
    {auto *as=h.session();assert(as&&!as->workerRunning&&!as->native&&!as->frames.pending);}
    h.invalidating=false;
    h.messages.clear();h.requestType(cc("-dec"),461);assert(!h.session());
    // Out of hardware bounds: declined before any native reservation.
    native.reset();
    h.messages.clear();
    assert(!h.createDecoder(cc("av01"))&&h.session());
    assert(!h.startAv1(8194,2160));
    int32_t err3=0;
    assert(paramS32(h.messages.back().data(),uint32_t(h.messages.back().size()),cc(",err"),err3)&&err3==kUnsupported);
    assert(!native.opens&&!native.prepares);
    h.messages.clear();h.requestType(cc("-dec"),47);assert(!h.session());
    // A bare fds (no av1C) is a rejected format, not an envelope decline; the core stays untouched.
    native.reset();
    h.messages.clear();
    assert(!h.createDecoder(cc("av01"))&&h.session());
    const unsigned declined=gVt.declined,rejected=gVt.rejected;
    assert(!h.startStub(cc("av01"),1280,720));
    assert(!native.opens&&gVt.declined==declined&&gVt.rejected==rejected+1);
    h.messages.clear();h.requestType(cc("-dec"),48);assert(!h.session());
    // The decs entry is the native candidate's.
    {Harness g(false);uint8_t b[4096],uuid[16]={0x5};Writer w(b,sizeof b);w.header(cc("decs"),FlagRequest,uuid,49);assert(!g.ingress(w,b));
     Param list;assert(param(g.messages.back().data(),uint32_t(g.messages.back().size()),cc(",dec"),list));
     const InventoryView view(list.value,list.size);uint64_t count;const auto *items=view.body(view.top,10,count);
     assert(count==4);
     uint64_t number;const auto *types=view.body(view.key(items[2],"VTCodecType"),10,number);
     assert(number==1&&view.string(types[0],"av01"));
     assert(view.string(view.key(items[2],"CMClassImplementationName"),"PianoVideo native bounded AV1 Main"));
     assert(view.string(view.key(items[2],"CMClassImplementationID"),"com.unixnu.pianovideo.decoder.av1"));
     const auto cap=view.key(items[2],"VTDecoderCapabilities"),per=view.key(cap,"VTPerProfileSupport");
     uint64_t profiles;const auto *ids=view.body(view.key(cap,"VTSupportedProfiles"),10,profiles);
     assert(profiles==1u&&view.integer(ids[0])==0);
     const auto support=view.key(per,"0");
     assert(view.marker(view.key(support,"VTIsHardwareAccelerated"))==9&&!view.has(support,"VTMaxDecodeLevel")&&
       !view.has(support,"VTMaxPlaybackLevel"));}
    ioLogCapture=nullptr;
  }
  // The switch alone changes nothing at mask 0: no av01 entry, no av01 dcap.
  piano_video_codecs_mask=0;
  {Harness g(false);native.reset();uint8_t b[256],uuid[16]={0x6};Writer w(b,sizeof b);w.header(cc("decs"),FlagRequest,uuid,50);assert(!g.ingress(w,b));
   Param list;assert(param(g.messages.back().data(),uint32_t(g.messages.back().size()),cc(",dec"),list));
   const InventoryView view(list.value,list.size);uint64_t count;view.body(view.top,10,count);
   assert(count==3);}
  {Harness g(false);native.reset();std::vector<std::string> captured;ioLogCapture=&captured;
   uint8_t b[128],uuid[16]={0x7};Writer w(b,sizeof b);w.header(cc("dcap"),FlagRequest,uuid,51);w.s32(cc(",cod"),int32_t(cc("av01")));w.u32(cc(",ver"),6);
   assert(!g.ingress(w,b));
   int32_t err=0;
   assert(paramS32(g.messages.back().data(),uint32_t(g.messages.back().size()),cc(",err"),err)&&err==kUnsupported);
   ioLogCapture=nullptr;}
  piano_video_av1_native=0;piano_video_codecs_mask=0;   // the defaults the rest of the suite runs against
}

// Exercise real dsta/status and its order relative to native open and prepare.
static void wideStartMatrix() {
  using A = pianovideo::codec::Admission;
  unsigned cases = 0;
  const auto start = [&](bool hevc, unsigned width, unsigned height, const std::vector<uint8_t> &config, A expected, bool unknown=false) {
    Harness h(false);
    native.reset();
    assert(!h.createDecoder(hevc ? cc("hvc1") : cc("avc1")));
    auto &stats = hevc ? hevcStats : avcStats;
    const auto before = stats;
    assert(!h.startAvc(width,height,config.data(),unsigned(config.size()),hevc));
    const bool pass = pianovideo::codec::allowed(expected);
    int32_t err;
    assert(paramS32(h.messages.back().data(),uint32_t(h.messages.back().size()),cc(",err"),err));
    assert(err == (pass ? 0 : kUnsupported) && native.opens == pass && native.prepares == pass && !native.submits);
    assert(stats.wide == before.wide + (expected == A::Wide) && stats.narrow == before.narrow + (expected == A::Narrow));
    assert(stats.rate == before.rate && stats.unknown == before.unknown + (expected == A::Timing));
    assert(stats.level == before.level + (expected == A::Level) && stats.workload == before.workload + (expected == A::Workload));
    assert(stats.admitUnknown == before.admitUnknown + (pass && unknown));
    assert(stats.envelope == before.envelope + (expected == A::Envelope));
    if (pass) {
      h.removeUuid(h.session()->uuid);
      h.workerThread.join();
      assert(native.closes == 1);
    }
    ++cases;
  };
  for (bool held : {false,true}) {
    wideHeld = held;
    for (const auto &row : {std::pair{30u,1u},{60000,1001},{60,1},{60001,1000},{120,1},{240,1}}) {
      const auto [n,d] = row;
      const bool slow = n == 30;
      const auto want = A::Wide;
      avcfixture::Stream avc(3840,2160,slow ? 51 : 52,4,4,100,0,2*n,d);
      start(false,3840,2160,avc.avcc,want);
      for (unsigned depth : {8u,10u}) {
        hevcfixture::Vui rate{.units=d,.scale=n,.ticks=1};
        hevcfixture::Fixture h(depth,true,3840,2160,slow ? 150 : 153,0,2,&rate);
        start(true,3840,2160,h.hvcc,want);
      }
    }
    for (unsigned level : {51u,52u})
      start(false,3840,2160,avcfixture::Stream(3840,2160,level,4,4,100,0,120,1,false).avcc,A::Wide,true);
    for (unsigned level : {150u,153u})
      start(true,3840,2160,hevcfixture::Fixture(10,true,3840,2160,level).hvcc,A::Wide,true);
    start(false,1920,1080,avcfixture::Stream(1920,1080,42).avcc,A::Narrow);
    start(true,1920,1080,hevcfixture::Fixture(10).hvcc,A::Narrow);
  }
  const hevcfixture::Vui rate{.scale=60,.ticks=1}, other{.scale=30,.ticks=1}, unbound{.scale=30};
  start(true,3840,2160,hevcfixture::Fixture(10,true,3840,2160,183,0,2,&rate).hvcc,A::Wide);
  start(true,3840,2160,hevcfixture::Fixture(10,true,3840,2160,150,0,2,&rate).hvcc,A::Wide);
  start(true,3840,2160,hevcfixture::Fixture(10,true,3840,2160,153,0,2,&rate,&other).hvcc,A::Wide);
  start(true,3840,2160,hevcfixture::Fixture(10,true,3840,2160,153,0,2,&unbound).hvcc,A::Wide,true);
  start(true,3840,2160,hevcfixture::Fixture(10,true,3840,2160,183).hvcc,A::Wide,true);
  auto conflicting = hevcfixture::Fixture(10,true,3840,2160,153,0,2,&rate).hvcc;
  conflicting[21] |= 0x40; conflicting[19] = 30; // declared constant 30 fps against fixed 60
  start(true,3840,2160,conflicting,A::Wide);
  // W-632: a camera's 4:2:2 (profile 4) is no work for the core, and the state says what it was.
  {Harness h(false);native.reset();assert(!h.createDecoder(cc("hvc1")));
   auto camera = hevcfixture::Fixture(10,true,3840,2160,153,0,2,&rate,nullptr,4).hvcc;
   camera[16] = 0xfe;
   assert(!h.startAvc(3840,2160,camera.data(),unsigned(camera.size()),true) && !native.opens);
   char text[4096],line[200];piano_video_vt_report(text,sizeof text);
   std::snprintf(line,sizeof line,"\nlast-rejected hvc1 3840x2160 decision hvcC-configuration pid %d\n"
     "last-rejected-hevc profile 4 chroma 2 bits 10\n",h.client->pid);
   assert(std::strstr(text,line));}
  start(true,3840,2160,hevcfixture::Fixture(8,true,3840,2160,153,0,2,&rate,nullptr,3).hvcc,A::Wide);
  start(false,4096,2160,avcfixture::Stream(4096,2160,52,4,4,100,0,120,1).avcc,A::Wide);
  start(false,3840,2160,avcfixture::Stream(3840,2160,51,4,4,100,0,120,1).avcc,A::Wide);
  start(false,3840,2160,avcfixture::Stream(3840,2160,60,4,4).avcc,A::Wide);
  start(false,3840,2160,avcfixture::Stream(3840,2160,52,4,4,100,0,120,1,false).avcc,A::Wide,true);
  start(false,1920,1080,avcfixture::Stream(1920,1080,42).avcc,A::Narrow);
  wideHeld = false; native.reset();
  std::printf("Wide VT start matrix: %u rows passed with open/prepare and per-codec reason checks\n",cases);
}
// A fast media clock must keep the lease and continue completing earlier tokens.
static void measuredSession(bool hevc, vtclient::Identity identity={}) {
  Harness h(false,identity);
  const bool webKit=identity.kind==vtclient::Kind::WebKitGpu;
  const auto clientBefore=h.client->stats();
  native.reset(); native.direct=!hevc; native.copyNoShow=hevc; native.submitLimit=1000; h.allowEmpty=true;
  wideHeld=true;
  const avcfixture::Stream avc(3840,2160,51,4,4,100,0,120,1,false);
  const hevcfixture::Fixture main10(10,true,3840,2160,150);
  const auto &config=hevc?main10.hvcc:avc.avcc;
  const auto au=avcfixture::lengthPrefixed({hevc?main10.slice():avc.idr()});
  const auto &stats=hevc?hevcStats:avcStats;
  const auto before=stats;
  assert(!h.createDecoder(hevc?cc("hvc1"):cc("avc1")));
  assert(!h.startAvc(3840,2160,config.data(),unsigned(config.size()),hevc));
  assert(h.messages.size()==3); // +dec reply, Dpba attributes, dsta reply
  int32_t status;
  assert(paramS32(h.messages.back().data(),uint32_t(h.messages.back().size()),cc(",err"),status) && !status);
  h.messages.clear();
  assert(stats.admitUnknown==before.admitUnknown+1 && native.opens==1 && native.prepares==1);
  auto *s=h.session();
  unsigned accepted=0;
  int64_t pts=0;
  for(unsigned i=1; i<=120; ++i) {
    const int rc=h.submitLargeFrame(s->uuid,h.token(i),i,au,11,pts,24000);
    assert(!rc);
    ++accepted;
    // Keep one prior FBD outstanding through the rate change.
    if(i>1) while(h.empties<i-1)h.pump();
    pts += i>48?80:800;
  }
  assert(accepted==120 && stats.measuredTrips==before.measuredTrips);
  assert(stats.measuredMilliFps>=299990 && stats.measuredMilliFps<=300010);
  assert(h.client->stats().admitted==clientBefore.admitted+1 && h.client->stats().declined==clientBefore.declined);
  h.requestType(cc("dfin"),555);while(!h.dfinReplies)h.pump();
  assert(!h.dfinStatus && !h.pending && h.empties==accepted && lastMediaMbps>pianovideo::codec::kCoreMbps);
  h.requestType(cc("dinv"),556);while(!h.dinvReplies)h.pump();
  h.workerThread.join();h.drain();assert(!h.dinvStatus);
  assert(native.opens==native.closes && native.releases==accepted && !native.loans);
  assert(!s->firstError && !s->completionError && !s->closeError && !h.errors);
  for(const auto &item:h.completions)assert(item.second==1);
  h.requestType(cc("-dec"),557);
  if (webKit) {
    ++h.epoch;
    assert(!h.createDecoder(cc("hvc1")) && !h.startAvc(3840,2160,config.data(),unsigned(config.size()),true));
    assert(native.opens==2);
    h.removeUuid(h.session()->uuid);h.workerThread.join();
    wideHeld=false;native.reset();
    std::puts("WebKit HEVC: sustained 300 fps media clock, clean drain and reopen");
    return;
  }
  ++h.epoch;
  assert(!h.createDecoder() && !h.startDecoder());
  assert(native.opens==2 && native.prepares==2);
  h.removeUuid(h.session()->uuid);h.workerThread.join();assert(native.closes==2);
  wideHeld=false;native.reset();
}

static int replyStatus(const Harness &h) {
  const auto &reply = h.messages.back();
  int32_t error;
  assert(paramS32(reply.data(),uint32_t(reply.size()),cc(",err"),error));
  return error;
}
static void dropWireType(Harness &h,uint32_t type){
  std::lock_guard<std::mutex> l(h.queueMutex);
  h.messages.erase(std::remove_if(h.messages.begin(),h.messages.end(),[&](const auto &m){
    Header header;return vtwire::header(m.data(),uint32_t(m.size()),header)&&header.type==type;
  }),h.messages.end());
}

// Row 66 (REA-row66-keep-hwdecode): WallpaperAerialsExtension releases its VTDecompressionSession without an
// Invalidate while asynchronous frames are tracked; Apple's paravirtualized decoder then re-enters its storage lock
// when the tracked frame completes (_os_unfair_lock_recursive_abort). Its DecodeFrame sends the final dfrm fragment
// sync-with-reply and blocks on our answer even for an async-flagged frame, so that client (p_comm "WallpaperAerials")
// runs on the legacy synchronous path: the async flag is cleared at admission, the pipeline is off for its session and
// each dfrm reply follows its Demt ACK. When DecodeFrame returns the callback has run and no frame is tracked. Hardware
// decode stays; one row66 sync-completion line per process. Every other client name keeps the pipelined admission reply.
static void aerialsSynchronousCase(){
  native.reset();
  const auto nameClient=[](Harness &h,const char *name){
    std::memset(h.client->name,0,sizeof h.client->name);std::strcpy(h.client->name,name);
  };
  const auto logged=[](const std::vector<std::string> &log,const char *needle){
    return std::count_if(log.begin(),log.end(),[&](const std::string &line){return line.find(needle)!=std::string::npos;});
  };
  const auto queued=[](Harness &h,uint32_t type){   // the receive queue's waiting messages of one wire type
    std::lock_guard<std::mutex> l(h.queueMutex);unsigned n=0;
    for(const auto &m:h.messages){Header header;if(vtwire::header(m.data(),uint32_t(m.size()),header)&&header.type==type)++n;}
    return n;
  };
  const auto front=[](Harness &h){   // waits for the next wire message and returns a copy; pump() still consumes it
    std::vector<uint8_t> b;std::unique_lock<std::mutex> l(h.queueMutex);
    assert(h.cv.wait_for(l,std::chrono::seconds(3),[&]{return !h.messages.empty();}));
    b=h.messages.front();return b;
  };
  const auto settled=[](Session *s){   // the record is retired and nothing is current: no frame remains tracked
    IOLockLock(s->lock);const bool idle=!s->frames.pending&&!s->frames.published()&&!s->current;IOLockUnlock(s->lock);return idle;
  };
  const auto until=[](auto ready){   // bounded wait for the worker's next step
    const auto end=std::chrono::steady_clock::now()+std::chrono::seconds(3);
    while(!ready()){assert(std::chrono::steady_clock::now()<end);std::this_thread::sleep_for(std::chrono::milliseconds(1));}
  };
  const auto replyBytes=[](const uint8_t *uuid,uint64_t request,int32_t error,uint32_t info){
    uint8_t b[128];Writer w(b,sizeof b);w.header(cc("dfrm"),FlagReply,uuid,request);w.s32(cc(",err"),error);w.u32(cc(",inf"),info);
    return std::vector<uint8_t>(b,b+w.size());
  };
  const uint32_t sessions=droidvm_vthost_sessions;const auto created=gVt.created;
  assert(!strcmp(kAerialsName,"WallpaperAerials") && sizeof kAerialsName==17);   // p_comm: the 25-character name never reaches us
  assert(piano_video_vt_pipeline==1 && pianovideo::decodeQuiet==1);   // the defaults every other client runs under
  // 1. The aerial's own shape: hvc1 +dec creates a Session (status 0, no refusal line, no decline) and the 4K Main10
  //    dsta opens the native decoder with the pipeline off. One row66 sync-completion line per process, across the
  //    client's decoder churn: its second decoder starts the same way and logs nothing more.
  {
    Harness h(false);nameClient(h,"WallpaperAerials");
    const hevcfixture::Fixture main10(10,true,3840,2160,150);
    const auto before=h.client->stats();
    std::vector<std::string> log;ioLogCapture=&log;
    assert(!h.createDecoder(cc("hvc1")) && h.session() && replyStatus(h)==0);
    auto *s=h.session();
    assert(s->syncCompletion && logged(log,"row66")==0 && droidvm_vthost_sessions==sessions+1 && gVt.created==created+1);
    assert(h.client->stats().admitted==before.admitted && h.client->stats().declined==before.declined);
    for(const auto *p:h.client->parked)assert(!p);
    for(unsigned round=1;round<=2;++round){
      wideHeld=true;
      assert(!h.startAvc(3840,2160,main10.hvcc.data(),unsigned(main10.hvcc.size()),true));
      wideHeld=false;
      assert(replyStatus(h)==0 && s->started && s->syncCompletion && !s->pipeline && native.opens==round && native.prepares==round);
      assert(h.client->stats().admitted==before.admitted+round && h.client->stats().declined==before.declined);
      h.messages.clear();   // the +dec reply, Dpba attributes and dsta reply
      assert(logged(log,"row66 sync-completion: dsta pid 1 name WallpaperAerials native session ")==1);
      assert(logged(log,"codec 68766331 async-flag-cleared 1 pipeline 0 dfrm-reply-after-Demt-ACK 1 hardware-decode 1")==1);
      h.invalidating=true;h.dinvReplies=0;h.requestType(cc("dinv"),300+round);
      while(!h.dinvReplies)h.pump();
      h.workerThread.join();h.drain();
      assert(h.dinvStatus==0&&!h.pending&&native.closes==round&&!native.loans&&native.cancelled&&!s->workerRunning&&!s->native);
      h.requestType(cc("-dec"),310+round);assert(!h.client->live[0]);
      if(round==1){
        ++h.epoch;assert(!h.createDecoder(cc("hvc1")) && replyStatus(h)==0);
        s=h.session();assert(s&&s->syncCompletion&&logged(log,"row66")==1&&gVt.created==created+2);h.invalidating=false;
      }
    }
    ioLogCapture=nullptr;
    assert(droidvm_vthost_sessions==sessions+2 && logged(log,"refused")==0);
  }
  // 2. Frames, direct output (the tablet's mode): an async-flagged dfrm (,dfl 9) from the aerials client gets no reply at
  //    admission. Dbuf, Demt, and only after the guest's Demt ACK exactly one dfrm reply ",err 0 ,,inf 0" for that request
  //    (the legacy synchronous path); its record is retired with it, so nothing of the frame is tracked once DecodeFrame
  //    can return. A failed picture: one error Demt, then one error original. A declined dfrm: its error return alone.
  //    Invalidate with a picture in the hardware: one error original and no Demt, and the dinv reply still goes out.
  {
    Harness h(false);nameClient(h,"WallpaperAerials");
    native.reset();native.direct=true;native.plan=0;native.submitLimit=1000;IOMemoryDescriptor::inOut=0;
    {std::lock_guard<std::mutex> l(lookup.mutex);lookup.entered=false;lookup.proceed=true;lookup.locked=false;
     lookup.held=lookup.released=lookup.locks=lookup.unlocks=0;}
    uint8_t avcc[38];Harness::avcConfig(avcc);
    std::vector<std::string> log,workerLog;ioLogCapture=&log;workerLogCapture=&workerLog;pianovideo::decodeQuiet=0;
    assert(!h.createDecoder(cc("avc1")) && !h.startAvc(320,240,avcc,sizeof avcc));
    auto *s=h.session();h.serve(new TestSurface);h.allowEmpty=true;h.syncOriginals=true;
    const uint8_t *uuid=s->uuid;
    assert(replyStatus(h)==0 && s->started && s->syncCompletion && !s->pipeline && s->direct && native.opens==1);
    assert(logged(log,"row66 sync-completion: dsta pid 1 name WallpaperAerials")==1);   // this process's one line
    h.messages.clear();
    for(unsigned i=1;i<=6;++i){
      assert(!h.submitFrame(uuid,h.token(i),i,9));
      {IOLockLock(s->lock);auto *f=s->frames.find(h.token(i));
       assert(f&&f->completion.synchronous&&f->completion.request==100+i&&!(f->flags&1));IOLockUnlock(s->lock);}
      assert(h.admissions==i-1 && !queued(h,cc("dfrm")));   // no reply at admission, whatever reaches the wire first
      while(h.images<i)h.pump();
      assert(front(h)==replyBytes(uuid,100+i,0,0));   // after the Demt ACK: the one original release, ,err 0 ,inf 0
      assert(h.pump() && h.admissions==i);
      until([&]{return settled(s);});
      {IOLockLock(s->lock);assert(!s->frames.find(h.token(i))&&s->frames.highWater==1);IOLockUnlock(s->lock);}
    }
    assert(h.images==6&&h.dbufs==6&&native.submits==6&&native.armsDirect==6&&native.releases==6&&s->directPictures==6);
    // A failed picture: the guest refuses the destination; one error Demt completes it, one error original releases the call.
    h.dbufError=kDecodeError;
    assert(!h.submitFrame(uuid,h.token(7),7,9));
    while(h.errors<1)h.pump();
    assert(h.pump()&&h.originalErrors==1&&h.admissions==6&&h.empties==1&&h.completions[h.token(7)]==1);
    until([&]{return settled(s);});
    h.dbufError=0;
    // A declined dfrm (ssiz off the sample length): the error return is its only answer; no Demt, no reply, no record.
    assert(h.submitFrame(uuid,h.token(8),8,9,4)==kBadData);
    {IOLockLock(s->lock);assert(!s->frames.find(h.token(8)));IOLockUnlock(s->lock);}
    assert(settled(s));
    {std::lock_guard<std::mutex> l(h.queueMutex);assert(h.messages.empty());}
    assert(h.admissions==6&&h.originalErrors==1&&h.images==6&&h.empties==1&&h.errors==1&&!h.completions.count(h.token(8)));
    assert(logged(log,"dfrm refused request 108")==1 && logged(log,"V7e: admission reply")==0 && logged(log,"V7e: admission held")==0);
    // Invalidate with a picture armed in the hardware: its original gets one error Demt and then its error reply; dinv answers after them.
    native.hold=true;
    assert(!h.submitFrame(uuid,h.token(8),8,9));
    {const auto end=std::chrono::steady_clock::now()+std::chrono::seconds(3);   // answer its Dbuf on the way
     while(!native.armed){assert(std::chrono::steady_clock::now()<end);h.pump(false);std::this_thread::yield();}}
    assert(native.armsDirect==7);
    {std::lock_guard<std::mutex> l(lookup.mutex);assert(lookup.locked&&lookup.held==1);}
    h.invalidating=true;h.allowEmpty=false;h.requestType(cc("dinv"),140);
    while(!h.dinvReplies)h.pump();
    h.workerThread.join();h.drain();
    assert(h.dinvStatus==0&&!h.pending&&h.originalErrors==2&&h.admissions==6&&h.images==6&&h.errors==2&&h.empties==1);
    assert(native.closes==1&&!native.loans&&native.cancelled&&native.releases==7&&s->directPictures==6&&s->directEmpty==1);
    assert(!s->workerRunning&&!s->native&&s->frames.pending==0);
    for(const auto &[t,n]:h.completions){(void)t;assert(n==1);}
    {std::lock_guard<std::mutex> l(lookup.mutex);assert(!lookup.held&&!lookup.locked);}
    assert(logged(log,"V6: accepted session")==8 && logged(log,"V9: sync admitted token")==8);   // eight frames, each a synchronous original
    assert(logged(workerLog,"V9: sync reply token")==8 && logged(workerLog,"status 0 after-Demt-ACK 1 sent 1")==6);
    assert(logged(workerLog,"after-Demt-ACK 1")==8);   // six images, the failed and the cancelled picture: released behind their ACKed Demt
    ioLogCapture=nullptr;workerLogCapture=nullptr;pianovideo::decodeQuiet=1;
  }
  // 3. The nine other names under five identities: +dec creates a Session without syncCompletion, dsta turns the pipeline
  //    on as before, and an async-flagged dfrm is answered at admission, byte-for-byte ",err 0 ,,inf 1" (WebKit, QuickTime,
  //    IINA, the decoder XPC service and the near-miss wallpaper names; hvc1 +dec wherever it is not a WebKit gate).
  unsigned unchanged=0;
  const vtclient::Identity identities[]={{},{vtclient::Kind::WebKitGpu,true},{vtclient::Kind::Other,true},
                                         {vtclient::Kind::ChromeGpu,false},{vtclient::Kind::VtXpc,false}};
  uint8_t avcc[38];Harness::avcConfig(avcc);
  for(const auto *name:{"com.apple.WebKit","QuickTime","IINA","VTDecoderXPCServ","WallpaperAgent","Wallpaper","WallpaperAerial","WallpaperAerialsExte",""}){
    for(const auto &identity:identities){
      native.reset();
      Harness h(false,identity);nameClient(h,name);
      const auto before=h.client->stats();   // per Kind, counted across the whole run: compare with before
      std::vector<std::string> log;ioLogCapture=&log;
      assert(!h.createDecoder(cc("avc1")) && !h.startAvc(320,240,avcc,sizeof avcc));
      auto *s=h.session();
      assert(replyStatus(h)==0 && s->started && !s->syncCompletion && s->pipeline && logged(log,"row66")==0);
      assert(h.client->stats().declined==before.declined && h.client->stats().admitted==before.admitted+1);
      h.messages.clear();
      assert(!h.submitFrame(s->uuid,h.token(1),1,9));
      {std::lock_guard<std::mutex> l(h.queueMutex);
       assert(h.messages.size()==1 && h.messages.front()==replyBytes(s->uuid,101,0,1));}   // answered at admission
      assert(h.pump() && h.admissions==1);
      h.invalidating=true;h.requestType(cc("dinv"),140);
      while(!h.dinvReplies)h.pump();
      h.workerThread.join();ioLogCapture=nullptr;
      assert(h.dinvStatus==0&&h.errors==1&&!h.pending&&native.closes==1&&!native.loans);
      if(!identity.webKitFamily){
        h.requestType(cc("-dec"),141);assert(!h.client->live[0]);
        std::vector<std::string> log2;ioLogCapture=&log2;
        assert(!h.createDecoder(cc("hvc1")) && h.session() && !h.session()->syncCompletion && !h.session()->started);
        assert(replyStatus(h)==0 && logged(log2,"row66")==0);
        ioLogCapture=nullptr;
      }
      ++unchanged;
    }
  }
  assert(unchanged==45);
  // decs/dcap: the aerials client sees the inventory every other client sees (VideoToolbox selects us, and now keeps us).
  const auto inventory=[&](const char *name){
    Harness h(false);nameClient(h,name);
    std::vector<std::vector<uint8_t>> replies;
    uint8_t b[128],uuid[16]={};Writer w(b,sizeof b);w.header(cc("decs"),FlagRequest,uuid,901);assert(!h.ingress(w,b));
    replies.push_back(h.messages.back());
    for(const auto codec:{cc("avc1"),cc("hvc1")}){
      h.messages.clear();h.codecQuery(codec);assert(replyStatus(h)==0);replies.push_back(h.messages.back());
    }
    return replies;
  };
  const auto aerials=inventory("WallpaperAerials"),player=inventory("QuickTime");
  assert(aerials.size()==3 && aerials==player);
  Param list;assert(param(aerials[0].data(),uint32_t(aerials[0].size()),cc(",dec"),list));
  InventoryView view(list.value,list.size);uint64_t entries=0;view.body(view.top,10,entries);
  assert(entries>=2);   // at least the qualified AVC and HEVC entries
  native.reset();
  assert(pianovideo::decodeQuiet==1 && !ioLogCapture && !workerLogCapture && !wideHeld);
  std::printf("Row 66 aerials: synchronous completion on the legacy path, hardware decode kept, one line per process; "
              "%u other decoders keep the ,inf 1 admission reply byte-for-byte; decs/dcap byte-identical\n",unchanged);
}

static void aerialsBusyPlusDecCase(){
  const hevcfixture::Vui rate{.scale=240,.ticks=1};
  const hevcfixture::Fixture aerial(10,true,3840,2160,183,0,4,&rate,nullptr,0,false,6);
  const auto au=avcfixture::lengthPrefixed({aerial.slice()});
  Harness h(false);std::strcpy(h.client->name,"WallpaperAerials");
  std::vector<std::string> debugLog,debugWorkerLog;ioLogCapture=&debugLog;workerLogCapture=&debugWorkerLog;
  native.reset();native.submitLimit=1000;native.copyNoShow=true;
  piano_video_vt_park_ms=500;piano_video_vt_retire_wait_ms=250;wideHeld=true;pianovideo::decodeHevcL61=1;
  assert(!h.createDecoder(cc("hvc1"))&&replyStatus(h)==0);
  Session *first=h.session();
  assert(!h.startAvc(3840,2160,aerial.hvcc.data(),unsigned(aerial.hvcc.size()),true)&&replyStatus(h)==0);
  assert(first->config.s.maxDpb==6&&first->config.s.maxReorder==4);
  h.messages.clear();
  assert(!h.submitLargeFrame(first->uuid,h.token(1),1,au,9));
  std::vector<uint8_t> wire;
  {std::unique_lock<std::mutex> l(h.queueMutex);
   assert(h.cv.wait_for(l,std::chrono::seconds(3),[&]{return !h.messages.empty();}));
   wire=std::move(h.messages.front());h.messages.pop_front();}
  Header held;assert(vtwire::header(wire.data(),uint32_t(wire.size()),held)&&held.type==cc("Demt"));
  // The empty native picture is emitted but its Demt ACK is deliberately withheld: +dec cannot go QUIET.
  assert(h.pending==1&&h.completions[h.token(1)]++==0);--h.pending;++h.empties;
  // The second +dec while a picture is still owed: refused at once (12-10 race fix), the holder is neither retired nor handed off.
  ++h.epoch;const auto handoffs=gVt.handoffs,parked=gVt.parked;h.messages.clear();
  assert(!h.createDecoder(cc("hvc1")));
  assert(replyStatus(h)==kUnsupported);
  assert(!first->retireWanted&&!first->successor&&!first->plusDecNext&&!first->parked&&first->workerRunning&&nativeHolder()==first&&
    gVt.handoffs==handoffs&&gVt.parked==parked&&h.client->live[0]==first&&!h.client->live[1]);
  assert(!h.acknowledge(held));   // the current picture and its synchronous original settle normally on the same session
  h.drain();
  assert(first->workerRunning&&!first->parked&&nativeHolder()==first&&native.closes==0);
  h.requestType(cc("-dec"),150);h.workerThread.join();h.drain();
  if(h.client->live[0])h.requestType(cc("-dec"),151);
  assert(!h.client->live[0]&&!h.client->parked[0]);
  wideHeld=false;pianovideo::decodeHevcL61=0;native.copyNoShow=false;native.reset();
  ioLogCapture=nullptr;workerLogCapture=nullptr;
  std::puts("Row 66 busy +dec PASS: second +dec refused -12910 while a picture is owed, no retire or handoff, the holder keeps decoding");
}

// The 12-10 step-3 race (REA-aerial-churn.md): WallpaperAerialsExtension sends two +dec within 1 ms. The first decoder A is
// admitted and started but has not produced a frame; the second +dec B arrives with now - lastFrameMs >= the quiet floor
// (lastFrameMs = A's start). Before the fix the quiet retire parked A ("retired quiet session ... after N ms"), B took the
// handoff, A's UUID answered kBadState to every message (~835/s) and the wallpaper rebuilt its player once per second, each
// time with a new 0.7 G arena. An aerials client's second +dec beside its live decoder is now refused kUnsupported at once:
// A is never parked, retired or handed off, its next dfrm decodes, and the next +dec after A is gone is admitted natively.
static void aerialsSecondDecRaceCase(){
  const hevcfixture::Vui rate{.scale=240,.ticks=1};
  const hevcfixture::Fixture aerial(10,true,3840,2160,183,0,4,&rate,nullptr,0,false,6);
  const auto au=avcfixture::lengthPrefixed({aerial.slice()});
  Harness h(false);std::strcpy(h.client->name,"WallpaperAerials");
  native.reset();native.submitLimit=1000;native.copyNoShow=true;
  piano_video_vt_park_ms=500;piano_video_vt_retire_wait_ms=250;wideHeld=true;pianovideo::decodeHevcL61=1;
  assert(!h.createDecoder(cc("hvc1"))&&replyStatus(h)==0);
  Session *first=h.session();uint8_t uuidA[16];std::memcpy(uuidA,first->uuid,16);
  assert(!h.startAvc(3840,2160,aerial.hvcc.data(),unsigned(aerial.hvcc.size()),true)&&replyStatus(h)==0);
  assert(first->started&&first->workerRunning&&first->native);
  // 75 ms (here: past the 100 ms floor) after the start, no picture yet.
  IOLockLock(first->lock);first->lastFrameMs=nowMs()-200;IOLockUnlock(first->lock);
  const auto retired2=gVt.retired2nd,parked=gVt.parked,handoffs=gVt.handoffs,retired=gVt.retired,busy=gVt.refusedBusy,
    timeouts=gVt.quietTimeouts,created=gVt.created,badState=gVt.parkedFrames;
  std::vector<std::string> captured;ioLogCapture=&captured;
  h.messages.clear();++h.epoch;
  assert(!h.createDecoder(cc("hvc1")));
  ioLogCapture=nullptr;
  assert(replyStatus(h)==kUnsupported);   // B: software decode for that VT session, answered at once
  assert(h.client->live[0]==first&&!h.client->live[1]&&!h.client->parked[0]&&!first->parked&&!first->stopping&&!first->retireWanted&&
    !first->successor&&!first->plusDecNext&&first->workerRunning&&first->native&&nativeHolder()==first&&native.closes==0);
  assert(gVt.retired2nd==retired2&&gVt.parked==parked&&gVt.handoffs==handoffs&&gVt.retired==retired&&gVt.quietTimeouts==timeouts&&
    gVt.created==created&&gVt.refusedBusy==busy+1&&gVt.parkedFrames==badState&&gVt.lastRefusedPid==h.client->pid);
  unsigned lines=0;
  for(const auto &l:captured){
    assert(l.find("retired quiet session")==std::string::npos);
    if(l.find("refused beside live aerials session")!=std::string::npos){
      ++lines;
      assert(l.find("status -12910")!=std::string::npos&&l.find("software")!=std::string::npos);
    }
  }
  assert(lines==1);
  // A's next dfrm decodes: not kBadState, and the picture comes back on A's UUID.
  h.messages.clear();
  assert(!h.submitLargeFrame(uuidA,h.token(1),1,au,9));
  std::vector<uint8_t> wire;
  {std::unique_lock<std::mutex> l(h.queueMutex);
   assert(h.cv.wait_for(l,std::chrono::seconds(3),[&]{return !h.messages.empty();}));
   wire=std::move(h.messages.front());h.messages.pop_front();}
  Header demt;assert(vtwire::header(wire.data(),uint32_t(wire.size()),demt)&&demt.type==cc("Demt")&&!std::memcmp(demt.uuid,uuidA,16));
  assert(h.pending==1&&h.completions[h.token(1)]++==0);--h.pending;++h.empties;
  assert(!h.acknowledge(demt));
  assert(gVt.parkedFrames==badState&&h.client->live[0]==first);
  // (5) The live decoder goes (-dec); the client's next +dec is admitted natively, so the next clip gets hardware.
  h.requestType(cc("-dec"),170);h.workerThread.join();h.drain();
  if(h.client->live[0]==first){uint8_t b[128];Writer w(b,sizeof b);w.header(cc("-dec"),FlagRequest,uuidA,171);assert(!h.ingress(w,b));}
  assert(!h.client->live[0]);
  const auto busy2=gVt.refusedBusy,handoffs2=gVt.handoffs;
  h.messages.clear();++h.epoch;
  assert(!h.createDecoder(cc("hvc1"))&&replyStatus(h)==0);
  Session *next=h.session();
  // A freed Session's heap address can be reused without ASan. The new epoch's UUID proves this is a new decoder.
  assert(next&&std::memcmp(next->uuid,uuidA,16)!=0&&gVt.refusedBusy==busy2&&gVt.handoffs==handoffs2&&!next->abandoning);
  h.requestType(cc("-dec"),172);assert(!h.client->live[0]);
  wideHeld=false;pianovideo::decodeHevcL61=0;native.copyNoShow=false;native.reset();
  piano_video_vt_park_ms=0;piano_video_vt_retire_wait_ms=0;
  std::puts("Row 66 second-+dec race PASS: aerials +dec beside a just-started decoder is refused -12910, the decoder is never retired, "
    "decodes its next picture, and the next +dec after -dec is admitted natively");
}

static void aerialsPendingPlusDecCase(){
  const hevcfixture::Vui rate{.scale=240,.ticks=1};
  const hevcfixture::Fixture aerial(10,true,3840,2160,183,0,4,&rate,nullptr,0,false,6);
  native.reset();piano_video_vt_park_ms=0;piano_video_vt_retire_wait_ms=0;wideHeld=true;pianovideo::decodeHevcL61=1;
  Harness player(false);std::strcpy(player.client->name,"QuickTime");
  assert(!player.createDecoder(cc("avc1"))&&replyStatus(player)==0&&!player.startDecoder()&&replyStatus(player)==0);
  Session *playerSession=player.session();
  Harness wallpaper(false);std::strcpy(wallpaper.client->name,"WallpaperAerials");
  assert(!wallpaper.createDecoder(cc("hvc1"))&&replyStatus(wallpaper)==0);
  Session *waiting=wallpaper.session();
  uint8_t waitingUuid[16];std::memcpy(waitingUuid,waiting->uuid,16);
  assert(!wallpaper.startAvc(3840,2160,aerial.hvcc.data(),unsigned(aerial.hvcc.size()),true)&&replyStatus(wallpaper)==0);
  assert(waiting->leasePending&&!waiting->started&&!waiting->workerRunning&&nativeHolder()==playerSession&&
    waiting->config.s.maxDpb==6&&waiting->config.s.maxReorder==4&&waiting->config.depth==10);
  ++wallpaper.epoch;
  assert(!wallpaper.createDecoder(cc("hvc1"))&&replyStatus(wallpaper)==0);
  Session *replacement=wallpaper.session();
  assert(replacement&&std::memcmp(replacement->uuid,waitingUuid,16)!=0&&!replacement->started&&!replacement->workerRunning);
  assert(!wallpaper.startAvc(3840,2160,aerial.hvcc.data(),unsigned(aerial.hvcc.size()),true)&&replyStatus(wallpaper)==0);
  assert(replacement->leasePending&&nativeHolder()==playerSession&&replacement->config.s.maxDpb==6&&replacement->config.s.maxReorder==4);
  dropWireType(player,cc("Dpba"));player.invalidating=true;player.requestType(cc("dinv"),150);
  while(!player.dinvReplies)player.pump();player.workerThread.join();player.requestType(cc("-dec"),151);
  wallpaper.requestType(cc("-dec"),152);assert(!wallpaper.client->live[0]);
  wideHeld=false;pianovideo::decodeHevcL61=0;native.reset();
  std::puts("Row 66 pending +dec PASS: replacement retires the core-less waiter and remains native lease-pending");
}

static void aerialsMidRetirePlusDecCase(){
  const hevcfixture::Vui rate{.scale=240,.ticks=1};
  const hevcfixture::Fixture aerial(10,true,3840,2160,183,0,4,&rate,nullptr,0,false,6);
  const auto au=avcfixture::lengthPrefixed({aerial.slice()});
  const auto hasReply=[](Harness &h,uint32_t type){
    std::lock_guard<std::mutex> l(h.queueMutex);
    for(const auto &m:h.messages){Header header;if(vtwire::header(m.data(),uint32_t(m.size()),header)&&
      header.type==type&&(header.flags&FlagReply))return true;}
    return false;
  };
  const auto until=[](auto ready){const auto end=std::chrono::steady_clock::now()+std::chrono::seconds(3);
    while(!ready()){assert(std::chrono::steady_clock::now()<end);std::this_thread::sleep_for(std::chrono::milliseconds(1));}};
  native.reset();native.submitLimit=1000;native.copyNoShow=true;
  piano_video_vt_park_ms=0;piano_video_vt_retire_wait_ms=0;wideHeld=true;pianovideo::decodeHevcL61=1;
  Harness wallpaper(false);std::strcpy(wallpaper.client->name,"WallpaperAerials");
  assert(!wallpaper.createDecoder(cc("hvc1"))&&replyStatus(wallpaper)==0);
  Session *holder=wallpaper.session();
  assert(!wallpaper.startAvc(3840,2160,aerial.hvcc.data(),unsigned(aerial.hvcc.size()),true)&&replyStatus(wallpaper)==0);
  assert(holder->config.s.maxDpb==6&&holder->config.s.maxReorder==4&&holder->config.depth==10);
  wallpaper.messages.clear();assert(!wallpaper.submitLargeFrame(holder->uuid,wallpaper.token(1),1,au,9));
  std::vector<uint8_t> wire;
  {std::unique_lock<std::mutex> l(wallpaper.queueMutex);
   assert(wallpaper.cv.wait_for(l,std::chrono::seconds(3),[&]{return !wallpaper.messages.empty();}));
   wire=std::move(wallpaper.messages.front());wallpaper.messages.pop_front();}
  Header held;assert(vtwire::header(wire.data(),uint32_t(wire.size()),held)&&held.type==cc("Demt"));
  assert(wallpaper.pending==1&&wallpaper.completions[wallpaper.token(1)]++==0);--wallpaper.pending;++wallpaper.empties;
  Harness player(false);std::strcpy(player.client->name,"QuickTime");
  assert(!player.createDecoder(cc("avc1"))&&replyStatus(player)==0);player.messages.clear();
  Session *playerSession=player.session();assert(!player.startDecoder()&&!hasReply(player,cc("dsta")));
  assert(holder->retireWanted&&holder->successor==playerSession&&holder->workerRunning);
  // The aerials +dec while its holder is being retired for the player: no plusDecNext queue any more (12-10 race fix); the
  // answer is -12910 at once, and the player's successor handoff is untouched.
  wallpaper.messages.clear();++wallpaper.epoch;assert(!wallpaper.createDecoder(cc("hvc1")));
  assert(replyStatus(wallpaper)==kUnsupported&&!holder->plusDecNext&&holder->successor==playerSession);
  assert(!wallpaper.acknowledge(held));wallpaper.workerThread.join();
  until([&]{return hasReply(player,cc("dsta"));});
  assert(replyStatus(player)==0&&holder->closeError==0&&playerSession->started&&nativeHolder()==playerSession);
  wallpaper.codecQuery(cc("hvc1"));   // the retired holder is parked; the client holds no decoder
  assert(!wallpaper.session()&&wallpaper.client->parked[0]==holder);
  // The client's next +dec is admitted: it is lease-pending behind the player, as any aerial that arrives while a player holds the core.
  ++wallpaper.epoch;wallpaper.messages.clear();
  assert(!wallpaper.createDecoder(cc("hvc1"))&&replyStatus(wallpaper)==0);
  Session *waiting=wallpaper.session();
  assert(waiting&&waiting!=holder&&waiting!=playerSession&&!waiting->started&&wallpaper.client->parked[0]==holder);
  assert(!wallpaper.startAvc(3840,2160,aerial.hvcc.data(),unsigned(aerial.hvcc.size()),true)&&replyStatus(wallpaper)==0);
  assert(waiting->leasePending&&nativeHolder()==playerSession&&waiting->config.s.maxDpb==6&&waiting->config.s.maxReorder==4);
  dropWireType(player,cc("Dpba"));player.invalidating=true;player.requestType(cc("dinv"),160);
  while(!player.dinvReplies)player.pump();
  until([&]{IOLockLock(playerSession->lock);const bool running=playerSession->workerRunning;IOLockUnlock(playerSession->lock);return !running;});
  player.requestType(cc("-dec"),161);wallpaper.requestType(cc("-dec"),162);
  uint8_t b[128];Writer w(b,sizeof b);w.header(cc("-dec"),FlagRequest,holder->uuid,163);
  assert(!wallpaper.ingress(w,b)&&!wallpaper.client->parked[0]);
  wideHeld=false;pianovideo::decodeHevcL61=0;native.copyNoShow=false;native.reset();
  std::puts("Row 66 mid-retire +dec PASS: aerial +dec beside a player handoff is refused -12910, the player's handoff completes, the next aerial +dec waits lease-pending");
}

static void holderLifetimeCase(){
  // Stop a player selector after it has loaded the aerials holder but before it locks that holder.
  // Closing the aerial must not free the session until the selector's holder section is over.
  const hevcfixture::Vui rate{.scale=240,.ticks=1};
  const hevcfixture::Fixture aerial(10,true,3840,2160,183,0,4,&rate,nullptr,0,false,6);
  native.reset();piano_video_vt_park_ms=0;piano_video_vt_retire_wait_ms=0;wideHeld=true;pianovideo::decodeHevcL61=1;
  Harness wallpaper(false);std::strcpy(wallpaper.client->name,"WallpaperAerials");
  assert(!wallpaper.createDecoder(cc("hvc1"))&&replyStatus(wallpaper)==0);
  Session *holder=wallpaper.session();IOLock * const holderLock=holder->lock;
  assert(!wallpaper.startAvc(3840,2160,aerial.hvcc.data(),unsigned(aerial.hvcc.size()),true)&&replyStatus(wallpaper)==0);
  assert(holder->config.s.maxDpb==6&&holder->config.s.maxReorder==4&&holder->config.depth==10);
  wallpaper.messages.clear();
  Harness player(false);std::strcpy(player.client->name,"QuickTime");
  assert(!player.createDecoder(cc("avc1"))&&replyStatus(player)==0);player.messages.clear();
  WorkerSleepGate gate;std::atomic<int> playerResult{999};
  std::thread selector([&]{
    beforeLock=[&](IOLock *p){if(p==holderLock){beforeLock=nullptr;gate.pause();}};
    playerResult=player.startDecoder();beforeLock=nullptr;
  });
  gate.wait();
  wallpaper.invalidating=true;wallpaper.requestType(cc("dinv"),140);
  while(!wallpaper.dinvReplies)wallpaper.pump();
  wallpaper.workerThread.join();assert(!nativeHolder());
  std::atomic<bool> holderFreed{false};
  std::thread closer([&]{
    beforeLockFree=[&](IOLock *p){if(p==holderLock)holderFreed=true;};
    wallpaper.requestType(cc("-dec"),141);beforeLockFree=nullptr;
  });
  const auto freeDeadline=std::chrono::steady_clock::now()+std::chrono::milliseconds(100);
  while(!holderFreed&&std::chrono::steady_clock::now()<freeDeadline)std::this_thread::sleep_for(std::chrono::milliseconds(1));
  assert(!holderFreed);   // unpatched: destroy frees H here; the paused selector then locks freed memory
  gate.resume();selector.join();closer.join();
  assert(holderFreed&&playerResult==0&&replyStatus(player)==kDecoderUnavailable);   // the close won; a controlled busy refusal falls back to software
  player.requestType(cc("-dec"),150);
  wideHeld=false;pianovideo::decodeHevcL61=0;native.reset();
  std::puts("Row 66 holder lifetime PASS: destroy waits for busyStart's holder lock section");
}

static void recoveredCloseHandoffCase(){
  // A picture error makes the old session non-resumable, but a successful native close recovers the core.
  // Neither an aerials +dec nor a player dsta may inherit that picture error as a creation refusal.
  const hevcfixture::Vui rate{.scale=240,.ticks=1};
  const hevcfixture::Fixture aerial(10,true,3840,2160,183,0,4,&rate,nullptr,0,false,6);
  const auto nameClient=[](Harness &h,const char *name){std::strcpy(h.client->name,name);};
  for(bool playerHandoff:{false,true}){
    native.reset();native.submitLimit=1000;
    piano_video_vt_park_ms=0;piano_video_vt_retire_wait_ms=0;wideHeld=true;pianovideo::decodeHevcL61=1;
    Harness wallpaper(false);nameClient(wallpaper,"WallpaperAerials");
    assert(!wallpaper.createDecoder(cc("hvc1"))&&replyStatus(wallpaper)==0);
    Session *holder=wallpaper.session();
    assert(!wallpaper.startAvc(3840,2160,aerial.hvcc.data(),unsigned(aerial.hvcc.size()),true)&&replyStatus(wallpaper)==0);
    assert(holder->config.s.maxDpb==6&&holder->config.s.maxReorder==4&&holder->config.depth==10);
    native.beforeClose=[holder]{
      // Model a late Demt/sync failure followed by PianoVideo.cpp's successful lease-recovering CLOSE.
      assert(!holder->firstError);holder->firstError=-19;
    };
    if(playerHandoff){
      Harness player(false);nameClient(player,"QuickTime");
      assert(!player.createDecoder(cc("avc1"))&&replyStatus(player)==0);
      Session *waiting=player.session();
      player.messages.clear();
      assert(!player.startDecoder());
      const auto end=std::chrono::steady_clock::now()+std::chrono::seconds(3);
      while(player.messages.empty()){assert(std::chrono::steady_clock::now()<end);std::this_thread::sleep_for(std::chrono::milliseconds(1));}
      wallpaper.workerThread.join();native.beforeClose={};
      assert(holder->closeError==0&&holder->firstError==-19&&replyStatus(player)==0);
      assert(waiting->started&&!waiting->yieldWanted&&nativeHolder()==waiting);
      {std::lock_guard<std::mutex> l(player.queueMutex);
       player.messages.erase(std::remove_if(player.messages.begin(),player.messages.end(),[](const auto &m){
         Header header;return vtwire::header(m.data(),uint32_t(m.size()),header)&&header.type==cc("Dpba");
       }),player.messages.end());}
      player.invalidating=true;player.requestType(cc("dinv"),160);
      while(!player.dinvReplies)player.pump();
      {const auto end=std::chrono::steady_clock::now()+std::chrono::seconds(3);
       for(;;){IOLockLock(waiting->lock);const bool running=waiting->workerRunning;IOLockUnlock(waiting->lock);
        if(!running)break;assert(std::chrono::steady_clock::now()<end);std::this_thread::sleep_for(std::chrono::milliseconds(1));}}
      player.requestType(cc("-dec"),161);
    }else{
      // An aerials +dec beside its live holder takes no handoff any more (12-10 race): refused, the holder never closes, so there
      // is no picture error to inherit. The aerials side of this case is the refusal; the player branch keeps the recovery.
      native.beforeClose={};
      wallpaper.messages.clear();++wallpaper.epoch;
      assert(!wallpaper.createDecoder(cc("hvc1"))&&replyStatus(wallpaper)==kUnsupported);
      assert(wallpaper.session()==holder&&holder->started&&holder->workerRunning&&!holder->firstError&&holder->closeError==0&&
        !holder->retireWanted&&!holder->successor&&native.closes==0);
      wallpaper.requestType(cc("-dec"),150);wallpaper.workerThread.join();wallpaper.drain();
      if(wallpaper.client->live[0])wallpaper.requestType(cc("-dec"),152);
      assert(!wallpaper.client->live[0]&&!wallpaper.client->parked[0]);   // the holder is destroyed: nothing left to name
      continue;
    }
    uint8_t b[128];Writer w(b,sizeof b);w.header(cc("-dec"),FlagRequest,holder->uuid,151);
    assert(!wallpaper.ingress(w,b)&&!wallpaper.client->parked[0]);
  }
  wideHeld=false;pianovideo::decodeHevcL61=0;native.reset();
  std::puts("Row 66 recovered close PASS: picture firstError never poisons aerials +dec or player dsta handoff");
}

static void yieldAndReturnCase(){
  // Real Golden Gate aerial geometry and SPS limits (IRIS-LARGE-IDR-AND-AERIAL-REA.md): Main10 L6.1,
  // 3840x2160, WPP, DPB 6 / reorder 4. Do not substitute the older synthetic reorder-2 fixture here.
  const hevcfixture::Vui rate{.scale=240,.ticks=1};
  const hevcfixture::Fixture aerial(10,true,3840,2160,183,0,4,&rate,nullptr,0,false,6);
  const auto au=avcfixture::lengthPrefixed({aerial.slice()});
  const auto nameClient=[](Harness &h,const char *name){
    std::memset(h.client->name,0,sizeof h.client->name);std::strcpy(h.client->name,name);
  };
  const auto until=[](auto ready){
    const auto end=std::chrono::steady_clock::now()+std::chrono::seconds(5);
    while(!ready()){assert(std::chrono::steady_clock::now()<end);std::this_thread::sleep_for(std::chrono::milliseconds(1));}
  };
  const auto hasReply=[](Harness &h,uint32_t type,uint64_t request){
    std::lock_guard<std::mutex> l(h.queueMutex);
    for(const auto &m:h.messages){Header header;if(vtwire::header(m.data(),uint32_t(m.size()),header)&&
      header.type==type&&(header.flags&FlagReply)&&header.request==request)return true;}
    return false;
  };
  const auto dropType=[](Harness &h,uint32_t type){
    std::lock_guard<std::mutex> l(h.queueMutex);
    h.messages.erase(std::remove_if(h.messages.begin(),h.messages.end(),[&](const auto &m){
      Header header;return vtwire::header(m.data(),uint32_t(m.size()),header)&&header.type==type;
    }),h.messages.end());
  };
  const auto sendTo=[](Harness &h,const uint8_t *uuid,uint32_t type,uint64_t id){
    uint8_t b[128];Writer w(b,sizeof b);w.header(type,FlagRequest,uuid,id);return h.ingress(w,b);
  };
  native.reset();native.submitLimit=1000;native.copyNoShow=true;
  piano_video_vt_park_ms=0;piano_video_vt_retire_wait_ms=0;wideHeld=true;pianovideo::decodeHevcL61=1;
  const auto handoffs=gVt.handoffs,pendingStarts=gVt.leasePending,resumed=gVt.leaseResumed;
  Harness wallpaper(false);nameClient(wallpaper,"WallpaperAerials");
  assert(!wallpaper.createDecoder(cc("hvc1"))&&replyStatus(wallpaper)==0);
  Session *holder=wallpaper.session();
  assert(!wallpaper.startAvc(3840,2160,aerial.hvcc.data(),unsigned(aerial.hvcc.size()),true));
  assert(replyStatus(wallpaper)==0&&nativeHolder()==holder&&holder->started&&holder->syncCompletion);
  assert(holder->config.s.width==3840&&holder->config.s.height==2160&&holder->config.depth==10&&
    holder->config.s.maxDpb==6&&holder->config.s.maxReorder==4&&holder->config.hevcHighLevel);

  // A player's dsta gets no immediate creation refusal. The aerials worker closes, parks its holder,
  // then completes the player's dsta 0 and starts its native worker.
  Harness player(false);nameClient(player,"QuickTime");
  assert(!player.createDecoder(cc("avc1"))&&replyStatus(player)==0);
  Session *playerSession=player.session();
  assert(!player.startDecoder()&&!hasReply(player,cc("dsta"),2));
  until([&]{return hasReply(player,cc("dsta"),2)&&nativeHolder()==playerSession;});
  assert(replyStatus(player)==0&&playerSession->started&&!playerSession->yieldWanted&&nativeHolder()==playerSession);
  assert(wallpaper.workerThread.joinable());wallpaper.workerThread.join();
  assert(holder->parked&&!holder->native&&!holder->workerRunning&&gVt.handoffs==handoffs+1);

  // The next aerials +dec publishes the retired holder. Its dsta is also status 0, but lease-pending:
  // no native worker and no software-selection error while the player owns the core.
  ++wallpaper.epoch;assert(!wallpaper.createDecoder(cc("hvc1"))&&replyStatus(wallpaper)==0);
  Session *waiting=wallpaper.session();
  assert(waiting&&waiting!=holder&&wallpaper.client->parked[0]==holder);
  assert(!wallpaper.startAvc(3840,2160,aerial.hvcc.data(),unsigned(aerial.hvcc.size()),true));
  assert(replyStatus(wallpaper)==0&&waiting->leasePending&&!waiting->started&&!waiting->workerRunning&&
    nativeHolder()==playerSession&&gVt.leasePending==pendingStarts+1);
  assert(waiting->config.s.maxDpb==6&&waiting->config.s.maxReorder==4);
  const uint64_t parkedFrames=gVt.parkedFrames;
  assert(wallpaper.submitLargeFrame(holder->uuid,(holder->client->nextRequest<<32)|90,90,au)==kBadState&&
    gVt.parkedFrames==parkedFrames+1);   // the parked aerial drops a picture; it never re-selects software

  // The player really uses the native session, not VCPHEVC: this AU goes through native submit/poll/close.
  player.allowEmpty=true;player.messages.clear();
  assert(!player.submitFrame(playerSession->uuid,player.token(1),1));
  while(player.empties<1)player.pump();
  assert(native.submits==1&&nativeHolder()==playerSession);

  // A second player gets exactly today's busy refusal; it cannot displace the first player.
  Harness second(false);nameClient(second,"QuickTime");
  assert(!second.createDecoder(cc("avc1"))&&replyStatus(second)==0);
  const auto nativeBusy=gVt.nativeBusy;
  assert(!second.startDecoder()&&replyStatus(second)==kDecoderUnavailable&&nativeHolder()==playerSession&&
    gVt.nativeBusy==nativeBusy+1&&!second.session()->started);
  second.requestType(cc("-dec"),150);assert(!second.client->live[0]);

  // Closing the player frees the core. The waiting aerial's first real Main10 AU opens native and is submitted;
  // its parked predecessor stays out of the way.
  dropWireType(player,cc("Dpba"));player.invalidating=true;player.requestType(cc("dinv"),160);
  while(!player.dinvReplies)player.pump();
  until([&]{IOLockLock(playerSession->lock);const bool running=playerSession->workerRunning;IOLockUnlock(playerSession->lock);return !running;});
  assert(player.dinvStatus==0&&!nativeHolder());
  player.requestType(cc("-dec"),161);assert(!player.client->live[0]);

  wallpaper.allowEmpty=true;wallpaper.syncOriginals=true;wallpaper.messages.clear();
  assert(!kernelThreadJoinTarget);kernelThreadJoinTarget=&wallpaper.workerThread;
  const int resumedFrame=wallpaper.submitLargeFrame(waiting->uuid,wallpaper.token(1),1,au,9);
  kernelThreadJoinTarget=nullptr;assert(!resumedFrame);
  assert(nativeHolder()==waiting&&waiting->started&&!waiting->leasePending&&gVt.leaseResumed==resumed+1);
  dropType(wallpaper,cc("Dpba"));
  while(wallpaper.empties<1)wallpaper.pump();
  while(wallpaper.admissions<1)wallpaper.pump();
  assert(native.submits==2&&wallpaper.pending==0&&nativeHolder()==waiting);

  wallpaper.invalidating=true;wallpaper.requestType(cc("dinv"),170);
  while(!wallpaper.dinvReplies)wallpaper.pump();
  assert(wallpaper.workerThread.joinable());wallpaper.workerThread.join();wallpaper.drain();
  assert(wallpaper.dinvStatus==0&&!nativeHolder());
  wallpaper.requestType(cc("-dec"),171);assert(!wallpaper.client->live[0]);
  assert(!sendTo(wallpaper,holder->uuid,cc("-dec"),172)&&!wallpaper.client->parked[0]);
  wideHeld=false;pianovideo::decodeHevcL61=0;native.copyNoShow=false;native.reset();
  char state[1024];piano_video_vt_report(state,sizeof state);
  assert(std::strstr(state,"share-handoffs")&&std::strstr(state,"lease-pending")&&std::strstr(state,"lease-resumed"));
  std::puts("Row 66 shared lease PASS: real aerial DPB6/reorder4; player preempts, aerials +dec/dsta status 0, "
            "parked-frame refusal, second player unchanged, native handback on first dfrm");
}

// Exercise the production VT handoff with a full shared table, then with headroom beside a foreground decoder.
static void encoderParkCases(){
  const hevcfixture::Vui rate{.scale=240,.ticks=1};
  const hevcfixture::Fixture aerial(10,true,3840,2160,183,0,4,&rate,nullptr,0,false,6);
  const auto au=avcfixture::lengthPrefixed({aerial.slice()});
  const auto nameClient=[](Harness &h,const char *name){
    std::memset(h.client->name,0,sizeof h.client->name);std::strcpy(h.client->name,name);
  };
  const auto dropType=[](Harness &h,uint32_t type){
    std::lock_guard<std::mutex> l(h.queueMutex);
    h.messages.erase(std::remove_if(h.messages.begin(),h.messages.end(),[&](const auto &m){
      Header header;return vtwire::header(m.data(),uint32_t(m.size()),header)&&header.type==type;
    }),h.messages.end());
  };
  encoderReserveModel=[](uint32_t,uint32_t *sid){
    if(nativeLive()+unsigned(modelEncoderHeld.load())>=nativeSessionLimit.load()||modelEncoderHeld.exchange(true))
      return pianovideo::native::AdmissionCapacity;
    *sid=0x56360100;return 0;
  };
  encoderPrepareModel=[](uint32_t,const pianovideo::enc::Settings *,uint32_t,uint32_t){return 0;};
  encoderCloseModel=[](uint32_t id){assert(id==0x56360100&&modelEncoderHeld.exchange(false));return 0;};
  const auto startEncoder=[](uint32_t &id) {
    return startEncoderHardware(pianovideo::enc::Settings{},1920,1080,id,[]{return true;});
  };
  native.reset();native.submitLimit=1000;native.copyNoShow=true;
  piano_video_vt_park_ms=0;piano_video_vt_retire_wait_ms=0;wideHeld=true;pianovideo::decodeHevcL61=1;
  const auto startAerial=[&](Harness &h,uint32_t tag=cc("hvc1")){
    assert(!h.createDecoder(tag)&&replyStatus(h)==0);
    Session *s=h.session();
    assert(!h.startAvc(3840,2160,aerial.hvcc.data(),unsigned(aerial.hvcc.size()),true,cc("dsta"),nullptr,tag)&&replyStatus(h)==0);
    return s;
  };

  // (i) Both the AVC path and UHD HEVC CQ park the aerial only at capacity.
  for(bool hevc:{false,true}){
    const uint64_t parked0=gVt.encoderParkedAerial,refused0=gVt.encoderBusyRefused,parkedCount=gVt.parked,pending0=gVt.leasePending,
      resumed0=gVt.leaseResumed;const unsigned closes0=native.closes;
    Harness wallpaper(false);nameClient(wallpaper,"WallpaperAerials");
    const auto tag=hevc?cc("hev1"):cc("hvc1");
    Session *holder=startAerial(wallpaper,tag);
    assert(holder->started&&holder->workerRunning&&nativeHolder()==holder&&!gVt.encoderHeld);
    uint32_t sid=0;
    if(hevc){
      pianovideo::enc::Settings settings;
      settings.codec=pianovideo::enc::CodecEncodeHevc;
      settings.profile=pianovideo::enc::HevcMain;
      settings.level=pianovideo::enc::LevelHevc50;
      settings.rc=pianovideo::enc::RcCq;
      settings.quality=75;
      assert(!startEncoderHardware(settings,3840,2160,sid,[]{return true;})&&sid==0x56360100);
    }else assert(startEncoder(sid)==0&&sid==0x56360100);
    assert(gVt.encoderHeld==1&&gVt.encoderParkedAerial==parked0+1&&gVt.encoderBusyRefused==refused0);
    assert(wallpaper.workerThread.joinable());wallpaper.workerThread.join();
    assert(holder->retireWanted&&!holder->successor&&holder->parked&&!holder->native&&!holder->workerRunning&&!nativeHolder()&&
      gVt.parked==parkedCount+1&&unsigned(native.closes)==closes0+1&&!nativeReservation());
    // The parked aerial drops a picture; it never re-selects software.
    const uint64_t parkedFrames=gVt.parkedFrames;
    assert(wallpaper.submitLargeFrame(holder->uuid,(holder->client->nextRequest<<32)|90,90,au)==kBadState&&gVt.parkedFrames==parkedFrames+1);
    // The encoder holds the core: a new aerial open is admitted lease-pending, as behind a player.
    ++wallpaper.epoch;assert(!wallpaper.createDecoder(tag)&&replyStatus(wallpaper)==0);
    Session *waiting=wallpaper.session();
    assert(waiting&&waiting!=holder);
    assert(!wallpaper.startAvc(3840,2160,aerial.hvcc.data(),unsigned(aerial.hvcc.size()),true,cc("dsta"),nullptr,tag));
    assert(replyStatus(wallpaper)==0&&waiting->leasePending&&!waiting->started&&!waiting->workerRunning&&!nativeHolder()&&
      gVt.leasePending==pending0+1);
    // The encoder closes: the aerial's first picture opens native again and decodes.
    assert(!closeEncoderLease(sid));
    assert(!gVt.encoderHeld);
    wallpaper.allowEmpty=true;wallpaper.syncOriginals=true;wallpaper.messages.clear();
    assert(!kernelThreadJoinTarget);kernelThreadJoinTarget=&wallpaper.workerThread;
    const int resumedFrame=wallpaper.submitLargeFrame(waiting->uuid,wallpaper.token(1),1,au,9);
    kernelThreadJoinTarget=nullptr;assert(!resumedFrame);
    assert(nativeHolder()==waiting&&waiting->started&&!waiting->leasePending&&gVt.leaseResumed==resumed0+1);
    dropType(wallpaper,cc("Dpba"));
    while(wallpaper.empties<1)wallpaper.pump();
    while(wallpaper.admissions<1)wallpaper.pump();
    assert(wallpaper.pending==0&&nativeHolder()==waiting);
    wallpaper.invalidating=true;wallpaper.requestType(cc("dinv"),170);
    while(!wallpaper.dinvReplies)wallpaper.pump();
    assert(wallpaper.workerThread.joinable());wallpaper.workerThread.join();wallpaper.drain();
    assert(wallpaper.dinvStatus==0&&!nativeHolder());
    wallpaper.requestType(cc("-dec"),171);assert(!wallpaper.client->live[0]);
    uint8_t b[128];Writer w(b,sizeof b);w.header(cc("-dec"),FlagRequest,holder->uuid,172);
    assert(!wallpaper.ingress(w,b)&&!wallpaper.client->parked[0]);
    assert(gVt.encoderParkedAerial==parked0+1&&gVt.encoderBusyRefused==refused0);
  }

  // (ii) A player holding the core keeps today's Busy: nothing is parked, nothing is closed.
  {
    const uint64_t parked0=gVt.encoderParkedAerial,refused0=gVt.encoderBusyRefused;const unsigned closes0=native.closes;
    Harness player(false);nameClient(player,"QuickTime");
    assert(!player.createDecoder(cc("avc1"))&&replyStatus(player)==0&&!player.startDecoder()&&replyStatus(player)==0);
    Session *playerSession=player.session();
    uint32_t sid=0;
    assert(startEncoder(sid)==pianovideo::native::AdmissionCapacity);
    assert(gVt.encoderParkedAerial==parked0&&gVt.encoderBusyRefused==refused0+1&&!gVt.encoderHeld&&
      !playerSession->retireWanted&&playerSession->started&&nativeHolder()==playerSession&&unsigned(native.closes)==closes0);
    nativeSessionLimit=2;
    assert(!startEncoder(sid)&&gVt.encoderHeld==1&&playerSession->workerRunning&&!playerSession->retireWanted);
    assert(!closeEncoderLease(sid));
    // With both slots in use, retire the aerial while leaving the player in hardware.
    Harness wallpaper(false);nameClient(wallpaper,"WallpaperAerials");
    Session *holder=startAerial(wallpaper);
    assert(holder->started&&nativeLive()==2);
    assert(!startEncoder(sid));
    wallpaper.workerThread.join();
    assert(gVt.encoderParkedAerial==parked0+1&&gVt.encoderBusyRefused==refused0+1&&holder->parked&&
      !playerSession->retireWanted&&playerSession->workerRunning&&nativeLive()==1&&unsigned(native.closes)==closes0+1);
    assert(!closeEncoderLease(sid));
    wallpaper.requestType(cc("-dec"),181);
    nativeSessionLimit=1;
    dropWireType(player,cc("Dpba"));player.invalidating=true;player.requestType(cc("dinv"),182);
    while(!player.dinvReplies)player.pump();
    assert(player.workerThread.joinable());player.workerThread.join();player.drain();
    player.requestType(cc("-dec"),183);assert(!nativeHolder());
  }

  // (iii) The encoder holds the core: a second reservation is refused with nothing to park (counted), then it closes.
  {
    const uint64_t parked0=gVt.encoderParkedAerial,refused0=gVt.encoderBusyRefused;
    uint32_t sid=0,second=0;
    assert(startEncoder(sid)==0&&gVt.encoderHeld==1);
    assert(startEncoder(second)==pianovideo::native::AdmissionCapacity&&gVt.encoderParkedAerial==parked0&&gVt.encoderBusyRefused==refused0+1&&gVt.encoderHeld==1);
    assert(!closeEncoderLease(sid));
    assert(startEncoder(sid)==0);assert(!closeEncoderLease(sid));
  }
  encoderReserveModel=nullptr;encoderPrepareModel=nullptr;encoderCloseModel=nullptr;
  wideHeld=false;pianovideo::decodeHevcL61=0;native.copyNoShow=false;native.reset();
  char state[3072];piano_video_vt_report(state,sizeof state);
  assert(std::strstr(state," encoder-parked-aerial ")&&std::strstr(state," encoder-busy-refused ")&&state[std::strlen(state)-1]=='\n');
  std::puts("Encoder park PASS: aerial parked for the encoder, waits lease-pending behind it, resumes after; the player stays live with headroom and when an aerial yields");
}

// Video multi-session (d): the VT host over a native layer that hosts two decoder sessions (the model's
// piano_video_native_session_limit is raised to 2; the kext answers 1 until the native work lands). Real selector, worker,
// UUID routing and teardown throughout: (i) two clients decode at once and close independently; (ii) one client, two
// decoders, Dbuf/Demt replies routed by UUID, independent dinv/-dec, a third decoder refused; (iii) the aerials beside a
// player with no yield and no lease-pending; (iv) both native sessions taken: a third gets the row 66 share path byte for
// byte; (v) the limit back at 1: today's refusals, and the counters, unchanged. Real aerial geometry everywhere it decodes.
static void multiSessionCases(){
  const auto nameClient=[](Harness &h,const char *name){
    std::memset(h.client->name,0,sizeof h.client->name);std::strcpy(h.client->name,name);
  };
  const auto logged=[](const std::vector<std::string> &log,const std::string &line){
    return std::count_if(log.begin(),log.end(),[&](const std::string &at){return at==line;});
  };
  const auto sendTo=[](Harness &h,const uint8_t *uuid,uint32_t type,uint64_t id){
    uint8_t b[128];Writer w(b,sizeof b);w.header(type,FlagRequest,uuid,id);return h.ingress(w,b);
  };
  const auto hasReply=[](Harness &h,uint32_t type,uint64_t request){
    std::lock_guard<std::mutex> l(h.queueMutex);
    for(const auto &m:h.messages){Header header;if(vtwire::header(m.data(),uint32_t(m.size()),header)&&
        header.type==type&&(header.flags&FlagReply)&&header.request==request)return true;}
    return false;
  };
  const auto dropType=[](Harness &h,uint32_t type){
    std::lock_guard<std::mutex> l(h.queueMutex);
    h.messages.erase(std::remove_if(h.messages.begin(),h.messages.end(),[&](const auto &m){
      Header header;return vtwire::header(m.data(),uint32_t(m.size()),header)&&header.type==type;
    }),h.messages.end());
  };
  // Bounded wait: `step` services the receive queues (either decoder's message may come first) or just lets the workers run.
  const auto until=[](auto ready,auto step){
    const auto end=std::chrono::steady_clock::now()+std::chrono::seconds(3);
    while(!ready()){assert(std::chrono::steady_clock::now()<end);step();std::this_thread::sleep_for(std::chrono::milliseconds(1));}
  };
  // A worker started by another session's worker (the handoff) runs detached: wait for its exit instead of joining it.
  const auto workerExited=[&](Session *s){
    until([&]{IOLockLock(s->lock);const bool running=s->workerRunning;IOLockUnlock(s->lock);return !running;},[]{});
  };
  // A Demt ACK is recorded by ingress; the worker retires the picture on its next turn (advanceEmission). Wait for
  // that retirement before a refusal whose diagnostic records the pending count, so the logged value is not a race.
  const auto retired=[&](Session *s){
    IOLockLock(s->lock);const bool done=!s->frames.pending;IOLockUnlock(s->lock);return done;
  };
  // The counters as machdep.piano_video_vt_state prints them: last on its line, in this order — the three (d) fields
  // plus the admission tail (video-multi c): refusals by load and IOVA, stale routed packets, and the per-slot phases.
  struct Live { unsigned live=0,highWater=0; unsigned long long admits=0,refusedLoad=0,refusedIova=0,stale=0,reasks=0; };
  const auto counters=[]{
    char text[3072];piano_video_vt_report(text,sizeof text);
    const char *at=std::strstr(text," out-of-order-prevented ");assert(at);
    Live v;char phases[128]={};int used=0;
    assert(std::sscanf(at," out-of-order-prevented %*llu native-live %u concurrent-high-water %u second-session-admits %llu"
      " refused-load %llu refused-iova %llu hfi-stale %llu slot-phases %127[^ \n] encoder-parked-aerial %*llu encoder-busy-refused %*llu arena-refusal-reasks %llu encoder-held %*u%n",
      &v.live,&v.highWater,&v.admits,&v.refusedLoad,&v.refusedIova,&v.stale,phases,&v.reasks,&used)==8&&at[used]=='\n');
    assert(std::count(phases,phases+sizeof phases,'/')==int(pianovideo::stream::kMaxNativeSessions)-1);
    return v;
  };
  struct Limit {
    explicit Limit(unsigned value){nativeSessionLimit=value;}
    ~Limit(){nativeSessionLimit=1;}
  };
  const hevcfixture::Vui rate{.scale=240,.ticks=1};
  const hevcfixture::Fixture aerial(10,true,3840,2160,183,0,4,&rate,nullptr,0,false,6);
  const auto au=avcfixture::lengthPrefixed({aerial.slice()});
  uint8_t avcc[38];Harness::avcConfig(avcc);
  piano_video_vt_park_ms=0;piano_video_vt_retire_wait_ms=0;

  // (i) Two clients, each on its own native session: interleaved pictures, independent close, no second-session admit.
  {
    Limit limit(2);native.reset();native.submitLimit=1000;native.copyNoShow=true;native.routeTokens=true;
    const auto before=counters();const auto busy=gVt.nativeBusy,handoffs=gVt.handoffs,pending=gVt.leasePending;
    Harness a(false),b(false);nameClient(a,"QuickTime");nameClient(b,"IINA");
    a.allowEmpty=b.allowEmpty=true;a.twoLive=b.twoLive=true;
    std::vector<std::string> log,workerLog;ioLogCapture=&log;workerLogCapture=&workerLog;
    assert(!a.createDecoder(cc("avc1"))&&replyStatus(a)==0);
    assert(!b.createDecoder(cc("avc1"))&&replyStatus(b)==0);
    Session *sa=a.session(),*sb=b.session();
    assert(!a.startDecoder()&&replyStatus(a)==0&&sa->started&&counters().live==1);
    assert(!b.startDecoder()&&replyStatus(b)==0&&sb->started&&sb->workerRunning&&counters().live==2&&
      native.opens==2&&native.prepares==2&&native.openAsks==2);
    assert(sa->native!=sb->native&&!sa->retireWanted&&!sb->retireWanted&&!nativeReservation()&&
      gVt.nativeBusy==busy&&gVt.handoffs==handoffs);
    assert(counters().highWater==std::max(before.highWater,2u)&&counters().admits==before.admits);
    a.messages.clear();b.messages.clear();
    for(unsigned round=1;round<=3;++round){
      assert(!a.submitFrame(sa->uuid,a.token(round),round)&&!b.submitFrame(sb->uuid,b.token(round),round));
      until([&]{return a.empties>=round&&b.empties>=round;},[&]{a.pump(false);b.pump(false);});
      assert(a.admissions==round&&b.admissions==round&&native.submits==2*round&&native.releases==2*round&&!native.loans);
      assert(a.pending==0&&b.pending==0&&counters().live==2);
    }
    assert(a.empties==3&&b.empties==3&&a.images==0&&b.images==0&&a.dbufs==0&&b.dbufs==0);   // no-output pictures: no destination asked
    // a closes alone: one native close, its own session; b keeps decoding on the other.
    a.invalidating=true;assert(!sendTo(a,sa->uuid,cc("dinv"),300));
    until([&]{return a.dinvReplies==1;},[&]{a.pump(false);b.pump(false);});
    a.workerThread.join();
    assert(a.dinvStatus==0&&counters().live==1&&native.closes==1&&sb->workerRunning&&sb->started);
    assert(!sendTo(a,sa->uuid,cc("-dec"),301)&&!a.client->live[0]&&!a.client->live[1]);
    assert(!b.submitFrame(sb->uuid,b.token(4),4));
    until([&]{return b.empties>=4;},[&]{b.pump(false);});
    assert(b.admissions==4&&native.submits==7&&counters().live==1);
    b.invalidating=true;assert(!sendTo(b,sb->uuid,cc("dinv"),302));
    until([&]{return b.dinvReplies==1;},[&]{b.pump(false);});
    b.workerThread.join();
    assert(b.dinvStatus==0&&native.closes==2&&counters().live==0&&!nativeReservation());
    assert(!sendTo(b,sb->uuid,cc("-dec"),303)&&!b.client->live[0]);
    assert(logged(log,"row66 share")==0&&logged(workerLog,"row66 share")==0&&logged(log,"row66 v4")==0&&gVt.leasePending==pending);
    assert(counters().highWater==std::max(before.highWater,2u)&&counters().admits==before.admits);
    ioLogCapture=nullptr;workerLogCapture=nullptr;native.copyNoShow=false;native.routeTokens=false;
    std::puts("Row 66 video multi (i) PASS: two clients decode interleaved on two native sessions, each closes alone");
  }

  // (ii) One client, two decoders: every Dbuf request, surface lookup, copy and Demt stays with the decoder that owns the
  //      token; each closes alone; a third decoder keeps the refusal and says why.
  {
    Limit limit(2);native.reset();native.submitLimit=1000;native.copyImages=true;native.routeTokens=true;
    {std::lock_guard<std::mutex> l(lookup.mutex);lookup.entered=false;lookup.proceed=true;lookup.locked=false;
     lookup.held=lookup.released=lookup.locks=lookup.unlocks=0;}
    const auto before=counters();const auto refused=gVt.refusedBusy,created=gVt.created;
    Harness h(false);nameClient(h,"QuickTime");h.allowEmpty=true;h.twoLive=true;
    std::vector<std::string> log,workerLog;ioLogCapture=&log;workerLogCapture=&workerLog;
    assert(!h.createDecoder(cc("avc1"))&&replyStatus(h)==0);
    Session *first=h.session();
    assert(!h.startDecoder()&&replyStatus(h)==0&&first->started&&counters().live==1);
    ++h.epoch;assert(!h.createDecoder(cc("avc1"))&&replyStatus(h)==0);
    Session *second=h.client->live[1];
    assert(second&&second!=first&&h.session()==first&&!second->started&&gVt.secondAdmits==before.admits+1);
    assert(logged(log,"PianoVideoVT row66 v4: +dec pid 1 admitted beside a live decoder (live 2, client limit 16, native limit 2): "
      "both decode in hardware, each closes alone\n")==1);
    h.joinTarget=&h.secondWorker;
    assert(!h.startAvc(320,240,avcc,sizeof avcc,false,cc("dsta"),second->uuid)&&replyStatus(h)==0);
    h.joinTarget=&h.workerThread;
    assert(second->started&&second->workerRunning&&first->workerRunning&&first->native!=second->native&&counters().live==2);
    auto *surfaces=new TestSurface;surfaces->pooled=true;h.serve(surfaces);   // one task, both its decoders
    h.messages.clear();
    for(unsigned round=1;round<=2;++round){
      const unsigned images=h.images;
      assert(!h.submitFrame(first->uuid,h.token(round),round));
      until([&]{return h.images>=images+1;},[&]{h.pump(false);});
      assert(!h.submitFrame(second->uuid,h.token(10+round),10+round));
      until([&]{return h.images>=images+2;},[&]{h.pump(false);});
      assert(h.dbufs==2*round&&h.images==images+2&&native.submits==2*round&&native.releases==2*round&&!native.loans);
      assert(first->surfaceOpens==round&&second->surfaceOpens==round&&first->surfaceCloses==round&&
             second->surfaceCloses==round&&!first->maps&&!second->maps&&!h.pending);
    }
    assert(h.emitOrder.size()==4&&h.emitOrder[0]==h.token(1)&&h.emitOrder[1]==h.token(11)&&
           h.emitOrder[2]==h.token(2)&&h.emitOrder[3]==h.token(12));
    // A third decoder of this client: the existing refusal, byte for byte. The client-limit loud line belongs to a client
    // holding all 16 slots (video-multi c); here the native layer is full (limit 2), so that line stays silent.
    until([&]{return retired(first)&&retired(second);},[&]{h.pump(false);});
    ++h.epoch;
    assert(!h.createDecoder(cc("avc1"))&&replyStatus(h)==kUnsupported);
    assert(h.session()==first&&h.client->live[1]==second&&gVt.refusedBusy==refused+1&&gVt.created==created+2);
    assert(std::count_if(log.begin(),log.end(),[](const std::string &at){   // the idle value is a clock reading
      return at.rfind("PianoVideoVT state: +dec pid 1 refused: the client's decoder is still open (idle ",0)==0&&
             at.find(" ms, pending 0, park-ms 0)\n")!=std::string::npos;})==1);
    assert(logged(log,"PianoVideoVT row66 v4: +dec pid 1 refused: the client already holds its 2 live decoders; +dec status -12910, "
      "VideoToolbox selects software for this VT session: the native layer hosts 2 decoder session(s) at a time\n")==0);
    // The first closes alone; the second moves to the first slot and keeps decoding (its callback target is its own).
    h.invalidating=true;assert(!sendTo(h,first->uuid,cc("dinv"),300));
    until([&]{return h.dinvReplies==1;},[&]{h.pump(false);});
    h.workerThread.join();
    assert(h.dinvStatus==0&&native.closes==1&&counters().live==1&&second->workerRunning&&first->surfaceOpens==2);
    h.invalidating=false;h.target=true;
    assert(!sendTo(h,first->uuid,cc("-dec"),301)&&h.session()==second&&!h.client->live[1]);
    assert(!h.submitFrame(second->uuid,h.token(13),13));
    until([&]{return h.images>=5;},[&]{h.pump(false);});
    assert(h.dbufs==5&&native.submits==5&&second->surfaceOpens==3);
    h.invalidating=true;assert(!sendTo(h,second->uuid,cc("dinv"),302));
    until([&]{return h.dinvReplies==2;},[&]{h.pump(false);});
    h.secondWorker.join();
    assert(h.dinvStatus==0&&native.closes==2&&counters().live==0&&!nativeReservation());
    assert(!sendTo(h,second->uuid,cc("-dec"),303)&&!h.client->live[0]&&!h.client->live[1]);
    assert(counters().highWater==std::max(before.highWater,2u)&&counters().admits==before.admits+1);
    ioLogCapture=nullptr;workerLogCapture=nullptr;native.copyImages=false;native.routeTokens=false;
    std::puts("Row 66 video multi (ii) PASS: one client, two decoders, UUID-routed Dbuf/Demt, independent dinv/-dec, third refused");
  }

  // (iii) The aerials and a player together: both native, no yield, no lease-pending, whichever asks second.
  for(bool aerialsFirst:{true,false}){
    Limit limit(2);native.reset();native.submitLimit=1000;native.copyNoShow=true;native.routeTokens=true;
    wideHeld=true;pianovideo::decodeHevcL61=1;
    const auto before=counters();
    const auto handoffs=gVt.handoffs,pending=gVt.leasePending,busy=gVt.nativeBusy,parked=gVt.parked;
    Harness wallpaper(false),player(false);nameClient(wallpaper,"WallpaperAerials");nameClient(player,"QuickTime");
    wallpaper.allowEmpty=player.allowEmpty=true;wallpaper.syncOriginals=true;
    std::vector<std::string> log,workerLog;ioLogCapture=&log;workerLogCapture=&workerLog;
    assert(!wallpaper.createDecoder(cc("hvc1"))&&replyStatus(wallpaper)==0);
    assert(!player.createDecoder(cc("avc1"))&&replyStatus(player)==0);
    Session *aerialSession=wallpaper.session(),*playerSession=player.session();
    const auto startAerials=[&]{assert(!wallpaper.startAvc(3840,2160,aerial.hvcc.data(),unsigned(aerial.hvcc.size()),true));};
    const auto startPlayer=[&]{assert(!player.startDecoder());};
    if(aerialsFirst){startAerials();startPlayer();}else{startPlayer();startAerials();}
    assert(replyStatus(wallpaper)==0&&replyStatus(player)==0);
    assert(aerialSession->started&&aerialSession->workerRunning&&aerialSession->syncCompletion&&
           playerSession->started&&playerSession->workerRunning);
    assert(aerialSession->config.s.maxDpb==6&&aerialSession->config.s.maxReorder==4);
    assert(counters().live==2&&native.opens==2&&native.prepares==2&&native.openAsks==2&&!nativeReservation());
    assert(gVt.handoffs==handoffs&&gVt.leasePending==pending&&gVt.nativeBusy==busy&&gVt.parked==parked&&
           !aerialSession->retireWanted&&!aerialSession->successor&&!playerSession->leasePending&&!playerSession->yieldWanted);
    assert(logged(log,"row66 share")==0&&logged(workerLog,"row66 share")==0&&logged(log,"native lease refused")==0&&
           logged(log,"falls back")==0);
    wallpaper.messages.clear();player.messages.clear();
    // Both decode: the aerial's synchronous original (Demt, ACK, then its dfrm reply) and the player's async picture.
    assert(!player.submitFrame(playerSession->uuid,player.token(1),1));
    assert(!wallpaper.submitLargeFrame(aerialSession->uuid,wallpaper.token(1),1,au,9));
    until([&]{return player.empties>=1&&wallpaper.empties>=1&&wallpaper.admissions>=1;},[&]{player.pump(false);wallpaper.pump(false);});
    assert(player.admissions==1&&native.submits==2&&native.releases==2&&!native.loans&&wallpaper.pending==0&&player.pending==0);
    assert(!wallpaper.submitLargeFrame(aerialSession->uuid,wallpaper.token(2),2,au,9));
    until([&]{return wallpaper.empties>=2&&wallpaper.admissions>=2;},[&]{player.pump(false);wallpaper.pump(false);});
    assert(native.submits==3&&wallpaper.pending==0);
    player.invalidating=true;assert(!sendTo(player,playerSession->uuid,cc("dinv"),300));
    until([&]{return player.dinvReplies==1;},[&]{player.pump(false);wallpaper.pump(false);});
    player.workerThread.join();
    assert(player.dinvStatus==0&&native.closes==1&&counters().live==1&&aerialSession->workerRunning);
    wallpaper.invalidating=true;assert(!sendTo(wallpaper,aerialSession->uuid,cc("dinv"),301));
    until([&]{return wallpaper.dinvReplies==1;},[&]{player.pump(false);wallpaper.pump(false);});
    wallpaper.workerThread.join();
    assert(wallpaper.dinvStatus==0&&native.closes==2&&counters().live==0&&!nativeReservation());
    assert(!sendTo(player,playerSession->uuid,cc("-dec"),302)&&!player.client->live[0]);
    assert(!sendTo(wallpaper,aerialSession->uuid,cc("-dec"),303)&&!wallpaper.client->live[0]);
    assert(gVt.handoffs==handoffs&&gVt.leasePending==pending&&gVt.nativeBusy==busy&&gVt.parked==parked);
    assert(counters().highWater==std::max(before.highWater,2u)&&counters().admits==before.admits);
    ioLogCapture=nullptr;workerLogCapture=nullptr;
  }
  wideHeld=false;pianovideo::decodeHevcL61=0;native.copyNoShow=false;native.routeTokens=false;native.reset();
  std::puts("Row 66 video multi (iii) PASS: aerials and player both native in either order, no yield, no lease-pending");

  // (iv) Both native sessions taken: a third session gets the row 66 share path, byte for byte. A player over an aerials
  //      holder and a player yields the aerials session; an aerials decoder behind two players is lease-pending and
  //      resumes on the first freed slot.
  {
    Limit limit(2);native.reset();native.submitLimit=1000;native.copyNoShow=true;native.routeTokens=true;
    wideHeld=true;pianovideo::decodeHevcL61=1;
    const auto before=counters();
    const auto handoffs=gVt.handoffs,pending=gVt.leasePending,resumed=gVt.leaseResumed,busy=gVt.nativeBusy,parked=gVt.parked;
    Harness wallpaper(false),holder(false),player(false);
    nameClient(wallpaper,"WallpaperAerials");nameClient(holder,"QuickTime");nameClient(player,"QuickTime");
    wallpaper.allowEmpty=true;wallpaper.syncOriginals=true;
    std::vector<std::string> log,workerLog;ioLogCapture=&log;workerLogCapture=&workerLog;
    assert(!wallpaper.createDecoder(cc("hvc1"))&&replyStatus(wallpaper)==0);
    assert(!holder.createDecoder(cc("avc1"))&&replyStatus(holder)==0);
    assert(!player.createDecoder(cc("avc1"))&&replyStatus(player)==0);
    Session *aerialSession=wallpaper.session(),*holderSession=holder.session(),*playerSession=player.session();
    assert(!wallpaper.startAvc(3840,2160,aerial.hvcc.data(),unsigned(aerial.hvcc.size()),true)&&replyStatus(wallpaper)==0);
    assert(!holder.startDecoder()&&replyStatus(holder)==0&&counters().live==2&&native.openAsks==2);
    wallpaper.messages.clear();holder.messages.clear();player.messages.clear();
    // The player's dsta asks the native layer, is refused, and takes the aerials session's slot: no reply before its close.
    const unsigned asks=native.openAsks;
    assert(!player.startDecoder()&&!hasReply(player,cc("dsta"),2));
    assert(native.openAsks==asks+1&&gVt.nativeBusy==busy+1&&gVt.lastNativeBusy==-16);
    assert(aerialSession->retireWanted&&aerialSession->successor==playerSession&&nativeReservation()==playerSession&&
           gVt.handoffs==handoffs+1&&holderSession->workerRunning);
    assert(logged(log,"PianoVideoVT row66 share: player pid 1 takes the lease; aerials session "+std::to_string(aerialSession->native)+
      " retires after its current picture, dsta deferred\n")==1);
    until([&]{return hasReply(player,cc("dsta"),2)&&!playerSession->yieldWanted;},[]{});
    assert(replyStatus(player)==0&&playerSession->started&&playerSession->workerRunning&&!playerSession->yieldWanted&&
           !nativeReservation()&&counters().live==2);
    wallpaper.workerThread.join();
    assert(aerialSession->parked&&!aerialSession->native&&!aerialSession->workerRunning&&gVt.parked==parked+1&&native.closes==1);
    assert(logged(workerLog,"PianoVideoVT row66 share: player dsta completed after aerials close session "+std::to_string(aerialSession->leased)+
      " status 0\n")==1);
    // The new player really uses the retired slot; the first player never noticed.
    dropType(player,cc("Dpba"));player.allowEmpty=true;
    assert(!player.submitFrame(playerSession->uuid,player.token(1),1));
    until([&]{return player.empties>=1;},[&]{player.pump(false);});
    assert(player.admissions==1&&native.submits==1&&holderSession->workerRunning&&counters().live==2);
    // The parked aerial drops a picture and never re-selects software; its replacement decoder waits behind two players.
    const auto parkedFrames=gVt.parkedFrames;
    assert(wallpaper.submitLargeFrame(aerialSession->uuid,(wallpaper.client->nextRequest<<32)|90,90,au,9)==kBadState&&
           gVt.parkedFrames==parkedFrames+1&&wallpaper.client->parked[0]==aerialSession);
    ++wallpaper.epoch;assert(!wallpaper.createDecoder(cc("hvc1"))&&replyStatus(wallpaper)==0);
    Session *waiting=wallpaper.session();
    assert(waiting&&waiting!=aerialSession&&!waiting->started);
    assert(!wallpaper.startAvc(3840,2160,aerial.hvcc.data(),unsigned(aerial.hvcc.size()),true)&&replyStatus(wallpaper)==0);
    assert(waiting->leasePending&&!waiting->started&&!waiting->workerRunning&&counters().live==2&&
           gVt.leasePending==pending+1&&gVt.nativeBusy==busy+2&&native.openAsks==asks+3);   // refused, the handoff's open, refused
    assert(waiting->config.s.maxDpb==6&&waiting->config.s.maxReorder==4);
    assert(logged(log,"PianoVideoVT row66 share: dsta pid 1 admitted lease-pending behind player pid 1; status 0, software-decode 0\n")==1);
    wallpaper.messages.clear();
    assert(wallpaper.submitLargeFrame(waiting->uuid,wallpaper.token(1),1,au,9)==kBadState&&!waiting->started);
    // A player closes: the waiting aerial's first real picture takes the freed slot.
    holder.invalidating=true;assert(!sendTo(holder,holderSession->uuid,cc("dinv"),300));
    until([&]{return holder.dinvReplies==1;},[&]{holder.pump(false);player.pump(false);wallpaper.pump(false);});
    holder.workerThread.join();
    assert(holder.dinvStatus==0&&native.closes==2&&counters().live==1);
    assert(!sendTo(holder,holderSession->uuid,cc("-dec"),301)&&!holder.client->live[0]);
    assert(!kernelThreadJoinTarget);kernelThreadJoinTarget=&wallpaper.workerThread;   // the resume starts the aerial's worker here
    const int resumedFrame=wallpaper.submitLargeFrame(waiting->uuid,wallpaper.token(1),1,au,9);
    kernelThreadJoinTarget=nullptr;assert(!resumedFrame);
    assert(waiting->started&&waiting->workerRunning&&!waiting->leasePending&&counters().live==2&&gVt.leaseResumed==resumed+1);
    dropType(wallpaper,cc("Dpba"));
    until([&]{return wallpaper.empties>=1&&wallpaper.admissions>=1;},[&]{player.pump(false);wallpaper.pump(false);});
    assert(native.submits==2&&wallpaper.pending==0&&playerSession->workerRunning);
    player.invalidating=true;assert(!sendTo(player,playerSession->uuid,cc("dinv"),302));
    until([&]{return player.dinvReplies==1;},[&]{player.pump(false);wallpaper.pump(false);});
    workerExited(playerSession);   // started by the aerials worker through the handoff
    wallpaper.invalidating=true;assert(!sendTo(wallpaper,waiting->uuid,cc("dinv"),303));
    until([&]{return wallpaper.dinvReplies==1;},[&]{player.pump(false);wallpaper.pump(false);});
    wallpaper.workerThread.join();
    assert(player.dinvStatus==0&&wallpaper.dinvStatus==0&&native.closes==4&&counters().live==0&&!nativeReservation());
    assert(!sendTo(player,playerSession->uuid,cc("-dec"),304)&&!player.client->live[0]);
    assert(!sendTo(wallpaper,waiting->uuid,cc("-dec"),305)&&!wallpaper.client->live[0]);
    assert(gVt.handoffs==handoffs+1&&gVt.parked==parked+1&&counters().admits==before.admits);
    assert(counters().highWater==std::max(before.highWater,2u));
    ioLogCapture=nullptr;workerLogCapture=nullptr;
  }
  wideHeld=false;pianovideo::decodeHevcL61=0;native.copyNoShow=false;native.routeTokens=false;native.reset();
  std::puts("Row 66 video multi (iv) PASS: both native sessions taken; player yields the aerials, aerials waits lease-pending and resumes");

  // (v) The limit back at 1 (the kext's answer until the native work lands): a second client and a client's second decoder
  //      are refused exactly as before, and the three counters stay where they were.
  {
    Limit limit(1);native.reset();native.submitLimit=1000;native.copyNoShow=true;native.routeTokens=true;
    const auto before=counters();
    const auto admits=gVt.secondAdmits,busy=gVt.nativeBusy,refused=gVt.refusedBusy,handoffs=gVt.handoffs,created=gVt.created;
    Harness first(false),second(false);nameClient(first,"QuickTime");nameClient(second,"QuickTime");
    first.allowEmpty=true;first.twoLive=second.twoLive=true;
    std::vector<std::string> log,workerLog;ioLogCapture=&log;workerLogCapture=&workerLog;
    assert(!first.createDecoder(cc("avc1"))&&replyStatus(first)==0);
    assert(!first.startDecoder()&&replyStatus(first)==0&&counters().live==1);
    assert(!second.createDecoder(cc("avc1"))&&replyStatus(second)==0);
    second.messages.clear();
    assert(!second.startDecoder()&&replyStatus(second)==kDecoderUnavailable&&!second.session()->started&&counters().live==1&&
           gVt.nativeBusy==busy+1&&native.opens==1);
    assert(logged(log,"PianoVideoVT state: dsta pid 1 native lease refused -16 (another session holds the core): this session falls back\n")==1);
    assert(!sendTo(second,second.session()->uuid,cc("-dec"),300)&&!second.client->live[0]);
    // A second decoder of the first client: the existing -12910, no loud v4 line, no second slot.
    ++first.epoch;
    assert(!first.createDecoder(cc("avc1"))&&replyStatus(first)==kUnsupported);
    assert(first.client->live[0]==first.session()&&!first.client->live[1]&&gVt.refusedBusy==refused+1&&gVt.created==created+2);
    assert(std::count_if(log.begin(),log.end(),[](const std::string &at){
      return at.rfind("PianoVideoVT state: +dec pid 1 refused: the client's decoder is still open (idle ",0)==0;})==1&&
           logged(log,"row66 v4")==0&&logged(workerLog,"row66 v4")==0);
    assert(counters().live==1&&first.session()->workerRunning);
    first.messages.clear();
    assert(!first.submitFrame(first.session()->uuid,first.token(1),1));
    until([&]{return first.empties>=1;},[&]{first.pump(false);});
    assert(first.admissions==1&&native.submits==1);
    first.invalidating=true;assert(!sendTo(first,first.session()->uuid,cc("dinv"),301));
    until([&]{return first.dinvReplies==1;},[&]{first.pump(false);});
    first.workerThread.join();
    assert(first.dinvStatus==0&&counters().live==0&&native.closes==1);
    assert(counters().highWater==before.highWater&&gVt.secondAdmits==admits&&gVt.handoffs==handoffs);
    assert(!sendTo(first,first.session()->uuid,cc("-dec"),302)&&!first.client->live[0]);
    ioLogCapture=nullptr;workerLogCapture=nullptr;native.copyNoShow=false;native.routeTokens=false;
    std::puts("Row 66 video multi (v) PASS: native limit 1 keeps today's refusals byte-exact; counters unchanged");
  }

  // (vi) One client holding four live decoders (video-multi c: the client's live array is the native slot count), and a
  //      fifth +dec past the native limit taking the existing share/fallback bytes. Every picture is routed to the decoder
  //      that owns its token; each closes alone.
  {
    Limit limit(4);native.reset();native.submitLimit=1000;native.copyNoShow=true;native.routeTokens=true;
    const auto before=counters();const auto admits=gVt.secondAdmits,busy=gVt.nativeBusy,refused=gVt.refusedBusy;
    Harness h(false);nameClient(h,"QuickTime");h.allowEmpty=true;h.twoLive=true;
    std::vector<std::string> log,workerLog;ioLogCapture=&log;workerLogCapture=&workerLog;
    assert(!h.createDecoder(cc("avc1"))&&replyStatus(h)==0);
    Session *live[4]={h.session(),nullptr,nullptr,nullptr};
    assert(!h.startDecoder()&&replyStatus(h)==0&&live[0]->started&&counters().live==1);
    for(unsigned n=1;n<4;++n){
      ++h.epoch;assert(!h.createDecoder(cc("avc1"))&&replyStatus(h)==0);
      live[n]=h.client->live[n];assert(live[n]&&live[n]!=live[0]&&!live[n]->started);
      h.joinTarget=n==1?&h.secondWorker:&h.extraWorker[n-2];
      assert(!h.startAvc(320,240,avcc,sizeof avcc,false,cc("dsta"),live[n]->uuid)&&replyStatus(h)==0);
      h.joinTarget=&h.workerThread;   // the next start names its own target
      assert(live[n]->started&&live[n]->workerRunning&&counters().live==n+1&&native.opens==n+1);
      assert(logged(log,("PianoVideoVT row66 v4: +dec pid 1 admitted beside a live decoder (live "+std::to_string(n+1)+
        ", client limit 16, native limit 4): both decode in hardware, each closes alone\n").c_str())==1);
    }
    assert(gVt.secondAdmits==admits+3&&counters().live==4&&counters().highWater==std::max(before.highWater,4u)&&
           gVt.nativeBusy==busy&&!nativeReservation());
    h.messages.clear();
    for(unsigned round=1;round<=3;++round){
      for(unsigned n=0;n<4;++n)assert(!h.submitFrame(live[n]->uuid,h.token(10*round+n),10*round+n));
      until([&]{return h.empties>=4*round;},[&]{h.pump(false);});
      assert(h.admissions==4*round&&native.submits==4*round&&native.releases==4*round&&!native.loans&&counters().live==4);
    }
    // Past the native limit with the client still holding free slots: the existing refusal bytes, no loud v4 line.
    until([&]{return retired(live[0])&&retired(live[1])&&retired(live[2])&&retired(live[3]);},[&]{h.pump(false);});
    ++h.epoch;
    assert(!h.createDecoder(cc("avc1"))&&replyStatus(h)==kUnsupported);
    assert(!h.client->live[4]&&gVt.refusedBusy==refused+1&&counters().live==4);
    assert(std::count_if(log.begin(),log.end(),[](const std::string &at){   // the idle value is a clock reading
      return at.rfind("PianoVideoVT state: +dec pid 1 refused: the client's decoder is still open (idle ",0)==0&&
             at.find(" ms, pending 0, park-ms 0)\n")!=std::string::npos;})==1);
    assert(logged(log,"row66 v4: +dec pid 1 refused")==0&&logged(workerLog,"row66 v4: +dec pid 1 refused")==0);
    // Independent close of each live decoder, first slot first: the compaction keeps live[0] the live one throughout.
    for(unsigned n=0;n<4;++n){
      const auto uuid=live[n]->uuid;
      h.invalidating=true;assert(!sendTo(h,uuid,cc("dinv"),300+n));
      until([&]{return h.dinvReplies==n+1;},[&]{h.pump(false);});
      (n==0?h.workerThread:n==1?h.secondWorker:h.extraWorker[n-2]).join();
      assert(h.dinvStatus==0&&native.closes==n+1&&counters().live==4-n-1);
      h.invalidating=false;
      assert(!sendTo(h,uuid,cc("-dec"),310+n)&&h.session()==(n<3?live[n+1]:nullptr));
    }
    assert(!nativeReservation());
    assert(!h.client->live[0]&&!h.client->live[1]&&!h.client->live[2]&&!h.client->live[3]&&!h.client->live[4]);
    ioLogCapture=nullptr;workerLogCapture=nullptr;native.copyNoShow=false;native.routeTokens=false;
    std::puts("Row 66 video multi (vi) PASS: one client, four live decoders, interleaved FBDs routed per token, fifth refused with the existing bytes, each closes alone");
  }
  native.reset();assert(nativeSessionLimit==1&&!wideHeld&&!pianovideo::decodeHevcL61&&!ioLogCapture);
}

static void chromeVp9Default() {
  // The GPU process registers supplemental VP9 before caching its hardware probe.
  // Feed the PV side of that probe using the initial codec settings.
  Harness h(false, {vtclient::Kind::ChromeGpu, false});
  wideHeld = true;
  native.reset();
  uint8_t b[256], uuid[16] = {};
  Writer w(b, sizeof b);
  w.header(cc("decs"), FlagRequest, uuid, 1);
  assert(!h.ingress(w, b));
  {
    Param list;
    const auto &reply = h.messages.back();
    assert(param(reply.data(), uint32_t(reply.size()), cc(",dec"), list) && list.type == cc("=pls"));
    const InventoryView view(list.value, list.size);
    uint64_t count;
    const auto *entries = view.body(view.top, 10, count);
    assert(count == 5);   // the fifth is the software HEVC entry, codecInventoryCases
    const auto vp9 = entries[2], av1 = entries[3];
    assert(view.string(view.key(entries[4], "CMClassImplementationID"), PIANO_VT_DECODER_HEVC_SOFTWARE));
    const auto av1Type = view.key(av1, "VTCodecType");
    const auto *av1Types = view.body(av1Type, 10, count);
    assert(count == 1 && view.string(av1Types[0], "av01"));
    assert(view.string(view.key(av1, "CMClassImplementationName"), "PianoVideo native bounded AV1 Main"));
    assert(view.string(view.key(av1, "CMClassImplementationID"), "com.unixnu.pianovideo.decoder.av1"));
    const auto *types = view.body(view.key(vp9, "VTCodecType"), 10, count);
    assert(count == 1 && view.string(types[0], "vp09"));
    assert(view.string(view.key(vp9, "CMClassImplementationName"), "PianoVideo native bounded VP9 profiles 0/2"));
    assert(view.string(view.key(vp9, "CMClassImplementationID"), "com.unixnu.pianovideo.decoder.vp9"));
    assert(view.integer(view.key(vp9, "VTRating")) == 400);
    checkVp9Capabilities(view, view.key(vp9, "VTDecoderCapabilities"));
  }
  h.codecQuery(cc("vp09"));
  {
    Param caps;
    const auto &reply = h.messages.back();
    assert(replyStatus(h) == 0);
    assert(param(reply.data(), uint32_t(reply.size()), cc(",dca"), caps) && caps.type == cc("=pls"));
    const InventoryView view(caps.value, caps.size);
    checkVp9Capabilities(view, view.top);
  }
  assert(!native.opens && !native.prepares);
  const auto before = vp9Stats;
  assert(!h.createDecoder(cc("vp09")) && h.session());
  // Chromium synthesizes a v1 vpcC with level 5.1, 8-bit 4:2:0.
  assert(!h.startVp9(3840, 2160, 0, 8, 51));
  assert(replyStatus(h) == 0 && h.session()->guardWide && native.opens == 1 && native.prepares == 1);
  assert(vp9Stats.wide == before.wide + 1 && vp9Stats.format == before.format);
  assert(!h.startVp9(3840, 2160, 0, 8, 51, cc("dcan")));
  int32_t can = 0;
  const auto &reply = h.messages.back();
  assert(replyStatus(h) == 0 && paramS32(reply.data(), uint32_t(reply.size()), cc(",can"), can) && can == 1);
  h.removeUuid(h.session()->uuid);
  h.workerThread.join();
  assert(native.closes == 1);
  wideHeld = false;
  native.reset();
  {
    Harness player(false, {vtclient::Kind::WebKitGpu, false});
    const uint64_t av1Asked = gVt.av01Asked;
    assert(!player.createDecoder(cc("av01")) && player.session());
    assert(!player.startAv1(1920, 1080));
    assert(replyStatus(player) == 0 && native.opens == 1 && native.prepares == 1);
    assert(player.session()->started && gVt.av01Asked == av1Asked + 1);
    player.removeUuid(player.session()->uuid);
    player.workerThread.join();
    assert(native.closes == 1);
    native.reset();
  }
  std::puts("VP9/AV1 defaults PASS: hardware inventory, 2160p VP9 and 1080p AV1 native start and close");
}

static void aerialCadence() {
  const auto outputs=gVt.hevcUhd;
  constexpr unsigned width=3840, height=2160, steady=400, frames=steady+4;
  const hevcfixture::Fixture main10(10,true,width,height,183);
  const auto idr=avcfixture::lengthPrefixed({main10.slice()});
  const auto inter=avcfixture::lengthPrefixed({main10.slice(1,1)});
  const auto before=hevcStats;
  const auto started=gVt.started;
  native.reset();
  native.copyImages=true;native.submitLimit=frames;
  native.fillRaw=[](Frame &f){
    auto &l=f.layout;
    l.width=l.codedWidth=width;l.height=l.codedHeight=height;
    l.format=cc("x420");l.codec=cc("hvc1");l.bitdepth=10;
    l.stride=width*2;l.scanlines=2176;l.uvOffset=l.stride*l.scanlines;l.bytes=l.uvOffset*3/2;
    native.raw.resize(l.bytes,0x50);
  };
  wideHeld=true;pianovideo::decodeHevcL61=1;testClockMs=10000;
  Harness h(false);
  assert(!h.createDecoder(cc("hvc1")) && !h.startAvc(width,height,main10.hvcc.data(),unsigned(main10.hvcc.size()),true));
  assert(replyStatus(h)==0 && h.session()->config.hevcHighLevel);
  h.messages.clear(); // The start exchange includes Dpba attributes, outside the frame pump.
  auto *s=h.session();
  auto *surface=new TestSurface(width,height);
  surface->pooled=surface->tenBit=true;
  h.serve(surface);
  {std::lock_guard<std::mutex> lock(lookup.mutex);lookup.proceed=true;}
  // Sustain the round-four offer rate long enough to exhaust the old
  // 64-frame burst allowance. The sample clock stays at 240 fps.
  for (unsigned i=0;i<steady;++i) {
    testClockMs=10000+i*1000/79;
    assert(!h.submitLargeFrame(s->uuid,h.token(i+1),i+1,i?inter:idr,1,i,240,1));
    while (h.images<=i) h.pump();
  }
  assert(h.session()==s && native.opens==1 && !native.closes && gVt.started==started+1);
  assert(hevcStats.measuredMilliFps>=239990 && hevcStats.measuredMilliFps<=240010);

  // A refill can arrive in one batch. Finish must allow its Dbuf and Demt exchanges to complete.
  const uint64_t refillAt=testClockMs.load()+100;
  testClockMs=refillAt;
  for(unsigned i=steady;i<frames;++i)
    assert(!h.submitLargeFrame(s->uuid,h.token(i+1),i+1,inter,1,i,240,1));
  h.requestType(cc("dfin"),frames+1000);
  for(unsigned i=steady;i<frames;++i){
    testClockMs=refillAt+(i-steady)*8;
    while(h.images<=i)h.pump();
  }
  while (!h.dfinReplies) h.pump();
  assert(!h.dfinStatus && !h.errors && !h.originalErrors && !h.pending);
  assert(hevcStats.measuredTrips==before.measuredTrips && hevcStats.frames==before.frames+frames);
  assert(native.submits==frames && native.releases==frames && !native.loans);
  for (const auto &item:h.completions) assert(item.second==1);
  h.requestType(cc("dinv"),frames+1001);
  while (!h.dinvReplies) h.pump();
  h.workerThread.join();
  assert(!h.dinvStatus && native.closes==1);
  pianovideo::decodeHevcL61=0;testClockMs=0;wideHeld=false;native.reset();
  assert(gVt.hevcUhd.direct==outputs.direct&&gVt.hevcUhd.copied==outputs.copied+frames);
  std::printf("HEVC L6.1 aerial cadence PASS: %u P010 pictures, 79 requests/s, 240-fps timestamps, one session, zero trips\n",frames);
}

// pad1 2026-12-13 22:14: a session that resumes from lease-pending mid-GOP refuses inter pictures before its first IDR
// (first-picture-not-IDR, kBadData, 1136 lines). The refusal admits nothing, so it never wedges the session: the next IDR
// is the first picture and decoding continues. The aerial assets start on IDR_W_RADL (all 58 IRAPs of the 22:14 clip
// are IDR, no CRA, no recovery-point SEI), so the IDR gate stays.
static void firstPictureRecoveryCase() {
  constexpr unsigned width=3840, height=2160, skipped=6, decoded=3;
  const hevcfixture::Fixture main10(10,true,width,height,183);
  const auto idr=avcfixture::lengthPrefixed({main10.slice()});
  const auto inter=avcfixture::lengthPrefixed({main10.slice(1,1)});
  native.reset();
  native.copyImages=true;native.submitLimit=decoded;
  native.fillRaw=[](Frame &f){
    auto &l=f.layout;
    l.width=l.codedWidth=width;l.height=l.codedHeight=height;
    l.format=cc("x420");l.codec=cc("hvc1");l.bitdepth=10;
    l.stride=width*2;l.scanlines=2176;l.uvOffset=l.stride*l.scanlines;l.bytes=l.uvOffset*3/2;
    native.raw.resize(l.bytes,0x50);
  };
  wideHeld=true;pianovideo::decodeHevcL61=1;testClockMs=10000;
  Harness h(false);
  assert(!h.createDecoder(cc("hvc1")) && !h.startAvc(width,height,main10.hvcc.data(),unsigned(main10.hvcc.size()),true));
  assert(replyStatus(h)==0);
  h.messages.clear();
  auto *s=h.session();
  auto *surface=new TestSurface(width,height);
  surface->pooled=surface->tenBit=true;
  h.serve(surface);
  {std::lock_guard<std::mutex> lock(lookup.mutex);lookup.proceed=true;}
  std::vector<std::string> log;ioLogCapture=&log;
  for(unsigned i=0;i<skipped;++i)
    assert(h.submitLargeFrame(s->uuid,h.token(i+1),i+1,inter,1,i,240,1)==kBadData);
  ioLogCapture=nullptr;
  const auto refusals=std::count_if(log.begin(),log.end(),[](const std::string &line){
    return line.find("decision first-picture-not-IRAP status -12909")!=std::string::npos;});
  IOLockLock(s->lock);
  const bool untouched=!s->frames.accepted&&!s->frames.pending&&!s->firstError&&s->started&&!s->stopping;
  IOLockUnlock(s->lock);
  assert(refusals==skipped && untouched && !native.submits);
  for(unsigned i=0;i<decoded;++i){
    const unsigned n=skipped+i;
    assert(!h.submitLargeFrame(s->uuid,h.token(n+1),n+1,i?inter:idr,1,n,240,1));
    while(h.images<=i)h.pump();
  }
  assert(h.session()==s && native.opens==1 && native.submits==decoded && !h.errors);
  assert(s->firstNal==19 && s->firstBytes>idr.size());   // the IDR with its parameter sets, not a refused or a later picture
  h.requestType(cc("dinv"),900);
  while(!h.dinvReplies)h.pump();
  h.workerThread.join();
  assert(!h.dinvStatus && native.closes==1);
  pianovideo::decodeHevcL61=0;testClockMs=0;wideHeld=false;native.reset();
  std::printf("HEVC first-picture recovery PASS: %u inter pictures refused before the IDR, nothing admitted, the IDR and %u more decode\n",
    skipped,decoded-1);
}

// 3840x2160 at 240 pictures/s is exactly the core's rate. A stream coded with 2176 rows and no fixed clock is above it only by
// the rows that are not shown: the measured cut-off lets it run, and the clock vote counts them.
static void codedRowsSession() {
  Harness h(false);
  native.reset(); native.direct=true; native.submitLimit=1000; h.allowEmpty=true;
  wideHeld=true; lastMediaMbps=0;
  const avcfixture::Stream avc(3840,2160,61,4,4,100,2176,480,1,false);
  const auto au=avcfixture::lengthPrefixed({avc.idr()});
  const auto trips=avcStats.measuredTrips;
  assert(!h.createDecoder(cc("avc1")) && !h.startAvc(3840,2160,avc.avcc.data(),unsigned(avc.avcc.size())));
  assert(replyStatus(h)==0);
  h.messages.clear();
  auto *s=h.session();
  assert(s->config.s.height==2160 && s->config.s.codedHeight==2176 && s->admittedFormat.rate.workload==240*136*30);
  constexpr unsigned frames=240;
  for(unsigned i=1;i<=frames;++i) {
    // A fine time scale: the cut-off's tolerance is one tick.
    assert(!h.submitLargeFrame(s->uuid,h.token(i),i,au,11,i*1000,240000,1000));
    while(h.empties<i)h.pump();
  }
  assert(avcStats.measuredTrips==trips && s->cadenceMilliFps>=239990 && s->cadenceMilliFps<=240010);
  assert(lastMediaMbps>240*136*239 && lastMediaMbps<=240*136*240);
  h.requestType(cc("dinv"),1000);
  while(!h.dinvReplies)h.pump();
  h.workerThread.join();
  assert(!h.dinvStatus && !h.errors && !h.pending && native.submits==frames && native.closes==1);
  wideHeld=false; native.reset();
  std::printf("AVC coded rows PASS: 3840x2160 coded 2176 at 240 fps, %u pictures, no cut-off, clock vote %u\n",frames,unsigned(lastMediaMbps));
}

static void hevcAtBudget(bool pipeline) {
  constexpr unsigned width=3840, height=2160;
  const unsigned frames=pipeline?240:6;
  const hevcfixture::Vui declared240{.scale=240,.ticks=1};
  const hevcfixture::Fixture main10(10,true,width,height,183,0,2,&declared240);
  const auto au=avcfixture::lengthPrefixed({main10.slice()});
  const auto before=hevcStats;
  native.reset();native.copyNoShow=true;native.submitLimit=frames;
  wideHeld=true;pianovideo::decodeHevcL61=1;testClockMs=10000;
  piano_video_vt_pipeline=pipeline;
  Harness h(false,{vtclient::Kind::WebKitGpu,true});h.allowEmpty=true;
  const auto declined=h.client->stats().declined;
  const auto start=[&]{
    assert(!h.createDecoder(cc("hvc1")) && !h.startAvc(width,height,main10.hvcc.data(),unsigned(main10.hvcc.size()),true));
    assert(replyStatus(h)==0 && h.session()->config.hevcHighLevel);
    h.messages.clear();
  };
  start();
  auto *s=h.session();
  // The running format still uses the policy captured at dsta.
  pianovideo::decodeHevcL61=0;
  assert(!h.startAvc(width,height,main10.hvcc.data(),unsigned(main10.hvcc.size()),true,cc("dcan")));
  int32_t can=0;
  assert(paramS32(h.messages.back().data(),uint32_t(h.messages.back().size()),cc(",can"),can) && can==1);
  h.messages.clear();
  const unsigned flags=pipeline?1:0;
  for (unsigned i=1;i<=frames;++i) {
    testClockMs=10000+(i-1)*1000/240;
    assert(!h.submitLargeFrame(s->uuid,h.token(i),i,au,flags,i,240,1));
    while(h.empties<i || h.admissions<i)h.pump();
  }
  assert(native.opens==1 && native.submits==frames && native.releases==frames && !native.closes);
  assert(!h.errors && !h.originalErrors && !h.pending && h.client->stats().declined==declined);
  assert(hevcStats.measuredTrips==before.measuredTrips && hevcStats.rate==before.rate);

  h.requestType(cc("dinv"),1000);
  while(!h.dinvReplies)h.pump();
  h.workerThread.join();
  assert(!h.dinvStatus && !h.originalErrors && !h.pending && native.submits==frames && native.closes==1);
  for(const auto &item:h.completions)assert(item.second==1);

  // A new HEVC session on the same connection can take the released lease.
  h.requestType(cc("-dec"),1001);
  ++h.epoch;
  pianovideo::decodeHevcL61=1;
  start();
  h.removeUuid(h.session()->uuid);h.workerThread.join();
  assert(native.opens==2 && native.closes==2 && h.client->stats().declined==declined);
  piano_video_vt_pipeline=1;pianovideo::decodeHevcL61=0;testClockMs=0;wideHeld=false;native.reset();
  std::printf("HEVC L6.1 ceiling PASS: %u frames offered at 240/s, %s, same-connection reopen\n",
              frames,pipeline?"pipeline":"synchronous");
}

static void grantAndIdentityCases() {
  using namespace vtclient;
  assert(!strcmp(GrantName,"com.apple.WebKit") && sizeof GrantName==17);
  assert(!strcmp(ChromeGrantName,"Google Chrome He") && sizeof ChromeGrantName==17);
  assert(!strcmp(GrantList,"com.apple.WebKit,Google Chrome He"));
  assert(!strcmp(GpuEntitlement,"com.apple.rootless.storage.WebKitGPUSandbox"));
  struct Row { const char *name, *signingId, *team; bool entitled, platform; Kind kind; };
  const char *chrome="com.google.Chrome.helper", *team="EQHXZ8M8AV";
  const Row rows[]={
    {"com.apple.WebKit.GPU","com.apple.WebKit.GPU",nullptr,true,true,Kind::WebKitGpu},
    {"com.apple.WebKit.GPU","com.apple.WebKit.GPU",nullptr,false,true,Kind::Other},
    {"com.apple.WebKit.GPU","com.apple.WebKit.GPU",nullptr,true,false,Kind::Other},
    {"com.apple.WebKit.WebContent","com.apple.WebKit.WebContent",nullptr,false,true,Kind::Other},
    {"com.apple.WebKit.Networking","com.apple.WebKit.Networking",nullptr,false,true,Kind::Other},
    {"com.apple.WebKit","unrelated",nullptr,true,true,Kind::Other},
    {"Google Chrome Helper (GPU)",chrome,team,false,false,Kind::ChromeGpu},
    {"Google Chrome Helper (Aperitif GPU)",chrome,team,false,false,Kind::ChromeGpu},
    {"Google Chrome Helper (Renderer)","com.google.Chrome.helper.renderer",team,false,false,Kind::Other},
    {"Google Chrome Helper",chrome,team,false,false,Kind::Other},
    {"Google Chrome He",chrome,team,false,false,Kind::Other},
    {"Google Chrome Helper (GPU)",chrome,"other",false,false,Kind::Other},
    {"Google Chrome Helper (GPU)","unrelated",team,false,false,Kind::Other},
    {"VTDecoderXPCService","com.apple.coremedia.videodecoder",nullptr,false,true,Kind::VtXpc},
    {"VTDecoderXPCService","com.apple.coremedia.videodecoder",nullptr,false,false,Kind::Other},
    {nullptr,nullptr,nullptr,false,false,Kind::Other},
  };
  for (const auto &row:rows) {
    const auto id=identify(grantName(row.name),row.entitled,row.platform,row.signingId,row.team,row.name);
    assert(id.kind==row.kind && id.qualifiesForGrant()==(&row==rows));
    if (id.webKitFamily && !id.qualifiesForGrant()) assert(!id.offersHevc(true));
  }
  std::puts("VT grant and attribution: WebKit and Chrome kernel names listed; 16 identities retain WebKit credential gating and Chrome attribution");
}

static void browserMatrix() {
  using vtclient::Kind;
  unsigned count=0;
  for (const auto kind : {Kind::WebKitGpu,Kind::ChromeGpu,Kind::VtXpc,Kind::Other}) {
    const bool webKit=kind==Kind::WebKitGpu;
    const vtclient::Identity identity{kind,webKit};
    for (bool wide : {false,true}) {
      wideHeld=wide;
      Harness probe(false,identity);
      uint8_t b[128],uuid[16]={};
      Writer w(b,sizeof b);w.header(cc("decs"),FlagRequest,uuid,1);
      assert(!probe.ingress(w,b));
      const auto &reply=probe.messages.back();
      Param list;
      assert(param(reply.data(),uint32_t(reply.size()),cc(",dec"),list));
      InventoryView inventory(list.value,list.size);
      uint64_t entries;
      const auto *items=inventory.body(inventory.top,10,entries);
      assert(entries==5); // AVC, HEVC, VP9 and AV1 are offered to every client, then the software HEVC entry.
      const auto checkCapabilities=[](const InventoryView &v,uint64_t caps,bool hevc,int level){
        uint64_t profiles;
        const auto *ids=v.body(v.key(caps,"VTSupportedProfiles"),10,profiles);
        assert(profiles==3u);
        const auto per=v.key(caps,"VTPerProfileSupport");
        for (unsigned i=0;i<profiles;i++) {
          const int profile=hevc ? int(i+1) : i==0 ? 66 : i==1 ? 77 : 100;
          assert(v.integer(ids[i])==profile);
          const auto support=v.key(per,std::to_string(profile).c_str());
          assert(v.marker(v.key(support,"VTIsHardwareAccelerated"))==9);
          assert(v.integer(v.key(support,"VTMaxDecodeLevel"))==level && v.integer(v.key(support,"VTMaxPlaybackLevel"))==level);
        }
      };
      for(bool hevc : {false,true}) {
        // WebKit takes the advertised level as the limit of software playback too, so it always reads the core's.
        const int level=hevc ? (wide || webKit ? 153 : 120) : (wide ? 62 : 42);   // AVC advertises its admission ceiling, 6.2, with the 8K envelope
        probe.codecQuery(hevc ? cc("hvc1") : cc("avc1"));
        assert(replyStatus(probe)==0);
        const auto entry=items[hevc ? 1 : 0];
        const auto *codecs=inventory.body(inventory.key(entry,"VTCodecType"),10,entries);
        assert(entries==(hevc?2u:1u) && inventory.string(codecs[0],hevc ? "hvc1" : "avc1"));
        if(hevc)assert(inventory.string(codecs[1],"hev1"));
        checkCapabilities(inventory,inventory.key(entry,"VTDecoderCapabilities"),hevc,level);
        const auto &answer=probe.messages.back();
        Param p;assert(param(answer.data(),uint32_t(answer.size()),cc(",dca"),p));
        const InventoryView caps(p.value,p.size);checkCapabilities(caps,caps.top,hevc,level);
      }
      const auto start=[&](bool hevc,unsigned width,unsigned height,const std::vector<uint8_t> &config,bool pass) {
        native.reset();Harness h(false,identity);
        const auto before=h.client->stats();
        assert(!h.createDecoder(hevc ? cc("hvc1") : cc("avc1")));
        assert(h.session() && !h.startAvc(width,height,config.data(),unsigned(config.size()),hevc));
        assert(replyStatus(h)==(pass ? 0 : webKit && hevc ? -12913 : -12910));
        const auto after=h.client->stats();
        assert(after.admitted==before.admitted+pass && after.declined==before.declined+!pass && after.frames==before.frames);
        assert(native.opens==pass && native.prepares==pass && !native.submits);
        if(pass){h.removeUuid(h.session()->uuid);h.workerThread.join();assert(native.closes==1);}
        ++count;
      };
      start(false,1920,1080,avcfixture::Stream(1920,1080,42).avcc,true);
      start(false,3840,2160,avcfixture::Stream(3840,2160,52,4,4).avcc,true);
      start(true,1920,1080,hevcfixture::Fixture(8).hvcc,true);
      for(unsigned depth : {8u,10u})
        start(true,3840,2160,hevcfixture::Fixture(depth,true,3840,2160,153).hvcc,true);
      start(true,3840,2160,hevcfixture::Fixture(10,true,3840,2160,183).hvcc,true);
      start(true,8192,4320,hevcfixture::Fixture(10,true,8192,4320,153).hvcc,true);
      start(true,8194,4320,hevcfixture::Fixture(10,true,8192,4320,153).hvcc,false);   // above the 8K hardware width
    }
  }
  wideHeld=false;native.reset();
  std::printf("Browser VT matrix: %u starts, 8 inventories, 16 capability replies passed\n",count);
}

// The two notes that report what VT was told for AVC carry the advertised level itself (the admission table's ceiling), for
// the dcap reply and for the inventory. The dcap note read "level52" while the reply said 6.0 and then 6.2.
static void avcAdvertisedLevelNotes() {
  std::vector<std::string> captured;ioLogCapture=&captured;pianovideo::decodeQuiet=0;
  Harness h(false);
  wideHeld=true;
  native.reset();
  h.codecQuery(cc("avc1"));
  assert(replyStatus(h)==0);
  uint8_t b[128],uuid[16]={};
  Writer w(b,sizeof b);w.header(cc("decs"),FlagRequest,uuid,1);
  assert(!h.ingress(w,b));
  ioLogCapture=nullptr;pianovideo::decodeQuiet=1;wideHeld=false;
  assert(!native.opens&&!native.prepares);
  const auto note=[&](const char *text){
    return std::any_of(captured.begin(),captured.end(),[&](const std::string &line){return line.find(text)!=std::string::npos;});
  };
  assert(note("PianoVideoVT AVC-4K: dcap codec 61766331 AVC-admission-level62 "));
  assert(note(" encoders0 rating400 (pid 1) avc-level 62\n"));
  assert(!note("AVC-admission-level52"));
}

static void browserEnvelopeChange() {
  const vtclient::Identity identity{vtclient::Kind::WebKitGpu,true};
  native.reset();wideHeld=true;
  Harness h(false,identity);
  const hevcfixture::Fixture main10(10,true,3840,2160,153), overLevel(8,true,3840,2160,153);
  assert(!h.createDecoder(cc("hvc1")));
  assert(!h.startAvc(3840,2160,main10.hvcc.data(),unsigned(main10.hvcc.size()),true));
  assert(!replyStatus(h) && native.opens==1);
  pianovideo::decodeWide=0;
  assert(!h.startAvc(3840,2160,main10.hvcc.data(),unsigned(main10.hvcc.size()),true,cc("dcan")));
  int32_t compatible=0;
  const auto &response=h.messages.back();
  assert(paramS32(response.data(),unsigned(response.size()),cc(",can"),compatible) && compatible==1);
  pianovideo::decodeWide=1;
  auto sendFormat=[&](bool protectedSample) {
    auto body=vtfixture::sampleFormatBody(overLevel.hvcc,protectedSample,false,cc("hvc1"),3840,2160);
    auto wire=vtfixture::frameRequest(avcfixture::lengthPrefixed({overLevel.slice()}),1,1,0,72,&body);
    memcpy(wire.data()+16,h.session()->uuid,16);
    return h.ingress(wire.data(),uint32_t(wire.size()));
  };
  const auto before=h.client->stats();
  assert(sendFormat(true)==-12909 && h.client->stats().declined==before.declined);
  assert(sendFormat(false)==-12903 && sendFormat(false)==-12903);
  h.workerThread.join();
  assert(native.closes==1 && !native.submits && h.client->stats().declined==before.declined+1);
  ++h.epoch;assert(!h.createDecoder(cc("hvc1")) && replyStatus(h)==0);
  testClockMs=0;wideHeld=false;native.reset();
  std::puts("WebKit HEVC: stale reservation, changed level, protected sample, one decline and immediate reopen passed");
}

// Exercise real VP9 selector/worker/callback sequences. The HFI and the
// IOSurface owner are host peers; their completions run through the VT ledger.
enum class Vp9Trip { Measured, Duration, Workload };
static void wideVp9Session(Vp9Trip reason) {
  using vtclient::Kind;
  Harness h(false,{Kind::WebKitGpu,true});
  const auto before=h.client->stats();
  const auto counters=vp9Stats;
  wideHeld=true;
  piano_video_codecs_mask=1; piano_video_vp9_native=1;
  native.reset(); native.direct=true; native.plan=0; native.submitLimit=200;
  h.allowEmpty=true;
  {std::lock_guard<std::mutex> lock(lookup.mutex); lookup.proceed=true;}
  assert(!h.createDecoder(cc("vp09")) && !h.startVp9(3840,2160,0,8,51));
  assert(replyStatus(h)==0 && h.session()->guardWide);
  auto *s=h.session();
  h.serve(new TestSurface(3840,2160)); h.messages.clear();
  const std::vector<uint8_t> key={0x80,0x49,0x83,0x42}, shown={0x86,1,2,3}, existing={0x8a};
  const std::vector<uint8_t> super={0x84,1,2,3, 0x86,4,5,6, 0xc1,4,4,0xc1};
  int64_t pts=0;
  unsigned accepted=0;
  for (unsigned i=1;i<=130;++i) {
    const bool over=i>48;
    const auto &au=i==1 ? key : i==2 ? existing : over && reason==Vp9Trip::Workload ? super : shown;
    const unsigned step=over && reason==Vp9Trip::Measured ? 80 : over && reason==Vp9Trip::Workload ? 160 : 400;
    const unsigned duration=reason==Vp9Trip::Duration ? (over ? 200 : 400) : 0;
    const int rc=h.submitLargeFrame(s->uuid,h.token(i),i,au,9,pts,24000,duration);
    assert(!rc);
    ++accepted;
    // Leave one token outstanding across the change.
    while(h.pending>1) h.pump();
    if(i==1){native.noShow=true; while(h.pending)h.pump(); native.noShow=false;}
    pts+=step;
  }
  assert(accepted==130 && vp9Stats.wide==counters.wide+1 && vp9Stats.admitUnknown==counters.admitUnknown+1);
  assert(vp9Stats.measuredTrips==counters.measuredTrips);
  assert(vp9Stats.rate==counters.rate && vp9Stats.workload==counters.workload);
  h.requestType(cc("dfin"),500);
  while (!h.dfinReplies) h.pump();
  assert(!h.dfinStatus && !h.pending);
  assert((lastMediaMbps>pianovideo::codec::kCoreMbps)==(reason!=Vp9Trip::Duration));
  h.requestType(cc("dinv"),501);
  h.workerThread.join();h.drain();
  assert(!h.errors && h.empties==1 && h.images==accepted-1 && native.closes==1 && !native.loans);
  assert(vp9Stats.frames==counters.frames+h.images && h.client->stats().frames==before.frames+h.images);
  assert(h.client->stats().admitted==before.admitted+1 && h.client->stats().declined==before.declined);
  for(const auto &item:h.completions)assert(item.second==1);
  h.requestType(cc("-dec"),502);
  ++h.epoch;
  assert(!h.createDecoder(cc("vp09")) && replyStatus(h)==0);
  assert(!h.startVp9(3840,2160,0,8,51) && replyStatus(h)==0 && native.opens==2);
  h.removeUuid(h.session()->uuid);h.workerThread.join();
  wideHeld=false; piano_video_codecs_mask=0; piano_video_vp9_native=0; native.reset();
}
static void cadenceAndTiming(){
  using pianovideo::Cadence;
  using Clock=pianovideo::FrameClock;
  assert(shouldLogMeasuredRate(1));
  assert(!shouldLogMeasuredRate(30000000));
  assert(shouldLogMeasuredRate(30000001));
  nextMeasuredLogUs=0;
  uint32_t measured;
  for (const unsigned scale : {60000u,999u}) {
    Cadence c;
    for (unsigned i=0;i<500;++i){
      int64_t value=int64_t(i)*scale/60;
      int32_t words[6]={0,0,int32_t(scale),1,0,0};
      std::memcpy(words,&value,8);
      Clock stamp;
      assert(stamp.read(reinterpret_cast<uint8_t *>(words),Clock::Decode));
      assert(!c.observe(stamp,measured,0,1,60));
    }
  }
  for (const unsigned milliFps : {60000u,60001u}) {
    Cadence coarse;bool trip=false;
    for(int64_t i=0;i<15000 && !trip;++i){
      // A single initial fast window followed by a legal cadence must settle.
      const auto us=i<17?i*4000:64000+((i-16)*1000000/milliFps)*1000;
      trip=coarse.observe({Clock::Decode,us,0,1000},measured,0,1,60);
    }
    assert(trip==(milliFps>60000));
  }
  for (auto source : {Clock::Decode,Clock::Presentation,Clock::OutputPresentation,Clock::Arrival}) {
    Cadence c; bool tripped=false;
    for (unsigned i=0;i<160 && !tripped;++i) {
      const int64_t index=source==Clock::Presentation ? (i^1u) : i;
      tripped=c.observe({source,index*1000000/61,0},measured,1,1,60);
    }
    assert(tripped && measured>=60999 && measured<=61001);
  }
  Cadence c;
  for (int i=0;i<500;++i)
    assert(!c.observe({Clock::Decode,int64_t(i%25)*4000,i/25},measured,0,1,60));
  for(int i=0;i<100;++i)assert(!c.observe({Clock::Presentation,1,0},measured,2,1,60));
  assert(piano_video_vt_timing_init());
  char text[384];piano_video_vt_timing_report(text,sizeof text);
  assert(std::strstr(text,"copy-frames 0") && std::strstr(text,"demt-ack-wait-us 0/0/0"));
  for(unsigned i=0;i<300;++i)recordCopyTiming({i,2*i,3*i,4*i});
  piano_video_vt_timing_report(text,sizeof text);
  assert(!std::strcmp(text,"copy-frames 256 min/avg/max lookup-us 44/171/299 map-copy-unmap-us 88/343/598 close-us 132/514/897 demt-ack-wait-us 176/686/1196"));
}
#include "vt_pipeline_cases.h"
#include "vt_answer_cases.h"
#include "vt_webkit_cases.h"

// W-543: a caller that leaves kVTDecodeFrame_EnableAsynchronousDecompression clear reads its picture as soon as
// VTDecompressionSessionDecodeFrame returns; VideoToolbox has no wait of its own behind the decoder call, so the dfrm reply
// must follow the Demt ACK in a pipelined session too. Apple's video wallpaper reader (flags 0 and 2) saw no picture at all.
static void synchronousCallerCase(bool direct){
  const auto replies=[](Harness &h){
    std::lock_guard<std::mutex> l(h.queueMutex);unsigned n=0;
    for(const auto &m:h.messages){Header header;if(vtwire::header(m.data(),uint32_t(m.size()),header)&&header.type==cc("dfrm"))++n;}
    return n;
  };
  native.reset();native.direct=direct;native.plan=0;native.copyImages=!direct;native.submitLimit=1000;
  {std::lock_guard<std::mutex> l(lookup.mutex);lookup.entered=false;lookup.proceed=true;lookup.locked=false;
   lookup.held=lookup.released=lookup.locks=lookup.unlocks=0;}
  Harness h(false);
  std::memset(h.client->name,0,sizeof h.client->name);std::strcpy(h.client->name,"AnyPlayer");
  assert(!h.createDecoder(cc("avc1"))&&!h.startDecoder()&&replyStatus(h)==0);
  auto *s=h.session();assert(s->pipeline&&!s->syncCompletion&&s->direct==direct);h.messages.clear();
  auto *surfaces=new TestSurface;surfaces->pooled=true;h.serve(surfaces);
  h.distinctSurfaces=true;h.syncOriginals=true;h.allowEmpty=true;
  // Flags 0 and 2, one at a time, as a blocked caller submits them.
  for(unsigned i=1;i<=6;++i){
    const bool hidden=i%3==0;
    h.holdAck=!hidden;
    assert(!h.submitFrame(s->uuid,h.token(i),i,hidden?2:0));
    if(!hidden){
      while(!h.completions[h.token(i)])h.pump();
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
      assert(h.admissions==i-1&&!replies(h));   // the picture is out but not acknowledged: DecodeFrame must still block
      assert(!h.acknowledge(h.lastImageAck));
    }
    while(h.admissions<i)h.pump();
    assert(h.completions[h.token(i)]==1);   // the callback ran before DecodeFrame can return
  }
  assert(h.images==4&&h.empties==2&&!h.errors&&!h.originalErrors&&!h.pending);
  // Two asynchronous pictures are outstanding when another thread makes a synchronous call: both keep their reply at
  // admission, order is kept, and only the synchronous call waits for its picture.
  h.holdAck=true;
  assert(!h.submitFrame(s->uuid,h.token(7),7,1)&&!h.submitFrame(s->uuid,h.token(8),8,1)&&replies(h)==2);
  assert(!h.submitFrame(s->uuid,h.token(9),9,0)&&replies(h)==2);
  for(unsigned i=7;i<=9;++i){
    while(!h.completions[h.token(i)])h.pump();
    assert(h.emitOrder.back()==h.token(i)&&h.admissions==8&&!replies(h));
    assert(!h.acknowledge(h.lastImageAck));
  }
  while(h.admissions<9)h.pump();
  assert(h.images==7&&!h.errors&&!h.originalErrors&&!h.pending);
  // Invalidate with the synchronous picture delivered but not acknowledged: one original reply, no second emission.
  assert(!h.submitFrame(s->uuid,h.token(10),10,0));
  while(!h.completions[h.token(10)])h.pump();
  h.allowEmpty=false;h.invalidating=true;h.requestType(cc("dinv"),140);
  awaitPipeline([&]{return native.closes==1;});
  assert(!h.acknowledge(h.lastImageAck));
  while(!h.dinvReplies)h.pump();
  h.workerThread.join();h.drain();
  assert(!h.dinvStatus&&!h.pending&&h.admissions+h.originalErrors==10&&h.originalErrors<=1);
  for(const auto &[t,n]:h.completions){(void)t;assert(n==1);}
  assert(!native.loans&&!lookup.held&&!lookup.locked);
  std::printf("synchronous caller in a pipelined session PASS: %s, 8 calls answered behind their picture, async admission unchanged\n",direct?"direct":"copy");
}

static void narrowDirectDelivery(bool vp9) {
  constexpr unsigned width=1920, height=1080, rows=1088;
  const uint32_t codec=vp9?cc("vp09"):cc("avc1");
  const avcfixture::Stream avc(width,height,41,2,2,100,rows,60000,1000);
  native.reset();
  native.direct=pianovideo::chooseDirectMode(pianovideo::kDirectAuto).mode!=0;
  native.writeDirectPixels=true;
  native.submitLimit=3;
  native.fillRaw=[=](Frame &frame){
    auto &l=frame.layout;
    l.width=l.codedWidth=width;l.height=height;l.codedHeight=vp9?height:rows;l.scanlines=rows;
    l.codec=codec;l.stride=width;l.uvOffset=width*rows;l.bytes=l.uvOffset*3/2;
    native.raw.resize(l.bytes);
    for(unsigned i=0;i<l.bytes;++i)native.raw[i]=uint8_t(i^(i>>8)^(i>>17));
  };
  const uint32_t previousMask=piano_video_codecs_mask, previousVp9=piano_video_vp9_native;
  if(vp9){piano_video_codecs_mask=previousMask|1u;piano_video_vp9_native=1;}
  Harness h(false,{vp9?vtclient::Kind::WebKitGpu:vtclient::Kind::Other,vp9});
  h.distinctSurfaces=true;
  assert(!h.createDecoder(codec)&&replyStatus(h)==0);
  assert(!(vp9?h.startVp9(width,height,0,8,41):h.startAvc(width,height,avc.avcc.data(),unsigned(avc.avcc.size()))));
  auto *s=h.session();
  assert(replyStatus(h)==0&&s->direct);
  h.messages.clear();
  auto *pool=new TestSurface(width,height);pool->pooled=pool->uhdPool=true;
  h.serve(pool);
  {std::lock_guard<std::mutex> lock(lookup.mutex);lookup.proceed=true;}
  const auto before=gVt.images;
  const unsigned reason=unsigned(CopyReason::PlaneAlignment);
  const auto copies=copiedByReason[reason];
  const auto au=avcfixture::lengthPrefixed({avc.idr()});
  for(unsigned i=1;i<=3;++i){
    assert(!(vp9?h.submitFrameVp9(s->uuid,h.token(i),i):h.submitLargeFrame(s->uuid,h.token(i),i,au,1,i-1,30,1)));
    while(h.images<i)h.pump();
    if(i==1)assert(native.armsDirect==1&&copiedByReason[reason]==copies);
  }
  h.requestType(cc("dfin"),500);while(!h.dfinReplies)h.pump();
  assert(!h.dfinStatus);
  h.requestType(cc("dinv"),501);while(!h.dinvReplies)h.pump();h.workerThread.join();
  assert(!h.dinvStatus&&!h.pending&&!h.errors&&!native.loans&&native.releases==3);
  assert(native.armsDirect==2&&copiedByReason[reason]==copies+1);
  assert(gVt.images.direct==before.direct+2&&gVt.images.copied==before.copied+1);
  const auto &dma=pool->pixels.at(69),&copy=pool->pixels.at(70),&dmaAgain=pool->pixels.at(71);
  assert(std::memcmp(dma.data()+4096,copy.data()+512,width*height)==0);
  assert(std::memcmp(dma.data()+4096+width*rows,copy.data()+512+width*height,width*height/2)==0);
  assert(dma==dmaAgain);
  piano_video_codecs_mask=previousMask;piano_video_vp9_native=previousVp9;
  native.reset();
  std::printf("VT 1920x1080 %s PASS: two leased direct pictures, one alignment fallback, identical active planes\n",
              vp9?"Safari VP9":"AVC");
}

// A picture that ends inside a 4 KiB page. CoreVideo's own allocation (measured on a Mac: 27.2.1, plane 0 at 4096) ends inside
// the RAW buffer's last page, so every picture was copied. The Dpba must ask for the whole pages behind plane 0. A pool that
// does not grant them (granted false) is still refused and copied: never a short mapping under the VPU.
static void partialPageDelivery(unsigned width,unsigned height,unsigned level,unsigned coreVideoBytes,bool granted){
  const unsigned stride=(width+127)&~127u,rows=(height+31)&~31u,picture=stride*rows*3/2,raw=(picture+4095)&~4095u;
  assert(picture!=raw&&coreVideoBytes>=4096+picture&&coreVideoBytes<4096+raw);
  const avcfixture::Stream avc(width,height,level,2,2,100,0,60000,1000);
  native.reset();
  native.direct=pianovideo::chooseDirectMode(pianovideo::kDirectAuto).mode!=0;
  native.writeDirectPixels=true;native.submitLimit=3;native.planScanlines=rows;
  native.fillRaw=[=,&avc](Frame &frame){
    auto &l=frame.layout;
    l.width=width;l.height=height;l.codedWidth=avc.codedWidth;l.codedHeight=avc.codedHeight;l.scanlines=rows;
    l.codec=cc("avc1");l.stride=stride;l.uvOffset=stride*rows;l.bytes=raw;
    native.raw.resize(raw);
    for(unsigned i=0;i<raw;++i)native.raw[i]=uint8_t(i^(i>>8)^(i>>17));
  };
  Harness h(false,{vtclient::Kind::Other,false});
  h.distinctSurfaces=true;
  assert(!h.createDecoder(cc("avc1"))&&replyStatus(h)==0);
  assert(!h.startAvc(width,height,avc.avcc.data(),unsigned(avc.avcc.size())));
  auto *s=h.session();
  assert(replyStatus(h)==0&&s->direct);
  Param attr;assert(param(h.messages.at(1).data(),unsigned(h.messages.at(1).size()),cc(",pba"),attr));
  const InventoryView view(attr.value,attr.size);
  const auto properties=view.key(view.top,"IOSurfaceProperties");
  const unsigned asked=view.has(properties,"IOSurfaceAllocSize")?unsigned(view.integer(view.key(properties,"IOSurfaceAllocSize"))):0;
  h.messages.clear();
  auto *pool=new TestSurface(width,height);pool->pooled=true;
  pool->vpuBytes=granted&&asked>coreVideoBytes?asked:coreVideoBytes;   // CoreVideo takes the larger one
  h.serve(pool);
  {std::lock_guard<std::mutex> lock(lookup.mutex);lookup.proceed=true;}
  const auto before=gVt.images;
  const unsigned reason=unsigned(CopyReason::PartialPage);
  const auto copies=copiedByReason[reason];
  const auto au=avcfixture::lengthPrefixed({avc.idr()});
  for(unsigned i=1;i<=3;++i){
    assert(!h.submitLargeFrame(s->uuid,h.token(i),i,au,1,i-1,30,1));
    while(h.images<i)h.pump();
  }
  h.requestType(cc("dfin"),500);while(!h.dfinReplies)h.pump();
  assert(!h.dfinStatus);
  h.requestType(cc("dinv"),501);while(!h.dinvReplies)h.pump();h.workerThread.join();
  assert(!h.dinvStatus&&!h.pending&&!h.errors&&!native.loans&&native.releases==3);
  const unsigned inPlace=unsigned(gVt.images.direct-before.direct),copied=unsigned(gVt.images.copied-before.copied);
  std::printf("VT %ux%u partial last page, surface %u (CoreVideo %u, asked %u): in place %u copied %u partial-last-frame %u\n",
              width,height,pool->vpuBytes,coreVideoBytes,asked,inPlace,copied,unsigned(copiedByReason[reason]-copies));
  assert(asked==4096+raw);
  assert(inPlace==(granted?3u:0u)&&copied==(granted?0u:3u)&&copiedByReason[reason]==copies+copied&&native.armsDirect==inPlace);
  for(unsigned id=69;id<72;++id){   // the active picture arrives either way
    const auto &pixels=pool->pixels.at(id);
    for(unsigned y=0;y<height;++y)assert(!std::memcmp(pixels.data()+4096+y*stride,native.raw.data()+y*stride,width));
    for(unsigned y=0;y<height/2;++y)
      assert(!std::memcmp(pixels.data()+4096+(rows+y)*stride,native.raw.data()+(rows+y)*stride,width));
  }
  native.reset();
}
static void partialPageCases(){
  for(bool granted:{true,false}){
    partialPageDelivery(854,480,31,651008,granted);
    partialPageDelivery(640,480,31,466688,granted);
    partialPageDelivery(1600,900,41,2322128,granted);
  }
}

// Drive admission, Dpba, lock/arm, fallback and ACK through the actual worker.
// The first two surfaces differ in layout. The pipeline prepares the copy
// while the first direct image still owns the outstanding Demt.
static void aerialDelivery(){
  constexpr unsigned w=3840,hgt=2160,frames=20;
  wideHeld=true;pianovideo::decodeHevcL61=1;
  for(unsigned mode:{0u,1u,2u}){
    const bool ten=mode!=2,serial=mode==0;
    const unsigned fps=mode==1?240:60,tag=mode==1?cc("hev1"):cc("hvc1");
    const hevcfixture::Vui rate{.scale=fps,.ticks=1};
    const hevcfixture::Fixture f(ten?10:8,true,w,2176,183,16,2,&rate);
    const auto au=avcfixture::lengthPrefixed({f.slice()});
    const auto before=gVt.hevcUhd,all=gVt.images;
    native.reset();native.direct=true;native.submitLimit=frames;
    native.fillRaw=[ten](Frame &frame){
      auto &l=frame.layout;
      l.width=l.codedWidth=w;l.height=hgt;l.codedHeight=l.scanlines=2176;
      l.codec=cc("hvc1");l.format=ten?cc("x420"):cc("420v");l.bitdepth=ten?10:8;
      l.stride=w*(ten?2:1);l.uvOffset=l.stride*l.scanlines;l.bytes=l.uvOffset*3/2;
      native.raw.assign(l.bytes,0x57);
    };
    Harness h(false,{mode==1?vtclient::Kind::VtXpc:vtclient::Kind::Other,false});
    std::strcpy(h.client->name,serial?"WallpaperAerials":mode==1?"VTDecoderXPCServ":"WallpaperVideoEx");
    h.syncOriginals=serial;h.distinctSurfaces=true;h.holdAck=true;
    h.codecQuery(tag);assert(replyStatus(h)==0);h.messages.clear();
    assert(!h.createDecoder(tag)&&replyStatus(h)==0);
    assert(!h.startAvc(w,hgt,f.hvcc.data(),unsigned(f.hvcc.size()),true,cc("dsta"),nullptr,tag));
    auto *s=h.session();
    assert(replyStatus(h)==0&&s->direct&&s->pipeline==!serial&&s->syncCompletion==serial);
    assert(s->selectedCodec==cc("hvc1")&&s->config.depth==(ten?10u:8u)&&s->admittedFormat.rate.num==fps);
    Param attr;assert(param(h.messages.at(1).data(),unsigned(h.messages.at(1).size()),cc(",pba"),attr));
    InventoryView view(attr.value,attr.size);
    assert(view.integer(view.key(view.top,"PlaneAlignment"))==4096);
    assert(view.integer(view.key(view.top,"BytesPerRowAlignment"))==(ten?256:128));
    assert(view.integer(view.key(view.top,"ExtendedPixelsBottom"))==16);
    uint64_t count;const auto *formats=view.body(view.key(view.top,"PixelFormatType"),10,count);
    assert(count==1&&view.integer(formats[0])==(ten?cc("x420"):cc("420v")));
    h.messages.clear();
    auto *pool=new TestSurface(w,hgt);pool->pooled=pool->uhdPool=true;pool->tenBit=ten;
    h.serve(pool);
    {std::lock_guard<std::mutex> lock(lookup.mutex);lookup.proceed=true;}
    auto submit=[&](unsigned i){assert(!h.submitLargeFrame(s->uuid,h.token(i),i,au,1,i-1,fps,1));};
    submit(1);while(!h.images)h.pump();
    if(!serial){
      submit(2);while(h.dbufs<2)h.pump();
      awaitPipeline([&]{IOLockLock(s->lock);const bool ready=s->prepared.ready;IOLockUnlock(s->lock);return ready;});
    }
    assert(gVt.images.direct==all.direct&&gVt.images.copied==all.copied);
    h.holdAck=false;assert(!h.acknowledge(h.lastImageAck));
    if(serial)submit(2);
    while(h.images<2)h.pump();
    assert(native.armsDirect==1&&pool->pixels.at(70).at(512)==0x57&&pool->pixels.at(70).back()==0x57);
    h.distinctSurfaces=false;
    for(unsigned i=3;i<=frames;++i){submit(i);while(h.images<i)h.pump();}
    h.requestType(cc("dfin"),500);while(!h.dfinReplies)h.pump();
    assert(!h.dfinStatus&&s->cadenceMilliFps>=fps*1000-5&&s->cadenceMilliFps<=fps*1000+5);
    h.requestType(cc("dinv"),501);while(!h.dinvReplies)h.pump();h.workerThread.join();
    assert(!h.dinvStatus&&!h.pending&&!h.errors&&native.closes==1&&!native.loans);
    assert(native.armsDirect==frames-1&&native.releases==frames);
    assert(gVt.images.direct==all.direct+frames-1&&gVt.images.copied==all.copied+1);
    assert(gVt.hevcUhd.direct==before.direct+frames-1&&gVt.hevcUhd.copied==before.copied+1);
    char text[4096],expected[160];piano_video_vt_report(text,sizeof text);
    std::snprintf(expected,sizeof expected,"hevc-3840x2160 hw_decode_frames %llu zero_copy_frames %llu cpu_copy_frames %llu",
                  before.direct+before.copied+frames,before.direct+frames-1,before.copied+1);
    assert(std::strstr(text,expected));
    std::printf("VT UHD delivery PASS %s %u fps %u-bit, %u direct + 1 copy\n",h.client->name,fps,ten?10:8,frames-1);
  }
  wideHeld=false;pianovideo::decodeHevcL61=0;native.reset();
}

// Exercise the runtime rollback through dsta. The same switch written after
// dsta cannot change the ownership of an original reply already in flight.
static void serialSwitchCase(){
  const uint32_t saved=piano_video_vt_pipeline;assert(saved==1);
  piano_video_vt_pipeline=0;
  native.reset();native.copyNoShow=true;native.submitLimit=4;
  Harness h(false);assert(!h.createDecoder()&&!h.startDecoder());
  assert(replyStatus(h)==0);h.messages.clear();
  piano_video_vt_pipeline=1;
  assert(!h.submitFrame(h.session()->uuid,h.token(1),1,2));
  Header ack{};
  awaitPipeline([&]{
    std::lock_guard<std::mutex> lock(h.queueMutex);
    if(h.messages.empty())return false;
    auto &b=h.messages.front();
    assert(header(b.data(),unsigned(b.size()),ack)&&ack.type==cc("Demt"));
    Param info;assert(param(b.data(),unsigned(b.size()),cc(",inf"),info)&&be32(info.value)==2);
    assert(h.completions.at(h.token(1))++==0&&h.pending==1);--h.pending;
    h.messages.pop_front();return true;
  });
  h.requestType(cc("dfin"),500);
  assert(h.admissions==0&&!h.dfinReplies&&!h.acknowledge(ack));
  while(!h.dfinReplies)h.pump();
  assert(!h.dfinStatus&&h.admissions==1&&native.releases==1&&!native.loans);
  h.removeUuid(h.session()->uuid);h.workerThread.join();
  std::puts("serial switch PASS: sync dfrm waited for Demt ACK across runtime switch");
}
// Four inputs are published up front. The scripted firmware makes one ordered
// FBD visible at a time; each guest ACK settles before the next FBD arrives.
static void quietWorkerCase()
{
  if(!timingLock) assert(piano_video_vt_timing_init());
  for (uint32_t quiet : {1u,0u}) {
    pianovideo::decodeQuiet = quiet;
    native.reset(); native.copyImages = true; native.submitLimit = 5; native.copyFbdBudget = 0;
    { std::lock_guard<std::mutex> l(lookup.mutex); lookup.proceed = true; }
    Harness h(false);
    std::vector<std::string> workerTrace,trace;
    ioLogCapture=&trace;
    workerLogCapture=&workerTrace;
    assert(!h.createDecoder() && !h.startDecoder() && !replyStatus(h));
    workerLogCapture=nullptr;
    char report[2560];
    piano_video_latency_report(report,sizeof report);
    assert(std::strstr(report,"session 56360021") && std::strstr(report,"FBD-copied 0 0 0 0 0 0 0 0 0 0 0 0"));
    h.messages.clear();
    auto *s = h.session();
    auto *surfaces = new TestSurface; surfaces->pooled = true;
    h.serve(surfaces);

    const auto inputs=droidvm_vthost_frames_in, outputs=droidvm_vthost_frames_out, errors=droidvm_vthost_errors;
    const auto accepts=gVt.repliesAtAccept, prevented=gVt.orderPrevented;
    const auto hashes=admissionHashCalls;

    for (unsigned i=1;i<=4;++i) assert(!h.submitFrame(s->uuid,h.token(i),i,1));
    awaitPipeline([&]{return native.submits==4;});
    h.drain();
    assert(h.admissions==4 && !h.images && gVt.inFlightMax==4 && gVt.repliesAtAccept-accepts==4);
    assert(admissionHashCalls-hashes==(quiet?0u:4u));
    for (unsigned i=1;i<=4;++i) {
      ++native.copyFbdBudget;
      while (h.images<i) h.pump();
      assert(h.emitOrder.back()==h.token(i));
      awaitPipeline([&]{
        IOLockLock(s->lock);
        const bool retired=s->frames.pending==4-i;
        IOLockUnlock(s->lock);
        return retired;
      });
    }
    // All four ACKs see the same next accept. The final ACK has no successor.
    assert(!h.submitFrame(s->uuid,h.token(5),5,1));++native.copyFbdBudget;
    while(h.images<5) h.pump();
    h.requestType(cc("dfin"),500); while(!h.dfinReplies)h.pump();
    h.requestType(cc("dinv"),501); while(!h.dinvReplies)h.pump();
    h.workerThread.join();

    assert(latencyCount(s->latency,timing::AckAccept)==4 && latencyCount(s->latency,timing::ReadyAck)==5);
    assert(latencyCount(s->latency,timing::FbdCopy)==5 && latencyCount(s->latency,timing::FbdDirect)==0);
    for(auto fragment:{"copy timing token","Demt ACK token","surface lookup token"}){
      const bool seen=std::any_of(workerTrace.begin(),workerTrace.end(),[&](const auto &line){return line.find(fragment)!=std::string::npos;});
      assert(seen==!quiet);
    }
    piano_video_latency_report(report,sizeof report);
    h.requestType(cc("-dec"),502);
    ioLogCapture=nullptr;
    if(quiet){
      std::printf("VT session main %zu worker %zu lines\n",trace.size(),workerTrace.size());
      assert(trace.size()==1 && trace[0].find("dsta native session")!=std::string::npos);
      assert(workerTrace.size()==1 && workerTrace[0].find("closed session")!=std::string::npos &&
             workerTrace[0].find("copied 5")!=std::string::npos && workerTrace[0].find("result 0")!=std::string::npos);
    }
    char closed[2560];piano_video_latency_report(closed,sizeof closed);
    assert(!std::strcmp(report,closed));
    assert(!h.pending && !h.errors && !h.dfinStatus && !h.dinvStatus && native.closes==1 && !native.loans);
    assert(droidvm_vthost_frames_in-inputs==5 && droidvm_vthost_frames_out-outputs==5 && droidvm_vthost_errors==errors);
    assert(gVt.orderPrevented==prevented && native.releases==5 && !lookup.held);
    for (auto fragment : {"V6: accepted session","V7e: admission reply","V5a: guest reply"}) {
      const bool seen=std::any_of(trace.begin(),trace.end(),[&](const auto &line){return line.find(fragment)!=std::string::npos;});
      assert(seen==!quiet);
    }
  }
  pianovideo::decodeQuiet=1;
  std::puts("quiet worker PASS: 5 ordered images per mode, ingress/worker logging, latency accounting, last-close read and next-open reset");
}

static void arenaPressureCase()
{
  for (bool aerials : {true, false}) {
    Harness h(false);
    native.reset();
    if (aerials) std::strcpy(h.client->name, kAerialsName);
    const hevcfixture::Fixture main10(10, true, 3840, 2160, 150);
    assert(!h.createDecoder(cc("hvc1")) && replyStatus(h)==0);
    native.prepareStatus = pianovideo::kErrNoMemory;
    wideHeld = true;
    std::vector<std::string> log;
    ioLogCapture = &log;
    assert(!h.startAvc(3840, 2160, main10.hvcc.data(), unsigned(main10.hvcc.size()), true));
    assert(replyStatus(h) == (aerials ? 0 : kDecoderUnavailable));
    auto *s = h.session();
    assert(s && s->leasePending == aerials && !s->workerRunning && !s->native && !nativeHolder());
    assert(native.opens==1 && native.prepares==1 && native.closes==1 && !native.submits);
    const bool parked = std::any_of(log.begin(), log.end(), [](const auto &line) {
      return line.find("admitted lease-pending after arena refusal; status 0, software-decode 0") != std::string::npos;
    });
    assert(parked == aerials);
    ioLogCapture = nullptr;
    wideHeld = false;
  }
  std::puts("VT arena refusal PASS: aerial keeps native decoder pending, player receives kDecoderUnavailable for software fallback");
}

static void unpoweredFallbackCase()
{
  const hevcfixture::Fixture main10(10, true, 3840, 2160, 150);
  // 1. Unpowered / power-transition prepare failures return kDecoderUnavailable (-12913) to ALL clients
  //    (including WallpaperAerialsExtension) so VideoToolbox falls back to software instead of #000000 black frames,
  //    and once hardware power returns the next session decodes natively.
  for (const char *name : {kAerialsName, "QuickTime", "com.apple.WebKit"}) {
    for (int err : {pianovideo::kErrRpmh, pianovideo::kErrGdsc, pianovideo::kErrHfi}) {
      const vtclient::Identity id = !std::strcmp(name, "com.apple.WebKit")
          ? vtclient::Identity{vtclient::Kind::WebKitGpu, true} : vtclient::Identity{};
      Harness h(false, id);
      native.reset();
      std::strcpy(h.client->name, name);
      assert(!h.createDecoder(cc("hvc1")) && replyStatus(h) == 0);
      native.prepareStatus = err;
      wideHeld = true;
      assert(!h.startAvc(3840, 2160, main10.hvcc.data(), unsigned(main10.hvcc.size()), true));
      assert(replyStatus(h) == kDecoderUnavailable);
      assert(!h.session()->started && !h.session()->leasePending && !h.session()->native && !nativeHolder());
      assert(native.opens == 1 && native.prepares == 1 && native.closes == 1);
      h.requestType(cc("-dec"), 90);
      assert(!h.client->live[0]);
      // Hardware power returns: the next session starts natively without any wedged lease.
      native.prepareStatus = 0;
      ++h.epoch;
      assert(!h.createDecoder(cc("hvc1")) && replyStatus(h) == 0);
      assert(!h.startAvc(3840, 2160, main10.hvcc.data(), unsigned(main10.hvcc.size()), true));
      assert(replyStatus(h) == 0 && h.session()->started && nativeHolder() == h.session());
      h.removeUuid(h.session()->uuid);
      h.workerThread.join();
      wideHeld = false;
    }
  }
  std::puts("VT unpowered prepare fallback PASS: all clients receive kDecoderUnavailable and recover hardware decode");
}

// The share policy follows the arena, not the native lease (REA ledger1-aerial-hw-r2 section 8). Real aerial geometry: 3840x2160
// HEVC Main10 level 183, direct output (Dbuf), the wallpaper's synchronous completion.
static void aerialShareCases(){
  struct Limit{explicit Limit(unsigned v){nativeSessionLimit=v;}~Limit(){nativeSessionLimit=1;}};
  const auto nameClient=[](Harness &h,const char *name){
    std::memset(h.client->name,0,sizeof h.client->name);std::strcpy(h.client->name,name);
  };
  const auto logged=[](const std::vector<std::string> &log,const std::string &needle){
    return std::count_if(log.begin(),log.end(),[&](const std::string &line){return line.find(needle)!=std::string::npos;});
  };
  const auto queued=[](Harness &h,uint32_t type,bool reply){
    std::lock_guard<std::mutex> l(h.queueMutex);unsigned n=0;
    for(const auto &m:h.messages){Header header;if(vtwire::header(m.data(),uint32_t(m.size()),header)&&header.type==type&&
      bool(header.flags&FlagReply)==reply)++n;}
    return n;
  };
  const auto until=[](auto ready,auto step,std::source_location where=std::source_location::current()){
    const auto end=std::chrono::steady_clock::now()+std::chrono::seconds(3);
    while(!ready()){
      if(std::chrono::steady_clock::now()>=end){
        std::fprintf(stderr,"aerial share timed out at line %u\n",where.line());
        std::abort();
      }
      step();std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  };
  const auto sendTo=[](Harness &h,const uint8_t *uuid,uint32_t type,uint64_t id){
    uint8_t b[128];Writer w(b,sizeof b);w.header(type,FlagRequest,uuid,id);return h.ingress(w,b);
  };
  const auto plusDec=[](Harness &h,uint64_t epoch,uint64_t request){   // a hvc1 +dec for the uuid of `epoch`
    uint8_t b[128],uuid[16]={};std::memcpy(uuid,&epoch,sizeof epoch);Writer w(b,sizeof b);
    w.header(cc("+dec"),FlagRequest,uuid,request);w.s32(cc(",cod"),int32_t(cc("hvc1")));return h.ingress(w,b);
  };
  const auto hasReply=[](Harness &h,uint32_t type){   // a reply of this wire type is waiting
    std::lock_guard<std::mutex> l(h.queueMutex);
    for(const auto &m:h.messages){Header header;if(vtwire::header(m.data(),uint32_t(m.size()),header)&&header.type==type&&(header.flags&FlagReply))return true;}
    return false;
  };
  const auto dropType=[](Harness &h,uint32_t type){
    std::lock_guard<std::mutex> l(h.queueMutex);
    h.messages.erase(std::remove_if(h.messages.begin(),h.messages.end(),[&](const auto &m){
      Header header;return vtwire::header(m.data(),uint32_t(m.size()),header)&&header.type==type;
    }),h.messages.end());
  };
  // machdep.piano_video_vt_state's (d) fields: the native sessions live now, the most there have been, and the +dec admitted
  // beside a live decoder of the same client.
  struct Live { unsigned live=0,high=0; unsigned long long admits=0; };
  const auto stateTail=[]{
    char text[3072];piano_video_vt_report(text,sizeof text);
    const char *at=std::strstr(text," native-live ");assert(at);Live v;
    assert(std::sscanf(at," native-live %u concurrent-high-water %u second-session-admits %llu",&v.live,&v.high,&v.admits)==3);return v;
  };
  const auto one=[](Harness &h){return h.pump(0);};
  // The receive queue under its own mutex: a live session's worker appends to it from its own thread, so a reader on this
  // thread takes the same lock (the unlocked messages.clear()/replyStatus() of the older blocks are safe only where no worker
  // is sending).
  const auto clearQueue=[](Harness &h){std::lock_guard<std::mutex> l(h.queueMutex);h.messages.clear();};
  const auto status=[](Harness &h){
    std::lock_guard<std::mutex> l(h.queueMutex);const auto &reply=h.messages.back();int32_t error=0;
    assert(paramS32(reply.data(),uint32_t(reply.size()),cc(",err"),error));return error;
  };   // one message of the receive queue, without waiting
  const hevcfixture::Vui rate{.scale=240,.ticks=1};
  const hevcfixture::Fixture aerial(10,true,3840,2160,183,0,4,&rate,nullptr,0,false,6);
  // The pad2 aerial asset declares no clock (its start line reads "coded-rate 0/0 source none"): the same geometry without a VUI.
  const hevcfixture::Fixture asset(10,true,3840,2160,183,0,4,nullptr,nullptr,0,false,6);
  const auto assetAu=avcfixture::lengthPrefixed({asset.slice()});
  // Two resident decoders of one aerials client under a native limit above 1: the second +dec is admitted beside the healthy first
  // (row 66 v4 line), its dsta opens the second native session and the one admission line names both native ids.
  const auto startPair=[&](Harness &w,const hevcfixture::Fixture &f,std::vector<std::string> &log){
    const unsigned bytes=unsigned(f.hvcc.size());
    assert(!w.createDecoder(cc("hvc1"))&&status(w)==0);
    Session *first=w.session();
    assert(!w.startAvc(3840,2160,f.hvcc.data(),bytes,true)&&status(w)==0&&first->started&&first->workerRunning);
    clearQueue(w);
    assert(!plusDec(w,66,6)&&status(w)==0);
    Session *second=w.client->live[1];
    assert(second&&second!=first&&liveSessions(w.client)==2&&w.session()==first&&!second->started);
    // Only the first session's worker appends to the caller's worker log: two workers never write one vector at once.
    auto *const capture=workerLogCapture;workerLogCapture=nullptr;
    w.joinTarget=&w.secondWorker;
    assert(!w.startAvc(3840,2160,f.hvcc.data(),bytes,true,cc("dsta"),second->uuid)&&status(w)==0);
    w.joinTarget=&w.workerThread;
    workerLogCapture=capture;
    clearQueue(w);
    assert(first->started&&second->started&&first->workerRunning&&second->workerRunning&&first->native!=second->native&&nativeLive()==2);
    assert(logged(log,"PianoVideoVT row66 v4: +dec pid 1 admitted beside a live decoder (live 2, client limit 16, native limit 4): "
                     "both decode in hardware, each closes alone\n")==1);
    assert(logged(log,"PianoVideoVT row66 share: aerials pid 1: session "+std::to_string(second->native)+
                     " beside healthy aerials session "+std::to_string(first->native)+"; second-session-admits "+std::to_string(gVt.secondAdmits)+
                     ", both decode in hardware, each closes alone\n")==1);
    return std::pair<Session *,Session *>{first,second};
  };
  const auto au=avcfixture::lengthPrefixed({aerial.slice()});
  const unsigned hvccBytes=unsigned(aerial.hvcc.size());
  piano_video_vt_park_ms=0;piano_video_vt_retire_wait_ms=0;wideHeld=true;pianovideo::decodeHevcL61=1;

  // (a) One aerials client and its second +dec, by the shape of the live decoder (REA ledger 1, round 2: the ONE change).
  //  1. A decoder that never got a core (its dsta not sent yet: the step-3 race's two +dec before the first start) is replaced
  //     by the next +dec as before: nothing opens beside it, one live decoder, no native open, no handoff, no refusal line.
  //  2. A started, healthy decoder whose first picture still waits for the Dbuf reply (the step-3 race's shape on the tablet,
  //     where the second +dec lands after the dsta): the second +dec is ADMITTED beside it (status 0, two live decoders,
  //     second-session-admits +1, the row66 v4 line) and the holder is neither retired, parked nor handed off, so nothing is
  //     left parked under a UUID the client still holds (the kBadState storm and the rebuild churn cannot return). Both decode
  //     in hardware on two native ids (one admission line names both), a third +dec is admitted too, each closes alone.
  //  3. An unhealthy decoder (its dinv answered, its -dec not sent yet) keeps today's refusal: -12910 at once, no retire or
  //     handoff; after -dec the client's next +dec is admitted natively again.
  {
    Limit limit(4);native.reset();
    Harness h(false);nameClient(h,"WallpaperAerials");
    std::vector<std::string> log;ioLogCapture=&log;
    assert(!h.createDecoder(cc("hvc1"))&&status(h)==0);
    Session *coreLess=h.session();uint8_t oldUuid[16];std::memcpy(oldUuid,coreLess->uuid,16);
    assert(coreLess&&!coreLess->started&&!coreLess->workerRunning&&!coreLess->native);
    clearQueue(h);
    const auto secondAdmits=gVt.secondAdmits,refusedBusy=gVt.refusedBusy,handoffs=gVt.handoffs,created=gVt.created;
    assert(!plusDec(h,61,6)&&status(h)==0&&queued(h,cc("+dec"),true)==1);
    assert(liveSessions(h.client)==1&&h.session()&&std::memcmp(h.session()->uuid,oldUuid,16)&&!h.session()->started&&
           !h.session()->workerRunning&&native.opens==0&&nativeLive()==0&&gVt.created==created+1&&gVt.secondAdmits==secondAdmits&&
           gVt.refusedBusy==refusedBusy&&gVt.handoffs==handoffs);
    assert(logged(log,"admitted beside a live decoder")==0&&logged(log,"refused beside live aerials session")==0&&
           logged(log,"deferred behind aerials session")==0);
    assert(!sendTo(h,h.session()->uuid,cc("-dec"),305));h.drain();
    assert(!h.client->live[0]&&!h.client->live[1]);
    ioLogCapture=nullptr;
    std::puts("Aerial share (a1) PASS: an aerials decoder without a core is still replaced by the next +dec; nothing opens beside it");
  }
  {
    Limit limit(4);native.reset();native.direct=true;native.plan=0;native.submitLimit=1000;
    IOMemoryDescriptor::inOut=0;
    {std::lock_guard<std::mutex> l(lookup.mutex);lookup.entered=false;lookup.proceed=true;lookup.locked=false;
     lookup.held=lookup.released=lookup.locks=lookup.unlocks=0;}
    Harness h(false);nameClient(h,"WallpaperAerials");h.syncOriginals=true;h.twoLive=true;
    std::vector<std::string> log,workerLog;ioLogCapture=&log;workerLogCapture=&workerLog;
    assert(!h.createDecoder(cc("hvc1"))&&status(h)==0);
    Session *first=h.session();uint8_t firstUuid[16];std::memcpy(firstUuid,first->uuid,16);
    assert(!h.startAvc(3840,2160,aerial.hvcc.data(),hvccBytes,true)&&status(h)==0&&first->started&&first->direct&&first->syncCompletion);
    auto *surface=new TestSurface(3840,2160);surface->tenBit=true;h.serve(surface);
    clearQueue(h);
    assert(native.opens==1&&nativeLive()==1);
    const auto secondAdmits=gVt.secondAdmits,handoffs=gVt.handoffs,refusedBusy=gVt.refusedBusy,parked=gVt.parked,retired2=gVt.retired2nd,
      retired=gVt.retired,quiet=gVt.quietTimeouts;
    // The first picture's Dbuf goes out and is not answered (the guest thread is busy): the picture is pending.
    assert(!h.submitLargeFrame(first->uuid,h.token(1),1,au,9));
    until([&]{return queued(h,cc("Dbuf"),false)==1;},[]{});
    assert(h.dbufs==0&&nativeLive()==1);
    // The second +dec while that picture waits: admitted beside the healthy decoder. Nothing is retired, parked or handed off.
    assert(!plusDec(h,60,6));
    assert(status(h)==0&&queued(h,cc("+dec"),true)==1);
    Session *second=h.client->live[1];
    assert(second&&second!=first&&liveSessions(h.client)==2&&h.session()==first&&!second->started&&!second->workerRunning&&
           second->syncCompletion&&!first->retireWanted&&!first->successor&&!first->plusDecNext&&!first->parked&&nativeLive()==1&&
           native.opens==1&&gVt.secondAdmits==secondAdmits+1&&gVt.handoffs==handoffs&&gVt.refusedBusy==refusedBusy&&gVt.parked==parked&&
           gVt.retired2nd==retired2&&gVt.retired==retired&&gVt.quietTimeouts==quiet);
    assert(second->besideNative==first->native);
    assert(logged(log,"PianoVideoVT row66 v4: +dec pid 1 admitted beside a live decoder (live 2, client limit 16, native limit 4): "
                     "both decode in hardware, each closes alone\n")==1);
    assert(logged(log,"refused beside live aerials session")==0&&logged(log,"deferred behind aerials session")==0&&
           logged(log,"refused: the client's decoder is still open")==0&&logged(log,"retired quiet session")==0);
    // The Dbuf reply arrives: the picture completes on the same session, which stays open and native.
    until([&]{return h.images>=1;},[&]{h.pump(false);});
    assert(h.dbufs==1&&h.images==1&&native.submits==1&&native.closes==0&&nativeLive()==1&&!first->parked&&first->native&&first->workerRunning&&
           h.session()==first&&logged(workerLog,"aerials +dec handoff closed session")==0);
    // The second decoder has no native id before its dsta. (The direct-output model arms one slot for whichever worker polls
    // first, so two direct workers are not driven together here: the two-session decode is (a3), in the routed model.)
    clearQueue(h);
    assert(!sendTo(h,second->uuid,cc("-dec"),306));
    h.drain();
    assert(liveSessions(h.client)==1&&h.session()==first&&first->workerRunning&&first->native&&nativeLive()==1&&native.closes==0);
    h.invalidating=true;h.allowEmpty=false;
    assert(!sendTo(h,first->uuid,cc("dinv"),307));
    until([&]{return h.dinvReplies==1;},[&]{h.pump(false);});
    h.workerThread.join();h.drain();
    assert(h.dinvStatus==0&&nativeLive()==0&&native.closes==1&&gVt.secondAdmits==secondAdmits+1&&gVt.refusedBusy==refusedBusy);
    ioLogCapture=nullptr;workerLogCapture=nullptr;
    std::puts("Aerial share (a2) PASS: the second +dec beside a healthy aerials decoder (its picture waiting for the Dbuf reply) is "
      "admitted with no retire, park or handoff; the holder decodes its picture");
  }
  {
    Limit limit(4);native.reset();native.submitLimit=1000;native.copyNoShow=true;native.routeTokens=true;
    Harness h(false);nameClient(h,"WallpaperAerials");h.allowEmpty=true;h.syncOriginals=true;h.twoLive=true;
    std::vector<std::string> log,workerLog;ioLogCapture=&log;workerLogCapture=&workerLog;
    const auto tail0=stateTail();
    const auto secondAdmits=gVt.secondAdmits,handoffs=gVt.handoffs,refusedBusy=gVt.refusedBusy,parked=gVt.parked,retired2=gVt.retired2nd,
      retired=gVt.retired,quiet=gVt.quietTimeouts,busy=gVt.nativeBusy;
    assert(!h.createDecoder(cc("hvc1"))&&status(h)==0);
    Session *first=h.session();uint8_t firstUuid[16];std::memcpy(firstUuid,first->uuid,16);
    assert(!h.startAvc(3840,2160,aerial.hvcc.data(),hvccBytes,true)&&status(h)==0&&first->started&&first->syncCompletion);
    clearQueue(h);
    assert(!h.submitLargeFrame(first->uuid,h.token(1),1,au,9));
    until([&]{return h.empties>=1&&h.admissions>=1;},[&]{h.pump(false);});
    assert(native.submits==1&&native.releases==1&&!native.loans&&h.pending==0);
    // The second +dec beside the healthy, decoding holder: admitted. Nothing is retired, parked or handed off.
    clearQueue(h);
    assert(!plusDec(h,60,6));
    assert(status(h)==0&&queued(h,cc("+dec"),true)==1);
    Session *second=h.client->live[1];
    assert(second&&second!=first&&liveSessions(h.client)==2&&h.session()==first&&!second->started&&!second->workerRunning&&
           second->syncCompletion&&!first->retireWanted&&!first->successor&&!first->plusDecNext&&!first->parked&&nativeLive()==1&&
           native.opens==1&&gVt.secondAdmits==secondAdmits+1&&gVt.handoffs==handoffs&&gVt.refusedBusy==refusedBusy&&gVt.parked==parked&&
           gVt.retired2nd==retired2&&gVt.retired==retired&&gVt.quietTimeouts==quiet);
    assert(second->besideNative==first->native);
    assert(logged(log,"PianoVideoVT row66 v4: +dec pid 1 admitted beside a live decoder (live 2, client limit 16, native limit 4): "
                     "both decode in hardware, each closes alone\n")==1);
    assert(logged(log,"refused beside live aerials session")==0&&logged(log,"deferred behind aerials session")==0&&
           logged(log,"retired quiet session")==0);
    // The second decoder starts on its own native session: two hardware sessions, and one admission line naming both.
    auto *const capture=workerLogCapture;workerLogCapture=nullptr;   // as startPair: one worker appends to the worker log
    h.joinTarget=&h.secondWorker;
    assert(!h.startAvc(3840,2160,aerial.hvcc.data(),hvccBytes,true,cc("dsta"),second->uuid)&&status(h)==0);
    h.joinTarget=&h.workerThread;
    workerLogCapture=capture;
    assert(second->started&&second->workerRunning&&second->syncCompletion&&first->workerRunning&&second->native!=first->native&&
           nativeLive()==2&&native.opens==2&&native.prepares==2&&!second->besideNative&&gVt.nativeBusy==busy);
    const std::string admission="PianoVideoVT row66 share: aerials pid 1: session "+std::to_string(second->native)+
      " beside healthy aerials session "+std::to_string(first->native)+"; second-session-admits "+std::to_string(gVt.secondAdmits)+
      ", both decode in hardware, each closes alone\n";
    assert(logged(log,admission)==1&&logged(workerLog,"row66 share: aerials pid")==0);
    // The same line at the widest values every field can take stays under 200 characters.
    assert(std::string("PianoVideoVT row66 share: aerials pid 2147483647: session 4294967295 beside healthy aerials session 4294967295;"
      " second-session-admits 18446744073709551615, both decode in hardware, each closes alone").size()<200);
    clearQueue(h);   // the second decoder's Dpba attributes and dsta reply
    // Both decode: alternating pictures, each on its own UUID and native session, each picture returned to its owner.
    for(unsigned round=1;round<=2;++round){
      assert(!h.submitLargeFrame(first->uuid,h.token(1+round),1+round,au,9));
      assert(!h.submitLargeFrame(second->uuid,h.token(11+round),11+round,au,9));
      until([&]{return h.empties>=1+2*round&&h.admissions>=1+2*round;},[&]{h.pump(false);});
      assert(native.submits==1+2*round&&native.releases==1+2*round&&!native.loans&&h.pending==0&&nativeLive()==2&&
             first->workerRunning&&second->workerRunning);
    }
    assert(h.empties==5&&h.images==0&&h.dbufs==0&&h.session()==first&&h.client->live[1]==second&&stateTail().live==2&&stateTail().high>=2);
    // A third +dec beside the healthy pair is admitted (live 3: the two-decoder count is gone, (j) starts one on hardware) and
    // closes alone unstarted; nothing is retired.
    clearQueue(h);
    assert(!plusDec(h,62,7));
    assert(status(h)==0&&liveSessions(h.client)==3&&h.client->live[0]==first&&h.client->live[1]==second&&h.client->live[2]&&
           !h.client->live[2]->started&&h.client->live[2]->besideNative==first->native&&gVt.refusedBusy==refusedBusy&&
           gVt.secondAdmits==secondAdmits+2&&gVt.handoffs==handoffs&&gVt.parked==parked&&gVt.retired2nd==retired2&&gVt.nativeBusy==busy);
    assert(logged(log,"refused beside live aerials session")==0&&logged(log,"row66 v4: +dec pid 1 refused")==0);
    assert(!sendTo(h,h.client->live[2]->uuid,cc("-dec"),314));
    h.drain();
    assert(liveSessions(h.client)==2&&h.client->live[0]==first&&h.client->live[1]==second);
    // The second closes alone: the first stays native and decodes its next picture.
    h.invalidating=true;h.allowEmpty=false;
    assert(!sendTo(h,second->uuid,cc("dinv"),300));
    until([&]{return h.dinvReplies==1;},[&]{h.pump(false);});
    h.secondWorker.join();h.drain();
    assert(h.dinvStatus==0&&nativeLive()==1&&native.closes==1&&first->native&&first->workerRunning&&h.session()==first);
    assert(!sendTo(h,second->uuid,cc("-dec"),301));
    h.drain();
    assert(liveSessions(h.client)==1&&h.session()==first&&!h.client->live[1]);
    h.invalidating=false;h.target=true;h.allowEmpty=true;   // the closed decoder's callback target went with it; the first one's is its own
    assert(!h.submitLargeFrame(first->uuid,h.token(4),4,au,9));
    until([&]{return h.empties>=6&&h.admissions>=6;},[&]{h.pump(false);});
    h.drain();
    assert(native.submits==6&&native.releases==6&&native.closes==1&&h.pending==0&&nativeLive()==1&&stateTail().live==1);
    // 3. An unhealthy decoder: its dinv is answered, its -dec is not sent yet. The next +dec keeps today's refusal...
    h.invalidating=true;h.allowEmpty=false;
    assert(!sendTo(h,first->uuid,cc("dinv"),302));
    until([&]{return h.dinvReplies==2;},[&]{h.pump(false);});
    h.workerThread.join();h.drain();
    assert(h.dinvStatus==0&&nativeLive()==0&&native.closes==2);
    clearQueue(h);
    assert(!plusDec(h,63,8));
    assert(status(h)==kUnsupported&&liveSessions(h.client)==1&&h.session()==first&&!h.client->live[1]&&
           gVt.refusedBusy==refusedBusy+1&&gVt.secondAdmits==secondAdmits+2&&gVt.handoffs==handoffs&&gVt.parked==parked);
    assert(logged(log,"refused beside live aerials session 0: status -12910")==1);
    // ... and after -dec the client's next +dec is admitted natively again.
    assert(!sendTo(h,first->uuid,cc("-dec"),303));
    h.drain();
    assert(!h.client->live[0]);
    assert(!plusDec(h,70,9)&&status(h)==0&&liveSessions(h.client)==1);
    assert(h.session()&&std::memcmp(h.session()->uuid,firstUuid,16)&&!h.session()->started&&gVt.refusedBusy==refusedBusy+1&&
           gVt.handoffs==handoffs&&stateTail().admits==tail0.admits+2);
    assert(!sendTo(h,h.session()->uuid,cc("-dec"),304));
    h.drain();
    assert(!h.client->live[0]&&!h.client->live[1]);
    ioLogCapture=nullptr;workerLogCapture=nullptr;native.copyNoShow=false;native.routeTokens=false;
    std::puts("Aerial share (a3) PASS: the aerials client's second +dec beside its healthy decoder is admitted; both decode in "
      "hardware on two native ids (one admission line names both); a third is admitted and closes alone, an unhealthy decoder "
      "keeps -12910; each closes alone; the next +dec after -dec is native");
  }

  // (b) A modelled arena refusal behind an aerials holder, for a player: the refusal enters busyStart like native_open's -16. The
  //     aerials holder retires, the player's dsta is deferred behind a reservation and started after the close. And an aerial
  //     refused its arena behind a player goes lease-pending behind that player.
  {
    Limit limit(4);native.reset();native.submitLimit=1000;native.copyNoShow=true;native.routeTokens=true;
    Harness wallpaper(false),player(false);nameClient(wallpaper,"WallpaperAerials");nameClient(player,"QuickTime");
    wallpaper.allowEmpty=true;wallpaper.syncOriginals=true;
    std::vector<std::string> log,workerLog;ioLogCapture=&log;workerLogCapture=&workerLog;
    assert(!wallpaper.createDecoder(cc("hvc1"))&&replyStatus(wallpaper)==0);
    assert(!player.createDecoder(cc("avc1"))&&replyStatus(player)==0);
    Session *aerialSession=wallpaper.session(),*playerSession=player.session();
    assert(!wallpaper.startAvc(3840,2160,aerial.hvcc.data(),hvccBytes,true)&&replyStatus(wallpaper)==0&&aerialSession->started&&nativeLive()==1);
    wallpaper.messages.clear();player.messages.clear();
    const auto handoffs=gVt.handoffs,parked=gVt.parked,prepareFailed=gVt.prepareFailed;const unsigned asks=native.openAsks;
    WorkerSleepGate handoffClose;
    native.beforeClose=[&]{if(aerialSession->retireWanted)handoffClose.pause();};
    native.prepareRefusals=1;   // the player's arena is refused once; the retry after the aerial's close succeeds
    assert(!player.startDecoder()&&!queued(player,cc("dsta"),true));
    handoffClose.wait();
    assert(native.openAsks==asks+1&&gVt.prepareFailed==prepareFailed+1&&native.prepareRefusals==0&&native.closes==1);
    assert(aerialSession->retireWanted&&aerialSession->successor==playerSession&&nativeReservation()==playerSession&&
           gVt.handoffs==handoffs+1&&!playerSession->started&&playerSession->yieldWanted&&nativeLive()==1);
    assert(logged(log,"row66 share: player pid 1 takes the lease; aerials session "+std::to_string(aerialSession->native)+
                      " retires after its current picture, dsta deferred")==1);
    native.beforeClose=nullptr;
    handoffClose.resume();
    until([&]{return queued(player,cc("dsta"),true)==1&&!playerSession->yieldWanted;},[]{});
    assert(replyStatus(player)==0&&playerSession->started&&playerSession->workerRunning&&!nativeReservation());
    player.messages.clear();
    wallpaper.workerThread.join();
    assert(aerialSession->parked&&!aerialSession->native&&gVt.parked==parked+1&&nativeLive()==1);
    // The aerial's next decoder is refused its arena behind that player: lease-pending behind it, as for a native refusal.
    ++wallpaper.epoch;assert(!wallpaper.createDecoder(cc("hvc1"))&&replyStatus(wallpaper)==0);
    Session *waiting=wallpaper.session();assert(waiting&&waiting!=aerialSession);
    const auto pending=gVt.leasePending;native.prepareRefusals=1;
    assert(!wallpaper.startAvc(3840,2160,aerial.hvcc.data(),hvccBytes,true)&&replyStatus(wallpaper)==0);
    assert(waiting->leasePending&&waiting->arenaRefused&&!waiting->started&&gVt.leasePending==pending+1&&native.prepareRefusals==0);
    assert(logged(log,"row66 share: dsta pid 1 admitted lease-pending behind player pid 1; status 0, software-decode 0")==1&&
           logged(log,"admitted lease-pending after arena refusal")==0);
    player.invalidating=true;assert(!sendTo(player,playerSession->uuid,cc("dinv"),302));
    until([&]{return player.dinvReplies==1;},[&]{player.pump(false);});
    until([&]{return !playerSession->workerRunning;},[]{});
    assert(player.dinvStatus==0&&nativeLive()==0&&!nativeReservation());
    ioLogCapture=nullptr;workerLogCapture=nullptr;
    std::puts("Aerial share (b) PASS: arena refusal behind an aerials holder retires it for a player; an aerial behind a player waits lease-pending");
  }

  // (c) 1000 dfrm on an arena-refused pending aerial: one native open until a holder is released, then one more.
  {
    Limit limit(4);native.reset();native.submitLimit=1000;native.copyNoShow=true;native.routeTokens=true;
    Harness wallpaper(false),player(false);nameClient(wallpaper,"WallpaperAerials");nameClient(player,"QuickTime");
    wallpaper.allowEmpty=true;wallpaper.syncOriginals=true;
    assert(!wallpaper.createDecoder(cc("hvc1"))&&replyStatus(wallpaper)==0);
    assert(!player.createDecoder(cc("avc1"))&&replyStatus(player)==0);
    Session *waiting=wallpaper.session(),*playerSession=player.session();
    native.prepareRefusals=1000000;
    const auto reasks=gVt.arenaRefusalReasks,pending=gVt.leasePending;
    assert(!wallpaper.startAvc(3840,2160,aerial.hvcc.data(),hvccBytes,true)&&replyStatus(wallpaper)==0);
    assert(waiting->leasePending&&waiting->arenaRefused&&!waiting->started&&native.openAsks==1&&native.closes==1&&gVt.leasePending==pending+1);
    // The arena stays refused: 1000 dropped pictures ask the native layer nothing (the storm of 1709 opens in 417 s).
    wallpaper.messages.clear();
    for(unsigned i=3001;i<=4000;++i)assert(wallpaper.submitLargeFrame(waiting->uuid,wallpaper.token(i),i,au,9)==kBadState);
    assert(native.openAsks==1&&native.prepares==1&&native.closes==1&&gVt.arenaRefusalReasks==reasks&&waiting->leasePending&&!waiting->started);
    native.prepareRefusals=0;   // room again, but nobody has released anything: no re-ask per dropped picture
    assert(!player.startDecoder()&&replyStatus(player)==0&&playerSession->started&&native.openAsks==2&&nativeLive()==1);
    wallpaper.messages.clear();player.messages.clear();
    for(unsigned i=1;i<=1000;++i)assert(wallpaper.submitLargeFrame(waiting->uuid,wallpaper.token(i),i,au,9)==kBadState);
    assert(native.openAsks==2&&gVt.arenaRefusalReasks==reasks&&waiting->leasePending&&!waiting->started);
    // The player closes: a holder was released. The next picture asks once (refused again), then 1000 more ask nothing.
    player.invalidating=true;assert(!sendTo(player,playerSession->uuid,cc("dinv"),302));
    until([&]{return player.dinvReplies==1;},[&]{player.pump(false);});
    player.workerThread.join();
    assert(player.dinvStatus==0&&nativeLive()==0);
    native.prepareRefusals=1000000;
    for(unsigned i=1001;i<=2000;++i)assert(wallpaper.submitLargeFrame(waiting->uuid,wallpaper.token(i),i,au,9)==kBadState);
    assert(native.openAsks==3&&gVt.arenaRefusalReasks==reasks+1&&waiting->leasePending&&!waiting->started);
    // Room again and another release: the pending aerial starts on its next picture.
    native.prepareRefusals=0;
    Harness second(false);nameClient(second,"QuickTime");assert(!second.createDecoder(cc("avc1"))&&replyStatus(second)==0);
    Session *secondSession=second.session();
    assert(!second.startDecoder()&&replyStatus(second)==0&&secondSession->started);
    second.messages.clear();
    second.invalidating=true;assert(!sendTo(second,secondSession->uuid,cc("dinv"),303));
    until([&]{return second.dinvReplies==1;},[&]{second.pump(false);});
    second.workerThread.join();
    assert(!kernelThreadJoinTarget);kernelThreadJoinTarget=&wallpaper.workerThread;
    const int resumed=wallpaper.submitLargeFrame(waiting->uuid,wallpaper.token(2001),2001,au,9);
    kernelThreadJoinTarget=nullptr;assert(!resumed);
    assert(waiting->started&&waiting->workerRunning&&!waiting->leasePending&&!waiting->arenaRefused&&gVt.arenaRefusalReasks==reasks+2&&native.openAsks==5);
    wallpaper.messages.clear();   // the resumed session's Dpba
    wallpaper.invalidating=true;assert(!sendTo(wallpaper,waiting->uuid,cc("dinv"),304));
    until([&]{return wallpaper.dinvReplies==1;},[&]{wallpaper.pump(false);});
    wallpaper.workerThread.join();
    assert(wallpaper.dinvStatus==0&&nativeLive()==0);
    std::puts("Aerial share (c) PASS: 1000 dfrm on an arena-refused pending aerial ask the native layer once until a holder is released");
  }
  // (d) Two 4K30 sessions of one aerials client resident at once under Limit(4), through the real selector and workers. The pad2
  //     asset declares no clock (console-decode 20261210-123631-port0.txt:2625 "coded-rate 0/0 source none"), so the native
  //     layer's load admission counts it at DEFAULT_FPS, as Linux does. The rows are summed over the two resident sessions' own
  //     configs with the exact helpers PianoVideo.cpp's native_prepare calls (codec::sessionMbpf / sessionMbps; its refusal test
  //     is `mbpf > kCoreMbpf || mbps > kCoreMbps`):
  //       rate   2 x 32400 macroblocks at 30/s
  //       MBPF   64800 / 278528          MBPS 1944000 / 7776000
  //       arena  2 x 717225984 B (684 MiB each: the backing the tablet's aerial sessions lease) = 1368 MiB, inside the 2978 MiB window
  //     Both decode interleaved on two native ids and each closes alone; a third +dec is admitted beside the pair. The
  //     counter-example is
  //     the declared 240 clock the other row 66 cases feed: one such 4K session is the whole MBPS budget (32400 x 240), so two
  //     would be refused by load in native_prepare (this model does no load admission; the sum is what the kext refuses).
  {
    {   // the counter-example's config, from a real dsta of the declared-240 fixture
      Harness x(false);nameClient(x,"WallpaperAerials");
      assert(!x.createDecoder(cc("hvc1"))&&status(x)==0);
      assert(!x.startAvc(3840,2160,aerial.hvcc.data(),hvccBytes,true)&&status(x)==0);
      const auto &c=x.session()->config;const auto rate=pianovideo::codec::admittedRate(c);
      assert(rate.num==240&&rate.den==1&&pianovideo::codec::sessionMbpf(c)==32400ull&&pianovideo::codec::sessionMbps(c)==7776000ull&&
             2*pianovideo::codec::sessionMbps(c)>pianovideo::codec::kCoreMbps);
      clearQueue(x);   // the +dec reply, Dpba attributes and dsta reply
      x.invalidating=true;x.requestType(cc("dinv"),380);
      until([&]{return x.dinvReplies==1;},[&]{one(x);});
      x.workerThread.join();x.drain();
      assert(x.dinvStatus==0&&nativeLive()==0);
    }
    Limit limit(4);native.reset();native.submitLimit=1000;native.copyNoShow=true;native.routeTokens=true;
    Harness wallpaper(false);nameClient(wallpaper,"WallpaperAerials");
    wallpaper.allowEmpty=wallpaper.syncOriginals=wallpaper.twoLive=true;
    std::vector<std::string> log,workerLog;ioLogCapture=&log;workerLogCapture=&workerLog;
    const auto before=stateTail();
    const auto handoffs=gVt.handoffs,parked=gVt.parked,retired2=gVt.retired2nd,retired=gVt.retired,busy=gVt.nativeBusy,
      refusedBusy=gVt.refusedBusy,pending=gVt.leasePending;
    auto [first,second]=startPair(wallpaper,asset,log);
    assert(first->syncCompletion&&second->syncCompletion&&native.opens==2&&native.prepares==2&&stateTail().live==2&&stateTail().high>=2);
    for(const Session *s:{first,second})
      assert(s->config.s.width==3840&&s->config.s.height==2160&&s->config.depth==10&&s->config.s.maxDpb==6&&s->config.s.maxReorder==4);
    // The rows, from the two sessions the real selector started.
    uint64_t mbpf=0,mbps=0;
    for(const Session *s:{first,second}){
      const auto rate=pianovideo::codec::admittedRate(s->config);
      assert(!rate.num&&!rate.den&&!std::strcmp(rate.source,"none")&&pianovideo::codec::sessionMbpf(s->config)==32400ull&&
             pianovideo::codec::sessionMbps(s->config)==972000ull);
      mbpf+=pianovideo::codec::sessionMbpf(s->config);mbps+=pianovideo::codec::sessionMbps(s->config);
    }
    assert(pianovideo::codec::kDefaultFps==30&&pianovideo::codec::kCoreMbpf==278528u&&pianovideo::codec::kCoreMbps==7776000u&&
           mbpf==64800&&mbps==1944000&&!(mbpf>pianovideo::codec::kCoreMbpf||mbps>pianovideo::codec::kCoreMbps));
    assert(logged(log,"coded-rate 0/0 source none")==2);
    constexpr uint64_t arena=717225984;   // pad2 console 2728: "session arena leased session 563600d1 backing 717225984"
    constexpr uint64_t window=pianovideo::session::kIovaWindowBytes;
    static_assert(window>>20==2978,"the two-range IOVA window: HIGH + LOW");
    static_assert((arena>>20)==684&&2*arena<=window&&5*arena>window,"two aerial arenas fit the window; five do not");
    std::printf("two resident 4K30 aerials: mbpf %llu/%u mbps %llu/%u arena 2x%llu B (%llu MiB) window %llu MiB\n",
      (unsigned long long)mbpf,pianovideo::codec::kCoreMbpf,(unsigned long long)mbps,pianovideo::codec::kCoreMbps,
      (unsigned long long)arena,(unsigned long long)(2*arena>>20),(unsigned long long)(window>>20));
    // Both decode: alternating pictures, each returned to the session that submitted it.
    for(unsigned round=1;round<=3;++round){
      assert(!wallpaper.submitLargeFrame(first->uuid,wallpaper.token(10+round),10+round,assetAu,9));
      assert(!wallpaper.submitLargeFrame(second->uuid,wallpaper.token(20+round),20+round,assetAu,9));
      until([&]{return wallpaper.empties>=2*round&&wallpaper.admissions>=2*round;},[&]{one(wallpaper);});
      assert(native.submits==2*round&&native.releases==2*round&&!native.loans&&wallpaper.pending==0&&nativeLive()==2);
    }
    assert(wallpaper.empties==6&&wallpaper.images==0&&wallpaper.dbufs==0&&wallpaper.session()==first&&wallpaper.client->live[1]==second);
    // A third +dec beside the healthy pair is admitted (status 0, live 3): the rows above are what the native layer's load
    // check holds for it. It closes alone unstarted; nothing retired.
    clearQueue(wallpaper);
    assert(!plusDec(wallpaper,65,7)&&status(wallpaper)==0);
    assert(liveSessions(wallpaper.client)==3&&wallpaper.client->live[0]==first&&wallpaper.client->live[1]==second&&
           wallpaper.client->live[2]&&!wallpaper.client->live[2]->started&&wallpaper.client->live[2]->besideNative==first->native&&
           gVt.refusedBusy==refusedBusy&&gVt.secondAdmits==before.admits+2&&gVt.handoffs==handoffs&&gVt.parked==parked&&
           gVt.retired2nd==retired2&&gVt.retired==retired&&gVt.nativeBusy==busy&&gVt.leasePending==pending);
    assert(logged(log,"refused beside live aerials session")==0&&logged(log,"row66 v4: +dec pid 1 refused")==0);
    assert(!sendTo(wallpaper,wallpaper.client->live[2]->uuid,cc("-dec"),309));
    wallpaper.drain();
    assert(liveSessions(wallpaper.client)==2&&wallpaper.client->live[0]==first&&wallpaper.client->live[1]==second);
    // The second closes alone; the first keeps decoding, then closes alone too.
    wallpaper.invalidating=true;wallpaper.allowEmpty=false;
    assert(!sendTo(wallpaper,second->uuid,cc("dinv"),310));
    until([&]{return wallpaper.dinvReplies==1;},[&]{one(wallpaper);});
    wallpaper.secondWorker.join();wallpaper.drain();
    assert(wallpaper.dinvStatus==0&&nativeLive()==1&&native.closes==1&&first->native&&first->workerRunning&&wallpaper.session()==first);
    assert(!sendTo(wallpaper,second->uuid,cc("-dec"),311));
    wallpaper.drain();
    assert(liveSessions(wallpaper.client)==1&&wallpaper.session()==first&&!wallpaper.client->live[1]);
    wallpaper.invalidating=false;wallpaper.target=true;wallpaper.allowEmpty=true;
    assert(!wallpaper.submitLargeFrame(first->uuid,wallpaper.token(30),30,assetAu,9));
    until([&]{return wallpaper.empties>=7&&wallpaper.admissions>=7;},[&]{one(wallpaper);});
    assert(native.submits==7&&native.releases==7&&native.closes==1&&wallpaper.pending==0&&nativeLive()==1&&stateTail().live==1);
    wallpaper.invalidating=true;wallpaper.allowEmpty=false;
    assert(!sendTo(wallpaper,first->uuid,cc("dinv"),312));
    until([&]{return wallpaper.dinvReplies==2;},[&]{one(wallpaper);});
    wallpaper.workerThread.join();wallpaper.drain();
    assert(wallpaper.dinvStatus==0&&nativeLive()==0&&native.closes==2&&!nativeReservation());
    assert(!sendTo(wallpaper,first->uuid,cc("-dec"),313));
    wallpaper.drain();
    assert(!wallpaper.client->live[0]&&!wallpaper.client->live[1]);
    ioLogCapture=nullptr;workerLogCapture=nullptr;native.copyNoShow=false;native.routeTokens=false;
    std::puts("Aerial share (d) PASS: two 4K30 aerials sessions resident (MBPF, MBPS and arena rows fit), both native on two ids, "
      "interleaved pictures, a third +dec admitted beside them, each closes alone");
  }

  // (e) The pair and a player (the row 66 yield, untouched): with both native sessions taken a player's dsta takes the lease from
  //     the OLDEST aerials holder: it retires after its current picture, the player starts on its own native session beside the
  //     second aerial, and the second aerial keeps decoding. The aerial's own +dec meanwhile gets no session and yields nothing.
  {
    Limit limit(4);native.reset();native.submitLimit=1000;native.copyNoShow=true;native.routeTokens=true;
    Harness wallpaper(false);nameClient(wallpaper,"WallpaperAerials");
    wallpaper.allowEmpty=wallpaper.syncOriginals=wallpaper.twoLive=true;
    std::vector<std::string> log,workerLog;ioLogCapture=&log;workerLogCapture=&workerLog;
    const auto before=stateTail();
    const auto handoffs=gVt.handoffs,parked=gVt.parked,pending=gVt.leasePending,busy=gVt.nativeBusy,refusedBusy=gVt.refusedBusy;
    auto [first,second]=startPair(wallpaper,asset,log);
    nativeSessionLimit=2;   // the core has no session to spare: the player's dsta is refused by the native layer
    Harness player(false);nameClient(player,"QuickTime");
    assert(!player.createDecoder(cc("avc1"))&&status(player)==0);
    Session *playerSession=player.session();clearQueue(player);
    const unsigned asks=native.openAsks;
    assert(!player.startDecoder()&&!hasReply(player,cc("dsta")));
    assert(native.openAsks==asks+1&&first->retireWanted&&first->successor==playerSession&&nativeReservation()==playerSession&&
           !second->retireWanted&&second->workerRunning&&gVt.handoffs==handoffs+1&&gVt.parked==parked);
    assert(logged(log,"PianoVideoVT row66 share: player pid 1 takes the lease; aerials session "+std::to_string(first->native)+
                     " retires after its current picture, dsta deferred\n")==1);
    until([&]{return hasReply(player,cc("dsta"))&&!playerSession->yieldWanted;},[]{});
    assert(status(player)==0&&playerSession->started&&playerSession->workerRunning&&!nativeReservation()&&nativeLive()==2);
    wallpaper.workerThread.join();
    assert(first->parked&&!first->native&&!first->workerRunning&&gVt.parked==parked+1&&native.closes==1);
    assert(logged(workerLog,"PianoVideoVT row66 share: player dsta completed after aerials close session "+std::to_string(first->leased)+
                     " status 0\n")==1);
    // The player and the second aerial both decode, each on the native session it owns.
    dropType(player,cc("Dpba"));player.allowEmpty=true;clearQueue(wallpaper);
    assert(!player.submitFrame(playerSession->uuid,player.token(1),1));
    assert(!wallpaper.submitLargeFrame(second->uuid,wallpaper.token(1),1,assetAu,9));
    until([&]{return player.empties>=1&&wallpaper.empties>=1&&wallpaper.admissions>=1;},[&]{one(player);one(wallpaper);});
    assert(player.admissions==1&&native.submits==2&&native.releases==2&&!native.loans&&wallpaper.pending==0&&nativeLive()==2&&
           second->workerRunning&&!second->retireWanted&&wallpaper.session()==second);
    // The aerial's +dec while the player holds the core's second session: beside its healthy decoder it would be admitted, but
    // the native layer has nothing to spare: today's refusal, and the player's session is not asked to yield.
    clearQueue(wallpaper);
    assert(!plusDec(wallpaper,68,7)&&status(wallpaper)==kUnsupported);
    assert(liveSessions(wallpaper.client)==1&&wallpaper.session()==second&&!wallpaper.client->live[1]&&
           gVt.refusedBusy==refusedBusy+1&&gVt.secondAdmits==before.admits+1&&gVt.handoffs==handoffs+1&&gVt.parked==parked+1&&
           !playerSession->retireWanted&&playerSession->workerRunning&&gVt.nativeBusy==busy+1);
    assert(logged(log,"refused beside live aerials session "+std::to_string(second->native)+": status -12910")==1);
    player.invalidating=true;assert(!sendTo(player,playerSession->uuid,cc("dinv"),320));
    until([&]{return player.dinvReplies==1;},[&]{one(player);one(wallpaper);});
    until([&]{IOLockLock(playerSession->lock);const bool running=playerSession->workerRunning;IOLockUnlock(playerSession->lock);return !running;},[]{});
    assert(player.dinvStatus==0&&nativeLive()==1&&second->workerRunning);
    assert(!sendTo(player,playerSession->uuid,cc("-dec"),321)&&!player.client->live[0]);
    wallpaper.invalidating=true;wallpaper.allowEmpty=false;
    assert(!sendTo(wallpaper,second->uuid,cc("dinv"),322));
    until([&]{return wallpaper.dinvReplies==1;},[&]{one(wallpaper);});
    wallpaper.secondWorker.join();wallpaper.drain();
    assert(wallpaper.dinvStatus==0&&nativeLive()==0&&!nativeReservation()&&native.closes==3);
    assert(!sendTo(wallpaper,second->uuid,cc("-dec"),323));
    wallpaper.drain();
    assert(!sendTo(wallpaper,first->uuid,cc("-dec"),324));
    wallpaper.drain();
    assert(!wallpaper.client->live[0]&&!wallpaper.client->live[1]&&!wallpaper.client->parked[0]&&
           gVt.handoffs==handoffs+1&&gVt.leasePending==pending&&gVt.secondAdmits==before.admits+1);
    ioLogCapture=nullptr;workerLogCapture=nullptr;native.copyNoShow=false;native.routeTokens=false;
    std::puts("Aerial share (e) PASS: with two aerials sessions resident a player still takes the lease by the yield (the oldest holder "
      "retires), it decodes beside the second aerial, and the aerial's own +dec yields nothing");
  }

  // The bridge consults native capacity at both points: reserving a shared slot and preparing its workload and arena.
  const auto modelReserve = [](uint32_t, uint32_t *sid) {
    if (nativeLive()+unsigned(modelEncoderHeld.load())>=nativeSessionLimit.load() || modelEncoderHeld.exchange(true))
      return pianovideo::native::AdmissionCapacity;
    *sid=0x56360100;
    return 0;
  };
  const auto modelClose = [](uint32_t sid) {
    assert(sid==0x56360100 && modelEncoderHeld.exchange(false));
    return 0;
  };
  const auto startEncoder = [](uint32_t &sid) {
    return startEncoderHardware(pianovideo::enc::Settings{},1920,1080,sid,[]{return true;});
  };

  // (f) Two aerials and an active encoder share capacity. Exercise breathing room, slot pressure, and prepare pressure.
  for (unsigned pressure=0;pressure<4;++pressure) {
    Limit limit(4);native.reset();native.submitLimit=1000;native.copyNoShow=true;native.routeTokens=true;
    encoderReserveModel=modelReserve;encoderCloseModel=modelClose;
    unsigned attempts=0;
    encoderPrepareModel=[&](uint32_t id,const pianovideo::enc::Settings *settings,uint32_t w,uint32_t h)->int{
      assert(id==0x56360100&&settings->codec==pianovideo::enc::CodecEncodeAvc&&w==1920&&h==1080);
      ++attempts;
      if(pressure==2&&nativeLive()>1)return pianovideo::native::AdmissionCapacity;
      if(pressure==3)return pianovideo::kErrNoMemory;
      return 0;
    };
    Harness wallpaper(false);nameClient(wallpaper,"WallpaperAerials");
    wallpaper.allowEmpty=wallpaper.syncOriginals=wallpaper.twoLive=true;
    std::vector<std::string> log,workerLog;ioLogCapture=&log;workerLogCapture=&workerLog;
    const auto parkedAerial=gVt.encoderParkedAerial,busyRefused=gVt.encoderBusyRefused,parked=gVt.parked;
    auto [first,second]=startPair(wallpaper,asset,log);
    if(pressure==1)nativeSessionLimit=2;
    uint32_t sid=0;
    const bool parks=pressure==1||pressure==2;
    const int rc=startEncoder(sid);
    if(pressure==3)assert(rc==pianovideo::kErrNoMemory&&!sid&&!gVt.encoderHeld);
    else assert(rc==0&&sid==0x56360100&&gVt.encoderHeld==1);
    assert(attempts==(pressure==2?2u:1u)&&gVt.encoderParkedAerial==parkedAerial+unsigned(parks)&&gVt.encoderBusyRefused==busyRefused);
    if(parks)wallpaper.workerThread.join();
    assert(first->retireWanted==parks&&first->parked==parks&&second->workerRunning&&!second->retireWanted&&
           nativeLive()==2u-unsigned(parks)&&gVt.parked==parked+unsigned(parks));
    assert(logged(log,"encoder parks aerials session")==unsigned(parks));
    clearQueue(wallpaper);
    assert(!wallpaper.submitLargeFrame(second->uuid,wallpaper.token(2),2,assetAu,9));
    // The worker still owes the synchronous dfrm reply after the guest ACKs Demt.
    until([&]{return wallpaper.empties==1&&wallpaper.admissions==1;},[&]{one(wallpaper);});
    assert(!wallpaper.pending&&!wallpaper.originalErrors);
    const auto releases=gVt.releaseGen;
    if(sid)assert(!closeEncoderLease(sid)&&gVt.releaseGen==releases+1);
    assert(!gVt.encoderHeld&&second->workerRunning&&nativeLive()==2u-unsigned(parks));
    wallpaper.invalidating=true;wallpaper.allowEmpty=false;
    assert(!sendTo(wallpaper,second->uuid,cc("dinv"),329));
    until([&]{return wallpaper.dinvReplies==1;},[&]{one(wallpaper);});
    wallpaper.secondWorker.join();wallpaper.drain();
    if(!parks){
      assert(!sendTo(wallpaper,first->uuid,cc("dinv"),330));
      until([&]{return wallpaper.dinvReplies==2;},[&]{one(wallpaper);});
      wallpaper.workerThread.join();wallpaper.drain();
    }
    assert(!nativeLive());
    ioLogCapture=nullptr;workerLogCapture=nullptr;native.copyNoShow=false;native.routeTokens=false;
  }
  std::puts("Aerial share (f) PASS: headroom leaves both decoders running, slot and prepare pressure park one, allocation failure parks none");

  // (g) A +dec while the encoder's park is in flight: the holder carries retireWanted and is still draining its current picture. A
  //     decoder on its way out is not a healthy one to open beside: the refusal stands, and the park finds only what it parked.
  {
    Limit limit(4);native.reset();native.direct=true;native.plan=0;native.submitLimit=1000;
    IOMemoryDescriptor::inOut=0;
    encoderReserveModel=modelReserve;encoderCloseModel=modelClose;
    encoderPrepareModel=[](uint32_t,const pianovideo::enc::Settings *,uint32_t,uint32_t){
      return nativeLive()?pianovideo::native::AdmissionCapacity:0;
    };
    Harness wallpaper(false);nameClient(wallpaper,"WallpaperAerials");wallpaper.syncOriginals=true;
    std::vector<std::string> log,workerLog;ioLogCapture=&log;workerLogCapture=&workerLog;
    const auto parkedAerial=gVt.encoderParkedAerial,busyRefused=gVt.encoderBusyRefused,secondAdmits=gVt.secondAdmits,refusedBusy=gVt.refusedBusy;
    assert(!wallpaper.createDecoder(cc("hvc1"))&&status(wallpaper)==0);
    Session *holder=wallpaper.session();
    assert(!wallpaper.startAvc(3840,2160,aerial.hvcc.data(),hvccBytes,true)&&status(wallpaper)==0&&holder->started);
    auto *surface=new TestSurface(3840,2160);surface->tenBit=true;wallpaper.serve(surface);
    {std::lock_guard<std::mutex> l(lookup.mutex);lookup.entered=false;lookup.proceed=false;lookup.locked=false;
     lookup.held=lookup.released=lookup.locks=lookup.unlocks=0;}
    clearQueue(wallpaper);
    assert(!wallpaper.submitLargeFrame(holder->uuid,wallpaper.token(1),1,au,9));
    until([&]{return queued(wallpaper,cc("Dbuf"),false)==1;},[]{});
    assert(one(wallpaper)&&wallpaper.dbufs==1);   // the guest answers: the worker fetches the destination and waits in the surface lookup
    {std::unique_lock<std::mutex> l(lookup.mutex);assert(lookup.cv.wait_for(l,std::chrono::seconds(3),[]{return lookup.entered;}));}
    std::atomic<int> reserved{999};uint32_t sid=0;
    std::thread encoder([&]{reserved=startEncoder(sid);});
    until([&]{IOLockLock(holder->lock);const bool wanted=holder->retireWanted;IOLockUnlock(holder->lock);return wanted;},[]{});
    assert(holder->workerRunning&&!holder->stopping&&!holder->firstError&&nativeLive()==1);
    clearQueue(wallpaper);
    assert(!plusDec(wallpaper,67,7)&&status(wallpaper)==kUnsupported);
    assert(liveSessions(wallpaper.client)==1&&wallpaper.session()==holder&&!wallpaper.client->live[1]&&
           gVt.secondAdmits==secondAdmits&&gVt.refusedBusy==refusedBusy+1);
    assert(logged(log,"refused beside live aerials session "+std::to_string(holder->native)+": status -12910")==1&&
           logged(log,"admitted beside a live decoder")==0);
    {std::lock_guard<std::mutex> l(lookup.mutex);lookup.proceed=true;lookup.cv.notify_all();}
    until([&]{return wallpaper.images>=1;},[&]{one(wallpaper);});
    encoder.join();wallpaper.drain();
    assert(reserved==0&&gVt.encoderHeld==1&&gVt.encoderParkedAerial==parkedAerial+1&&gVt.encoderBusyRefused==busyRefused);
    wallpaper.workerThread.join();
    assert(!nativeLive()&&holder->parked&&!holder->workerRunning&&!holder->native&&wallpaper.images==1&&wallpaper.pending==0&&
           wallpaper.admissions==1&&holder->directPictures==1);
    assert(!closeEncoderLease(sid));
    wallpaper.requestType(cc("-dec"),330);wallpaper.drain();
    assert(!wallpaper.client->live[0]&&!wallpaper.client->parked[0]&&!gVt.encoderHeld);
    ioLogCapture=nullptr;workerLogCapture=nullptr;
    std::puts("Aerial share (g) PASS: a +dec while the encoder's park is draining the holder is refused -12910; the encoder still takes the core");
  }

  // (h) The other unhealthy shapes, each with the worker still busy (its picture parked in the surface lookup: the decoder is
  //     started, its worker running, not stopping yet). A decoder being invalidated (its dinv is answered by the worker after
  //     this picture) and a decoder with a recorded error are not healthy either: the +dec is refused and nothing opens beside.
  for(int shape=0;shape<2;++shape){
    Limit limit(4);native.reset();native.direct=true;native.plan=0;native.submitLimit=1000;
    IOMemoryDescriptor::inOut=0;
    Harness wallpaper(false);nameClient(wallpaper,"WallpaperAerials");wallpaper.syncOriginals=true;
    std::vector<std::string> log;ioLogCapture=&log;
    const auto secondAdmits=gVt.secondAdmits,refusedBusy=gVt.refusedBusy;
    assert(!wallpaper.createDecoder(cc("hvc1"))&&status(wallpaper)==0);
    Session *holder=wallpaper.session();
    assert(!wallpaper.startAvc(3840,2160,aerial.hvcc.data(),hvccBytes,true)&&status(wallpaper)==0&&holder->started);
    auto *surface=new TestSurface(3840,2160);surface->tenBit=true;wallpaper.serve(surface);
    {std::lock_guard<std::mutex> l(lookup.mutex);lookup.entered=false;lookup.proceed=false;lookup.locked=false;
     lookup.held=lookup.released=lookup.locks=lookup.unlocks=0;}
    clearQueue(wallpaper);
    assert(!wallpaper.submitLargeFrame(holder->uuid,wallpaper.token(1),1,au,9));
    until([&]{return queued(wallpaper,cc("Dbuf"),false)==1;},[]{});
    assert(one(wallpaper)&&wallpaper.dbufs==1);   // the guest answers: the worker fetches the destination and waits in the lookup
    {std::unique_lock<std::mutex> l(lookup.mutex);assert(lookup.cv.wait_for(l,std::chrono::seconds(3),[]{return lookup.entered;}));}
    if(!shape){   // the dinv: the worker answers it once its current picture is settled
      wallpaper.invalidating=true;wallpaper.allowEmpty=false;
      assert(!sendTo(wallpaper,holder->uuid,cc("dinv"),340));
      IOLockLock(holder->lock);
      assert(holder->started&&holder->workerRunning&&holder->invalidating&&holder->stopping&&!holder->firstError&&!holder->retireWanted);
      IOLockUnlock(holder->lock);
    }else{        // an error recorded from another thread while the worker is busy with its picture
      IOLockLock(holder->lock);holder->firstError=kDecodeError;IOLockUnlock(holder->lock);
      IOLockLock(holder->lock);
      assert(holder->started&&holder->workerRunning&&!holder->stopping&&!holder->invalidating&&holder->firstError);
      IOLockUnlock(holder->lock);
    }
    clearQueue(wallpaper);
    assert(!plusDec(wallpaper,69+shape,7+shape)&&status(wallpaper)==kUnsupported);
    assert(liveSessions(wallpaper.client)==1&&wallpaper.session()==holder&&!wallpaper.client->live[1]&&gVt.secondAdmits==secondAdmits&&
           gVt.refusedBusy==refusedBusy+1&&nativeLive()==1);
    assert(logged(log,"refused beside live aerials session "+std::to_string(holder->native)+": status -12910")==1&&
           logged(log,"admitted beside a live decoder")==0);
    wallpaper.invalidating=true;   // the picture ends as a terminal disposition on both shapes
    {std::lock_guard<std::mutex> l(lookup.mutex);lookup.proceed=true;lookup.cv.notify_all();}
    while(!wallpaper.originalErrors)wallpaper.pump();
    wallpaper.workerThread.join();wallpaper.drain();
    // The picture never reached the hardware: its synchronous original gets one error Demt and then its error reply.
    assert(!holder->workerRunning&&!nativeLive()&&native.closes==1&&wallpaper.errors==1&&wallpaper.originalErrors==1&&
           wallpaper.images==0&&wallpaper.empties==0&&wallpaper.pending==0&&wallpaper.dinvReplies==unsigned(shape==0));
    wallpaper.requestType(cc("-dec"),342);wallpaper.drain();
    assert(!wallpaper.client->live[0]&&!wallpaper.client->live[1]&&!wallpaper.client->parked[0]);
    ioLogCapture=nullptr;
  }
  std::puts("Aerial share (h) PASS: an aerials decoder being invalidated, or with a recorded error, is not healthy: the second +dec "
    "is refused -12910 while its worker is still busy");

  // (i) The late second session during the encoder's park (the review's P1): A is healthy and busy with a picture, B's +dec is
  //     admitted beside it, the encoder starts its park (A is marked retireWanted; B is no holder yet), and only then does B's
  //     dsta open its native session. B keeps running until A closes and the encoder has tried prepare again.
  {
    Limit limit(4);native.reset();native.direct=true;native.plan=0;native.submitLimit=1000;
    IOMemoryDescriptor::inOut=0;
    encoderReserveModel=modelReserve;encoderCloseModel=modelClose;
    encoderPrepareModel=[](uint32_t,const pianovideo::enc::Settings *,uint32_t,uint32_t){
      return nativeLive()?pianovideo::native::AdmissionCapacity:0;
    };
    Harness wallpaper(false);nameClient(wallpaper,"WallpaperAerials");wallpaper.syncOriginals=true;wallpaper.twoLive=true;
    std::vector<std::string> log,workerLog;ioLogCapture=&log;workerLogCapture=&workerLog;
    const auto parkedAerial=gVt.encoderParkedAerial,busyRefused=gVt.encoderBusyRefused,secondAdmits=gVt.secondAdmits;
    assert(!wallpaper.createDecoder(cc("hvc1"))&&status(wallpaper)==0);
    Session *holder=wallpaper.session();
    assert(!wallpaper.startAvc(3840,2160,aerial.hvcc.data(),hvccBytes,true)&&status(wallpaper)==0&&holder->started);
    auto *surface=new TestSurface(3840,2160);surface->tenBit=true;wallpaper.serve(surface);
    {std::lock_guard<std::mutex> l(lookup.mutex);lookup.entered=false;lookup.proceed=false;lookup.locked=false;
     lookup.held=lookup.released=lookup.locks=lookup.unlocks=0;}
    clearQueue(wallpaper);
    assert(!wallpaper.submitLargeFrame(holder->uuid,wallpaper.token(1),1,au,9));
    until([&]{return queued(wallpaper,cc("Dbuf"),false)==1;},[]{});
    assert(one(wallpaper)&&wallpaper.dbufs==1);   // A's worker waits in the surface lookup with its picture
    {std::unique_lock<std::mutex> l(lookup.mutex);assert(lookup.cv.wait_for(l,std::chrono::seconds(3),[]{return lookup.entered;}));}
    // B's +dec is admitted beside the healthy A: B is a live decoder of the client but holds no native session yet.
    clearQueue(wallpaper);
    assert(!plusDec(wallpaper,71,8)&&status(wallpaper)==0);
    Session *late=wallpaper.client->live[1];
    assert(late&&late!=holder&&!late->started&&gVt.secondAdmits==secondAdmits+1&&nativeLive()==1&&!holder->retireWanted);
    std::atomic<int> reserved{999};uint32_t sid=0;
    std::thread encoder([&]{reserved=startEncoder(sid);});
    until([&]{IOLockLock(holder->lock);const bool wanted=holder->retireWanted;IOLockUnlock(holder->lock);return wanted;},[]{});
    assert(nativeLive()==1&&!late->retireWanted&&!late->started);   // the park saw only A
    // B's dsta now, during the park's wait: its native session is registered and its worker starts.
    auto *const capture=workerLogCapture;workerLogCapture=nullptr;
    wallpaper.joinTarget=&wallpaper.secondWorker;
    assert(!wallpaper.startAvc(3840,2160,aerial.hvcc.data(),hvccBytes,true,cc("dsta"),late->uuid));
    wallpaper.joinTarget=&wallpaper.workerThread;workerLogCapture=capture;
    assert(late->started);
    clearQueue(wallpaper);   // B's Dpba attributes and dsta reply (A's picture has produced nothing yet)
    assert(!late->retireWanted);
    {std::lock_guard<std::mutex> l(lookup.mutex);lookup.proceed=true;lookup.cv.notify_all();}
    until([&]{return wallpaper.images>=1;},[&]{one(wallpaper);});
    encoder.join();
    assert(reserved==0&&gVt.encoderHeld==1&&gVt.encoderParkedAerial==parkedAerial+2&&gVt.encoderBusyRefused==busyRefused);
    wallpaper.workerThread.join();wallpaper.secondWorker.join();wallpaper.drain();
    assert(!nativeLive()&&holder->parked&&late->parked&&late->retireWanted&&!holder->native&&!late->native);
    assert(!closeEncoderLease(sid));
    wallpaper.requestType(cc("-dec"),350);wallpaper.drain();
    ioLogCapture=nullptr;workerLogCapture=nullptr;
    std::puts("Aerial share (i) PASS: a late aerials session is retired only after another capacity refusal");
  }

  // (j) A third aerials decoder beside two healthy ones (pad1 2026-12-13 22:13:55-22:14:49: 35 +dec answered -12910 under the
  //     two-decoder count and the switch-in aerial decoded in software for minutes). With a free client slot, a native session
  //     to spare and every live decoder healthy, a third and every further +dec is admitted: each opens its own native session
  //     under the modelled load check (three 4K30 rows: MBPF 97200/278528, MBPS 2916000/7776000), all decode and each closes
  //     alone. The bounds stand: beside one unhealthy decoder the refusal is -12910 as before; at the native limit the next
  //     +dec is refused and nothing is retired; through the client's 16 slots with the limit at 16, and the 17th refused.
  {
    Limit limit(4);native.reset();native.submitLimit=1000;native.copyNoShow=true;native.routeTokens=true;native.loadAdmission=true;
    Harness wallpaper(false);nameClient(wallpaper,"WallpaperAerials");
    wallpaper.allowEmpty=wallpaper.syncOriginals=wallpaper.twoLive=true;
    std::vector<std::string> log;ioLogCapture=&log;   // the workers log nowhere: sixteen never share one vector
    const auto before=stateTail();
    const auto handoffs=gVt.handoffs,parked=gVt.parked,retired2=gVt.retired2nd,retired=gVt.retired,busy=gVt.nativeBusy,
      refusedBusy=gVt.refusedBusy,pending=gVt.leasePending;
    const auto workerExit=[&](Session *s){   // a detached worker: its exit is awaited under its session lock, not joined
      until([&]{IOLockLock(s->lock);const bool running=s->workerRunning;IOLockUnlock(s->lock);return !running;},[]{});
    };
    const unsigned assetBytes=unsigned(asset.hvcc.size());
    auto [first,second]=startPair(wallpaper,asset,log);
    // The third +dec beside the healthy pair: admitted, nothing retired, parked or handed off, and it names the first decoder.
    clearQueue(wallpaper);
    assert(!plusDec(wallpaper,72,9));
    assert(status(wallpaper)==0&&queued(wallpaper,cc("+dec"),true)==1);
    Session *third=wallpaper.client->live[2];
    assert(third&&third!=first&&third!=second&&liveSessions(wallpaper.client)==3&&wallpaper.session()==first&&!third->started&&
           !third->workerRunning&&third->besideNative==first->native&&!first->retireWanted&&!second->retireWanted&&!first->successor&&
           !second->successor&&nativeLive()==2&&gVt.secondAdmits==before.admits+2&&gVt.refusedBusy==refusedBusy&&gVt.handoffs==handoffs&&
           gVt.parked==parked&&gVt.retired2nd==retired2&&gVt.retired==retired&&gVt.nativeBusy==busy&&gVt.leasePending==pending);
    assert(logged(log,"PianoVideoVT row66 v4: +dec pid 1 admitted beside a live decoder (live 3, client limit 16, native limit 4): "
                     "both decode in hardware, each closes alone\n")==1&&logged(log,"refused beside live aerials session")==0);
    // It starts on a third native session: the modelled load check admits the three rows, and one admission line names it
    // beside the first decoder.
    wallpaper.joinTarget=&wallpaper.extraWorker[0];
    assert(!wallpaper.startAvc(3840,2160,asset.hvcc.data(),assetBytes,true,cc("dsta"),third->uuid)&&status(wallpaper)==0);
    wallpaper.joinTarget=&wallpaper.workerThread;
    clearQueue(wallpaper);
    assert(third->started&&third->workerRunning&&third->syncCompletion&&first->workerRunning&&second->workerRunning&&
           first->native!=second->native&&second->native!=third->native&&first->native!=third->native&&nativeLive()==3&&
           native.opens==3&&native.prepares==3&&!native.refusedLoad&&!third->besideNative&&gVt.nativeBusy==busy&&stateTail().live==3);
    uint64_t mbpf=0,mbps=0;
    for(const Session *s:{first,second,third}){mbpf+=pianovideo::codec::sessionMbpf(s->config);mbps+=pianovideo::codec::sessionMbps(s->config);}
    assert(mbpf==97200&&mbps==2916000&&!(mbpf>pianovideo::codec::kCoreMbpf||mbps>pianovideo::codec::kCoreMbps));
    assert(logged(log,"PianoVideoVT row66 share: aerials pid 1: session "+std::to_string(third->native)+
                   " beside healthy aerials session "+std::to_string(first->native)+"; second-session-admits "+std::to_string(gVt.secondAdmits)+
                   ", both decode in hardware, each closes alone\n")==1);
    // All three decode: one picture each per round, each returned to the session that submitted it.
    for(unsigned round=1;round<=2;++round){
      assert(!wallpaper.submitLargeFrame(first->uuid,wallpaper.token(10+round),10+round,assetAu,9));
      assert(!wallpaper.submitLargeFrame(second->uuid,wallpaper.token(20+round),20+round,assetAu,9));
      assert(!wallpaper.submitLargeFrame(third->uuid,wallpaper.token(30+round),30+round,assetAu,9));
      until([&]{return wallpaper.empties>=3*round&&wallpaper.admissions>=3*round;},[&]{one(wallpaper);});
      assert(native.submits==3*round&&native.releases==3*round&&!native.loans&&wallpaper.pending==0&&nativeLive()==3);
    }
    // Beside an unhealthy decoder the refusal stands: the third's dinv is answered and its -dec is not sent yet (its worker is
    // gone, the decoder still live), so the next +dec is -12910 and nothing opens, retires or is handed off.
    wallpaper.invalidating=true;wallpaper.allowEmpty=false;
    assert(!sendTo(wallpaper,third->uuid,cc("dinv"),410));
    until([&]{return wallpaper.dinvReplies==1;},[&]{one(wallpaper);});
    wallpaper.extraWorker[0].join();wallpaper.drain();
    assert(wallpaper.dinvStatus==0&&nativeLive()==2&&native.closes==1&&liveSessions(wallpaper.client)==3&&
           wallpaper.client->live[2]==third&&first->workerRunning&&second->workerRunning);
    const unsigned dinv0=wallpaper.dinvReplies;
    clearQueue(wallpaper);
    assert(!plusDec(wallpaper,73,10)&&status(wallpaper)==kUnsupported);
    assert(liveSessions(wallpaper.client)==3&&wallpaper.client->live[2]==third&&gVt.refusedBusy==refusedBusy+1&&
           gVt.secondAdmits==before.admits+2&&gVt.handoffs==handoffs&&gVt.parked==parked&&gVt.nativeBusy==busy);
    assert(logged(log,"refused beside live aerials session "+std::to_string(first->native)+": status -12910")==1&&
           logged(log,"row66 v4: +dec pid 1 refused")==0);
    // ... and after -dec the next +dec is admitted again: the third slot on a third native session.
    wallpaper.invalidating=false;wallpaper.allowEmpty=true;
    assert(!sendTo(wallpaper,third->uuid,cc("-dec"),411));
    wallpaper.drain();
    assert(liveSessions(wallpaper.client)==2&&wallpaper.client->live[1]==second);
    clearQueue(wallpaper);
    assert(!plusDec(wallpaper,74,11)&&status(wallpaper)==0&&liveSessions(wallpaper.client)==3);
    third=wallpaper.client->live[2];
    assert(third&&third->besideNative==first->native&&!third->started&&gVt.refusedBusy==refusedBusy+1&&gVt.secondAdmits==before.admits+3);
    wallpaper.joinTarget=&wallpaper.extraWorker[0];
    assert(!wallpaper.startAvc(3840,2160,asset.hvcc.data(),assetBytes,true,cc("dsta"),third->uuid)&&status(wallpaper)==0);
    wallpaper.joinTarget=&wallpaper.workerThread;
    clearQueue(wallpaper);
    assert(third->started&&third->workerRunning&&nativeLive()==3&&native.opens==4&&!native.refusedLoad);
    // The fourth under Limit(4): admitted on the fourth native session. The fifth finds no session to spare and is refused
    // beside four healthy decoders: nothing is retired and the native layer is not asked.
    clearQueue(wallpaper);
    assert(!plusDec(wallpaper,75,12)&&status(wallpaper)==0&&liveSessions(wallpaper.client)==4);
    Session *fourth=wallpaper.client->live[3];
    assert(fourth&&fourth->besideNative==first->native&&!fourth->started&&gVt.secondAdmits==before.admits+4);
    assert(logged(log,"PianoVideoVT row66 v4: +dec pid 1 admitted beside a live decoder (live 4, client limit 16, native limit 4): "
                     "both decode in hardware, each closes alone\n")==1);
    wallpaper.joinTarget=&wallpaper.extraWorker[1];
    assert(!wallpaper.startAvc(3840,2160,asset.hvcc.data(),assetBytes,true,cc("dsta"),fourth->uuid)&&status(wallpaper)==0);
    wallpaper.joinTarget=&wallpaper.workerThread;
    clearQueue(wallpaper);
    assert(fourth->started&&fourth->workerRunning&&nativeLive()==4&&native.opens==5&&native.prepares==5&&!native.refusedLoad&&stateTail().live==4);
    const unsigned asks=native.openAsks;
    clearQueue(wallpaper);
    assert(!plusDec(wallpaper,76,13)&&status(wallpaper)==kUnsupported);
    assert(liveSessions(wallpaper.client)==4&&native.openAsks==asks&&gVt.refusedBusy==refusedBusy+2&&gVt.secondAdmits==before.admits+4&&
           gVt.handoffs==handoffs&&gVt.parked==parked&&gVt.retired==retired&&gVt.nativeBusy==busy);
    assert(logged(log,"refused beside live aerials session "+std::to_string(first->native)+": status -12910")==2);
    // The limit back at the core's 16 slots. The fifth to the eighth start: eight 4K30 sessions land exactly on both budgets
    // (loadRefusalTests' first row). The ninth +dec is admitted too (a free client slot, a spare native session, eight healthy
    // decoders: +dec asks no load question) and closes unstarted; its dsta is the native layer's to refuse by MBPF ((k)).
    nativeSessionLimit=pianovideo::stream::kMaxNativeSessions;
    wallpaper.joinTarget=nullptr;   // the workers past the fourth run detached
    Session *live[pianovideo::stream::kMaxNativeSessions]={first,second,third,fourth};
    for(unsigned n=4;n<8;++n){
      clearQueue(wallpaper);
      assert(!plusDec(wallpaper,80+n,40+uint64_t(n)));
      assert(status(wallpaper)==0&&liveSessions(wallpaper.client)==n+1);
      live[n]=wallpaper.client->live[n];
      assert(live[n]&&live[n]->besideNative==first->native&&!live[n]->started&&gVt.secondAdmits==before.admits+1+n);
      assert(!wallpaper.startAvc(3840,2160,asset.hvcc.data(),assetBytes,true,cc("dsta"),live[n]->uuid)&&status(wallpaper)==0);
      assert(live[n]->started&&live[n]->workerRunning&&nativeLive()==n+1&&native.opens==n+2&&!native.refusedLoad);
    }
    mbpf=mbps=0;
    for(unsigned n=0;n<8;++n){mbpf+=pianovideo::codec::sessionMbpf(live[n]->config);mbps+=pianovideo::codec::sessionMbps(live[n]->config);}
    assert(mbpf==259200&&mbps==7776000&&mbpf+pianovideo::codec::sessionMbpf(third->config)>pianovideo::codec::kCoreMbpf&&
           stateTail().live==8);   // the ninth 4K30 crosses MBPF: what the kernel's prepare would refuse
    clearQueue(wallpaper);
    assert(!plusDec(wallpaper,77,47)&&status(wallpaper)==0&&liveSessions(wallpaper.client)==9);
    assert(wallpaper.client->live[8]&&wallpaper.client->live[8]->besideNative==first->native&&!wallpaper.client->live[8]->started&&
           gVt.secondAdmits==before.admits+9&&gVt.refusedBusy==refusedBusy+2&&nativeLive()==8&&native.openAsks==9);
    assert(!sendTo(wallpaper,wallpaper.client->live[8]->uuid,cc("-dec"),412));
    wallpaper.drain();
    assert(liveSessions(wallpaper.client)==8&&!wallpaper.client->live[8]);
    // The client slot bound. A ninth 4K30 session would cross the core's MBPF (the kernel refuses its dsta), so the model's
    // load check is off for this part alone and the native layer admits as in multi-session (vi): the ninth to the sixteenth
    // start, and the seventeenth meets the client's 16 slots and is refused the same way.
    native.loadAdmission=false;
    for(unsigned n=8;n<pianovideo::stream::kMaxNativeSessions;++n){
      clearQueue(wallpaper);
      assert(!plusDec(wallpaper,80+n,40+uint64_t(n)));
      assert(status(wallpaper)==0&&liveSessions(wallpaper.client)==n+1);
      live[n]=wallpaper.client->live[n];
      assert(live[n]&&live[n]->besideNative==first->native&&!live[n]->started&&gVt.secondAdmits==before.admits+2+n);
      assert(!wallpaper.startAvc(3840,2160,asset.hvcc.data(),assetBytes,true,cc("dsta"),live[n]->uuid)&&status(wallpaper)==0);
      assert(live[n]->started&&live[n]->workerRunning&&nativeLive()==n+1&&native.opens==n+2);
    }
    assert(liveSessions(wallpaper.client)==pianovideo::stream::kMaxNativeSessions&&nativeLive()==pianovideo::stream::kMaxNativeSessions&&
           stateTail().live==pianovideo::stream::kMaxNativeSessions&&stateTail().high>=pianovideo::stream::kMaxNativeSessions);
    clearQueue(wallpaper);
    assert(!plusDec(wallpaper,99,60)&&status(wallpaper)==kUnsupported);
    assert(liveSessions(wallpaper.client)==pianovideo::stream::kMaxNativeSessions&&wallpaper.client->live[15]==live[15]&&
           gVt.refusedBusy==refusedBusy+3&&gVt.secondAdmits==before.admits+17&&gVt.handoffs==handoffs&&gVt.parked==parked&&gVt.nativeBusy==busy);
    assert(logged(log,"refused beside live aerials session "+std::to_string(first->native)+": status -12910")==3);
    // Each closes alone, first slot first: the compaction keeps live[0] the live one throughout.
    for(unsigned n=0;n<pianovideo::stream::kMaxNativeSessions;++n){
      wallpaper.invalidating=true;
      assert(!sendTo(wallpaper,live[n]->uuid,cc("dinv"),420+uint64_t(n)));
      until([&]{return wallpaper.dinvReplies==dinv0+n+1;},[&]{one(wallpaper);});
      if(n==0)wallpaper.workerThread.join();else if(n==1)wallpaper.secondWorker.join();
      else if(n<4)wallpaper.extraWorker[n-2].join();
      else workerExit(live[n]);
      wallpaper.drain();
      assert(wallpaper.dinvStatus==0&&nativeLive()==15-n&&native.closes==n+2&&liveSessions(wallpaper.client)==16-n);   // -dec frees its slot
      wallpaper.invalidating=false;
      assert(!sendTo(wallpaper,live[n]->uuid,cc("-dec"),440+uint64_t(n)));
      wallpaper.drain();
      assert(!wallpaper.client->live[15-n]&&wallpaper.session()==(n<15?live[n+1]:nullptr));
    }
    assert(!nativeReservation()&&!wallpaper.client->parked[0]&&gVt.leasePending==pending&&gVt.retired==retired&&gVt.retired2nd==retired2);
    ioLogCapture=nullptr;native.copyNoShow=false;native.routeTokens=false;
    std::puts("Aerial share (j) PASS: a third and every further aerials +dec beside healthy decoders is admitted (third and fourth "
      "native sessions, three decode; through the 16 client slots); beside an unhealthy decoder, at the native limit and at the 16th "
      "slot the refusal stands and nothing is retired; each closes alone");
  }

  // (k) The native MBPF/MBPS guard still decides what starts. Beside two healthy 4K30 sessions a third +dec is admitted, but its
  //     dsta declares the 240 fps clock (one such session is the whole MBPS budget: 972000 + 972000 + 7776000 > 7776000), so the
  //     modelled load check (the kernel's own test on the exact helpers) refuses its prepare: lease-pending, status 0, no
  //     hardware session, the two healthy decoders untouched. It asks again only after a holder is released, refused once more,
  //     and starts when both have closed (7776000 lands exactly on the budget).
  {
    Limit limit(4);native.reset();native.submitLimit=1000;native.copyNoShow=true;native.routeTokens=true;native.loadAdmission=true;
    Harness wallpaper(false);nameClient(wallpaper,"WallpaperAerials");
    wallpaper.allowEmpty=wallpaper.syncOriginals=wallpaper.twoLive=true;
    std::vector<std::string> log;ioLogCapture=&log;
    const auto pending=gVt.leasePending,busy=gVt.nativeBusy,handoffs=gVt.handoffs,parked=gVt.parked,reasks=gVt.arenaRefusalReasks,
      prepareFailed=gVt.prepareFailed,refusedBusy=gVt.refusedBusy;
    auto [first,second]=startPair(wallpaper,asset,log);
    clearQueue(wallpaper);
    assert(!plusDec(wallpaper,78,14)&&status(wallpaper)==0&&liveSessions(wallpaper.client)==3);
    Session *third=wallpaper.client->live[2];
    assert(third&&third->besideNative==first->native&&!third->started&&gVt.refusedBusy==refusedBusy);
    const unsigned asks=native.openAsks;
    wallpaper.joinTarget=nullptr;   // no worker may start here; one that did would run detached
    const int rc=wallpaper.startAvc(3840,2160,aerial.hvcc.data(),hvccBytes,true,cc("dsta"),third->uuid);
    wallpaper.joinTarget=&wallpaper.workerThread;
    assert(!rc&&status(wallpaper)==0);
    clearQueue(wallpaper);
    assert(native.refusedLoad==1&&gVt.prepareFailed==prepareFailed+1&&native.openAsks==asks+1&&third->leasePending&&third->arenaRefused&&
           !third->started&&!third->workerRunning&&nativeLive()==2&&gVt.leasePending==pending+1&&gVt.handoffs==handoffs&&gVt.parked==parked&&
           gVt.nativeBusy==busy&&!first->retireWanted&&!second->retireWanted&&first->workerRunning&&second->workerRunning);
    assert(pianovideo::codec::sessionMbps(third->config)==7776000ull&&972000ull+972000ull+7776000ull>pianovideo::codec::kCoreMbps);
    assert(logged(log,"admitted lease-pending after arena refusal; status 0, software-decode 0\n")==1&&
           logged(log,"refused beside live aerials session")==0&&logged(log,"deferred behind aerials session")==0);
    // Its pictures ask nothing until a holder is released.
    clearQueue(wallpaper);
    assert(wallpaper.submitLargeFrame(third->uuid,wallpaper.token(41),41,au,9)==kBadState&&native.openAsks==asks+1&&gVt.arenaRefusalReasks==reasks);
    // The second closes alone: the next picture asks once more, and the load check refuses it again (972000 + 7776000).
    wallpaper.invalidating=true;wallpaper.allowEmpty=false;dropType(wallpaper,cc("Dpba"));
    assert(!sendTo(wallpaper,second->uuid,cc("dinv"),450));
    until([&]{return wallpaper.dinvReplies==1;},[&]{one(wallpaper);});
    wallpaper.secondWorker.join();wallpaper.drain();
    assert(wallpaper.dinvStatus==0&&nativeLive()==1&&native.closes==2);
    assert(!sendTo(wallpaper,second->uuid,cc("-dec"),451));
    wallpaper.drain();
    assert(liveSessions(wallpaper.client)==2&&wallpaper.client->live[0]==first&&wallpaper.client->live[1]==third);
    clearQueue(wallpaper);
    assert(wallpaper.submitLargeFrame(third->uuid,wallpaper.token(42),42,au,9)==kBadState);
    assert(native.openAsks==asks+2&&native.refusedLoad==2&&gVt.arenaRefusalReasks==reasks+1&&gVt.prepareFailed==prepareFailed+2&&
           third->leasePending&&!third->started&&nativeLive()==1&&gVt.handoffs==handoffs&&gVt.parked==parked);
    // The first closes alone: alone, the 240 fps session is exactly the budget, and the next picture starts it.
    wallpaper.invalidating=true;wallpaper.allowEmpty=false;dropType(wallpaper,cc("Dpba"));
    assert(!sendTo(wallpaper,first->uuid,cc("dinv"),452));
    until([&]{return wallpaper.dinvReplies==2;},[&]{one(wallpaper);});
    wallpaper.workerThread.join();wallpaper.drain();
    assert(wallpaper.dinvStatus==0&&nativeLive()==0&&native.closes==4);
    assert(!sendTo(wallpaper,first->uuid,cc("-dec"),453));
    wallpaper.drain();
    assert(liveSessions(wallpaper.client)==1&&wallpaper.client->live[0]==third);
    clearQueue(wallpaper);
    assert(!kernelThreadJoinTarget);kernelThreadJoinTarget=&wallpaper.workerThread;
    const int resumed=wallpaper.submitLargeFrame(third->uuid,wallpaper.token(43),43,au,9);
    kernelThreadJoinTarget=nullptr;assert(!resumed);
    assert(third->started&&third->workerRunning&&!third->leasePending&&!third->arenaRefused&&nativeLive()==1&&native.opens==5&&
           native.openAsks==asks+3&&native.refusedLoad==2&&gVt.arenaRefusalReasks==reasks+2&&gVt.handoffs==handoffs&&gVt.parked==parked);
    // The started decoder decodes its picture (a no-output one: completed once, no destination), then closes alone.
    dropType(wallpaper,cc("Dpba"));wallpaper.invalidating=false;wallpaper.target=true;wallpaper.allowEmpty=true;
    until([&]{return wallpaper.empties>=1&&wallpaper.admissions>=1;},[&]{one(wallpaper);});
    assert(!wallpaper.pending&&!wallpaper.originalErrors&&native.submits==1&&nativeLive()==1);
    wallpaper.invalidating=true;
    assert(!sendTo(wallpaper,third->uuid,cc("dinv"),454));
    until([&]{return wallpaper.dinvReplies==3;},[&]{one(wallpaper);});
    wallpaper.workerThread.join();wallpaper.drain();
    assert(wallpaper.dinvStatus==0&&nativeLive()==0&&native.closes==5&&!nativeReservation());
    assert(!sendTo(wallpaper,third->uuid,cc("-dec"),455));
    wallpaper.drain();
    assert(!wallpaper.client->live[0]&&!wallpaper.client->live[1]&&!wallpaper.client->parked[0]);
    ioLogCapture=nullptr;native.copyNoShow=false;native.routeTokens=false;
    std::puts("Aerial share (k) PASS: the load check refuses an over-budget third aerials dsta (lease-pending, no hardware, nothing "
      "retired) and starts it once the budget frees");
  }

  encoderReserveModel=nullptr;encoderPrepareModel=nullptr;encoderCloseModel=nullptr;
  wideHeld=false;pianovideo::decodeHevcL61=0;native.reset();
}

#include "VTGridCases.h"
#include "cadence_cases.h"
#include "full_formats_cases.h"
int main(int argc,char **argv){
  if(argc==2&&!std::strcmp(argv[1],"full-formats"))return full_formats::run();
  if(argc==2&&!std::strcmp(argv[1],"cadence")){cadence_test::run();return 0;}
  if(argc==2&&!std::strcmp(argv[1],"grid")){gridtest::suite();return 0;}
  if(argc==2&&!std::strcmp(argv[1],"grid-start")){gridtest::negotiation();return 0;}
  if(argc==2&&!std::strcmp(argv[1],"serial-direct-close")){
    serialDirectCloseCase();serialDirectCloseCase(true,true);serialDirectCloseCase(false);serialDirectCloseCase(true,true,true);return 0;
  }
  if(argc==2&&!std::strcmp(argv[1],"pool-pressure")){retainedPoolCase(false);retainedPoolCase(true);return 0;}
  if(argc==2&&!std::strcmp(argv[1],"surface-owner")){siblingSurfaceLifetimeCase();foreignSurfaceCase(false);foreignSurfaceCase(true);return 0;}
  if(argc==2&&!std::strcmp(argv[1],"quiet")){quietWorkerCase();return 0;}
  if(argc==2&&!std::strcmp(argv[1],"arena-pressure")){arenaPressureCase();return 0;}
  if(argc==4 && (!std::strcmp(argv[1],"golden") || !std::strcmp(argv[1],"golden-verbose"))){
    assert(!frameLogging());
    if(!std::strcmp(argv[1],"golden-verbose")) pianovideo::decodeQuiet=0;
    std::printf("golden quiet=%u\n",pianovideo::decodeQuiet);
    pipelineGolden(argv[2],argv[3]);
    return 0;
  }
  if(argc==2&&!std::strcmp(argv[1],"row66-second-dec-race")){aerialsSecondDecRaceCase();return 0;}
  if(argc==2&&!std::strcmp(argv[1],"row66-pending-plus-dec")){aerialsPendingPlusDecCase();return 0;}
  if(argc==2&&!std::strcmp(argv[1],"row66-retire-plus-dec")){aerialsMidRetirePlusDecCase();return 0;}
  if(argc==2&&!std::strcmp(argv[1],"row66-holder-lifetime")){holderLifetimeCase();return 0;}
  if(argc==2&&!std::strcmp(argv[1],"row66-recovered-close")){recoveredCloseHandoffCase();return 0;}
  if(argc==2&&!std::strcmp(argv[1],"row66-vmulti")){multiSessionCases();return 0;}
  if(argc==2&&!std::strcmp(argv[1],"aerial-share")){aerialShareCases();return 0;}
  if(argc==2&&!std::strcmp(argv[1],"uhd")){aerialDelivery();return 0;}
  if(argc==2&&!std::strcmp(argv[1],"narrow-direct")){narrowDirectDelivery(false);narrowDirectDelivery(true);return 0;}
  if(argc==2&&!std::strcmp(argv[1],"partial-page")){partialPageCases();return 0;}
  if(argc==2&&!std::strcmp(argv[1],"sample-pool")){samplePoolCases();epochCases();return 0;}
  if(argc==2&&!std::strcmp(argv[1],"sync-caller")){synchronousCallerCase(false);synchronousCallerCase(true);return 0;}
  if(argc==2&&!std::strcmp(argv[1],"answers")){answersSuite();return 0;}
  if(argc==2&&!std::strcmp(argv[1],"webkit")){webKitSuite();return 0;}
  if(argc==2&&!std::strcmp(argv[1],"serial")){serialSwitchCase();return 0;}
  if(argc==2){pipelineCase(argv[1]);return 0;}

  chromeVp9Default();
  cadenceAndTiming();
  cadence_test::run();
  grantAndIdentityCases();
  browserMatrix();
  avcAdvertisedLevelNotes();
  browserEnvelopeChange();
  wideStartMatrix();
  measuredSession(false);
  codedRowsSession();
  measuredSession(true);
  measuredSession(true,{vtclient::Kind::WebKitGpu,true});
  std::puts("Cadence host PASS: midstream 30-to-300 continues, prior completions, balanced loans/leases, reopen, timestamp hysteresis and 256-frame timing rollover");
  {
    native.reset();
    Harness h(false);
    assert(!h.createDecoder(cc("avc1")));
    const auto rejected = gVt.rejected;
    const avcfixture::Stream clip(3840, 2160, 51, 4, 4);
    assert(!h.startAvc(8194, 2160, clip.avcc.data(), unsigned(clip.avcc.size())));
    int32_t status = 0;
    assert(paramS32(h.messages.back().data(), uint32_t(h.messages.back().size()), cc(",err"), status) && status == kUnsupported);
    assert(gVt.rejected == rejected + 1 && !native.opens && !native.prepares);
  }
  assert(piano_video_vt_park_ms==500);   // the code default (combined13): parking is on without a boot argument
  assert(piano_video_vt_retire_wait_ms==250);   // IRIS-2SESSION (b): the drain wait is on without a sysctl write
  piano_video_vt_park_ms=0;              // the older cases below are written for the switch off; parkCases() sets it itself
  piano_video_vt_retire_wait_ms=0;       // ditto for the drain wait; retireWaitCases() sets it itself
  piano_video_vp9_native=0;              // exercise the explicit stub overrides
  piano_video_av1_native=0;
  codecMaskCases();
  vp9NativeCases();
  for (auto reason : {Vp9Trip::Measured,Vp9Trip::Duration,Vp9Trip::Workload}) wideVp9Session(reason);
  std::puts("WebKit VP9: 3 wide sessions, visible and NOSHOW attribution, optional durations and packed workload votes, drain and reopen passed");
  av1NativeCases();
  const unsigned inventoryCases=codecInventoryCases();
  emptyEncoderInventory();
  encoderOffDispatch();
  for(bool midLookup:{false,true}){Harness h;h.boundary(midLookup);h.invalidate(midLookup);h.reopen();}
  samplePoolCases();
  epochCases();
  sameUuidEpochCase();
  siblingSurfaceLifetimeCase();
  const auto abandonmentCases=abandonedDecoderCases();
  deadlineCases();
  failureCases();
  failedFinishCase();
  answersSuite();
  webKitSuite();
  foreignSurfaceCase(false);foreignSurfaceCase(true);
  retainedPoolCase(false);retainedPoolCase(true);
  serialDirectCloseCase();serialDirectCloseCase(true,true);serialDirectCloseCase(false);serialDirectCloseCase(true,true,true);
  for (auto kind : {vtclient::Kind::WebKitGpu, vtclient::Kind::ChromeGpu, vtclient::Kind::VtXpc, vtclient::Kind::Other})
    directCases({kind,kind==vtclient::Kind::WebKitGpu});
  directRunAheadCases();
  char state[3072];piano_video_vt_report(state,sizeof state);
  unsigned row=0;
  for (const char *name : {"webkit-gpu","chrome-gpu","vt-xpc","other"}) {
    const auto stats=clientStats[row++];
    char expected[128];
    std::snprintf(expected,sizeof expected,"%s admitted %llu declined %llu frames-out %llu\n",name,stats.admitted,stats.declined,stats.frames);
    assert(stats.admitted && stats.declined && stats.frames>=4 && std::strstr(state,expected));
  }
  aerialsSynchronousCase();
  aerialsBusyPlusDecCase();
  aerialsSecondDecRaceCase();
  aerialsPendingPlusDecCase();
  aerialsMidRetirePlusDecCase();
  holderLifetimeCase();
  recoveredCloseHandoffCase();
  yieldAndReturnCase();
  encoderParkCases();
  multiSessionCases();
  aerialShareCases();
  quietWorkerCase();
  for(const auto *scenario:pipelineScenarios)pipelineCase(scenario);
  serialSwitchCase();
  corruptDropCases();
  parkCases();
  retireWaitCases();
  erroredRetireCase();
  aerialsErroredRetireCase();
  au4mCases();
  ffmpegSampleCases();
  std::printf("VT cancel host PASS real-worker Dbuf wire-admission credits11 empty/full-invalidate ACK-deadline consecutive-epochs "
    "au-cap-4m; ffmpeg-shaped-dfrm no-ssiz-stia accepted-worker-submitted note-once-per-session byte-exact-refusals-kept; "
    "codec-mask stub lane mask0-unsupported mask1-vp09 mask2-av01 mask3-both counted-in-state av1-native-off-stub-declined-path-unchanged av1-native-on-native-entry-decline-bare-fds "
    "decs-inventory mask0-byte-identical mask1-vp09 mask2-av01 mask3-both encs-unchanged (%u cases); abandonment %u/%u\n",
    inventoryCases,abandonmentCases,abandonmentCases);
  assert(pianovideo::decodeHevcL61==0);
  narrowDirectDelivery(false);narrowDirectDelivery(true);
  partialPageCases();
  aerialDelivery();
  aerialCadence();
  firstPictureRecoveryCase();
  synchronousCallerCase(false);synchronousCallerCase(true);
  hevcAtBudget(true);
  hevcAtBudget(false);
  arenaPressureCase();
  unpoweredFallbackCase();
  gridtest::negotiation();
  gridtest::suite();
  return 0;
}
