// SPDX-License-Identifier: BSD-2-Clause-Patent
// piano's FastRPC forward driver (the NPU lane's stage S3, RESEARCH.md row S3): the GLINK channel
// fastrpcglink-apps-dsp on PianoCdsp's edge, the compute-cb@1 streams through bypass context banks, the buffer
// pool in low DMA memory, INIT_CREATE of the unsigned PD (fastrpc_shell_unsigned_3 read from dsp_a
// or the staged library directory), the reverse file service (the libc++ pair from dsp_a, a VFS library directory for the rest), and
// the invoke machinery with the mainline wire semantics behind an IOUserClient (PianoFastrpcUserClient.cpp).
//
// Inert unless the boot arguments piano-cdsp=1 AND piano-fastrpc=1: the personality refuses to match and
// pf_start refuses again, so no SMMU stream is touched, no memory allocated and no channel opened without
// both. The CDSP loader owns the PAS regions. FastRPC activates its pool after the CDSP edge and SMMU are ready.
//
// The DSP address arithmetic: every buffer the DSP sees is (bank << 32) | physical with bank = compute-cb@1's
// reg value 1, through bypass banks (the sensors' proven design; the decision and its evidence live in
// S3-FASTRPC.md). The buffers are uncached on the CPU (write-combined Normal
// non-cacheable memory), with a store barrier before a GLINK send.
//
// Boot arguments: piano-fastrpc=1 (the gate), piano-fastrpc-delay=S (default 3), piano-fastrpc-stop=N,
// piano-fastrpc-smmu=0 (the streams must bypass already), piano-fastrpc-trace=0, piano-fastrpc-selfpd=0 (skip
// the kernel's own PD boot: SMMU and pool only), piano-fastrpc-libdir=PATH (the VFS directory the file service
// opens under, default /usr/lib/npu-dsp), piano-fastrpc-frame=N (0 mainline ctx8+tid, 1 ctx4, 2 no tid offset).
#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOPlatformExpert.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <sys/errno.h>
#include <sys/vnode.h>
#include <sys/uio.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <string.h>
#include <PianoObserveSysctl.h>
extern "C" {
#include "QcomGlink.h"      /* intent constants (PianoPower's, imported) */
#include "FatVolume.h"      /* FAT reader from PianoPower */
#include "PianoAdsp.h"      /* piano_fw_*: VFS reads of the library directory */
#include "PianoCdspPlan.h"
#include "PianoCdspGlink.h"
#include "PianoFastrpcPlan.h"
#include "PianoFastrpcWire.h"
#include "PianoFastrpcPool.h"
#include "PianoFastrpcFiles.h"
}
#include "PianoFastrpcUser.h"
#include "SmmuStream.h"     // PianoSensors' copy of PianoDwc3's bypass planner (header-only, templates)
#include "PianoFastrpcUserClient.h"
#include <PianoRam.h>

// NativeUfs (package/NativeUfs), imported: GPT lookup and 4 KiB reads of any LUN, read only.
extern "C" int native_ufs_part_find(const char *name, uint32_t *lun, uint64_t *first, uint64_t *blocks);
extern "C" int native_ufs_part_read(uint32_t lun, uint64_t lba, uint32_t blocks, void *dst);

class PianoFastrpc : public IOService {
    OSDeclareDefaultStructors(PianoFastrpc)
public:
    IOService *probe(IOService *provider, SInt32 *score) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    IOReturn newUserClient(task_t owningTask, void *securityToken, UInt32 type, IOUserClient **handler) override;
};

namespace {
constexpr uint64_t kSmmu = 0x15000000, kSmmuBytes = 0x100000;   // the apps SMMU, as PianoSensors' (arm-smmu-500)
constexpr unsigned kBuffers = 32;
constexpr uint32_t kInvokeMs = 5000;
constexpr unsigned kMaxArgs = 32;

PfKnobs gKnobs = pf_knobs_default();
char gLibDir[96] = "/usr/lib/npu-dsp";
// The VFS candidate path (gLibDir/base), serve thread only: the bring-up's shell open and fsOpen behind the
// file service never run concurrently (one serveThread). Heap-frames stay off the deep open chain's stack.
char gLibPath[192];
uint32_t gFrame;                 // 0 mainline (ctx8 + a tid offset), 1 ctx4, 2 no tid offset

// The line buffer stays under the frame guard (384): the longest message is the bring-up line with a
// 95-byte libdir, near 190 bytes. say() sits on the invoke chain (the trace) and the serve chain alike.
void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void say(const char *fmt, ...) {
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    IOLog("PianoFastrpc: %s\n", line);
}

volatile int32_t gStage, gError;
volatile uint32_t gUp, gStarted, gChannelReady, gDmaUncertain, gStopRequested, gThreadRunning;
bool stopping() {return __atomic_load_n(&gStopRequested, __ATOMIC_ACQUIRE) != 0;}
char gText[128];

void note(const char *text) {
    size_t at = 0;
    for (; text[at] && at < sizeof gText - 1; ++at) gText[at] = text[at];
    gText[at] = 0;
}
void stage(int value) {gStage = value; say("stage %d: %s", value, pf_stage_name(value));}
void fail(int stage_, int error) {
    gError = error;
    gStage = -stage_;
    say("FAILED at stage %d (%s): error %d%s%s", stage_, pf_stage_name(stage_), error, gText[0] ? ", " : "", gText);
}
bool beginStage(int stage_) {
    if (stopping() || !pf_stage_allowed(&gKnobs, stage_)) return false;
    say("stage %d (%s): begin", stage_, pf_stage_name(stage_));
    IOSleep(20);
    return true;
}

// The loader reserves low memory after reconciling the EFI map and inherited DMA.
IOBufferMemoryDescriptor *gFallbackMemory;
PfDmaRange gDmaRange;
IOMemoryMap *gPoolMap;
uint8_t *gPoolVa;
PfPool gPool;
constexpr uint32_t gBank = PF_BANK;
static_assert(PF_DMA_LIMIT == (1ull << PF_DSP_ADDR_BITS));

PfDmaRange reservedDmaRange() {
    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    if (!chosen) return {};
    const OSData *record = OSDynamicCast(OSData, chosen->getProperty(PF_DMA_PROPERTY));
    const OSData *kept = OSDynamicCast(OSData, chosen->getProperty("darwinboot-memory-outside-kept"));
    PfDmaRange range{};
    if (record && kept) {
        range = pf_dma_handoff(record->getBytesNoCopy(), record->getLength(),
                               kept->getBytesNoCopy(), kept->getLength());
    }
    chosen->release();
    if (!range.bytes || pianoram::firmwareRangeOf(range.base, range.bytes) ||
        !pianoram::dram(range.base) || !pianoram::dram(range.base + range.bytes - 1) ||
        !pianoram::rangeUnmanaged(range.base, range.bytes, pianoram::managedPageNumber)) return {};
    return range;
}

IOBufferMemoryDescriptor *allocateDma(uint64_t bytes, PfDmaRange &range) {
    IOBufferMemoryDescriptor *memory = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous) |
        IOOptionBits(kIOMemoryMapperNone) | IOOptionBits(kIOMapWriteCombineCache), bytes,
        (PF_DMA_LIMIT - 1) & ~(PF_POOL_ALIGN - 1));
    if (!memory) return nullptr;
    IOByteCount span = 0;
    const uint64_t pa = memory->getPhysicalSegment(0, &span, kIOMemoryMapperNone);
    if (!pf_dma_range_ok({pa, bytes}) || span < bytes || !pianoram::rangeManaged(pa, bytes)) {
        memory->release();
        return nullptr;
    }
    range = {pa, bytes};
    return memory;
}

