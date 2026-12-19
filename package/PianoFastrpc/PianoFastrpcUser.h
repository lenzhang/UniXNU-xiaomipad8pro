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

/* The user client's selectors (PianoFastrpcUserClient.cpp's table, indexed by selector): invoke, alloc, free, mmap,
 * munmap, set option, DSP info, (7 reserved), mem map, mem unmap. The numbers are the userland's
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
#define PF_UC_METHOD_COUNT 10u
/* The table entry for a selector, or -1 (out of range, or the reserved 7): kIOReturnUnsupported. */
static inline int pf_uc_method_index(uint32_t selector)
{
    return selector < PF_UC_METHOD_COUNT && selector != PF_UC_SEL_RESERVED7 ? (int)selector : -1;
}
#define PF_UC_INVOKE_MS 10000u        /* an ordinary invoke's wait: the unsigned shell's close teardown holds its
                                      * control thread for seconds without answering (ANA-fn-fastrpc-e0201) */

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
 * marshalling never builds it on the stack, the way the 16 KiB kernel stack demanded after pad2's overflow.
 * The return value is a host errno. On success, retval receives the raw DSP status, including small positive codes.
 *
 * The wait form (abort not null): the invoke holds no session lock, so the session's other invokes go through while
 * this one sleeps, and the wait ends only on the reply, on the driver stopping, or on *abort becoming nonzero (the
 * client is gone); timeoutMs then bounds it as usual (0: no limit). Without abort the wait is the session's
 * serialised one under timeoutMs (the default, kInvokeMs) and 0 is refused. An ended wait that the DSP has not
 * answered yet is a timeout: its request stays the DSP's to answer late. */
int pf_uc_invoke(uint32_t handle, uint32_t sc, PfKernArg *args, uint32_t n, PfWireArg *wire, int32_t *retval,
                 uint32_t timeoutMs, const volatile uint32_t *abort);

#ifdef __cplusplus
} /* extern "C" */

class IOMemoryDescriptor;
/* These entry points run under the shared user-client lock (pf_uc_invoke's wait form releases it while it sleeps). */
int pf_uc_alloc_buffer(const void *owner, uint32_t bytes, uint32_t flags, int32_t *handle);
int pf_uc_free_buffer(const void *owner, int32_t handle);
/* A mapped invoke arg: length must fit the buffer, dsp receives the buffer's DSP address, and memory receives the
 * descriptor retained, so the pool pages stay this invoke's until the caller releases it. */
int pf_uc_buffer_pin(const void *owner, int32_t handle, uint64_t length, uint64_t *dsp, IOMemoryDescriptor **memory);
IOMemoryDescriptor *pf_uc_buffer_memory(const void *owner, int32_t handle);
int pf_uc_mmap(const void *owner, uint32_t flags, uint64_t vaddrin, uint64_t bytes, int32_t *handle, uint64_t *dsp);
int pf_uc_munmap(const void *owner, uint64_t dsp, uint64_t bytes);
/* MEM_MAP / MEM_UNMAP (the mainline ioctls over a dma-buf fd): the buffer is registered with the DSP shell under
 * its own handle number, so DSP code finds it by that fd (dspqueue's process state and queue buffers, and the
 * buffers dspqueue packets refer to). The span [offset, offset + length) must lie inside the buffer; the flags
 * are the caller's and the DSP decides what they mean. vaddrout is the DSP's answer, the value the unmap names.
 * A buffer registers once, and cannot be freed while it is registered. The return is a host errno (EIO when the
 * DSP refused: dspStatus then carries its status). */
int pf_uc_memmap(const void *owner, int32_t handle, uint32_t flags, uint64_t offset, uint64_t length, uint64_t *vaddrout,
                 int32_t *dspStatus);
int pf_uc_memunmap(const void *owner, int32_t handle, uint64_t vaddrout, int32_t *dspStatus);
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
/* The ONE entry IOUserClient::externalMethod is given: XNU checks and calls exactly the dispatch it is handed, so the
 * table base would run entry 0 (invoke) for every selector (pad2 12-19: every ALLOC answered kIOReturnBadArgument from
 * methodInvoke's size check). */
template <typename T>
static inline const T *pf_uc_dispatch_entry(const T *table, uint32_t count, uint32_t selector)
{
    const int index = pf_uc_method_index(selector);
    return index < 0 || (uint32_t)index >= count ? nullptr : &table[index];
}

/* What the client's close does with each of its buffers. The PD is shared and outlives the client, so a buffer the
 * DSP holds by its fd registration (MEM_MAP: dspqueue's state and queue buffers, which the DSP keeps writing after a
 * killed client's last packet) is neither unmapped nor freed: its owner is cleared and the registration stays until
 * the PD's release frees it (as a KEPT span). A remote-heap map goes back through INIT_MUNMAP, a plain buffer is
 * freed (Step 78 review P1: the unmap and the pool free at a client's death handed pages the DSP still wrote). */
enum PfUcReleaseAction {PF_UC_RELEASE_FREE, PF_UC_RELEASE_MUNMAP, PF_UC_RELEASE_KEEP};
static inline PfUcReleaseAction pf_uc_release_action(uint64_t remote_va, uint8_t map_fd)
{
    return map_fd ? PF_UC_RELEASE_KEEP : remote_va ? PF_UC_RELEASE_MUNMAP : PF_UC_RELEASE_FREE;
}

/* The wait form's staging per client: the client's cached scratch serves the first wait in flight, every further one
 * gets a scratch of its own for its length. A dspqueue receive thread holds a wait for the life of its process, so
 * a refusal (the old one-wait rule) would have refused every other wait-form caller on that connection for good;
 * the invoke ids (255) and the pool are the real bounds. Under the user-client lock. */
struct PfUcWaitSlots {
    bool cachedBusy;
    uint32_t inFlight;
    /* true: the cached scratch; false: the caller allocates one for this wait. */
    bool acquire() {
        ++inFlight;
        if (cachedBusy) return false;
        cachedBusy = true;
        return true;
    }
    void release(bool cached) {
        if (inFlight) --inFlight;
        if (cached) cachedBusy = false;
    }
};
#endif
#endif
