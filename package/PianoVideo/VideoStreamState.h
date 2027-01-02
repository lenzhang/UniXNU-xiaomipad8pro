// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Single-writer ownership model shared by the firmware pump and host tests.
#pragma once
#include <stdint.h>
namespace pianovideo { namespace stream {
// Credits 11: the AV1 decoder's firmware minimum (11 outputs, DPB 11 always) — decode-order
// output on an 11-picture DPB deadlocks an 8-picture ledger. The staging allocation is per
// accepted frame, so AVC/HEVC/VP9 only gain headroom (their sessions never fill it).
constexpr unsigned Credits = 11, Inputs = 4, DefaultInputs = 2, Raws = 64;
// EBD frees an input slot independently of picture delivery. Four published
// AUs fit the frame credits and RAW ledger.
// The next request can reserve a credit but stays Admitting until its reply;
// selector3 must return so the earlier frames' guest replies remain routable.
constexpr unsigned PublishedWindow = 4;
// Linux iris, HW_RESPONSE_TIMEOUT_VALUE (iris_platform_common.h): how long it waits for the firmware's answer when it stops a queue.
constexpr unsigned HwResponseTimeoutMs = 1000;
enum class FinishDecision { Schedule, Failed, BadState };
inline FinishDecision finishDecision(bool started, bool invalidating, bool failed, bool running, bool stopping, bool pending) {
  // During failure the worker still owns accepted frames. A finish that
  // arrives during that cleanup joins it before it returns the saved error.
  if(!started||invalidating)return FinishDecision::BadState;
  if(running&&!pending&&(!stopping||failed))return FinishDecision::Schedule;
  if(failed)return FinishDecision::Failed;
  return FinishDecision::BadState;
}
// IRIS-LEASE (2026-11-30): the close decision for a session that ended with an error. A picture-level
// firmware error (one 0x06 per-picture event: kErrHfi = -19 as errorType 0x06000001/2/4) on a healthy
// core ends like a healthy session: the ordinary cancel + STOP/CLOSE shutdown confirms, so the lease
// returns to Idle instead of being poisoned for the boot. Any other error source (a host-side
// prepare/input error, a watchdog, SMMU fault bits, the core's own error register, an existing
// quarantine, a timeout or a system event) keeps the V9c quarantine: only quarantine poisons the lease.
inline bool leaseRecoverable(int rc,int txError,uint32_t errorType,bool ownerError,
                             bool watchdogSeen,uint32_t faultBits,bool coreError,int quarantineReason) {
  return rc==-19 && rc==txError && !ownerError && !watchdogSeen && !faultBits && !coreError && !quarantineReason &&
    (errorType==0x06000001||errorType==0x06000002||errorType==0x06000004);
}
// Synchronous requests own a deferred original reply. They can enter hardware
// before that reply; asynchronous requests still wait for publication.
enum class Phase : uint8_t { Free, Admitting, SyncQueued, Queued, Submitted, Picture, Delivering, Emitted };
enum class Visibility : uint8_t { Unknown, Mixed, HiddenOnly };
struct Completion {
  static constexpr uint64_t SyncDeadlineMs = 8000; // target PV operation timeout is 10 s
  uint64_t request=0, deadline=0;
  bool synchronous=false, emitAttempted=false, emitSent=false, acknowledged=false, replied=false, failed=false;
  void begin(uint32_t flags,uint64_t id,uint64_t now) {
    *this=Completion{};synchronous=!(flags&1);request=synchronous?id:0;
    deadline=synchronous?now+SyncDeadlineMs:0;
  }
  bool expired(uint64_t now) const {return synchronous&&!replied&&now>=deadline;}
  bool claimEmit() {if(emitAttempted||replied)return false;emitAttempted=true;return true;}
  void sent(bool ok) {emitSent=ok;if(!ok)failed=true;}
  bool needsErrorEmit() const {return !emitSent;}
  bool ack() {if(!emitSent||acknowledged||replied)return false;acknowledged=true;return true;}
  // An error reply only releases the waiting original call, behind the Demt
  // that completes the picture. Claim under the session lock before transport.
  uint64_t claimReply(bool success,uint64_t now) {
    if(!synchronous||replied||!request||(success&&(!acknowledged||failed||expired(now))))return 0;
    replied=true;if(!success)failed=true;return request;
  }
};
struct Record {
  uint64_t token = 0, serial = 0, submittedUs = 0;
  uint32_t flags = 0;
  Phase phase = Phase::Free;
  Visibility visibility = Visibility::Unknown;
  Completion completion;
};
struct Ledger {
  Record frames[Credits] = {};
  bool inputOwned[Inputs] = {}, rawHeld[Raws] = {};
  uint64_t inputToken[Inputs] = {}, rawToken[Raws] = {};
  unsigned inputUses[Inputs] = {}, rawUses[Raws] = {};
  unsigned inputLimit = DefaultInputs;
  unsigned pending = 0, highWater = 0, inputReuse = 0, rawReuse = 0, retired = 0, cancelled = 0;
  uint64_t accepted = 0, barrier = 0;
  bool draining = false, ack = false, last = false, paused = false, stopped = false;
  Record *find(uint64_t t) { for(auto &f:frames) if(f.phase!=Phase::Free && f.token==t)return &f; return nullptr; }
  unsigned published() const {
    unsigned n=0;for(const auto &f:frames)if((f.flags&1)&&f.phase!=Phase::Free&&f.phase!=Phase::Admitting)++n;return n;
  }
  Record *nextAdmission() {
    Record *next=nullptr;
    for(auto &f:frames)if(f.phase==Phase::Admitting&&(!next||f.serial<next->serial))next=&f;
    return next;
  }
  Record *nextQueued() {
    Record *next=nullptr;
    for(auto &f:frames)if((f.phase==Phase::Admitting||f.phase==Phase::Queued||f.phase==Phase::SyncQueued)&&(!next||f.serial<next->serial))next=&f;
    // A later synchronous AU cannot overtake an older held async admission.
    return next&&next->phase!=Phase::Admitting?next:nullptr;
  }
  Record *oldestSubmitted() {
    Record *oldest=nullptr;
    for(auto &f:frames)if(f.phase==Phase::Submitted&&(!oldest||f.serial<oldest->serial))oldest=&f;
    return oldest;
  }
  bool replyReady() const {return !stopped&&published()<PublishedWindow;}
  Record *accept(uint64_t t, uint32_t flags = 1, bool published = true) {
    if(stopped || draining || pending==Credits || find(t))return nullptr;
    for(auto &f:frames)if(f.phase==Phase::Free){f=Record{};f.token=t;f.serial=++accepted;f.flags=flags;f.phase=published?Phase::Queued:((flags&1)?Phase::Admitting:Phase::SyncQueued);++pending;if(pending>highWater)highWater=pending;return &f;}
    return nullptr;
  }
  bool publish(uint64_t t) {auto *f=find(t);if(!f||f->phase!=Phase::Admitting||stopped)return false;f->phase=Phase::Queued;return true;}
  int freeInput() const {
    int chosen=-1;
    for(unsigned i=0;i<inputLimit;++i)if(!inputOwned[i]&&(chosen<0||inputUses[i]<inputUses[chosen]))chosen=int(i);
    return chosen;
  }
  bool submit(uint64_t t,unsigned i) {
    Record *f=find(t);if(stopped||!f||(f->phase!=Phase::Queued&&f->phase!=Phase::SyncQueued)||i>=inputLimit||inputOwned[i])return false;
    inputOwned[i]=true;inputToken[i]=t;if(inputUses[i]++)++inputReuse;f->phase=Phase::Submitted;return true;
  }
  bool ebd(unsigned i) {if(i>=inputLimit||!inputOwned[i])return false;inputOwned[i]=false;return true;}
  const char *claimPicture(uint64_t t,unsigned i) {
    Record *f = find(t);
    if (!f) return "ledger-token-missing";
    if (f->phase != Phase::Submitted) return "ledger-token-not-submitted";
    if (i >= Raws) return "ledger-raw-index";
    if (rawHeld[i]) return "ledger-raw-held";
    f->phase=Phase::Picture;rawHeld[i]=true;rawToken[i]=t;if(rawUses[i]++)++rawReuse;
    return nullptr;
  }
  bool picture(uint64_t t,unsigned i) { return !claimPicture(t,i); }
  bool ownsRaw(unsigned i,uint64_t t) const {return i<Raws&&rawHeld[i]&&rawToken[i]==t;}
  bool release(unsigned i,uint64_t t) {
    if(!ownsRaw(i,t))return false;
    rawHeld[i]=false;return true;
  }
  bool retire(uint64_t t) {
    Record *f=find(t);if(!f)return false;f->phase=Phase::Free;--pending;++retired;return true;
  }
  bool inputsEmpty() const {for(bool x:inputOwned)if(x)return false;return true;}
  bool loansEmpty() const {for(bool x:rawHeld)if(x)return false;return true;}
  bool beginDrain() {if(stopped)return false;if(draining||paused)return true;draining=true;barrier=accepted;ack=last=false;return true;}
  bool drainReady() const {return draining&&ack&&last&&inputsEmpty();}
  bool drained() {if(!drainReady()||pending||!loansEmpty())return false;draining=false;paused=true;return true;}
  bool resume() {if(stopped||draining||pending||!paused)return false;paused=ack=last=false;return true;}
  void cancel() {stopped=true;for(auto &f:frames)if(f.phase!=Phase::Free){f.phase=Phase::Free;++cancelled;}pending=0;}
  void closed() {
    cancel();
    for(unsigned i=0;i<Inputs;++i){inputOwned[i]=false;inputToken[i]=0;}
    for(unsigned i=0;i<Raws;++i){rawHeld[i]=false;rawToken[i]=0;}
    barrier=0;draining=ack=last=paused=false;
  }
};
// One outstanding guest request per slot. The transport assigns IDs across sessions.
// No blocking wait is required to keep pumping firmware.
struct Guest {
  uint64_t request=0, deadline=0;
  uint32_t type=0;
  bool replied=false, stopped=false;
  bool begin(uint64_t id,uint32_t t,uint64_t now) {
    if(stopped||!id||!t||(type&&!replied))return false;
    request=id;type=t;deadline=now+2000;replied=false;return true;
  }
  bool matches(uint64_t id,uint32_t t) const {return !stopped&&type&&id==request&&t==type&&!replied;}
  bool reply(uint64_t id,uint32_t t) {if(!matches(id,t))return false;replied=true;return true;}
  bool expired(uint64_t now) const {return type&&!replied&&now>=deadline;}
  void clear(){request=deadline=0;type=0;replied=false;}
  void cancel(){clear();stopped=true;}
};
// Exclusivity is independent of per-picture credits. Quiesce failure is sticky.
constexpr uint32_t nextSerial(uint32_t serial) { return serial%0xffffu+1u; }
struct Owner {
  enum Phase { Idle, Reserved, Running, Closing, Poisoned } phase = Idle;
  uint32_t id=0, serial=0;
  bool owns(uint32_t s) const {return s&&s==id&&(phase==Reserved||phase==Running);}
  // The id is 0x56360000 | serial, which counts up and starts over after 0xffff. A lone Owner counts on its own; the native
  // slots below share ONE serial (idSerial) that they have moved past every id a slot still holds.
  int acquire(uint32_t *s, uint32_t *idSerial = nullptr) {
    if(!s)return -22;
    uint32_t &counter=idSerial?*idSerial:serial;
    if(phase!=Idle)return -16;
    *s=id=0x56360000u|(counter=nextSerial(counter));serial=counter;__atomic_store_n(&phase,Reserved,__ATOMIC_RELEASE);return 0;
  }
  bool start(uint32_t s) {if(!owns(s)||phase!=Reserved)return false;__atomic_store_n(&phase,Running,__ATOMIC_RELEASE);return true;}
  int closing(uint32_t s,bool loans) {if(!owns(s))return -22;if(loans)return -16;__atomic_store_n(&phase,Closing,__ATOMIC_RELEASE);return 0;}
  // DMA release proves memory safety, not a healthy device. An error here means the core is held for this boot. A session
  // whose core was stopped with proof closes without one (VideoLifecycle.h), and its slot serves the next generation.
  void closed(bool held,int error=0) {if(phase!=Closing)return;id=0;__atomic_store_n(&phase,(held||error)?Poisoned:Idle,__ATOMIC_RELEASE);}
};
// The firmware shares 16 instances between decode and encode. One serial issues fresh ids for both.
// The caller serializes the slot transitions. A poisoned slot disables new sessions for the boot.
constexpr unsigned kMaxNativeSessions = 16;
constexpr unsigned kNativeSessionLimit = 16;
enum class Kind : uint8_t { Decode, Encode };
template <class SessionOwner> struct NativeSlots {
  Owner lease[kMaxNativeSessions] = {};
  SessionOwner *owner[kMaxNativeSessions] = {};
  Kind kind[kMaxNativeSessions] = {};
  uint32_t serial = 0;
  unsigned limit = kNativeSessionLimit;
  unsigned live() const { unsigned n=0;for(const auto &s:lease)n+=s.phase!=Owner::Idle;return n; }
  bool quarantined() const {
    for(const auto &s:lease)if(__atomic_load_n(&s.phase,__ATOMIC_ACQUIRE)==Owner::Poisoned)return true;
    return false;
  }
  unsigned sessionLimit() const { return quarantined()?0:limit; }
  int find(uint32_t sid, Kind type = Kind::Decode) const {
    for(unsigned i=0;i<kMaxNativeSessions;++i)if(lease[i].owns(sid)&&kind[i]==type)return int(i);
    return -1;
  }
  // Whether any slot, of either kind and in any phase, still has the id.
  bool held(uint32_t sid) const { for(const auto &s:lease)if(s.id==sid)return true;return false; }
  SessionOwner *ownerOf(uint32_t sid) const { const int i=find(sid);return i<0?nullptr:owner[i]; }
  // -16 means every available slot is occupied.
  int acquire(uint32_t *sid, unsigned *phase, Kind type = Kind::Decode) {
    *phase=0;
    if(quarantined())return -45;
    if(!sid)return -22;
    for(const auto &s:lease)if(s.phase!=Owner::Idle){*phase=unsigned(s.phase);break;}
    if(live()>=limit)return -16;
    while(held(0x56360000u|nextSerial(serial)))serial=nextSerial(serial);
    for(unsigned i=0;i<kMaxNativeSessions;++i)if(lease[i].phase==Owner::Idle){
      const int rc=lease[i].acquire(sid,&serial);
      if(!rc)kind[i]=type;
      return rc;
    }
    return -16;
  }
  int closing(uint32_t sid, bool loans) { const int i=find(sid);return i<0?-22:lease[i].closing(sid,loans); }
  void closed(int slot, bool held, int error=0) { if(slot>=0&&slot<int(kMaxNativeSessions))lease[slot].closed(held,error); }
};
} }