bool mapPool() {
    if (!gDmaRange.bytes) return false;
    if (gFallbackMemory) {
        gPoolVa = static_cast<uint8_t *>(gFallbackMemory->getBytesNoCopy());
    } else {
        IODeviceMemory *memory = IODeviceMemory::withRange(gDmaRange.base, gDmaRange.bytes);
        gPoolMap = memory ? memory->map(kIOMapAnywhere | kIOMapWriteCombineCache) : nullptr;
        if (memory) memory->release();
        if (gPoolMap) gPoolVa = reinterpret_cast<uint8_t *>(gPoolMap->getVirtualAddress());
    }
    if (!gPoolVa) return false;
    pf_pool_init(&gPool, gDmaRange.base, gDmaRange.bytes);
    say("pool: %s low DMA at %#llx, %llu KiB", gFallbackMemory ? "wired" : "reserved",
        (unsigned long long)gPool.base, (unsigned long long)(gPool.bytes >> 10));
    return true;
}

uint64_t dspAddress(uint64_t pa) {return pf_dsp_addr(gBank, pa);}
uint64_t poolDsp(uint64_t off) {return dspAddress(gPool.base + off);}
uint8_t *poolVa(uint64_t off) {return gPoolVa + off;}

// ---- the apps SMMU (offsets only; the planner is PianoSensors' proven header) ----
IOMemoryMap *gSmmuMap;
volatile uint8_t *gSmmuVa;
uint32_t smmuRead(uint32_t off) {return *reinterpret_cast<volatile uint32_t *>(gSmmuVa + off);}
void smmuWrite(uint32_t off, uint32_t v) {
    // Gunyah traps these stores. Use a general register even for SCTLR = 0,
    // as in PianoSensors' working bypass setup.
    __asm__ volatile("str %w0, [%1]" :: "r"(v), "r"(gSmmuVa + off) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}
bool mapSmmu() {
    if (gSmmuVa) return true;
    IODeviceMemory *m = IODeviceMemory::withRange(kSmmu, kSmmuBytes);
    if (!m) return false;
    gSmmuMap = m->map(kIOMapAnywhere | kIOMapInhibitCache);
    m->release();
    gSmmuVa = gSmmuMap ? reinterpret_cast<volatile uint8_t *>(gSmmuMap->getVirtualAddress()) : nullptr;
    return gSmmuVa != nullptr;
}
int applySmmu() {
    if (!mapSmmu()) return -12;
    const struct {uint16_t sid, mask;} streams[] = {
        {PF_STREAM_PRIMARY, 0}, {PF_STREAM_ALT1, 0}, {PF_STREAM_ALT2, PF_STREAM_ALT2_MASK},
        {PF_STREAM_ALT2 | PF_STREAM_ALT2_MASK, PF_STREAM_ALT2_MASK},
    };
    int rc = 0;
    for (const auto &stream : streams) {
        const pianosensors::SmmuPlan plan = pianosensors::planSmmuStream(stream.sid, kSmmuBytes, smmuRead, stream.mask);
        uint64_t deadline;
        clock_interval_to_deadline(100, kMillisecondScale, &deadline);
        const char *error = plan.error;
        if (!error && !gKnobs.smmu && !plan.keep) error = "stream does not already bypass";
        if (!error) error = pianosensors::applySmmuStream(plan, stream.sid, smmuRead, smmuWrite,
                                                        [deadline] {return mach_absolute_time() >= deadline;});
        say("SMMU stream %#x: %s (slot %u bank %u)", stream.sid,
            error ? error : plan.keep ? "already bypasses" : "bypass set", plan.slot, plan.bank);
        if (error) rc = -16;
    }
    return rc;
}

// ---- Firmware files. Stock piano puts the CDSP user ELFs in dsp_a:/cdsp. ----
struct DspPartition {
    uint32_t lun;
    uint64_t first, blocks, cached;
    FatVolume volume;
    uint8_t block[4096];
};
const char *const kDspPartitions[] = {"dsp_a", "dsp_b"};
DspPartition *gDsp[sizeof kDspPartitions / sizeof kDspPartitions[0]];

int dspPartitionRead(void *context, uint64_t offset, void *to, size_t length) {
    DspPartition *p = static_cast<DspPartition *>(context);
    const uint64_t bytes = p->blocks * 4096;
    if (offset > bytes || length > bytes - offset) return EINVAL;
    uint8_t *out = static_cast<uint8_t *>(to);
    while (length) {
        const uint64_t lba = offset / 4096;
        const size_t within = (size_t)(offset % 4096);
        if (!within && length >= 4096) {
            const uint32_t n = length / 4096 > 256 ? 256 : (uint32_t)(length / 4096);
            if (!native_ufs_part_read(p->lun, p->first + lba, n, out)) return EIO;
            out += (size_t)n * 4096; offset += (uint64_t)n * 4096; length -= (size_t)n * 4096;
            continue;
        }
        if (p->cached != lba) {
            p->cached = UINT64_MAX;
            if (!native_ufs_part_read(p->lun, p->first + lba, 1, p->block)) return EIO;
            p->cached = lba;
        }
        const size_t take = 4096 - within < length ? 4096 - within : length;
        memcpy(out, p->block + within, take);
        out += take; offset += take; length -= take;
    }
    return 0;
}

DspPartition *mountDsp(unsigned slot) {
    if (gDsp[slot]) return gDsp[slot];
    DspPartition *p = static_cast<DspPartition *>(IOMallocType(DspPartition));
    if (!p) return nullptr;
    if (!native_ufs_part_find(kDspPartitions[slot], &p->lun, &p->first, &p->blocks) ||
        !p->blocks || p->blocks > UINT64_MAX / 4096 || p->first > UINT64_MAX - p->blocks) {
        IOFreeType(p, DspPartition);
        return nullptr;
    }
    p->cached = UINT64_MAX;
    if (fat_mount(&p->volume, p->blocks * 4096, dspPartitionRead, p)) {
        IOFreeType(p, DspPartition);
        return nullptr;
    }
    gDsp[slot] = p;
    say("%s: LUN %u, %llu blocks of 4 KiB", kDspPartitions[slot], p->lun, (unsigned long long)p->blocks);
    return p;
}

struct DspFile {
    DspPartition *partition;
    FatFile fat;
    void *fw;
    uint64_t size;
    const char *source;
};

int fileOpen(const char *base, const char *fatpath, DspFile &file) {
    if (fatpath) {
        for (unsigned slot = 0; slot < sizeof gDsp / sizeof gDsp[0]; ++slot) {
            DspPartition *p = mountDsp(slot);
            if (p && !fat_open(&p->volume, fatpath, &file.fat)) {
                file.partition = p;
                file.size = file.fat.size;
                file.source = kDspPartitions[slot];
                return 0;
            }
        }
    }
    const int n = snprintf(gLibPath, sizeof gLibPath, "%s/%s", gLibDir, base);
    if (n < 0 || (size_t)n >= sizeof gLibPath) return ENAMETOOLONG;
    file.source = gLibDir;
    return piano_fw_open(gLibPath, &file.fw, &file.size);
}

int fileRead(DspFile &f, uint64_t offset, void *to, uint32_t n) {
    if (!n) return 0;
    if (f.partition) return fat_read(&f.partition->volume, &f.fat, offset, to, n) ? EIO : 0;
    return piano_fw_read(f.fw, offset, to, n);
}

void fileClose(DspFile &file) {
    if (file.fw) piano_fw_close(file.fw);
}

// ---- sessions, buffers, the invoke machinery ----
struct PfSession {
    uint8_t used;
    uint32_t client_id, pd;
    uint64_t imem_off, imem_bytes;
    IOLock *lock;                    // one outstanding invoke at a time
    volatile uint32_t resp_id;       // the response register: the id of the response just in
    uint64_t expectedContext;       // protected by gBigLock
    volatile int32_t resp_val;
    uint32_t invokes, timeouts;
};
PfSession gSessions[4];
IOLock *gBigLock;                    // pool and response routing
IOLock *gUserLock;                   // user buffer ownership and use across calls
constexpr unsigned kForward = 0, kListener = 1;

int64_t poolAlloc(uint64_t bytes, uint64_t *rounded) {
    IOLockLock(gBigLock);
    const int64_t offset = pf_pool_alloc(&gPool, bytes, rounded);
    IOLockUnlock(gBigLock);
    if (offset >= 0) pf_dma_zero(poolVa((uint64_t)offset), *rounded);
    return offset;
}

void poolFree(uint64_t offset, uint64_t bytes) {
    IOLockLock(gBigLock);
    pf_pool_free(&gPool, offset, bytes);
    IOLockUnlock(gBigLock);
}

} // namespace

