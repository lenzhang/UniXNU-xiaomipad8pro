// SPDX-License-Identifier: GPL-2.0-or-later
// Exercise FIFO returns, competing window checks and reverse splits with real host mutexes.
#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdatomic.h>

typedef uint64_t pt_entry_t, vm_map_address_t, pmap_paddr_t;
typedef uint64_t vm_map_offset_t;
typedef struct map {
    pthread_mutex_t lock;
    uint64_t min, max;
    unsigned type;
    bool expanded;
} *pmap_t;
typedef struct pv { pt_entry_t *leaf; } pv_entry_t;
static struct map map={.lock=PTHREAD_MUTEX_INITIALIZER,.max=0x40000};
static pthread_mutex_t physical[16];
static _Thread_local unsigned held;
static _Thread_local bool writer;
static atomic_uint splits, retries;
static pt_entry_t group_table[16];
static pv_entry_t *pv[16];
static unsigned phase;
#define PMAP_LOCK_EXCLUSIVE 1
#define panic(...) abort()
#define __probable(x) (x)
#define os_atomic_store(p,x,o) (*(p)=(x))
#define os_atomic_load(p,o) (*(p))
#define kernel_pmap NULL
#define ptep_get_pmap(p) (&map)
#define ptep_get_va(p) (0x20000ULL + 4096*((p)-group_table))
#define pa_index(pa) ((unsigned)(((pa)-65536)/4096))
#define pa_valid(pa) ((pa)>=65536 && (pa)<131072)
#define pte_to_pa(p) ((p)&ARM_PTE_PAGE_MASK)
#define pte_is_valid(p) (((p)&3)==3)
#define PVH_TYPE_PTEP 1
#define PVH_TYPE_PVEP 2
#define pvh_test_type(h,t) ((t)==PVH_TYPE_PTEP)
#define pvh_ptep(h) ((pt_entry_t *)*(h))
#define pvh_pve_list(h) (*(h))
#define pve_get_ptep(p,i) ((p)->leaf)
#define pve_next(p) NULL
#define PTE_PER_PVE 1
#define pai_to_pvh(i) (&pv[i])
enum { MTHP_split, MTHP_retry, MTHP_occupied, MTHP_expanded, MTHP_bad_map,
       MTHP_pmap_busy, MTHP_expand_fail, MTHP_no_table };
static atomic_uint occupied;
static void piano_mthp_count(unsigned k) {
    switch (k) {
    case MTHP_split: atomic_fetch_add(&splits,1); break;
    case MTHP_retry: atomic_fetch_add(&retries,1); break;
    case MTHP_occupied: atomic_fetch_add(&occupied,1); break;
    case MTHP_expanded: break;
    default: abort();
    }
}
#define pmap_assert_locked(p,m) assert(writer && !held && (p)==&map)

static void pvh_lock(unsigned i) {
    assert(i<16 && (!held || (writer && held==(1u<<i)-1)));
    assert(!pthread_mutex_lock(&physical[i]));
    held|=1u<<i;
}

static void pvh_unlock(unsigned i) {
    assert(held&(1u<<i));
    held&=~(1u<<i);
    assert(!pthread_mutex_unlock(&physical[i]));
}

static bool pmap_try_lock(pmap_t p,int mode) {
    assert(!writer && held && mode==1);
    writer=!pthread_mutex_trylock(&p->lock);
    return writer;
}

static void pmap_unlock(pmap_t p,int mode) {
    assert(writer && !held && mode==1);
    writer=false;
    assert(!pthread_mutex_unlock(&p->lock));
}

static void barrier(void) {
    assert(writer && held==65535 && (phase==0 || phase==2));
    for (unsigned i=0;i<16;i++) {
        assert(group_table[i]==(phase ? (65536ULL+4096*i+1027) : 0));
    }
    phase++;
    sched_yield();
}
#define FLUSH_PTE_STRONG() barrier()
#define PMAP_UPDATE_TLBS(p,v,e,s,l) do { \
    assert(writer && held==65535 && phase==1 && (v)==0x20000 && (e)==0x30000); \
    phase++; sched_yield(); \
} while (0)
#include "split.h"

typedef int pt_attr_t;
static const pt_attr_t leaf_level=3;
#define PMAP_TYPE_USER 0
#define PMAP_OPTIONS_NOWAIT 1
#define KERN_SUCCESS 0
#define PAGE_RATIO 1
#define validate_pmap_mutable(p) assert((p)==&map)
#define pmap_get_pt_attr(p) (&leaf_level)
#define pt_attr_page_size(a) 4096
#define pt_attr_pagezero_size(a) 4096
#define pt_attr_leaf_level(a) (*(a))
#define PMAP_FOOTPRINT_SUSPENDED(p) false

static bool pmap_lock_preempt(pmap_t p,int mode) {
    assert(!writer && !held && mode==PMAP_LOCK_EXCLUSIVE);
    assert(!pthread_mutex_lock(&p->lock));
    writer=true;
    return true;
}

static pt_entry_t *pmap_pte(pmap_t p,uint64_t va) {
    assert(writer && va==0x20000);
    return p->expanded ? group_table : NULL;
}

