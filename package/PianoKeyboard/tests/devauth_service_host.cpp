// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of the token service (../PianoDevauth.cpp): the real file, with the real secure-call layer, lock, SHM bridge calls, codec,
// session and image reader, over DevauthKernel.h. The secure world below checks what reaches it: the registers, that each buffer is
// bridged and its cache lines were cleaned, and that the kernel-wide lock is held. Each case is a process of its own, because the
// service's state is that of one start of the tablet. Run by run-devauth-host.py.
#include "DevauthKernel.h"
#define PIANO_DEVAUTH_HOST 1
extern "C" int hostSmc(void *cookie, uint64_t regs[8]);
#define Sm8750ScmSmcInstruction hostSmc   // the secure world below, in place of the SMC instruction
#include "../PianoDevauth.cpp"
#include "DevauthVolume.h"
#include <sys/wait.h>
#define EVENTUALLY(x) do { for (unsigned i_ = 0; i_ < 10000 && !(x); ++i_) usleep(500); CHECK(x); } while (0)   // the thread goes on after its answer

using namespace pianodevauth;
#define CHECK(x) do { if (!(x)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); fflush(stdout); _exit(1); } } while (0)

std::atomic<unsigned> hostSleptMs, hostAllocations, hostFailAllocation, hostFailData;
std::atomic<long> hostHeap;
std::atomic<size_t> hostFailSize;
static constexpr long kIdle = sizeof(Work), kServing = kIdle + long(PIANO_RPMB_REQUESTS);   // what the service keeps
volatile uint32_t sm8750_scm_owner, sm8750_scm_beat, sm8750_scm_bridged;
Sm8750ScmWaitq sm8750_scm_waitq;   // PianoA830's, one for all kexts
static std::atomic<int> latencyHolds;
int piano_cpuidle_latency_hold(uint32_t) { return ++latencyHolds; }
void piano_cpuidle_latency_release(int) { --latencyHolds; }

static std::string gLog;
static pthread_mutex_t gLogLock = PTHREAD_MUTEX_INITIALIZER;
void hostLog(const char *line) { pthread_mutex_lock(&gLogLock); gLog += line; pthread_mutex_unlock(&gLogLock); }
static bool logged(const char *what)
{
  pthread_mutex_lock(&gLogLock);
  const bool found = gLog.find(what) != std::string::npos;
  pthread_mutex_unlock(&gLogLock);
  return found;
}

// ---- the disk: modem_a and modem_b, and the RPMB unit ----
static Volume *gModem[2];
static std::atomic<int> gUnreadable = -1;   // this partition cannot be read
static unsigned gReadErrors, gFinds, gPartReads, gRpmbInfos, gRpmbReads;
static const char *const kModem[] = {"modem_a", "modem_b"};
extern "C" int native_ufs_part_find(const char *name, uint32_t *lun, uint64_t *first, uint64_t *blocks)
{
  CHECK(!sm8750_scm_owner);   // the disk is never asked with the secure-call lock held
  ++gFinds;
  for (unsigned i = 0; i < 2; ++i) {
    if (strcmp(name, kModem[i]) || !gModem[i]) continue;
    *lun = 4;
    *first = 1000 + i * 100000;
    *blocks = (gModem[i]->disk.size() + 4095) / 4096;
    return 1;
  }
  return 0;
}
extern "C" int native_ufs_part_read(uint32_t lun, uint64_t lba, uint32_t blocks, void *dst)
{
  CHECK(lun == 4 && blocks == 1 && lba >= 1000 && !sm8750_scm_owner);
  ++gPartReads;
  if (gReadErrors) { --gReadErrors; return 0; }
  if (int((lba - 1000) / 100000) == gUnreadable) return 0;
  const Volume &v = *gModem[(lba - 1000) / 100000];
  const size_t at = (lba - 1000) % 100000 * 4096;
  CHECK(at < v.disk.size());
  memset(dst, 0, 4096);
  memcpy(dst, &v.disk[at], v.disk.size() - at < 4096 ? v.disk.size() - at : 4096);
  return 1;
}
extern "C" int native_ufs_rpmb_info(uint32_t *sectors, uint32_t *frames) { ++gRpmbInfos; *sectors = 32768; *frames = 32; return 0; }
extern "C" int native_ufs_rpmb_read(const uint8_t *request, void *answer, uint32_t frames)
{
  CHECK(!sm8750_scm_owner && request[0] == 0x5a && frames == 1);
  ++gRpmbReads;
  memset(answer, 0x3c, 512);
  return 0;
}

