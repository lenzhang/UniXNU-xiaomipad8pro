/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Copyright (c) 2026, Leo Zhang. All rights reserved. */
/* fastrpc_import.h: read-only memory of this process for the DSP without a copy, for files larger than the DSP's address space.
 * Not a Qualcomm API: this port's own (docs/drivers/cdsp.md, "Read-only imports").
 *
 *   fastrpc_import_readonly   once per file: wires the range and builds its tables. Takes no DSP addresses
 *   fastrpc_window_map        a span of it gets a DSP address and an fd: one table entry per 2 MiB, nothing is wired or cleaned
 *   fastrpc_mmap(fd)          registers the fd with the DSP process (remote.h), where the DSP code finds it
 *   fastrpc_munmap(fd)        after the DSP has answered everything that uses it. Never skip it: the addresses are used again, and
 *                             the DSP's cache may hold lines of this window
 *   fastrpc_window_unmap      gives the addresses back
 *   fastrpc_import_release    unwires the range
 *
 * The DSP can read a window, not write it and not run code from it. Every function returns 0 or a positive errno. ENOTTY: the
 * driver is older than this interface. ENXIO: there is no driver. Any thread may call them. */
#ifndef FASTRPC_IMPORT_H
#define FASTRPC_IMPORT_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef struct fastrpc_import_info {
    uint32_t large_blocks;  /* 2 MiB blocks that needed no table: contiguous and aligned in memory */
    uint32_t tables;        /* 4 KiB tables of the other blocks */
} fastrpc_import_info;

/* addr and bytes are whole 4 KiB pages; a read-only mapping of a file is enough. Nobody may write the pages, through any mapping or
 * through the file, until the release: the DSP would read old bytes, new ones or both. info may be NULL.
 * ENOTSUP: a part is copy-on-write: map the file with MAP_SHARED, not MAP_PRIVATE. EFAULT: the range cannot be read. ENOMEM: over the driver's memory budget. EBUSY: every compute bank is in use. */
int fastrpc_import_readonly(const void *addr, uint64_t bytes, int *import, fastrpc_import_info *info);
/* EBUSY while the import has a window. */
int fastrpc_import_release(int import);

/* [offset, offset + bytes) of the import, whole 4 KiB pages. An offset that is a multiple of 2 MiB is best for the DSP's own
 * mapping. dsp_address may be NULL. ENOSPC: no run of DSP addresses is free: unmap another window first. */
int fastrpc_window_map(int import, uint64_t offset, uint64_t bytes, int *fd, uint64_t *dsp_address);
/* EBUSY while the DSP process has the fd registered (fastrpc_munmap first). */
int fastrpc_window_unmap(int fd);

#ifdef __cplusplus
}
#endif
#endif
