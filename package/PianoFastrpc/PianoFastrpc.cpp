// SPDX-License-Identifier: BSD-2-Clause-Patent
// piano's FastRPC forward driver (the NPU lane's stage S3, RESEARCH.md row S3): the GLINK channel
// fastrpcglink-apps-dsp on PianoCdsp's edge, the compute-cb@1 streams through bypass context banks, the buffer
// pool in XNU-owned low DMA memory, INIT_CREATE of the unsigned PD (fastrpc_shell_unsigned_3 read in place
// from dsp_a), the reverse file service (the libc++ pair from dsp_a, a VFS library directory for the rest), and
// the invoke machinery with the mainline wire semantics behind an IOUserClient (PianoFastrpcUserClient.cpp).
//
// Inert unless the boot arguments piano-cdsp=1 AND piano-fastrpc=1: the personality refuses to match and
// pf_start refuses again, so no SMMU stream is touched, no memory allocated and no channel opened without
// both. The CDSP loader owns the PAS regions. FastRPC waits for the CDSP GLINK edge before allocating DMA memory.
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
uint32_t gFrame;                 // 0 mainline (ctx8 + a tid offset), 1 ctx4, 2 no tid offset

void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void say(const char *fmt, ...) {
    char line[384];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    IOLog("PianoFastrpc: %s\n", line);
}

volatile int32_t gStage, gError;
volatile uint32_t gUp, gStarted, gChannelReady, gDmaUncertain;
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
    if (!pf_stage_allowed(&gKnobs, stage_)) return false;
    say("stage %d (%s): begin", stage_, pf_stage_name(stage_));
    IOSleep(20);
    return true;
}

// The CDSP PAS image remains resident while FastRPC is running. Obtain wired DMA pages
// from XNU so the pool and every user buffer are independently owned.
IOBufferMemoryDescriptor *gPoolMemory;
PfPool gPool;
constexpr uint32_t gBank = PF_BANK;
constexpr uint64_t kDmaLimit = 1ull << PF_DSP_ADDR_BITS;

IOBufferMemoryDescriptor *allocateDma(uint64_t bytes, uint64_t &pa) {
    IOBufferMemoryDescriptor *memory = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous) |
        IOOptionBits(kIOMemoryMapperNone) | IOOptionBits(kIOMapWriteCombineCache), bytes,
        (kDmaLimit - 1) & ~(uint64_t)(pianoram::kPage - 1));
    if (!memory) return nullptr;
    IOByteCount span = 0;
    pa = memory->getPhysicalSegment(0, &span);
    if (!pa || pa >= kDmaLimit || bytes > kDmaLimit - pa || span < bytes ||
        (pa & (pianoram::kPage - 1)) || !pianoram::rangeManaged(pa, bytes)) {
        memory->release();
        return nullptr;
    }
    return memory;
}

uint64_t dspAddress(uint64_t pa) {return (uint64_t)gBank << PF_DSP_ADDR_BITS | pa;}
uint64_t poolDsp(uint64_t off) {return dspAddress(gPool.base + off);}
uint8_t *poolVa(uint64_t off) {return static_cast<uint8_t *>(gPoolMemory->getBytesNoCopy()) + off;}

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

// ---- dsp_a: the shell and the libc++ pair, read in place (a plain FAT volume, no MDT split) ----
struct DspPartition {
    uint32_t lun;
    uint64_t first, cached;
    uint8_t block[4096];
};
static DspPartition *gDsp;
static FatVolume *gDspVolume;

