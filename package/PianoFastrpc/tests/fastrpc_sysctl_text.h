/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The two sysctl texts' formatters, pure: PianoFastrpc.cpp loads the kext's state into PfStatusFacts and
   passes it in, so the host tests (fastrpc_host.cpp) pin both texts byte-exactly. Shared from tests/ the
   way PianoFastrpcVfs.c and NativeGOPPresenter.cpp share their test headers.
   machdep.piano_fastrpc_state (root only) carries the pool's physical addresses, its sizes and the serve
   diagnostics. machdep.piano_fastrpc_ready is world readable by design and carries STATE ONLY - one line,
   the stage name, the up flag and the last error - nothing an unprivileged reader must not see: no
   addresses, no pool sizes, no file names, no counters of other processes' calls. */
#ifndef PIANO_FASTRPC_SYSCTL_TEXT_H
#define PIANO_FASTRPC_SYSCTL_TEXT_H
#include <stddef.h>
#include <stdint.h>
#ifndef KERNEL
#include <stdio.h>
#endif
#include "PianoFastrpcPlan.h"

#ifdef __cplusplus
extern "C" {
#endif

/* What both texts read from the kext's state at the moment of the read. */
typedef struct {
    unsigned enabled;      /* gKnobs.enabled */
    int stage;             /* gStage, signed: negative = the bring-up failed at that stage */
    int error;             /* gError, the last errno the bring-up saw */
    unsigned up;           /* gUp: the channel serves (the ready line normalizes it to 0|1) */
    unsigned retries;      /* gRetries: the park-retry generation */
    uint64_t pool_base;    /* gPool: the region's physical base and size */
    uint64_t pool_bytes;
    uint64_t pool_used;
    uint64_t pool_high;
    unsigned pool_allocs;
    unsigned pool_frees;
    unsigned pool_failed;
} PfStatusFacts;

/* machdep.piano_fastrpc_state's first two lines (root only): version, gate, stage, error, up, retries and
   the pool's addresses, sizes and counters. Returns snprintf's would-be count. */
static inline int pf_state_header_text(char *out, size_t capacity, const PfStatusFacts *f) {
    return snprintf(out, capacity,
             "piano-fastrpc version=1 enabled=%u stage=%d (%s) error=%d up=%u retries=%u\n"
             "pool base=%#llx bytes=%#llx used=%#llx high=%#llx allocs=%u frees=%u failed=%u\n",
             f->enabled, f->stage, pf_stage_name(f->stage), f->error, f->up, f->retries,
             (unsigned long long)f->pool_base, (unsigned long long)f->pool_bytes,
             (unsigned long long)f->pool_used, (unsigned long long)f->pool_high,
             f->pool_allocs, f->pool_frees, f->pool_failed);
}

/* machdep.piano_fastrpc_ready (world readable): exactly one line, "stage=<int> (<stage name>) up=<0|1>
   error=<int>". Returns snprintf's would-be count. */
static inline int pf_ready_text(char *out, size_t capacity, int stage, int error, unsigned up) {
    return snprintf(out, capacity, "stage=%d (%s) up=%u error=%d",
                    stage, pf_stage_name(stage), up ? 1u : 0u, error);
}

#ifdef __cplusplus
}
#endif
#endif /* PIANO_FASTRPC_SYSCTL_TEXT_H */