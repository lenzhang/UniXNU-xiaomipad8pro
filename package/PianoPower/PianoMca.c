/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "PianoMca.h"
#include "PianoFwSets.h"   /* the active firmware set's property ids (piano-fwset, default os3) */
#include "ChargePump.h"
#include "ChargePolicy.h"  /* strict PD buck current ceiling */

#define NO_CYCLE 0xffu
#define ONLINE_UV 4000000    /* a bus above 4 V: a source is attached */
#define HV_MIN_UV 8000000    /* the 9 V request took when the bus settles in 8.0-9.6 V */
#define HV_MAX_UV 9600000
#define HV_LOST_UV 7000000
#define HV_ASK_AFTER 3       /* cycles after attach before 9 V is asked for (stock waits 15 s for the authentication) */
#define HV_CHECKS 3          /* cycles the bus has to reach 9 V in */
#define TRIES 3              /* refused writes of one wanted limit in a row, enable writes per attach */

/* What one cycle reads; pd: only when the source is a PD source. */
static const struct {uint32_t property; uint8_t pd;} kFields[McaFields] = {
    [McaBusVoltage] = {PIANO_MCA_BUS_VOLTAGE, 0},
    [McaBusCurrent] = {PIANO_MCA_BUS_CURRENT, 0},
    [McaType] = {PIANO_MCA_REAL_TYPE, 0},
    [McaPdState] = {PIANO_MCA_PD_STATE, 0},
    [McaPdos] = {PIANO_MCA_PDOS, 1},
    [McaIcl] = {PIANO_MCA_ICL, 0},
    [McaTbat] = {PIANO_MCA_TBAT, 0},
    [McaChargeEnable] = {PIANO_MCA_CHARGE_ENABLE, 0},
    [McaStatus] = {PIANO_MCA_STATUS, 0},
    [McaPackVoltage] = {PIANO_MCA_PACK_VOLTAGE, 0},
    [McaPackCurrent] = {PIANO_MCA_PACK_CURRENT, 0},
    [McaInputSuspend] = {PIANO_MCA_INPUT_SUSPEND, 0},
    [McaAiclEnable] = {PIANO_MCA_AICL_ENABLE, 0},
    [McaAiclStatus] = {PIANO_MCA_AICL_STATUS, 0},
    [McaOtgBoost] = {PIANO_MCA_OTG_BOOST, 0},
    [McaOtgGate] = {PIANO_MCA_OTG_GATE, 0},
    [McaTypecMode] = {PIANO_MCA_TYPEC_MODE, 0},
    [McaSnkSrc] = {PIANO_MCA_SNK_SRC, 0},
    [McaUsbType] = {PIANO_MCA_USB_TYPE, 0},
    [McaTermVolt] = {PIANO_MCA_TERM_VOLT, 0},
    [McaCpState] = {PIANO_MCA_CP_STATE, 0},
    [McaOtgCfg] = {PIANO_MCA_OTG_CFG, 0},
    [McaCidCfg] = {PIANO_MCA_CID_CFG, 0},
    [McaOtgPlugin] = {PIANO_MCA_OTG_PLUGIN, 0},
    [McaCcToggle] = {PIANO_MCA_CC_TOGGLE, 0},
    [McaDataRole] = {PIANO_MCA_DATA_ROLE, 0},
    [McaVerify] = {PIANO_MCA_VERIFY, 0},   /* always: a stuck adapter authentication holds the bus at 5 V (Ubuntu #20) */
    [McaLpd] = {PIANO_MCA_LPD_STATUS, 0},
    [McaPdVerified] = {PIANO_MCA_PD_VERIFIED, 1},
    [McaPenBoost] = {PIANO_MCA_PEN_BOOST, 0},
};

_Static_assert(McaFields <= 32, "PianoMca.valid has one bit per field");

/* The codec speaks the OS3 property ids internally (the constants of PianoMca.h, this file's case labels and the policy's); what goes
 * on the wire is the active firmware set's id for the same key (PianoFwSets.h, piano-fwset, default os3), and what comes back is
 * mapped before any decision. os3 maps every id to itself: today's bytes on the wire, today's decisions. A set that lacks a key
 * resolves to 0: the cycle skips the read, a queued write or auxiliary request of it is refused, MiPPS is refused outright
 * (piano_fwset_mipps). How the charger firmware that runs numbers its USB-C properties is asked of itself at every link-up (judge). */
static const struct {uint32_t property; const char *key;} kAllProps[] = {
    {PIANO_MCA_STATUS, "status"},
    {PIANO_MCA_USB_TYPE, "usb_type"},
    {PIANO_MCA_BUS_VOLTAGE, "bus_voltage"},
    {PIANO_MCA_BUS_CURRENT, "bus_current"},
    {PIANO_MCA_REAL_TYPE, "real_type"},
    {PIANO_MCA_ICL, "icl"},
    {PIANO_MCA_FCC, "fcc"},
    {PIANO_MCA_TERM_CURRENT, "term_current"},
    {PIANO_MCA_TERM_VOLT, "term_volt"},
    {PIANO_MCA_LPD_STATUS, "lpd_status"},
    {PIANO_MCA_OTG_BOOST, "otg_boost"},
    {PIANO_MCA_OTG_GATE, "otg_gate"},
    {PIANO_MCA_PEN_BOOST, "pen_boost"},
    {PIANO_MCA_PEN_VOLTAGE, "pen_boost_voltage"},
    {PIANO_MCA_QC_VOLT, "qc_volt"},
    {PIANO_MCA_AICL_ENABLE, "aicl_enable"},
    {PIANO_MCA_RERUN_AICL, "rerun_aicl"},
    {PIANO_MCA_RESTART_AICL, "restart_aicl"},
    {PIANO_MCA_INPUT_SUSPEND, "input_suspend"},
    {PIANO_MCA_OTG_CFG, "otg_cfg"},
    {PIANO_MCA_CID_CFG, "cid_cfg"},
    {PIANO_MCA_CP_STATE, "cp_state"},
    {PIANO_MCA_QC_PULSE, "qc_pulse"},
    {PIANO_MCA_AICL_STATUS, "aicl_status"},
    {PIANO_MCA_PACK_VOLTAGE, "pack_voltage"},
    {PIANO_MCA_PACK_CURRENT, "pack_current"},
    {PIANO_MCA_TBAT, "tbat"},
    {PIANO_MCA_CHARGE_ENABLE, "charge_enable"},
    {PIANO_MCA_VERIFY, "verify"},
    {0x21003u, "mipps_version"},   /* the VDM command channel: command n at 0x21003 + n - 1, so one id */
    {0x21007u, "mipps_auth"},
    {PIANO_MCA_DATA_ROLE, "data_role"},
    {PIANO_MCA_PD_STATE, "pd_state"},
    {0x2100eu, "mipps_adapter_id"},
    {0x2100fu, "mipps_adapter_svid"},
    {PIANO_MCA_PD_VERIFIED, "pd_verified"},
    {PIANO_MCA_PDOS, "pdos"},
    {0x21012u, "mipps_uvdm_state"},
    {PIANO_MCA_TYPEC_MODE, "typec_mode"},
    {PIANO_MCA_PPS, "pps"},
    {PIANO_MCA_PD_FIXED, "pd_fixed"},
    {PIANO_MCA_OTG_PLUGIN, "otg_plugin"},
    {PIANO_MCA_CC_TOGGLE, "cc_toggle"},
    {PIANO_MCA_SNK_SRC, "snk_src"},
};
#define KALL_PROPS (sizeof kAllProps / sizeof kAllProps[0])
static uint32_t sPropWire[KALL_PROPS];   /* canonical -> the set's wire id (0: unknown in this set) */

static unsigned prop_at(uint32_t property)
{
    for (unsigned i = 0; i < KALL_PROPS; ++i)
        if (kAllProps[i].property == property) return i;
    return KALL_PROPS;
}

/* The active set's ids for every key; os3 gives the constants back (byte-identical). */
static void fwset_resolve(void)
{
    const PianoFwSet *s = piano_fwset_active();
    for (unsigned i = 0; i < KALL_PROPS; ++i) sPropWire[i] = piano_fwset_mca_id(s, kAllProps[i].key);
}

