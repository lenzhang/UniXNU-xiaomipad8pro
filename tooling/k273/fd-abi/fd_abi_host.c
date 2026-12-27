// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026, Leo Zhang. All rights reserved.
//
// Host model of the Darwin 26 descriptor and at-system-call ABI. test-fd-abi.py extracts the kernel's own functions
// (descriptor table, dup, fcntl, fork, exec, guards, pipe, kqueue, fchflagsat, fsctl, fsctlat, the arm64 return path) and the
// generated system call table from a staged XNU into kernel_types.h and kernel_code.h. This file supplies what they stand on:
// locks, zones, vnodes, a small file tree with namei's documented rules, and libsystem_kernel's side of a call.
#include <errno.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/queue.h>
#include <sys/types.h>

#ifndef ENOTCAPABLE
#define ENOTCAPABLE 107
#endif
#ifndef ERESTART
#define ERESTART (-1)
#define EJUSTRETURN (-2)
#endif

// The kernel's names, kept apart from this process's libc.
#define pipe k_pipe
#define pipe2 k_pipe2
#define dup2 k_dup2
#define kqueue k_kqueue
#define fsctl k_fsctl
#define fchflagsat k_fchflagsat
#undef assert
#undef MIN
#undef __unused
#undef __pure2
#undef __options_decl
#undef CAST_USER_ADDR_T
#undef roundup
#undef __improbable
#define MIN(a, b) ((a) < (b) ? (a) : (b))

static jmp_buf failed;
static const char *scenario;

