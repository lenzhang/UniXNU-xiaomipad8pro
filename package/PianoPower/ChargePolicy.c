/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The charging policy (ChargePolicy.h; docs/drivers/charging-policy.md). Written fresh from the behaviour and the numbers of the
 * Ubuntu history pages and the GPL xiaomi_mca driver read as a specification; no code taken. */
#include "ChargePumpSession.h"   /* charge/cp-sess: the glue at the end of this file */
#include "ChargePolicy.h"

#define ONLINE_MV 4000           /* a bus above 4 V: a source is attached */
#define HV_MV 9000u
#define HV_MIN_MV 7600           /* 9 V counts as reached from 7.6 V to below 10 V (X: MCA_HV_VBUS_MIN/MAX_UV) */
#define HV_MAX_MV 9999
#define HV_5V_MAX_MV 6000        /* below: the bus is at 5 V */
#define HV_WAIT_MS 15000u        /* the path without the strict contract only: after an attach, a wake or a new generation */
#define BUS_GONE_MS 15000u       /* no bus and no word from the connector this long: the source is gone, not recovering */
#define AICL_WATCH_MS 10000u
#define HV_SETTLE_MS 15000u      /* the bus has this long (and three decisions) to reach 9 V */
#define HV_SETTLE_DECISIONS 3
#define HV_RENEG_MS 10000u       /* the path without the strict contract: a source back at 5 V by itself is asked again after this, */
#define HV_RENEG_MAX 3           /* this often per attach */
/* The strict session: a 9 V lost or not reached is asked again on the next pass (X2388-2390: "no separate 10/60 s cooldown"), and only
 * a source that fails it again and again waits, 15 s and then twice as long each time: at 5 V in between it charges, in a loop of
 * failing requests it does not. HV_STEADY_MS at 9 V, or a real unplug, starts over. */
#define HV_AGAIN_MS 15000u
#define HV_STEADY_MS 60000u
/* Linux usb/pd.h: tSafe0V + tSrcRecover(max) + tSrcTurnOn. A quick return can be the same source. */
#define HV_SOURCE_RESET_MS (650u + 1000u + 275u)
#define HV_BACKOFF_MAX_MS 480000u /* ChargeSupply.h */
#define HV_BARRIER_MA 1600u      /* the input during a voltage change (X: min(source, 1600); the charge current is left alone) */
#define HV_FIXED_MIN_MA 100u
#define HV_PPS_MIN_MA 500u
#define HV_PPS_MAX_MA PIANO_CHG_ICL_ABS_MAX
#define PPS_REFRESH_MS 4000u     /* leave room for the serialized MCA cycle and reply */
#define PPS_EXPIRE_MS 8000u      /* stop trusting PPS before the 10 s USB PD request interval */
#define PPS_WITHDRAW_RETRY_MS 2000u
#define NOTIFY_HOLD_MS 3000u      /* T-14b: a UCSI notification in flight younger than this holds the limits in force, */
#define NOTIFY_HOLD_MAX 3u        /* for at most this many decisions in a row; then the contract counts as lost */
#define HV_PD_ROW_MA 1600u       /* stock in_pd, and the most the firmware requests for a fixed 9 V by voltage (0x21018) */
#define HV_REREAD_MS 2000u       /* UCSI has this long to read the request of a 9 V in force anew (48 ms on the wire, seen 32 ms) */
#define HV_FIXED_MORE_MS 10000u  /* a fixed 9 V stands this long before more current is asked: two charger cycles read its list anew */
#define RECHARGE_BP 9900         /* after full, what a load above the charger took is put back from here (X: 9700) */
#define HV_CUT_STEP_MA 500u      /* a 9 V that sags gives this much less the next time, never below 1600, */
#define HV_CUT_MS 480000u        /* and the whole current is tried again after this */
#define FCC_TBAT_MIN 15
#define FCC_DERATE_FROM 48
#define FCC_DERATE_STEP 300u
#define FCC_COLD_BACK_C 2        /* a cold row is left this far above its edge (X: the cell zones) */
#define TERM_HOT_C 48
#define TERM_COOL_C 46
#define LIMIT_HOT_C 55           /* stock's charging window: stopped from 55 degC until below 53, */
#define LIMIT_HOT_RELEASE_C 53
#define LIMIT_COLD_C -9          /* and below -9 until -7 */
#define LIMIT_COLD_RELEASE_C -7
#define SOC_FAILURES_STOP 2u
#define SOC_5V_HEALTH_GRACE_MS 60000u
#define STOP_CHECK_MS 60000u
#define STOP_LEAK_MA 100
#define PENDING_MS 10000u        /* a planned write with no answer is planned again after this (the owner dropped it) */
#define TRIES 3
#define MISMATCHES 2
#define REWRITES 3
#define STOP_RETRY_MS 60000   /* a stop given up (refused or read back on) is asked again this often */
#define ICL_SLACK_MA 50
#define WEDGE_MS 30000u
#define WEDGE_DECISIONS 3
#define WEDGE_RESYNCS 2
#define UNKNOWN_ENABLE 0xffu
/* The Type-C current (cfg.rp). The firmware's own input-current limiting (AICL) reads off on piano (0x2012 = 0), so nothing would
 * walk a limit down that the source cannot hold: a bus below 4.5 V under an Rp limit ends the trust for the attachment. */
#define RP_MIN_MA 1500u          /* above the default USB power: the 1.5 A and 3.0 A advertisements */
#define RP_SAG_MV 4500
#define RP_QUICK_MS 30000u
/* The stepped Rp limit (cfg.ramp, docs/drivers/charging-policy.md §15): with that limiting off, the policy finds what the source
 * and the cable hold by itself, one step at a time, demand-driven, with a bounded cool-down after a failed step. 2026-11-12 on the
 * Mac's port (CDP, Rp 3.0 A): 900 mA in -> the bus at 5.05 V and 897 mA, 1600 mA in -> 4.89 V and 1594 mA (about 0.21 Ohm from
 * the source to the charger), so 3 A would leave about 4.6 V. */
#define RAMP_HOLD_MS 10000u      /* a step taken is held this long, */
#define RAMP_HOLD_DECISIONS 2    /* and this many decisions (a charger cycle read under it), before the next */
#define RAMP_UP_MV 4650          /* the bus under a step must read this much for the next (the sag rule's 4.5 V plus headroom) */
#define RAMP_BC12_MA 1500u       /* BC 1.2's CDP/DCP current and the 1.5 A Rp */
#define RAMP_FINE_MA 100u        /* software AICL steps, including below the BC1.2 starting vote */
#define RAMP_FINE_UP_MV 4550
#define RAMP_USED_MIN_MA 100u    /* the input counts as used up within max(this, an eighth of the step) of the step */
static const uint32_t kRampSteps[] = {1500u, 2000u, 2500u, 3000u};
/* The charging restart (cfg.kick, docs/drivers/charging-policy.md §17). 2026-11-12: in every native boot the charger stopped charging
 * at about 40 s of uptime (level 1, the PMIC alone: +476 mA, then 0 or less for the rest of the boot), and once the DSP firmware ran
 * and took the limits, the packs stayed at exactly 0 mA (the firmware's own 0x2027 too) while the bus current moved with the system
 * under the limit: the input on, the battery not charged. 0x2003 is the firmware's charging enable (the stock AP driver's). */
#define KICK_IDLE_MA 30          /* the packs within this of 0 mA: neither charged nor discharged */
#define KICK_IDLE_MS 20000u      /* so over two gauge readings at least this far apart */
#define KICK_SPARE_MA 150        /* the input at least this far below the limit it is held to */
#define KICK_SOC_MAX 95          /* not near full: there 0 mA is the charger's termination */
#define KICK_FV_MARGIN_MV 30     /* the higher pack at least this far below the float voltage in force */
#define KICK_SETTLE_MS 15000u    /* the first gauge reading this long after the resume judges the restart */
#define KICK_CHARGING_MA 50      /* the packs taking this much: charging again */
#define KICK_GAP_MS 120000u      /* between two restarts */
#define KICK_MAX 3               /* per attach, wake or generation */
#define KICK_STAGE_MS 60000u     /* the restart's write not through within this: abandoned (the enable's rules still end at 1) */
#define KICK_OFF_MS 5000u        /* the 0 held this long before the enable's rule lifts it (one charger cycle) */
/* X3570-3591. Replaying the same ADC round cannot establish continuity
 * or release a trip. Each contact has its own timestamp and derivative. */
static void contacts(const PianoChargeInput *in, PianoChargeState *s, int v1, int v2)
{
    const int valid[] = {v1, v2};
    const int hot = !v1 || (v2 && in->contact_mc[1] > in->contact_mc[0]);
    int continuous = 1, rising = 0;
    const int fresh = in->contact_round != s->contact_round;
    for (unsigned i = 0; i < 2; ++i) {
        const uint64_t prev = s->contact_ms[i], now = in->contact_ms[i];
        if (!valid[i]) s->contact_ms[i] = 0;
        if (!valid[i] || !fresh || !prev || now <= prev) continuous = 0;
        else if ((int)i == hot)
            rising = (int64_t)in->contact_mc[i] - s->contact_mc[i] >= 4 * (int64_t)(now - prev);
        if (fresh && valid[i]) {
            s->contact_ms[i] = now;
            s->contact_mc[i] = in->contact_mc[i];
        }
    }
    s->contact_round = in->contact_round;
    const int32_t mc = in->contact_mc[hot];
    if (s->contact_trip) {
        if (continuous && mc < 55000 && !rising) s->contact_trip = 0;
    } else if (valid[hot] && (s->attached || in->typec_source || (in->valid & PIANO_CHG_IN_OWN_BUS) ||
                             ((in->valid & PIANO_CHG_IN_BUS) && in->bus_mv >= 4000))) {
        s->contact_trip = piano_contact_hot(mc, in->board_valid, in->board_mc) ||
                          (mc >= 35000 && rising);
    }
}

#define CONN_ICL_MA 100u         /* the input while contacts() holds: stock opens the VBUS switch then, which we cannot */
#define NTC_APART_C 10           /* the battery thermistor this far from the packs: logged (the warmer counts anyway) */

static void zero(void *p, unsigned n) {uint8_t *b = (uint8_t *)p; while (n--) *b++ = 0;}
static uint32_t umin(uint32_t a, uint32_t b) {return a < b ? a : b;}
static uint32_t umax(uint32_t a, uint32_t b) {return a > b ? a : b;}
static uint32_t clampu(uint32_t v, uint32_t lo, uint32_t hi) {return v < lo ? lo : v > hi ? hi : v;}
static int32_t floor_c(int32_t dc) {return dc >= 0 ? dc / 10 : -((-dc + 9) / 10);}
static int is_pd(int cls) {return cls == PIANO_CHG_C_PD || cls == PIANO_CHG_C_PD_PPS;}
static int typec_source(const PianoChargeInput *in) {return (in->valid & PIANO_CHG_IN_TYPEC) && in->typec_source;}
static uint32_t icl_cap(const PianoChargeConfig *c) {return c->icl_cap_ma ? umin(c->icl_cap_ma, PIANO_CHG_ICL_ABS_MAX) : PIANO_CHG_ICL_CAP;}
static uint32_t fcc_cap(const PianoChargeConfig *c) {return c->fcc_cap_ma ? umin(c->fcc_cap_ma, PIANO_CHG_FCC_ABS_MAX) : PIANO_CHG_FCC_CAP;}
/* The Rp limit's ceiling: the stepped one may go to rp_cap_ma (within the Type-C current's 3 A), the immediate one stays in icl_cap. */
static int ramped(const PianoChargeConfig *c) {return c->rp && c->ramp;}
static uint32_t rp_cap(const PianoChargeConfig *c)
{
    return ramped(c) && c->rp_cap_ma ? umin(c->rp_cap_ma, PIANO_CHG_RP_ABS_MAX) : icl_cap(c);
}
/* cfg.hv_caps (charge/pd1): the stock 9 V rows at a validated 9 V contract, only in the strict session */
static int hv_caps(const PianoChargeConfig *c) {return c->strict_contract && c->hv_caps;}
static int stock_pd(const PianoChargeConfig *c) {return hv_caps(c) && c->stock_table;}
static int warm_float(const PianoChargeConfig *c) {return c->strict_contract && (c->fv_hot || c->hv_caps);}
static int cp_buck_owns(const PianoChargeInput *in) {return in->cp_buck_owned || in->cp_buck_icl_ma;}
/* The buck charges in the warm row only behind its 4060 mV float, read back. While the pump charges it keeps that row itself (4053 mV,
 * out above 4060) with the buck paused: the crossing of 48 degC does not stop it. */
static int warm_fv_unproved(const PianoChargeConfig *c, const PianoChargeInput *in, const PianoChargeState *s)
{
    return c->hv_caps && s->term_hot && !cp_buck_owns(in) &&
           (!(in->valid & PIANO_CHG_IN_FV) || in->fv_raw != piano_charge_fv_raw(PIANO_CHG_FV_HOT));
}
uint32_t piano_charge_icl_max(const PianoChargeConfig *c)
{
    if (piano_charge_pd_buck(c)) return PIANO_CHG_RP_ABS_MAX;
    return umax(umax(icl_cap(c), ramped(c) ? rp_cap(c) : 0), hv_caps(c) ? PIANO_CHG_ICL_ABS_MAX : 0);
}

/* ---------------------------------------------------------------------------------------------------------------- configuration */
void piano_charge_config_default(PianoChargeConfig *c)
{
    zero(c, sizeof *c);
    c->writes = 1;
    c->stop_pct = 80;
    c->resume_pct = 75;
    c->icl_cap_ma = PIANO_CHG_ICL_CAP;
    c->fcc_cap_ma = PIANO_CHG_FCC_CAP;
    c->kick = 1;
}

int piano_charge_config_limit(PianoChargeConfig *c, unsigned on, unsigned stop_pct, unsigned resume_pct)
{
    if (!on) {c->limit = 0; return 0;}
    if (!resume_pct && stop_pct >= 45) resume_pct = stop_pct - 5;
    if (stop_pct < 50 || stop_pct > 100 || resume_pct < 40 || resume_pct >= stop_pct) return -1;
    c->limit = 1;
    c->stop_pct = (uint8_t)stop_pct;
    c->resume_pct = (uint8_t)resume_pct;
    return 0;
}

int piano_charge_config_transaction(PianoChargeConfig *c, unsigned on, unsigned stop_pct, unsigned resume_pct,
                                    unsigned mode, unsigned admin_stop)
{
    PianoChargeConfig next = *c;
    if (on > 1 || mode > 2 || admin_stop > 1) return -1;
    /* Validate thresholds even when disabling: a transaction always carries a complete usable configuration. */
    if (piano_charge_config_limit(&next, 1, stop_pct, resume_pct)) return -1;
    next.limit = (uint8_t)on;
    next.hv = (uint8_t)mode;
    next.admin_stop = (uint8_t)admin_stop;
    *c = next;
    return 0;
}

int piano_charge_pps_enabled(const PianoChargeConfig *c)
{
    return c->writes && c->strict_contract &&
           (stock_pd(c) || c->limit) &&
           (c->hv == 2 || (c->hv == 1 && c->hv_order));
}

/* ----------------------------------------------------------------------------------------------------------------- the tables */
int piano_charge_class(int32_t type)
{
    switch (type) {
    case PIANO_CHG_T_SDP: return PIANO_CHG_C_SDP;
    case PIANO_CHG_T_CDP: return PIANO_CHG_C_CDP;
    case PIANO_CHG_T_DCP: case PIANO_CHG_T_HVDCP: case PIANO_CHG_T_HVDCP3: case PIANO_CHG_T_HVDCP3_B: case PIANO_CHG_T_HVDCP3P5:
        return PIANO_CHG_C_DCP;   /* stock maps QC to DCP at 5 V */
    case PIANO_CHG_T_FLOAT: case PIANO_CHG_T_OCP: return PIANO_CHG_C_FLOAT;
    case PIANO_CHG_T_TYPEC: return PIANO_CHG_C_TYPEC;
    case PIANO_CHG_T_PD: return PIANO_CHG_C_PD;
    case PIANO_CHG_T_PD_VERIFY: case PIANO_CHG_T_PPS: return PIANO_CHG_C_PD_PPS;
    default: return PIANO_CHG_C_REFUSED;
    }
}

const char *piano_charge_class_name(int cls)
{
    static const char *const names[] = {"none", "SDP", "CDP", "DCP/QC", "float/OCP", "Type-C", "PD", "PD PPS", "refused"};
    return cls >= 0 && cls <= PIANO_CHG_C_REFUSED ? names[cls] : "?";
}

/* cfg.stock_table (chgalign round 3 item 4): a PD source's 5 V row follows the source's 5 V PDO up to 3000 mA (xiaomi_mca.c:
 * the 5 V input ceiling 3000), not the fixed 1500 stage-A row. cap_ma 1500 is today's behaviour byte-identical. */
uint32_t piano_charge_icl_5v_cap(int cls, uint32_t pdo5v_ma, uint32_t cap_ma)
{
    switch (cls) {
    case PIANO_CHG_C_SDP: return 500;
    case PIANO_CHG_C_CDP: return 900;
    case PIANO_CHG_C_DCP: return 1500;
    case PIANO_CHG_C_FLOAT: case PIANO_CHG_C_TYPEC: return 500;
    case PIANO_CHG_C_PD: case PIANO_CHG_C_PD_PPS: return pdo5v_ma ? clampu(pdo5v_ma, PIANO_CHG_ICL_DEFAULT, cap_ma) : 500;
    default: return 0;
    }
}

uint32_t piano_charge_icl_5v(int cls, uint32_t pdo5v_ma) {return piano_charge_icl_5v_cap(cls, pdo5v_ma, 1500u);}

uint32_t piano_charge_icl_rp(int cls, uint32_t row_ma, uint32_t rp_ma, uint32_t cap_ma)
{
    switch (cls) {
    case PIANO_CHG_C_SDP: case PIANO_CHG_C_CDP: case PIANO_CHG_C_DCP: case PIANO_CHG_C_FLOAT: case PIANO_CHG_C_TYPEC: break;
    default: return row_ma;   /* a PD contract governs a PD source; nothing for an unknown one */
    }
    if (rp_ma < RP_MIN_MA) return row_ma;
    const uint32_t ma = umin(rp_ma, cap_ma);
    return ma > row_ma ? ma : row_ma;
}

uint32_t piano_charge_ramp_next(uint32_t from_ma, uint32_t goal_ma)
{
    for (unsigned i = 0; i < sizeof kRampSteps / sizeof kRampSteps[0]; ++i)
        if (kRampSteps[i] > from_ma) return umin(kRampSteps[i], goal_ma);
    return umin(umax(from_ma, goal_ma), PIANO_CHG_RP_ABS_MAX);
}

uint32_t piano_charge_ramp_back(uint32_t from_ma, uint32_t row_ma)
{
    uint32_t back = row_ma;
    for (unsigned i = 0; i < sizeof kRampSteps / sizeof kRampSteps[0]; ++i)
        if (kRampSteps[i] < from_ma && kRampSteps[i] > back) back = kRampSteps[i];
    return back < from_ma ? back : umin(from_ma, row_ma);
}

uint32_t piano_charge_icl_9v(int cls, uint32_t source_ma)
{
    const uint32_t ceiling = cls == PIANO_CHG_C_PD ? 1600u : cls == PIANO_CHG_C_PD_PPS ? 2500u : 0u;
    return ceiling && source_ma ? clampu(source_ma, PIANO_CHG_ICL_DEFAULT, ceiling) : 0;
}

uint32_t piano_charge_icl_qc3_9v(uint32_t source_ma)
{
    return source_ma ? clampu(source_ma, PIANO_CHG_ICL_DEFAULT, 1600u) : 0;
}

int piano_charge_is_qc3(int32_t type)
{
    return type == PIANO_CHG_T_HVDCP3 || type == PIANO_CHG_T_HVDCP3_B || type == PIANO_CHG_T_HVDCP3P5;
}

int piano_charge_is_qc(int32_t type) {return type == PIANO_CHG_T_HVDCP || piano_charge_is_qc3(type);}
/* stock qc2 / qc3 9 V rows (the Ubuntu port's xiaomi_mca hv limits, read as a specification; the QC3 charge row is the stock
 * MCA_FCC_MAX_MA 3600, under cfg.hv_caps since charge-parity) */
uint32_t piano_charge_qc_icl_9v(int32_t type) {return type == PIANO_CHG_T_HVDCP ? 1200u : piano_charge_is_qc3(type) ? 1600u : 0u;}
uint32_t piano_charge_qc_fcc_9v(int32_t type)
{
    return type == PIANO_CHG_T_HVDCP ? 2600u : piano_charge_is_qc3(type) ? PIANO_CHG_FCC_HV_MAX : 0u;
}

uint32_t piano_charge_fcc_full(int cls, int hv_on)
{
    switch (cls) {
    case PIANO_CHG_C_SDP: return 500;
    case PIANO_CHG_C_CDP: return 900;
    case PIANO_CHG_C_DCP: return 2000;
    case PIANO_CHG_C_FLOAT: return 1000;
    case PIANO_CHG_C_TYPEC: return 500;
    case PIANO_CHG_C_PD: return hv_on ? 3000 : 2000;
    case PIANO_CHG_C_PD_PPS: return hv_on ? 3500 : 2000;
    default: return 0;
    }
}

uint32_t piano_charge_fcc_thermal(uint32_t full, int t_valid, int32_t t_c)
{
    if (!full) return 0;
    if (!t_valid || t_c < FCC_TBAT_MIN) return PIANO_CHG_FCC_DEFAULT;
    if (t_c <= FCC_DERATE_FROM || full <= PIANO_CHG_FCC_DEFAULT) return full;
    const uint32_t degrees = (uint32_t)(t_c - FCC_DERATE_FROM);
    if (degrees >= 20) return PIANO_CHG_FCC_DEFAULT;
    const uint32_t derate = degrees * FCC_DERATE_STEP;
    return derate < full - PIANO_CHG_FCC_DEFAULT ? full - derate : PIANO_CHG_FCC_DEFAULT;
}

uint32_t piano_charge_fcc_jeita(uint32_t full, int t_valid, int32_t t_c)
{
    if (!full) return 0;
    if (!t_valid) return full;
    if (t_c < 3) return umin(full, 880u);
    if (t_c < 8) return umin(full, 1768u);
    if (t_c < 13) return umin(full, 4520u);
    if (t_c < 18) return umin(full, 7232u);
    if (t_c < 48) return full;
    return umin(full, 4520u);
}

uint32_t piano_charge_pdo_5v_ma(const uint32_t pdo[][3], unsigned n)
{
    uint32_t ma = 0;
    for (unsigned i = 0; i < n && i < 7; ++i)
        if (pdo[i][0] <= 5000 && pdo[i][1] >= 5000 && pdo[i][2] && (!ma || pdo[i][2] < ma)) ma = pdo[i][2];
    return ma;
}

uint32_t piano_charge_pdo_9v_ma(const uint32_t pdo[][3], unsigned n, int allow_pps, int *pps)
{
    uint32_t apdo = 0;
    *pps = 0;
    for (unsigned i = 0; i < n && i < 7; ++i) {
        if (pdo[i][0] == HV_MV && pdo[i][1] == HV_MV && pdo[i][2] >= HV_FIXED_MIN_MA) return pdo[i][2];
        if (pdo[i][0] < pdo[i][1] && pdo[i][0] <= HV_MV && pdo[i][1] >= HV_MV) apdo = umax(apdo, pdo[i][2]);
    }
    if (!allow_pps || apdo < HV_PPS_MIN_MA) return 0;
    *pps = 1;
    return umin(apdo, HV_PPS_MAX_MA);
}

uint32_t piano_charge_pps_word(uint32_t mv, uint32_t ma) {return (mv / 20) << 16 | (ma / 50);}

uint32_t piano_charge_fv_target(uint8_t *term_hot, int t_valid, int32_t t_warm_c)
{
    if (!t_valid || t_warm_c >= TERM_HOT_C) *term_hot = 1;
    else if (t_warm_c < TERM_COOL_C) *term_hot = 0;
    return *term_hot ? PIANO_CHG_FV_HOT : PIANO_CHG_FV_FULL;
}

int piano_charge_soc_hold(int hold, int32_t soc_pct, unsigned stop_pct, unsigned resume_pct)
{
    if (stop_pct >= 100) return 0;
    if (soc_pct >= (int32_t)stop_pct) return 1;
    if (soc_pct <= (int32_t)resume_pct) return 0;
    return hold;
}

uint32_t piano_charge_used_limit(uint32_t step_ma, uint32_t aicl_ma, int settled)
{
    return settled && aicl_ma >= PIANO_CHG_ICL_DEFAULT && aicl_ma < step_ma ? aicl_ma : step_ma;
}

/* ----------------------------------------------------------------------------------------------------------- the balance line */
#define BAL_MOVING_MA 50
#define BAL_SPARE_MA 150

void piano_charge_balance(const PianoChargeBalanceIn *in, PianoChargeBalance *o)
{
    zero(o, sizeof *o);
    const int input = in->input_valid && in->bus_mv >= ONLINE_MV;
    if (input) o->in_mw = (int32_t)((int64_t)in->bus_mv * in->ibus_ma / 1000);
    if (in->battery_valid) o->bat_mw = (int32_t)((int64_t)in->vbat_mv * in->ibat_ma / 1000);
    o->spare_ma = input && in->limit_ma > 0 ? in->limit_ma - in->ibus_ma : 0;
    if (!in->battery_valid) {o->verdict = PIANO_CHG_BAL_UNKNOWN; return;}
    /* the system: what the charger passes on (about 90 % of the input; not read) less what the battery takes */
    o->sys_mw = (input ? o->in_mw / 10 * 9 : 0) - o->bat_mw;
    if (!input) o->verdict = PIANO_CHG_BAL_ON_BATTERY;
    else if (in->ibat_ma >= BAL_MOVING_MA) o->verdict = PIANO_CHG_BAL_CHARGING;
    else if (in->ibat_ma <= -BAL_MOVING_MA) o->verdict = PIANO_CHG_BAL_DRAINING;
    else if (in->limit_ma > 0 && o->spare_ma >= BAL_SPARE_MA) o->verdict = PIANO_CHG_BAL_SPARE;
    else o->verdict = PIANO_CHG_BAL_USED_UP;
}

const char *piano_charge_balance_name(int verdict)
{
    static const char *const names[] = {"no battery reading", "on battery", "charging", "NOT CHARGING with input to spare",
                                        "input used up by the system", "draining: the system takes more than the input"};
    return verdict >= 0 && verdict <= PIANO_CHG_BAL_DRAINING ? names[verdict] : "?";
}

int piano_charge_write_allowed(const PianoChargeConfig *c, uint32_t property, uint32_t value, uint8_t bytes)
{
    switch (property) {
    case PIANO_CHG_ENABLE: return bytes == 1 && value <= 1;
    case PIANO_CHG_FCC:
        return bytes == 4 && value >= 100 &&
               value <= (hv_caps(c) ? 4000u : c->strict_contract ? umin(fcc_cap(c),1500) : fcc_cap(c));
    case PIANO_CHG_ICL: return bytes == 4 && (value >= PIANO_CHG_ICL_DEFAULT || (!value && piano_charge_pump(c))) &&
               value <= piano_charge_icl_max(c);
    case PIANO_CHG_AICL_ENABLE: case PIANO_CHG_RERUN_AICL:
        return bytes == 1 && value == 1 && piano_charge_source_aicl(c);
    case PIANO_CHG_RESTART_AICL: return bytes == 1 && value == 1 && piano_charge_pump(c);
    case PIANO_CHG_FV:
        return bytes == 4 && (value == PIANO_CHG_FV_DEFAULT ||
                              (c->full_charge && !c->strict_contract && (value == PIANO_CHG_FV_FULL || value == PIANO_CHG_FV_HOT)) ||
                              (warm_float(c) && value == PIANO_CHG_FV_HOT) ||
                              (c->stock_table && value == PIANO_CHG_FV_COLD) ||
                              (piano_charge_pd_buck(c) && value == PIANO_CHG_FV_FULL) ||
                              (piano_charge_pump(c) && value == PIANO_CHG_FV_PUMP));
    case PIANO_CHG_PD_FIXED: return bytes == 4 && (value == 5000 || (c->hv && value == HV_MV));
    case PIANO_CHG_QC_VOLT: return bytes == 4 && (c->qc3 || (c->qc && c->strict_contract)) && (value == 5000 || value == HV_MV);
    case PIANO_CHG_PPS: {
        const uint32_t mv = (value >> 16) * 20, ma = (value & 0xffffu) * 50;
        if (piano_charge_fixed_ma(value))
            return bytes == 4 && stock_pd(c) && c->strict_contract && c->hv && ma > HV_PD_ROW_MA && ma <= PIANO_CHG_ICL_ABS_MAX;
        return bytes == 4 && piano_charge_pps_enabled(c) && mv == HV_MV &&
               ma >= HV_PPS_MIN_MA && ma <= (piano_charge_pd_buck(c) ? PIANO_CHG_PD_REQUEST_MAX_MA : HV_PPS_MAX_MA);
    }
    default: return 0;
    }
}

