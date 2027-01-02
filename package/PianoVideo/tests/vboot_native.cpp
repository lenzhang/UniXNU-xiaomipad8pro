// SPDX-License-Identifier: BSD-2-Clause-Patent
// Synthetic firmware and model registers only. Exercise both native prepare paths
// through PAS, HFI and the actual close paths. The storage callback runs unlocked.
#include <cerrno>
#include "PianoFirmware.h"
#include "vboot_model.inc"
#include "AvcFixture.h"

namespace {
const PianoFirmwarePin piano_fw_pianovideo_vpu35_4v_pin{};
const uint8_t *piano_fw_pianovideo_vpu35_4v;
constexpr size_t piano_fw_pianovideo_vpu35_4v_size = 0;
unsigned reads, releases, outstanding, cases;
int result;
bool published;
std::function<void()> duringRead;

int native_ufs_part_find(const char *name, uint32_t *, uint64_t *, uint64_t *)
{
  CHECK(!lockDepth && !std::strcmp(name, "esp"));
  return published;
}
}

extern "C" const char *piano_fw_error(int) { return "synthetic error"; }
extern "C" const char *piano_fw_source(int) { return "esp"; }
extern "C" int piano_fw_load(const PianoFirmwarePin *, const uint8_t *, uint64_t, uint32_t wait, PianoFirmware *out)
{
  CHECK(!wait && !lockDepth && !gNativeOpYield && gHw.allOff() && !gBringup.firstHfi && !gHw.fw.authed);
  CHECK(!gBringup.routed.bank && !gBringup.pixelRouted.bank);
  ++reads;
  const int rc = published ? result : PIANO_FW_NO_ESP;
  if (!rc) {
    out->source = PIANO_FW_FROM_ESP;
    out->data = gHw.image.data();
    out->size = gHw.image.size();
    out->owned = 1;
    ++outstanding;
  }
  if (auto next = std::exchange(duringRead, nullptr)) next();
  return rc;
}
extern "C" void piano_fw_release(PianoFirmware *file)
{
  if (file->owned) {
    CHECK(outstanding && file->data == gHw.image.data());
    --outstanding;
    ++releases;
  }
  *file = {};
}

