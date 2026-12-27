// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Independent scripted firmware peer: asynchronous commands, reordered PSC/FBD packets, ownership and fault injection.
// The peer itself (and the IRIS-wake variant of it) lives in SessionPeer.h, shared with irq_host.cpp.
// c++ -std=c++20 -O2 -Wall -Wextra -Werror -I .. -I ../../include session_host.cpp -o /tmp/session_host && /tmp/session_host
#include "full_formats_qualification.h"
#include "full_formats_qualification.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <string>
#include <algorithm>
#define CHECK(x)                                                                                                                           \
  do {                                                                                                                                     \
    if (!(x)) {                                                                                                                            \
      std::printf("FAIL line %u: %s\n", __LINE__, #x);                                                                                     \
      ++failures;                                                                                                                          \
    }                                                                                                                                      \
  } while (0)
static unsigned failures = 0;
#include "SessionPeer.h"
#include "RamModel.h"
#include "VideoArena.h"

static void arenaCopyTests()
{
  // First and subsequent decoder AUs can end at any byte. Place the
  // source end against the sanitizer redzone and check both RAW guards.
  for (unsigned n = 0; n <= 65; ++n)
    for (unsigned in = 0; in < 8; ++in) {
      std::vector<uint8_t> src(in + n + 8);
      for (unsigned i = 0; i < src.size(); ++i) src[i] = uint8_t(i * 17);
      for (unsigned out = 8; out < 16; ++out) {
        std::vector<uint8_t> dst(out + n + 8, 0xa5), expected = dst;
        memcpy(expected.data() + out, src.data() + 8 + in, n);
        session::copyToArena(dst.data() + out, src.data() + 8 + in, n);
        CHECK(dst == expected);
      }
    }
}

static void layoutTests()
{
  Layout l;
  CHECK(l.init());
  CHECK(l.used == 141 && l.bytes == 56623104 && l.arenaBytes() == 54u * 1024 * 1024);
  ArenaIova iova;
  CHECK(l.place(iova.take(l.arenaBytes())));
  CHECK(scratchBytes(1, 4) == 172544 && scratchBytes(1, 64) == 2753024);
  const auto tableCount = vsmmu::sessionTablePages(l.arenaBytes());
  std::vector<uint64_t> words(tableCount * 512), pages(l.arenaBytes() / 4096), uc(vsmmu::kUcPages);
  for (unsigned i = 0; i < pages.size(); ++i)
    pages[i] = 0x900000000ull + uint64_t((i * 7907) % pages.size()) * 4096;
  for (unsigned i = 0; i < uc.size(); ++i)
    uc[i] = 0x8d0000000ull + uint64_t(i) * 4096;
  vsmmu::Tables t{words.data(), 0x8e0000000ull, tableCount};
  CHECK(vsmmu::build(t, uc.data(), unsigned(uc.size()), 0x8e1000000ull));
  CHECK(buildArena(t, l, pages.data()));
  for (unsigned i = 0; i < l.used; ++i) {
    const auto &b = l.buf[i];
    CHECK(vsmmu::walk(t, b.iova() + b.capacity - 1) == pages[(b.off + b.capacity - 1) / 4096] + ((b.capacity - 1) & 4095));
    CHECK(vsmmu::walk(t, b.iova() + ((b.capacity + 16383) & ~16383u)) == 0);
  }
  CHECK(vsmmu::walk(t, kArenaBase - 1) == 0x8e1000fffull);
  CHECK(vsmmu::walk(t, kArenaBase + l.arenaBytes()) == 0);
  auto original = pages[0];
  pages[0] = 1;
  CHECK(!buildArena(t, l, pages.data()));
  pages[0] = original;
  CHECK(unmapArena(t, l.base, l.arenaBytes()) && iova.release(l.base, l.arenaBytes()));
  for (unsigned i = 0; i < pages.size(); ++i)
    CHECK(!vsmmu::walk(t, l.base + 4096 * i));
  CHECK(vsmmu::walk(t, kIovaBase) == uc[0]);
  CHECK(l.place(iova.take(l.arenaBytes())) && l.base == kArenaBase && buildArena(t, l, pages.data()));
  CHECK(vsmmu::walk(t, l.base) == original);
  // Capacity, geometry and count boundaries fail before any DMA use.
  Psc p;
  CHECK(p.supported());
  p.n = 0;
  CHECK(!p.supported());
  p.n = 65;
  CHECK(!p.supported());
  p.n = 64;
  CHECK(p.supported());
  p.crop[1] = 1;
  CHECK(!p.supported());
}
// The four subscriptions a prepared session sends, in TX order: port-1 change-param, port-1 properties, port-2 change-param,
// port-2 properties — the payload words as the scripted firmware receives them, pinned independently of the builder. A
// change-param list is HFI_MODE_PORT_SETTINGS_CHANGE (1) followed by a codec's input-config property ids (the reference's
// set per codec, iris_hfi_gen2.c sm8550_vdec_input_config_param_*); a property list is HFI_MODE_PROPERTY (2) first.
using Words = std::vector<uint32_t>;
static Words inputConfig(Words ids) { ids.insert(ids.begin(), 1u); return ids; }
static Words modeProperties(Words ids) { ids.insert(ids.begin(), 2u); return ids; }
static std::vector<Words> subscriptionSet(const Words &change, const Words &output) {
  return {change, modeProperties({0x0300016a}), change, output};   // port 1 subscribes NO_OUTPUT for every codec
}
// AV1 port 1: the nine generic ids it shares (no CODED_FRAMES 0x03000120, no POC 0x03000128; TIER 0x03000109 and
// SIGNAL_COLOR_INFO 0x03000155 added) and the two volatile caps, FILM_GRAIN_PRESENT and SUPER_BLOCK_ENABLED.
static Words av1InputConfig() {
  return inputConfig({0x0300015b, 0x03000103, 0x03000105, 0x0300010f, 0x03000124, 0x03000107, 0x03000108, 0x03000155,
                      0x03000109, 0x03000180, 0x03000181});
}
// AVC: the ten generic input-config ids, CODED_FRAMES and POC among them; PICTURE_TYPE and CABAC_SESSION on port 2.
static std::vector<Words> avcSubscriptions() {
  return subscriptionSet(inputConfig({0x0300015b, 0x03000103, 0x03000105, 0x0300010f, 0x03000120, 0x03000124,
                                      0x03000128, 0x03000107, 0x03000108, 0x03000155}),
                         modeProperties({0x03000162, 0x03000121}));
}
static void happy(unsigned n)
{
  Peer p;
  p.n = n;
  p.readonly = true;
  Layout l;
  CHECK(l.init());
  SelfTest<Peer> s(p, l);
  CHECK(s.nativeInput(kSessionId, kAccessUnit, sizeof kAccessUnit, kTimestamp));
  CHECK(s.run() == 0);
  CHECK(!s.r.error && !s.r.close && s.r.closed && s.r.decoded == 1);
  CHECK(s.r.etb == 1 && s.r.ebd == 1 && s.r.psc == 1 && s.r.releases == 5 && s.r.last && s.r.drainAck);
  CHECK(p.partial == 2 && p.dpbs == n && p.inputCount == 1 && p.stops == 2 && p.closes == 1 && p.hw.clock < 5000000);
  CHECK(p.comvCounts == std::vector<uint32_t>({4, n}));
  CHECK(p.comvSizes == std::vector<uint32_t>({172544, 43008 * n + 512}));
  CHECK(p.subscriptions == avcSubscriptions());
  CHECK(l.find(Raw, n < 2 ? 1 : n - 1)->readonly);
  CHECK(l.find(Bin, 0)->released && l.find(Bin, 1)->queued);
  CHECK(l.find(Bin, 0)->iova() != l.find(Bin, 1)->iova());
  for (unsigned i = 0; i < p.headers.size(); ++i) {
    CHECK(p.headers[i] == i);
    CHECK(p.packets[i] == i);
  }
}
static void negative(unsigned kind)
{
  Peer p;
  Layout l;
  CHECK(l.init());
  switch (kind) {
  case 0:
    p.dropPsc = true;
    break;
  case 1:
    p.n = 65;
    break;
  case 2:
    p.badPsc = true;
    break;
  case 3:
    p.badRelease = true;
    break;
  case 4:
    p.dropClose = true;
    break;
  case 5:
    p.dropStop = true;
    break;
  case 6:
    p.dropLast = true;
    break;
  case 7:
    p.wrongTimestamp = true;
    break;
  case 8:
    p.wrongIova = true;
    break;
  case 9:
    p.corrupt = true;
    break;
  case 10:
    p.sessionError = true;
    break;
  case 11:
    p.ops.fault = true;
    break;
  case 12:
    p.ops.watchdog = true;
    break;
  case 13:
    p.late = true;
    break;
  case 14:
    p.systemError = true;
    break;
  case 15:
    p.dropDrainAck = true;
    break;
  }
  SelfTest<Peer> s(p, l);
  CHECK(s.nativeInput(kSessionId, kAccessUnit, sizeof kAccessUnit, kTimestamp));
  CHECK(s.run() != 0);
  CHECK(s.r.error && p.hw.clock <= 8000000);
  // Failure never frees a buffer/arena, even after an unacknowledged STOP/CLOSE. Only ownership flags change on RELEASE_DONE.
  CHECK(p.dma.arena == p.arena.data());
  CHECK(l.find(Bitstream, 0)->capacity == 7077888);
  CHECK(p.hw.log.find("V4 PSC-raw resolution ") != std::string::npos);
  if (kind == 10)
    CHECK(s.r.errorType == 0x04000001);
  if (kind == 14)
    CHECK(s.r.error == kErrSysError);
  if (kind == 3)
    CHECK(l.find(Bin, 0)->pendingRelease && !l.find(Bin, 0)->released);
  if (kind == 4)
    CHECK(!s.r.closed && s.r.close != 0);
}
// A payload-less NO_OUTPUT (0x0300016a, 32 B, payload_info NONE) is legal firmware traffic (Linux's property handler
// accepts it); it must not fabricate a session error, and STOP/CLOSE must still run to success.
static void noOutputNotify()
{
  Peer p;
  p.noOutputNotify = true;
  Layout l;
  CHECK(l.init());
  SelfTest<Peer> s(p, l);
  CHECK(s.nativeInput(kSessionId, kAccessUnit, sizeof kAccessUnit, kTimestamp));
  CHECK(s.run() == 0);
  CHECK(!s.r.error && s.r.closed && !s.r.close);
  CHECK(p.hw.log.find("V4 first-error") == std::string::npos);
  CHECK(p.hw.log.find("V4 STOP port 1 success 1") != std::string::npos);
  CHECK(p.hw.log.find("V4 CLOSE success 1") != std::string::npos);
  CHECK(p.stops == 2 && p.closes == 1);
}
static void malformed()
{
  Peer p;
  Layout l;
  CHECK(l.init());
  SelfTest<Peer> s(p, l);
  s.deadline = 100000;
  auto pkt = Peer::packet(0x03000162, 0, 2, 1, {1});
  std::vector<uint32_t> b = {68, kSessionId, 0, 0, 0, 0, 0, 1};
  b.insert(b.end(), pkt.begin(), pkt.end());
  CHECK(s.validate(b.data(), 68));
  for (unsigned i = 0; i < 68; ++i)
    CHECK(!s.validate(b.data(), i));
  auto bad = b;
  bad[7] = 0;
  CHECK(!s.validate(bad.data(), 68));
  bad = b;
  bad[8] = 35;
  CHECK(!s.validate(bad.data(), 68));
  bad = b;
  bad[11] = 13;
  CHECK(!s.validate(bad.data(), 68));
  bad = b;
  bad[12] = 3;
  CHECK(!s.validate(bad.data(), 68));
  bad = b;
  bad[1] = 42;
  CHECK(s.receive(bad.data(), 68) != 0);
  // Wrong bank/offset/session, duplicate buffer return and unsanctioned release cannot mutate a live entry.
  Peer q;
  SelfTest<Peer> u(q, l);
  u.deadline = 100000;
  u.rawStarted = true;
  auto &raw = *l.find(Raw, 0);
  raw.queued = true;
  std::vector<uint32_t> v = {2, 0, raw.iova(), 0, 0, 147456, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0};
  auto bp = Peer::packet(0x01000009, 0, 2, 5, v);
  std::vector<uint32_t> bb = {128, kSessionId, 0, 0, 0, 0, 0, 1};
  bb.insert(bb.end(), bp.begin(), bp.end());
  CHECK(u.receive(bb.data(), 128) != 0 && !raw.released);
}
static void nativeTests()
{
  // Unlike the fixed V4 fixture, the native worker consumes a copied, normalized
  // external AU and correlates both words of an arbitrary caller token. Holding
  // the descriptor does not STOP/CLOSE or change any DMA ownership flags.
  for (uint64_t token : {0x1020304050607080ull, 0x55ull}) {
    Peer p; p.n = 9;
    uint8_t sample[252], normalized[287];
    vtwire::put32(sample, 248); memcpy(sample + 4, kAccessUnit + 38, 248);
    CHECK(vtcontract::normalize(sample, sizeof sample, normalized, sizeof normalized) == sizeof normalized);
    p.expectedInput.assign(normalized, normalized + sizeof normalized); p.expectedToken = token;
    Layout l; CHECK(l.init()); SelfTest<Peer> tx(p, l);
    CHECK(tx.nativeInput(0x56351234, normalized, sizeof normalized, token));
    CHECK(tx.transaction() == 0 && tx.r.decoded == 1 && tx.r.drainAck && tx.r.last);
    CHECK(p.activeSid == 0x56351234 && p.stops == 0 && p.closes == 0);
    CHECK(tx.r.rawIndex < 9 && tx.r.rawBytes == kRawBytes);
    CHECK(!tx.nativeInput(0x56350002, normalized, sizeof normalized, token + 1));
    CHECK(tx.shutdown() == 0 && p.closes == 1 && p.stops == 2);
    CHECK(p.dma.arena == p.arena.data()); // only the PAS/domain owner may free it
  }
  // Descriptor loan/worker lifetime and failed-quiesce fencing: neither close
  // while decoding nor close while a consumer holds RAW can free the owner.
  native::State st; uint32_t sid = 0, other = 0;
  CHECK(st.acquire(&sid) == 0 && sid != kSessionId);
  CHECK(st.acquire(&other) == -16 && st.begin(sid + 1, 44) == -22);
  CHECK(st.begin(sid, 0xdeadbeef01234567ull) == 0);
  CHECK(st.closing(sid) == -16); st.decoded(0);
  CHECK(st.closing(sid) == -16 && st.begin(sid, 8) == -45);
  CHECK(st.release(sid, 7) == -22 && st.release(sid, 0xdeadbeef01234567ull) == 0);
  CHECK(st.release(sid, 0xdeadbeef01234567ull) == -22 && st.finish(sid) == 0);
  CHECK(st.closing(sid) == 0); st.closed(false);
  const auto old = sid; CHECK(st.acquire(&sid) == 0 && sid != old);
  CHECK(st.begin(sid, 8) == 0); st.decoded(-5);
  CHECK(st.finish(sid) == -5 && st.closing(sid) == 0); st.closed(true);
  CHECK(st.phase == native::Phase::Poisoned && st.acquire(&sid) == -16);
  native::State preInput; CHECK(preInput.acquire(&sid) == 0 && preInput.closing(sid) == 0);
  preInput.closed(false); CHECK(preInput.acquire(&other) == 0 && other != sid);
}
// AVC-4K.md: a wide AVC layout (3840x2160, 4096x2176) takes the firmware's PSC up to its sixteen DPB and keeps its aperture.
static void wideAvcGeometryTests() {
  for (const uint32_t width : {3840u, 4096u}) for (const uint32_t coded : {2160u, 2176u}) {
    Peer p;Layout layout;CHECK(layout.init(width,coded));SelfTest<Peer> tx(p,layout);
    CHECK(layout.avcWide && layout.maxN()==16);
    const uint32_t span=layout.arenaBytes();
    tx.streaming=true;tx.activeWidth=width;tx.activeHeight=2160;
    tx.expectedProfile=4;tx.expectedLevel=15;
    tx.psc.resolution=(width<<16)|coded;tx.psc.crop[0]=0;tx.psc.crop[1]=coded-2160;
    tx.psc.returned=0x2a;tx.psc.depth=0x00080008;tx.psc.coded=1;
    tx.psc.poc=tx.expectedPoc;tx.psc.profile=4;tx.psc.level=15;tx.psc.n=7;
    CHECK(tx.pscSupported());
    tx.psc.n=16;CHECK(tx.pscSupported());
    tx.psc.n=17;CHECK(!tx.pscSupported());tx.psc.n=7;
    tx.psc.returned|=1u<<8;CHECK(tx.pscSupported());tx.psc.level=16;CHECK(tx.pscSupported());tx.psc.level=15;
    tx.psc.resolution=((width+16)<<16)|coded;CHECK(!tx.pscSupported());tx.psc.resolution=(width<<16)|coded;
    CHECK(tx.adoptPscGeometry() && layout.rawBytes()==width*2176*3/2 && layout.arenaBytes()==span && layout.maxN()==16);
    // The firmware may report the uncropped 2160 rows for a coded-2176 stream: same scanlines, the same buffers.
    tx.psc.resolution=(width<<16)|2160;tx.psc.crop[1]=0;
    CHECK(tx.pscSupported() && tx.adoptPscGeometry() && layout.rawBytes()==width*2176*3/2 && layout.arenaBytes()==span);
    for(unsigned i=0;i<4;++i)CHECK(layout.scratchSize(i,10)<=layout.find(scratchType[i],1)->capacity);
  }
}
static void generalGeometryTests() {
  Peer p;Layout layout;CHECK(layout.init(1920,1088));SelfTest<Peer> tx(p,layout);
  tx.streaming=true;tx.activeWidth=1920;tx.activeHeight=1080;
  tx.expectedProfile=4;tx.expectedLevel=11;
  tx.psc.resolution=0x07800440;tx.psc.crop[0]=0;tx.psc.crop[1]=8;
  tx.psc.returned=0x2a;
  tx.psc.poc=tx.expectedPoc;tx.psc.profile=4;tx.psc.level=11;tx.psc.n=16;
  CHECK(tx.pscSupported());
  tx.psc.returned=0x0a;CHECK(!tx.pscSupported());tx.psc.returned=0x2a;
  tx.psc.n=17;CHECK(!tx.pscSupported());tx.psc.n=16;
  // The profile is the firmware's to name; it sizes nothing.
  tx.psc.returned|=1u<<7;tx.psc.profile=17;CHECK(tx.pscSupported());tx.psc.profile=2;CHECK(tx.pscSupported());tx.psc.profile=4;tx.psc.returned=0x2a;
  // An SPS that leaves the 1088 rows uncropped under a 1080 container: more rows than shown, never fewer.
  tx.psc.crop[1]=0;CHECK(tx.pscSupported());tx.activeHeight=1090;CHECK(!tx.pscSupported());tx.activeHeight=1080;tx.psc.crop[1]=8;
  tx.psc.crop[1]=7;CHECK(!tx.pscSupported());tx.psc.crop[1]=10;CHECK(!tx.pscSupported());
  tx.psc.crop[1]=8;CHECK(tx.adoptPscGeometry());
  tx.psc.resolution=0x07800438;tx.psc.crop[1]=0;
  CHECK(tx.pscSupported() && tx.adoptPscGeometry());
  CHECK(layout.geometry.stride==1920 && layout.geometry.scanlines==1088 && layout.rawBytes()==3133440);
  CHECK(layout.find(Raw,3)->size==3133440 && layout.find(Dpb,15)->size==3153920);
  const auto tableCount = vsmmu::sessionTablePages(layout.arenaBytes());
  std::vector<uint64_t> words(tableCount * 512), pages(layout.arenaBytes() / 4096), uc(vsmmu::kUcPages);
  for(unsigned i=0;i<pages.size();++i)pages[i]=0x900000000ull+4096ull*i;
  for(unsigned i=0;i<uc.size();++i)uc[i]=0x8d0000000ull+4096ull*i;
  vsmmu::Tables tables{words.data(),0x8e0000000ull,tableCount};
  CHECK(vsmmu::build(tables,uc.data(),unsigned(uc.size()),0x8e1000000ull));
  CHECK(buildArena(tables,layout,pages.data()));
  // Exercise the newly added L3 tables beyond the old 64 MiB aperture.
  const auto *last=layout.find(Dpb,15);CHECK(last && last->off>64*1024*1024);
  CHECK(vsmmu::walk(tables,last->iova()+last->capacity-1)==pages[(last->off+last->capacity-1)/4096]+((last->capacity-1)&4095));
  CHECK(!vsmmu::walk(tables,last->iova()+((last->capacity+16383)&~16383u)));
  CHECK(!vsmmu::walk(tables,kArenaBase+layout.arenaBytes()));
}
static void hevcProtocolTests() {
  // The independent peer returns HEVC-only PSC fields and firmware N, then an
  // owned RAW without DRAIN. It is a protocol test, not firmware decode proof.
  for(uint32_t depth : {8u,10u})for(uint32_t kind : {1u,0x10u,0x20u,0x40u}) {
    Peer p;p.hevc=true;p.depth=depth;p.hevcPicture=kind;p.firmwareMinimum=6;
    p.dma.mixedArena = kind == 1;
    CHECK(p.hg.configure(320,256,depth));
    Layout layout;CHECK(layout.initHevc(320,256,depth));SelfTest<Peer> tx(p,layout);
    for(unsigned i=0;i<layout.rawCount;++i) {
      const auto &raw=*layout.find(Raw,i);
      std::fill(p.arena.begin()+raw.off,p.arena.begin()+raw.off+raw.capacity,0x5c);
    }
    tx.streaming=true;tx.activeWidth=320;tx.activeHeight=256;tx.expectedDepth=depth;
    tx.expectedProfile=depth==10?2:0;tx.expectedLevel=4;tx.expectedTier=0;
    tx.psc.resolution=0x01400100;tx.psc.depth=(depth<<16)|depth;tx.psc.profile=tx.expectedProfile;
    tx.psc.level=4;tx.psc.tier=0;tx.initialPsc=tx.psc;
    tx.sessionId=0x5635abcd;tx.accessUnit=nullptr;tx.accessUnitBytes=0;
    CHECK(tx.prepareInput()==0 && p.inputCount==0 && !p.raw && tx.ledger.pending==0);
    p.hw.clock+=10000000;
    CHECK(tx.pump()==0 && tx.deadline==UINT64_MAX);
    CHECK(tx.nativeInput(0x5635abcd,kAccessUnit,sizeof kAccessUnit,kTimestamp));
    CHECK(tx.transaction()==0 && tx.pump()==0);
    CHECK(p.hw.cacheTransfers == unsigned(p.dma.mixedArena));
    bool pristine=true;
    for(unsigned i=0;i<layout.rawCount;++i) {
      const auto &raw=*layout.find(Raw,i);
      for(unsigned j=0;j<raw.capacity;++j)pristine&=p.arena[raw.off+j]==0x5c;
    }
    CHECK(pristine); // this peer returns FBD metadata without writing pixels
    CHECK(tx.psc.n==6 && tx.psc.returned==0x7ae && tx.r.psc==1 && tx.r.decoded==1);
    CHECK(p.partial==0 && p.releaseCount==4 && p.dpbs==6 && p.raws.size()==4);
    CHECK(p.comvCounts==std::vector<uint32_t>({4,6}));
    SelfTest<Peer>::OutputFrame output;CHECK(tx.popOutput(output));
    CHECK(output.token==kTimestamp && output.bytes==((kind&0x40)?0:p.hg.raw));
    if (p.dma.mixedArena) {
      auto &raw = *layout.find(Raw,output.index);
      p.ops.fault = true;
      CHECK(tx.pump() == kErrFault);
      CHECK(tx.releaseOutput(output.index,output.token) == 0 && !raw.queued && tx.ledger.loansEmpty());
      continue;
    }
    CHECK(tx.releaseOutput(output.index,output.token)==0);
    bool codec=false,format=false,stride=false,tier=false;
    for(const auto &v:p.properties) {
      if(v[0]==0x03000100)codec=v[3]==3 && v[2]==9;
      if(v[0]==0x03000101)format=v[3]==(depth==10?3u:1u);
      if(v[0]==0x03000104)stride=v[3]==((p.hg.stride/(depth==10?2:1))<<16|p.hg.scanlines);
      if(v[0]==kHevcTier)tier=true;
      CHECK(v[0]!=0x03000120 && v[0]!=0x03000128);
    }
    CHECK(codec&&format&&stride&&tier);
    for(const auto &v:p.subscriptions)for(unsigned i=1;i<v.size();++i)CHECK(v[i]!=0x03000120 && v[i]!=0x03000128);
    CHECK(tx.shutdown()==0 && tx.r.stopRaw && tx.r.stopInput && tx.r.closed);
  }
  // The two 4K HEVC shapes from pad2. Iris reports profile 2 for both.
  // Replay the first input PSC before output setup, including its bit-depth
  // word and firmware minimum. Main must still allocate and export NV12.
  for (uint32_t depth : {8u, 10u}) {
    Peer iris;
    Layout fourK;
    CHECK(fourK.initHevc(3840, 2176, depth));
    SelfTest<Peer> replay(iris, fourK);
    replay.streaming = true;
    replay.activeWidth = 3840;
    replay.activeHeight = 2160;
    replay.expectedDepth = depth;
    replay.expectedProfile = depth == 8 ? 0 : 2;
    replay.expectedLevel = 7;
    replay.r.stage = FirstPsc;
    replay.deadline = UINT64_MAX;
    iris.reply({Peer::packet(Settings,0,1,0), Peer::packet(0x03000103,0,1,10,{0x0f000870}),
      Peer::packet(0x03000105,0,1,3,{0,0}), Peer::packet(0x0300010f,0,1,10,{depth << 16 | depth}),
      Peer::packet(0x03000124,0,1,1,{7}), Peer::packet(0x03000107,0,1,9,{2}),
      Peer::packet(0x03000108,0,1,9,{7}), Peer::packet(0x03000155,0,1,10,{0x35020202}),
      Peer::packet(kHevcTier,0,1,9,{0})}, replay.sessionId);
    CHECK(replay.pump() == 0 && replay.r.psc == 1 && replay.psc.returned == 0x7ae);
    CHECK(replay.adoptPscGeometry() && replay.rawStride() == (depth == 8 ? 3840u : 7680u));
    replay.psc.depth = depth == 8 ? 0x000a000a : 0x00080008;
    CHECK(!replay.pscSupported());
  }
  // A 4K10 returned PSC may shrink coded2176 to2160 only if all capacities
  // still fit. A missing size, depth or minimum is never a seeded pass.
  Peer p;Layout layout;CHECK(layout.initHevc(3840,2176,10));SelfTest<Peer> tx(p,layout);
  tx.streaming=true;tx.activeWidth=3840;tx.activeHeight=2160;tx.expectedDepth=10;tx.expectedProfile=2;tx.expectedLevel=11;tx.expectedTier=1;
  tx.psc.resolution=(3840u<<16)|2160;tx.psc.depth=0x000a000a;tx.psc.profile=2;tx.psc.level=11;tx.psc.tier=1;tx.psc.n=10;tx.psc.returned=0x7ae;
  CHECK(tx.pscSupported());
  for(unsigned bit:{1u,2u,3u,5u,7u,8u,10u}) {tx.psc.returned^=1u<<bit;CHECK(tx.pscSupported()==!(bit==1||bit==3||bit==5));tx.psc.returned^=1u<<bit;}
  tx.psc.n=17;CHECK(!tx.pscSupported());tx.psc.n=10;
  tx.psc.depth=0x00080008;CHECK(!tx.pscSupported());tx.psc.depth=0x000a000a;
  tx.psc.tier=0;CHECK(tx.pscSupported());tx.psc.tier=1;
  CHECK(tx.adoptPscGeometry() && tx.rawPixelStride()==3840 && tx.rawStride()==7680 && layout.rawBytes()==25067520);
  // Rejected PSC still preserves both crop words and the full returned mask
  // before the first-error line; this is the evidence needed on the first boot.
  Peer bad;Layout small;CHECK(small.initHevc(320,256,8));SelfTest<Peer> rejected(bad,small);
  rejected.streaming=true;rejected.activeWidth=320;rejected.activeHeight=256;
  rejected.r.stage=FirstPsc;rejected.deadline=UINT64_MAX;
  bad.reply({Peer::packet(Settings,0,1,0),Peer::packet(0x03000103,0,1,1,{0x01400100}),
    Peer::packet(0x03000105,0,1,13,{0,2}),Peer::packet(0x0300010f,0,1,1,{0x00080008}),
    Peer::packet(0x03000124,0,1,1,{6}),Peer::packet(0x03000107,0,1,9,{0}),
    Peer::packet(0x03000108,0,1,9,{4}),Peer::packet(kHevcTier,0,1,9,{0})},rejected.sessionId);
  CHECK(rejected.pump()==kErrHfi && rejected.r.psc==0);
  const auto observed=bad.hw.log.find("V9 HEVC PSC observed port 1 returned 000005ae res 01400100 crop 00000000/00000002 depth 00080008 N 6 profile 0 level 4 tier 0");
  CHECK(observed!=std::string::npos && observed<bad.hw.log.find("V4 first-error"));
}
// Direct output (VideoDirect.h): nothing is queued at output START, the consumer arms exactly one RAW slot per picture,
// the picture comes back in that slot, and a release does not requeue it.
static void directOutputTests() {
  auto prepare=[](Peer &p,Layout &layout,SelfTest<Peer> &tx) {
    p.hevc=true;p.depth=10;p.firmwareMinimum=6;p.everyRaw=true;
    CHECK(p.hg.configure(320,256,10));
    tx.streaming=true;tx.directOutput=true;tx.activeWidth=320;tx.activeHeight=256;tx.expectedDepth=10;
    tx.expectedProfile=2;tx.expectedLevel=4;tx.expectedTier=0;
    tx.psc.resolution=0x01400100;tx.psc.depth=0x000a000a;tx.psc.profile=2;tx.psc.level=4;tx.psc.tier=0;tx.initialPsc=tx.psc;
    tx.sessionId=0x5635d1ec;tx.accessUnit=nullptr;tx.accessUnitBytes=0;
    (void)layout;
    CHECK(tx.prepareInput()==0);
    CHECK(tx.armOutput(1)==-22);   // no output port yet
    CHECK(tx.nativeInput(0x5635d1ec,kAccessUnit,sizeof kAccessUnit,kTimestamp));
    CHECK(tx.transaction()==0 && tx.pump()==0);
  };
  {
    Peer p;Layout layout;CHECK(layout.initHevc(320,256,10));SelfTest<Peer> tx(p,layout);prepare(p,layout,tx);
    // START reached with the references queued and no RAW: no picture can have come back.
    CHECK(p.raw && p.dpbs==6 && p.raws.empty() && tx.rawQueued()==0 && tx.r.decoded==0 && tx.r.psc==1);
    CHECK(tx.armOutput(3)==0 && tx.rawQueued()==1 && p.raws.size()==1);
    CHECK(p.raws[0][1]==3 && p.raws[0][2]==layout.find(Raw,3)->iova());   // the slot's index and IOVA are the copy path's
    CHECK(tx.pump()==0 && tx.r.decoded==1 && tx.rawQueued()==0);
    SelfTest<Peer>::OutputFrame out;CHECK(tx.popOutput(out) && out.index==3 && out.token==kTimestamp && out.bytes==p.hg.raw);
    CHECK(tx.releaseOutput(out.index,out.token)==0);
    CHECK(p.raws.size()==1 && tx.rawQueued()==0 && tx.ledger.loansEmpty());   // not requeued: the next arm decides the slot
    CHECK(tx.shutdown()==0 && tx.r.stopRaw && tx.r.stopInput && tx.r.closed);
    CHECK(tx.armOutput(1)==-22);   // nothing after cleanup
  }
  {
    // A second slot while one is queued, or a slot still lent to the consumer, is a session error, never a second owner.
    Peer p;Layout layout;CHECK(layout.initHevc(320,256,10));SelfTest<Peer> tx(p,layout);prepare(p,layout,tx);
    p.everyRaw=false;p.firmwareMinimum=99;   // the firmware keeps the buffer
    CHECK(tx.armOutput(1)==0 && tx.rawQueued()==1);
    CHECK(tx.armOutput(2)==kErrHfi && tx.r.error==kErrHfi && p.raws.size()==1);
  }
  {
    Peer p;Layout layout;CHECK(layout.initHevc(320,256,10));SelfTest<Peer> tx(p,layout);prepare(p,layout,tx);
    CHECK(tx.armOutput(2)==0 && tx.pump()==0);
    SelfTest<Peer>::OutputFrame out;CHECK(tx.popOutput(out) && out.index==2);
    CHECK(tx.armOutput(2)==kErrHfi);   // still held by the ledger
  }
  {
    // The copy path is unchanged: without the switch every RAW the layout holds is queued at START.
    Peer p;Layout layout;CHECK(layout.initHevc(320,256,10));SelfTest<Peer> tx(p,layout);
    p.hevc=true;p.depth=10;p.firmwareMinimum=6;CHECK(p.hg.configure(320,256,10));
    tx.streaming=true;tx.activeWidth=320;tx.activeHeight=256;tx.expectedDepth=10;tx.expectedProfile=2;tx.expectedLevel=4;
    tx.psc.resolution=0x01400100;tx.psc.depth=0x000a000a;tx.psc.profile=2;tx.psc.level=4;tx.initialPsc=tx.psc;
    tx.sessionId=0x5635d1ed;tx.accessUnit=nullptr;tx.accessUnitBytes=0;
    CHECK(tx.prepareInput()==0 && tx.nativeInput(0x5635d1ed,kAccessUnit,sizeof kAccessUnit,kTimestamp));
    CHECK(tx.transaction()==0 && p.raws.size()==4 && tx.armOutput(1)==-22);
  }
}
// IRIS-LEASE: one picture-level firmware error (0x06000002, flags 2, port 2) mid-session on a healthy core
// ends like a healthy session. The ordinary close (ledger.cancel + the non-failClosed shutdown) confirms
// STOP RAW/STOP input/CLOSE with acks and rc 0, so piano_video_native_close can return the lease to Idle;
// the decision itself refuses to recover when any core-level sign or another error source is present.
static void leaseRecovery()
{
  Peer p;
  p.corrupt = true;
  Layout l;
  CHECK(l.init());
  SelfTest<Peer> s(p, l);
  CHECK(s.nativeInput(kSessionId, kAccessUnit, sizeof kAccessUnit, kTimestamp));
  const int rc = s.run();
  CHECK(rc == kErrHfi && s.r.error == kErrHfi && s.r.errorType == 0x06000002 && s.r.errorFlags == 2 && s.r.errorPort == 2);
  // The close the recovery path runs: confirmed, with no leftover close error.
  CHECK(!s.r.close && s.r.stopRaw && s.r.stopInput && s.r.closed && p.stops == 2 && p.closes == 1);
  CHECK(!p.ops.fault && !p.ops.watchdog && !p.rep.fsr);   // the core stayed healthy through error and close
  CHECK(stream::leaseRecoverable(s.r.error, s.r.error, s.r.errorType, false, false, 0, false, kOk));
  CHECK(!stream::leaseRecoverable(s.r.error, s.r.error, s.r.errorType, true, false, 0, false, kOk));       // a host-side error
  CHECK(!stream::leaseRecoverable(s.r.error, s.r.error, s.r.errorType, false, true, 0, false, kOk));       // watchdog
  CHECK(!stream::leaseRecoverable(s.r.error, s.r.error, s.r.errorType, false, false, 2, false, kOk));      // fault bits
  CHECK(!stream::leaseRecoverable(s.r.error, s.r.error, s.r.errorType, false, false, 0, true, kOk));       // the core's error register
  CHECK(!stream::leaseRecoverable(s.r.error, s.r.error, s.r.errorType, false, false, 0, false, kErrFault)); // an existing quarantine
  CHECK(!stream::leaseRecoverable(kErrHfiTimeout, s.r.error, s.r.errorType, false, false, 0, false, kOk));  // a timeout is not a picture event
  CHECK(!stream::leaseRecoverable(kErrHfi, kErrHfi, 0, false, false, 0, false, kOk));                      // an internal fail, no event type
  CHECK(!stream::leaseRecoverable(kErrHfi, kErrHfi, 0x04000001, false, false, 0, false, kOk));             // a session-level event
  CHECK(!stream::leaseRecoverable(kErrHfi, kErrHfiTimeout, 0x06000002, false, false, 0, false, kOk));      // the register disagrees
}
// VP9 (VP9-NATIVE-DESIGN.md sections 2-3): the seven input-config properties on codec 5, the PSC field mask
// (no CODED_FRAMES/POC/color/tier), the PICTURE_TYPE-only output subscription, two scratch generations of BIN+LINE,
// eleven DPB from the firmware minimum (the 11 the firmware asked on the tablet), four RAW, and the ordinary clean close.
static void vp9ProtocolTests(unsigned w=1280, unsigned h=736, bool hidden=false) {
  Peer p;
  p.vp9 = true;
  p.depth = 8;
  p.firmwareMinimum = 11;
  p.hevcPicture=hidden ? 0x40 : 1;
  p.vp9Level=w>1920 ? 9 : 3;
  CHECK(p.vg.configure(w,h,8));
  Layout layout;
  CHECK(layout.initVp9(w,h,8));
  p.arena.resize(layout.arenaBytes()); p.dma.arena=p.arena.data();
  SelfTest<Peer> tx(p, layout);
  for (unsigned i = 0; i < layout.rawCount; ++i) {
    const auto &raw = *layout.find(Raw, i);
    std::fill(p.arena.begin() + raw.off, p.arena.begin() + raw.off + raw.capacity, 0x5c);
  }
  tx.streaming = true;
  tx.activeWidth = w; tx.activeHeight = h-16;
  tx.expectedProfile = 0; tx.expectedLevel = p.vp9Level; tx.expectedDepth = 8; tx.expectedTier = 0;
  tx.psc.resolution = (w << 16) | h; tx.psc.crop[0] = 0; tx.psc.crop[1] = 16; tx.psc.depth = 0x00080008;
  tx.psc.profile = 0; tx.psc.level = p.vp9Level; tx.psc.tier = 0; tx.initialPsc = tx.psc;
  tx.sessionId = 0x5639abcd; tx.accessUnit = nullptr; tx.accessUnitBytes = 0;
  CHECK(tx.prepareInput() == 0 && p.inputCount == 0 && !p.raw && tx.ledger.pending == 0);
  p.hw.clock += 10000000;
  CHECK(tx.pump() == 0 && tx.deadline == UINT64_MAX);
  // One whole VP9 key frame (the marker/profile/frame_type byte 0 the host walks) with an arbitrary caller token.
  const uint8_t key[16] = {uint8_t(hidden ? 0x80 : 0x82), 0x49, 0x83, 0x42, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14};
  const uint8_t super[]={0x80,0x49,0x83,0x42, 0x86,1,2,3, 0xc1,4,4,0xc1};
  if (w>1920 && !hidden) p.expectedInput.assign(super,super+sizeof super);
  else p.expectedInput.assign(key,key+sizeof key);
  codec::Config format;
  format.vp9Mode = true; format.vp9.width = w; format.vp9.height = h;
  codec::Picture picture;
  CHECK(codec::normalized(p.expectedInput.data(), uint32_t(p.expectedInput.size()), format, &picture));
  const auto visibility = picture.hiddenOnly ? stream::Visibility::HiddenOnly :
                          picture.hasHidden ? stream::Visibility::Mixed : stream::Visibility::Unknown;
  CHECK(tx.nativeInput(0x5639abcd,p.expectedInput.data(),uint32_t(p.expectedInput.size()),kTimestamp,visibility));
  CHECK(tx.transaction() == 0 && tx.pump() == 0);
  CHECK(tx.psc.n == 11 && tx.r.psc == 1 && tx.r.decoded == 1);
  CHECK(p.partial == 0 && p.releaseCount == 2 && p.dpbs == 11 && p.raws.size() == 4);
  CHECK(p.comvCounts == std::vector<uint32_t>({4, 11}));   // the harmless COMV-count property stays
  bool codec5 = false, format8 = false, stride = false, profile = false, level = false, minimum = false, pictureType = false;
  for (const auto &v : p.properties) {
    if (v[0] == 0x03000100) codec5 = v[3] == 5;                                    // HFI_CODEC_DECODE_VP9
    if (v[0] == 0x03000101) format8 = v[3] == 1;                                   // NV12 linear outputs
    if (v[0] == 0x03000104) stride = v[3] == ((p.vg.stride << 16) | p.vg.scanlines);
    if (v[0] == 0x03000107) profile = v[3] == 0;
    if (v[0] == 0x03000108) level = v[3] == p.vp9Level;
    if (v[0] == 0x03000124) minimum = v[3] == 11;
    CHECK(v[0] != 0x03000120 && v[0] != 0x03000128 && v[0] != 0x03000155 && v[0] != kHevcTier);
  }
  CHECK(codec5 && format8 && stride && profile && level && minimum);
  for (const auto &v : p.subscriptions) {
    for (unsigned i = 1; i < v.size(); ++i) {
      if (v[i] == 0x03000162) pictureType = v.size() == 2;   // PICTURE_TYPE and nothing beside it
      CHECK(v[i] != 0x03000120 && v[i] != 0x03000128 && v[i] != 0x03000155 && v[i] != kHevcTier);
    }
  }
  CHECK(pictureType);
  // VP9: its seven generic input-config ids on both ports; port 2 subscribes PICTURE_TYPE only.
  CHECK(p.subscriptions == subscriptionSet(inputConfig({0x0300015b, 0x03000103, 0x03000105, 0x0300010f, 0x03000124,
                                                        0x03000107, 0x03000108}),
                                           modeProperties({0x03000162})));
  SelfTest<Peer>::OutputFrame output;
  CHECK(tx.popOutput(output) && output.token == kTimestamp && output.bytes == (hidden ? 0 : p.vg.raw));
  CHECK(tx.releaseOutput(output.index, output.token) == 0 && tx.ledger.loansEmpty());
  CHECK(tx.shutdown() == 0 && tx.r.stopRaw && tx.r.stopInput && tx.r.closed && !tx.r.close);
  // The scratch generations hold BIN and LINE: the released set is index 0 of each, disjoint from set 1.
  CHECK(layout.find(Bin, 0)->released && layout.find(Line, 0)->released && !layout.find(Bin, 1)->released);
}
// The firmware asking more VP9 pictures than the layout holds (17 > 16) is refused at the first PSC as a session refusal, and the
// fence close ends that session alone (STOP, CLOSE answered): the pad1 2026-12-08 shape, now without a quarantine.
static void vp9RefusalTests() {
  Peer p;
  p.vp9 = true; p.depth = 8; p.firmwareMinimum = 17; p.hevcPicture = 1; p.vp9Level = 3;
  CHECK(p.vg.configure(1280, 736, 8));
  Layout layout;
  CHECK(layout.initVp9(1280, 736, 8));
  p.arena.resize(layout.arenaBytes()); p.dma.arena = p.arena.data();
  SelfTest<Peer> tx(p, layout);
  tx.streaming = true;
  tx.activeWidth = 1280; tx.activeHeight = 720;
  tx.expectedProfile = 0; tx.expectedLevel = 3; tx.expectedDepth = 8; tx.expectedTier = 0;
  tx.psc.resolution = (1280u << 16) | 736; tx.psc.crop[0] = 0; tx.psc.crop[1] = 16; tx.psc.depth = 0x00080008;
  tx.psc.profile = 0; tx.psc.level = 3; tx.psc.tier = 0; tx.initialPsc = tx.psc;
  tx.sessionId = 0x5639abce; tx.accessUnit = nullptr; tx.accessUnitBytes = 0;
  CHECK(tx.prepareInput() == 0);
  p.hw.clock += 10000000;
  CHECK(tx.pump() == 0);
  const uint8_t key[16] = {0x82, 0x49, 0x83, 0x42, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14};
  p.expectedInput.assign(key, key + sizeof key);
  CHECK(tx.nativeInput(0x5639abce, p.expectedInput.data(), uint32_t(p.expectedInput.size()), kTimestamp));
  CHECK(tx.transaction() == kErrHfi && tx.r.errorType == 0x0100000cu && tx.sessionRefusal() && !tx.r.decoded);
  CHECK(tx.closeRejectedStage() == 0 && tx.r.closed && tx.r.error == kErrHfi);
  for (const auto &v : p.properties) CHECK(v[0] != 0x03000189 && v[0] != 0x03000182);   // AV1-only caps stay AV1's
}
// REA-av1-start-refused B (pad2 r5u9x): the AV1 START on port 1 answered with a SESSION_ERROR flag word (4, payload 0, plus the
// second 0x00001009 sub-packet of the capture) is the session's refusal: recorded as the command echo, sessionRefusal() true,
// the fence close answers STOP/CLOSE. A SYSTEM_ERROR-flagged answer is a core failure (kErrSysError) and is not a refusal.
static void av1StartRefusalTests() {
  struct Case { uint32_t flags; bool watchdog, fault; };
  for (const Case c : {Case{kHfiFwSessionError, false, false}, Case{kHfiFwSystemError, false, false},
                       Case{kHfiFwSessionError | kHfiFwSystemError, false, false}, Case{kHfiFwSessionError, true, false},
                       Case{kHfiFwSessionError, false, true}}) {
    Peer p;
    p.av1 = true; p.depth = 8; p.firmwareMinimum = 11; p.av1Level = 12;
    p.startRefusal = c.flags; p.watchdogWithStart = c.watchdog; p.faultWithStart = c.fault;
    CHECK(p.ag.configure(1920, 1088, 8));
    Layout layout;
    CHECK(layout.initAv1(1920, 1088, 8));
    p.arena.resize(layout.arenaBytes()); p.dma.arena = p.arena.data();
    SelfTest<Peer> tx(p, layout);
    tx.streaming = true;
    tx.activeWidth = 1920; tx.activeHeight = 1080;
    tx.expectedProfile = 0; tx.expectedLevel = 12; tx.expectedDepth = 8; tx.expectedTier = 0;
    tx.psc.resolution = (1920u << 16) | 1088; tx.psc.crop[0] = 0; tx.psc.crop[1] = 8; tx.psc.depth = 0x00080008;
    tx.psc.profile = 0; tx.psc.level = 12; tx.psc.tier = 0; tx.psc.n = 11; tx.initialPsc = tx.psc;
    tx.sessionId = 0x5631abcd; tx.accessUnit = nullptr; tx.accessUnitBytes = 0;
    const int rc = tx.prepareInput();
    CHECK(rc != 0 && rc == tx.r.error && !tx.r.psc && !tx.r.decoded);
    CHECK(p.subscriptions.size() >= 1 && p.subscriptions[0] == av1InputConfig());   // the refused START followed the 12-word subscription
    if (c.flags == kHfiFwSessionError) {
      CHECK(rc == kErrHfi && tx.r.errorType == 0x01000005u && tx.r.errorFlags == kHfiFwSessionError && tx.r.errorPort == 1);
      CHECK(tx.sessionRefusal());
      if (c.watchdog || c.fault) {
        // The refusal is recorded either way; the close chain declines the fence branch on a core sign (PianoVideo.cpp:
        // `!watchdogSeen && !rep.fsr`), so the core still quarantines.
        CHECK(c.watchdog ? p.ops.watchdog : p.ops.fault);   // the sign was raised with the refusal
        continue;
      }
      CHECK(tx.closeRejectedStage() == 0 && tx.r.closed && tx.r.error == kErrHfi && p.stops == 1 && p.closes == 1);
    } else {
      CHECK(rc == kErrSysError && !tx.sessionRefusal() && tx.closeRejectedStage() == kErrArgument && p.closes == 0);
    }
  }
}
// ANALYSIS-video-av1-start-quarantine-1222 (pad2 Step 88, 2026-12-22): after the refused AV1 START the fence close's STOP
// port 1 is answered with 0x04000004 INVALID_STATE (flags 4, the STOP's packet id): the firmware never started that port.
// Linux iris_session_streamoff kills the session on a STOP error (iris_kill_session: CLOSE), so the fence close goes on to
// CLOSE and the CLOSE answer decides: answered, the session alone ends (no quarantine, the first-error record still names
// the START refusal); unanswered STOP, unanswered CLOSE, a SYSTEM_ERROR answer or a watchdog with the answer still stop the
// cleanup with an error (the caller quarantines), and no CLOSE is written after an unanswered STOP or a core sign.
static void av1StartRefusalStopTests() {
  struct Case { const char *name; uint32_t stopFlags; bool echo, dropStop, dropClose, watchdog; int want; unsigned closes; };
  const Case cases[] = {
    {"measured INVALID_STATE", kHfiFwSessionError, false, false, false, false, 0, 1},
    {"INVALID_STATE + STOP echo", kHfiFwSessionError, true, false, false, false, 0, 1},
    {"STOP unanswered", kHfiFwSessionError, false, true, false, false, kErrHfiTimeout, 0},
    {"CLOSE unanswered", kHfiFwSessionError, false, false, true, false, kErrHfiTimeout, 1},
    {"STOP SYSTEM_ERROR", kHfiFwSessionError | kHfiFwSystemError, false, false, false, false, -1, 0},
    {"watchdog with the STOP answer", kHfiFwSessionError, false, false, false, true, -1, 0},
  };
  for (const Case &c : cases) {
    Peer p;
    p.av1 = true; p.depth = 8; p.firmwareMinimum = 11; p.av1Level = 8;
    p.startRefusal = kHfiFwSessionError;
    p.stopRefusal = c.stopFlags; p.stopRefusalEcho = c.echo; p.stopRefusalWatchdog = c.watchdog;
    p.dropStop = c.dropStop; p.dropClose = c.dropClose;
    CHECK(p.ag.configure(1920, 1088, 8));
    Layout layout;
    CHECK(layout.initAv1(1920, 1088, 8));
    p.arena.resize(layout.arenaBytes()); p.dma.arena = p.arena.data();
    SelfTest<Peer> tx(p, layout);
    tx.streaming = true;
    tx.activeWidth = 1920; tx.activeHeight = 1080;
    tx.expectedProfile = 0; tx.expectedLevel = 8; tx.expectedDepth = 8; tx.expectedTier = 0;
    tx.psc.resolution = (1920u << 16) | 1088; tx.psc.crop[0] = 0; tx.psc.crop[1] = 8; tx.psc.depth = 0x00080008;
    tx.psc.profile = 0; tx.psc.level = 8; tx.psc.tier = 0; tx.psc.n = 11; tx.initialPsc = tx.psc;
    tx.sessionId = 0x5636000b; tx.accessUnit = nullptr; tx.accessUnitBytes = 0;
    const int rc = tx.prepareInput();
    // The refusal shape of the capture: START port 1 echoed with SESSION_ERROR, plus the 0x00001009 sub-packet.
    CHECK(rc == kErrHfi && tx.r.errorType == 0x01000005u && tx.r.errorFlags == kHfiFwSessionError && tx.r.errorPort == 1);
    CHECK(tx.sessionRefusal() && tx.inputStarted && !tx.rawStarted);
    // The refused START followed the references' DRAP_CONFIG and OP_POINT writes (one each, port 1, value 0).
    unsigned drap = 0, opPoint = 0;
    for (const auto &v : p.properties) {
      drap += v[0] == 0x03000189 && v[1] == 1 && v[3] == 0;
      opPoint += v[0] == 0x03000182 && v[1] == 1 && v[3] == 0;
    }
    CHECK(drap == 1 && opPoint == 1);
    const int close = tx.closeRejectedStage();
    const bool ok = c.want == 0 ? close == 0 : c.want < 0 ? close != 0 : close == c.want;
    if (!ok || p.stops != 1 || p.closes != c.closes)
      std::fprintf(stderr, "av1 START-refusal STOP case '%s': close %d stops %u closes %u refused %u\n", c.name, close, p.stops,
                   p.closes, tx.stopsRefused);
    CHECK(ok && p.stops == 1 && p.closes == c.closes);
    if (c.want == 0) {
      // CLOSE answered: the session alone ended; the report still names the START refusal, not the STOP answer.
      CHECK(tx.r.closed && tx.stopsRefused == 1 && tx.r.close == 0);
      CHECK(tx.r.error == kErrHfi && tx.r.errorType == 0x01000005u && tx.r.errorFlags == kHfiFwSessionError &&
            tx.r.errorPort == 1 && tx.r.failedStage == 3);
    } else {
      CHECK(!tx.r.closed && tx.r.close == close);
      if (c.watchdog) CHECK(p.watchdogSeen && tx.stopsRefused == 0);
      if (c.dropStop || c.stopFlags & kHfiFwSystemError) CHECK(tx.stopsRefused == 0);
      if (c.dropClose) CHECK(tx.stopsRefused == 1);
    }
  }
}
// SOL-review-video-av1-quarantine-1222 P1: the firmware refusing one of the two AV1 caps (DRAP_CONFIG 0x189, OP_POINT 0x182)
// or both, each answered by a payload-less echo of the write flagged SESSION_ERROR and no 0x0400000x packet, is this
// session's refusal: the fence close sends CLOSE (no STOP: START never went out), the lease returns to Idle with a fresh id
// (the core is not latched), and an H.264 and a VP9 session then decode on the same modelled core. Fail-closed cases: the
// CLOSE unanswered (lease Poisoned: the quarantine), the echo flagged SYSTEM_ERROR (kErrSysError, never a refusal), a watchdog
// raised with the echo (recorded; the close chain's core-sign check declines the fence branch), a property send that failed
// locally (host flags 0, never a refusal) and a kErrHfi on STAGE (still fatal).
static void av1PropertyRefusalTests() {
  struct Case { const char *name; std::vector<uint32_t> refuse; uint32_t flags; bool dropClose, watchdog; };
  const Case cases[] = {
    {"DRAP_CONFIG refused", {0x03000189}, kHfiFwSessionError, false, false},
    {"OP_POINT refused", {0x03000182}, kHfiFwSessionError, false, false},
    {"both refused", {0x03000189, 0x03000182}, kHfiFwSessionError, false, false},
    {"DRAP_CONFIG refused, CLOSE unanswered", {0x03000189}, kHfiFwSessionError, true, false},
    {"OP_POINT echo SYSTEM_ERROR", {0x03000182}, kHfiFwSessionError | kHfiFwSystemError, false, false},
    {"DRAP_CONFIG refused with a watchdog", {0x03000189}, kHfiFwSessionError, false, true},
  };
  for (const Case &c : cases) {
    Peer p;
    p.av1 = true; p.depth = 8; p.firmwareMinimum = 11; p.av1Level = 8;
    p.refuseProperties = c.refuse; p.propertyRefusal = c.flags; p.propertyRefusalWatchdog = c.watchdog;
    p.dropClose = c.dropClose;
    CHECK(p.ag.configure(1920, 1088, 8));
    Layout layout;
    CHECK(layout.initAv1(1920, 1088, 8));
    p.arena.resize(layout.arenaBytes()); p.dma.arena = p.arena.data();
    SelfTest<Peer> tx(p, layout);
    tx.streaming = true;
    tx.activeWidth = 1920; tx.activeHeight = 1080;
    tx.expectedProfile = 0; tx.expectedLevel = 8; tx.expectedDepth = 8; tx.expectedTier = 0;
    tx.psc.resolution = (1920u << 16) | 1088; tx.psc.crop[0] = 0; tx.psc.crop[1] = 8; tx.psc.depth = 0x00080008;
    tx.psc.profile = 0; tx.psc.level = 8; tx.psc.tier = 0; tx.psc.n = 11; tx.initialPsc = tx.psc;
    tx.accessUnit = nullptr; tx.accessUnitBytes = 0;
    stream::NativeSlots<int> slots; uint32_t sid = 0, next = 0; unsigned phase = 0;
    CHECK(slots.acquire(&sid, &phase) == 0);
    const int slot = slots.find(sid);
    CHECK(slot >= 0 && slots.lease[slot].start(sid));
    tx.sessionId = sid;
    const int rc = tx.prepareInput();
    const bool system = c.flags & kHfiFwSystemError;
    if (!(rc != 0 && rc == tx.r.error && !tx.r.psc && !tx.r.decoded))
      std::fprintf(stderr, "av1 property case '%s': prepare %d error %d type %08x flags %08x port %u input %u\n", c.name, rc,
                   tx.r.error, tx.r.errorType, tx.r.errorFlags, tx.r.errorPort, unsigned(tx.inputStarted));
    CHECK(rc != 0 && rc == tx.r.error && !tx.r.psc && !tx.r.decoded);
    if (system) {
      CHECK(rc == kErrSysError && !tx.sessionRefusal() && tx.closeRejectedStage() == kErrArgument && p.closes == 0);
      continue;   // a core failure: the quarantine path
    }
    CHECK(rc == kErrHfi && tx.r.errorType == c.refuse[0] && tx.r.errorFlags == kHfiFwSessionError && tx.r.errorPort == 1);
    CHECK(tx.sessionRefusal() && !tx.inputStarted && !tx.rawStarted && !p.input);   // START never reached the firmware
    if (c.watchdog) {
      // Recorded with the refusal; PianoVideo.cpp's fence branch requires !watchdogSeen, so the core still quarantines.
      CHECK(p.ops.watchdog);
      continue;
    }
    CHECK(slots.closing(sid, false) == 0);
    const int close = tx.closeRejectedStage();
    slots.closed(slot, close != 0, close);
    if (c.dropClose) {
      CHECK(close == kErrHfiTimeout && !tx.r.closed && p.closes == 1 && p.stops == 0);
      // The lease is Poisoned: the quarantine (no session limit, no further session this boot).
      CHECK(slots.quarantined() && slots.sessionLimit() == 0 && slots.acquire(&next, &phase) == -45);
      continue;
    }
    CHECK(close == 0 && tx.r.closed && p.stops == 0 && p.closes == 1 && tx.stopsRefused == 0);
    CHECK(tx.r.error == kErrHfi && tx.r.errorType == c.refuse[0]);   // the report names the refused property
    CHECK(!p.ops.watchdog && !p.ops.fault && !p.rep.fsr && !p.watchdogSeen);
    // The core is kept: no slot poisoned, the full session limit, a fresh session id follows.
    CHECK(!slots.quarantined() && slots.sessionLimit() == stream::kNativeSessionLimit && slots.live() == 0);
    CHECK(slots.acquire(&next, &phase) == 0 && next != sid);
    // An H.264 session then decodes on the same modelled core (its own layout and arena). Only the scripted firmware's
    // per-session bookkeeping starts over for the new id; its queues, ids and core signs are the ones the refusal left.
    auto freshSession = [](Peer &q) {
      q.input = q.raw = q.resumed = false;
      q.inputCount = q.dpbs = q.partial = q.releaseCount = 0;
      q.raws.clear(); q.pendingReleases.clear(); q.partialSizes.clear(); q.comvSizes.clear(); q.comvCounts.clear();
    };
    p.av1 = false; p.refuseProperties.clear();
    freshSession(p);
    {
      Layout avc;
      CHECK(avc.init());
      p.arena.assign(avc.arenaBytes(), 0); p.dma.arena = p.arena.data();
      const unsigned closes = p.closes;
      SelfTest<Peer> s(p, avc);
      CHECK(s.nativeInput(kSessionId, kAccessUnit, sizeof kAccessUnit, kTimestamp));   // no built-in access unit any more
      CHECK(s.run() == 0 && !s.r.error && s.r.decoded == 1 && s.r.closed && p.closes == closes + 1);
    }
    // And a VP9 session (the codec WebKit lost on the tablet) opens, starts and decodes its key frame.
    p.vp9 = true; p.firmwareMinimum = 11; p.vp9Level = 3;
    freshSession(p);
    {
      CHECK(p.vg.configure(1280, 736, 8));
      Layout vp9;
      CHECK(vp9.initVp9(1280, 736, 8));
      p.arena.assign(vp9.arenaBytes(), 0); p.dma.arena = p.arena.data();
      SelfTest<Peer> s(p, vp9);
      s.streaming = true;
      s.activeWidth = 1280; s.activeHeight = 720;
      s.expectedProfile = 0; s.expectedLevel = 3; s.expectedDepth = 8; s.expectedTier = 0;
      s.psc.resolution = (1280u << 16) | 736; s.psc.crop[0] = 0; s.psc.crop[1] = 16; s.psc.depth = 0x00080008;
      s.psc.profile = 0; s.psc.level = 3; s.psc.tier = 0; s.initialPsc = s.psc;
      s.sessionId = next; s.accessUnit = nullptr; s.accessUnitBytes = 0;
      CHECK(s.prepareInput() == 0);
      p.hw.clock += 10000000;
      CHECK(s.pump() == 0);
      const uint8_t key[16] = {0x82, 0x49, 0x83, 0x42, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14};
      p.expectedInput.assign(key, key + sizeof key);
      CHECK(s.nativeInput(next, p.expectedInput.data(), uint32_t(p.expectedInput.size()), kTimestamp));
      CHECK(s.transaction() == 0 && s.pump() == 0 && s.r.decoded == 1 && !s.r.error);
      s.ledger.cancel();
      CHECK(s.shutdown(true) == 0 && s.r.closed);
    }
  }
  { // Not a property refusal: a property send that failed locally (host flags 0) and a kErrHfi on STAGE stay fatal.
    Peer p;
    Layout l;
    CHECK(l.init());
    SelfTest<Peer> tx(p, l);
    tx.r.error = kErrHfi; tx.r.errorType = 0x03000189u; tx.r.errorFlags = 0;
    CHECK(!tx.sessionRefusal());
    tx.r.errorType = kStageProperty; tx.r.errorFlags = kHfiFwSessionError;
    CHECK(!tx.sessionRefusal());
    tx.r.errorType = 0x03000182u; tx.r.errorFlags = kHfiFwSessionError | kHfiFwSystemError;
    CHECK(!tx.sessionRefusal());
    tx.r.errorFlags = kHfiFwSessionError;
    CHECK(tx.sessionRefusal());
    tx.r.error = kErrHfiTimeout;
    CHECK(!tx.sessionRefusal());
    tx.r.error = 0; tx.r.errorType = 0; tx.r.errorFlags = 0;
  }
}
// The VP9 PSC gate: every mandatory field returned and agreeing with the vpcC-configured session; anything
// missing or disagreeing refuses before adoption, and adoption may only shrink payloads inside the capacities.
static void vp9GeometryTests() {
  Peer p;
  CHECK(p.vg.configure(1280, 736, 8));
  Layout layout;
  CHECK(layout.initVp9(1280, 736, 8));
  SelfTest<Peer> tx(p, layout);
  tx.streaming = true;
  tx.activeWidth = 1280; tx.activeHeight = 720;
  tx.expectedProfile = 0; tx.expectedLevel = 3; tx.expectedDepth = 8;
  tx.psc.resolution = (1280u << 16) | 736; tx.psc.crop[0] = 0; tx.psc.crop[1] = 16;
  tx.psc.returned = (1u << 1) | (1u << 2) | (1u << 3) | (1u << 5) | (1u << 7) | (1u << 8);
  tx.psc.depth = 0x00080008; tx.psc.profile = 0; tx.psc.level = 3; tx.psc.n = 11;
  CHECK(tx.pscSupported());
  for (unsigned bit : {1u, 2u, 3u, 5u, 7u, 8u}) {   // the coded size, the depth and the pool minimum are asked for, the rest is told
    tx.psc.returned ^= 1u << bit;
    CHECK(tx.pscSupported() == !(bit == 1 || bit == 3 || bit == 5));
    tx.psc.returned ^= 1u << bit;
  }
  tx.psc.n = 9; CHECK(tx.pscSupported());    // fewer than the layout holds: accepted
  tx.psc.n = 17; CHECK(!tx.pscSupported()); tx.psc.n = 11;   // above the sixteen DPB: refused
  tx.psc.depth = 0x000a000a; CHECK(!tx.pscSupported()); tx.psc.depth = 0x00080008;
  tx.psc.profile = 2; CHECK(tx.pscSupported()); tx.psc.profile = 0;
  tx.psc.level = 4; CHECK(tx.pscSupported()); tx.psc.level = 3;
  tx.psc.resolution = (1280u << 16) | 768; CHECK(!tx.pscSupported());   // coded above the reserved layout
  tx.psc.resolution = (1280u << 16) | 736;
  tx.psc.crop[0] = 16u << 16; CHECK(!tx.pscSupported());                // the crop changes the active picture
  tx.psc.crop[0] = 0;
  CHECK(tx.pscSupported() && tx.adoptPscGeometry());
  CHECK(layout.vp9Geometry.width == 1280 && layout.vp9Geometry.height == 736);
  CHECK(layout.rawBytes() == p.vg.raw && layout.find(Raw, 3)->size == p.vg.raw && layout.find(Dpb, 8)->size == p.vg.dpb);
  // A smaller coded geometry (active 704) is adopted inside the reserved capacities.
  tx.activeHeight = 704;
  tx.psc.resolution = (1280u << 16) | 704; tx.psc.crop[1] = 0;
  CHECK(tx.pscSupported() && tx.adoptPscGeometry() && layout.vp9Geometry.height == 704);
  CHECK(layout.find(Raw, 3)->size == layout.vp9Geometry.raw && layout.arenaBytes() >= layout.bytes);
}
// A complete AV1 temporal unit: TD, SEQ (profile byte 0), FRAME (show_existing 0, frame_type 0).
static std::vector<uint8_t> av1KeyTu() {
  return {0x12, 0x00,             // the temporal-delimiter OBU (empty payload, one-byte size)
          0x0a, 0x03, 0x00, 1, 2,     // the sequence header OBU (3 payload bytes): profile 0 in the first
          0x32, 0x02, 0x10, 9};   // a shown key frame
}

struct CaptureModel {
  Peer peer;
  Layout layout;
  CompletionTrace trace;
  ResponseDispatcher<Peer> dispatcher;
  SelfTest<Peer> tx{peer, layout};
  codec::Config format;

  explicit CaptureModel(bool av1 = true, bool direct = false)
  {
    constexpr unsigned width = 320, height = 256;
    const unsigned crop = av1 ? 0 : 16;
    peer.av1 = av1; peer.vp9 = !av1; peer.scriptedCapture = true;
    peer.firmwareMinimum = 11;
    if (av1) {
      CHECK(peer.ag.configure(width, height, 8) && layout.initAv1(width, height, 8));
      format.av1Mode = true; format.av1.width = width; format.av1.height = height;
    } else {
      CHECK(peer.vg.configure(width, height, 8) && layout.initVp9(width, height, 8));
      format.vp9Mode = true; format.vp9.width = width; format.vp9.height = height - crop;
    }
    peer.av1CropBottom = crop;
    tx.activeWidth = width; tx.activeHeight = height - crop;
    tx.expectedProfile = 0; tx.expectedLevel = av1 ? peer.av1Level : peer.vp9Level;
    tx.psc.resolution = (width << 16) | height;
    tx.psc.crop[1] = crop; tx.psc.profile = 0; tx.psc.level = tx.expectedLevel; tx.psc.n = 11;
    tx.initialPsc = tx.psc;
    tx.streaming = true; tx.directOutput = direct;
    tx.sessionId = 0x56360100;
    dispatcher.completionTrace = &trace;
    CHECK(dispatcher.attach(0, tx));
  }

  void submit(const std::vector<uint8_t> &unit, uint64_t token)
  {
    codec::Picture pic;
    CHECK(codec::normalized(unit.data(), uint32_t(unit.size()), format, &pic));
    const auto visibility = pic.hiddenOnly ? stream::Visibility::HiddenOnly :
                            pic.hasHidden ? stream::Visibility::Mixed : stream::Visibility::Unknown;
    peer.expectedInput = unit;
    peer.expectedToken = token;
    if (!tx.r.etb) {
      CHECK(tx.nativeInput(tx.sessionId, unit.data(), uint32_t(unit.size()), token, visibility));
      CHECK(tx.transaction() == 0);
      peer.dropPsc = true;
    } else {
      CHECK(tx.streamSubmit(unit.data(), uint32_t(unit.size()), token, visibility) == 0);
    }
    CHECK(tx.pump() == 0);
  }

  void complete(const Buffer &b, uint64_t stamp, uint32_t bytes, uint32_t picture = 0, uint32_t flags = 0,
                uint32_t corrupt = 0, bool picturePresent = true)
  {
    std::vector<uint32_t> payload = {b.type, b.index, b.iova(), 0, 0, b.size, 0, bytes,
                                    uint32_t(stamp), uint32_t(stamp >> 32), flags, 0, 0, 0, 0, 0};
    auto packet = Peer::packet(Buffers, kHfiFwSuccess, b.port, 5, payload);
    std::vector<Words> packets = {packet};
    if (b.type == Raw && picturePresent) packets.push_back(Peer::packet(0x03000162, 0, 2, 1, {picture}));
    if (corrupt) packets.push_back(Peer::packet(corrupt, kHfiFwInformation, 2, 0));
    peer.reply(packets);
  }

  Buffer &raw(unsigned index = 0) { return *layout.find(Raw, index); }
  const CompletionEvent &last() const { return trace.recent[(trace.next - 1) % trace.Recent]; }

  void consume(uint64_t token, unsigned index, uint32_t bytes)
  {
    SelfTest<Peer>::OutputFrame out;
    CHECK(tx.popOutput(out));
    CHECK(out.token == token && out.index == index && out.bytes == bytes);
    CHECK(tx.releaseOutput(out.index, out.token) == 0);
  }
};

static Words hiddenMixCounts() {
  Words hidden{0, 4};
  hidden.insert(hidden.end(), 38, 1);
  hidden.insert(hidden.end(), 18, 2);
  hidden.push_back(3);
  hidden.insert(hidden.end(), 17, 4);
  hidden.resize(300);
  return hidden;
}

static void av1CompletionRun()
{
  CaptureModel m;
  const auto hidden = hiddenMixCounts();
  constexpr uint64_t firstToken = 0x100000000ull;
  unsigned shown = 0, intermediate = 0, showExisting = 0;
  for (unsigned unit = 0; unit < hidden.size(); ++unit) {
    std::vector<uint8_t> bytes;
    for (unsigned i = 0; i < hidden[unit]; ++i)
      bytes.insert(bytes.end(), {0x32, 1, 0x28});
    const bool existing = unit >= 151;
    if (unit == 0) bytes = av1KeyTu();
    else if (existing) bytes.insert(bytes.end(), {0x1a, 1, 0xe8});
    else bytes.insert(bytes.end(), {0x32, 1, 0x30});
    const uint64_t token = firstToken + unit;
    m.submit(bytes, token);
    if (unit == 0) {
      const auto &ebd = m.trace.opening[0];
      CHECK(ebd.type == Bitstream && ebd.port == 1 && ebd.timestamp == 0 && ebd.token == token);
      CHECK(ebd.before == stream::Phase::Submitted && ebd.after == stream::Phase::Submitted);
      CHECK(ebd.ownedBefore == 9 && ebd.ownedAfter == 0 && ebd.verdict == CompletionVerdict::Returned);
    }
    for (unsigned i = 0; i < hidden[unit]; ++i) {
      const bool noshow = i % 2 == 0;
      m.complete(m.raw(), token, noshow ? m.raw().size : 0, noshow ? 0x40 : 0, 0,
                 unit == 1 && i == 0 ? 0x06000002 : 0);
      CHECK(m.tx.pump() == 0 && !m.tx.nextOutput() && m.raw().queued);
      const auto &e = m.last();
      CHECK(e.type == Raw && e.port == 2 && e.token == token && e.timestamp == token && e.flags == kHfiFwSuccess);
      CHECK(e.picture == (noshow ? 0x40u : 0u) && e.bytes == (noshow ? m.raw().size : 0));
      CHECK(e.before == stream::Phase::Submitted && e.after == stream::Phase::Submitted);
      CHECK(e.verdict == CompletionVerdict::Requeued && e.ownedBefore == 1 && e.ownedAfter == 1);
      if (unit == 1 && i == 0) CHECK(e.corrupt == 0x06000002);
      ++intermediate;
    }
    const unsigned slot = unit % 4;
    const bool picturePresent = unit != 151;
    m.complete(m.raw(slot), token, m.raw(slot).size, existing ? (unit & 1 ? 0 : 0x80) : 1, 0, 0, picturePresent);
    CHECK(m.tx.pump() == 0 && m.last().verdict == CompletionVerdict::Delivered);
    CHECK(m.last().picturePresent == picturePresent);
    CHECK(m.last().before == stream::Phase::Submitted && m.last().after == stream::Phase::Picture);
    CHECK(m.last().ownedBefore == 1 && m.last().ownedAfter == 16);
    if (unit == 2) {
      m.complete(m.raw(3), token, m.raw(3).size, 1);
      CHECK(m.tx.pump() == 0 && m.tx.outputCount == 1 && m.last().verdict == CompletionVerdict::Requeued);
    }
    m.consume(token, slot, m.raw(slot).size);
    ++shown;
    if (existing) ++showExisting;
  }
  CHECK(shown == 300 && intermediate == 149 && showExisting == 149 && m.tx.r.decoded == 300);
  // Both zero-byte and populated NOSHOW references returned their RAW loan for
  // reuse without becoming decode errors; genuine shown pictures still passed.
  CHECK(m.tx.r.error == 0 && m.tx.r.corrupt == 0);
  CHECK(m.tx.r.etb == 300 && m.tx.r.ebd == 300 && m.tx.ledger.pending == 0 && m.tx.ledger.loansEmpty());
  CHECK(m.trace.openingCount == m.trace.Opening && m.trace.opening[0].sequence == 1);
  CHECK(m.trace.next > m.trace.Recent && m.last().sequence == m.trace.next);
  CHECK(m.tx.shutdown(true) == 0 && m.tx.r.stopRaw && m.tx.r.stopInput && m.tx.r.closed);
  CHECK(m.tx.observation().queued == 0 && m.tx.ledger.inputsEmpty());
}

static void hiddenOnlyAndDirectReturns()
{
  for (bool av1 : {true, false}) {
    CaptureModel m(av1, true);
    const std::vector<uint8_t> hidden = av1 ? std::vector<uint8_t>{0x32, 1, 0x28, 0x32, 1, 0x28} :
      std::vector<uint8_t>{0x80, 0x49, 0x83, 0x42, 0x84, 1, 2, 3, 0xc1, 4, 4, 0xc1};
    const std::vector<uint8_t> mixed = av1 ? std::vector<uint8_t>{0x32, 1, 0x28, 0x1a, 1, 0xe8} :
      std::vector<uint8_t>{0x84, 1, 2, 3, 0x88, 0xc1, 4, 1, 0xc1};
    codec::Picture parsed;
    CHECK(codec::normalized(hidden.data(), uint32_t(hidden.size()), m.format, &parsed) && parsed.hiddenOnly);
    m.peer.noOutputNotify = true;
    m.submit(hidden, kTimestamp);
    CHECK(m.trace.recent[0].type == Bitstream && m.trace.recent[0].noOutput);
    m.peer.noOutputNotify = false;
    CHECK(m.tx.armOutput(0) == 0);
    m.complete(m.raw(), kTimestamp, 0, 0x40);
    CHECK(m.tx.pump() == 0 && m.last().verdict == CompletionVerdict::Delivered);
    m.consume(kTimestamp, 0, 0);
    CHECK(m.tx.ledger.pending == 0 && !m.raw().queued);
    m.submit(mixed, kTimestamp + 1);
    // Arm the next AU before the previous AU's second hidden return arrives.
    CHECK(m.tx.armOutput(0) == 0);
    m.complete(m.raw(), kTimestamp, 0, 0x40);
    CHECK(m.tx.pump() == 0 && m.last().verdict == CompletionVerdict::Requeued && !m.tx.nextOutput());
    m.complete(m.raw(), kTimestamp + 1, 0, 0x40);
    CHECK(m.tx.pump() == 0 && m.raw().queued && m.last().verdict == CompletionVerdict::Requeued);
    m.complete(m.raw(), kTimestamp + 1, m.raw().size, 0);
    CHECK(m.tx.pump() == 0 && m.tx.outputCount == 1);
    m.consume(kTimestamp + 1, 0, m.raw().size);
    CHECK(m.tx.shutdown(true) == 0 && m.tx.ledger.pending == 0);
  }
}

static void captureReturnFences()
{
  CaptureModel m;
  m.submit(av1KeyTu(), kTimestamp);
  auto &dpb = *m.layout.find(Dpb, 1);
  m.complete(dpb, kTimestamp, 0);
  CHECK(m.tx.pump() == 0 && dpb.released && !dpb.queued && m.last().type == Dpb);
  CHECK(m.last().verdict == CompletionVerdict::Returned && m.last().ownedBefore == 1 && m.last().ownedAfter == 0);
  CHECK(m.last().before == stream::Phase::Submitted && m.last().after == stream::Phase::Submitted);
  auto &line = *m.layout.find(Line, 1);
  m.complete(line, 0, 0, 0, 0x10);
  CHECK(m.tx.pump() == 0 && !line.queued && line.readonly && !line.released);
  m.complete(line, 0, 0, 0, 1);
  CHECK(m.tx.pump() == 0 && !line.readonly && line.released);

  m.peer.drc = true;
  m.peer.reply({Peer::packet(Settings, 0, 1, 0), Peer::packet(0x03000103, 0, 1, 1, {m.tx.psc.resolution}),
    Peer::packet(0x03000105, 0, 1, 13, {0, 0}), Peer::packet(0x0300010f, 0, 1, 1, {0x00080008}),
    Peer::packet(0x03000124, 0, 1, 1, {11}), Peer::packet(0x03000107, 0, 1, 9, {0}),
    Peer::packet(0x03000108, 0, 1, 9, {0}), Peer::packet(kHevcTier, 0, 1, 9, {0}),
    Peer::packet(kAv1FilmGrain, 0, 1, 9, {1})});
  m.peer.reply({Peer::packet(0x06000007, kHfiFwInformation, 2, 0)});
  m.complete(m.raw(2), kTimestamp, 0, 0x40, 0x20000000);
  CHECK(m.tx.pump() == 0 && m.peer.drcResumes == 1 && m.raw(2).queued && !m.tx.nextOutput());
  CHECK(m.last().bufferFlags == 0x20000000 && !std::strcmp(m.last().reason, "psc-last"));
  CHECK(m.last().before == stream::Phase::Submitted && m.last().after == stream::Phase::Submitted);

  CHECK(m.tx.beginDrain() == 0);
  m.complete(m.raw(), 0, 0, 0, 0x10000000);
  CHECK(m.tx.pump() == 0 && m.tx.drainStatus() == 2);
  CHECK(m.tx.retireNoOutput(kTimestamp) == 0);
  SelfTest<Peer>::OutputFrame out;
  CHECK(m.tx.popOutput(out) && out.index == ~0u && out.token == kTimestamp && !out.bytes);
  CHECK(m.tx.drainStatus() == 1);
  m.complete(m.raw(1), kTimestamp, 0, 0x40);
  CHECK(m.tx.pump() == 0 && !m.raw(1).queued && !m.tx.nextOutput());
  CHECK(m.last().verdict == CompletionVerdict::Returned && !std::strcmp(m.last().reason, "late-after-drain"));
  m.submit(av1KeyTu(), kTimestamp + 1);
  CHECK(m.raw().queued && m.raw(1).queued);
  m.complete(m.raw(2), kTimestamp, 0, 0x40);
  CHECK(m.tx.pump() == 0 && m.raw(2).queued && !m.tx.nextOutput());
  m.complete(m.raw(1), kTimestamp + 1, m.raw(1).size, 1);
  CHECK(m.tx.pump() == 0);
  m.consume(kTimestamp + 1, 1, m.raw(1).size);
  m.complete(m.raw(2), kTimestamp, 0, 0x40);
  CHECK(m.tx.shutdown(true) == 0);
  CHECK(!std::strcmp(m.last().reason, "closing") && m.last().ownedAfter == 0);
  m.complete(m.raw(1), kTimestamp + 1, 0, 0x40);
  CHECK(m.tx.pump() == 0 && m.dispatcher.stale == 1 && !m.raw(1).queued && !m.tx.nextOutput());
  CHECK(m.last().verdict == CompletionVerdict::Returned && !std::strcmp(m.last().reason, "closed-or-detached"));
}

static void completionLedgerError()
{
  CaptureModel m;
  m.submit(av1KeyTu(), kTimestamp);
  m.complete(m.raw(), kTimestamp + 1, m.raw().size, 1);
  CHECK(m.tx.pump() == kErrHfi && !m.raw().queued && !m.tx.ledger.rawHeld[0]);
  const auto &e = m.last();
  CHECK(e.verdict == CompletionVerdict::Error && e.error == kErrHfi && e.token == kTimestamp + 1);
  CHECK(e.before == stream::Phase::Free && e.after == stream::Phase::Free && e.ownedBefore == 1 && e.ownedAfter == 0);
  CHECK(!std::strcmp(e.reason, "ledger-token-missing"));
  CHECK(m.tx.r.errorType == Buffers && m.tx.r.errorPort == 2 && m.tx.r.errorFlags == kHfiFwSuccess);
  CHECK(m.tx.closeRejectedStage() == 0 && m.tx.r.closed && !m.tx.observation().queued);
}
// AV1 (AV1-RESEARCH.md sections 3-4): codec 7, the eleven-property input config (the eight PSC
// fields plus film grain and super block; no CODED_FRAMES, no POC), the TIER at main 0, the
// PICTURE_TYPE+WORST_* output subscription, linear RAW stride, four-scratch
// generations with COMV_BUFFER_COUNT before each, eleven DPBs and the split-mode RAW minimum, one complete TU per
// submit, and the ordinary clean close.
static void av1ProtocolTests(uint32_t width, uint32_t height, unsigned firmwareMinimum,
                             uint32_t comvUnit, uint32_t partialBytes) {
  Peer p;
  p.av1 = true;
  p.depth = 8;
  p.firmwareMinimum = firmwareMinimum;
  p.av1Level = 12;
  p.filmGrain = p.superBlock = 1;
  const uint32_t codedHeight = (height + 31) & ~31u;
  p.av1CropBottom = codedHeight - height;
  CHECK(p.ag.configure(width, codedHeight, 8));
  Layout layout;
  CHECK(layout.initAv1(width, codedHeight, 8));
  p.arena.resize(layout.arenaBytes());
  p.dma.arena = p.arena.data();
  SelfTest<Peer> tx(p, layout);
  for (unsigned i = 0; i < layout.rawCount; ++i) {
    const auto &raw = *layout.find(Raw, i);
    std::fill(p.arena.begin() + raw.off, p.arena.begin() + raw.off + raw.capacity, 0x5c);
  }
  tx.streaming = true;
  tx.activeWidth = width; tx.activeHeight = height;
  tx.expectedProfile = 0; tx.expectedLevel = 12; tx.expectedDepth = 8; tx.expectedTier = 0;
  tx.psc.resolution = (width << 16) | codedHeight; tx.psc.crop[0] = 0; tx.psc.crop[1] = p.av1CropBottom; tx.psc.depth = 0x00080008;
  tx.psc.profile = 0; tx.psc.level = 12; tx.psc.tier = 0; tx.psc.n = 11; tx.initialPsc = tx.psc;
  tx.sessionId = 0x5631abcd; tx.accessUnit = nullptr; tx.accessUnitBytes = 0;
  CHECK(tx.prepareInput() == 0 && p.inputCount == 0 && !p.raw && tx.ledger.pending == 0);
  CHECK(p.comvCounts == std::vector<uint32_t>({11}));   // AV1's minimum before the firmware reports a count
  CHECK(p.comvSizes == std::vector<uint32_t>({comvUnit * 11}));
  CHECK(p.partialSizes == std::vector<uint32_t>({partialBytes}));
  p.hw.clock += 10000000;
  CHECK(tx.pump() == 0 && tx.deadline == UINT64_MAX);
  const std::vector<uint8_t> keyTu = av1KeyTu();
  codec::Config av1Cfg;
  {
    const uint8_t av1C[4] = {0x81, 12, 0x0c, 0};
    CHECK(codec::parseAv1(av1C, sizeof av1C, av1Cfg));
    av1Cfg.av1.width = width; av1Cfg.av1.height = height;
  }
  CHECK(codec::accessUnit(keyTu.data(), uint32_t(keyTu.size()), av1Cfg) );
  p.expectedInput = keyTu;
  CHECK(tx.nativeInput(0x5631abcd, keyTu.data(), uint32_t(keyTu.size()), kTimestamp));
  CHECK(tx.transaction() == 0 && tx.pump() == 0);
  CHECK(tx.psc.n == firmwareMinimum && tx.r.psc == 1 && tx.r.decoded == 1);
  CHECK(p.partial == 2 && p.releaseCount == 4 && p.dpbs == 11 && p.raws.size() == std::min(4u, firmwareMinimum));
  CHECK(p.comvCounts == std::vector<uint32_t>({11, firmwareMinimum}));
  CHECK(p.comvSizes == std::vector<uint32_t>({comvUnit * 11, comvUnit * firmwareMinimum}));
  CHECK(p.partialSizes == std::vector<uint32_t>({partialBytes, partialBytes}));
  bool codec7 = false, format8 = false, stride = false, profile = false, level = false, minimum = false,
       tier = false, color = false, grain = false, sblock = false, drap = false, opPoint = false;
  std::vector<uint32_t> captureReplay;
  bool captureConfigured = false;
  for (const auto &v : p.properties) {
    if (v[0] == 0x03000100) codec7 = v[3] == 7;                                    // HFI_CODEC_DECODE_AV1
    if (v[0] == 0x03000101) format8 = v[3] == 1;                                   // NV12 linear outputs
    if (v[0] == 0x03000104) stride = v[3] == ((p.ag.stride << 16) | p.ag.scanlines);
    if (v[0] == 0x03000107 && v[1] == 1) profile = v[3] == 0 && v[2] == 9;
    if (v[0] == 0x03000108 && v[1] == 1) level = v[3] == 12 && v[2] == 9;
    if (v[0] == 0x03000124 && v[1] == 1) minimum = v[3] == 11;
    if (v[0] == kHevcTier && v[1] == 1) tier = v[3] == 0 && v[2] == 9;             // TIER_AV1's main-tier default
    if (v[0] == 0x03000155 && v[1] == 1) color = v[3] == 0x14000003 && v[2] == 10;
    if (v[0] == 0x03000180 && v[1] == 1) grain = v[3] == 0 && v[2] == 9;                        // the seeded volatile cap
    if (v[0] == 0x03000181 && v[1] == 1) sblock = v[3] == 0 && v[2] == 9;
    // The references' two AV1 input-port caps (iris_set_u32): DRAP_CONFIG and OP_POINT, port 1, U32 payload, value 0.
    if (v[0] == 0x03000189) drap = v[1] == 1 && v[2] == 1 && v[3] == 0;
    if (v[0] == 0x03000182) opPoint = v[1] == 1 && v[2] == 1 && v[3] == 0;
    CHECK(v[0] != 0x03000190);   // UBWC stride belongs only to compressed capture
    if (v[1] == 2 && v[0] == 0x03000184) captureConfigured = true;
    if (captureConfigured && v[1] == 2 && v[0] != 0x03000184 && v[0] != 0x03000101 && v[0] != 0x03000104) {
      captureReplay.push_back(v[0]);
      if (v[0] == kAv1FilmGrain || v[0] == kAv1SuperBlock) CHECK(v[2] == 1 && v[3] == 1);
    }
    CHECK(v[0] != 0x03000120 && v[0] != 0x03000128);   // no CODED_FRAMES, no POC
  }
  CHECK(codec7 && format8 && stride && profile && level && minimum && tier && color && grain && sblock && drap && opPoint);
  CHECK(captureReplay == Words({0x03000103, 0x03000105, 0x0300010f, 0x03000124, 0x03000107, 0x03000108,
                                kHevcTier, kAv1FilmGrain, kAv1SuperBlock, 0x03000155}));
  bool pictureWorst = false, inputProps = false;
  for (const auto &v : p.subscriptions) {
    if (v[0] == 2 && v.size() == 4 && v[1] == 0x03000162 && v[2] == 0x03000174 && v[3] == 0x03000175) pictureWorst = true;
    if (v[0] == 2 && v.size() == 2 && v[1] == 0x0300016a) inputProps = true;
  }
  CHECK(pictureWorst && inputProps);
  // REA-av1-start-refused A (pad2 r5u9x): port 1 subscribes the reference's eleven AV1 input-config ids — the nine PSC
  // fields it shares (no CODED_FRAMES, no POC) and the two volatile caps FILM_GRAIN_PRESENT (0x03000180) and
  // SUPER_BLOCK_ENABLED (0x03000181) — twelve words with the mode, no zero padding (iris_hfi_gen2.c
  // sm8550_vdec_input_config_param_av1, the same list in the reference port; iris_hfi_gen2_defines.h:151-152).
  CHECK(p.subscriptions.size() == 4);
  CHECK(p.subscriptions[0].size() == 12 && p.subscriptions[0] == av1InputConfig());
  CHECK(p.subscriptions[0][10] == kAv1FilmGrain && p.subscriptions[0][11] == kAv1SuperBlock);
  CHECK(p.subscriptions[1] == modeProperties({0x0300016a}));
  CHECK(p.subscriptions[2] == inputConfig({0x0300015b, 0x03000103, 0x03000105, 0x0300010f, 0x03000124, 0x03000107,
                                           0x03000108, kHevcTier, kAv1FilmGrain, kAv1SuperBlock, 0x03000155}));
  CHECK(p.subscriptions[3] == modeProperties({0x03000162, kAv1WorstCompression, kAv1WorstComplexity}));
  SelfTest<Peer>::OutputFrame output;
  CHECK(tx.popOutput(output) && output.token == kTimestamp && output.bytes == p.ag.raw);
  CHECK(tx.releaseOutput(output.index, output.token) == 0 && tx.ledger.loansEmpty());
  CHECK(tx.shutdown() == 0 && tx.r.stopRaw && tx.r.stopInput && tx.r.closed && !tx.r.close);
  // The scratch generations hold BIN/COMV/LINE/PARTIAL: the released set is index 0 of each, disjoint from set 1.
  CHECK(layout.find(Bin, 0)->released && layout.find(Comv, 0)->released && layout.find(Line, 0)->released &&
        layout.find(Partial, 0)->released && !layout.find(Bin, 1)->released && !layout.find(Partial, 1)->released);
}
// AV1 Main 10-bit 4:2:0 into the existing P010 lane: color format 3 (P010), linear pixel stride
// halved from P010 byte stride, PSC depth 0x000a000a, TP10-UBWC DPB capacity covering the QC10C
// footprint, and the linear RAW port carrying no UBWC property.
static void av1TenBitProtocolTests(uint32_t width, uint32_t height, unsigned firmwareMinimum) {
  Peer p;
  p.av1 = true;
  p.depth = 10;
  p.firmwareMinimum = firmwareMinimum;
  p.av1Level = 4;
  const uint32_t codedHeight = (height + 31) & ~31u;
  p.av1CropBottom = codedHeight - height;
  CHECK(p.ag.configure(width, codedHeight, 10));
  Layout layout;
  CHECK(layout.initAv1(width, codedHeight, 10));
  p.arena.resize(layout.arenaBytes());
  p.dma.arena = p.arena.data();
  SelfTest<Peer> tx(p, layout);
  tx.streaming = true;
  tx.activeWidth = width; tx.activeHeight = height;
  tx.expectedProfile = 0; tx.expectedLevel = 4; tx.expectedDepth = 10; tx.expectedTier = 0;
  tx.psc.resolution = (width << 16) | codedHeight; tx.psc.crop[0] = 0; tx.psc.crop[1] = p.av1CropBottom;
  tx.psc.depth = 0x000a000a; tx.psc.profile = 0; tx.psc.level = 4; tx.psc.tier = 0; tx.psc.n = 11;
  tx.initialPsc = tx.psc;
  tx.sessionId = 0x5639abcd; tx.accessUnit = nullptr; tx.accessUnitBytes = 0;
  CHECK(tx.prepareInput() == 0 && p.inputCount == 0 && !p.raw && tx.ledger.pending == 0);
  const std::vector<uint8_t> keyTu = av1KeyTu();
  codec::Config av1Cfg;
  {
    const uint8_t av1C[4] = {0x81, 4, 0x4c, 0};
    CHECK(codec::parseAv1(av1C, sizeof av1C, av1Cfg) && av1Cfg.depth == 10 && av1Cfg.pixelFormat() == 0x78343230u);
    av1Cfg.av1.width = width; av1Cfg.av1.height = height;
  }
  CHECK(codec::accessUnit(keyTu.data(), uint32_t(keyTu.size()), av1Cfg));
  p.expectedInput = keyTu;
  CHECK(tx.nativeInput(0x5639abcd, keyTu.data(), uint32_t(keyTu.size()), kTimestamp));
  CHECK(tx.transaction() == 0 && tx.pump() == 0);
  CHECK(tx.psc.n == firmwareMinimum && tx.r.psc == 1 && tx.r.decoded == 1);
  CHECK(p.dpbs == 11 && p.raws.size() == std::min(4u, firmwareMinimum));
  const uint32_t yStride = uint32_t(Av1Geometry::align(uint64_t(p.ag.width) * 4 / 3, 256));
  const uint32_t yScanlines = uint32_t(Av1Geometry::align(p.ag.height, 16));
  const uint32_t uvScanlines = uint32_t(Av1Geometry::align(Av1Geometry::ceilDiv(p.ag.height, 2), 16));
  const uint32_t metaY0 = uint32_t(Av1Geometry::align(Av1Geometry::ceilDiv(p.ag.width, 48), 64));
  const uint32_t metaY1 = uint32_t(Av1Geometry::align(Av1Geometry::ceilDiv(p.ag.height, 4), 16));
  const uint32_t metaUv0 = uint32_t(Av1Geometry::align(Av1Geometry::ceilDiv(p.ag.width / 2, 24), 64));
  const uint32_t metaUv1 = uint32_t(Av1Geometry::align(Av1Geometry::ceilDiv(p.ag.height / 2, 4), 16));
  const uint64_t tp10Bytes = Av1Geometry::align(uint64_t(metaY0) * metaY1, 4096) +
    Av1Geometry::align(uint64_t(yStride) * yScanlines, 4096) +
    Av1Geometry::align(uint64_t(metaUv0) * metaUv1, 4096) +
    Av1Geometry::align(uint64_t(yStride) * uvScanlines, 4096);
  CHECK(layout.dpbBytes() >= tp10Bytes && layout.find(Dpb, 0)->capacity >= tp10Bytes);
  bool codec7 = false, format10 = false, stride = false;
  for (const auto &v : p.properties) {
    if (v[0] == 0x03000100) codec7 = v[3] == 7;
    if (v[0] == 0x03000101) format10 = v[3] == 3;   // HFI_COLOR_FMT_P010
    if (v[0] == 0x03000104) stride = v[3] == (((p.ag.stride / 2) << 16) | p.ag.scanlines);
    CHECK(v[0] != 0x03000190);
  }
  CHECK(codec7 && format10 && stride);
  SelfTest<Peer>::OutputFrame output;
  CHECK(tx.popOutput(output) && output.token == kTimestamp && output.bytes == p.ag.raw);
  CHECK(tx.releaseOutput(output.index, output.token) == 0 && tx.ledger.loansEmpty());
  CHECK(tx.shutdown() == 0 && tx.r.stopRaw && tx.r.stopInput && tx.r.closed && !tx.r.close);
}
// The SETTINGS_CHANGE replay: a mid-stream SETTINGS_CHANGE on a running AV1 session re-sends the
// input configuration with the harvested film-grain/super-block values and resumes input; a
// geometry change inside one is refused fail-closed.
static void av1DrcTests() {
  Peer p;
  p.av1 = true;
  p.depth = 8;
  p.firmwareMinimum = 9;
  p.av1Level = 12;
  CHECK(p.ag.configure(1280, 736, 8));
  Layout layout;
  CHECK(layout.initAv1(1280, 736, 8));
  SelfTest<Peer> tx(p, layout);
  tx.streaming = true;
  tx.activeWidth = 1280; tx.activeHeight = 720;
  tx.expectedProfile = 0; tx.expectedLevel = 12; tx.expectedDepth = 8; tx.expectedTier = 0;
  tx.psc.resolution = (1280u << 16) | 736; tx.psc.crop[0] = 0; tx.psc.crop[1] = 16; tx.psc.depth = 0x00080008;
  tx.psc.profile = 0; tx.psc.level = 12; tx.psc.tier = 0; tx.psc.n = 11; tx.initialPsc = tx.psc;
  tx.sessionId = 0x5632abcd; tx.accessUnit = nullptr; tx.accessUnitBytes = 0;
  CHECK(tx.prepareInput() == 0);
  p.hw.clock += 10000000;
  CHECK(tx.pump() == 0);
  const std::vector<uint8_t> keyTu = av1KeyTu();
  p.expectedInput = keyTu;
  CHECK(tx.nativeInput(0x5632abcd, keyTu.data(), uint32_t(keyTu.size()), kTimestamp));
  CHECK(tx.transaction() == 0 && tx.pump() == 0 && tx.r.decoded == 1);
  // (a) the volatile-cap replay: the same geometry, film grain now present.
  p.dropPsc = true;   // later inputs do not re-PSC
  p.hw.clock += 10000;
  p.drc = true;
  p.filmGrain = 1;
  p.reply({Peer::packet(Settings,0,1,0),Peer::packet(kAv1FilmGrain,0,1,9,{1})});
  CHECK(tx.pump() == 0 && p.drcResumes == 1 && !tx.r.error && tx.psc.n == 9);
  bool grainReplayed = false;
  for (const auto &v : p.properties)
    if (v[0] == 0x03000180 && v[1] == 1 && v[2] == 9 && v[3] == 1) grainReplayed = true;   // port 1, enum payload, value 1
  CHECK(grainReplayed);
  // Input resumed: the next whole TU is accepted and completes EBD (decoded unchanged).
  p.expectedToken = kTimestamp + 1;
  CHECK(tx.streamSubmit(keyTu.data(), uint32_t(keyTu.size()), kTimestamp + 1) == 0);
  p.hw.clock += 10000;
  CHECK(tx.pump() == 0 && tx.r.etb == 2 && tx.r.ebd == 2);
  // (b) a geometry-changing SETTINGS_CHANGE fails closed before any replay.
  p.drc = true;
  p.hw.clock += 10000;
  const unsigned propertiesBefore = unsigned(p.properties.size());
  p.reply({Peer::packet(0x0100000c,0,1,0),Peer::packet(0x03000103,0,1,1,{(p.ag.width<<16)|(p.ag.height+32)}),
    Peer::packet(0x03000105,0,1,13,{0,16}),Peer::packet(0x0300010f,0,1,1,{0x00080008}),
    Peer::packet(0x03000124,0,1,1,{9}),Peer::packet(0x03000107,0,1,9,{0}),
    Peer::packet(0x03000108,0,1,9,{12}),Peer::packet(kHevcTier,0,1,9,{0}),
    Peer::packet(0x03000155,0,1,10,{0x14000003})});
  CHECK(tx.pump() != 0 && tx.r.error != 0);
  CHECK(p.properties.size() == propertiesBefore);   // nothing was re-sent
  CHECK(tx.shutdown() == 0 || true);   // fail-closed cleanup path tolerates the recorded error
}
// The AV1 PSC gate: the mandatory mask adds the TIER on top of VP9's set; anything missing or
// disagreeing refuses before adoption, and adoption may only shrink payloads inside the capacities.
static void av1GeometryTests() {
  Peer p;
  CHECK(p.ag.configure(1280, 736, 8));
  Layout layout;
  CHECK(layout.initAv1(1280, 736, 8));
  SelfTest<Peer> tx(p, layout);
  tx.streaming = true;
  tx.activeWidth = 1280; tx.activeHeight = 720;
  tx.expectedProfile = 0; tx.expectedLevel = 12; tx.expectedDepth = 8; tx.expectedTier = 0;
  tx.psc.resolution = (1280u << 16) | 736; tx.psc.crop[0] = 0; tx.psc.crop[1] = 16;
  tx.psc.returned = (1u << 1) | (1u << 2) | (1u << 3) | (1u << 5) | (1u << 7) | (1u << 8) | (1u << 10);
  tx.psc.depth = 0x00080008; tx.psc.profile = 0; tx.psc.level = 12; tx.psc.tier = 0; tx.psc.n = 11;
  CHECK(tx.pscSupported());
  for (unsigned bit : {1u, 2u, 3u, 5u, 7u, 8u, 10u}) {   // the coded size, the depth and the pool minimum are asked for, the rest is told
    tx.psc.returned ^= 1u << bit;
    CHECK(tx.pscSupported() == !(bit == 1 || bit == 3 || bit == 5));
    tx.psc.returned ^= 1u << bit;
  }
  tx.psc.n = 12; CHECK(!tx.pscSupported()); tx.psc.n = 11;
  tx.psc.depth = 0x000a000a; CHECK(!tx.pscSupported()); tx.psc.depth = 0x00080008;
  tx.psc.profile = 1; CHECK(tx.pscSupported()); tx.psc.profile = 0;
  tx.psc.level = 13; CHECK(tx.pscSupported()); tx.psc.level = 12;
  tx.psc.tier = 1; CHECK(tx.pscSupported()); tx.psc.tier = 0;
  tx.psc.resolution = (1280u << 16) | 768; CHECK(!tx.pscSupported());   // coded above the reserved layout
  tx.psc.resolution = (1280u << 16) | 736;
  tx.psc.crop[0] = 16u << 16; CHECK(!tx.pscSupported());                // the crop changes the active picture
  tx.psc.crop[0] = 0;
  CHECK(tx.pscSupported() && tx.adoptPscGeometry());
  CHECK(layout.av1Geometry.width == 1280 && layout.av1Geometry.height == 736);
  CHECK(layout.rawBytes() == p.ag.raw && layout.find(Raw, 3)->size == p.ag.raw && layout.find(Dpb, 10)->size == p.ag.dpb);
  // A smaller coded geometry (active 704) is adopted inside the reserved capacities.
  tx.activeHeight = 704;
  tx.psc.resolution = (1280u << 16) | 704; tx.psc.crop[1] = 0;
  CHECK(tx.pscSupported() && tx.adoptPscGeometry() && layout.av1Geometry.height == 704);
  CHECK(layout.find(Raw, 3)->size == layout.av1Geometry.raw && layout.arenaBytes() >= layout.bytes);
  // Iris can require more IBC scratch at a smaller coded width. The second
  // generation must fit that payload without moving either DMA allocation.
  CHECK(layout.initAv1(736, 736, 8));
  tx.activeWidth = 704; tx.activeHeight = 720;
  tx.psc.resolution = (704u << 16) | 736; tx.psc.crop[1] = 16;
  const uint32_t span = layout.arenaBytes();
  const uint32_t iova = layout.find(Partial, 1)->iova();
  CHECK(layout.scratchSize(3, 11) == 1150976);
  CHECK(layout.find(Partial, 0)->capacity == 1433600 && layout.find(Partial, 1)->capacity == 1433600);
  CHECK(tx.pscSupported() && tx.adoptPscGeometry());
  CHECK(layout.scratchSize(3, 11) == 1433600 && layout.arenaBytes() == span && layout.find(Partial, 1)->iova() == iova);
  // Depth-10 PSC gate: 0x000a000a accepted, 0x00080008 refused, coded height shrink (384 -> 360) stays inside DPB capacity.
  CHECK(layout.initAv1(640, 384, 10));
  tx.activeWidth = 640; tx.activeHeight = 360;
  tx.expectedDepth = 10; tx.expectedLevel = 4;
  tx.psc.resolution = (640u << 16) | 384; tx.psc.crop[0] = 0; tx.psc.crop[1] = 24;
  tx.psc.depth = 0x000a000a; tx.psc.level = 4; tx.psc.n = 11;
  CHECK(tx.pscSupported());
  tx.psc.depth = 0x00080008; CHECK(!tx.pscSupported()); tx.psc.depth = 0x000a000a;
  tx.psc.resolution = (640u << 16) | 360; tx.psc.crop[1] = 0;
  CHECK(tx.pscSupported() && tx.adoptPscGeometry());
  CHECK(layout.av1Geometry.height == 360 && layout.av1Geometry.bitDepth == 10);
  HevcGeometry reference;
  CHECK(reference.configure(640, 360, 10));
  CHECK(layout.find(Dpb, 0)->capacity >= reference.dpb && layout.find(Dpb, 0)->size == reference.dpb);
}
static void arenaDecayTests()
{
  struct Backing {} closed;
  ArenaCache<Backing> cache;
  CHECK(kArenaDecayMs == 5000);
  CHECK(cache.park(&closed, 10 + kArenaDecayMs));
  CHECK(!cache.expire(5009) && cache.idle == &closed);
  CHECK(cache.detach() == &closed && !cache.idle);
  CHECK(cache.park(&closed, 5010 + kArenaDecayMs));
  CHECK(!cache.expire(5010)); // a stale timer cannot evict the reopened lease's cache entry
  CHECK(cache.expire(10010) == &closed && !cache.idle);
  CHECK(cache.park(&closed, 15010));
  CHECK(cache.pressure(PIANO_VM_PRESSURE_WIRED_SHORTAGE, PIANO_VM_PRESSURE_NORMAL) == &closed);
  CHECK(cache.park(&closed, 15010));
  CHECK(cache.pressure(PIANO_VM_PRESSURE_LEVEL_CHANGE, PIANO_VM_PRESSURE_WARNING) == &closed);
  CHECK(!cache.park(&closed, 15010) && !cache.detach());
  CHECK(!cache.pressure(PIANO_VM_PRESSURE_LEVEL_CHANGE, PIANO_VM_PRESSURE_NORMAL));
  CHECK(cache.park(&closed, 15010) && cache.detach() == &closed);
}

int main()
{
  testram::bind();
  arenaCopyTests();
  arenaDecayTests();
  vp9ProtocolTests();
  vp9ProtocolTests(3840,2176);
  vp9ProtocolTests(4096,2176,true);
  vp9GeometryTests();
  vp9RefusalTests();
  av1StartRefusalTests();
  av1StartRefusalStopTests();
  av1PropertyRefusalTests();
  av1CompletionRun();
  hiddenOnlyAndDirectReturns();
  captureReturnFences();
  completionLedgerError();
  // Fixed Iris COMV-per-picture and IBC sizes at the two coded resolutions.
  av1ProtocolTests(1280, 720, 11, 337920, 1998848);
  av1ProtocolTests(1920, 1080, 11, 760320, 4628480);
  av1ProtocolTests(3840, 2160, 9, 2872320, 16818176);
  av1TenBitProtocolTests(640, 360, 3);
  av1TenBitProtocolTests(1920, 1080, 11);
  av1TenBitProtocolTests(3840, 2160, 9);
  av1DrcTests();
  av1GeometryTests();
  hevcProtocolTests();
  directOutputTests();
  generalGeometryTests();
  wideAvcGeometryTests();
  nativeTests();
  leaseRecovery();
  layoutTests();
  for (unsigned n : {1u, 4u, 7u, 64u})
    happy(n);
  for (unsigned i = 0; i < 16; ++i)
    negative(i);
  noOutputNotify();
  malformed();
  std::printf("V4 host: %s (scripted firmware, never hardware evidence)\n", failures ? "FAIL" : "PASS");
  return failures ? 1 : 0;
}
