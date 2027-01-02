// SPDX-License-Identifier: GPL-2.0-or-later
// k27 0243: the kernel's own decmpfs_file_is_compressed() over a file system whose reads can fail. What a failed read says about a
// file must not be kept for the next one who opens it; what the file itself says is kept as before.
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { FILE_TYPE_UNKNOWN, FILE_IS_NOT_COMPRESSED, FILE_IS_COMPRESSED, FILE_IS_CONVERTING };
enum { MNT_LOCAL = 1, MNT_RDONLY = 2, UF_COMPRESSED = 0x20, VREG = 1, VDIR = 2, DATALESS_PKG_CMPFS_TYPE = 0x80000002u, NSEC_PER_MSEC = 1000000 };
typedef struct { int mnt_flag; } *mount_t;
typedef struct { uint32_t compression_type, attr_size; uint64_t uncompressed_size, _size; } decmpfs_header;
typedef struct { int type; char pad[12]; } decmpfs_disk_header;
typedef struct { int state; uint64_t size, flags; uint32_t type; int locked; } decmpfs_cnode;
struct vnode { uint32_t v_id; mount_t mp; int kind; int flags; int fail_flags, fail_header, error; uint32_t cmp; uint64_t size; };
typedef struct vnode *vnode_t;
struct vnode_attr { int va_flags; };
typedef int (*decmpfs_get_decompression_flags_func)(vnode_t, int, decmpfs_header *);
#define VATTR_INIT(v) memset(v, 0, sizeof(*(v)))
#define VATTR_WANTED(v, f) ((void)(v))
#define DECMPFS_EMIT_TRACE_ENTRY(...) ((void)0)
#define DECMPFS_EMIT_TRACE_RETURN(...) ((void)0)
#define ErrorLogWithPath(...) ((void)0)
#define SYSCTL_UINT(...) struct none
#define os_atomic_inc_orig(p, o) atomic_fetch_add(p, 1)
#define printf(...) (lines++)
#define lck_rw_lock_shared(l) ((void)0)
#define lck_rw_unlock_shared(l) ((void)0)
#define decmp_get_func(vp, type, f) NULL
#include <stdatomic.h>

static int lines, waits, reads;
static const int decmpfs_ctx = 1;
static int vnode_isnamedstream(vnode_t vp) { (void)vp; return 0; }
static int decmpfs_cnode_get_vnode_state(decmpfs_cnode *cp) { return cp->state; }
static mount_t vnode_mount(vnode_t vp) { return vp->mp; }
static const char *vnode_getname(vnode_t vp) { assert(vp->mp->mnt_flag & MNT_RDONLY); return "default.metallib"; }
static void vnode_putname(const char *name) { assert(name); }
static void decmpfs_lock_compressed_data(decmpfs_cnode *cp, int ex) { assert(ex && !cp->locked++); }
static void decmpfs_unlock_compressed_data(decmpfs_cnode *cp, int ex) { assert(ex && cp->locked--); }
static void delay_for_interval(int n, int scale) { assert(n == 1 && scale == NSEC_PER_MSEC); waits++; }
static int vnode_isreg(vnode_t vp) { return vp->kind == VREG; }
static int vnode_isdir(vnode_t vp) { return vp->kind == VDIR; }
static bool decmpfs_type_is_dataless(uint32_t type) { return type >= 0x80000000u; }
static void decmpfs_cnode_set_vnode_cached_size(decmpfs_cnode *cp, uint64_t size) { cp->size = size; }
static void decmpfs_cnode_set_vnode_cached_nchildren(decmpfs_cnode *cp, int n) { (void)cp; (void)n; }
static void decmpfs_cnode_set_vnode_cached_total_size(decmpfs_cnode *cp, uint64_t n) { (void)cp; (void)n; }
static int decmpfs_get_directory_entries(decmpfs_header *h) { (void)h; return 0; }
#define DECMPFS_PKG_SIZE(s) (s)
static void decmpfs_cnode_set_vnode_state(decmpfs_cnode *cp, int state, int skiplock) { assert(!cp->locked == !skiplock); cp->state = state; }
static void decmpfs_cnode_set_vnode_cmp_type(decmpfs_cnode *cp, uint32_t type, int skip) { (void)skip; cp->type = type; }
static void decmpfs_cnode_set_vnode_minimal_xattr(decmpfs_cnode *cp, int v, int skip) { (void)cp; (void)v; (void)skip; }
static void decmpfs_cnode_set_decompression_flags(decmpfs_cnode *cp, uint64_t f) { cp->flags = f; }
static void ubc_setsize(vnode_t vp, uint64_t size) { assert(size == vp->size); }
static void kfree_data(void *p, size_t n) { assert(n); free(p); }
static int
vnode_getattr(vnode_t vp, struct vnode_attr *va, int ctx)
{
	assert(ctx == 1);
	reads++;
	if (vp->fail_flags > 0) {
		vp->fail_flags--;
		return vp->error;
	}
	va->va_flags = vp->flags;
	return 0;
}
static int
decmpfs_fetch_compressed_header(vnode_t vp, decmpfs_cnode *cp, decmpfs_header **hdr, int invalid, size_t *size)
{
	assert(invalid && cp->locked);
	reads++;
	*hdr = NULL;
	if (vp->fail_header > 0) {
		vp->fail_header--;
		return vp->error;
	}
	*size = sizeof(**hdr);
	*hdr = calloc(1, *size);
	(*hdr)->compression_type = vp->cmp;
	(*hdr)->uncompressed_size = vp->size;
	return vp->cmp == 99 ? ERANGE : 0;
}

