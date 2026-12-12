// SPDX-License-Identifier: GPL-2.0-or-later
// Host dependencies for the extracted K-0158 transaction. No kernel or device access.
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define assert(x) do { if (!(x)) { fprintf(stderr, "%d %s\n", __LINE__, #x); _Exit(42); } } while (0)
#define panic(...) assert(false)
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
    unsigned pn;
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
static struct page pool[16];
static struct map map;
static pt_entry_t table[16];
static pp_attr_t pp_attr_table[32];
static pv_entry_t *heads[32];
static unsigned vm_pages_first_pnum = 16, vm_pages_count = 16;
static unsigned vm_page_free_count, vm_page_free_reserved, vm_page_free_min, vm_page_free_target;
static bool waiters, free_locked, no_table, exclusive, suspended;
static int occupied, bad_cache, fail_prepare, try_failures;
static unsigned locks, tlbi, barriers, grabs, zf, zeros, frees, eligible, entered, ledger[3], cases;
static struct { int t_page_creation_count; } thread;
#define current_thread() (&thread)
#define VM_WIMG_DEFAULT 2
#define VM_WIMG_USE_DEFAULT 128
#define VM_PAGE_ON_FREE_Q 1
#define VM_PAGE_NOT_ON_Q 0
#define VM_PAGE_NULL NULL
#define VM_PAGE_GET_PHYS_PAGE(m) ((m)->pn)
#define VM_MEMORY_CLASS_REGULAR 0
#define vm_page_get(i) (&pool[i])
#define vm_page_get_memory_class(m,p) 0
#define vm_page_free_queue_has_any_waiters() waiters
#define MAX(a,b) ((a)>(b)?(a):(b))
#define lck_mtx_try_lock_spin(x) (!free_locked && (free_locked=true))
#define vm_free_page_unlock() do { assert(free_locked); free_locked = false; } while (0)
#define VM_CHECK_MEMORYSTATUS assert(!free_locked)
#define vm_page_grab_finalize(opt,m) do { assert(!free_locked && !(m)->vmp_q_state); grabs++; } while (0)
#define counter_inc(x) zf++
#define DTRACE_VM2(...)
#define ptoa(p) ((uint64_t)(p) << 12)
#define bzero_phys(a,n) do { assert(grabs==16*(zeros+1) && (a)==65536 && (n)==65536); zeros++; } while (0)
static void vm_page_free_queue_remove(int c, vm_page_t m, unsigned pn, int state) {
    assert(free_locked && m->vmp_q_state && m->pn==pn && vm_page_free_count);
    m->vmp_q_state = state;
    vm_page_free_count--;
}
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
#define VM_PAGE_FREE(m) do { assert(!(m)->vmp_q_state); (m)->vmp_q_state=true; (m)->inserted=false; frees++; vm_page_free_count++; } while (0)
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
#define pmap_cache_attributes(pn) ((int)(pn)==bad_cache ? 0 : VM_WIMG_DEFAULT)
#define pa_index(pa) ((unsigned)((pa)>>12))
#define pa_valid(pa) ((pa)>=65536 && (pa)<131072)
#define pa_to_pte(pa) (pa)
#define pte_to_pa(pte) ((pte)&ARM_PTE_PAGE_MASK)
#define pte_is_valid(pte) (((pte)&3)==3)
#define pte_was_writeable(pte) ((pte)&ARM_PTE_WRITEABLE)
#define pte_set_was_writeable(pte,v) ((pte)|=ARM_PTE_WRITEABLE)
#define ARM_PTE_SHMASK (3u<<8)
#define ARM_PTE_ATTRINDXMASK 0x1c
#define PP_ATTR_INTERNAL 0x100
#define PP_ATTR_REUSABLE 0x200
#define PP_ATTR_ALTACCT 0x400
#define ppattr_test_reffault(i) false
#define ppattr_test_modfault(i) (pp_attr_table[i]&PP_ATTR_MODFAULT)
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
#define pmap_pte(p,v) (no_table?NULL:table)
#define ptep_get_pmap(p) (&map)
#define ptep_get_va(p) (0x20000ULL + ((p)-table)*4096)
#define ptep_get_info(p) (&map)
#define pmap_unlock(p,m) do { assert(exclusive && !locks); exclusive=false; } while (0)
static bool pmap_try_lock(pmap_t p,int mode) {
    assert(!exclusive && p==&map);
    if (try_failures) { try_failures--; return false; }
    exclusive=true; return true;
}
static void pvh_lock(unsigned i) {
    assert(i>=16 && i<32 && (!locks || (exclusive && locks==(1u<<(i-16))-1)));
    locks |= 1u<<(i-16);
}
static void pvh_unlock(unsigned i) {
    assert(i>=16 && i<32 && (locks&(1u<<(i-16))) && !(locks>>(i-15)));
    locks &= ~(1u<<(i-16));
}
#define OSAddAtomic16(n,p) (*(p)+=(n))
#define PMAP_OPTIONS_INTERNAL 1
static int pmap_enter_pv(pmap_t p,pt_entry_t *pte,unsigned i,int opt,int mode,pv_entry_t **pv,int *idx) {
    assert(locks==65535 && exclusive && !heads[i] && pte==table+(i-16) && !*pte);
    heads[i]=(pv_entry_t *)pte;
    return 0;
}
static pt_entry_t wimg(unsigned bits,pmap_paddr_t pa) { return 2u<<8; }
static struct { pt_entry_t (*wimg_to_pte)(unsigned,pmap_paddr_t); } ops={wimg};
#define pmap_get_pt_ops(p) (&ops)
static struct { int phys_mem,internal,phys_footprint; } task_ledgers={0,1,2};
#define pmap_ledger_credit(p,k,n) (ledger[k]+=(n))
#define PIANO_VM_COUNT(e) entered++
#define PIANO_VM_ACTIVE() true
#define PVM_incomplete 1
#define PVM_discontiguous 2
#define PVM_mixed 3
#define PVM_eligible 4
#define piano_vm_record(e) do { assert((e)==PVM_eligible); eligible++; } while (0)
static void barrier(void) {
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
    vm_page_free_count=32;
    vm_page_free_min=vm_page_free_target=vm_page_free_reserved=16;
    piano_run_next=piano_run_count=piano_cursor=0;
    occupied=bad_cache=fail_prepare=-1;
    try_failures=thread.t_page_creation_count=0;
    grabs=zf=zeros=frees=eligible=entered=tlbi=barriers=0;
    free_locked=waiters=no_table=suspended=false;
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
    reset(); no_table=true; reject();
    reset(); map.type=PMAP_TYPE_NESTED; reject();
    reset(); suspended=true; reject();
    reset(); try_failures=1; reject();
    reset(); waiters=true; reject();
    reset(); free_locked=true; reject(); assert(free_locked);
    reset(); vm_page_free_count=31; reject();
    reset(); vm_page_free_reserved=33; reject();
    reset(); vm_page_free_min=17; reject();
    reset(); vm_page_free_target=17; reject();
    reset(); vm_pages_count=15; reject(); vm_pages_count=16;
    reset(); vm_pages_first_pnum=17; for(int i=0;i<16;i++) pool[i].pn++;
    assert(!piano_claim_run(17,pages)); vm_pages_first_pnum=16;
    reset(); assert(!piano_enter_run(&map,0x21000,16,3,3,true));
    reset(); assert(!piano_enter_run(&map,0x20000,17,3,3,true));
    for (int i=0;i<16;i++) {
        reset(); occupied=i; reject(); assert(!grabs);
        reset(); table[i]=ARM_PTE_COMPRESSED; reject(); assert(table[i]==ARM_PTE_COMPRESSED);
        reset(); table[i]=ARM_PTE_TYPE_VALID; reject();
        reset(); heads[16+i]=&alias; reject();
        reset(); fail_prepare=i+16; reject(); assert(frees==16 && vm_page_free_count==32);
        reset(); pp_attr_table[16+i]=PP_ATTR_MODFAULT; reject();
        reset(); bad_cache=i+16; reject();
        reset(); pool[i].vmp_error=true; reject();
        reset(); pool[i].vmp_lopage=true; reject();
        reset(); piano_return_page(16); pool[i].vmp_q_state=false; reject(); assert(!grabs);
    }
    reset();
    for (unsigned i=0;i<PIANO_RUN_CACHE*2+3;i++) piano_return_page(31);
    assert(piano_run_count==PIANO_RUN_CACHE && piano_grab_run(pages));
    assert(vm_page_free_count==16 && !piano_grab_run(pages));
    for (int i=15;i>=0;i--) { VM_PAGE_FREE(pages[i]); piano_return_page(16+i); }
    assert(piano_grab_run(pages) && vm_page_free_count==16);
}

static void transaction(unsigned slot,int selected,int access) {
    reset(); mode(selected,0);
    vm_page_t page=fault(slot,access);
    assert(page==&pool[slot] && !locks && !exclusive && barriers==2);
    assert(grabs==16 && zf==16 && zeros==1 && vm_page_free_count==16);
    assert(map.refcnt==16 && eligible==1 && entered==2 && thread.t_page_creation_count==15);
    assert(ledger[0]==65536 && ledger[1]==65536 && ledger[2]==65536);
    for (unsigned i=0;i<16;i++) {
        assert(pool[i].inserted && pool[i].vmp_pmapped);
        assert(pool[i].queued==(i!=slot) && pool[i].vmp_busy==(i==slot));
        assert(heads[i+16]==(pv_entry_t *)(table+i));
        assert(pp_attr_table[i+16]==(PP_ATTR_INTERNAL|PP_ATTR_REFERENCED|(access==1?0:PP_ATTR_MODIFIED)));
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
        assert(pp_attr_table[16+i]==(PP_ATTR_REFERENCED|PP_ATTR_MODIFIED|PP_ATTR_INTERNAL));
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

int main(void) {
    admission();
    for (unsigned slot=0;slot<16;slot++) {
        for (int selected=1;selected<=3;selected+=2)
            for (int access=1;access<=3;access++) transaction(slot,selected,access);
        for (unsigned kind=0;kind<8;kind++) change(slot,kind,false);
    }
    change(0,0,true); change(0,1,true);
    char stats[768];
    assert(piano_mthp_format(stats,sizeof(stats))<sizeof(stats));
    assert(strstr(stats,"split=130 ") && strstr(stats,"hinted=178 "));
    printf("%u cases, 130 splits, 178 hinted transactions\n",cases);
}
