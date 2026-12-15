// SPDX-License-Identifier: GPL-2.0-or-later
// Host dependencies for the extracted mthp64k transaction. No kernel or device access.
#include <errno.h>
#include <setjmp.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define assert(x) do { if (!(x)) { fprintf(stderr, "%d %s\n", __LINE__, #x); _Exit(42); } } while (0)
static jmp_buf guard;
static bool expect_panic;
#define panic(...) do { assert(expect_panic); longjmp(guard,1); } while (0)
#define __improbable(x) (x)
#define __probable(x) (x)
#define TRUE 1
#define MAX_CPUS 2
#define disable_preemption()
#define enable_preemption()
#define cpu_number() 0
#define os_atomic_load(p,o) (*(p))
#define os_atomic_inc(p,o) (++*(p))
#define os_atomic_store(p,x,o) (*(p) = (x))
#define TUNABLE_WRITEABLE(t,n,k,v) t n = v
#define scnprintf snprintf
#define SYSCTL_HANDLER_ARGS (void *oidp, void *arg1, int arg2, int *req)
static int sysctl_io_number(int *req, int old, size_t n, int *v, int *c) {
    *c = 1;
    *v = *req;
    return 0;
}
typedef uint64_t pt_entry_t, vm_map_address_t, pmap_paddr_t, vm_map_offset_t, vm_object_offset_t;
typedef unsigned ppnum_t;
typedef int boolean_t, vm_prot_t, pt_attr_t;
typedef uint16_t pp_attr_t;
struct entry {
    uint64_t vme_start, vme_end, offset;
    int is_sub_map, is_shared, needs_copy, wired_count, user_wired_count, iokit_acct, use_pmap,
        no_cache, used_for_jit, csm_associated, used_for_tpro, superpage_size, vme_permanent,
        zero_wired_pages, vme_resilient_codesign, vme_resilient_media, vme_xnu_user_debug,
        translated_allow_execute, vme_kernel_object, vme_no_copy_on_read, protection;
};
typedef struct entry *vm_map_entry_t;
struct object {
    uint64_t vo_size;
    int internal, alive, terminating, private, pageout, pager, pager_created, shadow, shadowed,
        vo_copy, shadow_severed, true_share, named, paging_in_progress, activity_in_progress,
        phys_contiguous, code_signed, all_reusable, for_realtime, nophyscache, purgable,
        wimg_bits, ref_count;
};
typedef struct object *vm_object_t;
struct info { int pmap_options, cs_bypass, fi_change_wiring, no_cache, fi_xnu_user_debug, resilient_media; };
typedef struct info *vm_object_fault_info_t;
struct page {
    bool vmp_q_state, vmp_canonical, vmp_busy, vmp_error, vmp_lopage, vmp_pmapped, inserted, queued;
    unsigned pn, vmp_next_m, vmp_object, vmp_wire_count, vmp_on_specialq;
    bool vmp_tabled, vmp_laundry, vmp_wpmapped, vmp_realtime;
    struct { unsigned next, prev; } vmp_pageq, vmp_listq, vmp_specialq;
};
typedef struct page *vm_page_t;
struct map {
    uint64_t min, max, nested_region_addr, nested_region_size;
    int type, nested_region_unnested_table_bitmap;
    int16_t refcnt;
};
typedef struct map *pmap_t;
typedef struct pv { struct pv *next; pt_entry_t *p[2]; } pv_entry_t;
static struct entry entry;
static struct object object;
static struct info info;
enum { BLOCKS = 65540 };
static uint8_t occupancy[BLOCKS];
static uint64_t full_words[(BLOCKS+63)/64];
static struct page pool[16*BLOCKS];
static struct map map;
static pt_entry_t table[17] __attribute__((aligned(4096)));
static pp_attr_t pp_attr_table[32];
static pv_entry_t *heads[32];
static unsigned vm_pages_first_pnum = 16, vm_pages_count = 16;
static unsigned vm_page_free_count, vm_page_free_reserved, vm_page_free_min, vm_page_free_target;
static bool waiters, free_locked, no_table, exclusive, suspended;
static unsigned lock_calls, abort_on_lock, expands, scrubs;
static int bad_flags, late_cache, late_leaf;
static bool fail_expand, lose_table;
static int occupied, bad_cache, fail_prepare, try_failures;
static unsigned locks, tlbi, barriers, grabs, zf, zeros, frees, eligible, entered, ledger[9], cases;
static struct { int t_page_creation_count; } thread;
#define current_thread() (&thread)
#define VM_WIMG_DEFAULT 2
#define VM_WIMG_USE_DEFAULT 128
#define VM_PAGE_ON_FREE_Q 1
#define VM_PAGE_NOT_ON_Q 0
#define VM_PAGE_NULL NULL
#define VM_PAGE_GET_PHYS_PAGE(m) ((m)->pn)
#define VM_MEMORY_CLASS_REGULAR 0
static unsigned page_lookups;
#define vm_page_get(i) (page_lookups++,&pool[i])
#define vm_page_get_memory_class(m,p) 0
#define vm_page_free_queue_has_any_waiters() waiters
#define MAX(a,b) ((a)>(b)?(a):(b))
#define lck_mtx_try_lock_spin(x) (!free_locked && (free_locked=true))
#define vm_free_page_unlock() do { assert(free_locked); free_locked = false; } while (0)
#define VM_CHECK_MEMORYSTATUS assert(!free_locked)
#define vm_page_grab_finalize(opt,m) do { assert(!(m)->vmp_q_state); if (!free_locked) grabs++; } while (0)
#define counter_inc(x) zf++
#define DTRACE_VM2(...)
#define ptoa(p) ((uint64_t)(p) << 12)
static uint64_t zero_base;
#define bzero_phys(a,n) do { assert(!exclusive && !locks && !free_locked && grabs==16*(zeros+1) && !((a)&65535) && (n)==65536); zero_base=(a); zeros++; } while (0)
// Execute the real single-page and batch queue hooks. Model just the
// underlying colour queues and the peripheral VM state.
typedef int vm_memory_class_t, vm_page_q_state_t, vm_grab_options_t, vm_page_queue_t;
typedef struct pcpu { unsigned start_color; } *vm_page_pcpu_t;
typedef struct { unsigned vmpl_count; } vm_page_list_t;
static struct { unsigned vmpfq_count; } vm_page_queue_free;
static unsigned next_pick;
#define startup_phase 1
#define STARTUP_SUB_KMEM 1
#define LCK_MTX_ASSERT(...) assert(free_locked)
#define VM_PAGE_SPECIAL_Q_EMPTY 0
#define VM_PAGE_GET_COLOR_PNUM(pn) ((pn)&15)
#define vm_color_mask 15
#define vm_page_free_queue_for_class(c,k) (k)
#define vm_page_free_queue_has_colors(c) true
#define vm_page_queue_empty(q) false
#define vm_page_queue_remove_first(q,m,k) do { assert((q)>=0); m=&pool[next_pick++]; assert(m->vmp_q_state); } while (0)
#define vm_page_queue_enter(q,m,k) assert((q)>=0 && (m)->vmp_q_state)
#define vm_page_queue_enter_first vm_page_queue_enter
#define vm_page_queue_remove(q,m,k) assert((q)>=0 && (m)->pn==pnum)
#define vm_page_list_push(l,m) ((l)->vmpl_count++)
#define VM_COUNTER_INC(p) (++*(p))
#define VM_COUNTER_DEC(p) (--*(p))
#define VM_COUNTER_SUB(p,n) (*(p)-=(n))
#define get_preemption_level() free_locked
#define pmap_is_noencrypt(pn) false
#define VM_PAGE_NUM_Q_STATES 32
#define vm_pageout_running true
#define thread_wakeup(p)
#ifndef __unused
#define __unused __attribute__((unused))
#endif
#define assert3u(x,op,y) assert((x) op (y))
#define ARM64_BOARD_CONFIG_BCM2837 1
#define __ARM_RANGE_TLBI__ 1
typedef uint64_t vm_offset_t;
static uint64_t isar0;
#define __builtin_arm_rsr64(n) isar0
#define VME_OFFSET(e) ((e)->offset)
#define VM_PURGABLE_DENY 0
#define VM_PROT_READ 1
#define VM_PROT_WRITE 2
#define VM_PROT_DEFAULT 3
#define VM_PROT_EXECUTE 4
#define os_ref_get_count_raw(x) (*(x))
#define vm_object_lock_assert_exclusive(x) assert((x)!=NULL)
#define vm_page_lookup(o,offset) ((int)((offset)/4096)==occupied)
#define vm_page_insert(m,o,offset) do { assert(zeros==1 && !(m)->inserted && (offset)==ptoa((m)->pn-16)); (m)->inserted=true; } while (0)
#define vm_fault_cs_clear(m)
#define vm_fault_enter_prepare(m,...) ((int)(m)->pn==fail_prepare)
#define KERN_SUCCESS 0
#define DBG_ZERO_FILL_FAULT 1
#define vm_fault_enqueue_throttled(o,m) assert((m)->inserted && (m)->vmp_pmapped)
#define vm_fault_enqueue_page(o,m,...) do { assert(!(m)->queued); (m)->queued=true; } while (0)
#define vm_page_wakeup_done(o,m) ((m)->vmp_busy=false)
typedef unsigned vmp_release_options_t;
#define vm_page_lockspin_queues() assert(!exclusive && !locks)
#define vm_page_free_prepare_queues(m) assert(!(m)->vmp_q_state)
#define vm_page_unlock_queues()
#define vm_page_free_prepare_object(m) ((m)->inserted=false)
#define vm_page_is_canonical(m) ((m)->vmp_canonical)
#define vm_page_release_fictitious(m) assert(false)
#define vm_page_release(m,opts) do { \
    assert(!free_locked && !(m)->inserted && ((opts)&VMP_RELEASE_SKIP_FREE_CHECK)); \
    (m)->vmp_pmapped=false; frees++; \
    free_locked=true; vm_page_free_queue_enter_options(0,m,(m)->pn,opts); free_locked=false; \
} while (0)
#define VM_PAGE_FREE(m) vm_page_free_unlocked(m)
#define PAGE_RATIO 1
#define PMAP_LOCK_EXCLUSIVE 1
#define PMAP_TYPE_USER 0
#define PMAP_TYPE_NESTED 1
#define PMAP_FOOTPRINT_SUSPENDED(p) suspended
#define kernel_pmap NULL
#define validate_pmap_mutable(p) assert((p)==&map)
#define pmap_get_pt_attr(p) NULL
#define pt_attr_page_size(a) 4096
#define pt_attr_pagezero_size(a) 4096
#define pt_attr_leaf_xn(a) (ARM_PTE_NX|ARM_PTE_PNX)
#define pt_attr_leaf_x(a) ARM_PTE_PNX
#define pt_attr_leaf_rona(a) ARM_PTE_AP(AP_RONA)
#define pt_attr_leaf_rw(a) ARM_PTE_AP(AP_RWRW)
#define pt_attr_leaf_ro(a) ARM_PTE_AP(AP_RORO)
#define pt_attr_twig_shift(a) 21
#define testbit(i,p) 0
#define pmap_allows_xo(p) false
#define pmap_cache_attributes(pn) ((int)(pn)==bad_cache || (locks && (int)(pn)==late_cache) ? 0 : VM_WIMG_DEFAULT)
#define pa_index(pa) ((unsigned)((pa)>>12))
#define pa_valid(pa) ((pa)>=65536 && (pa)<131072)
#define pa_to_pte(pa) (pa)
#define pte_to_pa(pte) ((pte)&ARM_PTE_PAGE_MASK)
#define pte_is_valid(pte) (((pte)&3)==3)
#define pte_was_writeable(pte) ((pte)&ARM_PTE_WRITEABLE)
#define pte_set_was_writeable(pte,v) ((pte)|=ARM_PTE_WRITEABLE)
#define ARM_PTE_SHMASK (3u<<8)
#define ARM_PTE_ATTRINDXMASK 0x1c
#define PVH_FLAG_LOCK (1ULL<<61)
#define pvh_get_flags(h) (PVH_FLAG_LOCK | ((h)-heads==bad_flags ? 1ULL<<55 : 0))
#define ppattr_clear_bits(i,b) do { \
    assert(exclusive && locks==65535 && (i)>=16 && (i)<32); \
    assert((b)==(PP_ATTR_REFFAULT|PP_ATTR_MODFAULT|PP_ATTR_REFERENCED|PP_ATTR_MODIFIED|PP_ATTR_REUSABLE)); \
    pp_attr_table[i]&=~(b); scrubs++; \
} while (0)
#define ppattr_pa_test_bits(pa,b) (pp_attr_table[pa_index(pa)]&(b))
#define ppattr_pve_set_internal(i,pv,j) (pp_attr_table[i]|=PP_ATTR_INTERNAL)
#define ppattr_pa_set_bits(pa,b) (pp_attr_table[pa_index(pa)]|=(b))
#define PTE_PER_PVE 2
#define PVH_TYPE_NULL 0
#define PVH_TYPE_PTEP 1
#define PVH_TYPE_PVEP 2
#define PV_ENTRY_NULL NULL
#define PV_ALLOC_SUCCESS 0
#define pai_to_pvh(i) (&heads[i])
#define pvh_test_type(h,t) ((!(h)[0]?0:((h)[0]==&alias?2:1))==(t))
#define pvh_ptep(h) ((pt_entry_t *)*(h))
#define pvh_pve_list(h) (*(h))
#define pve_get_ptep(pv,i) ((pv)->p[i])
#define pve_next(pv) ((pv)->next)
static pv_entry_t alias;
#define pmap_assert_locked(p,m) assert(exclusive)
#define PMAP_OPTIONS_NOWAIT 1
#define pt_attr_leaf_level(attr) 3
static int pmap_expand(pmap_t p,uint64_t va,int options,int level) {
    assert(!exclusive && !locks && p==&map && va==0x20000 && no_table);
    assert(!grabs && !zeros && options==PMAP_OPTIONS_NOWAIT && level==3 && !expands);
    expands++;
    if (fail_expand) return 1;
    no_table=false;
    return 0;
}
static pt_entry_t *pmap_pte(pmap_t p,uint64_t va);
#define ptep_get_pmap(p) (&map)
#define ptep_get_va(p) (0x20000ULL + ((p)-table)*4096)
#define ptep_get_info(p) (&map)
#define pmap_unlock(p,m) do { assert(exclusive && !locks); exclusive=false; } while (0)
static bool pmap_try_lock(pmap_t p,int mode) {
    assert(!exclusive && p==&map);
    if (try_failures) { try_failures--; return false; }
    exclusive=true; return true;
}
static bool pmap_lock_preempt(pmap_t p,int mode) {
    assert(!locks && !exclusive && p==&map && mode==PMAP_LOCK_EXCLUSIVE);
    if (++lock_calls==abort_on_lock) return false;
    while (!pmap_try_lock(p,mode)) {}
    return true;
}
static void pvh_lock(unsigned i) {
    assert(i>=16 && i<32 && (!locks || (exclusive && locks==(1u<<(i-16))-1)));
    locks |= 1u<<(i-16);
}
static void pvh_unlock(unsigned i) {
    assert(i>=16 && i<32 && (locks&(1u<<(i-16))) && !(locks>>(i-15)));
    locks &= ~(1u<<(i-16));
}
static int16_t add16(int n, volatile int16_t *p) {
    int16_t old=*p;
    *p+=n;
    return old;
}
#define OSAddAtomic16(n,p) add16(n,p)
#define PMAP_OPTIONS_INTERNAL 1
static int pmap_enter_pv(pmap_t p,pt_entry_t *pte,unsigned i,int opt,int mode,pv_entry_t **pv,int *idx) {
    assert(locks==65535 && exclusive && !heads[i] && pte==table+(i-16) && !*pte);
    heads[i]=(pv_entry_t *)pte;
    return 0;
}
static pt_entry_t wimg(unsigned bits,pmap_paddr_t pa);
static struct { pt_entry_t (*wimg_to_pte)(unsigned,pmap_paddr_t); } ops={wimg};
#define pmap_get_pt_ops(p) (&ops)
static struct {
    int phys_mem,internal,phys_footprint,external,reusable,wired_mem,alternate_accounting,
        alternate_accounting_compressed,internal_compressed;
} task_ledgers={0,1,2,3,4,5,6,7,8};
typedef int16_t SInt16;
#define FALSE 0
#define PMAP_TYPE_COMMPAGE 2
#define PMAP_OPTIONS_REMOVE 1
#define ARM_PTE_IS_COMPRESSED(v,p) ((v)&ARM_PTE_COMPRESSED)
#define assertf(c,...) assert(c)
static bool pending_preemption;
#define pmap_pending_preemption() pending_preemption
static const vm_map_address_t physmap_base=1,physmap_end=2,arm_vm_outside_va=3,arm_vm_outside_va_end=4;
#define write_pte_fast(p,v) (*(p)=(v))
#define pte_is_wired(v) ((v)&ARM_PTE_WIRED)
#define pte_set_wired(...) assert(false)
#define ppattr_test_reusable(i) (pp_attr_table[i]&PP_ATTR_REUSABLE)
#define ppattr_clear_altacct(i) (pp_attr_table[i]&=~PP_ATTR_ALTACCT)
#define ppattr_clear_internal(i) (pp_attr_table[i]&=~PP_ATTR_INTERNAL)
static void pmap_remove_pv(pmap_t p,pt_entry_t *pte,unsigned i,bool async,bool *internal,bool *alt);
#define pmap_ledger_debit(p,k,n) do { size_t bytes=(n); if (bytes) { \
    assert((k)<9 && ledger[k]>=bytes); ledger[k]-=bytes; } } while(0)
