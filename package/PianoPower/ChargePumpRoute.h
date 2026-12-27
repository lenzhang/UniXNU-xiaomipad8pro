// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: yzddmr6/onepluspad-2pro-macos@8ba1bacd308cd8c9f370867ffa0f331450a854c4
//   drivers/soc/power/ChargeSupply.h (RetrySlots, PumpRoute) and drivers/soc/power/ChargeModel.h (pumpRoute, pumpResult,
//   startTail, supervise), BSD-2-Clause-Patent: when a pump session may follow the last one on this attachment.
// Adapted to C and to Piano: PPS only (no SUPERVOOC), the raised contract is ChargePolicy's 9 V, and a session may start from it
// when it is decoded, so only the firmware-list 9 V is taken down for a retry. The values are the donor's unless marked.
//
// A session that failed hands the input to the fixed contract and comes back from it: 30, 120 and 480 s after it became stable,
// without a quota once the pump delivered on this attachment. A session that ended full waits for a recharge; one that a hot
// battery ended waits until it has cooled. A withdrawal (sleep, the health limit, a source loan) is none of these.
#ifndef PIANO_CHARGE_PUMP_ROUTE_H
#define PIANO_CHARGE_PUMP_ROUTE_H
#include <stdint.h>

#define PUMP_ROUTE_FIRST_MS 30000u      /* RetrySlots::firstMs */
#define PUMP_ROUTE_ATTEMPTS 3u          /* retries without a delivery */
#define PUMP_ROUTE_RAISE_MS 15000u      /* Supply::fixed9.riseMs: a contract not up by then is not coming; the slots run without it */
#define PUMP_ROUTE_RESERVE_MS 15000u    /* PumpRoute::reserveMs: a retry from the list's 9 V waits this long for 5 V */
#define PUMP_ROUTE_DELIVER_MA 300       /* PumpSession.h kPpsMinIbusMa: the pump measured this much on the bus */
#define PUMP_ROUTE_COOLED_DC 400        /* PumpRoute::cooledTemp: not at 43 C, full current alone lifts the reading by 4 C */
#define PUMP_ROUTE_RECHARGE_PCT 3       /* Piano: the stock recharge starts at 97 %, three points under full */

typedef struct {
    uint8_t delivered, attempts, recovery;   /* RetrySlots */
    uint8_t stable_seen;
    uint8_t fell_back;       /* the last session failed: the fixed contract goes first */
    uint8_t reserved;        /* a slot was taken: a session may start; the list's 9 V is taken down for it */
    uint8_t exhausted;       /* the walk could not bring this source into the pump's window */
    uint8_t tail;            /* the last session ended full: the buck finishes, until a recharge */
    int32_t tail_soc;        /* the highest charge seen since */
    uint32_t source[3];      /* the APDO the last session ran on: its minimum, maximum and current */
    uint64_t next_ms, ended_ms, stable_ms, reserve_ms;
} PianoPumpRoute;

static inline void pump_route_delivered(PianoPumpRoute *r, uint64_t now)
{
    r->delivered = 1;
    r->recovery = 0;
    r->next_ms = now + PUMP_ROUTE_FIRST_MS;
}

/* RetrySlots::take */
static inline int pump_route_take(PianoPumpRoute *r, uint64_t now)
{
    static const uint32_t slots[] = {30000, 120000, 480000};
    if (r->delivered) {
        if (now < r->next_ms) return 0;
        r->next_ms = now + slots[r->recovery];
        if (r->recovery + 1u < sizeof slots / sizeof slots[0]) r->recovery++;
        return 1;
    }
    if (r->attempts >= PUMP_ROUTE_ATTEMPTS) return 0;
    if (now < (r->attempts ? r->next_ms : r->stable_ms + slots[0])) return 0;
    const unsigned at = r->attempts++;
    if (r->attempts < PUMP_ROUTE_ATTEMPTS) r->next_ms = now + slots[at + 1] - slots[at];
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
    r->fell_back = 1;
    r->reserved = 0;
    r->ended_ms = now;
}

/* erhai_pps_available: another APDO or grant is another chance. */
static inline void pump_route_source(PianoPumpRoute *r, const uint32_t source[3])
{
    if (!r->fell_back || (r->source[0] == source[0] && r->source[1] == source[1] && r->source[2] == source[2])) return;
    for (unsigned i = 0; i < 3; ++i) r->source[i] = source[i];
    r->exhausted = r->attempts = r->stable_seen = 0;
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

/* The slots run while the fixed contract is up, or once it had its time to come. ready: nothing but the source's voltage keeps a
 * session from starting now, so a slot is not spent on a closed gate. */
static inline void pump_route_service(PianoPumpRoute *r, uint64_t now, int raised, int ready)
{
    if (r->reserved && now >= r->reserve_ms) r->reserved = 0;
    if (!r->fell_back || r->reserved || r->exhausted || r->tail) return;
    if (!raised && now < r->ended_ms + PUMP_ROUTE_RAISE_MS) return;
    if (!r->stable_seen) {r->stable_seen = 1; r->stable_ms = now;}
    if (ready && pump_route_take(r, now)) {
        r->reserved = 1;
        r->reserve_ms = now + PUMP_ROUTE_RESERVE_MS;
    }
}

static inline int pump_route_spent(const PianoPumpRoute *r)
{
    return r->exhausted || (r->fell_back && !r->reserved && !r->delivered && r->attempts >= PUMP_ROUTE_ATTEMPTS);
}

static inline int pump_route_waits(const PianoPumpRoute *r)
{
    return r->tail || r->exhausted || (r->fell_back && !r->reserved);
}
#endif
