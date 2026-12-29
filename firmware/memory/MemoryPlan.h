// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef DARWINBOOT_MEMORY_PLAN_H
#define DARWINBOOT_MEMORY_PLAN_H

// A boot-time, per-unit memory plan. This header deliberately has no EDK2 or libc dependency: the production FDT parser,
// range arithmetic and final-map filter are also the host test implementation. Ranges are [base, base + size).

#define MEMORY_PLAN_VERSION             1u
#define MEMORY_PLAN_LEVEL_L0            0u
#define MEMORY_PLAN_LEVEL_REFUSE        255u
#define MEMORY_PLAN_PAGE                0x1000ULL
#define MEMORY_PLAN_BLOCK               0x200000ULL
#define MEMORY_PLAN_4G                  0x100000000ULL
#define MEMORY_PLAN_MIN_WINDOW          0xc0000000ULL       // 3 GiB
#define MEMORY_PLAN_PRAM_SIZE           0x100000ULL
#define MEMORY_PLAN_PRAM_BELOW_TOP      0x200000ULL         // /pram starts this far under MAIN's end (its 1 MiB, then 1 MiB unmanaged); the window ends at /pram's start
#define MEMORY_PLAN_EXCLUDED_RESERVE(S) (((S) / 64ULL) > 0x2000000ULL ? ((S) / 64ULL) : 0x2000000ULL)
#define MEMORY_PLAN_MAX_BANKS           16u
#define MEMORY_PLAN_MAX_HIGH            17u                 // at most 16 excluded holes
#define MEMORY_PLAN_MAX_EXCLUDED        16u
#define MEMORY_PLAN_MAX_OUTSIDE         128u
#define MEMORY_PLAN_MAX_KEPT            16u
#define MEMORY_PLAN_MAX_EFI             512u
#define MEMORY_PLAN_MAX_FDT             0x1000000ULL
#define MEMORY_PLAN_SUMMARY_BYTES       80u
#define MEMORY_PLAN_EFI_RUNTIME         0x8000000000000000ULL

#include "PianoMemoryFdt.h"

// The two spans of the FD's PIL_Reserved row (0x89e00000, 0x19700000: EfiReservedMemoryType, UEFI never allocates there) that
// are dead after ExitBootServices when the modem is disabled or twice surveyed stopped and the ADSP is stopped: the modem span
// and the pil-tail. The node zone between them (every DT carve node: firmware homes) and the 1 MiB below the row's end stay out.
// The three gates (a) disabled mpss rows / stock rows + two stopped MPSS surveys, (b) ADSP stopped, (c) inherited DMA known; the
// spans are adopted only when all three hold (DarwinBoot 0006).
#define MEMORY_PLAN_PIL_MODEM_BASE      0x89e00000ULL
#define MEMORY_PLAN_PIL_MODEM_END       0x9b000000ULL
#define MEMORY_PLAN_PIL_TAIL_BASE       0x9ee00000ULL
#define MEMORY_PLAN_PIL_TAIL_END        0xa3400000ULL
#define MEMORY_PLAN_MAX_MPSS            2u
#define MEMORY_PLAN_PIL_MPSS            1u
#define MEMORY_PLAN_PIL_ADSP            2u
#define MEMORY_PLAN_PIL_DMA             4u
#define MEMORY_PLAN_PIL_ADOPTED         8u
#define MEMORY_PLAN_PIL_GATES           (MEMORY_PLAN_PIL_MPSS | MEMORY_PLAN_PIL_ADSP | MEMORY_PLAN_PIL_DMA)

// InheritedDma.h retains the original diagnostic word format; the ADSP-state read (AdspState.h) answers these verdicts.
#define MEMORY_PLAN_ADSP_STOPPED        0u
#define MEMORY_PLAN_ADSP_RUNNING        1u
#define MEMORY_PLAN_ADSP_UNKNOWN        2u

// Reasons retained in the DarwinBoot log.
#define MEMORY_PLAN_REASON_NONE         0u
#define MEMORY_PLAN_REASON_NO_FDT       1u
#define MEMORY_PLAN_REASON_BAD_FDT      2u
#define MEMORY_PLAN_REASON_FDT_OUTSIDE  3u
#define MEMORY_PLAN_REASON_GRANT_EFI    6u
#define MEMORY_PLAN_REASON_CAPACITY     7u
#define MEMORY_PLAN_REASON_PLACEMENT    8u
#define MEMORY_PLAN_REASON_ALIGNMENT    9u
#define MEMORY_PLAN_REASON_MAP          10u

typedef unsigned long long MEMORY_PLAN_U64;

typedef struct {
  MEMORY_PLAN_U64 base;
  MEMORY_PLAN_U64 size;
} MEMORY_PLAN_RANGE;

typedef struct {
  MEMORY_PLAN_U64 base;
  MEMORY_PLAN_U64 size;
  MEMORY_PLAN_U64 attribute;
  unsigned int type;
  unsigned int pad;
} MEMORY_PLAN_EFI_RANGE;

typedef struct {
  MEMORY_PLAN_U64 window_base;
  MEMORY_PLAN_U64 window_size;       // boot_args MemorySize; MAIN less 2 MiB (it ends at /pram's start)
  MEMORY_PLAN_U64 main_end;          // the first byte above MAIN (/pram sits 2 MiB under it)
  MEMORY_PLAN_U64 pram_base;
  MEMORY_PLAN_U64 dram_base;
  MEMORY_PLAN_U64 dram_size;         // sum of DDR banks, not the address-space span
  MEMORY_PLAN_U64 usable;            // boot_args MemorySizeActual: window_size less excluded bytes
  MEMORY_PLAN_U64 granted_bytes;
  MEMORY_PLAN_U64 held_bytes;
  MEMORY_PLAN_U64 outside_bytes;     // candidate before EBS; adopted bytes after a successful finalization
  MEMORY_PLAN_U64 stranded_bytes;    // lower high runs left out by the kernel-placement rule
  MEMORY_PLAN_U64 fdt_bytes;
  unsigned int level;
  unsigned int reason;
  unsigned int bank_count;
  unsigned int excluded_count;
  unsigned int low_count;
  unsigned int outside_count;
  unsigned int kept_count;
  unsigned int high_count;
  MEMORY_PLAN_RANGE banks[MEMORY_PLAN_MAX_BANKS];
  MEMORY_PLAN_RANGE excluded[MEMORY_PLAN_MAX_EXCLUDED];
  MEMORY_PLAN_RANGE low[MEMORY_PLAN_MAX_OUTSIDE];       // phase-A candidates, kept for phase B
  MEMORY_PLAN_RANGE outside[MEMORY_PLAN_MAX_OUTSIDE];   // phase-B final-map and inherited-DMA result
  MEMORY_PLAN_RANGE kept[MEMORY_PLAN_MAX_KEPT];         // inherited DMA inside a candidate run
  MEMORY_PLAN_RANGE high[MEMORY_PLAN_MAX_HIGH];         // allocatable runs inside the window
  // The PIL adoption (MemoryPlanFinalizePilMpss): the FDT mpss/mpss_region route rows, held by the board table and adopted as
  // the non-runtime type-0 PIL_Reserved pages inside the two spans only when the three gates pass.
  MEMORY_PLAN_RANGE pil_mpss[MEMORY_PLAN_MAX_MPSS];
  unsigned int pil_mpss_count;
  unsigned int pil_mpss_unproven;
  unsigned int pil_gate;
  MEMORY_PLAN_U64 pil_pages;
  char pil_mpss_node[32];
} MEMORY_PLAN;

