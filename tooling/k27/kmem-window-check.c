/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * kmem-window-check.c: the kernel map's free window at kmem_range_init against the claims it must hand out, for the
 * layout the k27 line links today (the static kernel at -64 GiB, 0xfffffff007004000) and for the two fixes of the
 * 23.1 GB pad2 L0 panic (kmem_range_init, vm_kern.c:3274, "hole 0x216768000 < size 0x55555554e41cc000"):
 *
 *   A  k27 0142: the static kernel relinked at the bottom of the window (0xffffffe001004000). The kernel image, the
 *      DRAM aperture and the aperture of the memory outside the span all lie below the low globals (-64 GiB); the
 *      kmem hole is [LOW_GLOBAL_BASE + 8 MiB, VREGION1_START) less the kmapoff guard, whatever the RAM.
 *   B  no layout change: the zones VA claim 12 -> 8 GiB (ZONE_MAP_MAX 8 -> 5 GiB) and the compressor pool capped.
 *
 * Every row at the physmap slide the boot drew and at the worst slide (ARM64_PHYSMAP_SLIDE_RANGE, 1 GiB). The model
 * and its constants are the ones private/host-checks/20261207-memory/kmem_range_23g_check.c (REA-kmem-range-23g.md)
 * read off the pinned tree: kmem_add_extra_claims (vm_kern.c:3055-3179: free = hole - claims, UNSIGNED, /3 with
 * KERNEL_PTR_SPLIT off), the claim sizes (zalloc.c, vm_compressor.c, bsd_init.c, unix_startup.c, uipc_mbuf.c,
 * ipc_init.c), VM_MIN/VM_MAX (mach/arm/vm_param.h non-CTRR), VREGION1 (pmap.c), the aperture (arm_vm_init.c).
 * The pad2 L0 span is re-pinned from the panic, so the "before" row reproduces 0x55555554e41cc000 bit for bit.
 *
 *   cc -std=c11 -O2 -Wall -Wextra -Werror -o kmem-window-check kmem-window-check.c && ./kmem-window-check
 *
 * Exit status 0 when every assertion holds: before = the panic reproduced and the observed boots boot; A and B pass
 * every row they are meant for (see the table at the end). tooling/k27/test-kmem-window-check.py runs it.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#define PAGE_SIZE       4096ull                     /* 4 KiB pages: pmap entries x 4096 = RAM on the L0 dump */
#define round_page(x)   (((x) + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1))
#define trunc_page(x)   ((x) & ~(PAGE_SIZE - 1))
#define KiB(x)          ((0ull + (x)) << 10)
#define MiB(x)          ((0ull + (x)) << 20)
#define GiB(x)          ((0ull + (x)) << 30)
#define L1_SIZE         GiB(1)                      /* 4 KiB granule: one L1 entry maps 1 GiB */
#define ROUND_L1(x)     (((x) + L1_SIZE - 1) & ~(L1_SIZE - 1))
#define TO_GIB(x)       ((double)(x) / (double)GiB(1))
#define S_GIB(x)        ((double)(int64_t)(x) / (double)GiB(1))

/* The kernel's VA window: mach/arm/vm_param.h non-CTRR, T1SZ_BOOT 26 (proc_reg.h). */
#define VM_MIN          0xffffffe000000000ull       /* -128 GiB */
#define VM_MAX          0xfffffffbffffffffull       /* top - 16 GiB */
#define LOW_GLOBAL_BASE 0xfffffff000000000ull       /* -64 GiB, pmap.h non-large; KERNEL_PMAP_HEAP_RANGE_START */
#define LOW_GLOBAL_VR   MiB(8)                      /* pmap_virtual_region region 2 on 4 KiB pages */
#define VREGION1_START  ((VM_MAX & 0xFFFFFFFFC0000000ull) - KiB(32))

/* Where the collection links: today, and k27 0142 (A). DarwinBoot's L0 VirtualBase = the base rounded down to 2 MiB
 * (0006: Kernel.Base - (Kernel.Base & (BLOCK_SIZE - 1))): both keep the collection 0x4000 into its 2 MiB block. */