// ---- the secure world ----
enum : uint32_t { ClientEnv = 0x11, Register = 0x22, Loader = 0x33, App = 0x44 };
static struct {
  int64_t probe = -2;             // x0 of the call without buffers
  uint64_t available = 1, enable = 0;
  int64_t enableX0 = 0;           // 1: the enable call is INTERRUPTED for ever
  uint32_t queues = 2;
  unsigned sleepInvoke = 0;       // the 1-based invocation that sleeps in a wait queue
  unsigned stuckInvoke = 0;       // the one that is INTERRUPTED for ever
  std::atomic<unsigned> asleep{0}, wake{0};   // a call is parked; its wake waits to be fetched by GET_WQ_CTX
  std::atomic<unsigned> gpuAsleep{0};         // PianoA830's call: 1 asleep, 2 resumed
  std::atomic<bool> handlerFirst{false};      // only a caller with a cookie, PianoA830's, is told
  unsigned resumed = 0;
  uint64_t after = 0;             // x1 of the parked call's answer
  unsigned refuseBridge = 0;      // the 1-based create that is refused
  unsigned failInvoke = 0;        // the 1-based invocation whose SMC fails
  uint32_t taStatus = 0xaa00000d;
  unsigned probes = 0, enables = 0, creates = 0, invokes = 0, phase = 0, reads = 0;
  uint64_t in = 0, out = 0, rpmb = 0;
  Bytes loaded;                   // the application QTEE was given
  uint8_t uid[32] = {}, challenge[16] = {};
} world;
static struct { uint64_t pa, bytes; } bridge[8];
static unsigned cleaned;          // bits: kIn, kOut, kRpmb since the last secure call
void hostToPoc(const void *start, size_t length)
{
  for (unsigned i = 0; i < 3; ++i) if (start == gWork->shared[i].va && length >= gWork->shared[i].bytes) cleaned |= 1u << i;
}
static uint32_t get(const uint8_t *p, unsigned at) { uint32_t v; memcpy(&v, p + at, 4); return v; }
static void set(uint8_t *p, unsigned at, uint32_t v) { memcpy(p + at, &v, 4); }
static uint8_t *shared(uint64_t pa, uint64_t bytes)
{
  bool covered = !sm8750_scm_bridged;
  for (const auto &b : bridge) covered |= pa >= b.pa && b.bytes && pa + bytes <= b.pa + b.bytes;
  CHECK(covered);
  uint8_t *p = IOBufferMemoryDescriptor::at(pa, bytes);
  CHECK(p);
  return p;
}
static void token(uint8_t out[16], const uint8_t challenge[16]) { for (unsigned i = 0; i < 16; ++i) out[i] = uint8_t(challenge[i] ^ 0xa5); }

