/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Copyright (c) 2026, UniXNU contributors. All rights reserved. */
/*
 * A model of the Xiaomi Pad 8 Pro around osfmk/arm64/piano_pm.c, for a host (macOS on Apple silicon). The kernel file is compiled as
 * it is (test-piano-suspend.py) and linked here; piano_s2idle_enter() is what runs. Its register windows are pages nobody may touch:
 * each load and store faults and is answered by the model of the block behind it (the PMIC arbiter and its peripherals, the PDC,
 * TLMM pins, the IPCC, the APPS RSC, the GIC distributor and redistributors). Its SMCs trap and are answered as PSCI. Time is the model's 19.2 MHz
 * counter and moves only with accesses, delays and idle states, so every run is the same.
 *
 * What the model takes for granted (from Linux's drivers and the donor's device runs, not from this tablet): once the system state
 * is entered with the sleep set taking CX away, the CPU's timer, the GIC and TLMM's latches are off, and only the PDC wakes the SoC.
 * One CPU by default; the scenarios of k27 0228 have all eight (other_*): each runs the kernel's own park thread, one at a time, and
 * the PSCI firmware grants the system state only while every other CPU is in a state that allows it. All data here is synthetic.
 */
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/ucontext.h>
#include <unistd.h>

#define FRQ             19200000ull
#define US(n)           ((n) * FRQ / 1000000)
#define MS(n)           ((n) * FRQ / 1000)
#define SEC(n)          ((n) * FRQ)

int piano_s2idle_enter(void (*quiesce)(void), void (*active)(void));
const char *piano_s2idle_reason_name(int reason);
int piano_s2idle_cancel(const char *who, const char *why);
void piano_s2idle_cancel_window(bool fresh, bool lid_sleep);
void piano_sleep_system_up(void (*request)(void));
bool piano_s2idle_take_wake_utc(unsigned long *secs, unsigned int *usecs);
int piano_sleep_sched_set(uint32_t kind, uint64_t value);
int piano_sleep_max_next_set(int seconds);
uint32_t piano_sleep_sched_last_kind(void);
size_t piano_rpmh_tcs_format(char *buf, size_t len);
size_t piano_sleep_format(char *buf, size_t len);
void piano_cpuidle_start(void);
void piano_cpuidle_enter(cpu_data_t *cdp);
int piano_cpuidle_set_level(int level);
int piano_cpuidle_latency_hold(uint32_t max_exit_us);
void piano_cpuidle_latency_release(int handle);
bool piano_emergency_on_battery(void);
void host_startup_piano_cpuidle_init(void);
void host_startup_piano_sleep_init(void);
void host_startup_piano_llcc_init(void);   /* k27 0204: the slices at early boot, before the idle and sleep starts */
#ifdef PIANO_NO_RPMH     /* a kernel before the RPMh transport (its votes are the drivers' own) */
#define HAVE_RPMH false
#define piano_rpmh_write(state, addr, data) (-1)
#else
#define HAVE_RPMH true
#include "Sm8750Rpmh.h"
struct piano_rpmh_cmd { uint32_t addr, data, wait; };
extern uint32_t sm8750_rpmh_drv2_owner;
kern_return_t piano_rpmh_write(uint32_t state, uint32_t addr, uint32_t data);
kern_return_t piano_rpmh_write_batch(uint32_t state, const struct piano_rpmh_cmd *cmds, uint32_t count);
uint32_t piano_rpmh_active_word_locked(uint32_t addr, uint32_t own);
kern_return_t piano_rpmh_proxy_arc(uint32_t addr, uint32_t level);
kern_return_t piano_rpmh_proxy_arc_vote(uint32_t voter, uint32_t addr, uint32_t level);
void piano_rpmh_record_active_locked(const struct piano_rpmh_cmd *cmds, uint32_t count);
#endif

/* ---- the test's own output ---- */

static int failures, checks;
static const char *scenario;

static void
check(bool ok, const char *what)
{
	checks++;
	if (!ok) {
		failures++;
		printf("FAIL %s: %s\n", scenario, what);
	}
}

static void __attribute__((noreturn))
broken(const char *what, uint64_t v)
{
	printf("FAIL %s: %s (%#llx)\n", scenario, what, v);
	fflush(stdout);
	_exit(1);
}

/* What happened, in order: one letter per kind of step, runs of the same one once. */
static char trace_text[256];
static unsigned trace_n;

static void
trace(char step)
{
	if (trace_n < sizeof(trace_text) - 1 && (trace_n == 0 || trace_text[trace_n - 1] != step)) {
		trace_text[trace_n++] = step;
	}
}

static bool
in_order(const char *steps)
{
	const char *p = trace_text;
	for (; *steps; steps++) {
		p = strchr(p, *steps);
		if (p == NULL) {
			return false;
		}
		p++;
	}
	return true;
}

/* ---- time and what is going to happen ---- */

static uint64_t now = SEC(100);
struct event { uint64_t at; void (*fn)(uint64_t arg); uint64_t arg; };
static struct event events[64];
static unsigned nevents;
static uint64_t suspend_began, wdt_pinged, wdt_longest;
enum { WDT_GUARD = 2, WDT_SLEEP = 4 };           /* piano_guard_policy.h's holders */
static uint32_t wdt_held;                       /* WDT_* */
static bool suspended;
static uint64_t collapsed_ticks, ss3_ticks;
static bool collapsed;

static void pmic_time(void);
static void lines_changed(void);

static void
at(uint64_t when, void (*fn)(uint64_t), uint64_t arg)
{
	for (unsigned i = 0; nevents == 64; i++) {      /* full: the place of one that is over */
		if (i == 64) {
			broken("too many events", 0);
		}
		if (events[i].fn == NULL) {
			events[i] = (struct event){ when, fn, arg };
			return;
		}
	}
	events[nevents++] = (struct event){ when, fn, arg };
}

static uint64_t rtc_next(void);

static uint64_t
next_event(void)
{
	uint64_t t = rtc_next();
	for (unsigned i = 0; i < nevents; i++) {
		if (events[i].fn != NULL && events[i].at < t) {
			t = events[i].at;
		}
	}
	return t;
}

static unsigned patience = 600;         /* seconds of one suspend after which a test calls it lost */

static void
go_to(uint64_t t)
{
	while (now < t) {
		uint64_t n = next_event();
		if (n > t) {
			n = t;
		}
		if (n > now) {
			if (collapsed) {
				collapsed_ticks += n - now;
			}
			now = n;
		}
		if (suspended && wdt_held && now - wdt_pinged > SEC(32)) {
			broken("the watchdog bit: no feed for 32 s of the suspend, seconds in", (now - suspend_began) / FRQ);
		}
		if (suspended && now - suspend_began > SEC(patience)) {
			broken("nothing woke it, seconds in", (now - suspend_began) / FRQ);
		}
		for (unsigned i = 0; i < nevents; i++) {
			if (events[i].fn != NULL && events[i].at <= now) {
				void (*fn)(uint64_t) = events[i].fn;
				events[i].fn = NULL;
				fn(events[i].arg);
			}
		}
		pmic_time();
	}
}

/* ---- the GIC, and the CPU's timer ---- */

static uint32_t gicd_enable[32], gicd_edge_pending[32];
static uint32_t gicr_waker[MAX_CPUS];       /* k27 0209: each redistributor's GICR_WAKER */
static bool level_line[1024];
static uint64_t cntv_cval;
static uint32_t cntv_ctl, igrpen1 = 1;
static uint32_t active_intid;           /* acknowledged and not ended; 0 none */
static uint32_t swallowed_ends;

static bool
vtimer_due(void)
{
	return (cntv_ctl & 3) == 1 && now >= cntv_cval;
}

static bool
line_pending(uint32_t id)
{
	return (gicd_enable[id / 32] >> (id % 32) & 1) && ((gicd_edge_pending[id / 32] >> (id % 32) & 1) || level_line[id]);
}

static uint32_t
gic_pending(void)
{
	if (vtimer_due()) {
		return 27;
	}
	for (uint32_t id = 32; id < 1020; id++) {
		if (line_pending(id)) {
			return id;
		}
	}
	return 1023;
}

static void
edge(uint32_t intid)
{
	gicd_edge_pending[intid / 32] |= 1u << (intid % 32);
}

/* ---- the PMICs behind the SPMI arbiter ---- */

struct periph {
	uint32_t ppid, apid, owner;     /* the arbiter's channel and the EE that owns it */
	bool     irq_owner;             /* the APID map's bit 24 */
	uint8_t  reg[256];
	uint8_t  latched, enabled, line;
	uint32_t pic_status;
	bool     acc_enable;
	uint32_t rdata[2], wdata[2], obs[2];
	unsigned writes;
};
enum { P_PON, P_RTC, P_ALARM, P_SDAM, P_GPIO6, P_CHARGER, P_USBIN, P_TYPEC, P_USBIN_DSP, P_N };
static struct periph per[P_N] = {
	[P_PON] = { .ppid = 0x013, .apid = 9, .irq_owner = true },
	[P_RTC] = { .ppid = 0x061, .apid = 40, .owner = 4 },
	[P_ALARM] = { .ppid = 0x062, .apid = 41, .irq_owner = true },
	[P_SDAM] = { .ppid = 0x071, .apid = 50 },
	[P_GPIO6] = { .ppid = 0x18d, .apid = 77, .irq_owner = true },
	[P_CHARGER] = { .ppid = 0x722, .apid = 698, .irq_owner = true },
	[P_USBIN] = { .ppid = 0x729, .apid = 705, .irq_owner = true },
	[P_TYPEC] = { .ppid = 0x72b, .apid = 707, .irq_owner = true },
	[P_USBIN_DSP] = { .ppid = 0x729, .apid = 0, .owner = 3 },    /* a scenario gives it an APID */
};
#define APIDS           760
static uint64_t rtc_phase;              /* the counter's ticks into the RTC's current second at time 0 */
static uint32_t rtc_base = 0x00012000;
static unsigned rtc_tear_in;            /* the read of the count that is torn, 1 the next one; 0 none */
static unsigned rtc_torn_reads, alarms_fired;
static unsigned alarm_late_in;          /* the alarm whose second goes by while it is written, 1 the next one; 0 none */
static uint32_t alarm_done_at;
static bool dsp_rings;                  /* the DSP rings the APPS when its USBIN interrupt fires */
static unsigned ipcc_pending;
static bool spmi_bus_noise;             /* the arbiter's line asserts for transactions alone */
static unsigned noise_seen;

static uint32_t
rtc_count(void)
{
	return rtc_base + (uint32_t)((now + rtc_phase) / FRQ);
}

static bool
alarm_on(void)
{
	return (per[P_ALARM].reg[0x46] & 0x80) != 0;
}

static uint32_t
alarm_at(void)
{
	const uint8_t *r = &per[P_ALARM].reg[0x40];
	return (uint32_t)r[0] | (uint32_t)r[1] << 8 | (uint32_t)r[2] << 16 | (uint32_t)r[3] << 24;
}

static uint64_t
rtc_next(void)
{
	if (!alarm_on() || (int32_t)(alarm_at() - rtc_count()) <= 0) {
		return UINT64_MAX;
	}
	return (uint64_t)(alarm_at() - rtc_base) * FRQ - rtc_phase;
}

static void
spmi_line(void)
{
	bool on = spmi_bus_noise;
	for (unsigned i = 0; i < P_N; i++) {
		on |= per[i].acc_enable && per[i].pic_status != 0;
	}
	level_line[778] = on;
}

/* The interrupt line of BIT of a peripheral goes to ON: an edge its type selects is latched and sent on once, if enabled. */
static void
periph_line(struct periph *p, uint8_t bit, bool on)
{
	const bool was = (p->line & bit) != 0;
	p->line = on ? p->line | bit : p->line & ~bit;
	p->reg[0x10] = p->line;
	if (was == on || (p->enabled & bit) == 0 || (p->latched & bit) != 0 || ((on ? p->reg[0x12] : p->reg[0x13]) & bit) == 0) {
		return;
	}
	p->latched |= bit;
	if (p->owner == 0 && p->irq_owner) {
		p->pic_status |= bit;
	} else if (p->owner == 3 && dsp_rings) {
		ipcc_pending++;
		p->latched = 0;         /* the DSP serves it */
	}
	spmi_line();
	lines_changed();
}

static void
pmic_time(void)
{
	if (alarm_on() && rtc_count() == alarm_at() && alarm_done_at != alarm_at()) {
		alarm_done_at = alarm_at();
		alarms_fired++;
		periph_line(&per[P_ALARM], 2, true);
		periph_line(&per[P_ALARM], 2, false);
	}
}

static struct periph *
by_apid(uint32_t apid)
{
	for (unsigned i = 0; i < P_N; i++) {
		if (per[i].apid == apid && (i != P_USBIN_DSP || apid != 0)) {
			return &per[i];
		}
	}
	return NULL;
}

static uint8_t
periph_read(struct periph *p, uint8_t reg)
{
	if (p->ppid == 0x061 && reg >= 0x48 && reg < 0x4c) {
		return (uint8_t)(rtc_count() >> (8 * (reg - 0x48)));
	}
	return reg == 0x15 || reg == 0x16 ? p->enabled : reg == 0x18 ? p->latched : p->reg[reg];
}

static void
periph_write(struct periph *p, uint8_t reg, uint8_t v)
{
	p->writes++;
	switch (reg) {
	case 0x14: p->latched &= ~v; break;
	case 0x15: p->enabled |= v; break;
	case 0x16: p->enabled &= ~v; break;
	case 0x10: broken("a write to INT_RT_STS", p->ppid);
	default: p->reg[reg] = v; break;
	}
	if (p == &per[P_ALARM] && reg == 0x43 && alarm_late_in != 0 && --alarm_late_in == 0) {
		go_to((uint64_t)(alarm_at() - rtc_base) * FRQ - rtc_phase + MS(1));
		alarm_done_at = alarm_at();     /* the worse of the two: a second that has begun does not ring any more */
	}
}

static void
spmi_read_cmd(uint32_t apid, uint32_t cmd, uint32_t out[2])
{
	struct periph *p = by_apid(apid);
	const uint8_t reg = (uint8_t)(cmd >> 4);
	const unsigned n = (cmd & 7) + 1;
	uint8_t b[8] = { 0 };
	for (unsigned i = 0; i < n; i++) {
		b[i] = p != NULL ? periph_read(p, (uint8_t)(reg + i)) : 0;
	}
	if (p == &per[P_RTC] && reg == 0x48 && n == 4 && rtc_tear_in != 0 && --rtc_tear_in == 0) {
		/* the low byte from before the carry, the others from after it */
		const uint32_t c = rtc_count();
		if ((c & 0xff) == 0xff) {
			rtc_torn_reads++;
			b[1] = (uint8_t)((c + 1) >> 8);
			go_to((uint64_t)(c + 1 - rtc_base) * FRQ - rtc_phase);
		}
	}
	memcpy(out, b, 8);
	if (spmi_bus_noise) {
		noise_seen++;
	}
}

static uint32_t
spmi_chnl(uint32_t apid, uint32_t off, bool store, uint32_t v)
{
	struct periph *p = by_apid(apid);
	if (p == NULL || p->owner != 0) {
		broken("a channel this EE does not own was touched, APID", apid);
	}
	if (store) {
		switch (off) {
		case 0x00:
			if (v >> 27 != 0) {
				broken("a command other than a write on an owned channel", v);
			}
			for (unsigned i = 0; i <= (v & 7); i++) {
				periph_write(p, (uint8_t)((v >> 4) + i), (uint8_t)(p->wdata[i / 4] >> (8 * (i & 3))));
			}
			break;
		case 0x10: p->wdata[0] = v; break;
		case 0x14: p->wdata[1] = v; break;
		case 0x100: p->acc_enable = v & 1; break;
		case 0x108: p->pic_status &= ~v; break;
		default: broken("a store at an arbiter channel's offset", off);
		}
		spmi_line();
		return 0;
	}
	switch (off) {
	case 0x08: return 1;
	case 0x100: return p->acc_enable;
	case 0x104: return p->pic_status;
	default: broken("a load at an arbiter channel's offset", off);
	}
}

/* ---- TLMM's pins and the PDC ---- */

struct pin { uint32_t gpio, pdc, intid; uint32_t level, cfg, status, wakes; };
static struct pin hall = { .gpio = 80, .pdc = 122, .intid = 665, .level = 1, .cfg = 0x3dd },
    kbd = { .gpio = 95, .pdc = 128, .intid = 671, .level = 0, .cfg = 0x0d6 },
    bt = { .gpio = 27, .pdc = 84, .intid = 592, .level = 1, .cfg = 0x0c0 };     /* k27 0238: UART14's RX, idle high */
