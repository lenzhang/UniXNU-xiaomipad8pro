/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Copyright (c) 2026, UniXNU contributors. All rights reserved. */
/*
 * What osfmk/arm64/piano_pm.c needs of XNU, for a host build of that file as it is (test-piano-suspend.py forces this header in and
 * gives it an empty file for every XNU header it includes). Declarations only: suspend_host.c has the model behind them.
 */
#ifndef PIANO_SUSPEND_KERNEL_STUB_H
#define PIANO_SUSPEND_KERNEL_STUB_H

#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/cdefs.h>

#define XNU_VM_GUEST            1
#define MACH_KERNEL_PRIVATE     1
#define KERNEL                  1
#define SERIAL_CONS_BUF_SIZE    256

typedef int kern_return_t;
#define KERN_SUCCESS            0
#define KERN_INVALID_ARGUMENT   4
#define KERN_FAILURE            5
#define KERN_RESOURCE_SHORTAGE  6
#define KERN_OPERATION_TIMED_OUT 49
typedef int boolean_t;
#ifndef TRUE
#define TRUE 1
#define FALSE 0
#endif
typedef uintptr_t vm_offset_t;
typedef uintptr_t vm_size_t;
typedef uint64_t vm_map_address_t;
typedef uint64_t mach_vm_offset_t;
typedef int vm_prot_t;
#define VM_PROT_READ            1
#define VM_WIMG_WCOMB           2
#define VM_WIMG_IO              7u
typedef int wait_result_t;
typedef const void *event_t;
typedef unsigned long clock_sec_t;
typedef unsigned int clock_usec_t;
typedef int IOReturn;
#define kIOReturnSuccess        0
#define kIOReturnExclusiveAccess ((IOReturn)0xe00002c5)

#define NSEC_PER_USEC           1000ull
#define NSEC_PER_MSEC           1000000ull
#define NSEC_PER_SEC            1000000000ull
#define MAX_CPUS                8
#undef __unused
#define __unused                __attribute__((unused))
#define __improbable(x)         (x)
#define __probable(x)           (x)
#define OS_CONST                __attribute__((const))
#define SECURITY_READ_ONLY_LATE(t) t

typedef struct thread *thread_t;
#define THREAD_NULL             ((thread_t)0)
#define THREAD_UNINT            0
#define THREAD_AWAKENED         0
#define THREAD_CONTINUE_NULL    ((void *)0)
#define MAXPRI_KERNEL           95
typedef struct processor { int state; } *processor_t;
#define PROCESSOR_NULL          ((processor_t)0)
#define PROCESSOR_OFF_LINE      0
#define PROCESSOR_IDLE          3
#define PROCESSOR_RUNNING       5
extern processor_t master_processor;
processor_t current_processor(void);
#define InitState               0x1000u
#define StartedState            0x4000u
extern char LowResetVectorBase[];

enum { CLUSTER_TYPE_SMP, CLUSTER_TYPE_E, CLUSTER_TYPE_P };
typedef struct cpu_data {
	int cpu_number, cpu_cluster_id, cpu_cluster_type;
	uint32_t cpu_phys_id, cpu_flags;
	uint64_t cpu_base_timebase, cpu_signal, rtcPop, cpu_idle_pop;
} cpu_data_t;
extern cpu_data_t host_cpu[MAX_CPUS];
extern uint64_t rtclock_base_abstime;
cpu_data_t *getCpuDatap(void);
cpu_data_t *cpu_datap(int cpu);
int cpu_number(void);
processor_t cpu_to_processor(int cpu);
int cpu_signal(cpu_data_t *target, unsigned signal, void *p0, void *p1);
#define SIGPnop                 1u
#define SIGPdisabled            0x80000000u
void cpu_idle_exit(boolean_t from_reset);

typedef struct { uint32_t cpu_id, phys_id, cluster_id; int cluster_type; } ml_topology_cpu_t;
typedef struct { uint32_t num_cpus; ml_topology_cpu_t *cpus; } ml_topology_info_t;
const ml_topology_info_t *ml_get_topology_info(void);
int ml_get_boot_cpu_number(void);
int ml_get_max_cpu_number(void);
uint64_t ml_get_hwclock(void);
vm_offset_t ml_io_map(uint64_t pa, vm_size_t size);
vm_offset_t ml_io_map_with_prot(uint64_t pa, vm_size_t size, vm_prot_t prot);
vm_offset_t ml_io_map_unmappable(uint64_t pa, vm_size_t size, uint32_t flags);
vm_offset_t io_map(uint64_t pa, vm_size_t size, unsigned flags, vm_prot_t prot, bool unmappable);
void ml_io_unmap(vm_offset_t va, vm_size_t size);
uint32_t ml_io_read32(vm_offset_t va);   /* arm64/piano_llcc_slices.h (k27 0204) */
void ml_io_write32(vm_offset_t va, uint32_t value);
boolean_t ml_set_interrupts_enabled(boolean_t on);
void ml_set_decrementer(uint32_t v);
uint64_t ml_static_vtop(vm_offset_t va);
extern uint32_t ml_psci_conduit;