#define pmap_ledger_credit(p,k,n) (ledger[k]+=(n))
#define PIANO_VM_COUNT(e) entered++
#define PIANO_VM_ACTIVE() true
#define PVM_incomplete 1
#define PVM_discontiguous 2
#define PVM_mixed 3
#define PVM_eligible 4
#define piano_vm_record(e) do { assert((e)==PVM_eligible); eligible++; } while (0)
static void barrier(void) {
    if (exclusive && !locks && barriers==4) { barriers++; return; }
    assert(exclusive && locks==65535);
    for (int i=0;i<16;i++) assert((table[i]!=0)==(barriers%2==1));
    barriers++;
}
#define FLUSH_PTE_STRONG() barrier()
#define PMAP_UPDATE_TLBS(p,start,end,strong,last) do { \
    assert(exclusive && locks==65535 && barriers==3 && (start)==0x20000 && (end)==0x30000); \
    for (int j=0;j<16;j++) assert(!table[j]); tlbi++; \
} while (0)
#include "kernel.h"

static pt_entry_t wimg(unsigned bits,pmap_paddr_t pa) { return ARM_PTE_SH(SH_OUTER_MEMORY); }

static void pmap_remove_pv(pmap_t p,pt_entry_t *pte,unsigned i,bool async,bool *internal,bool *alt) {
    assert(exclusive && i>=16 && i<32 && (locks&(1u<<(i-16))) && !*pte);
    assert(async==(locks!=65535));
    if (heads[i]==&alias) {
        assert(alias.p[0]==pte && alias.p[1]);
        heads[i]=(pv_entry_t *)alias.p[1]; // PV list collapsed to a single mapping
    } else {
        assert(heads[i]==(pv_entry_t *)pte);
        heads[i]=NULL;
    }
    *internal=pp_attr_table[i]&PP_ATTR_INTERNAL;
    *alt=pp_attr_table[i]&PP_ATTR_ALTACCT;
}

