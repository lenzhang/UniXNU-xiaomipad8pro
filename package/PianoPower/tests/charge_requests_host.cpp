// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// PianoPower's own setProperties, queueShipLimit and applyChargeRequest, cut out of PianoPower.cpp by charge-controls.sh, over
// ChargePolicy.c and a stand-in for the caller's task: what each caller's request leaves in the charging configuration.
#include <cassert>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <map>
#include <string>
#include "ChargePolicy.h"
#if __has_include("ChargeControls.h")
#include "ChargeControls.h"
#include "SmcChargeLimit.h"
using namespace pianopower;
#else
#include <IOKit/IOUserClient.h>
#endif
#undef kIOReturnUnsupported
#define kIOReturnUnsupported ((IOReturn)0xe00002c7)
#define kIOReturnBadArgument ((IOReturn)0xe00002c2)
#define kIOReturnBusy ((IOReturn)0xe00002d5)

struct OSObject { virtual ~OSObject() = default; };
struct OSNumber : OSObject {
  uint64_t value;
  explicit OSNumber(uint64_t v) : value(v) {}
  uint64_t unsigned64BitValue() const { return value; }
  uint32_t unsigned32BitValue() const { return uint32_t(value); }
};
struct OSString : OSObject {};
struct OSDictionary : OSObject {
  std::map<std::string, OSObject *> entries;
  unsigned getCount() const { return unsigned(entries.size()); }
  OSObject *getObject(const char *key) const {
    const auto it = entries.find(key);
    return it == entries.end() ? nullptr : it->second;
  }
};
#define OSDynamicCast(type, object) dynamic_cast<type *>(object)

static MockTask *gCaller;
static task_t current_task() { return gCaller; }
struct IOLock {};
static void IOLockLock(IOLock *) {}
static void IOLockUnlock(IOLock *) {}
typedef void *event_t;
static void thread_wakeup(event_t) {}
static int gPause;
static struct { bool write = true; } gArgs;
static void note(const char *, ...) {}

struct PianoPower {
  struct { PianoChargeConfig cfg; struct { uint8_t hold = 0; } st; unsigned decisions = 0;
           void cancelQueued(int) {} void requestDecision() { ++decisions; } } fLink;
  int fMca = 0;
  bool fPolicyOn = true, fConfigPending = false;
  IOLock lock, *fConfigLock = &lock;
#include "charge_request.inc"
  uint32_t fConfigRevision = 0;
  uint64_t fInhibitUntil = 0;
  int32_t fConfigError = 0;
#if __has_include("SmcChargeLimit.h")
  SmcChargeState fChls{};
#endif
  PianoPower() { piano_charge_config_default(&fLink.cfg); }
  void shipLimitSet(bool, uint32_t, bool) {}
  IOReturn setProperties(OSObject *properties);
  IOReturn queueShipLimit(uint32_t raw,
#if __has_include("SmcChargeLimit.h")
                          SmcChargeLimit chls = {}
#else
                          int = 0
#endif
  );
  void applyChargeRequest(uint64_t now);
};
#include "charge_code.inc"

static int failures;
static void expect(bool ok, const char *what)
{
  if (ok) return;
  printf("FAIL %s\n", what);
  ++failures;
}

static IOReturn limit(PianoPower &p, MockTask who, uint32_t value)
{
  OSNumber n(value);
  OSDictionary d;
  d.entries["ShipChargeLimitData"] = &n;
  gCaller = &who;
  return p.setProperties(&d);
}

static IOReturn transaction(PianoPower &p, MockTask who, uint32_t stop, uint32_t mode, uint32_t hold)
{
  OSNumber v[] = {OSNumber(1), OSNumber(stop), OSNumber(stop - 5), OSNumber(mode), OSNumber(hold), OSNumber(p.fConfigRevision)};
  static const char *const keys[] = {"ChargeLimitEnabled", "ChargeLimitStop", "ChargeLimitResume", "ChargeMode",
                                     "ChargeTestInhibitSeconds", "ChargeConfigRevision"};
  OSDictionary d;
  for (unsigned i = 0; i < 6; ++i) d.entries[keys[i]] = &v[i];
  gCaller = &who;
  return p.setProperties(&d);
}

#if __has_include("SmcChargeLimit.h")
static IOReturn chls(PianoPower &p, MockTask who, unsigned limit, unsigned flags)
{
  OSNumber n(packSmcChargeState(limit, uint8_t(flags)));
  OSDictionary d;
  d.entries["PianoCHLS"] = &n;
  gCaller = &who;
  return p.setProperties(&d);
}
#endif