/* ------------------------------------------------------------------------------------------------------------------ the state */
int piano_charge_write_slot(uint32_t property)
{
    switch (property) {
    case PIANO_CHG_ENABLE: return PIANO_CHG_S_ENABLE;
    case PIANO_CHG_FCC: return PIANO_CHG_S_FCC;
    case PIANO_CHG_ICL: return PIANO_CHG_S_ICL;
    case PIANO_CHG_PD_FIXED: case PIANO_CHG_PPS: case PIANO_CHG_QC_VOLT: return PIANO_CHG_S_VOLT;   /* QC: charge/pd1 */
    case PIANO_CHG_FV: return PIANO_CHG_S_FV;
    case PIANO_CHG_AICL_ENABLE: return PIANO_CHG_S_AICL;
    case PIANO_CHG_RERUN_AICL: case PIANO_CHG_RESTART_AICL: return PIANO_CHG_S_AICL_RUN;
    default: return -1;
    }
}

static void reset_tries(PianoChargeState *s)
{
    for (unsigned i = 0; i < PIANO_CHG_SLOTS; ++i) s->tries[i] = s->mismatch[i] = s->rewrites[i] = 0;
}

int piano_charge_slot(uint32_t property, uint32_t value)
{
    return property == PIANO_CHG_PPS && piano_charge_fixed_ma(value) ? PIANO_CHG_S_FIXED_MA : piano_charge_write_slot(property);
}

/* A new step (or none): what was seen at the old one does not count for it. */
static void ramp_moved(PianoChargeState *s)
{
    s->ramp_taken_ms = 0;
    s->ramp_waits_shown = 0;
    s->ramp_aicl_ma = 0;
    s->ramp_aicl_ms = 0;
}

static void ramp_restart(PianoChargeState *s)
{
    s->ramp_ma = 0;
    s->ramp_step_ms = 0;
    s->ramp_decisions = s->ramp_fine = 0;
    ramp_moved(s);
}

/* The charging restart back to idle; with count also its budget (a new attach, a wake, a new generation). */
static void kick_reset(PianoChargeState *s, int count)
{
    s->kick_stage = PIANO_CHG_KICK_IDLE;
    s->kick_idle_ms = 0;
    if (count) {s->recover_5v = 0; s->kick_count = 0; s->kick_ms = 0; s->kick_result = 0;}
}

/* The restart's 0 is held KICK_OFF_MS before the enable's rule lifts it (only there: a detach, a sleep or a shutdown lifts it at once). */
static int kick_holding(const PianoChargeState *s, uint64_t now)
{
    return s->kick_stage == PIANO_CHG_KICK_STOPPING && now < s->kick_ms + KICK_OFF_MS;
}

/* The firmware is on its defaults (a new generation) or has to be told everything again (a wake): forget what it took. What is
 * about the battery (the battery-health hysteresis, a stop of ours that may still be in force) is kept. */
static void forget(const PianoChargeConfig *c, PianoChargeState *s, uint64_t now)
{
    s->icl_set = s->fcc_set = s->fv_set = 0;
    s->aicl_enabled = s->restart_aicl = 0;
    s->aicl_ran_ma = 0;
    s->enable_set = UNKNOWN_ENABLE;
    s->volt_set_prop = s->volt_set_value = s->volt_want_prop = s->volt_want_value = 0;
    s->touched = s->pending = 0;
    reset_tries(s);
    s->hv = PIANO_CHG_HV_OFF;
    s->hv_pps = s->pps_acked = s->pps_failed = s->pps_buck_refused = s->fixed_ma_asked = 0;
    s->hv_qc = 0;
    s->hv_list = 0;
    s->hv_ma = 0;
    s->hv_on_ms = 0;
    s->hv_renegs = s->hv_checks = 0;
    const uint32_t wait = c->strict_contract ? 0 : HV_WAIT_MS;
    if (s->hv_retry_ms < now + wait) s->hv_retry_ms = now + wait;
    s->attached = 0;
    s->type = -1;
    s->handover_fault = 0;
    s->wedge_checks = 0;
    s->wedge_since_ms = 0;
    s->rp_taken_ms = 0;   /* the trust itself and its strikes are about the source and stay */
    ramp_restart(s);      /* start from the row; the failed step's ceiling and retry deadline stay */
    kick_reset(s, 1);     /* a stop of the restart that may be in force is s->disabled's: lifted by the enable's rules */
}

void piano_charge_init(PianoChargeState *s)
{
    zero(s, sizeof *s);
    s->type = -1;
    s->enable_set = UNKNOWN_ENABLE;
    s->charge_ok = 1;
}

void piano_charge_ack(PianoChargeState *s, uint32_t property, uint32_t value, int32_t retcode)
{
    const int slot = piano_charge_slot(property, value);
    if (slot < 0) return;
    if (slot == PIANO_CHG_S_FIXED_MA) {   /* the answer says nothing: the request the source accepted does (strict_hv) */
        s->pending &= (uint8_t)~(1u << slot);
        s->fixed_ma_asked = (uint8_t)(value & 0xffu);
        return;
    }
    if (property == PIANO_CHG_PPS && s->volt_want_prop == property && s->volt_want_value == value &&
        (s->pending & (1u << slot))) {
        if (retcode) s->pps_failed = 1;
        else {s->pps_acked = 1; s->hv_asked_ms = s->pending_ms[slot];}
    }
    s->pending &= (uint8_t)~(1u << slot);
    if (retcode) {
        if (s->sleeping) s->handover_fault = 1;
        if (s->tries[slot] < 255) s->tries[slot]++;
        if (s->tries[slot] == TRIES) s->events |= PIANO_CHG_EV_GAVE_UP;
        return;
    }
    s->tries[slot] = 0;
    s->mismatch[slot] = 0;
    s->touched |= (uint8_t)(1u << slot);
    switch (slot) {
    case PIANO_CHG_S_ENABLE:
        s->enable_set = (uint8_t)value;
        if (value) s->disabled = 0;
        break;
    case PIANO_CHG_S_FCC: s->fcc_set = value; break;
    case PIANO_CHG_S_ICL:
        if (s->icl_set != value) s->aicl_ran_ma = 0;
        s->icl_set = value;
        if (s->aicl_floor && value > s->aicl_floor)
            s->aicl_watch_ms = s->pending_ms[slot];
        break;
    case PIANO_CHG_S_AICL: s->aicl_enabled = 1; break;
    case PIANO_CHG_S_AICL_RUN:
        if (property == PIANO_CHG_RESTART_AICL) s->restart_aicl = 0;
        s->aicl_ran_ma = s->icl_set;
        break;
    case PIANO_CHG_S_VOLT: s->volt_set_prop = property; s->volt_set_value = value; break;
    case PIANO_CHG_S_FV:
        s->fv_set = value;
        if (value == PIANO_CHG_FV_DEFAULT) s->touched &= (uint8_t)~(1u << PIANO_CHG_S_FV);   /* the firmware's own again */
        break;
    }
}

/* One write into the plan, if it is not in flight, not given up, allowed and there is room. */
static void plan_write(const PianoChargeConfig *c, PianoChargeState *s, PianoChargePlan *p, uint64_t now, int slot,
                       uint32_t property, uint32_t value, uint8_t bytes)
{
    if (!c->writes) return;
    if (s->want[slot] != value) {s->want[slot] = value; s->tries[slot] = 0; s->rewrites[slot] = 0;}
    if (s->pending & (1u << slot)) return;
    if (s->tries[slot] >= TRIES) return;
    if (!piano_charge_write_allowed(c, property, value, bytes)) {p->events |= PIANO_CHG_EV_REFUSED; return;}
    if (p->writes >= PIANO_CHG_MAX_WRITES) return;
    PianoChargeWrite *w = &p->write[p->writes++];
    w->property = property;
    w->value = value;
    w->bytes = bytes;
    w->slot = (uint8_t)slot;
    s->pending |= (uint8_t)(1u << slot);
    s->pending_ms[slot] = now;
    if (slot == PIANO_CHG_S_ENABLE && !value) s->disabled = 1;   /* a disable may reach the firmware: ours to lift */
}

/* A value the firmware took, held against its read-back: two disagreeing read-backs in a row forget it (it is written again),
 * at most REWRITES times; then the slot is left alone. */
static int still_taken(PianoChargeState *s, PianoChargePlan *p, int slot, int readback_valid, int agrees)
{
    if (!readback_valid || agrees) {s->mismatch[slot] = 0; return 1;}
    if (++s->mismatch[slot] < MISMATCHES) return 1;
    s->mismatch[slot] = 0;
    if (++s->rewrites[slot] >= REWRITES) {
        if (s->tries[slot] < TRIES) p->events |= PIANO_CHG_EV_READBACK;
        s->tries[slot] = TRIES;
        return 1;
    }
    return 0;
}

static int volt_raised(const PianoChargeState *s)
{
    const int want = s->volt_want_prop && !((s->volt_want_prop == PIANO_CHG_PD_FIXED || s->volt_want_prop == PIANO_CHG_QC_VOLT) &&
                                            s->volt_want_value == 5000);
    const int set = s->volt_set_prop && !((s->volt_set_prop == PIANO_CHG_PD_FIXED || s->volt_set_prop == PIANO_CHG_QC_VOLT) &&
                                           s->volt_set_value == 5000);
    return want || set || s->hv == PIANO_CHG_HV_ASKED || s->hv == PIANO_CHG_HV_ON;
}

static void want_volt(PianoChargeState *s, uint32_t property, uint32_t value)
{
    s->volt_want_prop = property;
    s->volt_want_value = value;
}

/* The 5 V request of the session in force: 0x2011 for a QC source (cfg.qc), vSafe5V (0x21018) otherwise. */
static uint32_t withdraw_prop(const PianoChargeState *s)
{
    return s->hv_qc || s->volt_set_prop == PIANO_CHG_QC_VOLT || s->volt_want_prop == PIANO_CHG_QC_VOLT ? PIANO_CHG_QC_VOLT
                                                                                                       : PIANO_CHG_PD_FIXED;
}

static void want_5v(PianoChargeState *s)
{
    if (volt_raised(s)) want_volt(s, s->hv_qc ? PIANO_CHG_QC_VOLT : PIANO_CHG_PD_FIXED, 5000);
    s->hv = s->hv == PIANO_CHG_HV_BLOCKED ? PIANO_CHG_HV_BLOCKED : PIANO_CHG_HV_OFF;
    s->hv_ma = 0;
}

static void plan_volt(const PianoChargeConfig *c, PianoChargeState *s, PianoChargePlan *p, uint64_t now)
{
    if (!s->volt_want_prop) return;
    const uint8_t before = p->writes;
    const int same = s->volt_set_prop == s->volt_want_prop && s->volt_set_value == s->volt_want_value;
    const int refresh = s->volt_want_prop == PIANO_CHG_PPS && s->hv == PIANO_CHG_HV_ON &&
                        now >= s->hv_asked_ms + PPS_REFRESH_MS;
    const int retry_5v = same && !s->sleeping && s->hv_pps && s->volt_want_prop == PIANO_CHG_PD_FIXED && s->volt_want_value == 5000 &&
                         s->contract_transition && now >= s->pending_ms[PIANO_CHG_S_VOLT] + PPS_WITHDRAW_RETRY_MS &&
                         s->rewrites[PIANO_CHG_S_VOLT] < REWRITES - 1;
    if (same && !refresh && !retry_5v) return;
    plan_write(c, s, p, now, PIANO_CHG_S_VOLT, s->volt_want_prop, s->volt_want_value, 4);
    if (retry_5v && p->writes != before) s->rewrites[PIANO_CHG_S_VOLT]++;
}

/* The temperatures: the warmest and the coolest of the firmware's pack reading, the two gauges and the battery thermistor. */
typedef struct {int valid; int32_t warm, cool;} Temps;
static int packs_valid(const PianoChargeInput *in)
{
    return (in->valid & PIANO_CHG_IN_GAUGES) && in->t_warm_dc > -400 && in->t_warm_dc < 900 && in->t_cool_dc > -400 &&
           in->t_cool_dc <= in->t_warm_dc;
}
/* The PMIC ADC validates thermistors over the inclusive -40..125 C range. A reading above the
 * pack gauge's range is still evidence for the hot stop. */
static int board_valid(const PianoChargeInput *in, uint32_t bit, int32_t dc)
{
    return (in->valid & bit) && dc >= -400 && dc <= 1250;
}
static int ntc_valid(const PianoChargeInput *in) {return board_valid(in, PIANO_CHG_IN_NTC, in->t_ntc_dc);}
static Temps temps(const PianoChargeInput *in, PianoChargeState *s)
{
    Temps t = {0, 0, 0};
    if ((in->valid & PIANO_CHG_IN_TBAT) && in->tbat_c > -20 && in->tbat_c < 80) {t.valid = 1; t.warm = t.cool = in->tbat_c;}
    if (packs_valid(in)) {
        const int32_t w = floor_c(in->t_warm_dc), k = floor_c(in->t_cool_dc);
        if (!t.valid || w > t.warm) t.warm = w;
        if (!t.valid || k < t.cool) t.cool = k;
        t.valid = 1;
    }
    if (ntc_valid(in)) {
        const int32_t n = s->ntc_last_c = floor_c(in->t_ntc_dc);
        if (!t.valid || n > t.warm) t.warm = n;
        if (!t.valid || n < t.cool) t.cool = n;
        t.valid = 1;
    } else if (t.valid && s->ntc_last_c >= TERM_COOL_C && s->ntc_last_c > t.warm) {
        /* An absent NTC with usable pack gauges cannot release its warm limits. */
        t.warm = s->ntc_last_c;
    }
    return t;
}

static int skin_valid(const PianoChargeInput *in)
{
    return (in->valid & PIANO_CHG_IN_SKIN) && in->t_skin_dc > -400 && in->t_skin_dc < 1250;
}

static int gauge_fresh(const PianoChargeInput *in, uint64_t now);

/* The board thermistors: stock's rows and rules only. A hold starts on one reading and ends only on readings: a connector that stops
 * reading while hot keeps the hold (unknown, never cool). */
static void board_check(const PianoChargeInput *in, PianoChargeState *s, PianoChargePlan *p)
{
    piano_skin_level(&s->skin_stage, skin_valid(in), in->t_skin_dc, in->display_dark);
    const uint8_t was = s->contact_trip;
    contacts(in, s, board_valid(in, PIANO_CHG_IN_CONN1, in->t_conn1_dc), board_valid(in, PIANO_CHG_IN_CONN2, in->t_conn2_dc));
    if (s->contact_trip != was) p->events |= was ? PIANO_CHG_EV_CONN_COOL : PIANO_CHG_EV_CONN_HOT;
    /* the battery thermistor against the packs (else the firmware's reading): logged once per episode */
    if (ntc_valid(in) && (packs_valid(in) || ((in->valid & PIANO_CHG_IN_TBAT) && in->tbat_c > -20 && in->tbat_c < 80))) {
        const int32_t n = floor_c(in->t_ntc_dc), other = packs_valid(in) ? floor_c(in->t_warm_dc) : in->tbat_c;
        const int32_t d = n > other ? n - other : other - n;
        if (d > NTC_APART_C) {
            if (!s->ntc_apart) p->events |= PIANO_CHG_EV_NTC_APART;
            s->ntc_apart = 1;
        } else {
            s->ntc_apart = 0;
        }
    }
}

/* The most a PPS request of the buck names: the RDO reserves the source's capacity, the input row governs the draw. */
static uint32_t pps_request_max(const PianoChargeConfig *c)
{
    return !hv_caps(c) ? HV_PD_ROW_MA : piano_charge_pd_buck(c) ? PIANO_CHG_PD_REQUEST_MAX_MA : HV_PPS_MAX_MA;
}

int piano_charge_pps_expired(const PianoChargeState *s, uint64_t now)
{
    return s->volt_want_prop == PIANO_CHG_PPS && now >= s->hv_asked_ms + PPS_EXPIRE_MS;
}

int piano_charge_pps_due(const PianoChargeState *s, uint64_t now)
{
    if (s->volt_want_prop != PIANO_CHG_PPS) return 0;
    return s->pps_failed || piano_charge_pps_expired(s, now) ||
           (s->hv == PIANO_CHG_HV_ON && !(s->pending & (1u << PIANO_CHG_S_VOLT)) &&
            now >= s->hv_asked_ms + PPS_REFRESH_MS);
}

static int strict_contract(const PianoChargeInput *in);

/* No 9 V asked or in force: the 5 V contract's own current, whatever the reason and also while the next 9 V request waits. That
 * request lowers the input behind its barrier first. */
static int hv_settled_5v(const PianoChargeConfig *c, const PianoChargeState *s)
{
    return !c->hv || s->hv == PIANO_CHG_HV_BLOCKED || s->hv == PIANO_CHG_HV_OFF;
}

/* charge/mipps2: the fixed vSafe5V object's current of the latest 0x21011 list (the Ubuntu port's xiaomi_mca_pd_5v_ma, v1.4.0
 * L1776-1787: a fixed 5 V PDO only, never an APDO), 0 when none is listed */
static uint32_t vsafe5v_ma(const PianoChargeInput *in)
{
    if (!(in->valid & PIANO_CHG_IN_PDOS)) return 0;
    for (unsigned i = 0; i < in->pdos && i < 7; ++i)
        if (in->pdo[i][0] == 5000 && in->pdo[i][1] == 5000 && in->pdo[i][2]) return in->pdo[i][2];
    return 0;
}

unsigned piano_charge_listed_object(const PianoChargeInput *in, int pps, uint32_t mv, uint32_t ma)
{
    unsigned best = 0;
    uint32_t best_ma = 0;
    if (!(in->valid & PIANO_CHG_IN_PDOS)) return 0;
    for (unsigned i = 0; i < in->pdos && i < 7; ++i) {
        const uint32_t lo = in->pdo[i][0], hi = in->pdo[i][1], cap = in->pdo[i][2];
        if (!lo || !hi || !cap || cap < ma) continue;
        if (!pps && lo == mv && hi == mv && (in->valid & PIANO_CHG_IN_PDO_CANON)) {
            unsigned rank = 1;   /* the canonical table's position: 1 + the fixed objects below this voltage */
            for (unsigned j = 0; j < in->pdos && j < 7; ++j)
                if (in->pdo[j][0] && in->pdo[j][0] == in->pdo[j][1] && in->pdo[j][2] && in->pdo[j][0] < mv) ++rank;
            return rank;
        }
        if (!pps && lo == mv && hi == mv) return i + 1;
        if (pps && lo < hi && lo <= mv && hi >= mv && cap > best_ma) {best = i + 1; best_ma = cap;}
    }
    return best;
}

const char *piano_charge_ladder_name(int stage)
{
    switch (stage) {
    case PIANO_CHG_LAD_NONE: return "no source";
    case PIANO_CHG_LAD_5V: return "5 V";
    case PIANO_CHG_LAD_5V_CONTRACT: return "5 V contract";
    case PIANO_CHG_LAD_MIPPS: return "MiPPS at 5 V";
    case PIANO_CHG_LAD_5V_READY: return "5 V ready";
    case PIANO_CHG_LAD_9V_ASKED: return "9 V asked";
    case PIANO_CHG_LAD_9V: return "9 V";
    default: return "?";
    }
}

/* At fixed 5 V the selected RDO, rather than an MCA offer or Rp, authorizes PD current. Keep the same opt-in ceiling,
 * connector check and measured steps as the non-PD path. Voltage withdrawal must finish before this budget is used. */
static uint32_t contract_5v_budget(const PianoChargeConfig *c, const PianoChargeInput *in, const PianoChargeState *s)
{
    if (!c->strict_contract || !hv_settled_5v(c, s) || !ramped(c) || !strict_contract(in) ||
        !(in->valid & PIANO_CHG_IN_SOURCE) || !(in->contract_protocol == 1 || in->contract_protocol == 2) ||
        in->contract_mv < 4500 || in->contract_mv >= HV_5V_MAX_MV ||
        !(in->valid & PIANO_CHG_IN_BUS) || in->bus_mv < ONLINE_MV || in->bus_mv >= HV_5V_MAX_MV ||
        s->contract_transition || s->contract_mode_change || volt_raised(s)) return 0;
    /* charge/mipps2: a fixed contract at vSafe5V, or a PPS contract at 5 V on a listed APDO (a verified MiPPS adapter's vendor
     * object); within the RDO, the listed vSafe5V object's current (Ubuntu: min(vSafe5V, 3000)) and the stepped ceiling */
    if (in->contract_protocol == 1 && in->contract_mv != 5000) return 0;
    if (in->contract_protocol == 2 && !piano_charge_listed_object(in, 1, in->contract_mv, in->contract_ma)) return 0;
    const uint32_t v5 = vsafe5v_ma(in);
    return umin(umin(in->contract_ma, v5 ? v5 : in->contract_ma), rp_cap(c));
}

static uint32_t icl_row_5v(const PianoChargeConfig *c, const PianoChargeInput *in, int cls)
{
    const unsigned pdos = (in->valid & PIANO_CHG_IN_PDOS) ? in->pdos : 0;
    /* cfg.stock_table: the stock FLOAT/unknown row is 1000 mA (xiaomi_mca.c), not the 500 mA stage-A row; a PD source's
     * 5 V row follows its 5 V PDO up to 3000 mA within the codec's bound (chgalign round 3 item 4; the rows it does not
     * touch stay under icl_cap, so the bound is the same when stock_table is off) */
    const uint32_t row5 = cls == PIANO_CHG_C_FLOAT && c->stock_table ? 1000u :
                          piano_charge_icl_5v_cap(cls, piano_charge_pdo_5v_ma(in->pdo, pdos), c->stock_table ? PIANO_CHG_ICL_5V_STOCK_MAX : 1500u);
    return umin(row5, c->stock_table ? piano_charge_icl_max(c) : icl_cap(c));
}

/* With no usable PD contract, use the observed Rp and the BC1.2 class.
 * An unknown Rp keeps the never-zero row. Explicit default Rp with no
 * BC1.2 classification gets the SDP row. */
static int typec_fallback_class(const PianoChargeConfig *c, const PianoChargeInput *in, int cls)
{
    if (!piano_charge_source_aicl(c) || !typec_source(in) ||
        (in->valid & PIANO_CHG_IN_PD_UNMAPPED) || strict_contract(in) ||
        !(is_pd(cls) || cls == PIANO_CHG_C_REFUSED || cls == PIANO_CHG_C_TYPEC))
        return cls;
    return in->rp_ma && in->rp_ma < RP_MIN_MA ? PIANO_CHG_C_SDP : PIANO_CHG_C_DCP;
}

/* The 5 V input limit of a class: its row (a PD source's 5 V offer), or with cfg.rp (and with_rp) the Type-C current. */
static uint32_t icl_at_5v(const PianoChargeConfig *c, const PianoChargeInput *in, PianoChargeState *s, PianoChargePlan *p, int cls,
                          int with_rp)
{
    const uint32_t row = icl_row_5v(c, in, cls);
    p->icl_why = PIANO_CHG_ICL_ROW;
    p->rp_ma = 0;
    const uint32_t contract_ma = with_rp && is_pd(cls) ? contract_5v_budget(c, in, s) : 0;
    if (stock_pd(c) && contract_ma) {
        p->icl_why = PIANO_CHG_ICL_CONTRACT_5V;
        return contract_ma;
    }
    if (contract_ma > row) {p->icl_why = PIANO_CHG_ICL_CONTRACT_5V; return contract_ma;}
    if (!with_rp || !c->rp || s->rp_distrust || !(in->valid & PIANO_CHG_IN_TYPEC) || !in->typec_source) return row;
    const uint32_t rp = piano_charge_icl_rp(cls, row, in->rp_ma, rp_cap(c));
    if (rp <= row) return row;
    p->icl_why = PIANO_CHG_ICL_RP;
    p->rp_ma = in->rp_ma;
    return rp;
}

/* Which wait reasons are worth a line: each once per step. */
static void ramp_wait(PianoChargeState *s, PianoChargePlan *p, uint8_t wait)
{
    p->ramp_wait = wait;
    if (wait < PIANO_CHG_RAMP_BUS_LOW) return;   /* writing and holding pass by themselves */
    const uint8_t bit = (uint8_t)(1u << (wait - PIANO_CHG_RAMP_BUS_LOW));
    if (!(s->ramp_waits_shown & bit)) {s->ramp_waits_shown |= bit; p->events |= PIANO_CHG_EV_RAMP_WAIT;}
}

/* One step back immediately. A boot-time transient must not pin this source for the rest of the boot. */
static void ramp_back(PianoChargeState *s, PianoChargePlan *p, uint8_t why, int32_t bus_mv, uint64_t now)
{
    const uint32_t back = s->ramp_fine ? umax(s->ramp_ma - RAMP_FINE_MA, s->ramp_row_ma) :
                                        piano_charge_ramp_back(s->ramp_ma, s->ramp_row_ma);
    s->ramp_back_why = why;
    s->ramp_back_from_ma = s->ramp_ma;
    s->ramp_back_mv = bus_mv;
    if (!s->ramp_ceiling_ma || back < s->ramp_ceiling_ma) s->ramp_ceiling_ma = back;
    s->ramp_retry_ms = now + PIANO_CHG_RAMP_RETRY_MS;
    s->ramp_ma = back;
    s->ramp_step_ms = 0;
    s->ramp_decisions = 0;
    ramp_moved(s);
    p->events |= PIANO_CHG_EV_RAMP_BACK;
    p->ramp_back_why = why;
    p->ramp_back_from_ma = s->ramp_back_from_ma;
    p->ramp_back_mv = bus_mv;
    p->ramp_ceiling_ma = s->ramp_ceiling_ma;
}

static void ramp_expire_ceiling(PianoChargeState *s, uint64_t now)
{
    if (!s->ramp_ceiling_ma || now < s->ramp_retry_ms) return;
    s->ramp_ceiling_ma = 0;
    s->ramp_retry_ms = 0;
    s->ramp_waits_shown = 0;
    /* Give the input slot a new bounded attempt while preserving its ACK and pending writes. */
    s->tries[PIANO_CHG_S_ICL] = s->mismatch[PIANO_CHG_S_ICL] = s->rewrites[PIANO_CHG_S_ICL] = 0;
}

/* The stepped Rp limit (cfg.ramp): from the class row to target (the Rp current within rp_cap and the connector rule) one step at
 * a time. A step goes up only when the one in force was taken, held RAMP_HOLD_MS and RAMP_HOLD_DECISIONS, the bus reads at least
 * RAMP_UP_MV under it and the bus current is within max(100 mA, an eighth) of the limit it is held to (the step, or the firmware's
 * own 0x2029 once that has settled below the step: 1750-1800 under 2000 on the Mac's port, chg-ramp): the system and the battery
 * take what it gives, so more is of use, and the source has just shown it holds this much. A lower target applies at once. A sag
 * below RP_SAG_MV under a step above the row, or the firmware refusing a step three times: one step back and a temporary ceiling (a
 * quick detach: in detached()). After the cool-down the same guards authorize each retry. Returns the input limit to plan. */