static uint32_t pdc_cfg[192], spi_cfg[25];
static unsigned pdc_wakes;

static bool
pdc_on(uint32_t pdc)
{
	return (pdc_cfg[pdc] & 8) != 0;
}

static void
pin_set(struct pin *p, uint32_t level)
{
	if (p->level == level) {
		return;
	}
	p->level = level;
	const uint32_t det = p->cfg >> 2 & 3;
	if (!collapsed && (p->cfg & 0x10) != 0 && ((det & 1 && level) || (det & 2 && !level))) {
		p->status = 1;
	}
	const uint32_t type = pdc_cfg[p->pdc] & 7;
	if (pdc_on(p->pdc) && (pdc_cfg[p->pdc] & 0x10) == 0 && (type == 7 || (type == 6 && level) || (type == 2 && !level))) {
		edge(p->intid);
	}
	lines_changed();
}

/* The firmware's level bits for these two pins make their SPI follow the pin (Ubuntu's early wakes on this tablet). */
static void
lines_changed(void)
{
	struct pin *const pins[3] = { &hall, &kbd, &bt };
	for (int i = 0; i < 3; i++) {
		const uint32_t spi = pins[i]->intid - 32;
		level_line[pins[i]->intid] = (spi_cfg[spi / 32] >> (spi % 32) & 1) != 0 && pins[i]->level != 0;
	}
	level_line[261] = ipcc_pending != 0;
	spmi_line();
}

static uint32_t
pdc_access(uint32_t off, bool store, uint32_t v)
{
	if (off == 0x1000) {
		return 0x00030200;
	}
	if (off < 0x110 || off >= 0x110 + 4 * 192) {
		broken("a PDC register", off);
	}
	const uint32_t n = (off - 0x110) / 4;
	if (store) {
		const uint32_t was = pdc_cfg[n];
		pdc_cfg[n] = v;
		trace((v & 8) ? 'P' : 'p');
		if (((was ^ v) & 7) != 0 && (v & 8) != 0) {     /* the phantom of a type change (qcom_pdc_gic_set_type) */
			if (n == hall.pdc) {
				edge(hall.intid);
			} else if (n == kbd.pdc) {
				edge(kbd.intid);
			} else if (n == bt.pdc) {
				edge(bt.intid);
			}
		}
		return 0;
	}
	return pdc_cfg[n];
}

/* ---- the APPS RSC's DRV2, the LLCC, the AOP's counters ---- */

static uint32_t rsc[0x4000 / 4];
#define TCS(t, r)       ((0xd00 + 672 * (t) + (r)) / 4)
#define CMD(t, c, r)    ((0xd00 + 672 * (t) + 24 * (c) + (r)) / 4)
#define ARC_CX          0x30000u
#define ARC_MX          0x30010u
#define ARC_XO          0x30020u
#define ARC_MMCX        0x30030u
#define BCM_MC0         0x50000u
#define BCM_SH0         0x50010u
#define BCM_SN0         0x50020u
#define VRM_LDO         0x40100u
static uint32_t aop_cx_active;           /* what the AOP last took from us */
static uint32_t aop_mx_active;
static unsigned active_sent;
static bool defer_active;
static uint32_t *stats;
static uint32_t soccp = 0x8;
/* A test's readback fault: the armed write to CMD_ENABLE of RSC_LAG_TCS reads the old word for 1000 reads (a sync write timeout). */
static int rsc_lag_tcs = -1;
static uint32_t rsc_lag_value, rsc_lag_old, rsc_lag_off;
static unsigned rsc_lag_reads;
static bool rsc_lag_nonzero;
static bool cmddb_map_fail, cmddb_bad_magic;
static int spi_mask_fail_intid = -1;
static bool cpu_idle3;

static void
rsc_complete(uint32_t t)
{
	for (uint32_t c = 0; c < 16; c++) {
		if (rsc[TCS(t, 0x2c)] >> c & 1) {
			active_sent++;
			if (rsc[CMD(t, c, 0x38)] == ARC_CX) {
				aop_cx_active = rsc[CMD(t, c, 0x3c)];
			} else if (rsc[CMD(t, c, 0x38)] == ARC_MX) {
				aop_mx_active = rsc[CMD(t, c, 0x3c)];
			}
		}
	}
	rsc[TCS(t, 0x28)] = 1;
	rsc[(0xd00 + 4) / 4] |= 1u << t;
}

static void
rsc_store(uint32_t off, uint32_t v)
{
	const uint32_t old = rsc[off / 4];
	rsc[off / 4] = v;
	if (rsc_lag_tcs >= 0 && off == TCS((uint32_t)rsc_lag_tcs, 0x2c) * 4u &&
	    (rsc_lag_nonzero ? v != 0u : v == rsc_lag_value)) {
		rsc_lag_old = old;
		rsc_lag_off = off;
		rsc_lag_reads = 1000;
		rsc_lag_tcs = -1;
	}
	for (uint32_t t = 0; t < 7; t++) {
		if (off / 4 == TCS(t, 0x24) && (v & (1u << 24)) != 0) {
			if (t > 2) {
				broken("a SLEEP or WAKE TCS was triggered", t);
			}
			if (defer_active) {
				rsc[TCS(t, 0x28)] = 0;
			} else {
				rsc_complete(t);
			}
		}
		if (off / 4 == TCS(t, 0x2c) && t > 2) {
			trace(t < 5 ? (v ? 'S' : 's') : (v ? 'W' : 'w'));
		}
	}
	if (off == 0xd00 + 8) {
		rsc[(0xd00 + 4) / 4] &= ~v;
	}
}

/* The value the RSC would send at the CPU subsystem's power-down (SLEEP) or wake, UINT32_MAX when the set does not name ADDR. */
static uint32_t
set_value(bool wake, uint32_t addr)
{
	for (uint32_t t = wake ? 5 : 3; t < (wake ? 7u : 5u); t++) {
		for (uint32_t c = 0; c < 16; c++) {
			if ((rsc[TCS(t, 0x2c)] >> c & 1) && rsc[CMD(t, c, 0x38)] == addr) {
				return rsc[CMD(t, c, 0x3c)];
			}
		}
	}
	return UINT32_MAX;
}

/* ---- the windows and the faults behind them ---- */

struct window { uint64_t pa; size_t size; uintptr_t va; };
static struct window windows[64];
static unsigned nwindows;

/* The LLCC as k27 0204's piano_llcc_slices.h reads and writes it: one bank, the broadcast-OR window (0x26800000, 0x68000 bytes),
 * which the 0064 island reading (TRP_ATTR0/1 of ISLAND1 at 0x41300) is part of, and bank 0's words from 0x24864000 (the bank count). */
static uint32_t llcc_or[0x68000 / 4];
static uint32_t llcc_b0[0x4000 / 4];

static void
llcc_reset(void)
{
	memset(llcc_or, 0, sizeof llcc_or);
	memset(llcc_b0, 0, sizeof llcc_b0);
	llcc_or[0x64000 / 4] = 0x06000000u;        /* HW_INFO: LLCC v6 */
	llcc_or[0x6400c / 4] = 1u << 28;           /* COMMON_STATUS0: one bank */
	llcc_or[0x41300 / 4] = 0x7fffffffu;        /* ISLAND1 TRP_ATTR0/1 as the boot chain leaves them: reserved */
	llcc_b0[0x0c / 4] = 1u << 28;
	for (unsigned s = 0; s < 32; s++) {
		llcc_or[s * 0x1000 / 4 + 1] = 1u << 1; /* each slice's status: INACTIVE */
	}
}

static uint32_t
llcc_access(uint64_t pa, bool store, uint32_t v)
{
	if (pa >= 0x24864000 && pa < 0x24868000) {
		const uint32_t i = (uint32_t)(pa - 0x24864000) / 4;
		if (store) {
			llcc_b0[i] = v;
		}
		return llcc_b0[i];
	}
	const uint32_t off = (uint32_t)(pa - 0x26800000), i = off / 4;
	if (store) {
		const uint32_t before = llcc_or[i];
		llcc_or[i] = v;
		if (off < 32 * 0x1000 && off % 0x1000 == 0 && before == 3 && v == 2) {      /* the trigger's falling edge: active */
			llcc_or[i + 1] = 1u << 0 | 1u << 4;                                      /* ACTIVE | COMPLETE */
		}
		if (off < 32 * 0x1000 && off % 0x1000 == 8 && v == 1) {
			llcc_or[i - 1] &= ~(1u << 4);                                            /* clear the completion */
		}
	}
	return llcc_or[i];
}

static uint32_t disp_ahb = 1, mdss_gdsc;        /* the display: its AHB clock runs, its power domain is off */
static uint32_t gcc_up_off, gcc_up_val;         /* a GCC register a scenario leaves on (PCIe0's collapse votes are set otherwise) */

static uint32_t
mmio(uint64_t pa, bool store, uint32_t v)
{
	go_to(now + 4);
	if (pa >= 0x0C400000 && pa < 0x0C403000) {
		const uint32_t off = (uint32_t)(pa - 0x0C400000);
		if (off == 0) {
			return 0x70000000;
		}
		if (off == 4) {
			return APIDS;
		}
		const struct periph *p = off >= 0x2000 ? by_apid((off - 0x2000) / 4) : NULL;
		return p != NULL ? p->ppid << 8 | (p->irq_owner ? 1u << 24 : 0) : 0;
	}
	if (pa >= 0x0C42D000 && pa < 0x0C42E000) {
		const struct periph *p = by_apid((uint32_t)(pa - 0x0C42D000) / 4);
		return p != NULL ? p->owner : 7;
	}
	if (pa >= 0x0C440000 && pa < 0x0C448000) {
		static uint32_t rdata[1024][2];
		const uint32_t apid = (uint32_t)(pa - 0x0C440000) / 0x20, off = pa & 0x1f;
		if (store && off == 0) {
			spmi_read_cmd(apid, v, rdata[apid]);
			return 0;
		}
		return off == 8 ? 1 : off == 0x18 ? rdata[apid][0] : off == 0x1c ? rdata[apid][1] : 0;
	}
	if (pa >= 0x0C4C0000 && pa < 0x0C4C1000) {
		uint32_t w = 0;
		for (unsigned i = 0; i < P_N; i++) {
			if (per[i].acc_enable && per[i].pic_status != 0 && per[i].apid / 32 == (pa & 0xfff) / 4) {
				w |= 1u << (per[i].apid % 32);
			}
		}
		return w;
	}
	if (pa >= 0x0C500000 && pa < 0x0C900000) {
		return spmi_chnl((uint32_t)(pa - 0x0C500000) / 0x1000, pa & 0xfff, store, v);
	}
	if (pa >= 0x0B220000 && pa < 0x0B230000) {
		return pdc_access((uint32_t)(pa - 0x0B220000), store, v);
	}
	if (pa >= 0x164400f0 && pa < 0x16440154) {
		uint32_t *r = &spi_cfg[(pa - 0x164400f0) / 4];
		if (store) {
			*r = v;
			lines_changed();
		}
		return *r;
	}
	if (pa >= 0x16000000 && pa < 0x16001000) {
		const uint32_t off = pa & 0xfff, w = (off & 0x7f) / 4;
		if (off == 0) {
			return 0x52;        /* GICD_CTLR.DS set (k27 0209): the redistributors are ours to sleep */
		}
		if (off >= 0x100 && off < 0x180) {
			gicd_enable[w] |= store ? v : 0;
		} else if (off >= 0x180 && off < 0x200) {
			gicd_enable[w] &= store ? ~v : ~0u;
		} else if (off >= 0x280 && off < 0x300) {
			gicd_edge_pending[w] &= store ? ~v : ~0u;
		} else {
			broken("a GICD register", off);
		}
		return gicd_enable[w];
	}
	if (pa >= 0x16080000 && pa < 0x16080000 + MAX_CPUS * 0x40000ULL) {     /* k27 0209: the redistributors */
		const uint32_t frame = (uint32_t)((pa - 0x16080000) / 0x40000), off = pa & 0xfff;
		if (off == 0x0c) {                                              /* GICR_TYPER: the affinity of 0196's CPUs */
			return frame < 6 ? frame << 8 : 0x10000u + ((frame - 6) << 8);
		}
		if (off == 0x14) {                                              /* GICR_WAKER: ChildrenAsleep follows at once */
			if (store) {
				const uint32_t ps = v & 1u << 1;
				gicr_waker[frame] = (v & ~(3u << 1)) | ps | (ps ? 1u << 2 : 0u);
			}
			return gicr_waker[frame];
		}
		broken("a GICR register", off);
	}
	if ((pa & ~0xfffull) == 0x0F150000 || (pa & ~0xfffull) == 0x0F15f000 || (pa & ~0xfffull) == 0x0F11b000) {
		struct pin *p = (pa & ~0xfffull) == 0x0F150000 ? &hall : (pa & ~0xfffull) == 0x0F15f000 ? &kbd : &bt;
		uint32_t *const r[4] = { NULL, &p->level, &p->cfg, &p->status };
		const uint32_t i = (pa & 0xfff) / 4;
		if (i == 0 || i > 3 || (store && i < 2)) {
			broken("a TLMM register", pa);
		}
		if (store) {
			*r[i] = i == 3 ? p->status & v : v;
		}
		return *r[i];
	}
	if (pa >= 0x00406000 && pa < 0x00407000) {
		if (store) {
			if ((pa & 0xfff) != 0x1c || ipcc_pending == 0) {
				broken("an IPCC store", pa);
			}
			ipcc_pending--;
			lines_changed();
			return 0;
		}
		return ipcc_pending != 0 ? 0x30000 + ipcc_pending : 0xffffffffu;
	}
	if (pa >= 0x16520000 && pa < 0x16530000) {
		const uint32_t off = (uint32_t)(pa - 0x16520000);
		if (off >= sizeof(rsc)) {
			broken("a DRV2 register", off);
		}
		if (store) {
			rsc_store(off, v);
		} else if (rsc_lag_reads != 0 && off == rsc_lag_off) {
			rsc_lag_reads--;
			return rsc_lag_old;
		}
		return rsc[off / 4];
	}
	if (pa >= 0x24864000 && pa < 0x24868000) {
		return llcc_access(pa, store, v);
	}
	if (pa >= 0x26800000 && pa < 0x26868000) {
		return llcc_access(pa, store, v);
	}
	if (pa == 0x01FDA000) {
		return soccp;
	}
	if (pa == 0x00127004) {
		return disp_ahb;
	}
	if (pa >= 0x0AF08000 && pa < 0x0AF0D000) {
		if (store || (disp_ahb & 1u << 31) != 0) {
			broken("a DISPCC access while its AHB clock is off, or a store", pa);
		}
		const uint32_t off = (uint32_t)(pa - 0x0AF08000);
		return off == 0x1000 ? mdss_gdsc : off == 0x4000 ? 1 : 0x80000000;      /* the display's own RSC is in reset */
	}
	if (pa >= 0x00139000 && pa < 0x00178000) {      /* k27 0228: the GCC, each device's clocks as its driver left them */
		if (store) {
			broken("a store to the GCC", pa);
		}
		const uint32_t off = (uint32_t)(pa - 0x00100000);
		return off == gcc_up_off ? gcc_up_val : off == 0x5214c ? 0x5 : 0;
	}
	broken(store ? "a store nobody modelled" : "a load nobody modelled", pa);
}

static void
on_fault(int sig, siginfo_t *info, void *context)
{
	ucontext_t *uc = context;
	uint64_t *x = uc->uc_mcontext->__ss.__x;
	const uint64_t pc = uc->uc_mcontext->__ss.__pc;
	const uint32_t insn = *(const uint32_t *)pc;
	if (sig == SIGILL) {
		if (insn != 0xd4000003) {
			broken("an illegal instruction", insn);
		}
		extern uint64_t host_smc(uint64_t, uint64_t);
		x[0] = host_smc(x[0], x[1]);
		uc->uc_mcontext->__ss.__pc = pc + 4;
		return;
	}
	const uintptr_t va = (uintptr_t)info->si_addr;
	const struct window *w = NULL;
	for (unsigned i = 0; i < nwindows; i++) {
		if (va >= windows[i].va && va < windows[i].va + windows[i].size) {
			w = &windows[i];
		}
	}
	if (w == NULL) {
		broken("an access outside every window, pc", pc);
	}
	bool load;
	if ((insn & 0xffc00000) == 0xb9400000 || (insn & 0xffe00c00) == 0xb8600800 || (insn & 0xffe00c00) == 0xb8400000) {
		load = true;
	} else if ((insn & 0xffc00000) == 0xb9000000 || (insn & 0xffe00c00) == 0xb8200800 || (insn & 0xffe00c00) == 0xb8000000) {
		load = false;
	} else if ((insn & 0xffa00400) == 0xb8000400) {         /* pre- or post-indexed, a load with bit 22 */
		load = (insn & 0x00400000) != 0;
		const unsigned rn = insn >> 5 & 31;
		if (rn < 29) {
			x[rn] += (uint64_t)((int64_t)((uint64_t)(insn >> 12 & 0x1ff) << 55) >> 55);
		} else {
			broken("a base register this decoder does not know", insn);
		}
	} else {
		broken("a register access that is no 32-bit load or store", insn);
	}
	const unsigned rt = insn & 31;
	if (rt == 29 || rt == 30) {
		broken("a data register this decoder does not know", insn);
	}
	const uint32_t v = mmio(w->pa + (va - w->va), !load, load || rt == 31 ? 0 : (uint32_t)x[rt]);
	if (load && rt != 31) {
		x[rt] = v;
	}
	uc->uc_mcontext->__ss.__pc = pc + 4;
}

