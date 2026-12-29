// SPDX-License-Identifier: BSD-2-Clause-Patent
// OS primitives are local. Compile the cancellation policy, schedule,
// emergency path, shutdown request and grace worker from the shipping sources.
#pragma once
#include "../../../../../tooling/k27/piano-pm/piano_s2idle_policy.h"
#include <cerrno>

using UInt32 = uint32_t;
using SInt32 = int32_t;
using wait_result_t = int;
using thread_t = void (*)(void *, wait_result_t);
constexpr thread_t THREAD_NULL = nullptr;
enum { KERN_SUCCESS = 0, kIOPMMessageRequestSystemShutdown };
static unsigned halts, shutdowns, waitMs;
static thread_t pending;
static void *pendingArg;
static bool OSCompareAndSwap(UInt32 old, UInt32 next, UInt32 *p) {
    return __atomic_compare_exchange_n(p, &old, next, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}
static SInt32 OSIncrementAtomic(volatile SInt32 *p) { return __atomic_fetch_add(p, 1, __ATOMIC_RELAXED); }
static void setProperty(const char *, const char *) {}
static void removeProperty(const char *) {}
static void messageClients(int message) {
    assert(message == kIOPMMessageRequestSystemShutdown);
    ++shutdowns;
}
static int kernel_thread_start(thread_t worker, void *arg, thread_t *result) {
    pending = *result = worker;
    pendingArg = arg;
    return KERN_SUCCESS;
}
static void thread_deallocate(thread_t) {}
static void IOSleep(unsigned ms) { waitMs += ms; }
static int reboot_kernel(int flags, const char *) { assert(flags == 0x08); ++halts; return 0; }
static bool IOPMRootDomainGetWillShutdown() { return rootDomain.willShutdown; }
static bool piano_sleep_enabled() { return rootDomain.schedule; }
static piano_sched schedule{};
static piano_cancel window{};
static int piano_s2idle_cancel(const char *who, const char *why) {
    return piano_cancel_request(&window, true, who, why);
}
#ifndef __unused   // glibc has none
#define __unused __attribute__((unused))
#endif
#include "worker.inc"
#include "state.inc"
static int shutdownRequest(void *param1, void *param2, void *param3)
#include "request.inc"
static IOReturn receivePowerNotification(unsigned bits) { return rootDomain.receivePowerNotification(bits); }
static int emergency(void *param1, void *param2)
#include "notify.inc"
static void beginEntry(bool lowBatteryCondition = true, bool thermalEmergencyState = false) {
    piano_cancel_open(&window, window.attempt + 1, true, !lowBatteryCondition);
#include "entry.inc"
}
static void baseline(bool powered) {
    piano_pm_wake base{};
    piano_pm_wake_arm(&base, 23, true, true, 0, true, 1, true, 0, true, powered);
#include "baseline.inc"
}
static void wake() {
    const bool piano_wake = true;
#include "wake.inc"
    piano_cancel_close(&window);
}

static unsigned polls;
static bool reject, orderingError;
IOReturn IOService::callPlatformFunction(const char *name, bool, void *a, void *b, void *c, void *) {
    if (!strcmp(name, "piano-sleep-sched"))
        return piano_sched_set(&schedule, rootDomain.schedule, uintptr_t(a), uintptr_t(b), 1800000000) <= 1
                ? kIOReturnSuccess : kIOReturnUnsupported;
    if (!strcmp(name, "piano-battery-emergency")) {
        if (a) ++polls;
        return emergency(a, b);
    }
    assert(!strcmp(name, "piano-critical-shutdown"));
    if (a && gPianoReserve == kPianoReserveEntering) orderingError = true;
    return shutdownRequest(a, b, c);
}
IOReturn IOPMrootDomain::receivePowerNotification(unsigned bits) {
    if (bits & kIOPMSetACAdaptorConnected) ac = bits & kIOPMSetValue;
    if (bits & kIOPMPowerEmergency) {
        if (!gBattery || !gBattery->registered_ || !gBattery->critical || gBattery->external ||
            ac || ::schedule.at[PIANO_SCHED_BATTERY] != 60 || shutdowns > 0 || !held) orderingError = true;
        ++requests;
        if (reject) return kIOReturnNotReady;
    }
    return kIOReturnSuccess;
}