static inline unsigned long long mp_min(unsigned long long a, unsigned long long b) { return a < b ? a : b; }
static inline unsigned long long mp_max(unsigned long long a, unsigned long long b) { return a > b ? a : b; }
static inline int mp_overlap(MEMORY_PLAN_RANGE a, MEMORY_PLAN_RANGE b) {
  return a.base < b.base + b.size && b.base < a.base + a.size;
}
static inline int mp_range(MEMORY_PLAN_U64 base, MEMORY_PLAN_U64 size, MEMORY_PLAN_RANGE *out) {
  if (!size || base > ~0ULL - size) { return 0; }
  out->base = base; out->size = size;
  return 1;
}
static inline int mp_add(MEMORY_PLAN_RANGE *rows, unsigned int *count, unsigned int cap,
                         MEMORY_PLAN_U64 base, MEMORY_PLAN_U64 size) {
  MEMORY_PLAN_RANGE r;
  if (!size) { return 1; }
  if (!mp_range(base, size, &r) || *count >= cap) { return 0; }
  rows[(*count)++] = r;
  return 1;
}
static inline void mp_zero(void *ptr, unsigned long long bytes) {
  unsigned char *p = (unsigned char *)ptr;
  for (unsigned long long i = 0; i < bytes; ++i) { p[i] = 0; }
}
static inline void mp_copy(void *dst, const void *src, unsigned long long bytes) {
  unsigned char *d = (unsigned char *)dst; const unsigned char *s = (const unsigned char *)src;
  for (unsigned long long i = 0; i < bytes; ++i) { d[i] = s[i]; }
}
static inline MEMORY_PLAN_U64 mp_sum(const MEMORY_PLAN_RANGE *rows, unsigned int count) {
  MEMORY_PLAN_U64 total = 0;
  for (unsigned int i = 0; i < count; ++i) { total += rows[i].size; }
  return total;
}

// Sort and merge overlapping or touching ranges. Every input must be nonempty and nonwrapping.
static inline int mp_normalize(MEMORY_PLAN_RANGE *rows, unsigned int *count) {
  unsigned int n = *count;
  for (unsigned int i = 0; i < n; ++i) {
    if (!rows[i].size || rows[i].base > ~0ULL - rows[i].size) { return 0; }
    for (unsigned int j = i; j > 0 && rows[j - 1].base > rows[j].base; --j) {
      MEMORY_PLAN_RANGE t = rows[j]; rows[j] = rows[j - 1]; rows[j - 1] = t;
    }
  }
  unsigned int out = 0;
  for (unsigned int i = 0; i < n; ++i) {
    if (out && rows[i].base <= rows[out - 1].base + rows[out - 1].size) {
      MEMORY_PLAN_U64 end = mp_max(rows[out - 1].base + rows[out - 1].size, rows[i].base + rows[i].size);
      rows[out - 1].size = end - rows[out - 1].base;
    } else {
      rows[out++] = rows[i];
    }
  }
  *count = out;
  return 1;
}

static inline int mp_append(MEMORY_PLAN_RANGE *out, unsigned int *count, unsigned int cap,
                            MEMORY_PLAN_U64 base, MEMORY_PLAN_U64 end) {
  return end <= base || mp_add(out, count, cap, base, end - base);
}

// out = left - right. Both inputs are sorted and merged; output capacity failure is never truncated.
static inline int mp_subtract(MEMORY_PLAN_RANGE *out, unsigned int *out_count, unsigned int cap,
                              const MEMORY_PLAN_RANGE *left, unsigned int left_count,
                              const MEMORY_PLAN_RANGE *right, unsigned int right_count) {
  *out_count = 0;
  for (unsigned int i = 0; i < left_count; ++i) {
    MEMORY_PLAN_U64 cursor = left[i].base, end = left[i].base + left[i].size;
    for (unsigned int j = 0; j < right_count && right[j].base < end; ++j) {
      MEMORY_PLAN_U64 rb = right[j].base, re = right[j].base + right[j].size;
      if (re <= cursor) { continue; }
      if (rb > cursor && !mp_append(out, out_count, cap, cursor, mp_min(rb, end))) { return 0; }
      if (re > cursor) { cursor = re; }
      if (cursor >= end) { break; }
    }
    if (cursor < end && !mp_append(out, out_count, cap, cursor, end)) { return 0; }
  }
  return 1;
}

static inline int mp_intersect(MEMORY_PLAN_RANGE *out, unsigned int *out_count, unsigned int cap,
                               const MEMORY_PLAN_RANGE *left, unsigned int left_count,
                               const MEMORY_PLAN_RANGE *right, unsigned int right_count) {
  *out_count = 0;
  for (unsigned int i = 0; i < left_count; ++i) {
    MEMORY_PLAN_U64 le = left[i].base + left[i].size;
    for (unsigned int j = 0; j < right_count; ++j) {
      MEMORY_PLAN_U64 re = right[j].base + right[j].size;
      MEMORY_PLAN_U64 b = mp_max(left[i].base, right[j].base), e = mp_min(le, re);
      if (b < e && !mp_add(out, out_count, cap, b, e - b)) { return 0; }
    }
  }
  return mp_normalize(out, out_count);
}

// UEFI memory types which describe DRAM (not MMIO, port space or unusable memory).
static inline int mp_efi_ram(unsigned int type) {
  return type <= 7u || type == 9u || type == 10u || type == 14u || type == 15u;
}
static inline int mp_efi_reclaimable(const MEMORY_PLAN_EFI_RANGE *d) {
  return !(d->attribute & MEMORY_PLAN_EFI_RUNTIME) &&
         (d->type == 1u || d->type == 2u || d->type == 3u || d->type == 4u || d->type == 7u);
}
static inline int mp_map_valid(const MEMORY_PLAN_EFI_RANGE *map, unsigned int count, int disjoint) {
  if (!map || !count || count > MEMORY_PLAN_MAX_EFI) { return 0; }
  for (unsigned int i = 0; i < count; ++i) {
    if (!map[i].size || (map[i].base & (MEMORY_PLAN_PAGE - 1)) || (map[i].size & (MEMORY_PLAN_PAGE - 1)) ||
        map[i].base > ~0ULL - map[i].size) { return 0; }
    if (!disjoint) continue;
    for (unsigned int j = i + 1; j < count; ++j) {
      MEMORY_PLAN_RANGE a = {map[i].base, map[i].size}, b = {map[j].base, map[j].size};
      if (mp_overlap(a, b)) { return 0; }
    }
  }
  return 1;
}

