// SPDX-License-Identifier: BSD-2-Clause-Patent
// UniXNU-piano: the SC8541 charge-pump session (ChargePumpSession.h). Pure C: no I/O, no allocation, no clock but sys->now_ms.
#include "ChargePumpSession.h"
#include "gpl-2.0-only/PumpWalk.h"

static void zero(void *p, unsigned n) {uint8_t *b = (uint8_t *)p; while (n--) *b++ = 0;}
static uint32_t umin(uint32_t a, uint32_t b) {return a < b ? a : b;}
static uint32_t umax(uint32_t a, uint32_t b) {return a > b ? a : b;}
static int32_t iabs(int32_t v) {return v < 0 ? -v : v;}
static int32_t dc_floor(int32_t dc) {return dc >= 0 ? dc / 10 : -((-dc + 9) / 10);}
static int32_t dc_ceil(int32_t dc) {return dc >= 0 ? (dc + 9) / 10 : -(-dc / 10);}

#define BUCK_HOLD_MS 20000u        /* the buck's barrier taken within this, else the session gives up (no fault) */
#define START_TIMEOUT_MS 3000u     /* the start voltage: acknowledged and measured within this of the request */
#define START_TRIES 2u
#define ENABLE_TIMEOUT_MS 1000u    /* CHG_EN reads set within this of START (the CHG_EN latency) */
#define THIRD_MARGIN_MA 200u       /* stock keeps a charger that is not Xiaomi's this much under its row, at the cells (0x6a2c) */
#define BUCK_PAUSE_TIMEOUT_MS 3000u
#define OPEN_FIRST_MS 300u         /* the first opening step 300 ms after the enable, */
#define OPEN_STEP_MS 200u          /* then every 200 ms, */
#define OPEN_STEP_MV 40u           /* +40 mV each, */
#define OPEN_TRIES 10u             /* at most 10, */
#define OPEN_IBUS_MA 600           /* until the pump carries this on the bus */
#define CC_MS 700u                 /* PPS constant current, X5706-5712 */
#define STALL_POLLS 10u            /* CC with less than OPEN_IBUS_MA on the bus this many polls in a row: the current does not rise */
#define STALL_TARGET_MA 1000u      /* ... while at least this is wanted there */
#define CV_MS 500u
#define REG_STEP_MV 20u
#define SHARE_END_STEPS 3u
#define REG_DOWN_MAX_MV 200u
#define REG_IBUS_PER_STEP_MA 140   /* ~140 mA per 20 mV */
#define REG_BAND_BELOW_MA REG_IBUS_PER_STEP_MA   /* a step up once it fits under the target (stock: from 100 mA, and back down after it) */
#define IBAT_HEADROOM_MA 200       /* and the cells are this much under theirs: stock's div_delta_ibat */
#define VBUS_STAGE_MARGIN_MV 1200  /* the pump's bus at most 2 x VBAT + 1200 at the stage */
#define VBUS_REQ_MARGIN_MV 2000    /* the request at most 2 x VBAT + 2000; the pump's bus above that: a fault */
#define START_BUS_BELOW_MV 200     /* the bus at the start: this much under the request at most (donor kPpsEntryWindowMv; lower
                                    * than that and the ten opening steps do not reach the pump), */
#define START_BUS_ABOVE_MV 300     /* or this much over */
#define VOLT_PENDING_MS 2000u      /* a voltage request not answered within this counts as an error */
#define STOP_STUCK_MS 2000u        /* CHG_EN still set this long after STOP: stuck (the driver's guard stops again) */
#define STOP_RESEND_MS 500u
#define PIANO_CPS_INPUT_LOST_MV 4000   /* the pump's VBUS below this: no source (a detach seen on the pump's own ADC) */
#define CV_ENTER_MV 40             /* CV from this far below the session's voltage limit */
#define CV_HOLD_MV 13
#define DERATE_STEP_MA 200u
#define DERATE_FLOOR_MA 1000u
#define DERATE_BACK_MA 50u         /* a quarter as fast */
#define BUSOCP_MARGIN_MA 1000u
#define BUSOCP_STEP_MA 250u        /* reprogram when the wanted value moves by at least one register step */

/* The CV limit of the profile in force: below the cells' own float for it (cell_fv_mv), so the buck finishes the charge. */
static int32_t cv_mv(const PianoCpState *s)
{
    if (s->curve.profile == PIANO_CHG_CP_WARM) return 4053;
    if (s->curve.profile == PIANO_CHG_CP_COLD || s->curve.profile == PIANO_CHG_CP_COOL) return s->cold_fv ? 4493 : 4473;
    return s->curve.profile == PIANO_CHG_CP_FFC ? 4540 : 4473;
}

static void sample_cell_zone(const PianoCpSys *y, PianoCpState *s)
{
    if (!y->gauges_valid || !y->cells_valid || y->no_temp) return;
    static const uint8_t edges[] = {8, 13, 18};
    uint8_t zone = 0;
    for (unsigned i = 0; i < sizeof edges; ++i) {
        const int edge = edges[i];
        if (y->t_cool_dc < 10 * edge + (s->cell_zone_valid && s->cell_zone < edge ? 20 : 0)) break;
        zone = edges[i];
    }
    if (!s->cell_zone_valid || y->t_warm_dc >= 180 || dc_floor(y->t_warm_dc) <= 16)
        s->cold_fv = y->t_warm_dc < 180;
    s->cell_zone = zone;
    s->cell_zone_valid = 1;
}

uint32_t piano_cp_wired_limit(unsigned level)
{
    /* Level zero removes the thermal vote. Nonzero levels index the captured
     * wired_thermal DIV2 column starting at row zero. */
    static const uint16_t ma[] = {PIANO_CPS_IBAT_MAX_MA, 10500, 9000, 8000, 7000, 6200, 5500, 5000,
                                  4400, 3600, 3000, 2500, 2000, 1500, 1000, 700};
    return level < sizeof ma / sizeof ma[0] ? ma[level] : 0;
}

/* The temperatures with a memory of their own: stock's skin rows, stock's stop at 55 degC until below 53, and the warm row's 4060 mV
 * (D3496, X: the warm row ends below 46). */
static void sample_heat(const PianoCpSys *y, PianoCpState *s)
{
    piano_skin_level(&s->skin_stage, y->skin_valid, y->t_skin_dc, y->display_dark);
    if (!y->gauges_valid || !y->cells_valid || y->no_temp) return;
    if (y->t_warm_dc >= 10 * PIANO_CPS_TBAT_MAX) s->hot_hold = 1;
    else if (y->t_warm_dc < 10 * PIANO_CPS_TBAT_RELEASE) s->hot_hold = 0;
    if (y->t_warm_dc < 460) s->warm_full = 0;
}

static uint32_t thermal_limit(const PianoCpSys *y, const PianoCpState *s)
{
    PianoSkinStage stage = s->skin_stage;
    return piano_cp_wired_limit(piano_skin_level(&stage, 0, 0, y->display_dark));
}

void piano_cp_init(PianoCpState *s)
{
    zero(s, sizeof *s);
    s->derate_ma = PIANO_CPS_IBAT_MAX_MA;
}

static const char *const kStates[PIANO_CPS_STATES] = {
    "idle", "buck-hold", "set-start", "enabling", "opening", "cc", "cv", "stopping", "latched"};
const char *piano_cp_state_name(int state) {return state >= 0 && state < PIANO_CPS_STATES ? kStates[state] : "?";}

static const char *const kExits[PIANO_CPS_EXIT_REASONS] = {
    "none", "detach", "sleep", "health", "gauge", "tbat", "connector", "taper", "contract", "buck", "loan",
    "pump-fault", "tdie", "cell-ocp", "bus-high", "watchdog", "open-fail", "enable-fail", "start-fail", "errors", "stuck", "lost", "safety", "i2c", "auth-lost", "ibat-high", "stall",
    "source-lost", "entry-exhausted", "cell-low", "no-battery-temp"};
const char *piano_cp_exit_name(int reason) {return reason >= 0 && reason < PIANO_CPS_EXIT_REASONS ? kExits[reason] : "?";}

static const char *const kLimits[PIANO_CPS_LIMITS] = {"none", "row", "source", "skin", "pack-temp", "pack", "third"};
const char *piano_cp_limit_name(int limit) {return limit >= 0 && limit < PIANO_CPS_LIMITS ? kLimits[limit] : "?";}

static const char *const kGates[PIANO_CPS_GATES] = {
    "open", "running", "latched", "retry", "pump", "detached", "settle", "loan", "health", "safety", "auth", "source", "pending",
    "gauges", "soc", "cell-volts", "battery-temp", "connector", "die-temp", "cell-current", "target",
    "tail", "exhausted", "range", "no-battery-temp"};
const char *piano_cp_gate_name(int gate) {return gate >= 0 && gate < PIANO_CPS_GATES ? kGates[gate] : "?";}

static int in_session(int state) {return state >= PIANO_CPS_BUCK_HOLD && state <= PIANO_CPS_CV;}
static uint32_t make_word(uint32_t mv, uint32_t ma) {return (mv / 20u) << 16 | (ma / 50u);}

static int adc_has(const struct piano_cp_in *d, int ch) {return (int)((d->adc.valid >> ch) & 1u);}
/* A skipped exchange is explicit. A missing or stale result alone cannot
 * authorize anything, even when the firmware retains PD_VERIFIED. */
static int auth_finished(const PianoCpSys *y, const struct piano_cp_in *d)
{
    return y->verify_idle && d->mipps_done && (d->mipps_verified ? y->pd_authenticated :
                                              y->pd_auth_failed || y->pd_auth_unavailable);
}

/* A session that began without a verified adapter has no authorization to lose: its ceiling is the third-party 4.1 A all the time. Its
 * proof is a set of readings, and any of them can be missing for a moment: a connector change a few seconds after a voltage
 * request empties the UCSI status until the next one answers (captured 2026-12-13: 32 ms), a read fails, the PD state is in a
 * transition. On 2026-12-31 one such pass ended the pump for the attach (auth-lost). While the proof is missing nothing is asked, started or regulated; every stop below still acts. */
static int proof_missing(const PianoCpSys *y, const struct piano_cp_in *d, const PianoCpState *s)
{
    return !s->began_verified && !auth_finished(y, d);
}