#define LINK_TODAY      0xfffffff007004000ull
#define LINK_A          0xffffffe001004000ull
#define VIRT_BASE(l)    ((l) & ~(MiB(2) - 1))
#define REGION0_START(l) (VIRT_BASE(l) & ~(MiB(8) - 1))   /* pmap_virtual_region region 0, 4 KiB pages */

#define STATIC_KERNEL   MiB(100)                    /* text+data+PLKSEG estimate (REA hypothesis; folded into the L0 pin) */
#define PTOV_SLACK      (8 * MiB(2))                /* PTOV_TABLE_SIZE x ARM_TT_TWIG_SIZE, arm_vm_init.c */
#define SLIDE_MAX       GiB(1)                      /* ARM64_PHYSMAP_SLIDE_RANGE */
#define KMAPOFF_MAX     (512 * PAGE_SIZE)           /* kmem_fuzz_start's guard, at most 512 pages */
#define EARLY_DYNAMIC   GiB(4)                      /* k27 0142: early dynamic VA kept above the static region */
#define BOOTSTRAP_POOL  64                          /* k27 0135: BOOTSTRAP_TABLE_SIZE pages */

/* zalloc.c piano branch: today and B. */
#define ZONE_MAP_VA_TODAY  GiB(12)
#define ZONE_MAP_MAX_TODAY GiB(8)
#define ZONE_MAP_VA_B      GiB(8)
#define ZONE_MAP_MAX_B     GiB(5)
#define CONFIG_ZONE_MAP_MIN 120586240ull
#define POOL_CAP_B         GiB(5)                   /* B: piano_vm_compressor_pool_default never above 5 GiB */

struct claims_cfg { uint64_t zone_va, zone_max, pool_cap; };
static const struct claims_cfg TODAY = { ZONE_MAP_VA_TODAY, ZONE_MAP_MAX_TODAY, 0 };
static const struct claims_cfg VARIANT_B = { ZONE_MAP_VA_B, ZONE_MAP_MAX_B, POOL_CAP_B };

static uint64_t wired_zone_max(uint64_t sane, const struct claims_cfg *c)
{
	uint64_t zsize = (sane >> 2) + (sane >> 3);                 /* zalloc.c zone_set_map_sizes: 3/8 of sane_size */
	if (zsize < CONFIG_ZONE_MAP_MIN) zsize = CONFIG_ZONE_MAP_MIN;
	if (zsize > sane >> 1)           zsize = sane >> 1;
	if (zsize > c->zone_max)         zsize = c->zone_max;       /* the console's "zonemap size reduced" NOTE */
	return trunc_page(zsize);
}

static uint64_t zone_meta_claim(uint64_t sane, const struct claims_cfg *c)
{
	uint64_t bits = round_page(wired_zone_max(sane, c) / (8 * 16));                 /* zone_bits_size */
	uint64_t meta = round_page((c->zone_va / PAGE_SIZE) * 64) + 2 * KiB(64);         /* ~64 B per page (estimate) */
	return meta + bits;
}

static uint64_t compressor_pool(uint64_t max_mem, const struct claims_cfg *c)
{
	uint64_t pool = max_mem * 6144 / 13308;                     /* k27 0137 piano_vm_compressor_pool_default */
	if (pool < GiB(2)) pool = GiB(2);
	if (c->pool_cap && pool > c->pool_cap) pool = c->pool_cap;
	return pool;
}

static uint64_t compressor_claim(uint64_t max_mem, const struct claims_cfg *c)
{
	uint64_t alloc = KiB(64) + PAGE_SIZE;                       /* c_seg_allocsize, vm_compressor.c */
	uint64_t segs = compressor_pool(max_mem, c) / alloc;
	return round_page(16 * segs) + alloc * segs + KiB(64);     /* c_segments + c_buffers + seg buf */
}

static uint64_t claims_total(uint64_t max_mem, const struct claims_cfg *c)
{
	uint64_t t = c->zone_va;                                    /* "zones" static claim */
	t += zone_meta_claim(max_mem, c);                           /* "zone_meta" */
	t += 33 * (MiB(1) + 2 * PAGE_SIZE);                         /* bsd_pageable */
	t += round_page((16384 + 16384 / 2 + 2048) * 512);          /* bufferhdr (sizeof(struct buf) ~512, estimate) */
	t += (max_mem < GiB(16) ? MiB(128) : MiB(256));             /* mb */
	t += MiB(32) + MiB(8);                                      /* ipc maps */
	t += compressor_claim(max_mem, c);                          /* "compressor" */
	t += GiB(1);                                                /* kmem_io */
	return t;
}

