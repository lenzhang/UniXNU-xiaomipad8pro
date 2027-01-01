// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * PianoFingerprint.cpp
 * Native XNU (arm64e) driver for the Xiaomi Pad 8 Pro (SM8750) Goodix
 * side-mounted capacitive fingerprint sensor.
 *
 * Responsibilities (strictly < 2 KiB stack frame discipline):
 *   1. Power & GPIO control:
 *        - PMIC rail L9B ("ldob9", 3296 mV, HPM) via cmd-db + pianoRpmhVote
 *        - TLMM GPIO 73 (Reset, ACTIVE_LOW, 2 mA)
 *        - TLMM GPIO 85 (IRQ, ACTIVE_HIGH, rising-edge, pull-down, 2 mA)
 *          via UniXNU's shared TLMM summary interrupt (pianoirq::tlmm::Pin).
 *        - Never touches TZ-reserved GPIOs (36-39, 48-51, 74).
 *   2. QTEE (SMCInvoke) transport:
 *        - Reuses UniXNU's Sm8750Scm.c, QcomTeeMsg.c, PianoScmBridge.h, and
 *          PianoScmLock.h under its own tag PianoScmTagFingerprint ("FPID").
 *        - Allocates physically contiguous SHM buffers bridged to QTEE and
 *          maps them to userland via clientMemoryForType().
 *        - Handles QTEE Primordial callbacks (MapRegion, Yield, Sleep) and
 *          kernel SHM RETAIN/RELEASE in-kernel; pauses and yields to userland
 *          for user-hosted callback objects (credentials, IListenerCBO, etc.).
 *   3. Scoped UFS RPMB transport:
 *        - Forwards info & validated read requests to NativeUfs's
 *          native_ufs_rpmb_info / native_ufs_rpmb_read (and bounded
 *          native_ufs_rpmb_write when PIANO_FP_HAS_RPMB_WRITE == 1).
 */

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOSubMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOWorkLoop.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <string.h>
#include <sys/errno.h>

extern "C" kern_return_t clear_wait(thread_t thread, wait_result_t result);

#define PIANO_SCM_LOCK_KERNEL 1
#include <PianoRpmhVote.h>
#include <PianoScmLock.h>
#include <PianoIrq.h>
#include "CmdDb.h"

extern "C" {
#include "Sm8750Scm.h"
#include <PianoScmBridge.h>
#include "QcomTeeMsg.h"

extern bool piano_ram_page_managed(uint32_t ppnum);
extern int piano_devauth_rpmb_buffer(uint8_t **va, uint64_t *pa, uint32_t *size);
extern int native_ufs_rpmb_info(uint32_t *sectors512, uint32_t *framesPerCommand);
extern int native_ufs_rpmb_read(const uint8_t *request, void *answer, uint32_t frames);
#if defined(PIANO_FP_HAS_RPMB_WRITE) && PIANO_FP_HAS_RPMB_WRITE
extern int native_ufs_rpmb_write(const uint8_t *request, uint32_t frames, void *answer);
#endif
extern int32_t ProcessRawCommand(const void *cmd, size_t cmdLen, void *rsp,
                                 uint32_t *rspLen, uint64_t callerPermissions);
extern IOReturn piano_aks_unlock_with_acm(uint32_t uid, const uint8_t acmHandle[16]);
}

#include "PianoFingerprintABI.h"

namespace {

constexpr uint32_t kScmTagFingerprint = 0x46504944u;  // "FPID"
constexpr uint32_t kFidInvoke = 0x72000602u;
constexpr uint32_t kFidCallbackResponse = 0x72000601u;
constexpr uint32_t kScmRw = 2u, kScmVal = 0u;

constexpr uint64_t kCmdDbPhys = 0x81c60000ull;
constexpr uint32_t kCmdDbBytes = 0x20000u;
constexpr uint32_t kL9bVoltageMv = 3296u;
constexpr uint32_t kL9bModeHpm = 7u;

constexpr unsigned kGpioReset = 73u;
constexpr unsigned kGpioIrq = 85u;
constexpr uint32_t kTlmmPullNone = 0u;
constexpr uint32_t kTlmmPullDown = 1u;
constexpr uint32_t kTlmmOe = 1u << 9;
constexpr uint32_t kTlmmEgpioPresent = 1u << 11;
constexpr uint32_t kTlmmEgpioEnable = 1u << 12;

constexpr uint32_t kPageBytes = 4096u;
constexpr uint32_t kTeeInBytes = 64u * 1024u;
constexpr uint32_t kTeeOutBytes = 32u * 1024u;
constexpr uint32_t kMaxShmBytes = 16u * 1024u * 1024u;
constexpr uint32_t kCallLimitUs = 5u * 1000u * 1000u;
constexpr uint32_t kMaxSleepMs = 1000u;
constexpr uint32_t kMaxWaitIrqMs = 5000u;

constexpr uint32_t kPrimordialMapRegion = 0u;
constexpr uint32_t kPrimordialYield = 1u;
constexpr uint32_t kPrimordialSleep = 2u;
constexpr uint32_t kMappingInfoBytes = 20u;
constexpr uint32_t kPermRw = 6u;

constexpr uint32_t kRpmbFrameBytes = 512u;
constexpr uint32_t kRpmbMaxFrames = 39u;

constexpr uint64_t kDmaMasks[2] = {0xfffff000ull, 0xfffffffff000ull};

// Unadopted 1 MiB low-4GiB DRAM tail (0xa3400000..0xa3500000): between
// MEMORY_PLAN_PIL_TAIL_END (0xa3400000) and PIANO_RAMOOPS_BASE (0xa3500000).
// Every page is verified !piano_ram_page_managed() before use.
// gfpia.elf rejects shared buffers >= 4 GiB with buffer=-1.
constexpr uint64_t kLowPoolBase = 0xa3400000ull;
constexpr uint32_t kLowPoolPages = 256u;  // 1 MiB in 4 KiB pages
constexpr uint32_t kLowPoolMaxReq = 1024u * 1024u;

static inline uint32_t mmioRd32(uintptr_t addr)
{
    uint32_t v;
    __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(addr) : "memory");
    return v;
}

static inline void mmioWr32(uintptr_t addr, uint32_t v)
{
    __asm__ volatile("str %w0, [%1]" : : "r"(v), "r"(addr) : "memory");
}

static inline void dsbSy()
{
    __asm__ volatile("dsb sy" ::: "memory");
}

static inline uint32_t le32(const uint8_t *p)
{
    uint32_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

static inline void putLe(uint8_t *p, uint64_t v, unsigned bytes)
{
    for (unsigned i = 0; i < bytes; ++i)
        p[i] = static_cast<uint8_t>(v >> (8u * i));
}

static uint64_t nowUs(void *)
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000u;
}

static void sleepUs(void *, uint32_t us)
{
    if (us >= 1000u)
        IOSleep(us / 1000u);
    else
        IODelay(us);
}

static void toPoc(const void *start, size_t length)
{
    if (!start || !length)
        return;
    uint64_t ctr = 0;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uintptr_t line = uintptr_t(4) << ((ctr >> 16) & 15u);
    dsbSy();
    for (uintptr_t a = reinterpret_cast<uintptr_t>(start) & ~(line - 1);
         a < reinterpret_cast<uintptr_t>(start) + length; a += line) {
        __asm__ volatile("dc civac, %0" : : "r"(a) : "memory");
    }
    dsbSy();
}

static int32_t mapCallbackResult(int32_t r)
{
    switch (r) {
    case -12: return QTEE_ERR_KMEM;
    case -19: return QTEE_ERR_DEFUNCT;
    case -28:
    case -16: return QTEE_ERR_BUSY;
    case -9:
    case -22: return QTEE_ERR_UNAVAIL;
    default:  return r < 0 ? QTEE_ERR_ERROR : r;
    }
}

struct MmioRegion {
    IOMemoryDescriptor *desc;
    IOMemoryMap *map;
    uintptr_t va;
};

static bool mapMmio(MmioRegion &r, uint64_t phys, uint32_t bytes)
{
    r = {};
    IOMemoryDescriptor *d = IOMemoryDescriptor::withPhysicalAddress(
        static_cast<IOPhysicalAddress>(phys), bytes, kIODirectionInOut);
    if (!d)
        return false;
    IOMemoryMap *m = d->map(kIOMapInhibitCache);
    if (!m) {
        d->release();
        return false;
    }
    r.desc = d;
    r.map = m;
    r.va = static_cast<uintptr_t>(m->getVirtualAddress());
    return r.va != 0;
}

static void unmapMmio(MmioRegion &r)
{
    if (r.map)
        r.map->release();
    if (r.desc)
        r.desc->release();
    r = {};
}

struct ContigBuf {
    IOMemoryDescriptor *mem;
    IOMemoryMap *kmap;         // non-null when backed by kLowPoolBase
    uint8_t *va;
    uint64_t pa;
    uint32_t bytes;
    uint64_t bridgeHandle;
    uint16_t lowStartPage;
    uint16_t lowPageCount;
    int8_t   slabIndex;        // >= 0 when lent from gBootSlabs[]
    bool fromLowPool;
    bool inUse;
    void *owner;
};

struct BootSlab {
    IOBufferMemoryDescriptor *mem;
    uint8_t *va;
    uint64_t pa;
    uint32_t cap;
    bool busy;
};
// Pre-allocated at boot (unfragmented RAM) so 11.7 MiB gfpia.elf and 1 MiB GPFS/FILE
// listener buffers never fail with -ENOMEM after extended uptime.
static constexpr uint32_t kNumBootSlabs = 3u;
static constexpr uint32_t kBootSlabCaps[kNumBootSlabs] = {
    1536u * 1024u,          // GPFS listener (1028 KiB)
    1536u * 1024u,          // FILE listener (1028 KiB)
    12u * 1024u * 1024u,    // gfpia.elf TA image (11.68 MiB)
};
static BootSlab gBootSlabs[kNumBootSlabs] = {};

static void initBootSlabs()
{
    for (uint32_t i = 0; i < kNumBootSlabs; ++i) {
        if (gBootSlabs[i].mem)
            continue;
        for (uint64_t mask : kDmaMasks) {
            IOBufferMemoryDescriptor *m = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
                kernel_task,
                static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
                kBootSlabCaps[i], mask);
            if (!m)
                continue;
            if (m->prepare() != kIOReturnSuccess) {
                m->release();
                continue;
            }
            IOByteCount segLen = 0;
            const uint64_t pa = m->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
            uint8_t *va = static_cast<uint8_t *>(m->getBytesNoCopy());
            if (!pa || (pa & (kPageBytes - 1u)) || segLen < kBootSlabCaps[i] || !va) {
                m->complete();
                m->release();
                continue;
            }
            gBootSlabs[i] = {m, va, pa, kBootSlabCaps[i], false};
            IOLog("PianoFingerprint: reserved boot slab[%u] %u KiB pa=%#llx\n",
                  i, kBootSlabCaps[i] / 1024u, static_cast<unsigned long long>(pa));
            break;
        }
    }
}