/* W-525: the charger firmware of HyperOS OS4.0.6.0 has one more USB-C property, at 0x2100b: each from there on answers one id higher than
 * in OS3.0.303 (adsp.b19, the read and the write table; the charger and pump classes are the same). Asked with the OS3 ids it answers all
 * the same, with the neighbour's value: the data role for the PD state (1), pd_verified for the source's list (0: an empty one), nothing
 * for the plug-in state of a drive. */
#define MOVED_FIRST 0x2100bu
#define MOVED_LAST 0x21027u
static int moves(uint32_t property) {return property >= MOVED_FIRST && property <= MOVED_LAST;}

/* The numbering shows in four reads, before anything else of a link, their ids as they stand on the wire:
 *                 0x2100c              0x2100d        0x2100e                             0x21011
 *   OS3.0.303     data role (0, 1, 2)  PD state       a MiPPS adapter's id, 0 until then  the source's list
 *   OS4.0.6.0     nothing: 0           data role      PD state                            pd_verified (0, 1)
 * The PD state is 3 from the firmware's start on, with nothing plugged in, a drive, or a charger not negotiated yet; 1 or 2 with one that
 * is (2: it has a list and the data role 1); 0 only while the tablet feeds a PD partner, a dock, and the data role is 2 then. So the
 * moved table has 1..3 at 0x2100e, or with a dock 2 at 0x2100d; and it never has a role at 0x2100c, 3 at 0x2100d, an adapter's id or a
 * list. The id past the end does not tell: it answers 0 without an error, as the moved table's last property does. */
static const uint32_t kAsk[4] = {PIANO_MCA_DATA_ROLE, PIANO_MCA_PD_STATE, 0x2100eu, PIANO_MCA_PDOS};
_Static_assert(McaIdsAsk + sizeof kAsk / sizeof kAsk[0] == McaIdsOs3, "one step per read");
#define ASKED 2   /* in_flight of these reads: their ids are the wire's, in either table */
static uint8_t judge(const uint8_t seen[4])
{
    if (seen[0] || seen[1] > 2 || seen[2] > 3 || seen[3] > 1) return McaIdsOs3;
    if (seen[2] || seen[1] == 2) return McaIdsMoved;
    return McaIdsUnsure;
}

/* canonical -> the id on the wire; 0 refuses. An id outside the table (there is none today) passes as itself. */
static uint32_t mca_wire(uint32_t property)
{
    const unsigned i = prop_at(property);
    return i == KALL_PROPS ? property : sPropWire[i];
}

/* the id on the wire -> canonical; an unknown id stays itself (the answer then matches nothing, as a foreign id never did). */
static uint32_t mca_canon(uint32_t wire)
{
    for (unsigned i = 0; i < KALL_PROPS; ++i)
        if (sPropWire[i] == wire) return kAllProps[i].property;
    return wire;
}

/* piano's OTG configuration (PIANO_MCA_OTG_CFG): the charger boost, the PMIC GPIO controller, no external GPIOs. */
static const uint32_t kOtgConfig[4] = {0, 1, 0xffffffffu, 0xffffffffu};

static void put32(uint8_t *p, uint32_t v) {p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);}
static uint32_t le32(const uint8_t *p) {return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;}
static void zero(void *p, uint32_t n) {for (uint32_t i = 0; i < n; ++i) ((uint8_t *)p)[i] = 0;}
static uint32_t min32(uint32_t a, uint32_t b) {return a < b ? a : b;}

static int is_pd(int type) {return type == PIANO_MCA_TYPE_PD || type == PIANO_MCA_TYPE_PD_VERIFY || type == PIANO_MCA_TYPE_PD_PPS;}
/* The properties whose payload is one byte, not four. */
static int one_byte(unsigned field)
{
    return field == McaChargeEnable || field == McaInputSuspend || field == McaAiclEnable || field == McaCpState || field == McaCcToggle;
}

int piano_mca_ids_moved(void) {return mca_wire(PIANO_MCA_PD_STATE) == PIANO_MCA_PD_STATE + 1;}

/* Only a set with the OS3 numbers can be asked for the other table. */
static int askable(void)
{
    const PianoFwSet *s = piano_fwset_active();
    return piano_fwset_mca_id(s, "data_role") == PIANO_MCA_DATA_ROLE && piano_fwset_mca_id(s, "pd_state") == PIANO_MCA_PD_STATE &&
           piano_fwset_mca_id(s, "pdos") == PIANO_MCA_PDOS;
}

/* The four reads are through, or one got no answer or an error. Without a certain result the ids stay as they were, at first the
 * set's, and the next cycle asks again (piano_mca_refresh). A result that changes them has to come twice in a row: the codec is linked
 * again at every change of the cable too, and the firmware's role and PD state need not change at the same moment. */
static void numbered(PianoMca *m, uint8_t ids)
{
    const int known = piano_mca_ids_moved(), moved = ids == McaIdsMoved || (ids != McaIdsOs3 && known);
    if (moved != known && !m->ids_again) {m->ids_again = 1; m->ids = McaIdsAsk; return;}
    m->ids_again = 0;
    m->ids = ids;
    m->events |= McaEvIds;
    if (moved == known) return;
    for (unsigned k = 0; k < KALL_PROPS; ++k) if (sPropWire[k] && moves(kAllProps[k].property)) sPropWire[k] = kAllProps[k].property + (uint32_t)moved;
    for (unsigned f = 0; f < McaFields; ++f) if (moves(kFields[f].property)) m->valid &= ~(1u << f);   /* the neighbours' values */
    m->pdos = 0;
}

void piano_mca_init(PianoMca *m, unsigned policy, int hv_allowed)
{
    zero(m, sizeof *m);
    m->cursor = NO_CYCLE;
    m->policy = policy ? 1 : 0;
    m->hv_allowed = policy && hv_allowed;
    fwset_resolve();   /* the active firmware set's ids (piano-fwset; os3 resolves to the constants) */
}

/* A channel's request ends without an answer of the firmware's. */
static void aux_end(PianoMcaAux *a, int32_t result)
{
    if (!a || !(a->wanted || a->in_flight)) return;
    a->wanted = a->in_flight = 0;
    a->result = result;
    a->reply_len = 0;
    a->done = 1;
}

/* The channel the request in flight belongs to; NULL: the cycle's or a policy write. */
static PianoMcaAux *aux_sent(const PianoMca *m)
{
    return m->aux && m->aux->in_flight ? m->aux : m->pen && m->pen->in_flight ? m->pen : 0;
}

static void reset_attach(PianoMca *m)
{
    m->hv = McaHvOff;
    m->hv_checks = m->attach_cycles = 0;
    m->icl_tries = m->fcc_tries = m->enable_tries = m->unsuspend_tries = 0;
    m->icl_want = m->fcc_want = 0;
}

void piano_mca_link(PianoMca *m, int up)
{
    m->cursor = NO_CYCLE;
    m->in_flight = m->refresh_wanted = m->refresh_restarts = 0;
    m->queued = m->sent_write = 0;
    aux_end(m->pen, -54);   /* its owner is told: the rail's state is its to settle */
    piano_mca_pan_cancel(m);
    m->pan_enabled = 0;
    m->ucsi = 0;
    m->pps5_word = m->pps5_seq = 0;
    m->valid &= m->owned;   /* the owner's fields are not the firmware's to lose */
    m->pdos = 0;
    m->settled = 0;
    m->cp_high_current = m->cp_buck_owned = 0;
    m->source_uncertain = 0;
    m->late_pending = 0;   /* an answer from before the link belongs to another generation */
    m->ids = up && askable() ? McaIdsAsk : McaIdsUnasked;
    m->ids_again = 0;
    if (!up) {m->pan_enable = 0; return;}
    m->links++;
    m->icl_set = m->fcc_set = 0;   /* a started firmware is on its defaults */
    m->board_done = m->board_tries = 0;   /* and has to be told the board again */
    m->attached = 0;
    reset_attach(m);
    m->pan_enable = 1;
    if (m->ucsi_allowed) m->ucsi = 1;
    piano_mca_refresh(m);
}

