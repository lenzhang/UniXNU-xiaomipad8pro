// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: yzddmr6/onepluspad-2pro-macos@8ba1bacd308cd8c9f370867ffa0f331450a854c4
//   drivers/soc/power/ChargeSupply.h (RetrySlots, PumpRoute) and drivers/soc/power/ChargeModel.h (pumpRoute, pumpResult,
//   startTail, supervise), BSD-2-Clause-Patent: when a pump session may follow the last one on this attachment.
// Adapted to C and to Piano: PPS only (no SUPERVOOC), the raised contract is ChargePolicy's 9 V, and a session may start from it
// when it is decoded, so only the firmware-list 9 V is taken down for a retry. The values are the donor's unless marked.
//
// A session that failed is tried again at once, as stock and the Linux port do on their next pass (xiaomi_mca.c: no timer in the
// failure budget). Only after PUMP_ROUTE_QUICK short sessions in a row does the fixed contract take the input. On a source that has
// carried the pump the next try comes 30 s later, and every 480 s only once eight in a row carried nothing (the donor waits 30, 120, 480
// s there too; the Linux port has no timer and ends at eleven failures, Android has none, W-526). On one that never has, the pump comes back from the
// fixed contract 30, 120 and then every 480 s after it became stable: at 9 V a source the pump cannot use charges faster than at the
// 5 V the tries need. Those tries end at the Linux port's budget of eleven for the attachment. A session that ended full waits for a recharge. A withdrawal (sleep, the health limit, a source loan) and a battery
// outside its temperature row are none of these: the gate itself opens again.
#ifndef PIANO_CHARGE_PUMP_ROUTE_H
#define PIANO_CHARGE_PUMP_ROUTE_H
#include <stdint.h>

#define PUMP_ROUTE_FIRST_MS 30000u      /* RetrySlots::firstMs */
#define PUMP_ROUTE_QUICK 3u             /* Piano: sessions in a row that may fail before the fixed contract goes first */
#define PUMP_ROUTE_ATTEMPTS 8u          /* and the slots after them without a delivery: 11 tries, the Linux port's total budget */
#define PUMP_ROUTE_STEADY_MS 60000u     /* Piano: a session that ran this long starts the quick tries over */
#define PUMP_ROUTE_RAISE_MS 15000u      /* Supply::fixed9.riseMs: a contract not up by then is not coming; the slots run without it */
#define PUMP_ROUTE_RESERVE_MS 15000u    /* PumpRoute::reserveMs: a retry from the list's 9 V waits this long for 5 V */
#define PUMP_ROUTE_UNREAD_MS 10000u     /* Piano: a 9 V whose request is not read back by then (the policy's HV_FIXED_MORE_MS) will not be */
#define PUMP_ROUTE_DELIVER_MA 300       /* PumpSession.h kPpsMinIbusMa: the pump measured this much on the bus */
#define PUMP_ROUTE_RECHARGE_PCT 3       /* Piano: the stock recharge starts at 97 %, three points under full */

typedef struct {
    uint8_t delivered, attempts, recovery;   /* RetrySlots; recovery: tries since the pump last carried current */
    uint8_t stable_seen;
    uint8_t fell_back;       /* the last session failed: the fixed contract goes first */
    uint8_t reserved;        /* a slot was taken: a session may start; the list's 9 V is taken down for it */
    uint8_t quick;           /* failed sessions in a row */
    uint8_t tail;            /* the last session ended full: the buck finishes, until a recharge */
    int32_t tail_soc;        /* the highest charge seen since */
    uint32_t source[3];      /* the APDO the last session ran on: its minimum, maximum and current */
    uint64_t next_ms, ended_ms, stable_ms, reserve_ms;
    uint64_t unread_ms;      /* since when nothing but the unread 9 V keeps a first session from starting; 0: something else, or nothing */
} PianoPumpRoute;

/* Called on every pass on which the pump carries PUMP_ROUTE_DELIVER_MA or more, however short the session: the next slot is 30 s after the
 * last such pass, and the count of tries that carried nothing starts again at zero. So a pump that carries and fails within seconds is
 * tried every 30 s for as long as the source stays. steady: the session has run PUMP_ROUTE_STEADY_MS; only then are the
 * PUMP_ROUTE_QUICK tries at once given back. */
static inline void pump_route_delivered(PianoPumpRoute *r, uint64_t now, int steady)
{
    r->delivered = 1;
    r->recovery = 0;
    if (steady) r->quick = 0;
    r->next_ms = now + PUMP_ROUTE_FIRST_MS;
}