// A CPU mapping holds this descriptor past FREE_DMA_BUFF. Its last reference is
// the point when the pool can safely offer the same pages to another client.
class PfBufferMemory : public IOGeneralMemoryDescriptor {
    OSDeclareDefaultStructors(PfBufferMemory)
    uint64_t offset = 0, bytes = 0;
public:
    bool initRange(uint64_t off, uint64_t size) {
        IOAddressRange range{gPool.base + off, size};
        if (!initWithOptions(&range, 1, 0, nullptr, IOOptionBits(kIODirectionInOut) |
                             IOOptionBits(kIOMemoryTypePhysical64) | IOOptionBits(kIOMemoryMapperNone))) return false;
        offset = off;
        bytes = size;
        return true;
    }
    void free() override {
        const uint64_t off = offset, size = bytes;
        IOGeneralMemoryDescriptor::free();
        if (size) poolFree(off, size);
    }
};
OSDefineMetaClassAndStructors(PfBufferMemory, IOGeneralMemoryDescriptor)

namespace {
struct PfBuffer {
    const void *owner;
    IOMemoryDescriptor *memory;
    uint64_t pa, bytes, remoteVa, remoteBytes;
};
PfBuffer gBuffers[kBuffers];

// id ownership: which session's invoke holds response id N (0xff: none); under gBigLock.
uint8_t gIdOwner[256];
bool gPdLive; // the worker owns PD creation and release

bool releasePdLocked();
bool dmaUncertain() {return __atomic_load_n(&gDmaUncertain, __ATOMIC_ACQUIRE) != 0;}
void quarantineDma() {
    __atomic_store_n(&gDmaUncertain, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&gChannelReady, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gUp, 0u, __ATOMIC_RELEASE);
}

void sessionInit(PfSession *s, uint32_t client_id) {
    s->used = 1;
    s->client_id = client_id;
    s->pd = PF_USER_PD;
    s->resp_id = 0;
    s->expectedContext = 0;
    s->resp_val = 0;
}

// The invoke core. The caller holds s->lock. Returns 0 with the DSP's retval, or the errno that kept it from
// being answered (EPIPE the edge is gone, EIO the send, ETIMEDOUT).
int invoke(PfSession *s, uint32_t handle, uint32_t sc, PfWireArg *args, uint32_t n, uint32_t timeoutMs = kInvokeMs) {
    if (!__atomic_load_n(&gChannelReady, __ATOMIC_ACQUIRE)) return EPIPE;
    static PfWireArg none;
    if (!args) {args = &none; n = 0;}
    if (n > kMaxArgs) return EINVAL;
    uint64_t need = (uint64_t)n * 40 + 8ull * PF_FDLIST_MAX + 4ull * PF_CRCLIST_MAX + 4;
    for (uint32_t i = 0; i < n; ++i) {
        if (!args[i].mapped && args[i].length) need += PF_ALIGN + args[i].length;
        if (args[i].mapped && (args[i].dsp_addr >> 32) != gBank) return EINVAL;
    }
    uint64_t payloadBytes = 0;
    const int64_t off = poolAlloc(need + PF_ALIGN, &payloadBytes);
    if (off < 0) return ENOMEM;
    const int64_t used = pf_wire_build(poolVa((uint64_t)off), payloadBytes, poolDsp((uint64_t)off), args, n, sc);
    if (used < 0) {poolFree((uint64_t)off, payloadBytes); return EINVAL;}

    IOLockLock(gBigLock);
    uint32_t id = 0;
    for (uint32_t t = 1; t <= 255; ++t)
        if (gIdOwner[t] == 0xff) {id = t; gIdOwner[t] = (uint8_t)(s - gSessions); break;}
    static uint32_t seqno;
    if (++seqno == 0) seqno = 1;
    const uint32_t seq = seqno;
    const uint64_t ctx = ((uint64_t)seq << 16) | ((uint64_t)id << (gFrame == 1 ? 4 : 8)) | s->pd;
    s->expectedContext = id ? ctx : 0;
    __atomic_store_n(&s->resp_id, 0u, __ATOMIC_RELAXED);
    IOLockUnlock(gBigLock);
    if (!id) {poolFree((uint64_t)off, payloadBytes); return EBUSY;}

    uint8_t msg[PF_MSG_BYTES];
    const uint32_t tid = gFrame == 2 ? s->client_id : s->client_id + 1000u + (seq & 0xffffu);
    const uint32_t wireClient = handle == PF_INIT_HANDLE || handle == PF_DSP_UTILITIES_HANDLE ? 0 : s->client_id;
    const uint64_t addr = poolDsp((uint64_t)off);
    pf_msg_pack(msg, wireClient, tid, ctx, handle, sc, addr, pf_page_span(addr, (uint64_t)used));
    if (gKnobs.trace) say("invoke: client %u handle %u sc %#x ctx %llx payload +%#llx/%llu", s->client_id, handle, sc,
                          (unsigned long long)ctx, (unsigned long long)off, (unsigned long long)used);
    __asm__ volatile("dsb sy" ::: "memory");
    const int sent = piano_cdsp_glink_send(PF_CHANNEL_NAME, msg, PF_MSG_BYTES);
    int err = sent ? (sent == -2 ? EPIPE : EIO) : 0;
    bool cancelledAfterRelease = false;
    if (!sent) {
        uint64_t deadline;
        clock_interval_to_deadline(timeoutMs, kMillisecondScale, &deadline);
        while (!__atomic_load_n(&s->resp_id, __ATOMIC_ACQUIRE)) {
            if (!__atomic_load_n(&gChannelReady, __ATOMIC_ACQUIRE)) {err = EPIPE; break;}
            if (!timeoutMs && stopping()) {
                // Release the PD through the forward session before abandoning
                // an outstanding NEXT2 and its DMA payload on the listener.
                IOLockLock(gUserLock);
                cancelledAfterRelease = releasePdLocked();
                IOLockUnlock(gUserLock);
                err = ECANCELED;
                break;
            }
            if (timeoutMs && mach_absolute_time() >= deadline) {err = ETIMEDOUT; break;}
            IOSleep(1);
        }
    }
    IOLockLock(gBigLock);
    s->expectedContext = 0;
    gIdOwner[id] = 0xff;
    const int32_t retval = err ? 0 : s->resp_val;
    s->invokes++;
    if (err == ETIMEDOUT) s->timeouts++;
    IOLockUnlock(gBigLock);
    if (!err) {
        __asm__ volatile("dsb sy" ::: "memory");
        pf_wire_read_outputs(poolVa((uint64_t)off), args, n);
    }

    if (!sent && err && !cancelledAfterRelease) {
        // A sent request can still reach DMA after the host loses its reply. Keep its
        // allocations wired and stop admitting work on this PD for the rest of the boot.
        quarantineDma();
    } else {
        poolFree((uint64_t)off, payloadBytes);
    }
    return err ? err : retval;
}

// The caller holds gUserLock, so no new DMA buffer mapping or forward invoke
// can start once INIT_RELEASE has completed.
bool releasePdLocked() {
    if (!gPdLive) return !dmaUncertain();
    uint8_t req[4];
    PfWireArg args[1];
    auto &forward = gSessions[kForward];
    const uint32_t sc = pf_release_build(req, args, forward.client_id);
    IOLockLock(forward.lock);
    const int rc = invoke(&forward, PF_INIT_HANDLE, sc, args, 1);
    IOLockUnlock(forward.lock);
    if (rc) {
        say("INIT_RELEASE: error %d, retaining DMA backing", rc);
        quarantineDma();
        return false;
    }
    say("INIT_RELEASE: acknowledged");
    gPdLive = false;
    __atomic_store_n(&gChannelReady, 0u, __ATOMIC_RELEASE);
    return true;
}

void channelState(void *, int up) {
    __atomic_store_n(&gChannelReady, up && !stopping() && !dmaUncertain(), __ATOMIC_RELEASE);
}

// Only the full context of a live invoke can complete it, including its sequence.
void receiveResponse(void *, const uint8_t *data, uint32_t length) {
    if (length < PF_RSP_BYTES) return;
    uint64_t ctx;
    int32_t val;
    pf_rsp_parse(data, &ctx, &val);
    if (!ctx || ctx == PF_CTX_SENTINEL) return;
    const uint32_t id = (uint32_t)(ctx >> (gFrame == 1 ? 4 : 8)) & 0xffu;
    IOLockLock(gBigLock);
    if (id && gIdOwner[id] < sizeof gSessions / sizeof gSessions[0]) {
        PfSession &session = gSessions[gIdOwner[id]];
        if (session.expectedContext == ctx && !session.resp_id) {
            session.resp_val = val;
            __atomic_store_n(&session.resp_id, id, __ATOMIC_RELEASE);
        }
    }
    IOLockUnlock(gBigLock);
}

// ---- the file service's backend ----
// The dsp_a table (the DSP's basenames served from the partition); everything else opens under the library
// directory (VFS), by basename. Read-only.
const char *const gDspNames[] = {PF_DSPA_LIBCXX, PF_DSPA_LIBCXXABI, PF_DSPA_SHELL};

int fsOpen(void *, const char *path, void **fh, uint64_t *size) {
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    if (!*base || !strcmp(base, ".") || !strcmp(base, "..")) return EINVAL;
    const char *fatpath = nullptr;
    for (const char *name : gDspNames) {
        if (!strcmp(base, strrchr(name, '/') + 1)) {fatpath = name; break;}
    }
    DspFile *f = static_cast<DspFile *>(IOMallocType(DspFile));
    if (!f) return ENOMEM;
    *f = {};
    const int rc = fileOpen(base, fatpath, *f);
    if (rc) {IOFreeType(f, DspFile); return rc;}
    *fh = f;
    *size = f->size;
    return 0;
}
int fsRead(void *, void *fh, uint64_t offset, uint8_t *to, uint32_t n) {
    return fh ? fileRead(*static_cast<DspFile *>(fh), offset, to, n) : EIO;
}
void fsClose(void *, void *fh) {
    DspFile *f = static_cast<DspFile *>(fh);
    if (!f) return;
    fileClose(*f);
    IOFreeType(f, DspFile);
}
const char *fsGetenv(void *, const char *name) {
    if (!strcmp(name, "ADSP_LIBRARY_PATH") || !strcmp(name, "DSP_LIBRARY_PATH")) return gLibDir;
    return nullptr;
}
void fsPrint(void *, const char *bytes, uint32_t) {say("dsp: %s", bytes);}
struct PfHeapSpan {PfHeapSpan *next; uint64_t offset, bytes;};
PfHeapSpan *gHeap;
int fsMemmap(void *, uint64_t len, uint64_t *pa, uint64_t *dsp) {
    PfHeapSpan *span = static_cast<PfHeapSpan *>(IOMallocType(PfHeapSpan));
    if (!span) return ENOMEM;
    uint64_t bytes = 0;
    const int64_t off = poolAlloc(len, &bytes);
    if (off < 0) {IOFreeType(span, PfHeapSpan); return ENOMEM;}
    *pa = gPool.base + (uint64_t)off;
    *dsp = poolDsp((uint64_t)off);
    uint8_t req[24], pages[16], rsp[8] = {0};
    PfWireArg args[3];
    const uint32_t sc = pf_mmap_build(req, pages, rsp, args, gSessions[kListener].client_id, PF_MMAP_ADD_PAGES, *dsp, bytes);
    IOLockLock(gSessions[kListener].lock);
    const int rc = invoke(&gSessions[kListener], PF_INIT_HANDLE, sc, args, 3);
    IOLockUnlock(gSessions[kListener].lock);
    if (rc) {
        if (!dmaUncertain()) poolFree((uint64_t)off, bytes);
        IOFreeType(span, PfHeapSpan);
        return EIO;
    }
    *span = {gHeap, (uint64_t)off, bytes};
    gHeap = span;
    *dsp = pf_get64(rsp); // the DSP's virtual address for these pages
    return *dsp ? 0 : EIO;
}
const PfFs gFs = {nullptr, fsOpen, fsRead, fsClose, fsGetenv, fsPrint, fsMemmap};

// ---- the serve thread ----
PfServe gServe;
PfCall gServeCall;                // the pulled call's layout; one serveThread owns it (gThreadRunning gates it)
// bringListener's wire scratch: the registration runs once, on the serve thread (runSession), never
// concurrent and never nested, so one static block serves it and the frame stays under the 384 guard
// (the arrays alone measured 464 bytes of frame).
struct PfBringScratch {
    uint8_t a0[8];
    uint8_t o0[8];
    uint8_t o1[PF_SERVE_ERROR_BYTES];
    uint8_t c0[8];
    uint8_t co0[4];
    PfWireArg args[4];
    PfWireArg cargs[3];
};
PfBringScratch gBring;
uint8_t *gShadow;                 // normal memory for the calls (the sensors' rule)
uint64_t gServeOff, gServeBytes, gShellOff, gShellBytes;
bool gChannelQueued;
// GLINK can still have a queued OPEN/CLOSE when the worker exits.
uint8_t gChannelStorage[2 * 4096];

int serveInvoke(uint32_t handle, uint32_t sc, PfWireArg *args, uint32_t n, uint32_t timeoutMs = kInvokeMs) {
    IOLockLock(gSessions[kListener].lock);
    const int rc = invoke(&gSessions[kListener], handle, sc, args, n, timeoutMs);
    IOLockUnlock(gSessions[kListener].lock);
    return rc;
}

// One next2 pull + the served call; 1 keeps serving, 0 ends the loop.
int serveOne() {
    static uint32_t failures;
    uint8_t *arena = static_cast<uint8_t *>(poolVa(gServeOff));
    const uint64_t arena_dsp = poolDsp(gServeOff);
    PfWireArg args[4];
    pf_next2_prepare(arena, arena_dsp, gServe.rctx, gServe.result, gServe.out_length, args);
    // NEXT2 can stay pending until the DSP has a reverse call to serve.
    const int rc = serveInvoke(PF_LISTENER_HANDLE, PF_NEXT2_SC, args, 4, 0);
    if (rc == EPIPE || rc == ECANCELED) return 0;
    if (rc) {
        if (++failures > 2) return 0;
        IOSleep(500);
        return 1;
    }
    failures = 0;
    uint32_t rctx = 0, handle = 0, sc = 0, length = 0;
    pf_next2_reply(arena, &rctx, &handle, &sc, &length);
    gServe.rctx = rctx;
    if (length > PF_SERVE_IN_CAPACITY) length = PF_SERVE_IN_CAPACITY;
    pf_dma_read(gShadow, arena + PF_SERVE_IN_BLOB, length);
    gServe.result = pf_serve_call(&gServe, handle, sc, length, gShadow, &gServeCall);
    if (gServe.out_length) {
        const uint8_t *out = gShadow + PF_SERVE_IN_CAPACITY;
        pf_dma_write(arena + PF_SERVE_OUT_BLOB, out, gServe.out_length);
    }
    return 1;
}

// The listener registration (remotectl open "adsp_default_listener", register, close, init2), the sensors' order.
int bringListener() {
    static const char name[] = "adsp_default_listener";
    memset(gBring.o0, 0, sizeof gBring.o0);
    memset(gBring.o1, 0, sizeof gBring.o1);
    pf_put32(gBring.a0, sizeof name);
    pf_put32(gBring.a0 + 4, PF_SERVE_ERROR_BYTES);
    gBring.args[0] = (PfWireArg){0, gBring.a0, 8, 0, 0};
    gBring.args[1] = (PfWireArg){0, name, sizeof name, 0, 0};
    gBring.args[2] = (PfWireArg){0, gBring.o0, sizeof gBring.o0, 0, 1};
    gBring.args[3] = (PfWireArg){0, gBring.o1, sizeof gBring.o1, 0, 1};
    int rc = serveInvoke(PF_LOCAL_REMOTECTL, pf_sc(0, 2, 2), gBring.args, 4);   // method 0 = open
    if (rc) return rc;
    const uint32_t handle = pf_get32(gBring.o0), dlerr = pf_get32(gBring.o0 + 4);
    if (!handle || dlerr) {say("remotectl open: handle %u dlerr %u", handle, dlerr); return -5;}
    rc = serveInvoke(handle, pf_sc(0, 0, 0), nullptr, 0);                // register
    pf_put32(gBring.c0, handle);
    pf_put32(gBring.c0 + 4, 0);
    memset(gBring.co0, 0, sizeof gBring.co0);
    gBring.cargs[0] = (PfWireArg){0, gBring.c0, 8, 0, 0};
    gBring.cargs[1] = (PfWireArg){0, gBring.co0, 4, 0, 1};
    gBring.cargs[2] = (PfWireArg){0, gBring.o1, 0, 0, 1};
    serveInvoke(PF_LOCAL_REMOTECTL, pf_sc(1, 1, 2), gBring.cargs, 3);           // close (a failure changes nothing)
    if (rc) return rc;
    // Registration uses a dynamic handle. INIT2 and NEXT2 use the static listener.
    return serveInvoke(PF_LISTENER_HANDLE, pf_sc(3, 0, 0), nullptr, 0);
}

// INIT_CREATE of the unsigned PD for a session: the shell (already in a pool buffer) + the init memory.
int initCreate(PfSession *s, uint64_t file_off, uint64_t file_len) {
    const uint64_t imem_bytes = pf_init_mem_bytes(file_len);
    uint64_t imem_rounded = 0;
    const int64_t imem = poolAlloc(imem_bytes, &imem_rounded);
    if (imem < 0) return ENOMEM;
    s->imem_off = (uint64_t)imem;
    s->imem_bytes = imem_rounded;
    PfInitCreate in = {s->client_id, PF_MODE_UNSIGNED_MODULE, 0, "piano-fastrpc", poolDsp(file_off), file_len,
                       poolDsp((uint64_t)imem), imem_rounded};
    uint32_t sc = 0, rmid = 0;
    uint64_t pages_addr[1] = {0}, pages_size[1] = {0};
    uint8_t inbuf[24];
    const int rc = pf_init_create_plan(&in, &sc, pages_addr, pages_size, inbuf, &rmid);
    if (rc) return -rc;
    const uint32_t namelen = (uint32_t)strlen(in.name) + 1;
    uint8_t pages[16];
    pf_put64(pages, pages_addr[0]);
    pf_put64(pages + 8, pages_size[0]);
    // The name wire arg points at the literal itself (pf_wire_build only reads it); the copy's frame
    // bytes stay off the bring-up chain's stack.
    PfWireArg args[4] = {
        {0, inbuf, 24, 0, 0},
        {0, in.name, namelen, 0, 0},
        {poolDsp(file_off), 0, file_len, 1, 0},
        {0, pages, 16, 0, 0},
    };
    say("INIT_CREATE: client %u, the shell +%#llx (%llu KiB), init mem %llu KiB, attrs %#x", s->client_id,
        (unsigned long long)file_off, (unsigned long long)(file_len >> 10), (unsigned long long)(imem_rounded >> 10),
        PF_MODE_UNSIGNED_MODULE);
    return invoke(s, PF_INIT_HANDLE, sc, args, 4);
}

void stopServe() {
    __atomic_store_n(&gUp, 0u, __ATOMIC_RELEASE);
    IOLockLock(gUserLock);
    const bool released = releasePdLocked();
    __atomic_store_n(&gChannelReady, 0u, __ATOMIC_RELEASE);
    if (released) {
        for (auto &buffer : gBuffers) {
            if (buffer.memory) buffer.memory->release();
            buffer = {};
        }
    }
    IOLockUnlock(gUserLock);
    if (gChannelQueued) piano_cdsp_glink_close(PF_CHANNEL_NAME);
    pf_serve_close(&gServe);
    for (auto &partition : gDsp) {
        if (partition) IOFreeType(partition, DspPartition);
        partition = nullptr;
    }
    if (gShadow) {
        IOFreeData(gShadow, PF_SERVE_SHADOW_BYTES);
        gShadow = nullptr;
    }
    while (gHeap) {
        auto *span = gHeap;
        gHeap = span->next;
        if (released) poolFree(span->offset, span->bytes);
        IOFreeType(span, PfHeapSpan);
    }
    if (released) {
        if (gShellBytes) poolFree(gShellOff, gShellBytes);
        if (gServeBytes) poolFree(gServeOff, gServeBytes);
        auto &forward = gSessions[kForward];
        if (forward.imem_bytes) poolFree(forward.imem_off, forward.imem_bytes);
    }
    if (gPoolMap) {gPoolMap->release(); gPoolMap = nullptr;}
    if (gFallbackMemory && released) {
        IOLockLock(gBigLock);
        const bool idle = gPool.used_bytes == 0;
        IOLockUnlock(gBigLock);
        if (idle) {gFallbackMemory->release(); gFallbackMemory = nullptr;}
    }
    if (gSmmuMap) {gSmmuMap->release(); gSmmuMap = nullptr; gSmmuVa = nullptr;}
    if (gStage == PF_SERVE) gStage = PF_STOPPED;
    say("stopped (%u invokes, %u calls, %u opens, %u missing, %u refused, %u unknown, DMA %s)",
        gSessions[kForward].invokes, gServe.calls, gServe.opens, gServe.missing, gServe.refused, gServe.unknown,
        released ? "quiesced" : "retained");
}

void runSession() {
    // stage 1: the CDSP's edge (PianoCdsp's bring-up; the delay keeps the boot's console readable)
    for (unsigned s = 0; s < gKnobs.delay && !stopping(); ++s) IOSleep(1000);
    if (!beginStage(PF_WAIT_DSP)) return;
    stage(PF_WAIT_DSP);
    for (unsigned waited = 0;; ++waited) {
        if (stopping()) return;
        if (piano_cdsp_glink_up()) break;
        if (waited >= 120) {fail(PF_WAIT_DSP, -60); return;}
        IOSleep(1000);
    }
    say("the CDSP's edge is up");

    if (!beginStage(PF_SMMU)) return;
    const int smmu_rc = applySmmu();
    if (smmu_rc) {fail(PF_SMMU, smmu_rc); return;}
    stage(PF_SMMU);

    if (!beginStage(PF_POOL)) return;
    if (!mapPool()) {
        note(gDmaRange.bytes ? "could not map the low DMA arena" : "no reserved or wired 32-bit DMA memory available");
        fail(PF_POOL, -12);
        return;
    }
    const int64_t serve_alloc = poolAlloc(PF_SERVE_BYTES, &gServeBytes);
    if (serve_alloc < 0) {fail(PF_POOL, -2); return;}
    gServeOff = (uint64_t)serve_alloc;
    gShadow = static_cast<uint8_t *>(IOMallocData(PF_SERVE_SHADOW_BYTES));
    if (!gShadow) {fail(PF_POOL, -12); return;}
    memset(gShadow, 0, PF_SERVE_SHADOW_BYTES);
    stage(PF_POOL);

    // Stage 4–7: shell, GLINK, unsigned PD and listener (selfpd=0 skips them: SMMU and pool only)
    if (!gKnobs.selfpd) {
        note("selfpd=0: no kernel PD, no channel");
        if (!beginStage(PF_SHELL)) return;
        stage(PF_SHELL);
        if (!beginStage(PF_CHANNEL)) return;
        stage(PF_CHANNEL);
        if (!beginStage(PF_INIT_CREATE)) return;
        stage(PF_INIT_CREATE);
        if (!beginStage(PF_LISTEN)) return;
        stage(PF_LISTEN);
    } else {
        if (!beginStage(PF_SHELL)) return;
        DspFile shell = {};
        const char *base = strrchr(PF_DSPA_SHELL, '/') + 1;
        int rc = fileOpen(base, PF_DSPA_SHELL, shell);
        for (unsigned tries = 0; (rc == ENXIO || rc == ENOENT) && tries < 30 && !stopping(); ++tries) {
            IOSleep(1000);
            rc = fileOpen(base, PF_DSPA_SHELL, shell);
        }
        if (rc) {
            say("shell: could not open %s on dsp_a, dsp_b or under %s", base, gLibDir);
            fail(PF_SHELL, rc);
            return;
        }
        if (!shell.size || shell.size > PF_INIT_FILELEN_MAX) {
            fileClose(shell);
            fail(PF_SHELL, EFBIG);
            return;
        }
        const int64_t shell_off = poolAlloc(shell.size, &gShellBytes);
        if (shell_off < 0) {fileClose(shell); fail(PF_SHELL, ENOMEM); return;}
        gShellOff = (uint64_t)shell_off;
        for (uint64_t done = 0; done < shell.size;) {
            constexpr uint32_t kChunk = 8192;
            const uint32_t take = shell.size - done < kChunk ? (uint32_t)(shell.size - done) : kChunk;
            if (fileRead(shell, done, gShadow, take)) {fileClose(shell); fail(PF_SHELL, EIO); return;}
            pf_dma_write(poolVa((uint64_t)shell_off) + done, gShadow, take);
            done += take;
        }
        fileClose(shell);
        say("shell: %llu KiB from %s into the pool at +%#llx", (unsigned long long)(shell.size >> 10),
            shell.source, (unsigned long long)shell_off);
        stage(PF_SHELL);

        if (!beginStage(PF_CHANNEL)) return;
        PianoCdspGlinkClient client = {channelState, receiveResponse};
        const int rc2 = piano_cdsp_glink_open(PF_CHANNEL_NAME, 4096, 2, gChannelStorage, &client, nullptr);
        if (rc2) {fail(PF_CHANNEL, rc2); return;}
        gChannelQueued = true;
        uint64_t deadline;
        clock_interval_to_deadline(kInvokeMs, kMillisecondScale, &deadline);
        while (!__atomic_load_n(&gChannelReady, __ATOMIC_ACQUIRE) && piano_cdsp_glink_up() &&
               mach_absolute_time() < deadline && !stopping()) IOSleep(10);
        if (!__atomic_load_n(&gChannelReady, __ATOMIC_ACQUIRE)) {fail(PF_CHANNEL, ETIMEDOUT); return;}
        stage(PF_CHANNEL);

        if (!beginStage(PF_INIT_CREATE)) return;
        sessionInit(&gSessions[kForward], 1);
        sessionInit(&gSessions[kListener], 1);
        rc = initCreate(&gSessions[0], (uint64_t)shell_off, shell.size);
        if (rc) {fail(PF_INIT_CREATE, rc); return;}
        gPdLive = true;
        stage(PF_INIT_CREATE);

        if (!beginStage(PF_LISTEN)) return;
        rc = bringListener();
        if (rc) {fail(PF_LISTEN, rc); return;}
        stage(PF_LISTEN);
        say("serving: the file service pulls the DSP's calls (listener handle %u)", PF_LISTENER_HANDLE);
    }
    if (!beginStage(PF_SERVE)) return;
    __atomic_store_n(&gUp, 1u, __ATOMIC_RELEASE);
    stage(PF_SERVE);
    if (gKnobs.selfpd) {
        while (!stopping() && __atomic_load_n(&gUp, __ATOMIC_ACQUIRE) && piano_cdsp_glink_up())
            if (!serveOne()) break;
    } else {
        while (!stopping() && __atomic_load_n(&gUp, __ATOMIC_ACQUIRE) && piano_cdsp_glink_up()) IOSleep(1000);
    }
}

void serveThread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "piano-fastrpc");
    runSession();
    stopServe();
    __atomic_store_n(&gThreadRunning, 0u, __ATOMIC_RELEASE);
}

