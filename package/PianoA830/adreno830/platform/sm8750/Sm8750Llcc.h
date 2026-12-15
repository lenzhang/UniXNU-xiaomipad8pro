/* SPDX-License-Identifier: MIT */
#ifndef SM8750_LLCC_H
#define SM8750_LLCC_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* SM8750 v6 LLCC, following Linux llcc-qcom.c. Bank 0 supplies the bank count. Reads from the broadcast-OR alias
 * aggregate all banks with OR and writes through OR reach every bank. The broadcast-AND window (0x26c00000) is not
 * granted to the piano guest and is never accessed; its enum value and physical constant remain for DT/audit callers.
 * An EL2-denied raw MMIO access can abort the guest. The callback status only covers errors returned to the caller. */
enum {Sm8750LlccChannel0, Sm8750LlccBroadcastOr, Sm8750LlccBroadcastAnd, Sm8750LlccBlocks};

enum {
    Sm8750LlccChannel0Phys = 0x24800000,
    Sm8750LlccBroadcastOrPhys = 0x26800000,
    Sm8750LlccBroadcastAndPhys = 0x26c00000,
    Sm8750LlccWindowBytes = 0x200000,
    Sm8750LlccCommonHwInfo = 0x64000,
    Sm8750LlccCommonStatus0 = 0x6400c,
    Sm8750LlccVersion6 = 0x06000000,
    Sm8750LlccBankCount = 4,

    Sm8750LlccAttr0Base = 0x41000,
    Sm8750LlccAttr1Base = 0x41008,
    Sm8750LlccAttr2Base = 0x41010,
    Sm8750LlccAttr3Base = 0x41014,
    Sm8750LlccAttrStride = 64,
    Sm8750LlccStaleEn = 0x42008,
    Sm8750LlccStaleCapEn = 0x42010,
    Sm8750LlccMru0 = 0x42018,
    Sm8750LlccMru1 = 0x42020,
    Sm8750LlccAlloc0 = 0x42028,
    Sm8750LlccAlloc1 = 0x42030,
    Sm8750LlccAlloc2 = 0x42038,
    Sm8750LlccAlloc3 = 0x42040,
    Sm8750LlccWrsEn = 0x42080,
    Sm8750LlccWrsCacheableEn = 0x42088,

    Sm8750LlccActCtrlStride = 0x1000,
    Sm8750LlccStatusOffset = 4,
    Sm8750LlccActClearOffset = 8,
    Sm8750LlccActTrig = 1u << 0,
    Sm8750LlccOpcodeActivate = 1u << 1,
    Sm8750LlccOpcodeDeactivate = 2u << 1,
    Sm8750LlccStatusActive = 1u << 0,
    Sm8750LlccStatusDeactive = 1u << 1,
    Sm8750LlccStatusActComplete = 1u << 4,
    Sm8750LlccActClear = 1,
    Sm8750LlccPollUs = 100,

    Sm8750LlccSliceGpu = 9,
    Sm8750LlccSliceGpuHtw = 11,
};

typedef enum {
    Sm8750LlccOk,
    Sm8750LlccArgument,
    Sm8750LlccIoError,
    Sm8750LlccUnsupported,
    Sm8750LlccReadback,
    Sm8750LlccTimeout,
    Sm8750LlccPolicy,
} Sm8750LlccStatus;

typedef enum {
    Sm8750LlccStepNone,
    Sm8750LlccStepVersion,
    Sm8750LlccStepBanks,
    Sm8750LlccStepSurvey,
    Sm8750LlccStepAttributes,
    Sm8750LlccStepShared,
    Sm8750LlccStepTrigger,
    Sm8750LlccStepComplete,
    Sm8750LlccStepState,
    Sm8750LlccStepClear,
} Sm8750LlccStep;

typedef struct {
    uint32_t step, slice, block, offset, value, expect;
    Sm8750LlccStatus status;
} Sm8750LlccTrace;

typedef struct {
    uint32_t any, all;   /* OR view (`all` stays 0; the broadcast-AND window is never read) */
    unsigned valid;     /* bit 0: OR read succeeded; bit 1: unused (AND never read) */
} Sm8750LlccWord;