/* ---- the other CPUs (k27 0228): a host thread each, and one baton, so that exactly one runs ---- */

static _Thread_local int me;                    /* this host thread's CPU */
static unsigned ncpus = 1;
static pthread_mutex_t baton_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t baton_cond[MAX_CPUS];
static int baton;
static struct other {
	pthread_t thread;
	void     (*fn)(void *, wait_result_t);
	void     *arg;
	bool     started, waiting, ipi;
	uint32_t state;                         /* 0 running, 1 WFI, else the power_state of its CPU_SUSPEND */
	uint32_t ctl, group;
	uint64_t cval;
	unsigned suspends, suspends_early;      /* its CPU_SUSPENDs; of these before the first sleep */
} other[MAX_CPUS];
static int lost_cpu;                            /* never comes back from its first CPU_SUSPEND */
static bool lost_boot_cpu;
static int late_cpu, threadless_cpu;            /* gets to no thread before LATE_UNTIL; its park thread cannot be made */
static uint64_t late_until;
static int stuck_cpu;                           /* from the event on it does not come back from a CPU_SUSPEND */
static unsigned first_at_once;                  /* the most CPUs in their first CPU_SUSPEND at a time */
static const char *expect_panic;                /* this panic is what the scenario is for, and it leaves this in the record's flags */
static uint8_t expect_mask, expect_flags;

static void
give(int cpu)
{
	pthread_mutex_lock(&baton_lock);
	baton = cpu;
	pthread_cond_signal(&baton_cond[cpu]);
	while (baton != me) {
		pthread_cond_wait(&baton_cond[me], &baton_lock);
	}
	pthread_mutex_unlock(&baton_lock);
}

static bool
other_timer_due(const struct other *o)
{
	return (o->ctl & 3) == 1 && now >= o->cval;
}

/* On the boot CPU, wherever its code waits: every other CPU that has something to do runs until it waits. */
static void
others_run(void)
{
	static bool running;
	if (me != 0 || running) {
		return;
	}
	running = true;
	for (unsigned cpu = 1; cpu < ncpus; cpu++) {
		const struct other *const o = &other[cpu];
		if ((int)cpu == late_cpu && now < late_until) {
			continue;
		}
		if (o->started && !o->waiting && (o->state == 0 || o->ipi || other_timer_due(o))) {
			give((int)cpu);
		}
	}
	running = false;
}

/* A CPU of the others idles in STATE until its timer or an IPI. */
static void
other_idle(uint32_t state)
{
	struct other *const o = &other[me];
	o->state = state;
	if (state != 1 && ++o->suspends == 1 && me == lost_cpu) {
		for (;;) {
			o->ipi = false;
			o->ctl = 0;
			give(0);
		}
	}
	o->suspends_early += state != 1 && ss3_ticks == 0 && !suspended;
	unsigned in = 0;
	for (unsigned cpu = 1; cpu < ncpus; cpu++) {
		in += other[cpu].state > 1;
	}
	if (!suspended && in > first_at_once) {
		first_at_once = in;
	}
	while (!o->ipi && !other_timer_due(o)) {
		give(0);
	}
	while (me == stuck_cpu) {
		o->ipi = false;
		o->ctl = 0;
		give(0);
	}
	o->state = 0;
}

static void *
other_main(void *arg)
{
	me = (int)(uintptr_t)arg;
	pthread_mutex_lock(&baton_lock);
	while (baton != me) {
		pthread_cond_wait(&baton_cond[me], &baton_lock);
	}
	pthread_mutex_unlock(&baton_lock);
	other[me].fn(other[me].arg, 0);
	return NULL;
}

/* PSCI, OS-initiated: the system state needs every other CPU in CPU_SUSPEND, and the other cluster's own state asked for. */
static bool
others_allow_system(void)
{
	bool cluster = ncpus <= 6;
	for (unsigned cpu = 1; cpu < ncpus; cpu++) {
		if (other[cpu].state < 2) {
			return false;
		}
		cluster |= cpu >= 6 && other[cpu].state == 0x01000054;
	}
	return cluster;
}

/* ---- the CPU: idle states, registers, PSCI ---- */

static unsigned ss3_entries, denials, idles, cl5_entries, boot_cpu_suspends;
static uint32_t mmcx_wake;
static bool deny_ss3;

/* Until an interrupt this state can be woken by; the SoC collapses in ss3 when the sleep set takes our CX vote away. */
static void
idle(bool system)
{
	if (active_intid != 0) {
		broken("idle with an interrupt acknowledged and not ended: nothing can wake this CPU", active_intid);
	}
	if (suspended && ++idles > 2000 * (patience / 600)) {
		broken("a storm: idle returned 2000 times in 600 s, seconds in", (now - suspend_began) / FRQ);
	}
	if (system) {
		ss3_entries++;
		collapsed = set_value(false, ARC_CX) == 0 && gic_pending() == 1023;
		if (collapsed) {
			aop_cx_active = 0;
			trace('C');
			stats[(0x48 + 32) / 4 + 1]++;
		}
	}
	const uint64_t from = now;
	while (true) {
		if (collapsed ? (line_pending(778) && pdc_on(1)) || (line_pending(665) && pdc_on(122)) ||
		    (line_pending(671) && pdc_on(128)) || (line_pending(592) && pdc_on(84)) || line_pending(261) : gic_pending() != 1023) {
			break;
		}
		uint64_t t = next_event();
		if (!collapsed && (cntv_ctl & 3) == 1 && cntv_cval < t) {
			t = cntv_cval;
		}
		if (suspended && wdt_held && wdt_pinged + SEC(32) + 1 < t) {
			t = wdt_pinged + SEC(32) + 1;
		}
		if (t == UINT64_MAX) {
			broken("asleep for good: nothing is armed that can wake this state, seconds in", (now - suspend_began) / FRQ);
		}
		go_to(t > now ? t : now + 1);
	}
	if (system) {
		ss3_ticks += now - from;
	}
	if (collapsed) {
		trace('c');
		collapsed = false;
		uint64_t down;
		memcpy(&down, &stats[(0x48 + 32) / 4 + 6], sizeof(down));
		down += now - from;
		memcpy(&stats[(0x48 + 32) / 4 + 6], &down, sizeof(down));
		if (set_value(true, ARC_CX) == UINT32_MAX) {
			broken("the wake set does not bring CX back", 0);
		}
		aop_cx_active = set_value(true, ARC_CX);
		mmcx_wake = set_value(true, ARC_MMCX);
		pdc_wakes++;
	}
	go_to(now + US(system ? 100 : 20));
}

uint64_t
host_smc(uint64_t fn, uint64_t a1)
{
	switch (fn) {
	case 0x84000000: return 0x10001;
	case 0x8400000A: return a1 == 0xC4000001 ? 3 : a1 == 0xC400000E ? (uint64_t)-1 : 0;
	case 0x8400000F: return 0;
	case 0xC4000001:
		if (me != 0) {
			other_idle((uint32_t)a1);
			return 0;
		}
		if (a1 == 0x0200c354 && (deny_ss3 || !others_allow_system())) {
			denials++;
			return (uint64_t)-3;
		}
		boot_cpu_suspends++;
		while (lost_boot_cpu) {
			go_to(now + US(50));
			others_run();
		}
		cl5_entries += a1 == 0x01000054;
		idle(a1 == 0x0200c354);
		return 0;
	default: broken("an SMC nobody modelled", fn);
	}
}

void
host_wfi(void)
{
	if (me != 0) {
		other_idle(1);
		return;
	}
	idle(false);
}

uint64_t
host_rsr(const char *reg)
{
	if (strcmp(reg, "CNTVCT_EL0") == 0) {
		go_to(now + 1);
		others_run();
		return now;
	}
	if (strcmp(reg, "CNTFRQ_EL0") == 0) {
		return FRQ;
	}
	if (me != 0) {
		struct other *const o = &other[me];
		const uint32_t id = o->ipi ? 1008 + (uint32_t)me : other_timer_due(o) ? 27 : 1023;
		if (strcmp(reg, "CNTV_CTL_EL0") == 0) {
			return o->ctl;
		}
		if (strcmp(reg, "ISR_EL1") == 0) {
			return id != 1023 ? 0x80 : 0;
		}
		if (strcmp(reg, "S3_0_C12_C12_7") == 0) {
			return o->group;
		}
		if (strcmp(reg, "S3_0_C12_C12_0") == 0) {
			o->ipi = id == 27 && o->ipi;
			return id;
		}
		broken(reg, (uint64_t)me);
	}
	if (strcmp(reg, "CNTV_CTL_EL0") == 0) {
		return cntv_ctl;
	}
	if (strcmp(reg, "ISR_EL1") == 0) {
		return gic_pending() != 1023 ? 0x80 : 0;
	}
	if (strcmp(reg, "S3_0_C12_C12_7") == 0) {               /* ICC_IGRPEN1_EL1 */
		return igrpen1;
	}
	if (strcmp(reg, "S3_0_C12_C12_2") == 0) {               /* ICC_HPPIR1_EL1 */
		return gic_pending();
	}
	if (strcmp(reg, "S3_0_C12_C12_0") == 0) {               /* ICC_IAR1_EL1 */
		const uint32_t id = gic_pending();
		if (id != 1023) {
			if (active_intid != 0) {
				broken("a second interrupt acknowledged before the first was ended", id);
			}
			active_intid = id;
			gicd_edge_pending[id / 32] &= ~(1u << (id % 32));
		}
		return id;
	}
	broken(reg, 0);
}

void
host_wsr(const char *reg, uint64_t v)
{
	if (me != 0) {
		struct other *const o = &other[me];
		if (strcmp(reg, "CNTV_CTL_EL0") == 0) {
			o->ctl = (uint32_t)v;
		} else if (strcmp(reg, "CNTV_TVAL_EL0") == 0) {
			o->cval = now + (uint32_t)v;
		} else if (strcmp(reg, "S3_0_C12_C12_7") == 0) {
			o->group = (uint32_t)v;
		} else if (strcmp(reg, "S3_0_C12_C12_1") != 0) {
			broken(reg, v);
		}
		return;
	}
	if (strcmp(reg, "CNTV_CTL_EL0") == 0) {
		cntv_ctl = (uint32_t)v;
	} else if (strcmp(reg, "CNTV_TVAL_EL0") == 0) {
		cntv_cval = now + (uint32_t)v;
		if ((int32_t)v < 0) {
			broken("a timer in the past: TVAL is a signed 32-bit value", v);
		}
	} else if (strcmp(reg, "S3_0_C12_C12_7") == 0) {        /* ICC_IGRPEN1_EL1: k27 0209's group on/off */
		igrpen1 = (uint32_t)v;
	} else if (strcmp(reg, "S3_0_C12_C12_1") == 0) {        /* ICC_EOIR1_EL1 */
		if (active_intid != v) {
			broken("an end for an interrupt that is not active", v);
		}
		active_intid = 0;
		if (level_line[v] && (v == 778 || v == 261) && !spmi_bus_noise) {
			swallowed_ends++;       /* ended while its line was still up: it comes again */
		}
	} else {
		broken(reg, v);
	}
}

/* ---- XNU ---- */

cpu_data_t host_cpu[MAX_CPUS] = { [0] = { .cpu_flags = 0x5000, .cpu_cluster_type = CLUSTER_TYPE_E } };
static struct processor processors[MAX_CPUS] = { { PROCESSOR_IDLE }, { PROCESSOR_IDLE }, { PROCESSOR_IDLE }, { PROCESSOR_IDLE },
	{ PROCESSOR_IDLE }, { PROCESSOR_IDLE }, { PROCESSOR_IDLE }, { PROCESSOR_IDLE } };
processor_t master_processor = &processors[0];
uint64_t rtclock_base_abstime;
uint32_t ml_psci_conduit = 2;                   /* SMC */
char LowResetVectorBase[4];
struct { volatile uint32_t owner, depth; volatile uint64_t holder; volatile uint32_t c[8]; volatile uint64_t w; } piano_spmi_words;
static ml_topology_cpu_t topo_cpu[MAX_CPUS] = { { 0, 0, 0, CLUSTER_TYPE_E } };
static ml_topology_info_t topo = { 1, topo_cpu };
static struct host_call calls[8];
static struct { thread_call_t call; uint64_t at; } timed[8];
static unsigned ncalls;
static bool interrupts = true;
static struct { const char *name; uint32_t value; } args[16];
static unsigned nargs;

cpu_data_t *getCpuDatap(void) { return &host_cpu[me]; }
cpu_data_t *cpu_datap(int cpu) { return cpu >= 0 && cpu < (int)ncpus ? &host_cpu[cpu] : NULL; }
int cpu_number(void) { return me; }
processor_t cpu_to_processor(int cpu) { return cpu >= 0 && cpu < (int)ncpus ? &processors[cpu] : PROCESSOR_NULL; }
processor_t current_processor(void) { return &processors[me]; }

int
cpu_signal(cpu_data_t *t, unsigned s, void *a, void *b)
{
	(void)s; (void)a; (void)b;
	if (t != NULL && t->cpu_number != 0) {
		other[t->cpu_number].ipi = true;
	}
	return 0;
}
void cpu_idle_exit(boolean_t r) { (void)r; abort(); }
const ml_topology_info_t *ml_get_topology_info(void) { return &topo; }
int ml_get_boot_cpu_number(void) { return 0; }
static int prime_boot_cpu;                      /* 6: the one CPU has the first prime core's affinity and redistributor */
int ml_get_max_cpu_number(void) { return (int)ncpus - 1 + prime_boot_cpu; }
uint64_t ml_get_hwclock(void) { return now; }
void ml_set_decrementer(uint32_t v) { (void)v; }
uint64_t ml_static_vtop(vm_offset_t va) { return va; }
uint64_t mach_absolute_time(void) { return now + rtclock_base_abstime; }
void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *a) { *a = (uint64_t)((__uint128_t)ns * FRQ / NSEC_PER_SEC); }
void absolutetime_to_nanoseconds(uint64_t a, uint64_t *ns) { *ns = (uint64_t)((__uint128_t)a * NSEC_PER_SEC / FRQ); }
void clock_interval_to_deadline(uint32_t n, uint64_t scale, uint64_t *d) { uint64_t a; nanoseconds_to_absolutetime(n * scale, &a); *d = mach_absolute_time() + a; }
void commpage_update_timebase(void) {}
void timer_resync_deadlines(void) {}
void ClearIdlePop(boolean_t b) { (void)b; }
void disable_preemption(void) {}
void enable_preemption(void) {}
void abandon_preemption_disable_measurement(void) {}
processor_t thread_bind(processor_t p) { (void)p; return PROCESSOR_NULL; }
thread_t current_thread(void) { return THREAD_NULL; }
int assert_wait(event_t e, int h) { (void)e; (void)h; other[me].waiting = true; return 0; }
int clear_wait(thread_t t, int r) { (void)t; (void)r; other[me].waiting = false; return 0; }

wait_result_t
thread_block(void *c)
{
	(void)c;
	if (me == 0) {
		others_run();
	}
	while (me != 0 && other[me].waiting) {
		give(0);
	}
	return 0;
}

int
thread_wakeup(event_t e)
{
	(void)e;
	for (unsigned cpu = 1; cpu < ncpus; cpu++) {
		other[cpu].waiting = false;
	}
	return 0;
}