extern "C" void pf_start(void) {
    if (__atomic_exchange_n(&gStarted, 1u, __ATOMIC_ACQ_REL)) return;
    PE_parse_boot_argn("piano-fastrpc", &gKnobs.enabled, sizeof gKnobs.enabled);
    uint32_t cdsp = 0;
    PE_parse_boot_argn("piano-cdsp", &cdsp, sizeof cdsp);
    if (cdsp != 1 || !pf_requested(&gKnobs)) {
        IOLog("PianoFastrpc: inert (piano-fastrpc=%u; no stream touched, no byte mapped, no channel opened)\n",
              gKnobs.enabled);
        return;
    }
    PE_parse_boot_argn("piano-fastrpc-delay", &gKnobs.delay, sizeof gKnobs.delay);
    PE_parse_boot_argn("piano-fastrpc-stop", &gKnobs.stop, sizeof gKnobs.stop);
    PE_parse_boot_argn("piano-fastrpc-smmu", &gKnobs.smmu, sizeof gKnobs.smmu);
    PE_parse_boot_argn("piano-fastrpc-trace", &gKnobs.trace, sizeof gKnobs.trace);
    PE_parse_boot_argn("piano-fastrpc-selfpd", &gKnobs.selfpd, sizeof gKnobs.selfpd);
    PE_parse_boot_argn("piano-fastrpc-frame", &gFrame, sizeof gFrame);
    PE_parse_boot_argn("piano-fastrpc-libdir", gLibDir, sizeof gLibDir - 1);
    if (gFrame > 2) gFrame = 0;
    say("bring-up: delay %u s, stop before stage %u%s, smmu %s, trace %s, selfpd %s, frame %u, libdir %s", gKnobs.delay,
        gKnobs.stop, gKnobs.stop ? "" : " (none)", gKnobs.smmu ? "on" : "off", gKnobs.trace ? "on" : "off",
        gKnobs.selfpd ? "on" : "off", gFrame, gLibDir);
    gBigLock = IOLockAlloc();
    gUserLock = IOLockAlloc();
    if (!gBigLock || !gUserLock) {fail(PF_WAIT_DSP, -12); return;}
    for (unsigned i = kForward; i <= kListener; ++i) {
        gSessions[i].lock = IOLockAlloc();
        if (!gSessions[i].lock) {fail(PF_WAIT_DSP, ENOMEM); return;}
    }
    // Keep the older VM allocation path available on systems with DMA32 pages
    // in the bootstrap page array. Reserve it before the delayed bring-up.
    if (pf_stage_allowed(&gKnobs, PF_POOL)) {
        gDmaRange = reservedDmaRange();
        if (!gDmaRange.bytes) gFallbackMemory = allocateDma(PF_POOL_BYTES, gDmaRange);
    }
    memset(gIdOwner, 0xff, sizeof gIdOwner);
    pf_serve_init(&gServe, &gFs, gLibDir);
    thread_t thread;
    __atomic_store_n(&gThreadRunning, 1u, __ATOMIC_RELEASE);
    if (kernel_thread_start(serveThread, nullptr, &thread) != KERN_SUCCESS) {
        __atomic_store_n(&gThreadRunning, 0u, __ATOMIC_RELEASE);
        if (gFallbackMemory) {gFallbackMemory->release(); gFallbackMemory = nullptr;}
        fail(PF_WAIT_DSP, -7);
        return;
    }
    thread_deallocate(thread);
}

