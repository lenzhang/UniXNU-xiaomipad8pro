#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Test the k27 memory series as the host can: k27 0130-0139 (the probed window, the memory KPI and its ledger, the budgets' table, the DDR
bank list).

Without arguments, from the patches alone: the bootstrap table's bound for the 8, 12, 16 and 24 GB windows (0135),
the handler table of the memory KPI (0136), the synchronous pass and the ledger's text (0139) and where the kernel notes the
pressure, and that the GPU-tier WC runs
(0077, 0089) select nothing once the window starts at 0x880000000 (the unified memory plan), and the kernel's reader of
/chosen/darwinboot-dram-banks (0134, 0138) over the universal ADT's placeholder and a plan's list.

    test-k27-memory-kernel.py [XNU] [--recipes OBJ --tree STAGED] [--kernel MACHO] [--sanitize]

XNU: a read-only XNU source tree through k27 0129: the ten patches are applied there, in order, with the options
the kernel build uses (tooling/kernel/k27-source.py), on a scratch clone. --recipes with --tree: the obj directory of
a finished standalone build (DEVELOPMENT_ARM64_BCM2837) and the staged tree it compiled; the files the patches touch
are compiled again with the kernel's own flags. --kernel: that build's linked kernel; its KPI symbols and imports.
"""

import argparse
import ctypes
import importlib.util
import json
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[2]
SERIES = REPO / 'patches/k27'
MIB = 1 << 20
GIT = ['git', '-c', 'core.hooksPath=/dev/null', '-c', 'commit.gpgsign=false', '-c', 'am.threeWay=false',
       '-c', 'core.autocrlf=false', '-c', 'user.name=UniXNU-piano', '-c', 'user.email=build@piano.invalid']
GIT_ENV = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}
GIT_ENV.update(GIT_CONFIG_GLOBAL=os.devnull, GIT_CONFIG_NOSYSTEM='1', GIT_NO_REPLACE_OBJECTS='1')

# The probed window (the span from 0x880000000 to the DDR top, less 4 MiB) of each unit class, and what the kernel
# links at today (the collection's base, tooling/kc/kc_layout.py LINK_BASE: k27 0142 moved it from -64 GiB to the bottom
# of the kernel window): start.s maps from the mach header to the window's end. A --kernel's own base is read from it.
sys.path.insert(0, str(REPO / 'tooling/kc'))
import kc_layout  # noqa: E402
WINDOWS = {8: 0x180000000, 12: 0x280000000, 16: 0x380000000, 24: 0x580000000}
KERNEL_VA = kc_layout.LINK_BASE

WC77 = SERIES / '0077-k27-gpu-tier-normal-write-combining.patch'
WC89 = next(iter(sorted(SERIES.glob('0089-*.patch'))))
WC_HEADER = 'pmap_piano_gpu_wc.h'
# The records of the installed 16g line: three region1 GPU runs and the stage-3 region0 pools (test-piano-gpu-wc.py).
WC_RECORDS = (
    (0x880000000, 758 << 20, 1, 1), (0x8B0000000, 84 << 20, 1, 1), (0x8B5800000, 28 << 20, 1, 1),
    (0x89E00000, 274 << 20, 0, 3), (0x9EE00000, 70 << 20, 0, 2),
    (0xA7000000, 6 << 20, 0, 1), (0xA7800000, 264 << 20, 0, 1), (0xC7400000, 192 << 20, 0, 1), (0xD5200000, 16 << 20, 0, 1),
    (0xBDA00000, 154 << 20, 0, 3),
)

KPI_HEADER = Path('osfmk/arm64/piano_vm_kpi.h')
MACH_STUBS = {
    'mach/kern_return.h': '#pragma once\ntypedef int kern_return_t;\n'
                          '#define KERN_SUCCESS 0\n#define KERN_INVALID_ARGUMENT 4\n#define KERN_FAILURE 5\n'
                          '#define KERN_NO_SPACE 3\n#define KERN_ALREADY_IN_SET 13\n',
    'mach/vm_types.h': '#pragma once\ntypedef unsigned int ppnum_t;\n',
}
SLOTS_HARNESS = r'''
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "piano_vm_kpi.h"

static void first(void *ref, uint32_t reasons, uint32_t level) { (void)ref; (void)reasons; (void)level; }
static void second(void *ref, uint32_t reasons, uint32_t level) { (void)ref; (void)reasons; (void)level; }

int main(void)
{
    struct piano_vm_pressure_slot slots[PIANO_VM_PRESSURE_SLOTS];
    unsigned int n = PIANO_VM_PRESSURE_SLOTS;
    memset(slots, 0, sizeof(slots));
    static_assert(PIANO_VM_PRESSURE_NORMAL == 0 && PIANO_VM_PRESSURE_WARNING == 1, "levels are XNU's");
    static_assert(PIANO_VM_PRESSURE_URGENT == 2 && PIANO_VM_PRESSURE_CRITICAL == 3, "levels are XNU's");
    static_assert(PIANO_VM_PRESSURE_LEVEL_CHANGE == 1 && PIANO_VM_PRESSURE_WIRED_SHORTAGE == 2, "reasons are flags");

    assert(piano_vm_kpi_slot_find(slots, n, first, NULL) == -1);     /* an empty table holds nothing */
    assert(piano_vm_kpi_slot_free(slots, n) == 0);
    slots[0].fn = first;
    assert(piano_vm_kpi_slot_find(slots, n, first, NULL) == 0);
    assert(piano_vm_kpi_slot_find(slots, n, second, NULL) == -1);    /* another function is another handler */
    assert(piano_vm_kpi_slot_free(slots, n) == 1);
    slots[0].busy = true;                                            /* its call is in flight while it is cleared */
    slots[0].fn = NULL;
    assert(piano_vm_kpi_slot_find(slots, n, first, NULL) == -1);
    assert(piano_vm_kpi_slot_free(slots, n) == 1);                   /* not handed out again before the call ends */
    slots[0].busy = false;
    assert(piano_vm_kpi_slot_free(slots, n) == 0);
    slots[1].fn = second;
    slots[1].ref = (void *)2;
    slots[2].fn = second;
    slots[2].ref = (void *)4;                                        /* one function, two references: two handlers */
    assert(piano_vm_kpi_slot_find(slots, n, second, (void *)4) == 2);
    assert(piano_vm_kpi_slot_find(slots, n, second, (void *)8) == -1);
    for (unsigned int i = 0; i < n; i++) {
        slots[i].fn = i & 1 ? second : first;
        slots[i].ref = (void *)(unsigned long)i;
    }
    assert(piano_vm_kpi_slot_free(slots, n) == -1);                  /* full */
    assert(piano_vm_kpi_slot_find(slots, n, NULL, NULL) == -1);      /* no handler is the empty slot */
    assert(piano_vm_kpi_slot_find(slots, n, second, (void *)5) == 5);
    puts("slots ok");
    return 0;
}
'''

ORDER_HARNESS = r'''
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "piano_vm_kpi.h"

static unsigned state=0x9e3779b9u;
static unsigned next(void) {state^=state<<13;state^=state>>7;state^=state<<17;return state;}
static void h(void *ref, uint32_t reasons, uint32_t level) { (void)ref; (void)reasons; (void)level; }

int main(void)
{
    struct piano_vm_pressure_slot slots[PIANO_VM_PRESSURE_SLOTS];
    struct piano_vm_pressure_slot *taken[PIANO_VM_PRESSURE_SLOTS];
    assert(piano_vm_kpi_class_ok(PIANO_VM_PRESSURE_CLASS_CACHE) && piano_vm_kpi_class_ok(PIANO_VM_PRESSURE_CLASS_BACKGROUND) &&
           piano_vm_kpi_class_ok(PIANO_VM_PRESSURE_CLASS_FOREGROUND) && piano_vm_kpi_class_ok(PIANO_VM_PRESSURE_CLASS_RENDER_SERVER));
    assert(!piano_vm_kpi_class_ok(PIANO_VM_PRESSURE_CLASS_COUNT) && !piano_vm_kpi_class_ok(7u));   /* an unknown class */
    assert(PIANO_VM_PRESSURE_CLASS_CACHE==0 && PIANO_VM_PRESSURE_CLASS_FOREGROUND==2 && PIANO_VM_PRESSURE_CLASS_RENDER_SERVER==3);

    /* The fixed table: the slot order is nothing like the class order; the pass calls CACHE, BACKGROUND, FOREGROUND,
       RENDER_SERVER, and inside a class the registration's serial. */
    memset(slots,0,sizeof(slots));
    for (unsigned i=0;i<4;i++) {
        slots[i].fn=h; slots[i].ref=(void *)(unsigned long)i; slots[i].serial=i; slots[i].cls=(uint8_t)(3-i);
    }
    assert(piano_vm_kpi_pass_take(slots,PIANO_VM_PRESSURE_SLOTS,taken,PIANO_VM_PRESSURE_CLASS_COUNT)==4);
    assert(taken[0]==&slots[3] && taken[1]==&slots[2] && taken[2]==&slots[1] && taken[3]==&slots[0]);

    /* Every random table: no entry is after its predecessor (piano_vm_kpi_after is the pass's own comparison), so the
       call order is by class and, inside a class, by registration - never by the slot. */
    for (unsigned round=0;round<2000;round++) {
        memset(slots,0,sizeof(slots));
        unsigned serial=0;
        for (unsigned i=0;i<PIANO_VM_PRESSURE_SLOTS;i++) {
            const int reg = (int)(next()%4u)!=0;
            slots[i].fn = reg ? h : NULL;
            slots[i].ref=(void *)(unsigned long)i;
            slots[i].serial = reg ? serial++ : 0;
            slots[i].cls=(uint8_t)(next()&3u);
        }
        unsigned count=piano_vm_kpi_pass_take(slots,PIANO_VM_PRESSURE_SLOTS,taken,PIANO_VM_PRESSURE_CLASS_COUNT);
        for (unsigned i=1;i<count;i++) assert(!piano_vm_kpi_after(taken[i-1],taken[i]));
        for (unsigned i=0;i<PIANO_VM_PRESSURE_SLOTS;i++) if (slots[i].fn) assert(slots[i].busy);
    }
    puts("order ok");
    return 0;
}
'''

RECLAIM_HARNESS = r'''
#include <assert.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include "piano_vm_kpi.h"

/* k27 0139: the synchronous pass over the kernel's own code: the snapshot with a bound (piano_vm_kpi_pass_take), the
   pass (piano_vm_kpi_pass_run) with its two kinds of handler, its stop rule and its lock discipline, the refusal rule
   (piano_vm_kpi_reclaim_allowed) and the ledger's text. The lock, the call counter and the end of a turn are the
   host's stand-ins for what piano_vm_kpi.c supplies. */

static unsigned state=0x9e3779b9u;
static unsigned next(void) {state^=state<<13;state^=state>>7;state^=state<<17;return state;}

struct handler {unsigned id;uint64_t bytes;unsigned calls;};
static unsigned held,counted,lockErrors,reasonErrors,calls;
static unsigned char log[PIANO_VM_PRESSURE_SLOTS];
static const uint32_t reasonsOfAPass=PIANO_VM_PRESSURE_WIRED_SHORTAGE|PIANO_VM_PRESSURE_SYNCHRONOUS;

/* The ABI of before k27 0139: returns nothing, so it counts 0. */
static void plain(void *ref,uint32_t reasons,uint32_t level)
{
    struct handler *h=ref;(void)reasons;(void)level;
    if(held)++lockErrors;
    log[calls]=(unsigned char)h->id;++calls;++h->calls;
}
/* k27 0139: returns the bytes it released. */
static uint64_t freed(void *ref,uint32_t reasons,uint32_t level)
{
    struct handler *h=ref;(void)level;
    if(held)++lockErrors;
    if(reasons!=reasonsOfAPass)++reasonErrors;
    log[calls]=(unsigned char)h->id;++calls;++h->calls;
    return h->bytes;
}

static void lock(void *ctx) {(void)ctx;if(held)++lockErrors;held=1;}
static void unlock(void *ctx) {(void)ctx;held=0;}
static void count_call(void *ctx) {(void)ctx;++counted;}
static void turn_end(void *ctx,struct piano_vm_pressure_slot *slot) {(void)ctx;if(!held)++lockErrors;slot->busy=false;}
static void woke(void *ctx,struct piano_vm_pressure_slot *slot) {(void)ctx;(void)slot;if(held)++lockErrors;}
static const struct piano_vm_kpi_pass_ops ops={lock,unlock,count_call,turn_end,woke};

/* One pass as piano_vm_pressure_deliver runs it: the snapshot under the lock, then the pass. */
static uint64_t deliver(struct piano_vm_pressure_slot *slots,uint32_t below,uint64_t want)
{
    struct piano_vm_pressure_slot *taken[PIANO_VM_PRESSURE_SLOTS];
    unsigned count;
    lock(0);
    count=piano_vm_kpi_pass_take(slots,PIANO_VM_PRESSURE_SLOTS,taken,below);
    unlock(0);
    return piano_vm_kpi_pass_run(&ops,0,taken,count,reasonsOfAPass,PIANO_VM_PRESSURE_NORMAL,want);
}

/* A full table of alternating kinds; ordered: its slots of a class below `below`, by class and then by serial (the
   reference order, sorted here by the same comparison the pass uses). */
static unsigned fill(struct piano_vm_pressure_slot *slots,struct piano_vm_pressure_slot *ordered[PIANO_VM_PRESSURE_SLOTS],
    struct handler *handlers,uint32_t below)
{
    unsigned n=0;
    memset(slots,0,PIANO_VM_PRESSURE_SLOTS*sizeof *slots);
    for(unsigned i=0;i<PIANO_VM_PRESSURE_SLOTS;i++) {
        slots[i].fn=i&1?piano_vm_kpi_pointer(freed):plain;      /* as register_bytes and register_class store them */
        slots[i].returns_bytes=(i&1)!=0;
        slots[i].ref=&handlers[i];
        slots[i].serial=i;
        slots[i].cls=(uint8_t)((i*7u)%4u);
        if(slots[i].cls<below)ordered[n++]=&slots[i];
    }
    for(unsigned i=1;i<n;i++) {
        struct piano_vm_pressure_slot *candidate=ordered[i];
        unsigned at=i;
        while(at && piano_vm_kpi_after(ordered[at-1],candidate)) {ordered[at]=ordered[at-1];--at;}
        ordered[at]=candidate;
    }
    return n;
}

struct sink {char *text;size_t size,at;};
static int sink_take(void *ctx,const char *text,size_t len)
{
    struct sink *s=ctx;
    if(s->at+len>=s->size)return 1;
    memcpy(s->text+s->at,text,len);s->at+=len;
    return 0;
}
static int stop_second(void *ctx,const char *text,size_t len)
{
    unsigned *pieces=ctx;(void)text;(void)len;
    return ++*pieces==2?7:0;
}

int main(void)
{
    static struct piano_vm_pressure_slot slots[PIANO_VM_PRESSURE_SLOTS],*ordered[PIANO_VM_PRESSURE_SLOTS];
    static struct handler handlers[PIANO_VM_PRESSURE_SLOTS];
    assert(PIANO_VM_PRESSURE_SLOTS==16);                       /* k27 0139: the table takes 16 handlers, 8 before */
    assert(PIANO_VM_PRESSURE_SYNCHRONOUS==0x4u && (PIANO_VM_PRESSURE_SYNCHRONOUS&PIANO_VM_PRESSURE_WIRED_SHORTAGE)==0);
    assert(PIANO_MEM_STATES==6 && PIANO_MEM_ACTIVE==2 && PIANO_MEM_PARKED==3 && PIANO_MEM_HELD==5 && PIANO_MEM_ROWS==16);

    /* The table takes 16 handlers of either kind: the 17th has no slot, and a pointer of either kind is found. */
    for(unsigned i=0;i<PIANO_VM_PRESSURE_SLOTS;i++) {
        handlers[i].id=i;handlers[i].bytes=0;handlers[i].calls=0;
        slots[i].fn=i&1?piano_vm_kpi_pointer(freed):plain;
        slots[i].returns_bytes=(i&1)!=0;
        slots[i].ref=&handlers[i];slots[i].serial=i;slots[i].cls=(uint8_t)(i&3u);slots[i].busy=false;
    }
    assert(piano_vm_kpi_slot_find(slots,PIANO_VM_PRESSURE_SLOTS,piano_vm_kpi_pointer(freed),&handlers[15])==15);
    assert(piano_vm_kpi_slot_find(slots,PIANO_VM_PRESSURE_SLOTS,plain,&handlers[14])==14);
    assert(piano_vm_kpi_slot_free(slots,PIANO_VM_PRESSURE_SLOTS)==-1);                       /* full: KERN_NO_SPACE */
    slots[15].fn=NULL;slots[15].busy=true;                                                  /* unregistered, its call in flight */
    assert(piano_vm_kpi_slot_free(slots,PIANO_VM_PRESSURE_SLOTS)==-1);                       /* not handed out again */
    slots[15].busy=false;
    assert(piano_vm_kpi_slot_free(slots,PIANO_VM_PRESSURE_SLOTS)==15);

    /* The bound: a pass up to a class takes exactly the classes below it, in the pass's order, and marks them busy;
       the classes from it on are neither taken nor marked. */
    for(uint32_t below=0;below<=PIANO_VM_PRESSURE_CLASS_COUNT;below++) {
        struct piano_vm_pressure_slot *taken[PIANO_VM_PRESSURE_SLOTS];
        const unsigned n=fill(slots,ordered,handlers,below);
        lock(0);
        const unsigned count=piano_vm_kpi_pass_take(slots,PIANO_VM_PRESSURE_SLOTS,taken,below);
        unlock(0);
        assert(count==n);
        for(unsigned i=0;i<count;i++) {
            assert(taken[i]==ordered[i] && taken[i]->cls<below && taken[i]->busy);
            if(i)assert(!piano_vm_kpi_after(taken[i-1],taken[i]));
        }
        for(unsigned i=0;i<PIANO_VM_PRESSURE_SLOTS;i++)assert(slots[i].busy==(slots[i].cls<below));
    }

    /* The stop rule and the refusal rule. */
    assert(!piano_vm_kpi_pass_stops(0,0) && !piano_vm_kpi_pass_stops(UINT64_MAX,0));   /* the kernel's own pass has no target */
    assert(!piano_vm_kpi_pass_stops(0,1) && piano_vm_kpi_pass_stops(1,1) && piano_vm_kpi_pass_stops(4096,4095));
    assert(piano_vm_kpi_reclaim_allowed(NULL,(void *)1u,PIANO_VM_PRESSURE_CLASS_FOREGROUND));       /* no pass runs */
    assert(piano_vm_kpi_reclaim_allowed((void *)2u,(void *)1u,PIANO_VM_PRESSURE_CLASS_COUNT));      /* another thread's pass: the caller waits for the turn */
    assert(!piano_vm_kpi_reclaim_allowed((void *)1u,(void *)1u,PIANO_VM_PRESSURE_CLASS_BACKGROUND)); /* from inside a handler of the pass this thread runs */
    assert(!piano_vm_kpi_reclaim_allowed((void *)2u,(void *)1u,PIANO_VM_PRESSURE_CLASS_COUNT+1u));  /* a class that is not one */
    assert(piano_vm_kpi_reclaim_allowed(NULL,(void *)1u,0));                                       /* the cache class: nothing is below it */

    /* Every random table and every target: the pass calls the registered handlers below the bound in the reference
       order, each once, adds what the handlers that return bytes report (a plain one 0), and stops at the first
       handler after which the sum has reached the target; with no target it calls all of them. Every slot ends its
       turn, and nothing runs under the lock. */
    for(unsigned round=0;round<20000;round++) {
        const uint32_t below=next()%(PIANO_VM_PRESSURE_CLASS_COUNT+1u);
        const unsigned n=fill(slots,ordered,handlers,below);
        uint64_t sum=0,want=0,freedBytes;
        unsigned called=0;
        bool stopped=false;
        for(unsigned i=0;i<PIANO_VM_PRESSURE_SLOTS;i++) {        /* some slots are left empty; every byte figure is random */
            if(!(next()%5u))slots[i].fn=NULL;
            handlers[i].bytes=(next()&7u)?(uint64_t)(next()%4096u)*4096u:0;
        }
        const unsigned kind=next()%4u;
        if(kind==1)want=(uint64_t)(next()%20000u)*4096u;          /* a target the pass may or may not reach */
        else if(kind==2)want=UINT64_MAX;                         /* never reached: every handler is called */
        calls=0;counted=0;
        freedBytes=deliver(slots,below,want);
        for(unsigned i=0;i<n;i++) {
            const struct piano_vm_pressure_slot *slot=ordered[i];
            if(!stopped && slot->fn!=NULL) {
                const struct handler *h=slot->ref;
                assert(called<calls && log[called]==h->id);
                ++called;
                if(slot->returns_bytes)sum+=h->bytes;
                stopped=piano_vm_kpi_pass_stops(sum,want);
            }
        }
        assert(called==calls && counted==calls && freedBytes==sum);
        for(unsigned i=0;i<PIANO_VM_PRESSURE_SLOTS;i++)assert(!slots[i].busy);
    }
    assert(lockErrors==0 && reasonErrors==0 && !held);

    /* The ledger's text: the columns of POLICY-system-memory.md 2.4, the same for every driver. The layout is the one
       PianoMem.h's Row mirrors (client, six states, six counters, the pid, its bytes). */
    {
        struct piano_mem_row rows[PIANO_MEM_ROWS];
        const struct piano_mem_row *pointers[PIANO_MEM_ROWS];
        char line[PIANO_MEM_ROW_TEXT],small[16],text[PIANO_MEM_ROWS*PIANO_MEM_ROW_TEXT];
        struct sink sink={text,sizeof text,0};
        unsigned pieces=0;
        size_t lines=0;
        memset(rows,0,sizeof rows);
        assert(sizeof(struct piano_mem_row)==120 && offsetof(struct piano_mem_row,bytes)==8 &&
               offsetof(struct piano_mem_row,tables)==56 && offsetof(struct piano_mem_row,top_pid)==104 &&
               offsetof(struct piano_mem_row,top_bytes)==112);
        rows[0].client="gpu";
        for(unsigned i=0;i<PIANO_MEM_STATES;i++)rows[0].bytes[i]=i+1;
        rows[0].tables=7;rows[0].contiguous=8;rows[0].peak_active=9;rows[0].refused_iova=10;rows[0].refused_memory=11;
        rows[0].reclaimed=12;rows[0].top_pid=13;rows[0].top_bytes=14;
        const int n=piano_mem_row_line(&rows[0],line,sizeof line);
        assert(n>0 && line[n]=='\0');
        assert(!strcmp(line,"client=gpu reserved-va=1 backed=2 active=3 parked=4 volatile=5 held=6 tables=7 contiguous=8 "
                            "peak-active=9 refused-iova=10 refused-memory=11 reclaimed=12 top=13:14"));
        assert(piano_mem_row_line(&rows[0],small,sizeof small)==n && small[15]=='\0' && !strncmp(small,line,15));   /* cut; the length is the whole */
        assert(piano_mem_row_line(&rows[0],small,1)==n && small[0]=='\0');
        rows[1].client=NULL;                                      /* a driver that set no name: the column is empty, never a fault */
        rows[2].client="wifi";rows[2].bytes[PIANO_MEM_ACTIVE]=UINT64_MAX;rows[2].contiguous=UINT64_MAX;rows[2].top_bytes=UINT64_MAX;
        assert(piano_mem_row_line(&rows[1],line,sizeof line)>0 && !strncmp(line,"client= reserved-va=0",20));
        assert(piano_mem_row_line(&rows[2],line,sizeof line)>0 && strstr(line," active=18446744073709551615") &&
               strstr(line," contiguous=18446744073709551615") && strstr(line," top=0:18446744073709551615"));
        for(unsigned i=0;i<PIANO_MEM_ROWS;i++)pointers[i]=&rows[i%3];
        assert(piano_mem_rows_emit(pointers,PIANO_MEM_ROWS,sink_take,&sink)==0);             /* every row fits the 16 the ledger takes */
        for(size_t i=0;i<sink.at;i++)lines+=text[i]=='\n';
        assert(lines==PIANO_MEM_ROWS && sink.at<sizeof text && text[0]=='c' && text[sink.at-1]=='\n');
        assert(piano_mem_rows_emit(pointers,0,sink_take,&sink)==0);
        assert(piano_mem_rows_emit(pointers,3,stop_second,&pieces)==7 && pieces==2);         /* the error stops it and is returned */
    }
    puts("reclaim ok");
    return 0;
}
'''

WC_HARNESS = r'''
#include <stdint.h>
#include <stddef.h>
#include "pmap_piano_gpu_wc.h"
int match(unsigned mode, const uint8_t *property, size_t length, uint64_t window, uint64_t pa)
{
    struct piano_gpu_wc_run runs[PIANO_GPU_WC_RUNS];
    unsigned count = piano_gpu_wc_load(mode, property, length, window, runs);
    return piano_gpu_wc_contains(runs, count, pa);
}
unsigned load(unsigned mode, const uint8_t *property, size_t length, uint64_t window)
{
    struct piano_gpu_wc_run runs[PIANO_GPU_WC_RUNS];
    return piano_gpu_wc_load(mode, property, length, window, runs);
}
'''


def l2_pages(vbase, entries):
    """start.s's create_bootstrap_mapping: one L2 page per 512 entries, the first short by the base's offset."""
    left = 512 - ((vbase >> 21) & 511)
    pages = 0
    while entries > 0:
        pages += 1
        entries -= min(entries, left)
        left = 512
    return pages


def bootstrap_pages(window_bytes, header_offset, kernel_va=KERNEL_VA):
    """Pages of the pool start.s needs for a window: two L1 roots, the L2 pages of both mappings, the level-0 table."""
    entries = (window_bytes - header_offset) >> 21
    return 3 + l2_pages(header_offset, entries) + l2_pages(kernel_va + header_offset, entries)


def worst_pages(window_bytes):
    """The most any offset of the kernel inside the window can take: the base straddling a 1 GiB region."""
    return 3 + 2 * l2_pages((1 << 30) - (1 << 21), (window_bytes >> 21) - 1)


NUMBERS = ('0130', '0131', '0132', '0133', '0134', '0135', '0136', '0137', '0138', '0139')
KPI_SOURCE = KPI_HEADER.with_suffix('.c')
SYSCTL = Path('bsd/dev/arm64/sysctl.c')
# The files k27 0139 changes (its own hunks over what the patches before it show of them).
AMENDED = (KPI_HEADER, KPI_SOURCE, SYSCTL)


def patch(number):
    return next(iter(sorted(SERIES.glob(number + '-*.patch'))))


def sections(path):
    """[(name, text)] of a patch's files, each as its hunks' context and added lines stitched (its post-image)."""
    out = []
    for section in re.split(r'(?m)^diff --git ', path.read_text())[1:]:
        name = Path(section.split('\n', 1)[0].split(' b/', 1)[1])
        lines, hunk = [], False
        for line in section.splitlines(keepends=True):
            if line.startswith('@@'):
                hunk = True
            elif hunk and line[:1] in (' ', '+'):
                lines.append(line[1:])
        out.append((name, ''.join(lines)))
    return out


def stitched(numbers):
    """{path: text} of the files the patches touch, as their hunks show them (what a host without the XNU source has)."""
    files = {}
    for number in numbers:
        for name, text in sections(patch(number)):
            files[name] = files.get(name, '') + ('\n' if name in files else '') + text
    return files


def compile(source, *flags, sanitizers=()):
    executable = source.parent / 'test'
    subprocess.run([os.environ.get('CC', 'cc'), '-std=c11', '-Wall', '-Wextra', '-Werror', '-O1', *sanitizers,
                    *flags, str(source), '-o', str(executable)], check=True)
    return executable


def wc_header(scratch):
    """0077's header with 0089's hunks for it applied, as test-piano-gpu-wc.py does."""
    text77, text89 = WC77.read_text(), WC89.read_text() if WC89.exists() else ''
    header = text77.split(f'+++ b/osfmk/arm/pmap/{WC_HEADER}\n', 1)[1]
    header = ''.join(line[1:] for line in header.splitlines(keepends=True) if line.startswith('+'))
    tree = scratch / 'tree/osfmk/arm/pmap'
    tree.mkdir(parents=True)
    (tree / WC_HEADER).write_text(header)
    if text89:
        start = text89.index(f'diff --git a/osfmk/arm/pmap/{WC_HEADER} ')
        end = text89.find('\ndiff --git ', start + 1)
        subprocess.run(['patch', '-s', '-p1', '-d', str(scratch / 'tree')],
                       input=text89[start:end + 1 if end >= 0 else None].encode(), check=True)
    return tree / WC_HEADER


ARM_INIT = Path('osfmk/arm/arm_init.c')
BANKS_HARNESS = r'''
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <setjmp.h>
/* The kernel's own reader of /chosen/darwinboot-dram-banks: k27 0134's declarations and predicate, 0138's compaction and
   the statement of arm_init as the patches leave it. SECURITY_READ_ONLY_LATE is nothing on the host; the property comes
   from the fixture in place of the device tree; panic is the length gate's answer. */
#define SECURITY_READ_ONLY_LATE(x) x
#define kSuccess 0
uint64_t gDramBase, gDramSize;
%(decls)s%(compact)s%(predicate)sstatic jmp_buf g_panic;
static const void *g_property;
static unsigned int g_property_size, g_present;
static int SecureDTGetProperty(void *chosen, const char *name, const void **value, unsigned int *size)
{
    (void)chosen;
    if (!g_present || strcmp(name, "darwinboot-dram-banks")) { return -1; }
    *value = g_property; *size = g_property_size;
    return kSuccess;
}
static void panic(const char *fmt, ...) { (void)fmt; longjmp(g_panic, 1); }
static void bank_list(void *chosen, unsigned int dt_entry_size)
{
%(statement)s}
int main(int argc, char **argv)
{
    /* banks DRAM_BASE DRAM_SIZE absent | zero:BYTES | hex:HEX [PA ...]: the list the kernel keeps, then each PA's answer */
    static uint8_t property[4096];
    unsigned int length = 0;
    if (argc < 4) { return 2; }
    gDramBase = strtoull(argv[1], NULL, 0); gDramSize = strtoull(argv[2], NULL, 0);
    if (!strncmp(argv[3], "zero:", 5)) {
        length = (unsigned int)atoi(argv[3] + 5);
    } else if (!strncmp(argv[3], "hex:", 4)) {
        for (const char *h = argv[3] + 4; h[0] && h[1] && length < sizeof(property); h += 2) {
            unsigned int byte; sscanf(h, "%%2x", &byte); property[length++] = (uint8_t)byte;
        }
    }
    boot_dram_bank_count = 0;
    memset(boot_dram_banks, 0, sizeof(boot_dram_banks));
    g_property = property; g_property_size = length; g_present = length != 0;
    if (setjmp(g_panic)) { puts("panic"); return 0; }
    bank_list(NULL, 0);
    printf("count %%u\n", boot_dram_bank_count);
    for (int i = 4; i < argc; ++i) {
        uint64_t pa = strtoull(argv[i], NULL, 0);
        printf("%%#llx %%d\n", (unsigned long long)pa, arm_is_dram_address(pa));
    }
    return 0;
}
'''


def arm_init_text(scratch, files):
    """osfmk/arm/arm_init.c as the series leaves the parts of it the patches show: 0134's post-image, then the hunks of every
    later patch for the file applied to that (patch(1) finds them by their context). A hunk's post-image alone is not the
    file: 0138 changes a statement 0134 added, three lines below where its context begins."""
    tree = scratch / 'tree'
    path = tree / ARM_INIT
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(files[ARM_INIT])
    for number in NUMBERS[NUMBERS.index('0134') + 1:]:
        for section in re.split(r'(?m)^diff --git ', patch(number).read_text())[1:]:
            if section.startswith(f'a/{ARM_INIT} '):
                subprocess.run(['patch', '-s', '-p1', '-d', str(tree)], input=('diff --git ' + section).encode(), check=True,
                               capture_output=True)
    return path.read_text()


def amended(scratch, files, number):
    """{path: text} of the files `number` changes, as the series leaves them: what the patches before show of each (their hunks'
    post-images stitched), with the patch's own hunks applied over that. A hunk's post-image alone is not the file."""
    tree = scratch / 'amended'
    tree.mkdir(parents=True, exist_ok=True)
    text = patch(number).read_text()
    before = stitched(NUMBERS[:NUMBERS.index(number)])      # what the patches before it show of every file
    out = dict(files)
    for section in re.split(r'(?m)^diff --git ', text)[1:]:
        name = Path(section.split('\n', 1)[0].split(' b/', 1)[1])
        path = tree / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(before[name])
        result = subprocess.run(['patch', '-s', '-p1', '-d', str(tree)], input=('diff --git ' + section).encode(),
                                capture_output=True)
        assert result.returncode == 0, (f'k27 {number} hunks for {name} do not apply: '
                                        f'{result.stdout.decode()[-1000:]}{result.stderr.decode()[-2000:]}')
        out[name] = path.read_text()
    return out


def banks_harness(init):
    """BANKS_HARNESS with the series' own lines: the declarations and arm_is_dram_address (0134), arm_dram_banks_compact when a
    patch adds it (0138; absent, the harness is the reader before that patch), and arm_init's bank-list statement."""
    decls = re.search(r'static SECURITY_READ_ONLY_LATE\(uint64_t\) boot_dram_banks\[16\]\[2\];\n'
                      r'static SECURITY_READ_ONLY_LATE\(unsigned int\) boot_dram_bank_count;\n', init)
    predicate = re.search(r'int\narm_is_dram_address\(uint64_t addr\)\n\{.*?\n\}\n', init, re.S)
    statement = re.search(r'\n(\tconst void \*banks;\n\tif \(SecureDTGetProperty\(chosen, "darwinboot-dram-banks".*?\n\t\}\n)',
                          init, re.S)
    compact = re.search(r'static unsigned int\narm_dram_banks_compact\(.*?\n\}\n', init, re.S)
    assert decls and predicate and statement, "0134's reader is not in osfmk/arm/arm_init.c"
    return BANKS_HARNESS % {'decls': decls.group(0), 'predicate': predicate.group(0),
                            'compact': (compact.group(0) + '\n') if compact else '', 'statement': statement.group(1)}