static int wanted(const PianoMca *m, unsigned field)
{
    if (m->owned & (1u << field)) return 0;
    if (!mca_wire(kFields[field].property)) return 0;   /* the set does not know this property: no read */
    if (field == McaPenBoost) return m->source_reads;
    if (field == McaPdVerified)
        /* read for a PD type too: a source can stand on its contract with 0x2100d at 1 all the while (report 2d5e5570, W-525) */
        return (m->pump || m->pd_mipps) && ((piano_mca_has(m, McaPdState) && m->value[McaPdState] == 2) ||
                                            (piano_mca_has(m, McaType) && is_pd(m->value[McaType])));
    if (!kFields[field].pd || m->external) return 1;
    return piano_mca_has(m, McaType) && is_pd(m->value[McaType]);
}

static void skip_to_wanted(PianoMca *m)
{
    while (m->cursor < McaFields && !wanted(m, m->cursor)) {
        if (m->cursor == McaPdVerified) m->valid &= ~(1u << McaPdVerified);
        m->cursor++;
    }
}

void piano_mca_refresh(PianoMca *m)
{
    if (m->cursor != NO_CYCLE) {m->refresh_wanted = 1; return;}
    if (m->ids > McaIdsMoved) m->ids = McaIdsAsk;   /* no certain result yet */
    m->cursor = 0;
    skip_to_wanted(m);
}

static void header(uint8_t *out, uint32_t owner, uint32_t opcode)
{
    put32(out, owner);
    put32(out + 4, PIANO_MCA_TYPE_REQUEST);
    put32(out + 8, opcode);
}

int piano_mca_write_allowed(uint32_t property, uint32_t value, uint8_t bytes)
{
    switch (property) {
    case PIANO_MCA_ICL: return bytes == 4 && value >= PIANO_MCA_ICL_FLOOR && value <= PIANO_MCA_ICL_MAX_9V;
    case PIANO_MCA_FCC: return bytes == 4 && value >= 100 && value <= PIANO_MCA_FCC_9V;
    case PIANO_MCA_CHARGE_ENABLE: return bytes == 1 && value == 1;
    case PIANO_MCA_INPUT_SUSPEND: return bytes == 1 && value == 0;   /* only ever un-suspended, never suspended */
    case PIANO_MCA_CP_STATE: return bytes == 1 && value == 1;
    case PIANO_MCA_CID_CFG: return bytes == 4 && value == PIANO_MCA_CID_VALUE;
    case PIANO_MCA_OTG_CFG: return bytes == 16 && value == 0;         /* the payload is kOtgConfig, never the caller's */
    case PIANO_MCA_PD_FIXED: return bytes == 4 && (value == 5000 || value == 9000);
    default: return 0;
    }
}


int piano_mca_write_allowed_for(const PianoMca *m, uint32_t property, uint32_t value, uint8_t bytes)
{
    if (!m->external) return piano_mca_write_allowed(property, value, bytes);
    switch (property) {
    case PIANO_MCA_ICL:
        return bytes == 4 && (value >= PIANO_MCA_ICL_FLOOR || (!value && m->cp_buck_owned)) &&
               value <= (m->icl_max > PIANO_MCA_ICL_MAX_9V ? m->icl_max : PIANO_MCA_ICL_MAX_9V);
    case PIANO_MCA_CHARGE_ENABLE: return bytes == 1 && (value == 1 || (value == 0 && m->stop_allowed));
    case PIANO_MCA_PD_FIXED: return bytes == 4 && (value == 5000 || (value == 9000 && m->hv_allowed));
    case PIANO_MCA_QC_VOLT: return bytes == 4 && m->qc3_allowed && (value == 5000 || value == 9000);
    case PIANO_MCA_PPS: {
        const uint32_t mv = (value >> 16) * 20, ma = (value & 0xffffu) * 50;
        if (piano_charge_fixed_ma(value))   /* the current alone, of a plain PD source's fixed 9 V */
            return bytes == 4 && m->hv_allowed && m->pd_buck && ma > PIANO_MCA_ICL_MAX_9V && ma <= PIANO_CHG_ICL_ABS_MAX &&
                   piano_mca_has(m, McaType) && m->value[McaType] == PIANO_MCA_TYPE_PD &&
                   piano_mca_has(m, McaVerify) && !m->value[McaVerify];
        const int high = m->cp_high_current && piano_mca_has(m, McaPdVerified) && m->value[McaPdVerified] == 1;
        return bytes == 4 && ((m->pps_allowed && mv == 9000 && ma >= 500 &&
                               ma <= (m->pd_buck ? PIANO_CHG_PD_REQUEST_MAX_MA : 2500u)) ||
                              (m->pump && mv >= 6000 && mv <= 11000 && ma >= 1000 &&
                               ma <= (high ? PIANO_CP_BUDGET_VERIFIED_MA : PIANO_CP_THIRD_IBUS_MA)));
    }
    case PIANO_MCA_INPUT_SUSPEND: return 0;   /* the built-in policy's opt-in only */
    case PIANO_MCA_FCC:
        if (m->cp_buck_owned) return bytes == 4 && value >= 100 && value <= 4000;
        if (m->fcc_fast) return bytes == 4 && value >= 100 && value <= PIANO_MCA_FCC_FAST;
        return piano_mca_write_allowed(property, value, bytes);
    case PIANO_MCA_TERM_VOLT:
        return bytes == 4 && ((m->fv_hot && (value == PIANO_MCA_FV_DEFAULT || value == PIANO_MCA_FV_HOT)) ||
               (m->fv_cold && value == PIANO_CHG_FV_COLD) ||
               (m->pd_buck && value == PIANO_CHG_FV_FULL) || (m->cp_buck_owned && value == PIANO_CHG_FV_PUMP) ||
               (m->fcc_fast && value == PIANO_MCA_FV_DEFAULT));
    case PIANO_MCA_AICL_ENABLE:
    case PIANO_MCA_RERUN_AICL: return m->source_aicl && bytes == 1 && value == 1;
    case PIANO_MCA_RESTART_AICL: return m->pump && bytes == 1 && value == 1;
    default: return piano_mca_write_allowed(property, value, bytes);
    }
}

void piano_mca_allow_mipps(PianoMca *m, PianoMcaAux *aux)
{
    if (aux) zero(aux, sizeof *aux);
    if (m->aux && m->aux->in_flight) m->in_flight = 0;   /* withdrawn mid-request: the answer, if it comes, is ignored */
    m->aux = aux;
}

int piano_mca_aux_allowed(int write, uint32_t property, const uint8_t *data, uint32_t len)
{
    if (write) {
        const uint32_t v = (len == 4 && data) ? le32(data) : 0xffffffffu;
        switch (property) {
        case 0x21002u: case 0x21010u: return len == 4 && v <= 1;         /* VERIFY_PROCESS, PD_VERIFIED */
        case 0x21003u: case 0x21004u: case 0x21005u: return len == 4;    /* commands 1-3 */
        case 0x21006u: case 0x21007u: return len == 16;                  /* command 4 (seed), 5 (challenge) */
        case 0x21008u: case 0x21009u: return len == 4 && v <= 1;         /* commands 6, 7 with their flag */
        default: return 0;                                               /* 0x2100a (command 8) and everything else: never */
        }
    }
    switch (property) {
    /* VBUS, VERIFY_PROCESS, version, adapter ID, the partner's vendor number, UVDM state */
    case 0x20002u: case 0x21002u: case 0x21003u: case 0x2100eu: case 0x2100fu: case 0x21012u: return len == 4;
    case 0x21007u: return len == 16;                                                 /* the adapter's answer */
    default: return 0;
    }
}

void piano_mca_allow_pen(PianoMca *m, PianoMcaAux *pen)
{
    if (pen) zero(pen, sizeof *pen);
    m->pen = pen;
}

int piano_mca_pen_allowed(int write, uint32_t property, uint32_t value)
{
    if (!write) return property == PIANO_MCA_BUS_VOLTAGE;
    if (property == PIANO_MCA_PEN_BOOST) return value == PIANO_MCA_PEN_ON || value == PIANO_MCA_PEN_OFF;
    return property == PIANO_MCA_PEN_VOLTAGE &&
           (value == PIANO_MCA_PEN_MV(5000) || value == PIANO_MCA_PEN_MV(5200) || value == PIANO_MCA_PEN_MV(5500) ||
            value == PIANO_MCA_PEN_MV(6000) || value == PIANO_MCA_PEN_MV(6500));
}