int dspPartitionRead(void *context, uint64_t offset, void *to, size_t length) {
    DspPartition *p = static_cast<DspPartition *>(context);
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

bool mountDsp() {
    if (gDspVolume) return true;
    DspPartition *p = static_cast<DspPartition *>(IOMallocType(DspPartition));
    if (!p) return false;
    uint64_t blocks = 0;
    // ENXIO while the UFS driver is not ready: the caller retries
    if (!native_ufs_part_find("dsp_a", &p->lun, &p->first, &blocks)) {IOFreeType(p, DspPartition); return false;}
    p->cached = UINT64_MAX;
    FatVolume *v = static_cast<FatVolume *>(IOMallocType(FatVolume));
    if (!v) {IOFreeType(p, DspPartition); return false;}
    if (fat_mount(v, blocks * 4096, dspPartitionRead, p)) {
        IOFreeType(v, FatVolume);
        IOFreeType(p, DspPartition);
        return false;
    }
    gDsp = p;
    gDspVolume = v;
    say("dsp_a: LUN %u, %llu blocks of 4 KiB", p->lun, (unsigned long long)blocks);
    return true;
}

// A dsp_a file (its FatFile in normal memory) or a VFS file (its piano_fw handle).
struct DspFile {
    FatFile *fat;      // a dsp_a file
    void *fw;          // a VFS file (piano_fw_*)
    uint64_t size;
};
int dspOpen(const char *fatpath, DspFile *out) {
    if (!mountDsp()) return ENXIO;
    FatFile *f = static_cast<FatFile *>(IOMallocType(FatFile));
    if (!f) return ENOMEM;
    const int rc = fat_open(gDspVolume, fatpath, f);
    if (rc == FatNotFound) {IOFreeType(f, FatFile); return ENOENT;}
    if (rc) {IOFreeType(f, FatFile); return EIO;}
    out->fat = f;
    out->fw = nullptr;
    out->size = f->size;
    return 0;
}
int dspRead(DspFile *f, uint64_t offset, void *to, uint32_t n) {
    return f->fat && !fat_read(gDspVolume, f->fat, offset, to, n) ? 0 : EIO;
}
void dspClose(DspFile *f) {
    if (f->fat) IOFreeType(f->fat, FatFile);
    f->fat = nullptr;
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
    return offset;
}

void poolFree(uint64_t offset, uint64_t bytes) {
    IOLockLock(gBigLock);
    pf_pool_free(&gPool, offset, bytes);
    IOLockUnlock(gBigLock);
}

struct PfBuffer {
    const void *owner;
    IOBufferMemoryDescriptor *memory;
    uint64_t pa, bytes, remoteVa, remoteBytes;
};
PfBuffer gBuffers[kBuffers];

// id ownership: which session's invoke holds response id N (0xff: none); under gBigLock.
uint8_t gIdOwner[256];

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
    pf_msg_pack(msg, s->client_id, tid, ctx, handle, sc, poolDsp((uint64_t)off), (uint64_t)used);
    if (gKnobs.trace) say("invoke: client %u handle %u sc %#x ctx %llx payload +%#llx/%llu", s->client_id, handle, sc,
                          (unsigned long long)ctx, (unsigned long long)off, (unsigned long long)used);
    __asm__ volatile("dsb sy" ::: "memory");
    const int sent = piano_cdsp_glink_send(PF_CHANNEL_NAME, msg, PF_MSG_BYTES);
    int err = sent ? (sent == -2 ? EPIPE : EIO) : 0;
    if (!sent) {
        uint64_t deadline;
        clock_interval_to_deadline(timeoutMs, kMillisecondScale, &deadline);
        while (!__atomic_load_n(&s->resp_id, __ATOMIC_ACQUIRE)) {
            if (!__atomic_load_n(&gChannelReady, __ATOMIC_ACQUIRE)) {err = EPIPE; break;}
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
    if (!err) pf_wire_read_outputs(poolVa((uint64_t)off), args, n);

    if (!sent && err) {
        // A sent request can still reach DMA after the host loses its reply. Keep its
        // allocations wired and stop admitting work on this PD for the rest of the boot.
        __atomic_store_n(&gDmaUncertain, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&gChannelReady, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gUp, 0u, __ATOMIC_RELEASE);
    } else {
        poolFree((uint64_t)off, payloadBytes);
    }
    return err ? err : retval;
}

void channelState(void *, int up) {
    __atomic_store_n(&gChannelReady, up && !__atomic_load_n(&gDmaUncertain, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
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
    for (const char *name : gDspNames) {
        const char *dsp_base = strrchr(name, '/');
        if (strcmp(base, dsp_base ? dsp_base + 1 : name)) continue;
        DspFile *f = static_cast<DspFile *>(IOMallocType(DspFile));
        if (!f) return ENOMEM;
        const int rc = dspOpen(name, f);
        if (rc) {IOFreeType(f, DspFile); return rc;}
        *fh = f;
        *size = f->size;
        return 0;
    }
    char joined[192];
    snprintf(joined, sizeof joined, "%s/%s", gLibDir, base);
    void *fw = nullptr;
    uint64_t bytes = 0;
    const int rc = piano_fw_open(joined, &fw, &bytes);
    if (rc) return rc;
    DspFile *f = static_cast<DspFile *>(IOMallocType(DspFile));
    if (!f) {piano_fw_close(fw); return ENOMEM;}
    f->fat = nullptr;
    f->fw = fw;
    f->size = bytes;
    *fh = f;
    *size = bytes;
    return 0;
}
int fsRead(void *, void *fh, uint64_t offset, uint8_t *to, uint32_t n) {
    DspFile *f = static_cast<DspFile *>(fh);
    if (!f) return EIO;
    if (f->fat) return dspRead(f, offset, to, n);
    return piano_fw_read(f->fw, offset, to, n);
}
void fsClose(void *, void *fh) {
    DspFile *f = static_cast<DspFile *>(fh);
    if (!f) return;
    if (f->fat) dspClose(f);
    else if (f->fw) piano_fw_close(f->fw);
    IOFreeType(f, DspFile);
}
const char *fsGetenv(void *, const char *name) {
    if (!strcmp(name, "ADSP_LIBRARY_PATH") || !strcmp(name, "DSP_LIBRARY_PATH")) return gLibDir;
    return nullptr;
}
void fsPrint(void *, const char *bytes, uint32_t) {say("dsp: %s", bytes);}
int fsMemmap(void *, uint64_t len, uint64_t *pa, uint64_t *dsp) {
    uint64_t bytes = 0;
    const int64_t off = poolAlloc(len, &bytes);
    if (off < 0) return ENOMEM;
    *pa = gPool.base + (uint64_t)off;
    *dsp = poolDsp((uint64_t)off);
    uint8_t req[24], pages[16], rsp[8] = {0};
    PfWireArg args[3];
    const uint32_t sc = pf_mmap_build(req, pages, rsp, args, gSessions[kListener].client_id, PF_MMAP_ADD_PAGES, *dsp, bytes);
    IOLockLock(gSessions[kListener].lock);
    const int rc = invoke(&gSessions[kListener], PF_INIT_HANDLE, sc, args, 3);
    IOLockUnlock(gSessions[kListener].lock);
    if (rc) {
        if (!__atomic_load_n(&gDmaUncertain, __ATOMIC_ACQUIRE)) poolFree((uint64_t)off, bytes);
        return EIO;
    }
    *dsp = pf_get64(rsp);                           // the DSP's own virtual address for the pages
    return 0;
}
const PfFs gFs = {nullptr, fsOpen, fsRead, fsClose, fsGetenv, fsPrint, fsMemmap};

// ---- the serve thread ----
PfServe gServe;
uint8_t *gShadow;                 // normal memory for the calls (the sensors' rule)
uint64_t gServeOff;
thread_t gThread;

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
    if (rc == EPIPE) return 0;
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
    for (uint32_t i = 0; i < length; ++i) gShadow[i] = arena[PF_SERVE_IN_BLOB + i];
    PfCall call;
    gServe.result = pf_serve_call(&gServe, handle, sc, length, gShadow, &call);
    if (gServe.out_length) {
        const uint8_t *out = gShadow + PF_SERVE_IN_CAPACITY;
        for (uint32_t i = 0; i < gServe.out_length; ++i) arena[PF_SERVE_OUT_BLOB + i] = out[i];
    }
    return 1;
}

// The listener registration (remotectl open "adsp_default_listener", register, close, init2), the sensors' order.
int bringListener() {
    static const char name[] = "adsp_default_listener";
    uint8_t a0[8], a1[sizeof name];
    uint8_t o0[4] = {0}, o1[PF_SERVE_ERROR_BYTES] = {0};
    pf_put32(a0, sizeof name);
    pf_put32(a0 + 4, PF_SERVE_ERROR_BYTES);
    memcpy(a1, name, sizeof name);
    PfWireArg args[4] = {
        {0, a0, 8, 0, 0}, {0, a1, sizeof name, 0, 0}, {0, o0, 4, 0, 1}, {0, o1, PF_SERVE_ERROR_BYTES, 0, 1},
    };
    int rc = serveInvoke(PF_LOCAL_REMOTECTL, pf_sc(0, 2, 2), args, 4);   // method 0 = open
    if (rc) return rc;
    const uint32_t handle = pf_get32(o0), dlerr = pf_get32(o1);
    if (!handle || dlerr) {say("remotectl open: handle %u dlerr %u", handle, dlerr); return -5;}
    rc = serveInvoke(handle, pf_sc(0, 0, 0), nullptr, 0);                // register
    if (rc) return rc;
    uint8_t c0[8];
    uint8_t co0[4] = {0};
    PfWireArg cargs[3] = {{0, c0, 8, 0, 0}, {0, co0, 4, 0, 1}, {0, o1, 0, 0, 0}};
    pf_put32(c0, handle);
    pf_put32(c0 + 4, 0);
    serveInvoke(PF_LOCAL_REMOTECTL, pf_sc(1, 1, 2), cargs, 3);           // close (a failure changes nothing)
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
    uint8_t name[PF_INIT_NAME_MAX];
    const uint32_t namelen = (uint32_t)strlen(in.name) + 1;
    memcpy(name, in.name, namelen);
    uint8_t pages[16];
    pf_put64(pages, pages_addr[0]);
    pf_put64(pages + 8, pages_size[0]);
    PfWireArg args[4] = {
        {0, inbuf, 24, 0, 0},
        {0, name, namelen, 0, 0},
        {poolDsp(file_off), 0, file_len, 1, 0},
        {0, pages, 16, 0, 0},
    };
    say("INIT_CREATE: client %u, the shell +%#llx (%llu KiB), init mem %llu KiB, attrs %#x", s->client_id,
        (unsigned long long)file_off, (unsigned long long)(file_len >> 10), (unsigned long long)(imem_rounded >> 10),
        PF_MODE_UNSIGNED_MODULE);
    return invoke(s, PF_INIT_HANDLE, sc, args, 4);
}

void stopServe() {
    __atomic_store_n(&gChannelReady, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gUp, 0u, __ATOMIC_RELEASE);
    gStage = PF_STOPPED;
    say("stopped (%u invokes, %u calls, %u opens, %u missing, %u refused, %u unknown)", gSessions[0].invokes,
        gServe.calls, gServe.opens, gServe.missing, gServe.refused, gServe.unknown);
}

void serveThread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "piano-fastrpc");
    // stage 1: the CDSP's edge (PianoCdsp's bring-up; the delay keeps the boot's console readable)
    for (unsigned s = 0; s < gKnobs.delay; ++s) IOSleep(1000);
    if (!beginStage(PF_WAIT_DSP)) return;
    stage(PF_WAIT_DSP);
    for (unsigned waited = 0;; ++waited) {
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
    uint64_t poolBase = 0;
    gPoolMemory = allocateDma(PF_POOL_BYTES, poolBase);
    if (!gPoolMemory) {note("no contiguous 32-bit DMA memory available"); fail(PF_POOL, -12); return;}
    pf_pool_init(&gPool, poolBase, PF_POOL_BYTES);
    uint64_t serve_bytes = 0;
    const int64_t serve_alloc = poolAlloc(PF_SERVE_BYTES, &serve_bytes);
    if (serve_alloc < 0) {fail(PF_POOL, -2); return;}
    gServeOff = (uint64_t)serve_alloc;
    gShadow = static_cast<uint8_t *>(IOMallocData(PF_SERVE_SHADOW_BYTES));
    if (!gShadow) {fail(PF_POOL, -12); return;}
    memset(gShadow, 0, PF_SERVE_SHADOW_BYTES);
    stage(PF_POOL);

    // stage 4-6: the shell from dsp_a, the channel, the PD (selfpd=0 skips them: SMMU and pool only)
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
        int rc = dspOpen(PF_DSPA_SHELL, &shell);
        for (unsigned tries = 0; rc == ENXIO && tries < 30; ++tries) {IOSleep(1000); rc = dspOpen(PF_DSPA_SHELL, &shell);}
        if (rc) {fail(PF_SHELL, rc); return;}
        uint64_t shell_bytes = 0;
        const int64_t shell_off = poolAlloc(shell.size, &shell_bytes);
        if (shell_off < 0) {dspClose(&shell); fail(PF_SHELL, ENOMEM); return;}
        for (uint64_t done = 0; done < shell.size;) {
            uint8_t bounce[8192];
            const uint32_t take = shell.size - done < sizeof bounce ? (uint32_t)(shell.size - done) : sizeof bounce;
            if (dspRead(&shell, done, bounce, take)) {dspClose(&shell); fail(PF_SHELL, EIO); return;}
            memcpy(poolVa((uint64_t)shell_off) + done, bounce, take);
            done += take;
        }
        dspClose(&shell);
        say("shell: %llu KiB from dsp_a into the pool at +%#llx", (unsigned long long)(shell.size >> 10),
            (unsigned long long)shell_off);
        stage(PF_SHELL);

        if (!beginStage(PF_CHANNEL)) return;
        uint8_t *storage = static_cast<uint8_t *>(IOMallocData(2 * 4096));
        if (!storage) {fail(PF_CHANNEL, ENOMEM); return;}
        PianoCdspGlinkClient client = {channelState, receiveResponse};
        const int rc2 = piano_cdsp_glink_open(PF_CHANNEL_NAME, 4096, 2, storage, &client, nullptr);
        if (rc2) {IOFreeData(storage, 2 * 4096); fail(PF_CHANNEL, rc2); return;}
        uint64_t deadline;
        clock_interval_to_deadline(kInvokeMs, kMillisecondScale, &deadline);
        while (!__atomic_load_n(&gChannelReady, __ATOMIC_ACQUIRE) && piano_cdsp_glink_up() &&
               mach_absolute_time() < deadline) IOSleep(10);
        if (!__atomic_load_n(&gChannelReady, __ATOMIC_ACQUIRE)) {fail(PF_CHANNEL, ETIMEDOUT); return;}
        stage(PF_CHANNEL);

        if (!beginStage(PF_INIT_CREATE)) return;
        sessionInit(&gSessions[kForward], 1);
        sessionInit(&gSessions[kListener], 1);
        rc = initCreate(&gSessions[0], (uint64_t)shell_off, shell.size);
        if (rc) {fail(PF_INIT_CREATE, rc); return;}
        stage(PF_INIT_CREATE);

        if (!beginStage(PF_LISTEN)) return;
        rc = bringListener();
        if (rc) {fail(PF_LISTEN, rc); return;}
        stage(PF_LISTEN);
        say("serving: the file service pulls the DSP's calls (listener handle %u)", PF_LISTENER_HANDLE);
    }
    __atomic_store_n(&gUp, 1u, __ATOMIC_RELEASE);
    stage(PF_SERVE);
    if (gKnobs.selfpd) {
        while (__atomic_load_n(&gUp, __ATOMIC_ACQUIRE) && piano_cdsp_glink_up())
            if (!serveOne()) break;
    } else {
        while (__atomic_load_n(&gUp, __ATOMIC_ACQUIRE) && piano_cdsp_glink_up()) IOSleep(1000);
    }
    stopServe();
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
    memset(gIdOwner, 0xff, sizeof gIdOwner);
    pf_serve_init(&gServe, &gFs, gLibDir);
    if (kernel_thread_start(serveThread, nullptr, &gThread) != KERN_SUCCESS) {fail(PF_WAIT_DSP, -7); return;}
    thread_deallocate(gThread);
}

// ---- the user client's kernel side (PianoFastrpcUser.h) ----
extern "C" int pf_uc_invoke(uint32_t handle, uint32_t sc, PfKernArg *args, uint32_t n) {
    if (handle == PF_INIT_HANDLE) return EPERM;   // the mainline's rule: a user app cannot send kernel RPCs
    if (n > kMaxArgs) return EINVAL;
    if (!gSessions[0].used || !__atomic_load_n(&gUp, __ATOMIC_ACQUIRE)) return EPIPE;
    PfWireArg wire[kMaxArgs];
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
        const uint64_t size = (bytes + pianoram::kPage - 1) & ~(uint64_t)(pianoram::kPage - 1);
        uint64_t pa = 0;
        IOBufferMemoryDescriptor *memory = allocateDma(size, pa);
        if (!memory) return ENOMEM;
        bzero(memory->getBytesNoCopy(), size);
        gBuffers[i] = {owner, memory, pa, size, 0, 0};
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
        uint8_t req[20];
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
    uint32_t attrs[257] = {0};
    uint8_t lenreq[4];
    PfWireArg args[2];
    const uint32_t sc = pf_getinfo_build(lenreq, args, attrs, 257);
    IOLockLock(gSessions[0].lock);
    const int rc = invoke(&gSessions[0], PF_DSP_UTILITIES_HANDLE, sc, args, 2);
    IOLockUnlock(gSessions[0].lock);
    if (rc) return rc == ETIMEDOUT ? ETIMEDOUT : EIO;
    *capability = attrs[1 + attribute_id];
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
        char line[600];
        pf_status_text(line, sizeof line);
        t.add("%s", line);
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

void PianoFastrpc::stop(IOService *provider) {IOService::stop(provider);}

// Clients share one DSP session and own their DMA buffer handles by connection.
IOReturn PianoFastrpc::newUserClient(task_t owningTask, void *securityToken, UInt32 type, IOUserClient **handler) {
    if (!__atomic_load_n(&gUp, __ATOMIC_ACQUIRE) || !__atomic_load_n(&gChannelReady, __ATOMIC_ACQUIRE))
        return kIOReturnNotReady;
    PianoFastrpcUserClient *client = PianoFastrpcUserClient::withTask(owningTask);
    if (!client) return kIOReturnNoMemory;
    if (!client->attach(this)) {client->release(); return kIOReturnError;}
    if (!client->start(this)) {client->detach(this); client->release(); return kIOReturnError;}
    *handler = client;
    return kIOReturnSuccess;
}

OSDefineMetaClassAndStructors(PianoFastrpc, IOService)