// ---- the user client's kernel side (PianoFastrpcUser.h) ----
extern "C" int pf_uc_invoke(uint32_t handle, uint32_t sc, PfKernArg *args, uint32_t n, PfWireArg *wire) {
    if (handle == PF_INIT_HANDLE) return EPERM;   // the mainline's rule: a user app cannot send kernel RPCs
    if (n > kMaxArgs) return EINVAL;
    if (!gSessions[0].used || !__atomic_load_n(&gUp, __ATOMIC_ACQUIRE)) return EPIPE;
    for (uint32_t i = 0; i < n; ++i) {
        if (args[i].mapped) wire[i] = (PfWireArg){args[i].dsp, nullptr, args[i].length, 1, args[i].output};
        else wire[i] = (PfWireArg){0, args[i].bounce, args[i].length, 0, args[i].output};
    }
    IOLockLock(gSessions[0].lock);
    const int rc = invoke(&gSessions[0], handle, sc, wire, n);
    IOLockUnlock(gSessions[0].lock);
    return rc;   // the inline outputs were copied back into the bounces by the invoke
}

} // namespace

IOLock *pf_uc_lock() {return gUserLock;}

static PfBuffer *bufferOf(const void *owner, int32_t handle) {
    if (handle <= 0 || handle > (int32_t)kBuffers) return nullptr;
    PfBuffer &buffer = gBuffers[handle - 1];
    return buffer.memory && buffer.owner == owner ? &buffer : nullptr;
}