def banks_run(executable, dram, spec, *pas):
    """(bank count, or None when the length gate panicked; {PA: is DRAM}) of the kernel's reader over the property SPEC."""
    out = subprocess.check_output([str(executable), hex(dram[0]), hex(dram[1]), spec, *map(hex, pas)], text=True)
    lines = out.splitlines()
    count = None if lines[0] == 'panic' else int(lines[0].split()[1])
    return count, {int(pa, 16): int(answer) for pa, answer in (line.split() for line in lines[1:])}


def pairs(*banks):
    """A /chosen/darwinboot-dram-banks property: 16-byte base/size pairs, zero padded as DarwinBoot writes its table."""
    return 'hex:' + b''.join(struct.pack('<QQ', *bank) for bank in banks).ljust(16 * 16, b'\0').hex()


def load_module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def universal_adt():
    """(the property DarwinBoot's universal ADT carries, that ADT's static (dram-base, dram-size)): the real producer's
    (tooling/adt/adt_memory_plan.py) on the smallest ADT with a /chosen. An FD before 0006 leaves the property as it is."""
    memory = load_module('adt_memory_plan', REPO / 'tooling/adt/adt_memory_plan.py')
    tree = memory.add_memory_plan_placeholders(load_module('adt_fixtures', REPO / 'tooling/adt/test-adt-memory-plan.py').old_tree())
    facts = load_module('ram_profiles', REPO / 'tooling/adt/ram_profiles.py').adt_facts(tree)
    return memory.memory_plan_properties(tree)['darwinboot-dram-banks'], (facts['dram_base'], facts['dram_size'])


