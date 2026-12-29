/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 the UniXNU-piano contributors.
 *
 * Host test of osfmk/arm64/piano_rpmh.h (k27 0205), written for this tree from the header's interface and Linux's protocol
 * (tcs.h, cmd-db.c, rpmh.c, rpmh-rsc.c, bcm-voter.c): the cmd-db reader, the sleep and wake table, the planner of the two sets, the
 * SoCCP's gate and one ACTIVE transfer against a register model.
 */
#include <stdio.h>
#include <string.h>

#include "piano_rpmh.h"

static unsigned checks, failures;
#define CHECK(x) do { checks++; if (!(x)) { failures++; printf("test_rpmh.c:%d: %s\n", __LINE__, #x); } } while (0)

#define NONE UINT32_MAX
#define BCM(valid, x, y) PIANO_BCM_TCS_CMD(0, valid, x, y)
#define COMMIT PIANO_BCM_COMMIT_BIT

/* A cmd-db blob: an ARC and a BCM resource. */
enum { MMCX = 0x30080, XO = 0x30090, CX = 0x30000, SH0 = 0x50000, MC0 = 0x50004, MM0 = 0x50008, SN0 = 0x5000c, XX9 = 0x50010 };
struct aux { uint32_t unit; uint16_t width; uint8_t vcd, reserved; };
struct blob {
	struct piano_cmddb_header h;
	struct piano_cmddb_entry arc[3], bcm[5];
	struct aux aux[5];
};

static struct piano_cmddb_entry
entry(const char *name, uint32_t addr, uint16_t len, uint16_t offset)
{
	struct piano_cmddb_entry e = { .addr = addr, .len = len, .offset = offset };
	memcpy(e.id, name, strlen(name));
	return e;
}

static void
make_blob(struct blob *b)
{
	static const uint8_t magic[4] = { 0xdb, 0x30, 0x03, 0x0c };
	memset(b, 0, sizeof(*b));
	memcpy(b->h.magic, magic, 4);
	const uint16_t base = sizeof(b->h);
	b->h.header[0] = (struct piano_cmddb_rsc_hdr){ .slv_id = PIANO_CMD_DB_SLV_ARC, .header_offset = offsetof(struct blob, arc) - base,
		                                       .data_offset = offsetof(struct blob, aux) - base, .cnt = 3 };
	b->h.header[1] = (struct piano_cmddb_rsc_hdr){ .slv_id = PIANO_CMD_DB_SLV_BCM, .header_offset = offsetof(struct blob, bcm) - base,
		                                       .data_offset = offsetof(struct blob, aux) - base, .cnt = 5 };
	b->arc[0] = entry("cx.lvl", CX, 0, 0);
	b->arc[1] = entry("mmcx.lvl", MMCX, 0, 0);
	b->arc[2] = entry("xo.lvl", XO, 0, 0);
	b->bcm[0] = entry("SH0", SH0, 8, 0);
	b->bcm[1] = entry("MC0", MC0, 8, 8);
	b->bcm[2] = entry("MM0", MM0, 8, 16);
	b->bcm[3] = entry("SN0", SN0, 8, 24);
	b->bcm[4] = entry("XX9", XX9, 8, 32);
	b->aux[0] = (struct aux){ 1000, 16, 2, 0 };
	b->aux[1] = (struct aux){ 1000, 4, 1, 0 };
	b->aux[2] = (struct aux){ 1000, 32, 2, 0 };
	b->aux[3] = (struct aux){ 1000, 16, 0, 0 };
	b->aux[4] = (struct aux){ 1000, 16, 3, 0 };
}

static struct piano_rpmh_cache_entry *
find(struct piano_rpmh_cache *c, uint32_t addr)
{
	for (uint32_t i = 0; i < c->count; i++) {
		if (c->entries[i].addr == addr) {
			return &c->entries[i];
		}
	}
	return NULL;
}

/* The word a set gives ADDR (0 or 1 of them); *n counts how often the set names it. */
static uint32_t
word(const struct piano_rpmh_tcs_batch b[2], uint32_t addr, unsigned *n)
{
	uint32_t v = NONE;
	*n = 0;
	for (unsigned t = 0; t < 2; t++) {
		for (uint32_t k = 0; k < b[t].count; k++) {
			if (b[t].cmds[k].addr == addr) {
				v = b[t].cmds[k].data;
				++*n;
			}
		}
	}
	return v;
}

static struct piano_rpmh_cache cache;
static struct piano_rpmh_flush_plan plan;
static struct blob blob;