// MemoryHandoff.inc finalize_outside. Reconcile each interval at every
// descriptor boundary. A conflicting owner wins regardless of EFI map order.
// The optional held diagnostic needs unambiguous descriptor types separately.
static inline int mp_efi_runs(const MEMORY_PLAN_RANGE *grant, unsigned int grant_count,
                              const MEMORY_PLAN_EFI_RANGE *map, unsigned int count, int allocating,
                              MEMORY_PLAN_RANGE *out, unsigned int *n, unsigned int cap) {
  *n = 0;
  for (unsigned int i = 0; i < grant_count; ++i) {
    MEMORY_PLAN_U64 cursor = grant[i].base, limit = cursor + grant[i].size;
    while (cursor < limit) {
      MEMORY_PLAN_U64 next = limit;
      int present = 0, held = 0;
      for (unsigned int j = 0; j < count; ++j) {
        const MEMORY_PLAN_EFI_RANGE *d = &map[j];
        MEMORY_PLAN_U64 end = d->base + d->size;
        if (d->base > cursor) { next = mp_min(next, d->base); continue; }
        if (cursor >= end) continue;
        present = 1;
        held |= !mp_efi_reclaimable(d) || (allocating && d->type != 7u);
        next = mp_min(next, end);
      }
      if (present && !held) {
        if (*n && out[*n - 1].base + out[*n - 1].size == cursor) {
          out[*n - 1].size += next - cursor;
        } else if (!mp_add(out, n, cap, cursor, next - cursor)) { return 0; }
      }
      cursor = next;
    }
  }
  return 1;
}

static inline int mp_covered_by(MEMORY_PLAN_U64 base, MEMORY_PLAN_U64 size,
                                const MEMORY_PLAN_EFI_RANGE *map, unsigned int count) {
  MEMORY_PLAN_U64 cursor = base, end = base + size;
  while (cursor < end) {
    MEMORY_PLAN_U64 next = cursor;
    for (unsigned int i = 0; i < count; ++i) {
      MEMORY_PLAN_U64 de = map[i].base + map[i].size;
      if (map[i].base < end && de > cursor && !mp_efi_ram(map[i].type)) return 0;
      if (map[i].base <= cursor && de > cursor) { next = mp_max(next, de); }
    }
    if (next == cursor) { return 0; }
    cursor = next;
  }
  return 1;
}

static inline int mp_inside_banks(MEMORY_PLAN_U64 base, MEMORY_PLAN_U64 size,
                                  const MEMORY_PLAN_RANGE *banks, unsigned int count) {
  MEMORY_PLAN_U64 cursor = base, end = base + size;
  while (cursor < end) {
    MEMORY_PLAN_U64 next = cursor;
    for (unsigned int i = 0; i < count; ++i) {
      MEMORY_PLAN_U64 be = banks[i].base + banks[i].size;
      if (banks[i].base <= cursor && be > cursor) { next = mp_max(next, be); }
    }
    if (next == cursor) { return 0; }
    cursor = next;
  }
  return 1;
}

static inline unsigned int mp_be32(const unsigned char *p) {
  return ((unsigned int)p[0] << 24) | ((unsigned int)p[1] << 16) | ((unsigned int)p[2] << 8) | p[3];
}

static inline MEMORY_PLAN_RANGE mp_run(struct em_range r) {
  MEMORY_PLAN_RANGE run = {r.start, r.end - r.start};
  return run;
}