static pt_entry_t *pmap_pte(pmap_t p,uint64_t va) {
    assert(exclusive && p==&map && va==0x20000);
    if (grabs && late_leaf>=0) table[late_leaf]=ARM_PTE_COMPRESSED;
    if (grabs && lose_table) no_table=true;
    return no_table ? NULL : table;
}

static void reset(void) {
    assert(!locks && !exclusive);
    entry=(struct entry){.vme_start=0x20000,.vme_end=0x30000,.use_pmap=1,.protection=3};
    object=(struct object){.vo_size=65536,.internal=1,.alive=1,.ref_count=1,.wimg_bits=128};
    info=(struct info){0};
    map=(struct map){.max=0x40000};
    for (int i=0;i<16;i++) {
        pool[i]=(struct page){.pn=i+16,.vmp_q_state=true,.vmp_busy=true,.vmp_canonical=true};
    }
    memset(heads,0,sizeof(heads));
    memset(pp_attr_table,0,sizeof(pp_attr_table));
    memset(table,0,sizeof(table));
    memset(ledger,0,sizeof(ledger));
    vm_page_free_count=vm_page_queue_free.vmpfq_count=16;
    static ppnum_t ring[PIANO_RUN_CACHE];
    piano_runs=ring;
    piano_blk_free=occupancy;
    piano_full=full_words;
    piano_words=1;
    occupancy[0]=0;
    full_words[0]=0;
    vm_page_free_min=vm_page_free_target=vm_page_free_reserved=16;
    piano_run_head=piano_run_tail=piano_run_count=piano_cursor=0;
    lock_calls=abort_on_lock=expands=scrubs=0;
    bad_flags=late_cache=late_leaf=-1;
    fail_expand=lose_table=false;
    occupied=bad_cache=fail_prepare=-1;
    try_failures=thread.t_page_creation_count=0;
    grabs=zf=zeros=frees=eligible=entered=tlbi=barriers=0;
    free_locked=waiters=no_table=suspended=false;
    free_locked=true;
    for (unsigned i=0;i<16;i++) {
        pool[i].vmp_q_state=false;
        vm_page_free_queue_enter(0,&pool[i],16+i);
    }
    free_locked=false;
    assert(piano_run_count==1 && occupancy[0]==16 && full_words[0]==1);
    cases++;
}