static void
seeded(void)
{
	memset(&cache, 0, sizeof(cache));
	make_blob(&blob);
	CHECK(piano_rpmh_seed_from_cmddb(&cache, &blob, sizeof(blob)));
}

static void
test_cmddb(void)
{
	seeded();
	CHECK(cache.dirty && cache.bcm_count == 5 && cache.mmcx_addr == MMCX);
	CHECK(piano_rpmh_find_bcm_meta(&cache, SH0)->vcd == 2 && piano_rpmh_find_bcm_meta(&cache, SN0)->vcd == 0);
	CHECK(find(&cache, SH0)->keepalive && find(&cache, SH0)->wake_val == BCM(1, 1, 1) && find(&cache, SH0)->sleep_val == 0);
	CHECK(find(&cache, MM0)->bcm_withdraw && find(&cache, MM0)->wake_val == NONE && find(&cache, MM0)->sleep_val == 0);
	CHECK(find(&cache, XX9) == NULL);                       /* a BCM Linux's HLOS does not vote on is left alone */
	CHECK(find(&cache, CX)->arc_withdraw && find(&cache, CX)->sleep_val == 0 && find(&cache, CX)->wake_val == NONE);
	CHECK(find(&cache, XO)->wake_val != NONE && find(&cache, XO)->wake_val != 0);   /* XO comes back at every wake */
	char name[24];
	piano_rpmh_decode_addr(&cache, MMCX, name, sizeof(name));
	CHECK(strstr(name, "mmcx.lvl") != NULL);

	/* What is not a cmd-db, or lies outside its blob, is refused or passed over. */
	memset(&cache, 0, sizeof(cache));
	CHECK(!piano_rpmh_seed_from_cmddb(&cache, NULL, sizeof(blob)));
	CHECK(!piano_rpmh_seed_from_cmddb(&cache, (const uint8_t *)&blob + 1, sizeof(blob) - 1));
	CHECK(!piano_rpmh_seed_from_cmddb(&cache, &blob, sizeof(blob.h) - 1));
	blob.h.magic[2] ^= 1;
	CHECK(!piano_rpmh_seed_from_cmddb(&cache, &blob, sizeof(blob)));
	make_blob(&blob);
	blob.h.header[1].header_offset = 0xfff0;
	CHECK(piano_rpmh_seed_from_cmddb(&cache, &blob, sizeof(blob)) && cache.bcm_count == 0 && find(&cache, CX) != NULL);
	memset(&cache, 0, sizeof(cache));
	make_blob(&blob);
	blob.bcm[0].offset = 0xfff0;                            /* aux data outside: the BCM is known, its VCD is 0 */
	CHECK(piano_rpmh_seed_from_cmddb(&cache, &blob, sizeof(blob)) && piano_rpmh_find_bcm_meta(&cache, SH0)->vcd == 0);
}