static bool allocFromBootSlab(ContigBuf &b, uint32_t bytes)
{
    // Pick smallest free slab that fits `bytes`
    int best = -1;
    for (uint32_t i = 0; i < kNumBootSlabs; ++i) {
        if (!gBootSlabs[i].mem || gBootSlabs[i].busy || gBootSlabs[i].cap < bytes)
            continue;
        if (best < 0 || gBootSlabs[i].cap < gBootSlabs[best].cap)
            best = static_cast<int>(i);
    }
    if (best < 0)
        return false;
    BootSlab &s = gBootSlabs[best];
    IOMemoryDescriptor *sub = IOSubMemoryDescriptor::withSubRange(s.mem, 0, bytes, kIODirectionInOut);
    if (!sub)
        return false;
    s.busy = true;
    bzero(s.va, bytes);
    toPoc(s.va, bytes);
    b = {};
    b.mem = sub;
    b.va = s.va;
    b.pa = s.pa;
    b.bytes = bytes;
    b.slabIndex = static_cast<int8_t>(best);
    b.inUse = true;
    return true;
}

static uint64_t gLowPoolBitmap[4] = {0, 0, 0, 0};  // 256 pages
static bool gLowPoolChecked = false;
static bool gLowPoolUsable = false;

static bool checkLowPoolUsable()
{
    if (gLowPoolChecked)
        return gLowPoolUsable;
    gLowPoolChecked = true;
    for (uint32_t i = 0; i < kLowPoolPages; ++i) {
        const uint32_t ppnum = static_cast<uint32_t>((kLowPoolBase >> 12) + i);
        if (piano_ram_page_managed(ppnum)) {
            IOLog("PianoFingerprint: low pool page %#x is VM-managed; disabling low pool\n", ppnum);
            gLowPoolUsable = false;
            return false;
        }
    }
    gLowPoolUsable = true;
    return true;
}

static bool allocFromLowPool(ContigBuf &b, uint32_t bytes)
{
    b = {};
    if (!bytes || bytes > kLowPoolMaxReq || (bytes & (kPageBytes - 1u)) || !checkLowPoolUsable())
        return false;
    const uint32_t need = bytes / kPageBytes;
    uint32_t run = 0, start = 0;
    for (uint32_t p = 0; p < kLowPoolPages; ++p) {
        const bool used = (gLowPoolBitmap[p / 64u] >> (p % 64u)) & 1ull;
        if (!used) {
            if (!run) start = p;
            if (++run == need) break;
        } else {
            run = 0;
        }
    }
    if (run < need)
        return false;

    const uint64_t pa = kLowPoolBase + uint64_t(start) * kPageBytes;
    IOMemoryDescriptor *d = IOMemoryDescriptor::withPhysicalAddress(
        static_cast<IOPhysicalAddress>(pa), bytes, kIODirectionInOut);
    if (!d)
        return false;
    IOMemoryMap *m = d->map(kIOMapWriteCombineCache);
    if (!m) {
        d->release();
        return false;
    }
    uint8_t *va = reinterpret_cast<uint8_t *>(m->getVirtualAddress());
    if (!va) {
        m->release();
        d->release();
        return false;
    }
    for (uint32_t i = start; i < start + need; ++i)
        gLowPoolBitmap[i / 64u] |= (1ull << (i % 64u));
    bzero(va, bytes);
    dsbSy();
    toPoc(va, bytes);
    b.mem = d;
    b.kmap = m;
    b.va = va;
    b.pa = pa;
    b.bytes = bytes;
    b.lowStartPage = static_cast<uint16_t>(start);
    b.lowPageCount = static_cast<uint16_t>(need);
    b.slabIndex = -1;
    b.fromLowPool = true;
    b.inUse = true;
    return true;
}

static bool allocContig(ContigBuf &b, uint32_t bytes, bool requireBelow4G = false)
{
    b = {};
    b.slabIndex = -1;
    if (requireBelow4G) {
        // Try XNU below-4GiB first; if unavailable, use verified unmanaged 0xa3400000 low pool
        IOBufferMemoryDescriptor *m = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task,
            static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
            bytes, kDmaMasks[0]);
        if (m) {
            if (m->prepare() == kIOReturnSuccess) {
                IOByteCount segLen = 0;
                const uint64_t pa = m->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
                uint8_t *va = static_cast<uint8_t *>(m->getBytesNoCopy());
                if (pa && !(pa & (kPageBytes - 1u)) && segLen >= bytes && va && pa + bytes <= 0x100000000ull) {
                    bzero(va, bytes);
                    toPoc(va, bytes);
                    b.mem = m;
                    b.va = va;
                    b.pa = pa;
                    b.bytes = bytes;
                    b.slabIndex = -1;
                    b.inUse = true;
                    return true;
                }
                m->complete();
            }
            m->release();
        }
        return allocFromLowPool(b, bytes);
    }

    // Prefer boot-reserved contiguous slabs for large (>= 512 KiB) QTEE buffers
    if (bytes >= 512u * 1024u && allocFromBootSlab(b, bytes))
        return true;

    for (uint64_t mask : kDmaMasks) {
        IOBufferMemoryDescriptor *m = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task,
            static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
            bytes, mask);
        if (!m)
            continue;
        if (m->prepare() != kIOReturnSuccess) {
            m->release();
            continue;
        }
        IOByteCount segLen = 0;
        const uint64_t pa = m->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
        uint8_t *va = static_cast<uint8_t *>(m->getBytesNoCopy());
        if (!pa || (pa & (kPageBytes - 1u)) || segLen < bytes || !va) {
            m->complete();
            m->release();
            continue;
        }
        bzero(va, bytes);
        toPoc(va, bytes);
        b.mem = m;
        b.va = va;
        b.pa = pa;
        b.bytes = bytes;
        b.slabIndex = -1;
        b.inUse = true;
        return true;
    }
    return false;
}

static void releaseContig(ContigBuf &b)
{
    if (b.slabIndex >= 0 && b.slabIndex < static_cast<int8_t>(kNumBootSlabs)) {
        if (b.mem)
            b.mem->release();
        gBootSlabs[b.slabIndex].busy = false;
    } else if (b.fromLowPool) {
        if (b.kmap)
            b.kmap->release();
        if (b.mem)
            b.mem->release();
        for (uint32_t i = b.lowStartPage; i < uint32_t(b.lowStartPage) + b.lowPageCount; ++i)
            gLowPoolBitmap[i / 64u] &= ~(1ull << (i % 64u));
    } else if (b.mem) {
        b.mem->complete();
        b.mem->release();
    }
    b = {};
    b.slabIndex = -1;
}

PIANO_SCM_KERNEL_LOCK(gScmLock, kScmTagFingerprint, "PianoFingerprint");
static void scmLock(void *) { piano_scm_kernel_take(&gScmLock); }
static int scmTryLock(void *) { return piano_scm_kernel_try(&gScmLock); }
static void scmUnlock(void *) { piano_scm_kernel_give(&gScmLock); }
static void scmAlive(void *) { piano_scm_lock_beat(&gScmLock.lock); }

struct TeeWork {
    Sm8750Scm scm;
    ContigBuf inBuf;
    ContigBuf outBuf;
    ContigBuf shm[PIANO_FP_OBJ_SHM_MAX + 1];  // 1-indexed handles 1..63
    uint32_t mapOwner[256];                   // maps (id - PIANO_FP_OBJ_MAP_BASE) % 256 -> shm handle
    uint32_t nextMapId;
    uint32_t nextKbdMapId;
    bool ready;
    bool failed;
    bool callbackPending;
    bool rpmbWriteAllowed;
    int32_t bridges;
    uint32_t waitqCount;
    uint32_t invokes;
    uint32_t callbacks;
    uint32_t answeredInCurrentInvoke;
    struct qtee_arg pendingInvokeArgs[PIANO_FP_TEE_MAX_ARGS];
    uint32_t pendingInvokeNumArgs;
    struct qtee_callback pendingCb;
    uint8_t invokeObScratch[PIANO_FP_TEE_INLINE_BYTES];
    uint8_t rpmbScratch[kRpmbMaxFrames * kRpmbFrameBytes];
    char logText[256];
};

static TeeWork *gTeeWork = nullptr;

static void scmLog(void *, const char *event, const Sm8750SmcResult *r)
{
    if (!gTeeWork)
        return;
    Sm8750ScmFormatEvent(gTeeWork->logText, sizeof(gTeeWork->logText), event, r);
    IOLog("PianoFingerprint: scm: %s\n", gTeeWork->logText);
}

static const Sm8750ScmOps kScmOps = {
    nullptr, Sm8750ScmSmcInstruction, nowUs, sleepUs,
    scmLock, scmUnlock, nullptr, nullptr, scmLog, scmAlive,
};

static uint32_t findShmHandleForObj(const TeeWork *w, uint32_t objId)
{
    if (objId > PIANO_FP_OBJ_SHM_BASE && objId <= PIANO_FP_OBJ_SHM_BASE + PIANO_FP_OBJ_SHM_MAX) {
        const uint32_t h = objId - PIANO_FP_OBJ_SHM_BASE;
        return w->shm[h].inUse ? h : 0u;
    }
    if (objId >= PIANO_FP_OBJ_MAP_BASE && objId < w->nextMapId) {
        const uint32_t h = w->mapOwner[(objId - PIANO_FP_OBJ_MAP_BASE) & 255u];
        return (h > 0 && h <= PIANO_FP_OBJ_SHM_MAX && w->shm[h].inUse) ? h : 0u;
    }
    return 0u;
}

static void drainAsyncReleases(uint8_t *out, uint32_t outSize, int answeringCb,
                               uint32_t *outIds, uint32_t *outCount)
{
    uint64_t start = 0;
    if (answeringCb) {
        if (outSize < 16u)
            return;
        const uint32_t counts = le32(out + 12u) & 0xffffu;
        const unsigned nIb = counts & 0xfu;
        const unsigned nOb = (counts >> 4) & 0xfu;
        const unsigned nIo = (counts >> 8) & 0xfu;
        const unsigned nOo = (counts >> 12) & 0xfu;
        const unsigned n = nIb + nOb + nIo + nOo;
        if (16u + 8u * n > outSize)
            return;
        start = 16u + 8u * n;
        for (unsigned i = 0; i < nIb + nOb; ++i) {
            const uint32_t sz = le32(out + 16u + 8u * i + 4u);
            start += (uint64_t(sz) + 7ull) & ~7ull;
        }
        if (start > outSize)
            return;
    }
    for (uint64_t at = start; at + 12u <= outSize;) {
        const uint8_t *m = out + at;
        if ((le32(m) >> 16) != 1u || le32(m + 4u) != QTEE_OP_RELEASE)
            break;
        const uint32_t count = le32(m + 8u);
        if (count > (outSize - at - 12u) / 4u)
            break;
        for (uint32_t i = 0; i < count; ++i) {
            const uint32_t id = le32(m + 12u + 4u * i);
            if (id >= PIANO_FP_OBJ_USER_BASE && *outCount < PIANO_FP_TEE_MAX_RELEASES)
                outIds[(*outCount)++] = id;
        }
        at += (12ull + 4ull * count + 7ull) & ~7ull;
    }
    memset(out + start, 0, static_cast<size_t>(outSize - start));
}

}  // namespace

class PianoFingerprint;

class PianoFingerprintUserClient : public IOUserClient {
    OSDeclareDefaultStructors(PianoFingerprintUserClient);

public:
    bool initWithTask(task_t owningTask, void *securityToken, UInt32 type, OSDictionary *properties) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    IOReturn clientClose() override;
    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) override;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) override;

