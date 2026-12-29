// SPDX-License-Identifier: BSD-2-Clause-Patent
// CDSP thread only. The shared DRV-2 voter owns the baseline and any transaction still in flight.
#pragma once
#include "PianoCdspPlan.h"
#include "Sm8750Rpmh.h"

struct PianoCdspDdr {
    PianoCdspDdrBcms bcms;
    int installed, hot;
    uint32_t votes, releases, errors;
    Sm8750RpmhResult last;

    int tick(const Sm8750RpmhIo &io, unsigned clients, bool suspended, int32_t milli, bool valid) {
        hot = piano_cdsp_ddr_hot(hot, milli, valid);
        const int action = piano_cdsp_ddr_action(installed, clients, suspended, hot, valid);
        if (action == PIANO_CDSP_DDR_NOTHING) return 0;
        const int rc = send(io, action == PIANO_CDSP_DDR_APPLY);
        installed = piano_cdsp_ddr_commit(installed, action, !rc);
        if (rc) ++errors;
        else if (action == PIANO_CDSP_DDR_APPLY) ++votes;
        else ++releases;
        return rc;
    }

    bool stop(const Sm8750RpmhIo &io) {
        if (tick(io, 0, true, 0, false)) return false;
        bcms.valid = 0;
        return true;
    }

    // Called after the first stop attempt and PAS shutdown. The worker owns the vote
    // through service stop too. Publish down (allowing an implied PM ack) only after
    // any late apply has been reaped and its withdrawal confirmed.
    template <typename Sleep>
    void finishStop(const Sm8750RpmhIo &io, volatile uint32_t &up, Sleep sleep) {
        unsigned quick = 3;
        while (installed) {
            sleep(quick ? 10u : 1000u);
            if (quick) --quick;
            stop(io);
        }
        __atomic_store_n(&up, 0u, __ATOMIC_RELEASE);
    }

    // Both the active and parked worker paths consume an outstanding PM request here.
    bool takePowerAck(volatile uint32_t &pending) const {
        return !installed && __atomic_exchange_n(&pending, 0u, __ATOMIC_ACQ_REL);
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