static void
test_table(void)
{
	seeded();
	cache.dirty = false;
	/* An awake vote on a BCM loses the commit bit and is 0 asleep; the same vote again changes nothing. */
	CHECK(piano_rpmh_cache_update(&cache, PIANO_RPMH_STATE_ACTIVE, MM0, COMMIT | BCM(1, 5, 6)));
	CHECK(find(&cache, MM0)->wake_val == BCM(1, 5, 6) && find(&cache, MM0)->sleep_val == 0 && cache.dirty);
	cache.dirty = false;
	CHECK(piano_rpmh_cache_update(&cache, PIANO_RPMH_STATE_WAKE, MM0, BCM(1, 5, 6)) && !cache.dirty);
	/* A regulator's word (bit 30 is data there) is kept whole, and without a sleep vote it is in neither set. */
	CHECK(piano_rpmh_cache_update(&cache, PIANO_RPMH_STATE_ACTIVE, 0x40104, 0x40000003u));
	CHECK(find(&cache, 0x40104)->slv_id == PIANO_CMD_DB_SLV_VRM && find(&cache, 0x40104)->wake_val == 0x40000003u);
	CHECK(find(&cache, 0x40104)->sleep_val == NONE && !cache.dirty);
	CHECK(piano_rpmh_cache_update(&cache, PIANO_RPMH_STATE_SLEEP, 0x40104, 0) && cache.dirty);

	/* The boot chain's words: a keepalive's and an ARC's sleep word are not taken over, a bus vote's awake word is. */
	seeded();
	CHECK(!piano_rpmh_seed_boot_word(&cache, SH0, BCM(1, 9, 9)) && find(&cache, SH0)->wake_val == BCM(1, 1, 1));
	CHECK(!piano_rpmh_seed_boot_word(&cache, CX, 0x100) && !piano_rpmh_seed_boot_word(&cache, 0, 1));
	CHECK(piano_rpmh_seed_boot_word(&cache, MM0, COMMIT | BCM(1, 7, 7)) && find(&cache, MM0)->boot_word);
	CHECK(find(&cache, MM0)->wake_val == BCM(1, 7, 7));
	piano_rpmh_seed_tcs_slot(&cache, PIANO_RPMH_STATE_SLEEP, CX, 0x40);
	piano_rpmh_seed_tcs_slot(&cache, PIANO_RPMH_STATE_SLEEP, MM0, BCM(1, 3, 3));
	piano_rpmh_seed_tcs_slot(&cache, PIANO_RPMH_STATE_WAKE, CX, 0x40);
	CHECK(find(&cache, CX)->sleep_val == 0 && find(&cache, MM0)->sleep_val == 0 && find(&cache, CX)->wake_val == 0x40);

	/* A full table refuses a new address and still takes a known one. */
	memset(&cache, 0, sizeof(cache));
	for (uint32_t i = 0; i < PIANO_RPMH_MAX_CACHE; i++) {
		CHECK(piano_rpmh_cache_update(&cache, PIANO_RPMH_STATE_ACTIVE, 0x40000 + 4 * i, i));
	}
	CHECK(!piano_rpmh_cache_update(&cache, PIANO_RPMH_STATE_ACTIVE, 0x4f000, 1) && cache.count == PIANO_RPMH_MAX_CACHE);
	CHECK(piano_rpmh_cache_update(&cache, PIANO_RPMH_STATE_ACTIVE, 0x40000, 77) && cache.entries[0].wake_val == 77);

	/* The proxy slots are separate from the full cache and keyed by both voter and rail. */
	CHECK(piano_rpmh_own_vote(&cache, 0x40000) == 77 && piano_rpmh_own_vote(&cache, CX) == 0);
	for (uint32_t i = 0; i < PIANO_RPMH_MAX_PROXIES; ++i) {
		struct piano_rpmh_proxy *slot = piano_rpmh_proxy_slot(&cache, i, CX);
		CHECK(slot != NULL);
		*slot = (struct piano_rpmh_proxy){i, CX, i + 1};
	}
	CHECK(!piano_rpmh_proxy_slot(&cache, 0, CX + 4));
	CHECK(piano_rpmh_raised(&cache, CX, 1) == PIANO_RPMH_MAX_PROXIES);
	CHECK(piano_rpmh_raised(&cache, CX, 20) == 20 && piano_rpmh_raised(&cache, CX + 4, 1) == 1);
	struct piano_rpmh_proxy *first = piano_rpmh_proxy_slot(&cache, 0, CX);
	first->level = 0;
	CHECK(piano_rpmh_proxy_slot(&cache, 1, CX) != first);
	CHECK(piano_rpmh_proxy_slot(&cache, 1, CX + 4) == first);
}

