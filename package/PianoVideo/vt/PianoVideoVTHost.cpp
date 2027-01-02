// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro commit 3365412ecd7bfe63fd7a7c83e309a25c8bec6119
// Copyright (c) 2026 Leo Zhang.
// Native V6 endpoint of the approved UniXNU VT frontend (vt/UPSTREAM).
// Bounded AVC/HEVC sessions. Selector3 snapshots,
// validates and enqueues. The worker pumps HFI during asynchronous guest waits;
// output lookups/maps are scoped to one picture. An emitted picture retains its credit until ACK.
#ifndef PIANO_VIDEO_VT_HOST_TEST
#include <IOKit/IOLib.h>
#include <pexpert/pexpert.h>
#include <sys/proc.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOSubMemoryDescriptor.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <libkern/crypto/sha2.h>
#endif
#include "../LogLine.h"
#include "PianoVideoVTWire.h"
#include "PianoVideoVTClient.h"
#include "PianoVideoVTContract.h"
#include "PianoVideoVTSurface.h"
#include "PianoVideoVTCallerSurface.h"
#include "PianoVideoVTEncodeWire.h"
#include "PianoVideoVTSamplePool.h"
#include "../VideoEncodeDirect.h"
#include "../VideoStreamState.h"
#include "../VideoDecodeControls.h"
#include "../VideoOps.h"
using pianovideo::frameLogging;
#include "../VideoDirectAttributes.h"
using namespace vtwire;
using pianovideo::CopyReason;
using pianovideo::SamplePool;
using pianovideo::native::Frame;
namespace vtclient = pianovideo::vtclient;
namespace timing = pianovideo::timing;
namespace vtsurface = pianovideo::vtsurface;
namespace contract = pianovideo::vtcontract;
extern "C" {
volatile uint32_t droidvm_vthost_sessions, droidvm_vthost_frames_in, droidvm_vthost_frames_out, droidvm_vthost_errors;
volatile uint32_t droidvm_vthost_error_stage, droidvm_vthost_replies, droidvm_vthost_unknown, droidvm_vthost_last_unknown;
volatile int32_t droidvm_vthost_error_value;
int proc_selfpid(void);
// machdep.piano_video_vt_park (ms, default 500 = the daily behaviour since combined13, no boot argument needed; 0 = off): a started decoder session of a client that has had nothing pending for this
// long gives its native lease up when the same client creates another decoder, instead of that decoder being refused.
volatile uint32_t piano_video_vt_park_ms = 500;
volatile uint32_t piano_video_vt_pipeline = 1; // latched at decoder start
// IRIS-2SESSION (b): machdep.piano_video_retire_wait_ms (default 250; 0 = today's behaviour exactly). A client's second
// +dec gives its healthy started predecessor up to this many ms to go QUIET (nothing pending, owed or rejected, idle
// >= the floor below) before the park at piano-video-vt-park runs; on budget expiry the +dec is refused as before.
volatile uint32_t piano_video_vt_retire_wait_ms = 250;
// piano-video-codecs offers VP9 on bit 0 and AV1 on bit 1. The default
// publishes native VP9 profiles 0/2 and AV1 Main. Wide formats also require the wide codec policy.
volatile uint32_t piano_video_codecs_mask = pianovideo::kDefaultVideoCodecsMask;
// Root can select the VP9 diagnostic stub via piano-video-vp9-native=0 or the matching sysctl.
volatile uint32_t piano_video_vp9_native = pianovideo::kDefaultVp9Native;
// Root can select the AV1 diagnostic stub via piano-video-av1-native=0 or the matching sysctl.
volatile uint32_t piano_video_av1_native = pianovideo::kDefaultAv1Native;
// IRIS-LEASE: errored sessions whose native close released the lease (a picture-level error on a healthy core). Bumped by
// piano_video_native_close (PianoVideo.cpp); reported as `lease-recovered` in machdep.piano_video_vt_state.
volatile uint64_t piano_video_lease_recovered = 0;
uint64_t piano_video_direct_pool_pressure = 0;
uint64_t piano_video_direct_dbuf_unavailable = 0;
uint64_t piano_video_direct_missing_destination = 0;
// machdep.piano_video_vt_state: what happened to every decoder request, independent of the kernel log.
void piano_video_vt_report(char *text, unsigned long size);
void piano_video_encoder_refusals(char *text, unsigned long size);
bool piano_video_vt_timing_init();
void piano_video_vt_timing_report(char *text, unsigned long size);
}

