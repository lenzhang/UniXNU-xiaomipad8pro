// SPDX-License-Identifier: GPL-2.0-or-later
// Link Swift and the CLI to the service code extracted in run-pair-host.sh. No IOKit, MMIO or real time.
#include "RegistryStandIn.h"
#include "PianoTorchClient.h"
#include "TorchCore.h"
#include <cassert>
#include <vector>
using namespace pianotorch;
extern "C" int cli(int, char **);
extern "C" int panel(int);
using IOReturn = int;
using IOOptionBits = unsigned;
constexpr int kIOReturnSuccess = 0, kIOReturnBadArgument = 4, kIOReturnIOError = 6, kIOMessageServicePropertyChange = 5;
constexpr int THREAD_UNINT = 0, kMillisecondScale = 1;
const char *kIOClientPrivilegeAdministrator = "root";
struct Task { bool root = false; int refs = 0; } admin{true}, alice, bob;
using task_t = Task *;
task_t caller = &alice, console = &alice;
task_t current_task() { return caller; }
void task_reference(task_t t) { ++t->refs; }
void task_deallocate(task_t t) { assert(--t->refs >= 0); }
struct IOUserClient {
  static int clientHasPrivilege(task_t task, const char *key) {
    return (!strcmp(key, "root") ? task->root : !strcmp(key, "console") && task == console) ? 0 : 1;
  }
};
struct OSObject { virtual ~OSObject() = default; };
struct OSNumber : OSObject {
  long long value = 0;
  uint64_t unsigned64BitValue() { return value; }
};
struct OSBoolean : OSObject { bool isTrue() { return true; } };
struct OSSymbol { bool isEqualTo(const char *) const { return false; } };
struct OSDictionary : OSObject {
  OSObject *set = nullptr, *seconds = nullptr;
  OSObject *getObject(const char *name) {
    return !strcmp(name, kPropertySet) ? set : !strcmp(name, kPropertySeconds) ? seconds : nullptr;
  }
};
#define OSDynamicCast(T, p) dynamic_cast<T *>(p)
using IOLock = bool;
bool locked;
void IOLockLock(IOLock *) { assert(!locked); locked = true; }
void IOLockUnlock(IOLock *) { assert(locked); locked = false; }
void IOLockWakeup(IOLock *, void *, bool) {}
uint64_t clockMs;
uint64_t nowMs() { return clockMs; }
void clock_interval_to_deadline(unsigned wait, int, uint64_t *end) { *end = clockMs + wait; }
struct Asleep {};
bool tick;
void IOLockSleepDeadline(IOLock *, void *, uint64_t end, int) {
  if (!tick) throw Asleep{};
  tick = false;
  clockMs = end;
}
void IOLockSleep(IOLock *, void *, int) { throw Asleep{}; }
bool PE_parse_boot_argn(const char *, void *, size_t) { return false; }
const char *PE_boot_args() { return ""; }
void note(const char *, ...) {}
Temperatures temps;
Temperatures readTemperatures(uint64_t) { return temps; }
namespace pianopower {
constexpr int kOff = 0, kOn = 1, kAckNow = 0;
bool canceled;
void cancelSystemSleep(const char *, const char *) { canceled = true; }
// The tablet the survey finds: this one, unless a test says otherwise.
struct Arbiter { bool v7; unsigned version, count; };
struct Apid { int apid; unsigned owner; };
constexpr int kSpmiCore = 0, kSpmiCoreBytes = 0, kSpmiCnfg = 0, kSpmiCnfgBytes = 0, kSpmiObsv = 0, kSpmiObsvBytes = 0;
Arbiter foundArbiter{true, 0x70000000, 256};
Apid foundApid{3, 0};
Arbiter spmiArbiter(int) { return foundArbiter; }
Apid spmiFindApid(int, const Arbiter &, unsigned) { return foundApid; }
}
struct IOService {
  int ma = 0, notifications = 0;
  bool lit = false;
  char state[160] = {};
  void setProperty(const char *name, unsigned value, int) { assert(!strcmp(name, kPropertyMa)); ma = value; }
  void setProperty(const char *name, bool value) { assert(!strcmp(name, kPropertyLit)); lit = value; }
  void setProperty(const char *name, const char *value) {
    if (!strcmp(name, kPropertySurvey)) return;
    assert(!strcmp(name, kPropertyState));
    strlcpy(state, value, sizeof state);
  }
  void messageClients(int type, const char *key) {
    assert(!locked && type == kIOMessageServicePropertyChange);
    if (!strcmp(key, kPropertyMa)) ++notifications;
  }
  void systemWillShutdown(IOOptionBits) {}
  int callPlatformFunction(const OSSymbol *, bool, void *, void *, void *, void *) { return -1; }
};
struct PianoTorch : IOService {
  const char *surveyHardware();
  void run();
  void serve();
  void offNow(Reason, const char *);
  void systemWillShutdown(IOOptionBits);
  int setPowerState(unsigned long, IOService *);
  int setProperties(OSObject *);
  int callPlatformFunction(const OSSymbol *, bool, void *, void *, void *, void *);
} service;
bool mapped = true;
int gCore, gCnfg, gObsv, gChnl, gIo, gChnlIo;
bool mapRegion(int &, uint64_t, uint64_t) { return mapped; }
void stage(int, const char *) {}
pianopower::Arbiter gArbiter;
pianopower::Apid gApid;
Survey gSurvey, gWhileOn;
struct { int *io, *chnl, apid; unsigned reads, readFailures; } gPort;
bool readBus(void *, uint8_t, uint8_t *, unsigned);
bool writeBus(void *, uint8_t, uint8_t);
Bus portBus(decltype(gPort) &) { return {nullptr, readBus, writeBus}; }
void reportSurvey(const Survey &) {}
void summary(const Survey &, const char *, char *out, unsigned) { *out = 0; }
bool findBob1() { return false; }             // the lamp's supply: torch_host.cpp and bob_vote tests have it
bool setSupply(void *, bool) { return true; }
#include "service.inc"