def plan_banks(name):
    """MemoryPlan's L0 banks of a SKU fixture, as DarwinBoot writes them into the ADT: (dram base, dram size, [(base, size)])."""
    binding = load_module('memory_plan', REPO / 'tooling/adt/memory_plan.py')
    fixtures = load_module('memory_fixtures', REPO / 'tooling/adt/test-memory-plan.py')
    banks, grants = fixtures.sku(name)
    plan = binding.MemoryPlan().build(fixtures.Fdt().build(banks, grants, fixtures.HELD), fixtures.FDT_PA,
                                      fixtures.conventional(banks), 120 * MIB)
    return plan.dram_base, plan.dram_size, binding.ranges(plan, 'banks')


class DramBankListTests(unittest.TestCase):
    """/chosen/darwinboot-dram-banks through the kernel's own reader. A boot loader without the memory plan (an FD before
    firmware/patches/darwinboot/0006) leaves the universal ADT's placeholder as it is, 256 zero bytes: that is no list, and
    dram-base/dram-size decide what is DRAM (the review of 2026-12-08: sixteen empty banks made every WC mapping Device-GRE)."""
    executable = None
    files = {}

    def test_an_old_fd_s_placeholder_is_no_list(self):
        prop, dram = universal_adt()
        self.assertEqual((len(prop), prop.count(0)), (256, 256))
        count, answer = banks_run(self.executable, dram, 'hex:' + prop.hex(), 0x8dc7ed000, 0x8c0004000,
                                  dram[0] + dram[1], 0x8c0000000 - 0x1000)
        self.assertEqual(count, 0, 'an all-zero list is no list')
        # wimg_to_pte's VM_WIMG_WCOMB case gives Normal WC when is_dram_addr(pa) says DRAM (0077), and that is this
        # predicate (0134): an ordinary DMA address of the window is DRAM again, as with no list at all.
        self.assertEqual(answer, {0x8dc7ed000: 1, 0x8c0004000: 1, dram[0] + dram[1]: 0, 0x8c0000000 - 0x1000: 0})

    def test_no_property_is_the_scalar(self):
        count, answer = banks_run(self.executable, (0x8c0000000, 0x140000000), 'absent', 0x8c0004000, 0x9ffffff000)
        self.assertEqual((count, answer), (0, {0x8c0004000: 1, 0x9ffffff000: 0}))

    def test_a_plan_s_list_decides(self):
        base, size, banks = plan_banks('16g')
        self.assertEqual(banks, [(0x80000000, 2 << 30), (0x880000000, 6 << 30), (0xa00000000, 8 << 30)])
        first = [b + 0x1000 for b, _ in banks]                 # the second page of each bank
        last = [b + n - 0x1000 for b, n in banks]              # each bank's last page
        hole = banks[0][0] + banks[0][1] + 0x1000              # between the low bank and region 1
        top = banks[-1][0] + banks[-1][1]
        count, answer = banks_run(self.executable, (base, size), pairs(*banks), *first, *last, hole, top)
        self.assertEqual(count, 3)
        # The list knows the hole below region 1, which the scalar (dram-base + dram-size) covers, and the banks above it,
        # which the scalar (the banks' sum, not their span) does not reach.
        self.assertEqual(answer, {**{pa: 1 for pa in first + last}, hole: 0, top: 0})

    def test_padding_entries_are_skipped(self):
        top = 0x880000000 + (6 << 30)
        count, answer = banks_run(self.executable, (0x8c0000000, 0x140000000), pairs((0, 0), (0x880000000, 6 << 30), (0, 0)),
                                  0x880000000, top - 0x1000, top, 0)
        self.assertEqual((count, answer), (1, {0x880000000: 1, top - 0x1000: 1, top: 0, 0: 0}))

    def test_a_list_no_plan_wrote_is_no_list(self):
        dram = (0x8c0000000, 0x140000000)
        for name, table in (('a bank that wraps', ((0x880000000, 1 << 30), (0xfffffffffff00000, 0x200000))),
                            ('overlap', ((0x880000000, 2 << 30), (0x8ff000000, 2 << 30))),
                            ('not ascending', ((0xa00000000, 1 << 30), (0x880000000, 1 << 30)))):
            with self.subTest(table=name):
                # 0x890000000 is in the first bank and not in the scalar: the list was dropped, the scalar decides.
                self.assertEqual(banks_run(self.executable, dram, pairs(*table), 0x8c0004000, 0x890000000),
                                 (0, {0x8c0004000: 1, 0x890000000: 0}))

    def test_the_length_gate_is_kept(self):
        dram = (0x8c0000000, 0x140000000)
        for spec in ('hex:' + bytes(8).hex(), 'hex:' + bytes(272).hex()):
            with self.subTest(spec=spec[:12]):
                self.assertEqual(banks_run(self.executable, dram, spec), (None, {}))
        self.assertEqual(banks_run(self.executable, dram, pairs((0x8c0000000, 0x140000000)))[0], 1)
        self.assertEqual(banks_run(self.executable, dram, 'zero:16')[0], 0, 'one empty bank is no list either')

    def test_write_combining_follows_the_predicate(self):
        """0077 keeps is_dram_addr(pa) the first test of the VM_WIMG_WCOMB case, and 0134 makes it arm_is_dram_address."""
        text = WC77.read_text()
        self.assertIn('-\t\tif (is_dram_addr(pa)) {\n+\t\tif (is_dram_addr(pa) ||\n', text)
        self.assertIn(' \t\t\tpte = ARM_PTE_ATTRINDX(CACHE_ATTRINDX_WRITECOMB);\n', text)
        header = self.files[Path('osfmk/mach/arm/vm_param.h')]
        self.assertIn('extern int arm_is_dram_address(uint64_t addr);\n#define is_dram_addr(addr) arm_is_dram_address((uint64_t)(addr))\n', header)
        self.assertIn('#define is_dram_addr(addr)      (((uint64_t)(addr) - gDramBase) < gDramSize)\n', header)