private:
    PianoFingerprint *fProvider = nullptr;
    task_t fTask = TASK_NULL;
    bool fSensorOwned = false;
    bool fTeeOwned = false;
};

class PianoFingerprint : public IOService {
    OSDeclareDefaultStructors(PianoFingerprint);

public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;

    // Sensor hardware API (called by UserClient under fSensorLock)
    IOReturn sensorOpen(uint32_t *outIrqCount);
    IOReturn sensorClose();
    IOReturn sensorWaitIrq(uint32_t timeoutMs, uint32_t *outFired, uint32_t *outIrqCount);
    IOReturn sensorAckIrq();
    void fillStatus(PianoFpStatus *st);

    // QTEE API (called by UserClient under fTeeLock)
    IOReturn teeOpen(int32_t *outBridges, uint32_t *outQueues);
    IOReturn teeClose(void *owner);
    IOReturn teeAllocShm(void *owner, uint32_t reqBytes, uint32_t *outHandle, uint32_t *outObjId, uint32_t *outActualBytes);
    IOReturn teeFreeShm(uint32_t handle);
    IOMemoryDescriptor *teeCopyShmDescriptor(uint32_t handle, IOOptionBits *outMapOptions);
    IOReturn teeInvoke(const PianoFpTeeRequest *req, PianoFpTeeReply *reply);
    IOReturn teeCallbackReply(const PianoFpTeeCbReply *cbReply, PianoFpTeeReply *reply);

    // RPMB API (called by UserClient under fRpmbLock)
    IOReturn rpmbInfo(uint32_t *outSectors, uint32_t *outMaxFrames);
    IOReturn rpmbRead(uint32_t frames, const uint8_t *reqFrame, uint8_t *outFrames, uint32_t outCap);
    IOReturn rpmbWrite(uint32_t frames, const uint8_t *reqFrames, uint8_t *outFrame, uint32_t outCap);
    void rpmbSetWriteAllow(bool allow);

    // AppleCredentialManager Route 2 Touch ID bridge
    IOReturn acmSetBiometry(uint8_t builtinType, uint8_t availMask);
    IOReturn acmInjectBiometryMatch(const PianoFpAcmMatchReq *req);

private:
    bool lookupL9b();
    bool voteL9b(bool enable);
    void configureResetPin();
    void driveReset(bool assertLow);
    void configureIrqPin();
    int teeSmcExchange(bool callbackResponse, uint64_t *type, int64_t *result);
    int32_t handlePrimordial(struct qtee_callback *cb);
    int32_t handleKbdRpmbListener(struct qtee_callback *cb);
    IOReturn runTeeLoop(bool startWithCallbackReply, PianoFpTeeReply *reply);

    IOLock *fSensorLock = nullptr;
    IOLock *fTeeLock = nullptr;
    IOLock *fRpmbLock = nullptr;

    MmioRegion fGpio73 = {};
    MmioRegion fGpio85 = {};
    pianoirq::tlmm::Pin fIrqPin = {};
    pianoirq::Waiter fCancelWaiter = {};

    uint32_t fL9bAddr = 0;
    bool fPowered = false;
    bool fIrqMasked = true;
    uint32_t fIrqCount = 0;
    uint32_t fLastSeenGen = 0;

    uint32_t fRpmbSectors = 0;
    uint32_t fRpmbMaxFrames = 0;
    uint32_t fRpmbReads = 0;
    uint32_t fRpmbWrites = 0;
};

OSDefineMetaClassAndStructors(PianoFingerprint, IOService);
OSDefineMetaClassAndStructors(PianoFingerprintUserClient, IOUserClient);

// ---- PianoFingerprint ----

bool PianoFingerprint::lookupL9b()
{
    MmioRegion db = {};
    uint8_t *copy = static_cast<uint8_t *>(IOMallocData(kCmdDbBytes));
    bool ok = copy && mapMmio(db, kCmdDbPhys, kCmdDbBytes);
    if (ok) {
        for (uint32_t i = 0; i < kCmdDbBytes; i += 4u) {
            const uint32_t w = mmioRd32(db.va + i);
            memcpy(copy + i, &w, 4u);
        }
        const int rc = pianokeyboard::cmdDbFind(copy, kCmdDbBytes, "ldob9", &fL9bAddr);
        IOLog("PianoFingerprint: cmd-db ldob9 %s %#x\n", rc ? "FAILED rc" : "at",
              rc ? static_cast<uint32_t>(-rc) : fL9bAddr);
        ok = (rc == 0 && fL9bAddr != 0);
    } else {
        IOLog("PianoFingerprint: cmd-db map failed\n");
    }
    unmapMmio(db);
    if (copy)
        IOFreeData(copy, kCmdDbBytes);
    return ok;
}

bool PianoFingerprint::voteL9b(bool enable)
{
    if (!fL9bAddr)
        return false;
    if (enable) {
        const piano_rpmh_cmd cmds[3] = {
            {fL9bAddr + 8u, kL9bModeHpm, 1u},
            {fL9bAddr + 0u, kL9bVoltageMv, 1u},
            {fL9bAddr + 4u, 1u, 1u},
        };
        const int rc = pianoRpmhVote(cmds, 3u);
        if (rc)
            IOLog("PianoFingerprint: L9B enable failed: %d (%s)\n", rc, pianoRpmhResult(rc));
        return rc == 0;
    }
    const piano_rpmh_cmd off[1] = {{fL9bAddr + 4u, 0u, 1u}};
    const int rc = pianoRpmhVote(off, 1u);
    if (rc)
        IOLog("PianoFingerprint: L9B disable failed: %d (%s)\n", rc, pianoRpmhResult(rc));
    return rc == 0;
}

void PianoFingerprint::configureResetPin()
{
    if (!fGpio73.va)
        return;
    const uint32_t found = mmioRd32(fGpio73.va + pianoirq::tlmm::kCtl);
    const uint32_t ctl = (found & ~(0x3ffu | kTlmmEgpioEnable)) |
                         ((found & kTlmmEgpioPresent) ? kTlmmEgpioEnable : 0u) |
                         kTlmmPullNone | kTlmmOe;
    mmioWr32(fGpio73.va + pianoirq::tlmm::kCtl, ctl);
    dsbSy();
}

void PianoFingerprint::driveReset(bool assertLow)
{
    if (!fGpio73.va)
        return;
    // IO bit 1 is GPIO_OUT
    mmioWr32(fGpio73.va + pianoirq::tlmm::kIo, assertLow ? 0u : 2u);
    dsbSy();
}

void PianoFingerprint::configureIrqPin()
{
    if (!fGpio85.va)
        return;
    const uint32_t found = mmioRd32(fGpio85.va + pianoirq::tlmm::kCtl);
    const uint32_t ctl = (found & ~(0x3ffu | kTlmmEgpioEnable)) |
                         ((found & kTlmmEgpioPresent) ? kTlmmEgpioEnable : 0u) |
                         kTlmmPullDown;
    mmioWr32(fGpio85.va + pianoirq::tlmm::kCtl, ctl);
    dsbSy();
}

bool PianoFingerprint::start(IOService *provider)
{
    if (!IOService::start(provider))
        return false;

    uint32_t enableArg = 1u;
    PE_parse_boot_argn("piano-fp", &enableArg, sizeof(enableArg));
    if (!enableArg) {
        IOLog("PianoFingerprint: disabled by piano-fp=0\n");
        return false;
    }

    fSensorLock = IOLockAlloc();
    fTeeLock = IOLockAlloc();
    fRpmbLock = IOLockAlloc();
    if (!fSensorLock || !fTeeLock || !fRpmbLock)
        return false;

    lookupL9b();
    initBootSlabs();

    // Map ONLY GPIO 73 and GPIO 85 pages; never touch TZ-reserved GPIOs.
    static_assert(!pianoirq::tlmm::reserved(kGpioReset), "GPIO 73 must not be reserved");
    static_assert(!pianoirq::tlmm::reserved(kGpioIrq), "GPIO 85 must not be reserved");

    const bool m73 = mapMmio(fGpio73, pianoirq::tlmm::kBase + kGpioReset * pianoirq::tlmm::kStride, kPageBytes);
    const bool m85 = mapMmio(fGpio85, pianoirq::tlmm::kBase + kGpioIrq * pianoirq::tlmm::kStride, kPageBytes);
    if (!m73 || !m85) {
        IOLog("PianoFingerprint: TLMM map failed (gpio73=%d gpio85=%d)\n", m73, m85);
    } else {
        configureResetPin();
        driveReset(true);  // keep sensor in reset until opened
        configureIrqPin();
        char why[128] = {};
        if (fIrqPin.open("PianoFingerprint", kGpioIrq, fGpio85.va,
                         pianoirq::tlmm::Trigger::rising, why, sizeof(why), false)) {
            IOLog("PianoFingerprint: gpio85 rising-edge IRQ attached (summary SPI live)\n");
        } else {
            IOLog("PianoFingerprint: gpio85 summary IRQ unavailable (%s), using latched poll fallback\n", why);
        }
        fIrqPin.mask();
        fIrqPin.clear();
        fIrqMasked = true;
    }

    setProperty("IOUserClientClass", "PianoFingerprintUserClient");
    registerService();
    IOLog("PianoFingerprint: ready (l9b=%#x, gpio73=%d, gpio85=%d)\n", fL9bAddr, m73, m85);
    return true;
}

void PianoFingerprint::stop(IOService *provider)
{
    sensorClose();
    unmapMmio(fGpio73);
    unmapMmio(fGpio85);
    if (fSensorLock) { IOLockFree(fSensorLock); fSensorLock = nullptr; }
    if (fTeeLock)    { IOLockFree(fTeeLock);    fTeeLock = nullptr; }
    if (fRpmbLock)   { IOLockFree(fRpmbLock);   fRpmbLock = nullptr; }
    IOService::stop(provider);
}

IOReturn PianoFingerprint::sensorOpen(uint32_t *outIrqCount)
{
    IOLockLock(fSensorLock);
    if (!fGpio73.va || !fGpio85.va || !fL9bAddr) {
        IOLockUnlock(fSensorLock);
        return kIOReturnNotReady;
    }
    if (!fPowered) {
        configureResetPin();
        driveReset(true);
        if (!voteL9b(true)) {
            IOLockUnlock(fSensorLock);
            return kIOReturnIOError;
        }
        IOSleep(10);
        driveReset(false);  // release ACTIVE_LOW reset
        IOSleep(10);
        configureIrqPin();
        fIrqPin.clear();
        fLastSeenGen = fIrqPin.live() ? fIrqPin.gen() : 0u;
        fIrqPin.arm();
        fIrqMasked = false;
        fPowered = true;
        IOLog("PianoFingerprint: sensor powered on (L9B 3.3V, gpio73 released, gpio85 armed)\n");
    }
    if (outIrqCount)
        *outIrqCount = fIrqCount;
    IOLockUnlock(fSensorLock);
    return kIOReturnSuccess;
}

IOReturn PianoFingerprint::sensorClose()
{
    IOLockLock(fSensorLock);
    if (fPowered) {
        fIrqPin.mask();
        fIrqPin.clear();
        fIrqMasked = true;
        driveReset(true);
        IOSleep(2);
        voteL9b(false);
        fPowered = false;
        fCancelWaiter.kick();
        IOLog("PianoFingerprint: sensor powered off\n");
    }
    IOLockUnlock(fSensorLock);
    return kIOReturnSuccess;
}