static uint32_t source_budget(const struct piano_cp_in *d)
{
    /* chgalign B2: the verified budget needs a PD_VERIFIED re-read from the firmware taken after the session's start
     * (post_start_verified, PianoPower's cp_post_start_verified), not the cache the start invalidated. Until then, and
     * whenever it is gone again, every word goes at the standard 5000 mA (Ubuntu: no budget above 5 A unless verified). */
    if (!d->mipps_verified) return PIANO_CP_THIRD_IBUS_MA;
    if (!d->post_start_verified) return PIANO_CP_BUDGET_STANDARD_MA;
    return umin(d->source_budget_ma ? d->source_budget_ma : PIANO_CP_BUDGET_VERIFIED_MA, PIANO_CP_BUDGET_VERIFIED_MA);
}

/* What stays unused of a source's own current: nothing with Xiaomi's charger, as stock. */
static uint32_t source_margin(const struct piano_cp_in *d) {return d->mipps_verified ? 0 : THIRD_MARGIN_MA / 2;}

static uint32_t source_ibus_budget(const PianoCpSys *sys, const struct piano_cp_in *drv, uint32_t mv)
{
    if (sys->src_kind != PIANO_CPS_SRC_PPS) return 0;
    uint32_t ma = umin(piano_cp_apdo_ma(sys, mv), source_budget(drv));
    ma = umin(ma, PIANO_CPS_POWER_MW * 1000u / umax(mv, PIANO_CPS_REQ_MIN_MV));
    return ma / 50u * 50u;
}

/* The fast rows (to 4540 mV) are for Xiaomi's charger alone, as in stock: any other one has the normal rows to 4473 mV
 * (mca_strategy_quickchg.ko 0x7dec-0x7e20: the volt para with FFC only when the adapter is verified; W-578). */
static void profile_input(const PianoCpSys *sys, const struct piano_cp_in *drv, const PianoCpState *s, PianoChargeCpInput *ci)
{
    ci->soc_valid = 1;
    ci->t_cool_c = s->cell_zone_valid && s->cell_zone < 18 ? s->cell_zone : dc_floor(sys->t_cool_dc);
    ci->t_warm_c = dc_floor(sys->t_warm_dc);
    ci->soc_max_pct = sys->soc_high_pct > sys->soc_pct ? sys->soc_high_pct : sys->soc_pct;
    ci->ffc_eligible = sys->ffc_eligible && drv->mipps_verified;
    ci->done = sys->done;
    if (sys->cells_valid) ci->ibat_ma = sys->ibat_a_ma + sys->ibat_b_ma;
}

static int32_t cell_fv_mv(const PianoCpState *s)
{
    if (s->curve.profile == PIANO_CHG_CP_WARM) return 4060;
    if (s->cell_zone < 18) return s->cold_fv ? 4500 : 4480;
    return s->curve.profile == PIANO_CHG_CP_FFC ? 4550 : 4480;
}

static void limited(PianoCpState *s, uint32_t *target, uint32_t limit, uint8_t why)
{
    if (limit >= *target) return;
    *target = limit;
    s->limit = why;
}

uint32_t piano_cp_ibat_target(const PianoCpSys *sys, const struct piano_cp_in *drv, PianoCpState *s,
                              int run, uint32_t vbus_mv)
{
    if (!sys->gauges_valid || !sys->cells_valid || sys->no_temp) return 0;
    PianoChargeCpInput ci;
    zero(&ci, sizeof ci);
    ci.now_ms = sys->now_ms;
    ci.t_valid = 1;
    profile_input(sys, drv, s, &ci);
    ci.running = (uint8_t)(run != 0);
    ci.vbat_max_mv = sys->vbat_max_mv;
    ci.vbat_min_mv = sys->vbat_min_mv;
    ci.cell_ma_max = iabs(sys->ibat_a_ma) > iabs(sys->ibat_b_ma) ? sys->ibat_a_ma : sys->ibat_b_ma;
    ci.apdo_ma = source_ibus_budget(sys, drv, vbus_mv);
    ci.vbus_mv = vbus_mv;
    uint32_t target = piano_charge_cp_ibat_ma(&ci, &s->curve);
    s->limit = target && target >= 2 * ci.apdo_ma ? PIANO_CPS_LIMIT_SOURCE : PIANO_CPS_LIMIT_ROW;
    const uint32_t skin = thermal_limit(sys, s);
    s->heat_ma = skin < PIANO_CPS_IBAT_MAX_MA ? skin : UINT32_MAX;   /* level zero: no vote */
    limited(s, &target, skin, PIANO_CPS_LIMIT_SKIN);
    /* J15-18. Project each pack's own JEITA current through its measured
     * share. The absolute per-cell hardware guard remains independent. */
    if (sys->pack_temps_valid && ci.ibat_ma > 0) {
        for (int i = 0; i < 2; ++i) {
            const int32_t dc = sys->pack_dc[i], ma = i ? sys->ibat_b_ma : sys->ibat_a_ma;
            const uint32_t limit = dc < 130 || dc >= 480 ? 2260 : dc < 180 ? 3616 : PIANO_CPS_CELL_OCP_MA;
            if (ma <= 0) continue;
            const uint32_t both = limit * (uint32_t)ci.ibat_ma / (uint32_t)ma;
            if (limit != PIANO_CPS_CELL_OCP_MA) s->heat_ma = umin(s->heat_ma, both);
            limited(s, &target, both, limit == PIANO_CPS_CELL_OCP_MA ? PIANO_CPS_LIMIT_PACK : PIANO_CPS_LIMIT_PACK_TEMP);
        }
    }
    if (!drv->mipps_verified) {
        target = target > THIRD_MARGIN_MA ? target - THIRD_MARGIN_MA : 0;
        limited(s, &target, PIANO_CP_THIRD_IBAT_MA, PIANO_CPS_LIMIT_THIRD);
    }
    return target;
}

int piano_cp_write_allowed(uint32_t property, uint32_t value, uint8_t bytes)
{
    const uint32_t mv = (value >> 16) * 20u, ma = (value & 0xffffu) * 50u;
    return property == PIANO_CHG_PPS && bytes == 4 && mv >= PIANO_CPS_REQ_MIN_MV && mv <= PIANO_CPS_REQ_MAX_MV && ma >= 1000u &&
           ma <= PIANO_CP_BUDGET_VERIFIED_MA;
}

/* ---- one call's context ---- */
typedef struct {
    const PianoCpSys *sys;
    const struct piano_cp_in *drv;
    PianoCpState *s;
    PianoCpPlan *p;
    uint64_t now;
} Ctx;

static void set_state(Ctx *x, uint8_t st)
{
    x->s->state = st;
    x->s->state_ms = x->now;
}

static uint32_t ceiling_mv(const Ctx *x)
{
    uint32_t top = PIANO_CPS_REQ_MAX_MV;
    if (x->sys->src_kind == PIANO_CPS_SRC_PPS) top = umin(top, umax(x->sys->apdo_max_mv, x->sys->apdo_over_mv));
    if (x->sys->vbat_max_mv > 0) top = umin(top, 2u * (uint32_t)x->sys->vbat_max_mv + VBUS_REQ_MARGIN_MV);
    return top;
}

static int volt_free(const Ctx *x)
{
    return !x->sys->volt_pending && !x->sys->mipps_cleanup_pending &&
           x->sys->mca_ready && !x->sys->mca_blocked;
}

/* Project the measured current split onto the combined vote. At low
 * current one pack may still be discharging, so assume the other takes
 * all the charge. This is feed-forward for the next step, never a
 * substitute for either measured cell trip in stop_reason(). */
static uint32_t pack_budget(const PianoCpSys *y)
{
    const int32_t a = y->ibat_a_ma, b = y->ibat_b_ma;
    const int32_t peak = a > b ? a : b;
    if (peak <= 0) return PIANO_CPS_IBAT_MAX_MA;
    const uint32_t share = PIANO_CPS_CELL_OCP_MA;
    if (a <= 0 || b <= 0) return share;
    /* stop_reason has already checked both magnitudes against 7000. */
    return share * (uint32_t)(a + b) / (uint32_t)peak;
}

/* The same two-to-one conversion for a step and a renewal. Round down
 * to a whole PPS current unit. No split is known before opening. */
static uint32_t request_budget(const Ctx *x, uint32_t mv)
{
    const uint32_t cap = source_ibus_budget(x->sys, x->drv, mv);
    if (x->s->state != PIANO_CPS_CC && x->s->state != PIANO_CPS_CV) return cap;
    return umin(cap, pack_budget(x->sys) / 100u * 50u);
}

/* One PPS word for mv. 1 when a request goes out this call. */
static int ask_pps(Ctx *x, uint32_t mv, uint32_t renew_ma)
{
    if (x->s->active_src != PIANO_CPS_SRC_PPS || x->sys->src_kind != PIANO_CPS_SRC_PPS || !volt_free(x)) return 0;
    mv = mv / 20u * 20u;
    if (mv > ceiling_mv(x) || mv < umax(PIANO_CPS_REQ_MIN_MV, x->sys->apdo_min_mv)) return 0;
    const uint32_t cap = request_budget(x, mv);
    if (cap < 1000 || renew_ma > cap) return 0;
    const uint32_t ma = renew_ma ? renew_ma : cap, word = make_word(mv, ma);
    if (x->s->req_word && x->s->req_word != word) x->s->prev_req_word = x->s->req_word;
    x->s->req_mv = mv;
    x->s->req_ma = ma;
    x->s->req_word = word;
    x->s->request_ms = x->now;
    x->s->pps_sent_ms = x->now;
    x->p->out.req_valid |= PIANO_CP_REQ_PPS;
    x->p->out.pps_mv = mv;
    x->p->out.pps_ma = ma;
    x->p->pps_word = word;
    return 1;
}

/* The word in force is the one asked, acknowledged, and the bus was read after that. */
static int pps_measured(const Ctx *x)
{
    const PianoCpSys *y = x->sys;
    const PianoCpState *s = x->s;
    return s->req_word && !y->volt_pending && y->pps_taken_word == s->req_word && y->bus_valid && y->mca_ready && !y->mca_blocked &&
           y->pps_ack_ms && y->pps_ack_ms >= s->pps_sent_ms && y->pps_bus_ms >= y->pps_ack_ms;
}