static uint32_t ramp(const PianoChargeInput *in, PianoChargeState *s, PianoChargePlan *p, uint64_t now, uint32_t row,
                     uint32_t target, int fine)
{
    s->ramp_fine = (uint8_t)(fine != 0);
    ramp_expire_ceiling(s, now);
    p->ramp_target_ma = target;
    p->ramp_ceiling_ma = s->ramp_ceiling_ma;
    if (s->ramp_ceiling_ma && target > s->ramp_ceiling_ma) target = umax(s->ramp_ceiling_ma, row);
    s->ramp_row_ma = row;
    if (target <= row) {
        if (s->ramp_ma != row) ramp_moved(s);
        s->ramp_ma = row;
        s->ramp_taken_ms = s->ramp_step_ms = 0;
        p->ramp_ma = row;
        ramp_wait(s, p, s->ramp_ceiling_ma ? PIANO_CHG_RAMP_COOLING : PIANO_CHG_RAMP_TOP);
        return row;
    }
    if (s->ramp_ma < row) {s->ramp_ma = row; ramp_moved(s);}      /* the start (or a higher row) */
    if (s->ramp_ma > target) {s->ramp_ma = target; ramp_moved(s);}   /* a lower target: at once */
    const int taken = s->icl_set == s->ramp_ma;
    if (!taken) s->ramp_taken_ms = 0;
    else if (!s->ramp_taken_ms) {s->ramp_taken_ms = now ? now : 1; s->ramp_decisions = 0;}
    else if (s->ramp_decisions < 255) s->ramp_decisions++;
    /* the firmware's own limit under this step: its highest reading, and when that last rose */
    if (!fine && taken && (in->valid & PIANO_CHG_IN_AICL) && in->aicl_ma > (int32_t)s->ramp_aicl_ma) {
        s->ramp_aicl_ma = (uint32_t)in->aicl_ma;
        s->ramp_aicl_ms = now ? now : 1;
    }
    const uint32_t used = taken ? piano_charge_used_limit(s->ramp_ma, s->ramp_aicl_ma, s->ramp_aicl_ma &&
                                                          now >= s->ramp_aicl_ms + AICL_WATCH_MS) : s->ramp_ma;
    p->ramp_used_ma = used;
    if (s->ramp_ma > row) {
        const int sag = taken && (in->valid & PIANO_CHG_IN_BUS) && in->bus_mv < RP_SAG_MV;
        const int refused = !taken && s->want[PIANO_CHG_S_ICL] == s->ramp_ma && s->tries[PIANO_CHG_S_ICL] >= TRIES;
        if (sag || refused) {
            ramp_back(s, p, sag ? PIANO_CHG_BACK_SAG : PIANO_CHG_BACK_REFUSED, in->bus_mv, now);
            p->ramp_ma = s->ramp_ma;
            p->ramp_wait = PIANO_CHG_RAMP_WRITING;
            return s->ramp_ma;
        }
    }
    uint8_t wait;
    if (s->ramp_ma >= target) wait = s->ramp_ceiling_ma ? PIANO_CHG_RAMP_COOLING : PIANO_CHG_RAMP_TOP;
    else if (!taken) wait = PIANO_CHG_RAMP_WRITING;
    else if (now < s->ramp_taken_ms + RAMP_HOLD_MS || s->ramp_decisions < RAMP_HOLD_DECISIONS) wait = PIANO_CHG_RAMP_HOLDING;
    else if (!(in->valid & PIANO_CHG_IN_BUS) || in->bus_mv < (fine ? RAMP_FINE_UP_MV : RAMP_UP_MV)) wait = PIANO_CHG_RAMP_BUS_LOW;
    else if (!(in->valid & PIANO_CHG_IN_IBUS)) wait = PIANO_CHG_RAMP_NO_CURRENT;
    else if (in->ibus_ma + (int32_t)umax(RAMP_USED_MIN_MA, used / 8) < (int32_t)used) wait = PIANO_CHG_RAMP_NOT_USED;
    else {
        p->ramp_from_ma = s->ramp_ma;
        s->ramp_ma = fine ? umin(s->ramp_ma + RAMP_FINE_MA, target) : piano_charge_ramp_next(s->ramp_ma, target);
        s->ramp_step_ms = now ? now : 1;
        ramp_moved(s);
        p->events |= PIANO_CHG_EV_RAMP_STEP;
        wait = PIANO_CHG_RAMP_WRITING;
    }
    ramp_wait(s, p, wait);
    p->ramp_ma = s->ramp_ma;
    return s->ramp_ma;
}

static int source_aicl_5v(const PianoChargeConfig *c, const PianoChargeInput *in, int cls)
{
    if (!piano_charge_source_aicl(c) || cp_buck_owns(in) ||
        !(in->valid & PIANO_CHG_IN_BUS) || in->bus_mv >= HV_5V_MAX_MV) return 0;
    if (stock_pd(c) && is_pd(cls) && strict_contract(in)) return in->contract_mv < HV_5V_MAX_MV;
    return cls >= PIANO_CHG_C_SDP && cls <= PIANO_CHG_C_TYPEC &&
           !(in->valid & (PIANO_CHG_IN_CONTRACT | PIANO_CHG_IN_PD_UNMAPPED));
}

/* Enable AICL and apply the source's own current with it. Rerun detection once the vote is in force, then leave the ceiling in place
 * so the PMIC can track the source as system load changes. Only a measured sag, a lost bus or a refused vote starts the steps. */
static uint32_t source_icl(const PianoChargeConfig *c, const PianoChargeInput *in, PianoChargeState *s,
                           PianoChargePlan *p, const Temps *t, uint64_t now, uint32_t target)
{
    const uint32_t row = is_pd(p->cls) ? umin(target, 500) : icl_row_5v(c, in, p->cls);
    if (s->contract_transition || (in->contract_notify_pending && !typec_source(in)) || s->contact_trip ||
        !gauge_fresh(in, now) || !t->valid) {
        ramp_restart(s);
        return row;
    }
    const uint32_t floor = PIANO_CHG_ICL_DEFAULT;
    ramp_expire_ceiling(s, now);
    const uint32_t hw_target = s->ramp_ceiling_ma ? umin(target, s->ramp_ceiling_ma) : target;
    const int result = (in->valid & PIANO_CHG_IN_AICL) && in->aicl_ma >= (int32_t)floor &&
                       in->aicl_ma <= (int32_t)hw_target + ICL_SLACK_MA;
    const unsigned enable = PIANO_CHG_S_AICL, rerun = PIANO_CHG_S_AICL_RUN, input = PIANO_CHG_S_ICL;
    const int refused_icl = s->want[input] == hw_target && s->tries[input] >= TRIES;
    if (!s->aicl_collapsed && !refused_icl && in->bus_mv >= RP_SAG_MV) {
        s->aicl_floor = row;   /* a vote above it is watched for 10 s: the bus lost under it is a collapse */
        if (s->ramp_fine || hw_target <= row) ramp_restart(s);
        /* The source advertises this current (its contract or its Rp), so the vote does not wait for the enable to read back (X writes
         * both at once for a PD or Type-C source; 0x2012 reads 0 on this tablet after a write it took). */
        const int aicl_read = (in->valid & PIANO_CHG_IN_HW_AICL) != 0;
        if (!aicl_read || in->hw_aicl != 1) {
            if (aicl_read && !s->aicl_enabled && s->tries[enable] < TRIES) plan_write(c, s, p, now, enable, PIANO_CHG_AICL_ENABLE, 1, 1);
        } else {
            s->aicl_enabled = 1;
            const int at_target = !(s->pending & (1u << input)) && (in->valid & PIANO_CHG_IN_ICL) &&
                                  in->icl_ma >= (int32_t)hw_target - ICL_SLACK_MA && in->icl_ma <= (int32_t)hw_target + ICL_SLACK_MA;
            const int scanned = s->aicl_ran_ma == hw_target;
            if (s->icl_set == hw_target && at_target && !scanned && s->tries[rerun] < TRIES)
                plan_write(c, s, p, now, rerun, PIANO_CHG_RERUN_AICL, 1, 1);
            if (scanned && result) p->ramp_used_ma = umin(hw_target, (uint32_t)in->aicl_ma);
        }
        if (hw_target > row && s->ramp_ma != hw_target) {
            s->ramp_ma = hw_target;
            s->ramp_row_ma = row;
            s->ramp_step_ms = now ? now : 1;
        }
        return hw_target;
    }
    s->aicl_collapsed = 1;
    if (!s->ramp_fine) {
        ramp_restart(s);
        s->ramp_ma = umin(target, is_pd(p->cls) ? RP_MIN_MA : row);   /* X: 1500 mA after a collapse */
        if (in->bus_mv < RP_SAG_MV) {
            const uint32_t applied = s->icl_set ? s->icl_set :
                (in->valid & PIANO_CHG_IN_ICL) && in->icl_ma >= (int32_t)floor ? (uint32_t)in->icl_ma : floor;
            s->ramp_ma = umin(s->ramp_ma, applied);
            if (result && (uint32_t)in->aicl_ma < s->ramp_ma) s->ramp_ma = (uint32_t)in->aicl_ma;
        }
    }
    return ramp(in, s, p, now, floor, target, 1);
}

/* The connector's hold on top of any limit. */
static uint32_t board_cap(const PianoChargeState *s, PianoChargePlan *p, uint32_t icl)
{
    if (s->contact_trip && icl > CONN_ICL_MA) {p->icl_why = PIANO_CHG_ICL_CONN; p->rp_ma = 0; return CONN_ICL_MA;}
    return icl;
}

static int soc_valid(const PianoChargeInput *in)
{
    return (in->valid & PIANO_CHG_IN_GAUGES) && in->soc_max_pct >= 0 && in->soc_max_pct <= 100;
}

static int gauge_fresh(const PianoChargeInput *in, uint64_t now)
{
    return soc_valid(in) && packs_valid(in) && (!in->gauge_ms ||
           (in->gauge_ms <= now && now - in->gauge_ms <= 65000));
}

/* Current UCSI session authorization. Source advertisements alone never authorize draw. */
static int strict_contract(const PianoChargeInput *in);

/* T-14b (owner 2026-11-23 19:25, live y10 reads 19:26/19:32): a UCSI notification also reports the completion of our own periodic
 * status GET, and the contract is withheld from the input until its CCI read resolves it (ChargeContract.h, ChargeLink::fill). A
 * decision in that window used to count as "no contract": ICL 100 / FCC 500 (the notify-observing transition and the PD clamp),
 * and the next fresh snapshot armed the recheck barrier (ICL/FCC 500, fallback READBACK) - every cycle on a steady 9 V contract,
 * with the firmware's input walk restarting from 100 mA each time. Such a decision now holds the limits in force when everything
 * else is steady: the last decision had a valid contract, the notification is young and not repeated past NOTIFY_HOLD_MAX, no
 * transition, mode change or voltage write is under way, the bus is where the session is (7.6-10 V at 9 V, below 6 V at 5 V)
 * and the gauges are fresh. Nothing goes up in a hold; the board holds and a stop still go down. */
/* What a hold keeps: a limit the last decision (a valid contract's) planned and the firmware has not answered yet, else the
 * answered one. The planned write stays queued and is not planned again in the hold. Holding the answered value alone made a
 * hold and the contract decision after it disagree for as long as the write waited (captured 2026-12-13: 500 and 100 mA in
 * turn, 43 times in 24 s, and every queued write of the contract decision cancelled by the hold's lower plan). */
static uint32_t held_limit(const PianoChargeState *s, int slot, uint32_t set)
{
    return (s->pending & (1u << slot)) && s->want[slot] ? s->want[slot] : set;
}

static int notify_hold(const PianoChargeConfig *c, const PianoChargeInput *in, const PianoChargeState *s, const Temps *t,
                       uint64_t now, int charge_ok)
{
    /* the burst's first notification bounds the hold (a renewed notify_ms never extends it; strict_hv's 5 s bound counts from it
     * too); a stop of any kind is no steady state: the normal path ends the session */
    const uint64_t since = s->contract_notify_seen && s->contract_notify_since < in->contract_notify_ms ? s->contract_notify_since
                                                                                                       : in->contract_notify_ms;
    if (!charge_ok || !c->strict_contract || cp_buck_owns(in) || !in->contract_notify_pending ||
        (in->valid & PIANO_CHG_IN_CONTRACT) || !s->contract_ok ||
        !s->attached || !held_limit(s, PIANO_CHG_S_ICL, s->icl_set) || !held_limit(s, PIANO_CHG_S_FCC, s->fcc_set) ||
        s->notify_holds >= NOTIFY_HOLD_MAX ||
        s->contract_transition || s->contract_mode_change || s->contract_recheck || (s->pending & (1u << PIANO_CHG_S_VOLT)) ||
        now < since || now - since >= NOTIFY_HOLD_MS || !(in->valid & PIANO_CHG_IN_BUS) ||
        !gauge_fresh(in, now) ||
        ((in->valid & PIANO_CHG_IN_TYPE) && in->type != s->type)) return 0;
    if (s->hv == PIANO_CHG_HV_ON) {
        if (c->mipps_required && !s->hv_qc && !(in->valid & (PIANO_CHG_IN_PD_AUTH | PIANO_CHG_IN_PD_STANDARD))) return 0;
        if (piano_charge_pd_buck(c) && !s->hv_qc &&
            ((in->safety & PIANO_CHG_SAFE_ALL) != PIANO_CHG_SAFE_ALL || !t->valid || s->contact_trip ||
             !(in->valid & PIANO_CHG_IN_VERIFY) || in->verify)) return 0;
        if (s->hv_pps && c->hv == 2) return 0;
        if (s->hv_pps && (!piano_charge_pps_enabled(c) || piano_charge_pps_expired(s, now) || s->pps_failed ||
                         (in->safety & PIANO_CHG_SAFE_ALL) != PIANO_CHG_SAFE_ALL || !t->valid || s->contact_trip)) return 0;
        return in->bus_mv >= HV_MIN_MV && in->bus_mv <= HV_MAX_MV;
    }
    return (s->hv == PIANO_CHG_HV_OFF || s->hv == PIANO_CHG_HV_BLOCKED) && !volt_raised(s) &&
           in->bus_mv >= (s->pd_5v_sag ? RP_SAG_MV : ONLINE_MV) && in->bus_mv < HV_5V_MAX_MV;
}

static int strict_contract(const PianoChargeInput *in)
{
    return (in->valid & PIANO_CHG_IN_CONTRACT) && !in->contract_notify_pending && in->contract_generation &&
           in->contract_link_generation == in->generation &&
           (in->contract_protocol == 1 || in->contract_protocol == 2) &&
           in->contract_mv >= 4500 && in->contract_mv <= 10000 &&
           in->contract_ma >= PIANO_CHG_ICL_DEFAULT && in->contract_ma <= 5000;
}

/* charge/mipps2 (MIPPS-RDO.md): a fresh PD sink status whose RDO does not decode against the firmware's 0x21011 list (ChargeLink:
 * PIANO_CHG_IN_PD_UNMAPPED; a verified MiPPS adapter's vendor object), and the bus reads 5 V. The Ubuntu port's PD rule at 5 V applies
 * there (xiaomi_mca_5v_input: xiaomi_mca_pd_5v_ma, a 5000/5000 entry at any slot, else 500; min 3000): the class row from that, never
 * the 100 mA of an unknown contract. It is no contract: no 9 V, no PPS, no pump, and above the 5 V window nothing changes. */
static int pd_unmapped_5v(const PianoChargeInput *in)
{
    return (in->valid & PIANO_CHG_IN_PD_UNMAPPED) && !strict_contract(in) && (in->valid & PIANO_CHG_IN_BUS) &&
           in->bus_mv >= ONLINE_MV && in->bus_mv < HV_5V_MAX_MV;
}

/* Its input: the class's 5 V row from the list's fixed 5000/5000 object at any position (Ubuntu: the buck's 5 V path uses a fixed
 * PDO, never a PPS APDO), else the row's 500 mA; within the configured ceiling. */
static uint32_t pd_unmapped_row(const PianoChargeConfig *c, const PianoChargeInput *in, PianoChargePlan *p, int cls)
{
    uint32_t ma = 0;
    for (unsigned i = 0; (in->valid & PIANO_CHG_IN_PDOS) && i < in->pdos && i < 7; ++i)
        if (in->pdo[i][0] == 5000 && in->pdo[i][1] == 5000 && in->pdo[i][2] >= PIANO_CHG_ICL_DEFAULT) {ma = in->pdo[i][2]; break;}
    p->icl_why = PIANO_CHG_ICL_ROW;
    p->rp_ma = 0;
    return umin(piano_charge_icl_5v_cap(cls, ma, c->stock_table ? PIANO_CHG_ICL_5V_STOCK_MAX : 1500u),
                c->stock_table ? piano_charge_icl_max(c) : icl_cap(c));
}

/* The input current on both sides of a voltage change: what the source gives at the old and the new voltage, 1600 mA at most
 * (HV_BARRIER_MA). budget: the current at the voltage to come, 0 for vSafe5V: then the listed 5 V object's, or 500 mA when neither a
 * contract nor a list says what 5 V carries. The charge current stays: the input limit alone holds the source's load. */
static uint32_t barrier_ma(const PianoChargeInput *in, uint32_t budget)
{
    const int contract = strict_contract(in);
    uint32_t ma = HV_BARRIER_MA;
    if (contract) ma = umin(ma, in->contract_ma);
    if (!budget) {
        budget = (in->valid & PIANO_CHG_IN_PDOS) ? piano_charge_pdo_5v_ma(in->pdo, in->pdos) : 0;
        if (!budget && !contract) budget = 500;
    }
    return umax(budget ? umin(ma, budget) : ma, PIANO_CHG_ICL_DEFAULT);
}

static int strict_barrier(const PianoChargeInput *in, const PianoChargeState *s)
{
    const uint32_t ma = s->transition_ma ? s->transition_ma : 500;
    return s->icl_set && s->icl_set <= ma &&
           (in->valid & PIANO_CHG_IN_ICL) && in->icl_ma >= 0 && (uint32_t)in->icl_ma <= ma &&
           !(s->pending & (1u << PIANO_CHG_S_ICL));
}

/* A raised voltage lost, or not reached: see HV_AGAIN_MS. */
static void hv_failed(PianoChargeState *s, uint64_t now)
{
    const uint32_t wait = !s->hv_fails ? 0 : s->hv_fails > 5 ? HV_BACKOFF_MAX_MS : umin(HV_AGAIN_MS << (s->hv_fails - 1), HV_BACKOFF_MAX_MS);
    if (s->hv_fails < 255) s->hv_fails++;
    s->hv_backoff_until_ms = now + wait;
    s->hv_on_ms = 0;
}

static void hv_forgiven(PianoChargeState *s)
{
    s->hv_fails = 0;
    s->hv_backoff_until_ms = 0;
}

/* Pump state is read-only here. Neither raising nor lowering the source is safe while another stage may be pumping. */
static int strict_voltage_ready(const PianoChargeConfig *c, const PianoChargeInput *in, const PianoChargeState *s)
{
    return !c->strict_contract || (!cp_buck_owns(in) && (in->safety & PIANO_CHG_SAFE_CP_OFF) &&
                                  (!s->contract_transition || strict_barrier(in, s)));
}

static void strict_fallback(const PianoChargeInput *in, PianoChargeState *s, PianoChargePlan *p, uint8_t reason)
{
    p->fallback = reason;
    const int withdrawal_pending = s->volt_want_prop == PIANO_CHG_PD_FIXED && s->volt_want_value == 5000 &&
                                   (s->volt_set_prop != PIANO_CHG_PD_FIXED || s->volt_set_value != 5000 ||
                                    (s->pending & (1u << PIANO_CHG_S_VOLT)));
    const int raised = volt_raised(s) || withdrawal_pending ||
                       s->stale_withdraw ||
                       ((in->valid & PIANO_CHG_IN_BUS) && in->bus_mv >= HV_5V_MAX_MV) ||
                       (strict_contract(in) && in->contract_mv >= HV_5V_MAX_MV);
    if (!(in->valid & PIANO_CHG_IN_BUS) && raised) s->stale_withdraw = 1;
    s->contract_transition = (uint8_t)raised;
    s->transition_ma = barrier_ma(in, 0);
    if (raised) {
        /* a QC source (cfg.qc) goes back through its own request, a PD source through vSafe5V */
        want_volt(s, withdraw_prop(s), 5000);
        s->hv = s->hv == PIANO_CHG_HV_BLOCKED ? PIANO_CHG_HV_BLOCKED : PIANO_CHG_HV_OFF;
        s->hv_ma = 0;
    }
}

/* A rejected PPS buck request steps down a rung: the source's fixed 9 V, when it has one, goes first from then on. Withdrawal must
 * finish at measured, acknowledged 5 V before strict_hv asks again. */
static void buck_request_failed(const PianoChargeConfig *c, const PianoChargeInput *in, PianoChargeState *s,
                                PianoChargePlan *p, uint8_t reason)
{
    if (stock_pd(c) && s->volt_want_prop == PIANO_CHG_PPS) s->pps_buck_refused = 1;
    hv_failed(s, in->now_ms);
    s->hv = PIANO_CHG_HV_OFF;
    p->events |= PIANO_CHG_EV_HV_RETRY;
    strict_fallback(in, s, p, reason);
}

/* The float reads one of the values this policy writes: the firmware takes our limits. Which one is in force is plan_fv's matter and
 * no gate of the voltage (X asks for 9 V whatever the battery temperature). */
static int hv_float_matches(const PianoChargeInput *in)
{
    static const uint32_t mv[] = {PIANO_CHG_FV_DEFAULT, PIANO_CHG_FV_FULL, PIANO_CHG_FV_HOT, PIANO_CHG_FV_COLD};
    if (!(in->valid & PIANO_CHG_IN_FV)) return 0;
    for (unsigned i = 0; i < sizeof mv / sizeof mv[0]; ++i)
        if (in->fv_raw == piano_charge_fv_raw(mv[i])) return 1;
    return 0;
}

/* A reset on a raised request is independent of the usual attach and mode-change waits.
 * Keep Piano's longer cooldown where it applies. A parity request skips only the ordinary waits. */
static int hv_waiting(const PianoChargeState *s, uint64_t now, int parity)
{
    return now < s->hv_backoff_until_ms || (!parity && now < s->hv_retry_ms);
}

/* More current from the fixed 9 V in force (docs/drivers/charging-policy.md 33.2). 0x21018 names a voltage and the firmware requests
 * at most 1600 mA for it. For a plain PD source (type 10) it takes 0x21017 as two steps: that voltage's fixed object at 1600 mA at
 * most, then the current of the word for the voltage in force, up to the object's own. The word here names no voltage a source has,
 * so the first step does nothing. The input limit stays where it is: only a new request read back from UCSI raises it, so a source
 * or a firmware that refuses leaves the 1600 mA and is not asked for the same again on this attach. */
static void ask_fixed_current(const PianoChargeConfig *c, const PianoChargeInput *in, PianoChargeState *s, PianoChargePlan *p,
                              uint64_t now, uint32_t budget)
{
    const uint32_t ma = budget / 50 * 50;
    if (!stock_pd(c) || ma <= HV_PD_ROW_MA || ma / 50 <= s->fixed_ma_asked || in->contract_ma >= ma || in->type != PIANO_CHG_T_PD ||
        !(in->valid & PIANO_CHG_IN_TYPE) || !(in->valid & PIANO_CHG_IN_PDOS) ||
        !s->hv_on_ms || now < s->hv_on_ms + HV_FIXED_MORE_MS || s->volt_set_prop != PIANO_CHG_PD_FIXED || s->volt_set_value != HV_MV ||
        (s->pending & (1u << PIANO_CHG_S_VOLT)) || !piano_charge_listed_object(in, 0, HV_MV, ma)) return;
    plan_write(c, s, p, now, PIANO_CHG_S_FIXED_MA, PIANO_CHG_PPS, piano_charge_fixed_ma_word(ma), 4);
}

/* A 9 V that sagged under more than 1600 mA: the next session asks and draws HV_CUT_STEP_MA less, and after HV_CUT_MS the whole. */
static uint32_t hv_cut(const PianoChargeState *s, uint64_t now, uint32_t ma)
{
    return s->hv_cut_ma && now - s->hv_cut_ms < HV_CUT_MS ? umin(ma, s->hv_cut_ma) : ma;
}

/* What a PPS request is drawn at: above stock's row not to the last milliampere (PIANO_CHG_PPS_BAND_MA). */
static uint32_t pps_draw(uint32_t ma)
{
    return ma > PIANO_CHG_PPS_ROW_MA ? umax(ma - PIANO_CHG_PPS_BAND_MA, PIANO_CHG_PPS_ROW_MA) : ma;
}

static void hv_sagged(PianoChargeState *s, uint64_t now)
{
    if (!s->pd_hv_sag && s->icl_set > HV_PD_ROW_MA) {
        s->hv_cut_ma = (uint16_t)umax(s->icl_set - umin(s->icl_set, HV_CUT_STEP_MA), HV_PD_ROW_MA);
        s->hv_cut_ms = now;
        s->fixed_ma_asked = 0;
    }
    s->pd_hv_sag = 1;
}

/* Bounded buck session. A voltage transition is only planned after the reduced currents are ACKed and ICL is read back;
 * the actual new RDO plus VBUS, not that voltage request's ACK, authorizes the larger input current. */