static void mode(int value,int expected) {
    assert(sysctl_piano_mthp64k(NULL,NULL,0,&value)==expected);
    if (!expected) assert(piano_mthp_mode()==value);
}

static vm_page_t fault(unsigned slot,int access) {
    if (!piano_mthp_mode()) return NULL;
    return piano_fault_run(piano_mthp_mode(),&entry,&object,&map,0x20000+4096*slot,
        4096*slot,entry.protection,access,&info);
}

static void reject(void) {
    assert(!fault(1,3) && !exclusive && !locks && !barriers && !map.refcnt);
    assert(!ledger[0] && !ledger[1] && !ledger[2] && frees==grabs);
}

static void admission(void) {
    vm_page_t pages[16];
    reset(); assert(!piano_mthp_mode() && !fault(0,1));
    mode(3,0); mode(2,EINVAL); mode(-1,EINVAL); mode(4,EINVAL); assert(piano_mthp_mode()==3);
    reset(); entry.vme_start+=4096; entry.offset=4096; reject();
    reset(); entry.vme_end--; reject();
    reset(); entry.offset=4096; reject();
    reset(); object.vo_size--; reject();
    reset(); assert(!piano_private_window(&entry,&object,0x21000,0,3,3));
    reset(); assert(!piano_private_window(&entry,&object,0x21000,4096,1,3));
    reset(); assert(!piano_private_window(&entry,&object,0x21000,4096,3,4));
#define DENY(field) do { reset(); field=1; reject(); assert(!grabs); } while (0)
    DENY(entry.is_sub_map); DENY(entry.needs_copy); DENY(entry.is_shared);
    DENY(entry.wired_count); DENY(entry.user_wired_count); DENY(entry.iokit_acct);
    DENY(entry.used_for_jit); DENY(entry.vme_resilient_media); DENY(entry.used_for_tpro);
    DENY(object.pager); DENY(object.pager_created); DENY(object.shadow);
    DENY(object.vo_copy); DENY(object.shadowed); DENY(object.paging_in_progress);
    DENY(object.activity_in_progress); DENY(object.true_share); DENY(object.phys_contiguous);
    DENY(object.code_signed); DENY(object.purgable); DENY(object.all_reusable);
    DENY(info.fi_change_wiring); DENY(info.pmap_options); DENY(info.cs_bypass);
    reset(); object.ref_count=2; reject();
    reset(); vm_object_t external=&object; external->internal=0; reject();
    reset(); no_table=fail_expand=true; reject(); assert(expands==1 && !grabs && !zeros);
    reset(); map.type=PMAP_TYPE_NESTED; reject();
    reset(); suspended=true; reject();
    reset(); abort_on_lock=1; reject(); assert(!grabs);
    reset(); waiters=true; vm_page_free_target=33; reject();
    reset(); free_locked=true; reject(); assert(free_locked);
    reset(); vm_page_free_count=31; reject();
    reset(); vm_page_free_reserved=33; reject();
    reset(); vm_page_free_min=17; reject();
    reset(); vm_pages_count=15; reject(); vm_pages_count=16;
    reset(); vm_pages_first_pnum=17; for(int i=0;i<16;i++) pool[i].pn++;
    assert(!piano_claim_run(17,pages)); vm_pages_first_pnum=16;
    reset(); assert(!piano_enter_run(&map,0x21000,16,3,3,true));
    reset(); assert(!piano_enter_run(&map,0x20000,17,3,3,true));
    for (int i=0;i<16;i++) {
        reset(); occupied=i; reject(); assert(!grabs);
        reset(); table[i]=ARM_PTE_COMPRESSED; reject(); assert(!grabs && table[i]==ARM_PTE_COMPRESSED);
        reset(); table[i]=ARM_PTE_TYPE_VALID; reject(); assert(!grabs);
        reset(); heads[16+i]=&alias; reject();
        reset(); fail_prepare=i+16; reject(); assert(frees==16 && vm_page_free_count==32);
        reset(); late_leaf=i; reject(); assert(frees==16 && !piano_run_count);
        reset(); bad_cache=i+16; reject();
        reset(); pool[i].vmp_error=true; reject();
        reset(); pool[i].vmp_lopage=true; reject();
        reset(); pool[i].vmp_q_state=false; reject(); assert(!grabs);
    }
}

