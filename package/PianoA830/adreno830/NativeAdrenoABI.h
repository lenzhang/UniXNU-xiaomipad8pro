/* SPDX-License-Identifier: MIT
 * ABI extension records from UniXNU/Adreno740 a8a41de.
 * Copyright (c) 2026 NativeAdreno contributors
 */
#ifndef NATIVE_ADRENO_ABI_H
#define NATIVE_ADRENO_ABI_H
#include <stdint.h>

/* Versioned kernel/user-client wire ABI for the native Adreno driver. This is
 * NOT the Metal, IOKit or Turnip ABI and it does not describe an ioctl. The
 * IOKit service will copy exactly these fixed-size records across its external
 * methods. All fields are little endian; both participants are ARM64.
 * Submit carries executable IBs plus a separately copied table of BO handles. */
enum {
    NativeAdrenoAbiVersion = 5,        /* 5: BoImport names the IOSurface (4: SubmitPins) */
    NativeAdrenoPluginOpenType = (NativeAdrenoAbiVersion << 16) | 0x4147,
    NativeAdrenoAbiMaxBuffers = 128,   /* a frame's IBs in one submission (Turnip splits a larger one) */
    NativeAdrenoAbiMaxBoBytesShift = 28, /* 256MiB per object */
    NativeAdrenoMethodQuery = 1,
    NativeAdrenoMethodBoAlloc = 2,
    NativeAdrenoMethodBoMap = 3,
    NativeAdrenoMethodBoFree = 4,
    NativeAdrenoMethodWaitFence = 6,
    NativeAdrenoMethodGetTimestamp = 7,
    NativeAdrenoMethodGetStatus = 8,
    NativeAdrenoMethodSetMetadata = 9,
    NativeAdrenoMethodGetMetadata = 10,
    NativeAdrenoMethodCreateQueue = 11,
    NativeAdrenoMethodCloseQueue = 12,
    NativeAdrenoMethodBoCpuMap = 13,
    NativeAdrenoMethodBoCpuUnmap = 14,
    NativeAdrenoMethodGetDeviceInfo = 15,
    NativeAdrenoMethodBoImport = 16,
    NativeAdrenoMethodSetPriority = 17,
    NativeAdrenoMethodNote = 18,
    NativeAdrenoMethodGetSurfaceGen = 20,
    NativeAdrenoMethodBoSetPurgeable = 21,
    NativeAdrenoMethodSubmitPins = 22,
    NativeAdrenoAbiMaxPins = 16384,    /* 128 KiB snapshot, plus at most 128 executable BOs */
    NativeAdrenoAbiMaxManifestAccesses = 40,
    NativeAdrenoAbiMaxManifestLegacyAccesses = 60,
    NativeAdrenoAbiMetadataBytes = 64,
    NativeAdrenoAbiMaxQueues = 8
};
/* Every binary built on this header (the kernel collection's PianoA830 and the Turnip KMD) carries this string; tooling/k27/
 * check-gpu-abi-match.py reads it from both and refuses an image whose pair differs. Not read by any code. Keep the number equal to
 * NativeAdrenoAbiVersion above (the check refuses a header where they differ). */
static const char NativeAdrenoAbiMarker[] __attribute__((used)) = "piano-a830-uc-abi=5";
struct NativeAdrenoAbiParams {
    uint32_t abi_version;
    uint32_t input_bits;          /* GPU VA bits below 2^input_bits */
    uint32_t output_bits;         /* physical address bits */
    uint32_t flags;               /* NativeAdrenoParams* */
    uint64_t max_bo_bytes;
};
enum {
    NativeAdrenoParamsHostImport = 1, /* BoImport pins the caller's own pages (an IOSurface's) as a BO */
    NativeAdrenoParamsGpuPrivate = 4, /* retired (IMPL-WP3: no GPU tier): never advertised; a GPU-private BoAlloc request is served like an ordinary BO */
    NativeAdrenoParamsSubmitManifestSeed = 16, /* tagged access entries and surface generation */
    NativeAdrenoParamsPurgeable = 32,         /* pageable owned BOs and Method 21 */
    NativeAdrenoParamsPinLimitShift = 16,
    NativeAdrenoParamsPinLimitMask = 0x7fff0000u  /* Bit 31 remains available for optional flags. */
};
enum { NativeAdrenoBoAllocGpuPrivate = 4 };
struct NativeAdrenoAbiBoAlloc {
    uint64_t bytes;               /* 4KiB multiple, <= max_bo_bytes */
    uint32_t align_log2;          /* 12..24 */
    uint32_t contiguous;          /* 0 ordinary, 1 contiguous, or the legacy GPU-private tag (treated as ordinary) */
};
struct NativeAdrenoAbiBoAllocReply {
    uint64_t handle;              /* opaque to userspace, nonzero */
};
/* Pins [address, address + bytes) of the CALLING task and makes it a BO (reply: NativeAdrenoAbiBoAllocReply). The pages stay wired
 * until BoFree; they keep the caller's own CPU mapping and cache mode, so the caller cleans its caches before GPU use and invalidates
 * them after GPU writes (the GPU maps them non-cacheable). An imported BO has no CPU-map token. */