class BootstrapTableTests(unittest.TestCase):
    pages = 64

    def test_the_pool_holds_every_window_whatever_the_kernel_s_offset(self):
        for gb, span in WINDOWS.items():
            window = span - 4 * MIB
            with self.subTest(gb=gb):
                self.assertLessEqual(worst_pages(window), self.pages)
                for offset in (0, 0x1000, 0x4000, (1 << 21) - 0x1000, (1 << 30) - 0x1000, (1 << 30) + 0x4000):
                    for kva in (KERNEL_VA, kc_layout.LEGACY_LINK_BASE, 0xfffffff004004000, 0xfffffe800000001 + 0x4000):
                        self.assertLessEqual(bootstrap_pages(window, offset, kva), self.pages)

    def test_the_bound_is_29_gib_and_was_21(self):
        gib = 1 << 30
        self.assertLessEqual(worst_pages(29 * gib), self.pages)
        self.assertGreater(worst_pages(30 * gib), self.pages)
        self.assertLessEqual(worst_pages(21 * gib), 48)        # k27-baseline 0051's bound
        self.assertEqual(worst_pages(22 * gib), 49)            # the 24 GB unit: one page more than 48 gave

    def test_the_patch_raises_the_pool_to_64_pages(self):
        text = patch('0135').read_text()
        self.assertIn('-#define BOOTSTRAP_TABLE_SIZE (ARM_PGBYTES * 48)', text)
        self.assertIn('+#define BOOTSTRAP_TABLE_SIZE (ARM_PGBYTES * 64)', text)
        self.assertIn('3 + 2 * (GiB + 1)', text)
        self.assertIn('29 GiB whatever', text)