static void occupancy_guards(void) {
    reset();
    free_locked=true;
    expect_panic=true;
    if (!setjmp(guard)) {
        piano_return_page(pool,16,0);
        assert(false);
    }
    expect_panic=false;
    assert(occupancy[0]==16 && full_words[0]==1 && piano_pop_run()==16);
    struct pcpu cpu={0};
    next_pick=0;
    assert(vm_page_free_queue_grab(&cpu,0,0,16,0).vmpl_count==16);
    assert(!occupancy[0] && !full_words[0] && vm_page_free_count==16);
    expect_panic=true;
    if (!setjmp(guard)) {
        piano_take_page(pool,16);
        assert(false);
    }
    expect_panic=false;
    assert(!occupancy[0] && !full_words[0] && !piano_run_count);
    free_locked=false;
}

static void fifo(void) {
    vm_page_t pages[16];
    reset();
    free_locked=true;
    struct pcpu cpu={0};
    for (unsigned i=0;i<16;i++) {
        next_pick=i;
        assert(vm_page_free_queue_grab(&cpu,0,0,1,0).vmpl_count==1);
        assert(occupancy[0]==15-i && !full_words[0]);
    }
    assert(!occupancy[0] && piano_pop_run()==16);
    for (unsigned i=0;i<16;i++) vm_page_free_queue_enter(0,&pool[i],16+i);
    vm_page_free_queue_steal(0,&pool[7]);
    assert(occupancy[0]==15 && !full_words[0] && piano_run_count==1);
    // Even if a later probe would reject this block, a stale FIFO pop
    // must not walk the page array at all.
    free_locked=false;
    vm_page_free_count=32;
    page_lookups=0;
    assert(!piano_grab_run(pages) && !piano_run_count && !page_lookups);
    free_locked=true;
    vm_page_free_count--;
    vm_page_free_queue_enter(0,&pool[7],23);
    assert(occupancy[0]==16 && piano_run_count==1);
    free_locked=false;
    assert(piano_grab_run(pages) && !occupancy[0] && !full_words[0]);
    assert(vm_page_free_count==16 && !piano_grab_run(pages));
    for (int i=15;i>=0;i--) VM_PAGE_FREE(pages[i]);
    assert(piano_run_count==1 && piano_grab_run(pages) && vm_page_free_count==16);

    // Whole-span wrap, first and last partial blocks and outside pages.
    vm_pages_first_pnum=17;
    vm_pages_count=16*BLOCKS-2;
    piano_words=sizeof(full_words)/sizeof(full_words[0]);
    memset(occupancy,0,sizeof(occupancy));
    memset(full_words,0,sizeof(full_words));
    free_locked=true;
    piano_return_page(pool,16,0);
    piano_return_page(pool,UINT32_MAX,0);
    piano_return_page(pool,35,0);
    assert(!occupancy[0] && !occupancy[1]);
    for (unsigned i=0;i<vm_pages_count;i++) piano_return_page(pool+i,17+i,0);
    assert(occupancy[0]==15 && occupancy[BLOCKS-1]==15);
    assert(piano_run_count==PIANO_RUN_CACHE);
    for (unsigned i=BLOCKS-1-PIANO_RUN_CACHE;i<BLOCKS-1;i++) assert(piano_pop_run()==16*(i+1));
    assert(!piano_run_count && piano_run_head==piano_run_tail);
    assert(full_words[0]==UINT64_MAX-1);
    vm_pages_first_pnum=vm_pages_count=16;
    reset();
    assert(piano_pop_run()==16);
    piano_words=3; piano_cursor=2*64; full_words[2]=0;
    assert(piano_grab_run(pages) && !occupancy[0] && !full_words[0]);
}

