// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// The kernel interfaces that test-k27-work-interval.py puts under XNU's own work interval sources: opaque tasks, threads, ports,
// thread groups and user memory, with their references counted.
#include <errno.h>
#include <mach/kern_return.h>
#include <mach/port.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

#define ASSERT(x) do { if (!(x)) { fprintf(stderr, "kernel assert, line %d: %s\n", __LINE__, #x); abort(); } } while (0)
#define panic(...) do { fprintf(stderr, __VA_ARGS__); abort(); } while (0)
#define assert ASSERT
#define assert3u(a, op, b) ASSERT((a) op (b))
#define assert3p(a, op, b) ASSERT((a) op (b))
#define CONFIG_MACF 1
#define CONFIG_THREAD_GROUPS 1
#define CONFIG_SCHED_AUTO_JOIN 0
#define __kdebug_only
#define KDBG(...) ((void)0)
#define KDBG_RELEASE(...) ((void)0)
#define kernel_debug_string_simple(...) ((void)0)
#define bzero(p, n) memset(p, 0, n)
#define splsched() 0
#define splx(s) ((void)(s))
typedef int spl_t;
#ifndef MIN
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#endif

// One host thread runs every kernel thread of the test, so an atomic is a plain access.
#define _Atomic
#define os_atomic_inc(p, m) (++*(p))
#define os_atomic_load(p, m) (*(p))
#define os_atomic_xor(p, v, m) (*(p) ^= (v))
#define os_atomic_cmpxchg(p, e, v, m) (*(p) == (e) ? (*(p) = (v), true) : false)
#define os_atomic_cmpxchgv(p, e, v, g, m) (*(g) = *(p), *(p) == (e) ? (*(p) = (v), true) : false)

struct os_refcnt { int count; };
#define os_ref_init(r, g) ((void)((r)->count = 1))
static inline void os_ref_retain(struct os_refcnt *r) { ASSERT(r->count > 0); ++r->count; }
static inline int os_ref_release(struct os_refcnt *r) { ASSERT(r->count > 0); return --r->count; }
#define os_ref_get_count(r) ((r)->count)

static int liveIntervals;
#define Z_WAITOK 0
#define Z_ZERO 0
#define Z_NOFAIL 0
#define kalloc_type(t, f) ((t *)(++liveIntervals, calloc(1, sizeof(t))))
#define kfree_type(t, p) (--liveIntervals, free(p))

typedef int integer_t, boolean_t;
typedef uint16_t sched_mode_t;
enum { TH_MODE_NONE, TH_MODE_REALTIME, TH_MODE_FIXED, TH_MODE_TIMESHARE };
enum { BASEPRI_DEFAULT = 31, BASEPRI_USER_INITIATED = 37, BASEPRI_FOREGROUND = 47, MAXPRI_USER = 63, BASEPRI_RTQUEUES = 97, MAXPRI = 127 };
enum { POLICY_TIMESHARE = 1, POLICY_RR = 2 };
enum { TASK_POLICY_ATTRIBUTE, TASK_POLICY_WI_DRIVEN, TASK_POLICY_QOS };
enum { TH_WORK_INTERVAL_FLAGS_HAS_WORKLOAD_ID = 2, TH_WORK_INTERVAL_FLAGS_RT_ALLOWED = 4 };
typedef uint32_t thread_work_interval_flags_t;

struct work_interval;
struct recount_track { int unused; };
struct recount_work_interval { struct recount_track *rwi_current_instance; };
static void recount_work_interval_init(struct recount_work_interval *r) { (void)r; }
static void recount_work_interval_deinit(struct recount_work_interval *r) { (void)r; }

struct thread_group { uint32_t tg_flags; uint64_t tg_id; int refs; char name[32]; };
struct perfcontrol_state { uint64_t opaque[8]; };
typedef struct perfcontrol_state *perfcontrol_state_t;
typedef int perfcontrol_class_t, perfcontrol_event;

struct cred { uid_t uid; bool entitled, denied; };
typedef struct cred *kauth_cred_t;
struct task { uint64_t uniqueid; int version, pid; bool app, clientInterval; struct cred cred; };
typedef struct task *task_t;
struct thread {
	struct task *task;
	uint64_t thread_id;
	struct work_interval *th_work_interval;
	uint32_t th_work_interval_flags;
	sched_mode_t sched_mode, saved_mode;
	struct { bool thrp_wi_driven; } requested_policy;
	struct thread_group *thread_group, *home;
	struct perfcontrol_state perfctl;
};
typedef struct thread *thread_t;
#define FIND_PERFCONTROL_STATE(th) (&(th)->perfctl)

static struct thread *running;
static thread_t current_thread(void) { return running; }
static task_t current_task(void) { return running->task; }
static uint64_t get_task_uniqueid(task_t t) { return t->uniqueid; }
static int get_task_version(task_t t) { return t->version; }
static int pid_from_task(task_t t) { return t->pid; }
static bool task_is_app(task_t t) { return t->app; }
static bool task_set_ca_client_wi(task_t t, bool on) { bool was = t->clientInterval; t->clientInterval = on; return !was; }
static void proc_selfname(char *name, int size) { snprintf(name, (size_t)size, "host"); }
static int proc_selfpid(void) { return running->task->pid; }
static int proc_get_effective_thread_policy(thread_t t, int policy) { (void)t; (void)policy; return 0; }
static void proc_set_thread_policy_ext(thread_t t, int a, int b, bool on, sched_mode_t m) { (void)a; (void)b; (void)m; t->requested_policy.thrp_wi_driven = on; }
static sched_mode_t sched_get_thread_mode_user(thread_t t) { return t->sched_mode; }
static int thread_get_urgency(thread_t t, uint64_t *a, uint64_t *b) { (void)t; *a = *b = 0; return 3; }
static void thread_rt_evaluate(thread_t t) { (void)t; }