/* The park threads (the only ones this kernel file starts), where the scenario has the other CPUs. */
kern_return_t
kernel_thread_start_priority(void (*f)(void *, wait_result_t), void *a, int p, thread_t *t)
{
	(void)p;
	const int cpu = (int)(uintptr_t)a;
	if (ncpus == 1 || cpu == threadless_cpu) {
		return KERN_FAILURE;
	}
	other[cpu].fn = f;
	other[cpu].arg = a;
	other[cpu].group = 1;
	if (pthread_create(&other[cpu].thread, NULL, other_main, (void *)(uintptr_t)cpu) != 0) {
		broken("pthread_create", (uint64_t)cpu);
	}
	other[cpu].started = true;
	*t = (thread_t)(void *)&other[cpu];
	return KERN_SUCCESS;
}
void thread_set_thread_name(thread_t t, const char *n) { (void)t; (void)n; }

#define UTC0    1767400000ull
void
clock_get_calendar_microtime(clock_sec_t *s, clock_usec_t *us)
{
	*s = UTC0 + mach_absolute_time() / FRQ;
	*us = (unsigned)(mach_absolute_time() % FRQ * 1000000 / FRQ);
}

static int secure_call_in = -1;          /* a driver begins a secure call (PianoScmLock) while this CPU is in its first CPU_SUSPEND */
static bool secure_call_early;           /* and was let into it although the CPU was still there */
static uint32_t *holder;                 /* a lock word whose holder sleeps, and runs again only on a CPU that takes interrupts */

void
delay(int us)
{
	go_to(now + US((uint64_t)us));
	if (me == 0 && secure_call_in >= 0 && other[secure_call_in].state > 1) {
		const int cpu = secure_call_in;
		secure_call_in = -1;
		const int handle = piano_cpuidle_latency_hold(1);
		secure_call_early = other[cpu].state > 1;
		piano_cpuidle_latency_release(handle);
	}
	if (holder != NULL && interrupts) {
		*holder = 0;
		holder = NULL;
	}
	others_run();
	if (me != 0) {
		give(0);
	}
}

boolean_t
ml_set_interrupts_enabled(boolean_t on)
{
	if (me != 0) {
		static bool others_masked[MAX_CPUS];    /* a thread starts with interrupts on */
		const bool before_it = !others_masked[me];
		others_masked[me] = !on;
		if (on) {
			other[me].ipi = false;          /* taken */
		}
		return before_it;
	}
	const bool was = interrupts;
	interrupts = on;
	return was;
}

void
panic(const char *fmt, ...)
{
	if (expect_panic != NULL && strstr(fmt, expect_panic) != NULL) {
		check((per[P_SDAM].reg[0x6f] & expect_mask) == expect_flags, "the PMIC's record says it to the next boot");
		check(expect_mask != 0x90 || per[P_SDAM].reg[0x48] == 0x01, "and that boot is the installed system's, not ABL fastboot");
		printf("%s %s: %d checks, %d failed; the panic it is for\n", failures ? "FAILED" : "ok", scenario, checks, failures);
		fflush(stdout);
		_exit(failures != 0);
	}
	broken(fmt, 0);
}

bool
PE_parse_boot_argn(const char *name, void *value, int size)
{
	for (unsigned i = 0; i < nargs; i++) {
		if (strcmp(args[i].name, name) == 0 && size == 4) {
			memcpy(value, &args[i].value, 4);
			return true;
		}
	}
	return false;
}

thread_call_t
thread_call_allocate_with_options(thread_call_func_t fn, void *p, int pri, int options)
{
	(void)p; (void)pri; (void)options;
	calls[ncalls].fn = fn;
	return &calls[ncalls++];
}

int
thread_call_enter_delayed(thread_call_t c, uint64_t deadline)
{
	timed[c - calls].call = c;
	timed[c - calls].at = deadline;
	return 0;
}

boolean_t
thread_call_cancel_wait(thread_call_t c)
{
	const boolean_t pending = timed[c - calls].call != NULL;
	check(interrupts, "a thread call is waited for with interrupts on");
	timed[c - calls].call = NULL;
	return pending;
}

static void
e_thread_calls(uint64_t arg)
{
	(void)arg;
	for (unsigned i = 0; i < ncalls; i++) {
		if (timed[i].call != NULL && mach_absolute_time() >= timed[i].at) {
			thread_call_t c = timed[i].call;
			timed[i].call = NULL;
			c->fn(NULL, NULL);
		}
	}
}

/* The awake system for a while: its thread calls run when they are due. */
static void
awake(uint64_t ticks)
{
	for (const uint64_t until = now + ticks; now < until;) {
		go_to(now + MS(10));
		e_thread_calls(0);
	}
}

static bool tick_after_hold;            /* the next hold of the watchdog is followed by a thread call's turn */

static uintptr_t
map(uint64_t pa, size_t size, int prot)
{
	void *va = mmap(NULL, size, prot, MAP_ANON | MAP_PRIVATE, -1, 0);
	if (va == MAP_FAILED) {
		broken("mmap", size);
	}
	if (prot == PROT_NONE) {
		if (nwindows == 64) {
			broken("too many windows", pa);
		}
		windows[nwindows++] = (struct window){ pa, size, (uintptr_t)va };
	}
	return (uintptr_t)va;
}

vm_offset_t
ml_io_map(uint64_t pa, vm_size_t size)
{
	if (pa == 0x0C3F0000) {         /* the AOP's message RAM is plain memory */
		if (stats == NULL) {
			stats = (uint32_t *)map(pa, size, PROT_READ | PROT_WRITE);
			const uint32_t name[3] = { 0x64736f61, 0x64737863, 0x20726464 };
			for (int i = 0; i < 3; i++) {
				stats[(0x48 + 32 * i) / 4] = name[i];
			}
		}
		return (vm_offset_t)stats;
	}
	return map(pa, size, PROT_NONE);
}

vm_offset_t
ml_io_map_with_prot(uint64_t pa, vm_size_t size, vm_prot_t prot)
{
	(void)prot;
	return map(pa, size, PROT_READ | PROT_WRITE);           /* SMEM, empty */
}

vm_offset_t
ml_io_map_unmappable(uint64_t pa, vm_size_t size, uint32_t flags)
{
	(void)flags;
	if (pa % 0x4000 != 0 || size % 0x4000 != 0) {
		broken("an LLCC mapping", size);
	}
	return map(pa, size, PROT_NONE);
}

/* piano_llcc_slices.h's 32-bit accesses to those pages: every load and store faults into mmio. */
uint32_t
ml_io_read32(vm_offset_t va)
{
	return *(volatile uint32_t *)va;
}

void
ml_io_write32(vm_offset_t va, uint32_t value)
{
	*(volatile uint32_t *)va = value;
}

/* A command DB with the few resources the scenarios name. */
vm_offset_t
io_map(uint64_t pa, vm_size_t size, unsigned flags, vm_prot_t prot, bool unmappable)
{
	(void)flags; (void)prot; (void)unmappable;
	if (pa == 0x81C60000 && cmddb_map_fail) {
		return 0;
	}
	uint8_t *b = (uint8_t *)map(pa, size, PROT_READ | PROT_WRITE);
	static const struct { const char *name; uint32_t addr; } arc[] = {
		{ "cx.lvl", ARC_CX }, { "mx.lvl", ARC_MX }, { "xo.lvl", ARC_XO }, { "mmcx.lvl", ARC_MMCX },
	}, bcm[] = { { "MC0", BCM_MC0 }, { "SH0", BCM_SH0 }, { "SN0", BCM_SN0 } };
	memcpy(b + 4, (const uint8_t[4]){ 0xdb, 0x30, 0x03, 0x0c }, 4);
	if (pa == 0x81C60000 && cmddb_bad_magic) {
		b[4] ^= 1u;
	}
	uint16_t *h = (uint16_t *)(void *)(b + 8);
	const size_t base = 8 + 8 * 16 + 8;
	h[0] = 3; h[1] = 0; h[2] = 0x400; h[3] = 4;
	h[8] = 5; h[9] = 0x100; h[10] = 0x400; h[11] = 3;
	for (int i = 0; i < 4; i++) {
		strncpy((char *)b + base + 24 * i, arc[i].name, 8);
		*(uint32_t *)(void *)(b + base + 24 * i + 16) = arc[i].addr;
	}
	for (int i = 0; i < 3; i++) {
		uint8_t *e = b + base + 0x100 + 24 * i;
		strncpy((char *)e, bcm[i].name, 8);
		*(uint32_t *)(void *)(e + 16) = bcm[i].addr;
		*(uint16_t *)(void *)(e + 20) = 8;
		*(uint16_t *)(void *)(e + 22) = (uint16_t)(8 * i);
		uint8_t *d = b + base + 0x400 + 8 * i;
		*(uint32_t *)(void *)d = 1600000;
		*(uint16_t *)(void *)(d + 4) = 4;
		d[6] = (uint8_t)i;
	}
	return (vm_offset_t)b;
}

void ml_io_unmap(vm_offset_t va, vm_size_t size) { munmap((void *)va, size); }

struct piano_idle_stamp;
struct piano_idle_stamp *piano_hb_idle_state(cpu_data_t *c, int l, uint32_t p, bool d, bool s, bool a);
struct piano_idle_stamp *
piano_hb_idle_state(cpu_data_t *c, int l, uint32_t p, bool d, bool s, bool a)
{
	(void)c; (void)l; (void)p; (void)d; (void)s; (void)a;
	return NULL;
}
void piano_hb_idle_exit(cpu_data_t *c);
void piano_hb_idle_exit(cpu_data_t *c) { (void)c; }

bool piano_watchdog_hold(uint32_t who);
bool
piano_watchdog_hold(uint32_t who)
{
	wdt_held |= who;
	wdt_pinged = now;
	if (tick_after_hold) {          /* the watch over the last wake ends just now */
		tick_after_hold = false;
		at(now + US(10), e_thread_calls, 0);
	}
	return true;
}
void piano_watchdog_release(uint32_t who);
void piano_watchdog_release(uint32_t who) { wdt_held &= ~who; }
bool piano_watchdog_enabled(void);
bool piano_watchdog_enabled(void) { return wdt_held != 0; }
void piano_watchdog_ping(void);
void
piano_watchdog_ping(void)
{
	if (suspended && now - wdt_pinged > wdt_longest) {
		wdt_longest = now - wdt_pinged;
	}
	wdt_pinged = now;
}

/* ArmCpu's lines: PianoInput has the arbiter's, enabled while awake and masked at its kOff. */
static bool attached[1024] = { [778] = true };

IOReturn armcpu_spi_attach_masked(uint32_t id, bool e, void (*h)(void *), void *c, uint32_t *r, uint64_t *m);
IOReturn
armcpu_spi_attach_masked(uint32_t id, bool e, void (*h)(void *), void *c, uint32_t *r, uint64_t *m)
{
	(void)h; (void)c; (void)r; (void)m;
	if (e != (id != 778)) {
		broken("the trigger of a line", id);
	}
	if (attached[id]) {
		return kIOReturnExclusiveAccess;
	}
	attached[id] = true;
	return 0;
}

IOReturn armcpu_spi_mask(uint32_t id, bool masked);
IOReturn
armcpu_spi_mask(uint32_t id, bool masked)
{
	if (!attached[id]) {
		return -1;
	}
	if (spi_mask_fail_intid >= 0 && !masked && (int)id == spi_mask_fail_intid) {
		return -1;
	}
	gicd_enable[id / 32] = masked ? gicd_enable[id / 32] & ~(1u << (id % 32)) : gicd_enable[id / 32] | 1u << (id % 32);
	return 0;
}

/* ---- the scenarios ---- */

static int reason;
static uint64_t slept;          /* ticks from the freeze to the wake */
static struct periph before[P_N];
static uint32_t hall_cfg0, kbd_cfg0, bt_cfg0;

static void e_power(uint64_t down) { periph_line(&per[P_PON], 0x80, down != 0); }
static void e_volume_down(uint64_t down) { periph_line(&per[P_PON], 0x40, down != 0); }
static void e_volume_up(uint64_t down) { periph_line(&per[P_GPIO6], 0x01, down != 0); }
static void e_hall(uint64_t open) { pin_set(&hall, open != 0); }
static void e_kbd(uint64_t high) { pin_set(&kbd, high != 0); }
/* k27 0238: the controller's WAKE_IND: a start bit, nine bits of FD at 3.2 Mbit/s and the line is high again */
static void
e_bt(uint64_t n)
{
	(void)n;
	pin_set(&bt, 0);
	pin_set(&bt, 1);
}
static void e_ring(uint64_t n) { ipcc_pending += (unsigned)n; lines_changed(); }
static void e_stray(uint64_t id) { edge((uint32_t)id); }

static void
e_plug(uint64_t in)
{
	per[P_TYPEC].reg[0x0b] = in ? 1 : 0;
	per[P_TYPEC].reg[0x06] = in ? 0x04 : 0;
	per[P_USBIN_DSP].reg[0x10] = in ? 0x10 : 0;
	periph_line(&per[P_USBIN], 0x10, in != 0);
	if (per[P_USBIN_DSP].apid != 0) {
		periph_line(&per[P_USBIN_DSP], 0x10, in != 0);
	}
}

static void
arg(const char *name, uint32_t value)
{
	for (unsigned i = 0; i < nargs; i++) {
		if (strcmp(args[i].name, name) == 0) {
			args[i].value = value;
			return;
		}
	}
	args[nargs].name = name;
	args[nargs++].value = value;
}

/* The hardware as the boot chain and the drivers leave it, the shipped arguments, and the kernel's own start. */
static void
boot(void)
{
	struct sigaction sa = { .sa_sigaction = on_fault, .sa_flags = SA_SIGINFO | SA_NODEFER };
	sigaction(SIGBUS, &sa, NULL);
	sigaction(SIGSEGV, &sa, NULL);
	sigaction(SIGILL, &sa, NULL);
	rsc[0] = 0x00030000;                            /* RSC version 3.0 */
	rsc[0x0c / 4] = 16u << 27 | 7u << 12;           /* 16 commands a TCS, 7 TCSes for DRV2 */
	for (uint32_t t = 0; t < 7; t++) {
		rsc[TCS(t, 0x28)] = 1;
	}
	per[P_PON].enabled = 0xc0;                      /* PianoInput: both keys, both edges */
	per[P_PON].reg[0x11] = per[P_PON].reg[0x12] = per[P_PON].reg[0x13] = 0xc0;
	per[P_PON].acc_enable = true;
	per[P_GPIO6].enabled = 0x01;
	per[P_GPIO6].reg[0x11] = per[P_GPIO6].reg[0x12] = per[P_GPIO6].reg[0x13] = 0x01;
	per[P_GPIO6].acc_enable = true;
	per[P_CHARGER].reg[4] = 2;
	per[P_CHARGER].reg[5] = 0xba;
	/* the firmware's level bits of gpio80 and gpio95 */
	spi_cfg[(665 - 32) / 32] |= 1u << ((665 - 32) % 32);
	spi_cfg[(671 - 32) / 32] |= 1u << ((671 - 32) % 32);
	gicd_enable[261 / 32] |= 1u << (261 % 32);      /* PianoAdsp's doorbell */
	gicd_enable[400 / 32] |= 1u << (400 % 32);      /* some driver's line */
	lines_changed();
	llcc_reset();
	arg("piano-sleep", 1);
	arg("piano-sleep-state", 3);
	arg("piano-sleep-wake", 23);
	arg("piano-sleep-rpmh", 1);                     /* the old kernel's; nothing reads it now */
	arg("piano-llcc-island-live", 1);
	arg("piano-sleep-sched", 1);
	if (cpu_idle3) {
		arg("piano-cpuidle", 3);
		arg("piano-cpuidle-wake", 0);
	}
	host_startup_piano_llcc_init();
	host_startup_piano_cpuidle_init();
	host_startup_piano_sleep_init();
	piano_sleep_system_up(NULL);
	piano_cpuidle_start();
	awake(SEC(3));
}

/* Run as `suspend SCENARIO wfi`: the series to 0208, where k27 0196 keeps cpu0-5, the sleeping boot CPU with them, out of every
 * PSCI state. The sets are armed and every source wakes, but CX stays up. Without the word: the series with 0209 (cpu0-5 on
 * `ret` again) or without 0196; the system state is asked for and CX goes off. */
static bool cx_stays;
static void
cx_off(bool ok, const char *what)
{
	if (cx_stays) {
		check(collapsed_ticks == 0 && ss3_entries == 0 && denials == 0, "the boot CPU stayed in WFI (0196)");
	} else {
		check(ok, what);
	}
}

/* k27 0188: PianoPower's sleep on an empty battery is on. */
static bool battery_emergency;
bool
piano_emergency_on_battery(void)
{
	return battery_emergency;
}