static void callback(uint8_t *o, uint32_t object, uint32_t op, uint32_t counts)
{
  memset(o, 0, kOutBytes);
  set(o, 0, 0x55555555), set(o, 4, object), set(o, 8, op), set(o, 12, counts);
}
// One invocation; true: QTEE wants a callback answered first.
static bool invoke(uint8_t *in, uint8_t *o)
{
  const uint32_t object = get(in, 0), op = get(in, 4), counts = get(in, 8);
  auto at = [&](unsigned arg) { return get(in, 12 + 8 * arg); };
  auto size = [&](unsigned arg) { return get(in, 16 + 8 * arg); };
  auto give = [&](unsigned arg, uint32_t id) { set(in, 12 + 8 * arg, id); };
  switch (world.invokes) {
  case 1: CHECK(object == QTEE_OBJ_ROOT && op == 5 && counts == 0x1100); give(1, ClientEnv); return false;
  case 2: CHECK(object == ClientEnv && counts == 0x1001 && get(in, at(0)) == 87); give(1, Register); return false;
  case 3:   // the listener: QTEE asks for its memory while it registers it
    CHECK(object == Register && counts == 0x0201 && get(in, at(0)) == 0x2000);
    callback(o, PIANO_DEVAUTH_PRIMORDIAL, 0, 0x1110);
    set(o, 16, 40), set(o, 20, 20), set(o, 24, PIANO_DEVAUTH_RPMB_MEM);
    world.phase = 1;
    return true;
  case 4: CHECK(object == ClientEnv && counts == 0x1001 && get(in, at(0)) == 122); give(1, Loader); return false;
  case 5:
    CHECK(object == Loader && op == 1 && counts == 0x1012);
    world.loaded.assign(in + at(0), in + at(0) + size(0));
    set(in, 16 + 8 * 2, 8);
    give(3, App);
    return false;
  default:   // a token; the application reads the RPMB first
    CHECK(object == App && counts == 0x0424 && size(0) == 128);
    memcpy(world.uid, in + at(0) + 12, 32);
    memcpy(world.challenge, in + at(0) + 52, 16);
    set(in, at(5), world.taStatus), set(in, at(5) + 4, 0x2020);
    token(in + at(5) + 8, world.challenge);
    callback(o, PIANO_DEVAUTH_RPMB_CBO, 0, 0x4020);
    set(o, 16, 64), set(o, 20, 16), set(o, 24, 80), set(o, 28, 4);
    uint8_t *r = shared(world.rpmb, kRpmbBytes);
    memset(r, 0, 2048);
    set(r, 0, 0x102), set(r, 4, 1), set(r, 8, 512), set(r, 12, 1024), set(r, 16, 512), set(r, 20, 2);
    r[1024] = 0x5a;
    world.phase = 2;
    return true;
  }
}
static void answer(const uint8_t *o)
{
  CHECK(get(o, 0) == 0);
  if (world.phase == 1) {
    uint64_t bytes;
    memcpy(&world.rpmb, o + 40, 8);
    memcpy(&bytes, o + 48, 8);
    CHECK(bytes == kRpmbBytes);
    shared(world.rpmb, bytes);
  } else {
    const uint8_t *r = shared(world.rpmb, kRpmbBytes);
    CHECK(get(r, 0) == 0x102 && get(r, 4) == 0 && r[get(r, 12)] == 0x3c);
    ++world.reads;
  }
  world.phase = 0;
}

constexpr uint32_t kSleepingCall = 0x55, kGpuCall = 0x66, kSleepQueue = 1;
extern "C" int hostSmc(void *cookie, uint64_t x[8])
{
  if (uint32_t(x[0]) == 0xc2002404) { x[0] = 0; x[1] = world.queues; x[2] = 994; x[3] = 0; return 0; }
  if (uint32_t(x[0]) == 0xc2002403) {   // GET_WQ_CTX, from any kext and without the lock: a wake is told once
    const unsigned wake = cookie || !world.handlerFirst ? world.wake.exchange(0) : 0;
    x[0] = 0; x[1] = kSleepQueue; x[2] = wake; x[3] = 0;
    return 0;
  }
  if (cookie) {   // PianoA830's own call: it sleeps once in the same queue
    CHECK(sm8750_scm_owner == PianoScmTagA830 && latencyHolds == 1);
    if (uint32_t(x[0]) == 0x42002402) { CHECK(x[2] == kGpuCall && world.gpuAsleep == 1); world.gpuAsleep = 2; x[0] = x[1] = 0; return 0; }
    x[0] = 2; x[1] = kSleepQueue; x[2] = kGpuCall;
    world.gpuAsleep = 1;
    return 0;
  }
  CHECK((sm8750_scm_owner == PianoScmTagKeyboard || (sm8750_scm_owner == PianoScmTagA830 && world.gpuAsleep == 1)) && latencyHolds == 1);
  const uint32_t fid = uint32_t(x[0]);
  const uint64_t info = x[1], a = x[2], b = x[3], c = x[4], d = x[5];
  x[0] = x[1] = x[2] = x[3] = 0;
  switch (fid) {
  case 0x42000601: CHECK((a & 0xffff) == 0x0c1c); x[1] = world.available; return 0;
  case 0x42000c1c: ++world.enables; x[0] = uint64_t(world.enableX0); x[1] = world.enable; return 0;
  case 1: x[0] = 1; return 0;   // the resume of an INTERRUPTED call
  case 0x42002402:
    CHECK(info == 1 && a == kSleepingCall && world.asleep.exchange(0));
    ++world.resumed;
    x[1] = world.after;
    return 0;
  case 0x42000c1e: {
    CHECK(info == 4 && a == b && (a & 0xfff) == 6 && (c & 0xfff) == 0x200 && d == 3 && world.creates < 8);
    if (++world.creates == world.refuseBridge) { x[1] = 2; return 0; }
    bridge[world.creates - 1] = {a & ~0xfffull, c & ~0xfffull};
    x[2] = world.creates;
    return 0;
  }
  case 0x72000602:
    CHECK(info == 0x224);   // Linux QCOM_SCM_ARGS(4, RW, VAL, RW, VAL): 4, then 2 << 4 and 2 << 8
    if (!a) { ++world.probes; x[0] = uint64_t(world.probe); return 0; }
    CHECK(!world.phase && cleaned == 7);
    world.in = a, world.out = c;
    CHECK(b > world.loaded.size() && d == kOutBytes);
    cleaned = 0;
    if (++world.invokes == world.failInvoke) { x[0] = uint64_t(int64_t(-2)); return 0; }
    if (world.invokes == world.stuckInvoke) { x[0] = 1; return 0; }
    x[1] = invoke(shared(a, b), shared(c, d)) ? QTEE_RESULT_CALLBACK : 0;
    if (world.invokes == world.sleepInvoke) {
      world.after = x[1];
      x[0] = 2; x[1] = kSleepQueue; x[2] = kSleepingCall;
      world.asleep = 1;
    }
    return 0;
  case 0x72000601:
    CHECK(info == 0x22 && a == world.out && b == kOutBytes && world.phase && cleaned == 7);
    cleaned = 0;
    answer(shared(a, b));
    return 0;
  }
  CHECK(!"a secure call nobody asked for");
}