// Fill twice the FIFO capacity before the first allocation. Leave
// some stale entries and an ineligible first set bit in word zero.
static void bulk(void) {
    reset();
    free_locked=true;
    vm_pages_count=16*BLOCKS;
    piano_words=(BLOCKS+63)/64;
    memset(occupancy+1,0,sizeof(occupancy)-1);
    memset(full_words+1,0,sizeof(full_words)-sizeof(full_words[0]));
    unsigned usable=0;
    for (unsigned b=1;b<BLOCKS;b++) {
        for (unsigned j=0;j<16;j++) {
            unsigned i=16*b+((j+b)%16);
            pool[i]=(struct page){.pn=i+16,.vmp_busy=true};
            vm_page_free_queue_enter(0,pool+i,16+i);
        }
        if (b%8==0) vm_page_free_queue_steal(0,pool+16*b+7);
        else usable++;
    }
    assert(piano_run_count==PIANO_RUN_CACHE);
    bad_cache=17;
    free_locked=false;
    vm_page_t pages[16];
    for (unsigned n=0;n<usable;n++) {
        assert(piano_grab_run(pages));
        unsigned b=(pages[0]->pn-16)/16;
        assert(b && b<BLOCKS && b%8 && !occupancy[b]);
        assert(zero_base==ptoa(16+16*b));
        for (unsigned j=0;j<16;j++) assert(pages[j]==pool+16*b+j && !pages[j]->vmp_q_state);
    }
    assert(!piano_run_count && !piano_grab_run(pages));
    assert(occupancy[0]==16 && full_words[0]==1);
    for (unsigned b=1;b<BLOCKS;b++) assert(occupancy[b]==(b%8?0:15));
    bad_cache=-1;
    for (unsigned n=0;!piano_grab_run(pages);n++) assert(n<=piano_words/64);
    assert(zero_base==65536 && !occupancy[0]);
    assert(vm_page_free_count==16+15*((BLOCKS-1)/8));
    printf("bulk: %u runs recovered, including FIFO overflow and a skipped cache mismatch\n",usable+1);
    vm_pages_count=16;
}

static void supply(void) {
    // Each cohort completes at all 14 middle offsets. Steal one run
    // in eight before the consumer arrives, then restore the missing
    // page and verify a second edge without rebuilding the counters.
    unsigned hits=0, attempts=0;
    for (unsigned round=0;round<1120;round++) {
        reset();
        unsigned last=1+round%14;
        free_locked=true;
        assert(piano_pop_run()==16);
        for (unsigned i=0;i<16;i++) vm_page_free_queue_steal(0,&pool[i]);
        assert(!occupancy[0]);
        for (unsigned i=0;i<16;i++) if (i!=last) vm_page_free_queue_enter(0,&pool[i],16+i);
        assert(!piano_run_count && occupancy[0]==15);
        vm_page_free_queue_enter(0,&pool[last],16+last);
        assert(piano_run_count==1 && occupancy[0]==16);
        bool stolen=round%8==0;
        if (stolen) vm_page_free_queue_steal(0,&pool[last]);
        vm_page_free_min=vm_page_free_reserved=vm_page_free_target=0;
        free_locked=false;
        vm_page_t pages[16];
        attempts++;
        bool got=piano_grab_run(pages);
        assert(got==!stolen && occupancy[0]==(stolen?15:0));
        hits+=got;
        if (stolen) {
            free_locked=true;
            vm_page_free_queue_enter(0,&pool[last],16+last);
            free_locked=false;
            assert(piano_run_count==1 && piano_grab_run(pages));
        }
        assert(!occupancy[0] && !full_words[0] && !piano_run_count && vm_page_free_count==16);
    }
    assert(hits*5>=attempts*4);
    printf("synthetic supply: %u/%u first grabs, 14 middle offsets, 1/8 stolen\n",hits,attempts);
}