// Place the payload and the panic store in granted pages. At preflight only
// ABL's layout is available. At boot intersect it with the actual EFI free list.
static inline void MemoryPlanPlace(MEMORY_PLAN *plan, const struct em_memory_layout *layout,
                                   const MEMORY_PLAN_EFI_RANGE *map, unsigned int map_count, MEMORY_PLAN_U64 used) {
  MEMORY_PLAN_RANGE high[EM_MAX_MAIN];
  unsigned int high_count = layout->main_count;
  unsigned int reason = MEMORY_PLAN_REASON_NONE;
  mp_zero(plan, sizeof(*plan));
  plan->fdt_bytes = layout->fdt_total_size;
  plan->granted_bytes = layout->granted_bytes;
  plan->bank_count = layout->bank_count;
  plan->dram_base = layout->dram_base;
  plan->dram_size = layout->dram_size;
  for (unsigned int i = 0; i < plan->bank_count; ++i) plan->banks[i] = mp_run(layout->banks[i]);
  plan->low_count = layout->outside_count;
  for (unsigned int i = 0; i < plan->low_count; ++i) plan->low[i] = mp_run(layout->outside[i]);
  plan->outside_bytes = mp_sum(plan->low, plan->low_count);
  plan->held_bytes = plan->granted_bytes - layout->main_usable - plan->outside_bytes;
  for (unsigned int i = 0; i < high_count; ++i) high[i] = mp_run(layout->main[i]);
  if (map) {
    MEMORY_PLAN_RANGE alloc[EM_MAX_MAIN];
    unsigned int n;
    if (!mp_efi_runs(high, high_count, map, map_count, 1, alloc, &n, EM_MAX_MAIN)) {
      reason = MEMORY_PLAN_REASON_CAPACITY; goto refuse;
    }
    mp_copy(high, alloc, n * sizeof(*high));
    high_count = n;
  }
  // A loader/runtime allocation can fragment either end. The last complete
  // block must hold /pram in a single run, never in an excluded page.
  while (high_count) {
    MEMORY_PLAN_RANGE *last = &high[high_count - 1];
    MEMORY_PLAN_U64 end = (last->base + last->size) & ~(MEMORY_PLAN_BLOCK - 1);
    if (end > last->base && end - last->base >= MEMORY_PLAN_PRAM_BELOW_TOP) {
      last->size = end - last->base;
      break;
    }
    --high_count;
  }
  if (!high_count) { reason = MEMORY_PLAN_REASON_GRANT_EFI; goto refuse; }
  unsigned int first = 0;
  MEMORY_PLAN_U64 span = 0;
  for (; first < high_count; ++first) {
    MEMORY_PLAN_U64 skip = (-high[first].base) & (MEMORY_PLAN_BLOCK - 1);
    if (skip >= high[first].size) { plan->stranded_bytes += high[first].size; continue; }
    plan->stranded_bytes += skip;
    high[first].base += skip;
    high[first].size -= skip;
    span = high[high_count - 1].base + high[high_count - 1].size - high[first].base;
    MEMORY_PLAN_U64 reserve = MEMORY_PLAN_EXCLUDED_RESERVE(span);
    if (used <= ~0ULL - reserve && high[first].size >= used + reserve) { break; }
    plan->stranded_bytes += high[first].size;
  }
  if (first == high_count || (high[first].base & (MEMORY_PLAN_BLOCK - 1)) ||
      (span & (MEMORY_PLAN_BLOCK - 1)) || span < MEMORY_PLAN_MIN_WINDOW + MEMORY_PLAN_PRAM_BELOW_TOP) {
    reason = first == high_count ? MEMORY_PLAN_REASON_PLACEMENT : MEMORY_PLAN_REASON_ALIGNMENT; goto refuse;
  }
  plan->level = MEMORY_PLAN_LEVEL_L0; plan->reason = MEMORY_PLAN_REASON_NONE;
  // The window ends where /pram starts: MAIN's end is a block (the span and the base are), /pram is the block below it, and the
  // window is the whole blocks from its base up to that block. The panic region is never inside the window.
  plan->window_base = high[first].base; plan->window_size = span - MEMORY_PLAN_PRAM_BELOW_TOP;
  plan->main_end = high[high_count - 1].base + high[high_count - 1].size;
  plan->pram_base = plan->main_end - MEMORY_PLAN_PRAM_BELOW_TOP;
  if ((plan->pram_base & (MEMORY_PLAN_BLOCK - 1)) || plan->window_base + plan->window_size > plan->pram_base ||
      plan->pram_base + MEMORY_PLAN_PRAM_SIZE > plan->main_end) { reason = MEMORY_PLAN_REASON_ALIGNMENT; goto refuse; }
  if (high_count - first > MEMORY_PLAN_MAX_HIGH) { reason = MEMORY_PLAN_REASON_CAPACITY; goto refuse; }
  plan->high_count = high_count - first;
  for (unsigned int i = 0; i < plan->high_count; ++i) { plan->high[i] = high[first + i]; }
  MEMORY_PLAN_U64 window_end = plan->window_base + plan->window_size;
  for (unsigned int i = 0; i < plan->high_count; ++i) {
    MEMORY_PLAN_U64 end = plan->high[i].base + plan->high[i].size;
    if (end > window_end) {
      if (plan->high[i].base >= window_end) { plan->high_count = i; break; }
      plan->high[i].size = window_end - plan->high[i].base;
    }
  }
  {
    MEMORY_PLAN_RANGE window = {plan->window_base, plan->window_size};
    if (!mp_subtract(plan->excluded, &plan->excluded_count, MEMORY_PLAN_MAX_EXCLUDED,
                     &window, 1, plan->high, plan->high_count)) { reason = MEMORY_PLAN_REASON_CAPACITY; goto refuse; }
  }
  plan->usable = plan->window_size - mp_sum(plan->excluded, plan->excluded_count);
  plan->pil_mpss_count = layout->mpss_count > MEMORY_PLAN_MAX_MPSS ? MEMORY_PLAN_MAX_MPSS : layout->mpss_count;
  plan->pil_mpss_unproven = layout->mpss_unproven;
  for (unsigned int i = 0; i < plan->pil_mpss_count; ++i) {
    plan->pil_mpss[i] = mp_run(layout->mpss[i]);
  }
  mp_copy(plan->pil_mpss_node, layout->mpss_node, sizeof(plan->pil_mpss_node));
  if (plan->usable < MEMORY_PLAN_MIN_WINDOW) { reason = MEMORY_PLAN_REASON_PLACEMENT; goto refuse; }
  return;

refuse:
  mp_zero(plan, sizeof(*plan));
  plan->level = MEMORY_PLAN_LEVEL_REFUSE;
  plan->reason = reason;
}

static inline void MemoryPlanBuild(MEMORY_PLAN *plan, const unsigned char *fdt, MEMORY_PLAN_U64 fdt_bytes,
                                   MEMORY_PLAN_U64 fdt_address, const MEMORY_PLAN_EFI_RANGE *map, unsigned int map_count,
                                   MEMORY_PLAN_U64 used, MEMORY_PLAN_U64 kernel_offset) {
  struct em_memory_layout layout;
  (void)kernel_offset; // MemoryPlanUsed already includes the slide in the first block.
  mp_zero(plan, sizeof(*plan));
  plan->level = MEMORY_PLAN_LEVEL_REFUSE;
  if (!fdt || !fdt_bytes) { plan->reason = MEMORY_PLAN_REASON_NO_FDT; return; }
  if (!mp_map_valid(map, map_count, 0)) { plan->reason = MEMORY_PLAN_REASON_MAP; return; }
  if (!em_parse_fdt(fdt, fdt_bytes, fdt_address, &layout)) { plan->reason = MEMORY_PLAN_REASON_BAD_FDT; return; }
  for (unsigned int i = 0; i < layout.bank_count; ++i) plan->banks[i] = mp_run(layout.banks[i]);
  if (!mp_inside_banks(fdt_address, layout.fdt_total_size, plan->banks, layout.bank_count) ||
      !mp_covered_by(fdt_address, layout.fdt_total_size, map, map_count)) {
    mp_zero(plan->banks, sizeof(plan->banks));
    plan->reason = MEMORY_PLAN_REASON_FDT_OUTSIDE;
    return;
  }
  MemoryPlanPlace(plan, &layout, map, map_count, used);
}

// The non-runtime EfiReservedMemoryType fragments inside the two PIL spans, bounded to the plan's candidate runs (the low runs
// and, when route (a) holds, the released mpss rows). Every descriptor over a piece must be non-runtime type 0: an overlapping
// reclaimable owner stays an ordinary outside run, a runtime or foreign owner stays held (0006's conflicting-owner rule).
static inline int mp_pil_runs(const MEMORY_PLAN_RANGE *cand, unsigned int cand_count,
                              const MEMORY_PLAN_EFI_RANGE *map, unsigned int map_count,
                              MEMORY_PLAN_RANGE *out, unsigned int *n, unsigned int cap) {
  static const MEMORY_PLAN_RANGE spans[2] = {
    {MEMORY_PLAN_PIL_MODEM_BASE, MEMORY_PLAN_PIL_MODEM_END - MEMORY_PLAN_PIL_MODEM_BASE},
    {MEMORY_PLAN_PIL_TAIL_BASE, MEMORY_PLAN_PIL_TAIL_END - MEMORY_PLAN_PIL_TAIL_BASE},
  };
  *n = 0;
  for (unsigned int i = 0; i < cand_count; ++i) {
    for (unsigned int s = 0; s < 2; ++s) {
      MEMORY_PLAN_U64 b = mp_max(cand[i].base, spans[s].base);
      MEMORY_PLAN_U64 e = mp_min(cand[i].base + cand[i].size, spans[s].base + spans[s].size);
      if (b >= e) { continue; }
      MEMORY_PLAN_U64 cursor = b;
      while (cursor < e) {
        MEMORY_PLAN_U64 next = e;
        int present = 0, zero = 1;
        for (unsigned int j = 0; j < map_count; ++j) {
          MEMORY_PLAN_U64 mb = map[j].base, me = map[j].base + map[j].size;
          if (me <= cursor) { continue; }
          if (mb > cursor) { next = mp_min(next, mb); continue; }
          present = 1;
          if (map[j].type != 0u || (map[j].attribute & MEMORY_PLAN_EFI_RUNTIME)) { zero = 0; }
          next = mp_min(next, me);
        }
        if (next <= cursor) { return 0; }
        if (present && zero) {
          if (*n && out[*n - 1].base + out[*n - 1].size == cursor) {
            out[*n - 1].size += next - cursor;
          } else if (!mp_add(out, n, cap, cursor, next - cursor)) { return 0; }
        }
        cursor = next;
      }
    }
  }
  return 1;
}

