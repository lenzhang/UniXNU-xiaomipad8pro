/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef PIANO_FASTRPC_TEST_VFS_SHIM_H
#define PIANO_FASTRPC_TEST_VFS_SHIM_H
#include <errno.h>
#include <sys/types.h>
#ifndef EFTYPE
#define EFTYPE EINVAL
#endif

typedef struct TestVnode *vnode_t;
typedef void *vfs_context_t;
enum { FREAD = 1, UIO_READ, UIO_SYSSPACE, IO_NOAUTH };

#ifdef __cplusplus
extern "C" {
#endif
vfs_context_t vfs_context_kernel(void);
void *vfs_context_ucred(vfs_context_t);
void *vfs_context_proc(vfs_context_t);
int vnode_open(const char *, int, int, int, vnode_t *, vfs_context_t);
int vnode_close(vnode_t, int, vfs_context_t);
int vnode_isreg(vnode_t);
int vnode_size(vnode_t, off_t *, vfs_context_t);
int vn_rdwr(int, vnode_t, void *, int, off_t, int, int, void *, int *, void *);
#ifdef __cplusplus
}
#endif
#endif