IOReturn PianoFingerprint::sensorAckIrq()
{
    IOLockLock(fSensorLock);
    if (!fPowered) {
        IOLockUnlock(fSensorLock);
        return kIOReturnNotOpen;
    }
    fIrqPin.clear();
    fLastSeenGen = fIrqPin.live() ? fIrqPin.gen() : 0u;
    fIrqPin.arm();
    fIrqMasked = false;
    IOLockUnlock(fSensorLock);
    return kIOReturnSuccess;
}

IOReturn PianoFingerprint::sensorWaitIrq(uint32_t timeoutMs, uint32_t *outFired, uint32_t *outIrqCount)
{
    *outFired = 0u;
    *outIrqCount = 0u;
    if (timeoutMs > kMaxWaitIrqMs)
        timeoutMs = kMaxWaitIrqMs;

    IOLockLock(fSensorLock);
    if (!fPowered) {
        IOLockUnlock(fSensorLock);
        return kIOReturnNotOpen;
    }
    const bool live = fIrqPin.live();
    const uint32_t seenGen = fLastSeenGen;
    const uint32_t cancelSeen = fCancelWaiter.now();
    // Fast-path check if edge already arrived before we entered wait
    if (fIrqPin.latched() || (live && fIrqPin.gen() != seenGen)) {
        fIrqPin.mask();
        fIrqPin.clear();
        fIrqMasked = true;
        if (live)
            fLastSeenGen = fIrqPin.gen();
        ++fIrqCount;
        *outFired = 1u;
        *outIrqCount = fIrqCount;
        IOLockUnlock(fSensorLock);
        return kIOReturnSuccess;
    }
    IOLockUnlock(fSensorLock);

    if (timeoutMs == 0u) {
        IOLockLock(fSensorLock);
        *outIrqCount = fIrqCount;
        IOLockUnlock(fSensorLock);
        return kIOReturnSuccess;
    }

    if (live) {
        fIrqPin.wait(seenGen, timeoutMs, fCancelWaiter, cancelSeen);
    } else {
        // Fallback latched poll (5 ms quantum)
        const uint64_t deadlineUs = nowUs(nullptr) + uint64_t(timeoutMs) * 1000ull;
        while (nowUs(nullptr) < deadlineUs) {
            if (fIrqPin.latched() || fCancelWaiter.now() != cancelSeen)
                break;
            IOSleep(5);
        }
    }

    IOLockLock(fSensorLock);
    if (!fPowered) {
        IOLockUnlock(fSensorLock);
        return kIOReturnAborted;
    }
    if (fIrqPin.latched() || (live && fIrqPin.gen() != seenGen)) {
        fIrqPin.mask();
        fIrqPin.clear();
        fIrqMasked = true;
        if (live)
            fLastSeenGen = fIrqPin.gen();
        ++fIrqCount;
        *outFired = 1u;
    }
    *outIrqCount = fIrqCount;
    IOLockUnlock(fSensorLock);
    return kIOReturnSuccess;
}

void PianoFingerprint::fillStatus(PianoFpStatus *st)
{
    memset(st, 0, sizeof(*st));
    st->abi_version = PIANO_FP_ABI_VERSION;
    IOLockLock(fSensorLock);
    st->l9b_rpmh_addr = fL9bAddr;
    st->sensor_powered = fPowered ? 1u : 0u;
    st->gpio73_level = fGpio73.va ? (mmioRd32(fGpio73.va + pianoirq::tlmm::kIo) & 1u) : 0u;
    st->gpio85_level = fGpio85.va ? (mmioRd32(fGpio85.va + pianoirq::tlmm::kIo) & 1u) : 0u;
    st->irq_count = fIrqCount;
    st->irq_masked = fIrqMasked ? 1u : 0u;
    IOLockUnlock(fSensorLock);

    IOLockLock(fTeeLock);
    if (gTeeWork) {
        st->tee_ready = gTeeWork->ready ? 1u : 0u;
        st->tee_bridges = gTeeWork->bridges;
        st->tee_waitq_count = gTeeWork->waitqCount;
        st->tee_invokes = gTeeWork->invokes;
        st->tee_callbacks = gTeeWork->callbacks;
    } else {
        st->tee_bridges = -2;
    }
    IOLockUnlock(fTeeLock);

    IOLockLock(fRpmbLock);
    st->rpmb_sectors512 = fRpmbSectors;
    st->rpmb_max_frames = fRpmbMaxFrames;
    st->rpmb_reads = fRpmbReads;
    st->rpmb_writes = fRpmbWrites;
    IOLockUnlock(fRpmbLock);
}

// ---- QTEE (SMCInvoke) ----

IOReturn PianoFingerprint::teeOpen(int32_t *outBridges, uint32_t *outQueues)
{
    IOLockLock(fTeeLock);
    if (!gTeeWork) {
        gTeeWork = static_cast<TeeWork *>(IOMallocData(sizeof(TeeWork)));
        if (!gTeeWork) {
            IOLockUnlock(fTeeLock);
            return kIOReturnNoMemory;
        }
        bzero(gTeeWork, sizeof(TeeWork));
        gTeeWork->bridges = -2;
        gTeeWork->nextMapId = PIANO_FP_OBJ_MAP_BASE;
        Sm8750ScmInit(&gTeeWork->scm, &kScmOps);
    }
    if (gTeeWork->failed) {
        IOLockUnlock(fTeeLock);
        return kIOReturnIOError;
    }
    if (gTeeWork->ready) {
        *outBridges = gTeeWork->bridges;
        *outQueues = gTeeWork->waitqCount;
        IOLockUnlock(fTeeLock);
        return kIOReturnSuccess;
    }

    uint32_t queues = 0, intid = 0;
    if (Sm8750ScmWaitqInfo(&gTeeWork->scm, &queues, &intid, nullptr) != Sm8750ScmOk)
        queues = 0;
    gTeeWork->waitqCount = queues;
    Sm8750ScmSetLimit(&gTeeWork->scm, kCallLimitUs, queues >= 2u ? scmTryLock : nullptr);

    // Probe SMCInvoke availability
    const uint64_t none[4] = {0, 0, 0, 0};
    Sm8750SmcResult probeRes = {};
    const Sm8750ScmStatus probeSt = Sm8750ScmCall(
        &gTeeWork->scm, kFidInvoke, SM8750_SCM_ARGS(4, kScmRw, kScmVal, kScmRw, kScmVal), none, &probeRes);
    if (int32_t(probeRes.x0) == -1 || (probeSt != Sm8750ScmOk && probeSt != Sm8750ScmError)) {
        IOLog("PianoFingerprint: QTEE SMCInvoke probe failed (st=%d x0=%lld)\n",
              int(probeSt), static_cast<long long>(probeRes.x0));
        IOLockUnlock(fTeeLock);
        return kIOReturnUnsupported;
    }

    if (!allocContig(gTeeWork->inBuf, kTeeInBytes) || !allocContig(gTeeWork->outBuf, kTeeOutBytes)) {
        releaseContig(gTeeWork->inBuf);
        releaseContig(gTeeWork->outBuf);
        IOLog("PianoFingerprint: failed to allocate QTEE contiguous in/out buffers\n");
        IOLockUnlock(fTeeLock);
        return kIOReturnNoMemory;
    }

    Sm8750SmcResult brRes = {};
    int bridgeErr = 0;
    piano_scm_kernel_take(&gScmLock);
    const int bridges = piano_scm_bridge_enable(&gTeeWork->scm, &sm8750_scm_bridged, &brRes);
    if (bridges >= 0) {
        bridgeErr = piano_scm_bridge_begin(&gTeeWork->scm, &sm8750_scm_bridged,
                                           gTeeWork->inBuf.pa, gTeeWork->inBuf.bytes, &gTeeWork->inBuf.bridgeHandle);
        if (!bridgeErr) {
            bridgeErr = piano_scm_bridge_begin(&gTeeWork->scm, &sm8750_scm_bridged,
                                               gTeeWork->outBuf.pa, gTeeWork->outBuf.bytes, &gTeeWork->outBuf.bridgeHandle);
        }
    }
    piano_scm_kernel_give(&gScmLock);

    gTeeWork->bridges = bridges;
    if (bridges < 0 || bridgeErr) {
        IOLog("PianoFingerprint: SHM bridge setup failed (bridges=%d err=%d x0=%lld x1=%llu)\n",
              bridges, bridgeErr, static_cast<long long>(brRes.x0), static_cast<unsigned long long>(brRes.x1));
        if (bridges < 0) {
            releaseContig(gTeeWork->inBuf);
            releaseContig(gTeeWork->outBuf);
        } else {
            gTeeWork->failed = true;  // keep bridged buffers wired
        }
        IOLockUnlock(fTeeLock);
        return kIOReturnNotPermitted;
    }

    gTeeWork->ready = true;
    gTeeWork->nextKbdMapId = 0x80000080u;
    gTeeWork->rpmbWriteAllowed = false;
    *outBridges = bridges;
    *outQueues = queues;
    IOLog("PianoFingerprint: QTEE ready (bridges=%d, waitq=%u, in=%u KiB, out=%u KiB)\n",
          bridges, queues, kTeeInBytes / 1024u, kTeeOutBytes / 1024u);
    IOLockUnlock(fTeeLock);
    return kIOReturnSuccess;
}

IOReturn PianoFingerprint::teeClose(void *owner)
{
    IOLockLock(fTeeLock);
    if (gTeeWork) {
        gTeeWork->callbackPending = false;
        gTeeWork->rpmbWriteAllowed = false;
        // Free only this client's SHM buffers cleanly if bridge delete succeeds
        for (uint32_t h = 1u; h <= PIANO_FP_OBJ_SHM_MAX; ++h) {
            ContigBuf &b = gTeeWork->shm[h];
            if (!b.inUse || (owner && b.owner != owner))
                continue;
            int delRc = 0;
            if (b.bridgeHandle) {
                piano_scm_kernel_take(&gScmLock);
                delRc = piano_scm_bridge_end(&gTeeWork->scm, b.bridgeHandle);
                piano_scm_kernel_give(&gScmLock);
            }
            if (!delRc)
                releaseContig(b);
            else
                b.inUse = false;  // bridge still live in TZ; keep pages wired safely
        }
    }
    IOLockUnlock(fTeeLock);
    return kIOReturnSuccess;
}