static int pps_response(const Ctx *x, int32_t below)
{
    const PianoCpSys *y = x->sys;
    return pps_measured(x) && y->vbus_mv >= (int32_t)x->s->req_mv - below &&
           y->vbus_mv <= (int32_t)x->s->req_mv + START_BUS_ABOVE_MV;
}

/* The bus is where the pump may be enabled, whatever had to be asked for it. */
static int entry_ready(const Ctx *x)
{
    const int32_t start = (int32_t)piano_cp_start_mv(x->sys->vbat_max_mv), vbus = x->sys->vbus_mv;
    return start && pps_measured(x) && vbus >= start - START_BUS_BELOW_MV && vbus <= start + START_BUS_ABOVE_MV;
}

/* charge/mipps2 ladder: a PPS step up only once the previous one is confirmed: the word acknowledged by the firmware, nothing in
 * flight, the bus read and within -1200 / +300 mV of the request (the cable drop allowance, Ubuntu MCA_CP_VBUS_MAX_DELTA_MV), and no
 * pump fault. Steps down are never held back. */
static int up_confirmed(const Ctx *x)
{
    return x->s->active_src == PIANO_CPS_SRC_PPS && !x->drv->faults && pps_response(x, 1200);
}

/* How high a step up may go. The APDO with the most current may end before the cells are full, with another that reaches higher at less
 * (tablet 2, 2027-01-01 19:19:49: 10 V 4.95 A and 11 V 4.85 A; the request stood at 10000 mV and the cells at 7 A of 9): into that one
 * with the first 20 mV, and only with room for what is drawn now, so that the next step is not back. */
static uint32_t step_top(const Ctx *x)
{
    const uint32_t top = ceiling_mv(x), own = x->sys->apdo_max_mv / REG_STEP_MV * REG_STEP_MV, over = own + REG_STEP_MV;
    if (x->sys->src_kind != PIANO_CPS_SRC_PPS || top <= x->sys->apdo_max_mv) return top;
    const int32_t pump = x->drv->adc.ibus_ma, buck = x->sys->buck_ibus_valid ? x->sys->buck_ibus_ma : (int32_t)x->sys->buck_icl_set_ma;
    const uint32_t drawn = (uint32_t)(pump > 0 ? pump : 0) + (uint32_t)(buck > 0 ? buck : 0);
    return x->s->req_mv >= own && drawn + source_margin(x->drv) + REG_BAND_BELOW_MA <= request_budget(x, over) ? umin(top, over) : own;
}

/* a step of the regulation: +n up, -n down, 20 mV each */
static void step(Ctx *x, int dir, unsigned n)
{
    if (!dir) return;
    if (dir > 0 && !up_confirmed(x)) {x->p->events |= PIANO_CPS_EV_UNCONFIRMED; return;}
    const uint32_t d = REG_STEP_MV * (n ? n : 1u);
    const uint32_t top = step_top(x);
    const uint32_t mv = dir > 0 ? umin(x->s->req_mv + d, top) :
                                  (x->s->req_mv > d + PIANO_CPS_REQ_MIN_MV ? x->s->req_mv - d : PIANO_CPS_REQ_MIN_MV);
    const uint32_t previous = x->s->req_mv;
    const uint32_t floor = umax(x->sys->apdo_min_mv, (uint32_t)x->sys->vbat_max_mv * 2u);
    const uint32_t next = umax(mv, (floor + 19u) / 20u * 20u);
    if (next != previous && ask_pps(x, next, 0)) {
        if (next > previous) x->s->boost_ms = x->now;
        else x->s->decrease_ms = x->now;
    }
}

/* The stage goes off by itself when its input falls away, and the chip then flags the input, not a protection of its own. */
static int input_flags_only(const struct piano_cp_in *d, uint32_t faults)
{
    static const uint8_t protect[] = PIANO_CP_PROTECTION_MASKS, input[] = PIANO_CP_INPUT_FELL_MASKS;
    if (!(faults & PIANO_CP_FAULT_HW) || (faults & ~(uint32_t)(PIANO_CP_FAULT_HW | PIANO_CP_FAULT_BUS)) || !d->stat_valid) return 0;
    for (unsigned i = 0; i < sizeof protect; ++i)
        if ((d->stat[i] | d->stat[i + sizeof protect]) & protect[i] & ~input[i]) return 0;
    return 1;
}

/* VBUS well under twice the cells while the session's own request, never under that, is still in force: the source gave it up. With the
 * stage off for a reason of the chip the source keeps its voltage. A tenth is left for the source's error and the cable. */
static int input_fell(const Ctx *x)
{
    return x->s->req_mv && adc_has(x->drv, PIANO_CP_ADC_VBUS) && x->sys->vbat_max_mv > 0 &&
           x->drv->adc.vbus_mv < x->sys->vbat_max_mv * 2 * 9 / 10;
}

/* ---- the end of a session ---- */
static void finish(Ctx *x)
{
    PianoCpState *s = x->s;
    PianoCpPlan *p = x->p;
    /* The pump sees the bus fall first. By now the connector has spoken: no plug, no fault of the source. */
    if (s->exit_reason == PIANO_CPS_EXIT_SOURCE_LOST && !x->sys->attached && !x->sys->physical_sink)
        s->exit_reason = PIANO_CPS_EXIT_DETACH;
    const uint8_t why = s->exit_reason;
    /* the request the session left in force goes back to the buck's barrier */
    const int raised = s->active_src == PIANO_CPS_SRC_PPS && (s->req_word != 0 || x->sys->pps_taken_word != 0);
    const int same_source = (x->sys->attached || x->sys->physical_sink) && s->active_attach == x->sys->attach_seq &&
                            s->active_service == x->sys->service_generation;
    if (raised && same_source) {
        p->handback = 1;
        p->handback_word = x->sys->pps_taken_word ? x->sys->pps_taken_word : s->req_word;
        p->events |= PIANO_CPS_EV_HANDBACK;
    }
    if (s->exits[why] < 0xffff) s->exits[why]++;
    /* X3238-3268. Both counters span this physical attachment. Distinguish
     * opening reads from running reads and from missing pack telemetry. */
    const int replugged = s->active_attach != x->sys->attach_seq;
    const int clean = why == PIANO_CPS_EXIT_SLEEP || why == PIANO_CPS_EXIT_HEALTH || why == PIANO_CPS_EXIT_LOAN ||
                      s->full || (why == PIANO_CPS_EXIT_DETACH && !same_source) || replugged;
    /* The SC8541's own protection turned the stage off, or the stage turned itself off: X4595-4600, armed again with every
     * protection on, five times an attach. A register that cannot be trusted is another matter (terminal below). */
    const int chip = s->read_failure == 2 || why == PIANO_CPS_EXIT_OPEN_FAIL || why == PIANO_CPS_EXIT_STALL ||
                     why == PIANO_CPS_EXIT_WATCHDOG ||
                     (why == PIANO_CPS_EXIT_PUMP_FAULT && !(s->exit_faults & ~(uint32_t)PIANO_CP_FAULT_HW));
    /* the battery left its temperature row, or is full for the warm one: the gate opens again with the temperature */
    const int heat = why == PIANO_CPS_EXIT_TBAT || why == PIANO_CPS_EXIT_NO_TEMP || (why == PIANO_CPS_EXIT_TAPER && s->warm_full);
    const int total = chip || s->read_failure || why == PIANO_CPS_EXIT_ENABLE_FAIL || why == PIANO_CPS_EXIT_BUCK ||
                      (why == PIANO_CPS_EXIT_START_FAIL && !s->errors) || why == PIANO_CPS_EXIT_SOURCE_LOST ||
                      (why == PIANO_CPS_EXIT_DETACH && same_source);
    if (!clean && total && s->total_errors < PIANO_CPS_ERRORS_MAX) ++s->total_errors;
    if (!clean && chip && s->chip_errors < PIANO_CPS_I2C_ERRORS_MAX) ++s->chip_errors;
    /* A session that carried current leaves no source errors behind; the chip's own count stays for the attach. */
    if (s->delivered || why == PIANO_CPS_EXIT_ERRORS) s->total_errors = s->chip_errors;
    /* X3278, 4366, 4530, 4627: the authorization lost, 7 A or 11 V on the bus, a pack over its stock gauge threshold */
    const int terminal = !replugged && (s->chip_errors >= PIANO_CPS_I2C_ERRORS_MAX ||
        why == PIANO_CPS_EXIT_AUTH_LOST || why == PIANO_CPS_EXIT_LOST || why == PIANO_CPS_EXIT_STUCK ||
        ((why == PIANO_CPS_EXIT_BUS_HIGH || why == PIANO_CPS_EXIT_CELL_OCP) && s->exit_faults) ||
        (why == PIANO_CPS_EXIT_PUMP_FAULT && (s->exit_faults & ~(uint32_t)PIANO_CP_FAULT_HW)));
    s->req_word = 0; s->prev_req_word = 0; s->req_mv = 0; s->req_ma = 0; s->taper_polls = 0; s->stall_polls = 0;
    s->active_src = PIANO_CPS_SRC_NONE;
    s->mca_authority = s->buck_step = 0;
    s->start_sent = 0; s->busocp_set = 0; s->busocp_ma = 0; s->tries = 0; s->start_tries = 0;
    s->ibat_target_ma = s->ibus_target_ma = 0;
    s->derate_ma = PIANO_CPS_STAGE_IBUS_MA;
    if (terminal) {
        set_state(x, PIANO_CPS_LATCHED);
        p->events |= PIANO_CPS_EV_LATCHED;
    } else {
        set_state(x, PIANO_CPS_IDLE);
        if (s->full && !replugged) pump_route_full(&s->route, x->sys->soc_pct);
        else if (!clean && !heat) pump_route_failed(&s->route, x->now);
    }
}

