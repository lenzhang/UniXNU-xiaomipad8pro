// SPDX-License-Identifier: BSD-2-Clause-Patent
// The clients' side of the driver: what PianoFastrpcUserClient.cpp calls, implemented in PianoFastrpcProcess.cpp. The mainline
// ioctl semantics (INVOKE, ALLOC/FREE_DMA_BUFF, MMAP, MUNMAP, MEM_MAP, MEM_UNMAP, SET_OPTION, GET_DSP_INFO), with the
// dma-buf fd replaced by a buffer handle of the client. A client has a DSP process of its own. Where the reference sends
// INIT_CREATE from user space, the driver makes the process at the first call that needs it, so the shell stays the kernel's.
// Every function takes the client's lock itself, may sleep, and returns 0 or a positive errno:
//   ECONNRESET  the client's DSP process has ended; the client ends it (or closes) and its next open gets a new one
//   EBUSY       all installed banks are in use, too many calls are unanswered, or the buffer is still registered with the DSP
//   ENOMEM      no memory, no DSP addresses, or no room beside the calls that the DSP has not answered
//   EPIPE       the DSP is not there; ENOTCONN: the client is closed; EINTR: the caller's process is exiting
#ifndef PIANO_FASTRPC_USER_H
#define PIANO_FASTRPC_USER_H
#include <stddef.h>
#include <stdint.h>
#include "PianoFastrpcPlan.h"
#include "PianoFastrpcWire.h"

/* The user client's selectors (PianoFastrpcUserClient.cpp's table, indexed by selector). The numbers are the userland's
 * (tooling/native/fastrpc/include/cdsprpc_darwin.h); the host test includes both headers, so a drift does not compile. */
#define PF_UC_SEL_INVOKE 0u
#define PF_UC_SEL_ALLOC 1u
#define PF_UC_SEL_FREE 2u
#define PF_UC_SEL_MMAP 3u
#define PF_UC_SEL_MUNMAP 4u
#define PF_UC_SEL_SET_OPTION 5u
#define PF_UC_SEL_GET_INFO 6u
#define PF_UC_SEL_RESERVED7 7u
#define PF_UC_SEL_MEM_MAP 8u
#define PF_UC_SEL_MEM_UNMAP 9u
#define PF_UC_SEL_END_PROCESS 10u
#define PF_UC_SEL_IMPORT 11u
#define PF_UC_SEL_IMPORT_READ 12u
#define PF_UC_SEL_IMPORT_RELEASE 13u
#define PF_UC_SEL_WINDOW_MAP 14u
#define PF_UC_METHOD_COUNT 15u
/* The table entry for a selector, or -1 (out of range, or the reserved 7): kIOReturnUnsupported. */
static inline int pf_uc_method_index(uint32_t selector)
{
    return selector < PF_UC_METHOD_COUNT && selector != PF_UC_SEL_RESERVED7 ? (int)selector : -1;
}
#define PF_UC_INVOKE_MS 10000u        /* an ordinary invoke's wait: the unsigned shell's close teardown holds its
                                      * control thread for seconds without answering (ANA-fn-fastrpc-e0201) */
#define PF_UC_BUFFERS 64u             /* buffers per client: handles 1..64, which are also the DSP's fd numbers */
#define PF_UC_IMPORTS 128u            /* read-only imports per process, for all its clients together (PfImportSet) */
#define PF_UC_IMPORT_BASE 0x10000     /* the first import's id. No id is a buffer handle, so a mix-up is EINVAL */

#ifdef __cplusplus
class IOMemoryDescriptor;

struct PfKernArg;   // PianoFastrpcInline.h
struct PfClient;
/* The process that opens a connection. The clients of one process share its read-only imports. Not its task's address: a connection
 * lives on without its task when another process was given its port, and a new task can get that address. version: a program
 * that replaces itself (exec) keeps its unique id, and must not find the imports of the one before. */
struct PfOwner {
    uint64_t unique;     /* proc_uniqueid */
    uint32_t version;    /* proc_pidversion */
};
PfClient *pf_uc_open(PfOwner owner);
/* Ends the client's calls and its DSP process, and gives its buffers back. The process's read-only imports go with the last of
 * its clients. The object stays for calls still returning. */
void pf_uc_close(PfClient *client);
/* The client's last reference, after pf_uc_close. */
void pf_uc_destroy(PfClient *client);

/* handle 1 is the kernel's own (EPERM, the mainline's rule). wire is the caller's staging array: the marshalling never
 * builds it on the 16 KiB kernel stack (pad2's overflow). On success retval is the raw DSP status, including small positive
 * codes. No lock is held during the wait, so the client's other calls go through. timeoutMs 0: no limit. A call that ends
 * without an answer keeps its payload and mapped buffers for the DSP until the late answer or the process's end. */
int pf_uc_invoke(PfClient *client, uint32_t handle, uint32_t sc, const PfKernArg *args, uint32_t n, PfWireArg *wire,
                 int32_t *retval, uint32_t timeoutMs, uint64_t indirect = 0);
/* The reference library's domain_deinit: the DSP process ends, the client and its buffers stay.
 * Only success returns ownership of all imports. ETIMEDOUT includes a previous unconfirmed end. Retry after
 * the DSP confirms release and outstanding invalidations finish. */
