/* SPDX-License-Identifier: GPL-2.0-or-later */
#define CONFIG_MACF 1
#define PRIV_WORK_INTERVAL 1
#define PRIVCHECK_DEFAULT_UNPRIVILEGED_FLAG 1
#define EPERM 1
#define ENOMEM 12
#define EALREADY 37
#define KERN_SUCCESS 0
#define KERN_FAILURE 1
#define KERN_RESOURCE_SHORTAGE 2
#define MACH_PORT_NULL 0
typedef int kauth_cred_t, kern_return_t, task_t, mach_port_name_t;
struct work_interval_create_params { unsigned wicp_id, wicp_port, wicp_create_flags; };
struct kern_work_interval_create_args { unsigned wica_id, wica_port, wica_create_flags; };
static struct work_interval interval;
static struct thread caller;
static uint64_t unique_work_interval_id;
static unsigned releases;
static bool allow;
static int join_status;
#define current_task() 1
#define current_thread() (&caller)
#define task_is_app(t) (t)
#define task_set_ca_client_wi(t,v) (v)
#define kauth_cred_get() 1
#define mac_priv_check(c,p) ((void)(p), 0)
#define mac_priv_grant(c,p) (!allow)
#define kauth_cred_getuid(c) (c)
#define native_wi_note(...) ((void)0)
#define kalloc_type(...) (&interval)
#define os_atomic_inc(p,m) (++*(p))
#define os_ref_init(...) ((void)0)
#define work_interval_telemetry_data_enabled(w) false
#define recount_work_interval_init(...) ((void)0)
#define recount_work_interval_deinit(...) ((void)0)
#define pid_from_task(t) (t)
#define get_task_uniqueid(t) (t)
#define get_task_version(t) 1
#define thread_group_get_id(t) 1ULL
#define ipc_kobject_alloc_port(...) 1
#define ipc_port_copyout_send(p,s) (p)
#define MACH_PORT_VALID(n) (n)
#define thread_set_work_interval_explicit_join(t,w) join_status
#define work_interval_release(w,l) work_interval_deallocate(w)
#define thread_group_release(t) (++releases)
#define kfree_type(...) ((void)0)
#define KDBG_RELEASE(...) ((void)0)