struct NativeAdrenoAbiBoImport {
    uint64_t address;             /* 4KiB aligned */
    uint64_t bytes;               /* 4KiB multiple, <= max_bo_bytes */
    uint64_t surface_id;          /* IOSurfaceGetID of the surface the pages belong to, 0: ordinary memory. A CPU lock of that
                                   * surface, in any process, then waits for the submitted jobs that write this BO. An id the
                                   * calling task cannot look up refuses the import. */
};
struct NativeAdrenoAbiBoMap {
    uint64_t handle;
    uint64_t iova;                /* 4KiB aligned, inside the mounted aperture */
    uint32_t permissions;         /* bit0 read, bit1 write; read required */
    uint32_t writeback;           /* 0 normal non-coherent, 1 WB/WA */
    uint32_t shareability;        /* 2 outer, 3 inner */
    uint32_t reserved;            /* zero */
};
struct NativeAdrenoAbiBoMapReply {
    uint64_t iova;
};
struct NativeAdrenoAbiBoFree {
    uint64_t handle;
};
enum {
    NativeAdrenoPurgeableKeepCurrent = 1,
    NativeAdrenoPurgeableNonVolatile = 2,
    NativeAdrenoPurgeableVolatile = 3,
    NativeAdrenoPurgeableEmpty = 4
};
struct NativeAdrenoAbiBoSetPurgeable {
    uint64_t handle;
    uint32_t state;
    uint32_t reserved;
};
struct NativeAdrenoAbiBoSetPurgeableReply {
    uint32_t previous_state;
    uint32_t reserved;
};
#ifdef __cplusplus
static_assert(sizeof(NativeAdrenoAbiBoSetPurgeable) == 16 &&
              __builtin_offsetof(NativeAdrenoAbiBoSetPurgeable, state) == 8 &&
              sizeof(NativeAdrenoAbiBoSetPurgeableReply) == 8, "ABI purgeable layout");
#else
_Static_assert(sizeof(struct NativeAdrenoAbiBoSetPurgeable) == 16 &&
               __builtin_offsetof(struct NativeAdrenoAbiBoSetPurgeable, state) == 8 &&
               sizeof(struct NativeAdrenoAbiBoSetPurgeableReply) == 8, "ABI purgeable layout");
#endif
struct NativeAdrenoAbiSubmitBuffer {
    uint64_t handle;
    uint64_t iova;
    uint64_t bytes;               /* 4-byte multiple, dword count = bytes/4 */
};
struct NativeAdrenoAbiSubmit {
    uint32_t buffer_count;        /* 1..NativeAdrenoAbiMaxBuffers */
    uint32_t pin_count;           /* number of uint64_t entries at pin_handles */
    uint64_t queue;               /* open queue; 0 is created by open() */
    uint64_t wait_fence;          /* zero or an earlier fence of this client */
    uint64_t wait_timeout_ns;     /* used only when wait_fence is nonzero */
    NativeAdrenoAbiSubmitBuffer buffers[NativeAdrenoAbiMaxBuffers];
};
enum {
    NativeAdrenoManifestFlagHasManifest   = 1u << 0,
    NativeAdrenoManifestFlagComplete      = 1u << 1,
    NativeAdrenoManifestFlagHasCpuTags    = 1u << 2,
    NativeAdrenoManifestFlagKnownMask     = 0x0000ff07u,
    NativeAdrenoManifestReasonShift       = 8,
    NativeAdrenoManifestReasonMask        = 0xffu,
    NativeAdrenoAccessFlagRead            = 1u << 30,
    NativeAdrenoAccessFlagWrite           = 1u << 31,
    NativeAdrenoAccessPageCountMask       = 0x3fffffffu
};
struct NativeAdrenoAbiSubmitAccessLegacy {
    uint64_t handle;
    uint32_t offset_pages;
    uint32_t pages_and_flags;
};
struct NativeAdrenoAbiSubmitAccess {
    uint64_t handle;
    uint32_t offset_pages;
    uint32_t pages_and_flags;
    uint64_t cpu_tag;
};
struct NativeAdrenoAbiSubmitManifest {
    struct NativeAdrenoAbiSubmit base;
    uint32_t manifest_flags;
    uint32_t access_count;
    uint64_t manifest_seq;
    /* With HasCpuTags clear, these same 960 bytes contain up to 60 legacy entries. */
    struct NativeAdrenoAbiSubmitAccess accesses[NativeAdrenoAbiMaxManifestAccesses];
};
/* pin_handles addresses base.pin_count uint64_t BO handles in the calling task.
 * Every handle must identify a mapped BO of this connection. Repeats and
 * executable BOs in the table are allowed. A zero count ignores the pointer.
 * A zeroed manifest requests conservative surface tracking. */