/* RetrySlots::take */
static inline int pump_route_take(PianoPumpRoute *r, uint64_t now)
{
    static const uint32_t slots[] = {PUMP_ROUTE_FIRST_MS, 120000, 480000};
    const unsigned last = sizeof slots / sizeof slots[0] - 1u;
    if (r->delivered) {
        if (now < r->next_ms) return 0;
        if (r->recovery < PUMP_ROUTE_ATTEMPTS) r->recovery++;
        r->next_ms = now + (r->recovery < PUMP_ROUTE_ATTEMPTS ? PUMP_ROUTE_FIRST_MS : slots[last]);
        return 1;
    }
    if (r->attempts >= PUMP_ROUTE_ATTEMPTS) return 0;
    if (now < (r->attempts ? r->next_ms : r->stable_ms + slots[0])) return 0;
    const unsigned at = r->attempts++;
    r->next_ms = now + (at < last ? slots[at + 1] - slots[at] : slots[last]);
    return 1;
}

/* A session opens: what it answers for from now on. */
static inline void pump_route_open(PianoPumpRoute *r, const uint32_t source[3])
{
    r->fell_back = r->reserved = 0;
    for (unsigned i = 0; i < 3; ++i) r->source[i] = source[i];
}

static inline void pump_route_failed(PianoPumpRoute *r, uint64_t now)
{
    if (r->quick < 255) r->quick++;
    r->fell_back = r->quick >= PUMP_ROUTE_QUICK;
    r->reserved = 0;
    r->ended_ms = now;
}

/* erhai_pps_available: another APDO or grant is another chance. */
static inline void pump_route_source(PianoPumpRoute *r, const uint32_t source[3])
{
    if (!r->fell_back || (r->source[0] == source[0] && r->source[1] == source[1] && r->source[2] == source[2])) return;
    for (unsigned i = 0; i < 3; ++i) r->source[i] = source[i];
    r->attempts = r->stable_seen = 0;
}

static inline void pump_route_full(PianoPumpRoute *r, int32_t soc_pct)
{
    r->tail = 1;
    r->fell_back = r->reserved = 0;
    r->tail_soc = soc_pct;
}

/* A recharge ends the tail and brings the pump back at once. */
static inline void pump_route_charge(PianoPumpRoute *r, int32_t soc_pct)
{
    if (!r->tail || soc_pct < 0) return;
    if (soc_pct > r->tail_soc) r->tail_soc = soc_pct;
    if (soc_pct <= r->tail_soc - PUMP_ROUTE_RECHARGE_PCT) r->tail = 0;
}

/* The buck took its 9 V while a gate of the pump was closed, and the request for it cannot be read: no session can start from there, and
 * until 2027-01-02 only one that had failed brought the source back to 5 V. So the pump never ran on that attachment (W-633, GitHub #40).
 * It counts as a source given to the fixed contract, with its first slot due now; the others follow as after a failure. */
static inline void pump_route_unread(PianoPumpRoute *r, uint64_t now, int down)
{
    if (r->fell_back || r->tail || !down) {r->unread_ms = 0; return;}
    if (!r->unread_ms) r->unread_ms = now;
    if (now < r->unread_ms + PUMP_ROUTE_UNREAD_MS) return;
    r->unread_ms = 0;
    r->fell_back = r->stable_seen = 1;
    r->ended_ms = now;
    r->stable_ms = now - PUMP_ROUTE_FIRST_MS;
}

/* The slots run while the fixed contract is up, or once it had its time to come. ready: nothing but the source's voltage keeps a
 * session from starting now, so a slot is not spent on a closed gate. */
static inline void pump_route_service(PianoPumpRoute *r, uint64_t now, int raised, int ready)
{
    if (r->reserved && now >= r->reserve_ms) r->reserved = 0;
    if (!r->fell_back || r->reserved || r->tail) return;
    if (!raised && now < r->ended_ms + PUMP_ROUTE_RAISE_MS) return;
    if (!r->stable_seen) {r->stable_seen = 1; r->stable_ms = now;}
    if (ready && pump_route_take(r, now)) {
        r->reserved = 1;
        r->reserve_ms = now + PUMP_ROUTE_RESERVE_MS;
    }
}

static inline int pump_route_spent(const PianoPumpRoute *r)
{
    return r->fell_back && !r->reserved && !r->delivered && r->attempts >= PUMP_ROUTE_ATTEMPTS;
}

static inline int pump_route_waits(const PianoPumpRoute *r)
{
    return r->tail || (r->fell_back && !r->reserved);
}
#endif