int pf_uc_alloc_buffer(const void *owner, uint32_t bytes, uint32_t flags, int32_t *handle) {
    (void)flags; // The DMA allocation has one cache mode regardless of heap hints.
    if (!bytes || bytes > 8u * 1024u * 1024u) return EINVAL;
    if (!__atomic_load_n(&gUp, __ATOMIC_ACQUIRE) || !__atomic_load_n(&gChannelReady, __ATOMIC_ACQUIRE)) return EPIPE;
    for (unsigned i = 0; i < kBuffers; ++i) {
        if (gBuffers[i].memory) continue;
        uint64_t size = 0;
        const int64_t offset = poolAlloc(bytes, &size);
        if (offset < 0) return ENOMEM;
        PfBufferMemory *memory = new PfBufferMemory;
        if (!memory || !memory->initRange((uint64_t)offset, size)) {
            if (memory) memory->release();
            poolFree((uint64_t)offset, size);
            return ENOMEM;
        }
        __asm__ volatile("dsb sy" ::: "memory");
        gBuffers[i] = {owner, memory, gPool.base + (uint64_t)offset, size, 0, 0};
        *handle = (int32_t)i + 1;
        return 0;
    }
    return ENOMEM;
}

int pf_uc_free_buffer(const void *owner, int32_t handle) {
    PfBuffer *buffer = bufferOf(owner, handle);
    if (!buffer) return EINVAL;
    if (buffer->remoteVa || __atomic_load_n(&gDmaUncertain, __ATOMIC_ACQUIRE)) return EBUSY;
    // XNU retains the descriptor while any CPU mapping still exists.
    buffer->memory->release();
    *buffer = {};
    return 0;
}

