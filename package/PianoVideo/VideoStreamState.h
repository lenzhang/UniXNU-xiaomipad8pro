// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Single-writer ownership model shared by the firmware pump and host tests.
#pragma once
#include <stdint.h>
namespace pianovideo { namespace stream {
// Credits 11: the AV1 decoder's firmware minimum (11 outputs, DPB 11 always) — decode-order
// output on an 11-picture DPB deadlocks an 8-picture ledger. The staging allocation is per
// accepted frame, so AVC/HEVC/VP9 only gain headroom (their sessions never fill it).
constexpr unsigned Credits = 11, Inputs = 2, Raws = 64;
// Linux iris feeds each VB2 QBUF to firmware. EBD frees either of our two
// input DMA slots independently of picture delivery. Four published AUs fit
// the 11 frame credits and the 64-slot RAW ledger without enlarging the arena.
// The next request can reserve a credit but stays Admitting until its reply;
// selector3 must return so the earlier frames' guest replies remain routable.
constexpr unsigned PublishedWindow = 4;
enum class FinishDecision { Schedule, Failed, BadState };
inline FinishDecision finishDecision(bool started, bool invalidating, bool failed, bool running, bool stopping, bool pending) {
  // A decoder error ends native work, but the PV session still owns its error
  // until explicit invalidation. Repeated finish must report that same error.
  if(!started||invalidating)return FinishDecision::BadState;
  if(failed)return FinishDecision::Failed;
  return running&&!stopping&&!pending?FinishDecision::Schedule:FinishDecision::BadState;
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
  bool needsErrorEmit() const {return !synchronous&&!emitSent;}
  bool ack() {if(!emitSent||acknowledged||replied)return false;acknowledged=true;return true;}
  // An error reply is the sole completion owner if emission never began.
  // After a Demt was sent it only releases the waiting original call; it never
  // authorizes a second emit. Claim under the session lock before transport.
  uint64_t claimReply(bool success,uint64_t now) {
    if(!synchronous||replied||!request||(success&&(!acknowledged||failed||expired(now))))return 0;
    replied=true;if(!success)failed=true;return request;
  }
};
struct Record {
  uint64_t token = 0, serial = 0, submittedUs = 0;
  uint32_t flags = 0;
  Phase phase = Phase::Free;
  Completion completion;
};
struct Ledger {
  Record frames[Credits] = {};
  bool inputOwned[Inputs] = {}, rawHeld[Raws] = {};
  uint64_t inputToken[Inputs] = {}, rawToken[Raws] = {};
  unsigned inputUses[Inputs] = {}, rawUses[Raws] = {};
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
  bool replyReady() const {return !stopped&&published()<PublishedWindow;}
  Record *accept(uint64_t t, uint32_t flags = 1, bool published = true) {
    if(stopped || draining || pending==Credits || find(t))return nullptr;
    for(auto &f:frames)if(f.phase==Phase::Free){f=Record{};f.token=t;f.serial=++accepted;f.flags=flags;f.phase=published?Phase::Queued:((flags&1)?Phase::Admitting:Phase::SyncQueued);++pending;if(pending>highWater)highWater=pending;return &f;}
    return nullptr;
  }
  bool publish(uint64_t t) {auto *f=find(t);if(!f||f->phase!=Phase::Admitting||stopped)return false;f->phase=Phase::Queued;return true;}
  int freeInput() const {
    int chosen=-1;
    for(unsigned i=0;i<Inputs;++i)if(!inputOwned[i]&&(chosen<0||inputUses[i]<inputUses[chosen]))chosen=int(i);
    return chosen;
  }
  bool submit(uint64_t t,unsigned i) {
    Record *f=find(t);if(stopped||!f||(f->phase!=Phase::Queued&&f->phase!=Phase::SyncQueued)||i>=Inputs||inputOwned[i])return false;
    inputOwned[i]=true;inputToken[i]=t;if(inputUses[i]++)++inputReuse;f->phase=Phase::Submitted;return true;
  }
  bool ebd(unsigned i) {if(i>=Inputs||!inputOwned[i])return false;inputOwned[i]=false;return true;}
  bool picture(uint64_t t,unsigned i) {
    Record *f=find(t);if(!f||f->phase!=Phase::Submitted||i>=Raws||rawHeld[i])return false;
    f->phase=Phase::Picture;rawHeld[i]=true;rawToken[i]=t;if(rawUses[i]++)++rawReuse;return true;
  }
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
struct Owner {
  enum Phase { Idle, Reserved, Running, Closing, Poisoned } phase = Idle;
  uint32_t id=0, serial=0;
  bool owns(uint32_t s) const {return s&&s==id&&(phase==Reserved||phase==Running);}
  // The id is 0x56360000 | serial. A lone Owner counts on its own; the native slots below share ONE serial per boot
  // (idSerial), so two live sessions never draw the same id.
  int acquire(uint32_t *s, uint32_t *idSerial = nullptr) {
    if(!s)return -22;
    uint32_t &counter=idSerial?*idSerial:serial;
    if(phase!=Idle||counter==0xffff)return -16;
    *s=id=0x56360000u|++counter;serial=counter;phase=Reserved;return 0;
  }
  bool start(uint32_t s) {if(!owns(s)||phase!=Reserved)return false;phase=Running;return true;}
  int closing(uint32_t s,bool loans) {if(!owns(s))return -22;if(loans)return -16;phase=Closing;return 0;}
  // DMA release proves memory safety, not a healthy device. A failed session
  // must never bootstrap a new physical core in this boot.
  void closed(bool held,int error=0) {if(phase!=Closing)return;phase=(held||error)?Poisoned:Idle;id=0;}
};
// Native decoder slots (PianoVideo.cpp; tests/native_slots_host.cpp): kMaxNativeSessions leases and one session owner per live
// lease, every id drawn from ONE serial per boot (0x5636xxxx; the first id of a boot is 0x56360001), so sessions of different
// slots never share an id. The encoder has its own lease (encoder): exclusive with every slot. A Poisoned lease anywhere is a
// core quarantine: nothing is granted again and the effective limit reads 0. Not synchronized: the kernel serializes every
// transition under its lock. SessionOwner is the native owner type; it is opaque here.
// The sm8750 firmware's max_session_count (Linux iris_vcaps.c): the core admits every session the hardware allows,
// nothing hard-coded below it. Load (iris_drv.h mbpf/mbps) and the IOVA fit bound what actually runs.
constexpr unsigned kMaxNativeSessions = 16;
constexpr unsigned kNativeSessionLimit = 16;  // the effective limit when the core is ready; 0 under quarantine
template <class SessionOwner> struct NativeSlots {
  Owner lease[kMaxNativeSessions] = {};
  SessionOwner *owner[kMaxNativeSessions] = {};
  Owner encoder;
  uint32_t serial = 0;                   // the boot's one id serial
  unsigned limit = kNativeSessionLimit;  // the effective limit; host tests lower it to exercise the refusal
  unsigned live() const { unsigned n=0;for(const auto &s:lease)n+=s.phase!=Owner::Idle;return n; }
  bool quarantined() const {
    if(encoder.phase==Owner::Poisoned)return true;
    for(const auto &s:lease)if(s.phase==Owner::Poisoned)return true;
    return false;
  }
  unsigned sessionLimit() const { return quarantined()?0:limit; }
  // The slot whose lease owns sid, else -1; and its owner (none before prepare or after a failed close).
  int find(uint32_t sid) const { for(unsigned i=0;i<kMaxNativeSessions;++i)if(lease[i].owns(sid))return int(i);return -1; }
  SessionOwner *ownerOf(uint32_t sid) const { const int i=find(sid);return i<0?nullptr:owner[i]; }
  // Reserve the first free slot under the effective limit: 0 with its new id in *sid. -45 under quarantine; else -16 with
  // *phase the refuser's (the encoder's, else the first live slot's; Idle when the limit is reached with no live slot or the
  // serial is spent). A null sid is -22. Nothing is touched on a refusal.
  int acquire(uint32_t *sid, unsigned *phase) {
    *phase=0;
    if(quarantined())return -45;
    if(!sid)return -22;
    if(encoder.phase!=Owner::Idle){*phase=unsigned(encoder.phase);return -16;}
    for(const auto &s:lease)if(s.phase!=Owner::Idle){*phase=unsigned(s.phase);break;}
    if(live()>=limit||serial==0xffff)return -16;
    for(unsigned i=0;i<kMaxNativeSessions;++i)
      if(lease[i].phase==Owner::Idle)return lease[i].acquire(sid,&serial);
    return -16;
  }
  // The encoder's reservation: -45 under quarantine, -16 while a decoder slot is live (it holds the core) or another
  // encoder holds the lease. A null sid is -22.
  int acquireEncoder(uint32_t *sid) {
    if(quarantined())return -45;
    if(!sid)return -22;
    if(live())return -16;
    return encoder.acquire(sid,&serial);
  }
  // closing() needs the lease still Reserved or Running (find(sid) succeeds); the slot index is kept for closed().
  int closing(uint32_t sid, bool loans) { const int i=find(sid);return i<0?-22:lease[i].closing(sid,loans); }
  void closed(int slot, bool held, int error=0) { if(slot>=0&&slot<int(kMaxNativeSessions))lease[slot].closed(held,error); }
  void encoderClosed(bool held, int error=0) { encoder.closed(held,error); }
};
} }