enum {
    Sm8750LlccSharedWrs,
    Sm8750LlccSharedWrsCacheable,
    Sm8750LlccSharedAlloc3,
    Sm8750LlccSharedStaleEn,
    Sm8750LlccSharedStaleCapEn,
    Sm8750LlccSharedMru0,
    Sm8750LlccSharedMru1,
    Sm8750LlccSharedAlloc0,
    Sm8750LlccSharedAlloc1,
    Sm8750LlccSharedAlloc2,
    Sm8750LlccSharedCount = 10,
};

typedef struct {
    Sm8750LlccWord attr[2][4];  /* SCID 9 then 11 */
    Sm8750LlccWord shared[Sm8750LlccSharedCount];
    Sm8750LlccWord trp[2];
} Sm8750LlccSnapshot;

typedef struct {
    uint32_t version, status0, banks;
    unsigned identified, ready;
    uint32_t active, unknown, owned;   /* last verified active, uncertain current state, and driver-owned/attempted votes */
    uint32_t changed;                 /* attempted configuration writes in this transaction */
    uint32_t rollback_count;          /* cumulative number of rollback transactions */
    uint32_t rollback_slices;         /* slices deactivated or attempted by the last rollback */
    Sm8750LlccStatus rollback_status[2];
    Sm8750LlccSnapshot pre, post;
    Sm8750LlccTrace trace, rollback;
} Sm8750Llcc;

typedef struct {
    void *cookie;
    int (*read32)(void *cookie, unsigned block, uint32_t offset, uint32_t *value);
    int (*write32)(void *cookie, unsigned block, uint32_t offset, uint32_t value);
    int (*delay_us)(void *cookie, unsigned microseconds);
    void (*surveyed)(void *cookie, const Sm8750Llcc *llcc);  /* optional, before any mutation */
} Sm8750LlccIo;

/* The read-only audit maps this block's window instead of `block`. The broadcast-AND window (0x26c00000) is not granted to
 * the piano guest: its first load aborted pad2 (2026-12-14). Neither InspectGpu nor EnableGpu requests the AND block; this
 * helper stays as a guard so the board readback never maps or loads 0x26c00000 even if asked. */
static inline unsigned Sm8750LlccReadbackBlock(unsigned block)
{
    return block == Sm8750LlccBroadcastAnd ? Sm8750LlccBroadcastOr : block;
}

/* Read-only first-use evidence. Uses the same offsets and admission checks as EnableGpu and never grants routing. */
Sm8750LlccStatus Sm8750LlccInspectGpu(const Sm8750LlccIo *, Sm8750Llcc *);

/* Keep one zero-initialized record across starts. Recheck hardware and policy on every start. A successful enable
 * remains provisional until GBIF is verified. Abort restores its changes. Disable drops driver-owned votes after
 * the GPU is quiesced and leaves the validated SCT configuration available for the next start. */
Sm8750LlccStatus Sm8750LlccEnableGpu(const Sm8750LlccIo *, Sm8750Llcc *);
void Sm8750LlccCommitGpu(Sm8750Llcc *);
void Sm8750LlccAbortGpu(const Sm8750LlccIo *, Sm8750Llcc *);
Sm8750LlccStatus Sm8750LlccDisableGpu(const Sm8750LlccIo *, Sm8750Llcc *);
int Sm8750LlccGpuScid(const Sm8750Llcc *);

typedef enum {
    Sm8750LlccCpussUnavailable,
    Sm8750LlccCpussOk,
    Sm8750LlccCpussFirmwareActive,
    Sm8750LlccCpussTimeout,
    Sm8750LlccCpussMismatch,
} Sm8750LlccCpussResult;

typedef struct {
    uint32_t trp_status, attr[4], wrs;
    uint32_t algo;  /* SCID 1 bits packed in ascending register order, stale enable in bit 0 */
    Sm8750LlccCpussResult result;
} Sm8750LlccCpuss;

typedef void (*Sm8750LlccLog)(const char *format, ...) __attribute__((format(printf, 1, 2)));

/* Once on the four-bank SM8750. Serialize access to the shared LLCC words with the GPU transactions.
 * The optional log is synchronous and receives the PRE evidence before any configuration write. */
void Sm8750LlccEnableCpuss(const Sm8750LlccIo *, Sm8750LlccCpuss *, Sm8750LlccLog);
Sm8750LlccStatus Sm8750LlccSetCpussWrs(const Sm8750LlccIo *, Sm8750LlccCpuss *, int enable);
const char *Sm8750LlccCpussResultName(Sm8750LlccCpussResult);

#ifdef __cplusplus
}
#endif
#endif
