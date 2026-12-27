// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// Drives XNU's persona() with operation 10 as libsystem_kernel's kpersona_pidinfo_audit_token() does. The first part stands in for
// processes, locks and user memory; test-k27-persona-token.py puts the kernel's own sources at KERNEL_SOURCES.
#include <errno.h>
#include <mach/message.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <sys/queue.h>
#include <sys/types.h>

#undef MAXLOGNAME
#define MAXLOGNAME 255
#define assert(x) do { if (!(x)) { fprintf(stderr, "kernel assert, line %d: %s\n", __LINE__, #x); abort(); } } while (0)
#define panic(...) do { fprintf(stderr, __VA_ARGS__); abort(); } while (0)
#define PRIVATE 1
#define KERNEL 1
typedef struct { int count; } os_refcnt_t;
static void os_ref_retain_locked(os_refcnt_t *r) { assert(r->count > 0); ++r->count; }
static int os_ref_release_locked(os_refcnt_t *r) { assert(r->count > 0); return --r->count; }
typedef int lck_mtx_t;
static int locksHeld;
#define lck_mtx_lock(l) do { assert(!*(l)); *(l) = 1; ++locksHeld; } while (0)
#define lck_mtx_unlock(l) do { assert(*(l)); *(l) = 0; --locksHeld; } while (0)

struct persona;
struct proc { int pid, version, refs, lock; struct persona *p_persona; };
typedef struct proc *proc_t;
#define PROC_NULL ((proc_t)0)
#define proc_lock(p) lck_mtx_lock(&(p)->lock)
#define proc_unlock(p) lck_mtx_unlock(&(p)->lock)
static struct proc *table[3], *running;
static uid_t runningUid;
static void (*onRelease)(proc_t);
static proc_t current_proc(void) { return running; }
static int proc_getpid(proc_t p) { return p->pid; }
static int proc_pidversion(proc_t p) { return p->version; }
static proc_t proc_find(int pid)
{
	for (unsigned i = 0; i < 3; ++i) if (table[i] && table[i]->pid == pid) { ++table[i]->refs; return table[i]; }
	return PROC_NULL;
}
static void proc_rele(proc_t p) { assert(p->refs > 0); --p->refs; if (onRelease) onRelease(p); }
static pid_t get_audit_token_pid(const audit_token_t *t) { return (pid_t)t->val[5]; }
#define kauth_cred_get() runningUid
#define kauth_cred_issuser(uid) ((uid) == 0)
#define KAUTH_UID_NONE ((uid_t)-101)

static const uint8_t *unmapped;
static bool faults(uint64_t at, size_t n) { assert(!locksHeld); return !at || (unmapped && (uintptr_t)unmapped - (uintptr_t)at < n); }
static int copyin(uint64_t from, void *to, size_t n) { if (faults(from, n)) return EFAULT; memcpy(to, (void *)(uintptr_t)from, n); return 0; }
static int copyout(const void *from, uint64_t to, size_t n) { if (faults(to, n)) return EFAULT; memcpy((void *)(uintptr_t)to, from, n); return 0; }

// What the other persona operations need; none of them runs here.
#define IOCurrentTaskHasEntitlement(name) false
#define ZV_NAMEI 0
#define zalloc_flags(z, f) NULL
#define zfree(z, p) free(p)
#define Z_WAITOK 0
#define Z_ZERO 0
#define kalloc_type(t, n, f) ((t *)calloc(n, sizeof(t)))
#define kfree_type(t, n, p) ((void)(n), free(p))
#define copyinstr(...) EFAULT
#define copyoutstr(...) EFAULT
#define persona_alloc(...) NULL
#define persona_init_begin(p) EINVAL
#define persona_init_end(p, e) ((void)(e))
#define persona_lookup(id) NULL
#define persona_lookup_and_invalidate(id) NULL
#define persona_find_all(...) ESRCH
#define current_persona_get_id() PERSONA_ID_NONE
#define lock_personas() ((void)0)
#define unlock_personas() ((void)0)
#define os_atomic_dec_orig(p, m) ((*(p))--)
#define persona_zone 0
#define zfree_type(t, p) free(p)
static unsigned g_max_personas = 32, g_total_personas;
struct persona_args { uint32_t operation, flags; uint64_t info, id, idlen, path; };

KERNEL_SOURCES

static unsigned checks, failures;
#define CHECK(x) do { ++checks; if (!(x)) { ++failures; fprintf(stderr, "line %d: %s\n", __LINE__, #x); } } while (0)
enum { PIDINFO = 6, PIDINFO_AUDIT_TOKEN = 10, INFO_V1 = 344, INFO_V2 = 348 };   // libsystem's numbers

