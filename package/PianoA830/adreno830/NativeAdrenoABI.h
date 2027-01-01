/* SPDX-License-Identifier: MIT
 * ABI extension records from UniXNU/Adreno740 a8a41de.
 * Copyright (c) 2026 NativeAdreno contributors
 */
#ifndef NATIVE_ADRENO_ABI_H
#define NATIVE_ADRENO_ABI_H
#include <stdint.h>

/* The Metal bundle selector is part of this ABI, not an independent install
 * setting. IOGPU appends ".bundle" to the kernel's MetalPluginName. */
#define NATIVE_ADRENO_ABI_VERSION 6
#define NATIVE_ADRENO_STR_(x) #x
#define NATIVE_ADRENO_STR(x) NATIVE_ADRENO_STR_(x)
#if NATIVE_ADRENO_ABI_VERSION >= 6
#define NATIVE_ADRENO_PLUGIN_NAME "NativeAdrenoMetal" NATIVE_ADRENO_STR(NATIVE_ADRENO_ABI_VERSION)
#else
#define NATIVE_ADRENO_PLUGIN_NAME "NativeAdrenoMetal"
#endif
#define NATIVE_ADRENO_PLUGIN_CLASS_NAME "NativeAdrenoMetalDevice"

/* Versioned kernel/user-client wire ABI for the native Adreno driver. This is
 * NOT the Metal, IOKit or Turnip ABI and it does not describe an ioctl. The
 * IOKit service will copy exactly these records across its external methods; all
 * are fixed-size except SubmitJob's. All fields are little endian; both participants are ARM64.
 * SubmitJob is one variable-length record (header, executable IBs, access manifest, BO handles to pin) copied in once, with the
 * job's transient charge in its header. */
enum {
    NativeAdrenoAbiVersion = NATIVE_ADRENO_ABI_VERSION, /* 6: one variable-length SubmitJob with pins and transient charge (5: BoImport names the IOSurface) */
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
    NativeAdrenoMethodGetTransientInfo = 22,
    NativeAdrenoMethodSubmitJob = 23,
    /* Optional, outside NativeAdrenoAbiVersion (no record of the versioned methods changes): a kernel without it answers
     * kIOReturnUnsupported and the client runs without performance counters. See NativeAdrenoAbiPerfCounters. */
    NativeAdrenoMethodPerfCounters = 24,
    /* Optional in the same way: only for a kernel that answers NativeAdrenoParamsSparse. See NativeAdrenoAbiBoBind. */
    NativeAdrenoMethodBoBind = 25,
    /* Optional as PerfCounters is: a kernel without it answers kIOReturnUnsupported and the client computes without the hold. See
     * NativeAdrenoAbiComputeHold. */
    NativeAdrenoMethodComputeHold = 26,
    NativeAdrenoAbiComputeHoldMaxMs = 10000,
    NativeAdrenoAbiMaxBindRanges = 128,
    NativeAdrenoAbiPerfMaxEntries = 16,
    NativeAdrenoAbiMaxPins = 16384,    /* 128 KiB snapshot, plus at most 128 executable BOs */
    NativeAdrenoAbiMaxAccesses = 60,   /* access manifest entries in one SubmitJob */
    NativeAdrenoAbiMetadataBytes = 64,
    NativeAdrenoAbiMaxQueues = 1020    /* a connection's queues with queue 0, as the donor's: two slots of its 2040 each */
};
/* Every binary built on this header (the kernel collection's PianoA830 and the Turnip KMD) carries this string; tooling/k27/
 * check-gpu-abi-match.py reads it from both and refuses an image whose pair differs. Not read by any code. Keep the number equal to
 * NativeAdrenoAbiVersion above (the check refuses a header where they differ). */
static const char NativeAdrenoAbiMarker[] __attribute__((used)) = "piano-a830-uc-abi=" NATIVE_ADRENO_STR(NATIVE_ADRENO_ABI_VERSION);
#ifdef __cplusplus
static_assert(NativeAdrenoAbiVersion == NATIVE_ADRENO_ABI_VERSION &&
              sizeof(NativeAdrenoAbiMarker) == sizeof("piano-a830-uc-abi=" NATIVE_ADRENO_STR(NATIVE_ADRENO_ABI_VERSION)) &&
              sizeof(NATIVE_ADRENO_PLUGIN_NAME) == (NATIVE_ADRENO_ABI_VERSION >= 6 ?
                                           sizeof("NativeAdrenoMetal" NATIVE_ADRENO_STR(NATIVE_ADRENO_ABI_VERSION)) :
                                           sizeof("NativeAdrenoMetal")),
              "ABI version, marker and Metal bundle name");