static int aux_queue(PianoMcaAux *a, int write, uint32_t property, const uint8_t *data, uint32_t len, int allowed)
{
    if (!a) return -1;
    if (a->wanted || a->in_flight || !allowed) {
        a->refused++;
        return -1;
    }
    a->write = write ? 1 : 0;
    a->property = property;
    a->len = (uint8_t)len;
    zero(a->data, sizeof a->data);
    if (write && data) for (uint32_t i = 0; i < len; i++) a->data[i] = data[i];
    a->done = 0;
    a->wanted = 1;
    return 0;
}

int piano_mca_aux_request(PianoMca *m, int write, uint32_t property, const uint8_t *data, uint32_t len)
{
    return aux_queue(m->aux, write, property, data, len, len <= 16 && piano_mca_aux_allowed(write, property, data, len));
}

int piano_mca_pen_request(PianoMca *m, int write, uint32_t property, uint32_t value)
{
    uint8_t data[4];
    put32(data, value);
    return aux_queue(m->pen, write, property, data, sizeof data, piano_mca_pen_allowed(write, property, value));
}

int piano_mca_pen_take(PianoMca *m, int32_t *retcode, uint32_t *value)
{
    PianoMcaAux *a = m->pen;
    if (!a || !a->done) return 0;
    a->done = 0;
    *retcode = a->result;
    *value = a->reply_len == 4 ? le32(a->reply) : 0;
    return 1;
}

int piano_mca_aux_take(PianoMca *m, int32_t *retcode, uint8_t *data, uint32_t *len)
{
    PianoMcaAux *a = m->aux;
    if (!a || !a->done) return 0;
    a->done = 0;
    if (retcode) *retcode = a->result;
    if (len) *len = a->reply_len;
    if (data) for (uint32_t i = 0; i < a->reply_len; i++) data[i] = a->reply[i];
    return 1;
}

/* Reserve the upper half of the sequence space for the transport watch.
 * Its answers never advance a policy cycle, clear a deadline or acknowledge
 * an ordinary ICL write. Invalidate outstanding IDs across hand-back. */
static uint32_t next_seq(PianoMca *m)
{
    m->seq = m->seq >= 0x7fffffffu ? 1u : m->seq + 1u;
    return m->seq;
}

void piano_mca_watch_set(PianoMcaOfferWatch *w, uint32_t word)
{
    if (!word) {
        w->pending = w->folded = w->paused = 0;
        w->due_ms = 0;
        w->list = 0;
    }
    w->word = word;
}

int piano_mca_watch_notified(PianoMcaOfferWatch *w, const uint8_t *data, uint32_t length)
{
    uint32_t id = 0, value = 0;
    if (!w->word || w->folded || !piano_mca_notify_fields(data, length, &id, &value) || id != PIANO_MCA_NOTIFY_LIST) return 0;
    w->pending = 0;     /* an answer still on its way may be the list from before */
    w->due_ms = 0;
    return 1;
}

uint32_t piano_mca_watch_next(PianoMcaOfferWatch *w, uint64_t now, uint8_t out[PIANO_MCA_REQUEST_BYTES])
{
    if (!w->word || w->paused || now < w->due_ms) return 0;
    // Normal cadence 100 ms. Allow a late reply through the next
    // interval instead of perpetually discarding a slow transport.
    if (w->pending && now < w->due_ms + 100) return 0;
    w->due_ms = now + 100;
    const uint32_t id = mca_wire(w->folded ? PIANO_MCA_ICL : PIANO_MCA_PDOS);
    if (!id) return 0;
    zero(out, PIANO_MCA_REQUEST_BYTES);
    header(out, PIANO_MCA_OWNER, w->folded ? PIANO_MCA_OP_WRITE : PIANO_MCA_OP_READ);
    put32(out + 12, id);
    w->pending = w->seq = (w->seq + 1u) | 0x80000000u;
    put32(out + 16, w->pending);
    return PIANO_MCA_REQUEST_BYTES; /* only possible write payload is ICL = 0 */
}

int piano_mca_watch_receive(PianoMcaOfferWatch *w, const uint8_t *data, uint32_t length)
{
    if (length != PIANO_MCA_RESPONSE_BYTES || le32(data) != PIANO_MCA_OWNER ||
        le32(data + 4) != PIANO_MCA_TYPE_REQUEST || !(le32(data + 20) & 0x80000000u)) return 0;
    if (le32(data + 20) != w->pending || le32(data + 16)) return 1;
    w->pending = 0;
    if (w->folded) {
        if (le32(data + 8) == PIANO_MCA_OP_WRITE && le32(data + 12) == mca_wire(PIANO_MCA_ICL))
            w->paused = 1;
        return 1;
    }
    if (le32(data + 8) != PIANO_MCA_OP_READ || le32(data + 12) != mca_wire(PIANO_MCA_PDOS)) return 1;
    const uint32_t mv = (w->word >> 16) * 20u, ma = (w->word & 0xffffu) * 50u;
    uint32_t list = 2166136261u;
    int covered = 0;
    for (unsigned i = 0; i < 7; ++i) {
        const uint8_t *p = data + 24 + 12 * i;
        const uint32_t lo = le32(p), hi = le32(p + 4), offer = le32(p + 8);
        if (lo >= 3300 && lo < hi && hi <= 21000 && lo <= mv && hi >= mv && offer >= ma && offer <= 6350) covered = 1;
        if (lo >= 3300 && lo <= hi && hi <= 21000 && offer)
            for (unsigned b = 0; b < 12; ++b) list = (list ^ p[b]) * 16777619u;
    }
    /* Another list is another contract, also when the request would still fit it: the firmware answers every list of the source with a
     * request of its own, at 5 V (tablet 2, 2027-01-01: 10.2 V in force, 3.6-11 V offered, PPS 5.0 V 2.6 A asked). */
    list |= 1u;
    if (covered && (!w->list || w->list == list)) {
        w->list = list;
        return 1;
    }
    w->folded = 1;
    w->due_ms = 0;
    return 1;
}

static uint32_t send_read(PianoMca *m, uint8_t out[PIANO_MCA_REQUEST_BYTES], uint32_t property, uint32_t wire, uint8_t kind)
{
    zero(out, PIANO_MCA_REQUEST_BYTES);
    header(out, PIANO_MCA_OWNER, PIANO_MCA_OP_READ);
    put32(out + 12, wire);
    put32(out + 16, next_seq(m));
    m->sent_property = property;
    m->sent_opcode = PIANO_MCA_OP_READ;
    m->in_flight = kind;
    return PIANO_MCA_REQUEST_BYTES;
}

uint32_t piano_mca_next(PianoMca *m, uint8_t out[PIANO_MCA_REQUEST_BYTES])
{
    if (m->in_flight) return 0;
    if (m->ids >= McaIdsAsk && m->ids < McaIdsOs3)   /* before any request whose id or meaning depends on it */
        return send_read(m, out, kAsk[m->ids - McaIdsAsk], kAsk[m->ids - McaIdsAsk], ASKED);
    PianoMcaAux *const a = m->aux && m->aux->wanted ? m->aux : m->pen && m->pen->wanted ? m->pen : 0;
    if (a) {
        const uint32_t wire = mca_wire(a->property);
        if (!wire) {   /* the set does not know this property (a set without MiPPS ids): never on the wire */
            a->refused++;
            if (a == m->pen) aux_end(a, -19);
            a->wanted = 0;
            return 0;
        }
        zero(out, PIANO_MCA_REQUEST_BYTES);
        header(out, PIANO_MCA_OWNER, a->write ? PIANO_MCA_OP_WRITE : PIANO_MCA_OP_READ);
        put32(out + 12, wire);
        put32(out + 16, next_seq(m));
        if (a->write) for (unsigned i = 0; i < a->len; i++) out[20 + i] = a->data[i];
        m->sent_property = a->property;
        m->sent_opcode = a->write ? PIANO_MCA_OP_WRITE : PIANO_MCA_OP_READ;
        m->in_flight = 1;
        a->in_flight = 1;
        a->wanted = 0;
        a->sent++;
        return PIANO_MCA_REQUEST_BYTES;
    }
    /* Writes go between cycles, so a cycle's readings belong to one setting. */
    while (m->queued && m->cursor == NO_CYCLE && !m->source_blocks_writes) {
        const uint32_t property = m->queue[0].property, value = m->queue[0].value;
        const uint8_t bytes = m->queue[0].bytes;
        const int pps5 = property == PIANO_MCA_PD_FIXED && value == 5000 && m->pps5_word;
        const uint32_t wire = mca_wire(pps5 ? PIANO_MCA_PPS : property);
        if (m->policy && wire && piano_mca_write_allowed_for(m, property, value, bytes)) {
            zero(out, PIANO_MCA_REQUEST_BYTES);
            header(out, PIANO_MCA_OWNER, PIANO_MCA_OP_WRITE);
            put32(out + 12, wire);
            put32(out + 16, next_seq(m));
            if (pps5) m->pps5_seq = m->seq;
            if (bytes == 1) out[20] = (uint8_t)value;
            else if (bytes == 16) for (unsigned w = 0; w < 4; ++w) put32(out + 20 + 4 * w, kOtgConfig[w]);
            else put32(out + 20, pps5 ? m->pps5_word : value);
            m->sent_property = property;
            m->sent_opcode = PIANO_MCA_OP_WRITE;
            m->in_flight = 1;
            m->sent_write = 1;
            return PIANO_MCA_REQUEST_BYTES;
        }
        m->refused++;
        m->events |= McaEvRefused;
        for (unsigned i = 1; i < m->queued; ++i) m->queue[i - 1] = m->queue[i];
        m->queued--;
    }
    if (m->cursor == NO_CYCLE || m->cursor >= McaFields) return 0;
    return send_read(m, out, kFields[m->cursor].property, mca_wire(kFields[m->cursor].property), 1);
}