IOReturn PianoFingerprint::teeAllocShm(void *owner, uint32_t reqBytes, uint32_t *outHandle,
                                       uint32_t *outObjId, uint32_t *outActualBytes)
{
    if (!reqBytes || reqBytes > kMaxShmBytes)
        return kIOReturnBadArgument;
    const uint32_t aligned = (reqBytes + kPageBytes - 1u) & ~(kPageBytes - 1u);

    IOLockLock(fTeeLock);
    if (!gTeeWork || !gTeeWork->ready || gTeeWork->failed) {
        IOLockUnlock(fTeeLock);
        return kIOReturnNotOpen;
    }
    uint32_t slot = 0u;
    for (uint32_t h = 1u; h <= PIANO_FP_OBJ_SHM_MAX; ++h) {
        if (!gTeeWork->shm[h].inUse && !gTeeWork->shm[h].mem) {
            slot = h;
            break;
        }
    }
    if (!slot) {
        IOLockUnlock(fTeeLock);
        return kIOReturnNoResources;
    }

    ContigBuf buf = {};
    const bool needBelow4G = (aligned <= kLowPoolMaxReq);
    if (!allocContig(buf, aligned, needBelow4G)) {
        // If low pool is full for a <=1MiB request, fall back to general pool
        if (!needBelow4G || !allocContig(buf, aligned, false)) {
            IOLockUnlock(fTeeLock);
            return kIOReturnNoMemory;
        }
    }

    piano_scm_kernel_take(&gScmLock);
    const int brErr = piano_scm_bridge_begin(&gTeeWork->scm, &sm8750_scm_bridged,
                                             buf.pa, buf.bytes, &buf.bridgeHandle);
    piano_scm_kernel_give(&gScmLock);
    if (brErr) {
        IOLog("PianoFingerprint: allocShm bridge failed pa=%#llx bytes=%u\n",
              static_cast<unsigned long long>(buf.pa), buf.bytes);
        releaseContig(buf);
        IOLockUnlock(fTeeLock);
        return kIOReturnNotPermitted;
    }

    IOLog("PianoFingerprint: allocShm h=%u bytes=%u pa=%#llx (%s)\n",
          slot, aligned, static_cast<unsigned long long>(buf.pa),
          buf.fromLowPool ? "low4g-pool" : "xnu-contig");
    buf.owner = owner;
    gTeeWork->shm[slot] = buf;
    *outHandle = slot;
    *outObjId = PIANO_FP_OBJ_SHM_BASE + slot;
    *outActualBytes = aligned;
    IOLockUnlock(fTeeLock);
    return kIOReturnSuccess;
}

IOReturn PianoFingerprint::teeFreeShm(uint32_t handle)
{
    if (handle < 1u || handle > PIANO_FP_OBJ_SHM_MAX)
        return kIOReturnBadArgument;
    IOLockLock(fTeeLock);
    if (!gTeeWork || !gTeeWork->shm[handle].inUse) {
        IOLockUnlock(fTeeLock);
        return kIOReturnNotFound;
    }
    ContigBuf &b = gTeeWork->shm[handle];
    int delRc = 0;
    if (b.bridgeHandle) {
        piano_scm_kernel_take(&gScmLock);
        delRc = piano_scm_bridge_end(&gTeeWork->scm, b.bridgeHandle);
        piano_scm_kernel_give(&gScmLock);
    }
    if (!delRc) {
        releaseContig(b);
    } else {
        b.inUse = false;  // keep wired if TZ refused bridge delete
        IOLog("PianoFingerprint: SHM handle %u bridge delete failed; keeping pages wired\n", handle);
    }
    IOLockUnlock(fTeeLock);
    return kIOReturnSuccess;
}

IOMemoryDescriptor *PianoFingerprint::teeCopyShmDescriptor(uint32_t handle, IOOptionBits *outMapOptions)
{
    if (handle < 1u || handle > PIANO_FP_OBJ_SHM_MAX)
        return nullptr;
    IOLockLock(fTeeLock);
    IOMemoryDescriptor *desc = nullptr;
    if (gTeeWork && gTeeWork->shm[handle].inUse && gTeeWork->shm[handle].mem) {
        desc = gTeeWork->shm[handle].mem;
        desc->retain();
        if (outMapOptions)
            *outMapOptions = gTeeWork->shm[handle].fromLowPool ? kIOMapWriteCombineCache : 0u;
    }
    IOLockUnlock(fTeeLock);
    return desc;
}

int PianoFingerprint::teeSmcExchange(bool callbackResponse, uint64_t *type, int64_t *result)
{
    TeeWork *w = gTeeWork;
    const uint64_t invokeArgs[4] = {w->inBuf.pa, w->inBuf.bytes, w->outBuf.pa, w->outBuf.bytes};
    const uint64_t cbArgs[4] = {w->outBuf.pa, w->outBuf.bytes, 0, 0};

    toPoc(w->inBuf.va, w->inBuf.bytes);
    toPoc(w->outBuf.va, w->outBuf.bytes);
    for (uint32_t h = 1u; h <= PIANO_FP_OBJ_SHM_MAX; ++h) {
        if (w->shm[h].inUse)
            toPoc(w->shm[h].va, w->shm[h].bytes);
    }

    Sm8750SmcResult r = {};
    const Sm8750ScmStatus st = callbackResponse
        ? Sm8750ScmCall(&w->scm, kFidCallbackResponse, SM8750_SCM_ARGS(2, kScmRw, kScmVal, 0, 0), cbArgs, &r)
        : Sm8750ScmCall(&w->scm, kFidInvoke, SM8750_SCM_ARGS(4, kScmRw, kScmVal, kScmRw, kScmVal), invokeArgs, &r);

    toPoc(w->inBuf.va, w->inBuf.bytes);
    toPoc(w->outBuf.va, w->outBuf.bytes);
    for (uint32_t h = 1u; h <= PIANO_FP_OBJ_SHM_MAX; ++h) {
        if (w->shm[h].inUse)
            toPoc(w->shm[h].va, w->shm[h].bytes);
    }

    if (st == Sm8750ScmTimeout) {
        w->failed = true;
        IOLog("PianoFingerprint: QTEE SMC timed out (calls=%u waitq=%u x0=%lld)\n",
              r.calls, r.waitq, static_cast<long long>(r.x0));
        return -ETIMEDOUT;
    }
    if (st != Sm8750ScmOk)
        return (r.x0 < 0 && r.x0 >= INT32_MIN) ? int(r.x0) : -EIO;

    *type = r.x1;
    *result = static_cast<int64_t>(r.x2);
    return 0;
}

int32_t PianoFingerprint::handlePrimordial(struct qtee_callback *cb)
{
    TeeWork *w = gTeeWork;
    struct qtee_arg *a = cb->args;
    switch (cb->op) {
    case kPrimordialMapRegion: {
        if (cb->n != 3u || a[0].type != QteeOB || a[0].size < kMappingInfoBytes ||
            a[1].type != QteeIO || a[2].type != QteeOO)
            return -EINVAL;
        // PianoKeyboard's shared 0x2000 RPMB listener memory object (0x80000002..0x800000fe)
        if (a[1].object >= 0x80000002u && a[1].object < PIANO_FP_OBJ_SHM_BASE) {
            uint8_t *kva = nullptr;
            uint64_t kpa = 0;
            uint32_t ksz = 0;
            if (piano_devauth_rpmb_buffer(&kva, &kpa, &ksz) != 0)
                return -EINVAL;
            if (w->nextKbdMapId >= PIANO_FP_OBJ_SHM_BASE)
                return -ENOSPC;
            uint8_t *info = static_cast<uint8_t *>(a[0].buf);
            putLe(info + 0u, kpa, 8u);
            putLe(info + 8u, ksz, 8u);
            putLe(info + 16u, kPermRw, 4u);
            a[2].object = w->nextKbdMapId++;
            return 0;
        }
        const uint32_t h = findShmHandleForObj(w, a[1].object);
        if (!h)
            return -EINVAL;
        if (w->nextMapId >= PIANO_FP_OBJ_MAP_END)
            return -ENOSPC;
        uint8_t *info = static_cast<uint8_t *>(a[0].buf);
        putLe(info + 0u, w->shm[h].pa, 8u);
        putLe(info + 8u, w->shm[h].bytes, 8u);
        putLe(info + 16u, kPermRw, 4u);
        const uint32_t mapId = w->nextMapId++;
        w->mapOwner[(mapId - PIANO_FP_OBJ_MAP_BASE) & 255u] = h;
        a[2].object = mapId;
        return 0;
    }
    case kPrimordialYield:
        IOSleep(1);
        return 0;
    case kPrimordialSleep: {
        if (cb->n != 1u || a[0].type != QteeIB || a[0].size < 4u)
            return -EINVAL;
        const uint32_t ms = le32(static_cast<const uint8_t *>(a[0].buf));
        IOSleep(ms < kMaxSleepMs ? ms : kMaxSleepMs);
        return 0;
    }
    default:
        return -EINVAL;
    }
}

void PianoFingerprint::rpmbSetWriteAllow(bool allow)
{
    IOLockLock(fTeeLock);
    if (gTeeWork)
        gTeeWork->rpmbWriteAllowed = allow;
    IOLockUnlock(fTeeLock);
}