#else
_Static_assert(NativeAdrenoAbiVersion == NATIVE_ADRENO_ABI_VERSION &&
               sizeof(NativeAdrenoAbiMarker) == sizeof("piano-a830-uc-abi=" NATIVE_ADRENO_STR(NATIVE_ADRENO_ABI_VERSION)) &&
               sizeof(NATIVE_ADRENO_PLUGIN_NAME) == (NATIVE_ADRENO_ABI_VERSION >= 6 ?
                                           sizeof("NativeAdrenoMetal" NATIVE_ADRENO_STR(NATIVE_ADRENO_ABI_VERSION)) :
                                           sizeof("NativeAdrenoMetal")),
               "ABI version, marker and Metal bundle name");
#endif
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
    NativeAdrenoParamsBufferBegins = 64,      /* a SubmitJob buffer may carry NativeAdrenoSubmitBufferBegins */
    NativeAdrenoParamsPinLimitShift = 16,
    NativeAdrenoParamsPinLimitMask = 0x7fff0000u  /* Bit 31 remains available for optional flags. */
};
enum { NativeAdrenoBoAllocGpuPrivate = 4 };
/* In the same flags: a SubmitJob buffer may carry NativeAdrenoSubmitBufferLeave. */
enum { NativeAdrenoParamsBufferLeave = 128 };
/* In the same flags: BoAlloc makes sparse objects (NativeAdrenoBoAllocSparse) and BoBind gives them memory. */
enum { NativeAdrenoParamsSparse = 256 };
/* BoAlloc's contiguous tag for a sparse object: addresses without memory. Once BoMap placed it, each 4 KiB page reads as zeros and loses
 * what the GPU writes, until BoBind gives it a page of another object. It has no CPU mapping. */