/* vm_kern.c:3090-3158 with kmem_ptr_ranges = 1: what the panic message prints as the claim's size. */
static void extra_claims(uint64_t hole, uint64_t claims, uint64_t *free, uint64_t *ptr, uint64_t *priv)
{
	uint64_t f = hole - claims;                                 /* unsigned: wraps when the claims exceed the hole */
	uint64_t p = round_page(f / 3);
	*free = f; *ptr = p; *priv = trunc_page((f - p) / 2);
}

/* start.s's create_bootstrap_mapping (k27 0135): one L2 page per 512 twig entries, the first short by the offset. */
static unsigned l2_pages(uint64_t vbase, uint64_t entries)
{
	uint64_t left = 512 - ((vbase >> 21) & 511);
	unsigned pages = 0;
	while (entries > 0) {
		pages++;
		entries -= entries < left ? entries : left;
		left = 512;
	}
	return pages;
}

/* The pool start.s takes for the header-to-window-end mapping, V=P and KVA: two roots, the L2 pages, the level-0 table. */
static unsigned bootstrap_pages(uint64_t window_base, uint64_t window_bytes, uint64_t link)
{
	uint64_t pa = window_base + (link & (MiB(2) - 1));         /* the memory plan keeps the base's offset in its block */
	uint64_t entries = (window_base + window_bytes - pa) >> 21;
	return 3 + l2_pages(pa, entries) + l2_pages(link, entries);
}

enum layout { BEFORE, A, B };
static const char *const LAYOUT[] = { "before", "A", "B" };

struct row {
	const char *name;
	uint64_t max_mem;          /* sane_size = max_mem: what the VM scales the claims by */
	uint64_t span;             /* aperture VA span at the slide that boot drew (0 for the rows below) */
	uint64_t dram;             /* the unit's DRAM: what is not managed can be outside memory */
	uint64_t window_base, window_bytes;     /* start.s's mapping (k27 0135) */
	int before;                /* observed today: 1 boots, -1 panics, 0 no observation */
	bool a, b;                 /* the variant must pass this row (both slides, B with a 2 GiB margin) */
};

struct result { uint64_t hole, claims, free, ptr, priv, dyn, top, bytes_mapped; unsigned pages; bool fits, below; };

static struct result evaluate(const struct row *r, enum layout l, uint64_t slide)
{
	struct result x = { 0 };
	const uint64_t link = l == A ? LINK_A : LINK_TODAY;
	x.claims = claims_total(r->max_mem, l == B ? &VARIANT_B : &TODAY);
	x.dyn = link + STATIC_KERNEL + r->span + slide + PTOV_SLACK;          /* dynamic_memory_begin */
	x.bytes_mapped = x.dyn - VIRT_BASE(link);
	x.pages = bootstrap_pages(r->window_base, r->window_bytes, link);
	if (l == A) {
		/* k27 0142: the outside aperture 4 GiB above the static region; everything ends below the low globals. */
		uint64_t outside = r->dram > r->max_mem ? r->dram - r->max_mem : 0;
		x.top = ROUND_L1(x.dyn) + EARLY_DYNAMIC + outside;
		x.below = x.top <= LOW_GLOBAL_BASE && REGION0_START(link) > VM_MIN;
		x.hole = VREGION1_START - (LOW_GLOBAL_BASE + LOW_GLOBAL_VR) - KMAPOFF_MAX;
	} else {
		x.below = true;
		x.hole = x.dyn < VREGION1_START - KMAPOFF_MAX ? VREGION1_START - x.dyn - KMAPOFF_MAX : 0;
	}
	extra_claims(x.hole, x.claims, &x.free, &x.ptr, &x.priv);
	x.fits = x.below && x.hole >= x.claims;
	return x;
}