/* A driver's vote while awake, through the kernel's transport where there is one. */
static void
vote(uint32_t addr, uint32_t data)
{
	if (HAVE_RPMH) {
		check(piano_rpmh_write(0, addr, data) == 0, "an ACTIVE vote");
	}
	if (addr == ARC_CX) {
		aop_cx_active = data;
	}
}

static void
began(void)
{
	suspend_began = now;
	suspended = true;
	wdt_longest = 0;
	wdt_pinged = now;
}

static uint8_t record_at_wake;

static void
ended(void)
{
	record_at_wake = per[P_SDAM].reg[0x6f];
	slept = now - suspend_began;
	suspended = false;
	check(active_intid == 0, "every interrupt the suspend took was ended");
}

static void
sleep_now(void)
{
	piano_s2idle_cancel_window(true, false);
	(void)armcpu_spi_mask(778, true);               /* PianoInput's kOff */
	memcpy(before, per, sizeof(before));
	hall_cfg0 = hall.cfg;
	kbd_cfg0 = kbd.cfg;
	bt_cfg0 = bt.cfg;
	reason = piano_s2idle_enter(began, ended);
	/* the drivers get their hardware back as they left it */
	check(hall.cfg == hall_cfg0 && kbd.cfg == kbd_cfg0 && bt.cfg == bt_cfg0, "the pins' interrupt configuration is the drivers' again");
	for (unsigned i = 0; i < P_N; i++) {
		if (per[i].owner == 0 && i != P_SDAM && i != P_ALARM) {
			check(per[i].enabled == before[i].enabled && memcmp(&per[i].reg[0x11], &before[i].reg[0x11], 3) == 0,
			    "a PMIC peripheral's interrupt enables and types are the drivers' again");
		}
	}
	check(!alarm_on(), "no RTC alarm is left armed");
	check((gicd_enable[592 / 32] >> (592 % 32) & 1) == 0, "the Bluetooth line is masked after it");
	check((gicd_enable[665 / 32] >> (665 % 32) & 1) == 0 && (gicd_enable[778 / 32] >> (778 % 32) & 1) == 0,
	    "the suspend's lines are masked after it");
	check((gicd_enable[261 / 32] >> (261 % 32) & 1) != 0 && (gicd_enable[400 / 32] >> (400 % 32) & 1) != 0,
	    "the drivers' lines are enabled after it");
	check(piano_spmi_words.owner == 0, "the SPMI lock is free");
	for (uint32_t t = 3; t < 7; t++) {
		check(rsc[TCS(t, 0x2c)] == 0, "no sleep or wake set is armed while awake");
	}
}

static void
woke(const char *name, uint64_t from, uint64_t to)
{
	if (strcmp(piano_s2idle_reason_name(reason), name) != 0 || slept < from || slept > to) {
		failures++;
		printf("FAIL %s: woke by %s after %llu ms, wanted %s between %llu and %llu ms\n", scenario,
		    piano_s2idle_reason_name(reason), slept * 1000 / FRQ, name, from * 1000 / FRQ, to * 1000 / FRQ);
	}
	checks++;
}

/* Awake with CX and a rail voted, the display's MMCX with them. */
static void
votes(void)
{
	vote(ARC_CX, 6);
	vote(ARC_MX, 5);
	vote(ARC_MMCX, 4);
	vote(VRM_LDO, 1800);
}

/* CX goes away for most of a long sleep, in order, and everything is back after it. */
static void
s_residency(void)
{
	boot();
	votes();
	at(now + SEC(120), e_power, 1);
	at(now + SEC(120) + MS(200), e_power, 0);
	sleep_now();
	woke("power-key", SEC(119), SEC(121));
	cx_off(collapsed_ticks > slept / 100 * 95, "CX was off for 95 % of the sleep");
	cx_off(in_order("SWPCcp") && strchr(trace_text, 'C') > strchr(trace_text, 'P'),
	    "both sets, then the PDC lines, then the system state");
	cx_off(in_order("Cswp") || in_order("Cswps"), "after the wake both sets off, then the PDC lines");
	check(wdt_longest <= SEC(12), "the watchdog was fed every 10 s");
	check(alarms_fired >= 10, "by the RTC's alarm");
	check(aop_cx_active == 6, "CX is voted again");
	printf("residency: %llu ms of %llu ms with CX off, %u RTC alarms, longest without a feed %llu ms, %u returns\n",
	    collapsed_ticks * 1000 / FRQ, slept * 1000 / FRQ, alarms_fired, wdt_longest * 1000 / FRQ, ss3_entries);
}

/* The charger comes and goes within 30 ms, between two looks. */
static void
s_short_plug(void)
{
	boot();
	votes();
	at(now + SEC(20) + MS(37), e_plug, 1);
	at(now + SEC(20) + MS(67), e_plug, 0);
	at(now + SEC(40), e_power, 1);
	at(now + SEC(40) + MS(100), e_power, 0);
	sleep_now();
	woke("usb", SEC(19), SEC(20) + MS(100));
}

/* The same while the suspend is being entered: after its first readings, before the freeze. */
static void
quick_plug_at_freeze(void)
{
	e_plug(1);
	go_to(now + MS(5));
	e_plug(0);
	began();
}

static void
s_short_plug_at_entry(void)
{
	boot();
	votes();
	at(now + SEC(40), e_power, 1);
	at(now + SEC(40) + MS(100), e_power, 0);
	piano_s2idle_cancel_window(true, false);
	(void)armcpu_spi_mask(778, true);
	reason = piano_s2idle_enter(quick_plug_at_freeze, ended);
	woke("usb", 0, MS(200));
}

/* The DSP owns the plug interrupt: its doorbell brings the look that sees the charger. */
static void
s_plug_dsp(void)
{
	per[P_USBIN_DSP].apid = 750;
	per[P_USBIN_DSP].irq_owner = true;
	per[P_USBIN_DSP].enabled = 0x10;
	per[P_USBIN_DSP].reg[0x12] = per[P_USBIN_DSP].reg[0x13] = 0x10;
	dsp_rings = true;
	boot();
	votes();
	at(now + SEC(13) + MS(500), e_plug, 1);
	at(now + SEC(60), e_power, 1);
	at(now + SEC(60) + MS(100), e_power, 0);
	sleep_now();
	woke("usb", SEC(12), SEC(14));
	check(per[P_USBIN].writes == 0, "nothing was written to the charger's interrupts");
	check(ipcc_pending == 0, "the doorbell was cleared");
}

/* A supply that renegotiates drops VBUS for a moment: no wake. Taken away for good: a wake. */
static void
s_unplug(void)
{
	boot();
	votes();
	e_plug(1);
	at(now + SEC(15), e_plug, 0);
	at(now + SEC(15) + MS(40), e_plug, 1);
	at(now + SEC(35), e_plug, 0);
	at(now + SEC(60), e_power, 1);
	at(now + SEC(60) + MS(100), e_power, 0);
	sleep_now();
	woke("usb", SEC(34), SEC(35) + MS(300));
}

/* The lid closed the tablet and is open again before the CPUs are frozen. */
static void
reopen_at_freeze(void)
{
	e_hall(1);
	began();
}

static void
s_lid_reopens(void)
{
	boot();
	votes();
	e_hall(0);
	awake(SEC(2));
	at(now + SEC(40), e_power, 1);
	at(now + SEC(40) + MS(100), e_power, 0);
	piano_s2idle_cancel_window(true, true);
	(void)armcpu_spi_mask(778, true);
	reason = piano_s2idle_enter(reopen_at_freeze, ended);
	woke("lid", 0, MS(400));
}

/* Open at the entry, closed during the sleep, opened much later: that wakes, from a collapsed SoC. */
static void
s_lid_late(void)
{
	boot();
	votes();
	at(now + SEC(12), e_hall, 0);
	at(now + SEC(12) + MS(3), e_hall, 1);           /* the contact bounces */
	at(now + SEC(12) + MS(6), e_hall, 0);
	at(now + SEC(50), e_hall, 1);
	at(now + SEC(90), e_power, 1);
	at(now + SEC(90) + MS(100), e_power, 0);
	sleep_now();
	woke("lid", SEC(49), SEC(50) + MS(300));
	cx_off(collapsed_ticks > slept / 100 * 80, "CX was off between them");
}

/* The RTC's count carries out of its low byte while the entry reads it: taken as it came, the first feed would be 265 s away. */
static void
carry_at_freeze(void)
{
	rtc_phase = 2 * FRQ - now % FRQ - MS(2);        /* this second ends 2 ms from now */
	rtc_base = 0x120ff - (uint32_t)((now + rtc_phase) / FRQ);
	rtc_tear_in = 2;                                /* the first is for the timer, the second for the feed's alarm */
	began();
}

static void
s_rtc_carry(void)
{
	boot();
	votes();
	at(now + SEC(90), e_power, 1);
	at(now + SEC(90) + MS(100), e_power, 0);
	piano_s2idle_cancel_window(true, false);
	(void)armcpu_spi_mask(778, true);
	reason = piano_s2idle_enter(carry_at_freeze, ended);
	woke("power-key", SEC(89), SEC(91));
	check(rtc_torn_reads == 1, "the count was read across a carry");
	check(wdt_longest <= SEC(12), "the watchdog was fed every 10 s");
	unsigned long s = 0;
	unsigned int us = 0;
	check(piano_s2idle_take_wake_utc(&s, &us), "the wake has a time");
	const uint64_t want = UTC0 + now / FRQ;
	check(s + 1 >= want && s <= want + 1, "the calendar has the time asleep in it");
}

/* A scheduled wake (the dark wake's timer) out of a collapsed SoC, with its own reason. */
static void
s_scheduled(void)
{
	boot();
	votes();
	const uint64_t utc = UTC0 + mach_absolute_time() / FRQ;
	check(piano_sleep_sched_set(2, utc + 75) == 0, "the maintenance wake is taken");
	at(now + SEC(200), e_power, 1);
	at(now + SEC(200) + MS(100), e_power, 0);
	sleep_now();
	woke("rtc", SEC(73), SEC(76));
	check(piano_sleep_sched_last_kind() == 2, "and named as the maintenance wake");
	cx_off(collapsed_ticks > slept / 100 * 90, "CX was off until then");
}

/* The timed wake and a key at the same moment: the key is the reason. */
static void
s_concurrent(void)
{
	boot();
	votes();
	const uint64_t utc = UTC0 + mach_absolute_time() / FRQ;
	check(piano_sleep_sched_set(2, utc + 30) == 0, "the maintenance wake is taken");
	/* everything within the second in which the alarm fires */
	for (unsigned i = 27; i < 32; i++) {
		at((now / FRQ + i) * FRQ, e_ring, 1);
		at((now / FRQ + i) * FRQ, e_stray, 400);
	}
	at((now / FRQ + 29) * FRQ, e_volume_up, 1);
	at((now / FRQ + 29) * FRQ, e_power, 1);
	at((now / FRQ + 29) * FRQ + MS(1), e_plug, 1);
	at((now / FRQ + 29) * FRQ + MS(150), e_power, 0);
	at((now / FRQ + 29) * FRQ + MS(150), e_volume_up, 0);
	sleep_now();
	woke("power-key", SEC(27), SEC(30));
}

/* A charger whose interrupt nobody passes on, just before the timed wake: the charger is the reason. */
static void
s_concurrent_plug(void)
{
	per[P_USBIN_DSP].apid = 750;
	per[P_USBIN_DSP].irq_owner = true;
	boot();
	votes();
	check(piano_sleep_sched_set(2, UTC0 + mach_absolute_time() / FRQ + 35) == 0, "the maintenance wake is taken");
	at(now + SEC(31), e_plug, 1);
	sleep_now();
	woke("usb", SEC(31), SEC(36));
}

/* A press of the power key shorter than a poll. */
static void
s_short_press(void)
{
	boot();
	votes();
	at(now + SEC(17) + MS(31), e_power, 1);
	at(now + SEC(17) + MS(61), e_power, 0);
	at(now + SEC(40), e_plug, 1);
	sleep_now();
	woke("power-key", SEC(16), SEC(17) + MS(100));
}

/* A key on the open cover's keyboard: its status line pulses while TLMM is off. */
static void
s_keyboard(void)
{
	boot();
	votes();
	at(now + SEC(23), e_kbd, 1);
	at(now + SEC(23) + MS(2), e_kbd, 0);
	at(now + SEC(60), e_power, 1);
	at(now + SEC(60) + MS(100), e_power, 0);
	sleep_now();
	woke("keyboard", SEC(22), SEC(23) + MS(100));
}

/* The older series of the test have no such function. */
__attribute__((weak)) int
piano_s2idle_bluetooth(bool on)
{
	return on;
}

/* k27 0238: the Bluetooth controller has something for the host: its first byte ends the suspend with CX off. */
static void
s_bluetooth(void)
{
	boot();
	votes();
	for (int i = 0; i < 2; i++) {           /* the first sleep takes the line, the second has it */
		check(piano_s2idle_bluetooth(true) == 0, "the kernel takes the controller's line");
		at(now + SEC(23), e_bt, 0);
		at(now + SEC(23) + MS(20), e_bt, 0);
		sleep_now();
		woke("bluetooth", SEC(22), SEC(23) + MS(100));
		cx_off(collapsed_ticks > slept / 100 * 80, "CX was off until then");
		check(piano_s2idle_bluetooth(false) == 2, "the driver hears that its controller was the wake");
		check(piano_s2idle_bluetooth(false) == 0, "once");
		now += SEC(2);
	}
}

/* The power key in the same moment: the person is the wake, whichever line came first. */
static void
s_bluetooth_key(void)
{
	boot();
	votes();
	check(piano_s2idle_bluetooth(true) == 0, "the kernel takes the controller's line");
	at(now + SEC(23), e_power, 1);
	at(now + SEC(23), e_bt, 0);
	at(now + SEC(23) + MS(100), e_power, 0);
	sleep_now();
	woke("power-key", SEC(22), SEC(24));
	check(piano_s2idle_bluetooth(false) == 0, "the controller is not named for it");
}

/* Its power is off, or it is awake: whatever its pin does is no wake. */
static void
s_bluetooth_off(void)
{
	boot();
	votes();
	check(piano_s2idle_bluetooth(true) == 0 && piano_s2idle_bluetooth(false) == 0, "back before the sleep");
	at(now + SEC(23), e_bt, 0);
	at(now + SEC(60), e_power, 1);
	at(now + SEC(60) + MS(100), e_power, 0);
	sleep_now();
	woke("power-key", SEC(59), SEC(61));
}

/* The same under a cover that has closed: never a wake. */
static void
s_keyboard_closed(void)
{
	boot();
	votes();
	at(now + SEC(11), e_hall, 0);
	at(now + SEC(23), e_kbd, 1);
	at(now + SEC(23) + MS(2), e_kbd, 0);
	at(now + SEC(23) + MS(300), e_kbd, 1);
	at(now + SEC(23) + MS(302), e_kbd, 0);
	at(now + SEC(60), e_power, 1);
	at(now + SEC(60) + MS(100), e_power, 0);
	sleep_now();
	woke("power-key", SEC(59), SEC(61));
}

/* What is no wake source does not wake, does not storm and does not keep CX up: doorbells, volume-up and volume-down, strays. */
static void
s_foreign(void)
{
	boot();
	votes();
	for (unsigned i = 0; i < 20; i++) {
		at(now + SEC(5 + i), e_ring, 3);
	}
	at(now + SEC(12) + MS(50), e_volume_up, 1);
	at(now + SEC(12) + MS(90), e_volume_up, 0);
	at(now + SEC(13) + MS(50), e_volume_down, 1);
	at(now + SEC(13) + MS(90), e_volume_down, 0);
	at(now + SEC(14), e_stray, 400);
	at(now + SEC(60), e_power, 1);
	at(now + SEC(60) + MS(100), e_power, 0);
	sleep_now();
	woke("power-key", SEC(59), SEC(61));
	check(ipcc_pending == 0, "the doorbells are cleared");
	check(ss3_entries < 60, "no storm");
	cx_off(collapsed_ticks > slept / 100 * 80, "CX was off in between");
}

/* The arbiter's line asserts for transactions with nothing behind it and does not stop: the suspend goes on by polling. */
static void
s_empty_line(void)
{
	boot();
	votes();
	spmi_bus_noise = true;
	at(now + SEC(30), e_power, 1);
	at(now + SEC(30) + MS(300), e_power, 0);
	sleep_now();
	woke("power-key", SEC(29), SEC(31));
	check(wdt_longest <= SEC(12), "the watchdog was fed");
}

