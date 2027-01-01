// SPDX-License-Identifier: BSD-2-Clause-Patent
// The shared DRV-2 voter owns the baseline and any transaction still in flight.
#pragma once
#include "PianoCdspPlan.h"
#include "Sm8750Rpmh.h"

// Separate events for suspension and worker exit. Both callers budget from request
// entry, including any handshake, PAS, QMP and RPMh time. A timeout only ends
// the wait, never the operation. The port rechecks busy after registering a wait.
struct PianoCdspStopWait {
    static constexpr unsigned estimateUs = 8000000;
    static constexpr unsigned budgetMs = 6000;
    enum : unsigned { Busy = 1, Restart = 2 };
    unsigned state;

    void begin() { __atomic_store_n(&state, Busy, __ATOMIC_RELEASE); }
    bool active() const { return __atomic_load_n(&state, __ATOMIC_ACQUIRE) & Busy; }
    void finish() { __atomic_fetch_and(&state, ~Busy, __ATOMIC_RELEASE); }

    // On the suspend event, kOn can arrive before withdrawal finishes. A
    // second kOff must either cancel the restart or see an active worker.
    void requestRestart() { __atomic_fetch_or(&state, Restart, __ATOMIC_RELEASE); }
    bool suspend() { return __atomic_fetch_and(&state, ~Restart, __ATOMIC_ACQ_REL) != 0; }
    bool takeRestart() {
        unsigned expected = Restart;
        return __atomic_compare_exchange_n(&state, &expected, Busy, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    }

    template <typename Port>
    bool waitUntil(uint64_t deadline, Port &port) {
        while (active() && port.now() < deadline)
            port.sleepUntil(*this, deadline);
        return !active();
    }

    // The worker's side of a system sleep that leaves the CDSP up: report its work done (kOff is acknowledged), then wait for kOn.
    // The worker must have left nothing of its own running before. A second kOff that cancelled the restart is done at once: nothing
    // was put back yet. False: the service stops, and the stop is still the caller's to run.
    template <typename Port>
    bool holdUntilRestart(Port &port) {
        while (!port.stopping()) {
            if (active()) port.finish(*this);
            port.clearStop();
            if (takeRestart()) return true;
            port.wait();
        }
        return false;
    }
};

// One ONCE call handles both acknowledgement and PMstop. The producer that
// changes idle to nonempty submits the call. Closing is permanent. A stop
// racing a claimed batch queues the next invocation, which cannot run until
// the current one returns. No cancellation or lock shared with a driver call.
struct PianoCdspPower {
    enum : unsigned { Ack = 1, Closing = 2 };
    static constexpr unsigned retryReserveMs = 1000;
    unsigned work = 0;
    uint64_t powerDeadline = 0, closeDeadline = 0;
    PianoCdspStopWait draining = {};
    // Only the serialized callback tracks rejections for this transition.
    uint64_t failedDeadline = 0;
    unsigned failures = 0;
    int32_t lastError = 0;