// ---- the driver's side ----
static std::atomic<unsigned> gWakes;
static void woke(void *context)
{
  CHECK(context == &gWakes);
  IOLockLock(gLock);   // it is called without the service's lock
  IOLockUnlock(gLock);
  ++gWakes;
}
static AuthService settle()
{
  for (unsigned i = 0; i < 20000; ++i, usleep(500)) if (state() != AuthService::starting) return state();
  CHECK(!"the service hangs");
}
static bool answered(uint32_t *round, bool *ok, uint8_t token[16])
{
  for (unsigned i = 0; i < 10000; ++i, usleep(500)) if (take(round, ok, token)) return true;
  return false;
}
static bool zero(const void *p, size_t n) { for (size_t i = 0; i < n; ++i) if (static_cast<const uint8_t *>(p)[i]) return false; return true; }

static Bytes application()   // a joined image: one ELF with one loadable segment (nothing of the vendor's)
{
  Bytes e(0x1000 + 5000);
  for (size_t i = 0x1000; i < e.size(); ++i) e[i] = uint8_t(i * 7 + 1);
  memcpy(e.data(), "\177ELF\1\1\1", 7);
  put(e, 16, 2, 2); put(e, 18, 40, 2); put(e, 20, 1, 4); put(e, 28, 52, 4); put(e, 40, 52, 2); put(e, 42, 32, 2); put(e, 44, 1, 2);
  put(e, 52, 1, 4); put(e, 56, 0x1000, 4); put(e, 68, 5000, 4); put(e, 72, 5000, 4);
  return e;
}
static const uint8_t kUid[16] = {0xde, 0xad, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14};
static void ask(uint32_t round, bool good)
{
  uint8_t challenge[16], want[16], got[16];
  for (unsigned i = 0; i < 16; ++i) challenge[i] = uint8_t(round * 16 + i);
  token(want, challenge);
  CHECK(submit(round, kUid, challenge));
  uint32_t r = 0;
  bool ok = !good;
  CHECK(answered(&r, &ok, got) && r == round && ok == good);
  CHECK(!memcmp(world.uid, "DEAD0102030405060708090A0B0C0D0E", 32) && !memcmp(world.challenge, challenge, 16));
  CHECK(good ? !memcmp(got, want, 16) : zero(got, 16));
  CHECK(!take(&r, &ok, got));                                     // once
  CHECK(zero(&gAnswer.token, 16) && zero(gRequest.uid, 16) && zero(gRequest.challenge, 16));
}
static void nothingSecret()
{
  for (const char *s : {"DEAD0102", "dead0102", "de ad 01", "10111213", "10 11 12"}) CHECK(!logged(s));
}

