// SPDX-License-Identifier: BSD-2-Clause-Patent
// The user client's kernel side (the NPU lane's S3): what PianoFastrpcUserClient.cpp calls, implemented in
// PianoFastrpc.cpp. The mainline ioctl semantics (INVOKE, ALLOC/FREE_DMA_BUFF, MMAP, MUNMAP, SET_OPTION,
// GET_DSP_INFO), with the dma-buf fd replaced by a buffer handle of our pool and the INIT_CREATE/INIT_ATTACH
// pair replaced by the kernel's own unsigned PD (booted at bring-up from the device's dsp_a partition; a second
// PD needs those two and is S4's business). Errors are errno-style negatives, the way the ioctl ABI reads.
#ifndef PIANO_FASTRPC_USER_H
#define PIANO_FASTRPC_USER_H
#include <stddef.h>
#include <stdint.h>
#include "PianoFastrpcWire.h"
#ifdef __cplusplus
extern "C" {
#endif

/* One prepared invoke arg (the user client stages the user memory into bounce buffers; this carries them). */
typedef struct {
    uint8_t *bounce;     /* inline: kernel memory with the input bytes (receives the output bytes when output) */
    uint64_t length;
    uint64_t dsp;        /* mapped: the pool buffer's DSP address */
    uint8_t mapped;
    uint8_t output;      /* the DSP writes this arg (inline outputs land back in bounce) */
} PfKernArg;

/* INVOKE on the kernel's unsigned PD (the mainline refuses handle 1 for userland with EPERM, and so does this).
 * The args' bounce buffers are owned by the caller; inline outputs are written back into them before the return.
 * wire is the caller's staging array (kMaxArgs PfWireArg, heap-owned by the user client under gUserLock): the
 * marshalling never builds it on the stack, the way the 16 KiB kernel stack demanded after pad2's overflow. */
int pf_uc_invoke(uint32_t handle, uint32_t sc, PfKernArg *args, uint32_t n, PfWireArg *wire);

/* The invoke return's ABI across the user client (the NPU lane's S4): pf_uc_invoke answers 0, a small positive
 * transport errno, or the DSP's raw retval (a negative AEE code or a DSP-shaped 0x8000xxxx). The DSP's own AEE
 * group makes its failures 0x8000xxxx, so the small-positive range stays reserved for errnos here. Sets
 * *retval to the value the structure output carries (the errno negated when one applies) and returns the errno,
 * 0 when the retval is data and the method answers success. */
int pf_uc_invoke_result(int rv, int32_t *retval);

#ifdef __cplusplus
} /* extern "C" */

class IOMemoryDescriptor;
/* These entry points run under the shared user-client lock. */
int pf_uc_alloc_buffer(const void *owner, uint32_t bytes, uint32_t flags, int32_t *handle);
int pf_uc_free_buffer(const void *owner, int32_t handle);
int pf_uc_buffer_arg(const void *owner, int32_t handle, uint64_t length, uint64_t *dsp);
IOMemoryDescriptor *pf_uc_buffer_memory(const void *owner, int32_t handle);
int pf_uc_mmap(const void *owner, uint32_t flags, uint64_t vaddrin, uint64_t bytes, int32_t *handle, uint64_t *dsp);
int pf_uc_munmap(const void *owner, uint64_t dsp, uint64_t bytes);
void pf_uc_release_buffers(const void *owner);

extern "C" {
#endif

/* SET_OPTION: the poll mode request is answered exactly like the reference driver on a channel without poll
 * support: unknown request ids EINVAL, the poll mode EOPNOTSUPP. */
int pf_uc_set_option(uint32_t request_id, uint32_t value);

/* GET_DSP_INFO: the capability query on the utilities handle (2); attribute_id below 256. */
int pf_uc_get_info(uint32_t attribute_id, uint32_t *capability);

#ifdef __cplusplus
}
#endif
#endif