bool PE_parse_boot_argn(const char *name, void *value, int size);

uint64_t mach_absolute_time(void);
void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *abs);
void absolutetime_to_nanoseconds(uint64_t abs, uint64_t *ns);
void clock_interval_to_deadline(uint32_t interval, uint64_t scale, uint64_t *deadline);
void clock_get_calendar_microtime(clock_sec_t *s, clock_usec_t *us);
void delay(int us);
void commpage_update_timebase(void);
void timer_resync_deadlines(void);
void ClearIdlePop(boolean_t b);
void disable_preemption(void);
void enable_preemption(void);
void abandon_preemption_disable_measurement(void);

wait_result_t thread_block(void *c);
processor_t thread_bind(processor_t p);
thread_t current_thread(void);
int assert_wait(event_t e, int how);
int clear_wait(thread_t t, int r);
int thread_wakeup(event_t e);
kern_return_t kernel_thread_start_priority(void (*fn)(void *, wait_result_t), void *arg, int pri, thread_t *t);
void thread_set_thread_name(thread_t t, const char *name);

typedef void *thread_call_param_t;
typedef struct host_call { void (*fn)(void *, void *); } *thread_call_t;
typedef void (*thread_call_func_t)(thread_call_param_t, thread_call_param_t);
#define THREAD_CALL_PRIORITY_KERNEL      0
#define THREAD_CALL_PRIORITY_KERNEL_HIGH 1
#define THREAD_CALL_OPTIONS_ONCE         1
thread_call_t thread_call_allocate_with_options(thread_call_func_t fn, void *p, int pri, int options);
int thread_call_enter_delayed(thread_call_t c, uint64_t deadline);
boolean_t thread_call_cancel_wait(thread_call_t c);

typedef struct { int dummy; } simple_lock_data_t;
#define SIMPLE_LOCK_DECLARE(n, v) simple_lock_data_t n = { v }
#define LCK_GRP_NULL            0
#define simple_lock(l, g)       ((void)(l))
#define simple_unlock(l)        ((void)(l))

__attribute__((noreturn, format(printf, 1, 2))) void panic(const char *fmt, ...);
#define STARTUP(a, b, f)        void host_startup_##f(void); void host_startup_##f(void) { f(); }

#define relaxed                 __ATOMIC_RELAXED
#define acquire                 __ATOMIC_ACQUIRE
#define release                 __ATOMIC_RELEASE
#define acq_rel                 __ATOMIC_ACQ_REL
#define seq_cst                 __ATOMIC_SEQ_CST
#define os_plain(p)             ((__typeof__(__c11_atomic_load((_Atomic __typeof__(*(p)) *)(p), 0)) *)(uintptr_t)(p))
#define os_atomic_load(p, m)    __atomic_load_n(os_plain(p), m)
#define os_atomic_store(p, v, m) __atomic_store_n(os_plain(p), v, m)
#define os_atomic_inc(p, m)     __atomic_add_fetch(os_plain(p), 1, m)
#define os_atomic_or(p, v, m)   __atomic_or_fetch(os_plain(p), v, m)
#define os_atomic_or_orig(p, v, m) __atomic_fetch_or(os_plain(p), v, m)
#define os_atomic_andnot(p, v, m) __atomic_and_fetch(os_plain(p), ~(v), m)
#define os_atomic_andnot_orig(p, v, m) __atomic_fetch_and(os_plain(p), ~(v), m)
#define os_atomic_thread_fence(m) __atomic_thread_fence(m)
#define os_atomic_cmpxchg(p, e, v, m) ({ __typeof__(*os_plain(p)) e_ = (e); \
	__atomic_compare_exchange_n(os_plain(p), &e_, v, false, m, __ATOMIC_RELAXED); })

/* The CPU's own registers, barriers and waits go to the model's virtual time and interrupt controller. */
uint64_t host_rsr(const char *reg);
void host_wsr(const char *reg, uint64_t value);
void host_wfi(void);
#define __builtin_arm_rsr64(r)  host_rsr(r)
#define __builtin_arm_wsr64(r, v) host_wsr(r, v)
#define __builtin_arm_wfi()     host_wfi()
#define __builtin_arm_isb(x)    __atomic_thread_fence(__ATOMIC_SEQ_CST)
#define __builtin_arm_dsb(x)    __atomic_thread_fence(__ATOMIC_SEQ_CST)
#define __builtin_arm_dmb(x)    __atomic_thread_fence(__ATOMIC_SEQ_CST)
#define DSB_SY                  15
#define DSB_ISH                 11
#define ISB_SY                  15
#define CNTV_CTL_EL0_ENABLE     1u
#define CNTV_CTL_EL0_IMASKED    2u
#define CNTV_CTL_EL0_ISTATUS    4u

#endif