static uint32_t strict_hv(const PianoChargeConfig *c, const PianoChargeInput *in, PianoChargeState *s, PianoChargePlan *p,
                          const Temps *t, uint64_t now, int charge_ok, int cp_first)
{
    const int pd_buck = piano_charge_pd_buck(c);
    s->voltage_observe_hold = 0;
    if (!in->contract_notify_pending) {s->contract_notify_seen = 0; s->contract_notify_since = 0;}
    else if (!s->contract_notify_seen) {
        s->contract_notify_seen = 1;
        s->contract_notify_since = in->contract_notify_ms;
    } else if (in->contract_notify_ms < s->contract_notify_since) s->contract_notify_since = in->contract_notify_ms;
    const int contract = strict_contract(in);
    if (contract || s->hv != PIANO_CHG_HV_ON) s->contract_gap_ms = 0;
    /* charge/mipps2: 5 V confirmed on a fixed contract, or on a PPS contract at 5 V whose APDO the latest list holds (the firmware
     * moved to a verified MiPPS adapter's vendor object by itself): the next stage may then be asked */
    const int at5 = contract && in->contract_mv < HV_5V_MAX_MV && (in->valid & PIANO_CHG_IN_BUS) && in->bus_mv < HV_5V_MAX_MV &&
                    (!pd_buck || in->bus_mv >= RP_SAG_MV) &&
                    (in->contract_protocol == 1 ||
                     (in->contract_protocol == 2 && piano_charge_listed_object(in, 1, in->contract_mv, in->contract_ma)));
    /* With no PD contract, a fresh measured5V plus our explicit5V ACK can finish withdrawal; it never authorizes a new HV. W-525: for a
     * PPS source the firmware's own 5 V request may be a PPS one (at5): that is 5 V as well. */
    const int returned5 = (in->valid & PIANO_CHG_IN_BUS) && in->bus_mv >= ONLINE_MV && in->bus_mv < HV_5V_MAX_MV &&
                          (!contract || at5 || (in->contract_protocol == 1 && in->contract_mv < HV_5V_MAX_MV));
    const int at9 = contract && in->contract_mv >= HV_MIN_MV && in->contract_mv <= HV_MAX_MV &&
                    (!pd_buck || in->contract_mv == HV_MV) &&
                    (in->valid & PIANO_CHG_IN_BUS) && in->bus_mv >= HV_MIN_MV && in->bus_mv <= HV_MAX_MV;
    /* T-14b: only a fresh snapshot carries a generation (ChargeLink omits the contract while a UCSI notification is in flight,
     * e.g. our own periodic status GET's); a decision without one is no change of contract and must not arm the recheck
     * barrier. A real change bumps the generation (ChargeContract.h piano_contract_invalidate, the re-read's `changed`). */
    if (in->contract_generation) {
        if (s->contract_generation && s->contract_generation != in->contract_generation) s->contract_recheck = 1;
        s->contract_generation = in->contract_generation;
    }
    /* The recheck barrier belongs to a raised session (a new generation at 9 V: reduced current before the new contract's). At a
     * confirmed 5 V with nothing raised there is nothing to recheck, and a recheck left armed there was never cleared: it
     * switched the notification hold off for the rest of the attach (notify_hold), so every status poll of the observer
     * planned the Type-C class and its limits for the one decision its notification was in flight (captured 2026-12-13 18:28-
     * 18:40: 219 "DCP/QC" and 262 "PD" lines in turn, the charge current written 3000 and 1500 mA in turn). */
    if (at5 && !volt_raised(s)) s->contract_recheck = 0;
    if (contract && s->contract_restore_generation != in->contract_generation) {
        s->contract_restore_generation = in->contract_generation;
        if (s->contract_mode_change || (s->volt_want_prop == PIANO_CHG_PD_FIXED && s->volt_want_value == 5000)) {
            /* A new validated source gets its own bounded withdrawal attempts; failed SDP writes cannot poison the next charger. */
            s->tries[PIANO_CHG_S_VOLT] = s->mismatch[PIANO_CHG_S_VOLT] = s->rewrites[PIANO_CHG_S_VOLT] = 0;
        }
    }
    if (s->contract_mode != c->hv) {
        if (volt_raised(s) || at9 || s->contract_mode_change) s->contract_mode_change = 1;
        s->contract_mode = c->hv;
        s->hv_retry_ms = now;
        if (s->hv == PIANO_CHG_HV_BLOCKED) s->hv = PIANO_CHG_HV_OFF;
    }
    /* W-525: the firmware refuses the 5 V request (its own copy of the list is empty or has no such object, adsp.b19 0x60028170-
     * 0x60028314), and the contract and the bus read 5 V. Nothing is left to withdraw when it never took a raise, or when the last one it
     * took is older than any raise needs to arrive: with that copy empty it acknowledges a PPS word and does nothing (0x60027570), and a
     * source may end a raise by itself. Without this the reduced current of the withdrawal stood until the cable was pulled. */
    const int volt_refused = at5 && s->volt_want_prop == PIANO_CHG_PD_FIXED && s->tries[PIANO_CHG_S_VOLT] >= TRIES &&
                             (!s->volt_set_prop || (s->volt_want_value == 5000 && now >= s->hv_asked_ms + HV_SETTLE_MS)) &&
                             s->want[PIANO_CHG_S_VOLT] == s->volt_want_value && !(s->pending & (1u << PIANO_CHG_S_VOLT));
    if (s->contract_mode_change) {
        strict_fallback(in, s, p, PIANO_CHG_FALLBACK_MODE);
        /* The mode-change obligation survives cable loss, including detach clearing the old request and its ACK. */
        s->contract_transition = 1;
        s->transition_ma = barrier_ma(in, 0);
        want_volt(s, PIANO_CHG_PD_FIXED, 5000);
        const int refused5 = volt_refused && s->volt_want_value == 5000;
        if (((returned5 && s->volt_set_prop == PIANO_CHG_PD_FIXED && s->volt_set_value == 5000 &&
              !(s->pending & (1u << PIANO_CHG_S_VOLT))) || refused5) && strict_barrier(in, s)) {
            if (refused5) s->volt_want_prop = s->volt_want_value = s->volt_set_prop = s->volt_set_value = 0;
            s->contract_mode_change = s->contract_transition = 0;
            s->hv = PIANO_CHG_HV_OFF;
            s->hv_retry_ms = now;
        }
        return 0;
    }
    if (!charge_ok || !c->hv || !c->writes) {
        strict_fallback(in, s, p, !charge_ok ? PIANO_CHG_FALLBACK_HEALTH : PIANO_CHG_FALLBACK_MODE);
        return 0;
    }
    const int pps_active = s->volt_want_prop == PIANO_CHG_PPS;
    const uint32_t pps_cap = pps_request_max(c);
    const uint32_t requested_ma = pps_active ? (s->volt_want_value & 0xffffu) * 50 : 0;
    if (pps_active && (s->pps_failed || piano_charge_pps_expired(s, now))) {
        buck_request_failed(c, in, s, p, PIANO_CHG_FALLBACK_TIMEOUT);
        return 0;
    }
    if (pps_active && c->hv == 2 && (in->contract_notify_pending || in->pps_contract_revoked)) {
        hv_failed(s, now);
        strict_fallback(in, s, p, PIANO_CHG_FALLBACK_NO_CONTRACT);
        return 0;
    }
    if (pps_active && (!piano_charge_pps_enabled(c) || requested_ma > pps_cap)) {
        strict_fallback(in, s, p, PIANO_CHG_FALLBACK_SAFETY);
        return 0;
    }
    if (volt_refused && s->volt_want_value == 5000) {
        s->volt_want_prop = s->volt_want_value = 0;
        s->volt_set_prop = s->volt_set_value = 0;
        s->contract_transition = 0;
    }
    /* A withdrawn voltage must reach5V before any re-adoption of HV. Otherwise a recovered safety input could cancel the
     * barrier while an older5V request is still pending, raising current immediately before that request executes. */
    if (s->volt_want_prop == PIANO_CHG_PD_FIXED && s->volt_want_value == 5000 &&
        (!returned5 || s->volt_set_prop != PIANO_CHG_PD_FIXED || s->volt_set_value != 5000 ||
         (s->pending & (1u << PIANO_CHG_S_VOLT)))) {
        strict_fallback(in, s, p, PIANO_CHG_FALLBACK_READBACK);
        return 0;
    }
    if (pd_buck && s->pd_hv_sag) {
        s->pd_hv_sag = 0;
        hv_failed(s, now);
        s->hv = PIANO_CHG_HV_OFF;
        p->events |= PIANO_CHG_EV_HV_RETRY;
        strict_fallback(in, s, p, PIANO_CHG_FALLBACK_READBACK);
        return 0;
    }
    if (!contract) {
        const int healthy = gauge_fresh(in, now) && t->valid &&
                            (in->safety & PIANO_CHG_SAFE_ALL) == PIANO_CHG_SAFE_ALL && !in->faults && !s->contact_trip &&
                            (in->valid & PIANO_CHG_IN_VERIFY) && in->verify == 0 &&
                            hv_float_matches(in);
        const int notify_observing = in->contract_notify_pending && s->hv == PIANO_CHG_HV_ON &&
                                     now >= in->contract_notify_ms && now >= s->contract_notify_since &&
                                     now - s->contract_notify_since < 5000 && healthy &&
                                     (in->valid & PIANO_CHG_IN_BUS) && in->bus_mv >= HV_MIN_MV && in->bus_mv <= HV_MAX_MV;
        /* W-525: the answer to more current at the 9 V in force (ask_fixed_current) is a new request, and the observer drops the old
         * one until it has read the new one twice, with a decision in between. That gap took every source that granted 3 A back to
         * 5 V, then to 9 V at 1600 mA for the rest of the attach. The bus did not move: the session waits for the reading. The same with
         * a PPS word for the whole current, asked again HV_CUT_MS after a sag: PPS 9 V was given up for the attach. */
        if (!s->contract_gap_ms) s->contract_gap_ms = now;
        const int rereading = in->contract_observing && !in->contract_notify_pending && s->hv == PIANO_CHG_HV_ON &&
                              (s->hv_pps ? s->hv_cut_ma : s->fixed_ma_asked) && now - s->contract_gap_ms < HV_REREAD_MS && healthy &&
                              (in->valid & PIANO_CHG_IN_BUS) && in->bus_mv >= HV_MIN_MV && in->bus_mv <= HV_MAX_MV;
        if (notify_observing || rereading) {
            s->voltage_observe_hold = 1;
            s->contract_transition = 1;
            s->transition_ma = barrier_ma(in, s->hv_ma);
            p->fallback = PIANO_CHG_FALLBACK_NO_CONTRACT;
            return 0;
        }
        /* A requested voltage change necessarily invalidates the old RDO while UCSI rereads it. This is a short observation
         * gap, not authority to draw or request more: only the already issued request may settle behind the barrier. */
        const int observing = in->contract_observing && s->hv == PIANO_CHG_HV_ASKED &&
                              now < s->hv_asked_ms + HV_SETTLE_MS && healthy;
        if (observing) {
            s->contract_transition = 1;
            if (!s->transition_ma) s->transition_ma = barrier_ma(in, s->hv_ma);
            p->fallback = PIANO_CHG_FALLBACK_NO_CONTRACT;
            return 0;
        }
        const int expired = (s->hv == PIANO_CHG_HV_ASKED && now >= s->hv_asked_ms + HV_SETTLE_MS) ||
                            (s->hv == PIANO_CHG_HV_ON && in->contract_notify_pending &&
                             now >= s->contract_notify_since && now - s->contract_notify_since >= 5000);
        const uint8_t reason = expired ? PIANO_CHG_FALLBACK_TIMEOUT : PIANO_CHG_FALLBACK_NO_CONTRACT;
        if (s->hv == PIANO_CHG_HV_ASKED || pps_active) buck_request_failed(c, in, s, p, reason);
        else strict_fallback(in, s, p, reason);
        return 0;
    }
    if (c->mipps_required && !(in->valid & (PIANO_CHG_IN_PD_AUTH | PIANO_CHG_IN_PD_STANDARD))) {
        strict_fallback(in, s, p, PIANO_CHG_FALLBACK_AUTH);
        return 0;
    }
    if (!gauge_fresh(in, now) || !t->valid) {
        strict_fallback(in, s, p, PIANO_CHG_FALLBACK_GAUGE); return 0;
    }
    if ((in->safety & PIANO_CHG_SAFE_ALL) != PIANO_CHG_SAFE_ALL || in->faults ||
        s->contact_trip || !(in->valid & PIANO_CHG_IN_VERIFY) || in->verify || !hv_float_matches(in)) {
        strict_fallback(in, s, p, PIANO_CHG_FALLBACK_SAFETY); return 0;
    }
    const int source = (in->valid & PIANO_CHG_IN_SOURCE) != 0;
    const uint32_t fixed9_cap = pd_buck ? PIANO_CHG_ICL_ABS_MAX : 5000u;
    const uint32_t fixed9 = source ? hv_cut(s, now, umin(in->fixed9_ma, fixed9_cap)) : 0;
    const uint32_t max_pps = stock_pd(c) ? umin(pps_cap, PIANO_CHG_ICL_ABS_MAX) : pps_cap;
    const int pps_tried = s->pps_buck_refused && fixed9 >= HV_FIXED_MIN_MA;
    int pps = c->hv == 2 && !pps_tried;
    const uint32_t apdo9 = source && !pps_tried && piano_charge_pps_enabled(c) ?
                           hv_cut(s, now, umin(in->pps9_ma, max_pps)) / 50 * 50 : 0;
    if (c->hv_order) {
        /* the Ubuntu port's order: the mode's own object, else the other one this source offers at 9 V; an object once asked
         * for stays the one judged (a change of offer ends it below, as the budget goes to 0) */
        if (s->hv == PIANO_CHG_HV_ASKED || s->hv == PIANO_CHG_HV_ON) pps = s->hv_pps;
        else if (pps && apdo9 < HV_PPS_MIN_MA && fixed9 >= HV_FIXED_MIN_MA) pps = 0;
        else if (!pps && apdo9 >= HV_PPS_MIN_MA &&
                 (fixed9 < HV_FIXED_MIN_MA ||
                  /* a PPS source (type 11, 12) gets 1600 mA at most for its fixed 9 V (0x21018) and no word for more */
                  (stock_pd(c) && (in->valid & PIANO_CHG_IN_TYPE) && in->type >= PIANO_CHG_T_PPS &&
                   in->type <= PIANO_CHG_T_PD_VERIFY && apdo9 > umin(fixed9, HV_PD_ROW_MA)))) pps = 1;
    }
    const uint32_t budget = pps ? apdo9 : fixed9;
    if (pps && at9 && in->contract_protocol == 2 && (!pps_active || in->contract_mv != HV_MV ||
        in->contract_ma > requested_ma || in->contract_ma > budget || (in->pps9_object && s->ladder_obj != in->pps9_object))) {
        p->ladder_refusal = PIANO_CHG_LREF_OBJECT;
        if (s->ladder_refused < 255) s->ladder_refused++;
        hv_failed(s, now);
        s->hv = PIANO_CHG_HV_OFF;
        strict_fallback(in, s, p, PIANO_CHG_FALLBACK_READBACK);
        return 0;
    }
    if (pps_active && ((s->hv == PIANO_CHG_HV_ON && (!at9 || in->contract_protocol != 2)) || requested_ma > apdo9)) {
        buck_request_failed(c, in, s, p, PIANO_CHG_FALLBACK_SOURCE);
        return 0;
    }
    if (budget < (pps ? HV_PPS_MIN_MA : HV_FIXED_MIN_MA)) {
        strict_fallback(in, s, p, PIANO_CHG_FALLBACK_SOURCE); return 0;
    }
    if (at9 && in->contract_protocol == (pps ? 2 : 1) && s->ladder_obj && s->ladder_obj != 0xffu && in->contract_object &&
        in->contract_object != s->ladder_obj && (s->hv == PIANO_CHG_HV_ASKED || s->hv == PIANO_CHG_HV_ON)) {
        /* charge/mipps2: the contract confirms another object than the one asked for: back to 5 V, then asked again */
        p->ladder_refusal = PIANO_CHG_LREF_OBJECT;
        if (s->ladder_refused < 255) s->ladder_refused++;
        hv_failed(s, now);
        s->hv = PIANO_CHG_HV_OFF;
        strict_fallback(in, s, p, PIANO_CHG_FALLBACK_READBACK);
        return 0;
    }
    if (at9 && in->contract_protocol == (pps ? 2 : 1)) {
        if (s->contract_recheck) {
            s->contract_transition = 1;
            s->transition_ma = barrier_ma(in, budget);
            if (!strict_barrier(in, s)) {p->fallback = PIANO_CHG_FALLBACK_READBACK; return 0;}
            s->contract_recheck = 0;
        }
        if (s->hv == PIANO_CHG_HV_ASKED && ((s->pending & (1u << PIANO_CHG_S_VOLT)) || (pps && !s->pps_acked))) return 0;
        s->contract_transition = 0;
        s->hv = PIANO_CHG_HV_ON;
        s->hv_pps = (uint8_t)pps;
        s->hv_ma = umin(in->contract_ma, budget);
        if (!pps) ask_fixed_current(c, in, s, p, now, budget);
        else if (stock_pd(c)) {
            s->hv_ma = pps_draw(s->hv_ma);
            if (s->hv_cut_ma && budget > requested_ma) want_volt(s, PIANO_CHG_PPS, piano_charge_pps_word(HV_MV, budget));
        }
        return pd_buck ? s->hv_ma : umin(s->hv_ma, PIANO_CHG_ICL_CAP);
    }
    if (s->hv == PIANO_CHG_HV_ASKED) {
        if (!volt_refused && now < s->hv_asked_ms + HV_SETTLE_MS) return 0;
        buck_request_failed(c, in, s, p, PIANO_CHG_FALLBACK_TIMEOUT);
        if (volt_refused) {   /* refused three times with an error, never taken: nothing to wait for, and nothing to withdraw */
            s->volt_want_prop = s->volt_want_value = 0;
            s->contract_transition = 0;
        }
        return 0;
    }
    if (!at5 || s->hv == PIANO_CHG_HV_ON) {
        strict_fallback(in, s, p, PIANO_CHG_FALLBACK_READBACK); return 0;
    }
    if (hv_waiting(s, now, 0)) {
        /* The withdrawal is confirmed here (5 V asked, taken and back on the bus, checked above): the transition ends, and the 5 V
         * contract's own row is in force until the next try. */
        strict_fallback(in, s, p, PIANO_CHG_FALLBACK_TIMEOUT);
        return 0;
    }
    /* The pump may take the 5 V session first. Pending MiPPS alone does not reserve it. */
    if (cp_first || in->cp_reserve) {p->ladder_refusal = PIANO_CHG_LREF_ORDER; return 0;}
    unsigned object = pps ? in->pps9_object : in->fixed9_object;
    if (!object) object = piano_charge_listed_object(in, pps, HV_MV, pps ? budget : HV_FIXED_MIN_MA);
    if (!pps && in->fixed9_object && (in->valid & PIANO_CHG_IN_PDOS) && !(in->valid & PIANO_CHG_IN_PDO_UCSI) &&
        piano_charge_listed_object(in, 0, HV_MV, budget) != object) object = 0;
    /* no 0x21011 list this cycle (a UCSI PPM with its own PDO list): the validated contract's own source list is the advertisement
     * (budget > 0 above came from it); its position is then not checked (0xff) */
    if (!object && !(in->valid & PIANO_CHG_IN_PDOS)) object = 0xffu;
    if (!object) {
        p->ladder_refusal = PIANO_CHG_LREF_UNLISTED;
        if (s->ladder_refused < 255) s->ladder_refused++;
        strict_fallback(in, s, p, PIANO_CHG_FALLBACK_SOURCE);
        return 0;
    }
    s->transition_ma = barrier_ma(in, budget);
    s->contract_transition = 1;
    if (!strict_barrier(in, s)) {s->raising = 1; p->fallback = PIANO_CHG_FALLBACK_READBACK; return 0;}
    s->hv = PIANO_CHG_HV_ASKED;
    s->hv_pps = (uint8_t)pps;
    s->hv_qc = 0;
    s->hv_list = 0;
    s->hv_ma = budget;
    s->hv_asked_ms = now;
    s->pps_acked = 0;
    s->pps_failed = 0;
    s->ladder_obj = (uint8_t)object;
    want_volt(s, pps ? PIANO_CHG_PPS : PIANO_CHG_PD_FIXED,
              pps ? piano_charge_pps_word(HV_MV, budget) : HV_MV);
    p->events |= PIANO_CHG_EV_HV_ASKED;
    return 0;
}

/* The strict session's fixed 9 V for a PD source whose own request the observer cannot decode (PIANO_CHG_IN_PD_UNMAPPED: a fresh
 * status of a connected PD sink whose RDO names no object of the firmware's 0x21011 list). Captured 2026-12-13 with the Xiaomi
 * original charger: during MiPPS the firmware moves itself to RDO 0x7301f441 (object 7) and its list becomes APDO-first, so no
 * request ever decodes again and strict_hv, which asks only from a decoded 5 V contract, stayed at 5 V for good. The Ubuntu port
 * never reads the request for this step (xiaomi_mca_hv_step, xiaomi_mca_pd_9v_ma): a fixed 9000/9000 entry at any slot of the
 * list, the authentication idle and the adapter proven, the input lowered first, 0x21018 = 9000, and the bus in 7.6-10 V is the
 * confirmation. That is this session, with every gate of the contract session kept: health, the connector's over-heat rule, CP off,
 * LPD/DTPT, verify idle, the float, the MiPPS proof (cfg.mipps_required), the reduced-input barrier before the request, 15 s for the
 * bus, vSafe5V on any loss. Fixed 9 V only: never PPS, never the pump.
 * The current at 9 V (Ubuntu: min3(list, contract_ma(9000, 1600), 2500)): with a decoded fixed 9 V request (the observer maps the
 * new one) the list's and the request's current within the stock row of the firmware's type (PD 1600, PD PPS/verified 2500 mA);
 * without one the stock fixed row's 1600 mA. */
static uint32_t list_fixed9_ma(const PianoChargeInput *in)
{
    uint32_t ma = 0;
    for (unsigned i = 0; (in->valid & PIANO_CHG_IN_PDOS) && i < in->pdos && i < 7; ++i)
        if (in->pdo[i][0] == HV_MV && in->pdo[i][1] == HV_MV && in->pdo[i][2] > ma && in->pdo[i][2] <= 5000) ma = in->pdo[i][2];
    return ma;
}

/* A PPS source's own 9 V range in the firmware's list, for a list that is no table of wire objects (APDO first, as the Xiaomi
 * charger's after MiPPS: PIANO_CHG_IN_PDO_CANON keeps its fixed objects only, and before our first request nothing decodes at all). Its
 * fixed 9 V would give 1600 mA (0x21018). 0: nothing beyond that to ask, or it was refused on this attach. */
static uint32_t list_pps9_ma(const PianoChargeConfig *c, const PianoChargeInput *in, const PianoChargeState *s, uint64_t now)
{
    uint32_t ma = 0;
    if (!stock_pd(c) || !piano_charge_pps_enabled(c) || s->pps_buck_refused || !(in->valid & PIANO_CHG_IN_TYPE) ||
        in->type < PIANO_CHG_T_PPS || in->type > PIANO_CHG_T_PD_VERIFY) return 0;
    for (unsigned i = 0; (in->valid & PIANO_CHG_IN_PDOS) && i < in->pdos && i < 7; ++i)
        if (in->pdo[i][0] >= 3300 && in->pdo[i][0] < in->pdo[i][1] && in->pdo[i][0] <= HV_MV && in->pdo[i][1] >= HV_MV &&
            in->pdo[i][1] <= 11000 && in->pdo[i][2] <= 5000) ma = umax(ma, in->pdo[i][2]);
    ma = hv_cut(s, now, umin(ma, pps_request_max(c))) / 50 * 50;
    return ma > HV_PD_ROW_MA ? ma : 0;
}

/* The request in force read as a PPS one for 9 V, though no table names its object: USB PD's programmable RDO, 20 mV and 50 mA. The
 * captured 0x7301f441 reads 5000 mV 3250 mA this way. */
static uint32_t rdo_pps9_ma(const PianoChargeInput *in)
{
    return (in->valid & PIANO_CHG_IN_PD_UNMAPPED) && (in->pd_rdo >> 9 & 0x7ffu) * 20 == HV_MV ? (in->pd_rdo & 0x7fu) * 50 : 0;
}

/* The fixed 5 V object's current of the firmware's list, 0 when it names none. */
static uint32_t list_5v_ma(const PianoChargeInput *in)
{
    return (in->valid & PIANO_CHG_IN_PDOS) ? piano_charge_pdo_5v_ma(in->pdo, in->pdos) : 0;
}

static int list_session(const PianoChargeConfig *c, const PianoChargeInput *in, const PianoChargeState *s)
{
    if (!c->strict_contract || c->hv != 1 || !piano_charge_pd_buck(c) || !stock_pd(c)) return 0;
    if (s->hv_list) return 1;
    const int pps_unnamed = strict_contract(in) && (in->valid & PIANO_CHG_IN_PDO_CANON) && in->contract_mv < HV_5V_MAX_MV &&
                            !in->pps9_ma && list_pps9_ma(c, in, s, in->now_ms);
    return (pd_unmapped_5v(in) || pps_unnamed) && s->hv == PIANO_CHG_HV_OFF && !volt_raised(s) && !s->contract_transition &&
           !s->contract_mode_change && s->contract_mode == c->hv && !(s->pending & (1u << PIANO_CHG_S_VOLT));
}

static uint32_t strict_list(const PianoChargeConfig *c, const PianoChargeInput *in, PianoChargeState *s, PianoChargePlan *p,
                            const Temps *t, uint64_t now, int charge_ok, int cp_first)
{
    s->voltage_observe_hold = 0;
    if (!in->contract_notify_pending) {s->contract_notify_seen = 0; s->contract_notify_since = 0;}
    else if (!s->contract_notify_seen) {
        s->contract_notify_seen = 1;
        s->contract_notify_since = in->contract_notify_ms;
    } else if (in->contract_notify_ms < s->contract_notify_since) s->contract_notify_since = in->contract_notify_ms;
    if (in->contract_generation) s->contract_generation = in->contract_generation;
    const int bus = (in->valid & PIANO_CHG_IN_BUS) != 0;
    const int at9 = bus && in->bus_mv >= HV_MIN_MV && in->bus_mv <= HV_MAX_MV;
    const int at5 = bus && in->bus_mv >= ONLINE_MV && in->bus_mv < HV_5V_MAX_MV;
    const int typed = (in->valid & PIANO_CHG_IN_TYPE) && is_pd(piano_charge_class(in->type));
    const int unmapped = (in->valid & PIANO_CHG_IN_PD_UNMAPPED) != 0;
    const int fixed9 = strict_contract(in) && in->contract_protocol == 1 && in->contract_mv == HV_MV;
    /* What the 9 V session stands on is what the reference's does (xiaomi_mca_hv_step: REQUESTED -> ON and ON for as long as the
     * list offers fixed 9 V and VBUS is in the window): the request the firmware took, the list, the type and the measured bus.
     * The request the observer reads is no part of it. Captured 2026-12-13 18:28 on the tablet: the firmware kept reporting its
     * object-7 request for 4 s at 8.95 V, then a connector change emptied the snapshot (generation 9 -> 10, no request, no
     * notification pending, the bus at 8936 mV), and 32 ms later the fixed 9 V request 0x230280a0 was read. Asking the observer
     * for "undecodable, or fixed 9 V, or a notification in flight" called that gap a loss and sent the source back to 5 V.
     * Only a decoded request for another voltage contradicts the session. */
    const int other = strict_contract(in) && in->contract_mv != HV_MV;
    const uint32_t apdo9 = list_pps9_ma(c, in, s, now);
    const int raised = s->hv == PIANO_CHG_HV_ON || s->hv == PIANO_CHG_HV_ASKED;
    const int pps = raised ? s->hv_pps : apdo9 != 0;
    const uint32_t ma9 = pps ? apdo9 : list_fixed9_ma(in);
    const int auth = !c->mipps_required || (in->valid & (PIANO_CHG_IN_PD_AUTH | PIANO_CHG_IN_PD_STANDARD));
    const int healthy = gauge_fresh(in, now) && t->valid && (in->safety & PIANO_CHG_SAFE_ALL) == PIANO_CHG_SAFE_ALL &&
                        !in->faults && !s->contact_trip &&
                        (in->valid & PIANO_CHG_IN_VERIFY) && in->verify == 0 && hv_float_matches(in);
    /* A due pump retry takes this 9 V down: the pump cannot start from a contract nobody decoded. */
    const int wanted = charge_ok && c->hv == 1 && c->writes && !cp_buck_owns(in) && !in->cp_reserve;
    const uint8_t why = !charge_ok ? PIANO_CHG_FALLBACK_HEALTH : !wanted ? PIANO_CHG_FALLBACK_MODE :
                        !auth ? PIANO_CHG_FALLBACK_AUTH : !healthy ? PIANO_CHG_FALLBACK_SAFETY :
                        ma9 < HV_FIXED_MIN_MA && typed && unmapped ? PIANO_CHG_FALLBACK_SOURCE : PIANO_CHG_FALLBACK_NO_CONTRACT;
    if (auth || !raised) s->contract_gap_ms = 0;
    else if (!s->contract_gap_ms) s->contract_gap_ms = now ? now : 1;
    if (raised) {
        const uint32_t asked = pps ? (s->volt_want_value & 0xffffu) * 50 : 0;
        /* no request for 9 V read back in the time of two cycles: not the PPS object's, and the pump could not start from it */
        const int unnamed = s->hv == PIANO_CHG_HV_ON && s->ladder_obj == 0xffu && s->hv_on_ms && now >= s->hv_on_ms + HV_FIXED_MORE_MS;
        const int refused = pps && (s->pps_failed || piano_charge_pps_expired(s, now) || unnamed);
        /* W-556: the source's answer to this very request makes UCSI read the connector anew, and the proof of ordinary PD stands on that
         * reading: gone for 40 ms on tablet 1, which took the 9 V down 100 ms after it came, to be asked for again. Nothing else has
         * changed: the session waits for the reading behind the current of a voltage change, as strict_hv does (rereading). */
        if (!auth && (in->contract_observing || in->contract_notify_pending) && now - s->contract_gap_ms < HV_REREAD_MS &&
            wanted && healthy && typed && !refused &&
            (s->hv == PIANO_CHG_HV_ASKED ? now < s->hv_asked_ms + HV_SETTLE_MS : at9 && !other)) {
            s->voltage_observe_hold = 1;
            s->contract_transition = 1;
            s->transition_ma = barrier_ma(in, s->hv_ma);
            p->fallback = PIANO_CHG_FALLBACK_AUTH;
            return 0;
        }
        if (pps && wanted && healthy && auth && typed && !refused && asked <= ma9) {
            /* The answer to the request and the bus carry this session, as they do the pump's (pps_measured). The input passes the
             * 1600 mA of any 9 V request only once the request read back names 9 V and the current. */
            if (at9 && !other && s->pps_acked) {
                if (s->hv == PIANO_CHG_HV_ASKED) {p->events |= PIANO_CHG_EV_HV_ON; s->hv_ma = umin(asked, HV_PD_ROW_MA);}
                const uint32_t named = strict_contract(in) ? (in->contract_protocol == 2 ? in->contract_ma : 0) : rdo_pps9_ma(in);
                if (named) {
                    s->hv_ma = pps_draw(umin(named, asked));
                    s->ladder_obj = strict_contract(in) ? in->contract_object : in->rdo_object;
                } else if (unmapped || strict_contract(in)) s->hv_ma = umin(asked, HV_PD_ROW_MA);
                s->hv = PIANO_CHG_HV_ON;
                s->contract_transition = 0;
                if (s->hv_cut_ma && ma9 > asked) want_volt(s, PIANO_CHG_PPS, piano_charge_pps_word(HV_MV, ma9));
                return s->hv_ma;
            }
            if (s->hv == PIANO_CHG_HV_ASKED && now < s->hv_asked_ms + HV_SETTLE_MS) {
                s->contract_transition = 1;
                return 0;
            }
        }
        if (!pps && wanted && healthy && auth && typed && ma9 >= HV_FIXED_MIN_MA) {
            if (at9 && !other && !(s->pending & (1u << PIANO_CHG_S_VOLT)) && s->volt_set_prop == PIANO_CHG_PD_FIXED &&
                s->volt_set_value == HV_MV) {
                if (s->hv == PIANO_CHG_HV_ASKED) p->events |= PIANO_CHG_EV_HV_ON;
                if (fixed9) s->hv_ma = umin(HV_PD_ROW_MA, umin(ma9, in->contract_ma));
                else if (s->hv == PIANO_CHG_HV_ASKED || unmapped) s->hv_ma = umin(ma9, HV_PD_ROW_MA);
                s->hv = PIANO_CHG_HV_ON;
                s->contract_transition = 0;
                return s->hv_ma;
            }
            if (s->hv == PIANO_CHG_HV_ASKED && now < s->hv_asked_ms + HV_SETTLE_MS) {
                s->contract_transition = 1;   /* behind the barrier the request went out with */
                return 0;
            }
        }
        /* lost, unreached in time, or a gate: back to 5 V. A gate's session asks again as soon as it clears. A request the bus never
         * followed, or a 9 V that was reached and left (the bus out of the window, the list or the type changed, another request
         * decoded), is a transition of the source's: asked again as hv_failed says. */
        const int gate = !(wanted && healthy && auth);
        const int timeout = refused || (s->hv == PIANO_CHG_HV_ASKED && now >= s->hv_asked_ms + HV_SETTLE_MS);
        if (pps && timeout) s->pps_buck_refused = 1;   /* the fixed 9 V goes first from now on */
        p->fallback = timeout ? PIANO_CHG_FALLBACK_TIMEOUT : gate ? why : PIANO_CHG_FALLBACK_READBACK;
        s->hv = PIANO_CHG_HV_OFF;
        s->hv_ma = 0;
        s->pd_hv_sag = 0;
        if (timeout || !gate) {hv_failed(s, now); p->events |= PIANO_CHG_EV_HV_RETRY;}
        want_volt(s, PIANO_CHG_PD_FIXED, 5000);
        s->contract_transition = 1;
        s->transition_ma = barrier_ma(in, 0);
        return 0;
    }
    /* a withdrawal in progress: vSafe5V taken and the bus back below 6 V before anything else */
    if (s->volt_want_prop == PIANO_CHG_PD_FIXED && s->volt_want_value == 5000 && s->hv_list &&
        (!at5 || s->volt_set_prop != PIANO_CHG_PD_FIXED || s->volt_set_value != 5000 || (s->pending & (1u << PIANO_CHG_S_VOLT)))) {
        s->contract_transition = 1;
        s->transition_ma = barrier_ma(in, 0);
        p->fallback = PIANO_CHG_FALLBACK_READBACK;
        return 0;
    }
    if (!(wanted && healthy && auth && typed && (unmapped || (pps && strict_contract(in))) && ma9 >= HV_FIXED_MIN_MA && at5) ||
        s->hv != PIANO_CHG_HV_OFF || hv_waiting(s, now, 0) || cp_first) {
        /* at 5 V and nothing to ask: the session ends here (the 5 V row of the unmapped state is the decision's) */
        if (cp_first && s->hv == PIANO_CHG_HV_OFF) p->ladder_refusal = PIANO_CHG_LREF_ORDER;
        s->hv_list = 0;
        s->contract_transition = 0;
        p->fallback = why;
        return 0;
    }
    s->hv_list = 1;
    s->contract_transition = 1;
    s->transition_ma = barrier_ma(in, umin(ma9, umax(list_5v_ma(in), 500)));
    if (!strict_barrier(in, s)) {s->raising = 1; p->fallback = PIANO_CHG_FALLBACK_READBACK; return 0;}
    s->hv = PIANO_CHG_HV_ASKED;
    s->hv_pps = (uint8_t)pps;
    s->hv_qc = s->pps_acked = s->pps_failed = 0;
    s->hv_ma = umin(ma9, HV_PD_ROW_MA);
    s->hv_asked_ms = now;
    s->ladder_obj = 0xffu;   /* the list's entry, not a wire position: nothing to compare a later request's object with */
    want_volt(s, pps ? PIANO_CHG_PPS : PIANO_CHG_PD_FIXED, pps ? piano_charge_pps_word(HV_MV, ma9) : HV_MV);
    p->events |= PIANO_CHG_EV_HV_ASKED;
    return 0;
}