// Phase B: only final-map non-runtime Conventional/BootServices/Loader pages, never inherited DMA.
// A malformed map, an unknown DMA list in the DXE heap, or more than 128/16 output runs fails closed (outside empty).
//
// The PIL adoption (MemoryPlanFinalizePilMpss): the FD's PIL_Reserved row is EfiReservedMemoryType, which no list above keeps,
// so the modem span and the pil-tail are refused by default. They enter the outside runs, as the non-runtime type-0 pages the
// final map really shows inside those two spans, only when ALL THREE gates hold: (a) the FDT's mpss node says status =
// "disabled" (plan->pil_mpss), or its stock mpss_region node is absent/"okay" and the combined before/hand-off MPSS survey is
// stopped, (b) the ADSP-state read (AdspState.h) shows the ADSP stopped, (c) the inherited-DMA list is known (dma_count >= 0).
// Any other state - a remote processor running, unknown or timed out, the mpss node enabled or absent, the DMA list unknown -
// leaves the plan's result exactly: the type-0 pages stay out and the board-held mpss rows stay held. The node zone, the 1 MiB
// at the row's end, ramoops and Display_Demura are not in the two spans and are never adopted.
static inline int MemoryPlanFinalizePilMpss(MEMORY_PLAN *plan, const MEMORY_PLAN_EFI_RANGE *map, unsigned int map_count,
                                            const MEMORY_PLAN_RANGE *dma, int dma_count,
                                            unsigned int adsp, unsigned int mpss_state) {
  plan->outside_count = plan->kept_count = 0; plan->outside_bytes = 0;
  plan->pil_gate = 0; plan->pil_pages = 0;
  if (plan->level != MEMORY_PLAN_LEVEL_L0 || !mp_map_valid(map, map_count, 0) || dma_count > (int)MEMORY_PLAN_MAX_KEPT) { return 0; }
  if (dma_count < 0) { dma_count = -1; }
  MEMORY_PLAN_RANGE eligible[MEMORY_PLAN_MAX_EFI], holes[MEMORY_PLAN_MAX_KEPT + 1], pil[64];
  unsigned int eligible_count = 0, hole_count = 0, pil_count = 0;
  if (plan->pil_mpss_count && (!plan->pil_mpss_unproven || mpss_state == MEMORY_PLAN_ADSP_STOPPED)) {
    plan->pil_gate |= MEMORY_PLAN_PIL_MPSS;
  }
  if (adsp == MEMORY_PLAN_ADSP_STOPPED) { plan->pil_gate |= MEMORY_PLAN_PIL_ADSP; }
  if (dma_count >= 0) { plan->pil_gate |= MEMORY_PLAN_PIL_DMA; }
  int adopt = (plan->pil_gate & MEMORY_PLAN_PIL_GATES) == MEMORY_PLAN_PIL_GATES;
  if (!mp_efi_runs(plan->low, plan->low_count, map, map_count, 0,
                   eligible, &eligible_count, MEMORY_PLAN_MAX_EFI)) { goto fail; }
  if (adopt && plan->pil_mpss_count) {
    MEMORY_PLAN_RANGE cand[MEMORY_PLAN_MAX_OUTSIDE + MEMORY_PLAN_MAX_MPSS];
    unsigned int cand_count = 0;
    if (plan->low_count > MEMORY_PLAN_MAX_OUTSIDE || plan->pil_mpss_count > MEMORY_PLAN_MAX_MPSS) { goto fail; }
    mp_copy(cand, plan->low, plan->low_count * sizeof(cand[0]));
    cand_count = plan->low_count;
    for (unsigned int i = 0; i < plan->pil_mpss_count; ++i) {
      // A misaligned route row is held outward, so its whole pages are the candidates it proves.
      MEMORY_PLAN_U64 base = plan->pil_mpss[i].base & ~(MEMORY_PLAN_PAGE - 1);
      MEMORY_PLAN_U64 end = plan->pil_mpss[i].base + plan->pil_mpss[i].size;
      if (end > ~0ULL - (MEMORY_PLAN_PAGE - 1)) { goto fail; }
      end = (end + (MEMORY_PLAN_PAGE - 1)) & ~(MEMORY_PLAN_PAGE - 1);
      cand[cand_count++] = (MEMORY_PLAN_RANGE){base, end - base};
    }
    if (!mp_normalize(cand, &cand_count) ||
        !mp_pil_runs(cand, cand_count, map, map_count, pil, &pil_count, 64)) { goto fail; }
  }
  if (dma_count < 0) {
    // 0005's fail-closed heap rule: without readable controller state no DXE-heap page is published.
    if (!mp_add(holes, &hole_count, MEMORY_PLAN_MAX_KEPT + 1, 0xbd930000ULL, 0x1a6d0000ULL)) { goto fail; }
  } else {
    for (int i = 0; i < dma_count; ++i) {
      if (!dma[i].size) { continue; }
      MEMORY_PLAN_U64 end = dma[i].base + dma[i].size;
      if (end < dma[i].base || end > ~0ULL - (MEMORY_PLAN_PAGE - 1)) { goto fail; }
      MEMORY_PLAN_U64 base = dma[i].base & ~(MEMORY_PLAN_PAGE - 1);
      end = (end + MEMORY_PLAN_PAGE - 1) & ~(MEMORY_PLAN_PAGE - 1);
      if (!mp_add(holes, &hole_count, MEMORY_PLAN_MAX_KEPT + 1, base, end - base)) { goto fail; }
    }
  }
  if (!mp_normalize(holes, &hole_count)) { goto fail; }
  if (dma_count >= 0) {
    MEMORY_PLAN_RANGE kept[MEMORY_PLAN_MAX_KEPT]; unsigned int kept_count = 0;
    if (!mp_intersect(kept, &kept_count, MEMORY_PLAN_MAX_KEPT,
                      plan->low, plan->low_count, holes, hole_count)) { goto fail; }
    mp_copy(plan->kept, kept, kept_count * sizeof(kept[0])); plan->kept_count = kept_count;
  }
  if (!mp_subtract(plan->outside, &plan->outside_count, MEMORY_PLAN_MAX_OUTSIDE,
                   eligible, eligible_count, holes, hole_count)) { goto fail; }
  if (adopt && pil_count) {
    // The adopted spans are runs of their own, never merged into a neighbour: the kernel's per-run line names each span and
    // its refusals. plan->pil_pages counts them; merged into the sorted outside list.
    MEMORY_PLAN_RANGE pil_out[64], merged[MEMORY_PLAN_MAX_OUTSIDE];
    unsigned int pil_out_count = 0, n = 0, i = 0, j = 0;
    if (!mp_subtract(pil_out, &pil_out_count, 64, pil, pil_count, holes, hole_count)) { goto fail; }
    plan->pil_pages = mp_sum(pil_out, pil_out_count) / MEMORY_PLAN_PAGE;
    while (i < plan->outside_count || j < pil_out_count) {
      if (n >= MEMORY_PLAN_MAX_OUTSIDE) { goto fail; }
      if (j >= pil_out_count || (i < plan->outside_count && plan->outside[i].base < pil_out[j].base)) {
        merged[n++] = plan->outside[i++];
      } else {
        merged[n++] = pil_out[j++];
      }
    }
    mp_copy(plan->outside, merged, n * sizeof(merged[0])); plan->outside_count = n;
  }
  plan->outside_bytes = mp_sum(plan->outside, plan->outside_count);
  if (adopt && plan->pil_pages) { plan->pil_gate |= MEMORY_PLAN_PIL_ADOPTED; }
  return 1;
fail:
  plan->outside_count = plan->kept_count = 0; plan->outside_bytes = 0; plan->pil_pages = 0;
  plan->pil_gate &= ~MEMORY_PLAN_PIL_ADOPTED;
  mp_zero(plan->outside, sizeof(plan->outside)); mp_zero(plan->kept, sizeof(plan->kept));
  return 0;
}