/* end the session: the pump off FIRST, the source only once CHG_EN reads clear */
static void begin_exit(Ctx *x, uint8_t reason, uint32_t faults)
{
    PianoCpState *s = x->s;
    const int read_failed = reason == PIANO_CPS_EXIT_I2C ||
        (reason == PIANO_CPS_EXIT_GAUGE && x->sys->gauges_valid && x->sys->cells_valid &&
         s->state >= PIANO_CPS_OPENING && (!adc_has(x->drv, PIANO_CP_ADC_TDIE) ||
         !adc_has(x->drv, PIANO_CP_ADC_IBUS) || !adc_has(x->drv, PIANO_CP_ADC_VBUS)));
    s->read_failure = !read_failed ? 0 : s->state >= PIANO_CPS_CC ? 2 : 1;
    s->exit_reason = reason;
    s->exit_faults = faults;
    s->input_only = reason == PIANO_CPS_EXIT_PUMP_FAULT && input_flags_only(x->drv, faults);
    s->fail_vbus_mv = adc_has(x->drv, PIANO_CP_ADC_VBUS) ? x->drv->adc.vbus_mv : x->sys->vbus_mv;
    s->fail_ibus_ma = adc_has(x->drv, PIANO_CP_ADC_IBUS) ? x->drv->adc.ibus_ma : 0;
    s->fail_set_mv = s->req_mv;
    x->p->events |= PIANO_CPS_EV_EXIT;
    const int source_requested = s->req_word || s->req_mv;
    if (s->start_sent || x->drv->switching || source_requested) {
        set_state(x, PIANO_CPS_STOPPING);
        s->stop_ms = x->now;
        x->p->out.action = PIANO_CP_ACT_STOP;
        x->p->out.stop_reason = reason;
        return;
    }
    finish(x);
}

/* why a running session must end now (0: it may go on) */
static uint8_t stop_reason(Ctx *x, uint32_t *faults)
{
    const PianoCpSys *y = x->sys;
    const struct piano_cp_in *d = x->drv;
    const PianoCpState *s = x->s;
    *faults = 0;
    if (!y->attached) return y->physical_sink ? PIANO_CPS_EXIT_SOURCE_LOST : PIANO_CPS_EXIT_DETACH;
    if (s->active_attach != y->attach_seq || s->active_service != y->service_generation)
        return PIANO_CPS_EXIT_DETACH;
    if (y->sleep_pending || !y->awake) return PIANO_CPS_EXIT_SLEEP;
    /* X4361-4370. Independent of the live target and of the programmable trip. */
    if (d->switching && adc_has(d, PIANO_CP_ADC_IBUS)) {
        if (d->adc.ibus_ma >= (int32_t)PIANO_CP_BUSOCP_MAX_MA) {
            *faults = PIANO_CP_FAULT_HW;
            return PIANO_CPS_EXIT_BUS_HIGH;
        }
        if (s->initial_ibus_ma && d->adc.ibus_ma > (int32_t)s->initial_ibus_ma + 500 &&
            !d->lost && !d->faults) return PIANO_CPS_EXIT_BUS_HIGH;
    }
    /* G3: a reverse-VBUS source loan stands the pump down cleanly (a loan is not a fault; it must never strike
     * towards the latch or delay the charging restore). A genuine hardware fault in the same decision is still
     * evaluated first (weekly review 2026-12-02 #1): the driver faults are consumed through takeFaults() either
     * way, so an unconditional loan exit here would swallow the strike, the terminal latch and the fault retry
     * delay. The rows mirrored below are stop_reason's own fault checks (driver gone, watchdog, pump fault, cell
     * OCP, bus high); everything softer (prohibitions, the 80/75 health hold, gauges, the contract) keeps losing
     * to the clean loan, and a loan-only shutdown with none of these present stays completely strike-free. */
    if (y->source_loan && !d->lost && !(d->faults & PIANO_CP_FAULT_KICK_LATE) &&
        !(d->faults & ~(uint32_t)PIANO_CP_FAULT_BUS) &&
        iabs(y->ibat_a_ma) < PIANO_CPS_CELL_OCP_MA && iabs(y->ibat_b_ma) < PIANO_CPS_CELL_OCP_MA &&
        !(d->switching && adc_has(d, PIANO_CP_ADC_VBUS) && y->vbat_max_mv > 0 &&
          (d->adc.vbus_mv >= (int32_t)PIANO_CPS_REQ_MAX_MV ||
           d->adc.vbus_mv > 2 * y->vbat_max_mv + VBUS_STAGE_MARGIN_MV)))
        return PIANO_CPS_EXIT_LOAN;
    if (d->lost) return PIANO_CPS_EXIT_LOST;
    if (d->faults & PIANO_CP_FAULT_KICK_LATE) {*faults = d->faults; return PIANO_CPS_EXIT_WATCHDOG;}
    if (d->faults & ~(uint32_t)PIANO_CP_FAULT_BUS) {
        *faults = d->faults;
        return PIANO_CPS_EXIT_PUMP_FAULT;
    }
    if (!d->present) return PIANO_CPS_EXIT_LOST;
    if (y->health_hold) return PIANO_CPS_EXIT_HEALTH;
    if (y->done) {x->s->full = 1; return PIANO_CPS_EXIT_TAPER;}
    if (y->gauges_valid && y->cells_valid) {
        if (y->no_temp) return PIANO_CPS_EXIT_NO_TEMP;
        /* before the policy's own stops: at 55 degC and at the warm float both say so, and the temperature is the reason */
        if (dc_floor(y->t_cool_dc) < PIANO_CPS_TBAT_MIN || y->t_warm_dc >= 10 * PIANO_CPS_TBAT_MAX) return PIANO_CPS_EXIT_TBAT;
        PianoChargeCpInput ci = {0};
        profile_input(y, x->drv, s, &ci);
        piano_charge_cp_select_profile(&ci, &x->s->curve);
        if (s->curve.profile == PIANO_CHG_CP_WARM && y->vbat_max_mv > cell_fv_mv(s)) {
            x->s->warm_full = 1;
            return PIANO_CPS_EXIT_TBAT;
        }
    }
    if (y->safety_stop) return PIANO_CPS_EXIT_SAFETY;
    if (!y->gauges_valid || !y->cells_valid) return PIANO_CPS_EXIT_GAUGE;
    /* The connector from this pass's reading: the policy's own trip (safety_stop) may be a codec cycle behind. */
    if (!y->conn_valid || piano_contact_hot(y->t_conn_dc * 100, y->board_valid, y->board_mc)) return PIANO_CPS_EXIT_CONN;
    {
        /* Both magnitudes, whatever the gauges' sign. X2551-2575: above 9 A either pack, above 7 A pack B (the pump is on pack A's
         * bus) is stock's gauge over-current and ends the pump for the attach; the rest is tried again. */
        const int32_t a = iabs(y->ibat_a_ma), b = iabs(y->ibat_b_ma);
        if (a >= PIANO_CPS_CELL_OCP_MA || b >= PIANO_CPS_CELL_OCP_MA) {
            if (b > PIANO_CPS_CELL_OCP_MA || a > PIANO_CPS_CELL_FAULT_MA) *faults = PIANO_CP_FAULT_HW;
            return PIANO_CPS_EXIT_CELL_OCP;
        }
    }
    if (y->ibat_a_ma + y->ibat_b_ma > (int32_t)PIANO_CPS_IBAT_MAX_MA) return PIANO_CPS_EXIT_IBAT_HIGH;
    if (y->vbat_max_mv > cell_fv_mv(s)) {x->s->full = 1; return PIANO_CPS_EXIT_TAPER;}
    if (y->vbat_min_mv < PIANO_CPS_VBAT_MIN_MV) return PIANO_CPS_EXIT_CELL_LOW;
    if (adc_has(d, PIANO_CP_ADC_TDIE) && d->adc.tdie_dc >= 10 * PIANO_CPS_TDIE_EXIT) return PIANO_CPS_EXIT_TDIE;
    if (d->faults & PIANO_CP_FAULT_BUS) {*faults = d->faults; return PIANO_CPS_EXIT_I2C;}
    if (s->state >= PIANO_CPS_OPENING) {
        if (!adc_has(d, PIANO_CP_ADC_TDIE) || !adc_has(d, PIANO_CP_ADC_IBUS) || !adc_has(d, PIANO_CP_ADC_VBUS))
            return PIANO_CPS_EXIT_GAUGE;   /* the pump's own readings are what the loop runs on */
        if (d->adc.vbus_mv < PIANO_CPS_INPUT_LOST_MV) return PIANO_CPS_EXIT_SOURCE_LOST;   /* the input gone (this pass's reading) */
        if (!d->switching) {*faults = d->faults; return PIANO_CPS_EXIT_PUMP_FAULT;}   /* the pump stopped by itself */
    }
    if (d->switching && adc_has(d, PIANO_CP_ADC_VBUS) && y->vbat_max_mv > 0 &&
        (d->adc.vbus_mv >= (int32_t)PIANO_CPS_REQ_MAX_MV ||
         d->adc.vbus_mv > 2 * y->vbat_max_mv + VBUS_STAGE_MARGIN_MV)) {
        if (d->adc.vbus_mv >= (int32_t)PIANO_CPS_REQ_MAX_MV) *faults = PIANO_CP_FAULT_HW;
        return PIANO_CPS_EXIT_BUS_HIGH;
    }
    const int missing = proof_missing(y, d, s);
    if ((!missing && !auth_finished(y, d)) || (!d->mipps_verified && s->req_ma > PIANO_CP_THIRD_IBUS_MA)) return PIANO_CPS_EXIT_AUTH_LOST;
    if (missing && (y->verify_busy || x->now >= s->proof_ms + PIANO_CPS_PROOF_MS)) return PIANO_CPS_EXIT_CONTRACT;
    if (s->active_src == PIANO_CPS_SRC_NONE) return PIANO_CPS_EXIT_CONTRACT;
    if ((!y->mca_ready && !missing) || (y->mca_ready && s->req_word && (s->req_mv < y->apdo_min_mv || s->req_mv > y->apdo_max_mv || s->req_ma > y->apdo_ma)))
        return PIANO_CPS_EXIT_CONTRACT;
    if (s->state >= PIANO_CPS_ENABLING && x->now >= s->pps_confirmed_ms + PIANO_CPS_PPS_EXPIRE_MS) return PIANO_CPS_EXIT_CONTRACT;
    if (y->mipps_cleanup_pending) return PIANO_CPS_EXIT_CONTRACT;
    if (s->errors >= PIANO_CPS_ERRORS_MAX) return PIANO_CPS_EXIT_ERRORS;
    return PIANO_CPS_EXIT_NONE;
}

