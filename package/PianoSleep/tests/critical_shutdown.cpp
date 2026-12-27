// SPDX-License-Identifier: GPL-2.0-or-later
// Serial host fixture for the request body and halt worker from k27 0088.
// critical_host.py supplies both fragments. All power and thread operations are local stubs.
#include "../../PianoPower/CriticalBattery.h"
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <vector>

namespace {
using namespace pianopower;
using UInt32 = uint32_t;
using SInt32 = int32_t;
using wait_result_t = int;
using thread_t = void (*)(void *, wait_result_t);
constexpr thread_t THREAD_NULL = nullptr;
enum { KERN_SUCCESS = 0, kIOReturnSuccess = 0, kIOReturnBusy, kIOReturnNotReady };

struct Worker {
    thread_t run;
    void *arg;
};
struct Trace {
    bool started = false, noThread = false;
    unsigned messages = 0, halts = 0, elapsedMs = 0;
    void (*onWait)(unsigned) = nullptr;
    std::vector<Worker> pending;
} trace;

bool OSCompareAndSwap(UInt32 old, UInt32 next, UInt32 *p) {
    if (*p != old) return false;
    *p = next;
    return true;
}
SInt32 OSIncrementAtomic(volatile SInt32 *p) { return __atomic_fetch_add(p, 1, __ATOMIC_RELAXED); }
void IOLog(const char *, ...) {}
void setProperty(const char *, const char *) {}
void removeProperty(const char *) {}
enum Message { kIOPMMessageRequestSystemShutdown };
void messageClients(Message) { ++trace.messages; }
bool IOPMRootDomainGetWillShutdown() { return trace.started; }
int kernel_thread_start(thread_t run, void *arg, thread_t *out) {
    assert(trace.messages == trace.pending.size() + 1);
    if (trace.noThread) return -1;
    trace.pending.push_back({run, arg});
    *out = run;
    return KERN_SUCCESS;
}
void thread_deallocate(thread_t) {}
void IOSleep(unsigned ms) {
    trace.elapsedMs += ms;
    if (trace.onWait) trace.onWait(trace.elapsedMs);
}
int reboot_kernel(int flags, const char *) {
    assert(flags == 0x08);
    ++trace.halts;
    return trace.started ? EBUSY : 0;
}

#include "worker.inc"
int request(const char *param1, const char *param2, uintptr_t param3)
#include "request.inc"

CritWatch watch;
CritAction publish(uint64_t ms, bool external = false, bool fresh = true) {
    const char *why;
    const auto action = watch.step({}, true, {fresh, external, 3, 3600, ms}, &why);
    if (action == CritAction::shutdown) assert(request("PianoPower", why, 60) == kIOReturnSuccess);
    if (action == CritAction::cancel) assert(request(nullptr, nullptr, 0) == kIOReturnSuccess);
    return action;
}

void confirm() {
    trace = {};
    watch = {};
    gPianoCritActive = 0;
    gPianoCritGen = 0;
    assert(publish(0) == CritAction::hold);
    assert(publish(30000) == CritAction::none);
    assert(publish(60000) == CritAction::shutdown);
    assert(watch.holding() && trace.messages == 1 && trace.pending.size() == 1);
}

void run(unsigned i = 0) {
    const Worker worker = trace.pending.at(i);
    worker.run(worker.arg, 0);
}
} // namespace

int main() {
    confirm();
    assert(request("again", "still low", 0) == kIOReturnBusy);
    run();
    assert(trace.messages == 1 && trace.elapsedMs == 60000 && trace.halts == 1);

    confirm();
    trace.started = true;
    run();
    assert(trace.elapsedMs == 180000 && trace.halts == 1); // EBUSY, no retry

    confirm();
    trace.onWait = [](unsigned ms) { assert(publish(60000 + ms, true) == CritAction::cancel); };
    run();
    assert(!trace.halts && !watch.holding() && !gPianoCritActive);

    confirm();
    trace.started = true;
    trace.onWait = [](unsigned ms) {
        if (ms > 60000) assert(publish(60000 + ms, true) == CritAction::cancel);
    };
    run();
    assert(trace.elapsedMs == 180000 && !trace.halts && trace.started);

    confirm();
    assert(publish(70000, true) == CritAction::cancel);
    assert(publish(80000) == CritAction::hold);
    assert(publish(110000) == CritAction::none);
    assert(publish(140000) == CritAction::shutdown);
    run(0); // the old generation cannot halt the new one
    assert(!trace.halts && trace.messages == 2);
    run(1);
    assert(trace.halts == 1);

    confirm();
    // A stale gauge cannot withdraw a shutdown already delivered to 0088.
    // Keep the hold and the ability to cancel it once supply actually returns.
    assert(publish(70000, false, false) == CritAction::none);
    assert(watch.holding() && gPianoCritActive);
    assert(publish(80000, true) == CritAction::cancel);
    run();
    assert(!trace.halts && watch.cancels() == 1 && !watch.holding());

    trace = {};
    gPianoCritActive = 0;
    trace.noThread = true;
    assert(request("PianoPower", "low", 60) == kIOReturnSuccess);
    assert(request("again", "low", 60) == kIOReturnBusy);
    assert(trace.messages == 1 && trace.pending.empty() && !trace.halts);
    puts("0088: 7 serial traces passed (includes stale-then-AC recovery and missing worker)");
}