/* Origin: yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4
 * drivers/soc/power/UsbcPan.h (BSD-2-Clause-Patent). A request nobody answered is owed again, coalesced per command and
 * port: the firmware's port state machine stands until each notification is acknowledged. One request is in flight at a time and
 * the owner's timer gives each a second, the donor's pace. What was not asked yet goes first, ports before the enable; the
 * replays then take turns, so a silent port holds back neither another port nor the enable. */
#define PAN_ENABLE_BIT (1u << PIANO_MCA_PAN_PORTS)

void piano_mca_pan_cancel(PianoMca *m)
{
    m->pan_enable = m->pan_pending = m->pan_in_flight = m->pan_replay = 0;
    m->pan_tries = m->pan_hold = m->pan_seen = m->pan_cmd = m->pan_port = 0;
}

void piano_mca_pan_requeue(PianoMca *m)
{
    if (m->pan_in_flight) {
        if (m->pan_cmd == PIANO_MCA_PAN_ENABLE) m->pan_enable = 1;
        else m->pan_pending |= (uint8_t)(1u << m->pan_port);
    }
    m->pan_in_flight = m->pan_replay = m->pan_tries = m->pan_hold = 0;
}

uint32_t piano_mca_pan_next(PianoMca *m, uint8_t out[PIANO_MCA_PAN_REQUEST_BYTES])
{
    const unsigned owed = (m->pan_pending & ~m->pan_hold) | (m->pan_enable ? PAN_ENABLE_BIT : 0);
    if (m->pan_in_flight || !owed) return 0;
    const unsigned fresh = owed & ~m->pan_replay;
    /* a slot is a port, or after them the enable; a replay's turn starts behind the last one sent */
    unsigned slot = fresh ? 0 : (m->pan_cmd == PIANO_MCA_PAN_ENABLE ? PIANO_MCA_PAN_PORTS : m->pan_port) + 1u;
    while (!(((fresh ? fresh : owed) >> (slot % (PIANO_MCA_PAN_PORTS + 1))) & 1)) slot++;
    slot %= PIANO_MCA_PAN_PORTS + 1;
    if (fresh) m->pan_tries = 0;
    const unsigned enable = slot == PIANO_MCA_PAN_PORTS;
    const uint32_t command = enable ? PIANO_MCA_PAN_ENABLE : PIANO_MCA_PAN_ACK, argument = enable ? 0 : slot;
    if (enable) m->pan_enable = 0;
    else m->pan_pending &= (uint8_t)~(1u << slot);
    m->pan_replay &= (uint8_t)~(1u << slot);
    zero(out, PIANO_MCA_PAN_REQUEST_BYTES);
    header(out, PIANO_MCA_OWNER_PAN, PIANO_MCA_PAN_WRITE);
    put32(out + 12, command);
    put32(out + 16, argument);
    m->pan_in_flight = 1;
    m->pan_cmd = (uint8_t)command;
    m->pan_port = (uint8_t)argument;
    return PIANO_MCA_PAN_REQUEST_BYTES;
}

uint32_t piano_mca_ucsi_next(PianoMca *m, uint8_t out[PIANO_MCA_UCSI_REQUEST_BYTES])
{
    if (m->ucsi != 1) return 0;
    header(out, PIANO_MCA_OWNER_UCSI, PIANO_MCA_UCSI_READ);
    m->ucsi = 2;
    return PIANO_MCA_UCSI_REQUEST_BYTES;
}

void piano_mca_ucsi_timeout(PianoMca *m)
{
    if (m->ucsi != 2) return;
    m->ucsi = 4;
    m->events |= McaEvUcsiSilent;
}

void piano_mca_allow_ucsi(PianoMca *m, int allow) {m->ucsi_allowed = allow != 0;}
void piano_mca_clamp_pdos(PianoMca *m, int on) {m->pdo_clamp = on != 0;}

/* ---- the policy ---- */
uint32_t piano_mca_icl_for(int type, uint32_t pdo5v_ma)
{
    switch (type) {
    case PIANO_MCA_TYPE_SDP: return 500;
    case PIANO_MCA_TYPE_CDP: return 900;
    case PIANO_MCA_TYPE_DCP: case PIANO_MCA_TYPE_HVDCP: case PIANO_MCA_TYPE_HVDCP_3: case PIANO_MCA_TYPE_HVDCP_3_B:
    case PIANO_MCA_TYPE_HVDCP_3P5: case PIANO_MCA_TYPE_DCP_B:
        return PIANO_MCA_ICL_MAX_5V;
    case PIANO_MCA_TYPE_PD: case PIANO_MCA_TYPE_PD_VERIFY: case PIANO_MCA_TYPE_PD_PPS:
        /* capped by what the source offers at 5 V; without its PDOs, a computer port's 900 mA */
        return pdo5v_ma >= PIANO_MCA_ICL_FLOOR ? min32(pdo5v_ma, PIANO_MCA_ICL_MAX_5V) : 900;
    default:
        return 500;
    }
}

uint32_t piano_mca_fcc_for(int tbat_valid, int32_t tbat_c, int hv)
{
    const uint32_t full = hv ? PIANO_MCA_FCC_9V : PIANO_MCA_FCC_5V;
    if (!tbat_valid || tbat_c < PIANO_MCA_TBAT_LOW) return PIANO_MCA_FCC_FLOOR;
    if (tbat_c <= PIANO_MCA_TBAT_HIGH || full <= PIANO_MCA_FCC_FLOOR) return full;
    const uint32_t degrees = (uint32_t)(tbat_c - PIANO_MCA_TBAT_HIGH);
    const uint32_t derate = degrees * 300u;
    return derate < full - PIANO_MCA_FCC_FLOOR ? full - derate : PIANO_MCA_FCC_FLOOR;
}

uint32_t piano_mca_pdo_fixed(const PianoMca *m, uint32_t mv)
{
    for (unsigned i = 0; i < m->pdos; ++i)
        if (m->pdo[i][0] == mv && m->pdo[i][1] == mv) return m->pdo[i][2];
    return 0;
}

#define BUILTIN_QUEUE 4   /* the built-in policy's queue, as it always was */

static int queue_into(PianoMca *m, uint32_t property, uint32_t value, uint8_t bytes, unsigned room)
{
    for (unsigned i = 0; i < m->queued; ++i)
        if (m->queue[i].property == property) {m->queue[i].value = value; m->queue[i].bytes = bytes; return 0;}
    if (m->queued >= room) return -2;
    m->queue[m->queued].property = property;
    m->queue[m->queued].value = value;
    m->queue[m->queued].bytes = bytes;
    m->queued++;
    return 0;
}

static void queue_write(PianoMca *m, uint32_t property, uint32_t value, uint8_t bytes)
{
    (void)queue_into(m, property, value, bytes, BUILTIN_QUEUE);
}

void piano_mca_use_external_policy(PianoMca *m, int stop, int pps, int qc3)
{
    m->external = 1;
    m->stop_allowed = m->policy && stop;
    m->pps_allowed = m->policy && pps;
    m->qc3_allowed = m->policy && qc3;
}