    template <typename Port>
    bool submit(uint64_t deadline, Port &port) {
        __atomic_store_n(&powerDeadline, deadline, __ATOMIC_RELEASE);
        unsigned idle = 0;
        if (__atomic_compare_exchange_n(&work, &idle, Ack, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            port.queuePower(0);
        return !(idle & Closing);
    }

    // XNU serializes state changes. A new kOn also retires any retry left
    // behind if XNU itself timed out the preceding transition.
    void resumed() { __atomic_store_n(&powerDeadline, 0, __ATOMIC_RELEASE); }

    template <typename Port>
    void close(uint64_t deadline, Port &port) {
        draining.begin();
        closeDeadline = deadline;
        if (!__atomic_fetch_or(&work, Closing, __ATOMIC_ACQ_REL)) port.queuePower(0);
    }

    template <typename Clock, typename Port>
    bool run(PianoCdspStopWait &active, Clock &clock, Port &port) {
        const unsigned batch = __atomic_fetch_and(&work, Closing, __ATOMIC_ACQ_REL);
        const bool closing = batch & Closing;
        uint64_t due = __atomic_load_n(&powerDeadline, __ATOMIC_ACQUIRE);
        if (!(batch & Ack) || !due) return closing;

        // Leave time for rejected submissions even if RPMh never completes.
        // Close may shorten the transition, but cannot restart its budget.
        const uint64_t until = closing && closeDeadline < due ? closeDeadline : due;
        const uint64_t reserve = clock.ticks(retryReserveMs);
        const bool done = active.waitUntil(until > reserve ? until - reserve : 0, clock);
        if (due != __atomic_load_n(&powerDeadline, __ATOMIC_ACQUIRE)) return closing;

        // Always make the initial submission. A delayed retry dispatched
        // past the deadline must retire with the last actual IOReturn.
        if (failedDeadline != due) failures = 0;
        if (!failures || clock.now() <= until) lastError = port.acknowledgeSetPowerState();
        if (!lastError || clock.now() >= until) {
            // XNU can already be dispatching another state change. Never
            // erase a newer deadline when retiring this request.
            __atomic_compare_exchange_n(&powerDeadline, &due, 0, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
            failedDeadline = 0;
            if (lastError) port.rejected(lastError, false);
            else if (!done) port.expired();
            return closing;
        }

        failedDeadline = due;
        if (++failures == 1) port.rejected(lastError, true);
        // Keep the short interval for the full reserve before backing off.
        constexpr unsigned retryMs = 50;
        uint64_t next = clock.deadline(failures <= retryReserveMs / retryMs ? retryMs : 250);
        if (next > until) next = until;
        // If stop arrived during the attempt it already queued the next
        // invocation. Otherwise this callback owns the delayed resubmission.
        const unsigned old = __atomic_fetch_or(&work, Ack, __ATOMIC_ACQ_REL);
        if (!old || closing) port.queuePower(next);
        return false;
    }
};

// One writer, the DSP worker until it hands off to a serialized delayed call on final exit.
struct PianoCdspDdr {
    PianoCdspDdrBcms bcms;
    int installed, hot;
    uint32_t votes, releases, errors;
    Sm8750RpmhResult last;

    int tick(const Sm8750RpmhIo &io, unsigned clients, bool suspended, int32_t milli, bool valid) {
        // The status sysctl can sample these fields during a deferred retry.
        __atomic_store_n(&hot, piano_cdsp_ddr_hot(hot, milli, valid), __ATOMIC_RELAXED);
        const int action = piano_cdsp_ddr_action(installed, clients, suspended, hot, valid);
        if (action == PIANO_CDSP_DDR_NOTHING) return 0;
        const int rc = send(io, action == PIANO_CDSP_DDR_APPLY);
        __atomic_store_n(&installed, piano_cdsp_ddr_commit(installed, action, !rc), __ATOMIC_RELAXED);
        auto &counter = rc ? errors : action == PIANO_CDSP_DDR_APPLY ? votes : releases;
        __atomic_add_fetch(&counter, 1u, __ATOMIC_RELAXED);
        return rc;
    }

    bool stop(const Sm8750RpmhIo &io) {
        if (tick(io, 0, true, 0, false)) return false;
        bcms.valid = 0;
        return true;
    }

    // A system sleep with the CDSP up: the vote goes, the BCMs stay for the next tick after the wake.
    template <typename Sleep>
    bool pause(const Sm8750RpmhIo &io, Sleep sleep) {
        for (unsigned i = 0; tick(io, 0, true, 0, false) && i < 3; ++i) sleep(10u);
        return !installed;
    }

    // The first attempt precedes PAS shutdown. Bound inline retries even if
    // the TCS never completes. The parked worker can retry once per second.
    static constexpr unsigned retryMs = 1000;
    template <typename Sleep>
    void finishStop(const Sm8750RpmhIo &io, Sleep sleep) {
        for (unsigned i = 0; installed && i < 3; ++i) {
            sleep(10u);
            stop(io);
        }
    }

    // Only the departing worker and then the call itself may use this port.
    // No service, worker stack or PM callback is needed after the handoff.
    template <typename Port>
    void handoff(Port &port) const {
        if (installed) port.schedule(retryMs);
        else port.dispose();
    }

    template <typename Port>
    bool retryWithdrawal(const Sm8750RpmhIo &io, Port &port) {
        const bool done = stop(io);
        handoff(port);
        return done;
    }

private:
    [[clang::noinline]] int send(const Sm8750RpmhIo &io, bool apply) {
        if (!apply) return Sm8750RpmhCdspIcc(&io, nullptr, 0, &last);
        PianoCdspDdrWords words = {};
        if (piano_cdsp_ddr_active_words(&bcms, &words)) return Sm8750RpmhArgument;
        Sm8750RpmhRequest request = {};
        request.count = words.count;
        request.wait_mask = words.wait_mask;
        // Only ACV is a bit-mask BCM; SH0 and MC0 aggregate peak bandwidth across clients.
        uint32_t masks = 0;
        for (unsigned i = 0; i < words.count; ++i) {
            request.cmd[i] = {words.cmd[i].addr, words.cmd[i].data};
            if (words.cmd[i].addr == bcms.acv_addr) masks |= 1u << i;
        }
        return Sm8750RpmhCdspIcc(&io, &request, masks, &last);
    }
};
