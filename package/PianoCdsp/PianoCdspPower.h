// SPDX-License-Identifier: BSD-2-Clause-Patent
// PM entry points shared with the host's threaded IOService fixture.
#pragma once

void PianoCdsp::stop(IOService *provider)
{
    const uint64_t deadline = kStopClock.deadline(PianoCdspStopWait::budgetMs);
    __atomic_store_n(&gServiceStopping, true, __ATOMIC_RELEASE);
    __atomic_store_n(&gStopRequested, 1u, __ATOMIC_RELEASE);
    wake(kEvStop);

    // PMstop can spend 15 s waiting on an already dispatched driver call.
    // Transfer a reference to the last ONCE invocation, including when the
    // ack is running. Both waits below spend the same absolute budget.
    retain();
    power.close(deadline, *this);
    if (!power.draining.waitUntil(deadline, kStopClock))
        say("stop: PM teardown still running on retained service");
    if (!gThreadRunning.waitUntil(deadline, kStopClock))
        say("stop: worker deadline expired after %u ms, static cleanup retains any pending DDR withdrawal",
            PianoCdspStopWait::budgetMs);
    IOService::stop(provider);
}

void PianoCdsp::rejected(IOReturn result, bool retry)
{
    say("suspend: acknowledgement rejected (0x%x), %s", static_cast<unsigned>(result),
        retry ? "pending retry" : "deadline expired with acknowledgement unaccepted");
}

void PianoCdsp::expired()
{
    say("suspend: deadline expired, acknowledgement queued with cleanup and any DDR withdrawal still owned");
}

void PianoCdsp::powerAck(void *context, void *)
{
    auto *service = static_cast<PianoCdsp *>(context);
    if (!service->power.run(gActive, kStopClock, *service)) return;
    service->PMstop();
    thread_call_free(service->powerCall);
    kStopClock.finish(service->power.draining);
    service->release();
}

IOReturn PianoCdsp::setPowerState(unsigned long state, IOService *)
{
    // PMstop's timeout is not a lifetime barrier. Pin even a call paused
    // between the stopping check and submission. Closing rejects it without
    // touching the retired thread call.
    retain();
    IOReturn result = kIOPMAckImplied;
    const uint64_t deadline = kStopClock.deadline(PianoCdspStopWait::budgetMs);
    if (!__atomic_load_n(&gServiceStopping, __ATOMIC_ACQUIRE)) {
        if (state == pianopower::kOn) {
            power.resumed();
            if (resume) {
                resume = false;
                gActive.requestRestart();
                wake(kEvRestart);
            }
        } else if ((resume = gActive.suspend())) {
            __atomic_store_n(&gStopRequested, 1u, __ATOMIC_RELEASE);
            wake(kEvStop);
            if (power.submit(deadline, *this)) result = PianoCdspStopWait::estimateUs;
        }
    }
    release();
    return result;
}