/* A vote a driver is in the middle of at the freeze: the sets are not written and CX is not asked to go. */
static void
s_busy_tcs(void)
{
	boot();
	votes();
	rsc[TCS(1, 0x28)] = 0;                          /* TCS 1 has not finished */
	at(now + SEC(30), e_power, 1);
	at(now + SEC(30) + MS(100), e_power, 0);
	sleep_now();
	woke("power-key", SEC(29), SEC(31));
	check(ss3_entries == 0, "the system state was not asked for");
	rsc[TCS(1, 0x28)] = 1;
}

/* PianoA830 votes through a TCS of its own under the owner word: the sleep's wake set has that vote, not the one before it.
 * A kernel vote made while it holds the word across a sleep lets it run and then goes out. */
static void
s_driver_votes(void)
{
	boot();
	votes();
	check(HAVE_RPMH, "the kernel has a transport");
#ifndef PIANO_NO_RPMH
	check(piano_rpmh_proxy_arc(ARC_CX, 10) == 0 && aop_cx_active == 10, "startup holds CX");
	check(piano_rpmh_proxy_arc_vote(1, ARC_CX, 8) == 0 && aop_cx_active == 10, "another proxy shares CX");
	check(piano_rpmh_write(0, ARC_CX, 3) == 0 && aop_cx_active == 10, "kernel idle vote keeps both proxies");
	check(piano_rpmh_proxy_arc(ARC_CX, UINT32_MAX) == 0 && aop_cx_active == 8, "only the startup proxy leaves");
	/* A pending command bars a different word. Failed release must leave the proxy standing. */
	rsc[TCS(1, 0x28)] = 0;
	rsc[TCS(1, 0x2c)] = 1;
	rsc[CMD(1, 0, 0x38)] = ARC_CX;
	rsc[CMD(1, 0, 0x3c)] = 8;
	check(piano_rpmh_proxy_arc_vote(1, ARC_CX, 0) == 6, "busy rail refuses release");
	rsc[TCS(1, 0x28)] = 1;
	rsc[TCS(1, 0x2c)] = 0;
	sm8750_rpmh_drv2_owner = 0x41383330;
	const struct piano_rpmh_cmd idle = { .addr = ARC_CX, .data = 2 };
	aop_cx_active = piano_rpmh_active_word_locked(idle.addr, idle.data);
	check(aop_cx_active == 8, "the direct driver still observes the proxy");
	piano_rpmh_record_active_locked(&idle, 1);
	sm8750_rpmh_drv2_owner = 0;
	check(piano_rpmh_proxy_arc_vote(1, ARC_CX, 0) == 0 && aop_cx_active == 2, "latest own vote restored");
	const struct piano_rpmh_cmd own[] = { { .addr = ARC_CX, .data = 9 } };
	sm8750_rpmh_drv2_owner = 0x41383330;
	aop_cx_active = 9;
	piano_rpmh_record_active_locked(own, 1);
	holder = &sm8750_rpmh_drv2_owner;
	check(piano_rpmh_write(0, ARC_MX, 7) == 0, "a vote waits for the holder");
	check(holder == NULL && interrupts, "with interrupts on");
	/* TCS 1 still carries the rail's disable: nothing for that address may pass it, other votes go out. */
	rsc[TCS(1, 0x28)] = 0;
	rsc[TCS(1, 0x2c)] = 1;
	rsc[CMD(1, 0, 0x38)] = VRM_LDO + 4;
	check(piano_rpmh_write(0, VRM_LDO + 4, 1) == 6, "an enable does not overtake the disable in flight");
	check(piano_rpmh_write(0, VRM_LDO, 1800) == 0, "another address has a TCS");
	rsc[TCS(1, 0x28)] = 1;
	rsc[TCS(1, 0x2c)] = 0;
	check(piano_rpmh_write(0, VRM_LDO + 4, 1) == 0, "and the enable goes out after it");
#endif
	at(now + SEC(15), e_power, 1);
	at(now + SEC(15) + MS(100), e_power, 0);
	sleep_now();
	woke("power-key", SEC(14), SEC(16));
	cx_off(ss3_entries != 0, "the system state was entered");
	check(aop_cx_active == 9, "the driver's CX vote is back after the sleep");
}

/* The SoCCP still runs the boot chain's image: its path vote holds the bus asleep, and is let go once it has parked. */
static void
s_soccp(void)
{
	soccp = 0x2;
	boot();
	votes();
	check(HAVE_RPMH, "the kernel has a transport");
	at(now + SEC(15), e_power, 1);
	at(now + SEC(15) + MS(100), e_power, 0);
	sleep_now();
	char *text = calloc(1, 16384);
	piano_rpmh_tcs_format(text, 16384);
	char *held = strstr(text, "SN0");
	check(held != NULL && strncmp(held + strcspn(held, "="), "=0x0", 4) != 0, "SN0 is held for the SoCCP asleep");
	soccp = 0x8;
	awake(SEC(1));
	at(now + SEC(15), e_power, 1);
	at(now + SEC(15) + MS(100), e_power, 0);
	sleep_now();
	memset(text, 0, 16384);
	piano_rpmh_tcs_format(text, 16384);
	woke("power-key", SEC(14), SEC(16));
	const char *sleep_tcs = strstr(text, "sleep-tcs");
	check(sleep_tcs != NULL, "the last sets can be read");
	printf("%s", text);
	free(text);
}

/* The PSCI firmware never grants the system state: the suspend stays alive on the CPU's timer and the alarm. */
static void
s_denied(void)
{
	boot();
	votes();
	deny_ss3 = true;
	at(now + SEC(45), e_power, 1);
	at(now + SEC(45) + MS(100), e_power, 0);
	sleep_now();
	woke("power-key", SEC(44), SEC(46));
	cx_off(denials > 0, "denied");
	check(wdt_longest <= SEC(12), "the watchdog was fed");
}

/* A driver's cancel before the park: nothing is suspended, and the hardware is as it was. */
static void
s_cancel(void)
{
	boot();
	votes();
	at(now + SEC(10), e_power, 1);
	at(now + SEC(10) + MS(100), e_power, 0);
	piano_s2idle_cancel_window(true, false);
	check(piano_s2idle_cancel("test", "a device did not go down") == 0, "the cancel is taken");
	reason = piano_s2idle_enter(began, ended);
	check(strcmp(piano_s2idle_reason_name(reason), "cancelled") == 0, "the reason is the cancel");
	check(ss3_entries == 0 && !alarm_on(), "nothing was armed");
}

/* The record in the PMIC says how far the suspend got and why it ended. */
static void
s_record(void)
{
	boot();
	votes();
	at(now + SEC(33), e_plug, 1);
	sleep_now();
	woke("usb", SEC(32), SEC(34));
	const uint8_t *r = &per[P_SDAM].reg[0x68];
	check((r[0] | r[1] << 8) == 32 || (r[0] | r[1] << 8) == 33, "the seconds");
	check(r[6] == 4, "the reason");
	check((r[7] & 0x39) == (cx_stays ? 0x38 : 0x39), "whether CX was off, the loop ended, the first idle came back");
	printf("sdam: %02x %02x %02x %02x %02x %02x %02x %02x\n", r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7]);
}

/* k27 0188: the sleep of an empty battery, and a charger that came before it began: no edge is left to wake for, so it is cancelled. */
static void
s_reserve(void)
{
	boot();
	votes();
	e_plug(1);
	at(now + SEC(20), e_power, 1);
	at(now + SEC(20) + MS(100), e_power, 0);
	piano_s2idle_cancel_window(true, false);
	battery_emergency = true;
	sleep_now();
	woke("cancelled", 0, SEC(1));
	battery_emergency = false;
	at(now + SEC(20), e_power, 1);
	at(now + SEC(20) + MS(100), e_power, 0);
	sleep_now();
	woke("power-key", SEC(19), SEC(21));
}

static void
e_disarm_lag(uint64_t v)
{
	(void)v;
	rsc_lag_tcs = 3;
	rsc_lag_value = 0u;
	rsc_lag_nonzero = false;
}

/* k27 0205: a cmd-db that did not map (or seeded nothing) fails closed: no ss3 on firmware-era sets. */
static void
s_seed_map(void)
{
	cmddb_map_fail = true;
	boot();
	votes();
	at(now + SEC(15), e_power, 1);
	at(now + SEC(15) + MS(100), e_power, 0);
	sleep_now();
	woke("power-key", SEC(14), SEC(16));
	check(ss3_entries == 0, "cl5: no cmd-db mapping, no ss3");
}

static void
s_seed_magic(void)
{
	cmddb_bad_magic = true;
	boot();
	votes();
	at(now + SEC(15), e_power, 1);
	at(now + SEC(15) + MS(100), e_power, 0);
	sleep_now();
	woke("power-key", SEC(14), SEC(16));
	check(ss3_entries == 0, "cl5: cmd-db seeding failed, no ss3");
}

/* k27 0205: a flush whose CMD_ENABLE sync write did not read back leaves the loop at cl5. */
static void
s_flush_sync(void)
{
	boot();
	votes();
	rsc_lag_tcs = 3;
	rsc_lag_value = 0u;
	rsc_lag_nonzero = true;
	at(now + SEC(15), e_power, 1);
	at(now + SEC(15) + MS(100), e_power, 0);
	sleep_now();
	woke("power-key", SEC(14), SEC(16));
	check(ss3_entries == 0, "cl5: the flush write did not read back");
}

/* A late A830 completion (the hardware finished after the trigger was left on): reaped, recorded, flushed. */
static void
late_tcs(uint32_t t, uint32_t addr, uint32_t data, uint32_t en)
{
	rsc[TCS(t, 0x28)] = 1;
	rsc[TCS(t, 0x24)] = (1u << 16) | (1u << 24);
	rsc[TCS(t, 0x20)] = en;
	rsc[TCS(t, 0x2c)] = en;
	rsc[CMD(t, 0, 0x38)] = addr;
	rsc[CMD(t, 0, 0x3c)] = data;
	rsc[0xd00 / 4] |= 1u << t;              /* IRQ_ENABLE */
	rsc[(0xd00 + 4) / 4] |= 1u << t;        /* IRQ_STATUS: completed */
}

static void
s_late_reap(void)
{
	boot();
	votes();
	late_tcs(1, ARC_CX, 9, 1);
	at(now + SEC(15), e_power, 1);
	at(now + SEC(15) + MS(100), e_power, 0);
	sleep_now();
	woke("power-key", SEC(14), SEC(16));
	cx_off(ss3_entries != 0, "the system state was entered");
	check(rsc[TCS(1, 0x24)] == 0 && rsc[TCS(1, 0x2c)] == 0 && rsc[TCS(1, 0x20)] == 0 && (rsc[(0xd00 + 4) / 4] & 7u) == 0,
	    "the late completion's TCS is idle and its IRQ_STATUS drained");
	check(cx_stays ? aop_cx_active == 6 : aop_cx_active == 9, "the late vote is in the wake set");
}

#ifndef PIANO_NO_RPMH
static uint32_t direct_read(void *ctx, uint32_t off) { (void)ctx; return rsc[off / 4]; }
static void direct_write(void *ctx, uint32_t off, uint32_t data) { (void)ctx; rsc_store(off, data); }
static void direct_stuck_enable(void *ctx, uint32_t off, uint32_t data)
{
	if (off != TCS(0, 0x2c) * 4u || data != 0) {
		direct_write(ctx, off, data);
	}
}
static void direct_delay(void *ctx, unsigned us) { (void)ctx; delay(us); }

static void
proxy_sleep(uint32_t expected)
{
	at(now + SEC(15), e_power, 1);
	at(now + SEC(15) + MS(100), e_power, 0);
	sleep_now();
	woke("power-key", SEC(14), SEC(16));
	cx_off(ss3_entries != 0, "the system state was entered");
	check(cx_stays || aop_cx_active == expected, "WAKE restores the underlying CX word");
}

/* Time out with a new vote hidden by a floor. Exercise both the suspend and the release as first observer of the IRQ. */
static void
proxy_timeout(bool direct)
{
	boot();
	votes();
	check(piano_rpmh_proxy_arc(ARC_CX, 10) == 0 && aop_cx_active == 10, "proxy holds CX over the old vote of 6");
	defer_active = true;
	if (direct) {
		const Sm8750RpmhIo io = { NULL, direct_read, direct_write, direct_delay };
		const Sm8750RpmhCmd cmds[] = { { ARC_MX, 7 }, { ARC_CX, 3 } };
		Sm8750RpmhResult result;
		check(Sm8750RpmhWriteActive(&io, cmds, 2, 3, &result) == Sm8750RpmhTimeout, "direct write timed out");
	} else {
		const struct piano_rpmh_cmd cmds[] = { { ARC_MX, 7, 1 }, { ARC_CX, 3, 1 } };
		check(piano_rpmh_write_batch(0, cmds, 2) == KERN_OPERATION_TIMED_OUT, "kernel write timed out");
	}
	defer_active = false;
	check(rsc[TCS(0, 0x28)] == 0 && rsc[TCS(0, 0x2c)] == 3 && rsc[CMD(0, 1, 0x3c)] == 10,
	    "the timed-out TCS still carries the raised second word");
	check(piano_rpmh_proxy_arc(ARC_CX, UINT32_MAX) == KERN_RESOURCE_SHORTAGE, "no release before completion");
	rsc_complete(0);
	check(aop_cx_active == 10, "the late hardware vote includes the floor");
	if (!direct) {
		proxy_sleep(3);
	}
	check(piano_rpmh_proxy_arc(ARC_CX, UINT32_MAX) == 0 && aop_cx_active == 3, "release restores the late CX vote of 3");
	proxy_sleep(3);
}

static void s_proxy_late_kernel(void) { proxy_timeout(false); }
static void s_proxy_late_direct(void) { proxy_timeout(true); }

/* Even the release itself can time out. A proxy-only handoff has no cache address to match. */
static void
s_proxy_release_retry(void)
{
	boot();
	votes();
	check(!piano_rpmh_proxy_arc(ARC_CX, 10), "install CX proxy");
	defer_active = true;
	for (unsigned t = 0; t < 3; t++) {
		check(piano_rpmh_proxy_arc(ARC_CX, UINT32_MAX) == KERN_OPERATION_TIMED_OUT, "release timed out");
	}
	defer_active = false;
	check(piano_rpmh_proxy_arc(ARC_CX, UINT32_MAX) == KERN_RESOURCE_SHORTAGE, "all slots still in flight");
	for (unsigned t = 0; t < 3; t++) {
		rsc_complete(t);
	}
	check(!piano_rpmh_proxy_arc(ARC_CX, UINT32_MAX), "retry recovers completed proxy slots without a suspend");
	check(!piano_rpmh_write(0, ARC_CX, 2) && aop_cx_active == 2, "no floor remains after retry");
}

/* Suspend drains a CPU raise or a CDSP vote joining the CPU. The next ARC timeout uses exactly that slot. */
static void
icc_slot_reuse(bool direct, bool cdsp)
{
	boot();
	votes();
	const Sm8750RpmhIo io = { NULL, direct_read, direct_write, direct_delay };
	const Sm8750RpmhRequest cpu = { .cmd = { { BCM_MC0, 0x60000002 } }, .count = 1, .wait_mask = 1 };
	const Sm8750RpmhRequest peak = { .cmd = { { BCM_MC0, 0x60000009 } }, .count = 1, .wait_mask = 1 };
	int (*vote)(const Sm8750RpmhIo *, const Sm8750RpmhRequest *, uint32_t, Sm8750RpmhResult *) =
	    cdsp ? Sm8750RpmhCdspIcc : Sm8750RpmhCpuIcc;
	Sm8750RpmhResult result;
	check(!Sm8750RpmhCpuIcc(&io, &cpu, 0, &result), "CPU joins ICC");
	defer_active = true;
	check(vote(&io, &peak, 0, &result) == Sm8750RpmhTimeout && result.tcs == 0, "peak pending");
	check(rsc[CMD(0, 0, 0x3c)] == peak.cmd[0].data, "pending write uses the shared MC0 baseline");
	defer_active = false;
	rsc_complete(0);
	proxy_sleep(6);
	check(!rsc[TCS(0, 0x2c)] && !(rsc[0xd04 / 4] & 1), "suspend drained the ICC slot");

	check(!piano_rpmh_proxy_arc(ARC_CX, 10), "hold CX");
	const Sm8750RpmhCmd cx = { ARC_CX, 3 };
	defer_active = true;
	if (direct) {
		check(Sm8750RpmhWriteActive(&io, &cx, 1, 1, &result) == Sm8750RpmhTimeout && result.tcs == 0, "CX reuses TCS 0");
	} else {
		/* No direct call between suspend and reuse. A pending bit alone cannot identify this handoff. */
		check(piano_rpmh_write(0, ARC_CX, 3) == KERN_OPERATION_TIMED_OUT &&
		    rsc[CMD(0, 0, 0x38)] == ARC_CX, "kernel CX reuses TCS 0");
	}
	defer_active = false;
	rsc_complete(0);
	const unsigned before = active_sent;
	check(!vote(&io, &peak, 0, &result) && active_sent == before, "drained peak already applied");
	check((rsc[0xd04 / 4] & 1) && rsc[TCS(0, 0x2c)] == 1, "ICC leaves the reused CX slot and IRQ alone");
	check(!piano_rpmh_proxy_arc(ARC_CX, UINT32_MAX) && aop_cx_active == 3, "release finds the retained CX word");
	if (cdsp) {
		check(!Sm8750RpmhCdspIcc(&io, NULL, 0, &result) && result.tcs < 3 &&
		    rsc[CMD(result.tcs, 0, 0x3c)] == cpu.cmd[0].data,
		    "CDSP withdrawal restores the CPU vote");
	}
	proxy_sleep(3);
}