namespace {
struct Session;
// Counters only; each is written from one selector or the one worker at a time closely enough for a report.
// The holder slots and the reservation are the exception: unreferenced pointers, each access atomic (see holdNative).
// The native layer's session ceiling (vt/PianoVideoNative.h carries it through VideoStreamState.h): every session the
// firmware's max_session_count allows can hold here at once.
constexpr unsigned kVtHolders = pianovideo::stream::kMaxNativeSessions;
// Count one outcome per guest-acknowledged image. A native session (even
// a direct session) can deliver both in-place and arena-backed pictures.
struct OutputCounts {
  unsigned long long direct=0, copied=0;
  void add(bool inPlace) { __atomic_fetch_add(inPlace ? &direct : &copied, 1, __ATOMIC_RELAXED); }
};
struct VtStats {
  OutputCounts images, hevcUhd;
  unsigned long long encoderDirect=0, encoderStaged=0;
  uint64_t created=0, refusedBusy=0, refusedOther=0, started=0, declined=0, rejected=0, nativeBusy=0, prepareFailed=0, closed=0;
  uint64_t parked=0, parkedFrames=0, retired=0, retired2nd=0, quietTimeouts=0;
  uint64_t handoffs=0, leasePending=0, leaseResumed=0;
  uint64_t releaseGen=0;       // bumped when a holder (or a reservation) is released by anyone but a refused start's own unwind
  uint64_t arenaRefusalReasks=0;   // arena-refusal-reasks: a lease-pending dfrm asked the native layer again after a release
  // Encode on the daily desktop: aerials holders an encoder reservation parked, and encoder reservations refused Busy.
  uint64_t encoderParkedAerial=0, encoderBusyRefused=0;
  uint32_t encoderHeld=0;   // VT encoder reservations, from successful reserve through close
  Session *holders[kVtHolders] = {};   // every session between its native open and its release
  Session *reservation = nullptr;      // the row 66 share policy's named successor
  unsigned holderOrders = 0;           // registration stamps: the oldest holder retires first
  // machdep.piano_video_vt_state: the most native sessions live at once, and the +dec admitted beside a live decoder of
  // the same client. Both stay 0 with the native limit of 1.
  unsigned concurrentHighWater = 0;
  uint64_t secondAdmits = 0;
  uint32_t inFlightMax=0;
  uint64_t repliesAtAccept=0, orderPrevented=0;
  uint64_t largestAu=0, refusedAuCap=0, refusedMessage=0;
  uint64_t vp09Asked=0, av01Asked=0;   // piano-video-codecs stub lane: the dsta requests that came for those fourccs
  int lastRefusedPid=0, lastBusyPid=0;
  uint64_t lastRefusedIdleMs=0;
  uint32_t lastRefusedPending=0, lastDeclinedWidth=0, lastDeclinedHeight=0;
  int lastNativeBusy=0;
  // last-rejected: what the newest rejected-format was, so that a report names it. rejection is a literal.
  const char *rejection="none";
  uint32_t lastRejectedCodec=0, lastRejectedWidth=0, lastRejectedHeight=0, lastRejectedHevc=0;
  int lastRejectedPid=0;
  // refused-samples (W-637): dfrm and dtil calls that returned an error, and the newest of them. VideoToolbox gives that error to
  // the client at once: -12903 makes WebKit start a new session, -12909 ends the page's video. sampleDecision is a literal.
  uint64_t refusedSamples=0;
  const char *sampleDecision="none";
  uint32_t sampleCodec=0, sampleWidth=0, sampleHeight=0, sampleBytes=0, sampleBehind=0;
  int sampleStatus=0, samplePid=0;
  // last-failed (W-641): the stream of the newest session that ended in an error, the pictures it gave before that, its first
  // sample (NAL type of the picture, bytes as submitted) and the samples taken.
  uint32_t failedCodec=0, failedWidth=0, failedHeight=0, failedBits=0, failedProfile=0, failedLevel=0, failedDpb=0, failedPictures=0,
    failedNal=0, failedBytes=0, failedInputs=0;
} gVt;
constexpr int kBadData = -12909, kUnsupported = -12910, kBadState = -12903, kDecodeError = -12911, kNoMemory = -12904;
struct DecodeStats {
  unsigned long long narrow, wide, frames, unknown, rate, level, workload, envelope, format;
  unsigned long long admitUnknown, measuredTrips, measuredMilliFps, admittedLevelHigh;
};
DecodeStats avcStats{}, hevcStats{}, vp9Stats{};
DecodeStats *decodeStats(uint32_t fourcc) {
  return fourcc == cc("avc1") ? &avcStats : fourcc == cc("hvc1") ? &hevcStats : fourcc == cc("vp09") ? &vp9Stats : nullptr;
}
struct ClientStats { unsigned long long admitted, declined, frames; };
ClientStats clientStats[4]{};
static_assert(unsigned(vtclient::Kind::Other) + 1 == sizeof clientStats / sizeof clientStats[0]);
// CoreVideo's kCVReturnWouldExceedAllocationThreshold, when forwarded in a Dbuf reply.
constexpr int kPoolAllocationThreshold = -6689;
constexpr int kDecoderUnavailable = -12913; // kVTVideoDecoderNotAvailableNowErr
uint64_t nextMeasuredLogUs = 0;

bool shouldLogMeasuredRate(uint64_t nowUs) {
  constexpr uint64_t intervalUs = 30 * 1000000;
  uint64_t next = __atomic_load_n(&nextMeasuredLogUs,__ATOMIC_RELAXED);
  return nowUs >= next && __atomic_compare_exchange_n(&nextMeasuredLogUs,&next,nowUs+intervalUs,
    false,__ATOMIC_RELAXED,__ATOMIC_RELAXED);
}

struct Client;
namespace encoder { struct EncoderSession; }
// The surface each accepted tile is placed into, held from its admission. It survives input EBD, cancellation and a
// caller dropping its own handle. Only a worker with a returned RAW loan takes the write lock.
struct Canvas {
  contract::TileRegion region;
  contract::TileSpan span[2];
  vtsurface::Caller target;
  bool acquire(Session *s,uint32_t id);
};
struct Grid {
  Canvas tile[pianovideo::stream::Credits];
  bool armRaw=false, armed=false;
  uint64_t armedToken=0;
  uint64_t accepted=0, terminal=0, images=0;
};
struct Session {
  Grid *grid=nullptr;
  uint32_t inputType() const {return grid?cc("dtil"):cc("dfrm");}
  uint32_t emitType() const {return grid?cc("TDem"):cc("Demt");}
  uint32_t finishType=cc("dfin");
  Client *client = nullptr;
  uint8_t uuid[16] = {};
  uint32_t native = 0, selectedCodec = 0;
  uint32_t leased = 0;   // IRIS-LEASE: the native session this decoder took; kept after the worker gives it up, for the retire log
  unsigned holderOrder = 0;   // video multi-session (d): its registration stamp among the live holders
  IOLock *lock = nullptr;
  bool wideAvcAtStart=false, wideHevcAtStart=false, guardWide=false;
  const char *admissionDecline=nullptr;
  pianovideo::Cadence cadence;
  uint32_t cadenceMilliFps = 0;
  timing::Histogram latency;
  uint64_t readyUs=0, emitUs=0, ackWaitUs=0;
  // Only one Demt is on the wire. Keep its publication time when the worker
  // prepares a successor or transfers this request to the teardown waiter.
  uint64_t timedAckRequest=0, timedReadyUs=0;
  bool timedImage=false;
  // At most one successful ACK per credit before the next admission. Ingress
  // already serializes both events; pair each ACK with the first later accept.
  uint64_t pendingAckUs[pianovideo::stream::Credits] = {};
  unsigned ackCount=0;
  struct CopyTiming { uint64_t lookup, copy, close, ack; } copyTiming{};
  bool started=false, stopping=false, invalidating=false, workerRunning=false, abandoning=false;
  uint64_t invalidateRequest=0, invalidateDeadline=0;
  pianovideo::codec::Config config;
  // The transport serializes dcan and dfrm. The worker only reads config.
  pianovideo::codec::Config formatScratch;
  pianovideo::decode::hevc::Entry entry;
  contract::FragmentAssembler frag;
  void discardFragments() { frag.reset([](void *p,uint32_t size){IOFree(p,size);}); }
  pianovideo::stream::Ledger frames;
  struct Input {
    SamplePool::Lease storage;
    uint32_t size=0;
    uint64_t reply=0, deadline=0, acceptedUs=0;
    uint32_t mediaMbps=0;
    bool dropNoOutput=false;
    pianovideo::stream::Visibility visibility=pianovideo::stream::Visibility::Unknown;
    void release(){*this={};}
  } inputs[pianovideo::stream::Credits];
  contract::RejectedFrames rejected;
  bool finishWanted=false;
  // IINA.md: FFmpeg/mpv dfrms carry no ssiz/stia; the acceptance note is logged once per
  // session (the first FFmpeg-shaped admission), not at the picture rate.
  bool loggedFFmpegSample=false;
  uint64_t finishRequest=0;
  int firstError=0, closeError=0, completionError=0;
  pianovideo::stream::Guest guest;
  uint32_t replySurfaceID=0;
  bool replyHasSurface=false;
  int replyError=0;
  uint8_t replyUuid[16]={};
  // The destination of the picture being delivered, held from its Dbuf reply until the picture is in it. Write-locked
  // while the copy, or the armed RAW slot of a direct picture, may write it.
  vtsurface::Caller target;
  unsigned surfaceOpens=0,surfaceCloses=0,maps=0;
  Frame frame;
  uint64_t currentToken=0;
  bool current=false, currentAccepted=false, currentEmitted=false, currentImage=false;
  int currentError=0;
  // The emitted picture owns only its ACK and publication credit. The next
  // picture has exclusive use of frame, Dbuf, and target.
  bool pipeline=false;
  // Row 66: this client completes every frame before its dfrm reply (legacy synchronous
  // path: async flag cleared at admission, pipeline off). See aerialsClient().
  bool syncCompletion=false;
  struct PendingEmit {
    pianovideo::stream::Guest ack;
    uint64_t token=0, sentUs=0, waitUs=0;
    uint32_t surfaceID=0;
    int replyError=0;
    bool accepted=false, image=false, zeroCopy=false;
    CopyTiming timing{};
  } emitted;
  struct PreparedEmit {
    bool ready=false, hasUuid=false, missingDestination=false, zeroCopy=false;
    int error=0;
    uint8_t uuid[16]={};
  } prepared;
  // Direct output (VideoDirect.h), latched at dsta. One armed picture at a time: its destination is fetched (Dbuf) before the AU
  // is submitted, armed under a RAW slot, and emitted when the firmware returns that slot. A destination the firmware did
  // not show (NOSHOW) stays held for the next picture.
  enum class Direct : uint8_t { Idle, Surface, Submit, Decode };
  bool direct=false, directHeld=false;
  Direct directStage=Direct::Idle;
  bool awaitingFormat=false;   // the firmware has not reported the stream's format: inputs go in, no output exists yet
  int directInput=-1;
  uint8_t directUuid[16]={};
  contract::Surface directSurface;   // the last destination's layout, kept past its release for the emission and the log
  int directError=0;
  CopyReason copyReason=CopyReason::ExplicitCopy;
  unsigned copiesByReason[unsigned(CopyReason::Count)]={};
  unsigned directPictures=0, directCopies=0, directEmpty=0;
  uint32_t firstNal=0, firstBytes=0;   // the first sample, for last-failed
  // Row 66 shared lease: a player can retire the aerials holder behind its deferred dsta;
  // an aerials decoder created behind a player is admitted without a worker until its first dfrm.
  contract::FormatReport admittedFormat;
  Session *successor=nullptr;
  // Aerials +dec arriving while successor is a cross-client player (or an earlier aerials
  // successor) waits here. It is answered after CLOSE and published by the next selector.
  Session *plusDecNext=nullptr;
  // REA ledger 1 (round 2): set at +dec when this decoder is the aerials client's second, admitted beside its healthy live
  // decoder: that decoder's native session, for the one admission line at this decoder's native start. 0 otherwise.
  uint32_t besideNative=0;
  uint64_t handoffRequest=0;
  bool admissionCounted=false, retireWanted=false, leasePending=false, yieldWanted=false;
  // Share policy follows the arena: the last start was refused for backing (kErrNoMemory); a re-ask waits for a release
  // after refusalGen (gVt.releaseGen read before that attempt).
  bool arenaRefused=false;uint64_t refusalGen=0;
  // Parking (piano_video_vt_park_ms): the last accepted picture, and whether the session gave its native lease up while
  // idle. A parked session stays addressable by its UUID; it decodes nothing more (a later dfrm fails that picture).
  uint64_t lastFrameMs=0;
  bool parked=false;
};
struct Client {
  void *transport = nullptr;
  bool (*send)(void *, const uint8_t *, uint32_t) = nullptr;
  task_t task = nullptr;
  SamplePool samples;
  contract::InputReport inputScratch;    // serialized by the client lock
  vtclient::Identity identity;
  ClientStats &stats() const { return clientStats[unsigned(identity.kind)]; }
  void recordDecline() const { __atomic_fetch_add(&stats().declined, 1, __ATOMIC_RELAXED); }
  int pid = 0;
  // Row 66: the owning process's kernel name (proc_name: p_comm, 16 characters), read once at open as the
  // transport reads its owner name. Empty when the process cannot be named.
  char name[32] = {};
  bool aerialsSyncLogged = false;
  IOLock *lock = nullptr;
  // Video multi-session (d, c): the client's live decoders, as many as the native layer admits. live[0] is the first and
  // is kept the live one: the park/retire gate and every one-decoder path read it. A slot past the first fills only while
  // piano_video_native_session_limit() has a native session to spare. Requests and guest replies are addressed by UUID
  // (findSession); each -dec/dinv/close touches only the session it names.
  static constexpr unsigned Live = pianovideo::stream::kMaxNativeSessions;   // the native layer's slot ceiling
  Session *live[Live] = {};
  static constexpr unsigned Parked = 4;
  Session *parked[Parked] = {};
  encoder::EncoderSession *encoderSession = nullptr;
  uint64_t nextEncoderRequest = 0x10000;
  // A new session may reuse its predecessor's UUID on this transport.
  uint64_t nextRequest = 100;
  uint64_t takeRequest() {
    uint64_t id=__atomic_load_n(&nextRequest,__ATOMIC_RELAXED);
    while(id&&!__atomic_compare_exchange_n(&nextRequest,&id,id+1,false,__ATOMIC_RELAXED,__ATOMIC_RELAXED)){}
    return id;
  }
};
// The live decoder owning a UUID. Every decoder message and every guest reply (Dbuf, Demt) carries one.
Session *findSession(const Client *c,const uint8_t *uuid){
  for(Session *s:c->live)if(s&&!memcmp(s->uuid,uuid,16))return s;
  return nullptr;
}
unsigned liveSessions(const Client *c){unsigned n=0;for(Session *s:c->live)n+=s!=nullptr;return n;}
// Frees the slot holding s and keeps the first slot the live one: everything after s moves up one. The client lock
// serializes the change.
void detachLive(Client *c,Session *s){
  for(unsigned i=0;i<Client::Live;++i)if(c->live[i]==s){
    for(unsigned j=i;j+1<Client::Live;++j)c->live[j]=c->live[j+1];
    c->live[Client::Live-1]=nullptr;
    return;
  }
}
// The first free live slot; nullptr when the client holds a decoder in every slot.
Session **freeLiveSlot(Client *c){for(unsigned i=0;i<Client::Live;++i)if(!c->live[i])return &c->live[i];return nullptr;}
void delivered(Session *s) {
  // The outstanding Demt owns the FBD classification, including during
  // serial completion and while a successor waits in prepared.
  gVt.images.add(s->emitted.zeroCopy);
  if(s->config.isHevc() && s->config.s.width==3840 && s->config.s.height==2160)
    gVt.hevcUhd.add(s->emitted.zeroCopy);
  __atomic_fetch_add(&droidvm_vthost_frames_out,1,__ATOMIC_RELAXED);
  __atomic_fetch_add(&s->client->stats().frames, 1, __ATOMIC_RELAXED);
  if (auto *stats = decodeStats(s->selectedCodec)) __atomic_fetch_add(&stats->frames, 1, __ATOMIC_RELAXED);
}
bool webKitFallback(const Client *c, uint32_t codec) {
  return (codec == cc("hvc1") || codec == cc("vp09")) && c->identity.kind == vtclient::Kind::WebKitGpu;
}
bool webKitFallback(const Session *s) { return webKitFallback(s->client,s->selectedCodec); }
// Row 66 (REA-row66-keep-hwdecode): WallpaperAerialsExtension drops its last VTDecompressionSession reference
// without VTDecompressionSessionInvalidate while asynchronous frames are still tracked. When a tracked frame then completes,
// Apple's paravirtualized decoder runs the client callback under its derived-storage os_unfair_lock, the duct's
// frame-tracking cleanup finalizes the session, and ParavirtualizedVideoDecoder_Invalidate re-locks that same lock
// (_os_unfair_lock_recursive_abort). The re-entry is in Apple's guest binary. Its DecodeFrame sends the final dfrm
// fragment sync-with-reply and blocks until we answer it, even for an async-flagged frame: so that one client runs on the
// legacy synchronous path (Session::syncCompletion). The async flag is cleared at admission and the pipeline is off for its
// session, so each dfrm reply follows its Demt ACK; when DecodeFrame returns the callback has run and no frame is tracked,
// and a release on any thread after it cannot re-enter the lock. Hardware decode stays.
// The kernel name is p_comm (MAXCOMLEN 16): the tablet consoles show "owner pid N name WallpaperAerials".
constexpr char kAerialsName[] = "WallpaperAerials";
bool aerialsClient(const Client *c) { return !strcmp(c->name, kAerialsName); }
// REA ledger 1 (round 2): an aerials client's next +dec is admitted beside its live decoders when every one of them is healthy:
// started on the core with its worker running, not stopping or invalidating, no error, nothing waiting behind it (no successor,
// no queued +dec) and not already retiring (a player's yield names a successor; retireWanted alone is the encoder's park).
// Caller holds s->lock.
bool aerialsHealthyBeside(const Session *s) {
  return s->started&&s->workerRunning&&!s->stopping&&!s->invalidating&&!s->firstError&&!s->successor&&!s->plusDecNext&&
    !s->retireWanted;
}
// Video multi-session (d): every session is registered here between its piano_video_native_open and its release, and the
// native layer decides how many may be open (piano_video_native_session_limit; kVtHolders is its ceiling). Whether the core
// has room is therefore the native layer's answer (slot, load, IOVA): startNative asks it instead of refusing on a holder.
// An entry outlives the native session by its worker's teardown. Until the epilogue releases it, a retiring holder still
// speaks for the core, so a later startNative is refused into busyStart as it was when one holder was all there was.
Session *holderAt(unsigned i) { return __atomic_load_n(&gVt.holders[i],__ATOMIC_ACQUIRE); }
unsigned nativeLive() {
  unsigned n=0;for(unsigned i=0;i<kVtHolders;++i)n+=holderAt(i)!=nullptr;return n;
}
// The first free slot. False only if the native layer outgrew kVtHolders; the caller then closes what it opened.
bool holdNative(Session *s) {
  s->holderOrder=__atomic_add_fetch(&gVt.holderOrders,1,__ATOMIC_RELAXED);
  for(unsigned i=0;i<kVtHolders;++i){
    Session *expected=nullptr;
    if(__atomic_compare_exchange_n(&gVt.holders[i],&expected,s,false,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED)){
      Session *self=s;   // the waiting player's own reservation ends with its start
      __atomic_compare_exchange_n(&gVt.reservation,&self,nullptr,false,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED);
      unsigned seen=__atomic_load_n(&gVt.concurrentHighWater,__ATOMIC_RELAXED);   // two selectors may register at once
      for(const unsigned live=nativeLive();live>seen&&!__atomic_compare_exchange_n(&gVt.concurrentHighWater,&seen,live,false,__ATOMIC_RELAXED,__ATOMIC_RELAXED);){}
      return true;
    }
  }
  return false;
}
// The row 66 share policy's handoff reservation ("the named successor reserves the core"): the player a retiring
// aerials holder names as its successor reserves the core from the yield decision until completeLeaseHandoff starts it
// or drops it. Every other open is refused into busyStart meanwhile, so a later request cannot starve the waiting player.
Session *nativeReservation() { return __atomic_load_n(&gVt.reservation,__ATOMIC_ACQUIRE); }
// A holder entry is an unreferenced pointer. Serialize its use in busyStart with the final
// release in destroy, so the session and its lock stay alive for the whole H/Ps section.
IOLock *gHolderLock=nullptr;
IOLock *gridWriteLock=nullptr;
IOLock *sharedLock(IOLock *&slot){
  IOLock *lock=__atomic_load_n(&slot,__ATOMIC_ACQUIRE);if(lock)return lock;
  IOLock *fresh=IOLockAlloc(),*expected=nullptr;
  if(__atomic_compare_exchange_n(&slot,&expected,fresh,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE))return fresh;
  if(fresh)IOLockFree(fresh);return expected;
}
IOLock *holderRegistryLock(){return sharedLock(gHolderLock);}
// Removes s's own registration, and a reservation naming s. Never another session's.
// A release that frees something bumps gVt.releaseGen (the arena-refused pending session's re-ask stamp), except the unwind
// of a start the native layer itself refused (`refused`): that start never held the core, so it frees nothing for anyone.
void releaseNative(Session *s,bool refused=false) {
  bool freed=false;
  Session *expected=s;
  freed|=__atomic_compare_exchange_n(&gVt.reservation,&expected,nullptr,false,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED);
  for(unsigned i=0;i<kVtHolders;++i){
    expected=s;
    freed|=__atomic_compare_exchange_n(&gVt.holders[i],&expected,nullptr,false,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED);
  }
  if(freed&&!refused)__atomic_add_fetch(&gVt.releaseGen,1,__ATOMIC_ACQ_REL);
}
void failure(Session *s, uint32_t stage, int error) {
  droidvm_vthost_errors = droidvm_vthost_errors + 1;
  droidvm_vthost_error_stage = stage;
  droidvm_vthost_error_value = error;
  if (s) {
    IOLockLock(s->lock);
    if (!s->firstError) {
      s->firstError = error;
      const auto &f = s->config;
      gVt.failedCodec = s->selectedCodec; gVt.failedWidth = f.s.codedWidth; gVt.failedHeight = f.s.codedHeight;
      gVt.failedBits = f.depth; gVt.failedProfile = f.s.profile; gVt.failedLevel = f.s.level; gVt.failedDpb = f.s.maxDpb;
      gVt.failedPictures = s->directPictures + s->directCopies;
      gVt.failedNal = s->firstNal; gVt.failedBytes = s->firstBytes; gVt.failedInputs = uint32_t(s->frames.accepted);
    }
    IOLockUnlock(s->lock);
  }
  IOLog("PianoVideoVT V5a: first-error stage %u status %d session %u\n", stage, error, s ? s->native : 0);
}
bool send(Client *c, const Writer &w, const uint8_t *b) {
  const bool ok = w.ok() && c->send(c->transport,b,w.size());
  if (ok) droidvm_vthost_replies = droidvm_vthost_replies + 1;
  else failure(nullptr,20,kDecodeError);
  return ok;
}
bool status(Client *c, const Header &h, int error) {
  uint8_t b[128]; Writer w(b,sizeof b);w.header(h.type,FlagReply,h.uuid,h.request);w.s32(cc(",err"),error);
  if(h.type==cc("dfrm")||h.type==cc("dtil"))w.u32(cc(",inf"),0);
  if (error || frameLogging())
    IOLog("PianoVideoVT V5a: reply %c%c%c%c request %llu status %d\n",int(h.type>>24),int((h.type>>16)&255),int((h.type>>8)&255),int(h.type&255),h.request,error);
  return send(c,w,b);
}
void hash(const uint8_t *b, uint32_t n, char out[65]) {
  SHA256_CTX ctx;SHA256_Init(&ctx);SHA256_Update(&ctx,b,n);uint8_t digest[32];SHA256_Final(digest,&ctx);
  const char hex[]="0123456789abcdef";for(unsigned i=0;i<32;++i){out[2*i]=hex[digest[i]>>4];out[2*i+1]=hex[digest[i]&15];}out[64]=0;
}
__attribute__((noinline))
void logAdmittedSample(const Session *s, const contract::InputReport &r, const uint8_t *input, uint32_t normalized) {
  char digest[65];
  hash(input,normalized,digest);
  IOLog("PianoVideoVT V6: accepted session %u token %llu flags %u normalized-bytes %u SHA256 %s pending %u SW-cap 8388608\n",
        s->native,uint64_t(r.token),r.flags,normalized,digest,s->frames.pending);
}
// The surface the client named in a Dbuf reply, as the client's own task may see it.
bool lookupSurface(Session *s,uint32_t id){
  auto &t=s->target;
  if(t.surface){failure(s,45,kBadState);return false;}
  if(!vtsurface::resolve(s->client->task,id,t)){
    IOLog("PianoVideoVT: surface %u refused to pid %d session %u\n",id,s->client->pid,s->native);
    failure(s,42,kBadData);return false;
  }
  ++s->surfaceOpens;
  const auto &v=t.layout;
  const bool ok=contract::surface(v,s->config.s.width,s->config.s.height,s->config.pixelFormat());
  if(!ok||frameLogging())
    IOLog("PianoVideoVT V5a: surface lookup token %llu request %llu id %u format %08x planes %u p0 %llux%llu off %llu bpr %llu p1 off %llu bpr %llu size %llu valid %u\n",
      s->frame.token,s->guest.request,id,v.format,v.planes,v.plane[0].width,v.plane[0].height,v.plane[0].offset,v.plane[0].stride,
      v.plane[1].offset,v.plane[1].stride,v.size,unsigned(ok));
  if(!ok)failure(s,42,kBadData);
  return ok;
}
// Drops the write lock, if held, and the surface. The mapping is already gone.
void releaseSurface(Session *s){
  if(!s->target.surface)return;
  vtsurface::release(s->target);
  ++s->surfaceCloses;
}
#ifndef PIANO_VIDEO_VT_HOST_TEST
struct SurfacePublisher {
  uintptr_t line;
  SurfacePublisher(){uint64_t ctr;__asm__ volatile("mrs %0, ctr_el0":"=r"(ctr));line=uintptr_t(4)<<((ctr>>16)&15);}
  void clean(const uint8_t *start,uint64_t length){
    const uintptr_t end=uintptr_t(start)+length;
    for(uintptr_t a=uintptr_t(start)&~(line-1);a<end;a+=line)__asm__ volatile("dc cvac, %0"::"r"(a):"memory");
  }
  void finish(){__asm__ volatile("dsb sy":::"memory");}
};
#endif
unsigned long long copiedByReason[unsigned(CopyReason::Count)]={};
void countCopy(Session *s) {
  const unsigned reason=unsigned(s->copyReason);
  ++s->directCopies;
  ++s->copiesByReason[reason];
  __atomic_fetch_add(&copiedByReason[reason],1,__ATOMIC_RELAXED);
}
uint64_t nowMs();
bool Canvas::acquire(Session *s,uint32_t id){
  if(vtsurface::resolve(s->client->task,id,target)&&
     contract::tileSpans(target.layout,region,s->config.s.width,s->config.s.height,s->config.pixelFormat(),span))return true;
  vtsurface::release(target);
  return false;
}

// The native layout already starts at the PSC crop. Translate only the
// requested subrectangle. Check both source ranges before touching Y.
bool placeTile(Session *s,const Canvas &canvas,uint8_t *dst){
  const Frame &frame=s->frame;
  const auto &l=frame.layout;
  const auto &r=canvas.region;
  const uint32_t unit=l.bitdepth==10?2:1;
  uint64_t source[2];
  for(unsigned i=0;i<2;++i){
    const auto &part=canvas.span[i];
    source[i]=(i?l.uvOffset:l.yOffset)+uint64_t(r.top>>i)*l.stride+uint64_t(r.left)*unit;
    if(!contract::extent(source[i],l.stride,part.rows,part.bytes,l.bytes))return false;
  }
  // IOSurface locks order access against consumers. Also exclude the other
  // grid workers that place tiles into the same canvas.
  IOLockLock(gridWriteLock);
  IOLockLock(s->lock);
  const auto *record=s->frames.find(frame.token);
  const bool live=record&&!s->stopping&&!s->invalidating&&!s->firstError&&!record->completion.expired(nowMs());
  IOLockUnlock(s->lock);
  if(live){
    SurfacePublisher publisher;
    for(unsigned i=0;i<2;++i){
      const auto &part=canvas.span[i];
      for(unsigned row=0;row<part.rows;++row){
        uint8_t *const out=dst+part.offset+row*canvas.target.layout.plane[i].stride;
        uint64_t from=source[i]+uint64_t(row)*l.stride;
        if(frame.pages){
          // Native poll has validated the page aliases for the loan.
          for(unsigned left=part.bytes;left;){
            const unsigned offset=unsigned(from%4096);
            const unsigned count=left<4096-offset?left:4096-offset;
            memcpy(out+(part.bytes-left),frame.pageAddress(frame.pages[from/4096])+offset,count);
            from+=count;left-=count;
          }
        }else if(frame.deviceMemory)vtsurface::copyDeviceRow(out,frame.cpu+from,part.bytes);
        else memcpy(out,const_cast<const uint8_t *>(frame.cpu+from),part.bytes);
        publisher.clean(out,part.bytes);
      }
    }
    publisher.finish();
    countCopy(s);
  }
  IOLockUnlock(gridWriteLock);
  return live;
}

bool writeTile(Session *s,Canvas &canvas){
  const auto &f=s->frame;
  if(!f.memory||f.direct||f.memory->getLength()<f.length||!(f.pages?bool(f.pageAddress):bool(f.cpu))||
     !contract::layout(f.layout,f.length)||f.layout.codec!=s->config.format()||
     f.layout.width!=s->config.s.width||f.layout.height!=s->config.s.height||
     f.layout.format!=s->config.pixelFormat())return false;
  auto &t=canvas.target;
  if(!t.surface||t.memory->prepare())return false;
  ++s->maps;
  vtsurface::lock(t,vtsurface::kLockWrite);
  auto *map=t.memory->createMappingInTask(kernel_task,0,kIOMapAnywhere,t.offset,t.layout.size);
  auto *dst=map?reinterpret_cast<uint8_t *>(map->getVirtualAddress()):nullptr;
  const bool copied=dst&&map->getLength()>=t.layout.size&&placeTile(s,canvas,dst);
  OSSafeReleaseNULL(map);
  vtsurface::unlock(t);
  const auto rc=t.memory->complete();
  --s->maps;
  return copied&&!rc;
}

// The decoded picture into the client's surface, inside IOSurface's device lock.
bool copyFrame(Session *s,const Frame &f) {
  auto &t=s->target;
  const auto &v=t.layout;
  if(!t.surface || !f.memory || f.memory->getLength()<f.length || (!f.cpu && !f.pages) || !contract::layout(f.layout,f.length) || !contract::surface(v,f.layout.width,f.layout.height,f.layout.format)){failure(s,60,kBadData);return false;}
  const IOReturn prepared=t.memory->prepare();
  if(prepared){failure(s,61,int(prepared));return false;}
  ++s->maps;
  vtsurface::lock(t,vtsurface::kLockWrite);
  IOMemoryMap *map=t.memory->createMappingInTask(kernel_task,0,kIOMapAnywhere,t.offset,v.size);
  uint8_t *dst=map?reinterpret_cast<uint8_t *>(map->getVirtualAddress()):nullptr;
  SurfacePublisher publisher;
  bool ok=dst && map->getLength()>=v.size && vtsurface::copyAndPublish(f,v,dst,publisher);
  if(ok)countCopy(s);
  OSSafeReleaseNULL(map);
  vtsurface::unlock(t);
  const IOReturn completed=t.memory->complete();--s->maps;
  if(completed){failure(s,83,int(completed));ok=false;}
  if(!ok) failure(s,62,kNoMemory);
  else if(frameLogging()){
    const auto &l=f.layout;
    IOLog("PianoVideoVT V9i: published token %llu IOSurface %u format %08x depth %u clean-to-PoC 1 unlocked 1 before-Demt 1\n",f.token,v.id,l.format,l.bitdepth);
    if(l.codec==cc("avc1"))IOLog("PianoVideoVT V8: copy success token %llu active %ux%u bytes %u stride %u scanlines %u uv-offset %u IOSurface %u\n",f.token,l.width,l.height,l.width*l.height*3/2,l.stride,l.scanlines,l.uvOffset,v.id);
    else IOLog("PianoVideoVT V9: copy success token %llu active %ux%u bytes %u stride %u scanlines %u uv-offset %u IOSurface %u format %08x depth %u\n",f.token,l.width,l.height,l.width*l.height*3/2*(l.bitdepth==10?2:1),l.stride,l.scanlines,l.uvOffset,v.id,l.format,l.bitdepth);
  }
  return ok;
}
uint64_t nowUs(){uint64_t t;clock_get_uptime(&t);uint64_t ns;absolutetime_to_nanoseconds(t,&ns);return ns/1000;}
uint64_t nowMs(){return nowUs()/1000;}

// Completed copy-mode pictures only. The sysctl and its lock live for the
// lifetime of the boot registration. No allocation or history scan per frame.
IOLock *timingLock;
// Only readers and session lifetime transitions take this lock for latency.
// A read after -dec still sees the last open, including its final ACKs.
Session *timingSession;
uint32_t lastTimingId;
timing::Histogram lastLatency;
Session::CopyTiming history[256];
unsigned historyCount, historyNext;
void recordCopyTiming(Session::CopyTiming sample) {
  if (!timingLock) return;
  IOLockLock(timingLock);
  history[historyNext] = sample;
  historyNext = (historyNext+1) % 256;
  if (historyCount < 256) ++historyCount;
  IOLockUnlock(timingLock);
}
// Start an encoder and retry native capacity refusals after retiring an aerials holder.
template <class CanWait>
int startEncoderHardware(const pianovideo::enc::Settings &settings, uint32_t width, uint32_t height,
                         uint32_t &sid, CanWait canWait);
int closeEncoderLease(uint32_t sid);
#include "PianoVideoVTEncoder.h"
// There is one native decoder. A failed DMA fence quarantines its lease and
// keeps the matching IOSurface and its write lock for the rest of boot.
vtsurface::Caller quarantinedSurface;
bool request(Session *s,Writer &w,const uint8_t *b,uint64_t id,uint32_t type){
  // Queue transport while holding the cancellation fence. The send callback
  // only appends to the receive queue; selector3/guest ACK runs independently.
  IOLockLock(s->lock);const bool admitted=!s->stopping&&!s->invalidating&&!s->firstError&&s->guest.begin(id,type,nowMs());
  s->replyHasSurface=false;s->replyError=kDecodeError;
  const bool ok=admitted&&send(s->client,w,b);IOLockUnlock(s->lock);
  if(!ok)failure(s,30,kDecodeError);return ok;
}
// Caller holds the session lock; exactly one original reply may be claimed.
bool syncReply(Session *s,pianovideo::stream::Record &f,int error){
  const bool success=!error&&!s->stopping&&!s->invalidating&&!s->firstError;
  const uint64_t id=f.completion.claimReply(success,nowMs());
  if(!id)return false;
  uint8_t b[128];Writer w(b,sizeof b);w.header(s->inputType(),FlagReply,s->uuid,id);
  w.s32(cc(",err"),success?0:(error?error:kDecodeError));w.u32(cc(",inf"),0);
  const bool sent=send(s->client,w,b);
  if (!success || !sent || frameLogging())
    IOLog("PianoVideoVT V9: sync reply token %llu request %llu status %d after-Demt-ACK %u sent %u\n",f.token,id,success?0:(error?error:kDecodeError),unsigned(f.completion.acknowledged),unsigned(sent));
  return sent;
}
// A canvas UUID identifies the caller's outstanding operation even if
// the decode failed or was suppressed. It does not imply a valid picture.
void completion(Session *s,Writer &w,uint64_t id,uint64_t token,int error,uint32_t info,
                const pianovideo::stream::Record *record,const uint8_t *uuid){
  if(s->grid&&record)uuid=s->grid->tile[record-s->frames.frames].region.uuid;
  w.header(s->emitType(),FlagHostRequest,s->uuid,id);
  w.s64(cc(s->grid?",til":",frm"),int64_t(token));
  w.s32(cc(",err"),error);
  w.u32(cc(",inf"),info);
  if(uuid)w.uuid(cc(",uui"),uuid);
}
void emitFrame(Session *s,int error,const uint8_t *uuid=nullptr,bool missingDestination=false,bool zeroCopy=false){
  IOLockLock(s->lock);
  auto *record=s->currentAccepted?s->frames.find(s->currentToken):nullptr;
  if(s->stopping||s->invalidating||s->firstError||(record&&record->completion.expired(nowMs()))){
    IOLockUnlock(s->lock);return;
  }
  if(s->currentAccepted&&!record){IOLockUnlock(s->lock);failure(s,75,kBadState);return;}
  if(s->emitted.ack.type){
    // The copy/unlock and RAW return are complete. Only immutable wire data
    // waits here. The previous Demt must settle before this one is visible.
    auto &p=s->prepared;p.ready=true;p.error=error;p.hasUuid=uuid!=nullptr;p.missingDestination=missingDestination;
    p.zeroCopy=zeroCopy;
    if(uuid)memcpy(p.uuid,uuid,16);
    s->guest.clear();
    __atomic_fetch_add(&gVt.orderPrevented,1,__ATOMIC_RELAXED);
    IOLockUnlock(s->lock);return;
  }
  if(record&&!record->completion.claimEmit()){IOLockUnlock(s->lock);return;}
  const uint64_t token=s->currentToken;
  uint8_t b[192];const uint64_t id=s->client->takeRequest();Writer w(b,sizeof b);
  completion(s,w,id,token,error,contract::completionInfo(record?record->flags:1,uuid!=nullptr,error),record,uuid);
  s->currentError=error;s->currentImage=uuid&&!error;
  auto &e=s->emitted;
  e.zeroCopy=s->currentImage&&zeroCopy;
  auto &guest=s->pipeline?e.ack:s->guest;
  const uint64_t sentUs=nowUs();
  const bool sent=guest.begin(id,s->emitType(),nowMs())&&send(s->client,w,b);
  s->currentEmitted=sent;
  if(s->grid){
    if(!sent)guest.clear();
    else {++s->grid->terminal;if(s->currentImage)++s->grid->images;}
  }
  if(sent&&missingDestination)__atomic_fetch_add(&piano_video_direct_missing_destination,1,__ATOMIC_RELAXED);
  if(record && sent){
    s->timedAckRequest=id;
    s->timedImage=s->currentImage;
    s->timedReadyUs=s->readyUs;
  }
  if(record){
    record->completion.sent(sent);
    if(sent||(!s->grid&&record->completion.synchronous))record->phase=pianovideo::stream::Phase::Emitted;
  }
  if(s->pipeline){
    s->guest.clear(); // a consumed Dbuf reply, if any
    if(sent){
      e.token=token;e.accepted=s->currentAccepted;e.image=s->currentImage;e.sentUs=sentUs;e.timing=s->copyTiming;
      e.surfaceID=e.image?(s->direct?s->directSurface.id:s->replySurfaceID):0;
      s->current=s->currentAccepted=s->currentEmitted=false;
    }else e.ack.clear(); // enqueue failed: no guest can owe an ACK
  }else{
    s->emitUs=sentUs;s->replyHasSurface=false;s->replyError=kDecodeError;
  }
  IOLockUnlock(s->lock);
  if(!sent)failure(s,30,kDecodeError);
  if (error || !sent || frameLogging())
    IOLog("PianoVideoVT V6: %s session %u token %llu status %d image %u completed-once %u\n",
          s->grid?"TDem":"Demt",s->native,token,error,unsigned(uuid!=nullptr),unsigned(sent));
}
// Worker only. Ingress records the matching ACK under the same session lock.
// Credit retires at the ACK, including when the next destination is ready.
bool advanceEmission(Session *s){
  IOLockLock(s->lock);
  auto &e=s->emitted;
  if(!e.ack.type){IOLockUnlock(s->lock);return true;}
  if(e.ack.expired(nowMs())){IOLockUnlock(s->lock);failure(s,30,kDecodeError);return false;}
  if(!e.ack.replied){IOLockUnlock(s->lock);return true;}
  auto *f=e.accepted?s->frames.find(e.token):nullptr;
  const int error=e.replyError;
  // A synchronous original's dfrm reply goes out behind this ACK, before its credit retires.
  const bool valid=!error&&(!e.accepted||(f&&f->completion.ack()&&
    (!f->completion.synchronous||syncReply(s,*f,s->currentError))&&s->frames.retire(e.token)));
  if(!valid || frameLogging()) IOLog("PianoVideoVT V6: Demt ACK token %llu wait-ms %llu\n",e.token,e.waitUs/1000);
  if(valid&&e.accepted&&e.image){
    if(!s->direct){e.timing.ack=e.waitUs;recordCopyTiming(e.timing);}
    delivered(s);
  }
  if(!valid)s->completionError=kDecodeError;
  e={};
  const auto prepared=s->prepared;
  s->prepared={};
  IOLockUnlock(s->lock);
  if(!valid){failure(s,error?31:78,error?error:kDecodeError);return false;}
  if(prepared.ready)emitFrame(s,prepared.error,prepared.hasUuid?prepared.uuid:nullptr,prepared.missingDestination,prepared.zeroCopy);
  return true;
}
// Firmware is configured for decode-order output. Refuse an unattributable or
// overtaking FBD before publishing any surface; the epilogue settles the window.
bool nextPicture(Session *s,const pianovideo::stream::Record *record){
  using pianovideo::stream::Phase;
  if(!record||record->phase!=Phase::Submitted)return false;
  if(s->pipeline)for(const auto &f:s->frames.frames){
    if(f.phase!=Phase::Free&&f.phase!=Phase::Emitted&&f.serial<record->serial){
      __atomic_fetch_add(&gVt.orderPrevented,1,__ATOMIC_RELAXED);return false;
    }
  }
  return true;
}
void settleCurrent(Session *s){
  IOLockLock(s->lock);
  if(s->currentAccepted && !s->frames.retire(s->currentToken) && !s->stopping){
    IOLockUnlock(s->lock);failure(s,73,kBadState);return;
  }
  s->guest.clear();s->current=false;s->currentAccepted=false;s->currentEmitted=false;
  IOLockUnlock(s->lock);
}
// The reply that lets an asynchronous DecodeFrame return: the picture is ours from here on, and its Demt completes it.
bool sendAccepted(Session *s,uint64_t id){
  uint8_t b[128];Writer w(b,sizeof b);w.header(s->inputType(),FlagReply,s->uuid,id);
  w.s32(cc(",err"),0);w.u32(cc(",inf"),1);
  return send(s->client,w,b);
}
// Caller holds the session lock. A deferred async AU becomes DMA-eligible
// after its reply is in the receive queue. Never wait inside selector3:
// its caller holds the guest send mutex needed by Dbuf/Demt acknowledgement.
bool answerAdmission(Session *s,pianovideo::stream::Record &f,uint64_t id,bool deferred=false){
  // Cancellation may have happened between the worker's loop check and this
  // lock acquisition. Test it atomically with success enqueue/publication.
  if(s->stopping||s->invalidating||s->firstError||f.phase!=pianovideo::stream::Phase::Admitting)return false;
  // With the legacy synchronous path the original reply still follows Demt.
  // Only its transition to a hardware-eligible phase needs to be deferred.
  const bool synchronous=f.completion.synchronous;
  const bool sent=synchronous||sendAccepted(s,id);
  if(sent){
    if(synchronous)f.phase=pianovideo::stream::Phase::SyncQueued;
    else s->frames.publish(f.token);
    if(s->pipeline){
      const unsigned live=s->frames.published();
      // One native decoder owns the core. Readers only sample these counters.
      if(live>__atomic_load_n(&gVt.inFlightMax,__ATOMIC_RELAXED))
        __atomic_store_n(&gVt.inFlightMax,live,__ATOMIC_RELAXED);
      if(!deferred)__atomic_fetch_add(&gVt.repliesAtAccept,1,__ATOMIC_RELAXED);
    }
  }
  else {
    // Only an immediate selector return can transfer completion ownership to
    // Apple's transport-error path. A deferred request still needs its reply.
    if(!deferred)f.phase=pianovideo::stream::Phase::Emitted;
    s->stopping=true;
  }
  if (!synchronous && (!sent || frameLogging()))
    IOLog("PianoVideoVT V7e: admission reply token %llu request %llu sent %u published %u live %u pending %u\n",
    f.token,id,unsigned(sent),unsigned(sent&&!s->stopping),s->frames.published(),s->frames.pending);
  return sent;
}
// Called with the session lock held; selector3 must have returned before a
// guest can send this ACK. In 27.3 the dinv reply bypasses the queued Demt
// handler and clears its VTDecoderSession target. Queue order alone is unsafe.
bool waitForTerminalAck(Session *s){
  // PV's default dinv reply timeout is 11/10 s. Leave the same 200 ms
  // margin as admission replies; a timed-out PV target can ACK without emit.
  const auto expired=[&]{const uint64_t now=nowMs();return s->guest.expired(now)||(s->invalidateRequest&&now>=s->invalidateDeadline);};
  while(!s->abandoning&&s->guest.type==s->emitType()&&!s->guest.replied&&!expired()){
    IOLockUnlock(s->lock);IOSleep(1);IOLockLock(s->lock);
  }
  const bool ok=!s->abandoning&&s->guest.type==s->emitType()&&s->guest.replied&&!s->replyError&&!expired();
  s->guest.clear();
  if(!ok&&!s->abandoning)s->completionError=kDecodeError;
  return ok;
}
// Cancellation never retries a delivered callback or reopens the success fence.
// A removed tile client can still be queued its terminal status, but cannot ACK.
bool emitTerminalError(Session *s,uint64_t token,pianovideo::stream::Record *record=nullptr){
  if(s->abandoning&&!s->grid)return false;
  uint8_t b[160];const uint64_t id=s->client->takeRequest();Writer w(b,sizeof b);
  completion(s,w,id,token,kDecodeError,s->grid?3:contract::completionInfo(record?record->flags:1,false,kDecodeError),record,nullptr);
  s->replyError=kDecodeError;s->replyHasSurface=false;
  const bool sent=s->guest.begin(id,s->emitType(),nowMs())&&send(s->client,w,b);
  if(sent&&s->grid)++s->grid->terminal;
  if(record){record->completion.sent(sent);if(sent)record->phase=pianovideo::stream::Phase::Emitted;}
  IOLog("PianoVideoVT V6: terminal %s token %llu status %d image 0 sent %u\n",s->grid?"TDem":"Demt",token,kDecodeError,unsigned(sent));
  if(!sent){s->guest.clear();s->completionError=kDecodeError;return false;}
  const bool ack=waitForTerminalAck(s);
  if(record&&ack)record->completion.ack();
  if(!ack&&!s->abandoning)
    IOLog("PianoVideoVT V6: terminal %s session %u token %llu request %llu unacknowledged\n",s->grid?"TDem":"Demt",s->native,token,id);
  return ack;
}
// Direct output: the destination's own memory from plane 0 on, when its layout is the VPU's. nullptr = copy at FBD.
// The surface is write-locked here (its seed changes for consumers, as for the copy) and unlocked when the picture is in.
IOMemoryDescriptor *directMemory(Session *s){
  auto &t=s->target;
  const contract::Surface &v=t.layout;
  const uint64_t offset[2]={v.plane[0].offset,v.plane[1].offset},stride[2]={v.plane[0].stride,v.plane[1].stride};
  uint64_t planeOffset=0,bytes=0;
  s->copyReason=piano_video_native_direct_plan(s->native,v.size,offset,stride,&planeOffset,&bytes);
  if(s->copyReason!=CopyReason::None)return nullptr;
  auto *memory=IOSubMemoryDescriptor::withSubRange(t.memory,t.offset+planeOffset,bytes,kIODirectionInOut);
  if(!memory){s->copyReason=CopyReason::Descriptor;return nullptr;}
  vtsurface::lock(t,vtsurface::kLockWrite);   // a destination kept from a picture the firmware did not show is still locked
  return memory;
}
// In decode order, a leading RASL after random access owns an ordinary
// completion but no native input or destination. Called with the session
// locked. A previous image or ACK must settle before we retire this one.
bool takeSkipped(Session *s, pianovideo::stream::Record *queued) {
  using pianovideo::stream::Phase;
  if (!queued || !s->inputs[queued-s->frames.frames].dropNoOutput || s->current ||
      s->frame.memory || s->frame.noOutput || s->emitted.ack.type) return false;
  for (const auto &f : s->frames.frames)
    if (f.phase != Phase::Free && f.serial < queued->serial) return false;
  queued->phase = Phase::Delivering;
  s->current = s->currentAccepted = true;
  s->currentToken = queued->token;
  return true;
}
// Parser run-ahead: the copy worker submits the oldest accepted AU whenever a DMA input is free, independent of the previous
// picture's Dbuf, decode and Demt ACK. EBD returns the input, never frame credit. Direct mode does the same: a queued AU goes
// into the firmware while the picture before it is still waiting for its destination (Dbuf), decoding, or awaiting the guest's ACK,
// and the current picture's own AU may go in while its destination is still being fetched. Only the output stays serial: exactly
// one RAW slot is armed at a time, in decode order, when the AU becomes current (Submit stage), so the firmware has no buffer to
// return a picture for an AU whose destination is not armed.
// 1 = submitted, 0 = nothing to do or input back-pressure (nothing changed), <0 = the session failed.
int directRunAhead(Session *s){
  using pianovideo::stream::Phase;
  IOLockLock(s->lock);
  auto *queued=s->stopping?nullptr:s->frames.nextQueued();const int chosen=queued?int(queued-s->frames.frames):-1;
  IOLockUnlock(s->lock);
  if(chosen<0||s->inputs[chosen].dropNoOutput)return 0;
  auto &in=s->inputs[chosen];auto &record=s->frames.frames[chosen];
  const int rc=piano_video_native_submit(s->native,in.storage.data(),in.size,record.token,in.visibility,{&s->latency,in.acceptedUs,in.mediaMbps});
  if(rc<0){failure(s,70,rc);return -1;}
  if(rc)return 0;
  in.release();
  IOLockLock(s->lock);if(!s->stopping)record.phase=Phase::Submitted;IOLockUnlock(s->lock);
  return 1;
}
// Dbuf (destination) -> submit -> arm one RAW slot -> FBD. The previous picture may still await its Demt ACK. The guest keeps the
// picture in its pending table from DecodeFrame on, so it can allocate the destination before the hardware decodes.
// <0 ends the worker; 0 = idle; 1 = a picture is in flight.
int directStep(Session *s,bool &runnable){
  using Stage=Session::Direct;
  IOLockLock(s->lock);
  if(s->stopping){IOLockUnlock(s->lock);return -1;}
  const uint32_t stage=s->guest.type;const bool replied=s->guest.replied;
  const int replyError=s->replyError;const bool hasSurface=s->replyHasSurface;
  const uint32_t surfaceID=s->replySurfaceID;uint8_t uuid[16];memcpy(uuid,s->replyUuid,16);
  const bool timedOut=s->guest.expired(nowMs());
  IOLockUnlock(s->lock);
  if(timedOut){failure(s,30,kDecodeError);return -1;}
  if(stage&&replied){
    if(stage==cc("Dbuf")){
      if(hasSurface&&s->emitted.surfaceID==surfaceID)return 1; // guest reused the unacknowledged destination
      if(s->directStage!=Stage::Surface){failure(s,86,kBadState);return -1;}
      IOLockLock(s->lock);s->guest.clear();const bool cancelled=s->stopping;IOLockUnlock(s->lock);
      if(cancelled)return -1;
      if(replyError||!hasSurface){
        // The guest could not allocate: the picture still decodes (it may be a reference) and completes with an error.
        s->directError=kDecodeError;
      }else if(!lookupSurface(s,surfaceID))return -1;
      else{s->directSurface=s->target.layout;memcpy(s->directUuid,uuid,16);s->directHeld=true;}
      s->directStage=Stage::Submit;
    }else{
      if(replyError || frameLogging()) IOLog("PianoVideoVT V6: Demt ACK token %llu wait-ms %llu\n",s->currentToken,s->ackWaitUs/1000);
      if(replyError){failure(s,31,replyError);return -1;}
      if(s->currentAccepted&&s->currentImage)delivered(s);
      IOLockLock(s->lock);auto *completed=s->currentAccepted?s->frames.find(s->currentToken):nullptr;
      bool syncFailed=false;
      if(completed&&!s->abandoning){
        if(!completed->completion.ack())syncFailed=true;
        else if(completed->completion.synchronous&&!syncReply(s,*completed,s->currentError))syncFailed=true;
      }
      IOLockUnlock(s->lock);
      if(syncFailed){failure(s,78,kDecodeError);return -1;}
      settleCurrent(s);
    }
  }
  if(s->directStage==Stage::Decode&&(s->frame.memory||s->frame.noOutput)){
    IOLockLock(s->lock);auto *f=s->frames.find(s->frame.token);
    const bool valid=nextPicture(s,f)&&s->frame.token==s->currentToken;
    const uint32_t flags=valid?f->flags:0;if(valid)f->phase=pianovideo::stream::Phase::Delivering;IOLockUnlock(s->lock);
    if(!valid){failure(s,75,kBadData);return -1;}
    const bool image=s->frame.memory&&s->directHeld&&!(flags&2)&&!s->frame.noOutput;
    const bool zeroCopy=image&&s->frame.direct; // frame_release clears the loan
    bool ok=true;
    if(image){
      const bool trace=frameLogging();
      const uint64_t start=trace?nowMs():0;
      if(s->frame.direct)++s->directPictures;
      else ok=copyFrame(s,s->frame);   // the layout or the memory was refused: the checked copy into the destination already fetched
      releaseSurface(s);
      if(ok){
        s->readyUs=nowUs();
        s->latency.add(s->frame.direct?timing::FbdDirect:timing::FbdCopy,s->frame.fbdUs,s->readyUs);
      }
      s->directHeld=false;
      if(s->frame.direct){
        const auto &l=s->frame.layout;
        if (trace)
          IOLog("PianoVideoVT direct: in place token %llu IOSurface %u format %08x depth %u active %ux%u unlock-ms %llu before-Demt 1\n",
          s->frame.token,s->directSurface.id,l.format,l.bitdepth,l.width,l.height,nowMs()-start);
      }else if(trace) IOLog("PianoVideoVT direct: copy token %llu IOSurface %u reason %s copy-ms %llu\n",
                            s->frame.token,s->directSurface.id,copyReasonName(s->copyReason),nowMs()-start);
    }else{
      // A NOSHOW FBD returns the RAW slot. A corrupt completion without FBD
      // keeps its lock until a RAW return or native close.
      if(s->frame.memory)vtsurface::unlock(s->target);
      ++s->directEmpty;
      if(!s->frame.memory || frameLogging()) IOLog("PianoVideoVT V9: no-output token %llu do-not-output %u firmware-NOSHOW %u corrupt-drop %u codec %08x destination-kept %u\n",s->currentToken,
        unsigned((flags&2)!=0),unsigned(s->frame.noOutput),unsigned(!s->frame.memory),s->config.format(),unsigned(s->directHeld));
    }
    if(s->frame.memory){
      const int released=piano_video_native_frame_release(s->native,&s->frame);
      if(released){failure(s,74,released);return -1;}
    }else s->frame={};   // an attributed corrupt drop: no loan to return, nothing retained
    IOLockLock(s->lock);const bool cancelled=s->stopping;IOLockUnlock(s->lock);
    if(cancelled)return -1;
    s->directStage=Stage::Idle;
    if(image)emitFrame(s,ok?0:kDecodeError,s->directUuid,false,zeroCopy);
    else emitFrame(s,s->directError,nullptr,s->directError!=0);
    return 1;
  }
  if(s->directStage==Stage::Submit&&s->frame.noOutput){s->directStage=Stage::Decode;return 1;}   // dropped before it had an output
  if(s->directStage==Stage::Submit){
    auto &in=s->inputs[s->directInput];auto &record=s->frames.frames[s->directInput];
    IOLockLock(s->lock);const bool submitted=record.phase==pianovideo::stream::Phase::Submitted;IOLockUnlock(s->lock);
    if(!submitted){   // else directRunAhead already put it into the firmware: only the output is armed here
      const int rc=piano_video_native_submit(s->native,in.storage.data(),in.size,record.token,in.visibility,{&s->latency,in.acceptedUs,in.mediaMbps});
      if(rc<0){failure(s,70,rc);return -1;}
      if(rc)return 1;   // input back-pressure: nothing changed, try again
      in.release();
      IOLockLock(s->lock);if(!s->stopping)record.phase=pianovideo::stream::Phase::Submitted;IOLockUnlock(s->lock);
    }
    if(s->awaitingFormat){   // no output to arm yet: the parser goes on, and the firmware may need more than one AU
      const int ahead=directRunAhead(s);
      if(ahead<0)return -1;
      runnable=ahead>0;return 1;
    }
    IOLockLock(s->lock);const uint32_t flags=record.flags;IOLockUnlock(s->lock);
    IOMemoryDescriptor *memory=s->directHeld&&!(flags&2)?directMemory(s):nullptr;
    const int armed=piano_video_native_output_arm(s->native,record.token,memory,s->directSurface.id,&s->copyReason);
    OSSafeReleaseNULL(memory);
    if(armed<0){failure(s,87,armed);return -1;}
    // Arena slot: nothing is written through the lock taken for the in-place case; the copy takes its own.
    if(armed)vtsurface::unlock(s->target);
    s->directStage=Stage::Decode;
    return 1;
  }
  if(s->current||s->directStage!=Stage::Idle){
    // A picture is being fetched, decoded or acknowledged: feed the parser with the next queued AU meanwhile.
    const int submitted=directRunAhead(s);
    if(submitted<0)return -1;
    runnable=submitted>0;
    return 1;
  }
  contract::RejectedFrame rejected;
  IOLockLock(s->lock);const bool reject=s->rejected.pop(rejected);IOLockUnlock(s->lock);
  if(reject){s->current=true;s->currentToken=uint64_t(rejected.token);s->currentAccepted=false;emitFrame(s,rejected.error);return 1;}
  IOLockLock(s->lock);
  // An AU directRunAhead already submitted is the oldest live record; it becomes current before any newer queued one.
  pianovideo::stream::Record *queued=nullptr;
  if(!s->stopping){
    queued=s->frames.oldestSubmitted();
    if(!queued)queued=s->frames.nextQueued();
  }
  const int chosen=queued?int(queued-s->frames.frames):-1;
  if(chosen>=0&&s->inputs[chosen].dropNoOutput){
    const bool ready=takeSkipped(s,queued);
    IOLockUnlock(s->lock);
    if(ready)emitFrame(s,0);
    return 1;
  }
  const uint32_t flags=queued?queued->flags:0;const uint64_t token=queued?queued->token:0;
  IOLockUnlock(s->lock);
  if(chosen<0)return 0;
  s->current=true;s->currentAccepted=true;s->currentToken=token;s->directInput=chosen;s->directError=0;
  if((flags&2)||s->directHeld){s->directStage=Stage::Submit;return 1;}
  uint8_t b[128];const uint64_t id=s->client->takeRequest();Writer w(b,sizeof b);
  w.header(cc("Dbuf"),FlagHostRequest,s->uuid,id);w.s64(cc(",frm"),int64_t(token));
  s->directStage=Stage::Surface;
  request(s,w,b,id,cc("Dbuf"));
  return 1;
}
int startNative(Session *s,const Header &h,bool arbitrate,bool answer);
void completeLeaseHandoff(Session *s);
void worker(void *arg,wait_result_t){
  Session *s=static_cast<Session *>(arg);thread_set_thread_name(current_thread(),"piano-video-v6");
  uint64_t finishSince=0;
  for(;;){
    IOLockLock(s->lock);
    const bool drained=(s->admissionDecline||s->retireWanted) && !s->frames.pending && !s->guest.type && !s->emitted.ack.type &&
                       !s->rejected.count && !s->current && !s->finishWanted;
    if (drained) s->stopping=true;
    const bool stopping=s->stopping||s->firstError;
    IOLockUnlock(s->lock);if(stopping)break;
    const uint32_t irqSeen=piano_video_native_arm();   // the IRIS A2H wake word, armed before this pump
    IOLockLock(s->lock);
    auto *admission=s->frames.nextAdmission();
    bool expired=false;
    const uint64_t now=nowMs();
    for(unsigned i=0;i<pianovideo::stream::Credits;++i){
      const auto &f=s->frames.frames[i];
      if(f.phase!=pianovideo::stream::Phase::Free&&f.completion.expired(now))expired=true;
    }
    if(admission&&!s->stopping&&!s->invalidating&&!s->firstError){
      auto &in=s->inputs[unsigned(admission-s->frames.frames)];
      const bool synchronous=admission->completion.synchronous;
      // The window only paces the caller. A held reply goes out when its time is up, whatever the firmware still has to do.
      if(!expired&&(synchronous||(in.deadline&&(s->frames.replyReady()||now>=in.deadline)))&&answerAdmission(s,*admission,in.reply,true))
        in.reply=in.deadline=0;
    }
    const bool admissionStopped=s->stopping||s->invalidating||s->firstError;
    IOLockUnlock(s->lock);
    // The guest gives a synchronous call 10 s.
    if(expired){failure(s,77,kDecodeError);break;}
    if(admissionStopped)break;
    // StartSession already prepared input. Observe idle HFI errors too, before
    // the first AU and while waiting for a guest surface or Demt ACK.
    const uint64_t priorEmit=s->emitted.ack.request;
    {
      const int rc=piano_video_native_poll(s->native,s->prepared.ready?nullptr:&s->frame);
      if(rc<0){failure(s,70,rc);break;}
      if(rc)s->awaitingFormat=rc==2;
    }
    // Observe any pending firmware fault before an ACK releases the next Demt.
    if(s->pipeline&&!advanceEmission(s))break;
    int chosen=-1;
    bool runnable=false;
    if(s->direct){
      const auto before=s->directStage;
      const int step=directStep(s,runnable);
      if(step<0)break;
      chosen=step?0:-1;
      runnable|=before!=s->directStage&&s->directStage==Session::Direct::Submit;
    }else{
    IOLockLock(s->lock);
    if(s->stopping){IOLockUnlock(s->lock);break;}
    const uint32_t stage=s->guest.type;const bool replied=s->guest.replied;
    const int replyError=s->replyError;const bool hasSurface=s->replyHasSurface;
    const uint32_t surfaceID=s->replySurfaceID;uint8_t uuid[16];memcpy(uuid,s->replyUuid,16);
    const bool timedOut=s->guest.expired(nowMs());
    IOLockUnlock(s->lock);
    if(timedOut){failure(s,30,kDecodeError);break;}
    const bool sameSurface=stage==cc("Dbuf")&&hasSurface&&s->emitted.surfaceID==surfaceID;
    if(stage&&replied&&!sameSurface){
      if(stage==cc("Dbuf")){
        const uint64_t lookupStart=nowUs();
        bool ok=!replyError&&hasSurface&&lookupSurface(s,surfaceID);
        const uint64_t lookupEnd=nowUs();
        IOLockLock(s->lock);const bool cancelled=s->stopping;IOLockUnlock(s->lock);
        ok=ok&&!cancelled&&copyFrame(s,s->frame);
        const uint64_t copyEnd=nowUs();
        releaseSurface(s);
        s->readyUs=nowUs();
        if(ok) s->latency.add(timing::FbdCopy,s->frame.fbdUs,s->readyUs);
        s->copyTiming = {lookupEnd-lookupStart,copyEnd-lookupEnd,s->readyUs-copyEnd,0};
        if(!ok || frameLogging()) IOLog("PianoVideoVT V6: copy timing token %llu lookup-ms %llu map-copy-unmap-ms %llu close-ms %llu surface-open %u surface-close %u maps %u\n",s->frame.token,
          s->copyTiming.lookup/1000,s->copyTiming.copy/1000,s->copyTiming.close/1000,s->surfaceOpens,s->surfaceCloses,s->maps);
        const int released=piano_video_native_frame_release(s->native,&s->frame);
        if(released){failure(s,74,released);break;}
        if(cancelled)break;
        emitFrame(s,ok?0:kDecodeError,hasSurface?uuid:nullptr,!hasSurface);
      }else{
        if(replyError || frameLogging()) IOLog("PianoVideoVT V6: Demt ACK token %llu wait-ms %llu\n",s->currentToken,s->ackWaitUs/1000);
        if(replyError){failure(s,31,replyError);break;}
        if(s->currentAccepted&&s->currentImage){
          if(!s->grid){
            s->copyTiming.ack=s->ackWaitUs;
            recordCopyTiming(s->copyTiming);
          }
          delivered(s);
        }
        IOLockLock(s->lock);auto *completed=s->currentAccepted?s->frames.find(s->currentToken):nullptr;
        bool syncFailed=false;
        if(completed&&!s->abandoning){
          if(!completed->completion.ack())syncFailed=true;
          else if(completed->completion.synchronous&&!syncReply(s,*completed,s->currentError))syncFailed=true;
        }
        IOLockUnlock(s->lock);
        if(syncFailed){failure(s,78,kDecodeError);break;}
        settleCurrent(s);
      }
    }
    if(!s->current){
      contract::RejectedFrame rejected;
      IOLockLock(s->lock);const bool reject=s->rejected.pop(rejected);IOLockUnlock(s->lock);
      if(reject){s->current=true;s->currentToken=uint64_t(rejected.token);s->currentAccepted=false;emitFrame(s,rejected.error);}
      else if(s->frame.memory||s->frame.noOutput){
        IOLockLock(s->lock);auto *f=s->frames.find(s->frame.token);
        const bool valid=nextPicture(s,f);
        const uint32_t flags=valid?f->flags:0;if(valid)f->phase=pianovideo::stream::Phase::Delivering;IOLockUnlock(s->lock);
        if(!valid){failure(s,75,kBadData);break;}
        s->current=true;s->currentAccepted=true;s->currentToken=s->frame.token;
        if(s->grid){
          auto &grid=*s->grid;
          if(grid.armRaw&&(grid.armed?grid.armedToken!=f->token:s->frame.memory!=nullptr)){failure(s,75,kBadData);break;}
          grid.armed=false;
          auto &canvas=grid.tile[f-s->frames.frames];
          const bool skip=flags&2;
          const bool placed=!skip&&!s->frame.noOutput&&writeTile(s,canvas);
          vtsurface::release(canvas.target);
          if(s->frame.memory){
            const int rc=piano_video_native_frame_release(s->native,&s->frame);
            if(rc){failure(s,74,rc);break;}
          }else s->frame={};
          s->readyUs=nowUs();
          emitFrame(s,placed||skip?0:kDecodeError,placed?canvas.region.uuid:nullptr);
        }else if((flags&2)||s->frame.noOutput){
          if(!s->frame.memory || frameLogging()) IOLog("PianoVideoVT V9: no-output token %llu do-not-output %u firmware-NOSHOW %u corrupt-drop %u codec %08x\n",s->currentToken,unsigned((flags&2)!=0),unsigned(s->frame.noOutput),unsigned(!s->frame.memory),s->config.format());
          if(s->frame.memory){
            const int released=piano_video_native_frame_release(s->native,&s->frame);
            if(released){failure(s,74,released);break;}
          }else s->frame={};   // an attributed corrupt drop: no loan to return, nothing retained
          emitFrame(s,0);
        }else{
          uint8_t b[128];const uint64_t id=s->client->takeRequest();Writer w(b,sizeof b);
          w.header(cc("Dbuf"),FlagHostRequest,s->uuid,id);w.s64(cc(",frm"),int64_t(s->currentToken));request(s,w,b,id,cc("Dbuf"));
        }
      }
    }
    // Submit the oldest accepted AU. EBD releases DMA input, never frame credit.
    IOLockLock(s->lock);
    auto *queued=s->stopping||(s->grid&&s->grid->armRaw&&!s->awaitingFormat&&s->frames.oldestSubmitted())?nullptr:s->frames.nextQueued();chosen=queued?int(queued-s->frames.frames):-1;
    const bool skip=takeSkipped(s,queued);
    if(chosen>=0&&s->inputs[chosen].dropNoOutput)chosen=-1;
    IOLockUnlock(s->lock);
    if(skip)emitFrame(s,0);
    if(chosen>=0){
      auto &in=s->inputs[chosen];auto &record=s->frames.frames[chosen];
      const int rc=piano_video_native_submit(s->native,in.storage.data(),in.size,record.token,in.visibility,{&s->latency,in.acceptedUs,in.mediaMbps});
      if(rc<0){failure(s,70,rc);break;}
      if(!rc){
        in.release();
        IOLockLock(s->lock);if(!s->stopping)record.phase=pianovideo::stream::Phase::Submitted;
        runnable=s->frames.nextQueued()!=nullptr;IOLockUnlock(s->lock);
      }
    }
    if(s->grid&&s->grid->armRaw&&!s->grid->armed&&!s->awaitingFormat){
      IOLockLock(s->lock);
      const bool cancelled=s->stopping||s->invalidating||s->firstError;
      const auto *oldest=s->frames.oldestSubmitted();const uint64_t token=oldest?oldest->token:0;
      IOLockUnlock(s->lock);
      if(cancelled)break;
      if(oldest){
        // Direct-mode native sessions need an arm after submit. NULL
        // selects the private arena slot. Never lend Iris the canvas.
        const int arm=piano_video_native_output_arm(s->native,token,nullptr,0,&s->copyReason);
        if(arm<0){failure(s,87,arm);break;}
        s->grid->armed=true;
        s->grid->armedToken=token;
      }
    }
    }
    IOLockLock(s->lock);
    const bool finish=s->finishWanted, rejectedPending=s->rejected.count!=0;
    const bool submitted=s->frames.oldestSubmitted()!=nullptr;
    const bool awaitingHfi=submitted&&!s->awaitingFormat&&(!s->current||s->directStage==Session::Direct::Decode);
    IOLockUnlock(s->lock);
    // Waiting for the stream's format has no limit of its own, as in Linux iris. A finish is the one caller that nothing would
    // release: no input follows it. It waits as long as iris waits for the firmware when it stops a queue.
    if(!finish||!submitted||!s->awaitingFormat)finishSince=0;
    else if(!finishSince)finishSince=nowMs();
    else if(nowMs()-finishSince>=pianovideo::stream::HwResponseTimeoutMs){failure(s,70,pianovideo::kErrHfiTimeout);break;}
    if(finish&&chosen<0&&!s->current&&!s->emitted.ack.type&&!s->frame.memory&&!rejectedPending){
      // This endpoint requires decode-order output and one complete picture per
      // AU. Keep pumping those pictures and their guest ACKs; Finish is a join,
      // not EOS. Even preroll calls it with its ready first picture in flight.
      // A stuck native picture still reaches the existing progress timeout.
      IOLockLock(s->lock);const bool done=s->frames.pending==0;
      Header h;h.type=s->finishType;h.request=s->finishRequest;memcpy(h.uuid,s->uuid,16);
      const bool answered=done&&!s->stopping&&!s->invalidating&&!s->firstError;
      if(answered){s->finishWanted=false;status(s->client,h,0);}
      IOLockUnlock(s->lock);
      if(answered && frameLogging()) IOLog("PianoVideoVT V7e: finish barrier session %u pending0 guest0 preserve-reference 1 hardware-drain 0\n",s->native);
    }
    // K11 #32: the IRIS A2H kick or a wire kick ends this early; live, the bound is one frame-handoff watch (10 ms,
    // the loop's own expiry checks run at that cadence); not live, exactly the old one-millisecond poll.
    // A handoff or another queued AU is local work. The wire/IRQ wake for
    // this iteration may already have been consumed before the worker armed.
    if(runnable||(s->pipeline&&s->emitted.ack.request!=priorEmit))continue;
    piano_video_native_wait(irqSeen,10,awaitingHfi);
  }
  // Fence successes, then release all native/surface ownership before sending
  // null-image terminal dispositions. Keep an already delivered Demt's ACK;
  // replacing that message would complete the same Apple frame twice.
  IOLockLock(s->lock);s->stopping=true;
  uint64_t terminalAckToken=s->currentToken;
  bool terminalAckAccepted=s->currentAccepted;
  if(s->emitted.ack.type){
    // Discard any Dbuf in progress. Transfer the older Demt (including a
    // racing reply and its original deadline) to the terminal ACK waiter.
    terminalAckToken=s->emitted.token;terminalAckAccepted=s->emitted.accepted;
    s->guest=s->emitted.ack;s->replyError=s->emitted.replyError;s->emitted={};
  }else if(s->guest.type!=s->emitType())s->guest.clear();
  // The guest may still be waiting inside DecodeFrame for a held admission.
  // Release those callers before waiting on any frame callbacks or closing
  // hardware. An error in this reply would end the call and leave the picture
  // outstanding in VideoToolbox for ever (docs/drivers/video-hevc-cancel.md):
  // accept it, and its terminal Demt below carries the error. A tile's error
  // reply completes nothing either; its TDem follows it.
  for(unsigned i=0;i<pianovideo::stream::Credits;++i)if(s->inputs[i].deadline){
    Header h;h.type=s->inputType();h.request=s->inputs[i].reply;memcpy(h.uuid,s->uuid,16);
    s->inputs[i].reply=s->inputs[i].deadline=0;
    if(!s->abandoning&&!(s->grid?status(s->client,h,kDecodeError):sendAccepted(s,h.request)))s->completionError=kDecodeError;
  }
  IOLockUnlock(s->lock);
  if(s->grid)for(auto &canvas:s->grid->tile)vtsurface::release(canvas.target);
  piano_video_native_cancel(s->native);
  if(s->frame.memory)piano_video_native_frame_release(s->native,&s->frame);
  // On either worker path, the current RAW may still be in firmware.
  const bool lockedDirect=s->direct&&s->target.locked;
  const bool closeBeforeUnlock=lockedDirect||(s->pipeline&&s->directHeld);
  bool dmaStopped=false;
  if(closeBeforeUnlock)s->closeError=piano_video_native_close(s->native,&dmaStopped);
  if(lockedDirect&&!dmaStopped){
    // Even transport shutdown must leave the write lock held after a failed fence.
    IOLog("PianoVideoVT direct: keeping IOSurface %u write-locked after unconfirmed CLOSE (%d)\n",
          s->target.layout.id,s->closeError);
    quarantinedSurface=s->target;
    s->target={};
  }
  s->directHeld=false;
  releaseSurface(s);
  if (s->maps || s->surfaceOpens!=s->surfaceCloses || frameLogging()) IOLog("PianoVideoVT V6p: surface final maps %u open %u close %u\n",
    s->maps,s->surfaceOpens,s->surfaceCloses);
  for(auto &in:s->inputs)in.release();
  s->client->samples.trimSamples();
  if(!closeBeforeUnlock)s->closeError=piano_video_native_close(s->native);
  IOLockLock(s->lock);
  if(s->guest.type==s->emitType()){
    const bool ack=waitForTerminalAck(s);
    auto *f=terminalAckAccepted?s->frames.find(terminalAckToken):nullptr;
    if(f&&ack&&!f->completion.acknowledged)f->completion.ack();
  }
  if(s->current&&!s->currentAccepted&&!s->currentEmitted)emitTerminalError(s,s->currentToken);
  // A synchronous original always has one reply owner, including cancel,
  // native timeout, failed Dbuf/Demt send and failed guest ACK. Never emit a
  // second frame after a Demt attempt or authorize a late successful reply.
  // Its error reply completes no picture: one whose Demt never went out gets
  // that first, below. A Demt behind the guest's own timeout is ignored there.
  auto releaseOriginals=[&](bool all){
    for(auto &f:s->frames.frames)
      if(!s->abandoning&&f.phase!=pianovideo::stream::Phase::Free&&f.completion.synchronous&&(all||!f.completion.needsErrorEmit())){
        syncReply(s,f,kDecodeError);f.phase=pianovideo::stream::Phase::Emitted;
      }
  };
  if(!s->grid)releaseOriginals(false);
  contract::RejectedFrame rejection;
  while(s->rejected.pop(rejection))emitTerminalError(s,uint64_t(rejection.token));
  // Slot reuse can wrap the array mid-window. Terminal callbacks follow
  // acceptance order too, and each enqueue gets at most one terminal attempt.
  // Selector success transfers one tile obligation even for a held
  // admission or a synchronous original. TDem precedes its sync reply.
  while(s->grid||!s->abandoning){
    pianovideo::stream::Record *next=nullptr;
    for(auto &f:s->frames.frames)
      if(f.phase!=pianovideo::stream::Phase::Free&&f.phase!=pianovideo::stream::Phase::Emitted&&
         (s->grid||f.completion.needsErrorEmit())&&(!next||f.serial<next->serial))next=&f;
    if(!next)break;
    emitTerminalError(s,next->token,next);
    if(!s->grid&&!s->abandoning&&next->completion.synchronous)syncReply(s,*next,kDecodeError);
    next->phase=pianovideo::stream::Phase::Emitted;
  }
  if(s->grid){
    releaseOriginals(true);
    const auto &g=*s->grid;
    if (g.accepted!=g.terminal || frameLogging()) IOLog("PianoVideoVT grid: session %u accepted %llu terminal %llu images %llu copied %u maps %u\n",
          s->native,g.accepted,g.terminal,g.images,s->directCopies,s->maps);
    if(g.accepted!=g.terminal)s->completionError=kDecodeError;
  }
  s->frames.cancel();s->guest.cancel();
  if(s->finishWanted){
    if(!s->abandoning){
      Header h;h.type=s->finishType;h.request=s->finishRequest;memcpy(h.uuid,s->uuid,16);
      status(s->client,h,kDecodeError);
    }
    s->finishWanted=false;
    s->finishRequest=0;
  }
  piano_log::logf("PianoVideoVT: ",
        "closed session %u result %d first-error %d completion %d in-place %u copied %u no-output %u cancelled %u maps %u high-water %u",
        s->native,s->closeError,s->firstError,s->completionError,s->directPictures,s->directCopies,s->directEmpty,
        s->frames.cancelled,s->maps,s->frames.highWater);
  if (frameLogging()) for(unsigned i=0;i<unsigned(CopyReason::Count);++i)
    if(s->copiesByReason[i])IOLog("PianoVideoVT direct: session %u copy-reason %s count %u\n",
                                  s->native,copyReasonName(CopyReason(i)),s->copiesByReason[i]);
  ++gVt.closed;
  s->native=0;
  // Its own entry only. A reservation naming its cross-client successor was made at the yield and outlives this close.
  releaseNative(s);
  if(s->invalidateRequest){
    if(!s->abandoning){
      Header h;h.type=cc("dinv");h.request=s->invalidateRequest;memcpy(h.uuid,s->uuid,16);
      status(s->client,h,(s->closeError||s->completionError)?kDecodeError:0);
    }
    s->invalidateRequest=0;
  }
  completeLeaseHandoff(s);
  s->workerRunning=false;IOLockWakeup(s->lock,&s->workerRunning,false);IOLockUnlock(s->lock);
  thread_terminate(current_thread());
}
// The session lock protects this fence from worker-side request and reply enqueue.
void fenceAbandoned(Session *s){s->invalidating=true;s->stopping=true;s->abandoning=true;}
void closeIdle(Session *s){
  if(s->native){s->closeError=piano_video_native_close(s->native);s->native=0;releaseNative(s);}
  releaseSurface(s);
  if (s->closeError || frameLogging()) IOLog("PianoVideoVT V5a: invalidate safe worker-joined 1 surfaces-released 1 close-status %d\n",s->closeError);
}
void teardown(Session *s) {
  IOLockLock(s->lock);fenceAbandoned(s);
  while(s->yieldWanted)IOLockSleep(s->lock,&s->yieldWanted,THREAD_UNINT);
  while(s->workerRunning)IOLockSleep(s->lock,&s->workerRunning,THREAD_UNINT);
  IOLockUnlock(s->lock);
  closeIdle(s);
}
void destroy(Session *s){
  if(!s)return;
  Session *successor=s->successor&&s->successor->client==s->client?s->successor:nullptr;
  if(successor)s->successor=nullptr;
  Session *plusDecNext=s->plusDecNext;s->plusDecNext=nullptr;
  teardown(s);
  s->discardFragments();
  if(IOLock *registry=holderRegistryLock()){
    IOLockLock(registry);releaseNative(s);IOLockUnlock(registry);
  }else releaseNative(s);
  if(timingLock){
    IOLockLock(timingLock);
    if(timingSession==s){s->latency.snapshot(lastLatency);timingSession=nullptr;}
    IOLockUnlock(timingLock);
  }
  delete s->grid;
  IOLockFree(s->lock);delete s;
  if(successor)destroy(successor);
  if(plusDecNext)destroy(plusDecNext);
}
// The transport serializes selectors and client close. Keep a retired decoder
// attached until its worker releases the IOSurface and native slot.
// Video multi-session (d, c): over every live slot. A slot whose worker joined after its fence is emptied; the others are
// untouched. The snapshot lets the detachLive compaction below run without re-reading the array mid-scan.
void reapAbandonedDecoder(Client *c){
  Session *live[Client::Live];
  for(unsigned i=0;i<Client::Live;++i)live[i]=c->live[i];
  for(Session *s:live){
    if(!s)continue;
    IOLockLock(s->lock);
    const bool retired=s->parked&&!s->workerRunning;
    const bool done=!s->workerRunning&&!s->yieldWanted&&(retired||s->abandoning);
    Session *next=nullptr,*superseded=nullptr;
    if(done&&s->plusDecNext&&s->plusDecNext->client==c){
      // The newest already-admitted +dec supersedes an unpublished same-client successor.
      next=s->plusDecNext;s->plusDecNext=nullptr;
      if(s->successor&&s->successor->client==c){superseded=s->successor;s->successor=nullptr;}
    }else if(done&&s->successor&&s->successor->client==c){next=s->successor;s->successor=nullptr;}
    IOLockUnlock(s->lock);
    if(!done)continue;
    detachLive(c,s);
    if(retired){
      unsigned slot=0;while(slot<Client::Parked&&c->parked[slot])++slot;
      if(slot<Client::Parked)c->parked[slot]=s;else destroy(s);
    }else destroy(s);
    if(superseded)destroy(superseded);
    if(next){
      IOLockLock(next->lock);const bool abandoned=next->abandoning;IOLockUnlock(next->lock);
      // Published into the slot s just left; nothing else fills a client slot while the client lock is held.
      if(abandoned)destroy(next);else *freeLiveSlot(c)=next;
    }
  }
}
// Fences the named live decoder (its -dec, its UUID removal, a failed start); never the client's other one.
void abandonDecoder(Client *c,Session *s){
  if(!s)return;
  IOLockLock(s->lock);fenceAbandoned(s);IOLockUnlock(s->lock);
  reapAbandonedDecoder(c);
}
// A live decoder that is over rather than running: given up by the client, or self-exited on an error. The client's
// next +dec reclaims it through retireForNewDecoder's first branches before anything else, as it always did.
bool finishedDecoder(Session *s){
  IOLockLock(s->lock);
  const bool finished=s->abandoning||((s->firstError||s->admissionDecline)&&!s->workerRunning);
  IOLockUnlock(s->lock);
  return finished;
}
Session *parkedSession(Client *c,const uint8_t *uuid,unsigned *slot=nullptr){
  for(unsigned i=0;i<Client::Parked;++i)if(c->parked[i]&&!memcmp(c->parked[i]->uuid,uuid,16)){if(slot)*slot=i;return c->parked[i];}
  return nullptr;
}
// IRIS-2SESSION (b): the drain-aware retire. QUIET needs the decoder idle for longer than the largest ordinary
// synchronous feed gap (24 fps = 41.7 ms) with jitter headroom, but far less than park-ms (500); the budget covers
// the floor plus one 4K30 frame drain. The poll sleeps with the session lock released so the worker can drain.
constexpr uint32_t kQuietIdleFloorMs=100;
constexpr unsigned kQuietPollMs=10;
// Called with the client lock held when the client creates another decoder while it still has one. With parking on:
//   - a decoder already given up by the client (-dec, UUID removed) whose worker is still closing is waited for and reaped;
//   - a started decoder with nothing accepted, rejected or owed by the guest for piano_video_vt_park_ms stops its worker
//     (STOP, CLOSE: the ordinary healthy close) and moves to the parked list, so the new decoder can take the native lease.
// Nothing is owed to the guest in either case, so waiting for the worker here cannot need the selector this call holds.
// Video multi-session (d): s is the live decoder to retire (the first, or the one whose UUID the new decoder reuses).
// True when s's slot is free afterwards.
bool retireForNewDecoder(Client *c,Session *s){
  if(!s)return true;
  IOLockLock(s->lock);
  const uint64_t idle=nowMs()-s->lastFrameMs;
  gVt.lastRefusedIdleMs=idle;gVt.lastRefusedPending=s->frames.pending;
  if (s->admissionDecline && !s->frames.pending && !s->guest.type && !s->emitted.ack.type && !s->rejected.count) {
    // With no guest ACK owed it is safe to join under the selector fence.
    while (s->workerRunning) IOLockSleep(s->lock,&s->workerRunning,THREAD_UNINT);
  }
  if((s->firstError||s->admissionDecline)&&!s->workerRunning){
    // IRIS-LEASE: the worker self-exited on a session error (its native close already ran). The dead
    // session must not hold the client's one-decoder slot forever: reclaim it like an abandoned one,
    // independent of park-ms and never waiting, so the client's next +dec can take the freed lease.
    // Nothing is owed to the guest: the worker's epilogue already emitted every terminal disposition
    // and cancelled the ledger. An abandoning session (client-driven -dec/dinv/close) keeps the
    // existing wait-then-destroy branch below, with its park-ms gate unchanged.
    const uint32_t native=s->leased;
    IOLockUnlock(s->lock);
    detachLive(c,s);destroy(s);++gVt.retired;
    IOLog("iris-lease: retired errored session %u for a new decoder (client pid %d)\n",native,c->pid);
    return true;
  }
  const uint32_t idleMs=__atomic_load_n(&piano_video_vt_park_ms,__ATOMIC_ACQUIRE);
  if(!idleMs){IOLockUnlock(s->lock);return false;}
  if(s->abandoning){
    while(s->workerRunning)IOLockSleep(s->lock,&s->workerRunning,THREAD_UNINT);
    IOLockUnlock(s->lock);
    detachLive(c,s);destroy(s);++gVt.retired;return true;
  }
  unsigned slot=0;while(slot<Client::Parked&&c->parked[slot])++slot;
  const bool healthy=!s->admissionDecline&&s->started&&s->workerRunning&&!s->stopping&&!s->invalidating&&!s->firstError;
  const bool idleNow=healthy&&!s->finishWanted&&!s->frames.pending&&!s->rejected.count&&!s->guest.type&&!s->emitted.ack.type&&idle>=idleMs;
  // IRIS-2SESSION: QuickTime's pre-roll decoder still holds one pending picture when the second decoder's +dec
  // arrives ~140 ms later, and it never retries after two refusals - park-ms alone cannot save it. Give the healthy
  // predecessor up to retire-wait ms to go QUIET (the terms of idleNow at idle >= the floor instead of park-ms),
  // then run the ordinary park below; on budget expiry touch nothing and refuse exactly as before.
  const uint32_t waitMs=__atomic_load_n(&piano_video_vt_retire_wait_ms,__ATOMIC_ACQUIRE);
  bool park=idleNow;
  uint64_t waited=0;
  if(waitMs&&slot<Client::Parked&&!park&&healthy){
    const uint64_t start=nowMs(),deadline=start+waitMs;
    while(!park){
      IOLockUnlock(s->lock);IOSleep(kQuietPollMs);IOLockLock(s->lock);
      const uint64_t now=nowMs();
      park=healthy&&!s->finishWanted&&!s->frames.pending&&!s->rejected.count&&!s->guest.type&&!s->emitted.ack.type&&now-s->lastFrameMs>=kQuietIdleFloorMs;
      if(park||now>=deadline)break;
    }
    waited=nowMs()-start;
  }
  if(slot==Client::Parked||!park){
    if(waited)++gVt.quietTimeouts;
    IOLockUnlock(s->lock);return false;
  }
  s->parked=true;s->stopping=true;
  while(s->workerRunning)IOLockSleep(s->lock,&s->workerRunning,THREAD_UNINT);
  IOLockUnlock(s->lock);
  c->parked[slot]=s;detachLive(c,s);++gVt.parked;
  if(waited){
    ++gVt.retired2nd;
    IOLog("vt: client %d second +dec: retired quiet session %u after %llu ms\n",c->pid,s->leased,(unsigned long long)waited);
  }else
    IOLog("PianoVideoVT state: pid %d decoder parked after %llu ms idle (close status %d): its native lease is free for the client's new decoder\n",
      c->pid,idle,s->closeError);
  return true;
}
// Both kernel callers supply storage. Keep the optional stack-backed parser
// path used by host probes out of the selector call chain.
// AVC-4K.md: AVC above 1080p for every client but WebKit, which keeps the 1080p AVC envelope it was qualified with (Safari/MSE
// are a separate gate: its GPU process has no in-process fallback if the one native session is busy).
bool wideDecodeEnabled(){return __atomic_load_n(&pianovideo::decodeWide, __ATOMIC_RELAXED) != 0;}
bool wideHevcForDecode(){return wideDecodeEnabled() && piano_video_native_wide_hevc();}
bool hevcL61Enabled(){return __atomic_load_n(&pianovideo::decodeHevcL61, __ATOMIC_RELAXED) != 0;}
bool wideAvcForDecode(){return wideDecodeEnabled() && piano_video_native_wide_avc();}
// piano-video-codecs: the fourccs the stub lane offers on top of the qualified avc1/hvc1 (bit0 vp09, bit1 av01).
inline bool vp9NativeOn() { return __atomic_load_n(&piano_video_vp9_native, __ATOMIC_ACQUIRE) != 0; }
inline bool av1NativeOn() { return __atomic_load_n(&piano_video_av1_native, __ATOMIC_ACQUIRE) != 0; }
bool codecAdmitted(uint32_t codec){
  if(codec==cc("avc1")||codec==cc("hvc1"))return true;
  const uint32_t mask=__atomic_load_n(&piano_video_codecs_mask,__ATOMIC_ACQUIRE);
  return (codec==cc("vp09")&&(mask&1u))||(codec==cc("av01")&&(mask&2u));
}
// The stub's capability metadata: hardware-accelerated, profile 0 (VP0 profile 0 / AV1 Main). It never decodes: the
// session create is refused, so VT takes its software decoder. Same dictionary shape as the qualified AVC/HEVC reply.
int stubCapabilities(Plist &p){
  const int profile=p.integer(0),profiles=p.array(&profile,1);
  const int keys[]={p.string("VTIsHardwareAccelerated")},values[]={p.boolean(true)};
  const int support=p.dict(keys,values,1);
  const int perKeys[]={p.string("0")},perValues[]={support};
  const int per=p.dict(perKeys,perValues,1);
  const int rootKeys[]={p.string("VTSupportedProfiles"),p.string("VTPerProfileSupport")};
  const int rootValues[]={profiles,per};
  return p.dict(rootKeys,rootValues,2);
}
// The VP9/AV1 native capability metadata (machdep.piano_video_vp9_native / machdep.piano_video_av1_native):
// hardware-accelerated with no VTMaxDecodeLevel/VTMaxPlaybackLevel — the envelope
// (including the wide-arena and workload checks) bounds it instead.
int vp9Capabilities(Plist &p){
  const int ids[]={p.integer(0),p.integer(2)};
  const int keys[]={p.string("VTIsHardwareAccelerated")},values[]={p.boolean(true)};
  const int support=p.dict(keys,values,1);
  const int names[]={p.string("0"),p.string("2")},entries[]={support,support};
  const int rootKeys[]={p.string("VTSupportedProfiles"),p.string("VTPerProfileSupport")};
  const int rootValues[]={p.array(ids,2),p.dict(names,entries,2)};
  return p.dict(rootKeys,rootValues,2);
}
int av1Capabilities(Plist &p){
  return stubCapabilities(p);   // the same shape: profile 0 (Main), hardware, no level keys
}
// The stub lane's `decs` entry: the candidate VT registers (Apple's fixed PV wrapper supplies
// IsHardwareAccelerated=true), carrying the same six keys and rating as the qualified entries, the class id `+dec`
// selects, and the capability dictionary the codec query already answers. With the codec's native switch on its
// entry is the native candidate's; with it off nothing decodes yet: `dsta` is refused, so the browser takes its
// software decoder while the core stays untouched.
int stubInventoryEntry(Plist &p,uint32_t fourcc){
  const bool vp9=fourcc==cc("vp09");
  const bool native=vp9?vp9NativeOn():av1NativeOn();
  const int type=p.string(vp9?"vp09":"av01");
  const int keys[]={p.string("VTCodecType"),p.string("CMClassImplementationName"),p.string("IsPreferredInternalPlugin"),p.string("VTRating"),p.string("CMClassImplementationID"),p.string("VTDecoderCapabilities")};
  const int values[]={p.array(&type,1),
    p.string(native?(vp9?"PianoVideo native bounded VP9 profiles 0/2":"PianoVideo native bounded AV1 Main")
                   :vp9?"PianoVideo native stub VP9":"PianoVideo native stub AV1"),
    p.boolean(false),p.integer(400),
    p.string(vp9?"com.unixnu.pianovideo.decoder.vp9":"com.unixnu.pianovideo.decoder.av1"),
    native?(vp9?vp9Capabilities(p):av1Capabilities(p)):stubCapabilities(p)};
  return p.dict(keys,values,6);
}
bool descriptor(Client *c,bool wideHevc,bool wideAvc,bool hevcL61,const Header &h,const uint8_t *m,uint32_t n,contract::FormatReport &r,pianovideo::codec::Config &config) {
  const bool valid=contract::formatRequest(m,n,r,&config,wideHevc,wideAvc,hevcL61);
  if (r.codec==cc("vp09") && !strcmp(r.decision,"dimensions") && r.width && r.height &&
      !((r.width|r.height)&1) && (r.width>pianovideo::codec::kVp9WideWidth || r.height>pianovideo::codec::kVp9WideHeight))
    r.declinedEnvelope=true;
  if (!valid && contract::decoderCodec(r.codec)==cc("hvc1") && c->identity.kind==vtclient::Kind::WebKitGpu &&
      !strcmp(r.decision,"dimensions") && contract::exceedsWideHevcSize(r.width,r.height))
    r.declinedEnvelope=true;
  if(!valid)
    piano_log::logf("PianoVideoVT V5b: ", "format %c%c%c%c request %llu pid %d fds-type %08x bytes %u declared %u codec %08x size %ux%u extensions %u atoms %u terminal-zero4 %u avcC %u decision %s%s%s\n",
    int(h.type>>24),int((h.type>>16)&255),int((h.type>>8)&255),int(h.type&255),h.request,c->pid,
    r.parameterType,r.bytes,r.declared,r.codec,r.width,r.height,r.extensionBytes,r.atomBytes,unsigned(r.terminalZero),r.avcBytes,r.decision,r.avcReason?" reason ":"",r.avcReason?r.avcReason:"");
  if(!valid&&!strcmp(r.decision,"hevc-native-envelope"))
    IOLog("PianoVideoVT V9d: HEVC decline pid %d request %llu size %ux%u native-reserve 0 before-PAS-HFI 1 status %d\n",c->pid,h.request,r.width,r.height,c->identity.kind==vtclient::Kind::WebKitGpu?kDecoderUnavailable:kUnsupported);
  if(!valid&&!strcmp(r.decision,"vp9-native-envelope"))
    IOLog("PianoVideoVT VP9 decline pid %d request %llu size %ux%u codec vp09 profile %u level %u depth %u native-reserve 0 before-PAS-HFI 1 status %d\n",
      c->pid,h.request,r.width,r.height,config.s.profile,config.s.level,config.depth,kUnsupported);
  if(!valid&&!strcmp(r.decision,"av1-native-envelope"))
    IOLog("PianoVideoVT AV1 decline pid %d request %llu size %ux%u codec av01 profile %u level %u depth %u native-reserve 0 before-PAS-HFI 1 status %d\n",
      c->pid,h.request,r.width,r.height,config.s.profile,config.s.level,config.depth,kUnsupported);
  if(!valid&&!strcmp(r.decision,"avc-native-envelope"))
    IOLog("PianoVideoVT AVC-4K: AVC decline pid %d request %llu size %ux%u coded %ux%u level %u refs %u dpb %u wide %u native-reserve 0 status %d\n",
      c->pid,h.request,r.width,r.height,config.s.codedWidth,config.s.codedHeight,config.s.level,config.s.refs,config.s.maxDpb,unsigned(wideAvc),kUnsupported);
  return valid;
}
bool gridAttributes(Session *s){
  auto *tree=new Plist();
  if(!tree)return false;
  uint8_t bytes[contract::gridReplyCapacity()];
  Writer out(bytes,sizeof bytes);
  const bool ok=contract::gridReply(out,s->uuid,s->config,s->wideHevcAtStart,*tree);
  delete tree;
  return ok&&send(s->client,out,bytes);
}
bool attributes(Session *s) {
  Plist *p=new Plist();if(!p)return false;
  uint8_t b[640];
  const int attrs=contract::pixelBufferAttributes(*p,s->config,s->direct);
  Writer w(b,sizeof b);w.header(cc("Dpba"),0,s->uuid,0);w.plist(cc(",pba"),*p,attrs);
  const bool sent=send(s->client,w,b);delete p;
  return sent;
}
int startError(Session *s,const Header &h,int error){
  s->client->recordDecline();
  if(status(s->client,h,error))return 0;
  if(!s->started)abandonDecoder(s->client,s);
  return kDecodeError;
}
void countAdmission(Session *s){
  if(s->admissionCounted)return;
  const auto &r=s->admittedFormat;auto *stats=decodeStats(s->selectedCodec);
  s->guardWide=stats&&r.admission==pianovideo::codec::Admission::Wide;
  if(stats){
    auto &counter=r.admission==pianovideo::codec::Admission::Wide?stats->wide:stats->narrow;
    __atomic_fetch_add(&counter,1,__ATOMIC_RELAXED);
    if(s->config.hevcHighLevel)__atomic_fetch_add(&stats->admittedLevelHigh,1,__ATOMIC_RELAXED);
  }
  s->admissionCounted=true;
}
Session *newDecoderSession(Client *c,uint32_t codec,const uint8_t *uuid){
  Session *s=new Session();if(s)s->lock=IOLockAlloc();
  if(!s||!s->lock){if(s){if(s->lock)IOLockFree(s->lock);delete s;}return nullptr;}
  s->selectedCodec=codec;s->client=c;memcpy(s->uuid,uuid,16);s->syncCompletion=aerialsClient(c);return s;
}
// The +dec admit reply is shared by the ordinary path and the worker-owned aerials handoff.
// Publication in the client's first live slot (live[0]) remains selector-owned; the worker only answers the request.
bool decoderAccept(Session *s,uint64_t request){
  Client *c=s->client;Plist *p=new Plist();
  if(!p){c->recordDecline();Header h;h.type=cc("+dec");h.request=request;memcpy(h.uuid,s->uuid,16);status(c,h,kNoMemory);fenceAbandoned(s);return false;}
  uint8_t b[320];const int key=p->string("VTHostBuildVersion"),value=p->string("PianoVideo native V9 bounded AVC HEVC");const int info=p->dict(&key,&value,1);
  Header h;h.type=cc("+dec");h.request=request;memcpy(h.uuid,s->uuid,16);
  Writer w(b,sizeof b);w.header(h.type,FlagReply,h.uuid,h.request);w.s32(cc(",err"),0);w.u32(cc(",ver"),6);w.plist(cc(",hin"),*p,info);
  const bool sent=send(c,w,b);delete p;
  if(!sent){c->recordDecline();fenceAbandoned(s);return false;}
  droidvm_vthost_sessions=droidvm_vthost_sessions+1;++gVt.created;s->lastFrameMs=nowMs();
  return true;
}
// A busy native open has exactly two admitted exceptions to the old software-fallback reply:
// a player waits behind the retiring aerials holder; an aerials session waits behind a player.
// Video multi-session (d): several sessions may hold the core, so the holder to act on is chosen from the set. An aerials
// requester goes lease-pending while any live holder, or the handoff reservation, belongs to a player; a player requester
// retires the oldest healthy aerials holder. Caller holds holderRegistryLock, so every entry it reads stays alive.
Session *aerialsHolderAfter(unsigned order) {
  Session *found=nullptr;
  for(unsigned i=0;i<kVtHolders;++i){
    Session *holder=holderAt(i);
    if(holder&&holder->holderOrder>order&&aerialsClient(holder->client)&&(!found||holder->holderOrder<found->holderOrder))found=holder;
  }
  return found;
}
int busyStart(Session *s,const Header &h,bool &handled){
  handled=true;
  IOLock *registry=holderRegistryLock();if(!registry){handled=false;return 0;}
  IOLockLock(registry);   // lock order: holder registry -> H -> waiting player session
  const bool aerials=aerialsClient(s->client);
  if(aerials){
    // The reservation always names a player (the yield below); else the first live holder that is one.
    Session *behind=nativeReservation();
    for(unsigned i=0;i<kVtHolders&&!behind;++i){
      Session *holder=holderAt(i);
      if(holder&&!aerialsClient(holder->client))behind=holder;
    }
    // This start has already hit capacity. A live encoder can release capacity just like a foreground decoder.
    const bool behindEncoder=!behind&&__atomic_load_n(&gVt.encoderHeld,__ATOMIC_ACQUIRE);
    if(behind||behindEncoder){
      s->leasePending=true;++gVt.leasePending;countAdmission(s);
      const bool replied=status(s->client,h,0);
      __atomic_fetch_add(replied?&s->client->stats().admitted:&s->client->stats().declined,1,__ATOMIC_RELAXED);
      if(behind)IOLog("PianoVideoVT row66 share: dsta pid %d admitted lease-pending behind player pid %d; status 0, software-decode 0\n",
        s->client->pid,behind->client->pid);
      else IOLog("PianoVideoVT row66 share: dsta pid %d admitted lease-pending behind the encoder; status 0, software-decode 0\n",
        s->client->pid);
      if(!replied)fenceAbandoned(s);
      IOLockUnlock(registry);
      return replied?0:kDecodeError;
    }
  }else{
    Session *holder;unsigned after=0;
    while((holder=aerialsHolderAfter(after))){
      after=holder->holderOrder;
      IOLockLock(holder->lock);
      bool yield=holder->started&&holder->workerRunning&&!holder->stopping&&!holder->invalidating&&!holder->firstError&&!holder->successor;
      if(yield){
        IOLockLock(s->lock);
        if(s->abandoning)yield=false;
        else{s->yieldWanted=true;holder->successor=s;holder->retireWanted=true;}
        IOLockUnlock(s->lock);
      }
      IOLockUnlock(holder->lock);
      if(yield){
        // Reserve the core for the waiting player from here through its start: the entry for the retiring holder goes
        // when its worker is done, the reservation only when the player's own startNative consumes it.
        __atomic_store_n(&gVt.reservation,s,__ATOMIC_RELEASE);
        ++gVt.handoffs;
        IOLog("PianoVideoVT row66 share: player pid %d takes the lease; aerials session %u retires after its current picture, dsta deferred\n",
          s->client->pid,holder->native);
        IOLockUnlock(registry);
        return 0;
      }
    }
  }
  IOLockUnlock(registry);
  handled=false;return 0;
}
// On a native capacity refusal, ask one aerials worker to retire, then reassess capacity after it closes.
constexpr unsigned kEncoderParkWaitMs = 3000;
unsigned parkAerialsForEncoder()
{
  IOLock *registry = holderRegistryLock();
  if (!registry) return 0;
  IOLockLock(registry);   // holder registry -> decoder session
  unsigned order = 0;
  if (!nativeReservation()) {
    // Wait for an aerial already closing before requesting another retirement.
    unsigned after = 0;
    Session *holder;
    while ((holder = aerialsHolderAfter(after))) {
      after = holder->holderOrder;
      IOLockLock(holder->lock);
      const bool closing = !holder->successor && !holder->plusDecNext &&
                           (holder->retireWanted || holder->stopping || holder->invalidating || holder->firstError);
      IOLockUnlock(holder->lock);
      if (closing) {
        order = after;
        break;
      }
    }
    after = 0;
    while (!order && (holder = aerialsHolderAfter(after))) {
      after = holder->holderOrder;
      IOLockLock(holder->lock);
      if (aerialsHealthyBeside(holder)) {
        holder->retireWanted = true;
        order = after;
        __atomic_fetch_add(&gVt.encoderParkedAerial, 1, __ATOMIC_RELAXED);
        IOLog("PianoVideoVT row66 share: encoder parks aerials session %u after a capacity refusal\n", holder->leased);
      }
      IOLockUnlock(holder->lock);
    }
  }
  IOLockUnlock(registry);
  if (order) piano_video_native_wake();
  return order;
}

bool encoderParkPending(unsigned order)
{
  IOLock *registry = holderRegistryLock();
  IOLockLock(registry);
  Session *holder = aerialsHolderAfter(order - 1);
  const bool pending = holder && holder->holderOrder == order;
  IOLockUnlock(registry);
  return pending;
}

int reserveEncoderLease(uint32_t codec, uint32_t *sid)
{
  const int rc = piano_video_native_encoder_reserve(codec, sid);
  if (!rc) __atomic_fetch_add(&gVt.encoderHeld, 1, __ATOMIC_ACQ_REL);
  return rc;
}

int closeEncoderLease(uint32_t sid)
{
  const int rc = piano_video_native_encoder_close(sid);
  __atomic_fetch_sub(&gVt.encoderHeld, 1, __ATOMIC_ACQ_REL);
  if (!rc) __atomic_add_fetch(&gVt.releaseGen, 1, __ATOMIC_ACQ_REL);
  return rc;
}

template <class CanWait>
int startEncoderHardware(const pianovideo::enc::Settings &settings, uint32_t width, uint32_t height,
                         uint32_t &sid, CanWait canWait)
{
  const uint64_t deadline = nowMs() + kEncoderParkWaitMs;
  for (unsigned retry = 0; ; ++retry) {
    int rc = reserveEncoderLease(settings.codec, &sid);
    if (!rc) {
      rc = canWait() ? piano_video_native_encoder_prepare(sid, &settings, width, height) : pianovideo::native::AdmissionCapacity;
      if (!rc) return 0;
      const int close = closeEncoderLease(sid);
      sid = 0;
      if (close) return close;
    }
    if (rc != pianovideo::native::AdmissionCapacity) return rc;
    if (retry == kVtHolders || nowMs() >= deadline || !canWait()) break;
    const unsigned order = parkAerialsForEncoder();
    if (!order) break;
    while (encoderParkPending(order) && nowMs() < deadline && canWait()) IOSleep(2);
    if (nowMs() >= deadline || !canWait()) break;
  }
  __atomic_fetch_add(&gVt.encoderBusyRefused, 1, __ATOMIC_RELAXED);
  IOLog("PianoVideoVT state: encoder start refused: native capacity exhausted\n");
  return pianovideo::native::AdmissionCapacity;
}
int startNative(Session *s,const Header &h,bool arbitrate,bool answer){
  IOLockLock(s->lock);const bool abandoned=s->abandoning;IOLockUnlock(s->lock);
  if(abandoned)return kDecodeError;
  // Only the handoff reservation refuses here. Whether the core has room (slot, load, backing) is the native layer's answer.
  const uint64_t gen=__atomic_load_n(&gVt.releaseGen,__ATOMIC_ACQUIRE);   // before the attempt: a release during it still counts
  Session *reserved=nativeReservation();
  int rc=reserved&&reserved!=s?-16:piano_video_native_open(&s->native);
  if(!rc&&!holdNative(s)){s->closeError=piano_video_native_close(s->native);s->native=0;rc=-16;}
  if(rc){
    releaseNative(s,true);   // drops only a self-reservation; never another session's registration
    s->arenaRefused=false;   // a lease refusal is answered by the holder's release, as before (the encoder closes without one)
    ++gVt.nativeBusy;gVt.lastNativeBusy=rc;gVt.lastBusyPid=s->client->pid;
    if(arbitrate&&rc==-16){bool handled=false;const int result=busyStart(s,h,handled);if(handled)return result;}
    if(answer)IOLog("PianoVideoVT state: dsta pid %d native lease refused %d (another session holds the core): this session falls back\n",s->client->pid,rc);
    return answer?startError(s,h,kDecoderUnavailable):rc;
  }
  s->leased=s->native;s->closeError=0;
  if(timingLock){
    IOLockLock(timingLock);timingSession=s;lastTimingId=s->leased;IOLockUnlock(timingLock);
  }
  if(const int prepareRc=piano_video_native_prepare(s->native,&s->config)){
    ++gVt.prepareFailed;s->closeError=piano_video_native_close(s->native);s->native=0;releaseNative(s,true);
    const bool capacity=(prepareRc==pianovideo::kErrNoMemory||prepareRc==pianovideo::native::AdmissionCapacity)&&!s->closeError;
    if(capacity){
      s->arenaRefused=true;s->refusalGen=gen;
      // Workload and arena refusals can use the same handoff as a full slot table.
      if(arbitrate){bool handled=false;const int result=busyStart(s,h,handled);if(handled)return result;}
    }
    if(capacity&&!s->grid&&aerialsClient(s->client)){
      // Keep the hardware decoder selected, as in the busy handoff. The
      // next picture can try the native lease again when memory is available.
      if(!s->leasePending){s->leasePending=true;++gVt.leasePending;countAdmission(s);}
      if(!answer)return kDecodeError;
      const bool replied=status(s->client,h,0);
      __atomic_fetch_add(replied?&s->client->stats().admitted:&s->client->stats().declined,1,__ATOMIC_RELAXED);
      IOLog("PianoVideoVT row66 share: dsta pid %d admitted lease-pending after arena refusal; status 0, software-decode 0\n",
        s->client->pid);
      if(!replied)fenceAbandoned(s);
      return replied?0:kDecodeError;
    }
    return answer?startError(s,h,kDecoderUnavailable):kDecoderUnavailable;
  }
  countAdmission(s);
  ++gVt.started;s->lastFrameMs=nowMs();
  IOLockLock(s->lock);
  thread_t t=nullptr;
  if(kernel_thread_start(worker,s,&t)!=KERN_SUCCESS){
    s->stopping=true;IOLockUnlock(s->lock);s->closeError=piano_video_native_close(s->native);s->native=0;releaseNative(s);
    return answer?startError(s,h,kNoMemory):kNoMemory;
  }
  s->started=s->workerRunning=true;thread_deallocate(t);
  s->direct=piano_video_native_direct(s->native,&s->copyReason);
  if(s->grid){
    s->grid->armRaw=s->direct;
    s->direct=false;
    s->copyReason=CopyReason::ExplicitCopy;
  }
  s->pipeline=!s->grid&&(s->selectedCodec==cc("avc1")||s->selectedCodec==cc("hvc1"))&&
    __atomic_load_n(&piano_video_vt_pipeline,__ATOMIC_ACQUIRE)&&!s->syncCompletion;
  const bool haveAttributes=s->grid?gridAttributes(s):attributes(s);
  const bool replied=answer?status(s->client,h,haveAttributes?0:kDecodeError):haveAttributes;
  auto *stats=decodeStats(s->selectedCodec);const auto &r=s->admittedFormat;
  if(answer&&haveAttributes&&replied&&s->guardWide&&!r.rate.den)__atomic_fetch_add(&stats->admitUnknown,1,__ATOMIC_RELAXED);
  if(answer)__atomic_fetch_add(haveAttributes&&replied?&s->client->stats().admitted:&s->client->stats().declined,1,__ATOMIC_RELAXED);
  if(!haveAttributes||!replied)fenceAbandoned(s);
  else{
    const bool resumed=s->leasePending;s->leasePending=false;s->arenaRefused=false;if(resumed)++gVt.leaseResumed;
    piano_log::logf("PianoVideoVT: ", "%s native session %u %ux%u coded %ux%u codec %08x profile %u level %u depth %u direct %u coded-rate %u/%llu source %s\n",
          s->grid?"dsts tile":"dsta",s->native,s->config.s.width,s->config.s.height,s->config.s.codedWidth,s->config.s.codedHeight,
          s->config.format(),s->config.s.profile,s->config.s.level,s->config.depth,unsigned(s->direct),
          r.rate.num,(unsigned long long)r.rate.den,r.rate.source);
    if(s->syncCompletion&&!s->client->aerialsSyncLogged){
      s->client->aerialsSyncLogged=true;
      IOLog("PianoVideoVT row66 sync-completion: dsta pid %d name %s native session %u codec %08x async-flag-cleared 1 pipeline 0 dfrm-reply-after-Demt-ACK 1 hardware-decode 1\n",
        s->client->pid,s->client->name,s->native,s->selectedCodec);
    }
    if(s->besideNative){
      // REA ledger 1 (round 2): the second of an aerials client's two native sessions. A session has no native id before its
      // native start, so the one line per admission is written here, where it names both sessions: this one's native id and
      // the healthy decoder's. 198 characters at the widest values.
      IOLog("PianoVideoVT row66 share: aerials pid %d: session %u beside healthy aerials session %u; second-session-admits %llu, both decode in hardware, each closes alone\n",
        s->client->pid,s->native,s->besideNative,(unsigned long long)gVt.secondAdmits);
      s->besideNative=0;
    }
  }
  IOLockUnlock(s->lock);
  return replied?0:kDecodeError;
}
// Called by the retiring holder's worker with its session lock held, after CLOSE released the core.
void answerAerialsPlusDec(Session *next,int handoffError){
  if(handoffError){
    Header h;h.type=cc("+dec");h.request=next->handoffRequest;memcpy(h.uuid,next->uuid,16);
    next->client->recordDecline();status(next->client,h,kUnsupported);fenceAbandoned(next);
  }else decoderAccept(next,next->handoffRequest);
}
void completeLeaseHandoff(Session *s){
  if(!s->retireWanted)return;
  s->parked=true;++gVt.parked;
  Session *next=s->successor,*plus=s->plusDecNext;if(!next&&!plus)return;
  // A picture error stops the old session, but native_close has already recovered the lease.
  // Only a failed CLOSE poisons the core and refuses the waiting decoder.
  const int handoffError=s->closeError;
  if(next&&next->client==s->client){
    answerAerialsPlusDec(next,handoffError);
    if(plus)answerAerialsPlusDec(plus,handoffError);
    IOLog("PianoVideoVT row66 share: aerials +dec handoff closed session %u status %d; successor admitted %u queued-plus %u\n",
      s->leased,handoffError,unsigned(!handoffError&&!next->abandoning),unsigned(plus!=nullptr));
    return;
  }
  if(!next){if(plus)answerAerialsPlusDec(plus,handoffError);return;}
  s->successor=nullptr;
  Header h;h.type=cc("dsta");h.request=next->handoffRequest;memcpy(h.uuid,next->uuid,16);
  IOLockLock(next->lock);const bool abandoned=next->abandoning;IOLockUnlock(next->lock);
  if(!abandoned){
    if(handoffError){releaseNative(next);startError(next,h,kDecoderUnavailable);}
    else startNative(next,h,false,true);
  }else releaseNative(next);
  IOLockLock(next->lock);next->yieldWanted=false;IOLockWakeup(next->lock,&next->yieldWanted,false);IOLockUnlock(next->lock);
  if(plus)answerAerialsPlusDec(plus,handoffError);
  IOLog("PianoVideoVT row66 share: player dsta completed after aerials close session %u status %d\n",s->leased,handoffError);
}
int start(Session *s,const Header &h,const uint8_t *m,uint32_t n) {
  const bool grid=h.type==cc("dsts");
  IOLockLock(s->lock);
  const bool started=s->started||s->stopping||(grid&&(s->yieldWanted||s->leasePending));
  IOLockUnlock(s->lock);
  if(started)return startError(s,h,kBadState);
  if(grid&&s->selectedCodec!=cc("hvc1"))return startError(s,h,kUnsupported);
  // Every vp09/av01 dsta counts before admission, stub or native (machdep.piano_video_vt_state).
  if(s->selectedCodec==cc("vp09"))++gVt.vp09Asked;
  if(s->selectedCodec==cc("av01"))++gVt.av01Asked;
  if((s->selectedCodec==cc("vp09")&&(!vp9NativeOn()||!codecAdmitted(s->selectedCodec)))||(s->selectedCodec==cc("av01")&&!av1NativeOn())){
    // piano-video-codecs stub lane: no native session exists for this fourcc (the codec's native switch off).
    // Record who asks, then refuse with the same status the code uses for an unsupported format, so VideoToolbox
    // takes its software decoder for this session.
    contract::FormatReport r;vtwire::ImageDescription d;contract::formatDescription(m,n,r,d);
    const uint32_t fourcc=s->selectedCodec;
    IOLog("vid-vp9: dsta request for %c%c%c%c %ux%u from pid %d (stub: refused, piano-video-codecs=%u)\n",
      char(fourcc>>24),char((fourcc>>16)&255),char((fourcc>>8)&255),char(fourcc&255),r.width,r.height,s->client->pid,
      __atomic_load_n(&piano_video_codecs_mask,__ATOMIC_ACQUIRE));
    return startError(s,h,kUnsupported);
  }
  s->wideHevcAtStart = wideHevcForDecode();
  s->wideAvcAtStart = s->wideHevcAtStart && piano_video_native_wide_avc();
  contract::FormatReport r;
  bool accepted = descriptor(s->client,s->wideHevcAtStart,s->wideAvcAtStart,hevcL61Enabled(),h,m,n,r,s->config);
  if (accepted && s->config.format()!=s->selectedCodec) {
    r.decision = "codec-mismatch";
    accepted = false;
  }
  auto *stats = decodeStats(s->selectedCodec);
  if (stats) {
    using A = pianovideo::codec::Admission;
    if (!accepted) {
      auto *counter = &stats->format;
      if (r.declinedEnvelope) {
        switch (r.admission) {
          case A::Timing: counter = &stats->unknown; break;
          case A::Level: counter = &stats->level; break;
          case A::Workload: counter = &stats->workload; break;
          default: counter = &stats->envelope; break;
        }
      }
      __atomic_fetch_add(counter, 1, __ATOMIC_RELAXED);
    }
    if (!accepted || frameLogging()) piano_log::logf("PianoVideoVT: ", "start codec %08x active %ux%u coded %ux%u profile %u level %u coded-rate %u/%llu source %s workload-units-per-sec %llu decision %s\n",
      s->selectedCodec,accepted?s->config.s.width:r.width,accepted?s->config.s.height:r.height,s->config.s.codedWidth,s->config.s.codedHeight,s->config.s.profile,s->config.s.level,r.rate.num,
      (unsigned long long)r.rate.den,r.rate.source,(unsigned long long)r.rate.workload,accepted ? "admit" : r.decision);
  }
  if (!accepted) {
    if (r.declinedEnvelope) {
      ++gVt.declined;
      gVt.lastDeclinedWidth = r.width;
      gVt.lastDeclinedHeight = r.height;
    } else {
      ++gVt.rejected;
      gVt.rejection = r.decision;
      gVt.lastRejectedCodec = s->selectedCodec;
      gVt.lastRejectedWidth = r.width;
      gVt.lastRejectedHeight = r.height;
      gVt.lastRejectedHevc = r.hevcDeclared;
      gVt.lastRejectedPid = s->client->pid;
    }
    // A well-formed stream may exceed the hardware budget. VT can then try
    // its next decoder at session creation. Malformed input keeps its old status.
    return startError(s,h,webKitFallback(s) && r.declinedEnvelope ? kDecoderUnavailable : kUnsupported);
  }
  s->admittedFormat=r;s->handoffRequest=h.request;
  delete s->grid;
  s->grid=grid?new Grid():nullptr;
  if(grid&&(!s->grid||!sharedLock(gridWriteLock)))return startError(s,h,kNoMemory);
  // Only ordinary dsta can be answered by a deferred lease handoff.
  return startNative(s,h,!grid,true);
}
// Called with client and session locks held. A single scalar error retires
// the current VT frame. The worker still drains earlier frames and their ACKs.
int declineStream(Session *s, const char *reason) {
  if (!s->admissionDecline) {
    s->admissionDecline = reason;
    s->client->recordDecline();
  }
  // WebCore 27.3 VideoMediaSampleRenderer requests a flush for
  // kVTInvalidSessionErr. UnsupportedDataFormat on a live sample is fatal.
  return webKitFallback(s) ? kBadState : kUnsupported;
}
// Called under the client and session locks. Media time can run ahead of
// playback across a seek or preroll. Feed measured demand to the clock vote.
// The admission share stays fixed and outstanding credits bound the queue.
uint32_t meterCadence(Session *s, const contract::InputReport &r) {
  using namespace pianovideo;
  const uint32_t shown = codec::shownMacroblocks(s->config), units = shown * r.picture.decodeFrames;
  uint32_t milliFps, mediaMbps;
  const bool hot = s->cadence.observe(r.clock,milliFps,s->config.s.maxReorder,units,codec::kCoreMbps,&mediaMbps);
  if (!milliFps) {
    // Zero on submit leaves the previous vote in place. When the meter
    // loses its timeline, restore the admitted vote once until the first
    // complete window on the new timeline, even across repeated short seeks.
    if (!s->cadenceMilliFps || s->cadence.samples > 1) return 0;
    s->cadenceMilliFps = 0;
    return uint32_t(codec::sessionMbps(s->config));
  }
  s->cadenceMilliFps = milliFps;
  if (auto *stats = decodeStats(s->selectedCodec))
    __atomic_store_n(&stats->measuredMilliFps,milliFps,__ATOMIC_RELAXED);
  // The diagnostic uses the active picture. The vote includes coded padding
  // and all decoded pictures in a packed sample.
  const uint64_t load = uint64_t(mediaMbps) * codec::frameMacroblocks(s->config) / shown;
  if (frameLogging() && hot && shouldLogMeasuredRate(nowUs()))
    IOLog("PianoVideoVT measured demand codec %08x millifps %u clock %u pending %u workload-units-per-sec %llu\n",
          s->selectedCodec,milliFps,unsigned(r.clock.source),s->frames.pending,(unsigned long long)load);
  return load > UINT32_MAX ? UINT32_MAX : uint32_t(load);
}
// Keep AU parsing separate from the selector's reply frame on the kernel stack.
__attribute__((noinline))
int queue(Session *s,const uint8_t *m,uint32_t n,uint64_t request,contract::InputReport &r,Canvas *canvas=nullptr,uint32_t id=0){
  const uint32_t cap=contract::auCapBytes();
  const bool admitted=contract::inputRequest(m,n,r,&s->config,&s->formatScratch,cap,canvas?&canvas->region:nullptr);
  if(r.bytes>gVt.largestAu)gVt.largestAu=r.bytes;   // recorded on both paths, so refused oversize AUs count too
  IOLockLock(s->lock);
  if (s->admissionDecline) {
    const int error=webKitFallback(s) ? kBadState : admitted ? kUnsupported : kBadData;
    if (error!=kBadData) r.decision=s->admissionDecline;
    IOLockUnlock(s->lock); return error;
  }
  if (!admitted) {
    int error = kBadData;
    if (!canvas && s->started && !s->stopping && webKitFallback(s) &&
        (r.overEnvelope || (r.bytes > cap && !strcmp(r.decision, "sample-not-qualified")))) {
      r.decision = "declined-frame-envelope";
      error = declineStream(s, r.decision);
    }
    IOLockUnlock(s->lock); return error;
  }
  const auto unavailable=[&]{
    return !s->started||s->stopping||s->retireWanted||s->leasePending||s->firstError||s->finishWanted||
      s->frames.pending==pianovideo::stream::Credits||s->frames.find(uint64_t(r.token));
  };
  const bool first=s->frames.accepted==0;
  if(unavailable()){
    IOLockUnlock(s->lock);r.decision="state-or-credit-or-duplicate";return kBadState;
  }
  namespace hevc = pianovideo::decode::hevc;
  auto entry=s->entry;
  bool skip=false,restart=false;
  if(s->config.isHevc()){
    restart=r.restart&&r.picture.nalType==hevc::Cra;
    const auto admission=entry.admit(restart?hevc::BlaWithLeading:r.picture.nalType);
    if(admission==hevc::Admission::Refuse){
      IOLockUnlock(s->lock);r.decision="first-picture-not-IRAP";return kBadData;
    }
    skip=admission==hevc::Admission::Skip;
  }else if(first&&!r.picture.intra){   // as Apple's decoder on a Mac: an I picture starts a stream, IDR or not
    IOLockUnlock(s->lock);r.decision="first-picture-not-intra";return kBadData;
  }
  IOLockUnlock(s->lock);
  SamplePool::Lease storage;
  uint32_t normalized=0;
  if(!skip){
    const uint32_t prefix=first?r.picture.prefixBytes:0;
    const uint32_t bytes=r.picture.annexBytes;
    if(!bytes||bytes>cap||prefix>cap-bytes){r.decision="sample-not-qualified";return kBadData;}
    const uint32_t capacity=bytes+prefix;
    storage=s->client->samples.sample(capacity);
    if(!storage.data()){r.decision="sample-storage-unavailable";return kNoMemory;}
    normalized=pianovideo::codec::normalize(r.data,r.bytes,storage.data(),capacity,s->config,first,restart);
    if(!normalized){r.decision="normalize-failed";return kBadData;}
    if(canvas&&!canvas->acquire(s,id)){r.decision="tile-canvas";return kBadData;}
  }
  IOLockLock(s->lock);
  if(s->admissionDecline){
    r.decision=s->admissionDecline;
    const int error=webKitFallback(s)?kBadState:kUnsupported;
    IOLockUnlock(s->lock);return error;
  }
  if(unavailable()){
    IOLockUnlock(s->lock);r.decision="state-or-credit-or-duplicate";return kBadState;
  }
  // The caller's own flag decides who completes the picture. Without the asynchronous bit it reads the picture as soon as
  // VTDecompressionSessionDecodeFrame returns, and VideoToolbox has no wait of its own behind the decoder call (27.3:
  // only Invalidate and a format change wait), so the dfrm reply must follow the Demt ACK, in a pipelined session too.
  // Row 66: a sync-completion client's frames are synchronous originals whatever flag the
  // guest set, so its dfrm reply waits for the Demt ACK and no frame is tracked at DecodeFrame's return.
  const uint32_t flags=!canvas&&s->syncCompletion?(r.flags&~1u):r.flags;
  auto *record=s->frames.accept(uint64_t(r.token),flags,false);
  if(!record){IOLockUnlock(s->lock);r.decision="credit-or-duplicate";return kBadState;}
  record->completion.begin(flags,request,nowMs());s->lastFrameMs=nowMs();
  const unsigned index=unsigned(record-s->frames.frames);
  if(canvas){
    s->grid->tile[index]=*canvas;
    *canvas={};
  }
  s->entry=entry;
  if(first){s->firstNal=r.picture.nalType;s->firstBytes=normalized;}
  s->inputs[index]={static_cast<SamplePool::Lease &&>(storage),normalized};
  s->inputs[index].dropNoOutput=skip;
  using pianovideo::stream::Visibility;
  s->inputs[index].visibility=r.picture.hiddenOnly?Visibility::HiddenOnly:
                              r.picture.hasHidden?Visibility::Mixed:Visibility::Unknown;
  const uint64_t acceptedUs=nowUs();
  s->inputs[index].acceptedUs=acceptedUs;
  if(!skip)s->inputs[index].mediaMbps=meterCadence(s,r);
  for (unsigned i=0;i<s->ackCount;++i) s->latency.add(timing::AckAccept,s->pendingAckUs[i],acceptedUs);
  s->ackCount=0;
  // Successful admission returns with the session lock held through reply
  // enqueue/publication. Error paths unlock themselves. This also prevents an
  // unrelated worker failure from settling an unpublished frame too early.
  if (!skip&&frameLogging()) logAdmittedSample(s,r,s->inputs[index].storage.data(),normalized);
  // IINA.md: FFmpeg/mpv (libavcodec videotoolbox) build every sample with 0 size and 0 timing
  // entries, so Apple's serializer sends no ssiz/stia. Note the shape once per session, not per frame.
  if(frameLogging()&&r.sampleTableAbsent&&!s->loggedFFmpegSample){s->loggedFFmpegSample=true;
    IOLog("vt: dfrm without ssiz/stia (FFmpeg-style sample): accepted\n");}
  droidvm_vthost_frames_in=droidvm_vthost_frames_in+1;return 0;
}
__attribute__((noinline))
int admitSample(Session *s,const Header &h,const uint8_t *m,uint32_t n,uint32_t canvasID=0) {
  auto &r=s->client->inputScratch;
  Canvas canvas;
  const int error=queue(s,m,n,h.request,r,s->grid?&canvas:nullptr,canvasID);
  if(error&&s->grid)vtsurface::release(canvas.target);
  r.data=nullptr;    // the snapshot is owned only for this selector call
  // A rejected request belongs to Apple's immediate error completion path.
  // Returning an error and later sending Demt would complete it twice.
  // AVC-4K.md: the message and sample sizes of a refused frame say whether the guest sends an AU above the 1 MiB bound
  // in one message (the next gap for high-rate 4K IDR pictures). Errors only, so not at the picture rate.
  if(error){
    if(r.decision&&!strcmp(r.decision,"sample-not-qualified")&&r.bytes>contract::auCapBytes())++gVt.refusedAuCap;
    ++gVt.refusedSamples;
    gVt.sampleDecision=r.decision?r.decision:"-";gVt.sampleStatus=error;gVt.samplePid=s->client->pid;
    gVt.sampleCodec=s->selectedCodec;gVt.sampleWidth=s->config.s.width;gVt.sampleHeight=s->config.s.height;
    gVt.sampleBytes=r.bytes;gVt.sampleBehind=s->frames.accepted;
    piano_log::logf("PianoVideoVT: ", "%s refused request %llu message-bytes %u sample-bytes %u au-cap %u decision %s status %d pid %d token %lld flags %u\n",
      s->grid?"dtil":"dfrm",h.request,n,r.bytes,contract::auCapBytes(),r.decision?r.decision:"-",error,s->client->pid,(long long)r.token,h.flags);
  }
  if(error)return error;
  auto *f=s->frames.find(uint64_t(r.token));
  const bool synchronous=f->completion.synchronous;
  const bool deferred=synchronous||!s->frames.replyReady()||s->frames.nextAdmission()!=f;
  bool sent=false;
  if(synchronous){
    if (frameLogging())
      IOLog("PianoVideoVT V9: sync admitted token %llu request %llu worker-ready 1 selector-return 1 deadline-ms 8000\n",uint64_t(r.token),h.request);
  }else if(deferred){
    constexpr unsigned budget=900;   // the guest gives an asynchronous dfrm reply 1.1 s
    auto &in=s->inputs[unsigned(f-s->frames.frames)];in.reply=h.request;in.deadline=nowMs()+budget;
    if (frameLogging())
      IOLog("PianoVideoVT V7e: admission held token %llu request %llu live %u pending %u deadline-ms %u selector-return 1\n",
      uint64_t(r.token),h.request,s->frames.published(),s->frames.pending,budget);
  }else sent=answerAdmission(s,*f,h.request);
  const bool published=sent&&!s->stopping;
  if(s->grid&&(deferred||sent))++s->grid->accepted;
  IOLockUnlock(s->lock);
  if ((!sent && !deferred) || frameLogging())
    IOLog("PianoVideoVT V6: dfrm request %llu token %llu decision %s status %d reply-enqueued %u published %u\n",
    h.request,uint64_t(r.token),r.decision,error,unsigned(sent),unsigned(published));
  return deferred||sent?0:kDecodeError;
}
void inventory(Client *c,const Header &h) {
  struct ReplyBuf { uint8_t data[4096]; };
  Plist *p=new Plist();ReplyBuf *buf=p?new ReplyBuf():nullptr;
  if(!p||!buf){delete p;delete buf;status(c,h,kNoMemory);return;}
  int entries[5]={};
  const bool ready=piano_video_native_ready();
  const bool wideHevc=wideHevcForDecode();
  const bool offerHevc=c->identity.offersHevc(wideHevc);
  unsigned n=0;
  if(h.type==cc("decs")&&ready){
    entries[n++]=contract::inventoryEntry(*p,false,wideAvcForDecode());
    if(offerHevc)entries[n++]=contract::inventoryEntry(*p,true,c->identity.advertisesWideHevc(wideHevc),hevcL61Enabled());
  }
  // Chrome registers supplemental VP9 before probing hardware support.
  // The inventory exposes the VP9 candidate to VideoToolbox and dcap describes its profile.
  const uint32_t mask=__atomic_load_n(&piano_video_codecs_mask,__ATOMIC_ACQUIRE);
  if(h.type==cc("decs")&&ready&&(mask&1u))entries[n++]=stubInventoryEntry(*p,cc("vp09"));
  if(h.type==cc("decs")&&ready&&(mask&2u))entries[n++]=stubInventoryEntry(*p,cc("av01"));
  if(h.type==cc("decs")&&ready&&offerHevc)entries[n++]=contract::softwareHevcEntry(*p);
  const int list=p->array(entries,n);
  Writer w(buf->data,sizeof buf->data);w.header(h.type,FlagReply,h.uuid,h.request);w.plist(h.type==cc("decs")?cc(",dec"):cc(",enc"),*p,list);w.u32(cc(",ver"),6);send(c,w,buf->data);delete buf;delete p;
  if(!frameLogging())return;
  IOLog("PianoVideoVT V9: inventory version6 avc1%s ready %u encoders0 rating400 (pid %d) avc-level %u\n",offerHevc?" hvc1 hev1":"",unsigned(ready),c->pid,
    pianovideo::codec::avcMaxLevel(wideAvcForDecode()));
  if(mask&&h.type==cc("decs")&&ready)
    IOLog("vid-vp9: decs inventory advertises %s to the browser's hardware probe (pid %d)\n",mask==3u?"vp09 and av01":(mask&1u?"vp09":"av01"),c->pid);
}
void capabilities(Client *c,const Header &h,const uint8_t *m,uint32_t n){
  int32_t codec=0,version=0;
  const bool wideHevc=wideHevcForDecode();
  const bool haveCodec=paramS32(m,n,cc(",cod"),codec);
  const uint32_t fourcc=contract::decoderCodec(uint32_t(codec));
  const bool supported=haveCodec&&codecAdmitted(fourcc)&&
    paramS32(m,n,cc(",ver"),version)&&version==6&&piano_video_native_ready()&&
    (fourcc!=cc("hvc1") || c->identity.offersHevc(wideHevc));
  if(!supported){status(c,h,kUnsupported);return;}
  struct ReplyBuf { uint8_t data[2048]; };
  Plist *p=new Plist();ReplyBuf *buf=p?new ReplyBuf():nullptr;
  if(!p||!buf){delete p;delete buf;status(c,h,kNoMemory);return;}
  const bool stub=(fourcc==cc("av01")&&!av1NativeOn())||(fourcc==cc("vp09")&&!vp9NativeOn());   // piano-video-codecs: the stub lane's fourccs
  const bool hevc=fourcc==cc("hvc1");
  const bool wide=fourcc==cc("avc1")?wideAvcForDecode():wideHevc;
  const bool hevcL61=hevcL61Enabled();
  const int root=stub?stubCapabilities(*p):fourcc==cc("vp09")?vp9Capabilities(*p):fourcc==cc("av01")?av1Capabilities(*p):contract::capabilities(*p,hevc,hevc?c->identity.advertisesWideHevc(wide):wide,hevcL61);Writer w(buf->data,sizeof buf->data);
  w.header(h.type,FlagReply,h.uuid,h.request);w.s32(cc(",err"),0);w.u32(cc(",ver"),6);w.plist(cc(",dca"),*p,root);send(c,w,buf->data);delete buf;delete p;
  if(!frameLogging())return;
  if(fourcc==cc("vp09")&&!stub){IOLog("vid-vp9: dcap codec vp09 version6 native vp9-native-switch 1 profiles 0/2 (pid %d)\n",c->pid);return;}
  if(fourcc==cc("av01")&&!stub){IOLog("vid-vp9: dcap codec av01 version6 native av1-native-switch 1 profile0 Main (pid %d)\n",c->pid);return;}
  if(stub){IOLog("vid-vp9: dcap codec %08x version6 stub-offered piano-video-codecs=%u native-owner-unchanged 1 (pid %d)\n",
    fourcc,__atomic_load_n(&piano_video_codecs_mask,__ATOMIC_ACQUIRE),c->pid);return;}
  if(wide&&!hevc)IOLog("PianoVideoVT AVC-4K: dcap codec %08x AVC-admission-level%u geometry8192x4352 runtime-unqualified 1 (pid %d)\n",uint32_t(codec),pianovideo::codec::avcMaxLevel(wide),c->pid);
  else if(wide)IOLog("PianoVideoVT wide: dcap codec %08x HEVC-admission-level%u geometry8192x4352 runtime-unqualified 1\n",uint32_t(codec),pianovideo::codec::hevcMaxLevel(wide,hevcL61));
  else IOLog("PianoVideoVT V9d: dcap codec %08x version6 metadata-only native-owner-unchanged 1 HEVC-admission-level120 geometry1920x1080 runtime-unqualified 1\n",uint32_t(codec));
}
// `owned` is the live decoder a UsingHardwareAcceleratedVideoDecoder query is about (its UUID), when it has one.
void properties(Client *c,const Header &h,bool value,Session *owned=nullptr) {
  Plist *p=new Plist();if(!p){status(c,h,kNoMemory);return;}uint8_t b[512];int root;
  if(value){
    Session *s=owned;bool hardware=false;
    if(s){IOLockLock(s->lock);hardware=(s->started||s->leasePending||s->yieldWanted)&&!s->stopping;IOLockUnlock(s->lock);}
    root=p->boolean(hardware);
  }
  else{
    const int keys[]={p->string("PropertyType"),p->string("ReadWriteStatus")};const int values[]={p->string("Boolean"),p->string("ReadOnly")};
    const int name=p->string("UsingHardwareAcceleratedVideoDecoder"),type=p->dict(keys,values,2);root=p->dict(&name,&type,1);
  }
  Writer w(b,sizeof b);w.header(h.type,FlagReply,h.uuid,h.request);w.s32(cc(",err"),0);w.plist(value?cc(",val"):cc(",sup"),*p,root);send(c,w,b);delete p;
}
}
extern "C" {
#ifdef KERNEL
IOService **piano_video_surface_root_slot(void){static IOService *root=nullptr;return &root;}
#endif
void piano_video_vt_release_surface_root(void){vtsurface::releaseSurfaceRoot();}
bool droidvm_vthost_available(void){return piano_video_native_ready();}
void *droidvm_vthost_client_open(void *transport,bool (*sendFn)(void *,const uint8_t *,uint32_t),task_t task,int pid,vtclient::Identity identity) {
  Client *c=new Client();if(!c)return nullptr;
  c->lock=IOLockAlloc();
  if(!c->lock||!c->samples.ready()){
    if(c->lock)IOLockFree(c->lock);
    delete c;return nullptr;
  }
  c->transport=transport;c->send=sendFn;c->task=task;c->pid=pid;c->identity=identity;
  proc_name(pid,c->name,sizeof c->name);   // row 66: the +dec gate reads it; empty when the process cannot be named
  return c;
}
SamplePool *droidvm_vthost_sample_pool(void *host){return &static_cast<Client *>(host)->samples;}
void droidvm_vthost_client_close(void *host){Client *c=static_cast<Client *>(host);if(!c)return;encoder::destroy(c->encoderSession);
  for(Session *&s:c->live){destroy(s);s=nullptr;}
  for(auto *&p:c->parked){destroy(p);p=nullptr;}
  IOLockFree(c->lock);delete c;}
bool piano_video_vt_timing_init(){timingLock=IOLockAlloc();return timingLock!=nullptr;}
void piano_video_latency_report(char *text,unsigned long size){
  timing::Histogram snapshot;
  IOLockLock(timingLock);
  const uint32_t sid=lastTimingId;
  (timingSession?timingSession->latency:lastLatency).snapshot(snapshot);
  IOLockUnlock(timingLock);
  unsigned long used=0;
  auto append=[&](const char *fmt,auto... args){
    if(used<size){
      const int n=snprintf(text+used,size-used,fmt,args...);
      if(n>0) used+=static_cast<unsigned>(n);
    }
  };
  append("session %08x bucket-upper-us",sid);
  for(auto bound:timing::upperUs) append(" %u",bound);
  append(" %s","inf");
  const char *names[]={"accept-submit","submit-EBD","submit-FBD","FBD-copied","FBD-direct-installed",
                       "ready-guest-ACK","ACK-next-accept","submit-interval"};
  static_assert(sizeof(names)/sizeof(*names)==timing::Stages);
  for(unsigned stage=0;stage<timing::Stages;++stage){
    append("\n%s",names[stage]);
    for(auto n:snapshot.counts[stage]) append(" %llu",(unsigned long long)n);
  }
}
void piano_video_vt_timing_report(char *text,unsigned long size){
  struct Range {
    uint64_t min=UINT64_MAX, sum=0, max=0;
    void add(uint64_t v){ if (v<min) min=v; sum+=v; if (v>max) max=v; }
  } ranges[4];
  IOLockLock(timingLock);
  const unsigned count=historyCount;
  for (unsigned i=0;i<count;++i) {
    const auto &t=history[i];
    ranges[0].add(t.lookup);ranges[1].add(t.copy);ranges[2].add(t.close);ranges[3].add(t.ack);
  }
  IOLockUnlock(timingLock);
  snprintf(text,size,"copy-frames %u min/avg/max",count);
  const char *names[]={"lookup-us","map-copy-unmap-us","close-us","demt-ack-wait-us"};
  for(unsigned i=0;i<4;++i){
    const unsigned long used=strlen(text);
    if (used+1>=size) break;
    const auto &r=ranges[i];
    snprintf(text+used,size-used," %s %llu/%llu/%llu",names[i],count?r.min:0,count?r.sum/count:0,r.max);
  }
}
void piano_video_vt_report(char *text,unsigned long size){
  const VtStats &v=gVt;
  // Video multi-session (c): the native layer's per-slot lease phases, joined (Idle is 0), for the tail fields below.
  char slotPhases[4 * pianovideo::stream::kMaxNativeSessions + 1] = {};
  unsigned at = 0;
  for (unsigned i = 0; i < piano_video_native_slot_count() && at + 4 < sizeof slotPhases; ++i)
    at += unsigned(snprintf(slotPhases + at, sizeof slotPhases - at, "%s%u", i ? "/" : "", piano_video_native_slot_phase(i)));
  snprintf(text,size,"park-ms %u created %llu refused-client-busy %llu refused-other %llu started %llu declined-envelope %llu rejected-format %llu "
    "native-busy %llu prepare-failed %llu closed %llu parked %llu parked-frames %llu retired %llu frames-in %u frames-out %u errors %u "
    "last-error stage %u value %d last-refused pid %d idle-ms %llu pending %u last-declined %ux%u last-native-busy pid %d rc %d"
    " au-cap %u largest-au %llu au-refused-over-cap %llu message-refused %llu lease-recovered %llu"
    " share-handoffs %llu lease-pending %llu lease-resumed %llu retired-on-second-dec %llu quiet-wait-timeouts %llu in-flight-max %u replies-at-accept %llu out-of-order-prevented %llu"
    " native-live %u concurrent-high-water %u second-session-admits %llu"
    " refused-load %llu refused-iova %llu hfi-stale %llu slot-phases %s"
    " encoder-parked-aerial %llu encoder-busy-refused %llu arena-refusal-reasks %llu encoder-held %u\n",
    __atomic_load_n(&piano_video_vt_park_ms,__ATOMIC_ACQUIRE),(unsigned long long)v.created,(unsigned long long)v.refusedBusy,
    (unsigned long long)v.refusedOther,(unsigned long long)v.started,(unsigned long long)v.declined,(unsigned long long)v.rejected,
    (unsigned long long)v.nativeBusy,(unsigned long long)v.prepareFailed,(unsigned long long)v.closed,(unsigned long long)v.parked,
    (unsigned long long)v.parkedFrames,(unsigned long long)v.retired,droidvm_vthost_frames_in,__atomic_load_n(&droidvm_vthost_frames_out,__ATOMIC_RELAXED),droidvm_vthost_errors,
    droidvm_vthost_error_stage,droidvm_vthost_error_value,v.lastRefusedPid,(unsigned long long)v.lastRefusedIdleMs,v.lastRefusedPending,
    v.lastDeclinedWidth,v.lastDeclinedHeight,v.lastBusyPid,v.lastNativeBusy,
    contract::auCapBytes(),(unsigned long long)v.largestAu,(unsigned long long)v.refusedAuCap,(unsigned long long)v.refusedMessage,
    (unsigned long long)piano_video_lease_recovered,(unsigned long long)v.handoffs,(unsigned long long)v.leasePending,
    (unsigned long long)v.leaseResumed,(unsigned long long)v.retired2nd,(unsigned long long)v.quietTimeouts,
    __atomic_load_n(&v.inFlightMax,__ATOMIC_RELAXED),(unsigned long long)__atomic_load_n(&v.repliesAtAccept,__ATOMIC_RELAXED),
    (unsigned long long)__atomic_load_n(&v.orderPrevented,__ATOMIC_RELAXED),nativeLive(),
    __atomic_load_n(&v.concurrentHighWater,__ATOMIC_RELAXED),(unsigned long long)v.secondAdmits,
    piano_video_native_refused_load(),piano_video_native_refused_iova(),piano_video_native_hfi_stale(),slotPhases,
    (unsigned long long)__atomic_load_n(&v.encoderParkedAerial,__ATOMIC_RELAXED),(unsigned long long)__atomic_load_n(&v.encoderBusyRefused,__ATOMIC_RELAXED),
    (unsigned long long)v.arenaRefusalReasks,__atomic_load_n(&v.encoderHeld,__ATOMIC_ACQUIRE));
  // piano-video-codecs (non-zero only): who asked for a stub VP9/AV1 session.
  if(__atomic_load_n(&piano_video_codecs_mask,__ATOMIC_ACQUIRE)){
    const unsigned long used=strlen(text);
    if(used+1<size)snprintf(text+used,size-used,"vp09-asked %llu av01-asked %llu\n",
      (unsigned long long)v.vp09Asked,(unsigned long long)v.av01Asked);
  }
  if (v.rejected) {
    const unsigned long used=strlen(text);
    const uint32_t f=v.lastRejectedCodec;
    if(used+1<size)snprintf(text+used,size-used,"last-rejected %c%c%c%c %ux%u decision %s pid %d\n",
      char(f>>24),char((f>>16)&255),char((f>>8)&255),char(f&255),v.lastRejectedWidth,v.lastRejectedHeight,v.rejection,v.lastRejectedPid);
    // A professional camera's 4:2:2 is profile 4, chroma 2: the core has no such profile (docs/drivers/video.md).
    const unsigned long named=strlen(text);
    if(v.lastRejectedHevc&&named+1<size)snprintf(text+named,size-named,"last-rejected-hevc profile %u chroma %u bits %u\n",
      v.lastRejectedHevc>>16,(v.lastRejectedHevc>>8)&255,v.lastRejectedHevc&255);
  }
  if (v.refusedSamples) {
    const unsigned long used=strlen(text);
    const uint32_t f=v.sampleCodec;
    if(used+1<size)snprintf(text+used,size-used,"refused-samples %llu last %c%c%c%c %ux%u decision %s status %d bytes %u behind %u pid %d\n",
      (unsigned long long)v.refusedSamples,char(f>>24),char((f>>16)&255),char((f>>8)&255),char(f&255),v.sampleWidth,v.sampleHeight,
      v.sampleDecision,v.sampleStatus,v.sampleBytes,v.sampleBehind,v.samplePid);
  }
  if (v.failedCodec) {
    const unsigned long used=strlen(text);
    const uint32_t f=v.failedCodec;
    if(used+1<size)snprintf(text+used,size-used,"last-failed %c%c%c%c coded %ux%u bits %u profile %u level %u dpb %u pictures %u "
      "first-nal %u first-bytes %u inputs %u\n",
      char(f>>24),char((f>>16)&255),char((f>>8)&255),char(f&255),v.failedWidth,v.failedHeight,v.failedBits,v.failedProfile,
      v.failedLevel,v.failedDpb,v.failedPictures,v.failedNal,v.failedBytes,v.failedInputs);
  }
  DecodeStats *codecs[] = {&avcStats, &hevcStats, &vp9Stats};
  for (auto *stats : codecs) {
    const unsigned long used = strlen(text);
    if (used + 1 >= size) break;
    const auto read = [](const unsigned long long &v) { return __atomic_load_n(&v, __ATOMIC_RELAXED); };
    snprintf(text+used,size-used,"%s admitted-narrow %llu admitted-wide %llu frames-out %llu "
      "declined-rate-high %llu declined-rate-unknown %llu declined-level %llu declined-workload %llu declined-envelope %llu rejected-format %llu "
      "admit-unknown %llu declined-rate-measured %llu measured-millifps %llu admitted-level-high %llu\n",
      stats == &vp9Stats ? "vp9" : stats == &avcStats ? "avc" : "hevc", read(stats->narrow),read(stats->wide),read(stats->frames),
      read(stats->rate),read(stats->unknown),read(stats->level),read(stats->workload),read(stats->envelope),read(stats->format),
      read(stats->admitUnknown),read(stats->measuredTrips),read(stats->measuredMilliFps),read(stats->admittedLevelHigh));
  }
  const char *names[] = {"webkit-gpu","chrome-gpu","vt-xpc","other"};
  for (unsigned i=0; i<sizeof names / sizeof names[0]; ++i) {
    const unsigned long used=strlen(text);
    if (used+1>=size) break;
    const auto &stats=clientStats[i];
    snprintf(text+used,size-used,"%s admitted %llu declined %llu frames-out %llu\n",names[i],
             __atomic_load_n(&stats.admitted,__ATOMIC_RELAXED),__atomic_load_n(&stats.declined,__ATOMIC_RELAXED),
             __atomic_load_n(&stats.frames,__ATOMIC_RELAXED));
  }
  const auto output=[&](const char *name,const OutputCounts &counts){
    const unsigned long used=strlen(text);
    const auto direct=__atomic_load_n(&counts.direct,__ATOMIC_RELAXED);
    const auto copied=__atomic_load_n(&counts.copied,__ATOMIC_RELAXED);
    if(used+1<size)snprintf(text+used,size-used,"%s hw_decode_frames %llu zero_copy_frames %llu cpu_copy_frames %llu\n",
                            name,direct+copied,direct,copied);
  };
  output("all",v.images);
  output("hevc-3840x2160",v.hevcUhd);
  const unsigned long used=strlen(text);
  if(used+1<size)snprintf(text+used,size-used,"encoder_direct_inputs %llu encoder_staged_inputs %llu\n",
      __atomic_load_n(&v.encoderDirect,__ATOMIC_RELAXED),__atomic_load_n(&v.encoderStaged,__ATOMIC_RELAXED));
  for(unsigned i=0;i<unsigned(CopyReason::Count);++i){
    const unsigned long used=strlen(text);
    if(used+1>=size)break;
    const auto count=__atomic_load_n(&copiedByReason[i],__ATOMIC_RELAXED);
    if(count)snprintf(text+used,size-used,"cpu-copy-reason %s %llu\n",copyReasonName(CopyReason(i)),count);
  }
}
void piano_video_encoder_refusals(char *text,unsigned long size){encoder::refusals.report(text,size);}
void droidvm_vthost_uuid_removed(void *host,const uint8_t *uuid){
  auto *c=static_cast<Client *>(host);
  if(!c)return;
  IOLockLock(c->lock);
  reapAbandonedDecoder(c);
  if(Session *live=findSession(c,uuid))abandonDecoder(c,live);
  unsigned slot=0;
  if(Session *p=parkedSession(c,uuid,&slot)){c->parked[slot]=nullptr;destroy(p);}
  if(auto *s=encoder::encoderFor(c,uuid)) encoder::abandonSession(c,s);
  IOLockUnlock(c->lock);
}
static int droidvm_vthost_message_impl(void *host,const uint8_t *m,uint32_t n,const uint32_t *ids,unsigned surfaces);
int droidvm_vthost_message(void *host,const uint8_t *m,uint32_t n,const uint32_t *ids,unsigned surfaces) {
  const int rc=droidvm_vthost_message_impl(host,m,n,ids,surfaces);
  piano_video_native_wake();   // every guest message may have made worker-visible state; the workers re-check
  return rc;
}
static int droidvm_vthost_message_impl(void *host,const uint8_t *m,uint32_t n,const uint32_t *ids,unsigned surfaces) {
  Client *c=static_cast<Client *>(host);Header h;if(!c||!m)return -1;
  if(n>contract::kMaxMessageBytes){++gVt.refusedMessage;return -1;}   // counted only for the size case
  if(!header(m,n,h))return -1;
  if(h.type==cc("dcan")){
    if(frameLogging()) IOLog("PianoVideoVT V5b: dcan received request %llu pid %d bytes %u flags %u\n",h.request,c->pid,n,h.flags);
    if(h.flags!=FlagRequest&&h.flags!=0){
      IOLog("PianoVideoVT V5b: dcan request %llu pid %d decision message-flags status -1 transport-rejected 1 no-answer 1\n",h.request,c->pid);
      return -1;
    }
  }
  if(!contract::message(m,n)){
    if(h.type==cc("dfrm")||h.type==cc("dtil")){
      IOLockLock(c->lock);
      if(Session *owner=findSession(c,h.uuid))owner->discardFragments();
      IOLockUnlock(c->lock);
    }
    if(h.type==cc("dcan"))IOLog("PianoVideoVT V5b: dcan request %llu pid %d decision message-layout status -1 transport-rejected 1 no-answer 1\n",h.request,c->pid);
    return -1;
  }
  if(pianovideo::vtencode::operation(h.type)){
    IOLockLock(c->lock);
    if(piano_video_native_encoder_enabled()||c->encoderSession){
      reapAbandonedDecoder(c);
      const int rc=encoder::dispatch(c,h,m,n,ids,surfaces);
      IOLockUnlock(c->lock);
      return rc;
    }
    IOLockUnlock(c->lock);
  }
  Session *s=findSession(c,h.uuid);
  if(h.flags==FlagGuestReply){
    // Video multi-session (d): a reply reaches the live decoder that owns the reply's UUID, whichever slot it is in.
    if(!s)return -1;
    int32_t error=kDecodeError;paramS32(m,n,cc(",err"),error);Param uuid;bool hasSurface=false;
    if(h.type==cc("Dbuf")&&!error){
      hasSurface=surfaces==1&&ids&&ids[0]&&param(m,n,cc(",uui"),uuid)&&uuid.type==cc("=uui")&&uuid.size==16;
      if(!hasSurface)error=kDecodeError;
    }
    IOLockLock(s->lock);
    auto &e=s->emitted;
    const bool emitted=e.ack.matches(h.request,h.type);
    auto &guest=emitted?e.ack:s->guest;
    if(!guest.matches(h.request,h.type)||guest.expired(nowMs())||s->abandoning||(s->stopping&&h.type!=s->emitType())){
      IOLockUnlock(s->lock);return -1;
    }
    const uint64_t ackUs=h.type==s->emitType()?nowUs():0;
    if(h.type==s->emitType() && h.request==s->timedAckRequest){
      if(!error){
        if(s->timedImage) s->latency.add(timing::ReadyAck,s->timedReadyUs,ackUs);
        if(s->ackCount<pianovideo::stream::Credits) s->pendingAckUs[s->ackCount++]=ackUs;
      }
      s->timedAckRequest=0;
    }
    if(emitted){e.replyError=error;e.waitUs=ackUs-e.sentUs;}
    else{
      s->replyError=error;s->replyHasSurface=hasSurface;
      if(hasSurface){s->replySurfaceID=ids[0];memcpy(s->replyUuid,uuid.value,16);}
      if(h.type==s->emitType())s->ackWaitUs=ackUs-s->emitUs;
    }
    guest.reply(h.request,h.type);
    if(h.type==cc("Dbuf")&&!hasSurface){
      __atomic_fetch_add(&piano_video_direct_dbuf_unavailable,1,__ATOMIC_RELAXED);
      if(error==kPoolAllocationThreshold)
        __atomic_fetch_add(&piano_video_direct_pool_pressure,1,__ATOMIC_RELAXED);
    }
    IOLockUnlock(s->lock);
    if (error || frameLogging())
      IOLog("PianoVideoVT V5a: guest reply %c%c%c%c request %llu status %d surface %u\n",int(h.type>>24),int((h.type>>16)&255),int((h.type>>8)&255),int(h.type&255),h.request,error,unsigned(hasSurface));
    return 0;
  }
  const bool fragment=h.flags==FlagFragment&&(h.type==cc("dfrm")||h.type==cc("dtil"));
  if(!fragment&&h.flags!=FlagRequest&&h.flags!=0){
    IOLockLock(c->lock);
    if(Session *owner=findSession(c,h.uuid))owner->discardFragments();
    IOLockUnlock(c->lock);
    return kBadData;
  }
  IOLockLock(c->lock);
  reapAbandonedDecoder(c);
  s=findSession(c,h.uuid);const bool owned=s&&!s->abandoning;
  if(h.type==cc("decs")||h.type==cc("encs"))inventory(c,h);
  else if(h.type==cc("dcap"))capabilities(c,h,m,n);
  else if(contract::jpegMessage(h.type)){
    // Its own session UUID, never a decoder's: answered before the session check (VT-JCAP.md).
    bool sent=false;
    if(h.flags&FlagRequest){uint8_t b[128];const uint32_t size=contract::jpegReply(h,b,sizeof b);sent=size&&c->send(c->transport,b,size);if(sent)droidvm_vthost_replies=droidvm_vthost_replies+1;else failure(nullptr,20,kDecodeError);}
    IOLog("PianoVideoVT V9j: %c%c%c%c request %llu pid %d no-hardware-JPEG status %d no-jca 1 software-JPEG-fallback 1 sent %u\n",
      int(h.type>>24),int((h.type>>16)&255),int((h.type>>8)&255),int(h.type&255),h.request,c->pid,contract::kNoHardwareJpeg,unsigned(sent));
  }
  else if(h.type==cc("+dec")){
    encoder::reapAbandoned(c);
    int32_t codec=0;
    const bool haveCodec=paramS32(m,n,cc(",cod"),codec);
    const uint32_t fourcc=contract::decoderCodec(uint32_t(codec));
    // A withdrawal belongs to its decoder. Recheck the current offer and slots
    // even during a flush. Native open and prepare arbitrate the new dsta.
    if (haveCodec && fourcc==cc("hvc1") && !c->identity.offersHevc(wideHevcForDecode())) {
      c->recordDecline();
      const bool sent=status(c,h,kUnsupported);
      IOLockUnlock(c->lock);return sent ? 0 : kDecodeError;
    }
    // A new decoder may reuse a parked predecessor's UUID: that one is gone for the client.
    {unsigned slot=0;if(Session *old=parkedSession(c,h.uuid,&slot)){c->parked[slot]=nullptr;destroy(old);}}
    Session *reuse=findSession(c,h.uuid);
    const unsigned capacity=piano_video_native_session_limit();
    // Video multi-session (d): a live decoder that is over rather than running goes first, exactly as before, and is
    // never a reason to refuse: the one whose UUID this request reuses, one the client gave up, one whose worker
    // self-exited on an error. Then beside the rest only with a free client slot and a native session to spare
    // (piano_video_native_session_limit); otherwise the client's first live decoder is asked to retire as before.
    bool free=true;
    Session *live[Client::Live];
    for(unsigned i=0;i<Client::Live;++i)live[i]=c->live[i];
    for(Session *old:live){
      if(!old||(old!=reuse&&!finishedDecoder(old)))continue;
      if(!free)break;
      free=retireForNewDecoder(c,old);
    }
    // The share policy follows the arena (each session is one ~684 MiB arena). REA ledger 1 (round 2): an aerials client owns
    // as many decoders as it has client slots and the native layer has sessions to spare while every live one of them is
    // healthy, and one otherwise. Its create-next decoder that reuses the live UUID takes the handoff below (retireWanted +
    // successor), as before.
    const bool validNew=haveCodec&&codecAdmitted(fourcc)&&
      !encoder::encoderFor(c,h.uuid);
    // The 12-10 step-3 race (REA-aerial-churn.md): WallpaperAerialsExtension sends two +dec within 1 ms. The first decoder is
    // admitted and started but has not produced a frame, so lastFrameMs is still its start time; the second +dec used to run
    // retireForNewDecoder on it, the quiet test (now - lastFrameMs >= kQuietIdleFloorMs) passed after ~75 ms, the first
    // session was parked under a client that still held its UUID, every message for it got kBadState (~835/s), and the wallpaper
    // rebuilt its player about once per second, each time with a new native session and a 0.7 G arena. The live decoder of an
    // aerials client is therefore never retired, parked or handed off for its client's next +dec. While every live decoder of
    // the client is healthy (aerialsHealthyBeside), that +dec is admitted BESIDE them (`beside` below: the row 66 v4 path; all
    // decode in hardware and each closes alone), so the race's two decoders both keep hardware instead of one going software.
    // The client also opens a third decoder (outgoing, incoming, pre-roll) across a cross-fade: pad1 2026-12-13 22:14 refused
    // 35 of them under the two-decoder count and the switch-in aerial decoded in software for minutes. A count is no memory
    // guard, so a third and every further +dec is admitted the same way, inside the client slot and native capacity bounds;
    // the native layer's MBPF/MBPS admission stays the hardware's guard.
    // A +dec beside anything else (a decoder that never started, is stopping, failed, retiring, or waiting behind a player; a
    // core whose native sessions are all taken) keeps the refusal kUnsupported (VideoToolbox decodes that VT session in
    // software), and the client's next +dec after the decoder is gone (-dec, or reaped as finished/errored by the loop above)
    // is admitted natively. A +dec that reuses the live decoder's UUID, and a decoder that never got a core (replaced below),
    // keep their old paths. QuickTime's pre-roll retire is not an aerials path.
    Session *held=nullptr;
    bool healthyBeside=false;   // every live decoder of the aerials client is healthy: its next +dec is admitted beside them
    uint32_t besideNative=0;    // ... and this is the first one's native session
    if(aerialsClient(c)&&!reuse){
      for(Session *s2:c->live)if(s2&&!finishedDecoder(s2)){held=s2;break;}
      if(held&&validNew){
        IOLockLock(held->lock);
        const bool coreLess=!held->started&&!held->workerRunning&&!held->yieldWanted&&!held->native;
        healthyBeside=aerialsHealthyBeside(held);
        if(healthyBeside)besideNative=held->native;
        IOLockUnlock(held->lock);
        // Every other live decoder of the client must be healthy too: read each under its own session lock, one at a time
        // (never two held at once; the client lock is held outside throughout, the order held and finishedDecoder use).
        for(Session *s2:c->live){
          if(!healthyBeside)break;
          if(!s2||s2==held||finishedDecoder(s2))continue;
          IOLockLock(s2->lock);
          if(!aerialsHealthyBeside(s2))healthyBeside=false;
          IOLockUnlock(s2->lock);
        }
        if(coreLess){detachLive(c,held);destroy(held);held=nullptr;}
      }
    }
    const bool beside=free&&!reuse&&liveSessions(c)<Client::Live&&capacity>nativeLive()&&
      !(aerialsClient(c)&&liveSessions(c)&&!healthyBeside);
    if(held&&!beside)free=false;
    else if(!held&&!beside&&free&&!reuse&&c->live[0]){
      // A reused UUID already supplied its own slot above. For a new UUID
      // under pressure, let a withdrawn decoder finish its own ACKs before
      // replacing it. Never park an idle sibling to cover that drain.
      Session *old=c->live[0];
      for(Session *candidate:c->live)
        if(candidate&&candidate->admissionDecline){old=candidate;break;}
      free=retireForNewDecoder(c,old);
    }
    if(!held&&!beside&&!free&&c->live[0]&&aerialsClient(c)&&validNew){
      // retireForNewDecoder may have blocked while the worker published a handoff.
      // Reap again, then replace any admitted session that never acquired a core or worker.
      reapAbandonedDecoder(c);free=!liveSessions(c);
      if(!free){
        Session *pending=c->live[0];
        IOLockLock(pending->lock);
        const bool coreLess=!pending->started&&!pending->workerRunning&&!pending->yieldWanted&&!pending->native;
        IOLockUnlock(pending->lock);
        if(coreLess){detachLive(c,pending);destroy(pending);free=true;}
      }
    }
    if(!held&&!beside&&!free&&c->live[0]&&aerialsClient(c)&&validNew){
      Session *predecessor=c->live[0];
      IOLockLock(predecessor->lock);
      const bool healthy=predecessor->started&&predecessor->workerRunning&&!predecessor->stopping&&
        !predecessor->invalidating&&!predecessor->firstError&&!predecessor->successor&&!predecessor->plusDecNext;
      const bool retiring=predecessor->retireWanted&&predecessor->workerRunning&&!predecessor->plusDecNext;
      if(healthy||retiring){
        Session *next=newDecoderSession(c,fourcc,h.uuid);
        if(next){
          next->handoffRequest=h.request;
          if(healthy){predecessor->successor=next;predecessor->retireWanted=true;}
          else predecessor->plusDecNext=next;   // successor already names the player or an earlier aerials +dec
          ++gVt.handoffs;
          IOLog("PianoVideoVT row66 share: +dec pid %d deferred behind aerials session %u; current picture settles, retire-queued %u, software-decode 0\n",
            c->pid,predecessor->native,unsigned(retiring));
          IOLockUnlock(predecessor->lock);IOLockUnlock(c->lock);piano_video_native_wake();return 0;
        }
      }
      IOLockUnlock(predecessor->lock);
    }
    if(!free||!validNew){
      const int error=validNew&&webKitFallback(c,fourcc)?kDecoderUnavailable:kUnsupported;
      c->recordDecline();
      if(held){
        ++gVt.refusedBusy;gVt.lastRefusedPid=c->pid;
        IOLog("PianoVideoVT row66 share: +dec pid %d refused beside live aerials session %u: status %d, "
          "VideoToolbox decodes this VT session in software\n",c->pid,held->native,error);
      }else if(liveSessions(c)){
        ++gVt.refusedBusy;gVt.lastRefusedPid=c->pid;
        IOLog("PianoVideoVT state: +dec pid %d refused: the client's decoder is still open (idle %llu ms, pending %u, park-ms %u)\n",
          c->pid,gVt.lastRefusedIdleMs,gVt.lastRefusedPending,__atomic_load_n(&piano_video_vt_park_ms,__ATOMIC_ACQUIRE));
        // Video multi-session (d): a third live decoder of one client. Loud, with the status and the limit, never memory
        // arithmetic: a software picture must never be silent.
        if(liveSessions(c)>=Client::Live)
          IOLog("PianoVideoVT row66 v4: +dec pid %d refused: the client already holds its %u live decoders; +dec status %d, "
            "VideoToolbox selects software for this VT session: the native layer hosts %u decoder session(s) at a time\n",
            c->pid,liveSessions(c),error,capacity);
      }else ++gVt.refusedOther;
      status(c,h,error);
    }else{
      s=newDecoderSession(c,fourcc,h.uuid);
      if(!s){c->recordDecline();status(c,h,kNoMemory);}
      else if(!decoderAccept(s,h.request)){destroy(s);IOLockUnlock(c->lock);return kDecodeError;}
      else{
        *freeLiveSlot(c)=s;   // a slot is free: checked above under the client lock, and decoderAccept publishes none
        s->besideNative=healthyBeside?besideNative:0;   // an aerials decoder beside its healthy ones
        const unsigned live=liveSessions(c);
        if(live>1){
          // Video multi-session (d): this client now holds two live decoders (second-session-admits). Loud on purpose:
          // both decode in hardware and each closes alone.
          ++gVt.secondAdmits;
          IOLog("PianoVideoVT row66 v4: +dec pid %d admitted beside a live decoder (live %u, client limit %u, native limit %u): "
            "both decode in hardware, each closes alone\n",c->pid,live,Client::Live,capacity);
        }
      }
    }
  }else if(Session *p=owned?nullptr:parkedSession(c,h.uuid)){
    // A parked decoder owns no native session and no worker. Its teardown messages are answered; a picture fails alone
    // (Apple's transport-error completion), which tells the client to make a new decoder.
    unsigned slot=0;parkedSession(c,h.uuid,&slot);
    if(h.type==cc("dfrm")||h.type==cc("dtil")){++gVt.parkedFrames;IOLockUnlock(c->lock);return kBadState;}
    if(h.type==cc("-dec")){c->parked[slot]=nullptr;destroy(p);}
    else if(h.type==cc("dinv")){closeIdle(p);status(c,h,(p->closeError||p->completionError)?kDecodeError:0);}
    else if(h.type==cc("dcan")){uint8_t b[128];Writer w(b,sizeof b);w.header(h.type,FlagReply,h.uuid,h.request);w.s32(cc(",err"),0);w.s32(cc(",can"),0);send(c,w,b);}
    else if(h.flags&FlagRequest)status(c,h,kBadState);
  }else if(!owned){
    if(h.type==cc("dfrm")||h.type==cc("dtil")){
      IOLog("PianoVideoVT: %s rejected pid %d request %llu decision unowned-session status %d\n",
            h.type==cc("dtil")?"dtil":"dfrm",c->pid,h.request,kBadState);
      IOLockUnlock(c->lock);return kBadState;
    }
    const bool sent=(h.flags&FlagRequest)?status(c,h,kBadState):false;
    if(h.type==cc("dcan"))IOLog("PianoVideoVT V5b: dcan request %llu pid %d decision uuid-session status %d can-absent 1 transport %u\n",h.request,c->pid,kBadState,unsigned(sent));
  }
  else switch(h.type){
    case cc("dsts"):case cc("dsta"):{
      const int rc=start(s,h,m,n);IOLockUnlock(c->lock);return rc;
    }
    case cc("dcan"):{
      contract::FormatReport r;const bool valid=descriptor(c,s->wideHevcAtStart,s->wideAvcAtStart,s->config.hevcHighLevel,h,m,n,r,s->formatScratch);
      IOLockLock(s->lock);const bool active=s->started&&!s->stopping&&!s->admissionDecline;IOLockUnlock(s->lock);
      const bool can=active&&valid&&contract::continues(s->config,s->formatScratch);uint8_t b[128];Writer w(b,sizeof b);w.header(h.type,FlagReply,h.uuid,h.request);w.s32(cc(",err"),0);w.s32(cc(",can"),can?1:0);
      const bool sent=send(c,w,b);
      if(!can || !sent || frameLogging()){
        IOLog("PianoVideoVT V5b: dcan request %llu pid %d active %u decision %s status 0 ,can %u transport %u side-effect-free 1\n",h.request,c->pid,unsigned(active),active?r.decision:"inactive-session",unsigned(can),unsigned(sent));
        IOLog("PianoVideoVT V5a: dcan ,can %u side-effect-free 1\n",unsigned(can));
      }
      break;
    }
    case cc("dtil"):case cc("dfrm"):{
      if(h.type!=s->inputType()){
        IOLog("PianoVideoVT: input rejected pid %d request %llu decision session-type status %d\n",c->pid,h.request,kBadData);
        s->discardFragments();IOLockUnlock(c->lock);return kBadData;
      }
      if(fragment||s->frag.active()){
        IOLockLock(s->lock);
        const bool active=s->started&&!s->stopping&&!s->invalidating&&!s->firstError&&!s->finishWanted;
        IOLockUnlock(s->lock);
        if(!active){s->discardFragments();IOLockUnlock(c->lock);return kBadState;}
        const int rc=s->frag.push(m,n,!fragment,[](uint32_t sz){return IOMalloc(sz);},
                                  [](void *p,uint32_t sz){IOFree(p,sz);});
        if(rc||fragment){IOLockUnlock(c->lock);return rc;}
        m=s->frag.buf;n=s->frag.totalBytes();
      }
      const int rc=[&](){
        if(s->grid){
          // A single canvas UUID cannot identify which of two different
          // destinations may be written. Repeated references are harmless.
          if(!surfaces||!ids||!ids[0]){return kBadData;}
          for(unsigned i=1;i<surfaces;++i)if(ids[i]!=ids[0]){
            return kBadData;
          }
        }
        if(s->leasePending){
          // It stays pending while the core is spoken for or full: asking the native layer per dropped picture would
          // count a refusal per frame.
          if(nativeReservation()||nativeLive()+__atomic_load_n(&gVt.encoderHeld,__ATOMIC_ACQUIRE)>=piano_video_native_session_limit()){return kBadState;}
          // A backing (arena) refusal is only worth asking again after a holder was released: never per dropped picture.
          if(s->arenaRefused){
            if(__atomic_load_n(&gVt.releaseGen,__ATOMIC_ACQUIRE)==s->refusalGen){return kBadState;}
            ++gVt.arenaRefusalReasks;
          }
          Header startHeader{};startHeader.type=cc("dsta");startHeader.request=s->handoffRequest;memcpy(startHeader.uuid,s->uuid,16);
          const int rc=startNative(s,startHeader,false,false);
          if(rc){return kBadState;}
        }
        return admitSample(s,h,m,n,s->grid?ids[0]:0);
      }();
      if(s->frag.active())s->discardFragments();
      IOLockUnlock(c->lock);return rc;
    }
    case cc("dtfi"):case cc("dfin"):{
      s->discardFragments();
      if(h.type==cc("dtfi")&&!s->grid){status(c,h,kBadState);break;}
      IOLockLock(s->lock);
      if (s->admissionDecline && !s->frames.pending && !s->emitted.ack.type && !s->invalidating && !s->firstError) {
        IOLockUnlock(s->lock);status(c,h,0);break;
      }
      const auto decision=pianovideo::stream::finishDecision(s->started,s->invalidating,s->firstError!=0,
        s->workerRunning,s->stopping,s->finishWanted);
      const bool schedule=decision==pianovideo::stream::FinishDecision::Schedule;
      if(schedule){s->finishWanted=true;s->finishRequest=h.request;s->finishType=h.type;}
      IOLockUnlock(s->lock);
      if(!schedule)status(c,h,decision==pianovideo::stream::FinishDecision::Failed?kDecodeError:kBadState);break;
    }
    case cc("dinv"):{
      s->discardFragments();
      IOLockLock(s->lock);
      const bool running=s->workerRunning,duplicate=s->invalidateRequest!=0;
      if(!duplicate){s->invalidating=true;s->stopping=true;if(running){s->invalidateRequest=h.request;s->invalidateDeadline=nowMs()+900;}}
      IOLockUnlock(s->lock);
      // Return selector3 so Apple's send mutex and our user-client lock are
      // free for terminal Demt ACKs. The worker owns the deferred dinv reply.
      if(duplicate)status(c,h,kBadState);
      else if(!running){closeIdle(s);status(c,h,(s->closeError||s->completionError)?kDecodeError:0);}
      break;
    }
    // Video multi-session (d): both address the session the message names (s is owned here), never the client's other decoder.
    case cc("-dec"):abandonDecoder(c,s);break;
    case cc("dsup"):properties(c,h,false);break;
    case cc("dcop"):{Param p;char key[96]="";if(param(m,n,cc(",key"),p)&&plistString(p.value,p.size,key,sizeof key)&&!strcmp(key,"UsingHardwareAcceleratedVideoDecoder"))properties(c,h,true,s);else status(c,h,-12900);break;}
    case cc("dset"):case cc("dmul"):status(c,h,-12900);break;
    default:
      IOLog("PianoVideoVT: request %c%c%c%c not known, refused\n",int(h.type>>24),int((h.type>>16)&255),int((h.type>>8)&255),int(h.type&255));
      droidvm_vthost_unknown=droidvm_vthost_unknown+1;droidvm_vthost_last_unknown=h.type;
      if(h.flags&FlagRequest)status(c,h,-12900);
      break;
  }
  IOLockUnlock(c->lock);return 0;
}
}