/* the battery's and the board's side of a start */
static uint8_t cell_gate(const Ctx *x)
{
    const PianoCpSys *y = x->sys;
    const struct piano_cp_in *d = x->drv;
    const PianoCpState *s = x->s;
    if (!y->gauges_valid || !y->cells_valid) return PIANO_CPS_GATE_GAUGES;
    if (y->no_temp) return PIANO_CPS_GATE_NO_TEMP;
    if (y->soc_pct < 0 || (unsigned)y->soc_pct >= PIANO_CPS_SOC_ENTRY) return PIANO_CPS_GATE_SOC;
    if (y->vbat_min_mv < PIANO_CPS_VBAT_MIN_MV || y->vbat_max_mv <= 0 || y->vbat_max_mv > PIANO_CPS_VBAT_START_MAX_MV)
        return PIANO_CPS_GATE_CELL_VOLTS;
    if (s->cell_zone < PIANO_CPS_TBAT_MIN || s->hot_hold || s->warm_full) return PIANO_CPS_GATE_BATTERY_TEMP;
    if (!y->conn_valid || piano_contact_hot(y->t_conn_dc * 100, y->board_valid, y->board_mc)) return PIANO_CPS_GATE_CONNECTOR;
    if (adc_has(d, PIANO_CP_ADC_TDIE) && dc_ceil(d->adc.tdie_dc) >= PIANO_CPS_TDIE_START_MAX) return PIANO_CPS_GATE_DIE_TEMP;
    if (iabs(y->ibat_a_ma) >= PIANO_CPS_CELL_OCP_MA || iabs(y->ibat_b_ma) >= PIANO_CPS_CELL_OCP_MA ||
        y->ibat_a_ma + y->ibat_b_ma > (int32_t)PIANO_CPS_IBAT_MAX_MA) return PIANO_CPS_GATE_CELL_CURRENT;
    return PIANO_CPS_GATE_OPEN;
}

/* the start gates (IDLE -> BUCK_HOLD): the first that does not hold, or PIANO_CPS_GATE_OPEN. The attachment's own history
 * (ChargePumpRoute.h) comes before them, in start_gate. */
static uint8_t input_gate(Ctx *x)
{
    const PianoCpSys *y = x->sys;
    const struct piano_cp_in *d = x->drv;
    PianoCpState *s = x->s;
    if (!d->present || d->lost || d->switching || d->faults || !d->ctrl2_valid) return PIANO_CPS_GATE_PUMP;
    if (!y->attached) return PIANO_CPS_GATE_DETACHED;
    if (!y->awake || y->sleep_pending || x->now < s->awake_since_ms + PIANO_CPS_WAKE_SETTLE_MS) return PIANO_CPS_GATE_SETTLE;
    if (y->source_loan) return PIANO_CPS_GATE_LOAN;   /* G3: no pump start while a source loan is admitted or live */
    /* the adapter: MiPPS finished at 5 V, and its PPS object read back in this attachment */
    if (!auth_finished(y, d)) return PIANO_CPS_GATE_AUTH;
    if (y->health_hold || y->done) return PIANO_CPS_GATE_HEALTH;
    if (y->safety_stop) return PIANO_CPS_GATE_SAFETY;
    if (y->mipps_cleanup_pending || y->volt_pending) return PIANO_CPS_GATE_PENDING;
    if (y->pps_unfit) return PIANO_CPS_GATE_RANGE;    /* an answer, not an observation still to come: the buck need not wait for it */
    if (y->src_kind != PIANO_CPS_SRC_PPS || !y->mca_entry || !y->mca_ready || y->mca_blocked) return PIANO_CPS_GATE_SOURCE;
    const uint8_t cell = cell_gate(x);
    if (cell) return cell;
    const uint32_t start = piano_cp_start_mv(y->vbat_max_mv);
    if (!start || source_ibus_budget(y, d, start) < source_margin(d) + 2u * OPEN_IBUS_MA || y->apdo_min_mv > start || y->apdo_max_mv < start) return PIANO_CPS_GATE_SOURCE;
    const uint32_t target = piano_cp_ibat_target(y, d, s, 0, start);   /* selects the profile, and with it the cells' float */
    if (y->vbat_max_mv > cell_fv_mv(s)) return PIANO_CPS_GATE_CELL_VOLTS;
    return target > 1500u ? PIANO_CPS_GATE_OPEN : PIANO_CPS_GATE_TARGET;
}

static uint8_t start_gate(Ctx *x)
{
    const PianoPumpRoute *r = &x->s->route;
    if (r->tail) return PIANO_CPS_GATE_TAIL;
    if (pump_route_spent(r)) return PIANO_CPS_GATE_EXHAUSTED;
    if (pump_route_waits(r)) return PIANO_CPS_GATE_RETRY;
    return input_gate(x);
}

/* The history of this attachment, once per idle call: a recharge, another APDO, and the slot of the next try. */
static void route_service(Ctx *x)
{
    const PianoCpSys *y = x->sys;
    PianoPumpRoute *r = &x->s->route;
    if (y->gauges_valid && y->cells_valid) pump_route_charge(r, y->soc_pct);
    if (y->mca_ready) {
        const uint32_t source[3] = {y->apdo_min_mv, y->apdo_max_mv, y->apdo_ma};
        pump_route_source(r, source);
    }
    if (!r->fell_back && !y->raised_list) {r->unread_ms = 0; return;}
    PianoCpState copy = *x->s;
    Ctx probe = {y, x->drv, &copy, x->p, x->now};
    const uint8_t gate = input_gate(&probe);
    const int down = gate == PIANO_CPS_GATE_SOURCE && y->raised_list && y->pps_offered && !y->mca_blocked &&
                     cell_gate(&probe) == PIANO_CPS_GATE_OPEN;
    pump_route_unread(r, x->now, down);
    pump_route_service(r, x->now, y->raised, gate == PIANO_CPS_GATE_OPEN || down);
}

/* the bus OCP for the bus target: max(target, live ibus) + 1000, within [1000, 7000], reprogrammed on a step's move.
 * Never slash hardware BUSOCP below live bus current during a sudden thermal/CV target drop before PPS steps down. */
static void busocp(Ctx *x, uint32_t ibus_target)
{
    uint32_t floor = ibus_target;
    if (adc_has(x->drv, PIANO_CP_ADC_IBUS) && x->drv->adc.ibus_ma > (int32_t)floor)
        floor = (uint32_t)x->drv->adc.ibus_ma;
    uint32_t want = umin(umax(floor + BUSOCP_MARGIN_MA, PIANO_CP_BUSOCP_MIN_MA), PIANO_CP_BUSOCP_MAX_MA);
    want = want / BUSOCP_STEP_MA * BUSOCP_STEP_MA;
    const uint32_t had = x->s->busocp_ma;
    if (x->p->out.action == PIANO_CP_ACT_NONE && (!x->s->busocp_set || (want > had ? want - had : had - want) >= BUSOCP_STEP_MA)) {
        x->p->out.action = PIANO_CP_ACT_SET_BUSOCP;
        x->p->out.busocp_ma = want;
        x->s->busocp_ma = want;
        x->s->busocp_set = 1;
    }
}

/* the die-temperature derate, once per regulation step */
static void derate(Ctx *x)
{
    PianoCpState *s = x->s;
    if (!adc_has(x->drv, PIANO_CP_ADC_TDIE)) return;
    const int32_t t = dc_floor(x->drv->adc.tdie_dc);
    const uint32_t target = s->ibus_target_ma, ceiling = PIANO_CPS_STAGE_IBUS_MA;
    if (t >= PIANO_CPS_TDIE_DERATE) {
        const uint32_t from = umin(s->derate_ma, target ? target : s->derate_ma);
        s->derate_ma = from > DERATE_FLOOR_MA + DERATE_STEP_MA ? from - DERATE_STEP_MA : DERATE_FLOOR_MA;
        x->p->events |= PIANO_CPS_EV_DERATE;
    } else if (t < PIANO_CPS_TDIE_RELEASE && s->derate_ma < ceiling) {
        s->derate_ma = umin(s->derate_ma + DERATE_BACK_MA, ceiling);
    }
}

/* one regulation step (CC or CV): 1 when the session goes on */
static const uint16_t kBuckIcl[] = {0, 500, 1500, 2000, 2500};
static const uint16_t kBuckFcc[] = {500, 1000, 2000, 3000, 4000};

/* W-558: the system runs from the same node as the cells, so it takes its current out of what the pump and the buck give, and a row
 * counted at the input was shared with it. What the two give and the gauges do not see is that load.
 *   - The gauges follow about a second late (tablet 1, 2027-01-01 18:52: 3726 mA read at 5400 mA on a ramp). The load lies between the
 *     least and the most that was given in the 2 s before, less what they read: the value held moves only when it is outside. So
 *     neither a ramp nor a step of this loop passes for a load that comes or goes.
 *   - The packs share within 1 %: twice the higher one counts, so one gauge that reads low is no load either.
 *   - A load counts once it was there for PIANO_CPS_LOAD_STEPS steps, and the least of them but one: a single wrong reading neither makes
 *     nor ends it (W-578). It goes with the second step without it and comes back slowly. */
static uint32_t system_load(Ctx *x, uint32_t target, uint32_t gave_ma)
{
    PianoCpState *s = x->s;
    const int32_t a = x->sys->ibat_a_ma, b = x->sys->ibat_b_ma, hi = a > b ? a : b;
    const uint32_t cells = hi > 0 ? 2u * (uint32_t)hi : UINT32_MAX;   /* nothing goes in: nothing is known of a load */
    uint32_t least = gave_ma, most = gave_ma;
    for (unsigned i = PIANO_CPS_GAVE_STEPS - 1; i; --i) {
        s->gave_ma[i] = s->gave_ma[i - 1];
        least = umin(least, s->gave_ma[i]);
        most = umax(most, s->gave_ma[i]);
    }
    s->gave_ma[0] = gave_ma;
    least = least > cells ? least - cells : 0;
    most = most > cells ? most - cells : 0;
    uint32_t load = umax(least, umin(s->short_ma[0], most));
    for (unsigned i = PIANO_CPS_LOAD_STEPS - 1; i; --i) s->short_ma[i] = s->short_ma[i - 1];
    s->short_ma[0] = load;
    uint32_t low = UINT32_MAX;   /* the least; load: the next one */
    load = UINT32_MAX;
    for (unsigned i = 0; i < PIANO_CPS_LOAD_STEPS; ++i) {
        const uint32_t v = s->short_ma[i];
        if (v < low) {load = low; low = v;}
        else load = umin(load, v);
    }
    /* A limit that a temperature sets is about the heat of the whole input: the load stays inside it, and adds nothing to a cold or
     * warm battery's row. */
    const int warm = s->curve.profile != PIANO_CHG_CP_NORMAL && s->curve.profile != PIANO_CHG_CP_FFC;
    return s->load_ma = warm || s->heat_ma <= target ? 0 : umin(load, s->heat_ma - target);
}