class KpiTests(unittest.TestCase):
    files = {}
    executable = None
    orderExecutable = None

    def test_the_handler_table_rules(self):
        self.assertEqual(subprocess.check_output([self.executable], text=True), 'slots ok\n')

    def test_a_managed_page_is_what_pmap_validates(self):
        source = self.files[KPI_HEADER.with_suffix('.c')]
        self.assertIn('piano_ram_page_managed(ppnum_t pn)\n{\n\treturn pmap_valid_page(pn);\n}\n', source)
        header = self.files[KPI_HEADER]
        self.assertIn('#define PIANO_VM_PRESSURE_NORMAL    0u\n', header)
        self.assertIn('#define PIANO_VM_PRESSURE_CRITICAL  3u\n', header)
        self.assertIn('#define PIANO_VM_PRESSURE_LEVEL_CHANGE  0x1u', header)
        self.assertIn('#define PIANO_VM_PRESSURE_WIRED_SHORTAGE 0x2u', header)
        self.assertIn('typedef void (*piano_vm_pressure_fn)(void *ref, uint32_t reasons, uint32_t level);', header)
        self.assertIn('typedef uint64_t (*piano_vm_pressure_bytes_fn)(void *ref, uint32_t reasons, uint32_t level);', header)
        self.assertIn('extern kern_return_t piano_vm_pressure_register(piano_vm_pressure_fn fn, void *ref);', header)
        self.assertIn('extern kern_return_t piano_vm_pressure_unregister(piano_vm_pressure_fn fn, void *ref);', header)
        self.assertIn('wait for a lock a thread wiring memory may hold', header)

    def test_the_kpi_is_what_the_drivers_see(self):
        self.assertIn('package/include/PianoRam.h', self.files[KPI_HEADER])   # the drivers' copy of the ABI
        self.assertIn('piano_vm_pressure_register(piano_vm_pressure_fn fn, void *ref)', self.files[KPI_HEADER.with_suffix('.c')])

    def test_the_pass_calls_the_classes_and_register_is_the_foreground_class(self):
        """The ONE change (ADDENDUM-arbitration.md 5): the class per slot and the pass's order, and the old register
        keeping its ABI by landing in the foreground class."""
        source = self.files[KPI_HEADER.with_suffix('.c')]
        self.assertIn('piano_vm_kpi_class_ok(cls)', source)                                   # an unknown class is refused
        self.assertIn('piano_vm_pressure_slots[index].serial = piano_vm_pressure_serial++;', source)
        self.assertIn('piano_vm_pressure_slots[index].cls = (uint8_t)cls;', source)          # the class per slot
        self.assertIn('return piano_vm_pressure_add(fn, ref, PIANO_VM_PRESSURE_CLASS_FOREGROUND, false);', source)
        self.assertIn('count = piano_vm_kpi_pass_take(piano_vm_pressure_slots, PIANO_VM_PRESSURE_SLOTS, taken, below_class);', source)
        header = self.files[KPI_HEADER]
        self.assertIn('#define PIANO_VM_PRESSURE_CLASS_CACHE         0u', header)
        self.assertIn('#define PIANO_VM_PRESSURE_CLASS_RENDER_SERVER 3u', header)
        self.assertIn('piano_vm_kpi_after(const struct piano_vm_pressure_slot *a, const struct piano_vm_pressure_slot *b)', header)
        self.assertIn('return a->cls != b->cls ? a->cls > b->cls : a->serial > b->serial;', header)
        self.assertIn('piano_vm_pressure_order(struct piano_vm_pressure_slot **taken, unsigned int count)', header)
        self.assertIn('piano_vm_kpi_pass_take(struct piano_vm_pressure_slot *slots, unsigned int count,', header)

    def test_the_class_order_is_the_kernel_s_own_code(self):
        self.assertEqual(subprocess.check_output([self.orderExecutable], text=True), 'order ok\n')
    def test_the_kernel_notes_at_the_two_decisions_only(self):
        pageout = self.files[Path('osfmk/vm/vm_pageout.c')]
        self.assertEqual(pageout.count('piano_vm_pressure_note_level('), 1)
        self.assertIn('\t\t\tif (old_level != memorystatus_vm_pressure_level) {\n'
                      '\t\t\t\tthread_wakeup(&vm_pageout_state.vm_pressure_changed);\n'
                      '\t\t\t\t/* piano (k27 0136): the drivers\' memory handlers are told of the new level. */\n'
                      '\t\t\t\tpiano_vm_pressure_note_level((uint32_t) new_level);\n'
                      '\t\t\t}\n', pageout)
        fault = self.files[Path('osfmk/vm/vm_fault.c')]
        self.assertEqual(fault.count('piano_vm_pressure_note_shortage();'), 2)
        self.assertIn('\t\tcase VM_FAULT_MEMORY_SHORTAGE:\n\t\t\tif (fault_info->fi_change_wiring) {\n'
                      '\t\t\t\t/* piano (k27 0136): a thread wiring memory is about to wait for pages. */\n'
                      '\t\t\t\tpiano_vm_pressure_note_shortage();\n\t\t\t}\n', fault)
        self.assertIn('\t\tcase VM_FAULT_MEMORY_SHORTAGE:\n\t\t\t/* piano (k27 0136): a thread wiring memory is about'
                      ' to wait for pages. */\n\t\t\tpiano_vm_pressure_note_shortage();\n\t\t\tif (vm_page_wait(interruptible))',
                      fault)

    def test_the_notes_take_no_lock_and_the_pass_calls_on_its_own_thread(self):
        source = self.files[KPI_HEADER.with_suffix('.c')]
        self.assertIn('kernel_thread_start_priority(piano_vm_pressure_delivery_thread, NULL,', source)
        self.assertIn('STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, piano_vm_pressure_start);', source)
        for name in ('piano_vm_pressure_note_level', 'piano_vm_pressure_note_shortage'):
            body = source[source.index(f'\n{name}('):]
            body = body[:body.index('\n}\n')]
            self.assertNotIn('simple_lock', body)
            self.assertNotIn('thread_block', body)
        self.assertIn('os_atomic_xchg(&piano_vm_pressure_pending, 0, relaxed)', source)
        self.assertIn('piano_vm_kpi_slot_find(piano_vm_pressure_slots, PIANO_VM_PRESSURE_SLOTS, fn, ref)', source)
        self.assertIn('piano_vm_kpi_slot_free(piano_vm_pressure_slots, PIANO_VM_PRESSURE_SLOTS)', source)
        self.assertIn('slot->busy = false;', source)
        self.assertIn('thread_wakeup((event_t)slot);', source)      # an unregister waiting for the call in flight
        self.assertIn('#include <arm64/piano_vm_kpi.h>', self.files[Path('osfmk/vm/vm_pageout.c')])
        self.assertIn('osfmk/arm64/piano_vm_kpi.c\t\tstandard', self.files[Path('osfmk/conf/files.arm64')])
        sysctl = self.files[Path('bsd/dev/arm64/sysctl.c')]
        for name in ('piano_vm_pressure_level', 'piano_vm_pressure_handlers', 'piano_vm_pressure_changes',
                     'piano_vm_pressure_shortages', 'piano_vm_pressure_passes', 'piano_vm_pressure_calls',
                     'piano_ram_excluded_pages', 'piano_ram_outside_pages', 'piano_ram_outside_refused'):
            self.assertEqual(sysctl.count(f'OID_AUTO, {name},'), 1, name)
        for name in ('piano_vm_pressure_reclaims', 'piano_vm_pressure_refused', 'piano_vm_pressure_freed'):
            self.assertEqual(self.files[SYSCTL].count(f'OID_AUTO, {name},'), 1, name)