static void tokens()
{
  uint8_t none[16] = {};
  uint32_t round;
  bool ok;
  CHECK(!submit(1, none, none) && !take(&round, &ok, none) && state() == AuthService::off);
  CHECK(start(woke, &gWakes) && start(woke, &gWakes));            // the second one changes nothing
  CHECK(settle() == AuthService::ready && world.probes == 1 && world.loaded == application());
  const Status s = status();
  CHECK(s.step == Step::serving && s.bridges == 1 && s.imageBytes == application().size() && world.creates == 3 && sm8750_scm_bridged == PianoScmBridgeOn);
  CHECK(!sm8750_scm_owner && !latencyHolds);
  ask(1, true);
  ask(2, true);
  world.taStatus = 0x12345678;                                    // refused: the service goes on
  ask(3, false);
  CHECK(state() == AuthService::ready);
  world.taStatus = 0;
  ask(4, true);
  EVENTUALLY(status().tokens == 3 && gWakes == 5);                // one for ready, one for each answer
  const Status t = status();
  CHECK(t.tokens == 3 && t.failures == 1 && t.rpmbReads == 4 && gRpmbReads == 4 && world.reads == 4 && t.rpmbWrites == 0);
  CHECK(gRpmbInfos == 1 && world.enables == 1 && hostHeap == kServing);
  nothingSecret();
}
static void secondPartition()   // modem_a has no devauth
{
  delete gModem[0];
  gModem[0] = new Volume({{"KEYMINT MBN", application()}});
  CHECK(start(woke, &gWakes) && settle() == AuthService::ready && logged("application read from modem_b"));
}
static void noBridges()
{
  world.available = 0;
  CHECK(start(woke, &gWakes) && settle() == AuthService::ready && status().bridges == 0 && !world.creates && !world.enables);
  ask(1, true);
}
static void readErrors()   // a disk that answers late, then one that does not answer in time: off, and the next request starts again
{
  gReadErrors = 7;
  CHECK(start(woke, &gWakes) && settle() == AuthService::ready && hostSleptMs >= kImagePauseMs && hostHeap == kServing);
}
static void readErrorsForLong()
{
  gReadErrors = ~0u;
  CHECK(start(woke, &gWakes) && settle() == AuthService::off && status().rc == DevauthImageRead && status().step == Step::image);
  CHECK(!world.creates && !world.enables && !hostAllocations && hostHeap == kIdle);
  EVENTUALLY(gWakes == 1);
  gReadErrors = 0;
  CHECK(start(woke, &gWakes) && settle() == AuthService::ready);
  ask(1, true);
}
static void noApplication()
{
  for (Volume *&v : gModem) { delete v; v = new Volume({{"KEYMINT MBN", application()}}); }
  CHECK(start(woke, &gWakes) && settle() == AuthService::failed && status().rc == DevauthImageMissing && !hostSleptMs);
  uint8_t none[16] = {};
  CHECK(!submit(1, none, none) && !world.enables && hostHeap == kIdle);
  CHECK(start(woke, &gWakes) && state() == AuthService::failed && world.probes == 1);   // not tried again
}
static void noObjectCalls()
{
  world.probe = -1;
  CHECK(start(woke, &gWakes) && settle() == AuthService::failed && status().step == Step::probe && !gFinds && !world.enables);
}
static void noMemory()   // the third buffer: the first two are given back and the next request tries again
{
  hostFailAllocation = 3;
  CHECK(start(woke, &gWakes) && settle() == AuthService::off && !world.enables && !gWork->shared[kIn].memory && !gWork->shared[kOut].memory);
  for (auto *m : IOBufferMemoryDescriptor::all) CHECK(!m);
  EVENTUALLY(hostHeap == kIdle);
  hostFailAllocation = 0;
  CHECK(start(woke, &gWakes) && settle() == AuthService::ready);
}
static void noRequestRoom()   // the listener's own buffer: the same, and the next thread's is not the one the last thread gives back
{
  for (unsigned i = 0; i < 20; ++i) {
    hostFailSize = PIANO_RPMB_REQUESTS;
    CHECK(start(woke, &gWakes) && settle() == AuthService::off && status().rc == -ENOMEM && !hostFailSize && !world.enables && !hostAllocations);
  }
  CHECK(logged("no memory for the messages"));
  hostFailAllocation = 1;
  CHECK(start(woke, &gWakes) && settle() == AuthService::off && !gWork->requests);
  hostFailAllocation = 0;
  CHECK(start(woke, &gWakes) && settle() == AuthService::ready && gWork->requests);
  EVENTUALLY(hostHeap == kServing);
  ask(1, true);
  CHECK(world.reads == 1 && gWork->requests);
}
// One slot has no application, the other has it but cannot be read (or memory is short): never "missing", the next request tries again.
static void oneSlotUnreadable()
{
  for (int bad : {0, 1}) {
    const int other = 1 - bad;
    delete gModem[other];
    gModem[other] = new Volume({{"KEYMINT MBN", application()}});
    gUnreadable = bad;
    CHECK(start(woke, &gWakes) && settle() == AuthService::off && status().rc == DevauthImageRead && hostHeap == kIdle);
    EVENTUALLY(gWakes == unsigned(bad + 1));
    delete gModem[other];
    gModem[other] = new Volume({{"DEVAUTH MBN", application()}});
  }
  delete gModem[1];
  gModem[1] = new Volume({{"KEYMINT MBN", application()}});
  gUnreadable = -1;
  hostFailData = 3;
  CHECK(start(woke, &gWakes) && settle() == AuthService::ready && !hostFailData && logged("application read from modem_a"));
}
static void emptySlot()   // zeroes in modem_a, nothing in modem_b: both were read, so it is missing for good
{
  std::fill(gModem[0]->disk.begin(), gModem[0]->disk.end(), 0);
  delete gModem[1];
  gModem[1] = new Volume({{"KEYMINT MBN", application()}});
  CHECK(start(woke, &gWakes) && settle() == AuthService::failed && status().rc == DevauthImageMissing && !hostSleptMs);
}
static void bridgesRefused()   // an answer: the old mode still holds for the others, and nothing of ours is named to the secure world
{
  world.enable = 1;
  CHECK(start(woke, &gWakes) && settle() == AuthService::failed && status().bridges == -1 && status().step == Step::bridge);
  CHECK(world.enables == 1 && !world.creates && !world.invokes && sm8750_scm_bridged == PianoScmBridgeOff && !gWork->shared[kIn].memory && !gWork->shared[kRpmb].memory);
  EVENTUALLY(hostHeap == kIdle);
  CHECK(start(woke, &gWakes) && state() == AuthService::failed && world.probes == 1);
}
static void bridgesUnanswered()   // no answer: the others are told that the mode is not known
{
  world.enableX0 = 1;
  CHECK(start(woke, &gWakes) && settle() == AuthService::failed && status().bridges == -1 && status().abandoned == 1);
  CHECK(!world.creates && !world.invokes && sm8750_scm_bridged == PianoScmBridgeUnknown && !sm8750_scm_owner && !latencyHolds);
}