// Without an MPSS survey (the disabled node route needs none); stock-name rows through this wrapper fail closed.
static inline int MemoryPlanFinalizePil(MEMORY_PLAN *plan, const MEMORY_PLAN_EFI_RANGE *map, unsigned int map_count,
                                        const MEMORY_PLAN_RANGE *dma, int dma_count, unsigned int adsp) {
  return MemoryPlanFinalizePilMpss(plan, map, map_count, dma, dma_count, adsp, MEMORY_PLAN_ADSP_UNKNOWN);
}

// Without an ADSP read (the caller has none): the PIL spans stay out, as before the adoption existed.
static inline int MemoryPlanFinalize(MEMORY_PLAN *plan, const MEMORY_PLAN_EFI_RANGE *map, unsigned int map_count,
                                     const MEMORY_PLAN_RANGE *dma, int dma_count) {
  return MemoryPlanFinalizePilMpss(plan, map, map_count, dma, dma_count, MEMORY_PLAN_ADSP_UNKNOWN, MEMORY_PLAN_ADSP_UNKNOWN);
}

// Carve FastRPC's DMA arena from the finalized, DMA-safe low runs. Keep
// the published ranges and their accounting in sync. The dedicated record
// identifies the owner, and the kept list also excludes the range in XNU.
#define MEMORY_PLAN_FASTRPC_DMA_SIZE 0x1900000ULL
#define MEMORY_PLAN_FASTRPC_DMA_PROPERTY "piano-fastrpc-dma"

static inline MEMORY_PLAN_RANGE MemoryPlanReserveFastrpc(MEMORY_PLAN *plan, int dma_count) {
  MEMORY_PLAN_RANGE range = {0, 0};
  if (plan->level != MEMORY_PLAN_LEVEL_L0 || dma_count < 0 || plan->kept_count >= MEMORY_PLAN_MAX_KEPT) { return range; }
  unsigned int best = plan->outside_count;
  for (unsigned int i = 0; i < plan->outside_count; ++i) {
    const MEMORY_PLAN_RANGE *candidate = &plan->outside[i];
    const MEMORY_PLAN_U64 end = candidate->base + candidate->size;
    if (candidate->size < MEMORY_PLAN_FASTRPC_DMA_SIZE || end > 0x100000000ULL) { continue; }
    // Leave conditionally adopted PIL ranges and their accounting intact (DarwinBoot 0009).
    if ((candidate->base < MEMORY_PLAN_PIL_MODEM_END && end > MEMORY_PLAN_PIL_MODEM_BASE) ||
        (candidate->base < MEMORY_PLAN_PIL_TAIL_END && end > MEMORY_PLAN_PIL_TAIL_BASE)) { continue; }
    if (best == plan->outside_count || candidate->size > plan->outside[best].size) { best = i; }
  }
  if (best == plan->outside_count) { return range; }
  MEMORY_PLAN_RANGE *run = &plan->outside[best];
  run->size -= MEMORY_PLAN_FASTRPC_DMA_SIZE;
  range.base = run->base + run->size;
  range.size = MEMORY_PLAN_FASTRPC_DMA_SIZE;
  if (!run->size) {
    for (unsigned int i = best + 1; i < plan->outside_count; ++i) { plan->outside[i - 1] = plan->outside[i]; }
    --plan->outside_count;
  }
  plan->outside_bytes -= range.size;
  // Preserve sort order for the kernel's kept-range walker and diagnostics.
  unsigned int at = plan->kept_count++;
  while (at && plan->kept[at - 1].base > range.base) { plan->kept[at] = plan->kept[at - 1]; --at; }
  plan->kept[at] = range;
  return range;
}

// The hand-off's cache maintenance (DarwinBoot, MMU still on, after ExitBootServices): the runs of [window_base, +window_size)
// that are neither a firmware-owned hole nor the already cleaned [done_base, +done_size) (DarwinEnter* cleans that one by itself).
// The firmware's holes are neither RAM nor reserved memory to the VM: a dc civac there is a translation or stage-2 abort
// (pad1 KG-a, 12-08, a silent hang), so no run may ever touch one.
//   window   whole pages only (rounded inward); size 0 is an empty window: success, no run.
//   holes    rounded OUTWARD to whole pages, clipped to the window, overlaps merged; a hole outside the window or of size 0 is
//            ignored; at most MEMORY_PLAN_MAX_EXCLUDED rows.
//   done     rounded INWARD to whole pages (a partly done page is cleaned again), clipped to the window; size 0 = nothing done.
//   out      sorted ascending, page-aligned, disjoint, never touching a hole; at most `cap` rows (MEMORY_PLAN_MAX_CLEAN is enough).
// Fail closed: a wrapping or past-the-last-page range, too many holes, or too small a `cap` returns 0 with *count = 0 - the
// caller then cleans nothing extra, never a partial list.
#define MEMORY_PLAN_MAX_CLEAN  (MEMORY_PLAN_MAX_EXCLUDED + 2u)