int main(void)
{
	const uint64_t observed = 0x55555554e41cc000ull;       /* the L0 panic's claim size */
	const uint64_t panic_hole = 0x216768000ull;
	int failures = 0;

	/* 1. The underflow magnitudes that reproduce the panic's claim (REA section 2). */
	uint64_t e0 = 3 * (0x5555555555555555ull - observed), lo = 0, hi = 0;
	bool found = false;
	for (uint64_t e = e0 - KiB(16); e < e0 + KiB(16); e++) {
		uint64_t f, p, d;
		extra_claims(0, e, &f, &p, &d);
		if (d == observed) { if (!found) lo = e; hi = e; found = true; }
	}
	printf("reverse-solve: E in [%llu, %llu] (%.3f GiB) reproduces claim 0x%llx: %s\n", (unsigned long long)lo,
	    (unsigned long long)hi, TO_GIB(lo), (unsigned long long)observed, found ? "yes" : "NO");
	failures += !found;

	struct row rows[] = {
		{ "pad2 L0 23.1GB universal", 23272865792ull, 0, GiB(24), 0x880000000ull, 0x580000000ull - MiB(4), -1, true, true },
		{ "pad2 L2 13.95GB",          13954449408ull, 14200000000ull, GiB(24), 0x880000000ull, 0x380000000ull - MiB(4), 1, true, false },
		{ "pad1 L0 14.7GB",           15435000000ull, 15435000000ull, GiB(16), 0x880000000ull, 0x380000000ull - MiB(4), 1, true, false },
		{ "24GB all RAM, PA span",    24000000000ull, 0xe00000000ull - 0x880000000ull, GiB(24), 0x880000000ull, 0x580000000ull - MiB(4), 0, true, false },
		{ "24GB all RAM, L0 model",   24000000000ull, 0, GiB(24), 0x880000000ull, 0x580000000ull - MiB(4), 0, true, false },
		{ "stress: span = all PA",    24000000000ull, 0xe00000000ull - 0x80000000ull, GiB(24), 0x880000000ull, 0x580000000ull - MiB(4), 0, true, false },
	};
	const unsigned n = sizeof(rows) / sizeof(rows[0]);

	/* 2. Pin the L0 span from the panic: free = H - T wrapped to -E, H = window above dynamic_memory_begin. */
	const uint64_t t0 = claims_total(rows[0].max_mem, &TODAY), h0 = t0 - lo;
	rows[0].span = VREGION1_START - KMAPOFF_MAX - (LINK_TODAY + STATIC_KERNEL + PTOV_SLACK) - h0;
	rows[4].span = rows[0].span + (rows[4].max_mem - rows[0].max_mem);
	printf("pad2 L0 pinned: T=%llu (%.2f GiB) H=%llu (%.2f GiB) -> aperture span %.2f GiB (the boot's slide included);"
	    " panic hole 0x%llx = window left when kmem_data_private was placed\n", (unsigned long long)t0, TO_GIB(t0),
	    (unsigned long long)h0, TO_GIB(h0), TO_GIB(rows[0].span), (unsigned long long)panic_hole);

	/* 3. Every row, every layout, at the boot's slide (0 here: the L0 pin includes it) and at the worst slide. */
	printf("\n%-26s %-6s %-5s %9s %9s %12s %-18s %9s %8s %5s  %s\n", "row", "layout", "slide", "H GiB", "T GiB",
	    "free GiB", "priv (panic size)", "dyn GiB", "top GiB", "pool", "verdict");
	for (unsigned i = 0; i < n; i++) {
		const struct row *r = &rows[i];
		for (int l = BEFORE; l <= B; l++) {
			struct result at[2];
			for (int w = 0; w < 2; w++) {
				const struct result x = at[w] = evaluate(r, (enum layout)l, w ? SLIDE_MAX : 0);
				const bool wraps = x.hole < x.claims;
				char free_text[32];
				if (wraps) snprintf(free_text, sizeof(free_text), "WRAP");
				else snprintf(free_text, sizeof(free_text), "%+.2f", S_GIB(x.free));
				const char *verdict = !x.below ? "PANIC (aperture reaches the heap)"
				    : x.fits ? "boots" : x.priv == observed ? "PANIC, claim == 0x55555554e41cc000 bit for bit"
				    : "PANIC (claim > hole)";
				printf("%-26s %-6s %-5s %9.2f %9.2f %12s 0x%016llx %9.2f %8.2f %5u  %s\n", r->name, LAYOUT[l],
				    w ? "worst" : "boot", TO_GIB(x.hole), TO_GIB(x.claims), free_text, (unsigned long long)x.priv,
				    S_GIB(x.dyn), l == A ? S_GIB(x.top) : 0.0, x.pages, verdict);
			}
			const struct result *boot = &at[0], *worst = &at[1];
			if (l == BEFORE && i == 0 && !(boot->priv == observed && boot->free == 0 - lo)) {
				printf("  FAIL: the before row does not reproduce the L0 panic\n"); failures++;
			}
			if (l == BEFORE && r->before == 1 && !boot->fits) {
				printf("  FAIL: the before row panics but the unit booted\n"); failures++;
			}
			if (l == A && r->a && !(boot->fits && worst->fits)) {
				printf("  FAIL: A must fit this row at every slide\n"); failures++;
			}
			if (l == A && r->a && worst->pages > BOOTSTRAP_POOL) {
				printf("  FAIL: start.s's pool (%u pages) is short: %u\n", BOOTSTRAP_POOL, worst->pages); failures++;
			}
			if (l == B && r->b && !(worst->fits && worst->hole - worst->claims >= GiB(2))) {
				printf("  FAIL: B must leave 2 GiB at the worst slide\n"); failures++;
			}
		}
		const struct result before = evaluate(r, BEFORE, SLIDE_MAX), after = evaluate(r, A, SLIDE_MAX);
		printf("  bootstrap: bytes_mapped = dynamic_memory_begin - gVirtBase = %.2f GiB before, %.2f GiB after (worst slide);"
		    " start.s pool %u pages before, %u after (of %u)\n", TO_GIB(before.bytes_mapped), TO_GIB(after.bytes_mapped),
		    before.pages, after.pages, BOOTSTRAP_POOL);
		if (before.bytes_mapped != after.bytes_mapped || after.pages > before.pages) {
			printf("  FAIL: the relink is not relative for start.s\n"); failures++;
		}
		if (r->a && !(after.dyn < LOW_GLOBAL_BASE)) {
			printf("  FAIL: A puts dynamic_memory_begin at or above LOW_GLOBAL_BASE\n"); failures++;
		}
	}

	/* 4. A's ceiling: the largest aperture span that still ends below the low globals at the worst slide. */
	uint64_t ceiling = 0;
	for (uint64_t span = 0; span < GiB(64); span += MiB(64)) {
		const struct row probe = { "probe", GiB(24), span, GiB(24), 0x880000000ull, 0x580000000ull - MiB(4), 0, false, false };
		if (evaluate(&probe, A, SLIDE_MAX).below) ceiling = span;
	}
	printf("\nA: hole %.2f GiB whatever the RAM; static region + aperture fit below -64 GiB up to an aperture span of"
	    " %.2f GiB (worst slide, no outside memory)\n", TO_GIB(evaluate(&rows[0], A, 0).hole), TO_GIB(ceiling));

	/* 5. What B costs: the compressor pool and the wired zone limit. */
	const uint64_t costs[][2] = { { 15435000000ull, 0 }, { 23272865792ull, 0 }, { 24000000000ull, 0 } };
	for (unsigned i = 0; i < sizeof(costs) / sizeof(costs[0]); i++) {
		const uint64_t m = costs[i][0];
		printf("B cost at %.2f GB managed: compressor pool %.2f -> %.2f GiB, wired zones max %.2f -> %.2f GiB,"
		    " zones VA 12 -> 8 GiB\n", (double)m / 1e9, TO_GIB(compressor_pool(m, &TODAY)),
		    TO_GIB(compressor_pool(m, &VARIANT_B)), TO_GIB(wired_zone_max(m, &TODAY)), TO_GIB(wired_zone_max(m, &VARIANT_B)));
	}
	printf("\n%s: %d failure(s)\n", failures ? "FAIL" : "PASS", failures);
	return failures ? 1 : 0;
}
