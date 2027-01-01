/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The charging policy for piano's charger firmware (Xiaomi's MCA properties, served by the audio DSP; PianoMca.h is the codec), as a
 * pure library: every decision is a function of (the configuration, one snapshot of the charger, the gauges and the port, the
 * policy's own state) -> (the new state, the writes to make, the level of the charging-hold assertion). No I/O, no clock, no
 * allocation, no floating point, nothing from libc: the owner (PianoPower) fills a PianoChargeInput after each charger cycle (and on
 * a notification, at a sleep entry, after a wake), calls piano_charge_decide(), sends the planned writes through its MCA codec in
 * the order given, and reports every answer with piano_charge_ack(). Design, the tables and their sources:
 * docs/drivers/charging-policy.md.
 *
 * The values are Ubuntu's (docs/ubuntu-history/device.md §2.5, kernel.md §2.5); the GPL xiaomi_mca driver was read as a
 * specification only (behaviour and numbers), nothing of it is copied. What the policy covers:
 *   - the input limit and charge current by source type at 5 V, 9 V from a fixed PDO (opt-in), 9 V from a PPS APDO (opt-in), the
 *     charge current derated by temperature (500 mA below 15 degC, -300 mA per degC from 49 degC, raised one step per 30 s);
 *   - the float voltage (opt-in): 4480 mV, 4060 mV from 48 degC until below 46 degC, read back from 0x2007 (2 mV - 3600);
 *   - Preserve Battery Health (opt-in): stop at 80 %, resume at 75 % (the higher pack's charge), the charging-hold assertion while
 *     protected charging runs below the limit, the stop read back (0x2003, and the gauges' current);
 *   - the sleep handover (the source type's 5 V limits, the source back at 5 V, a protected charge stopped for the sleep), the
 *     re-send of everything after a wake or a new charger generation, a re-sync when the firmware loses a source the PMIC still
 *     sees (Ubuntu issue #18), the firmware's own values back on detach (100 mA input), and a stop that never outlives the driver;
 *   - the board thermistors PianoThermal publishes, only ever making charging more conservative: the battery's joins the pack
 *     temperatures; a connector at or above 60 degC holds the input at 100 mA until both read below 50; the charger at or above
 *     85 degC holds it at 500 mA at most until below 75;
 *   - the Type-C Rp current as the 5 V input limit of a source without a PD contract (opt-in, cfg.rp), within the ceiling; with
 *     cfg.ramp reached in steps from the class row (1.5, 2.0, 2.5, 3.0 A, within cfg.rp_cap_ma), each step held, the bus at 4.65 V
 *     or more and the input used up before the next, and one step back with a 60 s cool-down when the bus sags under 4.5 V,
 *     the source goes within 30 s of a step or the firmware refuses one (the firmware's own input-current limiting reads off);
 *   - the charge current of a source whose Type-C current is trusted above its row: the DCP row's (a 1.5 / 3.0 A Rp is a 1.5 / 3 A
 *     source), within the ceiling and the same derating;
 *   - the charging restart (cfg.kick, docs §17): the packs at 0 mA over two gauge readings 20 s apart while the input has current to
 *     spare, below 95 % and the float voltage: 0x2003 = 0, then 1, the charge current sent again, and the next reading
 *     judges it; three per attach at most, two minutes apart (2026-11-12: every native boot stopped charging at about 40 s of
 *     uptime and the firmware, once started, kept the input on and the battery at 0 mA);
 *   - the one-line balance of each report (piano_charge_balance: input, battery, the system by difference);
 *   - the direct-charging (SC8541) battery-current curve of an authenticated original adapter, as a specification for a later
 *     charge-pump driver (piano_charge_cp_ibat_ma; nothing calls it yet).
 * Every write passes piano_charge_write_allowed() before it is planned; the owner's own allowlist must admit the same set
 * (docs/drivers/charging-policy.md §7). */
#ifndef PIANO_CHARGE_POLICY_H
#define PIANO_CHARGE_POLICY_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* The properties the policy writes (the same ids as PianoMca.h; repeated so that this header stands alone). */
#define PIANO_CHG_ENABLE 0x2003u     /* 1 byte: charging enabled (0 only from the battery-health stop, the sleep stop and the restart) */
#define PIANO_CHG_FCC 0x2005u        /* charge current, mA (reads back 0: the acknowledgement is the only confirmation) */
#define PIANO_CHG_AICL_ENABLE 0x2012u
#define PIANO_CHG_RERUN_AICL 0x2013u
#define PIANO_CHG_RESTART_AICL 0x2014u
#define PIANO_CHG_FV 0x2007u         /* float voltage: written in mV, reads 2 x mV - 3600 */
#define PIANO_CHG_ICL 0x2008u        /* input current limit, mA (reads back the requested value, not the one in force) */
#define PIANO_CHG_PPS 0x21017u       /* PPS APDO request: (mV / 20) << 16 | mA / 50 */
#define PIANO_CHG_PD_FIXED 0x21018u  /* fixed PDO request, mV */
#define PIANO_CHG_QC_VOLT 0x2011u    /* HVDCP/QC voltage request, mV */

/* Charger types as the firmware reports them (0x2000c; xiaomi_mca's enum, kernel.md §2.5). */
enum {
    PIANO_CHG_T_UNKNOWN = 0, PIANO_CHG_T_SDP = 1, PIANO_CHG_T_CDP = 2, PIANO_CHG_T_DCP = 3, PIANO_CHG_T_FLOAT = 4,
    PIANO_CHG_T_HVDCP = 5, PIANO_CHG_T_HVDCP3 = 6, PIANO_CHG_T_HVDCP3_B = 7, PIANO_CHG_T_HVDCP3P5 = 8, PIANO_CHG_T_TYPEC = 9,
    PIANO_CHG_T_PD = 10, PIANO_CHG_T_PPS = 11, PIANO_CHG_T_PD_VERIFY = 12, PIANO_CHG_T_OCP = 15,
};

/* What the policy makes of a type. */
enum {
    PIANO_CHG_C_NONE = 0,   /* detached */
    PIANO_CHG_C_SDP,        /* USB 2.0 host port */
    PIANO_CHG_C_CDP,        /* charging host port */
    PIANO_CHG_C_DCP,        /* dedicated charger, and QC (HVDCP 2/3/3B/3.5) held at 5 V */
    PIANO_CHG_C_FLOAT,      /* data lines floating, and OCP (type 15) */
    PIANO_CHG_C_TYPEC,      /* Type-C current (Rp) only */
    PIANO_CHG_C_PD,         /* USB PD */
    PIANO_CHG_C_PD_PPS,     /* PPS (11) or verified (12): the stock "PD_PPS" row */
    PIANO_CHG_C_REFUSED,    /* unknown or reserved (0, 13, 14, 16 and up): no write at all, the firmware's own values */
};

/* The bounds (mA, mV). */
#define PIANO_CHG_ICL_DEFAULT 100u    /* the firmware's power-on input limit; put back on detach */
#define PIANO_CHG_FCC_DEFAULT 500u    /* the fallback charge current; put back on detach */
#define PIANO_CHG_ICL_ABS_MAX 3000u   /* the buck's input at 9 V: a fixed 9 V object names 3 A at most without a 5 A cable (stock 2500; the PMIC's own range is 5000) */
#define PIANO_CHG_PPS_ROW_MA 2500u    /* stock's PPS buck input; above it PIANO_CHG_PPS_BAND_MA of the request stay unused, */
#define PIANO_CHG_PPS_BAND_MA 200u    /* because a PPS source at its limit lowers its voltage */
#define PIANO_CHG_PD_REQUEST_MAX_MA 3000u /* PPS request ceiling, within the selected APDO */
#define PIANO_CHG_FCC_ABS_MAX 3500u   /* stock chg_pps */
#define PIANO_CHG_FCC_HV_MAX 3600u    /* stock MCA_FCC_MAX_MA: the 9 V FCC ceiling under cfg.hv_caps (QC3's row) */
#define PIANO_CHG_FV_COLD 4500u       /* stock cold float: entered while every sensor reads <= 16 degC, left at 18 */
#define PIANO_CHG_RP_ABS_MAX 3000u    /* the Type-C current's 3.0 A at 5 V: no stepped Rp limit goes above (cfg.rp_cap_ma) */
#define PIANO_CHG_RAMP_RETRY_MS 60000u /* a failed step's ceiling expires; the ordinary held-step/VBUS/demand guards still apply */
#define PIANO_CHG_ICL_CAP 1600u       /* the default ceilings: what PianoMca's allowlist takes today (docs §7, stage A) */
#define PIANO_CHG_FCC_CAP 1500u
#define PIANO_CHG_FV_DEFAULT 4400u    /* the firmware's own float voltage (reads 5200) */
#define PIANO_CHG_FV_FULL 4480u       /* stock normal float voltage */
#define PIANO_CHG_FV_HOT 4060u        /* from 48 degC */
/* The buck's float while it charges beside the pump in the fast rows: stock's quickchg single_cp_pmic (X2761-2769; stock adds 40-45
 * to it, which the buck's share, over at 4480 mV per cell, does not need). The buck measures the voltage at its own terminals,
 * which is the cells' plus 14-17 mOhm x the whole battery current: at 7 A and 4480 it tapers from cells at 4350 mV and then ends
 * its share altogether (tablet 1, 2027-01-01 11:33: charger state 4, then 5). The cells' own ceilings are the gauges' as before. */
#define PIANO_CHG_FV_PUMP 4650u
#define PIANO_CHG_PMIC_IDLE_MS 10000u   /* ... idle this long with charging on: stuck, restarted */

typedef struct {
    uint8_t writes;        /* 0: plan nothing (piano-power-write=0); the 5 V decisions are still made, for the log (9 V never) */
    uint8_t hv;            /* 0 5 V only; 1 fixed 9 V; 2 PPS preferred in strict mode (legacy: fixed, then PPS) */
    uint8_t qc3;           /* opt-in HVDCP3 request: 0x2011 = 9000 for types 6/7/8 */
    uint8_t full_charge;   /* the float voltage of the stock tables (piano-power-fv) */
    uint8_t limit;         /* Preserve Battery Health (piano-power-limit, IORegistry) */
    uint8_t stop_pct, resume_pct;
    uint8_t sleep_charge;  /* a demand sleep below the limit: 0 stops charging for the sleep (default), 1 charges on (the limit
                            * is not watched while the system sleeps) */
    uint16_t icl_cap_ma, fcc_cap_ma;   /* the owner's allowlist ceilings (0: the defaults above) */
    uint8_t rp;            /* trust the Type-C Rp current (piano-power-rp): a source without a PD contract that advertises 1.5 A or
                            * 3.0 A gets that as its 5 V input limit, within icl_cap_ma, instead of its class row; not after the
                            * bus sagged under such a limit on this attachment */
    uint8_t ramp;          /* with rp: firmware AICL or a stepped probe in strict mode, steps otherwise (docs §15), within rp_cap_ma;
                            * a sag, a quick loss of the bus or a refusal lowers the ceiling by one step for 60 s, then the guarded steps may retry. 0: the Rp limit at once, within icl_cap_ma,
                            * and a sag ends the trust */
    uint16_t rp_cap_ma;    /* the stepped Rp limit's ceiling (0: icl_cap_ma; at most PIANO_CHG_RP_ABS_MAX); only with ramp */
    uint8_t strict_contract : 1; /* production buck session: current UCSI contract and safety gates required for HV;
                             * hv=0 with rp+ramp also steps fixed5V PD up to the actual RDO current, within rp_cap_ma */
    uint8_t source_max : 1; /* native buck policy uses source AICL and independent battery current ceilings */
    uint8_t mipps_required : 1; /* await the MiPPS outcome, passed or failed, before buck HV and the pump */
    uint8_t admin_stop;    /* explicit administrator inhibit; owner bounds its lease, never a synthetic SOC */
    uint8_t kick;          /* the charging restart (piano-power-kick, docs §17): a charger that keeps the battery at 0 mA with input to
                            * spare gets 0x2003 = 0 and then 1 (at most three times per attach, two minutes apart) */
    /* The Ubuntu port's buck fast-charge set in the strict session (charge/pd1, docs/drivers/charging-policy.md §21), each off by
     * default (the daily 5 V path), each only ever inside the existing contract, barrier, thermal and battery-health gates: */
    uint8_t hv_order;      /* piano-power-hv-order: the source's other 9 V object when the mode's own is missing (mode 1: fixed 9 V
                            * PDO, else a PPS APDO covering 9 V; mode 2: the APDO, else the fixed PDO), as the Ubuntu port orders them */
    uint8_t hv_caps;       /* piano-power-hv-caps: strict 9 V PD/PPS buck uses the source/RDO budget and battery CC/CV.
                            * QC keeps its separate stock rows and FCC/ICL constraint. */
    uint8_t qc;            /* piano-power-qc: QC2/QC3 9 V (0x2011) in the strict session: a firmware type 5-8, a fresh UCSI status
                            * of a connected non-PD sink, the PD session's own gates and barrier; 5 V again (0x2011 = 5000) on any loss */
    uint8_t fv_hot;        /* piano-power-fv-hot: the warm-cell float voltage in the strict session: 4060 mV from 48 degC (the
                            * warmest reading) until below 46, the firmware's 4400 otherwise, and charging held while the higher pack
                            * is within 5 mV of that float (released 150 mV below) */
    uint8_t own_bus;       /* piano-power-own-bus (usb-host.md §6.4, Q17; default 0): while PIANO_CHG_IN_OWN_BUS says the bus is our
                            * own boost's (we source VBUS for a USB device), it is no source: decided as nothing attached */
    uint8_t pump;          /* the SC8541 session may own the source (ChargePumpSession.h): the zero input vote, the buck's share
                            * beside the pump, and AICL started again after the hand-back. A plain charger is decided the same
                            * with or without it. */
    /* charge-parity (20261130): the Ubuntu port v1.6.5's stock current tables (xiaomi_mca.c), off by default: */
    uint8_t stock_table;   /* piano-power-stock-table: the FLOAT/unknown 5 V input row 1000 mA, the JEITA charge-current rows
                            * 880/1768/4520/7232/full/4520 instead of the -300 mA/degC ramp, the battery's hot >= 55 / cold < -9
                            * charging stops (release < 53 / >= -7), and the cold float 4500 mV while every sensor reads <= 16 degC (left at 18) */
    uint8_t hv_parity;     /* piano-power-hv-parity: the non-strict fixed-9 V path asks on the first qualifying pass, without the
                            * 15 s attach wait (xiaomi_mca.c: "re-asks the target on its next observation. There is no separate
                            * 10/60 s cooldown"); the never-mid-authentication check, the settle window, the fallback and the
                            * flip guards are unchanged */
    uint8_t pause;         /* the charge pause (machdep.piano_power_pause, v1.6.5's charge_behaviour inhibit-charge): charging
                            * off through the guarded 0x2003 = 0, the contract and the limits in force stay (the charger
                            * powers the system), the pause survives replug and sleep; release resumes through the policy */
    uint8_t awake;         /* piano-power-awake: the charging hold is attach-based like v1.6.5's wake source: any charger
                            * except an SDP/CDP computer port holds the system awake, charging or pause irrelevant */
} PianoChargeConfig;

static inline int piano_charge_pump(const PianoChargeConfig *c) {return c->strict_contract && c->pump;}
static inline int piano_charge_pd_buck(const PianoChargeConfig *c) {return c->strict_contract && c->hv_caps && c->hv;}
static inline int piano_charge_source_aicl(const PianoChargeConfig *c) {return c->strict_contract && c->source_max && c->rp && c->ramp;}

/* writes on, hv off, float off, limit off (80/75 kept for when it is turned on), sleep stop, the stage A ceilings, no steps, the
 * charging restart on. */
void piano_charge_config_default(PianoChargeConfig *c);
/* Preserve Battery Health: on/off and the thresholds (stop 50..100, resume 40..stop-1; resume 0 = stop - 5). Returns 0, or -1 when
 * the values are refused (the configuration is then unchanged). Stop 100 is the same as off. */
int piano_charge_config_limit(PianoChargeConfig *c, unsigned on, unsigned stop_pct, unsigned resume_pct);
/* Atomic validated configuration; no state reset, so threshold updates keep hysteresis memory. mode: 0=5V, 1=fixed, 2=PPS. */
int piano_charge_config_transaction(PianoChargeConfig *c, unsigned on, unsigned stop_pct, unsigned resume_pct,
                                    unsigned mode, unsigned admin_stop);
/* The native 27.3 ShipChargeLimitData form (private evidence notes): one number, 0 = limit off, non-zero =
 * on at the default 80/75, 50..99 = on at that stop with resume stop-5, anything else 80/75. mode carries the session's HV
 * ordering through (the native form never changes it). Same validated transaction, atomic; -1 refused. */
static inline int piano_charge_config_ship(PianoChargeConfig *c, unsigned raw, unsigned mode)
{
    unsigned stop = 80, resume = 75;
    if (raw >= 50 && raw <= 99) {stop = raw; resume = raw - 5;}
    return piano_charge_config_transaction(c, raw != 0, stop, resume, mode, 0);
}

/* valid bits of PianoChargeInput */
enum {
    PIANO_CHG_IN_BUS = 1u << 0, PIANO_CHG_IN_TYPE = 1u << 1, PIANO_CHG_IN_ICL = 1u << 2, PIANO_CHG_IN_ENABLE = 1u << 3,
    PIANO_CHG_IN_FV = 1u << 4, PIANO_CHG_IN_VERIFY = 1u << 5, PIANO_CHG_IN_TBAT = 1u << 6, PIANO_CHG_IN_PDOS = 1u << 7,
    PIANO_CHG_IN_GAUGES = 1u << 8, PIANO_CHG_IN_TYPEC = 1u << 9,
    /* the board thermistors PianoThermal publishes (package/include/PianoBoardTemps.h): each only with its bit; a missing one is
     * unknown, never cool */
    PIANO_CHG_IN_NTC = 1u << 10, PIANO_CHG_IN_CHGR = 1u << 11, PIANO_CHG_IN_CONN1 = 1u << 12, PIANO_CHG_IN_CONN2 = 1u << 13,
    PIANO_CHG_IN_IBUS = 1u << 14,   /* the firmware's bus current (0x20004): whether the input is used up (the steps) */
    PIANO_CHG_IN_CONTRACT = 1u << 16, PIANO_CHG_IN_SOURCE = 1u << 17,
    PIANO_CHG_IN_AICL = 1u << 15,   /* 0x2029, the input current the firmware holds itself to (it walks to the request, and on the Mac's
                                     * port stopped at 1750-1800 under 2000) */
    PIANO_CHG_IN_NONPD = 1u << 18,  /* a fresh UCSI status of a connected sink whose operation mode is not PD (cfg.qc's evidence) */
    /* charge/mipps2 (MIPPS-RDO.md): a fresh PD sink status whose RDO selects an object the firmware's own position-true source list
     * (0x21011, read this cycle, vSafe5V first) does not hold: a verified MiPPS adapter's vendor object, re-requested by the
     * firmware's PD engine at 5 V. Never a contract (no 9 V, no PPS, no pump); at a 5 V bus the vSafe5V row applies, not 100 mA. */
    PIANO_CHG_IN_PD_UNMAPPED = 1u << 19,
    PIANO_CHG_IN_SKIN = 1u << 20,  /* PianoThermal's virtual skin reading */
    PIANO_CHG_IN_OWN_BUS = 1u << 21,   /* the bus is our own boost's: UCSI's fresh status says we are the provider, or (none fresh) the
                                        * PMIC's Type-C block sees a sink's Rd; never with a source's Rp (ChargeLink.h ownBus) */
    PIANO_CHG_IN_RAW_SOC = 1u << 22, PIANO_CHG_IN_STATUS = 1u << 23, PIANO_CHG_IN_HW_AICL = 1u << 24,
    /* piano-power-pdo-canon: the valid contract decoded against the firmware list's fixed objects in voltage
     * order (ChargeContract.h piano_contract_firmware_canon), not against its slot positions: a fixed object's position is then its
     * rank among the list's fixed objects (piano_charge_listed_object) */
    PIANO_CHG_IN_PDO_CANON = 1u << 25,
    PIANO_CHG_IN_PDO_UCSI = 1u << 26,  /* the active source list came directly from UCSI GET_PDOS */
    PIANO_CHG_IN_PD_STANDARD = 1u << 28, /* failed MiPPS exchange cleaned up on this attach; buck only */
    PIANO_CHG_IN_PD_AUTH = 1u << 27,   /* this attach's MiPPS exchange and charger readbacks agree */
    PIANO_CHG_IN_PERIPHERAL = 1u << 29, /* UCSI: the partner is a device, a hub or a dock. D+/D- carry its USB devices: no QC */
};
enum {PIANO_CHG_SAFE_BOARD = 1u, PIANO_CHG_SAFE_CP_OFF = 2u, PIANO_CHG_SAFE_LPD_DRY = 4u,
      PIANO_CHG_SAFE_DTPT = 8u, PIANO_CHG_SAFE_ALL = 15u};
enum {PIANO_CHG_AWAKE = 0, PIANO_CHG_WILL_SLEEP = 1};

#define PIANO_CHG_NO_TEMP (-32768)

typedef struct {
    uint64_t now_ms;        /* monotonic, ms (it stands still while the system is suspended) */
    uint32_t valid;         /* PIANO_CHG_IN_* */
    uint32_t generation;    /* the charger's generation (PianoMca links): a change means the firmware is on its defaults */
    uint32_t wakes;         /* system wakes so far: a change means everything is sent again */
    uint8_t sleep;          /* PIANO_CHG_WILL_SLEEP while the system goes to sleep (repeat until plan.sleep_ready) */
    /* MiPPS status for diagnostics, and the validated contract's object position (0: none). */
    uint8_t mipps_pending, contract_object;
    uint8_t cp_first;       /* charge/mipps2: the pump starts from this 5 V now: the buck begins no 9 V (Ubuntu: cp first). One begun goes on */
    uint8_t cp_reserve;     /* a pump retry is due: a 9 V taken from the firmware's list goes back to 5 V for it, and no 9 V is asked */
    uint8_t cp_buck_owned;
    uint16_t cp_buck_icl_ma, cp_buck_fcc_ma; /* charge pump's reduced-current request while it owns the source */
    uint16_t cp_buck_fv_mv; /* the float for the buck's share beside it (0: this policy's own) */
    /* the charger firmware (PianoMca's last cycle) */
    int32_t bus_mv;         /* 0x20002 / 1000 */
    int32_t ibus_ma;        /* 0x20004 / 1000 (PIANO_CHG_IN_IBUS; it reads 0 once the firmware considers charging done) */
    uint8_t usb_online, both_full, input_suspended;
    uint16_t raw_soc_bp;    /* capacity-weighted dual-pack SOC (0..10000) */
    int32_t chgr_status, hw_aicl;
    int32_t type;           /* 0x2000c */
    int32_t icl_ma;         /* 0x2008 */
    int32_t enable;         /* 0x2003 */
    int32_t fv_raw;         /* 0x2007, as read (2 x mV - 3600) */
    int32_t verify;         /* 0x21002: non-zero while an adapter authentication runs */
    int32_t tbat_c;         /* 0x202a */
    int32_t aicl_ma;        /* 0x2029 (PIANO_CHG_IN_AICL) */
    uint8_t pdos;           /* 0x21011: {min mV, max mV, max mA}, fixed when min == max */
    uint8_t pps9_object;    /* position of the selected 9 V APDO in the validated source list */
    int16_t t_skin_dc;      /* validated virtual skin temperature in 0.1 degC */
    uint8_t display_dark;   /* the display is known to be dark: stock's skin rows have a column for it (0: lit, or not known) */
    uint32_t pdo[7][3];
    /* the two gauges (PIANO_CHG_IN_GAUGES: both packs read) */
    int32_t soc_max_pct, soc_min_pct;   /* the higher and the lower pack's charge */
    int32_t vbat_max_mv;                /* the higher pack's voltage */
    int32_t t_warm_dc, t_cool_dc;       /* the warmest and coolest pack, 0.1 degC (BatteryHeat.h; PIANO_CHG_NO_TEMP: no sensor is left) */
    int32_t ibat_ma;                    /* both packs, + = charging */
    uint64_t gauge_ms;                  /* when that reading was taken (now_ms's clock; 0: not known, taken as now) */
    /* the charger PMIC's Type-C block (PianoPower's level 1 view): a source's Rp is seen, and the current it advertises (0 none,
     * 500 the default, 1500, 3000; ChargerPmic.h rpMilliamps) */
    uint8_t physical_detach; /* Type-C disconnect or committed UCSI offline */
    uint8_t typec_source;
    uint8_t fixed9_object;  /* position of the fixed 9 V PDO in the validated source list */
    uint32_t rp_ma;
    /* the board thermistors, 0.1 degC: the battery's (joins the pack temperatures), the charger's, the two connectors' */
    uint32_t contact_round;
    uint64_t contact_ms[2];
    int32_t contact_mc[2], board_mc;
    uint8_t board_valid;
    int32_t t_ntc_dc, t_chgr_dc, t_conn1_dc, t_conn2_dc;
    /* Validated UCSI session, distinct from source advertisements and measured draw. */
    uint32_t contract_generation, contract_link_generation, contract_mv, contract_ma;
    uint32_t fixed9_ma, pps9_ma;   /* raw source PDO/APDO budgets at 9V, only with IN_SOURCE */
    uint64_t contract_notify_ms; /* first unresolved notification, monotonic; repeated notifications cannot renew it */
    uint8_t contract_notify_pending;
    uint8_t contract_observing;   /* active bounded UCSI reread after a change; never a failed or quarantined transport */
    uint8_t pps_contract_revoked; /* mode 2 saw a revocation before this decision, even if UCSI has since resolved it */
    uint8_t contract_protocol;    /* 1=fixed, 2=PPS; decoded using the selected raw PDO */
    uint8_t rdo_object;           /* PIANO_CHG_IN_PD_UNMAPPED: the RDO's object position (1-7) */
    uint32_t pd_rdo;              /* the same: the RDO itself */
    uint32_t safety;              /* SAFE_*: valid and safe, not absence of a driver */
    uint32_t faults;              /* nonzero confirmed prohibited state (wet/ISC/SOA), not missing data */
} PianoChargeInput;

/* The rungs reached on stock's two skin ladders (piano_skin_level). */
typedef struct {uint8_t game, normal;} PianoSkinStage;

/* Stock's connector over-heat limits (connector_antiburn): 65 degC, or 60 degC while the board itself is at 50 degC or below, or unread.
 * The third, 4 degC/s from 35 degC, needs two samples: contacts() in ChargePolicy.c, which also holds the trip until below 55 degC. */
static inline int piano_contact_hot(int32_t mc, int board_valid, int32_t board_mc)
{
    return mc >= 65000 || (mc >= 60000 && (!board_valid || board_mc / 1000 <= 50));
}

/* the write slots */
enum {PIANO_CHG_S_ENABLE = 0, PIANO_CHG_S_FCC, PIANO_CHG_S_ICL, PIANO_CHG_S_VOLT, PIANO_CHG_S_FV, PIANO_CHG_S_AICL, PIANO_CHG_S_AICL_RUN,
      PIANO_CHG_S_FIXED_MA, PIANO_CHG_SLOTS};
enum {PIANO_CHG_HV_OFF = 0, PIANO_CHG_HV_ASKED, PIANO_CHG_HV_ON, PIANO_CHG_HV_BLOCKED};

typedef struct {
    uint8_t started;
    uint32_t generation, wakes, decisions;
    /* the source */
    uint8_t attached, sleeping, hold_awake;
    int32_t type;                 /* -1: none yet */
    uint64_t attach_ms;
    /* what the firmware took since its generation / the last wake, confirmed by an acknowledgement (0: nothing) */
    uint32_t icl_set, fcc_set, fv_set;
    uint8_t enable_set;           /* 0, 1, or 0xff: not known */
    uint32_t volt_set_prop, volt_set_value;     /* the last voltage request taken */
    uint32_t volt_want_prop, volt_want_value;   /* the voltage request wanted (0: none) */
    uint8_t touched;              /* bit per slot: written and taken since the generation (restored on detach) */
    uint8_t pending;              /* bit per slot: planned, no answer yet */
    uint64_t pending_ms[PIANO_CHG_SLOTS];
    uint32_t want[PIANO_CHG_SLOTS];       /* the value the tries count for */
    uint8_t tries[PIANO_CHG_SLOTS];       /* refusals of that value in a row */
    uint8_t mismatch[PIANO_CHG_SLOTS];    /* read-backs in a row that disagree with what was taken */
    uint8_t rewrites[PIANO_CHG_SLOTS];    /* writes repeated because the read-back disagreed */
    uint8_t fcc_zone;             /* the coolest reading's charge-current row: 1 + its lower edge (3 or 8 degC), 0 not known yet */
    /* 9 V */
    uint8_t hv, hv_pps, hv_qc, hv_renegs, hv_checks;
    /* the 9 V session in force (or being asked for, or withdrawn) stands on the firmware's source list and the measured bus, not on a
     * decoded request: a PD source whose own request the observer cannot map (strict_list) */
    uint8_t hv_list;
    /* charge/mipps2 ladder: the stage (PIANO_CHG_LAD_*), the source object position the voltage request in force was planned for
     * (0: none; the contract must confirm it), and requests refused because they named no advertised object (saturates) */
    uint8_t ladder, ladder_obj, ladder_refused;
    uint32_t hv_ma;
    uint8_t pps_acked, pps_failed;
    uint8_t pps_buck_refused; /* after a PPS refusal a source's fixed 9 V goes first on this attach */
    uint8_t fixed_ma_asked;   /* the largest current asked of the fixed 9 V object on this attach, in 50 mA, whatever came of it */
    uint16_t hv_cut_ma;       /* a 9 V that sagged above 1600 mA: no more than this is asked and drawn until hv_cut_ms + HV_CUT_MS */
    uint64_t hv_cut_ms;
    uint8_t pd_5v_high, pd_5v_sag, pd_hv_sag;
    uint8_t hv_fails;         /* raised voltages lost or not reached in a row (strict session): the next try's delay follows it */
    uint64_t hv_on_ms, pd_detach_since_ms;
    /* For PPS, the initial plan time, then the plan time of the last acknowledged write. */
    uint64_t hv_asked_ms, hv_retry_ms;
    uint64_t hv_lost_ms, hv_backoff_until_ms;
    /* Preserve Battery Health */
    uint8_t hold, hot, cold, disabled, soc_lost, stop_noted, fw_noted;
    uint64_t soc_lost_ms, off_since_ms;
    uint64_t stop_retry_ms;       /* a stop (0x2003 = 0) given up: when it is asked again (STOP_RETRY_MS later); 0: none */
    uint64_t icl_retry_ms, fcc_retry_ms;   /* a reduction given up, the higher limit still in force: when it is asked again */
    uint8_t charge_ok;
    uint8_t soc_failures, fw_block;
    uint32_t contract_generation, contract_restore_generation;
    uint8_t contract_mode, contract_transition, contract_mode_change, contract_recheck;
    uint8_t contract_notify_seen, voltage_observe_hold;
    uint8_t raising;          /* the last decision began the way to 9 V (the input lowered, no request yet): only the next one goes on with it */
    uint8_t contract_ok, notify_holds;   /* T-14b: the last decision had a valid contract; notification holds in a row */
    uint8_t contract_cls;                /* ... and the class it planned (what a hold shows; 0 none) */
    uint64_t contract_notify_since;
    uint64_t contract_gap_ms;            /* the first decision without the contract a raised fixed 9 V stood on; 0: it stands */
    uint32_t transition_ma;
    uint8_t handover_fault;       /* refusal/timeout is not successful hardware handover */
    /* the float voltage; fv_hold: cfg.fv_hot's hold at the warm float (the higher pack within 5 mV of 4060) */
    uint8_t term_hot, fv_hold, cell_hold, charging_done, recharged;
    uint8_t cold_float;   /* cfg.stock_table: the cold float 4500 mV is in force (every sensor <= 16 degC, left at 18) */
    uint8_t aicl_collapsed, aicl_enabled, restart_aicl, hv_aicl_asked;
    uint32_t aicl_floor, aicl_ran_ma;
    uint64_t aicl_watch_ms;
    /* the firmware losing a source the PMIC still sees (#18) */
    uint8_t wedge_checks, wedge_resyncs, wedge_reported, stale_withdraw;
    uint64_t wedge_since_ms;
    uint32_t events;              /* from the acknowledgements, handed to the next plan */
    /* the Type-C Rp current (cfg.rp): distrusted for the attachment after a sag under it */
    uint8_t rp_distrust;
    uint64_t rp_taken_ms;         /* since when an input limit from the Rp is in force (0: none) */
    /* the stepped Rp limit (cfg.ramp): the step wanted now (0: not stepping), the row it starts from, when the step was taken and
     * the decisions since, when the last step up was planned (a detach within 30 s of it counts against it), the temporary ceiling
     * (0: none), its retry deadline (kept across detach, wake and generation), the last step back and the wait reasons logged */
    uint32_t ramp_ma, ramp_row_ma, ramp_ceiling_ma;
    uint64_t ramp_taken_ms, ramp_step_ms, ramp_retry_ms;
    uint8_t ramp_decisions, ramp_back_why, ramp_waits_shown, ramp_fine;
    uint32_t ramp_back_from_ma;
    int32_t ramp_back_mv;
    /* the firmware's own input limit (0x2029) at this step: the highest it read and when it last rose (the steps take it as the
     * limit to use up once it has settled below the step) */
    uint32_t ramp_aicl_ma;
    uint64_t ramp_aicl_ms;
    /* Board thermistor holds require a fresh release from the sensor that tripped them. */
    uint32_t contact_round;
    uint64_t contact_ms[2];
    int32_t contact_mc[2];
    uint8_t contact_trip;
    PianoSkinStage skin_stage;
    uint8_t ntc_apart;
    /* the charging restart (cfg.kick): the stage (PIANO_CHG_KICK_*), restarts since the attach, when the last began, since when
     * (the gauge reading's time) the packs read 0 mA with everything else in place, when the resume was taken, what judged it */
    uint8_t kick_stage, kick_count, kick_result, recover_5v;
    uint64_t pmic_idle_ms;    /* the charger chip has read idle (0x2001 = 6, 7) since here, in this attachment (0: it has not) */
    uint64_t kick_ms, kick_idle_ms, kick_resumed_ms;
    int32_t kick_ibat_ma;
    /* Why the last raised voltage was given up: PIANO_CHG_FALLBACK_* of the decision that did it, with the charger status and the
     * enable bit it saw (-1 not read). The plan's fallback says READBACK from the next decision on, while 5 V is awaited. */
    uint64_t hv_left_ms;
    uint8_t hv_left_why;
    int8_t hv_left_status, hv_left_enable;
} PianoChargeState;

#define PIANO_CHG_MAX_WRITES 8
typedef struct {uint32_t property, value; uint8_t bytes, slot;} PianoChargeWrite;

/* plan events (for the owner's log) */
enum {
    PIANO_CHG_EV_ATTACH = 1u << 0, PIANO_CHG_EV_DETACH = 1u << 1, PIANO_CHG_EV_TYPE = 1u << 2,
    PIANO_CHG_EV_HV_ASKED = 1u << 3, PIANO_CHG_EV_HV_ON = 1u << 4, PIANO_CHG_EV_HV_BLOCKED = 1u << 5, PIANO_CHG_EV_HV_RETRY = 1u << 6,
    PIANO_CHG_EV_LIMIT_STOP = 1u << 7, PIANO_CHG_EV_LIMIT_RESUME = 1u << 8, PIANO_CHG_EV_HOT = 1u << 9, PIANO_CHG_EV_COLD = 1u << 10,
    PIANO_CHG_EV_SOC_LOST = 1u << 11,      /* repeated gauge failures; a known SOC hold remains */
    PIANO_CHG_EV_STOP_LEAK = 1u << 12,     /* stopped for a minute, 0x2003 reads 0, and the packs still take > 100 mA */
    PIANO_CHG_EV_FW_DISABLED = 1u << 13,   /* 0x2003 reads 0 although the policy never wrote 0: the firmware's own (not overridden) */
    PIANO_CHG_EV_GAVE_UP = 1u << 14,       /* a value refused 3 times in a row: left until the next attach, wake or generation */
    PIANO_CHG_EV_READBACK = 1u << 15,      /* a value taken 3 times but read back otherwise: left alone */
    PIANO_CHG_EV_REFUSED = 1u << 16,       /* a computed write outside piano_charge_write_allowed (a bug): not planned */
    PIANO_CHG_EV_GENERATION = 1u << 17, PIANO_CHG_EV_WAKE = 1u << 18,
    PIANO_CHG_EV_WEDGE_RESYNC = 1u << 19,  /* the firmware sees no source, the PMIC does: everything sent again (#18) */
    PIANO_CHG_EV_WEDGED = 1u << 20,        /* still so after two re-syncs: replug or reboot */
    PIANO_CHG_EV_SLEEP = 1u << 21,         /* the sleep handover began */
    PIANO_CHG_EV_RP_DISTRUST = 1u << 22,   /* the bus sagged below 4.5 V under an input limit from the Rp: the class rows for this
                                            * attachment */
    PIANO_CHG_EV_NTC_APART = 1u << 24,     /* the board's battery thermistor and the packs more than 10 degC apart (the packs count) */
    PIANO_CHG_EV_CONN_HOT = 1u << 25,      /* stock's connector over-heat rule tripped: charging off, input limit 100 mA */
    PIANO_CHG_EV_CONN_COOL = 1u << 26,     /* released: below 55 degC and not rising */
    PIANO_CHG_EV_RAMP_STEP = 1u << 29,     /* the stepped Rp limit goes up one step (plan.ramp_from_ma -> plan.ramp_ma) */
    PIANO_CHG_EV_RAMP_BACK = 1u << 30,     /* one step back, temporary ceiling lowered (plan.ramp_back_*: a sag, a quick detach, a
                                            * refusal) */
};
/* the steps wait for a reason not yet logged at this step (plan.ramp_wait); bit 31, outside the enum (an int's range before C23) */
#define PIANO_CHG_EV_RAMP_WAIT (1u << 31)
/* why the stepped Rp limit does not go up (plan.ramp_wait) */
enum {
    PIANO_CHG_RAMP_OFF = 0,       /* not stepping: no Rp limit above the row, or cfg.ramp off */
    PIANO_CHG_RAMP_WRITING,       /* the step is planned and not taken yet */
    PIANO_CHG_RAMP_HOLDING,       /* taken; held 10 s and two decisions before the next */
    PIANO_CHG_RAMP_BUS_LOW,       /* the bus below 4.65 V (or not read) under this step: no higher */
    PIANO_CHG_RAMP_NO_CURRENT,    /* no bus current reading: whether the input is used up is not known */
    PIANO_CHG_RAMP_NOT_USED,      /* the input is not used up (the system and the battery take less than the step) */
    PIANO_CHG_RAMP_TOP,           /* at the target: the Rp current or cap */
    PIANO_CHG_RAMP_COOLING,       /* failed step's temporary ceiling; retry after 60 s with all the ordinary guards */
};
/* why it went one step back (plan.ramp_back_why) */
enum {PIANO_CHG_BACK_NONE = 0, PIANO_CHG_BACK_SAG, PIANO_CHG_BACK_DETACH, PIANO_CHG_BACK_REFUSED};
/* the charging restart (cfg.kick): its stages, and its events (plan.kick_events; the plan's events word is full) */
enum {PIANO_CHG_KICK_IDLE = 0, PIANO_CHG_KICK_STOPPING, PIANO_CHG_KICK_RESUMING, PIANO_CHG_KICK_WATCHING};
enum {
    PIANO_CHG_KICK_EV_START = 1u << 0,     /* 0x2003 = 0 planned: the packs at 0 mA with input to spare (plan.kick_*) */
    PIANO_CHG_KICK_EV_RESUMED = 1u << 1,   /* 0x2003 = 1 taken again: the charge current is sent again, the next reading judges */
    PIANO_CHG_KICK_EV_CHARGING = 1u << 2,  /* the packs take current after it: charging again */
    PIANO_CHG_KICK_EV_NONE = 1u << 3,      /* they still read 0 mA (or less) */
    PIANO_CHG_KICK_EV_GAVE_UP = 1u << 4,   /* three restarts without charging: none more until the next attach, wake or generation */
    PIANO_CHG_KICK_EV_ABANDONED = 1u << 5, /* a write of the restart not answered within a minute: left to the enable's own rules */
};
enum {PIANO_CHG_OFF_NONE = 0, PIANO_CHG_OFF_LIMIT, PIANO_CHG_OFF_HOT, PIANO_CHG_OFF_COLD, PIANO_CHG_OFF_SLEEP,
      PIANO_CHG_OFF_ADMIN, PIANO_CHG_OFF_STALE, PIANO_CHG_OFF_FAULT, PIANO_CHG_OFF_FIRMWARE,
      PIANO_CHG_OFF_WARM_FV,   /* cfg.fv_hot: 48 degC or more and the higher pack at the 4060 mV warm float */
      PIANO_CHG_OFF_PAUSE, PIANO_CHG_OFF_CELL_FV, PIANO_CHG_OFF_FULL};    /* cfg.pause: the charge pause, the charger powering the system at its contract */
/* where the input limit came from (plan.icl_why) */
enum {PIANO_CHG_ICL_ROW = 0, PIANO_CHG_ICL_RP, PIANO_CHG_ICL_9V, PIANO_CHG_ICL_CONN,
      PIANO_CHG_ICL_CONTRACT_5V};
/* why the stock 4480 mV float is not in force (plan.fv_why, the buck-fast line's fv_why): plan_fv reads its own predicate
 * term by term, in its order, and records the first false one (the diagnostic of 2026-12-08: pad2 at 89 % "not charging" on
 * the firmware's 4400 while every readable term held); or the branch that set the float. NONE: no decision reached the float. */
enum {PIANO_CHG_FV_WHY_NONE = 0,
      PIANO_CHG_FV_WHY_FULL,               /* the stock float is the plan's target */
      PIANO_CHG_FV_WHY_NO_PD_BUCK,         /* not the PD buck profile (cfg.strict_contract, hv_caps, hv) */
      PIANO_CHG_FV_WHY_NO_CHARGE,          /* the plan does not want charging now */
      PIANO_CHG_FV_WHY_NO_BUS,             /* no source on the bus */
      PIANO_CHG_FV_WHY_SLEEPING,
      PIANO_CHG_FV_WHY_GAUGE_STALE, PIANO_CHG_FV_WHY_TEMP_INVALID, PIANO_CHG_FV_WHY_TERM_HOT,
      PIANO_CHG_FV_WHY_FULL_PATH,          /* cfg.full_charge without the strict contract: its own float table */
      PIANO_CHG_FV_WHY_WARM_FLOAT,         /* 4060 from 48 degC */
      PIANO_CHG_FV_WHY_COLD_FLOAT,         /* 4500, the stock cold row */
      PIANO_CHG_FV_WHY_PUMP,               /* 4650, the buck's share beside the pump in the fast rows */
      PIANO_CHG_FV_WHY_COUNT};
const char *piano_charge_fv_why_name(int why);

/* Charging ladder: a standard 5 V contract can advance directly to the buck's 9 V path. MiPPS and the pump start at 5 V. */
enum {
    PIANO_CHG_LAD_NONE = 0,       /* no source */
    PIANO_CHG_LAD_5V = 1,         /* 5 V, no validated contract (class/Rp rows; an unmapped vendor object stays here) */
    PIANO_CHG_LAD_5V_CONTRACT,    /* 5 V on a validated contract whose object the latest 0x21011 list holds */
    PIANO_CHG_LAD_MIPPS,          /* an authentication exchange is running at 5 V */
    PIANO_CHG_LAD_5V_READY,       /* 5 V ready for the pump or a buck 9 V request */
    PIANO_CHG_LAD_9V_ASKED,       /* the 9 V request is out for a listed object, not confirmed yet */
    PIANO_CHG_LAD_9V,             /* 9 V confirmed: contract on the planned object, the bus in 7.6-10 V */
};
/* why a request was refused (plan.ladder_refusal) */
enum {PIANO_CHG_LREF_NONE = 0, PIANO_CHG_LREF_UNLISTED, PIANO_CHG_LREF_ORDER, PIANO_CHG_LREF_OBJECT};
const char *piano_charge_ladder_name(int stage);
/* The position (1-7) of the object of the latest 0x21011 list (position true) a request would name: a fixed object at mv, or an
 * APDO covering mv with at least ma; 0: none advertised (the request must not be sent). */
unsigned piano_charge_listed_object(const PianoChargeInput *in, int pps, uint32_t mv, uint32_t ma);

enum {PIANO_CHG_FALLBACK_NONE = 0, PIANO_CHG_FALLBACK_NO_CONTRACT, PIANO_CHG_FALLBACK_SAFETY,
      PIANO_CHG_FALLBACK_GAUGE, PIANO_CHG_FALLBACK_HEALTH, PIANO_CHG_FALLBACK_MODE,
      PIANO_CHG_FALLBACK_READBACK, PIANO_CHG_FALLBACK_TIMEOUT, PIANO_CHG_FALLBACK_SOURCE, PIANO_CHG_FALLBACK_AUTH};

typedef struct {
    uint8_t fallback;             /* PIANO_CHG_FALLBACK_*; diagnostic, not a successful transition */
    uint8_t transition;           /* reduced-current ACK/readback barrier active */
    uint8_t ladder;               /* charge/mipps2: the ladder stage after this decision (PIANO_CHG_LAD_*) */
    uint8_t ladder_refusal;       /* PIANO_CHG_LREF_*: a request this decision refused (0: none) */
    PianoChargeWrite write[PIANO_CHG_MAX_WRITES];   /* in this order */
    uint8_t writes;
    /* what the policy wants now (for the log and the registry) */
    uint8_t cls, hv, charge, why_off;
    uint32_t icl_ma, fcc_ma, fv_mv, bus_mv;
    uint8_t hold_awake;    /* the charging-hold assertion: no idle sleep while protected charging runs below the limit */
    uint8_t sleep_ready;   /* PIANO_CHG_WILL_SLEEP: the handover is complete (or nothing is to be handed over) */
    uint8_t resync;        /* send the board configuration and read everything again (PianoMca relink), as a rebind did (#18) */
    uint32_t events;
    uint8_t icl_why;       /* PIANO_CHG_ICL_* */
    uint8_t fv_why;        /* PIANO_CHG_FV_WHY_*: why the stock 4480 mV float is not the target (FULL when it is) */
    uint32_t rp_ma;        /* the Rp current the input limit follows (0: not from the Rp) */
    /* the stepped Rp limit (cfg.ramp): the step now (0: not stepping), the step it came from (PIANO_CHG_EV_RAMP_STEP), where it is
     * heading (the source current within the cap and the board holds, before the temporary ceiling), the ceiling (0: none), why it waits,
     * and the last step back (PIANO_CHG_EV_RAMP_BACK: why, from which step, the bus then) */
    uint32_t ramp_ma, ramp_from_ma, ramp_target_ma, ramp_ceiling_ma;
    uint8_t ramp_wait, ramp_back_why;
    uint32_t ramp_back_from_ma;
    int32_t ramp_back_mv;
    uint32_t ramp_used_ma;   /* the limit the input was measured against for the step (the step, or 0x2029 settled below it) */
    /* the charging restart: its events (PIANO_CHG_KICK_EV_*), the stage now, restarts so far, the packs' current that started or judged
     * it, and the input current to spare when it started */
    uint32_t kick_events;
    uint8_t kick_stage, kick_count;
    int32_t kick_ibat_ma, kick_spare_ma;
    uint8_t own_bus;       /* cfg.own_bus and PIANO_CHG_IN_OWN_BUS: this decision took the bus as our own (nothing attached) */
    uint8_t notify_held;   /* T-14b: this decision only held the limits in force through a UCSI notification (no new judgment) */
} PianoChargePlan;

/* Stock's wired thermal level from the virtual skin, on its two scenes: cgame/wgame (thermal-cgame.conf:21-26) and the everyday one
 * (thermal-normal.conf:48-53, a column for the lit and one for the dark display; G102444-57 and G106652-108600 show both). Stock
 * applies either at the same skin temperature, by the application in front, which we do not know: the looser of the two rows is in
 * force, so never one that stock does not use at that temperature. Each ladder keeps its hysteresis, also on a missing sample. */
static inline unsigned piano_skin_level(PianoSkinStage *stage, int valid, int dc, int dark)
{
    static const struct {int16_t trip_dc, clear_dc; uint8_t level;} game[] = {
        {350, 320, 1}, {370, 350, 2}, {390, 370, 8},
        {400, 390, 9}, {440, 420, 12}, {450, 440, 15}
    };
    static const struct {int16_t trip_dc, clear_dc; uint8_t lit, dark;} normal[] = {
        {350, 320, 2, 0}, {360, 350, 3, 1}, {373, 360, 3, 2}, {380, 360, 4, 3}, {390, 380, 5, 3}, {400, 390, 6, 3},
        {410, 390, 7, 3}, {420, 410, 10, 4}, {430, 420, 12, 5}, {440, 430, 12, 12}, {450, 440, 12, 12}
    };
    if (valid) {
        while (stage->game < sizeof game / sizeof game[0] && dc >= game[stage->game].trip_dc) ++stage->game;
        while (stage->game && dc <= game[stage->game - 1].clear_dc) --stage->game;
        while (stage->normal < sizeof normal / sizeof normal[0] && dc >= normal[stage->normal].trip_dc) ++stage->normal;
        while (stage->normal && dc <= normal[stage->normal - 1].clear_dc) --stage->normal;
    }
    const unsigned g = stage->game ? game[stage->game - 1].level : 0;
    const unsigned n = !stage->normal ? 0 : dark ? normal[stage->normal - 1].dark : normal[stage->normal - 1].lit;
    return g < n ? g : n;
}

/* D3828. Level zero withdraws the vote. Divider operation has its own
 * total current column, not the stand-alone buck input vote (G32302). */
static inline void piano_wired_buck(unsigned level, int hv, uint32_t *icl, uint32_t *fcc)
{
    static const uint16_t rows[][3] = {
        {1800,3000,3500}, {1800,3000,3500}, {1800,3000,3500}, {1800,3000,3500},
        {1800,3000,3500}, {1800,3000,3500}, {1800,3000,3500}, {1800,3000,3500},
        {1700,3000,3500}, {1600,3000,3000}, {1400,1250,2500}, {1200,1000,2000},
        {1100,750,1500}, {1100,750,1000}, {1000,750,700}
    };
    if (!level || level > sizeof rows / sizeof rows[0]) return;
    const uint16_t *row = rows[level - 1];
    if (*icl > row[0]) *icl = row[0];
    if (*fcc > row[1 + !!hv]) *fcc = row[1 + !!hv];
}

void piano_charge_init(PianoChargeState *s);
int piano_charge_write_slot(uint32_t property);
int piano_charge_slot(uint32_t property, uint32_t value);   /* the same, and the current-only word of 0x21017 its own slot */
int piano_charge_pps_enabled(const PianoChargeConfig *c);
int piano_charge_pps_due(const PianoChargeState *s, uint64_t now_ms);
int piano_charge_pps_expired(const PianoChargeState *s, uint64_t now_ms);
void piano_charge_decide(const PianoChargeConfig *c, const PianoChargeInput *in, PianoChargeState *s, PianoChargePlan *p);
/* The firmware's answer to a planned write (retcode 0 = taken; the codec's -60 for no answer counts as a refusal). */
void piano_charge_ack(PianoChargeState *s, uint32_t property, uint32_t value, int32_t retcode);
/* The driver stops or the system shuts down: a stop of ours is requested lifted (0x2003 = 1) and the source put back at 5 V; the limits stay
 * as they are (Ubuntu: handing back 100 mA drained a running tablet). Repeat until plan.sleep_ready, as for a sleep. */
void piano_charge_shutdown(const PianoChargeConfig *c, const PianoChargeInput *in, PianoChargeState *s, PianoChargePlan *p);
int piano_charge_write_allowed(const PianoChargeConfig *c, uint32_t property, uint32_t value, uint8_t bytes);

/* The pieces, each a pure function (host-tested). */
int piano_charge_class(int32_t type);
const char *piano_charge_class_name(int cls);
uint32_t piano_charge_icl_5v(int cls, uint32_t pdo5v_ma);    /* pdo5v_ma: 0 when not known */
/* cfg.stock_table (chgalign round 3 item 4): a PD source's 5 V row follows its 5 V PDO up to 3000 mA (xiaomi_mca.c's 5 V
 * input ceiling), not the fixed 1500 stage-A row; cap_ma 1500 is today's behaviour byte-identical. */
#define PIANO_CHG_ICL_5V_STOCK_MAX 3000u
uint32_t piano_charge_icl_5v_cap(int cls, uint32_t pdo5v_ma, uint32_t cap_ma);
/* The 5 V limit with the Type-C current trusted: a class without a PD contract (SDP, CDP, DCP, float, Type-C) whose source
 * advertises 1.5 A or 3.0 A gets min(Rp, cap) when that is above its row (USB Type-C's precedence: a PD contract, then the Type-C
 * current, then BC 1.2, then the default USB power); otherwise the row. */
uint32_t piano_charge_icl_rp(int cls, uint32_t row_ma, uint32_t rp_ma, uint32_t cap_ma);
/* The steps of the stepped Rp limit (1500, 2000, 2500, 3000 mA): the next one above from_ma, at most goal_ma; and the one back from
 * from_ma, at least row_ma (the class row is the first step). */
uint32_t piano_charge_ramp_next(uint32_t from_ma, uint32_t goal_ma);
uint32_t piano_charge_ramp_back(uint32_t from_ma, uint32_t row_ma);
/* The input limit's ceiling of the allowlist: icl_cap_ma, or with rp and ramp the larger rp_cap_ma. */
uint32_t piano_charge_icl_max(const PianoChargeConfig *c);
uint32_t piano_charge_icl_9v(int cls, uint32_t source_ma);   /* 0: no 9 V row for the class */
uint32_t piano_charge_icl_qc3_9v(uint32_t source_ma);        /* HVDCP3 input row, capped at 1600 mA */
/* cfg.qc: a QC type (HVDCP 5, HVDCP3 6, 3B 7, 3.5 8); its 9 V input row (QC2 1200, QC3 1600) and charge row with cfg.hv_caps (QC2
 * 2600, QC3 3600 since charge-parity); 0 for any other type. */
int piano_charge_is_qc(int32_t type);
uint32_t piano_charge_qc_icl_9v(int32_t type);
uint32_t piano_charge_qc_fcc_9v(int32_t type);
/* What the session runs on, for the registry and the log (the charge indicator): PIANO_CHG_PATH_*. */
enum {PIANO_CHG_PATH_NONE = 0, PIANO_CHG_PATH_USB_5V, PIANO_CHG_PATH_PD_5V, PIANO_CHG_PATH_PD_9V, PIANO_CHG_PATH_PPS_9V,
      PIANO_CHG_PATH_QC_9V, PIANO_CHG_PATH_ASKING};
int piano_charge_path(const PianoChargeState *s, const PianoChargePlan *p, const PianoChargeInput *in);
const char *piano_charge_path_name(int path);
uint64_t piano_charge_wedge_deadline(const PianoChargeInput *in, const PianoChargeState *s);
uint32_t piano_charge_fcc_full(int cls, int hv_on);
uint32_t piano_charge_fcc_thermal(uint32_t full, int t_valid, int32_t t_c);
/* cfg.stock_table's charge-current rows (xiaomi_mca.c xiaomi_mca_jeita_ma, read as a specification): tbat < 3 degC -> 880 mA,
 * < 8 -> 1768, < 13 -> 4520, < 18 -> 7232, through 48 -> full, from 48 -> 4520; without a temperature the current stands. */
uint32_t piano_charge_fcc_jeita(uint32_t full, int t_valid, int32_t t_c);
/* The lowest current among the PDOs and APDOs whose range covers 5 V, 0 when none. */
uint32_t piano_charge_pdo_5v_ma(const uint32_t pdo[][3], unsigned n);
/* A fixed 9 V PDO's current (>= 100 mA), else with allow_pps the largest APDO current covering 9 V (>= 500, capped at 3000) and
 * *pps = 1; 0 when the source offers no 9 V. */
uint32_t piano_charge_pdo_9v_ma(const uint32_t pdo[][3], unsigned n, int allow_pps, int *pps);
uint32_t piano_charge_pps_word(uint32_t mv, uint32_t ma);
/* 0x21017 for a plain PD source, the current alone (docs/drivers/charging-policy.md 33.2): the firmware first looks for a fixed object of
 * the word's voltage and caps that object at 1600 mA, then requests the word's current at the voltage in force. 20 mV is no object. */
static inline uint32_t piano_charge_fixed_ma_word(uint32_t ma) {return 1u << 16 | ma / 50;}
static inline uint32_t piano_charge_fixed_ma(uint32_t word) {return word >> 16 == 1 ? (word & 0xffffu) * 50 : 0;}   /* 0: another word */
int piano_charge_is_qc3(int32_t type);
/* The float voltage target; *term_hot is the hysteresis (no temperature counts as hot). */
uint32_t piano_charge_fv_target(uint8_t *term_hot, int t_valid, int32_t t_warm_c);
/* X3703-3709,4202-4203. The same integer percentage weights apply
 * to raw basis points for recharge and gauge percentages at entry. */
static inline unsigned piano_charge_weighted_soc(unsigned a, unsigned b, unsigned full_a, unsigned full_b)
{
    const unsigned weight = full_a + full_b ? full_a * 100 / (full_a + full_b) : 0;
    return (a * weight + b * (100 - weight) + 50) / 100;
}
static inline int32_t piano_charge_fv_raw(uint32_t mv) {return 2 * (int32_t)mv - 3600;}
/* The battery-health hysteresis: 1 = stopped. */
int piano_charge_soc_hold(int hold, int32_t soc_pct, unsigned stop_pct, unsigned resume_pct);
/* The limit the steps measure the input against: the step, or the firmware's own limit (0x2029) once it has settled below the step
 * (aicl_ma its highest reading at this step, settled: it has not risen for 15 s); 0 aicl_ma: the step. */
uint32_t piano_charge_used_limit(uint32_t step_ma, uint32_t aicl_ma, int settled);

/* The balance of one report (docs §17.4): the input's power from the firmware's bus reading, the battery's from the gauges, the
 * system's by difference at 90 % conversion (an estimate: the charger's efficiency is not read), and what they say together. */
enum {
    PIANO_CHG_BAL_UNKNOWN = 0,   /* no battery reading */
    PIANO_CHG_BAL_ON_BATTERY,    /* no input (no bus reading above 4 V): the battery carries the system */
    PIANO_CHG_BAL_CHARGING,      /* the packs take 50 mA or more */
    PIANO_CHG_BAL_SPARE,         /* the packs within 50 mA of 0 and the input 150 mA or more below its limit: the charger does not
                                  * charge (2026-11-12: every native boot after about 40 s) */
    PIANO_CHG_BAL_USED_UP,       /* the packs within 50 mA of 0, the input at its limit: the system takes it all */
    PIANO_CHG_BAL_DRAINING,      /* the packs give 50 mA or more while the input runs: the system takes more than the input */
};
typedef struct {
    uint8_t input_valid;       /* a bus reading (0x20002, 0x20004) */
    int32_t bus_mv, ibus_ma;
    int32_t limit_ma;          /* the limit the input is held to (the request, or 0x2029 when lower); 0: not known */
    uint8_t battery_valid;     /* both packs read */
    int32_t vbat_mv, ibat_ma;  /* the packs' voltage and their summed current, + = charging */
} PianoChargeBalanceIn;
typedef struct {int32_t in_mw, bat_mw, sys_mw, spare_ma; uint8_t verdict;} PianoChargeBalance;
void piano_charge_balance(const PianoChargeBalanceIn *in, PianoChargeBalance *out);
const char *piano_charge_balance_name(int verdict);

/* Combined battery-current envelope for the SC8541 session. It applies the selected voltage and temperature rows,
 * the combined current cap, and twice the source current within the 67 W power limit. Zero means charging through
 * the direct path is unavailable. See docs/drivers/charging-android-parity.md for the stock profile. */
typedef struct {
    uint64_t now_ms;
    uint8_t t_valid, soc_valid, running, ffc_eligible, done;
    int32_t vbat_max_mv, vbat_min_mv;   /* the higher and the lower pack */
    int32_t t_cool_c, t_warm_c;
    int32_t soc_max_pct;
    int32_t cell_ma_max;                /* the larger pack current, absolute */
    int32_t ibat_ma;                    /* combined gauge current, for taper steps */
    uint32_t apdo_ma, vbus_mv;          /* the APDO's current; the PPS voltage asked */
} PianoChargeCpInput;
typedef struct {uint8_t profile, stage, ffc, warm, done;} PianoChargeCpState;
int32_t piano_charge_cp_cv(const PianoChargeCpState *s, int *last);
enum {PIANO_CHG_CP_NORMAL = 0, PIANO_CHG_CP_FFC, PIANO_CHG_CP_COLD, PIANO_CHG_CP_COOL, PIANO_CHG_CP_WARM};
void piano_charge_cp_select_profile(const PianoChargeCpInput *in, PianoChargeCpState *s);
uint32_t piano_charge_cp_ibat_ma(const PianoChargeCpInput *in, PianoChargeCpState *s);

#ifdef __cplusplus
}
#endif
#endif
