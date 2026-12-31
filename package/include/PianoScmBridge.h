/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SHM bridges: the secure world's record of the memory it may use for a call. Linux (drivers/firmware/qcom/qcom_tzmem.c, qcom_scm.c)
 * turns them on once at start and from then on bridges every buffer a call names. The same three calls here, over Sm8750Scm.h.
 *
 * Turning them on is global: it holds for every later call of every kext until the next restart. Only PianoKeyboard's devauth client
 * does it, and only once a keyboard cover asks to be authenticated. PAS calls are not concerned (the hypervisor bridges their metadata,
 * and a bridge of our own on it would make them fail: Linux qcom_scm_pas_init_image). The other calls that name a buffer (ASSIGN_MEM,
 * PianoPower's audio heap and PianoCdsp's global-sync) put it between piano_scm_bridge_begin and piano_scm_bridge_end, with the
 * kernel-wide secure-call lock (PianoScmLock.h) held around all of it, so the word cannot change under them.
 *
 * The word, sm8750_scm_bridged, is PianoA830's, beside the lock's. While it is off begin and end make no call at all. */
#ifndef PIANO_SCM_BRIDGE_H
#define PIANO_SCM_BRIDGE_H
#include <stdint.h>
#include "Sm8750Scm.h"

enum { PianoScmBridgeEnableCmd = 0x1c, PianoScmBridgeDeleteCmd = 0x1d, PianoScmBridgeCreateCmd = 0x1e };
enum { PianoScmBridgeNotSupported = 4 };   /* SHMBRIDGE_RESULT_NOTSUPP */
#define PIANO_SCM_BRIDGE_RW 6ull           /* QCOM_SCM_PERM_RW, in the low bits of both addresses */
#define PIANO_SCM_BRIDGE_ONE_VM (1ull << 9)
#define PIANO_SCM_BRIDGE_HLOS 3ull

/* The word. Unknown: the enable call did not come back with an answer, so the secure world may be in either mode: a call that names a
 * buffer is then made only if its bridge can be. Linux has no such state: its driver does not start (below). */
enum { PianoScmBridgeOff = 0, PianoScmBridgeOn = 1, PianoScmBridgeUnknown = 2 };

/* 1: on, and *word says so. 0: this secure world has none (plain addresses are right). -1: refused, or no answer; r says how, and the
 * caller must not name a buffer to the secure world. As Linux: qcom_scm_shm_bridge_enable makes "no such call" and NOTSUPP
 * -EOPNOTSUPP, with which qcom_tzmem_init goes on without bridges; any other error fails qcom_tzmem_enable and with it the probe of
 * the whole SCM driver. */
static inline int piano_scm_bridge_enable(Sm8750Scm *scm, volatile uint32_t *word, Sm8750SmcResult *r)
{
    const uint64_t none[4] = {0, 0, 0, 0};
    const uint32_t now = __atomic_load_n(word, __ATOMIC_ACQUIRE);
    int available = 0;
    if (now) return now == PianoScmBridgeOn ? 1 : -1;
    if (Sm8750ScmIsAvailable(scm, Sm8750ScmSvcMp, PianoScmBridgeEnableCmd, &available, r) != Sm8750ScmOk) return -1;
    if (!available) return 0;
    __atomic_store_n(word, (uint32_t)PianoScmBridgeUnknown, __ATOMIC_RELEASE);
    const Sm8750ScmStatus status = Sm8750ScmCall(scm, SM8750_SCM_FID(0, Sm8750ScmSvcMp, PianoScmBridgeEnableCmd), 0, none, r);
    if (status == Sm8750ScmTimeout || status == Sm8750ScmWaitqError || status == Sm8750ScmIoError) return -1;
    if (status == Sm8750ScmOk && !r->x1) {
        __atomic_store_n(word, (uint32_t)PianoScmBridgeOn, __ATOMIC_RELEASE);
        return 1;
    }
    __atomic_store_n(word, (uint32_t)PianoScmBridgeOff, __ATOMIC_RELEASE);   /* an answer: they are not on */
    return status == Sm8750ScmOk && r->x1 == PianoScmBridgeNotSupported ? 0 : -1;
}

/* phys and bytes in whole 4 KiB pages. 0 and the handle, or -1. */
static inline int piano_scm_bridge_create(Sm8750Scm *scm, uint64_t phys, uint64_t bytes, uint64_t *handle, Sm8750SmcResult *r)
{
    const uint64_t args[4] = {phys | PIANO_SCM_BRIDGE_RW, phys | PIANO_SCM_BRIDGE_RW, bytes | PIANO_SCM_BRIDGE_ONE_VM, PIANO_SCM_BRIDGE_HLOS};
    *handle = 0;
    if (!bytes || ((phys | bytes) & 0xfff)) return -1;
    if (Sm8750ScmCall(scm, SM8750_SCM_FID(0, Sm8750ScmSvcMp, PianoScmBridgeCreateCmd), SM8750_SCM_ARGS(4, 0, 0, 0, 0), args, r) !=
        Sm8750ScmOk || r->x1) return -1;
    *handle = r->x2;
    return 0;
}

/* Around a call that names the buffer: 0 when it may be made. */
static inline int piano_scm_bridge_begin(Sm8750Scm *scm, const volatile uint32_t *word, uint64_t phys, uint64_t bytes, uint64_t *handle)
{
    Sm8750SmcResult r;
    *handle = 0;
    return __atomic_load_n(word, __ATOMIC_ACQUIRE) ? piano_scm_bridge_create(scm, phys, bytes, handle, &r) : 0;
}
/* 0: the secure world says the bridge is gone (or there was none). -1: it may still be there, so its pages must never go back to the
 * system: they would be open to the secure world under their next owner. */
static inline int piano_scm_bridge_end(Sm8750Scm *scm, uint64_t handle)
{
    const uint64_t args[4] = {handle, 0, 0, 0};
    Sm8750SmcResult r;
    if (!handle) return 0;
    if (Sm8750ScmCall(scm, SM8750_SCM_FID(0, Sm8750ScmSvcMp, PianoScmBridgeDeleteCmd), SM8750_SCM_ARGS(1, 0, 0, 0, 0), args, &r) !=
        Sm8750ScmOk) return -1;
    return r.x1 ? -1 : 0;
}

/* One call that names whole pages, with their bridge around it. The caller holds the kernel-wide lock. *made: the call was made, and
 * *status is its answer. 1: the pages may go back to the system. 0: they stay wired for good, because the call, the making of the
 * bridge or its deletion has no certain end. */
static inline int piano_scm_bridge_around(Sm8750Scm *scm, const volatile uint32_t *word, uint64_t phys, uint64_t bytes,
                                          Sm8750ScmStatus (*call)(void *context), void *context, int *made, Sm8750ScmStatus *status)
{
    const int needed = __atomic_load_n(word, __ATOMIC_ACQUIRE) != PianoScmBridgeOff;
    uint64_t handle = 0;
    *made = 0;
    *status = Sm8750ScmError;
    if (piano_scm_bridge_begin(scm, word, phys, bytes, &handle)) return 0;
    *made = 1;
    *status = call(context);
    if (*status == Sm8750ScmTimeout || *status == Sm8750ScmWaitqError || *status == Sm8750ScmIoError) return 0;
    if (needed && !handle) return 0;   /* a bridge without a handle cannot be deleted */
    return !piano_scm_bridge_end(scm, handle);
}

#ifdef __cplusplus
extern "C" volatile uint32_t sm8750_scm_bridged;   /* PianoA830's (board/PianoA830.cpp) */
#endif
#endif