void piano_mca_5v_as_pps(PianoMca *m, uint32_t word)
{
    const uint32_t ma = (word & 0xffffu) * 50u;
    m->pps5_word = (word >> 16) * 20u == 5000 && ma >= 500 && ma <= PIANO_CHG_PD_REQUEST_MAX_MA ? word : 0;
}

void piano_mca_allow_fast(PianoMca *m, int fcc_fast, int fv_hot)
{
    m->fcc_fast = (uint8_t)(m->policy && m->external && fcc_fast);
    m->fv_hot = (uint8_t)(m->policy && m->external && fv_hot);
}

void piano_mca_allow_icl(PianoMca *m, uint32_t max_ma)
{
    m->icl_max = m->policy && m->external && max_ma > PIANO_MCA_ICL_MAX_9V ? min32(max_ma, PIANO_MCA_ICL_MAX_RP) : 0;
}

int piano_mca_queue(PianoMca *m, uint32_t property, uint32_t value, uint8_t bytes)
{
    if (!m->policy || !m->external || !piano_mca_write_allowed_for(m, property, value, bytes)) {
        m->refused++;
        m->events |= McaEvRefused;
        return -1;
    }
    const int r = queue_into(m, property, value, bytes, sizeof m->queue / sizeof m->queue[0]);
    if (!r) m->settled = 0;   /* something is to be written: this generation is not configured yet */
    return r;
}

static void hv_step(PianoMca *m, int type)
{
    const int32_t bus = m->value[McaBusVoltage];
    switch (m->hv) {
    case McaHvOff:
        if (m->attach_cycles >= HV_ASK_AFTER && is_pd(type) && piano_mca_pdo_fixed(m, 9000) &&
            !(piano_mca_has(m, McaVerify) && m->value[McaVerify]) && bus < 6000000) {
            queue_write(m, PIANO_MCA_PD_FIXED, 9000, 4);
            m->hv = McaHvAsked;
            m->hv_checks = 0;
            m->events |= McaEvHvAsked;
        }
        break;
    case McaHvAsked:
        if (bus >= HV_MIN_UV && bus <= HV_MAX_UV) {
            m->hv = McaHvOn;
            m->events |= McaEvHvOn;
        } else if (++m->hv_checks >= HV_CHECKS) {
            queue_write(m, PIANO_MCA_PD_FIXED, 5000, 4);
            m->hv = McaHvBlocked;
            m->events |= McaEvHvBlocked;
        }
        break;
    case McaHvOn:
        if (bus < HV_LOST_UV) {m->hv = McaHvBlocked; m->events |= McaEvHvBlocked;}
        break;
    default:
        break;
    }
}

#define BOARD_TRIES 5
/* The stock board configuration before any policy write; true while it is still being sent (the policy waits a cycle). */
static int board(PianoMca *m)
{
    if (!m->board_allowed || m->board_done == 7) return 0;
    if (m->board_tries >= BOARD_TRIES) {
        if (m->board_tries == BOARD_TRIES) {m->board_tries++; m->events |= McaEvBoardGaveUp;}
        return 0;
    }
    m->board_tries++;
    if (!(m->board_done & 1)) queue_write(m, PIANO_MCA_CP_STATE, 1, 1);
    if (!(m->board_done & 2)) queue_write(m, PIANO_MCA_OTG_CFG, 0, 16);
    if (!(m->board_done & 4)) queue_write(m, PIANO_MCA_CID_CFG, PIANO_MCA_CID_VALUE, 4);
    return 1;
}

int piano_mca_board_settled(const PianoMca *m)
{
    return !m->board_allowed || m->board_done == 7 || m->board_tries > BOARD_TRIES;
}

static void policy(PianoMca *m)
{
    if (!m->policy) return;
    if (m->external) {(void)board(m); return;}   /* ChargePolicy decides the rest (the owner queues it) */
    if (board(m)) return;
    if (!piano_mca_has(m, McaBusVoltage)) return;
    const int attached = m->value[McaBusVoltage] > ONLINE_UV;
    if (!attached) {
        if (m->attached) {
            /* The firmware keeps the last values for the next source (a weak port would get them): back to its own. */
            m->events |= McaEvDetach;
            if (m->icl_set > PIANO_MCA_ICL_FLOOR) queue_write(m, PIANO_MCA_ICL, PIANO_MCA_ICL_FLOOR, 4);
            if (m->fcc_set && m->fcc_set != PIANO_MCA_FCC_FLOOR) queue_write(m, PIANO_MCA_FCC, PIANO_MCA_FCC_FLOOR, 4);
        }
        m->attached = 0;
        reset_attach(m);
        return;
    }
    if (!m->attached) {
        m->attached = 1;
        reset_attach(m);
        m->events |= McaEvAttach;
    }
    if (m->attach_cycles < 255) m->attach_cycles++;
    const int type = piano_mca_has(m, McaType) ? m->value[McaType] : PIANO_MCA_TYPE_UNKNOWN;
    if (m->hv_allowed) hv_step(m, type);
    const uint32_t pdo9 = piano_mca_pdo_fixed(m, 9000);
    const uint32_t icl = m->hv == McaHvOn ? min32(pdo9 ? pdo9 : PIANO_MCA_ICL_MAX_9V, PIANO_MCA_ICL_MAX_9V)
                                          : piano_mca_icl_for(type, piano_mca_pdo_fixed(m, 5000));
    /* The firmware's pack temperature when it has one a battery can have, else the gauges'. */
    const int fw_tbat = piano_mca_has(m, McaTbat) && m->value[McaTbat] > -20 && m->value[McaTbat] < 80;
    const uint32_t fcc = piano_mca_fcc_for(fw_tbat || m->ext_tbat_valid, fw_tbat ? m->value[McaTbat] : m->ext_tbat_c, m->hv == McaHvOn);
    if (icl != m->icl_want) {m->icl_want = icl; m->icl_tries = 0;}
    if (fcc != m->fcc_want) {m->fcc_want = fcc; m->fcc_tries = 0;}
    const int icl_off = piano_mca_has(m, McaIcl) ? (m->value[McaIcl] > (int32_t)icl + 50 || m->value[McaIcl] + 50 < (int32_t)icl)
                                                 : m->icl_set != icl;
    if (icl_off && m->icl_tries < TRIES) {queue_write(m, PIANO_MCA_ICL, icl, 4); m->icl_tries++;}
    if (m->fcc_set != fcc && m->fcc_tries < TRIES) {queue_write(m, PIANO_MCA_FCC, fcc, 4); m->fcc_tries++;}
    /* The input path itself: the firmware can hold it suspended whatever the limit and the enable bit say (§5c). Only with
     * piano-power-unsuspend, and only 0 is ever written. */
    if (m->unsuspend_allowed && piano_mca_has(m, McaInputSuspend) && m->value[McaInputSuspend] && m->unsuspend_tries < TRIES) {
        queue_write(m, PIANO_MCA_INPUT_SUSPEND, 0, 1);
        m->unsuspend_tries++;
    }
    if (piano_mca_has(m, McaChargeEnable) && !m->value[McaChargeEnable] && m->enable_tries < TRIES) {
        queue_write(m, PIANO_MCA_CHARGE_ENABLE, 1, 1);
        m->enable_tries++;
    }
}

static void advance(PianoMca *m)
{
    m->in_flight = 0;
    m->cursor++;
    skip_to_wanted(m);
}

/* The writes of a cycle go out before the next cycle: a remembered refresh waits for them (writes_done starts it). */
static int finish(PianoMca *m)
{
    if (m->cursor == NO_CYCLE || m->cursor < McaFields) return 0;
    m->cursor = NO_CYCLE;
    m->cycles++;
    m->refresh_restarts = 0;
    policy(m);
    m->settled = !m->queued && !m->sent_write;
    if (m->refresh_wanted && !m->queued) {m->refresh_wanted = 0; piano_mca_refresh(m);}
    return 1;
}

static void drop_write(PianoMca *m)
{
    for (unsigned i = 1; i < m->queued; ++i) m->queue[i - 1] = m->queue[i];
    m->queued--;
    if (!m->queued) {m->refresh_wanted = 0; piano_mca_refresh(m);}  /* read the results back */
}