#include "decmpfs.h"	// the kernel's three functions

static __typeof__(*(mount_t)0) system_volume = {MNT_LOCAL | MNT_RDONLY}, data = {MNT_LOCAL}, server = {0};

static int
ask(vnode_t vp, decmpfs_cnode *cp)
{
	waits = reads = 0;
	const int answer = decmpfs_file_is_compressed(vp, cp);
	assert(!cp->locked);
	return answer;
}

int
main(void)
{
	for (int header = 0; header < 2; header++) {
		// one failed read is done again, and nobody notices
		struct vnode file = {7, &system_volume, VREG, UF_COMPRESSED, !header, header, EIO, 4, 179000000};
		decmpfs_cnode cnode = {0};
		lines = 0;
		assert(ask(&file, &cnode) && cnode.state == FILE_IS_COMPRESSED && cnode.size == file.size && waits == 1 && lines == 1);
		assert(ask(&file, &cnode) && !reads);

		// a longer fault: this one gets no data, the next one does
		struct vnode longer = {8, &data, VREG, UF_COMPRESSED, header ? 0 : 4, header ? 4 : 0, ENOMEM, 4, 5000};
		decmpfs_cnode unknown = {0};
		assert(!ask(&longer, &unknown) && unknown.state == FILE_TYPE_UNKNOWN && waits == 3);
		assert(ask(&longer, &unknown) && unknown.size == 5000);
	}
	// what the file itself says is kept: no attribute, no header in it, a type nobody knows, an ordinary file
	static const int about_the_file[] = {ENOATTR, EPERM, EINVAL};
	for (int i = 0; i < 3; i++) {
		struct vnode file = {9, &data, VREG, UF_COMPRESSED, 0, 1000, about_the_file[i], 4, 1};
		decmpfs_cnode cnode = {0};
		assert(!ask(&file, &cnode) && cnode.state == FILE_IS_NOT_COMPRESSED && waits == (about_the_file[i] == EINVAL ? 3 : 0));
	}
	struct vnode strange = {10, &data, VREG, UF_COMPRESSED, 0, 0, 0, 99, 77}, plain = {11, &data, VREG, 0, 0, 0, 0, 0, 0},
	    far = {12, &server, VREG, UF_COMPRESSED, 0, 0, 0, 4, 9};
	decmpfs_cnode a = {0}, b = {0}, c = {0};
	assert(!ask(&strange, &a) && a.state == FILE_IS_NOT_COMPRESSED && a.size == 77 && a.type == 99);
	assert(!ask(&plain, &b) && b.state == FILE_IS_NOT_COMPRESSED && !waits);
	assert(!ask(&far, &c) && c.state == FILE_IS_NOT_COMPRESSED && !reads);
	// ERANGE from the file system comes without a header
	struct vnode range = {13, &data, VREG, UF_COMPRESSED, 0, 4, ERANGE, 4, 50};
	decmpfs_cnode d = {0};
	assert(!ask(&range, &d) && d.state == FILE_TYPE_UNKNOWN && ask(&range, &d));
	return 0;
}