// Serve QTEE RPMB listener 0x2000 callbacks on PianoKeyboard's registered CBO (0x80000001)
// when they arrive inside our SMCInvoke session (e.g. Gatekeeper enroll/verify).
int32_t PianoFingerprint::handleKbdRpmbListener(struct qtee_callback *cb)
{
    TeeWork *w = gTeeWork;
    struct qtee_arg *a = cb->args;
    if (cb->op == 1u)  // ListenerWait
        return 0;
    if (cb->op != 0u || cb->n != 6u || a[0].type != QteeOB || a[1].type != QteeOB || a[1].size < 4u)
        return -EINVAL;
    for (unsigned i = 2u; i < 6u; ++i)
        if (a[i].type != QteeOO)
            return -EINVAL;

    uint8_t *buf = nullptr;
    uint64_t pa = 0;
    uint32_t len = 0;
    if (piano_devauth_rpmb_buffer(&buf, &pa, &len) != 0 || !buf || len < 20040u)
        return -ENODEV;

    toPoc(buf, len);
    const uint32_t cmd = le32(buf + 0u);
    auto put32 = [](uint8_t *p, uint32_t off, uint32_t v) { memcpy(p + off, &v, 4u); };
    auto be16 = [](const uint8_t *f, uint32_t off) -> uint16_t {
        return static_cast<uint16_t>((uint16_t(f[off]) << 8) | f[off + 1u]);
    };

    if (cmd == 0x101u) {  // CMD_INIT
        const uint32_t ver = le32(buf + 4u);
        uint32_t sec = 0, rel = 0;
        const int32_t st = (ver != 0 && rpmbInfo(&sec, &rel) == kIOReturnSuccess) ? 0 : -1;
        if (st != 0) { sec = 0; rel = 0; }
        const uint32_t outVer = ver >= 2u ? 2u : 1u;
        const uint32_t sz = ver >= 2u ? 40u : 20u;
        memset(buf, 0, sz);
        put32(buf, 0u, 0x101u);
        put32(buf, 4u, outVer);
        put32(buf, 8u, static_cast<uint32_t>(st));
        put32(buf, 12u, sec);
        put32(buf, 16u, rel);
        if (ver >= 2u) put32(buf, 20u, st == 0 ? 9u : 0x7fffffffu);
    } else if (cmd == 0x102u || cmd == 0x103u) {  // CMD_READ / CMD_WRITE
        const uint32_t frames = le32(buf + 4u);
        const uint32_t bytes = le32(buf + 8u);
        const uint32_t off = le32(buf + 12u);
        const uint32_t ver = le32(buf + 16u);
        const uint32_t batch = le32(buf + 20u);
        uint32_t sec = 0, maxF = 0;
        int32_t st = -EPERM;
        uint32_t outBytes = 0;
        if (rpmbInfo(&sec, &maxF) == kIOReturnSuccess && maxF > 0 && frames >= 1u &&
            frames <= kRpmbMaxFrames && frames <= maxF &&
            off >= 24u && off <= len && bytes >= kRpmbFrameBytes && bytes <= len - off &&
            (bytes % kRpmbFrameBytes) == 0u) {
            const uint8_t *in = buf + off;
            const uint16_t type = be16(in, 510u);
            if (cmd == 0x102u) {
                if (bytes == kRpmbFrameBytes && (type == 0x0002u || type == 0x0004u) &&
                    (type != 0x0002u || frames == 1u) && 20u + frames * kRpmbFrameBytes <= len) {
                    uint8_t reqCopy[kRpmbFrameBytes];
                    memcpy(reqCopy, in, kRpmbFrameBytes);
                    const IOReturn rr = rpmbRead(frames, reqCopy, buf + 20u, len - 20u);
                    if (rr == kIOReturnSuccess) {
                        st = 0;
                        outBytes = frames * kRpmbFrameBytes;
                    } else {
                        st = -EIO;
                    }
                }
            } else {  // CMD_WRITE (0x103)
                if (!w->rpmbWriteAllowed) {
                    IOLog("PianoFingerprint: shared-0x2000 RPMB WRITE refused (window closed)\n");
                    st = -EPERM;
                } else if (type == 0x0003u && frames == batch && bytes == frames * kRpmbFrameBytes &&
                           bytes <= sizeof(w->rpmbScratch) && 20u + kRpmbFrameBytes <= len) {
                    memcpy(w->rpmbScratch, in, bytes);
                    uint8_t rspFrame[kRpmbFrameBytes];
                    const IOReturn wr = rpmbWrite(frames, w->rpmbScratch, rspFrame, sizeof(rspFrame));
                    if (wr == kIOReturnSuccess && be16(rspFrame, 510u) == 0x0300u) {
                        memcpy(buf + 20u, rspFrame, kRpmbFrameBytes);
                        st = 0;
                        outBytes = kRpmbFrameBytes;
                    } else {
                        st = -EIO;
                    }
                    IOLog("PianoFingerprint: shared-0x2000 RPMB WRITE frames=%u st=%d\n", frames, st);
                    bzero(w->rpmbScratch, bytes);
                    bzero(rspFrame, sizeof(rspFrame));
                }
            }
        }
        put32(buf, 0u, cmd);
        put32(buf, 4u, static_cast<uint32_t>(st));
        put32(buf, 8u, st == 0 ? outBytes : 0u);
        put32(buf, 12u, 20u);
        put32(buf, 16u, ver);
    } else if (cmd == 0x104u) {  // CMD_PARTITION: always refused
        put32(buf, 0u, 0x104u);
        put32(buf, 4u, static_cast<uint32_t>(-1));
        put32(buf, 8u, 0u);
        put32(buf, 12u, 16u);
    } else {
        return -EINVAL;
    }

    toPoc(buf, len);
    a[0].size = 0u;
    putLe(static_cast<uint8_t *>(a[1].buf), 0u, 4u);
    a[1].size = 4u;
    for (unsigned i = 2u; i < 6u; ++i)
        a[i].object = QTEE_OBJ_NULL;
    return 0;
}

IOReturn PianoFingerprint::runTeeLoop(bool startWithCallbackReply, PianoFpTeeReply *reply)
{
    TeeWork *w = gTeeWork;
    memset(reply, 0, sizeof(*reply));

    bool isCbReply = startWithCallbackReply;
    for (;;) {
        uint64_t type = 0;
        int64_t res = 0;
        const int err = teeSmcExchange(isCbReply, &type, &res);
        if (err) {
            w->callbackPending = false;
            reply->state = kPianoFpTeeError;
            reply->scm_error = err;
            return kIOReturnSuccess;
        }
        if (type != QTEE_RESULT_CALLBACK) {
            drainAsyncReleases(w->outBuf.va, w->outBuf.bytes, 0,
                               reply->released_ids, &reply->num_releases);
            w->callbackPending = false;
            reply->state = kPianoFpTeeDone;
            reply->qtee_result = static_cast<int32_t>(res);
            if (reply->qtee_result == 0) {
                if (qtee_read_invoke(w->inBuf.va, w->inBuf.bytes,
                                     w->pendingInvokeArgs, w->pendingInvokeNumArgs) != 0) {
                    reply->qtee_result = QTEE_ERR_UNAVAIL;
                } else {
                    reply->num_args = w->pendingInvokeNumArgs;
                    uint32_t off = 0u;
                    for (uint32_t i = 0; i < w->pendingInvokeNumArgs; ++i) {
                        const struct qtee_arg &a = w->pendingInvokeArgs[i];
                        reply->args[i].type = a.type;
                        if (a.type == QteeOB) {
                            if (off + a.size > PIANO_FP_TEE_INLINE_BYTES) {
                                reply->qtee_result = QTEE_ERR_UNAVAIL;
                                break;
                            }
                            if (a.size)
                                memcpy(reply->data + off, a.buf, a.size);
                            reply->args[i].offset = off;
                            reply->args[i].size = a.size;
                            off += (a.size + 7u) & ~7u;
                        } else if (a.type == QteeOO) {
                            reply->args[i].object = a.object;
                        }
                    }
                    reply->data_bytes = off;
                }
            }
            return kIOReturnSuccess;
        }

        if (w->answeredInCurrentInvoke >= QTEE_MAX_CALLBACKS) {
            w->failed = true;
            w->callbackPending = false;
            reply->state = kPianoFpTeeError;
            reply->scm_error = QTEE_ERR_TOO_MANY_CALLBACKS;
            return kIOReturnSuccess;
        }
        ++w->answeredInCurrentInvoke;
        ++w->callbacks;
        drainAsyncReleases(w->outBuf.va, w->outBuf.bytes, 1,
                           reply->released_ids, &reply->num_releases);

        const uint32_t cxt = le32(w->outBuf.va + 4u);
        const uint32_t op = le32(w->outBuf.va + 8u) & 0xffffu;

        // Handle non-local, kernel-hosted Primordial, or kernel SHM RETAIN/RELEASE in-kernel
        if (!(cxt & QTEE_OBJ_LOCAL)) {
            putLe(w->outBuf.va, static_cast<uint32_t>(QTEE_ERR_UNAVAIL), 4u);
            isCbReply = true;
            continue;
        }
        if (op == QTEE_OP_RELEASE || op == QTEE_OP_RETAIN) {
            if (op == QTEE_OP_RELEASE && cxt >= PIANO_FP_OBJ_USER_BASE &&
                reply->num_releases < PIANO_FP_TEE_MAX_RELEASES) {
                reply->released_ids[reply->num_releases++] = cxt;
            }
            putLe(w->outBuf.va, 0u, 4u);
            isCbReply = true;
            continue;
        }
        if (qtee_parse_callback(w->outBuf.va, w->outBuf.bytes, &w->pendingCb) != 0) {
            putLe(w->outBuf.va, static_cast<uint32_t>(QTEE_ERR_UNAVAIL), 4u);
            isCbReply = true;
            continue;
        }
        w->pendingCb.cxt = cxt;
        w->pendingCb.op = op;

        if (cxt == PIANO_FP_OBJ_PRIMORDIAL) {
            const int32_t pr = handlePrimordial(&w->pendingCb);
            qtee_finish_callback(w->outBuf.va, w->outBuf.bytes, &w->pendingCb, mapCallbackResult(pr));
            isCbReply = true;
            continue;
        }
        if (cxt == 0x80000001u) {
            const int32_t rr = handleKbdRpmbListener(&w->pendingCb);
            qtee_finish_callback(w->outBuf.va, w->outBuf.bytes, &w->pendingCb, mapCallbackResult(rr));
            isCbReply = true;
            continue;
        }
        if (cxt < PIANO_FP_OBJ_USER_BASE) {
            // Kernel SHM/mapping objects only support RETAIN/RELEASE
            qtee_finish_callback(w->outBuf.va, w->outBuf.bytes, &w->pendingCb, QTEE_ERR_UNAVAIL);
            isCbReply = true;
            continue;
        }

        // Userland callback object: serialize into reply and pause for kPianoFpSelTeeCallbackReply
        reply->state = kPianoFpTeeNeedCallback;
        reply->cb_cxt = cxt;
        reply->cb_op = op;
        reply->num_args = w->pendingCb.n;
        uint32_t off = 0u;
        bool fit = true;
        for (uint32_t i = 0; i < w->pendingCb.n; ++i) {
            const struct qtee_arg &a = w->pendingCb.args[i];
            reply->args[i].type = a.type;
            if (a.type == QteeIB) {
                if (off + a.size > PIANO_FP_TEE_INLINE_BYTES) {
                    fit = false;
                    break;
                }
                if (a.size)
                    memcpy(reply->data + off, a.buf, a.size);
                reply->args[i].offset = off;
                reply->args[i].size = a.size;
                off += (a.size + 7u) & ~7u;
            } else if (a.type == QteeOB) {
                reply->args[i].size = a.size;  // capacity QTEE offered
            } else if (a.type == QteeIO) {
                reply->args[i].object = a.object;
            }
        }
        if (!fit) {
            qtee_finish_callback(w->outBuf.va, w->outBuf.bytes, &w->pendingCb, QTEE_ERR_KMEM);
            isCbReply = true;
            continue;
        }
        reply->data_bytes = off;
        w->callbackPending = true;
        return kIOReturnSuccess;
    }
}

IOReturn PianoFingerprint::teeInvoke(const PianoFpTeeRequest *req, PianoFpTeeReply *reply)
{
    if (!req || !reply || req->num_args > PIANO_FP_TEE_MAX_ARGS || req->data_bytes > PIANO_FP_TEE_INLINE_BYTES)
        return kIOReturnBadArgument;

    IOLockLock(fTeeLock);
    TeeWork *w = gTeeWork;
    if (!w || !w->ready || w->failed) {
        IOLockUnlock(fTeeLock);
        return kIOReturnNotOpen;
    }
    if (w->callbackPending) {
        IOLockUnlock(fTeeLock);
        return kIOReturnBusy;
    }

    uint32_t obOff = 0u;
    for (uint32_t i = 0; i < req->num_args; ++i) {
        const PianoFpTeeArgDesc &d = req->args[i];
        struct qtee_arg &a = w->pendingInvokeArgs[i];
        a = {d.type, nullptr, 0u, 0u};
        if (d.type == QteeIB) {
            if (d.offset > req->data_bytes || d.size > req->data_bytes - d.offset) {
                IOLockUnlock(fTeeLock);
                return kIOReturnBadArgument;
            }
            a.buf = const_cast<uint8_t *>(req->data + d.offset);
            a.size = d.size;
        } else if (d.type == QteeOB) {
            if (obOff + d.size > PIANO_FP_TEE_INLINE_BYTES) {
                IOLockUnlock(fTeeLock);
                return kIOReturnNoSpace;
            }
            a.buf = w->invokeObScratch + obOff;
            a.size = d.size;
            obOff += (d.size + 7u) & ~7u;
        } else if (d.type == QteeIO) {
            a.object = d.object;
        }
    }
    w->pendingInvokeNumArgs = req->num_args;
    w->answeredInCurrentInvoke = 0u;

    const int buildRc = qtee_build_invoke(w->inBuf.va, w->inBuf.bytes, req->cxt, req->op,
                                          w->pendingInvokeArgs, req->num_args);
    if (buildRc) {
        IOLockUnlock(fTeeLock);
        return kIOReturnBadArgument;
    }
    memset(w->outBuf.va, 0, w->outBuf.bytes);
    ++w->invokes;

    const IOReturn ret = runTeeLoop(false, reply);
    IOLockUnlock(fTeeLock);
    return ret;
}