class ReclaimTests(unittest.TestCase):
    """k27 0139 (POLICY-system-memory.md 2.4, 2.6; row L1+R1): a handler returns the bytes it released, a driver runs the pass
    itself below its own class, the table takes 16 handlers, and machdep.piano_mem prints one row per driver. The pass, the
    snapshot, the stop and refusal rules and the row's text are plain C in the kernel's header: RECLAIM_HARNESS runs them as the
    kernel compiles them, and the source checks pin how piano_vm_kpi.c drives them."""
    files = {}
    executable = None

    def test_the_synchronous_pass_and_the_ledger_are_the_kernel_s_own_code(self):
        self.assertEqual(subprocess.check_output([self.executable], text=True), 'reclaim ok\n')

    def test_the_old_abi_counts_nothing_and_the_new_handler_its_bytes(self):
        source = self.files[KPI_SOURCE]
        self.assertIn('piano_vm_pressure_slots[index].returns_bytes = returns_bytes;\n', source)
        self.assertIn('return piano_vm_pressure_add(fn, ref, cls, false);\n', source)                  # register_class: the ABI of before 0139
        self.assertIn('return piano_vm_pressure_add(fn, ref, PIANO_VM_PRESSURE_CLASS_FOREGROUND, false);\n', source)
        self.assertIn('return piano_vm_pressure_add(piano_vm_kpi_pointer(fn), ref, cls, true);\n', source)
        self.assertIn('kern_return_t\npiano_vm_pressure_register_bytes(piano_vm_pressure_bytes_fn fn, void *ref, uint32_t cls)\n', source)
        header = self.files[KPI_HEADER]
        self.assertIn('extern kern_return_t piano_vm_pressure_register_bytes(piano_vm_pressure_bytes_fn fn, void *ref, uint32_t cls);\n', header)
        self.assertIn('extern kern_return_t piano_vm_pressure_register(piano_vm_pressure_fn fn, void *ref);\n', header)   # kept
        self.assertIn('extern uint64_t piano_vm_pressure_reclaim(uint32_t below_class, uint64_t want_bytes);\n', header)
        self.assertIn('#define PIANO_VM_PRESSURE_SLOTS 16\n', header)                                    # 8 until k27 0139
        self.assertNotIn('#define PIANO_VM_PRESSURE_SLOTS 8\n', header)
        self.assertIn('#define PIANO_VM_PRESSURE_SYNCHRONOUS   0x4u', header)
        self.assertIn('bool returns_bytes;        /* k27 0139: registered by piano_vm_pressure_register_bytes */\n', header)
        self.assertIn('return want_bytes != 0 && freed >= want_bytes;\n', header)                      # the stop rule
        self.assertIn('return running != self && below_class <= PIANO_VM_PRESSURE_CLASS_COUNT;\n', header)      # the refusal rule
        self.assertIn('if (slots[i].fn != NULL && slots[i].cls < below_class) {\n', header)             # the bound

    def test_the_pass_holds_no_lock_across_a_call_and_takes_the_table_s_turn(self):
        """The risk the policy named (row L1+R1, "lock order of a pass run on a driver thread"): the pass locks the table to
        read a slot and to end its turn only; a caller waits for the pass in flight with the lock dropped; nothing waits inside
        a handler (the GPU shell's handlers stay try-locks: test_reclaim pins it)."""
        header = self.files[KPI_HEADER]
        run = header[header.index('\npiano_vm_kpi_pass_run('):]
        run = run[:run.index('\n}\n')]
        call = run.index('piano_vm_kpi_call(fn, ref, returns_bytes, reasons, level)')
        self.assertLess(run.index('ops->unlock(ctx);'), call)
        self.assertLess(call, run.index('ops->turn_end(ctx, slot);'))
        self.assertEqual(run.count('ops->lock(ctx);'), 2)
        self.assertEqual(run.count('ops->unlock(ctx);'), 2)
        self.assertIn('if (!stopped) {\n', run)                                        # a pass that stopped still ends every turn
        source = self.files[KPI_SOURCE]
        self.assertIn('\tsimple_lock(&piano_vm_pressure_lock, LCK_GRP_NULL);\n'
                      '\tcount = piano_vm_kpi_pass_take(piano_vm_pressure_slots, PIANO_VM_PRESSURE_SLOTS, taken, below_class);\n'
                      '\tsimple_unlock(&piano_vm_pressure_lock);\n'
                      '\tfreed = piano_vm_kpi_pass_run(&piano_vm_pressure_ops, NULL, taken, count, reasons, level, want_bytes);\n', source)
        turn = source[source.index('\npiano_vm_pressure_take_turn('):]
        turn = turn[:turn.index('\n}\n')]
        self.assertIn('\twhile (piano_vm_pressure_running != THREAD_NULL) {\n'
                      '\t\tassert_wait((event_t)&piano_vm_pressure_running, THREAD_UNINT);\n'
                      '\t\tsimple_unlock(&piano_vm_pressure_lock);\n'
                      '\t\tthread_block(THREAD_CONTINUE_NULL);\n', turn)
        self.assertIn('\tpiano_vm_pressure_running = self;\n', turn)
        self.assertIn('\t.lock = piano_vm_pressure_lock_table,\n\t.unlock = piano_vm_pressure_unlock_table,\n'
                      '\t.called = piano_vm_pressure_counted,\n\t.turn_end = piano_vm_pressure_turn_end,\n'
                      '\t.woke = piano_vm_pressure_woke,\n', source)
        end = source[source.index('\npiano_vm_pressure_turn_end('):]
        end = end[:end.index('\n}\n')]
        self.assertEqual(end, '\npiano_vm_pressure_turn_end(void *ctx __unused, struct piano_vm_pressure_slot *slot)\n'
                              '{\n\tslot->busy = false;')

    def test_a_re_entrant_call_is_refused_and_counted(self):
        source = self.files[KPI_SOURCE]
        self.assertIn('uint64_t\npiano_vm_pressure_reclaim(uint32_t below_class, uint64_t want_bytes)\n{\n'
                      '\tthread_t self = current_thread();\n\tuint64_t freed;\n\n'
                      '\tif (!piano_vm_kpi_reclaim_allowed(os_atomic_load(&piano_vm_pressure_running, relaxed), self, below_class)) {\n'
                      '\t\t/* From inside a handler of the pass this very thread runs, or up to a class that is not one. */\n'
                      '\t\tos_atomic_inc(&piano_vm_pressure_refused, relaxed);\n\t\treturn 0;\n\t}\n'
                      '\tif (want_bytes == 0) {\n\t\treturn 0;\n\t}\n'
                      '\tpiano_vm_pressure_take_turn(self);\n', source)
        self.assertIn('\tpiano_vm_pressure_give_turn();\n\tos_atomic_inc(&piano_vm_pressure_reclaims, relaxed);\n', source)
        # The synchronous call is a shortage (the handlers' own gate) and says it is synchronous (the GPU wakes a slumbering device).
        self.assertIn('freed = piano_vm_pressure_deliver(PIANO_VM_PRESSURE_WIRED_SHORTAGE | PIANO_VM_PRESSURE_SYNCHRONOUS,', source)
        # unregister refuses the same thread: the one that runs a pass.
        self.assertIn('\tif (current_thread() == os_atomic_load(&piano_vm_pressure_running, relaxed)) {\n\t\treturn KERN_FAILURE;\n\t}\n', source)
        # The kernel's own pass takes every class and has no target.
        self.assertIn('PIANO_VM_PRESSURE_CLASS_COUNT, 0);\n\t\t\tpiano_vm_pressure_give_turn();', source)

    def test_the_ledger_copies_a_row_whole_under_the_lock(self):
        source = self.files[KPI_SOURCE]
        self.assertIn('\tsimple_lock(&piano_vm_pressure_lock, LCK_GRP_NULL);\n\tfor (count = 0; count < piano_mem_row_count; count++) {\n'
                      '\t\trows[count] = *piano_mem_rows[count];\n\t}\n\tsimple_unlock(&piano_vm_pressure_lock);\n', source)
        self.assertIn('\treturn piano_mem_rows_emit(pointers, count, emit, ctx);\n', source)
        self.assertIn('} else if (piano_mem_row_count < PIANO_MEM_ROWS) {\n', source)                # KERN_NO_SPACE at 16 rows
        self.assertIn('if (row == NULL || row->client == NULL) {\n\t\treturn KERN_INVALID_ARGUMENT;\n\t}\n', source)
        self.assertNotIn('kalloc', source)                                                           # a read under pressure allocates nothing
        header = self.files[KPI_HEADER]
        self.assertIn('#define PIANO_MEM_ROWS 16', header)
        self.assertIn('\tuint64_t bytes[PIANO_MEM_STATES];   /* by state */\n', header)
        for column in ('tables', 'contiguous', 'peak_active', 'refused_iova', 'refused_memory', 'reclaimed', 'top_pid', 'top_bytes'):
            self.assertRegex(header, rf'(?m)^\tuint(32|64)_t {column};')
        self.assertIn('"reserved-va", "backed", "active", "parked", "volatile", "held",\n'
                      '\t\t"tables", "contiguous", "peak-active", "refused-iova", "refused-memory", "reclaimed",\n', header)
        self.assertIn('package/include/PianoMem.h', header)                                        # the drivers' copy of the row
        sysctl = self.files[SYSCTL]
        self.assertIn('SYSCTL_PROC(_machdep, OID_AUTO, piano_mem,\n', sysctl)
        self.assertIn('\treturn error != 0 ? error : SYSCTL_OUT(req, "", 1);\n', sysctl)
        self.assertIn('extern int piano_mem_read(int (*emit)(void *ctx, const char *text, size_t len), void *ctx);\n', sysctl)


