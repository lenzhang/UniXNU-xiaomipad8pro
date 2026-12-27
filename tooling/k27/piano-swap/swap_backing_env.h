/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The host side of test_swap_backing.c: what osfmk/vm/vm_compressor_backing_store.c takes from the rest of the kernel.
 * The kernel's file, its three compressor headers and kern/queue.h are the tree's own; every other header it includes
 * is an empty file and the names it needs from them are here. Threads are functions that jump back to the test when
 * they would block for good; the disk, the clock and the cipher are stand-ins in test_swap_backing.c.
 */
#ifndef SWAP_BACKING_ENV_H
#define SWAP_BACKING_ENV_H

#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <sys/cdefs.h>
#undef assert
#undef __unused
#undef __enum_decl
#undef __enum_closed_decl
#undef __options_closed_decl

_Noreturn void panic(const char *fmt, ...);
#define assert(e)               do { if (!(e)) panic("%s:%d: assertion failed: %s", __FILE_NAME__, __LINE__, #e); } while (0)
#define assert3u(a, op, b)      assert((a) op (b))
#define assert3p(a, op, b)      assert((a) op (b))
#define assertf(e, ...)         assert(e)
#define __assert_only
#undef static_assert
#define static_assert(...)      _Static_assert(__VA_ARGS__)
#define ml_fatal_trap_invalid_list_linkage(e) panic("bad queue linkage at %#lx", (e))

/* mach and kern types */
typedef int boolean_t, kern_return_t, wait_result_t;
typedef unsigned int uint, ppnum_t, clock_sec_t, clock_nsec_t;
typedef uint64_t addr64_t, vm_map_offset_t, vm_map_size_t, event64_t;
typedef uintptr_t vm_offset_t, vm_size_t;
typedef void *event_t;
typedef struct vm_map *vm_map_t;
typedef struct zone *zone_t;
typedef struct task *task_t;
struct thread { uint32_t options; };
typedef struct thread *thread_t;
typedef struct thread_waitinfo thread_waitinfo_t;
typedef int thread_pri_floor_t;
typedef struct { int held; } lck_mtx_t;
typedef struct { int readers; } lck_rw_t;
typedef uint32_t sched_cond_t, sched_cond_atomic_t;
typedef uint64_t counter_t, atomic_counter_t;
#define TRUE 1
#define FALSE 0
#define KERN_SUCCESS 0
#define KERN_FAILURE 5
#define THREAD_NULL ((thread_t)0)
#define THREAD_CONTINUE_NULL ((void (*)(void *, wait_result_t))0)
#define THREAD_UNINT 0
#define THREAD_INTERRUPTIBLE 1
#define THREAD_AWAKENED 0
#define TH_OPT_VMPRIV 4
#define BASEPRI_VM 91
#define __unused __attribute__((unused))
#define __startup_func
#define __kernel_ptr_semantics
#define __improbable(x) (x)
#define __probable(x) (x)
#define OS_NORETURN _Noreturn
#define OS_INLINE static inline
#define MACRO_BEGIN do {
#define MACRO_END } while (0)
#define __enum_decl(n, t, ...) typedef enum : t __VA_ARGS__ n
#define __enum_closed_decl(n, t, ...) typedef enum : t __VA_ARGS__ n
#define __options_closed_decl(n, t, ...) typedef enum : t __VA_ARGS__ n
#undef __pure2
#define __pure2 __attribute__((const))
#ifndef MAX
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#endif
#define SECURITY_READ_ONLY_LATE(t) t
#define LCK_GRP_DECLARE(v, n) static int v __unused
#define LCK_MTX_DECLARE(v, g) lck_mtx_t v
#define TUNABLE(t, v, n, d) t v = (d)
#define STARTUP(...) struct startup_unused
#define NSEC_PER_USEC 1000ull
#define NSEC_PER_SEC 1000000000ull
#define KDBG(...) ((void)0)
#define DBG_FUNC_START 1
#define DBG_FUNC_END 2

/* 4 KiB pages: the port's runtime page size */
#define PAGE_SHIFT 12
#define PAGE_SIZE 4096
#define PAGE_SIZE_64 4096ull
#define PAGE_MASK 4095
#define round_page_32(x) (((uint32_t)(x) + PAGE_MASK) & ~(uint32_t)PAGE_MASK)
#define atop_64(x) ((uint64_t)(x) >> PAGE_SHIFT)
#define KERNEL_PMAP_HEAP_RANGE_START 0xfffffff000000000ull