/* The buck's share by stock's two limits: what the cells may take, and what is drawn from the charger (X4330-4342, 4665-4711). Stock raises
 * the share at once; here the pump first makes room for it under the charger's current, which takes the draw below the limit that asked
 * for it. So the wish stands while room is made and until the new share draws, and a share is given up 300 mA under its limit. Without
 * that it went round for good, every 4 s (W-578: 9.2 A into the cells instead of 10.7 from 6 A in the model). */
#define SHARE_SETTLE_MS 5000u
#define SHARE_BACK_MA 300u
static unsigned share_wanted(const PianoCpState *s, uint32_t target, uint32_t pump, uint32_t combined, uint64_t now)
{
    static const uint16_t cells[] = {0, 0, 5000, 8000, 10000}, drawn[] = {0, 0, 2700, 4200, 5200};
    for (unsigned i = 4; i > 1; --i) {
        if (target <= cells[i]) continue;
        uint32_t ma = combined;
        if (i == s->share_next || (i == s->buck_step && now < s->share_ms + SHARE_SETTLE_MS)) ma = umax(ma, pump + kBuckIcl[i]);
        if (i == s->buck_step) ma += SHARE_BACK_MA;
        if (ma > drawn[i]) return i;
    }
    return 1;
}

static uint32_t parallel_target(Ctx *x, uint32_t target, int cv)
{
    PianoCpState *s = x->s;
    const PianoCpSys *y = x->sys;
    const uint32_t source = request_budget(x, s->req_mv);
    const uint32_t margin = source_margin(x->drv), budget = source > margin ? source - margin : 0;
    /* The share ends with the cells at 4480 mV, for the session: three steps in a row, one reading above it is a load that ended (W-578). */
    s->share_end = y->vbat_max_mv >= 4480 ? (uint8_t)umin(s->share_end + 1u, SHARE_END_STEPS) : 0;
    if (s->share_end >= SHARE_END_STEPS) s->parallel_done = 1;
    /* Beside a third-party source's 4.1 A the buck stays off (E1085-1114: 7.5 A into the cells, 0 on the USB path): its share would
     * come out of the pump's, at the buck's lower efficiency. */
    const int parallel = !cv && !s->parallel_done && ((s->curve.ffc && x->drv->mipps_verified) || target >= 9000);
    const uint32_t live = y->buck_ibus_valid && y->buck_ibus_ma > 0 ? (uint32_t)y->buck_ibus_ma : 0;
    const uint32_t pump = x->drv->adc.ibus_ma > 0 ? (uint32_t)x->drv->adc.ibus_ma : 0;
    const uint32_t combined = pump + live;
    const unsigned old = s->buck_step;
    const int confirmed = !y->buck_pending && y->buck_readback && y->buck_ibus_valid &&
                          y->buck_icl_set_ma == kBuckIcl[old] && y->buck_fcc_set_ma == kBuckFcc[old];
    uint32_t buck = confirmed ? live : umax(live, umax(y->buck_icl_set_ma, kBuckIcl[old]));
    uint32_t fcc = y->buck_icl_set_ma ? y->buck_fcc_set_ma : 0;
    if (!confirmed && old) fcc = umax(fcc, kBuckFcc[old]);
    uint32_t stage = umin(s->initial_ibus_ma, s->derate_ma);
    const uint32_t load = system_load(x, target, 2 * pump + fcc);
    if (!parallel) s->buck_step = s->share_next = 0;
    else if (confirmed) {
        /* Test actual combined draw. Reserve the new ICL before a raise and keep the prior load on a cut. */
        const unsigned want = share_wanted(s, target, pump, combined, x->now);
        s->share_next = want > old ? (uint8_t)want : 0;
        if (want > old) {
            buck = umax(buck, kBuckIcl[want]);
            stage = umin(stage, budget > buck ? budget - buck : 0);
            if (!y->mca_blocked && pump <= stage) {
                s->buck_step = (uint8_t)want;
                s->share_next = 0;
                s->share_ms = x->now;
                fcc = kBuckFcc[want];
            }
        } else s->buck_step = (uint8_t)want;
    }
    stage = umin(stage, budget > buck ? budget - buck : 0);
    target += load;
    return umin(stage, target > fcc ? (target - fcc) / 2 : 0);
}

static void request_error(Ctx *x)
{
    x->s->errors++;
    x->s->total_errors++;
    x->p->events |= PIANO_CPS_EV_ERROR;
}

/* If the pause vote fails, allow the guarded handback at the existing 500 mA barrier. */
static uint32_t stop_buck_icl(const PianoCpState *s, uint64_t now)
{
    return now >= s->stop_ms + BUCK_PAUSE_TIMEOUT_MS ? 500u : 0u;
}

static int regulate(Ctx *x, int cv)
{
    PianoCpState *s = x->s;
    const PianoCpSys *y = x->sys;
    const struct piano_cp_in *d = x->drv;
    derate(x);
    uint32_t target = piano_cp_ibat_target(y, d, s, 1, s->req_mv);
    limited(s, &target, pack_budget(y), PIANO_CPS_LIMIT_PACK);
    int last;
    const int32_t row = piano_charge_cp_cv(&s->curve, &last);
    const int32_t room = (last ? cv_mv(s) : row) - y->vbat_max_mv;
    const int at_cv = last && room <= CV_HOLD_MV;
    const int32_t ibat = y->ibat_a_ma + y->ibat_b_ma;
    const int32_t threshold = s->curve.warm ? 3500 : PIANO_CPS_TAPER_IBAT_MA;
    if (!at_cv || ibat < 0 || ibat >= threshold) s->taper_polls = 0;
    else ++s->taper_polls;
    if (target <= 1500 || s->taper_polls >= PIANO_CPS_TAPER_POLLS) {
        const int end = s->taper_polls >= PIANO_CPS_TAPER_POLLS;
        if (end && s->curve.profile == PIANO_CHG_CP_WARM) s->warm_full = 1;   /* full for 4060 mV, not for the battery */
        else s->full = (uint8_t)end;
        begin_exit(x, PIANO_CPS_EXIT_TAPER, 0);
        return 0;
    }
    const uint32_t ibus_target = umin(parallel_target(x, target, cv), s->derate_ma);
    s->ibat_target_ma = target;
    s->ibus_target_ma = ibus_target;
    x->p->ibat_target_ma = target;
    x->p->ibus_target_ma = ibus_target;
    busocp(x, ibus_target);
    /* the current does not rise: the pump switches and carries next to nothing (2026-11-24: a source stuck at 100 mA) */
    if (cv || at_cv || ibus_target < STALL_TARGET_MA || d->adc.ibus_ma >= OPEN_IBUS_MA) s->stall_polls = 0;
    else if (++s->stall_polls >= STALL_POLLS) {begin_exit(x, PIANO_CPS_EXIT_STALL, 0); return 0;}
    if (s->active_src != y->src_kind || y->mca_blocked) return 1;   /* an observation gap: nothing is asked */
    if (y->volt_pending) {
        if (x->now >= s->request_ms + VOLT_PENDING_MS) {request_error(x); s->request_ms = x->now;}
        return 1;
    }
    const int32_t ibus = d->adc.ibus_ma, vbus = d->adc.vbus_mv;
    const int32_t t = (int32_t)ibus_target;
    const int32_t gap = (int32_t)target - ibat;
    const int down = ibus > t || gap < 0;
    const int up = ibus + REG_BAND_BELOW_MA <= t && gap >= IBAT_HEADROOM_MA;
    /* Intermediate rows cut at CV itself. The final row cuts at CV-3
     * and reserves 9 mV of headroom before increasing. */
    const int32_t margin = last ? 3 : 0;
    if (room <= margin) {
        unsigned n = umax(1, (unsigned)(2 * (margin - room) + 19) / 20u);
        if (ibus > t) n = umax(n, (unsigned)(ibus - t) / REG_IBUS_PER_STEP_MA);
        step(x, -1, umin(n, REG_DOWN_MAX_MV / REG_STEP_MV));
    } else if (at_cv) {
        if (down) {
            unsigned n = ibus > t ? (unsigned)(ibus - t) / REG_IBUS_PER_STEP_MA : 1u;
            step(x, -1, umin(umax(n, 1u), REG_DOWN_MAX_MV / REG_STEP_MV));
        } else if (up && room >= 19) step(x, 1, 1);
    } else if (down || up) {
        /* X4423-4477. The signed total gauge gap selects the step, the
         * pump ADC and total envelope independently select direction. */
        const int32_t g = iabs(gap);
        unsigned mv = g >= 4000 ? 200 : g >= 3000 ? 160 : g >= 2000 ? 140 :
                      g >= 1000 ? 80 : g >= 600 ? 40 : 20;
        if (s->cell_zone == 8) mv = umin(mv, 80);
        /* Down for the bus alone: by what it is over, whatever the cells could still take. */
        if (ibus > t) mv = umax(gap < 0 ? mv : REG_STEP_MV, umin((unsigned)(ibus - t) / REG_IBUS_PER_STEP_MA * REG_STEP_MV, REG_DOWN_MAX_MV));
        if (up) {
            /* Spend at most the remaining stage budget at the regulator's
             * 140 mA per unit, including any pending PMIC load. A large
             * battery gap alone can command a step past the input trip. */
            mv = umin(mv, (unsigned)(t - ibus) / REG_IBUS_PER_STEP_MA * REG_STEP_MV);
            if (last && room < 19) return 1;
            /* 20 mV at the input are 10 at the cells at most: no further than 9 mV short of the row's end, and 20 at least. */
            mv = room < 29 ? REG_STEP_MV : umin(mv, (unsigned)(room - 9) / 10u * REG_STEP_MV);
            const int32_t window = 2 * y->vbat_max_mv + VBUS_STAGE_MARGIN_MV;
            while (mv && vbus + (int32_t)mv > window) mv -= REG_STEP_MV;
            if (!mv) return 1;
        }
        if (s->decrease_ms && mv == REG_STEP_MV &&
            (x->now < s->decrease_ms + 1000 || (up && x->now < s->boost_ms + 2000))) return 1;
        step(x, down ? -1 : 1, mv / REG_STEP_MV);
    }
    return 1;
}