/* cfg.qc (charge/pd1): the strict session's QC2/QC3 9 V. No PD contract exists for an HVDCP source, so what stands in for it is the
 * firmware's own classification (type 5-8, read every cycle) and a fresh UCSI status of a connected non-PD sink; everything else is
 * the PD session's: the same health, board, CP-off, LPD/DTPT, verify and float gates, the reduced-input barrier before the
 * request, 15 s for the bus to reach the 9 V window, and 0x2011 = 5000 on any loss (asked again as hv_failed says). Ubuntu's request_volt/hv_step for a QC type, read as a
 * specification. */
static int qc_session(const PianoChargeConfig *c, const PianoChargeState *s)
{
    return c->strict_contract && c->qc && (piano_charge_is_qc(s->type) || s->hv_qc ||
                                           s->volt_want_prop == PIANO_CHG_QC_VOLT || s->volt_set_prop == PIANO_CHG_QC_VOLT);
}

static uint32_t strict_qc(const PianoChargeConfig *c, const PianoChargeInput *in, PianoChargeState *s, PianoChargePlan *p,
                          const Temps *t, uint64_t now, int charge_ok)
{
    s->voltage_observe_hold = 0;
    const int bus = (in->valid & PIANO_CHG_IN_BUS) != 0;
    const int at9 = bus && in->bus_mv >= HV_MIN_MV && in->bus_mv <= HV_MAX_MV;
    const int at5 = bus && in->bus_mv >= ONLINE_MV && in->bus_mv < HV_5V_MAX_MV;
    const int qc = (in->valid & PIANO_CHG_IN_TYPE) && piano_charge_is_qc(in->type) && !(in->valid & PIANO_CHG_IN_PERIPHERAL);
    const int nonpd = (in->valid & PIANO_CHG_IN_NONPD) && !(in->valid & PIANO_CHG_IN_CONTRACT);
    const int healthy = gauge_fresh(in, now) && t->valid && (in->safety & PIANO_CHG_SAFE_ALL) == PIANO_CHG_SAFE_ALL &&
                        !in->faults && !s->contact_trip &&
                        (in->valid & PIANO_CHG_IN_VERIFY) && in->verify == 0 && hv_float_matches(in);
    /* X2487-2489: a QC source's input while it changes its voltage: its row, within BC 1.2's 1500 mA at 5 V */
    const int32_t qc_type = qc ? in->type : s->type;
    const uint32_t qc_barrier = umin(piano_charge_is_qc(qc_type) ? piano_charge_qc_icl_9v(qc_type) : 500, RAMP_BC12_MA);
    const int wanted = charge_ok && c->hv && c->writes;
    const uint8_t why = !charge_ok ? PIANO_CHG_FALLBACK_HEALTH : !c->hv || !c->writes ? PIANO_CHG_FALLBACK_MODE :
                        !qc || !nonpd ? PIANO_CHG_FALLBACK_SOURCE : PIANO_CHG_FALLBACK_SAFETY;
    if (s->contract_mode != c->hv) {s->contract_mode = c->hv; if (s->hv == PIANO_CHG_HV_OFF) s->hv_retry_ms = now;}
    if (s->hv == PIANO_CHG_HV_ON || s->hv == PIANO_CHG_HV_ASKED) {
        if (wanted && healthy && qc && nonpd) {
            if (at9 && !(s->pending & (1u << PIANO_CHG_S_VOLT)) && s->volt_set_prop == PIANO_CHG_QC_VOLT &&
                s->volt_set_value == HV_MV) {
                if (s->hv == PIANO_CHG_HV_ASKED) p->events |= PIANO_CHG_EV_HV_ON;
                /* The voltage ACK carries no current. Use the same live QC type as FCC,
                 * including a reclassification while the bus stays high. */
                s->hv_ma = piano_charge_qc_icl_9v(in->type);
                s->hv = PIANO_CHG_HV_ON;
                s->contract_transition = 0;
                return s->hv_ma;
            }
            if (s->hv == PIANO_CHG_HV_ASKED && now < s->hv_asked_ms + HV_SETTLE_MS) {
                s->contract_transition = 1;
                s->transition_ma = qc_barrier;
                return 0;
            }
        }
        /* lost, unreached in time, or a gate: back to 5 V */
        const int gate = !(wanted && healthy && qc && nonpd);
        p->fallback = s->hv == PIANO_CHG_HV_ASKED && now >= s->hv_asked_ms + HV_SETTLE_MS ? PIANO_CHG_FALLBACK_TIMEOUT :
                      wanted && healthy && qc && nonpd ? PIANO_CHG_FALLBACK_READBACK : why;
        s->hv = PIANO_CHG_HV_OFF;
        if (!gate || p->fallback == PIANO_CHG_FALLBACK_TIMEOUT) {hv_failed(s, now); p->events |= PIANO_CHG_EV_HV_RETRY;}
        want_volt(s, PIANO_CHG_QC_VOLT, 5000);
        s->contract_transition = 1;
        s->transition_ma = qc_barrier;
        return 0;
    }
    /* a withdrawal in progress: the 5 V request taken and the bus back below 6 V before anything else */
    if (s->volt_want_prop == PIANO_CHG_QC_VOLT && s->volt_want_value == 5000 &&
        (!at5 || s->volt_set_prop != PIANO_CHG_QC_VOLT || s->volt_set_value != 5000 || (s->pending & (1u << PIANO_CHG_S_VOLT)))) {
        s->contract_transition = 1;
        s->transition_ma = qc_barrier;
        p->fallback = PIANO_CHG_FALLBACK_READBACK;
        return 0;
    }
    s->contract_transition = 0;
    s->hv_qc = 0;   /* at 5 V: the session ends here */
    if (!qc && s->volt_want_prop == PIANO_CHG_QC_VOLT && s->volt_want_value == 5000) {
        /* the type is no QC any more: the taken 5 V request is the last of this session; the PD session decides next */
        s->volt_want_prop = s->volt_want_value = s->volt_set_prop = s->volt_set_value = 0;
    }
    if (!(wanted && healthy && qc && nonpd)) {p->fallback = why; return 0;}
    if (!at5 || hv_waiting(s, now, 0)) return 0;
    s->contract_transition = 1;
    s->transition_ma = qc_barrier;
    if (!strict_barrier(in, s)) {p->fallback = PIANO_CHG_FALLBACK_READBACK; return 0;}
    s->hv = PIANO_CHG_HV_ASKED;
    s->hv_qc = 1;
    s->hv_pps = 0;
    s->hv_ma = piano_charge_qc_icl_9v(in->type);
    s->hv_asked_ms = now;
    want_volt(s, PIANO_CHG_QC_VOLT, HV_MV);
    p->events |= PIANO_CHG_EV_HV_ASKED;
    return 0;
}

/* The 9 V step (Ubuntu's hv_charge machine; one step per decision). Returns the source's current at 9 V while the bus is there. */
static uint32_t hv_step(const PianoChargeConfig *c, const PianoChargeInput *in, PianoChargeState *s, PianoChargePlan *p,
                        uint64_t now, int cls, int charge_ok)
{
    const int32_t bus = in->bus_mv;
    const int at_9v = bus >= HV_MIN_MV && bus <= HV_MAX_MV;
    const int qc = c->qc3 && piano_charge_is_qc3(s->type) && !(in->valid & PIANO_CHG_IN_PERIPHERAL);
    int pps = 0;
    uint32_t ma = 0;
    if (is_pd(cls) && (in->valid & PIANO_CHG_IN_PDOS)) ma = piano_charge_pdo_9v_ma(in->pdo, in->pdos, 0, &pps);
    else if (is_pd(cls) && (s->hv == PIANO_CHG_HV_ASKED || s->hv == PIANO_CHG_HV_ON)) {ma = s->hv_ma; pps = s->hv_pps;}   /* a failed
                                                                                          * PDO read is no change of offer */
    else if (qc) {ma = 1600; pps = 0;}
    /* the source has to keep offering 9 V the way it was asked for */
    if (s->hv != PIANO_CHG_HV_OFF && s->hv != PIANO_CHG_HV_BLOCKED && (pps != s->hv_pps || qc != s->hv_qc)) ma = 0;
    if (!c->writes) return 0;   /* nothing is sent: the machine stays at 5 V rather than log requests that never go out */
    if (!c->hv || !charge_ok) {
        if (volt_raised(s)) want_5v(s);
        return 0;
    }
    switch (s->hv) {
    case PIANO_CHG_HV_OFF:
        if (!ma) return 0;
        if (at_9v && !s->volt_want_prop) {
            /* already at 9 V without a request of ours (a wake without a handover): take it as asked */
            s->hv = PIANO_CHG_HV_ON;
            s->hv_pps = (uint8_t)pps;
            s->hv_qc = (uint8_t)qc;
            s->hv_ma = ma;
            p->events |= PIANO_CHG_EV_HV_ON;
            return ma;
        }
        if (hv_waiting(s, now, c->hv_parity) || (!c->hv_parity && now < s->attach_ms + HV_WAIT_MS) || bus >= HV_5V_MAX_MV) return 0;
        if (!(in->valid & PIANO_CHG_IN_VERIFY) || in->verify) return 0;   /* never in the middle of an authentication (#20) */
        s->hv = PIANO_CHG_HV_ASKED;
        s->hv_pps = (uint8_t)pps;
        s->hv_qc = (uint8_t)qc;
        s->hv_ma = ma;
        s->hv_checks = 0;
        s->hv_asked_ms = now;
        want_volt(s, qc ? PIANO_CHG_QC_VOLT : pps ? PIANO_CHG_PPS : PIANO_CHG_PD_FIXED,
                  qc || !pps ? HV_MV : piano_charge_pps_word(HV_MV, ma));
        p->events |= PIANO_CHG_EV_HV_ASKED;
        return 0;
    case PIANO_CHG_HV_ASKED:
        if (ma && at_9v) {
            s->hv = PIANO_CHG_HV_ON;
            p->events |= PIANO_CHG_EV_HV_ON;
            return ma;
        }
        if (s->hv_checks < 255) s->hv_checks++;
        if (ma && (now < s->hv_asked_ms + HV_SETTLE_MS || s->hv_checks < HV_SETTLE_DECISIONS)) return 0;
        break;
    case PIANO_CHG_HV_ON:
        if (ma && at_9v) return ma;
        if (ma && bus < HV_5V_MAX_MV && s->hv_renegs < HV_RENEG_MAX) {
            /* back at 5 V by itself (a Xiaomi charger does after its authentication): asked again after a pause */
            s->hv_renegs++;
            s->hv = PIANO_CHG_HV_OFF;
            s->hv_qc = 0;
    s->hv_list = 0;
            s->volt_want_prop = s->volt_want_value = 0;
            s->volt_set_prop = s->volt_set_value = 0;
            s->hv_retry_ms = now + HV_RENEG_MS;
            p->events |= PIANO_CHG_EV_HV_RETRY;
            return 0;
        }
        break;
    default:
        return 0;
    }
    /* not reached, dropped or refused: 5 V until the source is detached */
    want_volt(s, s->hv_qc ? PIANO_CHG_QC_VOLT : PIANO_CHG_PD_FIXED, 5000);
    s->hv = PIANO_CHG_HV_BLOCKED;
    p->events |= PIANO_CHG_EV_HV_BLOCKED;
    return 0;
}

/* The charge current of the battery's temperature: cfg.stock_table's JEITA rows on the coolest and on the warmest reading (a cold row
 * is left FCC_COLD_BACK_C above its edge), else the -300 mA/degC ramp. At once in both directions, as X. */
static uint32_t fcc_target(const PianoChargeConfig *c, PianoChargeState *s, uint32_t full, const Temps *t)
{
    if (!c->stock_table) return umin(piano_charge_fcc_thermal(full, t->valid, t->warm), piano_charge_fcc_thermal(full, t->valid, t->cool));
    if (!t->valid) return full;
    static const uint8_t edges[] = {3, 8};
    uint8_t zone = 1;
    for (unsigned i = 0; i < sizeof edges; ++i) {
        const int below = s->fcc_zone && s->fcc_zone < 1 + edges[i];
        if (t->cool < edges[i] + (below ? FCC_COLD_BACK_C : 0)) break;
        zone = (uint8_t)(1 + edges[i]);
    }
    s->fcc_zone = zone;
    const uint32_t cell = piano_charge_fcc_jeita(full, 1, zone < 1 + 8 ? zone - 1 : t->cool);
    return piano_charge_fcc_jeita(cell, 1, t->warm);
}

/* A reduction the firmware refused three times (or took and read back higher) is asked again like a stop: until it lands, the
 * higher limit stays in force at the source. xiaomi_mca.c:2514-2534 keeps its cached input on a failure and so asks again on
 * the next policy pass; the spacing here is the stop's. */
static void retry_reduction(PianoChargeState *s, int slot, uint64_t *due, uint64_t now, uint32_t value, int above)
{
    if (!above || s->want[slot] != value || s->tries[slot] < TRIES) {*due = 0; return;}
    if (!*due) {*due = now + STOP_RETRY_MS; return;}
    if (now < *due) return;
    *due = 0;
    s->tries[slot] = s->rewrites[slot] = s->mismatch[slot] = 0;
}

static void plan_fcc(const PianoChargeConfig *c, PianoChargeState *s, PianoChargePlan *p, uint64_t now, uint32_t fcc)
{
    if (!fcc || s->fcc_set == fcc) return;
    retry_reduction(s, PIANO_CHG_S_FCC, &s->fcc_retry_ms, now, fcc, s->fcc_set > fcc);
    plan_write(c, s, p, now, PIANO_CHG_S_FCC, PIANO_CHG_FCC, fcc, 4);
}

static void plan_icl(const PianoChargeConfig *c, const PianoChargeInput *in, PianoChargeState *s, PianoChargePlan *p,
                     uint64_t now, uint32_t icl)
{
    if (!icl && !in->cp_buck_owned) return;
    retry_reduction(s, PIANO_CHG_S_ICL, &s->icl_retry_ms, now, icl, s->icl_set > icl ||
                    ((in->valid & PIANO_CHG_IN_ICL) && in->icl_ma > (int32_t)icl + ICL_SLACK_MA));
    if (s->icl_set == icl && (icl || (s->touched & (1u << PIANO_CHG_S_ICL)))) {
        const int32_t rb = in->icl_ma;
        const int agrees = rb <= (int32_t)icl + ICL_SLACK_MA && rb + ICL_SLACK_MA >= (int32_t)icl;
        if (still_taken(s, p, PIANO_CHG_S_ICL, (in->valid & PIANO_CHG_IN_ICL) != 0, agrees)) return;
        s->icl_set = 0;
    }
    plan_write(c, s, p, now, PIANO_CHG_S_ICL, PIANO_CHG_ICL, icl, 4);
}

static void plan_enable(const PianoChargeConfig *c, const PianoChargeInput *in, PianoChargeState *s, PianoChargePlan *p,
                        uint64_t now, uint32_t value)
{
    /* A stop is never left for good: the 80 % hold, the thermal stops and the admin stop all rest on this one write.
     * qcom_battmgr_charge_limit_update sends the disable again on every poll while the hold lasts or the last send failed;
     * here a stop refused three times, or taken three times and read back on (the firmware turning its enable back on), is
     * asked again every STOP_RETRY_MS until the decision lets charging resume. */
    if (value) s->stop_retry_ms = 0;
    else if (s->tries[PIANO_CHG_S_ENABLE] >= TRIES && s->want[PIANO_CHG_S_ENABLE] == 0) {
        if (!s->stop_retry_ms) s->stop_retry_ms = now + STOP_RETRY_MS;
        else if (now >= s->stop_retry_ms) {
            s->stop_retry_ms = 0;
            s->tries[PIANO_CHG_S_ENABLE] = s->rewrites[PIANO_CHG_S_ENABLE] = s->mismatch[PIANO_CHG_S_ENABLE] = 0;
            if (s->enable_set == 0) s->enable_set = UNKNOWN_ENABLE;   /* taken once, read back on since: written again below */
        }
    }
    if (s->enable_set == value) {
        const int valid = (in->valid & PIANO_CHG_IN_ENABLE) != 0;
        if (still_taken(s, p, PIANO_CHG_S_ENABLE, valid, valid && in->enable == (int32_t)value)) return;
        s->enable_set = UNKNOWN_ENABLE;
    }
    plan_write(c, s, p, now, PIANO_CHG_S_ENABLE, PIANO_CHG_ENABLE, value, 1);
}

static int limit_on(const PianoChargeConfig *c) {return c->limit && c->stop_pct < 100;}

/* Without the gauges the charge limit cannot be watched: with it on, charging stops after a minute. Without a limit it goes on at
 * the 500 mA of an unknown battery on the firmware's own float (X: three missed readings, then 500 mA). */
static int stale_soc_stop(const PianoChargeConfig *c, const PianoChargeInput *in, const PianoChargeState *s)
{
    return limit_on(c) && s->soc_failures >= SOC_FAILURES_STOP &&
           (in->now_ms < s->soc_lost_ms || in->now_ms - s->soc_lost_ms >= SOC_5V_HEALTH_GRACE_MS);
}

/* The battery has what it should have (the user's limit, full, or a cell at its ceiling) and nothing else stops the charge: the
 * charger runs the tablet and the battery rests (docs/drivers/charging-policy.md 33.8). A stop for a protection is none of these. */
static int input_sound(const PianoChargeConfig *c, const PianoChargeInput *in, const PianoChargeState *s)
{
    return !s->contact_trip && !c->pause && !s->hot && !s->cold && !c->admin_stop && !in->faults && !stale_soc_stop(c, in, s) &&
           !(c->strict_contract && s->fw_block) && gauge_fresh(in, in->now_ms);
}
static int direct_supply(const PianoChargeConfig *c, const PianoChargeInput *in, const PianoChargeState *s, const PianoChargePlan *p)
{
    return (p->why_off == PIANO_CHG_OFF_LIMIT || p->why_off == PIANO_CHG_OFF_FULL || p->why_off == PIANO_CHG_OFF_CELL_FV) &&
           !s->fv_hold && !warm_fv_unproved(c, in, s) && input_sound(c, in, s);
}

/* The float reads as the one beside the pump, as asked or rounded down: no other float of ours is above the cold one. */
static int fv_raised(const PianoChargeInput *in)
{
    return (in->valid & PIANO_CHG_IN_FV) && in->fv_raw > piano_charge_fv_raw(PIANO_CHG_FV_COLD) &&
           in->fv_raw <= piano_charge_fv_raw(PIANO_CHG_FV_PUMP);
}

static void hold_fv(const PianoChargeConfig *c, const PianoChargeInput *in, PianoChargeState *s, PianoChargePlan *p,
                    uint64_t now, uint32_t target)
{
    const int valid = (in->valid & PIANO_CHG_IN_FV) != 0;
    /* the raised one also as the firmware rounds it down (the Linux port saw 4590 read back after 4690), never above the request */
    const int agrees = valid && (in->fv_raw == piano_charge_fv_raw(target) || (target == PIANO_CHG_FV_PUMP && fv_raised(in)));
    if (agrees && s->fv_set != target) {
        /* already in force (the firmware kept it across a wake): nothing to send */
        s->fv_set = target;
        if (target != PIANO_CHG_FV_DEFAULT) s->touched |= 1u << PIANO_CHG_S_FV;
        else s->touched &= (uint8_t)~(1u << PIANO_CHG_S_FV);
    }
    if (s->fv_set == target) {
        if (still_taken(s, p, PIANO_CHG_S_FV, valid, agrees)) return;
        s->fv_set = 0;
    }
    plan_write(c, s, p, now, PIANO_CHG_S_FV, PIANO_CHG_FV, target, 4);
}

static void plan_fv(const PianoChargeConfig *c, const PianoChargeInput *in, PianoChargeState *s, PianoChargePlan *p,
                    uint64_t now, const Temps *t)
{
    uint32_t target = 0;
    /* Stock's normal float, 4480 mV, on every source and at every voltage (X: one target for all of them; with the
     * firmware's 4400 the gauges stay short of Full: 4371 mV rest, 2026-12-07 at 94 %, 2026-12-08 at 89 %). Only the buck's share
     * beside the pump in the fast rows has a higher one (PIANO_CHG_FV_PUMP), and only while that share is planned. The cells' own
     * temperature picks the warm and the cold float below; without a fresh gauge reading or a temperature, and with no source, the
     * firmware's own is restored. The first false term is plan.fv_why (the buck-fast line's fv_why).
     * In direct supply the float stays too: with the charge off it is what the buck holds the system at, and at 4400 the fuller cells
     * run the tablet while the charger idles (measured 2027-01-01 at 99 %: 1.1-1.3 A out of the battery, 0-34 mA through the buck). */
    uint8_t fv_why = PIANO_CHG_FV_WHY_NONE;
    if (!piano_charge_pd_buck(c)) fv_why = PIANO_CHG_FV_WHY_NO_PD_BUCK;
    else if (!p->charge && !direct_supply(c, in, s, p)) fv_why = PIANO_CHG_FV_WHY_NO_CHARGE;
    else if (!s->attached || !(in->valid & PIANO_CHG_IN_BUS) || in->bus_mv < ONLINE_MV) fv_why = PIANO_CHG_FV_WHY_NO_BUS;
    else if (s->sleeping) fv_why = PIANO_CHG_FV_WHY_SLEEPING;
    else if (!gauge_fresh(in, now)) fv_why = PIANO_CHG_FV_WHY_GAUGE_STALE;
    else if (!t->valid) fv_why = PIANO_CHG_FV_WHY_TEMP_INVALID;
    else if (s->term_hot) fv_why = PIANO_CHG_FV_WHY_TERM_HOT;
    else {target = PIANO_CHG_FV_FULL; fv_why = PIANO_CHG_FV_WHY_FULL;}
    if (c->full_charge && !c->strict_contract) {
        target = piano_charge_fv_target(&s->term_hot, t->valid, t->warm);
        fv_why = PIANO_CHG_FV_WHY_FULL_PATH;
    } else if (warm_float(c) && s->term_hot) {
        target = PIANO_CHG_FV_HOT;   /* protection() keeps term_hot */
        fv_why = PIANO_CHG_FV_WHY_WARM_FLOAT;
    } else if (c->stock_table && s->cold_float) {
        target = PIANO_CHG_FV_COLD;
        fv_why = PIANO_CHG_FV_WHY_COLD_FLOAT;
    } else if (!target && ((s->touched & (1u << PIANO_CHG_S_FV)) ||
                           (c->hv_caps && !cp_buck_owns(in) && (in->valid & PIANO_CHG_IN_FV) &&
                            in->fv_raw >= piano_charge_fv_raw(PIANO_CHG_FV_FULL))))
        target = PIANO_CHG_FV_DEFAULT;   /* restore the firmware's float after HV, including across a reset */
    if (p->charge && target == PIANO_CHG_FV_FULL && in->cp_buck_owned && in->cp_buck_fv_mv == PIANO_CHG_FV_PUMP) {
        target = PIANO_CHG_FV_PUMP;
        fv_why = PIANO_CHG_FV_WHY_PUMP;
    }
    p->fv_mv = target;
    p->fv_why = fv_why;   /* under a restored 4400: the term that kept the stock float off */
    if (target) hold_fv(c, in, s, p, now, target);
}

static void expire_pending(PianoChargeState *s, uint64_t now)
{
    for (unsigned i = 0; i < PIANO_CHG_SLOTS; ++i)
        if ((s->pending & (1u << i)) && now >= s->pending_ms[i] + PENDING_MS) {
            s->pending &= (uint8_t)~(1u << i);
            if (s->sleeping) s->handover_fault = 1;
            /* the float may be the one asked for or the one before it: known again from its reading or the next answer */
            if (i == PIANO_CHG_S_FV && s->want[i] != s->fv_set) s->fv_set = 0;
        }
}