static int pmap_expand(pmap_t p,uint64_t va,int options,int level) {
    assert(!writer && !held && va==0x20000 && options==PMAP_OPTIONS_NOWAIT && level==3);
    sched_yield();
    assert(!pthread_mutex_lock(&p->lock));
    p->expanded=true;
    assert(!pthread_mutex_unlock(&p->lock));
    return KERN_SUCCESS;
}
#include "window.h"

typedef unsigned ppnum_t, vmp_release_options_t;
#include "fifo.h"
static pthread_mutex_t free_queue=PTHREAD_MUTEX_INITIALIZER;

enum { WORKERS=8, ROUNDS=512 };
static pthread_mutex_t gate=PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t change=PTHREAD_COND_INITIALIZER;
static unsigned arrived, epoch;

static void rendezvous(void) {
    assert(!pthread_mutex_lock(&gate));
    unsigned was=epoch;
    if (++arrived==WORKERS) {
        arrived=0;
        epoch++;
        assert(!pthread_cond_broadcast(&change));
    } else {
        while (epoch==was) assert(!pthread_cond_wait(&change,&gate));
    }
    assert(!pthread_mutex_unlock(&gate));
}

// The production FIFO is protected by the free queue lock. Interleave
// endpoint frees and speculative releases from eight workers, then drain.
static void recycle_round(unsigned id,unsigned round) {
    unsigned first=(round*WORKERS+1)*16;
    unsigned base=first+id*16;
    for (unsigned j=0;j<2;j++) {
        assert(!pthread_mutex_lock(&free_queue));
        piano_return_page(base+(j?15:0),VMP_RELEASE_NONE);
        piano_return_page(base+WORKERS*16+(j?15:0),VMP_RELEASE_NO_RUN_HINT);
        assert(!pthread_mutex_unlock(&free_queue));
        sched_yield();
    }
    rendezvous();
    if (!id) {
        assert(!pthread_mutex_lock(&free_queue));
        unsigned seen=0;
        assert(piano_run_count==WORKERS);
        while (piano_run_count) {
            unsigned pn=piano_pop_run();
            assert(pn>=first && pn<first+WORKERS*16 && !(pn&15));
            seen|=1u<<((pn-first)/16);
        }
        assert(seen==(1u<<WORKERS)-1 && !piano_cursor);
        assert(!pthread_mutex_unlock(&free_queue));
    }
    rendezvous();
}

// All workers must pass advisory preflight. Exactly one can still
// see an empty window at commit. The winner supplies the split fixture.
static void compete(unsigned id,unsigned round) {
    if (!id) {
        map.expanded=false;
        for (unsigned j=0;j<16;j++) group_table[j]=0;
    }
    rendezvous();
    assert(piano_preflight_run(&map,0x20000) && !writer);
    rendezvous();
    pt_entry_t *group=piano_lock_window(&map,0x20000,false);
    if (group) {
        assert(writer);
        for (unsigned j=0;j<16;j++) group[j]=ARM_PTE_HINT|(65536ULL+4096*j+1027);
        pmap_unlock(&map,PMAP_LOCK_EXCLUSIVE);
    }
    assert(!writer);
    rendezvous();
    assert(atomic_load(&occupied)==(round+1)*(WORKERS-1));
}

static void *worker(void *arg) {
    unsigned id=(unsigned)(uintptr_t)arg;
    for (unsigned r=0;r<ROUNDS;r++) {
        recycle_round(id,r);
        compete(id,r);
        unsigned i=(id+7*r)%16;
        if (!id) {
            phase=0;
            if (r%2) {
                assert(!pthread_mutex_lock(&map.lock));
                writer=true;
            }
        }
        rendezvous();
        if (!id && r%2) {
            sched_yield();
            piano_split(&map,&group_table[i]);
            pmap_unlock(&map,1);
        } else {
            piano_lock_for_update(i);
            assert(!writer && held==(1u<<i) && !(group_table[i]&ARM_PTE_HINT));
            group_table[i]=0;
            pvh_unlock(i);
        }
        rendezvous();
        if (!id) {
            assert(phase==3 && atomic_load(&splits)==r+1);
            for (unsigned j=0;j<16;j++) {
                unsigned distance=(j+16-(7*r)%16)%16;
                bool removed=distance<WORKERS && (distance!=0 || !(r%2));
                assert(group_table[j]==(removed ? 0 : 65536ULL+4096*j+1027));
            }
        }
    }
    return NULL;
}

int main(void) {
    pthread_t threads[WORKERS];
    piano_ever_hinted=true;
    for (int i=0;i<16;i++) {
        assert(!pthread_mutex_init(&physical[i],NULL));
        pv[i]=(pv_entry_t *)&group_table[i];
    }
    for (uintptr_t i=0;i<WORKERS;i++) assert(!pthread_create(&threads[i],NULL,worker,(void *)i));
    for (int i=0;i<WORKERS;i++) assert(!pthread_join(threads[i],NULL));
    printf("%u workers, %u FIFO and preflight rounds, %u lost races, %u splits, %u try-lock retries\n",WORKERS,ROUNDS,
        atomic_load(&occupied),atomic_load(&splits),atomic_load(&retries));
}