int pf_uc_buffer_arg(const void *owner, int32_t handle, uint64_t length, uint64_t *dsp) {
    const PfBuffer *buffer = bufferOf(owner, handle);
    if (!buffer || length > buffer->bytes) return EINVAL;
    *dsp = dspAddress(buffer->pa);
    return 0;
}

IOMemoryDescriptor *pf_uc_buffer_memory(const void *owner, int32_t handle) {
    const PfBuffer *buffer = bufferOf(owner, handle);
    if (!buffer) return nullptr;
    buffer->memory->retain();
    return buffer->memory;
}

int pf_uc_mmap(const void *owner, uint32_t flags, uint64_t vaddrin, uint64_t bytes, int32_t *handle, uint64_t *dsp) {
    if (flags != PF_MMAP_ADD_PAGES || vaddrin) return EOPNOTSUPP;
    if (!bytes || bytes > UINT32_MAX) return EINVAL;
    int32_t h = 0;
    const int allocated = pf_uc_alloc_buffer(owner, (uint32_t)bytes, 0, &h);
    if (allocated) return allocated;
    PfBuffer &buffer = gBuffers[h - 1];
    uint8_t req[24], pages[16], rsp[8] = {};
    PfWireArg args[3];
    const uint32_t sc = pf_mmap_build(req, pages, rsp, args, gSessions[kForward].client_id,
                                      flags, dspAddress(buffer.pa), buffer.bytes);
    IOLockLock(gSessions[kForward].lock);
    const int rc = invoke(&gSessions[kForward], PF_INIT_HANDLE, sc, args, 3);
    IOLockUnlock(gSessions[kForward].lock);
    if (rc || !pf_get64(rsp)) {
        if (pf_uc_free_buffer(owner, h)) buffer.owner = nullptr;
        return rc == ETIMEDOUT ? ETIMEDOUT : EIO;
    }
    buffer.remoteVa = pf_get64(rsp);
    buffer.remoteBytes = bytes;
    *dsp = buffer.remoteVa;
    *handle = h;
    return 0;
}