static void
test_gate(void)
{
	unsigned n;
	seeded();
	const uint32_t path = find(&cache, SN0)->soccp_vote;
	CHECK(path == BCM(1, 1200, 1200));                      /* 1200 kB/s * 16 / 16 bytes * 1000 / 1000 */
	CHECK(find(&cache, SH0)->soccp_vote == BCM(1, 300, 1200) && find(&cache, MM0)->soccp_vote == 0);
	CHECK(piano_rpmh_seed_boot_word(&cache, MM0, BCM(1, 7, 7)));

	/* The early SoCCP image runs: its path is held asleep and the boot chain's vote stands (no command). */
	CHECK(piano_rpmh_plan_flush(&cache, 16, &plan) == KERN_SUCCESS);
	CHECK((word(plan.sleep, SN0, &n) & ~COMMIT) == path && n == 1);
	(void)word(plan.sleep, MM0, &n);
	CHECK(n == 0);
	CHECK(!piano_rpmh_soccp_gate(&cache, NONE) && !piano_rpmh_soccp_gate(&cache, 2) && !piano_rpmh_soccp_gate(&cache, 4));
	cache.dirty = false;
	CHECK(piano_rpmh_soccp_gate(&cache, PIANO_SOCCP_DSTATE_D3) && cache.dirty);
	CHECK(!piano_rpmh_soccp_gate(&cache, 1) && cache.soccp_parked);         /* open once, open for good */

	CHECK(piano_rpmh_plan_flush(&cache, 16, &plan) == KERN_SUCCESS);
	CHECK((word(plan.sleep, SN0, &n) & ~COMMIT) == 0 && n == 1);
	CHECK((word(plan.sleep, MM0, &n) & ~COMMIT) == 0 && n == 1);
	CHECK((word(plan.wake, MM0, &n) & ~COMMIT) == BCM(1, 7, 7) && n == 1);
	CHECK(word(plan.sleep, CX, &n) == 0 && n == 1);
	(void)word(plan.wake, CX, &n);
	CHECK(n == 0);                                          /* nobody named an awake value */
	CHECK(word(plan.wake, XO, &n) == find(&cache, XO)->wake_val && n == 1);

	/* MMCX kept through the sleep is in neither set. */
	CHECK(word(plan.sleep, MMCX, &n) == 0 && n == 1);
	piano_rpmh_preserve_mmcx_sleep(&cache);
	CHECK(piano_rpmh_plan_flush(&cache, 16, &plan) == KERN_SUCCESS);
	(void)word(plan.sleep, MMCX, &n);
	CHECK(n == 0);

	/* The ADSP's proxy rails wait for its handover. */
	find(&cache, CX)->is_adsp_proxy = true;
	CHECK(piano_rpmh_plan_flush(&cache, 16, &plan) == KERN_SUCCESS);
	(void)word(plan.sleep, CX, &n);
	CHECK(n == 0);
	piano_rpmh_mark_adsp_handover(&cache);
	CHECK(piano_rpmh_plan_flush(&cache, 16, &plan) == KERN_SUCCESS);
	CHECK(word(plan.sleep, CX, &n) == 0 && n == 1);
}

/* PER BCMs in each of VCDS clock domains, each with an awake vote, added in falling order. */
static void
domains(uint32_t vcds, uint32_t per)
{
	memset(&cache, 0, sizeof(cache));
	cache.soccp_parked = true;
	for (uint32_t i = vcds * per; i-- > 0;) {
		cache.bcms[cache.bcm_count++] = (struct piano_rpmh_bcm_meta){ .addr = 0x50000 + 4 * i, .vcd = (uint8_t)(i / per) };
		CHECK(piano_rpmh_cache_update(&cache, PIANO_RPMH_STATE_ACTIVE, 0x50000 + 4 * i, BCM(1, i + 1, i + 1)));
	}
}

/* Every VCD whole in one TCS, in rising order, with the commit bit on its last command only. */
static void
check_set(const struct piano_rpmh_tcs_batch b[2], uint32_t ncpt, uint32_t vcds, uint32_t per, bool wake)
{
	uint32_t next = 0;
	for (unsigned t = 0; t < 2; t++) {
		CHECK(b[t].count <= ncpt && b[t].count % per == 0);
		for (uint32_t k = 0; k < b[t].count; k++, next++) {
			const struct piano_rpmh_cmd *m = &b[t].cmds[k];
			CHECK(m->addr == 0x50000 + 4 * next);
			CHECK(((m->data & COMMIT) != 0) == (next % per == per - 1));
			CHECK((m->data & ~COMMIT) == (wake ? BCM(1, next + 1, next + 1) : 0));
			CHECK(b[t].resp_req[k] == wake && (m->wait != 0) == wake);
		}
	}
	CHECK(next == vcds * per);
}