static uint64_t nextGroup = 100;
static int liveGroups;
static struct thread_group *thread_group_retain(struct thread_group *tg) { ASSERT(tg->refs > 0); ++tg->refs; return tg; }
static void thread_group_release(struct thread_group *tg) { ASSERT(tg->refs > 0); if (--tg->refs == 0) { --liveGroups; free(tg); } }
static struct thread_group *thread_group_create_and_retain(uint32_t flags)
{
	struct thread_group *tg = calloc(1, sizeof(*tg));
	*tg = (struct thread_group){.tg_flags = flags, .tg_id = nextGroup++, .refs = 1};
	++liveGroups;
	return tg;
}
static void thread_group_set_name(struct thread_group *tg, const char *name) { snprintf(tg->name, sizeof(tg->name), "%s", name); }
static struct thread_group *thread_group_get_home_group(thread_t t) { return t->home; }
static struct thread_group *thread_group_get(thread_t t) { return t->thread_group; }
static uint64_t thread_group_get_id(struct thread_group *tg) { return tg->tg_id; }
static uint32_t thread_group_get_flags(struct thread_group *tg) { return tg->tg_flags; }
// 0104's thread_group_mark_ui_critical(): strict timers, and critical when the exclusive flags are the default (0). No lock here.
static void thread_group_mark_ui_critical(struct thread_group *tg)
{
	if (tg == NULL) return;
	uint32_t add = 0x400u;                                  // THREAD_GROUP_FLAGS_STRICT_TIMERS
	if ((tg->tg_flags & 0xffu) == 0u) add |= 0x4u;          // THREAD_GROUP_FLAGS_CRITICAL for a default group
	tg->tg_flags |= add;
}
static void *thread_group_get_machine_data(struct thread_group *tg) { return tg; }
static void thread_group_resync(boolean_t create) { (void)create; }
static void thread_set_work_interval_thread_group(thread_t t, struct thread_group *tg) { t->thread_group = tg ? tg : t->home; }

// A port names one kobject. Its table has one space per task, which the test does not tell apart: a name is the capability.
struct ipc_port { struct work_interval *kobject; int sends; };
typedef struct ipc_port *ipc_port_t;
#define IP_NULL ((ipc_port_t)0)
#define IP_VALID(p) ((p) != IP_NULL)
struct ipc_kobject_ops { bool iko_op_movable_send, iko_op_stable; void (*iko_op_no_senders)(ipc_port_t, mach_port_mscount_t); };
#define IPC_KOBJECT_DEFINE(type, ...) static const struct ipc_kobject_ops intervalPortOps = {__VA_ARGS__}
#define IKOT_WORK_INTERVAL 1
#define IPC_KOBJECT_ALLOC_MAKE_SEND 1
static struct ipc_port *names[64];
static mach_port_name_t nextName = 1;
#define current_space() 0
static kern_return_t ipc_port_translate_send(int space, mach_port_name_t name, ipc_port_t *port)
{
	(void)space;
	if (name >= nextName || !names[name]) return KERN_INVALID_NAME;
	*port = names[name];
	return KERN_SUCCESS;
}
#define ipc_kobject_get_stable(port, type) ((port)->kobject)
#define ip_mq_unlock(port) ((void)(port))
static ipc_port_t ipc_kobject_alloc_port(struct work_interval *wi, int type, int options)
{
	(void)type; (void)options;
	ipc_port_t port = calloc(1, sizeof(*port));
	*port = (struct ipc_port){wi, 1};
	return port;
}
static mach_port_name_t ipc_port_copyout_send(ipc_port_t port, int space)
{
	(void)space;
	ASSERT(nextName < 64);
	names[nextName] = port;
	return nextName++;
}
static struct work_interval *ipc_kobject_dealloc_port(ipc_port_t port, mach_port_mscount_t count, int type)
{
	(void)count; (void)type;
	struct work_interval *wi = port->kobject;
	free(port);
	return wi;
}

// User memory is host memory. A copy that touches the unmapped byte faults.
static const uint8_t *unmapped;
static bool faults(uint64_t at, size_t n) { return !at || (unmapped && (uintptr_t)unmapped - (uintptr_t)at < n); }
static int copyin(uint64_t from, void *to, size_t n) { if (faults(from, n)) return EFAULT; memcpy(to, (void *)(uintptr_t)from, n); return 0; }
static bool readOnly;
static int copyout(const void *from, uint64_t to, size_t n) { if (readOnly || faults(to, n)) return EFAULT; memcpy((void *)(uintptr_t)to, from, n); return 0; }
static int copyinstr(uint64_t from, void *to, size_t n, size_t *done)
{
	if (!from) return EFAULT;
	*done = strlen((char *)(uintptr_t)from) + 1;
	if (*done > n) return ENAMETOOLONG;
	memcpy(to, (void *)(uintptr_t)from, *done);
	return 0;
}

// The stand-in for macOS's Sandbox: it may refuse, or grant the privilege to the holder of the entitlement.
static kauth_cred_t kauth_cred_get(void) { return &running->task->cred; }
static uid_t kauth_cred_getuid(kauth_cred_t c) { return c->uid; }
#define PRIV_WORK_INTERVAL_OF(priv) ((priv) == PRIV_WORK_INTERVAL)

typedef void *proc_t;
struct work_interval_ctl_args { uint32_t operation; uint64_t work_interval_id; uint64_t arg; size_t len; };