static void s_icc_slot_reuse(void) { icc_slot_reuse(true, false); }
static void s_icc_kernel_reuse(void) { icc_slot_reuse(false, false); }
static void s_cdsp_kernel_reuse(void) { icc_slot_reuse(false, true); }

/* DPU cold suspend writes WAKE then SLEEP while an older direct ACTIVE may still be in flight. */
static void
late_explicit_wake(bool icc, bool stuck)
{
	boot();
	votes();
	const Sm8750RpmhIo io = { NULL, direct_read, direct_write, direct_delay };
	const Sm8750RpmhCmd cmds[] = { { ARC_MMCX, 3 }, { ARC_CX, 2 }, { BCM_MC0, 0x60000001 } };
	const Sm8750RpmhRequest cpu = { .cmd = { { BCM_MC0, 0x60000002 } }, .count = 1, .wait_mask = 1 };
	Sm8750RpmhResult result;
	if (icc) {
		check(!Sm8750RpmhCpuIcc(&io, &cpu, 0, &result), "CPU joins before a mixed batch");
	}
	defer_active = true;
	check(Sm8750RpmhWriteActive(&io, cmds, icc ? 3 : 2, icc ? 7 : 3, &result) == Sm8750RpmhTimeout &&
	    result.tcs == 0, "older ACTIVE pending");
	defer_active = false;
	check(!piano_rpmh_write(1, ARC_MMCX, 7) && !piano_rpmh_write(2, ARC_MMCX, 0), "DPU sets explicit WAKE then SLEEP");
	check(!piano_rpmh_write(2, ARC_CX, 0), "SLEEP alone preserves the outstanding CX update");
	rsc_complete(0);
	if (stuck) {
		const Sm8750RpmhIo fault = { NULL, direct_read, direct_stuck_enable, direct_delay };
		check(Sm8750RpmhCpuIcc(&fault, &cpu, 0, &result) == Sm8750RpmhIoError && (rsc[0xd04 / 4] & 1),
		    "ICC completed but cleanup left its IRQ and commands behind");
	} else if (icc) {
		check(!Sm8750RpmhCpuIcc(&io, &cpu, 0, &result) && !(rsc[0xd04 / 4] & 1), "direct ICC reaps first");
	}
	proxy_sleep(2);
	check(cx_stays || mmcx_wake == 7, "older ACTIVE IRQ cannot replace the explicit MMCX wake value");
}

static void s_late_explicit_wake(void) { late_explicit_wake(false, false); }
static void s_icc_explicit_wake(void) { late_explicit_wake(true, false); }
static void s_icc_cleanup_wake(void) { late_explicit_wake(true, true); }

static void
s_proxy_late_overlap(void)
{
	boot();
	votes();
	check(!piano_rpmh_proxy_arc(ARC_CX, 10) && !piano_rpmh_proxy_arc(ARC_MX, 9), "two proxy floors");
	defer_active = true;
	check(piano_rpmh_write(0, ARC_CX, 3) == KERN_OPERATION_TIMED_OUT, "CX pending on TCS 0");
	check(piano_rpmh_write(0, ARC_MX, 2) == KERN_OPERATION_TIMED_OUT, "MX pending on TCS 1");
	defer_active = false;
	check(rsc[CMD(0, 0, 0x3c)] == 10 && rsc[CMD(1, 0, 0x3c)] == 9, "each TCS carries its own floor");
	rsc_complete(1);
	check(!piano_rpmh_proxy_arc(ARC_MX, UINT32_MAX) && aop_mx_active == 2, "MX releases while CX is busy");
	check(!piano_rpmh_write(0, ARC_CX, 4) && aop_cx_active == 10, "a newer CX vote shares the same wire word");
	rsc_complete(0);
	proxy_sleep(4);
	check(!piano_rpmh_proxy_arc(ARC_CX, UINT32_MAX) && aop_cx_active == 4, "old completion cannot undo the newer vote");

	defer_active = true;
	check(piano_rpmh_proxy_arc(ARC_CX, 11) == KERN_OPERATION_TIMED_OUT, "proxy update timed out on the reused TCS");
	defer_active = false;
	rsc_complete(0);
	check(aop_cx_active == 11, "the hardware accepted the failed proxy update late");
	proxy_sleep(4);
	check(!piano_rpmh_proxy_arc(ARC_CX, UINT32_MAX) && aop_cx_active == 4, "a proxy-only IRQ never becomes a driver vote");
}
#endif

static void
s_late_irq(void)
{
	boot();
	votes();
	late_tcs(1, ARC_CX, 9, 0);              /* completed: CONTROL and IRQ_STATUS pending, CMD_ENABLE clear */
	at(now + SEC(15), e_power, 1);
	at(now + SEC(15) + MS(100), e_power, 0);
	sleep_now();
	woke("power-key", SEC(14), SEC(16));
	cx_off(ss3_entries != 0, "the system state was entered");
	check(rsc[TCS(1, 0x24)] == 0 && rsc[TCS(1, 0x20)] == 0 && (rsc[(0xd00 + 4) / 4] & 7u) == 0,
	    "CONTROL and IRQ_STATUS are drained before the flush");
}

/* k27 0205: a disarm that did not read back leaves the sets armed; the runtime idle holds ss3 to cl5 until the next flush. */
static void
s_disarm_ss3(void)
{
	cpu_idle3 = true;
	if (!cx_stays) {
		prime_boot_cpu = 6;                     /* since k27 0228 only the prime cores idle below WFI while awake */
		host_cpu[0].cpu_phys_id = 0x10000;
	}
	boot();
	votes();
	at(now + SEC(15), e_disarm_lag, 0);
	at(now + SEC(15), e_power, 1);
	at(now + SEC(15) + MS(100), e_power, 0);
	sleep_now();
	woke("power-key", SEC(14), SEC(16));
	cx_off(ss3_entries != 0, "the system state was entered");
	unsigned before = ss3_entries;
	host_cpu[0].rtcPop = mach_absolute_time() + 10 * FRQ;
	host_cpu[0].cpu_idle_pop = 0;
	processors[0].state = PROCESSOR_IDLE;
	(void)armcpu_spi_mask(778, false);
	pdc_cfg[1] |= 8u;
	at(now + MS(50), e_power, 1);
	piano_cpuidle_enter(&host_cpu[0]);
	check(ss3_entries == before, "the runtime idle did not ask ss3 after a failed disarm");
}

/* k27 0206: the shared SPMI PDC line fails to open after the RTC alarm was programmed: the alarm is turned off before the disarm. */
static void
s_pdc_open_fail(void)
{
	spi_mask_fail_intid = 778;
	boot();
	votes();
	at(now + SEC(15), e_power, 1);
	at(now + SEC(15) + MS(100), e_power, 0);
	sleep_now();
	woke("power-key", SEC(14), SEC(16));
	spi_mask_fail_intid = -1;
}

/* ---- k27 0228: every CPU down in a system sleep, and what bars the system state ---- */

static void
eight(void)
{
	ncpus = topo.num_cpus = 8;
	for (unsigned i = 0; i < 8; i++) {
		pthread_cond_init(&baton_cond[i], NULL);
		const uint32_t affinity = i < 6 ? i << 8 : 0x10000u + ((i - 6) << 8);
		topo_cpu[i] = (ml_topology_cpu_t){ i, affinity, i >= 6, i < 6 ? CLUSTER_TYPE_E : CLUSTER_TYPE_P };
		host_cpu[i] = (cpu_data_t){ .cpu_number = (int)i, .cpu_cluster_id = i >= 6, .cpu_phys_id = affinity, .cpu_flags = 0x5000,
			                    .cpu_cluster_type = i < 6 ? CLUSTER_TYPE_E : CLUSTER_TYPE_P };
	}
}

static const char *
readout(void)
{
	static char text[8192];
	memset(text, 0, sizeof(text));
	check(piano_sleep_format(text, sizeof(text)) < 3072, "machdep.piano_sleep fits its buffer");
	return text;
}

static void
says(const char *what)
{
	if (strstr(readout(), what) == NULL) {
		failures++;
		printf("FAIL %s: machdep.piano_sleep does not say \"%s\": %s", scenario, what, readout());
	}
	checks++;
}

static void
sleep_for(unsigned s)
{
	at(now + SEC(s), e_power, 1);
	at(now + SEC(s) + MS(100), e_power, 0);
	sleep_now();
	woke("power-key", SEC(s) - MS(500), SEC(s) + SEC(1));
	awake(SEC(1));
}

/* The boot CPU's idle loop, N times, with 50 ms to the next timer. */
static void
idle_awake(int n)
{
	for (int i = 0; i < n; i++) {
		cntv_cval = now + MS(50);
		cntv_ctl = 1;
		host_cpu[0].rtcPop = mach_absolute_time() + MS(50);
		piano_cpuidle_enter(&host_cpu[0]);
		cntv_ctl = 0;
	}
}

static uint8_t record_asleep;
static void e_look_at_record(uint64_t v) { (void)v; record_asleep = per[P_SDAM].reg[0x6f]; }

/* All eight: each has made its first CPU_SUSPEND alone before launchd, and with all of them down CX goes. */
static void
s_every_cpu(void)
{
	eight();
	per[P_SDAM].reg[0x6f] = 0x39;                   /* the last boot's record: a sleep that ended */
	boot();
	for (unsigned i = 1; i < 8; i++) {
		check(other[i].suspends != 0, "each CPU has made its first CPU_SUSPEND before the first sleep");
	}
	check(boot_cpu_suspends != 0, "the boot CPU too");
	check(first_at_once == 1, "one at a time");
	check(per[P_SDAM].reg[0x6f] == 0x39, "the PMIC's record is as it was found");
	votes();
	at(now + SEC(60), e_look_at_record, 0);
	sleep_for(120);
	check(collapsed_ticks > slept / 100 * 95, "CX was off for 95 % of the sleep");
	check((record_asleep & 0x48) == 0x40, "the record says that this sleep was allowed the system state");
	check((record_at_wake & 0x48) == 0x40, "and not yet that it ended, while the other CPUs are still parked");
	check((per[P_SDAM].reg[0x6f] & 0xc8) == 0x48, "but then");
	says("first CPU_SUSPENDs: done (CPUs 0xff back, 0 not)");
	says("cxsd 99.");
	check(strstr(readout(), "!") == NULL, "nothing barred the system state");
	sleep_for(20);
	check(denials == 0, "the firmware never had to refuse it");
}

/* A CPU that does not come back from its first one: the restart is at boot, by itself, and the next boot knows. */
static void
first_lost(void)
{
	eight();
	expect_panic = "did not come back from its first CPU_SUSPEND";
	expect_mask = expect_flags = 0x90;
	per[P_SDAM].reg[0x48] = 0x05;                   /* the boot guard's: a reset before the health decision ends in ABL fastboot */
	boot();
	check(false, "the boot stops at the lost CPU");
}

static void s_first_lost(void) { lost_cpu = 3; first_lost(); }
static void s_first_lost_prime(void) { lost_cpu = 7; first_lost(); }
static void s_first_lost_boot_cpu(void) { lost_boot_cpu = true; first_lost(); }

/* The next boot: no CPU enters a CPU_SUSPEND, or it would be lost again, and so on for ever. */
static void
after_first_lost(int cpu)
{
	eight();
	per[P_SDAM].reg[0x6f] = 0x90;
	lost_cpu = cpu;
	boot();
	votes();
	sleep_for(60);
	for (unsigned i = 0; i < 8; i++) {
		check((i == 0 ? boot_cpu_suspends : other[i].suspends) == 0, "every CPU stays in WFI");
	}
	check(ss3_entries == 0, "no system state");
	check((per[P_SDAM].reg[0x6f] & 0x88) == 0x88, "the record of a sleep keeps the mark");
	says("on an earlier boot");
	says("cpu0-5");
}

static void s_after_first_lost(void) { after_first_lost(3); }
static void s_after_prime_lost(void) { after_first_lost(7); }

/* The same of a prime core's ordinary idle with piano-cpuidle on (the installed line has 0): its CPU_SUSPEND comes moments later. */
static void
s_after_prime_lost_idle(void)
{
	prime_boot_cpu = 6;
	topo_cpu[0].phys_id = host_cpu[0].cpu_phys_id = 0x10000u;
	per[P_SDAM].reg[0x6f] = 0x90;
	cpu_idle3 = true;
	boot();
	(void)piano_cpuidle_set_level(1);
	idle_awake(20);
	check(boot_cpu_suspends == 0, "no CPU_SUSPEND of a prime core while awake");
}

/* A CPU that was not in one at boot (its thread came too late, it has none, or it was off line) must not have its first in a sleep. */
static void
not_rehearsed(unsigned cpu)
{
	char name[64];
	votes();
	now += SEC(3);
	processors[cpu].state = PROCESSOR_RUNNING;
	sleep_for(60);
	check(other[cpu].suspends == 0, "the CPU that had no first CPU_SUSPEND at boot has none in the sleep");
	for (unsigned i = 1; i < 6; i++) {
		check(other[i].suspends <= 1, "nor does the rest of its cluster use it there");
	}
	check(boot_cpu_suspends == 0 && ss3_entries == 0, "nor the boot CPU");
	check((per[P_SDAM].reg[0x6f] & 0x80) == 0, "no CPU was lost: no mark");
	snprintf(name, sizeof(name), "cpu0-5 stay in WFI (CPUs %#x back, %#x not)", 0xfeu & ~(1u << cpu), 1u | 1u << cpu);
	says(name);
	snprintf(name, sizeof(name), "; cpu%u: %s", cpu, cpu == 4 ? "its thread did not run for a second" : "off line or without a thread");
	says(name);
	says("up at the last entry: cpu0-5");
}

static void s_late_cpu(void) { eight(); late_cpu = 4; late_until = now + SEC(2); boot(); not_rehearsed(4); }
static void s_threadless_cpu(void) { eight(); threadless_cpu = 3; boot(); not_rehearsed(3); }
static void s_offline_cpu(void) { eight(); processors[5].state = PROCESSOR_OFF_LINE; boot(); not_rehearsed(5); }

/* NativeUfs holds the latency at 44 us while the root volume is read (the first trial, 2027-01-01: no CPU got to its first one), and
 * a driver that never gives its hold back: neither keeps a CPU in WFI, at boot or asleep. */
static void
s_driver_hold(void)
{
	eight();
	const int ufs = piano_cpuidle_latency_hold(44);
	check(piano_cpuidle_latency_hold(2000) >= 0 && ufs >= 0, "the drivers have their holds");
	boot();
	says("first CPU_SUSPENDs: done (CPUs 0xff back, 0 not)");
	votes();
	sleep_for(60);
	check(collapsed_ticks > slept / 100 * 90, "CX was off in spite of them");
	idle_awake(3);
	piano_cpuidle_latency_release(ufs);
}

/* A secure call is obeyed: no CPU has its first CPU_SUSPEND while one runs. It is waited for. */
static int secure_handle;
static unsigned secure_suspends;
static void
e_secure_over(uint64_t v)
{
	(void)v;
	for (unsigned i = 1; i < 8; i++) {
		secure_suspends += other[i].suspends;
	}
	secure_suspends += boot_cpu_suspends;
	piano_cpuidle_latency_release(secure_handle);
}

static void
s_secure_call(void)
{
	eight();
	secure_handle = piano_cpuidle_latency_hold(1);
	at(now + MS(400), e_secure_over, 0);
	boot();
	check(secure_suspends == 0, "no CPU_SUSPEND while the secure call runs");
	says("first CPU_SUSPENDs: done (CPUs 0xff back, 0 not)");
	check((per[P_SDAM].reg[0x6f] & 0x80) == 0, "no mark is left");
}