namespace {
struct { uint32_t mmcxFloor = kMmcxDisplayFloor; } gArgs;
struct { bool enabled = true, vt = true, hevc = true, direct = true; } gEnc;
unsigned long long gNativeRefusedLoad, gNativeRefusedIova;
uint32_t piano_video_direct_mode = kDirectAuto, piano_video_avc_wide = 1;
DirectChoice gLastDirectChoice;
void nativeTimeoutSnapshot(void *, const session::SelfTest<Bringup<KernelHw>> &) { ++snapshots; }
void nativeStartTrace(Bringup<KernelHw> &, uint32_t, bool, int) {}
#include "vboot_native.inc"

namespace {
struct Boot : World {
  Boot()
  {
    ++cases;
    fresh(*this);
    CHECK(!outstanding);
    reads = releases = 0;
    published = true;
    result = 0;
  }
  ~Boot()
  {
    allGone(*this);
    CHECK(!outstanding && !core.firmware.prepared && !hw.fwFile.data && !duringRead);
    CHECK(!lockDepth && !gNativeOpYield);
    for (auto id : pendingStart) CHECK(!id);
    quiet(hw, "vboot");
  }
  void untouched()
  {
    CHECK(hw.allOff() && !hw.writes && !hw.reads && !hw.depth && hw.calls.empty());
    CHECK(!core.dmaHeld && !core.pst.railsUp && !core.pst.busOn && !core.pst.on && !core.votes.requests);
    CHECK(!core.quarantineReason && core.life.mayStart() && !core.life.starts && !core.life.failures);
    CHECK(!outstanding && !core.firmware.prepared && !hw.fwFile.data && piano_video_native_ready());
  }
};

struct Request {
  uint32_t sid = 0;
  bool encode, hevc;
  Request(bool encode, bool hevc = false) : encode(encode), hevc(hevc)
  {
    CHECK(!(encode ? piano_video_native_encoder_reserve(hevc ? enc::CodecEncodeHevc : enc::CodecEncodeAvc, &sid)
                   : piano_video_native_open(&sid)));
    CHECK(sid);
  }
  int start()
  {
    if (encode) {
      enc::Settings settings;
      if (hevc) {
        settings.codec = enc::CodecEncodeHevc;
        settings.profile = enc::HevcMain;
        settings.level = enc::LevelHevc50;
      }
      return piano_video_native_encoder_prepare(sid, &settings, 640, 480);
    }
    codec::Config format;
    if (hevc) {
      hevcfixture::Fixture h(8, true, 640, 480);
      CHECK(codec::parseHevc(h.hvcc.data(), h.hvcc.size(), format));
    } else {
      avcfixture::Stream a(320, 240, 31);
      CHECK(codec::parseAvc(a.avcc.data(), a.avcc.size(), format));
    }
    return piano_video_native_prepare(sid, &format);
  }
  void close()
  {
    bool stopped = true;
    CHECK(!(encode ? piano_video_native_encoder_close(sid) : piano_video_native_close(sid, &stopped)) && stopped);
  }
};

void late(bool encode, bool hevc)
{
  Boot w;
  published = false;
  Request early(encode, hevc);
  CHECK(early.start() == -EAGAIN && reads == 1 && w.hw.now == 0);
  early.close();
  w.untouched();
  CHECK(w.hw.stages.back() == kStepFwFile);
  w.hw.now = 61000000;
  published = true;
  Request next(encode, hevc);
  CHECK(next.sid != early.sid && !next.start());
  CHECK(reads == 2 && releases == 1 && w.core.firstHfi && w.core.life.starts == 1);
  Request other(!encode, !hevc);
  CHECK(!other.start() && reads == 2 && w.core.life.starts == 1);
  next.close();
  other.close();
  CHECK(!w.core.life.failures && !w.core.quarantineReason);
}

void invalid(int cause, int expected)
{
  Boot w;
  result = cause;
  if (!cause) {
    w.hw.image[0] ^= 1;
    if (expected == kErrFwImage) w.pin = pinOf(w.hw.image);  // valid synthetic pin, broken ELF
  }
  Request r(false);
  CHECK(r.start() == expected && w.hw.stages.back() < 0);
  r.close();
  w.untouched();
}
void cancelled(bool encode, bool reuse)
{
  Boot w;
  Request r(encode);
  duringRead = [&] {
    if (reuse) {
      r.close();
      Request fresh(!encode);
      piano_video_native_cancel(r.sid);
      CHECK(!fresh.start());
      fresh.close();
    } else piano_video_native_cancel(r.sid);
  };
  CHECK(r.start() == -ECANCELED && !outstanding);
  if (!reuse) {
    r.close();
    w.untouched();
  } else CHECK(w.core.life.starts == 1 && !w.core.life.failures);
}

void cancelledBeforeRead()
{
  Boot w;
  Request r(false);
  piano_video_native_cancel(r.sid);
  CHECK(r.start() == -ECANCELED && !reads);
  r.close();
  w.untouched();
}

void competingStart()
{
  Boot w;
  Request first(false), second(true);
  duringRead = [&] { CHECK(!second.start()); };
  CHECK(!first.start() && reads == 2 && releases == 2 && w.core.life.starts == 1);
  first.close();
  second.close();
}

void publicationRace()
{
  Boot w;
  Request r(false);
  published = false;
  duringRead = [] { published = true; };
  CHECK(!r.start() && reads == 2 && releases == 1 && w.core.life.starts == 1);
  r.close();
}

void refusedArena()
{
  Boot w;
  w.hw.f.dmaFail = true;
  Request r(true);
  CHECK(r.start() == kErrNoMemory && releases == 1 && !outstanding && w.hw.allOff());
  r.close();
  w.hw.f.dmaFail = false;
  Request next(false);
  CHECK(!next.start() && reads == 2 && releases == 2);
  next.close();
}

// Model a suspended remote with a direct RAW still outstanding. On wake the
// firmware misses CLOSE. Only the normal, proven stop may unmap either route.
void suspendEncode()
{
  Boot w;
  Request old(true), sibling(false);
  CHECK(!old.start() && !sibling.start());
  auto *tx = nativeEncoder(old.sid);
  CHECK(tx && w.core.routed.bank && w.core.pixelRouted.bank);
  Source source(tx->g.rawBytes);
  enc::DirectInput *input = &source;
  const enc::FrameControl plainFrame;
  CHECK(!piano_video_native_encoder_submit_direct(old.sid, &input, tx->g.rawBytes, 7, &plainFrame) && !input);
  {
    NativeOp op;
    w.hw.fw.pcReady = true;
    CHECK(!w.hw.scmRemoteState(0) && !w.core.off() && w.core.pst.offVerified && !source.released);
    CHECK(!w.core.on() && !w.hw.scmRemoteState(kRemoteStateResume));
  }
  w.hw.f.fwNoReply = true;
  sibling.close();
  const auto &life = w.core.life;
  CHECK(life.mayStart() && life.generation == 2 && life.firstCause == kErrHfiTimeout);
  CHECK(!life.pasRc && !life.pixelRc && !life.primaryRc && !life.offRc && w.hw.allOff());
  CHECK(!source.released && !nativeEncoder(old.sid) && !w.core.routed.bank && !w.core.pixelRouted.bank);
  const auto *uc = w.core.dma.uc;
  const auto *tables = w.core.dma.tables;
  w.hw.f.fwNoReply = false;
  published = false;
  Request wait(true);
  CHECK(wait.start() == -EAGAIN && w.hw.allOff() && !source.released && life.restarts == 0);
  wait.close();
  published = true;
  Request next(true, true);
  CHECK(!next.start() && next.sid != old.sid && life.restarts == 1 && !source.released);
  CHECK(w.core.dma.uc == uc && w.core.dma.tables == tables && !w.hw.dmaFrees);
  const auto before = w.hw.writes;
  old.close();
  CHECK(source.released == 1 && w.hw.writes == before && nativeEncoder(next.sid));
  CHECK(piano_video_native_encoder_close(old.sid) == kErrArgument && source.released == 1);
  next.close();
}

// During display-sleep / power-idle transitions (both cold start and resident-collapsed after system sleep),
// a failed power-on / readability check must cleanly unwind slot 0 to Owner::Idle (never wedge in phase 4 / -45)
// and allow subsequent sessions to start in hardware as soon as power returns.
void unpoweredPrepareUnwindsSlot()
{
  void (*faults[])(Faults &) = {
    [](Faults &f) { f.noCmdDb = true; },
    [](Faults &f) { f.rpmhNoComplete = true; },
    [](Faults &f) { f.rpmhLockBusy = true; },
    [](Faults &f) { f.gdscStuck = true; },
    [](Faults &f) { f.codecGdscStuck = true; },
    [](Faults &f) { f.pllNoLock = true; },
    [](Faults &f) { f.rcgStuck = true; },
    [](Faults &f) { f.wrongDivider = true; },
    [](Faults &f) { f.branchStuck = true; },
  };
  const auto activePhase = [](bool encode) {
    return encode ? stream::Owner::Running : stream::Owner::Reserved;
  };
  for (bool encode : {false, true}) {
    for (auto inject : faults) {
      Boot w;
      inject(w.hw.f);
      for (unsigned attempt = 0; attempt < 3; ++attempt) {
        Request r(encode);
        CHECK(r.start() != 0);
        r.close();
        CHECK(gNative.lease[0].phase == stream::Owner::Idle && !w.core.quarantineReason && piano_video_native_ready());
        CHECK(w.hw.arenas.empty() && !w.core.arenasLive() && w.hw.allOff());
      }
      w.hw.f = Faults{};
      w.hw.f.sessionAnswers = true;
      Request ok(encode);
      CHECK(!ok.start() && gNative.lease[0].phase == activePhase(encode) && w.core.firstHfi && w.core.pst.on && piano_video_native_ready());
      ok.close();
      CHECK(gNative.lease[0].phase == stream::Owner::Idle);
    }
  }
  // Resident-collapsed core after sleep/wake with 0 live sessions: repeated failed power-on during wake/lock
  // leaves residentCollapsed intact and slot 0 Idle (never phase 4), then resumes cleanly without re-auth.
  for (bool encode : {false, true}) {
    for (unsigned kind = 0; kind < 6; ++kind) {
      Boot w;
      {
        Request warm(false);
        CHECK(!warm.start());
        warm.close();
      }
      {
        NativeOp op;
        CHECK(!w.core.suspendResident() && w.core.residentCollapsed && !w.core.pst.on && w.core.pst.offVerified);
      }
      const unsigned auths = w.hw.count("scm auth");
      if (kind == 0) w.hw.f.rpmhNoComplete = true;
      if (kind == 1) w.hw.f.rpmhLockBusy = true;
      if (kind == 2) w.hw.f.gdscStuck = true;
      if (kind == 3) w.hw.f.codecGdscStuck = true;
      if (kind == 4) w.hw.f.pllNoLock = true;
      if (kind == 5) w.hw.f.branchStuck = true;
      for (unsigned attempt = 0; attempt < 3; ++attempt) {
        Request r(encode);
        CHECK(r.start() != 0);
        r.close();
        CHECK(gNative.lease[0].phase == stream::Owner::Idle && w.core.residentCollapsed);
        CHECK(!w.core.quarantineReason && !w.core.coreFault && piano_video_native_ready());
        CHECK(w.hw.arenas.empty() && !w.core.arenasLive() && w.hw.allOff());
      }
      w.hw.f = Faults{};
      w.hw.f.sessionAnswers = true;
      Request resumed(encode);
      CHECK(!resumed.start() && gNative.lease[0].phase == activePhase(encode) && !w.core.residentCollapsed && w.core.pst.on && w.hw.count("scm auth") == auths);
      resumed.close();
      CHECK(gNative.lease[0].phase == stream::Owner::Idle && piano_video_native_ready());
    }
  }
}
}

int main()
{
  std::setbuf(stdout, nullptr);
  testram::bind();
  for (bool encode : {false, true})
    for (bool hevc : {false, true}) late(encode, hevc);
  invalid(PIANO_FW_NO_ESP, kErrFwFile);
  invalid(PIANO_FW_HASH, kErrFwPin);
  invalid(PIANO_FW_NOT_FOUND, kErrFwFile);
  invalid(0, kErrFwPin);
  invalid(0, kErrFwImage);
  for (bool encode : {false, true})
    for (bool reuse : {false, true}) cancelled(encode, reuse);
  cancelledBeforeRead();
  competingStart();
  publicationRace();
  refusedArena();
  suspendEncode();
  unpoweredPrepareUnwindsSlot();
  if (failures) return 1;
  std::printf("vboot native PASS (%u cases)\n", cases);
  return 0;
}
