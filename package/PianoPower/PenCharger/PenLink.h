// SPDX-License-Identifier: BSD-2-Clause-Patent
// The link between PianoPower (sole owner of the charger firmware's channel and of the SC8541) and PianoPenCharger (the
// SC96231 pen transmitter).
// Origin: yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4 drivers/soc/power/PenLink.h.
// Changed: the request is the rail on or off. Piano's boost takes an enable and a stepped voltage as MCA properties (PianoMca)
// and needs the SC8541's gate, so one request is the whole sequence of PenSupply.h and not one GLINK message; the donor's
// hboost codes, message codec and reply timeout are not here (the codec has its own). A request taken over by a newer one
// ends as Superseded; a request the channel cannot take stays queued in the codec, so there is no SendFailed. `ready` also says that no wired source or USB loan holds the port.
#pragma once
#include <stdint.h>

namespace pianopen {

enum class SupplyStatus : uint8_t {
    None,
    Ok,
    Refused,      // the firmware or the SC8541 said no
    NotReady,     // the rail cannot be had now: `ready` says when to ask again
    TimedOut,
    Superseded,
};

struct SupplyState {
    bool ready;             // the charger firmware is up and nothing else holds the port
    uint32_t pd;            // the codec's link generation (moves on a charger_pd restart)
    uint32_t doneSeq;       // the last completed request (0: none)
    bool doneOn;            // what it asked for
    SupplyStatus status;    // its outcome
    int32_t error;          // the firmware's or codec's code when it failed
};

// One request at a time, in order; of those waiting only the newest counts.
struct PenLinkBridge {
    struct Action {
        bool start, on;     // take up this request
        uint32_t seq;
        bool superseded;    // the one in progress has a successor
        bool notify;
    };

    bool ready = false;
    uint32_t pd = 0;
    uint32_t reqSeq = 0, sentSeq = 0;
    bool reqOn = false;
    bool inFlight = false, inFlightOn = false;
    uint32_t inFlightSeq = 0;
    uint32_t doneSeq = 0;
    bool doneOn = false;
    SupplyStatus status = SupplyStatus::None;
    int32_t error = 0;

    uint32_t submit(bool on)
    {
        if (++reqSeq == 0) ++reqSeq;
        reqOn = on;
        return reqSeq;
    }

    SupplyState snapshot() const { return {ready, pd, doneSeq, doneOn, status, error}; }

    // True: the pen driver has something new to see.
    bool onReset(uint32_t newPd, bool newReady)
    {
        const bool pdChanged = pd != newPd;
        const bool lost = pdChanged || (ready && !newReady);
        const bool staleQueued = pdChanged && reqSeq != sentSeq;
        const bool changed = ready != newReady || pdChanged;
        ready = newReady;
        pd = newPd;
        // Only a request for the rail ends with the link. Taking it down goes on (PenSupply): its end is still owed.
        if (inFlight && inFlightOn && lost) finish(SupplyStatus::NotReady, 0);
        if (staleQueued) {
            sentSeq = reqSeq;
            done(reqSeq, reqOn, SupplyStatus::NotReady, 0);
        }
        return changed;
    }

    Action nextAction()
    {
        Action act = {};
        if (inFlight) {
            act.superseded = reqSeq != sentSeq;
            return act;
        }
        if (reqSeq == sentSeq) return act;
        sentSeq = reqSeq;
        if (reqOn && !ready) {
            done(reqSeq, reqOn, SupplyStatus::NotReady, 0);
            act.notify = true;
            return act;
        }
        inFlight = true;
        inFlightSeq = reqSeq;
        inFlightOn = reqOn;
        act.start = true;
        act.on = reqOn;
        act.seq = reqSeq;
        return act;
    }

    // The request in progress ends. False: none is (the link was reset under it).
    bool finish(SupplyStatus s, int32_t code)
    {
        if (!inFlight) return false;
        inFlight = false;
        done(inFlightSeq, inFlightOn, s, code);
        return true;
    }

private:
    void done(uint32_t seq, bool on, SupplyStatus s, int32_t code)
    {
        doneSeq = seq;
        doneOn = on;
        status = s;
        error = code;
    }
};

}  // namespace pianopen

extern "C" {
// Registers the pen charger's wake callback (never called with the link's lock held). May attach before PianoPower starts.
bool piano_power_pen_attach(void (*wake)(void *ctx), void *ctx);
// Withdraws it; on return no wake call runs or follows.
void piano_power_pen_detach(void);
// Asks for the rail on or off. The request's sequence (> 0), or 0 before PianoPower starts.
uint32_t piano_power_pen_supply_request(bool on);
// Readiness, link generation and the outcome of the last completed request.
void piano_power_pen_supply_state(pianopen::SupplyState *out);
}