int pf_uc_end_process(PfClient *client);

/* flags: rpcmem's. One bit has a meaning here (RPCMEM_ORDINARY_PAGES in rpcmem.h): no contiguous memory for this buffer. The
 * others are heap hints, accepted and ignored: DMA memory has one cache mode. */
#define PF_ALLOC_ORDINARY_PAGES 0x100u
int pf_uc_alloc_buffer(PfClient *client, uint32_t bytes, uint32_t flags, int32_t *handle);
/* Zero-copy import of the caller's own wired pages: [address, address + bytes) in task, 4 KiB aligned and a whole
 * number of pages. Give the DSP exclusive access to the whole import during calls using it (including indirect
 * access through MEM_MAP, declared in bit (handle - 1) of indirect). After a timeout wait for completion or
 * confirmed process end before CPU access. */
int pf_uc_import_buffer(PfClient *client, void *task, uint64_t address, uint64_t bytes, int32_t *handle);
/* A read-only import: the caller's range, wired for reading, with its tables built. It takes no DSP addresses, so its size is
 * limited by the driver's memory budget only. The DSP reaches it through windows. The CPU must not change the pages until the
 * import is released: the driver cleans the CPU's caches once, here, and never again. Its id is good in every client of the
 * same process, and lives until the release or the last of them closes. Runs without the client's lock, so the client's calls
 * go on meanwhile. EFAULT: the range is not readable memory. ENOTSUP: it is
 * copy-on-write (MAP_PRIVATE). EINTR: the caller is exiting. */
int pf_uc_import_read(PfClient *client, void *task, uint64_t address, uint64_t bytes, int32_t *id, uint32_t *large,
                      uint32_t *tables);
/* EBUSY while any client of the process has a window of it. The pages stay wired until the DSP has answered the last call that
 * uses one. */
int pf_uc_import_release(PfClient *client, int32_t id);
/* A window: [offset, offset + bytes) of an import of the process (whole 4 KiB pages) as a buffer handle of this client, in its
 * 3.5 GiB. It serves as an input argument and for MEM_MAP. pf_uc_free_buffer unmaps it, under the rules of every buffer: EBUSY while the DSP process has
 * it registered; the addresses and the pages stay until the last call that uses it is answered. ENOSPC: no run of addresses. */
int pf_uc_window_map(PfClient *client, int32_t id, uint64_t offset, uint64_t bytes, int32_t *handle, uint64_t *dsp);
int pf_uc_free_buffer(PfClient *client, int32_t handle);
/* A mapped invoke arg: length must fit the buffer; memory receives the descriptor retained. A window as an output is EACCES
 * (pf_uc_invoke), and pf_uc_buffer_memory has none for a window: no CPU mapping comes out of a read-only import. */
int pf_uc_buffer_pin(PfClient *client, int32_t handle, uint64_t length, uint64_t *dsp, IOMemoryDescriptor **memory);
IOMemoryDescriptor *pf_uc_buffer_memory(PfClient *client, int32_t handle, bool *imported = nullptr);
int pf_uc_mmap(PfClient *client, uint32_t flags, uint64_t vaddrin, uint64_t bytes, int32_t *handle, uint64_t *dsp);
int pf_uc_munmap(PfClient *client, uint64_t dsp, uint64_t bytes);
/* MEM_MAP / MEM_UNMAP (the mainline ioctls over a dma-buf fd): the buffer is registered with the DSP process under its own
 * handle number, so DSP code finds it by that fd (dspqueue's process state and queue buffers, and the buffers dspqueue
 * packets refer to). The span [offset, offset + length) must lie inside the buffer; the flags are the caller's and the DSP
 * decides what they mean. vaddrout is the DSP's answer, the value the unmap names. A buffer registers once, and cannot be
 * freed while a living process has it registered. EIO when the DSP refused: dspStatus then carries its status. */
int pf_uc_memmap(PfClient *client, int32_t handle, uint32_t flags, uint64_t offset, uint64_t length, uint64_t *vaddrout,
                 int32_t *dspStatus);
int pf_uc_memunmap(PfClient *client, int32_t handle, uint64_t vaddrout, int32_t *dspStatus);
/* SET_OPTION: the poll mode request is answered exactly like the reference driver on a channel without poll
 * support: unknown request ids EINVAL, the poll mode EOPNOTSUPP. */
int pf_uc_set_option(uint32_t request_id, uint32_t value);
/* GET_DSP_INFO: attribute_id below 256. The driver asked the DSP once when the channel opened, as Linux keeps it. */
int pf_uc_get_info(uint32_t attribute_id, uint32_t *capability);

/* The ONE entry IOUserClient::externalMethod is given: XNU checks and calls exactly the dispatch it is handed, so the
 * table base would run entry 0 (invoke) for every selector (pad2 12-19: every ALLOC answered kIOReturnBadArgument from
 * methodInvoke's size check). */
template <typename T>
static inline const T *pf_uc_dispatch_entry(const T *table, uint32_t count, uint32_t selector)
{
    const int index = pf_uc_method_index(selector);
    return index < 0 || (uint32_t)index >= count ? nullptr : &table[index];
}
#endif
#endif