/* The Ubuntu port tries the pump before the buck's 9 V on every policy pass (xiaomi_mca.c: cp_try_start before apply_policy); the
 * same gates on a copy of the state, nothing planned. */
int piano_cp_start_gate(const PianoCpSys *sys, const struct piano_cp_in *drv, const PianoCpState *st)
{
    if (st->state != PIANO_CPS_IDLE) return st->state == PIANO_CPS_LATCHED ? PIANO_CPS_GATE_LATCHED : PIANO_CPS_GATE_RUNNING;
    PianoCpState copy = *st;
    sample_cell_zone(sys, &copy);
    sample_heat(sys, &copy);
    PianoCpPlan plan;
    zero(&plan, sizeof plan);
    Ctx x = {sys, drv, &copy, &plan, sys->now_ms};
    return start_gate(&x);
}

int piano_cp_goes_first(int gate, uint64_t since_auth_ms)
{
    if (gate == PIANO_CPS_GATE_OPEN) return 1;
    return since_auth_ms < PIANO_CPS_FIRST_HOLD_MS &&
           (gate == PIANO_CPS_GATE_SETTLE || gate == PIANO_CPS_GATE_PENDING || gate == PIANO_CPS_GATE_SOURCE || gate == PIANO_CPS_GATE_GAUGES);
}