void piano_mca_timeout(PianoMca *m)
{
    if (!m->in_flight) return;
    m->timeouts++;
    if (m->in_flight == ASKED) {
        m->in_flight = 0;
        numbered(m, McaIdsSilent);
        return;
    }
    PianoMcaAux *const a = aux_sent(m);
    if (a) {
        if (a == m->aux && m->source_reads && a->write) m->source_uncertain = 1;   /* the pen's owner settles its own */
        m->in_flight = 0;
        aux_end(a, -60);
        return;
    }
    if (m->sent_write) {
        /* the write counts as tried; its result is unknown until its answer comes after all (McaLateWritten) */
        m->in_flight = m->sent_write = 0;
        m->last_property = m->queue[0].property;
        m->last_value = m->queue[0].value;
        m->last_result = -60;
        if (m->source_reads && m->late_pending) m->source_uncertain = 1;
        m->late_pending = 1;
        m->late_seq = m->seq;
        m->late_property = m->queue[0].property;
        m->late_value = m->queue[0].value;
        m->writes_failed++;
        m->events |= McaEvWrite;
        drop_write(m);
        return;
    }
    m->valid &= ~(1u << m->cursor);
    advance(m);
    finish(m);
}

void piano_mca_unsent(PianoMca *m, int drop)
{
    if (!m->in_flight) return;
    const int write = m->sent_write;
    m->in_flight = m->sent_write = 0;
    PianoMcaAux *const a = aux_sent(m);
    if (a) {
        a->in_flight = 0;
        a->wanted = 1;
        a->sent--;
    }
    if (write && drop) drop_write(m);
}

void piano_mca_pan_timeout(PianoMca *m)
{
    if (!m->pan_in_flight) return;
    m->pan_in_flight = 0;
    m->pan_tries++;
    if (m->pan_cmd == PIANO_MCA_PAN_ENABLE) {
        m->pan_enable = 1;
        m->pan_replay |= PAN_ENABLE_BIT;
    } else {
        const uint8_t bit = (uint8_t)(1u << m->pan_port);
        if (!(m->pan_pending & bit)) m->pan_replay |= bit;
        m->pan_pending |= bit;
    }
    if (m->pan_cmd == PIANO_MCA_PAN_ENABLE && !m->pan_enabled) {m->pan_enabled = 2; m->events |= McaEvPanSilent;}
}

void piano_mca_allow_unsuspend(PianoMca *m, int allow)
{
    m->unsuspend_allowed = m->policy && allow;
}

void piano_mca_allow_board(PianoMca *m, int allow)
{
    m->board_allowed = m->policy && allow;
}

void piano_mca_battery_temperature(PianoMca *m, int valid, int32_t celsius)
{
    m->ext_tbat_valid = valid != 0;
    m->ext_tbat_c = celsius;
}

/* Origin: yzddmr6/onepluspad-2pro-macos 5b19a90718a46729270ebc2ec9b92824737d71ae, drivers/soc/power/protocol/BatteryBattmgr.c
 * (battery_battmgr_external), Copyright (c) 2026, UniXNU contributors, BSD-2-Clause-Patent; on this codec's one field table. */
void piano_mca_own(PianoMca *m, uint32_t fields)
{
    m->owned = fields & (~0u >> (32 - McaFields));
    m->valid &= ~m->owned;   /* unknown until the owner reads them */
}

int piano_mca_owned_value(PianoMca *m, int field, int valid, int32_t value)
{
    if (field < 0 || field >= McaFields || !(m->owned & (1u << field))) return 0;
    if (valid) {
        m->value[field] = value;
        m->valid |= 1u << field;
    } else {
        m->valid &= ~(1u << field);
    }
    return 1;
}

int piano_mca_configured(const PianoMca *m)
{
    return m->settled && !m->queued && !m->sent_write && m->pan_enabled != 0;
}

uint32_t piano_mca_take_events(PianoMca *m)
{
    const uint32_t e = m->events;
    m->events = 0;
    return e;
}

static int receive_pan(PianoMca *m, const uint8_t *data, uint32_t length)
{
    const uint32_t opcode = le32(data + 8) & 0xff;
    if (opcode == PIANO_MCA_PAN_WRITE) {
        if (!m->pan_in_flight) {m->ignored++; return McaIgnored;}
        m->pan_in_flight = m->pan_tries = 0;
        m->pan_acks++;   /* the answers to our writes (the enable's included); they carry nothing else */
        if (m->pan_cmd == PIANO_MCA_PAN_ENABLE && m->pan_enabled != 1) {m->pan_enabled = 1; m->events |= McaEvPanEnabled;}
        return McaPanDone;
    }
    if (opcode == PIANO_MCA_PAN_NOTIFY && length >= 13 && data[12] < PIANO_MCA_PAN_PORTS) {
        m->pan_notifies++;
        if (!data[12] && length >= 21) m->pan_seen = 1;
        m->pan_replay &= (uint8_t)~(1u << data[12]);
        m->pan_pending |= (uint8_t)(1u << data[12]);
        return McaPanNotified;
    }
    m->ignored++;
    return McaIgnored;
}

static int receive_ucsi(PianoMca *m, const uint8_t *data, uint32_t length)
{
    const uint32_t opcode = le32(data + 8) & 0xff;
    if (opcode == PIANO_MCA_UCSI_NOTIFY) {m->ucsi_notifies++; return McaUcsiNotified;}
    if (opcode != PIANO_MCA_UCSI_READ || m->ucsi != 2 || length < 12 + 8 + 4) {m->ignored++; return McaIgnored;}
    const uint32_t bytes = length - 12 - 4;   /* the buffer between the header and the return code */
    m->ucsi_bytes = bytes;
    m->ucsi_version = (uint16_t)(data[12] | data[13] << 8);
    m->ucsi_cci = le32(data + 16);
    m->ucsi_ret = le32(data + 12 + bytes);
    m->ucsi = 3;
    return McaUcsiDone;
}

/* The firmware took a write. A limit it took may be written again if it later reads otherwise; the tries count refusals in a row.
 * The enable bit is not: if the firmware clears it again, it means to. */
static void taken(PianoMca *m, uint32_t property, uint32_t value)
{
    m->writes_ok++;
    if (property == PIANO_MCA_ICL) {m->icl_set = value; m->icl_tries = 0;}
    const uint8_t bit = property == PIANO_MCA_CP_STATE ? 1 : property == PIANO_MCA_OTG_CFG ? 2 : property == PIANO_MCA_CID_CFG ? 4 : 0;
    if (bit && m->board_done != 7) {
        m->board_done |= bit;
        if (m->board_done == 7) m->events |= McaEvBoardDone;
    }
    if (property == PIANO_MCA_FCC) {m->fcc_set = value; m->fcc_tries = 0;}
    /* The enable bit and the charger status in hand were read before this write. Until the next cycle reads them again they are
     * unknown: a decision in between must not take our own old 0 for the firmware's stop, nor its status 7 for a stalled PMIC. */
    if (property == PIANO_MCA_CHARGE_ENABLE) m->valid &= ~(1u << McaChargeEnable | 1u << McaStatus);
}

int piano_mca_otg_notify(const uint8_t *data, uint32_t length)
{
    if (!data || length != 16 + PIANO_MCA_DATA || le32(data) != PIANO_MCA_OWNER ||
        le32(data + 4) != PIANO_MCA_TYPE_NOTIFY) return McaOtgNone;
    const uint32_t id = le32(data + 12), value = le32(data + 16);
    if (id == 3) return McaOtgBoostChanged;
    if (id == 4 && value) return McaOtgWet;
    if (id == 10 && value <= 1) return value ? McaOtgOn : McaOtgOff;
    return McaOtgNone;
}

