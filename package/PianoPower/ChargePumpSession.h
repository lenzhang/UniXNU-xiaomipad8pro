// SPDX-License-Identifier: BSD-2-Clause-Patent
// UniXNU-piano: the SC8541 2:1 charge-pump (direct charging) session, a pure function of its inputs (charge/cp-sess).
//
// No I/O here. PianoPower's worker owns the pump (ChargePump.h: the driver, struct piano_cp_in / piano_cp_out) and the MiPPS
// engine (ChargeMipps.h). It calls piano_cp_decide() at least every 100 ms while a session runs (every codec cycle while idle),
// executes plan.out (START / STOP / SET_BUSOCP, the PPS word), and reports back what was taken.
//
// The buck policy (ChargePolicy.c) keeps every limit of its own. While the session holds the source (plan.owns_volt) the worker
// clears PIANO_CHG_SAFE_CP_OFF, so the strict buck session plans no voltage. The pump requests its buck limits through
// plan.out.buck_icl_ma and buck_fcc_ma. When a session ends it first stops the pump
// (STOP, then waits for CHG_EN to read clear), then hands the raised request back (plan.handback ->
// piano_charge_cp_handback()), and the buck session takes the source to vSafe5V through its barrier before anything
// is raised again.
//
// Behaviour and numbers: the stock Android / Ubuntu v1.4.0 pump session read as a specification (STACK.md §2.2, CP-SPEC.md);
// where the two differ, docs/drivers/charging-android-parity.md says which is used and why. One policy, no switch: it runs whenever
// piano_cp_start_gate() is open: a source with a PPS object, after idle verification and fresh source proof. A verified adapter gives up
// to 6000 mA, third-party PPS 4100 mA (CN Q64-68); a source without a PPS object stays on the buck.
#ifndef PIANO_CHARGE_PUMP_SESSION_H
#define PIANO_CHARGE_PUMP_SESSION_H
#include <stdint.h>
#include "ChargePump.h"
#include "ChargePolicy.h"
#include "ChargePumpRoute.h"
#ifdef __cplusplus
extern "C" {
#endif

/* What sets the battery current the session targets: the cells' voltage and temperature row, the source's power, stock's skin level, a
 * pack's own temperature row, one pack's 7 A, the limit for another maker's source. */
enum {PIANO_CPS_LIMIT_NONE = 0, PIANO_CPS_LIMIT_ROW, PIANO_CPS_LIMIT_SOURCE, PIANO_CPS_LIMIT_SKIN, PIANO_CPS_LIMIT_PACK_TEMP,
      PIANO_CPS_LIMIT_PACK, PIANO_CPS_LIMIT_THIRD, PIANO_CPS_LIMITS};

/* the source the pump runs from */
enum {PIANO_CPS_SRC_NONE = 0, PIANO_CPS_SRC_PPS = 1};

/* the session's states */
enum {
    PIANO_CPS_IDLE = 0,      /* not running; the gates are checked every call */
    PIANO_CPS_BUCK_HOLD,     /* the source is ours; waiting for the buck's reduced-current barrier */
    PIANO_CPS_SET_START,     /* the start voltage asked (PPS word); waiting for its ACK and the bus */
    PIANO_CPS_ENABLING,      /* START asked; waiting for CHG_EN to read set */
    PIANO_CPS_OPENING,       /* +40 mV steps until the pump carries 600 mA on the bus */
    PIANO_CPS_CC,            /* constant current, 500 ms steps */
    PIANO_CPS_CV,            /* constant voltage / taper, 500 ms steps */
    PIANO_CPS_STOPPING,      /* STOP asked; the source held until CHG_EN reads clear */
    PIANO_CPS_LATCHED,       /* a protection ended the pump on this attach (or the driver lost it): off until the next attach */
    PIANO_CPS_STATES
};

/* why a session ended (plan.exit_reason; also out.stop_reason) */
enum {
    PIANO_CPS_EXIT_NONE = 0, PIANO_CPS_EXIT_DETACH, PIANO_CPS_EXIT_SLEEP, PIANO_CPS_EXIT_HEALTH,
    PIANO_CPS_EXIT_GAUGE, PIANO_CPS_EXIT_TBAT, PIANO_CPS_EXIT_CONN, PIANO_CPS_EXIT_TAPER, PIANO_CPS_EXIT_CONTRACT,
    PIANO_CPS_EXIT_BUCK, PIANO_CPS_EXIT_LOAN,
    /* from here: faults (counted towards the latch) */
    PIANO_CPS_EXIT_FAULT_FIRST,
    PIANO_CPS_EXIT_PUMP_FAULT = PIANO_CPS_EXIT_FAULT_FIRST,   /* the driver reported a fault (plan.exit_faults) */
    PIANO_CPS_EXIT_TDIE, PIANO_CPS_EXIT_CELL_OCP, PIANO_CPS_EXIT_BUS_HIGH, PIANO_CPS_EXIT_WATCHDOG, PIANO_CPS_EXIT_OPEN_FAIL,
    PIANO_CPS_EXIT_ENABLE_FAIL, PIANO_CPS_EXIT_START_FAIL, PIANO_CPS_EXIT_ERRORS, PIANO_CPS_EXIT_STUCK, PIANO_CPS_EXIT_LOST,
    PIANO_CPS_EXIT_SAFETY, PIANO_CPS_EXIT_I2C, PIANO_CPS_EXIT_AUTH_LOST, PIANO_CPS_EXIT_IBAT_HIGH,
    PIANO_CPS_EXIT_STALL,        /* switching, and the bus carries next to nothing in CC (OPEN_IBUS_MA) */
    PIANO_CPS_EXIT_SOURCE_LOST,  /* the bus fell with the cable still in: the source reset or gave way */
    PIANO_CPS_EXIT_ENTRY_EXHAUSTED, /* the bus rose, and no request brought it into the pump's window */
    PIANO_CPS_EXIT_CELL_LOW,     /* the lower cell under PIANO_CPS_VBAT_MIN_MV */
    PIANO_CPS_EXIT_NO_TEMP,      /* no sensor of the battery's temperature is left (BatteryHeat.h) */
    PIANO_CPS_EXIT_REASONS
};

/* events of one call (plan.events) */
/* the first start gate that does not hold (PianoCpState.gate): why the pump does not run now */
enum {
    PIANO_CPS_GATE_OPEN = 0, PIANO_CPS_GATE_RUNNING, PIANO_CPS_GATE_LATCHED, PIANO_CPS_GATE_RETRY, PIANO_CPS_GATE_PUMP,
    PIANO_CPS_GATE_DETACHED, PIANO_CPS_GATE_SETTLE, PIANO_CPS_GATE_LOAN, PIANO_CPS_GATE_HEALTH, PIANO_CPS_GATE_SAFETY,
    PIANO_CPS_GATE_AUTH, PIANO_CPS_GATE_SOURCE, PIANO_CPS_GATE_PENDING, PIANO_CPS_GATE_GAUGES, PIANO_CPS_GATE_SOC,
    PIANO_CPS_GATE_CELL_VOLTS, PIANO_CPS_GATE_BATTERY_TEMP, PIANO_CPS_GATE_CONNECTOR, PIANO_CPS_GATE_DIE_TEMP,
    PIANO_CPS_GATE_CELL_CURRENT, PIANO_CPS_GATE_TARGET,
    PIANO_CPS_GATE_TAIL,         /* ended full: until a recharge (ChargePumpRoute.h) */
    PIANO_CPS_GATE_EXHAUSTED,    /* this source had its tries: until another APDO or attach */
    PIANO_CPS_GATE_RANGE,        /* the source's list was read, and none of its PPS ranges can start the pump */
    PIANO_CPS_GATE_NO_TEMP,      /* no sensor of the battery's temperature is left */
    PIANO_CPS_GATES
};

enum {
    PIANO_CPS_EV_START = 1u << 0, PIANO_CPS_EV_ENABLED = 1u << 1, PIANO_CPS_EV_OPENED = 1u << 2, PIANO_CPS_EV_CV = 1u << 3,
    PIANO_CPS_EV_EXIT = 1u << 4, PIANO_CPS_EV_HANDBACK = 1u << 5, PIANO_CPS_EV_LATCHED = 1u << 6, PIANO_CPS_EV_DERATE = 1u << 7,
    PIANO_CPS_EV_ERROR = 1u << 8, PIANO_CPS_EV_STUCK = 1u << 9, PIANO_CPS_EV_UNLATCHED = 1u << 10,
    PIANO_CPS_EV_UNCONFIRMED = 1u << 11,   /* charge/mipps2: a step up held: the previous one is not confirmed */
};

/* the system side of one call (the buck policy, the gauges, the source); piano_charge_cp_sys() fills it from ChargePolicy */
typedef struct {
    uint64_t now_ms;
    uint32_t attach_seq;     /* bumped per attach: a new attach clears the latch */
    uint32_t service_generation;
    uint8_t attached, physical_sink, awake, sleep_pending;
    uint8_t health_hold;     /* the 80/75 battery-health stop is in force */
    /* the source */
    uint8_t src_kind;        /* PIANO_CPS_SRC_* */
    uint32_t apdo_min_mv, apdo_max_mv, apdo_ma;   /* PPS: the APDO the session uses */
    uint32_t apdo_over_mv, apdo_over_ma;   /* another one that holds the session's voltage and reaches higher, at less current; 0: none */
    uint8_t contract_valid;  /* a validated contract now (ChargePolicy's strict contract) */
    uint8_t mca_ready, mca_entry, mca_blocked;  /* current scoped capability, 5 V admission, unresolved observation */
    uint8_t pps_offered;     /* the firmware's list holds a usable APDO (the worker's) */
    uint8_t pps_unfit;       /* an ordinary PD source whose ranges were read at 5 V, and none holds the start's voltage and current */
    uint8_t raised;          /* the buck's 9 V is up and confirmed */
    uint8_t raised_list;     /* ... from the firmware's list, with no decoded contract a session could start from */
    uint8_t mipps_cleanup_pending;   /* ChargeMipps.h: no voltage request while set */
    uint8_t verify_idle, pd_authenticated;
    uint8_t verify_busy;     /* VERIFY_PROCESS read as not 0: the firmware runs an exchange of its own (not: it was not read) */
    uint8_t pd_auth_failed, pd_auth_unavailable;  /* clean failure or no exchange, with fresh proof */
    /* the firmware's bus reading */
    uint8_t bus_valid;
    int32_t vbus_mv, ibus_ma;
    /* the buck as the firmware took it */
    uint32_t buck_icl_set_ma, buck_fcc_set_ma;
    uint8_t buck_pending;    /* an input or charge current write of the buck not answered yet */
    uint8_t buck_ibus_valid;
    int32_t buck_ibus_ma;
    uint8_t buck_readback;   /* confirmed input pause or resumed vote after the buck writes */
    uint8_t safety_stop;     /* a charging prohibition, or missing live safety evidence */
    uint8_t source_loan;     /* G3: a reverse-VBUS source loan is admitted or live: the pump stands down cleanly
                              * (a clean stop, never a fault strike or latch; restart only once the loan is gone) */
    /* the session's voltage requests as taken: the last PPS word acknowledged, a write in flight */
    uint32_t pps_taken_word;
    uint64_t pps_ack_ms, pps_bus_ms; /* exact ACK and the subsequent measured VBUS, on this attachment/service */
    uint8_t volt_pending;
    /* the gauges (both packs) */
    uint8_t gauges_valid, ffc_eligible, done, pack_temps_valid;
    int32_t soc_high_pct, pack_dc[2];
    int32_t soc_pct;         /* the two packs' charge weighted by capacity */
    int32_t vbat_max_mv, vbat_min_mv;
    int32_t ibat_a_ma, ibat_b_ma;   /* + = charging */
    uint8_t cells_valid;            /* vbat_min_mv and the two packs' currents read from the gauges (the worker's; the glue
                                     * cannot know them: without them no session starts and a running one ends) */
    int32_t t_cool_dc, t_warm_dc;   /* 0.1 degC */
    uint8_t no_temp;                /* no sensor is left that could say: these two are nothing */
    /* the connectors' thermistors: at least one reads. Stock's own over-heat rule on them, from this pass's reading (piano_contact_hot)
     * and as the policy holds it (piano_charge_cp_sys: contact_trip, in safety_stop); no other temperature of theirs limits the pump. */
    uint8_t conn_valid;
    uint8_t board_valid;     /* the board's own temperature, for the connector rule */
    int32_t board_mc;
    int32_t t_conn_dc;       /* the warmer, for the log */
    uint8_t skin_valid, display_dark;
    int16_t t_skin_dc;
} PianoCpSys;

/* the system's load beside the cells (W-558), in regulation steps of 0.7 s: what was given is held for the gauges' delay, and a load counts
 * once it lasted 10 s (when it ends, what was given for it goes into the cells for up to 4 s: that stays rare) */
#define PIANO_CPS_GAVE_STEPS 4
#define PIANO_CPS_LOAD_STEPS 14

typedef struct {
    uint8_t state;
    uint32_t attach_seq;
    uint8_t attach_known;
    uint8_t errors, total_errors, chip_errors, read_failure;
    uint8_t exit_reason;
    uint8_t input_only;              /* that end was a pump fault whose flags name the input alone */
    uint32_t exit_faults;
    uint64_t state_ms, next_ms, awake_since_ms, request_ms, stop_ms, walk_ms;
    uint8_t was_awake, tries, start_tries, start_sent, busocp_set;
    uint8_t rose, reenable, full, delivered;   /* this session: the bus rose, a stop before another enable, ended full, carried */
    uint64_t opened_ms;                        /* when this session began to carry current */
    PianoPumpRoute route;                      /* when the next session may start */
    int32_t fail_vbus_mv, fail_ibus_ma;        /* what the pump measured when the last session failed, */
    uint32_t fail_set_mv;                      /* and the voltage asked then */
    uint32_t req_mv, req_ma, req_word, prev_req_word, busocp_ma, initial_ibus_ma;
    uint8_t buck_step;
    uint32_t ibat_target_ma, ibus_target_ma, derate_ma;
    PianoChargeCpState curve;
    uint8_t gate;                    /* PIANO_CPS_GATE_*, as of the last call */
    uint32_t sessions, carried;      /* since boot: started, and those that carried current (OPENING passed) */
    uint16_t exits[PIANO_CPS_EXIT_REASONS];   /* how sessions ended since boot, by reason */
    uint64_t pps_sent_ms, pps_confirmed_ms;
    uint32_t active_attach, active_service;
    uint8_t active_src, mca_authority;
    uint8_t began_verified;  /* the authorization this session began with: only such a session has one to lose */
    uint64_t proof_ms;       /* the last call on which the source's proof (auth_finished) was complete */
    uint8_t taper_polls;     /* consecutive CV polls with the measured battery current under the taper end */
    uint8_t stall_polls;     /* consecutive CC polls with next to nothing on the bus */
    uint8_t cell_zone, cell_zone_valid, cold_fv;
    PianoSkinStage skin_stage;
    uint8_t parallel_done, share_end;   /* the buck's share is over for the session; steps in a row at the voltage that ends it */
    uint8_t share_next;      /* the share the pump is making room for (0: none), */
    uint64_t share_ms;       /* and when the last one was given */
    uint8_t limit;           /* PIANO_CPS_LIMIT_*: what sets ibat_target_ma now */
    uint32_t gave_ma[PIANO_CPS_GAVE_STEPS], short_ma[PIANO_CPS_LOAD_STEPS];   /* the last regulation steps, newest first: battery-side mA given, and of that not seen in the cells */
    uint32_t heat_ma;        /* the lowest limit a temperature sets now (skin, a pack's own row), in force or not */
    uint32_t load_ma;        /* the system's load the pump's target carries on top of the cells' (W-558) */
    uint64_t boost_ms, decrease_ms;
    uint8_t hot_hold;        /* 55 degC reached: no pump until below 53, as stock's charging stop */
    uint8_t warm_full;       /* the cells are at the warm row's 4060 mV: no pump until that row ends (below 46 degC) */
} PianoCpState;

typedef struct {
    struct piano_cp_out out;     /* ChargePump.h: the driver action, the bus OCP, the PPS word, the buck share */
    uint8_t state;
    uint8_t owns_volt;           /* the session holds the source: SAFE_CP_OFF clear, the buck plans no voltage */
    uint32_t pps_word;           /* with PIANO_CP_REQ_PPS: (mV / 20) << 16 | mA / 50 */
    uint32_t ibat_target_ma, ibus_target_ma;
    uint8_t handback;            /* the session ended: piano_charge_cp_handback(handback_word) this call */
    uint32_t handback_word;
    uint8_t exit_reason;
    uint32_t exit_faults;
    uint8_t sleep_ready;         /* the pump reads off and the session holds nothing */
    uint8_t latched;
    uint8_t mca_authority;       /* a confirmed MCA-backed PPS session currently holds the source */
    uint8_t reserve;             /* a retry is due and the list's 9 V stands in its way: the buck goes back to 5 V for it */
    uint32_t events;
} PianoCpPlan;

#define PIANO_CPS_SOC_ENTRY 91            /* stock / Ubuntu: SOC < 91 */
#define PIANO_CPS_VBAT_MIN_MV 3450        /* stock min_vbat */
#define PIANO_CPS_VBAT_START_MAX_MV 4550  /* stock max_vbat */
#define PIANO_CPS_TBAT_MIN 8              /* the coolest cell's zone from 8 degC (stock: enter >= 8, exit < 8) */
#define PIANO_CPS_TBAT_MAX 55             /* stock's end of charging; up to 48 degC at the full rows, from there the 4520 mA row */
#define PIANO_CPS_TBAT_RELEASE 53         /* ... and back below this, stock's own release */
#define PIANO_CPS_TDIE_START_MAX PIANO_CP_TDIE_START_MAX_C
#define PIANO_CPS_TDIE_DERATE 120         /* from 120 degC: -200 mA a poll, down to 1000 mA */
#define PIANO_CPS_TDIE_RELEASE 115        /* below: back a quarter as fast */
#define PIANO_CPS_TDIE_EXIT 125           /* stock die_temp_max */
/* One SC8541 charges with 8 A at most (Southchip's datasheet V1.0.2 and product page), 4 A on the bus. Stock's table says 12000 at the
 * cells for one pump (div_single_curr), but the PMIC carries the rest of it: the pump itself has 3915 mA at most there. */
#define PIANO_CPS_STAGE_IBUS_MA 4000u
#define PIANO_CPS_POWER_MW 67000u         /* stock max_power 67000 */
#define PIANO_CPS_IBAT_MAX_MA 12400u      /* stock ibat_max */
#define PIANO_CPS_CELL_OCP_MA 7000        /* CP-SPEC cell OCP 7000, one pack, absolute */
#define PIANO_CPS_CELL_FAULT_MA 9000      /* stock ocp_threshold 9 / 7 A: above it either pack, above 7 A pack B, ends the pump for the attach */
#define PIANO_CPS_TAPER_IBAT_MA 3000      /* the taper end: measured battery current under this ... */
#define PIANO_CPS_TAPER_POLLS 4           /* consecutive observations on the final row */
#define PIANO_CPS_REQ_MIN_MV 6000u
#define PIANO_CPS_REQ_MAX_MV 11000u       /* = BUSOVP (CP-SPEC 11000): the request never reaches the trip */
#define PIANO_CPS_APDO_MIN_MA 1500u
#define PIANO_CPS_WAKE_SETTLE_MS 3000u    /* awake this long before a session may start (and after every wake) */
#define PIANO_CPS_PPS_REFRESH_MS 4000u
#define PIANO_CPS_PPS_EXPIRE_MS 8000u
#define PIANO_CPS_PROOF_MS 8000u          /* an unverified session's proof may be missing this long (CpMcaObservation::kFreshMs) */
#define PIANO_CPS_ERRORS_MAX 11u          /* Ubuntu: total errors >= 11 end the session */
#define PIANO_CPS_I2C_ERRORS_MAX 5u       /* stock: this many chip failures end the pump for the attach */

uint32_t piano_cp_wired_limit(unsigned level);
void piano_cp_init(PianoCpState *s);
/* Round 2 × VBAT + 300 mV down to the PPS voltage step. */
static inline uint32_t piano_cp_start_mv(int32_t vbat_mv)
{
    if (vbat_mv <= 0 || vbat_mv > (int32_t)(PIANO_CPS_REQ_MAX_MV / 2)) return 0;
    return (2u * (uint32_t)vbat_mv + 300u) / 20u * 20u;
}
/* One call (see above). Repeat while plan.sleep_ready is 0 during a sleep. */
void piano_cp_decide(const PianoCpSys *sys, const struct piano_cp_in *drv, PianoCpState *s, PianoCpPlan *p);

/* A request above the session's own APDO is one in the other, at that one's current. */
static inline uint32_t piano_cp_apdo_ma(const PianoCpSys *y, uint32_t mv)
{
    return mv > y->apdo_max_mv && y->apdo_over_mv ? (y->apdo_over_ma < y->apdo_ma ? y->apdo_over_ma : y->apdo_ma) : y->apdo_ma;
}

static inline int piano_cp_apdo_covers(const PianoCpSys *y, uint32_t mv, uint32_t ma)
{
    const uint32_t top = y->apdo_over_mv > y->apdo_max_mv ? y->apdo_over_mv : y->apdo_max_mv;
    return mv >= y->apdo_min_mv && mv <= top && ma <= piano_cp_apdo_ma(y, mv);
}

/* The gate an idle session stands at now (no state change). */
int piano_cp_start_gate(const PianoCpSys *sys, const struct piano_cp_in *drv, const PianoCpState *st);
/* Whether the buck leaves this 5 V to the pump: it would start now, or, for a short time after the authentication, only an observation
 * on its way is missing. The buck's 9 V would end the chance: the pump starts from 5 V (or a 9 V contract it can read). */
#define PIANO_CPS_FIRST_HOLD_MS 15000u
int piano_cp_goes_first(int gate, uint64_t since_auth_ms);
/* Idle, with the next session not due on this attach yet (or no more): the buck need not wait for it. */
static inline int piano_cp_waits(const PianoCpState *s) {return pump_route_waits(&s->route);}
/* The firmware writes the session may ever make: a PPS word 6000-11000 mV (20 mV steps) at 1000-6000 mA (50 mA steps). */
int piano_cp_write_allowed(uint32_t property, uint32_t value, uint8_t bytes);
/* The battery current the session targets: the voltage table of the profile in force (normal, FFC, cold, cool, warm), stock's skin
 * rows, and the source: twice min(APDO, the budget 6000 verified-and-re-read-after-the-start / 5000 awaiting re-read / 4100 third-party) within 67 W. */
uint32_t piano_cp_ibat_target(const PianoCpSys *sys, const struct piano_cp_in *drv, PianoCpState *s, int running, uint32_t vbus_mv);
const char *piano_cp_limit_name(int limit);
const char *piano_cp_state_name(int state);
const char *piano_cp_exit_name(int reason);
const char *piano_cp_gate_name(int gate);

/* ---- the buck side (ChargePolicy.c): the glue, host-tested with the policy ---- */
/* The system side of a call from the buck policy's input and state (contract, source APDO covering the pump's range, the buck as
 * taken, the gauges, the connectors, the health hold; the latch's attach count is the caller's). */
void piano_charge_cp_sys(const PianoChargeConfig *c, const PianoChargeInput *in, const PianoChargeState *s, PianoCpSys *sys);
/* The session ended and the pump reads off: the request it left in force is recorded as taken, so the strict buck session's own
 * withdrawal (the reduced-current barrier, then vSafe5V or 5 V QC) runs before anything is raised again. */
void piano_charge_cp_handback(PianoChargeState *s, uint32_t word, uint64_t now);

#ifdef __cplusplus
}
#endif
#endif