#define EVENTS(e) mthp_rows[0].events[MTHP_##e]
#include "mthp-watermark.h"
#define STALE (PP_ATTR_REFFAULT|PP_ATTR_MODFAULT|PP_ATTR_REFERENCED|PP_ATTR_MODIFIED|PP_ATTR_REUSABLE)
static void recycle(void) {
    mode(1,0);
    for (unsigned i=0;i<16;i++) {
        reset();
        fail_prepare=i+16;
        unsigned rollback=EVENTS(rollback), prep=EVENTS(prep_fail);
        reject();
        assert(frees==16 && !piano_run_count && EVENTS(rollback)==rollback+1 && EVENTS(prep_fail)==prep+1);
        for (unsigned j=0;j<16;j++) assert(!pool[j].inserted && pool[j].vmp_q_state);
        // A late PVH or cache/ownership problem must not scrub even
        // the earlier, individually valid members of this run.
        const unsigned special[]={PP_ATTR_MONITOR,PP_ATTR_NO_MONITOR,PP_ATTR_NOENCRYPT,
            PP_ATTR_INTERNAL,PP_ATTR_ALTACCT,0,0,0};
        for (unsigned k=0;k<sizeof(special)/sizeof(*special);k++) {
            reset();
            for (int j=16;j<32;j++) pp_attr_table[j]=STALE;
            pp_attr_table[i+16]|=special[k];
            if (k==5) heads[i+16]=&alias;
            if (k==6) bad_flags=i+16;
            if (k==7) late_cache=i+16;
            unsigned pv=EVENTS(pvh_busy), attr=EVENTS(bad_attr);
            reject();
            assert(!scrubs && frees==16 && !piano_run_count);
            assert(k==5 || k==6 ? EVENTS(pvh_busy)==pv+1 : EVENTS(bad_attr)==attr+1);
            for (unsigned j=0;j<16;j++) assert(pp_attr_table[j+16]==(STALE|(i==j?special[k]:0)));
        }
    }
    reset(); lose_table=true;
    unsigned missing=EVENTS(no_table);
    reject(); assert(!expands && frees==16 && !piano_run_count && EVENTS(no_table)==missing+1);
    reset(); abort_on_lock=2;
    unsigned busy=EVENTS(pmap_busy);
    reject(); assert(frees==16 && !piano_run_count && EVENTS(pmap_busy)==busy+1);
    reset(); table[15]=ARM_PTE_COMPRESSED;
    unsigned used=EVENTS(occupied);
    reject(); assert(!grabs && EVENTS(occupied)==used+1);
    reset(); no_table=true; try_failures=8;
    unsigned expanded=EVENTS(expanded);
    assert(fault(7,1)==&pool[7] && expands==1 && !try_failures && lock_calls==3);
    assert(EVENTS(expanded)==expanded+1 && !scrubs);
}

static void transaction(unsigned slot,int selected,int access) {
    reset(); mode(selected,0);
    unsigned sanitized=EVENTS(sanitized), recycled=EVENTS(recycled);
    for (unsigned i=0;i<16;i++) {
        pp_attr_table[i+16]=VM_WIMG_DEFAULT | (i==slot ? STALE : (PP_ATTR_REFFAULT << (i%2)));
    }
    vm_page_t page=fault(slot,access);
    assert(scrubs==16 && EVENTS(sanitized)==sanitized+1 && EVENTS(recycled)==recycled+1);
    assert(page==&pool[slot] && !locks && !exclusive && barriers==2);
    assert(grabs==16 && zf==16 && zeros==1 && vm_page_free_count==16);
    assert(map.refcnt==16 && eligible==1 && entered==2 && thread.t_page_creation_count==15);
    assert(ledger[0]==65536 && ledger[1]==65536 && ledger[2]==65536);
    for (unsigned i=0;i<16;i++) {
        assert(pool[i].inserted && pool[i].vmp_pmapped);
        assert(pool[i].queued==(i!=slot) && pool[i].vmp_busy==(i==slot));
        assert(heads[i+16]==(pv_entry_t *)(table+i));
        assert(pp_attr_table[i+16]==(VM_WIMG_DEFAULT|PP_ATTR_INTERNAL|PP_ATTR_REFERENCED|(access==1?0:PP_ATTR_MODIFIED)));
        assert(pte_to_pa(table[i])==ptoa(i+16) && (table[i]&ARM_PTE_AF));
        assert((table[i]&ARM_PTE_APMASK)==(access==1?ARM_PTE_AP(AP_RORO):ARM_PTE_AP(AP_RWRW)));
        assert(!!(table[i]&ARM_PTE_HINT)==(selected==3));
    }
}

// Exercise the production split and reverse restart loop before representative
// caller mutations. ROUTES checks their placement in the actual callers.
static void change(unsigned slot,unsigned kind,bool full) {
    transaction(slot,3,3);
    pt_entry_t old[16];
    memcpy(old,table,sizeof(old));
    mode(kind&1?1:0,0);
    if (kind>=3) {
        if (kind&1) {
            alias=(pv_entry_t){.p={NULL,table+slot}};
            heads[slot+16]=&alias;
        }
        try_failures=1;
        piano_lock_for_update(16+slot);
        assert(locks==(1u<<slot) && !exclusive && !try_failures);
        pvh_unlock(16+slot);
    } else {
        exclusive=true;
        piano_split(&map,table+(full?0:slot));
        pmap_unlock(&map,1);
    }
    assert(tlbi==1 && barriers==4 && !locks);
    for (unsigned i=0;i<16;i++) {
        assert(table[i]==(old[i]&~ARM_PTE_HINT));
        assert(pp_attr_table[16+i]==(VM_WIMG_DEFAULT|PP_ATTR_REFERENCED|PP_ATTR_MODIFIED|PP_ATTR_INTERNAL));
        if (full || i==slot) {
            switch (kind) {
            case 0: case 3: table[i]=0; break; // remove, disconnect
            case 1: case 4: table[i]|=ARM_PTE_AP(AP_RORO); break; // protect, COW
            case 2: table[i]|=ARM_PTE_WIRED; break;
            case 5: table[i]=ARM_PTE_COMPRESSED; break;
            case 6: table[i]&=~ARM_PTE_AF; break;
            case 7: table[i]|=4; break;
            }
        }
        assert(!(table[i]&ARM_PTE_HINT));
    }
}