int piano_mca_receive(PianoMca *m, const uint8_t *data, uint32_t length)
{
    if (!data || length < 12) {m->ignored++; return McaIgnored;}
    const uint32_t owner = le32(data), type = le32(data + 4), opcode = le32(data + 8);
    if (owner == PIANO_MCA_OWNER_PAN) return receive_pan(m, data, length);
    if (owner == PIANO_MCA_OWNER_UCSI) return receive_ucsi(m, data, length);
    if (owner != PIANO_MCA_OWNER) {m->ignored++; return McaIgnored;}
    if (type == PIANO_MCA_TYPE_NOTIFY) {
        m->notifications++;  /* The worker advances its refresh deadline (#618). */
        return McaNotified;
    }
    if (type != PIANO_MCA_TYPE_REQUEST || length != PIANO_MCA_RESPONSE_BYTES) {m->ignored++; return McaIgnored;}
    /* The answer echoes the wire id; everything below (late-write and auxiliary matching, taken(), the ignored_* diagnostics)
     * sees the canonical property, as it always has with os3 on the wire. */
    const uint32_t retcode = le32(data + 16), seq = le32(data + 20);
    const int asked = m->in_flight == ASKED && seq == m->seq;
    const uint32_t answered = asked ? le32(data + 12) : mca_canon(le32(data + 12));
    /* W-525: the 5 V request that left as a PPS word is answered as the 5 V request (piano_mca_5v_as_pps) */
    const uint32_t property = answered == PIANO_MCA_PPS && seq && seq == m->pps5_seq ? PIANO_MCA_PD_FIXED : answered;
    /* the answer to a write the owner's timer gave up on: taken now (the request in flight, if any, has a later sequence) */
    if (m->late_pending && opcode == PIANO_MCA_OP_WRITE && seq == m->late_seq && property == m->late_property &&
        !(m->in_flight && seq == m->seq)) {
        m->late_pending = 0;
        m->late_answers++;
        m->last_property = property;
        m->last_value = m->late_value;
        m->last_result = (int32_t)retcode;
        if (!retcode) taken(m, property, m->late_value);
        return McaLateWritten;
    }
    PianoMcaAux *const a = aux_sent(m);
    if (a && m->in_flight && seq == m->seq && property == m->sent_property && opcode == m->sent_opcode) {
        m->in_flight = a->in_flight = 0;
        a->result = (int32_t)retcode;
        a->reply_len = 0;
        if (!retcode && !a->write) {
            const uint32_t have = length - 24, want = a->len;
            const uint32_t n = have < want ? have : want;
            for (uint32_t i = 0; i < n; i++) a->reply[i] = data[24 + i];
            a->reply_len = (uint8_t)n;
            if (n < want) a->result = -61;   /* a short answer */
        }
        a->done = 1;
        return McaAuxDone;
    }
    if (!m->in_flight || seq != m->seq || property != m->sent_property || opcode != m->sent_opcode) {
        m->ignored++;
        m->ignored_answers++;
        m->ignored_opcode = opcode;
        m->ignored_property = property;
        m->ignored_seq = seq;
        m->ignored_retcode = retcode;
        m->ignored_in_flight = m->in_flight ? m->seq : 0;
        return McaIgnored;
    }
    if (m->sent_write) {
        m->in_flight = m->sent_write = 0;
        const uint32_t value = m->queue[0].value;
        m->last_property = property;
        m->last_value = value;
        m->last_result = (int32_t)retcode;
        if (!retcode) taken(m, property, value);
        else m->writes_failed++;
        m->events |= McaEvWrite;
        drop_write(m);
        return McaWritten;
    }
    m->answers++;
    if (asked) {
        const uint32_t v = le32(data + 24);
        m->in_flight = 0;
        m->seen[m->ids - McaIdsAsk] = (uint8_t)(v < 255 ? v : 255);
        if (retcode) {m->errors++; numbered(m, McaIdsSilent);}
        else if (++m->ids == McaIdsOs3) numbered(m, judge(m->seen));
        return McaAnswer;
    }
    const unsigned field = m->cursor;
    const uint8_t *payload = data + 24;
    const uint32_t have = length - 24;
    if (retcode) {
        m->errors++;
        m->valid &= ~(1u << field);
    } else if (field == McaPdos) {
        m->pdos = 0;
        zero(m->pdo, sizeof m->pdo);
        int good = have >= 7 * 12;
        uint32_t odd = 0;
        /* Preserve MCA's returned tuple positions and holes. The post-MiPPS list can be APDO-first while UCSI selects
         * a wire object outside this array. Unusable slots after the first are empty and marked in bits 8-14 of
         * value[McaPdos]; the count is in bits 0-7. */
        for (unsigned i = 0; good && i < 7; ++i) {
            const uint32_t lo = le32(payload + 12 * i), hi = le32(payload + 12 * i + 4);
            uint32_t ma = le32(payload + 12 * i + 8);
            if (!lo && !hi && !ma) {if (!i) break; continue;}
            /* Keep the vendor APDO's cable capability for CP. Standard RDO decoding still caps it at 5 A. */
            const uint32_t cap = m->pump && lo != hi ? 6000u : 5000u;
            if ((m->pdo_clamp || (m->pump && lo != hi)) && ma > cap && ma <= (lo == hi ? 10230u : 6350u)) ma = cap;
            if (lo < 3300 || hi < lo || hi > 21000 || !ma || ma > cap) {
                if (!i) {good = 0; break;}
                odd |= 1u << i;
                continue;
            }
            m->pdo[i][0] = lo; m->pdo[i][1] = hi; m->pdo[i][2] = ma;
            m->pdos = (uint8_t)(i + 1);
        }
        if (odd) m->errors++;
        m->value[field] = good ? (int32_t)(m->pdos | odd << 8) : 0;
        if (good) m->valid |= 1u << field;
        else {m->pdos = 0; m->valid &= ~(1u << field); m->errors++;}
        /* every PD source has a list, its own 5 V at least (W-525) */
        if (m->pdos || !piano_mca_has(m, McaType) || !is_pd(m->value[McaType])) m->no_list = 0;
        else if (m->no_list < 255 && ++m->no_list == PIANO_MCA_NO_LIST) m->events |= McaEvNoList;
    } else {
        const int byte = one_byte(field) || (m->source_reads && field == McaOtgPlugin);
        if (have >= (byte ? 1u : 4u)) {
            m->value[field] = byte ? payload[0] : (int32_t)le32(payload);
            m->valid |= 1u << field;
        } else {
            m->errors++;
            m->valid &= ~(1u << field);
        }
    }
    advance(m);
    /* An explicit owner refresh (pump, source or the due sweep) can still bring the bus read
     * forward at an answer boundary. Raw notifications no longer request a restart here.
     * Leave queued writes ahead of readback and preserve the existing progress bound. */
    if (m->refresh_wanted && !m->queued && m->cursor != NO_CYCLE && m->cursor < McaFields && m->refresh_restarts < 2) {
        m->refresh_wanted = 0;
        m->cursor = 0;
        skip_to_wanted(m);
        m->refresh_restarts++;
    }
    return finish(m) ? McaCycleDone : McaAnswer;
}

const char *piano_mca_status_name(int32_t status)
{
    switch (status) {
    case 1: return "charging";
    case 2: return "discharging";
    case 3: return "not charging";
    case 4: case 5: return "full";
    default: return "unknown";
    }
}

const char *piano_mca_property_name(uint32_t property)
{
    switch (property) {
    case PIANO_MCA_ICL: return "input limit";
    case PIANO_MCA_FCC: return "charge current";
    case PIANO_MCA_CHARGE_ENABLE: return "charge enable";
    case PIANO_MCA_PD_FIXED: return "PD fixed request";
    case PIANO_MCA_PPS: return "PPS request";
    case PIANO_MCA_QC_PULSE: return "QC3 pulse";
    case PIANO_MCA_QC_VOLT: return "QC voltage request";
    case PIANO_MCA_INPUT_SUSPEND: return "input suspend";
    case PIANO_MCA_CP_STATE: return "CP state";
    case PIANO_MCA_OTG_CFG: return "OTG configuration";
    case PIANO_MCA_CID_CFG: return "CID configuration";
    case PIANO_MCA_TERM_VOLT: return "float voltage";
    case PIANO_MCA_TERM_CURRENT: return "termination current";
    case PIANO_MCA_AICL_ENABLE: return "AICL enable";
    case PIANO_MCA_RERUN_AICL: return "AICL rerun";
    case PIANO_MCA_RESTART_AICL: return "AICL restart";
    default: return "property";
    }
}

const char *piano_mca_type_name(int type)
{
    static const char *const names[] = {"unknown", "SDP", "CDP", "DCP", "float", "HVDCP", "HVDCP3", "HVDCP3B", "HVDCP3.5", "Type-C",
                                        "PD", "PD PPS", "PD (verified)", "13", "ACA", "DCP"};
    return type >= 0 && type < (int)(sizeof names / sizeof names[0]) ? names[type] : "other";
}