int main()
{
  const MockTask root{0, 501, true}, console{501, 501, true}, away{501, 501, false}, other{502, 501, true};

  // The console user's limit is applied; the same user switched away, and another user, change nothing.
  {
    PianoPower p;
    expect(limit(p, console, 85) == kIOReturnSuccess, "the console user sets a charge limit");
    p.applyChargeRequest(1000);
    expect(p.fLink.cfg.limit && p.fLink.cfg.stop_pct == 85 && p.fLink.cfg.resume_pct == 80, "the console user's limit is applied");
    for (const MockTask &t : {away, other}) {
      expect(limit(p, t, 60) == kIOReturnNotPrivileged, "a user not on the console sets no limit");
      expect(!p.fConfigPending, "a refused request queues nothing");
    }
    expect(limit(p, root, 0) == kIOReturnSuccess, "powerd (root) turns the limit off");
    p.applyChargeRequest(2000);
    expect(!p.fLink.cfg.limit && p.fConfigRevision == 2, "powerd's limit is applied");
  }
  // Only root changes the charging order or holds the charger off.
  {
    PianoPower p;
    const PianoChargeConfig before = p.fLink.cfg;
    expect(transaction(p, console, 85, 2, 60) == kIOReturnNotPrivileged, "the console user sets no test hold");
    expect(transaction(p, console, 85, before.hv, 0) == kIOReturnNotPrivileged, "nor lifts one");
    expect(!p.fConfigPending, "nothing is queued");
    expect(transaction(p, root, 85, 1, 60) == kIOReturnSuccess, "root holds the charger off");
    p.applyChargeRequest(1000);
    expect(p.fLink.cfg.admin_stop && p.fInhibitUntil == 61000, "the hold runs for its 60 s");
    // A limit set meanwhile leaves the hold running, by whomever it is set; root's own transaction lifts it.
    for (const MockTask &t : {console, root}) {
      (void)limit(p, t, 70);
      p.applyChargeRequest(2000);
      expect(p.fLink.cfg.admin_stop && p.fInhibitUntil == 61000, "a charge limit leaves root's test hold running");
    }
    expect(p.fLink.cfg.stop_pct == 70 && p.fLink.cfg.hv == 1, "and is applied, the charging order kept");
    p.applyChargeRequest(61000);
    expect(!p.fLink.cfg.admin_stop && !p.fInhibitUntil, "the hold still ends on time");
    expect(transaction(p, root, 85, 1, 60) == kIOReturnSuccess, "root holds again");
    p.applyChargeRequest(62000);
    expect(transaction(p, root, 85, 1, 0) == kIOReturnSuccess, "root lifts it");
    p.applyChargeRequest(63000);
    expect(!p.fLink.cfg.admin_stop && !p.fInhibitUntil, "the lifted hold is over");
  }
#if __has_include("SmcChargeLimit.h")
  // The two-byte CHLS form is the same limit: the console user may set it, and the flags come back unchanged.
  {
    PianoPower p;
    expect(transaction(p, root, 85, 1, 60) == kIOReturnSuccess, "root holds before a CHLS write");
    p.applyChargeRequest(1000);
    expect(chls(p, console, 75, 0xa5) == kIOReturnSuccess, "the console user writes the CHLS limit");
    p.applyChargeRequest(2000);
    expect(p.fLink.cfg.limit && p.fLink.cfg.stop_pct == 75 && p.fLink.cfg.resume_pct == 70, "the CHLS limit is applied");
    expect(p.fChls.limit == 75 && p.fChls.flags == 0xa5, "the CHLS flags are kept for read-back");
    expect(p.fLink.cfg.admin_stop && p.fInhibitUntil == 61000, "a CHLS limit leaves root's test hold running");
    expect(chls(p, away, 80, 0) == kIOReturnNotPrivileged, "a user not on the console writes no CHLS limit");
    expect(chls(p, console, 54, 0) == kIOReturnBadArgument, "an invalid CHLS limit is refused");
    expect(chls(p, root, 0, 0) == kIOReturnSuccess, "root turns the CHLS limit off");
    p.applyChargeRequest(3000);
    expect(!p.fLink.cfg.limit && p.fChls.limit == 0 && p.fChls.flags == 0, "the CHLS off is applied");
  }
#endif
  if (failures) {
    printf("charge_requests_host: %d checks FAILED\n", failures);
    return 1;
  }
  puts("charge_requests_host: PASS");
}