IOReturn PianoFingerprint::teeCallbackReply(const PianoFpTeeCbReply *cbReply, PianoFpTeeReply *reply)
{
    if (!cbReply || !reply || cbReply->data_bytes > PIANO_FP_TEE_INLINE_BYTES)
        return kIOReturnBadArgument;

    IOLockLock(fTeeLock);
    TeeWork *w = gTeeWork;
    if (!w || !w->ready || w->failed || !w->callbackPending) {
        IOLockUnlock(fTeeLock);
        return kIOReturnNotReady;
    }

    int32_t res = cbReply->cb_result;
    if (res == 0) {
        if (cbReply->num_args != w->pendingCb.n) {
            res = -EINVAL;
        } else {
            for (uint32_t i = 0; i < w->pendingCb.n; ++i) {
                struct qtee_arg &a = w->pendingCb.args[i];
                const PianoFpTeeArgDesc &d = cbReply->args[i];
                if (a.type == QteeOB) {
                    if (d.size > a.size || d.offset > cbReply->data_bytes ||
                        d.size > cbReply->data_bytes - d.offset) {
                        res = -EINVAL;
                        break;
                    }
                    if (d.size)
                        memcpy(a.buf, cbReply->data + d.offset, d.size);
                    a.size = d.size;
                } else if (a.type == QteeOO) {
                    a.object = d.object;
                }
            }
        }
    }
    qtee_finish_callback(w->outBuf.va, w->outBuf.bytes, &w->pendingCb, mapCallbackResult(res));
    w->callbackPending = false;

    const IOReturn ret = runTeeLoop(true, reply);
    IOLockUnlock(fTeeLock);
    return ret;
}

// ---- UFS RPMB ----

IOReturn PianoFingerprint::rpmbInfo(uint32_t *outSectors, uint32_t *outMaxFrames)
{
    IOLockLock(fRpmbLock);
    if (!fRpmbSectors) {
        if (native_ufs_rpmb_info(&fRpmbSectors, &fRpmbMaxFrames) != 0) {
            fRpmbSectors = 0;
            fRpmbMaxFrames = 0;
            IOLockUnlock(fRpmbLock);
            return kIOReturnIOError;
        }
        if (fRpmbMaxFrames > kRpmbMaxFrames)
            fRpmbMaxFrames = kRpmbMaxFrames;
    }
    *outSectors = fRpmbSectors;
    *outMaxFrames = fRpmbMaxFrames;
    IOLockUnlock(fRpmbLock);
    return kIOReturnSuccess;
}

IOReturn PianoFingerprint::rpmbRead(uint32_t frames, const uint8_t *reqFrame, uint8_t *outFrames, uint32_t outCap)
{
    if (!frames || frames > kRpmbMaxFrames || !reqFrame || !outFrames || outCap < frames * kRpmbFrameBytes)
        return kIOReturnBadArgument;
    IOLockLock(fRpmbLock);
    const int rc = native_ufs_rpmb_read(reqFrame, outFrames, frames);
    if (!rc)
        ++fRpmbReads;
    IOLockUnlock(fRpmbLock);
    return rc == 0 ? kIOReturnSuccess : kIOReturnIOError;
}

IOReturn PianoFingerprint::rpmbWrite(uint32_t frames, const uint8_t *reqFrames, uint8_t *outFrame, uint32_t outCap)
{
#if defined(PIANO_FP_HAS_RPMB_WRITE) && PIANO_FP_HAS_RPMB_WRITE
    if (!frames || frames > kRpmbMaxFrames || !reqFrames || !outFrame || outCap < kRpmbFrameBytes)
        return kIOReturnBadArgument;
    // Hard-validate every frame is AUTH_WRITE (0x0003); never allow key programming (0x0001)
    for (uint32_t i = 0; i < frames; ++i) {
        const uint8_t *f = reqFrames + i * kRpmbFrameBytes;
        const uint16_t type = static_cast<uint16_t>((uint16_t(f[510]) << 8) | f[511]);
        if (type != 0x0003u)
            return kIOReturnNotPermitted;
    }
    IOLockLock(fRpmbLock);
    const int rc = native_ufs_rpmb_write(reqFrames, frames, outFrame);
    if (!rc)
        ++fRpmbWrites;
    IOLockUnlock(fRpmbLock);
    return rc == 0 ? kIOReturnSuccess : kIOReturnIOError;
#else
    (void)frames; (void)reqFrames; (void)outFrame; (void)outCap;
    return kIOReturnUnsupported;
#endif
}

// ---- AppleCredentialManager (acm_fastsim=1) Route 2 Touch ID bridge ----

namespace {

constexpr uint32_t kAcmMagic = 0x53435244u;        // "DRCS"
constexpr uint8_t  kAcmCmdAddCredential = 5u;
constexpr uint8_t  kAcmCmdSetEnvVarSecure = 0x18u;
constexpr uint8_t  kAcmProtocol = 2u;
constexpr uint32_t kAcmCredTypeBiometryMatched = 3u;
constexpr uint32_t kAcmAnyTag = 0xffffffffu;
constexpr uint32_t kAcmBioPayloadBytes = 0x131u;   // exact size required by DeserializeCredential (cmp w25, #0x131)
constexpr uint32_t kAcmEnvBiometryAvail = 0x6u;
constexpr uint32_t kAcmEnvBuiltinBiometry = 0x1eu;
// Mesa SEP biometric applet permission bit inside ACM's fastsim engine
// (requiredPermissions = 0x0002090000000000 for BiometryMatched & BuiltinBiometry)
constexpr uint64_t kAcmMesaSepPerm = 0x0000010000000000ULL;

struct AcmRawCallArgs {
    const uint8_t *cmd;
    size_t cmdLen;
    int32_t acmErr;
};

static IOReturn acmRunRawAction(OSObject *target, void *arg0, void *, void *, void *)
{
    (void)target;
    auto *a = static_cast<AcmRawCallArgs *>(arg0);
    uint8_t rsp[64];
    uint32_t rspLen = sizeof(rsp);
    a->acmErr = ProcessRawCommand(a->cmd, a->cmdLen, rsp, &rspLen, kAcmMesaSepPerm);
    return (a->acmErr == 0) ? kIOReturnSuccess : kIOReturnNotPermitted;
}

static IOReturn acmSendCommand(const uint8_t *cmd, size_t cmdLen)
{
    OSDictionary *matching = IOService::serviceMatching("AppleCredentialManager");
    if (!matching)
        return kIOReturnNoMemory;
    OSIterator *iter = IOService::getMatchingServices(matching);
    matching->release();
    if (!iter)
        return kIOReturnNotFound;
    IOService *acm = OSDynamicCast(IOService, iter->getNextObject());
    if (acm)
        acm->retain();
    iter->release();
    if (!acm)
        return kIOReturnNotFound;

    IOWorkLoop *wl = acm->getWorkLoop();
    AcmRawCallArgs args = {cmd, cmdLen, -1};
    if (wl) {
        (void)wl->runAction(&acmRunRawAction, acm, &args);
    } else {
        (void)acmRunRawAction(acm, &args, nullptr, nullptr, nullptr);
    }
    acm->release();
    if (args.acmErr != 0) {
        IOLog("PianoFingerprint: ACM ProcessRawCommand cmd=%u failed acmErr=%d\n",
              cmd[4], args.acmErr);
    }
    return (args.acmErr == 0) ? kIOReturnSuccess : static_cast<IOReturn>(args.acmErr);
}

}  // namespace

IOReturn PianoFingerprint::acmSetBiometry(uint8_t builtinType, uint8_t availMask)
{
    if (builtinType >= 4u)
        return kIOReturnBadArgument;
    uint8_t cmd[13];
    auto sendEnv = [&](uint32_t varId, uint8_t val) -> IOReturn {
        memset(cmd, 0, sizeof(cmd));
        putLe(cmd + 0u, kAcmMagic, 4u);
        cmd[4] = kAcmCmdSetEnvVarSecure;
        cmd[7] = kAcmProtocol;
        putLe(cmd + 8u, varId, 4u);
        cmd[12] = val;
        return acmSendCommand(cmd, sizeof(cmd));
    };
    const IOReturn r1 = sendEnv(kAcmEnvBuiltinBiometry, builtinType);
    const IOReturn r2 = sendEnv(kAcmEnvBiometryAvail, availMask);
    IOLog("PianoFingerprint: ACM set biometry builtin=%u avail=%#x -> r1=0x%x r2=0x%x\n",
          builtinType, availMask, static_cast<unsigned>(r1), static_cast<unsigned>(r2));
    return (r1 == kIOReturnSuccess) ? r2 : r1;
}

IOReturn PianoFingerprint::acmInjectBiometryMatch(const PianoFpAcmMatchReq *req)
{
    if (!req)
        return kIOReturnBadArgument;
    constexpr size_t kFrameBytes = 60u + kAcmBioPayloadBytes;  // 8 hdr + 16 handle + 32 credHdr + 0x134 payload + 4 scope
    uint8_t frame[kFrameBytes];
    memset(frame, 0, sizeof(frame));
    putLe(frame + 0u, kAcmMagic, 4u);
    frame[4] = kAcmCmdAddCredential;
    frame[7] = kAcmProtocol;
    memcpy(frame + 8u, req->acm_handle, 16u);
    // ACMCredential header (32 bytes at frame+24..55)
    putLe(frame + 24u, kAcmCredTypeBiometryMatched, 4u);
    putLe(frame + 28u, 1u, 4u);                  // version
    putLe(frame + 36u, kAcmAnyTag, 4u);          // tag
    putLe(frame + 52u, kAcmBioPayloadBytes, 4u); // dataSize (> 0x130)
    // ACMCredentialDataBiometryMatched payload at frame+56 (x25+0x20 in ACM)
    uint8_t *p = frame + 56u;
    putLe(p + 0x00u, req->flags ? req->flags : 0x4u, 4u);  // bit 2 (0x4) = Touch ID
    memcpy(p + 0x04u, req->template_uuid, 16u);
    memcpy(p + 0x14u, req->catacomb_uuid, 16u);
    memcpy(p + 0x24u, req->db_hash, 32u);
    memcpy(p + 0x48u, req->keybag_uuid, 16u);
    memcpy(p + 0x99u, req->identity_uuid, 16u);
    const uint32_t tokLen = req->unlock_token_len <= 32u ? req->unlock_token_len : 0u;
    putLe(p + 0xadu, tokLen, 4u);
    if (tokLen)
        memcpy(p + 0xb1u, req->unlock_token, tokLen);
    // Scope trailing u32 at frame + 56 + kAcmBioPayloadBytes
    putLe(frame + 56u + kAcmBioPayloadBytes, req->scope ? req->scope : 1u, 4u);

    const IOReturn rc = acmSendCommand(frame, sizeof(frame));
    bzero(frame, sizeof(frame));
    IOLog("PianoFingerprint: ACM inject BiometryMatched scope=%u flags=%#x unlock_uid=%u -> rc=0x%x\n",
          req->scope ? req->scope : 1u, req->flags ? req->flags : 0x4u,
          req->unlock_uid, static_cast<unsigned>(rc));
    if (rc == kIOReturnSuccess && req->unlock_uid != 0u) {
        const IOReturn urc = piano_aks_unlock_with_acm(req->unlock_uid, req->acm_handle);
        IOLog("PianoFingerprint: AKS keybag unlock uid=%u -> 0x%x\n",
              req->unlock_uid, static_cast<unsigned>(urc));
    }
    return rc;
}