void dispatch(bool guard = false) {
  tick = guard;
  try { service.serve(); } catch (Asleep &) { IOLockUnlock(gLock); }
}
extern "C" int advanceClock(unsigned) { dispatch(); return 0; }
io_service_t fakeOpen(const char *name) { return !strcmp(name, "PianoTorch"); }
bool deferred;
kern_return_t fakeSet(io_service_t handle, CFDictionaryRef d) {
  assert(handle);
  OSNumber ma, duration;
  OSBoolean on;
  OSDictionary request;
  auto v = CFDictionaryGetValue(d, CFSTR("piano-torch-set"));
  assert(v);
  if (v == kCFBooleanTrue) request.set = &on;
  else {
    CFNumberGetValue((CFNumberRef)v, kCFNumberLongLongType, &ma.value);
    request.set = &ma;
  }
  v = CFDictionaryGetValue(d, CFSTR("piano-torch-seconds"));
  if (v) {
    CFNumberGetValue((CFNumberRef)v, kCFNumberLongLongType, &duration.value);
    request.seconds = &duration;
  }
  int result = service.setProperties(&request);
  if (!result && !deferred) dispatch();
  return result;
}
CFTypeRef fakeGet(io_service_t handle, CFStringRef key, CFAllocatorRef, int) {
  assert(handle);
  if (CFEqual(key, CFSTR("piano-torch-lit"))) return CFRetain(service.lit ? kCFBooleanTrue : kCFBooleanFalse);
  if (CFEqual(key, CFSTR("piano-torch-state"))) return CFStringCreateWithCString(nullptr, service.state, kCFStringEncodingUTF8);
  if (CFEqual(key, CFSTR("piano-torch-ma"))) return CFNumberCreate(nullptr, kCFNumberIntType, &service.ma);
  return nullptr;
}
int failures, checks;
#define CHECK(x) do { ++checks; if (!(x)) { printf("FAIL %d %s\n", __LINE__, #x); ++failures; } } while (0)
uint8_t regs[256];
std::vector<uint8_t> writes;
bool unplug;
bool readBus(void *, uint8_t reg, uint8_t *out, unsigned bytes) {
  if (unplug) return false;
  memcpy(out, regs + reg, bytes);
  return true;
}
bool writeBus(void *, uint8_t reg, uint8_t value) {
  if (unplug) return false;
  writes.push_back(reg);
  regs[reg] = value;
  return true;
}
void checkOff() {
  CHECK(!service.lit && service.ma == 0 && !regs[kRegChanEn] && !regs[kRegModuleEn]);
  CHECK(writes == std::vector<uint8_t>({0x4e, 0x46, 0x42, 0x43}));
  CHECK(!alice.refs && !bob.refs);
}
int main() {
  readArgs();
  CHECK(gArgs.level == 2);
  gArgs.level = 2; // Exercise even an older default-disabled handler.
  gLock = &locked;
  gPowerJoined = true;
  // A tablet whose light this driver cannot reach says so. Until W-515 the first three left "starting" for ever and no property.
  const auto survey = [](const char *said) {
    service.state[0] = 0;
    try { service.run(); } catch (Asleep &) { IOLockUnlock(gLock); }
    CHECK(!gReady && strstr(service.state, said) == service.state && !strcmp(service.state, gState) && writes.empty());
    CHECK(panel(1) == kIOReturnNotReady);
  };
  caller = &alice;
  mapped = false;
  survey("unavailable: the SPMI arbiter windows do not map");
  mapped = true;
  pianopower::foundArbiter.v7 = false;
  survey("unavailable: not the SPMI arbiter v7");
  pianopower::foundArbiter.v7 = true;
  pianopower::foundApid.apid = -1;
  survey("unavailable: the flash module is not in the SPMI arbiter's APID map");
  pianopower::foundApid = {3, 1};
  regs[kRegType] = kTypeFlash;
  regs[kRegSubtype] = kSubtype4ch;
  survey("unavailable: the flash APID belongs to another execution environment");
  pianopower::foundApid.owner = 0;
  regs[kRegSubtype] = 0x06;
  survey("unavailable: SUBTYPE is not 0x07");
  regs[kRegType] = 0;
  survey("unavailable: TYPE is not 0x18");
  gStopping = true;
  service.state[0] = 0;
  service.run();
  CHECK(!service.state[0]);
  gStopping = false;
  gReady = true;
  gTorch.configure({nullptr, readBus, writeBus}, 400);
  caller = &bob;
  CHECK(panel(1) == kIOReturnNotPrivileged && writes.empty());
  caller = &alice;
  deferred = true;
  CHECK(panel(2) == 0);
  console = &bob;
  dispatch();
  CHECK(writes.empty() && !alice.refs);
  console = &alice;
  deferred = false;
  for (int i = 1; i <= 4; ++i) {
    CHECK(panel(i) == 0 && service.ma == i * 100 && service.notifications == i);
    CHECK(regs[kRegItarget0] == i * 10 - 1 && regs[kRegItarget0 + 1] == i * 10 - 1 && regs[kRegChanEn] == 3);
  }
  writes.clear();
  console = &bob;
  dispatch(true);
  checkOff();
  caller = &bob;
  CHECK(panel(-1) == 0 && service.ma == 400);
  writes.clear();
  CHECK(panel(-1) == 0);
  checkOff();
  CHECK(panel(1) == 0);
  deferred = true;
  CHECK(panel(2) == 0);
  console = &alice;
  writes.clear();
  dispatch();
  checkOff();
  caller = &alice;
  deferred = false;
  CHECK(panel(3) == 0);
  // The worker has not dispatched the queued level. OFF cannot be overwritten by another ON.
  deferred = true;
  CHECK(panel(1) == 0);
  writes.clear();
  CHECK(panel(0) == 0 && !gReq.pending);
  checkOff();
  deferred = false;
  CHECK(panel(3) == 0);
  regs[kRegStatus1] = 8;
  regs[kRegIntRtSts] = 1;
  writes.clear();
  dispatch(true);
  CHECK(service.ma == 300 && writes.empty() && strstr(service.state, "; the module reports OPEN"));   // the tile's word for it
  regs[kRegStatus1] |= 1;
  dispatch(true);
  checkOff();
  regs[kRegStatus1] = regs[kRegIntRtSts] = 0;
  CHECK(panel(2) == 0);
  temps = {.batteryValid = true, .batteryCenti = 4500};
  writes.clear();
  CHECK(panel(4) == 0 && service.ma == 400);   // a warm battery is no reason to stay dark (W-504)
  temps = {};
  regs[kRegStatus2] = kSts2VphLow | kSts2BclIbat;
  dispatch(true);
  CHECK(panel(0) == 0 && panel(2) == 0 && service.ma == 200);   // nor is a low supply
  regs[kRegStatus2] = 0;
  char app[] = "piano-torch", on[] = "on", ma[] = "199", seconds[] = "1";
  char *args[] = {app, on, ma, seconds};
  CHECK(panel(1) == 0);
  deferred = true; // lit alone would incorrectly report success at the old 100 mA.
  CHECK(cli(4, args) == 0 && service.ma == 190 && !gReq.pending);
  deferred = false;
  writes.clear();
  dispatch(true);
  checkOff();
  caller = &admin;
  CHECK(panel(1) == 0 && service.ma == 100);
  console = &bob;
  dispatch(true);
  CHECK(service.ma == 100);
  writes.clear();
  CHECK(panel(0) == 0);
  checkOff();
  caller = &bob;
  CHECK(panel(1) == 0);
  unplug = true;
  service.setPowerState(pianopower::kOff, nullptr);
  CHECK(pianopower::canceled && gTorch.needsOff() && regs[kRegChanEn] == 3);
  CHECK(panel(2) == kIOReturnNotReady);
  unplug = false;
  writes.clear();
  service.setPowerState(pianopower::kOn, nullptr);
  dispatch(true);
  checkOff();
  CHECK(panel(4) == 0);
  deferred = true;
  CHECK(panel(1) == 0);
  writes.clear();
  service.systemWillShutdown(0);
  checkOff();
  CHECK(!gReq.pending && panel(2) == kIOReturnNotReady);
  printf("paired torch: %d checks, %d failures\n", checks, failures);
  return failures != 0;
}
