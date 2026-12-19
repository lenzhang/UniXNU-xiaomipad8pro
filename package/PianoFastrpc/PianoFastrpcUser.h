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
#include "PianoFastrpcPlan.h"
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
void pf_uc_release_buffers(const void *owner, bool remote_quiesced);
/* clientClose's DSP-side cleanup of a client's leftovers (PfUcRemoteTrack), counted in the state's user line. */
void pf_uc_count_remote_close(uint32_t handles, uint32_t queues, uint32_t failures);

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

/* A shared PD can still write through a dead client's fd registrations. Request MEM_UNMAP only after
 * quiescing the known DSP writers. Otherwise keep the registration until PD exit. */
enum PfUcReleaseAction {PF_UC_RELEASE_FREE, PF_UC_RELEASE_MUNMAP, PF_UC_RELEASE_KEEP, PF_UC_RELEASE_MEMUNMAP};
static inline PfUcReleaseAction pf_uc_release_action(uint64_t remote_va, uint8_t map_fd, bool remote_quiesced = false)
{
    if (map_fd) return remote_quiesced ? PF_UC_RELEASE_MEMUNMAP : PF_UC_RELEASE_KEEP;
    return remote_va ? PF_UC_RELEASE_MUNMAP : PF_UC_RELEASE_FREE;
}

/* What a client left open on the shared PD (12-20; pad2 RAM boots 1 and 4: after a SIGKILLed dspqueue client the next
 * process's dspqueue_create answered 0x8000040e, while a properly closed one leaves the next create at 0). On Linux the
 * process's own PD dies with it; here every client shares ONE unsigned PD, so the kernel does what the dead client's
 * dspqueue_close / remote_handle_close would have done: stop HTP sessions, close modules which may have imported
 * the queues, then cancel_wait_signal (7), destroy_queue (4), and close each queue interface. */
enum {PF_UC_TRACK_HANDLES = 32, PF_UC_TRACK_QUEUES = 32};
struct PfUcRemoteTrack {
    struct Handle {uint32_t handle; bool dspqueue, htp, started;} handles[PF_UC_TRACK_HANDLES];
    struct Queue {uint32_t handle; uint64_t id;} queues[PF_UC_TRACK_QUEUES];
    uint32_t nHandles, nQueues, dropped;   /* dropped: past the table (counted, the close then misses them) */
    bool sawQueue, otherDma;              /* a shared PD with unknown producers requires conservative retention */