/* cfg.awake (v1.6.5's wake source, xiaomi_mca.c): a hold while any charger that is not an SDP/CDP computer port is attached,
 * charging or paused irrelevant. */
static int awake_hold(const PianoChargeConfig *c, const PianoChargeState *s)
{
    if (!c->awake || !s->attached || s->type < 0) return 0;
    const int cls = piano_charge_class(s->type);
    return cls != PIANO_CHG_C_SDP && cls != PIANO_CHG_C_CDP;
}

/* Battery health: the charge hysteresis, the mode's hot/cold stops, and what happens without a charge reading. Returns charge_ok. */
static int protection(const PianoChargeConfig *c, const PianoChargeInput *in, PianoChargeState *s, PianoChargePlan *p,
                      const Temps *t, uint64_t now)
{
    if (!limit_on(c)) s->hold = 0;   /* disabling health clears only its SOC vote */
    if (gauge_fresh(in, now)) {
        if (limit_on(c)) {
            const uint8_t hold = (uint8_t)piano_charge_soc_hold(s->hold, in->soc_max_pct, c->stop_pct, c->resume_pct);
            if (hold != s->hold) p->events |= hold ? PIANO_CHG_EV_LIMIT_STOP : PIANO_CHG_EV_LIMIT_RESUME;
            s->hold = hold;
        }
        s->soc_lost = s->soc_failures = 0;
    } else if (limit_on(c) || c->strict_contract) {
        if (!s->soc_lost) {s->soc_lost = 1; s->soc_lost_ms = now;}
        if (s->soc_failures < 255) s->soc_failures++;
        if (s->soc_failures == SOC_FAILURES_STOP) p->events |= PIANO_CHG_EV_SOC_LOST;
        /* An already established SOC hold is retained indefinitely; an unknown SOC never grants a resume. */
    }

    if (t->valid && (limit_on(c) || c->strict_contract || c->stock_table || s->hot || s->cold)) {
        if (ntc_valid(in)) {
            const int32_t ntc = floor_c(in->t_ntc_dc);
            s->ntc_hot = ntc >= (s->ntc_hot ? LIMIT_HOT_RELEASE_C : LIMIT_HOT_C);
            s->ntc_cold = ntc < (s->ntc_cold ? LIMIT_COLD_RELEASE_C : LIMIT_COLD_C);
        }
        if (s->ntc_hot || t->warm >= LIMIT_HOT_C) {if (!s->hot) p->events |= PIANO_CHG_EV_HOT; s->hot = 1;}
        else if (t->warm < LIMIT_HOT_RELEASE_C) s->hot = 0;
        if (s->ntc_cold || t->cool < LIMIT_COLD_C) {if (!s->cold) p->events |= PIANO_CHG_EV_COLD; s->cold = 1;}
        else if (t->cool >= LIMIT_COLD_RELEASE_C) s->cold = 0;
    }
    /* cfg.stock_table's cold float: 4500 mV while every sensor reads <= 16 degC (the warmest decides), left from 18 degC
     * (xiaomi_mca.c's cold row; protection() and plan_fv() consume the bit). */
    if (!c->stock_table || !t->valid) s->cold_float = 0;
    else if (t->warm <= 16) s->cold_float = 1;
    else if (t->warm >= 18) s->cold_float = 0;
    /* The warm row's float is 4060 mV from 48 degC (the warmest reading) until below 46; a missing
     * temperature keeps the last state (the strict session holds the currents at their floors without one). The higher pack at
     * that float (within 5 mV) holds charging until 150 mV below it or the warm row ends (the Ubuntu port's voltage hold). */
    if (warm_float(c)) {
        if (ntc_valid(in))
            s->ntc_term_hot = floor_c(in->t_ntc_dc) >= (s->ntc_term_hot ? TERM_COOL_C : TERM_HOT_C);
        if (s->ntc_term_hot || (t->valid && t->warm >= TERM_HOT_C)) s->term_hot = 1;
        else if (t->valid && t->warm < TERM_COOL_C) s->term_hot = 0;
        if (!s->term_hot) s->fv_hold = 0;
        else if (gauge_fresh(in, now) && !cp_buck_owns(in)) {
            if (in->vbat_max_mv >= (int32_t)PIANO_CHG_FV_HOT - 5) s->fv_hold = 1;
            else if (in->vbat_max_mv < (int32_t)PIANO_CHG_FV_HOT - 150) s->fv_hold = 0;
        }
    } else {
        s->fv_hold = 0;
    }
    /* X3009-3022,3842-3911. The pump owns its own profile voltage.
     * Only real endpoint evidence starts the buck hold. A missing raw
     * sample or one full gauge alone cannot authorize a recharge. */
    if (in->physical_detach) s->charging_done = s->recharged = s->cell_hold = 0;
    if (c->stock_table && !cp_buck_owns(in) && !s->term_hot && !in->physical_detach &&
        gauge_fresh(in, now) && in->vbat_max_mv > 0) {
        const int32_t fv = s->cold_float ? PIANO_CHG_FV_COLD : PIANO_CHG_FV_FULL;
        if (in->vbat_max_mv > fv) s->cell_hold = 1;
        else if (in->vbat_max_mv <= fv - 20) s->cell_hold = 0;
        const int full = in->both_full || ((in->valid & PIANO_CHG_IN_STATUS) && in->chgr_status == 5);
        if (!full && (in->valid & PIANO_CHG_IN_STATUS)) s->recharged = 0;
        if (full && !s->recharged && (in->valid & PIANO_CHG_IN_BUS) && in->bus_mv >= ONLINE_MV)
            s->charging_done = 1;
        if (s->charging_done && (in->valid & PIANO_CHG_IN_RAW_SOC) && in->raw_soc_bp <= RECHARGE_BP) {
            s->charging_done = 0;
            s->recharged = 1;
        }
    }
    p->why_off = s->contact_trip ? PIANO_CHG_OFF_FAULT : c->pause ? PIANO_CHG_OFF_PAUSE : s->hold ? PIANO_CHG_OFF_LIMIT : s->hot ? PIANO_CHG_OFF_HOT : s->cold ? PIANO_CHG_OFF_COLD :
                 (s->fv_hold || warm_fv_unproved(c, in, s)) ? PIANO_CHG_OFF_WARM_FV :
                 s->cell_hold ? PIANO_CHG_OFF_CELL_FV : s->charging_done ? PIANO_CHG_OFF_FULL :
                 c->admin_stop ? PIANO_CHG_OFF_ADMIN : in->faults ? PIANO_CHG_OFF_FAULT :
                 stale_soc_stop(c, in, s) ? PIANO_CHG_OFF_STALE :
                 c->strict_contract && s->fw_block ? PIANO_CHG_OFF_FIRMWARE : PIANO_CHG_OFF_NONE;
    return p->why_off == PIANO_CHG_OFF_NONE;
}

static uint32_t wedge_delay(const PianoChargeState *s)
{
    return WEDGE_MS << umin(s->wedge_resyncs, WEDGE_RESYNCS);
}

/* A stale VBUS read can stall an entire firmware cycle. Give the Type-C fallback its own re-link deadline. */
uint64_t piano_charge_wedge_deadline(const PianoChargeInput *in, const PianoChargeState *s)
{
    if ((in->valid & PIANO_CHG_IN_BUS) || !typec_source(in) || (!s->wedge_since_ms && !s->wedge_checks)) return 0;
    return s->wedge_since_ms + wedge_delay(s);
}

/* The firmware loses its source or its VBUS reads while the PMIC still sees Rp (Ubuntu #18). */
static void wedge_check(const PianoChargeInput *in, PianoChargeState *s, PianoChargePlan *p, uint64_t now)
{
    if (!typec_source(in)) {
        s->wedge_since_ms = 0;
        s->wedge_checks = 0;
        if (in->valid & PIANO_CHG_IN_TYPEC) s->wedge_resyncs = s->wedge_reported = 0;
        return;
    }
    if (!s->wedge_since_ms && !s->wedge_checks) s->wedge_since_ms = now;
    if (s->wedge_checks < 255) s->wedge_checks++;
    if (now < s->wedge_since_ms + wedge_delay(s) || ((in->valid & PIANO_CHG_IN_BUS) && s->wedge_checks < WEDGE_DECISIONS)) return;
    p->resync = 1;
    p->events |= PIANO_CHG_EV_WEDGE_RESYNC;
    s->wedge_since_ms = now;
    s->wedge_checks = 0;
    if (s->wedge_resyncs < WEDGE_RESYNCS) ++s->wedge_resyncs;
    if (s->wedge_resyncs == WEDGE_RESYNCS && !s->wedge_reported) {
        s->wedge_reported = 1;
        p->events |= PIANO_CHG_EV_WEDGED;
    }
}

static void attached(PianoChargeState *s, const PianoChargeConfig *c, const PianoChargeInput *in, PianoChargePlan *p)
{
    if (s->attached) return;
    if (s->hv_lost_ms && in->now_ms - s->hv_lost_ms > HV_SOURCE_RESET_MS) hv_forgiven(s);
    s->hv_lost_ms = 0;
    s->attached = 1;
    s->attach_ms = in->now_ms;
    s->type = -1;
    /* A new source can reset the firmware enable during a health hold. */
    if (c->strict_contract && s->hold && (in->valid & PIANO_CHG_IN_ENABLE) && in->enable == 1)
        s->enable_set = UNKNOWN_ENABLE;
    s->hv = PIANO_CHG_HV_OFF;
    s->hv_qc = 0;
    s->hv_list = 0;
    s->hv_renegs = s->hv_checks = 0;
    s->hv_on_ms = 0;
    s->ladder_obj = 0;
    s->stop_noted = s->fw_noted = 0;
    s->rp_taken_ms = 0;
    reset_tries(s);
    kick_reset(s, 1);
    p->events |= PIANO_CHG_EV_ATTACH;
}

/* With VBUS unreadable, use the independent Type-C advertisement within the existing thermal and collapse limits. */
static void typec_5v_limits(const PianoChargeConfig *c, const PianoChargeInput *in, PianoChargeState *s, PianoChargePlan *p,
                           const Temps *t)
{
    const int type = (in->valid & PIANO_CHG_IN_TYPE) ? piano_charge_class(in->type) : PIANO_CHG_C_NONE;
    const int usb = type == PIANO_CHG_C_SDP || type == PIANO_CHG_C_CDP;
    const int cls = usb ? type : typec_fallback_class(c, in,
        in->rp_ma >= RP_MIN_MA || type == PIANO_CHG_C_DCP ? PIANO_CHG_C_DCP : PIANO_CHG_C_TYPEC);
    p->cls = (uint8_t)cls;
    p->bus_mv = 5000;
    uint32_t icl = icl_at_5v(c, in, s, p, cls, 1);
    if (in->rp_ma < RP_MIN_MA) icl = umin(icl, 500);
    /* a source that sagged, the pump's, or a pump not proven off */
    if (s->pd_5v_sag || s->aicl_collapsed || cp_buck_owns(in) || (c->strict_contract && !(in->safety & PIANO_CHG_SAFE_CP_OFF)))
        icl = umin(icl, RP_MIN_MA);
    if (s->ramp_ceiling_ma && in->now_ms < s->ramp_retry_ms) icl = umin(icl, s->ramp_ceiling_ma);
    if (s->ramp_ma && (in->valid & PIANO_CHG_IN_ICL)) icl = umin(icl, s->ramp_ma);
    if (s->ramp_fine && s->icl_set) icl = umin(icl, s->icl_set);
    p->icl_ma = board_cap(s, p, icl);
    const uint32_t full = umin(piano_charge_fcc_full(cls, 0), stock_pd(c) ? PIANO_CHG_RP_ABS_MAX : fcc_cap(c));
    p->fcc_ma = fcc_target(c, s, full, t);
    piano_wired_buck(piano_skin_level(&s->skin_stage, 0, 0, in->display_dark), 0, &p->icl_ma, &p->fcc_ma);
    if ((c->strict_contract && (!gauge_fresh(in, in->now_ms) || !t->valid)) || !p->fcc_ma) p->fcc_ma = PIANO_CHG_FCC_DEFAULT;
}

/* A PMIC-confirmed CC detach explains VBUS decay. UCSI alone can also go offline during a source fault: not this. */
static int cc_detached(const PianoChargeInput *in)
{
    return in->physical_detach && (in->valid & PIANO_CHG_IN_TYPEC) && !in->typec_source;
}

static void detached(const PianoChargeConfig *c, const PianoChargeInput *in, PianoChargeState *s, PianoChargePlan *p, uint64_t now)
{
    /* A sag is a drop while the source stays attached; an unplug is not one. The PMIC's Type-C block without a source on
     * either CC line is the unplug, and it clears the sag at once, as the reference's offline pass goes back to "may ask for
     * 9 V" (xiaomi_mca.c: !online, hv = OFF). Without that reading (UCSI alone, or a bus gone under a live connector) the
     * supply may be recovering from its own over-current cut: only a sustained absence admits the high votes again.
     * Captured 2026-12-26: replugged after 9.5 s, 9 V and MiPPS stayed blocked for the whole connection. */
    if (!p->own_bus) {
        if (!s->pd_detach_since_ms) s->pd_detach_since_ms = now ? now : 1;
        if (cc_detached(in) || now >= s->pd_detach_since_ms + BUS_GONE_MS) {
            s->pd_hv_sag = s->pd_5v_sag = 0;
            s->hv_cut_ma = 0;
        }
    }
    if (s->attached) {
        p->events |= PIANO_CHG_EV_DETACH;
        s->hv_lost_ms = now ? now : 1;
        /* A plug pulled by hand is no failure of the source: the next one starts fresh. Without the connector's word a bus gone
         * after a request may be the source's hard reset, and one gone after a step its over-current cut. */
        if (cc_detached(in)) hv_forgiven(s);
        else if (s->hv == PIANO_CHG_HV_ASKED ||
                 (s->hv == PIANO_CHG_HV_ON && (!s->hv_on_ms || now < s->hv_on_ms + HV_STEADY_MS))) hv_failed(s, now);
        reset_tries(s);
        if (!cc_detached(in) && s->ramp_ma > s->ramp_row_ma && s->ramp_step_ms && now < s->ramp_step_ms + RP_QUICK_MS)
            ramp_back(s, p, PIANO_CHG_BACK_DETACH, (in->valid & PIANO_CHG_IN_BUS) ? in->bus_mv : 0, now);
    }
    s->rp_distrust = 0;   /* the next source is another one */
    s->rp_taken_ms = 0;
    ramp_restart(s);
    kick_reset(s, 1);   /* a stop of a restart in force is lifted below with any stop of ours */
    s->attached = s->stale_withdraw = 0;
    s->charging_done = s->recharged = s->cell_hold = 0;
    s->aicl_collapsed = s->aicl_enabled = s->restart_aicl = 0;
    s->aicl_floor = s->aicl_ran_ma = 0;
    s->hv_aicl_asked = 0;
    s->aicl_watch_ms = 0;
    s->hv_ma = 0;
    s->pd_5v_high = 0;
    if (warm_float(c) || (s->touched & (1u << PIANO_CHG_S_FV))) {
        const Temps invalid = {0, 0, 0};
        plan_fv(c, in, s, p, now, &invalid);
    }
    s->type = -1;
    s->hv = PIANO_CHG_HV_OFF;
    s->hv_pps = s->pps_acked = s->pps_failed = s->pps_buck_refused = s->fixed_ma_asked = 0;
    s->hv_qc = 0;
    s->hv_list = 0;
    s->hv_renegs = 0;
    s->hv_on_ms = 0;
    s->volt_set_prop = s->volt_set_value = s->volt_want_prop = s->volt_want_value = 0;   /* the next source starts at 5 V */
    s->stop_noted = s->fw_noted = 0;
    /* The firmware keeps the last limits for the next source: restore its own where we wrote. Keep the battery's SOC
     * inhibit across detach so a replug cannot restart charging before the first decision. */
    const int charge_ok = p->why_off == PIANO_CHG_OFF_NONE;
    if (!charge_ok && !p->own_bus && p->why_off != PIANO_CHG_OFF_FIRMWARE) plan_enable(c, in, s, p, now, 0);
    const int rb_raised = (in->valid & PIANO_CHG_IN_ICL) && in->icl_ma > (int32_t)PIANO_CHG_ICL_DEFAULT + ICL_SLACK_MA;
    if (((s->touched & (1u << PIANO_CHG_S_ICL)) || rb_raised) && s->icl_set != PIANO_CHG_ICL_DEFAULT)
        plan_write(c, s, p, now, PIANO_CHG_S_ICL, PIANO_CHG_ICL, PIANO_CHG_ICL_DEFAULT, 4);
    if ((s->touched & (1u << PIANO_CHG_S_FCC)) && s->fcc_set != PIANO_CHG_FCC_DEFAULT &&
        (!p->own_bus || s->fcc_set > PIANO_CHG_FCC_DEFAULT))
        plan_write(c, s, p, now, PIANO_CHG_S_FCC, PIANO_CHG_FCC, PIANO_CHG_FCC_DEFAULT, 4);
    if (s->disabled && charge_ok && !p->own_bus && (!c->strict_contract || !limit_on(c) || gauge_fresh(in, now)))
        plan_write(c, s, p, now, PIANO_CHG_S_ENABLE, PIANO_CHG_ENABLE, 1, 1);
    p->icl_ma = PIANO_CHG_ICL_DEFAULT;
    p->fcc_ma = PIANO_CHG_FCC_DEFAULT;
    p->charge = (uint8_t)(charge_ok && (!p->own_bus || !s->disabled));
    wedge_check(in, s, p, now);
}

/* The sleep handover (Ubuntu v1.1.0): the attached type's 5 V limits (not 100 mA), the source back at 5 V, and with battery health
 * on and the limit not reached, charging stopped for the sleep (the limit cannot be watched while the system is suspended). */
static void handover(const PianoChargeConfig *c, const PianoChargeInput *in, PianoChargeState *s, PianoChargePlan *p,
                     const Temps *t, uint64_t now)
{
    if (!s->sleeping) {s->sleeping = 1; p->events |= PIANO_CHG_EV_SLEEP;}
    s->hold_awake = 0;
    const int rp_only = !(in->valid & PIANO_CHG_IN_BUS) && typec_source(in);
    if (rp_only) typec_5v_limits(c, in, s, p, t);
    const int cls = rp_only ? p->cls : c->strict_contract && strict_contract(in) ?
                    (in->contract_protocol == 2 ? PIANO_CHG_C_PD_PPS : PIANO_CHG_C_PD) :
                    s->attached ? typec_fallback_class(c, in, piano_charge_class(s->type)) : PIANO_CHG_C_NONE;
    p->cls = (uint8_t)cls;
    if (p->why_off == PIANO_CHG_OFF_NONE && limit_on(c) &&
        (!c->sleep_charge || piano_charge_pd_buck(c) || (c->strict_contract && !gauge_fresh(in, now))))
        p->why_off = PIANO_CHG_OFF_SLEEP;
    p->charge = (uint8_t)(p->why_off == PIANO_CHG_OFF_NONE);
    if (!p->charge && p->why_off != PIANO_CHG_OFF_FIRMWARE) plan_enable(c, in, s, p, now, 0);
    if (c->writes && cls != PIANO_CHG_C_NONE && (cls != PIANO_CHG_C_REFUSED || c->strict_contract)) {
        /* the row, not the Rp current: nothing watches the bus while the system is suspended */
        uint32_t icl = rp_only ? p->icl_ma : board_cap(s, p, icl_at_5v(c, in, s, p, cls, 0));
        if (s->ramp_ma && (in->valid & PIANO_CHG_IN_ICL)) icl = umin(icl, s->ramp_ma);
    if (s->ramp_fine && s->icl_set) icl = umin(icl, s->icl_set);
        s->rp_taken_ms = 0;
        uint32_t fcc = rp_only ? p->fcc_ma :
                       fcc_target(c, s, umin(piano_charge_fcc_full(cls, 0), fcc_cap(c)), t);
        if (c->strict_contract) {
            if (!icl) icl = PIANO_CHG_ICL_DEFAULT;
            if (!fcc) fcc = PIANO_CHG_FCC_DEFAULT;
            if (is_pd(cls))
                icl = umin(icl, strict_contract(in) ? in->contract_ma : PIANO_CHG_ICL_DEFAULT);
        }
        if (c->strict_contract && (volt_raised(s) || in->bus_mv >= HV_5V_MAX_MV)) {
            s->contract_transition = 1;
            s->transition_ma = barrier_ma(in, 0);
            icl = umin(icl, s->transition_ma);
        }
        if (cp_buck_owns(in)) icl = umin(icl, in->cp_buck_icl_ma);
        if (in->cp_buck_fcc_ma) fcc = umin(fcc, in->cp_buck_fcc_ma);
        if (p->charge && s->disabled && (!c->strict_contract || gauge_fresh(in, now))) {
            /* a charging restart's stop (or one of battery health's being lifted): charging stays on for the sleep */
            plan_write(c, s, p, now, PIANO_CHG_S_ENABLE, PIANO_CHG_ENABLE, 1, 1);
        }
        kick_reset(s, 0);
        if (s->contract_transition || (s->touched & (1u << PIANO_CHG_S_FCC))) plan_fcc(c, s, p, now, fcc);
        if (c->hv_caps || (s->touched & (1u << PIANO_CHG_S_ICL))) plan_icl(c, in, s, p, now, icl);
        if (c->strict_contract && in->bus_mv >= HV_5V_MAX_MV) want_volt(s, withdraw_prop(s), 5000);
        else want_5v(s);
        if (strict_voltage_ready(c, in, s)) plan_volt(c, s, p, now);
        p->icl_ma = icl;
        p->fcc_ma = fcc;
        p->bus_mv = 5000;
    }
    if (warm_float(c) || (s->touched & (1u << PIANO_CHG_S_FV))) {
        const Temps invalid = {0, 0, 0};
        plan_fv(c, in, s, p, now, &invalid);
    }
    /* Hardware refusal or a lost completion remains a fault; elapsed time never proves a handover. */
    p->sleep_ready = p->writes == 0 && s->pending == 0 && !s->handover_fault &&
                     (!p->fv_mv || !c->hv_caps ||
                      ((in->valid & PIANO_CHG_IN_FV) && in->fv_raw == piano_charge_fv_raw(p->fv_mv)));
    if (c->strict_contract && p->sleep_ready && s->attached) {
        const int stopped = !p->charge;
        p->sleep_ready = (in->valid & PIANO_CHG_IN_ENABLE) && in->enable == (stopped ? 0 : 1) &&
                         (in->valid & PIANO_CHG_IN_BUS) && in->bus_mv < HV_5V_MAX_MV &&
                         (!is_pd(cls) || (strict_contract(in) && in->contract_mv < HV_5V_MAX_MV));
    }
    if (c->hv_caps && p->sleep_ready && p->icl_ma)
        p->sleep_ready = (in->valid & PIANO_CHG_IN_ICL) && in->icl_ma >= 0 &&
                         (uint32_t)in->icl_ma <= p->icl_ma;
}

/* The float voltage in force: 0x2007 as read (2 mV - 3600), else the firmware's own 4400 mV. */
static int32_t fv_in_force(const PianoChargeInput *in)
{
    return (in->valid & PIANO_CHG_IN_FV) && in->fv_raw > 0 ? (in->fv_raw + 3600) / 2 : (int32_t)PIANO_CHG_FV_DEFAULT;
}

/* The charging restart (cfg.kick, docs §17), after the enable's own rules in a decision. It starts only when those planned nothing
 * for 0x2003 and no stop of ours is in force, so the stop is the restart's alone; the resume is the enable's own rule (a stop of
 * ours is lifted at the next decision once the 0 is through), so a restart cut short anywhere (a refusal, no answer, a detach, a
 * sleep, a shutdown, a new generation) still ends with 0x2003 = 1. Conditions to start: the policy's input limit and charge current
 * taken and nothing of them in flight, charging allowed (battery health, its hot and cold stops), the firmware's own enable reading
 * 1 (a 0 of its own is never overridden), both packs read at most 95 % and 30 mV below the float voltage in force, the
 * packs within 30 mA of 0 on two gauge readings 20 s apart or more, and at the decision the bus at 4.65 V or more and its current
 * 150 mA or more below the limit it is held to (limit_ma). */
static int status_idle(const PianoChargeInput *in)
{
    return (in->valid & PIANO_CHG_IN_STATUS) && (in->chgr_status == 6 || in->chgr_status == 7) &&
           !in->both_full && !in->input_suspended && !cp_buck_owns(in);
}

static void kick(const PianoChargeConfig *c, const PianoChargeInput *in, PianoChargeState *s, PianoChargePlan *p, uint64_t now,
                 const Temps *t, int charge_ok, uint32_t limit_ma)
{
    const uint64_t g = in->gauge_ms ? in->gauge_ms : now;
    const uint8_t enable_bit = (uint8_t)(1u << PIANO_CHG_S_ENABLE);
    if ((!c->kick && !s->recover_5v && s->kick_stage == PIANO_CHG_KICK_IDLE) || !c->writes) {kick_reset(s, 0); goto out;}
    /* the 0 held its time: the enable's rule plans the 1 (this decision already, or the next), whatever the 0's answer was */
    if (s->kick_stage == PIANO_CHG_KICK_STOPPING && !kick_holding(s, now)) s->kick_stage = PIANO_CHG_KICK_RESUMING;
    if (s->kick_stage == PIANO_CHG_KICK_RESUMING) {
        if (s->enable_set == 1 && !s->disabled) {
            s->kick_stage = PIANO_CHG_KICK_WATCHING;
            s->kick_resumed_ms = now ? now : 1;
            s->fcc_set = 0;   /* the charge current again (no read-back: the firmware may have dropped it with the enable) */
            p->kick_events |= PIANO_CHG_KICK_EV_RESUMED;
        } else if (now >= s->kick_ms + 2 * KICK_STAGE_MS) {
            kick_reset(s, 0);
            p->kick_events |= PIANO_CHG_KICK_EV_ABANDONED;
        }
        goto out;
    }
    if (s->kick_stage == PIANO_CHG_KICK_WATCHING) {
        if (now >= s->kick_resumed_ms + 2 * KICK_STAGE_MS) {kick_reset(s, 0); goto out;}   /* no gauge reading to judge it by */
        if (!soc_valid(in) || g < s->kick_resumed_ms + KICK_SETTLE_MS) goto out;
        s->kick_ibat_ma = in->ibat_ma;
        p->kick_ibat_ma = in->ibat_ma;
        if (in->ibat_ma >= KICK_CHARGING_MA) {
            s->kick_result = 1;
            p->kick_events |= PIANO_CHG_KICK_EV_CHARGING;
        } else {
            s->kick_result = 2;
            p->kick_events |= PIANO_CHG_KICK_EV_NONE;
            if (s->kick_count >= KICK_MAX) p->kick_events |= PIANO_CHG_KICK_EV_GAVE_UP;
        }
        kick_reset(s, 0);
        goto out;
    }
    if (s->kick_stage != PIANO_CHG_KICK_IDLE || in->input_suspended || in->both_full ||
        ((in->valid & PIANO_CHG_IN_STATUS) && in->chgr_status == 5) || !gauge_fresh(in, now)) goto out;
    {
        const int32_t spare = (int32_t)limit_ma - in->ibus_ma;
        const int recover = s->recover_5v && status_idle(in) && charge_ok && !s->disabled &&
                            !(s->pending & (enable_bit | (1u << PIANO_CHG_S_VOLT))) &&
                            (in->valid & PIANO_CHG_IN_ENABLE) && in->enable == 1 &&
                            (in->valid & PIANO_CHG_IN_BUS) && in->bus_mv >= ONLINE_MV && in->bus_mv < HV_5V_MAX_MV &&
                            !s->contract_transition && s->hv == PIANO_CHG_HV_OFF;
        const int ready = c->kick && !status_idle(in) && charge_ok && !s->disabled && !(s->pending & (enable_bit | (1u << PIANO_CHG_S_FCC) | (1u << PIANO_CHG_S_ICL))) &&
                          s->icl_set && s->fcc_set && s->kick_count < KICK_MAX && (!s->kick_count || now >= s->kick_ms + KICK_GAP_MS) &&
                          (in->valid & PIANO_CHG_IN_ENABLE) && in->enable == 1 && s->hv != PIANO_CHG_HV_ASKED &&
                          soc_valid(in) && in->soc_max_pct <= KICK_SOC_MAX && in->vbat_max_mv > 0 &&
                          in->vbat_max_mv + KICK_FV_MARGIN_MV <= fv_in_force(in) && t->valid;
        const int idle = in->ibat_ma >= -KICK_IDLE_MA && in->ibat_ma <= KICK_IDLE_MA;
        if (!recover && (!ready || !idle)) {s->kick_idle_ms = 0; goto out;}
        if (!recover && !s->kick_idle_ms) {s->kick_idle_ms = g ? g : 1; goto out;}
        const int spare_ok = (in->valid & PIANO_CHG_IN_BUS) && in->bus_mv >= RAMP_UP_MV && (in->valid & PIANO_CHG_IN_IBUS) &&
                             limit_ma && spare >= KICK_SPARE_MA;
        if (!recover && (g < s->kick_idle_ms + KICK_IDLE_MS || !spare_ok)) goto out;
        plan_write(c, s, p, now, PIANO_CHG_S_ENABLE, PIANO_CHG_ENABLE, 0, 1);
        if (!(s->pending & enable_bit)) goto out;   /* not planned (the plan is full): the next decision */
        s->kick_stage = PIANO_CHG_KICK_STOPPING;
        if (s->kick_count < 255) s->kick_count++;
        s->kick_ms = now ? now : 1;
        s->kick_idle_ms = 0;
        s->kick_ibat_ma = in->ibat_ma;
        p->kick_events |= PIANO_CHG_KICK_EV_START;
        p->kick_ibat_ma = in->ibat_ma;
        p->kick_spare_ma = spare;
    }
out:
    p->kick_stage = s->kick_stage;
    p->kick_count = s->kick_count;
}