def match(lib, mode, payload, window, pa):
    return lib.match(mode, payload, len(payload), window, pa)


def load(lib, mode, payload, window):
    return lib.load(mode, payload, len(payload), window)


class GpuTierWcRetiredTests(unittest.TestCase):
    """0077/0089 stay in the series but select nothing under the unified memory plan: a run counts only below the window."""

    @classmethod
    def setUpClass(cls):
        cls.scratch = tempfile.TemporaryDirectory(prefix='piano-wc-retired-')
        cls.addClassCleanup(cls.scratch.cleanup)
        scratch = Path(cls.scratch.name)
        (scratch / 'tree').mkdir()
        wc_header(scratch)
        (scratch / 'test.c').write_text(WC_HARNESS)
        library = scratch / 'policy.dylib'
        subprocess.run([os.environ.get('CC', 'cc'), '-std=c11', '-Wall', '-Wextra', '-Werror', '-fPIC', '-shared',
                        '-I', str(scratch / 'tree/osfmk/arm/pmap'), str(scratch / 'test.c'), '-o', str(library)], check=True)
        cls.lib = ctypes.CDLL(str(library))
        cls.lib.match.argtypes = (ctypes.c_uint, ctypes.c_char_p, ctypes.c_size_t, ctypes.c_uint64, ctypes.c_uint64)
        cls.lib.load.argtypes = (ctypes.c_uint, ctypes.c_char_p, ctypes.c_size_t, ctypes.c_uint64)
        cls.lib.match.restype = cls.lib.load.restype = ctypes.c_int

    @staticmethod
    def records(*runs):
        return b''.join(struct.pack('<QQII', *run) for run in runs).ljust(384, b'\0')

    def test_under_the_probed_window_no_run_is_outside_xnu_s_memory(self):
        payload = self.records(*WC_RECORDS)
        # The window of every unit class starts at 0x880000000 = the DRAM base: each record lies inside it or below it.
        for window in (0x880000000, 0x880004000):
            for mode in (0, 1, 2):
                self.assertEqual(load(self.lib, mode, payload, window), 0)
                for base, size, _, _ in WC_RECORDS:
                    self.assertEqual(match(self.lib, mode, payload, window, base + size // 2), 0)

    def test_on_an_old_boot_loader_image_the_runs_are_todays(self):
        payload = self.records(*WC_RECORDS)
        window = 0x8C0000000                        # today's fixed window: region1 and the region0 pools are outside it
        self.assertEqual(load(self.lib, 2, payload, window), 7)
        self.assertEqual(match(self.lib, 2, payload, window, WC_RECORDS[0][0]), 1)
        self.assertEqual(match(self.lib, 2, payload, window, WC_RECORDS[6][0]), 1)
        self.assertEqual(match(self.lib, 0, payload, window, WC_RECORDS[0][0]), 0)
        self.assertEqual(match(self.lib, 2, payload, window, 0x8C0000000), 0)


class SeriesTests(unittest.TestCase):
    def test_the_imported_patches_apply_as_mail_theirs_unchanged(self):
        for number in NUMBERS:
            text = patch(number).read_text()
            self.assertRegex(text.split('\n\n', 1)[0], r'(?m)^From: .*<[^ <>]+@[^ <>]+>'), number   # git am
            self.assertTrue(text.startswith('From 0000000000000000000000000000000000000000 Mon Sep 17 00:00:00 2001\n'), number)
        self.assertIn('+#define ARM_VM_OUTSIDE_RANGES 128', patch('0132').read_text())
        self.assertIn('+\t\t\t\trefused++;\n+\t\t\t\tcontinue;', patch('0133').read_text())
        self.assertIn('window-memory-excluded-ranges.patch', patch('0130').read_text())
        self.assertIn('0a78e874bd41308621b15c78d1adb6ba9c0213bd', patch('0132').read_text())
        self.assertIn('0282fdd9322527e8ceb39e68151504b3a59a8e47', patch('0133').read_text())
        notice = (SERIES / 'NOTICE.md').read_text()
        for number in NUMBERS[:5]:
            self.assertRegex(notice, rf'(?m)^- {number} .')
        self.assertIn('08246480dbe0814dc4caf16e157fcc8b06a7b502', notice)

    def test_the_window_is_inert_without_the_loader_s_properties(self):
        """An old boot loader image gives none of the new /chosen properties: every path the patches add returns early."""
        init = stitched(NUMBERS[:5])[Path('osfmk/arm64/arm_vm_init.c')]
        self.assertIn('SecureDTGetProperty(chosen, "darwinboot-memory-excluded", (void const **)&pairs, &pairs_size) != kSuccess ||\n'
                      '\t    pairs_size < 2 * sizeof(uint64_t)) {\n\t\treturn;', init)
        self.assertIn('if (!wanted || SecureDTLookupEntry(NULL, "/chosen", &chosen) != kSuccess ||', init)
        self.assertIn('PE_parse_boot_argn("memory-outside", &wanted, sizeof(wanted));', init)
        self.assertIn('high - low > ((pmap_paddr_t)4 << 30)', init)
        self.assertIn('sane_size = mem_size - (avail_start - gPhysBase) - arm_vm_excluded_size;', init)
        self.assertIn('max_mem = mem_size - arm_vm_excluded_size;', init)



class RecipeTests(unittest.TestCase):
    """With --recipes (a finished standalone build's obj) and --tree (its staged XNU tree, read-only): the files of
    0130-0137 compile again with the kernel's own flags. The build's exported headers decide what a file may include,
    so the tree must be the one the build compiled, held patches withheld."""
    tree = None
    recipes = None

    def setUp(self):
        if not (self.recipes and self.tree):
            self.skipTest('needs --recipes and --tree')
        self.out = tempfile.TemporaryDirectory(prefix='k27-memory-recipe-')
        self.addCleanup(self.out.cleanup)

    def compile(self, source, recipe_of):
        recipe = self.recipes / recipe_of
        data, _ = json.JSONDecoder().raw_decode(recipe.read_text())
        root = data['file'][:-len(str(source))]                       # the build's xnu tree
        assert data['file'].endswith(str(source)), data['file']
        output = Path(self.out.name) / (source.name + '.o')
        arguments, it = [], iter(data['arguments'])
        for argument in it:
            if argument == '-o':
                next(it)
                arguments += ['-o', str(output)]
            elif argument.startswith(root):
                arguments.append(str(self.tree / argument[len(root):]))   # this tree's file, same place
            else:
                arguments.append(argument)
        result = subprocess.run(arguments, cwd=data['directory'] if Path(data['directory']).is_dir() else self.tree,
                                capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr[-4000:])
        self.assertTrue(output.is_file() and output.stat().st_size > 0)

    def test_the_hook_files_compile_with_the_kernel_s_flags(self):
        for source, recipe in ((KPI_HEADER.with_suffix('.c'), 'osfmk/DEVELOPMENT/piano_vm_kpi.o.json'),
                               (Path('osfmk/vm/vm_pageout.c'), 'osfmk/DEVELOPMENT/vm_pageout.o.json'),
                               (Path('osfmk/vm/vm_resident.c'), 'osfmk/DEVELOPMENT/vm_resident.o.json'),
                               (Path('osfmk/vm/vm_fault.c'), 'osfmk/DEVELOPMENT/vm_fault.o.json'),
                               (Path('osfmk/vm/vm_compressor.c'), 'osfmk/DEVELOPMENT/vm_compressor.o.json'),
                               (Path('osfmk/arm/pmap/pmap.c'), 'osfmk/DEVELOPMENT/pmap.o.json'),
                               (Path('osfmk/arm64/machine_routines.c'), 'osfmk/DEVELOPMENT/machine_routines.o.json'),
                               (Path('osfmk/arm64/arm_vm_init.c'), 'osfmk/DEVELOPMENT/arm_vm_init.o.json'),
                               (Path('bsd/dev/arm64/sysctl.c'), 'bsd/DEVELOPMENT/sysctl.o.json')):
            with self.subTest(source=str(source)):
                self.compile(source, recipe)


IMPORTER = r"""
#include <mach/kern_return.h>
#include <mach/vm_types.h>
#include <stdbool.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
bool piano_ram_page_managed(ppnum_t pn);
kern_return_t piano_vm_pressure_register(void (*fn)(void *, uint32_t, uint32_t), void *ref);
kern_return_t piano_vm_pressure_unregister(void (*fn)(void *, uint32_t, uint32_t), void *ref);
#ifdef __cplusplus
}
#endif
/* What a driver's source does: nothing but name the KPI, so the object imports exactly those symbols. */
static void handler(void *ref, uint32_t reasons, uint32_t level) { (void)ref; (void)reasons; (void)level; }
bool driver_page_ok(ppnum_t pn) { return piano_ram_page_managed(pn); }
int driver_start(void) { return (int)piano_vm_pressure_register(handler, 0); }
int driver_stop(void) { return (int)piano_vm_pressure_unregister(handler, 0); }
"""
KPI_SYMBOLS = ('_piano_ram_page_managed', '_piano_vm_pressure_register', '_piano_vm_pressure_unregister')


class KernelImportTests(unittest.TestCase):
    """With --kernel (a linked k27 kernel through 0137): the KPI is in the kernel and a driver's imports resolve."""
    kernel = None
    stubs = None

    def setUp(self):
        if not self.kernel:
            self.skipTest('needs --kernel')
        self.out = tempfile.TemporaryDirectory(prefix='k27-memory-imports-')
        self.addCleanup(self.out.cleanup)

    def importer(self, name, source):
        objects = Path(self.out.name)
        (objects / f'{name}.cpp').write_text(source)
        subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++20', '-Wall', '-Wextra', '-Werror', '-c',
                        str(objects / f'{name}.cpp'), '-I', str(self.stubs), '-o', str(objects / f'{name}.o')], check=True)
        (objects / f'{name}.json').write_text(json.dumps([str(objects / f'{name}.o')]))
        return objects / f'{name}.json'

    def check(self, listing):
        return subprocess.run([sys.executable, REPO / 'tooling/k27/check-kext-imports.py', str(listing), self.kernel],
                              capture_output=True, text=True)

    def test_the_kpi_is_defined_and_a_driver_s_imports_resolve(self):
        spec = importlib.util.spec_from_file_location('check_kext_imports', REPO / 'tooling/k27/check-kext-imports.py')
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        defined = {name for name, kind, *_ in module.symbols(self.kernel.read_bytes())
                   if not kind & module.N_STAB and kind & module.N_TYPE == module.N_SECT}
        for symbol in KPI_SYMBOLS:
            self.assertIn(symbol, defined)
        result = self.check(self.importer('driver', IMPORTER))
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertRegex(result.stdout, r'check-kext-imports: 3 imports from the kernel, 0 from the libraries'
                                        r' \(none\), 0 unresolved')
        result = self.check(self.importer('bogus', IMPORTER.replace('piano_ram_page_managed', 'piano_ram_page_unmanaged')))
        self.assertEqual(result.returncode, 1)
        self.assertIn('unresolved _piano_ram_page_unmanaged', result.stdout)      # the check still sees a missing KPI


    def test_the_pool_holds_every_window_at_the_kernel_s_own_base(self):
        """start.s maps from the collection's base, which is the kernel's own (its __TEXT less a page), not a constant."""
        base = kc_layout.kernel_base(kc_layout.kernel_segments(self.kernel.read_bytes()))
        self.assertEqual(base & 0x1fffff, 0x4000)
        for gb, span in WINDOWS.items():
            with self.subTest(gb=gb):
                self.assertLessEqual(bootstrap_pages(span - 4 * MIB, 0x4000, base), BootstrapTableTests.pages)