int pf_uc_munmap(const void *owner, uint64_t dsp, uint64_t bytes) {
    if (!dsp) return EINVAL;
    for (unsigned i = 0; i < kBuffers; ++i) {
        PfBuffer &buffer = gBuffers[i];
        if (!buffer.memory || buffer.owner != owner || buffer.remoteVa != dsp) continue;
        if (bytes != buffer.remoteBytes && bytes != buffer.bytes) return EINVAL;
        uint8_t req[24];
        PfWireArg args[1];
        const uint32_t sc = pf_munmap_build(req, args, gSessions[kForward].client_id, dsp, buffer.bytes);
        IOLockLock(gSessions[kForward].lock);
        const int rc = invoke(&gSessions[kForward], PF_INIT_HANDLE, sc, args, 1);
        IOLockUnlock(gSessions[kForward].lock);
        if (rc) return rc == ETIMEDOUT ? ETIMEDOUT : EIO;
        buffer.remoteVa = 0;
        return pf_uc_free_buffer(owner, (int32_t)i + 1);
    }
    return EINVAL;
}

void pf_uc_release_buffers(const void *owner) {
    for (unsigned i = 0; i < kBuffers; ++i) {
        PfBuffer &buffer = gBuffers[i];
        if (!buffer.memory || buffer.owner != owner) continue;
        // Preserve pages if teardown cannot prove the DSP released the mapping.
        const int rc = buffer.remoteVa ? pf_uc_munmap(owner, buffer.remoteVa, buffer.remoteBytes)
                                       : pf_uc_free_buffer(owner, (int32_t)i + 1);
        if (rc) buffer.owner = nullptr;
    }
}

extern "C" int pf_uc_set_option(uint32_t request_id, uint32_t value) {
    (void)value;
    if (request_id != 1) return EINVAL;                     // FASTRPC_POLL_MODE is 1: the only request the ABI names
    return EOPNOTSUPP;                                      // poll mode: not supported on this channel (yet)
}

extern "C" int pf_uc_get_info(uint32_t attribute_id, uint32_t *capability) {
    if (attribute_id >= 256) return EOVERFLOW;
    if (!gSessions[0].used || !__atomic_load_n(&gUp, __ATOMIC_ACQUIRE)) return EPIPE;
    // The attribute array is heap, not frame: GET_DSP_INFO runs on the caller's thread under gUserLock, and
    // 1028 bytes of stack there sat on top of the IOKit dispatch (the pad2 overflow's path).
    uint32_t *const attrs = static_cast<uint32_t *>(IOMallocData(sizeof(uint32_t) * 257));
    if (!attrs) return ENOMEM;
    memset(attrs, 0, sizeof(uint32_t) * 257);
    uint8_t lenreq[4];
    PfWireArg args[2];
    const uint32_t sc = pf_getinfo_build(lenreq, args, attrs, 257);
    IOLockLock(gSessions[0].lock);
    const int rc = invoke(&gSessions[0], PF_DSP_UTILITIES_HANDLE, sc, args, 2);
    IOLockUnlock(gSessions[0].lock);
    const uint32_t value = attrs[1 + attribute_id];
    IOFreeData(attrs, sizeof(uint32_t) * 257);
    if (rc) return rc == ETIMEDOUT ? ETIMEDOUT : EIO;
    *capability = value;
    return 0;
}

// One text block for machdep.piano_fastrpc_state (root only).
extern "C" void pf_status_text(char *out, size_t capacity) {
    snprintf(out, capacity,
             "piano-fastrpc version=1 enabled=%u stage=%d (%s) error=%d up=%u\n"
             "pool base=%#llx bytes=%#llx used=%#llx high=%#llx allocs=%u frees=%u failed=%u\n"
             "serve calls=%u opens=%u missing=%u reads=%u refused=%u unknown=%u bytes=%llu note=\"%s\" text=\"%s\"\n",
             gKnobs.enabled, (int)gStage, pf_stage_name((int)gStage), (int)gError,
             __atomic_load_n(&gUp, __ATOMIC_ACQUIRE), gPool.base, gPool.bytes, gPool.used_bytes,
             gPool.high_water, gPool.allocs, gPool.frees, gPool.failed, gServe.calls, gServe.opens, gServe.missing,
             gServe.reads, gServe.refused, gServe.unknown, (unsigned long long)gServe.bytes, gServe.note,
             (const char *)gText);
}
int sysctlFastrpcState(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    return pianoobserve::readOnly(req, [](pianoobserve::Text &t) {
        // The status line is heap: the handler runs on the reader's thread, and a 600-byte frame there
        // would sit under whatever stack the reader brought with it.
        char *const line = static_cast<char *>(IOMallocData(600));
        if (!line) {t.add("piano-fastrpc: no memory\n"); return;}
        pf_status_text(line, 600);
        t.add("%s", line);
        IOFreeData(line, 600);
    });
}

IOService *PianoFastrpc::probe(IOService *provider, SInt32 *score) {
    uint32_t enabled = 0, cdsp = 0;
    PE_parse_boot_argn("piano-fastrpc", &enabled, sizeof enabled);
    PE_parse_boot_argn("piano-cdsp", &cdsp, sizeof cdsp);
    if (enabled != 1 || cdsp != 1 || !OSDynamicCast(IOPlatformExpertDevice, provider)) return nullptr;
    return IOService::probe(provider, score);
}

bool PianoFastrpc::start(IOService *provider) {
    if (!IOService::start(provider)) return false;
    PE_parse_boot_argn("piano-fastrpc", &gKnobs.enabled, sizeof gKnobs.enabled);
    setProperty("piano-fastrpc", gKnobs.enabled, 32);
    pf_start();
    static struct sysctl_oid stateOid;
    pianoobserve::registerReadOnly(stateOid, "piano_fastrpc_state", 0, sysctlFastrpcState);
    registerService();
    return true;
}

void PianoFastrpc::stop(IOService *provider) {
    __atomic_store_n(&gStopRequested, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&gUp, 0u, __ATOMIC_RELEASE);
    while (__atomic_load_n(&gThreadRunning, __ATOMIC_ACQUIRE)) IOSleep(10);
    IOService::stop(provider);
}

// Clients share one DSP session and own their DMA buffer handles by connection.
IOReturn PianoFastrpc::newUserClient(task_t owningTask, void *securityToken, UInt32 type, IOUserClient **handler) {
    if (stopping() || !__atomic_load_n(&gUp, __ATOMIC_ACQUIRE) || !__atomic_load_n(&gChannelReady, __ATOMIC_ACQUIRE))
        return kIOReturnNotReady;
    PianoFastrpcUserClient *client = PianoFastrpcUserClient::withTask(owningTask);
    if (!client) return kIOReturnNoMemory;
    if (!client->attach(this)) {client->release(); return kIOReturnError;}
    if (!client->start(this)) {client->detach(this); client->release(); return kIOReturnError;}
    *handler = client;
    return kIOReturnSuccess;
}

OSDefineMetaClassAndStructors(PianoFastrpc, IOService)