// ---- a secure call that sleeps or never ends, and PianoA830 beside it ----
extern "C" void gpu_Sm8750ScmInit(Sm8750Scm *, const Sm8750ScmOps *);
extern "C" void gpu_Sm8750ScmWaitqIrq(void *);
extern "C" Sm8750ScmStatus gpu_Sm8750ScmGpuInitRegs(Sm8750Scm *, uint32_t, Sm8750SmcResult *);
static Sm8750Scm gGpu;
static PIANO_SCM_KERNEL_LOCK(gGpuLock, PianoScmTagA830, "PianoA830");
static const Sm8750ScmOps kGpuOps = {&gGpu, hostSmc, nowUs, sleepUs, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};
// The GPU's secure call at a wake: how long it waits for the lock, in ms.
static uint32_t gpuCall()
{
  gGpuLock.lock.max_wait_ms = 0;
  CHECK(piano_scm_kernel_take(&gGpuLock) == PianoScmLockOk);
  CHECK(sm8750_scm_owner == PianoScmTagA830);
  usleep(2000);   // no call of ours may run meanwhile: hostSmc checks the owner
  piano_scm_kernel_give(&gGpuLock);
  return gGpuLock.lock.max_wait_ms;
}
static void sleepingCall()   // a load that sleeps: the lock is free, and the wake that PianoA830's handler fetches ends the sleep
{
  gpu_Sm8750ScmInit(&gGpu, &kGpuOps);
  world.sleepInvoke = 5;
  CHECK(start(woke, &gWakes));
  EVENTUALLY(world.asleep == 1 && !sm8750_scm_owner);
  CHECK(gpuCall() == 0 && world.asleep == 1 && state() == AuthService::starting);
  world.handlerFirst = true;   // the interrupt: the handler gets the wake, not a poll of the keyboard's
  world.wake = Sm8750ScmWakeOne;
  gpu_Sm8750ScmWaitqIrq(&gGpu);
  CHECK(gGpu.wakes[kSleepQueue] == 1);
  CHECK(settle() == AuthService::ready && world.resumed == 1 && status().queues == 2 && !status().abandoned);
  ask(1, true);
  EVENTUALLY(status().parked == 1);
}
static void gpuTake(void *) { CHECK(piano_scm_kernel_take(&gGpuLock) == PianoScmLockOk); }
static void gpuGive(void *) { piano_scm_kernel_give(&gGpuLock); }
static void *gpuSleeper(void *answer)
{
  *static_cast<Sm8750ScmStatus *>(answer) = gpu_Sm8750ScmGpuInitRegs(&gGpu, 9, nullptr);
  return nullptr;
}
static void sleepingBesideTheGpu()   // both asleep in one queue, the GPU's with the lock held: the first wake is the keyboard's, and its load
{                                    // goes on to the end under the GPU's hold; the second is the GPU's
  static Sm8750ScmOps ops = kGpuOps;
  ops.lock = gpuTake, ops.unlock = gpuGive;
  gpu_Sm8750ScmInit(&gGpu, &ops);
  world.sleepInvoke = 5;
  CHECK(start(woke, &gWakes));
  EVENTUALLY(world.asleep == 1 && !sm8750_scm_owner);
  pthread_t gpu;
  Sm8750ScmStatus done = Sm8750ScmError;
  CHECK(!pthread_create(&gpu, nullptr, gpuSleeper, &done));
  EVENTUALLY(world.gpuAsleep == 1);
  usleep(20000);
  world.wake = Sm8750ScmWakeOne;
  gpu_Sm8750ScmWaitqIrq(&gGpu);
  CHECK(settle() == AuthService::ready && world.resumed == 1 && !status().abandoned);
  CHECK(world.gpuAsleep == 1 && sm8750_scm_owner == PianoScmTagA830);
  world.wake = Sm8750ScmWakeOne;
  gpu_Sm8750ScmWaitqIrq(&gGpu);
  CHECK(!pthread_join(gpu, nullptr) && done == Sm8750ScmOk && world.gpuAsleep == 2);
  EVENTUALLY(!sm8750_scm_owner && !latencyHolds);
  ask(1, true);
}
static void lostWakeOf(uint32_t queues)
{
  world.queues = queues;
  world.sleepInvoke = 5;
  const uint64_t began = nowUs(nullptr);
  CHECK(start(woke, &gWakes));
  EVENTUALLY(world.asleep == 1);
  const uint32_t waited = gpuCall();
  // With one queue the GPU has the lock only after the limit of our call. How long it waited says less: a busy computer asks for it late.
  CHECK(queues >= 2 ? waited == 0 : nowUs(nullptr) - began >= kCallLimitUs && waited < 2 * kCallLimitUs / 1000);
  CHECK(settle() == AuthService::failed && status().step == Step::load && status().failedStep == 5 && status().scm == -ETIMEDOUT);
  CHECK(status().abandoned == 1 && status().parked == 1 && world.invokes == 5 && !world.resumed && logged("given up"));
  CHECK(!sm8750_scm_owner && !latencyHolds && gWork->shared[kIn].memory && gWork->shared[kOut].memory && gWork->shared[kRpmb].memory && gWork->shared[kIn].memory->prepared == 1);
  CHECK(start(woke, &gWakes) && state() == AuthService::failed && world.probes == 1);   // no further attempt
  CHECK(gpuCall() == 0);
}
static void lostWake() { lostWakeOf(2); }
static void lostWakeOneQueue() { lostWakeOf(1); }   // the lock is held then, but not for ever
static void stuckCall()   // INTERRUPTED for ever: the same
{
  world.stuckInvoke = 6;
  CHECK(start(woke, &gWakes) && settle() == AuthService::ready);
  uint8_t challenge[16] = {1}, got[16];
  uint32_t round;
  bool ok = true;
  CHECK(submit(9, kUid, challenge));
  EVENTUALLY(world.invokes == 6);
  gpuCall();
  CHECK(answered(&round, &ok, got) && !ok && zero(got, 16));
  EVENTUALLY(state() == AuthService::failed);
  CHECK(status().abandoned == 1 && status().scm == -ETIMEDOUT && !sm8750_scm_owner && gWork->shared[kIn].memory && gpuCall() == 0);
  nothingSecret();
}
static void bridgeRefused()   // one buffer refused: no object call may name it, and no buffer goes back to the system
{
  world.refuseBridge = 2;
  CHECK(start(woke, &gWakes) && settle() == AuthService::failed && !world.invokes && status().step == Step::bridge);
  CHECK(gWork->shared[kIn].memory && gWork->shared[kOut].memory && gWork->shared[kRpmb].memory && !sm8750_scm_owner);
}
static void loadFails()
{
  world.failInvoke = 5;
  CHECK(start(woke, &gWakes) && settle() == AuthService::failed && status().failedStep == 5 && status().step == Step::load);
  CHECK(status().scm != 0 && gWork->shared[kIn].memory && !sm8750_scm_owner);
  EVENTUALLY(hostHeap == kIdle);
}
static void tokenCallFails()   // the secure call itself fails: the session is over, the driver is told
{
  world.failInvoke = 6;
  CHECK(start(woke, &gWakes) && settle() == AuthService::ready);
  uint8_t challenge[16] = {1}, got[16];
  uint32_t round;
  bool ok = true;
  CHECK(submit(9, kUid, challenge) && answered(&round, &ok, got) && round == 9 && !ok && zero(got, 16));
  for (unsigned i = 0; i < 2000 && state() == AuthService::ready; ++i) usleep(500);
  CHECK(state() == AuthService::failed && status().failedStep == 6 && !submit(10, kUid, challenge));
  nothingSecret();
}