/* One that never ends: the boot goes on after 5 s, and says why. */
static void
s_secure_call_stays(void)
{
	eight();
	(void)piano_cpuidle_latency_hold(1);
	const uint64_t from = now;
	boot();
	check(now - from < SEC(9), "the boot (3 s without it) waits 5 s, not for ever");
	says("cpu0-5 stay in WFI (CPUs 0 back, 0xff not)");
	says("; cpu7: a secure call was running, 5000 ms waited");
	check((per[P_SDAM].reg[0x6f] & 0x80) == 0, "no CPU was lost: no mark");
	votes();
	sleep_for(20);
	check(ss3_entries == 0 && other[7].suspends == 0 && boot_cpu_suspends == 0, "no CPU uses it in the sleep");
}

/* One that begins while a CPU is in its first CPU_SUSPEND: it waits until that one is back. */
static void
s_secure_call_begins(void)
{
	eight();
	secure_call_in = 5;
	boot();
	check(secure_call_in == -1 && !secure_call_early, "the secure call waits for the CPU");
	says("first CPU_SUSPENDs: done (CPUs 0xff back, 0 not)");
}

/* One the freeze cuts in two: that sleep is WFI, and says so; the next one is as always. */
static void
s_secure_call_asleep(void)
{
	eight();
	boot();
	votes();
	const int handle = piano_cpuidle_latency_hold(1);
	sleep_for(30);
	check(ss3_entries == 0 && cl5_entries == 0, "no CPU_SUSPEND with a secure call open");
	says("up at the last entry: secure-call");
	piano_cpuidle_latency_release(handle);
	sleep_for(60);
	check(ss3_entries != 0, "the system state again");
	check(strstr(readout(), "entry: secure-call") == NULL, "and it is not named again");
	says("secure-call 1");
}

/* Interrupts that end a CPU's tries at once, as the storage controller's do on the boot CPU: again until one lasts. */
static uint64_t noise_until;
static void
e_noise(uint64_t cpu)
{
	other[cpu].ipi = true;
	if (now < noise_until) {
		at(now + US(200), e_noise, cpu);
	}
}

static void
s_busy_cpu(void)
{
	eight();
	at(now, e_noise, 4);
	noise_until = now + MS(100);
	boot();
	check(other[4].suspends > 20, "it tried again and again");
	says("first CPU_SUSPENDs: done (CPUs 0xff back, 0 not)");
}

static void
s_busy_cpu_always(void)
{
	eight();
	at(now, e_noise, 6);
	noise_until = now + SEC(2);
	boot();
	says("cpu0-5 stay in WFI (CPUs 0xbe back, 0x41 not)");
	says("; cpu0: not tried, as another is missing; cpu6: an interrupt ended each of ");
	check((per[P_SDAM].reg[0x6f] & 0x80) == 0, "no CPU was lost: no mark");
	votes();
	now += SEC(3);
	const unsigned tries = other[6].suspends;
	sleep_for(20);
	check(other[6].suspends == tries && ss3_entries == 0, "a prime core without a first one has none in the sleep");
}

/* Back from the system state, but a CPU does not leave the park: the next boot must hear that this sleep did not end. */
static void e_stuck(uint64_t cpu) { stuck_cpu = (int)cpu; }

static void
s_stuck_in_park(void)
{
	eight();
	boot();
	votes();
	expect_panic = "did not come back from the park";
	expect_mask = 0xd8;
	expect_flags = 0x50;
	at(now + SEC(10), e_stuck, 4);
	sleep_for(60);
	check(false, "the boot stops at the stuck CPU");
}

static void
s_first_again(void)
{
	eight();
	per[P_SDAM].reg[0x6f] = 0x90;
	arg("piano-sleep-rehearse", 2);
	boot();
	votes();
	check((per[P_SDAM].reg[0x6f] & 0x80) == 0, "the mark is gone once every CPU came back");
	sleep_for(60);
	check(collapsed_ticks > slept / 100 * 90, "CX was off");
}

/* No place to remember a lost CPU: none is risked. */
static void
s_no_record(void)
{
	eight();
	per[P_SDAM].owner = 3;
	boot();
	votes();
	sleep_for(60);
	check(ss3_entries == 0 && other[3].suspends == 0 && boot_cpu_suspends == 0, "the first cluster stays in WFI");
	says("record cannot be written");
}

/* k27 0229, a trial's first sleeps: the cluster state, then the system state as always, after a lost sleep too (0230). */
static void
s_shallow(void)
{
	eight();
	per[P_SDAM].reg[0x6f] = 0x71;
	arg("piano-sleep-shallow", 2);
	boot();
	votes();
	sleep_for(30);
	sleep_for(30);
	check(ss3_entries == 0 && denials == 0 && cl5_entries != 0, "the first two sleeps stay at the cluster state");
	check(strstr(readout(), "!") == NULL, "and nothing is named as a bar");
	sleep_for(60);
	check(ss3_entries != 0, "the third has the system state");
}

/* k27 0230: the timed wake is one second after a feed, and that second goes by while its alarm is written: set again, not waited for. */
static void
s_alarm_late(void)
{
	eight();
	boot();
	votes();
	check(piano_sleep_max_next_set(21) == 0, "a timed sleep");
	at(now + SEC(300), e_power, 1);
	at(now + SEC(300) + MS(100), e_power, 0);
	alarm_late_in = 3;                              /* feeds at 10 s and 20 s, the end at 21 s */
	go_to(now + FRQ - (now + rtc_phase) % FRQ + MS(700));   /* the RTC's 21st second begins 0.7 s before the 21 s are over */
	sleep_now();
	check(alarm_late_in == 0, "the third alarm was the last one's");
	woke("timer", SEC(20), SEC(25));
}

/* Long timed sleeps from every part of the RTC's second: each ends on time, and the watchdog is fed all along. */
static void
s_long_timer(void)
{
	static const int seconds[] = { 600, 900, 3600 };
	patience = 3700;
	eight();
	boot();
	votes();
	for (unsigned i = 0; i < 24; i++) {
		const int s = seconds[i % 3];
		go_to(now + SEC(1) + MS(83));
		check(piano_sleep_max_next_set(s) == 0, "a timed sleep");
		sleep_now();
		woke("timer", SEC(s) - SEC(1), SEC(s) + SEC(1));
		awake(SEC(1));
	}
	check(wdt_longest <= SEC(12), "the watchdog was fed every 10 s");
	check(piano_sleep_max_next_set(3601) != 0, "an hour at most");
}

/*
 * k27 0239: a sleep that begins as the watch over the last wake ends (240 s). Its thread call runs between the sleep's hold of the
 * watchdog and the freeze. The guard of the boot holds the watchdog too, so it stays on, and has to be fed.
 */
static void
s_wake_watch(void)
{
	patience = 700;
	eight();
	boot();
	votes();
	(void)piano_watchdog_hold(WDT_GUARD);
	sleep_for(20);
	check(wdt_held == (WDT_GUARD | WDT_SLEEP), "the wake is watched");
	awake(SEC(235));
	go_to(now + SEC(6));                            /* the last tick is due, and has not had its turn */
	tick_after_hold = true;
	sleep_for(600);
	check(wdt_longest <= SEC(12), "the watchdog was fed every 10 s");
	check(wdt_held == (WDT_GUARD | WDT_SLEEP), "the next wake is watched as well");
	awake(SEC(251));
	check(wdt_held == WDT_GUARD, "and the watch ends after 240 s");
}

/* k27 0230: what of ours stays voted, in one line of machdep.piano_rpmh_tcs. */
static void
s_own_side(void)
{
	static char text[32768];
	eight();
	boot();
	votes();
	sleep_for(60);
	vote(ARC_MMCX, 6);                              /* the display again, before anybody asks */
	(void)piano_rpmh_tcs_format(text, sizeof(text));
	const char *const own = strstr(text, "own: GCC votes ");
	check(own != NULL, "the line is there");
	if (own != NULL) {
		printf("%.*s", (int)(strchr(own, '\n') + 1 - own), own);
		check(strstr(own, " votes of ours stay up asleep:") != NULL, "and the votes that stand are counted");
		check(strstr(own, " mmcx.lvl=0x6") == NULL, "as they were in the sleep, not after it");
	}
}

/* The boot before never came back from a sleep with the system state: cl5 for this one, and the next may again. */
static void
s_lost_sleep(void)
{
	eight();
	per[P_SDAM].reg[0x6f] = 0x71;
	boot();
	votes();
	sleep_for(60);
	check(ss3_entries == 0 && denials == 0 && cl5_entries != 0, "the cluster state at most");
	check((per[P_SDAM].reg[0x6f] & 0xc8) == 0x08, "the next boot is free again");
	says("lost-last-boot!");
}

static void
s_display(void)
{
	eight();
	mdss_gdsc = 1u << 31;
	boot();
	votes();
	sleep_for(60);
	check(ss3_entries == 0 && denials == 0 && cl5_entries != 0, "the cluster state at most while the display has power");
	says("display!(0xaf09000:0x80000000)");
	mdss_gdsc = 0;
	sleep_for(60);
	check(collapsed_ticks > slept / 100 * 90, "CX was off once it had none");
	says("up in 2 sleeps: display 1");
}

static void
s_display_unread(void)
{
	disp_ahb = 1u << 31;
	boot();
	votes();
	sleep_for(60);
	check(ss3_entries == 0 && cl5_entries != 0, "a display nobody can read counts as on");
	says("display!");
}

/* Each register of a device that CX or the buses must not leave: one that is on keeps the system state away and is named. */
static void
s_devices(void)
{
	static const struct { uint32_t off, val; const char *who; } up[] = {
		{ 0x77018, 1, "ufs" }, { 0x77028, 1, "ufs" }, { 0x7702c, 1, "ufs" }, { 0x77030, 1, "ufs" }, { 0x770d8, 1, "ufs" },
		{ 0x7706c, 1, "ufs" }, { 0x7707c, 1, "ufs" }, { 0x770bc, 1, "ufs" }, { 0x770f0, 1, "ufs" },
		{ 0x39018, 1, "usb" }, { 0x39028, 1, "usb" }, { 0x3902c, 1, "usb" }, { 0x39064, 1, "usb" }, { 0x39068, 1, "usb" },
		{ 0x3906c, 1, "usb" }, { 0x3908c, 1, "usb" }, { 0x39090, 1, "usb" },
		{ 0x52008, 1u << 4, "pcie" }, { 0x52000, 1u << 22, "pcie" }, { 0x5214c, 0x4, "pcie" }, { 0x5214c, 0x1, "pcie" },
	};
	boot();
	votes();
	for (unsigned i = 0; i < sizeof(up) / sizeof(up[0]); i++) {
		char name[64];
		gcc_up_off = up[i].off;
		gcc_up_val = up[i].val;
		sleep_for(5);
		check(ss3_entries == 0, "no system state with a device's clock on");
		snprintf(name, sizeof(name), " %s!(%#x:%#x)", up[i].who, up[i].off, up[i].off == 0x5214c ? up[i].val ^ 5u : up[i].val);
		says(name);
	}
	gcc_up_off = 0x52008;
	gcc_up_val = 1u << 22;                          /* a serial engine: said, no bar */
	sleep_for(30);
	check(ss3_entries != 0, "the system state once they are off");
	says(" qup(0x52008:0x400000)");
	says("up in 22 sleeps: ufs 9 usb 8 pcie 4");
}

/* Awake, the first cluster does WFI only, whatever the idle level. */
static void
s_awake_wfi(void)
{
	cpu_idle3 = true;
	boot();
	const unsigned at_boot = boot_cpu_suspends;
	idle_awake(20);
	check(boot_cpu_suspends == at_boot, "no CPU_SUSPEND of cpu0-5 while awake");
	votes();
	sleep_for(60);
	check(collapsed_ticks > slept / 100 * 90, "and CX is off asleep");
}

static const struct { const char *name; void (*fn)(void); } scenarios_0228[] = {
	{ "every-cpu", s_every_cpu }, { "first-lost", s_first_lost }, { "after-first-lost", s_after_first_lost },
	{ "first-lost-prime", s_first_lost_prime }, { "first-lost-boot-cpu", s_first_lost_boot_cpu }, { "after-prime-lost", s_after_prime_lost },
	{ "after-prime-lost-idle", s_after_prime_lost_idle }, { "late-cpu", s_late_cpu }, { "threadless-cpu", s_threadless_cpu },
	{ "offline-cpu", s_offline_cpu }, { "stuck-in-park", s_stuck_in_park },
	{ "driver-hold", s_driver_hold }, { "secure-call", s_secure_call }, { "secure-call-stays", s_secure_call_stays },
	{ "secure-call-begins", s_secure_call_begins }, { "secure-call-asleep", s_secure_call_asleep },
	{ "busy-cpu", s_busy_cpu }, { "busy-cpu-always", s_busy_cpu_always },
	{ "first-again", s_first_again }, { "no-record", s_no_record }, { "lost-sleep", s_lost_sleep }, { "shallow", s_shallow }, { "alarm-late", s_alarm_late },
	{ "long-timer", s_long_timer }, { "wake-watch", s_wake_watch }, { "own-side", s_own_side }, { "display", s_display },
	{ "display-unread", s_display_unread }, { "devices", s_devices }, { "awake-wfi", s_awake_wfi },
	{ "bluetooth", s_bluetooth }, { "bluetooth-off", s_bluetooth_off }, { "bluetooth-key", s_bluetooth_key },
};

static const struct { const char *name; void (*fn)(void); } scenarios[] = {
	{ "residency", s_residency }, { "short-plug", s_short_plug }, { "short-plug-at-entry", s_short_plug_at_entry },
	{ "plug-dsp", s_plug_dsp }, { "unplug", s_unplug }, { "lid-reopens", s_lid_reopens }, { "lid-late", s_lid_late },
	{ "rtc-carry", s_rtc_carry }, { "scheduled", s_scheduled }, { "concurrent", s_concurrent }, { "concurrent-plug", s_concurrent_plug }, { "short-press", s_short_press },
	{ "keyboard", s_keyboard }, { "keyboard-closed", s_keyboard_closed }, { "foreign", s_foreign }, { "empty-line", s_empty_line },
	{ "busy-tcs", s_busy_tcs }, { "driver-votes", s_driver_votes }, { "soccp", s_soccp }, { "denied", s_denied }, { "cancel", s_cancel }, { "record", s_record }, { "reserve", s_reserve },
	{ "seed-map", s_seed_map }, { "seed-magic", s_seed_magic }, { "flush-sync", s_flush_sync },
	{ "late-reap", s_late_reap }, { "late-irq", s_late_irq }, { "disarm-ss3", s_disarm_ss3 },
#ifndef PIANO_NO_RPMH
	{ "proxy-late-kernel", s_proxy_late_kernel }, { "proxy-late-direct", s_proxy_late_direct },
	{ "proxy-late-overlap", s_proxy_late_overlap }, { "proxy-release-retry", s_proxy_release_retry },
	{ "icc-slot-reuse", s_icc_slot_reuse }, { "icc-kernel-reuse", s_icc_kernel_reuse },
	{ "cdsp-kernel-reuse", s_cdsp_kernel_reuse },
	{ "late-explicit-wake", s_late_explicit_wake }, { "icc-explicit-wake", s_icc_explicit_wake },
	{ "icc-cleanup-wake", s_icc_cleanup_wake },
#endif
	{ "pdc-open-fail", s_pdc_open_fail },
};

int
main(int argc, char **argv)
{
	cx_stays = argc > 2 && strcmp(argv[2], "wfi") == 0;
	setvbuf(stdout, NULL, _IOLBF, 0);
	setrlimit(RLIMIT_CPU, &(struct rlimit){ 20, 20 });      /* a run takes well under a second */
	for (unsigned i = 0; i < sizeof(scenarios_0228) / sizeof(scenarios_0228[0]); i++) {     /* `0228` lists these */
		if (argc == 2 && strcmp(argv[1], "0228") == 0) {
			puts(scenarios_0228[i].name);
		} else if (argc > 1 && strcmp(argv[1], scenarios_0228[i].name) == 0) {
			scenario = scenarios_0228[i].name;
			scenarios_0228[i].fn();
			printf("%s %s: %d checks, %d failed\n", failures ? "FAILED" : "ok", scenario, checks, failures);
			return failures != 0;
		}
	}
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (argc < 2) {
			puts(scenarios[i].name);
		} else if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenario = scenarios[i].name;
			scenarios[i].fn();
			printf("%s %s: %d checks, %d failed; steps %s\n", failures ? "FAILED" : "ok", scenario, checks, failures, trace_text);
			return failures != 0;
		}
	}
	return argc < 2 || strcmp(argv[1], "0228") == 0 ? 0 : 2;
}