static inline int mp_pages(MEMORY_PLAN_U64 base, MEMORY_PLAN_U64 size, int outward,
                           MEMORY_PLAN_U64 *lo, MEMORY_PLAN_U64 *hi) {
  const MEMORY_PLAN_U64 mask = MEMORY_PLAN_PAGE - 1;
  *lo = *hi = 0;
  if (!size) { return 1; }
  if (base > ~0ULL - size || base + size > ~0ULL - mask) { return 0; }
  MEMORY_PLAN_U64 end = base + size;
  if (outward) { *lo = base & ~mask; *hi = (end + mask) & ~mask; }
  else         { *lo = (base + mask) & ~mask; *hi = end & ~mask; if (*hi < *lo) { *lo = *hi = 0; } }
  return 1;
}

static inline int MemoryPlanCleanRuns(MEMORY_PLAN_U64 window_base, MEMORY_PLAN_U64 window_size,
                                      const MEMORY_PLAN_RANGE *holes, unsigned int hole_count,
                                      MEMORY_PLAN_U64 done_base, MEMORY_PLAN_U64 done_size,
                                      MEMORY_PLAN_RANGE *out, unsigned int cap, unsigned int *count) {
  MEMORY_PLAN_RANGE cut[MEMORY_PLAN_MAX_EXCLUDED + 1u], window;
  unsigned int cut_count = 0;
  MEMORY_PLAN_U64 wlo, whi, lo, hi;
  if (!count) { return 0; }
  *count = 0;
  if (!out || hole_count > MEMORY_PLAN_MAX_EXCLUDED || (hole_count && !holes)) { return 0; }
  if (!mp_pages(window_base, window_size, 0, &wlo, &whi)) { return 0; }
  for (unsigned int i = 0; i < hole_count; ++i) {
    if (!mp_pages(holes[i].base, holes[i].size, 1, &lo, &hi)) { return 0; }
    lo = mp_max(lo, wlo); hi = mp_min(hi, whi);
    if (lo < hi && !mp_add(cut, &cut_count, MEMORY_PLAN_MAX_EXCLUDED + 1u, lo, hi - lo)) { return 0; }
  }
  if (!mp_pages(done_base, done_size, 0, &lo, &hi)) { return 0; }
  lo = mp_max(lo, wlo); hi = mp_min(hi, whi);
  if (lo < hi && !mp_add(cut, &cut_count, MEMORY_PLAN_MAX_EXCLUDED + 1u, lo, hi - lo)) { return 0; }
  if (wlo >= whi) { return 1; }
  if (!mp_normalize(cut, &cut_count)) { return 0; }
  window.base = wlo; window.size = whi - wlo;
  if (!mp_subtract(out, count, cap, &window, 1, cut, cut_count)) { *count = 0; return 0; }
  return 1;
}

// Allocate each live high run at its address. Roll back the whole prefix on failure.
//   take:   1 = [base, base + size) is held at exactly base; 0 = refused, the firmware's status in *status.
//   give:   returns a run take() returned 1 for.
typedef struct {
  void *context;
  int (*take)(void *context, MEMORY_PLAN_U64 base, MEMORY_PLAN_U64 size, MEMORY_PLAN_U64 *status);
  void (*give)(void *context, MEMORY_PLAN_U64 base, MEMORY_PLAN_U64 size);
} MEMORY_PLAN_ALLOC;

// What MemoryPlanTake left: the runs held are plan->high[0..count).
#define MEMORY_PLAN_TAKEN_AS_BUILT  0u  // every run of the plan as built
#define MEMORY_PLAN_TAKEN_NOT       2u  // nothing is held
typedef struct {
  unsigned int count;              // runs held
  unsigned int refused;            // the run of the plan as built whose take() refused
  MEMORY_PLAN_U64 refused_status;  // its status
  MEMORY_PLAN_U64 status;          // firmware refusal
} MEMORY_PLAN_TAKE;

static inline unsigned int MemoryPlanTake(MEMORY_PLAN *plan, const MEMORY_PLAN_EFI_RANGE *map, unsigned int count,
                                          MEMORY_PLAN_U64 kernel_offset, const MEMORY_PLAN_ALLOC *alloc, MEMORY_PLAN_TAKE *take) {
  (void)map; (void)count; (void)kernel_offset;
  MEMORY_PLAN_U64 status = 0;
  take->count = take->refused = 0; take->refused_status = take->status = 0;
  if (plan->level != MEMORY_PLAN_LEVEL_L0 || !plan->high_count) return MEMORY_PLAN_TAKEN_NOT;
  for (unsigned int i = 0; i < plan->high_count; ++i) {
    if (alloc->take(alloc->context, plan->high[i].base, plan->high[i].size, &status)) { take->count = i + 1; continue; }
    take->refused = i; take->refused_status = take->status = status;
    for (unsigned int j = 0; j < take->count; ++j) { alloc->give(alloc->context, plan->high[j].base, plan->high[j].size); }
    take->count = 0;
    return MEMORY_PLAN_TAKEN_NOT;
  }
  return MEMORY_PLAN_TAKEN_AS_BUILT;
}

static inline void mp_put32(unsigned char *p, unsigned int v) {
  for (unsigned int i = 0; i < 4; ++i) { p[i] = (unsigned char)(v >> (8 * i)); }
}
static inline void mp_put64(unsigned char *p, MEMORY_PLAN_U64 v) {
  for (unsigned int i = 0; i < 8; ++i) { p[i] = (unsigned char)(v >> (8 * i)); }
}
static inline void MemoryPlanEncodeRanges(const MEMORY_PLAN_RANGE *rows, unsigned int count,
                                          unsigned int capacity, unsigned char *out) {
  mp_zero(out, capacity * 16ULL);
  for (unsigned int i = 0; i < count && i < capacity; ++i) {
    mp_put64(out + 16 * i, rows[i].base); mp_put64(out + 16 * i + 8, rows[i].size);
  }
}
static inline void MemoryPlanEncodeSummary(const MEMORY_PLAN *plan, unsigned char out[MEMORY_PLAN_SUMMARY_BYTES]) {
  mp_zero(out, MEMORY_PLAN_SUMMARY_BYTES);
  mp_put32(out, MEMORY_PLAN_VERSION); mp_put32(out + 4, plan->level);
  mp_put32(out + 8, plan->bank_count); mp_put32(out + 12, plan->excluded_count);
  mp_put32(out + 16, plan->outside_count); mp_put32(out + 20, plan->kept_count);
  mp_put64(out + 24, plan->window_base); mp_put64(out + 32, plan->window_size);
  mp_put64(out + 40, plan->main_end); mp_put64(out + 48, plan->usable);
  mp_put64(out + 56, plan->outside_bytes); mp_put64(out + 64, plan->granted_bytes); mp_put64(out + 72, plan->held_bytes);
}