    static uint32_t method(uint32_t sc) {return (sc >> 24) & 0x1fu;}
    static uint32_t u32(const uint8_t *p) {uint32_t v; __builtin_memcpy(&v, p, 4); return v;}
    static uint64_t u64(const uint8_t *p) {uint64_t v; __builtin_memcpy(&v, p, 8); return v;}
    template <size_t N>
    static bool hasEntry(const uint8_t *name, uint32_t len, const char (&entry)[N]) {
        for (uint32_t i = 0; name && i < len && name[i]; ++i) {
            if (name[i] != '?') continue;
            const uint32_t left = len - i - 1;
            const uint8_t *symbol = name + i + 1;
            return left >= N - 1 && !__builtin_memcmp(symbol, entry, N - 1) &&
                   (left == N - 1 || !symbol[N - 1] || symbol[N - 1] == '&');
        }
        return false;
    }
    static bool hasDspqueue(const uint8_t *name, uint32_t len) {
        static const char bare[] = "dspqueue_rpc";
        if (name && len == sizeof bare && !__builtin_memcmp(name, bare, sizeof bare)) return true;
        return hasEntry(name, len, "dspqueue_rpc_skel_handle_invoke");
    }
    int findHandle(uint32_t h) const {
        for (uint32_t i = 0; i < nHandles; ++i) if (handles[i].handle == h) return (int)i;
        return -1;
    }
    void noteWait(uint32_t handle, uint32_t sc) {
        const int i = findHandle(handle);
        /* Only the queue wait has a known cancellation fence while the client is closing. */
        if (i < 0 || !handles[i].dspqueue || sc != pf_sc(6, 0, 1)) otherDma = true;
    }
    bool mayUnmap(uint32_t failures) const {
        return sawQueue && !otherDma && !failures && !dropped;
    }
    void dropQueues(uint32_t h, bool onlyId = false, uint64_t id = 0) {
        uint32_t w = 0;
        for (uint32_t i = 0; i < nQueues; ++i)
            if (!(queues[i].handle == h && (!onlyId || queues[i].id == id))) queues[w++] = queues[i];
        nQueues = w;
    }
    /* One successful invoke (transport 0, DSP retval 0): buf[i]/len[i] are the inline args after the reply
     * (nullptr for a mapped one). */
    void note(uint32_t handle, uint32_t sc, const uint8_t *const *buf, const uint64_t *len, uint32_t n) {
        const uint32_t m = method(sc);
        if (handle == 0 && m == 0 && n == 4 && buf[1] && buf[2] && len[2] >= 8) {          /* remotectl open */
            const uint32_t h = u32(buf[2]), err = u32(buf[2] + 4);
            if (err || !h || findHandle(h) >= 0) return;
            if (nHandles == PF_UC_TRACK_HANDLES) {++dropped; return;}
            const bool dq = hasDspqueue(buf[1], (uint32_t)len[1]);
            const bool htp = hasEntry(buf[1], (uint32_t)len[1], "htp_iface_skel_handle_invoke");
            handles[nHandles++] = {h, dq, htp, false};
            sawQueue |= dq;
            otherDma |= !dq && !htp;
        } else if (handle == 0 && m == 1 && n >= 2 && buf[0] && len[0] >= 4 &&
                   buf[1] && len[1] >= 4 && !u32(buf[1])) {                                /* remotectl close */
            const uint32_t h = u32(buf[0]);
            const int i = findHandle(h);
            if (i < 0) return;
            handles[i] = handles[--nHandles];
            dropQueues(h);
        } else {
            const int i = findHandle(handle);
            if (i < 0) {otherDma = true; return;}
            if (handles[i].htp) {
                if (m == 2) handles[i].started = true;
                if (m == 3) handles[i].started = false;
                return;
            }
            if (!handles[i].dspqueue) return;
            if (m == 3 && n == 2 && buf[1] && len[1] >= 8) {                                  /* create_queue */
                if (nQueues == PF_UC_TRACK_QUEUES) {++dropped; return;}
                queues[nQueues++] = {handle, u64(buf[1])};
            } else if (m == 4 && n == 1 && buf[0] && len[0] >= 8) {                           /* destroy_queue */
                dropQueues(handle, true, u64(buf[0]));
            }
        }
    }
    /* The remote modules can have imported queues, so close those modules first. Keep the queue interface open
     * through cancellation and destruction. Returns the count written (at most cap). */
    enum Kind {CANCEL, DESTROY, CLOSE, STOP_HTP};
    struct Step {Kind kind; uint32_t handle; uint64_t id;};
    uint32_t plan(Step *out, uint32_t cap) const {
        uint32_t k = 0;
        for (uint32_t i = nHandles; i > 0; --i) {
            const Handle &h = handles[i - 1];
            if (!handles[i - 1].dspqueue && k < cap) {
                if (h.started) out[k++] = {STOP_HTP, h.handle, 0};
                if (k < cap) out[k++] = {CLOSE, h.handle, 0};
            }
        }
        for (uint32_t i = 0; i < nHandles; ++i) {
            if (!handles[i].dspqueue) continue;
            if (k < cap) out[k++] = {CANCEL, handles[i].handle, 0};
            for (uint32_t q = 0; q < nQueues; ++q)
                if (queues[q].handle == handles[i].handle && k < cap) out[k++] = {DESTROY, handles[i].handle, queues[q].id};
            if (k < cap) out[k++] = {CLOSE, handles[i].handle, 0};
        }
        return k;
    }
};

/* Use the same request layout as libcdsprpc. Kept in the scratch area shared with ordinary invokes. */
struct PfUcCloseCall {
    PfKernArg args[3];
    uint32_t handle, sc, count;
    uint32_t primIn[2], closeErr;
    uint64_t id;
    uint8_t dlerr[256];

    void build(const PfUcRemoteTrack::Step &step) {
        handle = step.handle;
        closeErr = 0;
        switch (step.kind) {
        case PfUcRemoteTrack::STOP_HTP:
            sc = pf_sc(3, 0, 0);
            count = 0;
            break;
        case PfUcRemoteTrack::CANCEL:
            sc = pf_sc(7, 0, 0);
            count = 0;
            break;
        case PfUcRemoteTrack::DESTROY:
            sc = pf_sc(4, 1, 0);
            count = 1;
            id = step.id;
            args[0] = {reinterpret_cast<uint8_t *>(&id), sizeof id, 0, 0, 0};
            break;
        case PfUcRemoteTrack::CLOSE:
            handle = 0;
            sc = pf_sc(1, 1, 2);
            count = 3;
            primIn[0] = step.handle;
            primIn[1] = sizeof dlerr;
            args[0] = {reinterpret_cast<uint8_t *>(primIn), sizeof primIn, 0, 0, 0};
            args[1] = {reinterpret_cast<uint8_t *>(&closeErr), sizeof closeErr, 0, 0, 1};
            args[2] = {dlerr, sizeof dlerr, 0, 0, 1};
            break;
        }
    }
};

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