static int call(uint32_t op, void *info, void *id)
{
	size_t eight = 8;
	struct persona_args args = {op, 0, (uint64_t)(uintptr_t)info, (uint64_t)(uintptr_t)id, (uint64_t)(uintptr_t)&eight, 0};
	int32_t retval = 0;
	const int error = persona(running, &args, &retval);
	assert(!locksHeld);
	return error;
}
static audit_token_t token(const struct proc *p)
{
	audit_token_t t;
	memset(&t, 0x5a, sizeof(t));             // the other words are not the kernel's business here
	t.val[5] = (unsigned)p->pid;
	t.val[7] = (unsigned)p->version;
	return t;
}
static struct persona *newPersona(uid_t id, const char *login)
{
	struct persona *p = calloc(1, sizeof(*p));
	p->pna_refcount.count = 1;
	p->pna_valid = 0;                          // off the global list
	p->pna_id = id; p->pna_type = PERSONA_MANAGED; p->pna_uid = 501;
	snprintf(p->pna_login, sizeof(p->pna_login), "%s", login);
	return p;
}
static uint8_t user[INFO_V2 + 8], expected[INFO_V2 + 8];
static void fresh(uint8_t *b, uint32_t version) { memset(b, 0xc3, sizeof(user)); memcpy(b, &version, 4); }
static void exits(proc_t p) { onRelease = NULL; persona_put(p->p_persona); p->p_persona = NULL; }

int main(void)
{
	struct persona *mine = newPersona(1001, "tester"), *theirs = newPersona(1002, "other");
	struct proc self = {.pid = 300, .version = 7, .p_persona = mine}, other = {.pid = 301, .version = 9, .p_persona = theirs};
	struct proc bare = {.pid = 302, .version = 4};
	table[0] = &self; table[1] = &other; table[2] = &bare;
	running = &self;
	runningUid = 501;

	// Itself, in both layouts, and the same answer as the PID operation gives.
	audit_token_t t = token(&self);
	for (uint32_t version = 1; version <= 2; ++version) {
		const size_t size = version == 1 ? INFO_V1 : INFO_V2;
		fresh(user, version);
		CHECK(call(PIDINFO_AUDIT_TOKEN, user, &t) == 0);
		uint32_t word[3];
		memcpy(word, user, sizeof(word));
		CHECK(word[0] == version && word[1] == 1001 && word[2] == PERSONA_MANAGED && !strcmp((char *)user + 88, "tester"));
		fresh(expected, version);
		CHECK(call(PIDINFO, expected, &self.pid) == 0 && !memcmp(user, expected, sizeof(user)));
		CHECK(user[size] == 0xc3);
	}

	// Another process: not for its neighbour, but for root.
	t = token(&other);
	fresh(user, 2);
	memcpy(expected, user, sizeof(user));
	CHECK(call(PIDINFO_AUDIT_TOKEN, user, &t) == EPERM && !memcmp(user, expected, sizeof(user)));
	runningUid = 0;
	CHECK(call(PIDINFO_AUDIT_TOKEN, user, &t) == 0 && !strcmp((char *)user + 88, "other"));

	// A token outlives its process: the PID has a new owner, or none.
	++other.version;
	fresh(user, 2);
	CHECK(call(PIDINFO_AUDIT_TOKEN, user, &t) == ESRCH && !memcmp(user, expected, sizeof(user)));
	table[1] = NULL;
	CHECK(call(PIDINFO_AUDIT_TOKEN, user, &t) == ESRCH);
	table[1] = &other;
	t = token(&bare);
	CHECK(call(PIDINFO_AUDIT_TOKEN, user, &t) == ESRCH);     // no persona
	t.val[5] = 0;
	CHECK(call(PIDINFO_AUDIT_TOKEN, user, &t) == ESRCH);

	// User memory and versions.
	t = token(&self);
	CHECK(call(PIDINFO_AUDIT_TOKEN, user, NULL) == EFAULT && call(PIDINFO_AUDIT_TOKEN, NULL, &t) == EFAULT);
	unmapped = (uint8_t *)&t + 28;
	CHECK(call(PIDINFO_AUDIT_TOKEN, user, &t) == EFAULT);
	unmapped = user + 200;
	CHECK(call(PIDINFO_AUDIT_TOKEN, user, &t) == EFAULT);
	unmapped = NULL;
	fresh(user, 3);
	CHECK(call(PIDINFO_AUDIT_TOKEN, user, &t) == EINVAL);
	CHECK(call(11, user, &t) == ENOSYS && call(0, user, &t) == ENOSYS);
	CHECK(self.refs == 0 && other.refs == 0 && bare.refs == 0);
	CHECK(mine->pna_refcount.count == 1 && theirs->pna_refcount.count == 1);

	// The process drops the last other reference to its persona while the call is under way.
	t = token(&other);
	fresh(user, 2);
	onRelease = exits;
	CHECK(call(PIDINFO_AUDIT_TOKEN, user, &t) == 0 && !strcmp((char *)user + 88, "other") && !other.p_persona && other.refs == 0);
	if (other.p_persona) exits(&other);
	persona_put(mine);
	printf("persona by audit token: %u checks, %u failures\n", checks, failures);
	return failures != 0;
}