/* locks: held or not, checked */
#define LCK_MTX_ASSERT_OWNED 1
#define LCK_MTX_ASSERT(l, w) assert((l)->held)
static inline void lck_mtx_lock(lck_mtx_t *l) { assert(!l->held); l->held = 1; }
static inline void lck_mtx_unlock(lck_mtx_t *l) { assert(l->held); l->held = 0; }
#define lck_mtx_lock_spin_always lck_mtx_lock
#define lck_mtx_unlock_always lck_mtx_unlock
static inline void lck_rw_lock_shared(lck_rw_t *l) { l->readers++; }
static inline void lck_rw_lock_exclusive(lck_rw_t *l) { assert(!l->readers); }
static inline void lck_rw_done(lck_rw_t *l) { assert(l->readers); l->readers--; }

/* counters */
#define counter_add(c, n) ((void)(*(c) += (n)))
#define VM_COUNTER_ATOMIC_ADD(c, n) ((void)(*(c) += (n)))
#define VM_COUNTER_ATOMIC_SUB(c, n) ((void)(*(c) -= (n)))
#define OSAddAtomic64(n, c) ((void)(*(c) += (n)))
#define os_atomic_load(p, o) (*(p))
extern counter_t vm_statistics_swapins, vm_statistics_swapouts;
extern struct vm_pageout_vminfo {
	counter_t vm_regular_swapouts, vm_freezer_swapouts, vm_darkwake_swapouts, vm_donate_swapouts, vm_scavenger_swapouts;
	counter_t vm_regular_swapins, vm_freezer_swapins, vm_darkwake_swapins, vm_donate_swapins, vm_scavenger_swapins;
} vm_pageout_vminfo;
extern struct vmcs_stats { uint64_t reclaim_swapins, defrag_swapins; } vmcs_stats;
extern uint64_t vm_page_swap_count, vm_page_swapped_count;

/* memory */
#define Z_WAITOK 0
#define Z_ZERO 1
#define kalloc_data(n, f) calloc(1, (n))
#define kfree_data(p, n) free(p)
#define KALLOC_PICK(_1, _2, _3, name, ...) name
#define kalloc_one(t, f) ((t *)calloc(1, sizeof(t)))
#define kalloc_many(t, n, f) ((t *)calloc((n), sizeof(t)))
#define kalloc_type(...) KALLOC_PICK(__VA_ARGS__, kalloc_many, kalloc_one, 0)(__VA_ARGS__)
#define kfree_one(t, p) free(p)
#define kfree_many(t, n, p) free(p)
#define kfree_type(...) KALLOC_PICK(__VA_ARGS__, kfree_many, kfree_one, 0)(__VA_ARGS__)
#define KMA_NOFAIL 0
#define KMA_KOBJECT 0
#define KMA_DATA_SHARED 0
#define KMA_COMPRESSOR 0
#define VM_KERN_MEMORY_COMPRESSOR 0
static inline void kmem_alloc(vm_map_t map, vm_offset_t *a, size_t n, int f, int tag)
{ (void)map; (void)f; (void)tag; *a = (vm_offset_t)calloc(1, n); }
static inline void kmem_free(vm_map_t map, vm_offset_t a, size_t n) { (void)map; (void)n; free((void *)a); }
void kernel_memory_populate(vm_offset_t a, vm_size_t n, int f, int tag);
void kernel_memory_depopulate(vm_offset_t a, vm_size_t n, int f, int tag);