// ---- PianoFingerprintUserClient ----

bool PianoFingerprintUserClient::initWithTask(task_t owningTask, void *securityToken,
                                              UInt32 type, OSDictionary *properties)
{
    if (!IOUserClient::initWithTask(owningTask, securityToken, type, properties))
        return false;
    if (clientHasPrivilege(securityToken, kIOClientPrivilegeAdministrator) != kIOReturnSuccess)
        return false;
    fTask = owningTask;
    return true;
}

bool PianoFingerprintUserClient::start(IOService *provider)
{
    if (!IOUserClient::start(provider))
        return false;
    fProvider = OSDynamicCast(PianoFingerprint, provider);
    return fProvider != nullptr;
}

void PianoFingerprintUserClient::stop(IOService *provider)
{
    if (fProvider) {
        if (fSensorOwned) { fProvider->sensorClose(); fSensorOwned = false; }
        if (fTeeOwned)    { fProvider->teeClose(this); fTeeOwned = false; }
    }
    fProvider = nullptr;
    IOUserClient::stop(provider);
}

IOReturn PianoFingerprintUserClient::clientClose()
{
    if (fProvider) {
        if (fSensorOwned) { fProvider->sensorClose(); fSensorOwned = false; }
        if (fTeeOwned)    { fProvider->teeClose(this); fTeeOwned = false; }
    }
    terminate();
    return kIOReturnSuccess;
}

IOReturn PianoFingerprintUserClient::clientMemoryForType(UInt32 type, IOOptionBits *options,
                                                         IOMemoryDescriptor **memory)
{
    if (!fProvider || !memory)
        return kIOReturnBadArgument;
    IOOptionBits mapOpts = 0;
    IOMemoryDescriptor *desc = fProvider->teeCopyShmDescriptor(type, &mapOpts);
    if (!desc)
        return kIOReturnNotFound;
    *memory = desc;
    if (options)
        *options = mapOpts;
    return kIOReturnSuccess;
}

IOReturn PianoFingerprintUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                                                    IOExternalMethodDispatch *, OSObject *, void *)
{
    if (!fProvider || !args)
        return kIOReturnBadArgument;

    switch (selector) {
    case kPianoFpSelSensorOpen: {
        uint32_t cnt = 0;
        const IOReturn r = fProvider->sensorOpen(&cnt);
        if (r == kIOReturnSuccess) {
            fSensorOwned = true;
            if (args->scalarOutputCount >= 1)
                args->scalarOutput[0] = cnt;
        }
        return r;
    }
    case kPianoFpSelSensorClose:
        fSensorOwned = false;
        return fProvider->sensorClose();
    case kPianoFpSelSensorWaitIrq: {
        if (args->scalarInputCount < 1 || args->scalarOutputCount < 2)
            return kIOReturnBadArgument;
        uint32_t fired = 0, cnt = 0;
        const IOReturn r = fProvider->sensorWaitIrq(static_cast<uint32_t>(args->scalarInput[0]), &fired, &cnt);
        args->scalarOutput[0] = fired;
        args->scalarOutput[1] = cnt;
        return r;
    }
    case kPianoFpSelSensorAckIrq:
        return fProvider->sensorAckIrq();
    case kPianoFpSelSensorStatus: {
        if (!args->structureOutput || args->structureOutputSize < sizeof(PianoFpStatus))
            return kIOReturnBadArgument;
        fProvider->fillStatus(static_cast<PianoFpStatus *>(args->structureOutput));
        args->structureOutputSize = sizeof(PianoFpStatus);
        return kIOReturnSuccess;
    }
    case kPianoFpSelTeeOpen: {
        int32_t bridges = -2;
        uint32_t queues = 0;
        const IOReturn r = fProvider->teeOpen(&bridges, &queues);
        if (r == kIOReturnSuccess) {
            fTeeOwned = true;
            if (args->scalarOutputCount >= 1) args->scalarOutput[0] = static_cast<uint64_t>(int64_t(bridges));
            if (args->scalarOutputCount >= 2) args->scalarOutput[1] = queues;
        }
        return r;
    }
    case kPianoFpSelTeeClose:
        fTeeOwned = false;
        return fProvider->teeClose(this);
    case kPianoFpSelTeeAllocShm: {
        if (args->scalarInputCount < 1 || args->scalarOutputCount < 3)
            return kIOReturnBadArgument;
        uint32_t h = 0, objId = 0, actual = 0;
        const IOReturn r = fProvider->teeAllocShm(this, static_cast<uint32_t>(args->scalarInput[0]), &h, &objId, &actual);
        if (r == kIOReturnSuccess) {
            args->scalarOutput[0] = h;
            args->scalarOutput[1] = objId;
            args->scalarOutput[2] = actual;
        }
        return r;
    }
    case kPianoFpSelTeeFreeShm:
        if (args->scalarInputCount < 1)
            return kIOReturnBadArgument;
        return fProvider->teeFreeShm(static_cast<uint32_t>(args->scalarInput[0]));
    case kPianoFpSelTeeInvoke: {
        if (!args->structureInput || args->structureInputSize < sizeof(PianoFpTeeRequest) ||
            !args->structureOutput || args->structureOutputSize < sizeof(PianoFpTeeReply))
            return kIOReturnBadArgument;
        const IOReturn r = fProvider->teeInvoke(static_cast<const PianoFpTeeRequest *>(args->structureInput),
                                                static_cast<PianoFpTeeReply *>(args->structureOutput));
        if (r == kIOReturnSuccess)
            args->structureOutputSize = sizeof(PianoFpTeeReply);
        return r;
    }
    case kPianoFpSelTeeCallbackReply: {
        if (!args->structureInput || args->structureInputSize < sizeof(PianoFpTeeCbReply) ||
            !args->structureOutput || args->structureOutputSize < sizeof(PianoFpTeeReply))
            return kIOReturnBadArgument;
        const IOReturn r = fProvider->teeCallbackReply(static_cast<const PianoFpTeeCbReply *>(args->structureInput),
                                                       static_cast<PianoFpTeeReply *>(args->structureOutput));
        if (r == kIOReturnSuccess)
            args->structureOutputSize = sizeof(PianoFpTeeReply);
        return r;
    }
    case kPianoFpSelRpmbInfo: {
        if (args->scalarOutputCount < 2)
            return kIOReturnBadArgument;
        uint32_t sec = 0, maxF = 0;
        const IOReturn r = fProvider->rpmbInfo(&sec, &maxF);
        if (r == kIOReturnSuccess) {
            args->scalarOutput[0] = sec;
            args->scalarOutput[1] = maxF;
            if (args->scalarOutputCount >= 3) {
                uint8_t *kva = nullptr;
                uint64_t kpa = 0;
                uint32_t ksz = 0;
                args->scalarOutput[2] = (piano_devauth_rpmb_buffer(&kva, &kpa, &ksz) == 0) ? 1u : 0u;
            }
        }
        return r;
    }
    case kPianoFpSelRpmbSetWriteAllow: {
        if (args->scalarInputCount < 1)
            return kIOReturnBadArgument;
        fProvider->rpmbSetWriteAllow(args->scalarInput[0] != 0);
        return kIOReturnSuccess;
    }
    case kPianoFpSelRpmbRead: {
        if (args->scalarInputCount < 1 || !args->structureInput || args->structureInputSize != kRpmbFrameBytes)
            return kIOReturnBadArgument;
        const uint32_t frames = static_cast<uint32_t>(args->scalarInput[0]);
        if (!frames || frames > kRpmbMaxFrames)
            return kIOReturnBadArgument;
        const uint32_t need = frames * kRpmbFrameBytes;
        if (args->structureOutputDescriptor) {
            if (args->structureOutputDescriptor->getLength() < need || !gTeeWork)
                return kIOReturnBadArgument;
            const IOReturn r = fProvider->rpmbRead(frames, static_cast<const uint8_t *>(args->structureInput),
                                                   gTeeWork->rpmbScratch, sizeof(gTeeWork->rpmbScratch));
            if (r == kIOReturnSuccess) {
                args->structureOutputDescriptor->prepare();
                args->structureOutputDescriptor->writeBytes(0, gTeeWork->rpmbScratch, need);
                args->structureOutputDescriptor->complete();
            }
            return r;
        }
        if (!args->structureOutput || args->structureOutputSize < need)
            return kIOReturnBadArgument;
        const IOReturn r = fProvider->rpmbRead(frames, static_cast<const uint8_t *>(args->structureInput),
                                               static_cast<uint8_t *>(args->structureOutput), args->structureOutputSize);
        if (r == kIOReturnSuccess)
            args->structureOutputSize = need;
        return r;
    }
    case kPianoFpSelRpmbWrite: {
        if (args->scalarInputCount < 1 || !args->structureOutput || args->structureOutputSize < kRpmbFrameBytes)
            return kIOReturnBadArgument;
        const uint32_t frames = static_cast<uint32_t>(args->scalarInput[0]);
        if (!frames || frames > kRpmbMaxFrames)
            return kIOReturnBadArgument;
        const uint32_t need = frames * kRpmbFrameBytes;
        if (args->structureInputDescriptor) {
            if (args->structureInputDescriptor->getLength() < need || !gTeeWork)
                return kIOReturnBadArgument;
            args->structureInputDescriptor->prepare();
            args->structureInputDescriptor->readBytes(0, gTeeWork->rpmbScratch, need);
            args->structureInputDescriptor->complete();
            const IOReturn r = fProvider->rpmbWrite(frames, gTeeWork->rpmbScratch,
                                                    static_cast<uint8_t *>(args->structureOutput), args->structureOutputSize);
            if (r == kIOReturnSuccess)
                args->structureOutputSize = kRpmbFrameBytes;
            return r;
        }
        if (!args->structureInput || args->structureInputSize < need)
            return kIOReturnBadArgument;
        const IOReturn r = fProvider->rpmbWrite(frames, static_cast<const uint8_t *>(args->structureInput),
                                                static_cast<uint8_t *>(args->structureOutput), args->structureOutputSize);
        if (r == kIOReturnSuccess)
            args->structureOutputSize = kRpmbFrameBytes;
        return r;
    }
    case kPianoFpSelAcmSetBiometry: {
        if (args->scalarInputCount < 2)
            return kIOReturnBadArgument;
        return fProvider->acmSetBiometry(static_cast<uint8_t>(args->scalarInput[0]),
                                         static_cast<uint8_t>(args->scalarInput[1]));
    }
    case kPianoFpSelAcmInjectMatch: {
        if (!args->structureInput || args->structureInputSize < sizeof(PianoFpAcmMatchReq))
            return kIOReturnBadArgument;
        return fProvider->acmInjectBiometryMatch(static_cast<const PianoFpAcmMatchReq *>(args->structureInput));
    }
    default:
        return kIOReturnUnsupported;
    }
}