// ---- the held list (/chosen/darwinboot-memory-held; k27 0143 prints it) ------------------------------------------------------------------
// The DRAM below 4 GiB (the low bank, where the outside runs lie) that the VM does NOT manage: the low banks less the adopted
// outside runs, as maximal whole-page runs in ascending order, each with what the Final map said about it. A boot could print
// its adopted runs and its kept DMA pairs only; the rest of the bank had to be derived on a host from the adopted runs
// (STATUS-20261210 F3), so "each kept reservation needs a written hardware reason" had no list to be checked against.
// The type byte is the map's own answer, never an inference:
//   0x00..0x7f   every descriptor over the run is of this EFI memory type
//   | 0x80       and every one of them carries EFI_RUNTIME (a runtime page is held for its attribute, not its type)
//   0xfe (mixed) more than one type or runtime attribute over the run, a type above 0x7f, or a run the map only partly describes
//   0xff (none)  the Final map has no descriptor over the run
// A list longer than the capacity is never truncated: the one row {0, N, none} says that N runs are held and lists none.
// There is no list (0): not an L0 plan, a malformed map, an outside list that is not sorted and disjoint, low banks that
// overlap. Nothing decides on this list: the adoption is final when it is computed.
#define MEMORY_PLAN_MAX_HELD            32u
#define MEMORY_PLAN_HELD_BYTES          (MEMORY_PLAN_MAX_HELD * 17u)
#define MEMORY_PLAN_HELD_NONE           0xffu
#define MEMORY_PLAN_HELD_MIXED          0xfeu
#define MEMORY_PLAN_HELD_RUNTIME        0x80u

typedef struct {
  MEMORY_PLAN_U64 base;
  MEMORY_PLAN_U64 size;
  unsigned int type;                            // the EFI memory type, or MEMORY_PLAN_HELD_NONE / _MIXED
  unsigned int pad;
} MEMORY_PLAN_HELD;

// What the Final map says over [base, end): see the type byte above.
static inline unsigned int mp_held_type(MEMORY_PLAN_U64 base, MEMORY_PLAN_U64 end,
                                        const MEMORY_PLAN_EFI_RANGE *map, unsigned int map_count) {
  unsigned int seen = 0, type = 0, runtime = 0;
  MEMORY_PLAN_U64 covered = 0;
  for (unsigned int i = 0; i < map_count; ++i) {
    MEMORY_PLAN_U64 b = mp_max(base, map[i].base), e = mp_min(end, map[i].base + map[i].size);
    unsigned int t = map[i].type, r = (map[i].attribute & MEMORY_PLAN_EFI_RUNTIME) ? 1u : 0u;
    if (b >= e) { continue; }
    covered += e - b;                          // the descriptors of a valid map do not overlap
    if (!seen) { seen = 1; type = t; runtime = r; }
    else if (t != type || r != runtime) { return MEMORY_PLAN_HELD_MIXED; }
  }
  if (!seen) { return MEMORY_PLAN_HELD_NONE; }
  if (covered != end - base || type > 0x7fu) { return MEMORY_PLAN_HELD_MIXED; }
  return type | (runtime ? MEMORY_PLAN_HELD_RUNTIME : 0u);
}

// The held list of an L0 plan: out[0..*count) ascending, *total the number of held runs (more than *count only when the list
// did not fit: out[0] is then the row that says so). Returns 0 with *count = *total = 0 when there is no list to publish.
static inline int MemoryPlanHeld(const MEMORY_PLAN *plan, const MEMORY_PLAN_EFI_RANGE *map, unsigned int map_count,
                                 MEMORY_PLAN_HELD *out, unsigned int cap, unsigned int *count, unsigned int *total) {
  unsigned int all = 0;
  MEMORY_PLAN_U64 low_end = 0;
  if (!count || !total) { return 0; }
  *count = *total = 0;
  if (plan->level != MEMORY_PLAN_LEVEL_L0 || !out || !cap || plan->bank_count > MEMORY_PLAN_MAX_BANKS ||
      plan->outside_count > MEMORY_PLAN_MAX_OUTSIDE || !mp_map_valid(map, map_count, 1)) { return 0; }
  for (unsigned int i = 0; i < plan->outside_count; ++i) {
    if (!plan->outside[i].size || plan->outside[i].base > ~0ULL - plan->outside[i].size ||
        (i && plan->outside[i - 1].base + plan->outside[i - 1].size > plan->outside[i].base)) { return 0; }
  }
  for (unsigned int b = 0; b < plan->bank_count; ++b) {
    MEMORY_PLAN_U64 base = plan->banks[b].base, cursor;
    MEMORY_PLAN_U64 end = base + plan->banks[b].size;
    if (!plan->banks[b].size || base > ~0ULL - plan->banks[b].size) { return 0; }
    if (base >= MEMORY_PLAN_4G) { continue; }  // a bank above the low region has no outside runs
    base = (base + MEMORY_PLAN_PAGE - 1) & ~(MEMORY_PLAN_PAGE - 1);
    if (end > MEMORY_PLAN_4G) { end = MEMORY_PLAN_4G; }
    end &= ~(MEMORY_PLAN_PAGE - 1);
    if (end <= base || base < low_end) { return 0; }
    cursor = base;
    for (unsigned int i = 0; cursor < end; ++i) {
      MEMORY_PLAN_U64 adopted = end, adopted_end = end;   // past the last run: the rest of the bank
      if (i < plan->outside_count) { adopted = plan->outside[i].base; adopted_end = adopted + plan->outside[i].size; }
      if (adopted_end <= cursor) { continue; }
      if (adopted > cursor) {
        MEMORY_PLAN_U64 held_end = mp_min(adopted, end);
        if (all < cap) {
          out[all].base = cursor; out[all].size = held_end - cursor;
          out[all].type = mp_held_type(cursor, held_end, map, map_count); out[all].pad = 0;
        }
        ++all;
      }
      cursor = mp_max(cursor, mp_min(adopted_end, end));
    }
    low_end = end;
  }
  *total = all;
  if (all > cap) {                             // never a truncated list: one row says how many were held
    out[0].base = 0; out[0].size = all; out[0].type = MEMORY_PLAN_HELD_NONE; out[0].pad = 0;
    *count = 1;
    return 1;
  }
  *count = all;
  return 1;
}

// The property: MEMORY_PLAN_MAX_HELD records of 17 bytes (base, size, the type byte), little-endian, the unused ones zero.
static inline void MemoryPlanEncodeHeld(const MEMORY_PLAN_HELD *rows, unsigned int count, unsigned char *out) {
  mp_zero(out, MEMORY_PLAN_HELD_BYTES);
  for (unsigned int i = 0; i < count && i < MEMORY_PLAN_MAX_HELD; ++i) {
    mp_put64(out + 17 * i, rows[i].base); mp_put64(out + 17 * i + 8, rows[i].size);
    out[17 * i + 16] = (unsigned char)rows[i].type;
  }
}

#endif