/* threads: a wait without an end goes back to the test; a timed wait passes */
extern struct thread the_thread;
static inline thread_t current_thread(void) { return &the_thread; }
void thread_wakeup(event_t e);
void assert_wait(event_t e, int how);
void assert_wait_timeout(event_t e, int how, uint64_t interval, uint64_t scale);
void thread_block(void (*continuation)(void *, wait_result_t));
#define SCHED_COND_INIT 0
#define SCHED_COND_WAKEUP 1u
#define SCHED_COND_ACTIVE 2u
#define sched_cond_init(c) ((void)(*(c) = 0))
static inline kern_return_t sched_cond_signal(sched_cond_atomic_t *c, thread_t t) { (void)t; *c |= SCHED_COND_WAKEUP; return 0; }
static inline void sched_cond_ack(sched_cond_atomic_t *c) { *c = SCHED_COND_ACTIVE; }
void sched_cond_wait(sched_cond_atomic_t *c, int how, void (*continuation)(void *, wait_result_t));
#define kernel_thread_create(f, a, p, t) (*(t) = &the_thread, (void)(f), KERN_SUCCESS)
#define thread_set_thread_name(t, n) ((void)(t))
#define thread_lock(t) ((void)(t))
#define thread_unlock(t) ((void)(t))
#define thread_mtx_lock(t) ((void)(t))
#define thread_mtx_unlock(t) ((void)(t))
#define thread_start(t) ((void)(t))
#define thread_group_vm_add() ((void)0)
#define wakeup_all_with_inheritor(e, r) ((void)(e))
#define proc_set_thread_policy(...) ((void)0)
#define THROTTLE_LEVEL_COMPRESSOR_TIER0 0
#define THROTTLE_LEVEL_COMPRESSOR_TIER1 1
#define THROTTLE_LEVEL_COMPRESSOR_TIER2 2
#define TASK_POLICY_INTERNAL 0
#define TASK_POLICY_IO 0
#define TASK_POLICY_PASSIVE_IO 0
#define TASK_POLICY_ENABLE 1
#define TASK_POLICY_DISABLE 0
static inline thread_pri_floor_t thread_priority_floor_start(void) { return 0; }
static inline void thread_priority_floor_end(thread_pri_floor_t *t) { (void)t; }

/* time, boot arguments, log */
uint64_t mach_absolute_time(void);              /* one unit is one nanosecond */
#define absolutetime_to_nanoseconds(a, r) ((void)(*(r) = (a)))
#define clock_get_system_nanotime(s, n) ((void)(*(s) = 0, *(n) = 0))
#define PE_parse_boot_argn(n, p, s) ((void)(p), 0)
int klog(const char *fmt, ...);
#define printf klog
#define vm_log(...) klog(__VA_ARGS__)
#define vm_log_debug(...) klog(__VA_ARGS__)
#define HIBLOG(...) klog(__VA_ARGS__)

/* vm_protos.h, vm_pageout_xnu.h, vm_page.h */
#define SWAP_WRITE 0
#define SWAP_READ 1
#define MAX_SWAPFILENAME_LEN 1024
#define SWAPFILENAME_INDEX_LEN 2
#define VM_SWAP_FLAGS_NONE 0
#define VM_SWAP_FLAGS_FORCE_DEFRAG 1
#define VM_SWAP_FLAGS_FORCE_RECLAIM 2
struct upl_io_completion { void *io_context; void (*io_done)(void *, int); int io_error; };
struct trim_list { uint64_t tl_offset, tl_length; struct trim_list *tl_next; };
extern uint32_t available_pages, available_non_compressed_pages;
#define AVAILABLE_MEMORY available_pages
#define AVAILABLE_NON_COMPRESSED_MEMORY available_non_compressed_pages
void memorystatus_kill_on_VM_compressor_space_shortage(boolean_t async);
struct vnode;
int vnode_trim_list(struct vnode *vp, struct trim_list *tl, boolean_t route_only);
boolean_t vnode_pager_isSSD(struct vnode *vp);
void vnode_setswapmount(struct vnode *vp);
int64_t vnode_getswappin_avail(struct vnode *vp);

/* libkern/crypto/aesxts.h */
typedef struct { uint64_t enc, dec; } symmetric_xts;
uint32_t xts_start(uint32_t cipher, const uint8_t *iv, const uint8_t *key1, int keylen, const uint8_t *key2, int tweaklen,
    uint32_t num_rounds, uint32_t options, symmetric_xts *xts);
int xts_encrypt(const uint8_t *pt, unsigned long ptlen, uint8_t *ct, const uint8_t *iv, symmetric_xts *xts);
int xts_decrypt(const uint8_t *ct, unsigned long ptlen, uint8_t *pt, const uint8_t *iv, symmetric_xts *xts);

#endif /* SWAP_BACKING_ENV_H */