int main()
{
  static const struct { const char *name; void (*run)(); } cases[] = {
      {"tokens", tokens}, {"the second partition", secondPartition}, {"no SHM bridges", noBridges}, {"late disk", readErrors},
      {"dead disk, then a new start", readErrorsForLong}, {"no application", noApplication}, {"no object calls", noObjectCalls},
      {"no memory, then a new start", noMemory}, {"no room for the RPMB requests", noRequestRoom}, {"a bridge refused", bridgeRefused}, {"one slot unreadable", oneSlotUnreadable}, {"an empty slot", emptySlot},
      {"bridges refused", bridgesRefused}, {"no answer to the bridge enable", bridgesUnanswered}, {"a call that sleeps", sleepingCall}, {"asleep beside the GPU", sleepingBesideTheGpu},
      {"a lost wake", lostWake}, {"a lost wake, one queue", lostWakeOneQueue}, {"a call that never ends", stuckCall}, {"load fails", loadFails},
      {"token call fails", tokenCallFails}};
  unsigned failed = 0;
  for (const auto &c : cases) {
    fflush(stdout);
    const pid_t child = fork();
    if (!child) {
      alarm(60);
      for (Volume *&v : gModem) v = new Volume({{"DEVAUTH MBN", application()}});
      c.run();
      _exit(0);
    }
    int status = 0;
    if (child < 0 || waitpid(child, &status, 0) != child || status) { ++failed; printf("FAIL: %s (%#x)\n", c.name, unsigned(status)); }
  }
  printf("%s: the token service over a modelled secure world: %zu cases, %u failed\n", failed ? "FAIL" : "PASS", sizeof cases / sizeof cases[0], failed);
  return failed != 0;
}