static void remove_range(unsigned first,unsigned limit) {
    transaction(first,3,3);
    unsigned fast=EVENTS(unmap_fast), splits=EVENTS(split);
    unsigned n=limit-first;
    mode(0,0); // outstanding hints survive a sysctl change
    exclusive=true;
    bool strong=false;
    vm_map_address_t end=0x20000+limit*4096;
    int pending=pmap_remove_range_options(&map,0x20000+first*4096,table+first,table+limit,
        &end,&strong,PMAP_OPTIONS_REMOVE);
    assert(!strong && end==0x20000+limit*4096 && !locks && exclusive && tlbi==1);
    if (n==16) {
        assert(EVENTS(unmap_fast)==fast+1 && EVENTS(split)==splits && barriers==3 && !pending);
    } else {
        assert(EVENTS(unmap_fast)==fast && EVENTS(split)==splits+1 && barriers==5 && pending==(int)n);
    }
    pmap_unlock(&map,1);
    assert(map.refcnt==16-(int)n);
    for (unsigned i=0;i<3;i++) assert(ledger[i]==4096*(16-n));
    for (unsigned i=0;i<16;i++) {
        bool removed=first<=i && i<limit;
        assert((table[i]==0)==removed && (heads[16+i]==NULL)==removed);
        assert(!(table[i]&ARM_PTE_HINT));
        assert(!(pp_attr_table[16+i]&PP_ATTR_INTERNAL)==removed);
    }
}

// Model different PV accounting classes and one surviving alias. Ask
// for preemption at the next opportunity in a range spanning 17 leaves.
static void account_group(void) {
    transaction(0,3,3);
    unsigned splits=EVENTS(split), fast=EVENTS(unmap_fast);
    pp_attr_table[16]|=PP_ATTR_ALTACCT;
    pp_attr_table[17]|=PP_ATTR_REUSABLE;
    pp_attr_table[18]&=~PP_ATTR_INTERNAL;
    alias=(pv_entry_t){.p={table+3,table+16}};
    heads[19]=&alias;
    table[16]=table[3]&~ARM_PTE_HINT;
    ledger[task_ledgers.internal]=14*4096;
    ledger[task_ledgers.phys_footprint]=13*4096;
    ledger[task_ledgers.alternate_accounting]=4096;
    ledger[task_ledgers.external]=4096;
    ledger[task_ledgers.reusable]=4096;
    exclusive=pending_preemption=true;
    bool strong=false;
    vm_map_address_t end=0x31000;
    assert(!pmap_remove_range_options(&map,0x20000,table,table+17,&end,&strong,PMAP_OPTIONS_REMOVE));
    assert(end==0x30000 && !map.refcnt && !locks && tlbi==1 && barriers==3);
    assert(EVENTS(split)==splits && EVENTS(unmap_fast)==fast+1);
    for (unsigned i=0;i<9;i++) assert(!ledger[i]);
    for (unsigned i=0;i<16;i++) {
        assert(!table[i] && !(pp_attr_table[16+i]&PP_ATTR_ALTACCT));
        assert(!!(pp_attr_table[16+i]&PP_ATTR_INTERNAL)==(i==3));
        assert(heads[16+i]==(i==3?(pv_entry_t *)(table+16):NULL));
    }
    assert(table[16] && (pp_attr_table[17]&PP_ATTR_REUSABLE));
    pending_preemption=false;
    pmap_unlock(&map,1);
}

static void range_operand(void) {
    isar0=0;
    assert(!piano_has_range_tlbi());
    isar0=0x1221111110212120ULL;
    assert(piano_has_range_tlbi());
    uint64_t va=0x7ffffff00000ULL;
    uint64_t encoded=generate_rtlbi_param(16,0xfedc,va,12);
    assert(encoded==((0xfedcULL<<48)|(1ULL<<46)|(7ULL<<39)|(va>>12)));
    for (unsigned n=2;n<=(1u<<21);n++) {
        uint64_t param=generate_rtlbi_param(n,0,0,12);
        unsigned scale=(param>>44)&3, num=(param>>39)&31;
        unsigned granule=2u<<(5*scale);
        assert((param>>46)==1 && (num+1)*granule>=n && num*granule<n);
    }
}

int main(void) {
    watermarks();
#ifdef MTHP_WATERMARK_ONLY
    return 0;
#endif
    admission();
    occupancy_guards();
    fifo();
    bulk();
    supply();
    recycle();
    for (unsigned slot=0;slot<16;slot++) {
        for (int selected=1;selected<=3;selected+=2)
            for (int access=1;access<=3;access++) transaction(slot,selected,access);
        for (unsigned kind=0;kind<8;kind++) change(slot,kind,false);
    }
    change(0,1,true);
    range_operand();
    for (unsigned first=0;first<16;first++) {
        for (unsigned limit=first+1;limit<=16;limit++) remove_range(first,limit);
    }
    account_group();
    char stats[32+40*MTHP_COUNT];
    assert(piano_mthp_format(stats,sizeof(stats))<sizeof(stats));
    assert(strstr(stats,"split=264 ") && strstr(stats,"hinted=314 ") && strstr(stats,"unmap_fast=2"));
    printf("%u cases, 264 splits, 314 hinted transactions, 2 direct unmaps\n",cases);
}