static _Noreturn void fail(const char *format, ...)
{
	va_list ap;
	va_start(ap, format);
	printf("FAIL %s: ", scenario);
	vprintf(format, ap);
	printf("\n");
	va_end(ap);
	longjmp(failed, 1);
}
#define panic(...) fail("kernel panic: " __VA_ARGS__)
#define assert(e) ((e) ? (void)0 : fail("kernel assertion: %s", #e))
#define CHECK(e) ((e) ? (void)0 : fail("line %d: %s", __LINE__, #e))
#define EXPECT(got, want) do { long long g_ = (long long)(got), w_ = (long long)(want); \
	if (g_ != w_) fail("line %d: %s is %lld, expected %lld", __LINE__, #got, g_, w_); } while (0)

// ---- kernel environment ----
#define CONFIG_REQUIRES_U32_MUNGING 1
#define DIAGNOSTIC 1
#define __unused __attribute__((unused))
#define __private_extern__
#define __improbable(x) (x)
#define OS_ALWAYS_INLINE
#define XNU_PTRAUTH_SIGNED_PTR(x)
#define __unsafe_indexable
#define __pure2
#define __CCT_DECLARE_CONSTRAINED_PTR_TYPES(...)
#define __options_decl(name, type, ...) typedef type name; enum __VA_ARGS__
#define AUDIT_ARG(...) ((void)0)
#define AUDIT_SYSCLOSE(...) ((void)0)
#define unix_syscall_return_kprintf(...) ((void)0)
#define CAST_DOWN_EXPLICIT(t, v) ((t)(v))
#define CAST_USER_ADDR_T(v) ((user_addr_t)(v))
#define os_refgrp_decl_extern(g)
#define NOCRED ((kauth_cred_t)0)

typedef uint64_t user_addr_t, user_ulong_t, syscall_arg_t, guardid_t;
typedef int64_t user_long_t;
typedef int boolean_t;
typedef struct proc *proc_t;
typedef struct vnode *vnode_t;
typedef struct ucred *kauth_cred_t;
typedef struct posix_cred *posix_cred_t;
typedef struct thread *thread_t;
typedef struct uthread *uthread_t;
typedef struct vfs_context { thread_t vc_thread; kauth_cred_t vc_ucred; } *vfs_context_t;
typedef struct { int count; } os_refcnt_t;
typedef int os_ref_atomic_t;
typedef int lck_mtx_t, lck_rw_t;
struct uio; struct knote; struct kevent_qos_s; struct klist; struct kqwllist; struct kqworkq; struct select_set;
struct fd_vn_data;
struct ucred { int refs; };
// sys_fcntl_nocancel's locals for the commands the model leaves out
struct flock { int x; };
struct flocktimeout { int x; };
struct user32_flocktimeout { int x; };
typedef int64_t daddr64_t;
typedef int cs_blob_add_flags_t;
#define TRUE 1
#define NULLVP ((vnode_t)0)
#define kfree_type(type, n, ptr) free(ptr)
#define kalloc_type(type, n, flags) ((type *)calloc((size_t)(n), sizeof(type)))
#define kalloc_data(size, flags) calloc(1, (size_t)(size))
#define kfree_data(ptr, size) free(ptr)
#define roundup(x, y) ((((x) + (y) - 1) / (y)) * (y))

#include "kernel_types.h"

struct proc { struct filedesc p_fd; int p_ladvflag, limit, locked; };
struct uthread { uint64_t uu_arg[8]; int uu_rval[2]; void *uu_kqr_bound; };
struct thread { struct uthread uthread; };
typedef struct { uint64_t x[29]; uint32_t cpsr; } arm_saved_state64_t;
typedef struct { arm_saved_state64_t ss64; } arm_saved_state_t;
typedef int sy_call_t(struct proc *, void *, int *);
typedef void sy_munge_t(void *);
struct sysent { sy_call_t *sy_call; sy_munge_t *sy_arg_munge32; int32_t sy_return_type; int16_t sy_narg; uint16_t sy_arg_bytes; };
enum { _SYSCALL_RET_NONE, _SYSCALL_RET_INT_T, _SYSCALL_RET_UINT_T, _SYSCALL_RET_OFF_T, _SYSCALL_RET_ADDR_T,
	_SYSCALL_RET_SIZE_T, _SYSCALL_RET_SSIZE_T, _SYSCALL_RET_UINT64_T };
#define PSR64_CF 0x20000000u
#define P_LADVLOCK 1
#define POSIX_SPAWN_CLOEXEC_DEFAULT 0x4000
#define is_saved_state64(r) ((r) != NULL)
#define saved_state64(r) (&(r)->ss64)
#define add_user_saved_state_pc(r, n) ((void)(r))

static struct ucred cred = { 1 };
static struct thread this_thread;
static struct proc parent, child;
static struct vfs_context context = { &this_thread, &cred };
int maxfiles = 1000, nfiles, fdexpand;
static int live_fps, live_guards, live_fgs, live_pipes, live_kqueues, guard_exceptions, last_guard_flavor;

#define current_thread() (&this_thread)
#define current_proc() (&parent)
#define get_bsdthread_info(t) (&(t)->uthread)
#define get_bsdthreadtask_info(t) (&parent)
#define vfs_context_current() (&context)
#define current_cached_proc_cred(p) (&cred)
#define kauth_cred_ref(c) ((void)(c)->refs++)
#define proc_is64bit(p) 1
#define proc_limitgetcur_nofile(p) ((p)->limit)
#define proc_disallow_rw_for_o_evtonly(p) 0
#define tablefull(x) ((void)0)
#define LCK_MTX_ASSERT_OWNED 1
#define proc_fdlock_assert(p, how) assert((p)->locked)
#define wakeup(x) ((void)(x))
#define msleep(...) fail("the model never waits for a descriptor")
#define lck_mtx_init(...) ((void)0)
static void proc_fdlock(proc_t p) { if (p->locked) fail("descriptor lock taken twice"); p->locked = 1; }
#define proc_fdlock_spin proc_fdlock
static void proc_fdunlock(proc_t p) { if (!p->locked) fail("descriptor lock dropped twice"); p->locked = 0; }

#define os_ref_init(r, g) ((void)((r)->count = 1))
#define os_ref_retain_locked(r) ((void)(r)->count++)
#define os_ref_release_locked(r) (--(r)->count)
#define os_ref_release_live(r) ((void)(--(r)->count, assert((r)->count > 0)))
#define os_ref_release_last(r) ((void)(--(r)->count, assert((r)->count == 0)))
#define os_ref_init_raw(r, g) ((void)(*(r) = 1))
#define os_ref_retain_raw(r, g) ((void)++*(r))
#define os_atomic_inc(p, o) (++*(p))
#define os_atomic_or(p, v, o) (*(p) |= (v))
#define zone_id_require(...) ((void)0)
#define zalloc_id(id, flags) (live_fps++, calloc(1, sizeof(struct fileproc)))
#define zfree_id(id, p) (live_fps--, free(p))
#define fp_guard_zone live_guards
#define fg_zone live_fgs
#define ZONE_SIZE(z) (&(z) == &live_guards ? sizeof(struct fileproc_guard) : sizeof(struct fileglob))
#define zalloc_flags(z, flags) ((z)++, calloc(1, ZONE_SIZE(z)))
#define zfree(z, p) ((z)--, free(p))

static void *user_fault;                     // an address copyin and copyout refuse
static int copyin(user_addr_t from, void *to, size_t n)
{
	if (!from || (void *)from == (void *)&user_fault) return EFAULT;
	memcpy(to, (void *)from, n);
	return 0;
}
static int copyout(const void *from, user_addr_t to, size_t n)
{
	if (!to || (void *)to == (void *)&user_fault) return EFAULT;
	memcpy((void *)to, from, n);
	return 0;
}

// ---- vnodes and the file tree ----
struct vnode { const char *name; vnode_t up; char kind; int links; const char *target; int iocount, usecount; };
static struct vnode root = { "", &root, 'd', 1, NULL, 0, 0 },
	top = { "top", &root, 'd', 1, NULL, 0, 0 },
	outside = { "outside", &top, 'f', 1, NULL, 0, 0 },
	sub = { "sub", &top, 'd', 1, NULL, 0, 0 },
	file = { "file", &sub, 'f', 1, NULL, 0, 0 },
	hard = { "hard", &sub, 'f', 2, NULL, 0, 0 },
	deep = { "deep", &sub, 'd', 1, NULL, 0, 0 },
	inner = { "inner", &sub, 'l', 1, "deep/../file", 0, 0 },
	escape = { "escape", &sub, 'l', 1, "../outside", 0, 0 },
	absolute = { "absolute", &sub, 'l', 1, "/top/outside", 0, 0 };
static struct vnode *const tree[] = { &root, &top, &outside, &sub, &file, &hard, &deep, &inner, &escape, &absolute };
#define TREE (sizeof tree / sizeof *tree)
static int vnode_getwithref(vnode_t vp) { vp->iocount++; return 0; }
static int vnode_put(vnode_t vp) { if (vp->iocount-- <= 0) fail("vnode_put without a reference on %s", vp->name); return 0; }
static int vnode_ref(vnode_t vp) { vp->usecount++; return 0; }
static void vnode_rele(vnode_t vp) { if (vp->usecount-- <= 0) fail("vnode_rele without a use on %s", vp->name); }

static int close_vnode(struct fileglob *fg, vfs_context_t ctx) { (void)ctx; vnode_rele((vnode_t)fg->fg_data); return 0; }
struct pipe { struct pipe *pipe_peer; int open; };
static void pipeclose(struct pipe *cpipe) { cpipe->open = 0; live_pipes--; free(cpipe); }
static int close_pipe(struct fileglob *fg, vfs_context_t ctx) { (void)ctx; pipeclose((struct pipe *)fg->fg_data); return 0; }
struct kqueue { int x; };
static int close_kqueue(struct fileglob *fg, vfs_context_t ctx) { (void)ctx; live_kqueues--; free((void *)fg->fg_data); return 0; }
static const struct fileops vnops = { .fo_type = DTYPE_VNODE, .fo_close = close_vnode },
	pipeops = { .fo_type = DTYPE_PIPE, .fo_close = close_pipe },
	kqueueops = { .fo_type = DTYPE_KQUEUE, .fo_close = close_kqueue }, uninitops;
static int pipe_error;
static int pipepair_alloc(struct pipe **a, struct pipe **b)
{
	if (pipe_error) return pipe_error;
	*a = calloc(1, sizeof **a);
	*b = calloc(1, sizeof **b);
	live_pipes += 2;
	return 0;
}
static struct kqueue *kqueue_alloc(proc_t p) { (void)p; live_kqueues++; return calloc(1, sizeof(struct kqueue)); }

#define f_flag fp_glob->fg_flag
#define f_ops fp_glob->fg_ops
#define f_type fp_glob->fg_ops->fo_type
#define f_cred fp_glob->fg_cred
#define f_lflags fp_glob->fg_lflags
#define fp_set_data(fp, d) ((void)((fp)->fp_glob->fg_data = (uintptr_t)(d)))
#define fp_get_data(fp) ((void *)(fp)->fp_glob->fg_data)
#define fg_get_data(fg) ((void *)(fg)->fg_data)
typedef void (*fp_initfn_t)(struct fileproc *, void *);
#define FD_DUP2RESV 1
#define falloc(p, rfp, rfd) falloc_withinit(p, current_cached_proc_cred(p), vfs_context_current(), rfp, rfd, NULL, NULL)

static void fg_free(struct fileglob *fg) { nfiles--; fg->fg_cred->refs--; zfree(fg_zone, fg); }
static int fg_drop(proc_t p, struct fileglob *fg)
{
	(void)p;
	if (--fg->fg_count) return 0;
	int error = fg->fg_ops->fo_close(fg, &context);
	fg_free(fg);
	return error;
}
static void fileproc_drain(proc_t p, struct fileproc *fp) { (void)p; assert(fp->fp_iocount.count == 1); }
static void fg_transfer_filelocks(proc_t p, struct fileglob *fg, thread_t t) { (void)t; CHECK(p != current_proc() && fg); }
#define ENTR_SHOULDTRACE 0
#define KERNEL_ENERGYTRACE(...) ((void)0)
#define kauth_authorize_fileop_has_listeners() 0
#define kauth_authorize_fileop(...) ((void)0)
#define KAUTH_FILEOP_CLOSE 0
#define KAUTH_FILEOP_CLOSE_MODIFIED 0
#define _aio_close(p, fd) ((void)0)
#define knote_fdclose(p, fd) ((void)0)
#define knotes_dealloc(p) ((void)(p))
#define kqueue_threadreq_unbind(p, k) ((void)(k))
#define kqworkq_dealloc(k) ((void)(k))
enum { kGUARD_EXC_CLOSE = 1, kGUARD_EXC_DUP = 2, kGUARD_EXC_NOCLOEXEC = 4 };
typedef uint64_t mach_exception_code_t, mach_exception_subcode_t;
#define EXC_GUARD_ENCODE_TYPE(code, t) ((void)((code) |= (uint64_t)(t) << 61))
#define EXC_GUARD_ENCODE_FLAVOR(code, f) ((void)((code) |= (uint64_t)(f) << 32))
#define EXC_GUARD_ENCODE_TARGET(code, t) ((void)((code) |= (uint32_t)(t)))
static void thread_guard_violation(thread_t t, uint64_t code, uint64_t subcode, int fatal)
{
	(void)t; (void)fatal; (void)subcode;
	guard_exceptions++;
	last_guard_flavor = (int)(code >> 32) & 0xff;
}
#define __pthread_testcancel(x) ((void)0)

// ---- namei: the rules of bsd/vfs/vfs_lookup.c over the tree above ----
enum { LOOKUP = 0, FOLLOW = 1, NOFOLLOW = 0, WANTPARENT = 2, AUDITVNPATH1 = 4, CN_FIRMLINK_NOFOLLOW = 8, NOCACHE = 16, USEDVP = 32 };
enum { OP_SETATTR = 1, OP_FSCTL, UIO_USERSPACE = 0 };
struct nameidata {
	int ni_flag, ni_atfd, op, segflg, done;
	user_addr_t path;
	vnode_t ni_vp, ni_dvp;
	struct { uint32_t cn_flags; } ni_cnd;
};
#define NDINIT(nd, op_, pop, flags, seg, path_, ctx) \
	(*(nd) = (struct nameidata){ .op = (pop), .segflg = (seg), .path = (path_), .ni_cnd = { (uint32_t)(flags) } })
static int lookups, open_lookups;
static int fp_lookup(proc_t p, int fd, struct fileproc **resultfp, int locked);
static int fp_drop(proc_t p, int fd, struct fileproc *fp, int locked);
static int walk(struct nameidata *nd, vnode_t start, vnode_t dir, const char *path, bool follow, vnode_t *vpp, int depth)
{
	bool beneath = nd->ni_flag & NAMEI_RESOLVE_BENEATH;
	if (depth > 8) return ELOOP;
	if (*path == '/') {
		if (beneath) return ENOTCAPABLE;
		dir = &root;
		while (*path == '/') path++;
	}
	vnode_t vp = dir;
	while (*path) {
		size_t n = strcspn(path, "/");
		const char *next = path + n + strspn(path + n, "/");
		if (vp->kind != 'd') return ENOTDIR;
		dir = vp;
		if (n == 2 && !memcmp(path, "..", 2)) {
			if (beneath && dir == start) return ENOTCAPABLE;
			vp = dir->up;
		} else if (!(n == 1 && *path == '.')) {
			size_t i = 0;
			while (i < TREE && !(tree[i] != &root && tree[i]->up == dir && strlen(tree[i]->name) == n &&
			    !memcmp(tree[i]->name, path, n))) i++;
			if (i == TREE) return ENOENT;
			vp = tree[i];
			if (vp->kind == 'l') {
				if (nd->ni_flag & NAMEI_NOFOLLOW_ANY) return ELOOP;
				if (*next || follow) {
					int error = walk(nd, start, dir, vp->target, true, &vp, depth + 1);
					if (error) return error;
				}
			}
		}
		path = next;
	}
	*vpp = vp;
	return 0;
}
static int namei(struct nameidata *nd)
{
	vnode_t start = parent.p_fd.fd_cdir;
	CHECK(nd->segflg == UIO_USERSPACE);
	lookups++;
	if (nd->ni_flag & NAMEI_ATFD) {
		struct fileproc *fp;
		int error = fp_lookup(&parent, nd->ni_atfd, &fp, 0);
		if (error) return error;
		start = FILEGLOB_DTYPE(fp->fp_glob) == DTYPE_VNODE ? (vnode_t)fp_get_data(fp) : NULL;
		fp_drop(&parent, nd->ni_atfd, fp, 0);
		if (!start || (start->kind != 'd' && *(const char *)nd->path != '/')) return ENOTDIR;
	}
	vnode_t vp;
	int error = walk(nd, start, start, (const char *)nd->path, nd->ni_cnd.cn_flags & FOLLOW, &vp, 0);
	if (error) return error;
	if ((nd->ni_flag & NAMEI_UNIQUE) && vp->kind != 'd' && vp->links > 1) return ENOTCAPABLE;
	vnode_getwithref(nd->ni_vp = vp);
	if (nd->ni_cnd.cn_flags & WANTPARENT) vnode_getwithref(nd->ni_dvp = vp->up);
	open_lookups++;
	return 0;
}
static void nameidone(struct nameidata *nd) { CHECK(!nd->done && nd->ni_vp); nd->done = 1; open_lookups--; }
static int lease_breaks;
#define vnode_breakdirlease(vp, need, flags) ((void)(vp), (void)lease_breaks++)

static struct { int calls, flags, error; vnode_t vp; u_long cmd; user_addr_t data; u_int options; } fs;
static int chflags1(vnode_t vp, int flags, vfs_context_t ctx)
{
	(void)ctx;
	fs.calls++; fs.vp = vp; fs.flags = flags;
	vnode_put(vp);
	return fs.error;
}
static int fsctl_internal(proc_t p, vnode_t *vpp, u_long cmd, user_addr_t data, u_long options, vfs_context_t ctx)
{
	(void)ctx;
	CHECK(p == &parent && (*vpp)->iocount > 0);
	fs.calls++; fs.vp = *vpp; fs.cmd = cmd; fs.data = data; fs.options = (u_int)options;
	return fs.error;
}
enum { FSIOC_FD_ONLY_OPEN_ONCE = 0x7001, FSIOC_FIRMLINK_CTL = 0x7002 };

#include "kernel_code.h"

// ---- libsystem_kernel's side ----
static const struct sysent *entry(int number)
{
	if (number < 0 || (size_t)number >= sizeof table / sizeof *table || !table[number].sy_call) fail("system call %d has no entry", number);
	return &table[number];
}
static arm_saved_state_t regs;
static int k_errno;
#define ARGS(...) (uint64_t[6]){ __VA_ARGS__ }
// The trap: arguments in x0..., the handler from the generated table, both result registers through the kernel's return path.
static long trap(int number, const uint64_t args[6])
{
	const struct sysent *callp = entry(number);
	uthread_t ut = &this_thread.uthread;
	memset(ut->uu_arg, 0xa5, sizeof ut->uu_arg);
	memcpy(ut->uu_arg, args, (size_t)callp->sy_narg * sizeof *args);
	ut->uu_rval[0] = ut->uu_rval[1] = 0;
	regs.ss64.cpsr = 0;
	int error = callp->sy_call(&parent, ut->uu_arg, ut->uu_rval);
	if (parent.locked) fail("system call %d returned with the descriptor lock held", number);
	arm_prepare_u64_syscall_return(callp, &regs, ut, error);
	k_errno = 0;
	if (regs.ss64.cpsr & PSR64_CF) {
		k_errno = (int)regs.ss64.x[0];
		return -1;
	}
	return (int)regs.ss64.x[0];
}
// pipe and pipe2 stash fildes and store w0 and w1 there on success (libsyscall/custom/__pipe.s; 27.3's pipe2 does the same).
static int u_pair(int number, int fds[2], int flags)
{
	if (trap(number, ARGS((uint64_t)(uintptr_t)fds, (uint64_t)flags)) < 0) return -1;
	fds[0] = (int)regs.ss64.x[0];
	fds[1] = (int)regs.ss64.x[1];
	return 0;
}
#define u_pipe(fds) u_pair(42, fds, 0)
#define u_pipe2(fds, flags) u_pair(148, fds, flags)
#define u_dup(fd) (int)trap(41, ARGS((uint64_t)(fd)))
#define u_dup2(a, b) (int)trap(90, ARGS((uint64_t)(a), (uint64_t)(b)))
#define u_dup3(a, b, f) (int)trap(149, ARGS((uint64_t)(a), (uint64_t)(b), (uint64_t)(f)))
#define u_fcntl(fd, cmd, arg) (int)trap(406, ARGS((uint64_t)(fd), (uint64_t)(cmd), (uint64_t)(arg)))
#define u_kqueue() (int)trap(362, ARGS(0))
#define u_fchflagsat(fd, path, flags, flag) \
	(int)trap(214, ARGS((uint64_t)(int64_t)(fd), (uint64_t)(uintptr_t)(path), (uint64_t)(flags), (uint64_t)(flag)))
#define u_fsctl(path, cmd, data, options) \
	(int)trap(242, ARGS((uint64_t)(uintptr_t)(path), (uint64_t)(cmd), (uint64_t)(data), (uint64_t)(options)))
#define u_fsctlat(fd, path, cmd, data, options) \
	(int)trap(249, ARGS((uint64_t)(int64_t)(fd), (uint64_t)(uintptr_t)(path), (uint64_t)(cmd), (uint64_t)(data), (uint64_t)(options)))
#define FAILS(call, code) do { EXPECT(call, -1); EXPECT(k_errno, code); } while (0)
enum { DUPFD_CLOFORK = 115 };                // the number libsystem and callers of 27.3 pass

static struct fileproc *fp_of(proc_t p, int fd)
{
	return fd >= 0 && fd < p->p_fd.fd_nfiles && !(p->p_fd.fd_ofileflags[fd] & UF_RESERVED) ? p->p_fd.fd_ofiles[fd] : NULL;
}
static int fd_flags(int fd) { struct fileproc *fp = fp_of(&parent, fd); CHECK(fp); return fp->fp_flags & (FP_CLOEXEC | FP_CLOFORK); }
static int open_descriptors(proc_t p)
{
	int n = 0;
	for (int i = 0; i < p->p_fd.fd_nfiles; i++) {
		n += p->p_fd.fd_ofiles[i] != NULL;
		if (p->p_fd.fd_ofileflags[i] & UF_RESERVED) fail("descriptor %d left reserved", i);
	}
	return n;
}
// open(2) as open1() does it for the descriptor: its allocation and its own flag statements, then the vnode.
static int u_open(vnode_t vp, int flags, uint16_t attrs)
{
	struct fileproc *fp;
	int fd;
	struct gfp_crarg guard = { 0x1234, attrs };
	EXPECT(falloc_withinit(&parent, &cred, &context, &fp, &fd, attrs ? guarded_fileproc_init : NULL, &guard), 0);
	open1_descriptor_flags(fp, attrs ? flags | O_CLOFORK : flags);
	fp->fp_glob->fg_flag = FREAD;
	fp->fp_glob->fg_ops = &vnops;
	vnode_ref(vp);
	fp_set_data(fp, vp);
	proc_fdlock(&parent);
	procfdtbl_releasefd(&parent, fd, NULL);
	fp_drop(&parent, fd, fp, 1);
	proc_fdunlock(&parent);
	return fd;
}
static void close_all(proc_t p)
{
	for (int i = 0; i < p->p_fd.fd_nfiles; i++) {
		if (p->p_fd.fd_ofiles[i]) {
			proc_fdlock(p);
			fp_close_and_unlock(p, &cred, i, p->p_fd.fd_ofiles[i], 0);
		}
	}
}
static void free_table(proc_t p)
{
	free(p->p_fd.fd_ofiles);
	free(p->p_fd.fd_ofileflags);
	if (p->p_fd.fd_cdir) vnode_rele(p->p_fd.fd_cdir);
	memset(p, 0, sizeof *p);
}
// Which descriptors a child sees: after fork(2), or after the new image is loaded (exec copies the table, then closes).
static uint64_t inherited(bool exec)
{
	uint64_t seen = 0;
	memset(&child, 0, sizeof child);
	child.limit = parent.limit;
	EXPECT(fdt_fork(&child.p_fd, &parent, NULL, exec), 0);
	if (exec) fdt_exec(&child, &cred, 0, &this_thread, true);
	open_descriptors(&child);
	for (int i = 0; i < child.p_fd.fd_nfiles && i < 64; i++) {
		if (child.p_fd.fd_ofiles[i]) {
			seen |= 1ull << i;
			EXPECT(child.p_fd.fd_ofiles[i]->fp_glob == parent.p_fd.fd_ofiles[i]->fp_glob, 1);
		}
	}
	close_all(&child);
	free_table(&child);
	return seen;
}
#define AFTER_FORK(fd) (int)(inherited(false) >> (fd) & 1)
#define AFTER_EXEC(fd) (int)(inherited(true) >> (fd) & 1)

// ---- scenarios ----
static void pipe2_returns_both_ends(void)
{
	int fds[2] = { -7, -7 };
	EXPECT(u_pipe2(fds, O_CLOEXEC | O_CLOFORK | O_NONBLOCK), 0);
	EXPECT(open_descriptors(&parent), 2);
	CHECK(fds[0] != fds[1] && fp_of(&parent, fds[0]) && fp_of(&parent, fds[1]));
	struct fileproc *r = fp_of(&parent, fds[0]), *w = fp_of(&parent, fds[1]);
	EXPECT(r->f_flag & (FREAD | FWRITE), FREAD);
	EXPECT(w->f_flag & (FREAD | FWRITE), FWRITE);
	CHECK(((struct pipe *)fp_get_data(r))->pipe_peer == fp_get_data(w) && ((struct pipe *)fp_get_data(w))->pipe_peer == fp_get_data(r));
	for (int i = 0; i < 2; i++) {
		EXPECT(fd_flags(fds[i]), FP_CLOEXEC | FP_CLOFORK);
		CHECK(u_fcntl(fds[i], F_GETFL, 0) & O_NONBLOCK);
	}
	EXPECT(inherited(false) | inherited(true), 0);
}
static void pipe2_flags_one_at_a_time(void)
{
	int exec[2], fork[2], plain[2];
	EXPECT(u_pipe2(exec, O_CLOEXEC), 0);
	EXPECT(u_pipe2(fork, O_CLOFORK), 0);
	EXPECT(u_pipe2(plain, 0), 0);
	for (int i = 0; i < 2; i++) {
		EXPECT(fd_flags(exec[i]), FP_CLOEXEC);
		EXPECT(fd_flags(fork[i]), FP_CLOFORK);
		EXPECT(fd_flags(plain[i]), 0);
		CHECK(!(u_fcntl(plain[i], F_GETFL, 0) & O_NONBLOCK));
		EXPECT(AFTER_FORK(exec[i]), 1); EXPECT(AFTER_EXEC(exec[i]), 0);
		EXPECT(AFTER_FORK(fork[i]), 0); EXPECT(AFTER_EXEC(fork[i]), 1);
		EXPECT(AFTER_FORK(plain[i]), 1); EXPECT(AFTER_EXEC(plain[i]), 1);
	}
}
static void pipe2_failures(void)
{
	int fds[2] = { -7, -7 };
	FAILS(u_pipe2(fds, 0x40000000), EINVAL);
	FAILS(u_pipe2(fds, O_CLOEXEC | O_APPEND), EINVAL);
	pipe_error = ENOMEM;
	FAILS(u_pipe2(fds, 0), ENOMEM);
	pipe_error = 0;
	parent.limit = 1;                        // the read end fits, the write end does not
	FAILS(u_pipe2(fds, O_CLOFORK), EMFILE);
	EXPECT(live_pipes, 0);
	parent.limit = 0;
	FAILS(u_pipe2(fds, 0), EMFILE);
	EXPECT(fds[0], -7);
	EXPECT(fds[1], -7);
	EXPECT(open_descriptors(&parent), 0);
}
static void pipe_is_unchanged(void)
{
	int fds[2] = { -7, -7 };
	EXPECT(u_pipe(fds), 0);
	for (int i = 0; i < 2; i++) {
		CHECK(fp_of(&parent, fds[i]));
		EXPECT(fd_flags(fds[i]), 0);
		EXPECT(AFTER_FORK(fds[i]) & AFTER_EXEC(fds[i]), 1);
	}
	CHECK(fds[0] != fds[1]);
}
static void getfd_reports_both_flags(void)
{
	static const int open_flags[] = { 0, O_CLOEXEC, O_CLOFORK, O_CLOEXEC | O_CLOFORK };
	for (int i = 0; i < 4; i++) EXPECT(u_fcntl(u_open(&file, open_flags[i], 0), F_GETFD, 0), i);
	EXPECT(u_fcntl(u_kqueue(), F_GETFD, 0), 3);
	FAILS(u_fcntl(40, F_GETFD, 0), EBADF);
}
static void setfd_sets_close_on_fork(void)
{
	int fd = u_open(&file, 0, 0);
	fp_of(&parent, fd)->fp_flags |= FP_INSELECT;
	EXPECT(u_fcntl(fd, F_SETFD, FD_CLOFORK), 0);
	EXPECT(fd_flags(fd), FP_CLOFORK);
	EXPECT(AFTER_FORK(fd), 0);
	EXPECT(AFTER_EXEC(fd), 1);
	EXPECT(u_fcntl(fd, F_SETFD, FD_CLOEXEC | FD_CLOFORK), 0);
	EXPECT(fd_flags(fd), FP_CLOEXEC | FP_CLOFORK);
	EXPECT(AFTER_EXEC(fd), 0);
	CHECK(fp_of(&parent, fd)->fp_flags & FP_INSELECT);
}
static void setfd_clears_close_on_fork(void)
{
	int fds[2] = { u_open(&file, O_CLOFORK, 0), u_open(&file, O_CLOEXEC | O_CLOFORK, 0) };
	EXPECT(u_fcntl(fds[0], F_SETFD, 0), 0);
	EXPECT(u_fcntl(fds[1], F_SETFD, FD_CLOEXEC), 0);
	EXPECT(fd_flags(fds[0]), 0);
	EXPECT(fd_flags(fds[1]), FP_CLOEXEC);
	EXPECT(AFTER_FORK(fds[0]) & AFTER_FORK(fds[1]) & AFTER_EXEC(fds[0]), 1);
	EXPECT(AFTER_EXEC(fds[1]), 0);
}
static void setfd_leaves_the_other_end_alone(void)
{
	int fds[2];
	EXPECT(u_pipe(fds), 0);
	EXPECT(u_fcntl(fds[0], F_SETFD, FD_CLOFORK), 0);
	EXPECT(u_fcntl(fds[1], F_SETFD, FD_CLOEXEC), 0);
	EXPECT(fd_flags(fds[0]), FP_CLOFORK);
	EXPECT(fd_flags(fds[1]), FP_CLOEXEC);
	EXPECT(AFTER_FORK(fds[0]), 0); EXPECT(AFTER_EXEC(fds[0]), 1);
	EXPECT(AFTER_FORK(fds[1]), 1); EXPECT(AFTER_EXEC(fds[1]), 0);
}
static void setfd_keeps_a_guarded_descriptor_from_the_child(void)
{
	// fdt_fork() asserts that no guarded descriptor reaches the child; GUARD_CLOSE is not needed for a guard.
	static const uint16_t attrs[] = { GUARD_DUP, GUARD_DUP | GUARD_CLOSE };
	for (int i = 0; i < 2; i++) {
		int fd = u_open(&file, O_CLOEXEC, attrs[i]);
		EXPECT(u_fcntl(fd, F_SETFD, FD_CLOEXEC), 0);
		EXPECT(AFTER_FORK(fd), 0);
		EXPECT(fd_flags(fd), FP_CLOEXEC | FP_CLOFORK);
		FAILS(u_fcntl(fd, F_SETFD, 0), EPERM);    // the guard's own rule for FD_CLOEXEC, as before
		EXPECT(last_guard_flavor, kGUARD_EXC_NOCLOEXEC);
		EXPECT(fd_flags(fd), FP_CLOEXEC | FP_CLOFORK);
	}
	EXPECT(guard_exceptions, 2);
}
static void setfd_keeps_a_kqueue_from_the_child(void)
{
	int kq = u_kqueue();
	EXPECT(u_fcntl(kq, F_SETFD, 0), 0);
	EXPECT(fd_flags(kq), FP_CLOFORK);
	EXPECT(AFTER_FORK(kq), 0);
}
static void dupfd_clofork(void)
{
	int fd = u_open(&file, O_CLOEXEC, 0);
	int copy = u_fcntl(fd, DUPFD_CLOFORK, 10);
	EXPECT(copy, 10);
	EXPECT(fd_flags(copy), FP_CLOFORK);
	EXPECT(fd_flags(fd), FP_CLOEXEC);
	EXPECT(fp_of(&parent, copy)->fp_glob == fp_of(&parent, fd)->fp_glob, 1);
	EXPECT(AFTER_FORK(copy), 0); EXPECT(AFTER_EXEC(copy), 1);
	EXPECT(AFTER_FORK(fd), 1); EXPECT(AFTER_EXEC(fd), 0);
	EXPECT(u_fcntl(fd, DUPFD_CLOFORK, 10), 11);
}
static void dupfd_clofork_failures(void)
{
	int fd = u_open(&file, 0, 0), guarded = u_open(&file, O_CLOEXEC, GUARD_DUP);
	FAILS(u_fcntl(fd, DUPFD_CLOFORK, -1), EINVAL);
	FAILS(u_fcntl(fd, DUPFD_CLOFORK, parent.limit), EINVAL);
	FAILS(u_fcntl(40, DUPFD_CLOFORK, 0), EBADF);
	FAILS(u_fcntl(guarded, DUPFD_CLOFORK, 0), EPERM);
	EXPECT(last_guard_flavor, kGUARD_EXC_DUP);
	parent.limit = 2;
	FAILS(u_fcntl(fd, DUPFD_CLOFORK, 0), EMFILE);
	EXPECT(open_descriptors(&parent), 2);
}
static void neighbouring_dups(void)
{
	int fd = u_open(&file, O_CLOEXEC | O_CLOFORK, 0);
	EXPECT(fd_flags(u_fcntl(fd, F_DUPFD, 5)), 0);
	EXPECT(fd_flags(u_fcntl(fd, F_DUPFD_CLOEXEC, 5)), FP_CLOEXEC);
	EXPECT(fd_flags(u_dup(fd)), 0);
	EXPECT(fd_flags(u_dup2(fd, 20)), 0);
	EXPECT(u_dup3(fd, 20, O_CLOFORK), 20);
	EXPECT(fd_flags(20), FP_CLOFORK);
	EXPECT(u_dup3(fd, 21, O_CLOEXEC | O_CLOFORK), 21);
	EXPECT(fd_flags(21), FP_CLOEXEC | FP_CLOFORK);
	FAILS(u_dup3(fd, fd, 0), EINVAL);
	FAILS(u_dup3(fd, 22, O_NONBLOCK), EINVAL);
	FAILS(u_dup3(40, 22, 0), EBADF);
	EXPECT(fd_flags(fd), FP_CLOEXEC | FP_CLOFORK);
	EXPECT(inherited(false), 1ull << 1 | 1ull << 5 | 1ull << 6);
}
static void fchflagsat_paths(void)
{
	int dir = u_open(&sub, 0, 0), plain = u_open(&file, 0, 0);
	EXPECT(u_fchflagsat(dir, "file", 0x11, 0), 0);
	CHECK(fs.vp == &file && fs.flags == 0x11);
	EXPECT(u_fchflagsat(dir, "../outside", 2, 0), 0);
	CHECK(fs.vp == &outside);
	EXPECT(u_fchflagsat(AT_FDCWD, "sub/file", 3, 0), 0);
	CHECK(fs.vp == &file && fs.flags == 3);
	EXPECT(u_fchflagsat(dir, "escape", 5, 0), 0);
	CHECK(fs.vp == &outside);
	EXPECT(u_fchflagsat(dir, "escape", 6, AT_SYMLINK_NOFOLLOW), 0);
	CHECK(fs.vp == &escape);
	FAILS(u_fchflagsat(dir, "escape", 0, AT_SYMLINK_NOFOLLOW_ANY), ELOOP);
	FAILS(u_fchflagsat(dir, "../outside", 0, AT_RESOLVE_BENEATH), ENOTCAPABLE);
	FAILS(u_fchflagsat(dir, "escape", 0, AT_RESOLVE_BENEATH), ENOTCAPABLE);
	EXPECT(u_fchflagsat(dir, "inner", 7, AT_RESOLVE_BENEATH), 0);
	CHECK(fs.vp == &file);
	FAILS(u_fchflagsat(dir, "missing", 0, 0), ENOENT);
	FAILS(u_fchflagsat(plain, "file", 0, 0), ENOTDIR);
	FAILS(u_fchflagsat(40, "file", 0, 0), EBADF);
	fs.error = EPERM;
	FAILS(u_fchflagsat(dir, "file", 0, 0), EPERM);
}
static void fchflagsat_refuses_at_unique(void)
{
	int dir = u_open(&sub, 0, 0);
	FAILS(u_fchflagsat(dir, "file", 1, AT_UNIQUE), EINVAL);
	FAILS(u_fchflagsat(dir, "hard", 1, AT_UNIQUE), EINVAL);
	FAILS(u_fchflagsat(dir, "file", 1, AT_UNIQUE | AT_RESOLVE_BENEATH), EINVAL);
	FAILS(u_fchflagsat(dir, "file", 1, AT_REMOVEDIR), EINVAL);
	EXPECT(lookups, 0);
	EXPECT(fs.calls, 0);
}
static void fsctlat_stays_beneath(void)
{
	int dir = u_open(&sub, 0, 0);
	static const char *const out[] = { "..", "../outside", "/top/sub/file", "escape", "absolute", "deep/../../outside" };
	for (int i = 0; i < 6; i++) {
		FAILS(u_fsctlat(dir, out[i], 0x55, 0x66, FSOPT_RESOLVE_BENEATH), ENOTCAPABLE);
		EXPECT(fs.calls, 0);
	}
	EXPECT(u_fsctlat(dir, "inner", 0x55, 0x66, FSOPT_RESOLVE_BENEATH), 0);
	CHECK(fs.vp == &file && fs.options == FSOPT_RESOLVE_BENEATH);
	EXPECT(u_fsctlat(dir, "deep/../file", 0x55, 0x66, FSOPT_RESOLVE_BENEATH), 0);
	FAILS(u_fsctl("../top/outside", 1, 0, FSOPT_RESOLVE_BENEATH), ENOTCAPABLE);
	EXPECT(u_fsctl("sub/file", 1, 0, FSOPT_RESOLVE_BENEATH), 0);
}
static void fsctlat_paths(void)
{
	int dir = u_open(&sub, 0, 0);
	EXPECT(u_fsctlat(dir, "../outside", 0x55, 0x66, 0), 0);
	CHECK(fs.vp == &outside && fs.cmd == 0x55 && fs.data == 0x66 && fs.options == 0);
	EXPECT(u_fsctlat(AT_FDCWD, "outside", 1, 0, 0), 0);
	CHECK(fs.vp == &outside);
	EXPECT(u_fsctlat(dir, "escape", 1, 0, FSOPT_NOFOLLOW), 0);
	CHECK(fs.vp == &escape);
	FAILS(u_fsctlat(dir, "escape", 1, 0, FSOPT_NOFOLLOW_ANY), ELOOP);
	FAILS(u_fsctlat(dir, "hard", 1, 0, FSOPT_UNIQUE), ENOTCAPABLE);
	EXPECT(u_fsctlat(dir, "file", 1, 0, FSOPT_UNIQUE), 0);
	FAILS(u_fsctlat(40, "file", 1, 0, 0), EBADF);
	FAILS(u_fsctlat(dir, "missing", 1, 0, 0), ENOENT);
	int before = fs.calls;
	FAILS(u_fsctlat(dir, "file", FSIOC_FD_ONLY_OPEN_ONCE, 0, 0), EINVAL);
	EXPECT(fs.calls, before);
	fs.error = ENOTTY;
	FAILS(u_fsctlat(dir, "file", 1, 0, 0), ENOTTY);
	FAILS(u_fsctl("sub/file", 1, 0, 0), ENOTTY);
	CHECK(fs.vp == &file);
}

#define S(name) { #name, name }
static const struct { const char *name; void (*run)(void); } scenarios[] = {
	S(pipe2_returns_both_ends), S(pipe2_flags_one_at_a_time), S(pipe2_failures), S(pipe_is_unchanged),
	S(getfd_reports_both_flags), S(setfd_sets_close_on_fork), S(setfd_clears_close_on_fork),
	S(setfd_leaves_the_other_end_alone), S(setfd_keeps_a_guarded_descriptor_from_the_child),
	S(setfd_keeps_a_kqueue_from_the_child), S(dupfd_clofork), S(dupfd_clofork_failures), S(neighbouring_dups),
	S(fchflagsat_paths), S(fchflagsat_refuses_at_unique), S(fsctlat_stays_beneath), S(fsctlat_paths),
};

int main(void)
{
	int failures = 0;
	setvbuf(stdout, NULL, _IOLBF, 0);
	for (size_t i = 0; i < sizeof scenarios / sizeof *scenarios; i++) {
		scenario = scenarios[i].name;
		// A scenario that failed left its descriptors behind; the next starts from an empty process.
		memset(&parent, 0, sizeof parent);
		memset(&fs, 0, sizeof fs);
		live_fps = live_guards = live_fgs = live_pipes = live_kqueues = nfiles = pipe_error = 0;
		guard_exceptions = last_guard_flavor = lookups = open_lookups = lease_breaks = 0;
		cred.refs = 1;
		for (size_t v = 0; v < TREE; v++) tree[v]->iocount = tree[v]->usecount = 0;
		parent.limit = 32;
		vnode_ref(parent.p_fd.fd_cdir = &top);
		if (setjmp(failed)) {
			failures++;
			continue;
		}
		scenarios[i].run();
		parent.limit = 32;
		close_all(&parent);
		EXPECT(open_descriptors(&parent), 0);
		free_table(&parent);
		if (live_fps | live_guards | live_fgs | live_pipes | live_kqueues | nfiles | open_lookups)
			fail("left %d fileprocs, %d guards, %d fileglobs, %d pipes, %d kqueues, %d files, %d lookups",
			    live_fps, live_guards, live_fgs, live_pipes, live_kqueues, nfiles, open_lookups);
		for (size_t v = 0; v < TREE; v++)
			if (tree[v]->iocount | tree[v]->usecount) fail("left a reference on %s", tree[v]->name);
		EXPECT(cred.refs, 1);
		printf("ok %s\n", scenario);
	}
	return failures ? 42 : 0;
}