def apply_series(xnu, destination):
    """A scratch clone of the XNU tree with k27 0130-0139 applied in order as the kernel build applies them."""
    subprocess.run(['git', 'clone', '-q', '--shared', '--no-checkout', str(xnu), str(destination)],
                   check=True, env=GIT_ENV, capture_output=True, text=True)
    subprocess.run([*GIT, '-C', str(destination), 'checkout', '-q', '--detach', 'HEAD'], check=True,
                   env=GIT_ENV, capture_output=True, text=True)
    for number in NUMBERS:
        result = subprocess.run([*GIT, '-C', str(destination), 'am', '-q', '--committer-date-is-author-date',
                                 '--whitespace=nowarn', str(patch(number))], env=GIT_ENV, capture_output=True, text=True)
        if result.returncode:
            raise AssertionError(f'k27 {number} does not apply: {result.stderr.strip()}')
    return subprocess.check_output([*GIT, '-C', str(destination), 'log', '--format=%an %s', f'-{len(NUMBERS)}'],
                                    env=GIT_ENV, text=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('xnu', type=Path, nargs='?', help='read-only XNU source through k27 0129')
    parser.add_argument('--recipes', type=Path, help='obj/DEVELOPMENT_ARM64_BCM2837 of a finished standalone build')
    parser.add_argument('--tree', type=Path, help='that build\'s staged XNU tree (read-only), for --recipes')
    parser.add_argument('--kernel', type=Path, help='a linked k27 kernel (through 0138): its KPI symbols and imports')
    parser.add_argument('--sanitize', action='store_true', help='build the host harnesses with ASan and UBSan')
    args = parser.parse_args()
    sanitizers = ['-fsanitize=address,undefined', '-fno-sanitize-recover=all'] if args.sanitize else []
    with tempfile.TemporaryDirectory(prefix='k27-memory-kernel-') as scratch:
        workspace = Path(scratch)
        files = stitched(NUMBERS)
        if not args.xnu:
            # Without the tree: the files k27 0139 changes as the series leaves them, its hunks over what the patches before show.
            files.update(amended(workspace, files, '0139'))
        if args.xnu:
            tree = workspace / 'xnu'
            log = apply_series(args.xnu.resolve(strict=True), tree)
            print(log.strip())
            subjects = log.strip().splitlines()[::-1]         # git log: newest first
            assert len(subjects) == len(NUMBERS), subjects
            assert all(f' k27 {number}:' in line for number, line in zip(NUMBERS[:5], subjects[:5])), subjects
            files = {name: (tree / name).read_text() for name in files}
            RecipeTests.tree = args.tree.resolve(strict=True) if args.tree else None
            RecipeTests.recipes = args.recipes.resolve(strict=True) if args.recipes else None
        KernelImportTests.kernel = args.kernel.resolve(strict=True) if args.kernel else None
        native = re.search(r'#elif !defined\(APPLE_ARM64_ARCH_FAMILY\) && !__ARM_16K_PG__\n(?:/\*.*?\*/\n)?'
                           r'#define BOOTSTRAP_TABLE_SIZE \(ARM_PGBYTES \* (\d+)\)', files[Path('osfmk/arm/pmap/pmap.h')], re.S)
        BootstrapTableTests.pages = int(native.group(1))        # the native 4 KiB branch, not the large-memory one
        include = workspace / 'include'
        for name, text in MACH_STUBS.items():
            (include / name).parent.mkdir(parents=True, exist_ok=True)
            (include / name).write_text(text)
        (include / KPI_HEADER.name).write_text(files[KPI_HEADER])
        KernelImportTests.stubs = include
        (workspace / 'slots.c').write_text(SLOTS_HARNESS)
        KpiTests.files = files
        KpiTests.executable = compile(workspace / 'slots.c', '-I', str(include), sanitizers=sanitizers)
        (workspace / 'order').mkdir()                    # its own directory: compile() names the executable 'test'
        (workspace / 'order' / 'order.c').write_text(ORDER_HARNESS)
        KpiTests.orderExecutable = compile(workspace / 'order' / 'order.c', '-I', str(include), sanitizers=sanitizers)
        (workspace / 'reclaim').mkdir()                  # its own directory: compile() names the executable 'test'
        (workspace / 'reclaim' / 'reclaim.c').write_text(RECLAIM_HARNESS)
        ReclaimTests.files = files
        ReclaimTests.executable = compile(workspace / 'reclaim' / 'reclaim.c', '-I', str(include), sanitizers=sanitizers)
        (workspace / 'banks').mkdir()                    # its own directory: compile() names the executable 'test'
        init = files[ARM_INIT] if args.xnu else arm_init_text(workspace, files)
        (workspace / 'banks' / 'banks.c').write_text(banks_harness(init))
        DramBankListTests.files = files
        DramBankListTests.executable = compile(workspace / 'banks' / 'banks.c', sanitizers=sanitizers)
        (workspace / 'cxx.cpp').write_text('#include "piano_vm_kpi.h"\n' + SLOTS_HARNESS.replace('main(void)', 'main()'))
        subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++20', '-Wall', '-Wextra', '-Werror', '-fsyntax-only',
                        '-I', str(include), str(workspace / 'cxx.cpp')], check=True)
        suite = unittest.TestSuite(unittest.defaultTestLoader.loadTestsFromTestCase(case) for case in
                                   (BootstrapTableTests, KpiTests, ReclaimTests, GpuTierWcRetiredTests, DramBankListTests,
                                    SeriesTests, RecipeTests, KernelImportTests))
        result = unittest.TextTestRunner(verbosity=2).run(suite)
        sys.exit(0 if result.wasSuccessful() else 1)


if __name__ == '__main__':
    main()