static void
test_planner(void)
{
	static const struct { uint32_t vcds, per, ncpt; bool fits; } t[] = {
		{ 1, 1, 16, true }, { 5, 3, 16, true }, { 8, 3, 16, true }, { 10, 3, 16, true }, { 11, 3, 16, false }, { 4, 8, 16, true },
		{ 2, 5, 8, true }, { 3, 5, 8, false }, { 1, 16, 16, true }, { 1, 17, 16, false },
	};
	for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
		domains(t[i].vcds, t[i].per);
		const kern_return_t kr = piano_rpmh_plan_flush(&cache, t[i].ncpt, &plan);
		CHECK((kr == KERN_SUCCESS) == t[i].fits);
		if (kr == KERN_SUCCESS) {
			check_set(plan.sleep, t[i].ncpt, t[i].vcds, t[i].per, false);
			check_set(plan.wake, t[i].ncpt, t[i].vcds, t[i].per, true);
			CHECK(plan.total_sleep_cmds == t[i].vcds * t[i].per && plan.total_wake_cmds == plan.total_sleep_cmds);
		} else {
			CHECK(kr == KERN_RESOURCE_SHORTAGE);
		}
	}
	/* Regulators fill what is left of the two TCSes and not more. */
	domains(1, 4);
	for (uint32_t i = 0; i < 28; i++) {
		CHECK(piano_rpmh_cache_update(&cache, PIANO_RPMH_STATE_ACTIVE, 0x40000 + 4 * i, 1));
		CHECK(piano_rpmh_cache_update(&cache, PIANO_RPMH_STATE_SLEEP, 0x40000 + 4 * i, 0));
	}
	CHECK(piano_rpmh_plan_flush(&cache, 16, &plan) == KERN_SUCCESS && plan.sleep[0].count == 16 && plan.sleep[1].count == 16);
	CHECK(!plan.sleep[1].resp_req[15] && plan.wake[1].resp_req[15]);
	CHECK(piano_rpmh_cache_update(&cache, PIANO_RPMH_STATE_ACTIVE, 0x48000, 1));
	CHECK(piano_rpmh_cache_update(&cache, PIANO_RPMH_STATE_SLEEP, 0x48000, 0));
	CHECK(piano_rpmh_plan_flush(&cache, 16, &plan) == KERN_RESOURCE_SHORTAGE);
	/* An address with the same word awake and asleep needs no command. */
	domains(1, 1);
	CHECK(piano_rpmh_cache_update(&cache, PIANO_RPMH_STATE_SLEEP, 0x50000, BCM(1, 1, 1)));
	CHECK(piano_rpmh_plan_flush(&cache, 16, &plan) == KERN_SUCCESS && plan.total_sleep_cmds == 0 && plan.total_wake_cmds == 0);
}

/* The RSC's registers: a trigger's rising edge takes the enabled commands and, unless the TCS is dead, sets its interrupt. */
struct rsc {
	uint32_t reg[0x4000 / 4];
	uint32_t dead;                  /* TCSes that never complete */
	struct piano_rpmh_cmd got[32];
	uint32_t ngot;
	uint64_t us;
};

#define R(m, off) ((m)->reg[(off) / 4])

static uint32_t
rsc_rd(void *ctx, uint32_t off)
{
	return R((struct rsc *)ctx, off);
}

static void
rsc_wr(void *ctx, uint32_t off, uint32_t val)
{
	struct rsc *m = ctx;
	const uint32_t old = R(m, off);
	if (off == PIANO_RPMH_TCS_OFFSET + PIANO_RSC_IRQ_CLEAR) {
		R(m, PIANO_RPMH_TCS_OFFSET + PIANO_RSC_IRQ_STATUS) &= ~val;
		return;
	}
	R(m, off) = val;
	for (uint32_t t = 0; t < PIANO_RPMH_TOTAL_TCS; t++) {
		if (off != piano_rpmh_tcs_off(t, PIANO_RSC_TCS_CONTROL) || (val & ~old & PIANO_RSC_TCS_AMC_TRIGGER) == 0) {
			continue;
		}
		CHECK((val & PIANO_RSC_TCS_AMC_ENABLE) != 0 && (old & PIANO_RSC_TCS_AMC_ENABLE) != 0);  /* enabled first, then triggered */
		for (uint32_t c = 0; c < PIANO_RPMH_MAX_NCPT; c++) {
			if ((R(m, piano_rpmh_tcs_off(t, PIANO_RSC_TCS_CMD_ENABLE)) >> c & 1) != 0) {
				m->got[m->ngot++] = (struct piano_rpmh_cmd){ R(m, piano_rpmh_tcs_cmd_off(t, c, PIANO_RSC_TCS_CMD_ADDR)),
					                                     R(m, piano_rpmh_tcs_cmd_off(t, c, PIANO_RSC_TCS_CMD_DATA)), 0 };
			}
		}
		if ((m->dead >> t & 1) != 0) {
			R(m, piano_rpmh_tcs_off(t, PIANO_RSC_TCS_STATUS)) = 0;
		} else {
			R(m, PIANO_RPMH_TCS_OFFSET + PIANO_RSC_IRQ_STATUS) |= 1u << t;
		}
	}
}

static void
rsc_delay(void *ctx, uint32_t us)
{
	((struct rsc *)ctx)->us += us;
}