void piano_cp_decide(const PianoCpSys *sys, const struct piano_cp_in *drv, PianoCpState *s, PianoCpPlan *p)
{
    zero(p, sizeof *p);
    Ctx x = {sys, drv, s, p, sys->now_ms};
    const uint64_t now = sys->now_ms;
    sample_cell_zone(sys, s);
    sample_heat(sys, s);
    /* a new attach clears the latch and the fault count */
    if (!s->attach_known || sys->attach_seq != s->attach_seq || !sys->attached || sys->sleep_pending || !sys->awake)
        zero(&s->curve, sizeof s->curve);
    /* Full can arrive on the buck while the pump waits to retry. Both
     * start_gate and stop_reason return before selecting a row on done.
     * Let the existing selector retire FFC before either early return. */
    if (sys->done && sys->attached && sys->awake && !sys->sleep_pending && !sys->no_temp) {
        PianoChargeCpInput ci = {0};
        profile_input(sys, drv, s, &ci);
        piano_charge_cp_select_profile(&ci, &s->curve);
    }
    if (!s->attach_known || sys->attach_seq != s->attach_seq) {
        const int was_latched = s->state == PIANO_CPS_LATCHED;
        s->attach_known = 1;
        s->attach_seq = sys->attach_seq;
        s->total_errors = s->chip_errors = 0;
        zero(&s->route, sizeof s->route);
        if (was_latched && !drv->lost) {set_state(&x, PIANO_CPS_IDLE); p->events |= PIANO_CPS_EV_UNLATCHED;}
    }
    if (sys->awake && !sys->sleep_pending) {
        if (!s->was_awake) {s->was_awake = 1; s->awake_since_ms = now;}
    } else {
        s->was_awake = 0;
    }

    if (s->active_src == PIANO_CPS_SRC_PPS && s->state >= PIANO_CPS_ENABLING && s->state <= PIANO_CPS_CV &&
        sys->pps_ack_ms > s->pps_confirmed_ms) {
        /* A source at its current limit gives voltage up, however far: the pump keeps what it carries (donor ppsLimited, no
         * window once it runs), only the steps up wait. */
        const int carries = drv->switching && adc_has(drv, PIANO_CP_ADC_IBUS) && drv->adc.ibus_ma >= PUMP_ROUTE_DELIVER_MA;
        int confirmed = pps_response(&x, carries ? (int32_t)s->req_mv : 1200);
        if (!confirmed && (s->state == PIANO_CPS_CC || s->state == PIANO_CPS_CV) &&
            s->prev_req_word && sys->pps_taken_word == s->prev_req_word && sys->bus_valid &&
            sys->mca_ready && !sys->mca_blocked && sys->pps_bus_ms >= sys->pps_ack_ms) {
            const int32_t prev_mv = (int32_t)((s->prev_req_word >> 16) * 20u);
            confirmed = sys->vbus_mv >= prev_mv - 1200 && sys->vbus_mv <= prev_mv + START_BUS_ABOVE_MV;
        }
        if (confirmed) s->pps_confirmed_ms = sys->pps_ack_ms;
    }
    if (s->state >= PIANO_CPS_OPENING && s->state <= PIANO_CPS_CV && drv->switching && adc_has(drv, PIANO_CP_ADC_IBUS) &&
        drv->adc.ibus_ma >= PUMP_ROUTE_DELIVER_MA) {
        if (!s->delivered) s->opened_ms = now;
        s->delivered = 1;
        pump_route_delivered(&s->route, now, now >= s->opened_ms + PUMP_ROUTE_STEADY_MS);
    }
    uint32_t faults = 0;
    if (auth_finished(sys, drv)) s->proof_ms = now;
    if (in_session(s->state)) {
        const uint8_t why = stop_reason(&x, &faults);
        if (why) begin_exit(&x, why, faults);
        else if (proof_missing(sys, drv, s)) goto held;   /* what runs keeps running as it was asked */
    }

    switch (s->state) {
    case PIANO_CPS_IDLE:
        if (p->events & PIANO_CPS_EV_EXIT) break;
        if (drv->switching && drv->present && !drv->lost) {
            /* nothing of ours runs, yet the pump reads on: off, and hold the source (no sleep) until it reads clear */
            p->out.action = PIANO_CP_ACT_STOP;
            p->out.stop_reason = PIANO_CPS_EXIT_STUCK;
            p->events |= PIANO_CPS_EV_STUCK;
            break;
        }
        if (drv->lost) {set_state(&x, PIANO_CPS_LATCHED); p->events |= PIANO_CPS_EV_LATCHED; break;}
        route_service(&x);
        s->gate = start_gate(&x);
        if (s->gate == PIANO_CPS_GATE_OPEN) {
            const uint32_t source[3] = {sys->apdo_min_mv, sys->apdo_max_mv, sys->apdo_ma};
            pump_route_open(&s->route, source);
            s->rose = s->reenable = s->full = s->delivered = 0;
            s->walk_ms = 0;
            set_state(&x, PIANO_CPS_BUCK_HOLD);
            s->errors = 0; s->tries = 0; s->start_tries = 0; s->start_sent = 0;
            s->req_word = 0; s->prev_req_word = 0; s->req_mv = 0; s->exit_reason = 0; s->exit_faults = 0;
            s->active_src = sys->src_kind;
            s->active_attach = sys->attach_seq;
            s->active_service = sys->service_generation;
            s->mca_authority = 1;
            s->began_verified = drv->mipps_verified;
            s->parallel_done = s->share_end = s->share_next = 0;
            s->boost_ms = s->decrease_ms = 0;
            s->buck_step = s->taper_polls = s->stall_polls = 0;
            zero(s->gave_ma, sizeof s->gave_ma);
            zero(s->short_ma, sizeof s->short_ma);
            s->load_ma = 0;
            s->pps_confirmed_ms = s->pps_sent_ms = 0;
            s->derate_ma = PIANO_CPS_STAGE_IBUS_MA;
            const uint32_t budget = source_ibus_budget(sys, drv, piano_cp_start_mv(sys->vbat_max_mv));
            /* parallel_target takes the buck's real share out of the budget step by step: nothing is reserved for a share that
             * is not running. */
            const uint32_t reserve = source_margin(drv);
            s->busocp_set = 0;
            s->initial_ibus_ma = umin(PIANO_CPS_STAGE_IBUS_MA, budget > reserve ? budget - reserve : 0);
            busocp(&x, s->initial_ibus_ma);
            s->sessions++;
            p->events |= PIANO_CPS_EV_START;
        }
        break;
    case PIANO_CPS_BUCK_HOLD:
        if (!sys->buck_icl_set_ma && sys->buck_fcc_set_ma && sys->buck_fcc_set_ma <= 500u && !sys->buck_pending && sys->buck_readback) {
            set_state(&x, PIANO_CPS_SET_START);
            s->request_ms = 0;
        } else if (now >= s->state_ms + BUCK_HOLD_MS) {
            begin_exit(&x, PIANO_CPS_EXIT_BUCK, 0);
        }
        break;
    case PIANO_CPS_SET_START:
        if (!s->request_ms) {
            const uint32_t start = piano_cp_start_mv(sys->vbat_max_mv);
            if ((!start || start > sys->apdo_max_mv || start < sys->apdo_min_mv || !ask_pps(&x, start, 0)) && volt_free(&x))
                begin_exit(&x, PIANO_CPS_EXIT_CONTRACT, 0);   /* the start is outside what may be asked */
            if (s->state == PIANO_CPS_SET_START && now >= s->state_ms + START_TRIES * START_TIMEOUT_MS)
                begin_exit(&x, PIANO_CPS_EXIT_START_FAIL, 0);
            break;
        }
        if (entry_ready(&x)) {
            s->pps_confirmed_ms = sys->pps_ack_ms;
            s->tries = 0;
            set_state(&x, PIANO_CPS_ENABLING);
            break;
        }
        /* Acknowledged and measured outside the window: walk the request until the bus is in it. It fails on its count, held at
         * the ceiling, not on a clock. */
        if (pps_measured(&x)) {
            const uint64_t since = s->walk_ms > sys->pps_ack_ms ? s->walk_ms : sys->pps_ack_ms;
            if (sys->pps_bus_ms < since + PUMP_WALK_POLL_MS) break;
            s->walk_ms = sys->pps_bus_ms;
            s->request_ms = now;
            if (sys->vbus_mv > PUMP_WALK_ROSE_MV) s->rose = 1;
            const int32_t top = (int32_t)(ceiling_mv(&x) / 20u * 20u);
            int32_t mv = pump_walk((int32_t)s->req_mv, sys->vbus_mv, (int32_t)piano_cp_start_mv(sys->vbat_max_mv));
            int spent = mv < (int32_t)umax(PIANO_CPS_REQ_MIN_MV, sys->apdo_min_mv);
            if (mv > top) {mv = top; spent = ++s->tries > PUMP_WALK_RETRIES;}
            if (spent) begin_exit(&x, s->rose ? PIANO_CPS_EXIT_ENTRY_EXHAUSTED : PIANO_CPS_EXIT_START_FAIL, 0);
            else if (mv / 20 * 20 != (int32_t)s->req_mv && !ask_pps(&x, (uint32_t)mv, 0)) begin_exit(&x, PIANO_CPS_EXIT_CONTRACT, 0);
            break;
        }
        if (now >= s->request_ms + START_TIMEOUT_MS) {
            request_error(&x);
            if (++s->start_tries >= START_TRIES) {begin_exit(&x, PIANO_CPS_EXIT_START_FAIL, 0); break;}
            if (volt_free(&x)) s->request_ms = 0;   /* ask once more */
            else s->request_ms = now;              /* still not answered: one more wait, then the end */
        }
        break;
    case PIANO_CPS_ENABLING:
        if (s->reenable) {   /* the last enable did not take: proven off before the next */
            if (drv->stop_proven && drv->ctrl2_valid && !drv->switching && now >= s->stop_ms + PIANO_CP_GUARD_MS) {
                s->reenable = 0;
                s->state_ms = now;
            } else if (now >= s->stop_ms + STOP_STUCK_MS) begin_exit(&x, PIANO_CPS_EXIT_ENABLE_FAIL, drv->faults);
            break;
        }
        if (!s->start_sent) {
            if (!entry_ready(&x)) {
                if (now >= s->state_ms + START_TIMEOUT_MS) begin_exit(&x, PIANO_CPS_EXIT_CONTRACT, 0);
                break;
            }
            p->out.action = PIANO_CP_ACT_START;
            p->out.busocp_ma = s->busocp_ma;
            s->busocp_set = 1;
            s->start_sent = 1;
            s->state_ms = now;
            break;
        }
        if (drv->switching && drv->ctrl2_valid && drv->stat_valid) {
            set_state(&x, PIANO_CPS_OPENING);
            s->next_ms = now + OPEN_FIRST_MS;
            s->tries = 0;
            p->events |= PIANO_CPS_EV_ENABLED;
        } else if (now >= s->state_ms + ENABLE_TIMEOUT_MS) {
            if (++s->tries > PUMP_WALK_RETRIES) {begin_exit(&x, PIANO_CPS_EXIT_ENABLE_FAIL, drv->faults); break;}
            p->out.action = PIANO_CP_ACT_STOP;
            p->out.stop_reason = PIANO_CPS_EXIT_ENABLE_FAIL;
            s->reenable = 1;
            s->start_sent = 0;
            s->stop_ms = now;
        }
        break;
    case PIANO_CPS_OPENING:
        if (now < s->next_ms) break;
        if (drv->adc.ibus_ma > OPEN_IBUS_MA) {
            set_state(&x, PIANO_CPS_CC);
            s->next_ms = now + CC_MS;
            p->events |= PIANO_CPS_EV_OPENED;
            s->carried++;
            break;
        }
        if (s->tries >= OPEN_TRIES) {begin_exit(&x, PIANO_CPS_EXIT_OPEN_FAIL, 0); break;}
        if (sys->volt_pending) {
            if (now >= s->request_ms + VOLT_PENDING_MS) {request_error(&x); s->request_ms = now;}
            break;
        }
        if (!up_confirmed(&x)) {
            /* the previous step is not confirmed: no further one; a step that stays unconfirmed counts as an error */
            p->events |= PIANO_CPS_EV_UNCONFIRMED;
            if (now >= s->request_ms + VOLT_PENDING_MS) {request_error(&x); s->request_ms = now;}
            s->next_ms = now + OPEN_STEP_MS;
            break;
        }
        if (!ask_pps(&x, s->req_mv + OPEN_STEP_MV, 0)) {
            if (volt_free(&x)) {begin_exit(&x, PIANO_CPS_EXIT_OPEN_FAIL, 0); break;}
        }
        s->tries++;
        s->next_ms = now + OPEN_STEP_MS;
        break;
    case PIANO_CPS_CC:
        if (now < s->next_ms) break;
        s->next_ms = now + CC_MS;
        if (sys->vbat_max_mv >= cv_mv(s) - CV_ENTER_MV) {
            s->buck_step = 0;
            set_state(&x, PIANO_CPS_CV);
            s->next_ms = now + CV_MS;
            p->events |= PIANO_CPS_EV_CV;
        } else (void)regulate(&x, 0);
        break;
    case PIANO_CPS_CV:
        if ((sys->buck_pending || !sys->buck_readback || sys->buck_icl_set_ma || sys->buck_fcc_set_ma != 500)) {
            if (now >= s->state_ms + BUCK_HOLD_MS) begin_exit(&x, PIANO_CPS_EXIT_BUCK, 0);
            break;
        }
        if (now < s->next_ms) break;
        s->next_ms = now + CV_MS;
        (void)regulate(&x, 1);
        break;
    case PIANO_CPS_STOPPING: {
        /* The source or the chip? VBUS can be seen to have gone in the pass that stops or a moment later; the request stays in force
         * until the hand-back. */
        if (s->exit_reason == PIANO_CPS_EXIT_PUMP_FAULT && s->input_only && input_fell(&x)) s->exit_reason = PIANO_CPS_EXIT_SOURCE_LOST;
        const int proved = drv->stop_proven && drv->ctrl2_valid && !drv->switching;
        if ((drv->faults & PIANO_CP_FAULT_STOP_STUCK) || (!proved && now >= s->stop_ms + STOP_STUCK_MS)) {
            if (s->exit_reason != PIANO_CPS_EXIT_STUCK) p->events |= PIANO_CPS_EV_STUCK;
            s->exit_reason = PIANO_CPS_EXIT_STUCK;
            s->exit_faults |= PIANO_CP_FAULT_STOP_STUCK;
        }
        const int buck_safe = (!sys->attached && !sys->physical_sink) || s->active_attach != sys->attach_seq ||
                              s->active_service != sys->service_generation ||
                              (!sys->buck_pending && sys->buck_readback && sys->buck_icl_set_ma <= stop_buck_icl(s, now) &&
                               sys->buck_fcc_set_ma && sys->buck_fcc_set_ma <= 500);
        if (proved && buck_safe && now >= s->stop_ms + PIANO_CP_GUARD_MS) finish(&x);
        else if (!proved && p->out.action == PIANO_CP_ACT_NONE && now >= s->state_ms + STOP_RESEND_MS) {
            p->out.action = PIANO_CP_ACT_STOP;
            p->out.stop_reason = s->exit_reason;
            s->state_ms = now;
        }
        break;
    }
    case PIANO_CPS_LATCHED:
        if (drv->switching && drv->present) {p->out.action = PIANO_CP_ACT_STOP; p->out.stop_reason = PIANO_CPS_EXIT_STUCK;}
        break;
    default:
        set_state(&x, PIANO_CPS_IDLE);
        break;
    }

    /* A regulation request also renews PPS. On-band, resend the exact word after four seconds.
     * An unconfirmed request gets a bounded retry and cannot extend the MCA response lease. */
    if (s->active_src == PIANO_CPS_SRC_PPS && (s->state == PIANO_CPS_CC || s->state == PIANO_CPS_CV) &&
        !(p->out.req_valid & PIANO_CP_REQ_PPS) && now >= s->pps_sent_ms + VOLT_PENDING_MS) {
        const uint64_t ack = s->pps_confirmed_ms;
        if (ack < s->pps_sent_ms || now >= ack + PIANO_CPS_PPS_REFRESH_MS) {
            /* chgalign B2: a renewal never asks above the budget now in force. With the post-start re-read gone 0/absent
             * the cap is back at 5000 while the word still carries 6000: ask_pps would refuse a renew above the cap and
             * the 6 A word would sit un-renewed. Clamped, the word steps back to the standard current. */
            const uint32_t cap = request_budget(&x, s->req_mv);
            (void)ask_pps(&x, s->req_mv, s->req_ma > cap ? cap : s->req_ma);
        }
    }
held:
    if (s->state == PIANO_CPS_LATCHED) s->gate = PIANO_CPS_GATE_LATCHED;
    else if (s->state != PIANO_CPS_IDLE) s->gate = PIANO_CPS_GATE_RUNNING;
    p->state = s->state;
    p->mca_authority = s->mca_authority && s->state >= PIANO_CPS_ENABLING && s->state <= PIANO_CPS_CV;
    p->owns_volt = (uint8_t)(in_session(s->state) || s->state == PIANO_CPS_STOPPING);
    if (p->owns_volt) {
        p->out.req_valid |= PIANO_CP_REQ_BUCK;
        const unsigned gear = s->state == PIANO_CPS_CC ? s->buck_step : 0;
        p->out.buck_icl_ma = s->state == PIANO_CPS_STOPPING ? stop_buck_icl(s, now) : kBuckIcl[gear];
        p->out.buck_fcc_ma = kBuckFcc[gear];
        /* its share runs to cells at 4480 mV (parallel_done), above what the normal float lets through at this current */
        if (gear && s->curve.profile == PIANO_CHG_CP_FFC) p->out.buck_fv_mv = PIANO_CHG_FV_PUMP;
    }
    if (!p->ibat_target_ma) {p->ibat_target_ma = s->ibat_target_ma; p->ibus_target_ma = s->ibus_target_ma;}
    p->exit_reason = s->exit_reason;
    p->exit_faults = s->exit_faults;
    p->latched = s->state == PIANO_CPS_LATCHED;
    p->reserve = s->state == PIANO_CPS_IDLE && s->route.reserved;
    p->sleep_ready = (uint8_t)(!p->owns_volt && !p->handback && !(drv->present && drv->switching) &&
                               p->out.action != PIANO_CP_ACT_START);
}
