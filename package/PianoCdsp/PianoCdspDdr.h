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

    template <typename Port, typename Service>
    bool acknowledge(uint64_t deadline, Port &port, Service &service) {
        const bool done = waitUntil(deadline, port);
        service.acknowledgeSetPowerState();
        return done;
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
    int send(const Sm8750RpmhIo &io, bool apply) {
        if (!apply) return Sm8750RpmhCdspIcc(&io, nullptr, 0, &last);
        PianoCdspDdrWords words = {};
        if (piano_cdsp_ddr_active_words(&bcms, &words)) return Sm8750RpmhArgument;
        Sm8750RpmhRequest request = {};
        request.count = words.count;
        request.wait_mask = words.wait_mask;
        uint32_t masks = 0;
        for (unsigned i = 0; i < words.count; ++i) {
            request.cmd[i] = {words.cmd[i].addr, words.cmd[i].data};
            if (words.cmd[i].addr == bcms.acv_addr) masks |= 1u << i;
        }
        return Sm8750RpmhCdspIcc(&io, &request, masks, &last);
    }
};