struct NativeAdrenoAbiSubmitPins {
    struct NativeAdrenoAbiSubmitManifest commands;
    uint64_t pin_handles;
};
struct NativeAdrenoAbiSurfaceGenQuery {
    uint64_t handle;
};
struct NativeAdrenoAbiSurfaceGenReply {
    uint64_t gen;                 /* high 32 bits: conservative write epoch; 0 if unavailable */
};
struct NativeAdrenoAbiMetadata {
    uint64_t handle;              /* object identity */
    uint32_t bytes;               /* set: length; get: requested capacity */
    uint32_t reserved;            /* zero */
    char text[NativeAdrenoAbiMetadataBytes]; /* raw bytes, not NUL terminated */
};
struct NativeAdrenoAbiSubmitReply {
    uint64_t fence;               /* nonzero CP timestamp value */
};
/* WaitFence only: recovery removed the job and it can no longer access its BOs.
 * This is a vendor-specific IOReturn, distinct from timeout and device loss. */
#define NativeAdrenoAbiFenceDiscarded ((int32_t)0xe3ff8001u)
struct NativeAdrenoAbiWaitFence {
    uint64_t fence;
    uint64_t timeout_ns;          /* 0 polls once */
};
struct NativeAdrenoAbiTimestamp {
    uint64_t ticks;               /* GPU always-on counter value */
};
struct NativeAdrenoAbiBoCpuMap {
    uint64_t handle;
};
struct NativeAdrenoAbiBoCpuMapReply {
    uint32_t token;               /* clientMemoryForType selector */
    uint32_t reserved;            /* zero */
    uint64_t bytes;               /* bytes the mapping covers */
};
struct NativeAdrenoAbiBoCpuUnmap {
    uint64_t handle;
    uint32_t token;               /* exactly the token returned by map */
    uint32_t reserved;            /* zero */
};
/* The Metal queue priorities requested for foreground and background GPU roles. */
struct NativeAdrenoAbiPriority {
    uint32_t foreground;          /* 0..5, 3 refused */
    uint32_t background;          /* 0..5 */
};
enum { NativeAdrenoNoteWords = 30, NativeAdrenoNotePass = 1, NativeAdrenoNotePipeline = 2 };
struct NativeAdrenoAbiNote {
    uint32_t kind;
    uint32_t count;               /* words used, <= NativeAdrenoNoteWords */
    uint32_t words[NativeAdrenoNoteWords];
};
struct NativeAdrenoAbiQueue {
    uint64_t queue;               /* zero for create, an open id for close */
};
struct NativeAdrenoAbiQueueReply {
    uint64_t queue;               /* nonzero id of the created queue */
};
struct NativeAdrenoAbiStatus {
    uint64_t faults;              /* monotonic; change means context lost */
    uint64_t suspends;            /* monotonic suspend/reset count */
};
/* Fixed facts of the mounted GPU that the Vulkan driver needs and cannot derive: all come from the board code, which takes
 * them from the pinned sources (a6xx catalog, UBWC config, the programmed UCHE ranges), never from a guess. */