static void decide_inner(const PianoChargeConfig *c, const PianoChargeInput *in, PianoChargeState *s, PianoChargePlan *p)
{
    zero(p, sizeof *p);
    const uint64_t now = in->now_ms;
    s->decisions++;
    p->events = s->events;
    s->events = 0;
    if (!s->started) {
        s->started = 1;
        s->generation = in->generation;
        s->wakes = in->wakes;
        forget(c, s, now);
    }
    if (in->generation != s->generation) {
        s->generation = in->generation;
        forget(c, s, now);
        p->events |= PIANO_CHG_EV_GENERATION;
    }
    if (in->wakes != s->wakes) {
        s->wakes = in->wakes;
        forget(c, s, now);
        s->sleeping = 0;
        s->wedge_resyncs = s->wedge_reported = 0;
        p->resync = 1;
        p->events |= PIANO_CHG_EV_WAKE;
    }
    expire_pending(s, now);
    const Temps t = temps(in, s);
    board_check(in, s, p);
    if (c->strict_contract && (in->valid & PIANO_CHG_IN_ENABLE)) {
        if (in->enable == 0 && !s->disabled && s->enable_set != 0) s->fw_block = 1;
        else if (in->enable == 1) s->fw_block = 0;
    }
    const int charge_ok = protection(c, in, s, p, &t, now);
    const int raising = s->raising;   /* ends with this decision, unless it goes on with it */
    s->raising = 0;
    if (charge_ok != s->charge_ok) {s->charge_ok = (uint8_t)charge_ok; s->off_since_ms = now; s->stop_noted = 0;}
    const int rp_present = typec_source(in);
    const int bus_valid = (in->valid & PIANO_CHG_IN_BUS) != 0;
    const int source_class = typec_fallback_class(c, in,
        piano_charge_class((in->valid & PIANO_CHG_IN_TYPE) ? in->type : s->type));
    const int track_paused_5v = !volt_raised(s) && source_aicl_5v(c, in, source_class);
    if (c->pause && !in->physical_detach && p->why_off == PIANO_CHG_OFF_PAUSE && s->attached && !track_paused_5v &&
        (bus_valid || !(in->valid & PIANO_CHG_IN_TYPEC))) {
        /* the charge pause: the guarded enable write stops charging; the contract and the limits in force stay (the charger
         * powers the system at them), the pump is withdrawn by the owner. A detach restores the firmware's own limits as
         * always (detached()); the pause itself lives in the config and survives it. */
        if (!p->own_bus) plan_enable(c, in, s, p, now, 0);
        /* Only the float of the buck's share beside the pump does not stay, nor one whose answer was lost or is still to come: it is
         * the value last asked for until 4480 is, and after that what the float reads. */
        if (s->fv_set == PIANO_CHG_FV_PUMP || s->want[PIANO_CHG_S_FV] == PIANO_CHG_FV_PUMP ||
            (piano_charge_pump(c) && (in->valid & PIANO_CHG_IN_FV) && in->fv_raw > piano_charge_fv_raw(PIANO_CHG_FV_COLD)))
            hold_fv(c, in, s, p, now, PIANO_CHG_FV_FULL);
        p->charge = 0;
        p->icl_ma = s->icl_set ? s->icl_set : PIANO_CHG_ICL_DEFAULT;
        /* The system still draws through the input. A QC source reclassified during the pause carries its own row at the high
         * bus, so a retained vote (or one still on its way) above that row comes down to it. Never up. */
        const int live_type = (in->valid & PIANO_CHG_IN_TYPE) ? in->type : s->type;
        const uint32_t held = (s->pending & (1u << PIANO_CHG_S_ICL)) ? umax(s->icl_set, s->want[PIANO_CHG_S_ICL]) : s->icl_set;
        if (c->strict_contract && !cp_buck_owns(in) && bus_valid && in->bus_mv >= HV_5V_MAX_MV &&
            (in->valid & PIANO_CHG_IN_NONPD) && piano_charge_is_qc(live_type) && held > piano_charge_qc_icl_9v(live_type)) {
            p->icl_ma = umin(p->icl_ma, piano_charge_qc_icl_9v(live_type));
            plan_icl(c, in, s, p, now, p->icl_ma);
        }
        p->fcc_ma = s->fcc_set ? s->fcc_set : PIANO_CHG_FCC_DEFAULT;
        p->bus_mv = volt_raised(s) ? HV_MV : 5000;
        s->hold_awake = p->hold_awake = (uint8_t)(c->writes && awake_hold(c, s));
        p->sleep_ready = (uint8_t)(p->writes == 0 && s->pending == 0 && !s->handover_fault);
        return;
    }
    /* Independent Type-C evidence identifies our sourced VBUS even when the codec has no bus reading.
     * Retire the old attach without releasing its charge inhibit. A real source gets a fresh decision. */
    if ((c->own_bus || hv_caps(c)) && (in->valid & PIANO_CHG_IN_OWN_BUS)) {
        p->own_bus = 1;
        s->pd_detach_since_ms = 0;
        detached(c, in, s, p, now);
        p->charge = 0;
        s->hold_awake = 0;
        if (!charge_ok && p->why_off != PIANO_CHG_OFF_FIRMWARE) plan_enable(c, in, s, p, now, 0);
        if (in->sleep == PIANO_CHG_WILL_SLEEP) {
            if (!s->sleeping) p->events |= PIANO_CHG_EV_SLEEP;
            s->sleeping = 1;
            p->sleep_ready = p->writes == 0 && s->pending == 0 && !s->handover_fault;
        } else s->sleeping = 0;
        return;
    }
    const int pd_buck = piano_charge_pd_buck(c);
    if (bus_valid) {
        s->stale_withdraw = 0;
        const int live = rp_present || strict_contract(in);
        if (!in->physical_detach && (in->bus_mv >= ONLINE_MV || live)) s->pd_detach_since_ms = 0;
        if (pd_buck && !cc_detached(in) && !cp_buck_owns(in)) {
            if (s->hv == PIANO_CHG_HV_ON && !s->hv_qc && s->volt_want_value != 5000 &&
                (in->bus_mv < HV_MIN_MV || in->bus_mv > HV_MAX_MV))
                hv_sagged(s, now);
            if (s->pd_5v_high && in->bus_mv < RP_SAG_MV) s->pd_5v_sag = 1;
        }
    } else if (!in->physical_detach) s->pd_detach_since_ms = 0;
    if (in->physical_detach && !(in->valid & PIANO_CHG_IN_OWN_BUS) &&
        in->sleep != PIANO_CHG_WILL_SLEEP) {
        detached(c, in, s, p, now);
        /* The codec restores its power-on limits for the next cable. This source supplies zero. */
        p->icl_ma = p->fcc_ma = p->charge = s->hold_awake = 0;
        return;
    }
    if (in->sleep == PIANO_CHG_WILL_SLEEP) {handover(c, in, s, p, &t, now); return;}
    s->sleeping = 0;
    p->hold_awake = s->hold_awake;
    p->charge = (uint8_t)charge_ok;
    if (!charge_ok) kick_reset(s, 0);
    if (!bus_valid) {
        if (rp_present) {
            attached(s, c, in, p);
            typec_5v_limits(c, in, s, p, &t);
            wedge_check(in, s, p, now);
            s->contract_ok = s->contract_cls = 0;
            if (s->ramp_ma && s->ramp_ma != p->icl_ma) ramp_restart(s);
            if (c->strict_contract) strict_fallback(in, s, p, PIANO_CHG_FALLBACK_READBACK);
            if (s->contract_transition) {
                p->icl_ma = umin(p->icl_ma, s->transition_ma);
                p->transition = 1;
            }
            if (!charge_ok && p->why_off != PIANO_CHG_OFF_FIRMWARE) plan_enable(c, in, s, p, now, 0);
            if (!cp_buck_owns(in)) {
                plan_icl(c, in, s, p, now, p->icl_ma);
                plan_fcc(c, s, p, now, p->fcc_ma);
            }
            if (s->contract_transition && strict_voltage_ready(c, in, s)) plan_volt(c, s, p, now);
            if (charge_ok && s->disabled && (!c->strict_contract || gauge_fresh(in, now)))
                plan_enable(c, in, s, p, now, 1);
            const Temps invalid = {0, 0, 0};
            plan_fv(c, in, s, p, now, &invalid);
            return;
        }
        if ((in->valid & PIANO_CHG_IN_TYPEC) && !strict_contract(in)) {
            detached(c, in, s, p, now);
            p->icl_ma = p->fcc_ma = p->charge = 0;
            s->hold_awake = p->hold_awake = 0;
            return;
        }
        wedge_check(in, s, p, now);
        /* Both paths unknown: retain the attachment, without authorizing a current rise. */
        if (s->attached) {
            p->cls = PIANO_CHG_C_TYPEC;
            p->bus_mv = 5000;
            p->icl_ma = board_cap(s, p, umin(s->icl_set ? s->icl_set : PIANO_CHG_ICL_DEFAULT, 500));
            p->fcc_ma = PIANO_CHG_FCC_DEFAULT;
        }
        if (!charge_ok && p->why_off != PIANO_CHG_OFF_FIRMWARE) plan_enable(c, in, s, p, now, 0);
        if (c->strict_contract && volt_raised(s)) {
            s->contract_transition = 1; s->transition_ma = PIANO_CHG_ICL_DEFAULT;
            want_5v(s);
            plan_icl(c, in, s, p, now, in->cp_buck_owned ? 0 : PIANO_CHG_ICL_DEFAULT);
            plan_fcc(c, s, p, now, PIANO_CHG_FCC_DEFAULT);
            if (strict_voltage_ready(c, in, s)) plan_volt(c, s, p, now);
            p->fallback = PIANO_CHG_FALLBACK_READBACK; p->transition = 1;
        }
        if (warm_float(c) || (s->touched & (1u << PIANO_CHG_S_FV))) {
            const Temps invalid = {0, 0, 0};
            plan_fv(c, in, s, p, now, &invalid);
        }
        return;
    }
    if (in->bus_mv < ONLINE_MV && c->strict_contract &&
        (rp_present || strict_contract(in) || (s->attached && !(in->valid & PIANO_CHG_IN_TYPEC)) ||
         (piano_charge_source_aicl(c) && (in->valid & PIANO_CHG_IN_NONPD)))) {
        /* VBUS can disappear before CC. Count the failed request before withdrawal clears ASKED. */
        if (s->hv == PIANO_CHG_HV_ASKED || s->pd_hv_sag) {hv_failed(s, now); s->hv = PIANO_CHG_HV_OFF;}
        s->pd_hv_sag = 0;
        if (piano_charge_source_aicl(c) &&
            s->aicl_watch_ms && now - s->aicl_watch_ms <= AICL_WATCH_MS)
            s->aicl_collapsed = 1;
        if (piano_charge_source_aicl(c) && !strict_contract(in) && !volt_raised(s) && (s->aicl_floor || s->ramp_fine)) {
            s->aicl_collapsed = 1;
            ramp_restart(s);
            s->ramp_fine = 1;
            s->ramp_ma = PIANO_CHG_ICL_DEFAULT;
        }
        /* A live connector with a missing bus reading is not a detach and cannot lift a safety stop. */
        if (!charge_ok && p->why_off != PIANO_CHG_OFF_FIRMWARE) plan_enable(c, in, s, p, now, 0);
        strict_fallback(in, s, p, PIANO_CHG_FALLBACK_READBACK);
        s->transition_ma = PIANO_CHG_ICL_DEFAULT;
        if (rp_present || s->attached) {
            p->cls = PIANO_CHG_C_TYPEC;
            p->bus_mv = 5000;
            p->icl_ma = PIANO_CHG_ICL_DEFAULT;
            p->fcc_ma = 500;
            wedge_check(in, s, p, now);
        }
        plan_icl(c, in, s, p, now, in->cp_buck_owned ? 0 : PIANO_CHG_ICL_DEFAULT);
        plan_fcc(c, s, p, now, 500);
        plan_fv(c, in, s, p, now, &t);
        if (strict_voltage_ready(c, in, s)) plan_volt(c, s, p, now);
        return;
    }
    if (in->bus_mv < ONLINE_MV) {
        detached(c, in, s, p, now);
        s->hold_awake = p->hold_awake = 0;
        return;
    }
    s->wedge_since_ms = 0;
    s->wedge_checks = s->wedge_resyncs = s->wedge_reported = 0;
    attached(s, c, in, p);
    /* the type: a failed read changes nothing; a new type starts its limits afresh */
    if (in->valid & PIANO_CHG_IN_TYPE) {
        if (in->type != s->type) {
            const int was = s->type >= 0 ? piano_charge_class(s->type) : PIANO_CHG_C_NONE;
            const int now_cls = piano_charge_class(in->type);
            if (s->type >= 0) p->events |= PIANO_CHG_EV_TYPE;
            /* A type flap can reopen the fixed-voltage retry budget. It does not clear a blocked PPS attachment. */
            if (is_pd(now_cls) && s->type >= 0 && !is_pd(was) && s->hv == PIANO_CHG_HV_BLOCKED &&
                !s->hv_pps && s->hv_renegs < HV_RENEG_MAX) {
                s->hv_renegs++;
                s->hv = PIANO_CHG_HV_OFF;
                if (s->hv_retry_ms < now + HV_RENEG_MS) s->hv_retry_ms = now + HV_RENEG_MS;
            }
            s->type = in->type;
            s->aicl_ran_ma = s->aicl_floor = 0;
            reset_tries(s);
        }
    }
    /* The voltage stays up for the system in direct supply, and while the warm float (its write not read back yet, or the cells at
     * it) holds only the charge. 5 V x 3 A does not carry this tablet under load. */
    const int hv_bypass_ok = direct_supply(c, in, s, p) || (p->why_off == PIANO_CHG_OFF_WARM_FV && input_sound(c, in, s));
    const int input_hv_ok = charge_ok || hv_bypass_ok;
    if (notify_hold(c, in, s, &t, now, input_hv_ok)) {
        /* T-14b: the limits in force stay; only a board hold may act in this decision. The burst's start is latched as strict_hv
         * does, so its 5 s bound on a notification storm still counts from the first one. */
        s->notify_holds++;
        p->notify_held = 1;
        if (!s->contract_notify_seen) {s->contract_notify_seen = 1; s->contract_notify_since = in->contract_notify_ms;}
        else if (in->contract_notify_ms < s->contract_notify_since) s->contract_notify_since = in->contract_notify_ms;
        p->hv = s->hv;
        /* the class of the decision whose limits are held (the type's class beside a fixed contract's was a second class on
         * every status poll: "PD PPS" and "PD" in turn) */
        p->cls = (uint8_t)(s->contract_cls ? s->contract_cls :
                           s->hv == PIANO_CHG_HV_ON ? (s->hv_pps ? PIANO_CHG_C_PD_PPS : PIANO_CHG_C_PD) : piano_charge_class(s->type));
        p->charge = (uint8_t)charge_ok;
        if (!charge_ok && p->why_off != PIANO_CHG_OFF_FIRMWARE) plan_enable(c, in, s, p, now, 0);
        const int pd_hv = pd_buck && s->hv == PIANO_CHG_HV_ON && !s->hv_qc;
        if (pd_hv) p->icl_why = PIANO_CHG_ICL_9V;
        const uint32_t icl_in_force = held_limit(s, PIANO_CHG_S_ICL, s->icl_set);
        const uint32_t fcc_in_force = held_limit(s, PIANO_CHG_S_FCC, s->fcc_set);
        const uint32_t held_icl = board_cap(s, p, icl_in_force);
        const uint32_t held_fcc = held_icl < icl_in_force && (!pd_hv || stock_pd(c)) ?
                                  umin(fcc_in_force, umax(2 * held_icl, PIANO_CHG_FCC_DEFAULT)) : fcc_in_force;
        p->icl_ma = held_icl;
        p->fcc_ma = held_fcc;
        p->bus_mv = s->hv == PIANO_CHG_HV_ON ? HV_MV : 5000;
        if (held_icl < icl_in_force) {
            plan_fcc(c, s, p, now, held_fcc);
            plan_icl(c, in, s, p, now, held_icl);
        }
        plan_fv(c, in, s, p, now, &t);
        s->hold_awake = p->hold_awake = (uint8_t)(c->writes && ((limit_on(c) && charge_ok && soc_valid(in)) || awake_hold(c, s)));
        return;
    }
    s->notify_holds = 0;
    if (s->type < 0 && !c->strict_contract) {
        if (!charge_ok) plan_enable(c, in, s, p, now, 0);
        return;
    }
    /* a list session's class is the firmware's type for all of it (with or without a decoded request: one class, one row) */
    int cls = c->strict_contract && s->hv_list && is_pd(piano_charge_class(s->type)) ? piano_charge_class(s->type) :
              c->strict_contract && strict_contract(in) ?
              (in->contract_protocol == 2 ? PIANO_CHG_C_PD_PPS : PIANO_CHG_C_PD) :
              typec_fallback_class(c, in, piano_charge_class(s->type));
    if (piano_charge_source_aicl(c) && cls == PIANO_CHG_C_REFUSED && s->type <= PIANO_CHG_T_UNKNOWN &&
        (in->valid & PIANO_CHG_IN_NONPD))
        cls = rp_present && in->rp_ma >= RP_MIN_MA ? PIANO_CHG_C_TYPEC : PIANO_CHG_C_FLOAT;
    p->cls = (uint8_t)cls;
    if (cls == PIANO_CHG_C_REFUSED && !c->strict_contract) {   /* classification never bypasses a known stop */
        if (!charge_ok) plan_enable(c, in, s, p, now, 0);
        s->hold_awake = p->hold_awake = 0;
        return;
    }
    p->charge = (uint8_t)charge_ok;
    /* X3912-3938. A deliberate pause or pump HIZ is not a stalled PMIC.
     * Let the normal return barrier prove 5 V before toggling enable. */
    if ((in->valid & PIANO_CHG_IN_STATUS) && ((in->chgr_status >= 1 && in->chgr_status <= 5) ||
        in->chgr_status == 8)) s->recover_5v = 0;
    /* Idle only counts once it lasts: right after a plug, or an enable, the last reading is still the one from before it. A restart on
     * that reading turned the charging off for 6 s and cost the pump its start from 5 V (tablet 1, 2027-01-01 11:32:42-49). */
    const int pmic_idle = c->strict_contract && charge_ok && status_idle(in) && gauge_fresh(in, now) &&
                          (in->valid & PIANO_CHG_IN_ENABLE) && in->enable == 1 && (in->safety & PIANO_CHG_SAFE_CP_OFF);
    if (!pmic_idle) s->pmic_idle_ms = 0;
    else if (!s->pmic_idle_ms || s->pmic_idle_ms < s->attach_ms) s->pmic_idle_ms = now ? now : 1;
    else if (now >= s->pmic_idle_ms + PIANO_CHG_PMIC_IDLE_MS) s->recover_5v = 1;
    const int allow_hv = input_hv_ok && !s->recover_5v;
    /* W-556: whose turn it is, the pump's or the buck's 9 V, is asked once, before the buck's input goes down. From then on the pump's
     * session does not get to see this source, so its "no source yet" is the buck's own doing and no reason to turn back. */
    const int cp_first = in->cp_first && !raising;
    const uint32_t hv_ma = !c->strict_contract ? hv_step(c, in, s, p, now, cls, input_hv_ok) :
                           qc_session(c, s) ? strict_qc(c, in, s, p, &t, now, allow_hv) :
                           list_session(c, in, s) ? strict_list(c, in, s, p, &t, now, allow_hv, cp_first) :
                                              strict_hv(c, in, s, p, &t, now, allow_hv, cp_first);
    const int hv_on = s->hv == PIANO_CHG_HV_ON && hv_ma;
    if (!hv_on) s->hv_on_ms = 0;
    else if (!s->hv_on_ms) s->hv_on_ms = now ? now : 1;
    else if (now >= s->hv_on_ms + HV_STEADY_MS) hv_forgiven(s);
    const int pd_hv = hv_on && pd_buck && !s->hv_qc;
    const int source_5v = !hv_on && source_aicl_5v(c, in, cls);
    const int list_on = pd_hv && s->hv_list;   /* 9 V on the firmware's list and the measured bus (strict_list) */
    if (c->strict_contract) {   /* T-14b: what a notification hold may keep */
        s->contract_ok = (uint8_t)(strict_contract(in) || list_on);
        s->contract_cls = (uint8_t)(s->contract_ok ? cls : 0);
    }
    p->hv = s->hv;
    if (!charge_ok && p->why_off != PIANO_CHG_OFF_FIRMWARE) plan_enable(c, in, s, p, now, 0);
    uint32_t icl;
    if (hv_on) {
        /* A PD session's current is what the request in force names, up to PIANO_CHG_ICL_ABS_MAX (33.2; stock: 1600 and 2500). */
        const uint32_t row = s->hv_qc ? piano_charge_icl_qc3_9v(hv_ma) : piano_charge_icl_9v(cls, hv_ma);
        icl = pd_hv ? umin(hv_ma, PIANO_CHG_ICL_ABS_MAX) :
                      umin(row, hv_caps(c) ? PIANO_CHG_ICL_ABS_MAX : icl_cap(c));
        p->icl_why = PIANO_CHG_ICL_9V;
        p->rp_ma = 0;
    } else {
        icl = icl_at_5v(c, in, s, p, cls, 1);
        if (source_5v) icl = source_icl(c, in, s, p, &t, now, icl);
        if (!source_5v && pd_buck && p->icl_why == PIANO_CHG_ICL_CONTRACT_5V) {
            /* A validated PD contract already qualifies the source current. Keep the low-bus fallback,
             * and use the row for the rest of the attach if a live 5 V source sags. */
            if (in->bus_mv < RP_SAG_MV) s->pd_5v_sag = 1;
            if (s->pd_5v_sag) icl = icl_at_5v(c, in, s, p, cls, 0);
            else if (in->bus_mv < RAMP_UP_MV && !s->pd_5v_high) icl = icl_at_5v(c, in, s, p, cls, 0);
        } else if (!source_5v && ramped(c) && (p->icl_why == PIANO_CHG_ICL_RP || p->icl_why == PIANO_CHG_ICL_CONTRACT_5V)) {
            /* stepped from the row; the row is computed after the Rp target so that icl_why and rp_ma stay the Rp's */
            const uint8_t why = p->icl_why;
            const uint32_t rp_ma = p->rp_ma;
            const uint32_t row = icl_at_5v(c, in, s, p, cls, 0);
            p->icl_why = why;
            p->rp_ma = rp_ma;
            icl = ramp(in, s, p, now, row, icl, 0);
        } else if (!source_5v && s->ramp_ma) {
            ramp_restart(s);   /* no Rp limit above the row now (the Rp gone, a PD contract, a hold): the next one starts over */
        }
    }
    if (hv_on && s->ramp_ma) ramp_restart(s);
    if (c->strict_contract) {
        if (!icl) icl = PIANO_CHG_ICL_DEFAULT;
        /* A high QC bus can outlive the session. The 5 V DCP/Rp vote can exceed
         * the QC input row until VBUS actually returns (xiaomi_mca.c:2487-89). */
        if (!hv_on && !is_pd(cls) && in->bus_mv >= HV_5V_MAX_MV && piano_charge_is_qc(s->type))
            icl = umin(icl, piano_charge_qc_icl_9v(s->type));
        /* Tier 4 of the step-down ladder (owner directive 2026-12-02): an attached charger the firmware classifies PD
         * while no validated session exists (a stale cached adapter, or a session this PPM never reported) degrades to
         * the class's own 5 V row from the source's advertisement — the same row an unmapped vendor object gets. Never
         * the detach value while the charger is attached. What still clamps: a raised session withdrawing (the
         * transition barrier below), the notification/observation holds (strict_hv), stale gauges, the connector's
         * hold — and the hardware AICL plus the sag guards bound the row itself. */
        if (is_pd(cls)) {
            const int contract = strict_contract(in);
            const uint32_t cap = pd_hv ? PIANO_CHG_ICL_ABS_MAX : piano_charge_icl_max(c);
            icl = contract ? umin(icl, umin(in->contract_ma, cap)) :
                  list_on ? umin(icl, cap) :
                  umin(icl, pd_unmapped_row(c, in, p, cls));   /* a transition's own limit follows */
        }
        if (s->contract_transition) icl = umin(icl, s->transition_ma);
        if (!gauge_fresh(in, now) || !t.valid) icl = umin(icl, 500);
        p->transition = s->contract_transition;
    }
    icl = board_cap(s, p, icl);
    if (s->ramp_ma && p->icl_why == PIANO_CHG_ICL_CONN) {
        ramp_restart(s);   /* a board hold: afterwards the steps start again from the row, never straight back up */
        p->ramp_ma = p->ramp_from_ma = 0;
        p->ramp_wait = PIANO_CHG_RAMP_OFF;
    }
    /* an Rp limit in force (not stepped): a bus that sags under it ends the trust (the row from this decision on) */
    if (ramped(c)) {
        s->rp_taken_ms = 0;   /* the steps have their own sag and detach rules */
    } else if (p->icl_why == PIANO_CHG_ICL_RP && s->icl_set == icl) {
        if (!s->rp_taken_ms) s->rp_taken_ms = now ? now : 1;
        if (in->bus_mv < RP_SAG_MV) {
            s->rp_distrust = 1;
            s->rp_taken_ms = 0;
            p->events |= PIANO_CHG_EV_RP_DISTRUST;
            icl = board_cap(s, p, icl_at_5v(c, in, s, p, cls, 0));
        }
    } else if (p->icl_why != PIANO_CHG_ICL_RP) {
        s->rp_taken_ms = 0;
    }
    /* the charge current: the class's; a source whose Type-C current the steps follow above its row is a 1.5 / 3 A source, so the
     * DCP row's (2000, within the ceiling: 1500 at stage A); the derating is the same, and the input limit still governs the input */
    if (!pd_hv || ((in->valid & PIANO_CHG_IN_HW_AICL) && in->hw_aicl == 1))
        s->hv_aicl_asked = 0;
    if (pd_hv && stock_pd(c) && piano_charge_source_aicl(c) && input_hv_ok && !cp_buck_owns(in) &&
        !s->contract_transition && (in->valid & PIANO_CHG_IN_HW_AICL)) {
        if (in->hw_aicl != 1 && icl > s->icl_set) {
            const unsigned slot = PIANO_CHG_S_AICL;
            /* The enable goes out ahead of the input vote, and the vote does not wait for it: the reference has no AICL step at
             * 9 V at all (xiaomi_mca.c:2492-2494 only below 6 V, 2513 writes the row at once), and 0x2012 reads 0 on this tablet
             * after a write it took. A 10 s wait of ours kept the input at 100 mA after every change to 9 V (2026-12-31). */
            if (!s->hv_aicl_asked) {
                s->hv_aicl_asked = 1;
                s->aicl_enabled = 0;  /* an ACK at 5 V cannot confirm the 9 V enable */
            }
            if (s->tries[slot] < TRIES && !s->aicl_enabled) plan_write(c, s, p, now, slot, PIANO_CHG_AICL_ENABLE, 1, 1);
        } else if (in->hw_aicl == 1 && icl == s->icl_set && s->aicl_ran_ma != icl &&
                   !(s->pending & (1u << PIANO_CHG_S_ICL)) && (in->valid & PIANO_CHG_IN_ICL) &&
                   in->icl_ma == (int32_t)icl && !s->restart_aicl) {
            plan_write(c, s, p, now, PIANO_CHG_S_AICL_RUN, PIANO_CHG_RERUN_AICL, 1, 1);
        }
    }
    uint32_t full = piano_charge_fcc_full(cls, hv_on);
    if (!hv_on && ramped(c) && p->icl_why == PIANO_CHG_ICL_RP) full = umax(full, piano_charge_fcc_full(PIANO_CHG_C_DCP, 0));
    /* ICL/AICL limits source draw. The PMIC allocates the remaining power after system load to battery CC/CV. */
    const int fast = hv_on && hv_caps(c);
    /* B33-34: stock's battery current at 9 V is 3000 mA at 1600 in and 3500 on PPS. With more input than that row it is 4000, stock's
     * own most for this buck (beside the pump, X4330-42) and the Linux port's for PD. The temperature rows act on it below. */
    const uint32_t pd_fcc = stock_pd(c) ? umin(icl > (s->hv_pps ? PIANO_CHG_PPS_ROW_MA : HV_PD_ROW_MA) ? 4000u : s->hv_pps ? 3500u : 3000u, 2 * icl) : c->source_max ? 4000u : umin(4000u, 2 * icl);
    if (fast && s->hv_qc) full = piano_charge_qc_fcc_9v(s->type);
    if (pd_hv) full = pd_fcc;
    const int battery_5v = c->source_max && !hv_on &&
        ((cls >= PIANO_CHG_C_SDP && cls <= PIANO_CHG_C_TYPEC && in->bus_mv < HV_5V_MAX_MV) ||
         (is_pd(cls) && strict_contract(in)));
    const int native_5v_fcc = stock_pd(c);
    if (stock_pd(c) && !hv_on && is_pd(cls) && strict_contract(in)) {
        full = icl;
    } else if (battery_5v) {
        full = native_5v_fcc ? PIANO_CHG_RP_ABS_MAX : fcc_cap(c);
    }
    const uint32_t ceiling = pd_hv ? pd_fcc :
                             fast && s->hv_qc ? PIANO_CHG_FCC_HV_MAX :
                             battery_5v && native_5v_fcc ? PIANO_CHG_RP_ABS_MAX : fcc_cap(c);
    full = umin(full, ceiling);
    if (c->strict_contract) {
        full = umin(full ? full : PIANO_CHG_FCC_DEFAULT, fast || battery_5v ? ceiling : PIANO_CHG_FCC_CAP);
        if (!gauge_fresh(in, now) || !t.valid)
            full = umin(full, s->fcc_set ? umin(s->fcc_set, PIANO_CHG_FCC_DEFAULT) : PIANO_CHG_FCC_DEFAULT);
    }
    if (in->cp_buck_owned) {
        const uint32_t safe = PIANO_CHG_SAFE_BOARD | PIANO_CHG_SAFE_LPD_DRY | PIANO_CHG_SAFE_DTPT;
        const int share = piano_charge_pump(c) && charge_ok && (in->safety & safe) == safe &&
                          gauge_fresh(in, now) && t.valid &&
                          t.cool >= PIANO_CPS_TBAT_MIN && t.warm < PIANO_CPS_TBAT_MAX;
        icl = share ? in->cp_buck_icl_ma : 0;
        full = share ? in->cp_buck_fcc_ma : PIANO_CHG_FCC_DEFAULT;
    } else {
        if (in->cp_buck_icl_ma) icl = umin(icl, in->cp_buck_icl_ma);
        if (in->cp_buck_fcc_ma) full = umin(full, in->cp_buck_fcc_ma);
    }
    if (pd_buck && p->icl_why == PIANO_CHG_ICL_CONTRACT_5V && icl > RAMP_BC12_MA && !cp_buck_owns(in))
        s->pd_5v_high = 1;
    uint32_t fcc = fcc_target(c, s, full, &t);
    if (!in->cp_buck_owned)
        piano_wired_buck(piano_skin_level(&s->skin_stage, 0, 0, in->display_dark), s->hv == PIANO_CHG_HV_ON, &icl, &fcc);
    p->icl_ma = icl;
    p->fcc_ma = fcc;
    p->bus_mv = s->hv == PIANO_CHG_HV_ASKED || s->hv == PIANO_CHG_HV_ON ? HV_MV : 5000;
    /* the writes, in this order: a stop first, the currents, the bus voltage, a resume, the float voltage. The currents: an input
     * limit that goes up first (the system gets the input before the battery asks for more), else the charge current first. On
     * 2026-11-12 the firmware answered a first charge current write made while its input was still at the 100 mA request only
     * after the codec's window, twice (P1, P2), and every one made after the input limit at once (I, usbhost-u0). */
    if (icl > s->icl_set) {
        plan_icl(c, in, s, p, now, icl);
        plan_fcc(c, s, p, now, fcc);
    } else {
        plan_fcc(c, s, p, now, fcc);
        plan_icl(c, in, s, p, now, icl);
    }
    const int new_hv_write = s->volt_want_prop == PIANO_CHG_PPS ||
                             (s->volt_want_prop == PIANO_CHG_PD_FIXED && s->volt_want_value != 5000);
    if (strict_voltage_ready(c, in, s) && (!c->strict_contract || !s->voltage_observe_hold) &&
        (!c->strict_contract || !new_hv_write || strict_contract(in) || (s->hv_list && (pd_unmapped_5v(in) || s->hv == PIANO_CHG_HV_ON)))) plan_volt(c, s, p, now);
    if (charge_ok) {
        if (s->disabled && !kick_holding(s, now)) {
            if (!c->strict_contract || gauge_fresh(in, now)) plan_enable(c, in, s, p, now, 1);
        }
        else if ((in->valid & PIANO_CHG_IN_ENABLE) && !in->enable && !s->fw_noted) {s->fw_noted = 1; p->events |= PIANO_CHG_EV_FW_DISABLED;}
    }
    /* the restart: the input measured against the limit it is held to (the one taken, or the firmware's own when lower) */
    uint32_t held = s->icl_set;
    if (source_5v) {
        if (p->ramp_used_ma && !s->ramp_fine) held = umin(held, p->ramp_used_ma);
    } else if ((in->valid & PIANO_CHG_IN_AICL) && in->aicl_ma >= (int32_t)PIANO_CHG_ICL_DEFAULT && (uint32_t)in->aicl_ma < held) {
        held = (uint32_t)in->aicl_ma;
    }
    if (piano_charge_pump(c) && s->restart_aicl && !cp_buck_owns(in) && !s->contract_transition && charge_ok &&
        icl >= PIANO_CHG_ICL_DEFAULT && s->icl_set == icl && s->fcc_set == fcc &&
        !(s->pending & ((1u << PIANO_CHG_S_ICL) | (1u << PIANO_CHG_S_FCC))))
        plan_write(c, s, p, now, PIANO_CHG_S_AICL_RUN, PIANO_CHG_RESTART_AICL, 1, 1);
    if (!cp_buck_owns(in)) kick(c, in, s, p, now, &t, charge_ok, held);
    plan_fv(c, in, s, p, now, &t);
    /* the stop's read-back: 0x2003 reads 0 and yet the packs take current a minute later */
    if (!charge_ok && !s->stop_noted && s->enable_set == 0 && (in->valid & PIANO_CHG_IN_ENABLE) && !in->enable &&
        (in->valid & PIANO_CHG_IN_GAUGES) && in->ibat_ma > STOP_LEAK_MA && now >= s->off_since_ms + STOP_CHECK_MS) {
        s->stop_noted = 1;
        p->events |= PIANO_CHG_EV_STOP_LEAK;
    }
    /* the charging hold: protected charging below the limit keeps the system out of idle sleep, so the stop comes on time;
     * cfg.awake makes it attach-based like v1.6.5's wake source (any charger but an SDP/CDP computer port) */
    s->hold_awake = p->hold_awake = (uint8_t)(c->writes && ((limit_on(c) && charge_ok && soc_valid(in)) || awake_hold(c, s)));
}