enum { NativeAdrenoBoAllocSparse = 8 };
struct NativeAdrenoAbiBoAlloc {
    uint64_t bytes;               /* 4KiB multiple, <= max_bo_bytes */
    uint32_t align_log2;          /* 12..24 */
    uint32_t contiguous;          /* 0 ordinary, 1 contiguous, the legacy GPU-private tag (treated as ordinary) or NativeAdrenoBoAllocSparse */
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
/* BoBind (method 25): the ranges of a mapped sparse object get the pages of another object of this connection, or none (memory 0: zeros
 * again). Wait for jobs using those pages first. Busy while any ring may still have work reaching the old pages, retry after
 * retirement. All or nothing. Memory stays as long as a page of it is bound, whenever its handle is freed. */
struct NativeAdrenoAbiBindRange {
    uint32_t page;                /* of the sparse object; ascending, no page twice */
    uint32_t memory_page;         /* the first page of the memory object; zero without one */
    uint32_t pages;
    uint32_t reserved;            /* zero */
};
struct NativeAdrenoAbiBoBind {
    uint64_t handle;              /* the sparse object, mapped */
    uint64_t memory;              /* an own object that is neither sparse nor imported; 0: none */
    uint32_t count;               /* 1..NativeAdrenoAbiMaxBindRanges */
    uint32_t reserved;            /* zero */
    struct NativeAdrenoAbiBindRange ranges[NativeAdrenoAbiMaxBindRanges];
};
#ifdef __cplusplus
static_assert(sizeof(NativeAdrenoAbiBindRange) == 16 && sizeof(NativeAdrenoAbiBoBind) == 2072, "ABI bind layout");
#else
_Static_assert(sizeof(struct NativeAdrenoAbiBindRange) == 16 && sizeof(struct NativeAdrenoAbiBoBind) == 2072, "ABI bind layout");
#endif
/* ComputeHold (method 26): this connection holds the GPU ready for work that comes in bursts, which neither the frequency governor nor
 * the idle states see as load. While the lease is live the GPU's clock is at least the floor asked for (every thermal, battery and
 * Low Power ceiling still wins), the GPU does not slumber and GX stays powered between the bursts. A call replaces the connection's
 * lease; the client renews it every few seconds while it computes. The lease ends when hold_ms is over, at a call with a zero in
 * either field, and when the connection closes (an exit or a crash included). Of several connections' leases the highest floor
 * counts. A system sleep does not wait for a lease; what is left of it applies again after the wake. No reply.
 * kIOReturnBadArgument: hold_ms above NativeAdrenoAbiComputeHoldMaxMs; kIOReturnNoResources: 16 other connections hold a lease now;
 * kIOReturnNotReady: the GPU's governor has not started. */
struct NativeAdrenoAbiComputeHold {
    uint32_t mhz_or_level;        /* 0: release now; 1..16: a GMU level (beyond the table: its top); above 16: a floor in MHz */
    uint32_t hold_ms;             /* 0: release now; else the lease's length from this call, at most NativeAdrenoAbiComputeHoldMaxMs */
};
#ifdef __cplusplus
static_assert(sizeof(NativeAdrenoAbiComputeHold) == 8 && NativeAdrenoMethodComputeHold == 26, "ABI compute hold layout");
#else
_Static_assert(sizeof(struct NativeAdrenoAbiComputeHold) == 8 && NativeAdrenoMethodComputeHold == 26, "ABI compute hold layout");
#endif
enum {
    NativeAdrenoPurgeableKeepCurrent = 1,
    NativeAdrenoPurgeableNonVolatile = 2,
    NativeAdrenoPurgeableVolatile = 3,
    NativeAdrenoPurgeableEmpty = 4
};
/* NativeAdrenoMethodPerfCounters: the kernel programs performance-counter selects for this connection (the selects are
 * protected from command streams) and answers each counter's register offsets, which the client's command stream reads with
 * CP_REG_TO_MEM. op Get reserves count entries {group, countable} (group: Mesa's a8xx_perfcntr_groups index), sharing a
 * counter that already counts the same countable; op Put drops one reference per entry; a connection's references go
 * when it closes. All or nothing: on a refusal nothing changes and slots[i].status names the entry (A830Perfctr.h codes).
 * Only an allowlisted group, an allowed counter and a countable below the group's bound are ever programmed. */
enum {NativeAdrenoPerfGet = 1, NativeAdrenoPerfPut = 2,
      NativeAdrenoPerfDeferred = 1};   /* reply flag: the GPU was not up; the new selects are written at the next CP start */
struct NativeAdrenoAbiPerfEntry {
    uint16_t group;
    uint16_t countable;
};
struct NativeAdrenoAbiPerfCounters {
    uint32_t op;                  /* NativeAdrenoPerfGet / NativeAdrenoPerfPut */
    uint32_t count;               /* 1 .. NativeAdrenoAbiPerfMaxEntries */
    uint32_t reserved[2];         /* zero */
    struct NativeAdrenoAbiPerfEntry entries[16];
};
struct NativeAdrenoAbiPerfSlot {
    uint16_t lo, hi;              /* counter register dword offsets (64-bit counter: lo, lo + 1) */
    uint8_t status;               /* 0 granted; else the refusal */
    uint8_t counter;              /* index within the group */
    uint16_t reserved;
};
struct NativeAdrenoAbiPerfCountersReply {
    uint32_t count;               /* entries answered */
    uint32_t generation;          /* changes whenever the programmed set changes */
    uint32_t reapplies;           /* CP starts that programmed the set again (counters restart from 0 after one) */
    uint16_t active;              /* counters counting for all connections */
    uint16_t flags;               /* NativeAdrenoPerfDeferred */
    struct NativeAdrenoAbiPerfSlot slots[16];
};
#ifdef __cplusplus
static_assert(sizeof(NativeAdrenoAbiPerfCounters) == 80 && sizeof(NativeAdrenoAbiPerfSlot) == 8 &&
              sizeof(NativeAdrenoAbiPerfCountersReply) == 144 && NativeAdrenoAbiPerfMaxEntries == 16, "ABI perf counters layout");
#else
_Static_assert(sizeof(struct NativeAdrenoAbiPerfCounters) == 80 && sizeof(struct NativeAdrenoAbiPerfSlot) == 8 &&
               sizeof(struct NativeAdrenoAbiPerfCountersReply) == 144, "ABI perf counters layout");
#endif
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
/* Bit 1 of a SubmitJob buffer's bytes: another program's job may interrupt this buffer, between two workgroups of a dispatch, too. The CP
 * does not keep all state then, so this is only for buffers that render no tiles, or that say with CP_SET_AMBLE (BIN_PREAMBLE_AMBLE_TYPE)
 * how to restore the rest between two of them (Mesa adreno_pm4.xml). A job is never left inside a buffer without the mark, only when it
 * is over. For a kernel that answers NativeAdrenoParamsBufferLeave; another one refuses the size. */
enum { NativeAdrenoSubmitBufferLeave = 2 };
struct NativeAdrenoAbiSubmitBuffer {
    uint64_t handle;
    uint64_t iova;
    uint64_t bytes;               /* 4-byte multiple, dword count = bytes/4; bit 0: NativeAdrenoSubmitBufferBegins */
};
/* The buffer begins a command buffer: first of all it says which threads it runs on. The threads wait for each other in front of it, for
 * the CP can leave BR's buffer only while BV is in none. Only for a kernel that answers NativeAdrenoParamsBufferBegins; without it a job is
 * left inside its last command buffer. */
enum { NativeAdrenoSubmitBufferBegins = 1 };
/* SubmitJob (method 23) is this header followed, packed in this order, by buffer_count NativeAdrenoAbiSubmitBuffer (the executable
 * IBs), access_count NativeAdrenoAbiSubmitAccess (the access manifest) and pin_count uint64_t BO handles (the pin table). The record
 * is exactly NativeAdrenoAbiSubmitJobBytes(buffer_count, access_count, pin_count) bytes; any other size is refused. A record of up to
 * NativeAdrenoAbiInbandSubmitJobBytes travels in band after the 8-byte tunnel header; a larger one goes out of line (IOKit's
 * structure input descriptor, the same tunnel header in front). Every pinned handle must identify a mapped BO of this connection;
 * repeats and executable BOs in the table are allowed. The job holds every BO it names (IBs and pins) until it retires.
 * transient_bytes is charged against the ring-wide overlap budget (GetTransientInfo) from the ring commit until the job retires;
 * it may not exceed the distinct bytes of the BOs the job holds. A zero access_count requests conservative surface tracking: every
 * surface the job may write counts as written for a CPU lock. Without NativeAdrenoManifestFlagComplete it is the same, but the writes
 * the accesses do name are certain: they move the surface's seed (IOSurfaceGetSeed). */
struct NativeAdrenoAbiSubmitJob {
    uint32_t buffer_count;        /* 1..NativeAdrenoAbiMaxBuffers */
    uint32_t access_count;        /* 0..NativeAdrenoAbiMaxAccesses */
    uint32_t pin_count;           /* 0..the Query pin limit (NativeAdrenoParamsPinLimit*) */
    uint32_t manifest_flags;      /* NativeAdrenoManifestFlag* */
    uint64_t queue;               /* open queue; 0 is created by open() */
    uint64_t wait_fence;          /* zero or an earlier fence of this client */
    uint64_t transient_bytes;     /* the job's temporary BO bytes (the ring-wide overlap charge) */
    uint64_t manifest_seq;        /* the client's own sequence, for its trace; not read by the kernel */
};
enum {
    NativeAdrenoManifestFlagHasManifest   = 1u << 0,
    NativeAdrenoManifestFlagComplete      = 1u << 1,
    NativeAdrenoManifestFlagKnownMask     = 0x0000ff03u,
    NativeAdrenoManifestReasonShift       = 8,
    NativeAdrenoManifestReasonMask        = 0xffu,
    NativeAdrenoAccessFlagRead            = 1u << 30,
    NativeAdrenoAccessFlagWrite           = 1u << 31,
    NativeAdrenoAccessPageCountMask       = 0x3fffffffu
};
struct NativeAdrenoAbiSubmitAccess {
    uint64_t handle;
    uint32_t offset_pages;
    uint32_t pages_and_flags;
    uint64_t cpu_tag;
};
enum {
    NativeAdrenoAbiSubmitJobHeaderBytes = 48,
    NativeAdrenoAbiInbandSubmitJobBytes = 4096 - 8,   /* XNU's in-band structure input (io_struct_inband_t) less the tunnel header */
    NativeAdrenoAbiMaxSubmitJobBytes = 48 + 24 * NativeAdrenoAbiMaxBuffers + 24 * NativeAdrenoAbiMaxAccesses + 8 * NativeAdrenoAbiMaxPins
};
/* Bytes of a SubmitJob record with these counts (no overflow for any 32-bit counts). */
#ifdef __cplusplus
constexpr
#endif
static inline uint64_t NativeAdrenoAbiSubmitJobBytes(uint32_t buffer_count, uint32_t access_count, uint32_t pin_count)
{
    return (uint64_t)NativeAdrenoAbiSubmitJobHeaderBytes + 24ull * buffer_count + 24ull * access_count + 8ull * pin_count;
}
enum {
    NativeAdrenoPressureNormal = 0,
    NativeAdrenoPressureWarning = 1,
    NativeAdrenoPressureUrgent = 2,
    NativeAdrenoPressureCritical = 3
};
/* GetTransientInfo (method 22, no input): the overlap budget the next SubmitJob is admitted against. */
struct NativeAdrenoAbiTransientInfo {
    uint64_t overlap_bytes;       /* ring-wide budget at current pressure */
    uint64_t inflight_bytes;      /* ring-wide charge, including a sole oversized job */
    uint32_t job_slots;           /* current limit for this connection */
    uint32_t pressure;            /* NativeAdrenoPressure* */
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
/* BoFree's optional reply (output size 8; 0 keeps the older answer, kIOReturnBusy while a job or the display uses the object).
 * With it an object in use is accepted: its handle is gone at once, and the kernel unmaps and releases it after the last use. */
struct NativeAdrenoAbiBoFreeReply {
    uint64_t sequence;            /* 0: released, its GPU addresses may be mapped again; else once the progress page's reclaimed reached it */
};
/* The progress page (clientMemoryForType type NativeAdrenoProgressType, outside NativeAdrenoAbiVersion: no versioned record
 * changes). One page per connection, mapped read-only whatever the client asks for. It only says what the kernel has already
 * checked, so a fence it does not cover is answered by WaitFence, exactly as before the page existed.
 * completed and discarded are fences extended to 64 bits (low 32 bits: the fence). The kernel stores a discard before any
 * completion at or past it, so a reader that sees completed cover its fence also sees the discard. */
enum { NativeAdrenoProgressType = 0x5047 };   /* above every BO token (NativeAdrenoAbiMaxPins) */
struct NativeAdrenoAbiQueueProgress {
    uint64_t completed;           /* every fence of this queue up to here completed or was discarded; 0: none known */
    uint64_t discarded;           /* the newest discarded fence of this queue; 0: none. At or below it WaitFence has the answer */
};
struct NativeAdrenoAbiProgress {
    uint64_t generation;          /* the connection's, nonzero; 0 once it closed: nothing here may be used then */
    uint64_t reclaimed;           /* accepted frees finished (NativeAdrenoAbiBoFreeReply), in the order they were accepted */
    struct NativeAdrenoAbiQueueProgress queues[NativeAdrenoAbiMaxQueues];   /* by SubmitJob's queue */
    uint64_t issued;              /* the connection's newest fence, never behind any of its queues': a 32-bit fence is the last one up to here
                                   * with that number. Behind the queues, for a page has no room for one each. */
};
/* Whether the page proves that this fence of this queue completed. 0: unknown (pending, discarded, closed, or half the fence
 * range behind what the connection submitted last); ask WaitFence, which gives the exact outcome. */
static inline int NativeAdrenoAbiFenceSucceeded(const struct NativeAdrenoAbiProgress *page, uint64_t queue, uint64_t fence)
{
    if (!page || queue >= NativeAdrenoAbiMaxQueues || !fence || fence > UINT32_MAX)
        return 0;
    const struct NativeAdrenoAbiQueueProgress *const at = &page->queues[queue];
    /* From what was submitted, not from what completed: a queue can stand still while the numbers go around. */
    const uint64_t issued = __atomic_load_n(&page->issued, __ATOMIC_ACQUIRE);
    const uint32_t behind = (uint32_t)issued - (uint32_t)fence;
    if (behind > INT32_MAX || behind >= issued)
        return 0;
    if (__atomic_load_n(&at->completed, __ATOMIC_ACQUIRE) < issued - behind)
        return 0;
    if (__atomic_load_n(&at->discarded, __ATOMIC_ACQUIRE) >= issued - behind)
        return 0;
    return __atomic_load_n(&page->generation, __ATOMIC_ACQUIRE) != 0;
}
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
    NativeAdrenoDeviceRaytracing = 4,     /* flags: CX_MISC_SW_FUSE_VALUE.RAYTRACING was set at S2 */
    NativeAdrenoDeviceRenderServer = 8,   /* flags: this connection is the render server's (its window's size does not say so) */
    NativeAdrenoDeviceDesktopTiles = 16,  /* flags: the desktop's surfaces hold UBWC tiles, not rows (NativeGopDisplay GopDesktopTiles.h) */
    NativeAdrenoDeviceScaledTiles = 32    /* flags: so do those of a scaled desktop (SurfacePixels.h). A kernel without it reads rows there */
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
/* The read-only page with the completed fences: clientMemoryForType(NativeAdrenoFencePageType), mapped with kIOMapReadOnly.
 * A client reads it (NativeAdrenoAbiFencePoll) in place of a WaitFence call with no timeout. It asks WaitFence when the page cannot
 * decide: a flag is set, the fence was handed out before the last GPU reset, which may have discarded it, or it lies between the oldest
 * unfinished job and the newest finished one, for the four rings finish their jobs in any order (version 4). A connection outlives a
 * reset here, so the page names the fences to ask about (reset); the reference's version 2 names the connections instead (epoch). */
enum {
    NativeAdrenoFencePageType = 0x464Eu,  /* 'FN' clientMemoryForType selector */
    NativeAdrenoFencePageMagic = (uint32_t)('F') << 24 | (uint32_t)('N') << 16 |
                                 (uint32_t)('C') << 8 | (uint32_t)('1'),
    NativeAdrenoFencePageVersion = 4u,
    NativeAdrenoFenceFlagLost = 1u << 0,       /* A830Fence::markLost / NativeAdrenoPublish device_lost */
    NativeAdrenoFenceFlagPolling = 1u << 1,    /* A830Fence::polling(), IRQ off/polled, or a job is unfinished since a
                                                * quarter of the number range ago: fall back to WaitFence */
    NativeAdrenoFenceFlagRecovering = 1u << 2  /* recovery gate closed (g.gate.recovering): fall back to WaitFence */
};
struct NativeAdrenoAbiFencePage {
    uint32_t magic;       /* NativeAdrenoFencePageMagic, stored last with release semantics */
    uint32_t version;     /* NativeAdrenoFencePageVersion */
    uint32_t retired;     /* the newest fence with everything up to it completed (release-published) */
    uint32_t flags;       /* NativeAdrenoFenceFlag* (release-published) */
    uint32_t reset;       /* newest fence handed out before the last GPU reset; 0: none yet */
    uint32_t newest;      /* the newest fence that completed, whatever is unfinished before it (release-published) */
};
/* 1: the fence has completed. 0: not yet. -1: ask WaitFence. The fields are read again after retired: a reset raises a flag before
 * it moves either number and drops it after both. A fence a quarter of the number range away from the completed one may be from
 * the wrap before; WaitFence knows. */
static inline int NativeAdrenoAbiFencePoll(const struct NativeAdrenoAbiFencePage *page,uint32_t fence)
{
    if(!page || !fence || __atomic_load_n(&page->flags,__ATOMIC_ACQUIRE))return -1;
    const uint32_t reset=__atomic_load_n(&page->reset,__ATOMIC_ACQUIRE);
    const uint32_t retired=__atomic_load_n(&page->retired,__ATOMIC_ACQUIRE);
    const uint32_t newest=__atomic_load_n(&page->newest,__ATOMIC_ACQUIRE);
    if(__atomic_load_n(&page->flags,__ATOMIC_ACQUIRE) || __atomic_load_n(&page->reset,__ATOMIC_ACQUIRE)!=reset || !retired)return -1;
    if(reset && (int32_t)(fence-reset)<=0)return -1;
    if(retired-fence+0x3fffffffu>0x7ffffffeu)return -1;
    if((int32_t)(retired-fence)>=0)return 1;
    return (int32_t)(newest-fence)>=0?-1:0;
}
#if defined(__cplusplus)
static_assert(sizeof(NativeAdrenoAbiFencePage) == 24, "ABI fence page layout");
static_assert(sizeof(NativeAdrenoAbiPriority) == 8 && __builtin_offsetof(NativeAdrenoAbiPriority, background) == 4,
              "ABI priority layout");
static_assert(sizeof(NativeAdrenoAbiNote) == 128 && __builtin_offsetof(NativeAdrenoAbiNote, words) == 8,
              "ABI note layout");
static_assert(sizeof(NativeAdrenoAbiSubmitAccess) == 24 && __builtin_offsetof(NativeAdrenoAbiSubmitAccess, cpu_tag) == 16,
              "ABI manifest access layout");
static_assert(sizeof(NativeAdrenoAbiSubmitJob) == NativeAdrenoAbiSubmitJobHeaderBytes &&
              __builtin_offsetof(NativeAdrenoAbiSubmitJob, pin_count) == 8 &&
              __builtin_offsetof(NativeAdrenoAbiSubmitJob, queue) == 16 &&
              __builtin_offsetof(NativeAdrenoAbiSubmitJob, transient_bytes) == 32 &&
              __builtin_offsetof(NativeAdrenoAbiSubmitJob, manifest_seq) == 40, "ABI submit header layout");
static_assert(NativeAdrenoAbiMaxSubmitJobBytes == 135632 &&
              NativeAdrenoAbiSubmitJobBytes(NativeAdrenoAbiMaxBuffers, NativeAdrenoAbiMaxAccesses, NativeAdrenoAbiMaxPins) ==
              NativeAdrenoAbiMaxSubmitJobBytes, "largest SubmitJob record");
static_assert(sizeof(NativeAdrenoAbiTransientInfo) == 24, "ABI transient info layout");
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
static_assert(sizeof(NativeAdrenoAbiBoCpuMap) == 8, "ABI cpu map layout");
static_assert(sizeof(NativeAdrenoAbiBoCpuMapReply) == 16, "ABI cpu map reply layout");
static_assert(sizeof(NativeAdrenoAbiBoCpuUnmap) == 16, "ABI cpu unmap layout");
static_assert(sizeof(NativeAdrenoAbiQueue) == 8, "ABI queue layout");
static_assert(sizeof(NativeAdrenoAbiQueueReply) == 8, "ABI queue reply layout");
static_assert(sizeof(NativeAdrenoAbiMetadata) == 80, "ABI metadata layout");
static_assert(sizeof(NativeAdrenoAbiWaitFence) == 16, "ABI wait layout");
static_assert(sizeof(NativeAdrenoAbiTimestamp) == 8, "ABI timestamp layout");
static_assert(sizeof(NativeAdrenoAbiBoFreeReply) == 8, "ABI free reply layout");
static_assert(sizeof(NativeAdrenoAbiQueueProgress) == 16 && sizeof(NativeAdrenoAbiProgress) == 16 + 16 * 1020 + 8 &&
              sizeof(NativeAdrenoAbiProgress) <= 16384 &&
              __builtin_offsetof(NativeAdrenoAbiProgress, queues) == 16 && __builtin_offsetof(NativeAdrenoAbiProgress, issued) == 16336 &&
              uint32_t(NativeAdrenoProgressType) > uint32_t(NativeAdrenoAbiMaxPins), "ABI progress page layout");
static_assert(sizeof(NativeAdrenoAbiStatus) == 16, "ABI status layout");
#endif
#if defined(__cplusplus)
/* A submit's fixed parts as the client stages them and as the kernel decodes them (not a wire record: SubmitJob packs only the used
 * entries, see NativeAdrenoAbiSubmitJob). */
struct NativeAdrenoSubmitCommands {
    uint32_t buffer_count;
    uint32_t access_count;
    uint32_t manifest_flags;
    uint32_t reserved;
    uint64_t queue;
    uint64_t wait_fence;
    uint64_t manifest_seq;
    NativeAdrenoAbiSubmitBuffer buffers[NativeAdrenoAbiMaxBuffers];
    NativeAdrenoAbiSubmitAccess accesses[NativeAdrenoAbiMaxAccesses];
};
/* Packs one SubmitJob record into out[0, capacity): the header, the used buffers and accesses, then the pins. Returns its bytes, or 0
 * when a count is out of range or the record does not fit. */
static inline uint64_t NativeAdrenoEncodeSubmitJob(const NativeAdrenoSubmitCommands &commands, const uint64_t *pins,
                                                   uint32_t pin_count, uint64_t transient_bytes, void *out, uint64_t capacity)
{
    if (!commands.buffer_count || commands.buffer_count > NativeAdrenoAbiMaxBuffers ||
        commands.access_count > NativeAdrenoAbiMaxAccesses || pin_count > NativeAdrenoAbiMaxPins || (pin_count && !pins))
        return 0;
    const uint64_t bytes = NativeAdrenoAbiSubmitJobBytes(commands.buffer_count, commands.access_count, pin_count);
    if (bytes > capacity)
        return 0;
    const NativeAdrenoAbiSubmitJob head{commands.buffer_count, commands.access_count, pin_count, commands.manifest_flags,
                                        commands.queue, commands.wait_fence, transient_bytes, commands.manifest_seq};
    uint8_t *at = static_cast<uint8_t *>(out);
    __builtin_memcpy(at, &head, sizeof(head));
    at += sizeof(head);
    __builtin_memcpy(at, commands.buffers, commands.buffer_count * sizeof(NativeAdrenoAbiSubmitBuffer));
    at += commands.buffer_count * sizeof(NativeAdrenoAbiSubmitBuffer);
    __builtin_memcpy(at, commands.accesses, commands.access_count * sizeof(NativeAdrenoAbiSubmitAccess));
    at += commands.access_count * sizeof(NativeAdrenoAbiSubmitAccess);
    if (pin_count)
        __builtin_memcpy(at, pins, pin_count * sizeof(uint64_t));
    return bytes;
}
/* The record's header and the offset of its pin table, after checking that size is exactly what its counts say. */
static inline bool NativeAdrenoSubmitJobLayout(const void *in, uint64_t size, NativeAdrenoAbiSubmitJob &head, uint64_t &pins_offset)
{
    if (!in || size < sizeof(NativeAdrenoAbiSubmitJob))
        return false;
    __builtin_memcpy(&head, in, sizeof(head));
    if (!head.buffer_count || head.buffer_count > NativeAdrenoAbiMaxBuffers || head.access_count > NativeAdrenoAbiMaxAccesses ||
        head.pin_count > NativeAdrenoAbiMaxPins ||
        size != NativeAdrenoAbiSubmitJobBytes(head.buffer_count, head.access_count, head.pin_count))
        return false;
    pins_offset = size - uint64_t(head.pin_count) * sizeof(uint64_t);
    return true;
}
/* Unpacks a record that NativeAdrenoSubmitJobLayout accepted: header fields, buffers and accesses into commands (unused entries
 * zero); the pins stay at pins_offset in the record. */
static inline void NativeAdrenoDecodeSubmitJob(const void *in, const NativeAdrenoAbiSubmitJob &head, NativeAdrenoSubmitCommands &commands)
{
    commands = NativeAdrenoSubmitCommands{};
    commands.buffer_count = head.buffer_count;
    commands.access_count = head.access_count;
    commands.manifest_flags = head.manifest_flags;
    commands.queue = head.queue;
    commands.wait_fence = head.wait_fence;
    commands.manifest_seq = head.manifest_seq;
    const uint8_t *at = static_cast<const uint8_t *>(in) + sizeof(head);
    __builtin_memcpy(commands.buffers, at, head.buffer_count * sizeof(NativeAdrenoAbiSubmitBuffer));
    at += head.buffer_count * sizeof(NativeAdrenoAbiSubmitBuffer);
    __builtin_memcpy(commands.accesses, at, head.access_count * sizeof(NativeAdrenoAbiSubmitAccess));
}
#endif
#endif