enum {
    NativeAdrenoDeviceClientIova = 1,     /* flags: the client chooses BO addresses (BoMap iova) */
    NativeAdrenoDeviceCachedCoherent = 2, /* flags: unused until IO-coherent BO memory exists */
    NativeAdrenoDeviceRaytracing = 4      /* flags: CX_MISC_SW_FUSE_VALUE.RAYTRACING was set at S2 */
};
struct NativeAdrenoAbiDeviceInfo {
    uint32_t chip_id;             /* ADRENO_CHIPID, e.g. 0x43050a01 */
    uint32_t gmem_bytes;
    uint64_t gmem_base;           /* UCHE GMEM window start (GPU address) */
    uint64_t uche_trap_base;
    uint64_t va_start;            /* first GPU address the client may map */
    uint64_t va_size;
    uint32_t highest_bank_bit;
    uint32_t ubwc_swizzle;        /* bit0 level 1, bit1 level 2, bit2 level 3 */
    uint32_t macrotile_mode;      /* 0 four channel, 1 eight channel */
    uint32_t ubwc_version;        /* encoder version, 4 for UBWC 4.0 */
    uint32_t flags;
    uint32_t reserved;            /* zero */
};
#if defined(__cplusplus)
static_assert(sizeof(NativeAdrenoAbiPriority) == 8 && __builtin_offsetof(NativeAdrenoAbiPriority, background) == 4,
              "ABI priority layout");
static_assert(sizeof(NativeAdrenoAbiNote) == 128 && __builtin_offsetof(NativeAdrenoAbiNote, words) == 8,
              "ABI note layout");
static_assert(sizeof(NativeAdrenoAbiSubmitAccessLegacy) == 16 && sizeof(NativeAdrenoAbiSubmitAccess) == 24 &&
              __builtin_offsetof(NativeAdrenoAbiSubmitAccess, cpu_tag) == 16, "ABI manifest access layout");
static_assert(sizeof(NativeAdrenoAbiSubmitAccessLegacy) * NativeAdrenoAbiMaxManifestLegacyAccesses ==
              sizeof(NativeAdrenoAbiSubmitAccess) * NativeAdrenoAbiMaxManifestAccesses, "manifest payload parity");
static_assert(sizeof(NativeAdrenoAbiSubmitManifest) == 4080 &&
              __builtin_offsetof(NativeAdrenoAbiSubmitManifest, manifest_flags) == 3104 &&
              __builtin_offsetof(NativeAdrenoAbiSubmitManifest, accesses) == 3120, "submit command and access layout");
static_assert(sizeof(NativeAdrenoAbiSubmitPins) == 4088 &&
              __builtin_offsetof(NativeAdrenoAbiSubmitPins, pin_handles) == 4080, "ABI submit layout");
static_assert(NativeAdrenoAbiMaxPins <= (NativeAdrenoParamsPinLimitMask >> NativeAdrenoParamsPinLimitShift),
              "Query pin limit fits flags");
static_assert(sizeof(NativeAdrenoAbiSurfaceGenQuery) == 8 && sizeof(NativeAdrenoAbiSurfaceGenReply) == 8,
              "ABI surface generation layout");
static_assert(sizeof(NativeAdrenoAbiDeviceInfo) == 64, "ABI device info layout");
static_assert(sizeof(NativeAdrenoAbiParams) == 24, "ABI params layout");
static_assert(sizeof(NativeAdrenoAbiBoAlloc) == 16, "ABI alloc layout");
static_assert(sizeof(NativeAdrenoAbiBoMap) == 32, "ABI map layout");
static_assert(sizeof(NativeAdrenoAbiBoImport) == 24, "ABI import layout");
static_assert(sizeof(NativeAdrenoAbiSubmitBuffer) == 24, "ABI buffer layout");
static_assert(sizeof(NativeAdrenoAbiSubmit) == 32 + 24 * NativeAdrenoAbiMaxBuffers, "executable IB list layout");
static_assert(sizeof(NativeAdrenoAbiBoCpuMap) == 8, "ABI cpu map layout");
static_assert(sizeof(NativeAdrenoAbiBoCpuMapReply) == 16, "ABI cpu map reply layout");
static_assert(sizeof(NativeAdrenoAbiBoCpuUnmap) == 16, "ABI cpu unmap layout");
static_assert(sizeof(NativeAdrenoAbiQueue) == 8, "ABI queue layout");
static_assert(sizeof(NativeAdrenoAbiQueueReply) == 8, "ABI queue reply layout");
static_assert(sizeof(NativeAdrenoAbiMetadata) == 80, "ABI metadata layout");
static_assert(sizeof(NativeAdrenoAbiWaitFence) == 16, "ABI wait layout");
static_assert(sizeof(NativeAdrenoAbiTimestamp) == 8, "ABI timestamp layout");
static_assert(sizeof(NativeAdrenoAbiStatus) == 16, "ABI status layout");
#endif
#endif