static void
test_transfer(void)
{
	static struct rsc m;
	const struct piano_rpmh_io io = { rsc_rd, rsc_wr, rsc_delay, &m };
	const struct piano_rpmh_cmd a[2] = { { 0x40104, 1, 1 }, { 0x40108, 2, 1 } }, other = { 0x40104, 0, 1 }, third = { 0x40200, 3, 1 };
	bool stuck[PIANO_RPMH_ACTIVE_TCS_CNT] = { false };
	struct piano_rpmh_tx_diag d;
	for (uint32_t t = 0; t < PIANO_RPMH_TOTAL_TCS; t++) {
		R(&m, piano_rpmh_tcs_off(t, PIANO_RSC_TCS_STATUS)) = 1;         /* idle */
	}

	CHECK(piano_rpmh_amc_send_chunk(&io, stuck, a, 0, &d) == KERN_INVALID_ARGUMENT);
	CHECK(piano_rpmh_amc_send_chunk(&io, stuck, a, PIANO_RPMH_MAX_NCPT + 1, &d) == KERN_INVALID_ARGUMENT);
	CHECK(piano_rpmh_amc_send_chunk(NULL, stuck, a, 1, &d) == KERN_INVALID_ARGUMENT && m.ngot == 0);

	CHECK(piano_rpmh_amc_send_chunk(&io, stuck, a, 2, &d) == KERN_SUCCESS);
	CHECK(m.ngot == 2 && m.got[0].addr == a[0].addr && m.got[0].data == 1 && m.got[1].addr == a[1].addr && m.got[1].data == 2);
	CHECK(d.tcs == 0 && d.rb_addr == a[0].addr && !stuck[0]);
	/* The TCS is given back as it was: no trigger, no enabled command, its interrupt cleared and masked. */
	CHECK(R(&m, piano_rpmh_tcs_off(0, PIANO_RSC_TCS_CONTROL)) == 0 && R(&m, piano_rpmh_tcs_off(0, PIANO_RSC_TCS_CMD_ENABLE)) == 0);
	CHECK(R(&m, PIANO_RPMH_TCS_OFFSET + PIANO_RSC_IRQ_STATUS) == 0 && R(&m, PIANO_RPMH_TCS_OFFSET + PIANO_RSC_IRQ_ENABLE) == 0);

	/* A stale CMD_STATUS says nothing: without a fresh interrupt the transfer times out after 100 ms and its TCS is left alone. */
	m.ngot = 0;
	m.us = 0;
	m.dead = 1;
	R(&m, piano_rpmh_tcs_cmd_off(0, 0, PIANO_RSC_TCS_CMD_STATUS)) = PIANO_RSC_CMD_STATUS_COMPL;
	CHECK(piano_rpmh_amc_send_chunk(&io, stuck, a, 1, &d) == KERN_OPERATION_TIMED_OUT && stuck[0] && d.waited_us == 100000);
	CHECK(m.us >= 100000 && m.us < 110000);
	/* It still carries 0x40104 = 1: another word for that address is refused, the same word and another address go out on TCS 1. */
	m.ngot = 0;
	CHECK(piano_rpmh_amc_send_chunk(&io, stuck, &other, 1, &d) == KERN_RESOURCE_SHORTAGE && m.ngot == 0);
	CHECK(piano_rpmh_amc_send_chunk(&io, stuck, a, 1, &d) == KERN_SUCCESS && d.tcs == 1);
	CHECK(piano_rpmh_amc_send_chunk(&io, stuck, &third, 1, &d) == KERN_SUCCESS && d.tcs == 1 && m.ngot == 2);
	/* None free: refused without a write. */
	stuck[1] = stuck[2] = true;
	CHECK(piano_rpmh_amc_send_chunk(&io, stuck, &third, 1, &d) == KERN_RESOURCE_SHORTAGE && m.ngot == 2);
	/* The sleep and wake TCSes are never used for an ACTIVE transfer. */
	for (uint32_t t = PIANO_RPMH_SLEEP_TCS_BASE; t < PIANO_RPMH_TOTAL_TCS; t++) {
		CHECK(R(&m, piano_rpmh_tcs_off(t, PIANO_RSC_TCS_CMD_ENABLE)) == 0 && R(&m, piano_rpmh_tcs_off(t, PIANO_RSC_TCS_CONTROL)) == 0);
	}
}

int
main(void)
{
	test_cmddb();
	test_table();
	test_gate();
	test_planner();
	test_transfer();
	printf("test_rpmh: %u checks, %u failures\n", checks, failures);
	return failures != 0;
}