/* The charge indicator's path (the Ubuntu port's top-bar protocol, here for the registry and the log): from the plan's class and
 * the 9 V state, never from a request alone. */
/* charge/mipps2: the ladder stage of this decision (ChargePolicy.h PIANO_CHG_LAD_*), from what is confirmed now: each stage only from
 * the one below it (strict_hv checks the source list and the contract's object). */
static uint8_t ladder_stage(const PianoChargeConfig *c, const PianoChargeInput *in, const PianoChargeState *s)
{
    if (!s->attached || !(in->valid & PIANO_CHG_IN_BUS) || in->bus_mv < ONLINE_MV)
        return s->attached || typec_source(in) ? PIANO_CHG_LAD_5V : PIANO_CHG_LAD_NONE;
    if (s->hv == PIANO_CHG_HV_ON) return PIANO_CHG_LAD_9V;
    if (s->hv == PIANO_CHG_HV_ASKED) return PIANO_CHG_LAD_9V_ASKED;
    if (in->bus_mv >= HV_5V_MAX_MV) return PIANO_CHG_LAD_5V;   /* a raised bus without a confirmed session: nothing builds on it */
    const int contract5 = strict_contract(in) && in->contract_mv < HV_5V_MAX_MV &&
                          (in->contract_protocol == 1 ||
                           piano_charge_listed_object(in, 1, in->contract_mv, in->contract_ma));
    if (!contract5) return PIANO_CHG_LAD_5V;
    if ((in->valid & PIANO_CHG_IN_VERIFY) && in->verify) return PIANO_CHG_LAD_MIPPS;
    if (c->mipps_required && !(in->valid & (PIANO_CHG_IN_PD_AUTH | PIANO_CHG_IN_PD_STANDARD))) return PIANO_CHG_LAD_5V_CONTRACT;
    return PIANO_CHG_LAD_5V_READY;
}

void piano_charge_decide(const PianoChargeConfig *c, const PianoChargeInput *in, PianoChargeState *s, PianoChargePlan *p)
{
    const int raised = s->volt_want_prop && s->volt_want_value != 5000;
    decide_inner(c, in, s, p);
    if (raised && s->volt_want_prop && s->volt_want_value == 5000) {
        s->hv_left_ms = in->now_ms;
        s->hv_left_why = p->fallback;
        s->hv_left_status = (int8_t)((in->valid & PIANO_CHG_IN_STATUS) ? in->chgr_status : -1);
        s->hv_left_enable = (int8_t)((in->valid & PIANO_CHG_IN_ENABLE) ? in->enable : -1);
    }
    if (!s->attached) s->ladder_obj = 0;
    /* a held decision judged nothing: the stage stays (ladder_stage reads the contract, which a notification in flight hides; the
     * log alternated "5 V" and "5 V ready" on every status poll of the observer) */
    if (!p->notify_held || !s->attached) s->ladder = ladder_stage(c, in, s);
    p->ladder = s->ladder;
}

int piano_charge_path(const PianoChargeState *s, const PianoChargePlan *p, const PianoChargeInput *in)
{
    if (!(in->valid & PIANO_CHG_IN_BUS) || in->bus_mv < ONLINE_MV || !s->attached)
        return s->attached || typec_source(in) ? PIANO_CHG_PATH_USB_5V : PIANO_CHG_PATH_NONE;
    if (s->hv == PIANO_CHG_HV_ON) return s->hv_qc ? PIANO_CHG_PATH_QC_9V : s->hv_pps ? PIANO_CHG_PATH_PPS_9V : PIANO_CHG_PATH_PD_9V;
    if (s->hv == PIANO_CHG_HV_ASKED) return PIANO_CHG_PATH_ASKING;
    return is_pd(p->cls) ? PIANO_CHG_PATH_PD_5V : PIANO_CHG_PATH_USB_5V;
}

const char *piano_charge_path_name(int path)
{
    static const char *const names[] = {"none", "USB 5 V", "PD 5 V", "PD 9 V", "PPS 9 V", "QC 9 V", "asking 9 V"};
    return path >= 0 && path <= PIANO_CHG_PATH_ASKING ? names[path] : "?";
}

const char *piano_charge_fv_why_name(int why)
{
    static const char *const names[] = {"NONE", "FULL", "NO_PD_BUCK", "NO_CHARGE", "NO_BUS", "SLEEPING", "GAUGE_STALE",
                                        "TEMP_INVALID", "TERM_HOT", "FULL_PATH", "WARM_FLOAT", "COLD_FLOAT", "PUMP"};
    _Static_assert(sizeof names / sizeof *names == PIANO_CHG_FV_WHY_COUNT, "one buck-fast fv_why name per PIANO_CHG_FV_WHY_*");
    return why >= 0 && why < PIANO_CHG_FV_WHY_COUNT ? names[why] : "?";
}

void piano_charge_shutdown(const PianoChargeConfig *c, const PianoChargeInput *in, PianoChargeState *s, PianoChargePlan *p)
{
    zero(p, sizeof *p);
    const uint64_t now = in->now_ms;
    p->events = s->events;
    s->events = 0;
    expire_pending(s, now);
    if (c->strict_contract) s->sleeping = 1;
    s->hold_awake = 0;
    const Temps t = temps(in, s);
    board_check(in, s, p);
    const int charge_ok = protection(c, in, s, p, &t, now);
    /* SOC cannot be supervised after shutdown. Keep the protected profile's inhibit across handover. */
    if (charge_ok && limit_on(c)) p->why_off = PIANO_CHG_OFF_SLEEP;
    p->charge = (uint8_t)(charge_ok && !limit_on(c));
    p->own_bus = (uint8_t)((in->valid & PIANO_CHG_IN_OWN_BUS) != 0);
    if (!p->charge && p->why_off != PIANO_CHG_OFF_FIRMWARE) plan_enable(c, in, s, p, now, 0);
    else if (p->charge && s->disabled && !p->own_bus) plan_enable(c, in, s, p, now, 1);
    if (!p->own_bus && (volt_raised(s) || (c->strict_contract && in->bus_mv >= HV_5V_MAX_MV))) {
        if (c->strict_contract) {
            s->contract_transition = 1;
            s->transition_ma = board_cap(s, p, umin(barrier_ma(in, 0), RAMP_BC12_MA));   /* the 5 V hand-over's own limit: one write less */
            p->icl_ma = cp_buck_owns(in) ? umin(s->transition_ma, in->cp_buck_icl_ma) : s->transition_ma;
            p->fcc_ma = in->cp_buck_fcc_ma ? umin(PIANO_CHG_FCC_DEFAULT, in->cp_buck_fcc_ma) : PIANO_CHG_FCC_DEFAULT;
            plan_fcc(c, s, p, now, p->fcc_ma);
            plan_icl(c, in, s, p, now, p->icl_ma);
            want_volt(s, withdraw_prop(s), 5000);
        } else want_5v(s);
        if (strict_voltage_ready(c, in, s)) plan_volt(c, s, p, now);
    } else if (!p->own_bus && cp_buck_owns(in)) {
        p->icl_ma = board_cap(s, p, umin(500, in->cp_buck_icl_ma));
        p->fcc_ma = in->cp_buck_fcc_ma ? umin(PIANO_CHG_FCC_DEFAULT, in->cp_buck_fcc_ma) : PIANO_CHG_FCC_DEFAULT;
        plan_fcc(c, s, p, now, p->fcc_ma);
        plan_icl(c, in, s, p, now, p->icl_ma);
    } else if (!p->own_bus && c->strict_contract && !cp_buck_owns(in) &&
               (strict_contract(in) || is_pd(piano_charge_class(s->type))) &&
               (in->valid & PIANO_CHG_IN_BUS) && in->bus_mv >= ONLINE_MV) {
        /* Hand the source back inside its live budget even if shutdown arrived before the next awake decision. */
        const uint32_t ma = strict_contract(in) ? umin(RAMP_BC12_MA, in->contract_ma) : PIANO_CHG_ICL_DEFAULT;
        p->icl_ma = board_cap(s, p, ma);
        p->fcc_ma = s->fcc_set ? s->fcc_set : PIANO_CHG_FCC_DEFAULT;
        if (s->icl_set > p->icl_ma || ((in->valid & PIANO_CHG_IN_ICL) && in->icl_ma > (int32_t)p->icl_ma))
            plan_icl(c, in, s, p, now, p->icl_ma);
    } else if (!p->own_bus && s->attached && source_aicl_5v(c, in, piano_charge_class(s->type))) {
        const uint32_t row = icl_row_5v(c, in, piano_charge_class(s->type));
        p->icl_ma = board_cap(s, p, s->icl_set ? umin(row, s->icl_set) : row);
        if (s->icl_set > p->icl_ma || ((in->valid & PIANO_CHG_IN_ICL) && in->icl_ma > (int32_t)p->icl_ma))
            plan_icl(c, in, s, p, now, p->icl_ma);
    }
    if (warm_float(c) || (s->touched & (1u << PIANO_CHG_S_FV)))
        plan_fv(c, in, s, p, now, &t);
    p->sleep_ready = p->writes == 0 && s->pending == 0 && !s->handover_fault && !cp_buck_owns(in);
    if (c->strict_contract && p->sleep_ready && s->attached)
        p->sleep_ready = (in->valid & PIANO_CHG_IN_ENABLE) && in->enable == p->charge &&
                         (in->valid & PIANO_CHG_IN_BUS) && in->bus_mv < HV_5V_MAX_MV;
    if (c->hv_caps && p->sleep_ready && p->fv_mv)
        p->sleep_ready = (in->valid & PIANO_CHG_IN_FV) && in->fv_raw == piano_charge_fv_raw(p->fv_mv);
}

/* --------------------------------------------------------------------------------------------------- the direct-charging curve */
#define CP_CELL_OCP_MA 7000
#define CP_TBAT_FULL 18
#define CP_SOURCE_MAX_MA 6000u
#define CP_POWER_MW 67000u
#define CP_FFC_SOC 95

struct CpStep {uint32_t mv, ma, taper_ma;};
static const struct CpStep kCpNormal[] = {{4150, 8000, 7230}, {4473, 7230, 452}};
static const struct CpStep kCpFfc[] = {{4144, 12400, 10650}, {4300, 10650, 9040}, {4475, 9040, 7230}, {4540, 7230, 2350}};

void piano_charge_cp_select_profile(const PianoChargeCpInput *in, PianoChargeCpState *s)
{
    if (in->t_warm_c >= 35) s->warm = 1;
    else if (in->t_warm_c <= 33) s->warm = 0;
    if (in->done) {s->done = 1; s->ffc = 0;}
    if (!s->done && in->ffc_eligible && in->soc_valid && in->soc_max_pct >= 0 && in->soc_max_pct < CP_FFC_SOC &&
        in->t_cool_c >= CP_TBAT_FULL && in->t_warm_c < 48 && in->ibat_ma > (s->warm ? 3164 : 2350)) s->ffc = 1;
    uint8_t profile = s->ffc ? PIANO_CHG_CP_FFC : PIANO_CHG_CP_NORMAL;
    if (in->t_warm_c >= 48 || (s->profile == PIANO_CHG_CP_WARM && in->t_warm_c >= 46)) profile = PIANO_CHG_CP_WARM;
    else if (in->t_cool_c < 13) profile = PIANO_CHG_CP_COLD;
    else if (in->t_cool_c < CP_TBAT_FULL) profile = PIANO_CHG_CP_COOL;
    if (profile != s->profile) {s->profile = profile; s->stage = 0;}
}

int32_t piano_charge_cp_cv(const PianoChargeCpState *s, int *last)
{
    *last = 1;
    if (s->profile == PIANO_CHG_CP_WARM) return 4053;
    if (s->profile == PIANO_CHG_CP_COLD || s->profile == PIANO_CHG_CP_COOL) return 4493;
    const int ffc = s->profile == PIANO_CHG_CP_FFC;
    const unsigned end = ffc ? 3 : 1, stage = umin(s->stage, end);
    *last = stage == end;
    return (int32_t)(ffc ? kCpFfc : kCpNormal)[stage].mv;
}

uint32_t piano_charge_cp_ibat_ma(const PianoChargeCpInput *in, PianoChargeCpState *s)
{
    if (!in->t_valid) return 0;
    piano_charge_cp_select_profile(in, s);
    const uint8_t profile = s->profile;
    const int32_t cell = in->cell_ma_max < 0 ? -in->cell_ma_max : in->cell_ma_max;
    /* the stock table's own window (xiaomi_mca.c: enter at a cell zone >= 8 degC, leave at 55) */
    if (in->t_cool_c < PIANO_CPS_TBAT_MIN || in->t_warm_c >= PIANO_CPS_TBAT_MAX || cell >= CP_CELL_OCP_MA ||
        (!in->running && (in->vbat_min_mv < PIANO_CPS_VBAT_MIN_MV || in->vbat_max_mv > PIANO_CPS_VBAT_START_MAX_MV)))
        return 0;
    /* the step table: the stage only moves on while the voltage passes each step */
    const int ffc = profile == PIANO_CHG_CP_FFC;
    const struct CpStep *table = ffc ? kCpFfc : kCpNormal;
    const unsigned steps = ffc ? 4 : profile == PIANO_CHG_CP_NORMAL ? 2 : 1;
    while (s->stage + 1u < steps && in->vbat_max_mv >= (int32_t)table[s->stage].mv &&
           ((ffc && s->stage == 0) || in->ibat_ma <= (int32_t)table[s->stage].taper_ma))
        s->stage++;
    const uint32_t ma = profile == PIANO_CHG_CP_WARM || profile == PIANO_CHG_CP_COLD ? 4320u :
                  profile == PIANO_CHG_CP_COOL ? 7100u : table[s->stage].ma;
    /* the source: twice its APDO current on the battery side, within 67 W at the voltage asked */
    uint32_t source = umin(in->apdo_ma, CP_SOURCE_MAX_MA);
    source = umin(source, CP_POWER_MW * 1000u / umax(in->vbus_mv, 6000));
    return umin(umin(ma, PIANO_CPS_IBAT_MAX_MA), source * 2);
}

/* ---------------------------------------------------------------------------------- the charge-pump session's buck side ---- */
/* charge/cp-sess (ChargePumpSession.h): the system side of the pump session from this policy's view, and the hand-back of the
 * source when a session ends. The session itself plans nothing here: while it holds the source, the worker clears
 * PIANO_CHG_SAFE_CP_OFF, and the strict session above plans no voltage and holds the reduced-current barrier. */
void piano_charge_cp_sys(const PianoChargeConfig *c, const PianoChargeInput *in, const PianoChargeState *s, PianoCpSys *y)
{
    zero(y, sizeof *y);
    const uint64_t now = in->now_ms;
    y->now_ms = now;
    y->attached = s->attached;
    y->sleep_pending = in->sleep == PIANO_CHG_WILL_SLEEP;
    y->awake = !y->sleep_pending && !s->sleeping;
    /* the 80/75 health limit: its hold ends a session */
    y->health_hold = (uint8_t)(s->hold || (limit_on(c) && soc_valid(in) && in->soc_max_pct >= (int32_t)c->stop_pct));
    const uint32_t cp_safety = PIANO_CHG_SAFE_LPD_DRY | PIANO_CHG_SAFE_DTPT;
    y->safety_stop = (uint8_t)(in->faults || c->admin_stop || c->pause || !c->writes || s->fw_block || s->hot || s->cold ||
                             s->contact_trip || s->fv_hold || s->cell_hold || stale_soc_stop(c, in, s) ||
                             (in->safety & cp_safety) != cp_safety || ((in->valid & PIANO_CHG_IN_ENABLE) && in->enable != 1));
    /* the source's PPS object is the codec's own observation (CpMcaObservation::fill): after MiPPS the firmware sits on an object no
     * contract describes. A validated contract only says the object list is the one the policy uses too. */
    y->contract_valid = (uint8_t)(c->strict_contract && (strict_contract(in) ||
                        /* the buck's own PPS 9 V, read back though no table names its object (strict_list): the pump starts from it */
                        (s->hv == PIANO_CHG_HV_ON && s->hv_list && s->hv_pps && rdo_pps9_ma(in))));
    y->raised = s->hv == PIANO_CHG_HV_ON && !s->contract_transition;
    y->raised_list = y->raised && s->hv_list && !y->contract_valid;
    y->bus_valid = (in->valid & PIANO_CHG_IN_BUS) != 0;
    y->vbus_mv = in->bus_mv;
    y->ibus_ma = (in->valid & PIANO_CHG_IN_IBUS) ? in->ibus_ma : 0;
    y->buck_icl_set_ma = s->icl_set;
    y->buck_fcc_set_ma = s->fcc_set;
    y->buck_pending = (s->pending & ((1u << PIANO_CHG_S_ICL) | (1u << PIANO_CHG_S_FCC))) != 0;
    y->volt_pending = (s->pending & (1u << PIANO_CHG_S_VOLT)) != 0;   /* the buck's own voltage write in flight */
    y->gauges_valid = (uint8_t)(packs_valid(in) && soc_valid(in) && gauge_fresh(in, now));
    y->soc_high_pct = y->soc_pct = in->soc_max_pct;
    y->ffc_eligible = c->full_charge && in->usb_online && (in->valid & PIANO_CHG_IN_TYPE) &&
                      in->type != PIANO_CHG_T_SDP && in->type != PIANO_CHG_T_CDP;
    y->done = s->charging_done || in->both_full || ((in->valid & PIANO_CHG_IN_STATUS) && in->chgr_status == 5 && !in->cp_buck_owned);
    y->vbat_max_mv = in->vbat_max_mv;
    y->t_cool_dc = in->t_cool_dc;
    y->t_warm_dc = in->t_warm_dc;
    if (ntc_valid(in)) {
        if (in->t_ntc_dc > y->t_warm_dc) y->t_warm_dc = in->t_ntc_dc;
        if (in->t_ntc_dc < y->t_cool_dc) y->t_cool_dc = in->t_ntc_dc;
    }
    const int c1 = board_valid(in, PIANO_CHG_IN_CONN1, in->t_conn1_dc), c2 = board_valid(in, PIANO_CHG_IN_CONN2, in->t_conn2_dc);
    y->conn_valid = (uint8_t)(c1 || c2);
    y->board_valid = in->board_valid;
    y->board_mc = in->board_mc;
    y->skin_valid = (uint8_t)skin_valid(in);
    y->t_skin_dc = in->t_skin_dc;
    y->display_dark = in->display_dark;
    y->t_conn_dc = c1 && c2 ? (in->t_conn1_dc > in->t_conn2_dc ? in->t_conn1_dc : in->t_conn2_dc) : c1 ? in->t_conn1_dc : in->t_conn2_dc;
    /* the worker's: vbat_min_mv, ibat_a_ma, ibat_b_ma (cells_valid), pps_taken_word, attach_seq,
     * mipps_cleanup_pending */
}

void piano_charge_cp_handback(PianoChargeState *s, uint32_t word, uint64_t now)
{
    const int slot = PIANO_CHG_S_VOLT;
    s->volt_set_prop = PIANO_CHG_PPS;
    s->volt_set_value = word;
    s->touched |= (uint8_t)(1u << slot);
    s->pending &= (uint8_t)~(1u << slot);
    s->tries[slot] = s->mismatch[slot] = s->rewrites[slot] = 0;
    s->contract_transition = 1;
    s->transition_ma = 500;
    s->hv_retry_ms = s->hv_asked_ms = now;   /* asked: the pump's last word is as young as this (volt_refused) */
    if (s->hv != PIANO_CHG_HV_BLOCKED) s->hv = PIANO_CHG_HV_OFF;
    /* the mode-change path: the barrier, vSafe5V, the bus back below 6 V, and only then a new 9 V */
    s->hv_qc = 0; s->hv_pps = 1;
    s->contract_mode_change = 1;
    want_volt(s, PIANO_CHG_PD_FIXED, 5000);
}
