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
 * The word, sm8750_scm_bridged, is PianoA830's, beside the lock's. While it is 0 begin and end make no call at all. */
#ifndef PIANO_SCM_BRIDGE_H
#define PIANO_SCM_BRIDGE_H
#include <stdint.h>
#include "Sm8750Scm.h"

enum { PianoScmBridgeEnableCmd = 0x1c, PianoScmBridgeDeleteCmd = 0x1d, PianoScmBridgeCreateCmd = 0x1e };
enum { PianoScmBridgeNotSupported = 4 };   /* SHMBRIDGE_RESULT_NOTSUPP */
#define PIANO_SCM_BRIDGE_RW 6ull           /* QCOM_SCM_PERM_RW, in the low bits of both addresses */
#define PIANO_SCM_BRIDGE_ONE_VM (1ull << 9)
#define PIANO_SCM_BRIDGE_HLOS 3ull

/* 1: on, and *word says so. 0: this secure world has none (plain addresses are right). -1: refused; r says how. */
static inline int piano_scm_bridge_enable(Sm8750Scm *scm, volatile uint32_t *word, Sm8750SmcResult *r)
{
    const uint64_t none[4] = {0, 0, 0, 0};
    int available = 0;
    if (__atomic_load_n(word, __ATOMIC_ACQUIRE)) return 1;
    if (Sm8750ScmIsAvailable(scm, Sm8750ScmSvcMp, PianoScmBridgeEnableCmd, &available, r) != Sm8750ScmOk) return -1;
    if (!available) return 0;
    if (Sm8750ScmCall(scm, SM8750_SCM_FID(0, Sm8750ScmSvcMp, PianoScmBridgeEnableCmd), 0, none, r) != Sm8750ScmOk) return -1;
    if (r->x1 == PianoScmBridgeNotSupported) return 0;
    if (r->x1) return -1;
    __atomic_store_n(word, 1u, __ATOMIC_RELEASE);
    return 1;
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
/* Before the buffer's pages go back to the system (not for a call whose end is not known: its page stays, bridge and all). */
static inline void piano_scm_bridge_end(Sm8750Scm *scm, uint64_t handle)
{
    const uint64_t args[4] = {handle, 0, 0, 0};
    Sm8750SmcResult r;
    if (handle) (void)Sm8750ScmCall(scm, SM8750_SCM_FID(0, Sm8750ScmSvcMp, PianoScmBridgeDeleteCmd), SM8750_SCM_ARGS(1, 0, 0, 0, 0), args, &r);
}

#ifdef __cplusplus
extern "C" volatile uint32_t sm8750_scm_bridged;   /* PianoA830's (board/PianoA830.cpp) */
#endif
#endif
