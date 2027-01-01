// SPDX-License-Identifier: GPL-2.0-or-later
// PianoDpu B1b in the kernel (piano-dpu=2; docs/drivers/dpu.md sections 4.2, 6 and 8): DpuFlip.h's Hw (the MDSS/DPU block mapped
// once; the apps SMMU's page 0 and the DPU bank's page, stores only to that bank; the MDSS SPI 83 through ArmCpu with PianoIrq.h's
// storm guard; the table memory; the surfaces' wired pages), the boot arguments,
// flip startup on the survey's thread, the watch while a surface is on the panel, and the "PianoDpuFlip" platform function.
//   piano-dpu-flip=N      0 keeps the boot framebuffer, 4 (default) serves flips, 5 first shows the DMA4 test cursor.
//   piano-dpu-irq=0       CTL_FLUSH polled every ~1 ms instead of the vsync interrupt (default 1)
//   piano-dpu-flush=MASK  the CTL_FLUSH bits of a flip (default 0: the pipes' own bits)
//   piano-dpu-underrun=0  an underrun is not checked (default 1: counted per frame, the frame stays; a streak of frames with one
//                         gives flips up like a streak of drops, and the watch's second check in a row with one does at once)
//   piano-dpu-latch=MS    the latch timeout (default 50, 10..500): past it that frame is dropped (DpuFlip.h, Recovery)
//   piano-dpu-latch-2stage=1  use adaptive polling when the vsync IRQ is unavailable (default 1)
// The flip service records each latched new surface in the read-only machdep.piano_dpu_flip_ring.
//   piano-dpu-cadence=S   a "cadence N:" line every S s of flips: latched-flip intervals, the clean, the latch wait (default 0: off)
//   piano-dpu-watch=S     the fault/underrun check while a surface is on the panel (default 10, 0 off; nothing wakes while the boot
//                         framebuffer is)
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOEventSource.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <libkern/libkern.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/c++/OSString.h>
#include <kern/clock.h>
#include <kern/cpu_data.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <vm/memory_types.h>
#include "../include/PianoRam.h"   // piano_ram_page_managed (IMPL-WP3), piano_memory_wimg_generation; after the mach headers (ppnum_t)
#include "DpuFlip.h"
#include "DpuExternal.h"
#include "DpuFlipKernel.h"
#include "DpuDpKernel.h"
#include "../common/PianoIrq.h"

extern "C" task_t kernel_task;
extern "C" volatile int32_t piano_dpu_stage;
extern "C" vm_offset_t phystokv_range(uint64_t pa, vm_size_t *length);
extern "C" unsigned pmap_cache_attributes(ppnum_t pn);

class IOSurface;
#if PIANO_DPU_IOSURFACE_CACHE_MODE
uint32_t ioSurfaceCacheMode(const IOSurface *) __asm("__ZNK9IOSurface12getCacheModeEv");
#endif
uint32_t ioSurfaceUnlockSeed(const IOSurface *) __asm("__ZNK9IOSurface13getUnlockSeedEv");
IOMemoryDescriptor *ioSurfaceMemory(const IOSurface *) __asm("__ZNK9IOSurface19getMemoryDescriptorEv");

extern "C" bool native_adreno_display_lease_current(OSObject *,const PianoDpuDirectRequest *);

namespace pianodpu {
namespace {

using pianoirq::dsb;
using pianoirq::rd32;
using pianoirq::wr32;   // a store from a general register, never wzr (the trapped SMMU)

void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void note(const char *fmt, ...)
{
  char line[640];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  IOLog("PianoDpu: %s\n", line);
}

void stage(int32_t value, const char *what)
{
  piano_dpu_stage = value;
  note("%s %d: %s", value < 0 ? "FAILED at stage" : "stage", value < 0 ? -value : value, what);
}

// The CPU caches over [p, p + n) cleaned to the point of coherency by VA (DC CVAC: what the DPU and the SMMU's walker read is in
// memory; a read-permission operation, so a read-only mapping takes it), then DSB.
void cleanRange(const void *p, size_t n)
{
  uint64_t ctr;
  __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
  const uintptr_t line = uintptr_t(4) << ((ctr >> 16) & 15), end = reinterpret_cast<uintptr_t>(p) + n;
  for (uintptr_t a = reinterpret_cast<uintptr_t>(p) & ~(line - 1); a < end; a += line) __asm__ volatile("dc cvac, %0" ::"r"(a) : "memory");
  dsb();
}

IOMemoryMap *mapIo(uint64_t pa, uint64_t bytes)
{
  IODeviceMemory *m = IODeviceMemory::withRange(pa, bytes);
  IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (m) m->release();
  return map;
}

uint64_t nowUs()
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000;
}

// K11 #6: the vsync clients (NativeGopDisplay's GOP vblank and DP head ticks, PianoDpuVblankFunction). A slot holds the
// client's provider-less IOInterruptEventSource (its owner keeps it alive and disarms before it leaves the work loop)
// and the TOP INTR vsync bits it asked for; the SPI 83 handler triggers it on each of its bits. Two slots: the panel's
// instance (INTF1) and the DP head's (INTF0) can be armed at once.
constexpr unsigned kVblankClients = 2;
struct VblankClient {
  IOInterruptEventSource *volatile source;
  volatile uint32_t bits;
  uint64_t *timestamp;
};
VblankClient gVblankClients[kVblankClients];

// Review 2026-12-02 F3: the IRQ-safe gate over this table, made on the first (dis)arm (thread context; the handler only ever
// reads it). An IOSimpleLock with the local interrupts off — the pattern of PianoWifi80211.h's gate and PianoA830.cpp's log
// lock: sound in the primary interrupt context (the handler) and in the caller's work-loop context (vblankFunction), and the
// section is a table store, a register RMW or interruptOccurred (PianoIrq.h: safe in this context), bounded and never slept in.
// The SPI 83 handler holds it across the load of an entry and the trigger of its source together, so the atomic loads alone
// are no longer the whole story: no (dis)arm tears a source down under a dispatch in flight, and a disarm returns only once
// no dispatch into this source remains — the owner's remove-from-work-loop and release then have nothing in flight to race.
// Lock order: the transaction lock outermost, the gate inside it (vblankFunction); the handler takes only the gate and never
// waits on the transaction lock, so the two cannot deadlock.
IOSimpleLock *volatile gVblankGate = nullptr;
IOSimpleLock *vblankGate()
{
  IOSimpleLock *gate = __atomic_load_n(&gVblankGate, __ATOMIC_ACQUIRE);
  if (gate) return gate;
  IOSimpleLock *fresh = IOSimpleLockAlloc();
  if (!fresh) return nullptr;
  if (__atomic_compare_exchange_n(&gVblankGate, &gate, fresh, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return fresh;
  IOSimpleLockFree(fresh);   // a loser: the winner's gate stands, and the CAS left it in `gate`
  return gate;
}

uint32_t vblankClientBits()
{
  uint32_t m = 0;
  for (auto &c : gVblankClients) m |= __atomic_load_n(&c.bits, __ATOMIC_ACQUIRE);
  return m;
}

// The clients whose bit is in `bits`, their sources triggered: the gate held (the handler, and the (dis)arm's ordering with
// it). Nothing is torn down while this runs and nothing can be until it returns — the (dis)arm waits on the same gate.
void fireVblankClients(uint32_t bits)
{
  for (auto &c : gVblankClients)
    if (IOInterruptEventSource *s = __atomic_load_n(&c.source, __ATOMIC_ACQUIRE))
      if (__atomic_load_n(&c.bits, __ATOMIC_ACQUIRE) & bits) {
        if (c.timestamp)
          __atomic_store_n(c.timestamp, mach_absolute_time(), __ATOMIC_RELEASE);
        s->interruptOccurred(nullptr, nullptr, 0);
      }
}

// TOP INTR_EN holds what each of the two outputs wants of it: the panel's engine (with the vsync clients' bits) and the DisplayPort
// output's. Taken alone or inside the client gate; the handler only reads the register.
enum : unsigned { kPanelIntr, kExternalIntr };
IOSimpleLock *gIntrGate;
uint32_t gIntrEnabled[2];
// The bank's TLB invalidations and its fault status belong to one output at a time (Linux arm_smmu_device cb_lock).
IOLock *gTlbLock;

// A window owns the surface and its wired backing.
struct Cookie {
  OSObject *surface;
  IOMemoryDescriptor *memory;
  OSObject *producerLease;
  bool prepared;
  unsigned references = 1;   // window, plus any in-flight readouts
};

// A page the kernel manages (piano_ram_page_managed, PianoRam.h), never compared with the fixed window or gPhysBase/gPhysSize:
// the probed domain is region1 with the firmware's holes excluded plus the adopted pages of region0 (IMPL-WP3).
bool aperturePage(uint64_t pa)
{
  return page_size == 4096 && !(pa & 4095) && pageManaged(pa);
}

// The 4 KiB pages of md (at most max); false with why when a segment is not 4 KiB aligned or there are too many.
bool listPages(IOMemoryDescriptor *md, uint64_t *pages, unsigned max, unsigned *count, const char **why)
{
  const uint64_t length = md->getLength();
  unsigned n = 0;
  for (uint64_t off = 0; off < length;) {
    const uint64_t remaining = length - off;
    IOByteCount seg = 0;
    const addr64_t pa = md->getPhysicalSegment(off, &seg, kIOMemoryMapperNone);
    if (!pa || !seg) {
      *why = "no physical segment";
      return false;
    }
    if ((pa & 0xfffu) || (seg < remaining && (seg & 0xfffu))) {
      *why = "a segment not 4 KiB aligned";
      return false;
    }
    const uint64_t span = seg < remaining ? seg : remaining;
    const uint64_t pageCount = 1 + (span - 1) / 4096;
    if (pageCount > max - n) {
      *why = "more pages than a window";
      return false;
    }
    const uint64_t lastPage = (pageCount - 1) * 4096;
    if (lastPage > UINT64_MAX - pa) {
      *why = "physical segment address overflow";
      return false;
    }
    for (uint64_t i = 0; i < pageCount; ++i) pages[n++] = pa + i * 4096;
    off += span;
  }
  *count = n;
  if (!n) *why = "empty";
  return n != 0;
}

// ------------------------------------------------------------------------------------------------------------- the Hw
void panelFrameStarted();

thread_call_t gStillLook;   // DpuStill.h's look: made before the interrupt is attached, kept for the boot
void stillLook(thread_call_param_t, thread_call_param_t);

class KernelHw {
 public:
  // The MDSS block (0xae00000) and the DPU behind it, one mapping: kMdss .. kMdp + kMdpBytes.
  uintptr_t mdss = 0;
  uintptr_t gccAhb = 0, dispcc = 0;
  bool hwGatedAhb = false;
  // The apps SMMU: page 0 (IDR0/IDR2) and the DPU bank's page (the only page ever stored to).
  uintptr_t smmu0 = 0, smmu1 = 0, bank = 0;
  uint32_t bankOff = 0;
  uint64_t stores = 0, smmuStores = 0, refusedStores = 0;
  uint64_t readOnlyPrepares = 0;   // surfaces prepared kIODirectionOut because their own direction was refused
  // The vsync interrupt.
  pianoirq::SpiLine line{};
  pianoirq::Waiter waiter{};
  pianoirq::MissGuard miss = pianoirq::missGuard(3);
  volatile uint32_t sticky = 0;
  uint32_t seen = 0;
  uint64_t vsyncAbs = 0, vsyncSeq = 0;
  uint64_t lastVsyncAbs() const { return __atomic_load_n(&vsyncAbs, __ATOMIC_ACQUIRE); }
  uint64_t lastVsyncSeq() const { return __atomic_load_n(&vsyncSeq, __ATOMIC_ACQUIRE); }
  bool attached = false;
  volatile uint64_t gated = 0;   // SPI entries that found the display clocks off (machdep.piano_dpu_panel_state irq115_gated)

  bool clocksReady() const
  {
    if (!gccAhb || !dispcc) return false;
    return displayCoreReady([this](uint64_t pa) {
      return pa == kGcc + kGccDispAhb ? rd32(gccAhb) : rd32(dispcc + uintptr_t(pa - kDispCc));
    }, hwGatedAhb);
  }
  uint32_t rd(uint64_t pa)
  {
    if (!mdss || (pa & 3u) || pa < kMdss || pa > kMdp + kMdpBytes - 4 || !clocksReady()) return UINT32_MAX;
    return rd32(mdss + uintptr_t(pa - kMdss));
  }
  void wr(uint64_t pa, uint32_t v)
  {
    if (pa == kMdp + kTopIntrEn) return enableIntr(kPanelIntr, v);
    store(pa, v);
  }
  void store(uint64_t pa, uint32_t v)
  {
    if (!mdss || !ubwc::storable(pa) || !clocksReady()) {
      pianoirq::bump(refusedStores);
      return;
    }
    wr32(mdss + uintptr_t(pa - kMdss), v);
    pianoirq::bump(stores);
  }
  void enableIntr(unsigned output, uint32_t bits)
  {
    if (!gIntrGate) return;   // a vsync client leaves without a flip engine: nothing was enabled
    const IOInterruptState irq = IOSimpleLockLockDisableInterrupt(gIntrGate);
    gIntrEnabled[output] = bits;
    store(kMdp + kTopIntrEn, gIntrEnabled[kPanelIntr] | gIntrEnabled[kExternalIntr]);
    dsb();
    IOSimpleLockUnlockEnableInterrupt(gIntrGate, irq);
  }
  template <class F>
  void withTlbLock(F f)
  {
    IOLockLock(gTlbLock);
    f();
    IOLockUnlock(gTlbLock);
  }
  void barrier() { dsb(); }
  uint32_t smmuRd(uint32_t off)
  {
    if (off & 3u) return 0xffffffffu;
    if (smmu0 && off < 0x1000) return rd32(smmu0 + off);
    if (smmu1 && off >= 0x1000 && off < 0x2000) return rd32(smmu1 + off - 0x1000);
    if (bank && off >= bankOff && off - bankOff < 0x1000) return rd32(bank + (off - bankOff));
    return 0xffffffffu;
  }
  void smmuWr(uint32_t off, uint32_t v)
  {
    if (!bank || (off & 3u) || off < bankOff || off - bankOff >= 0x1000) {   // the route (SMR, S2CR, CBAR, CBA2R) and other banks: never
      pianoirq::bump(refusedStores);
      return;
    }
    wr32(bank + (off - bankOff), v);
    dsb();
    ++smmuStores;
  }
  void smmuWr64(uint32_t off, uint64_t v)
  {
    if (!bank || (off != bankOff + smmu::kTlbival && off != bankOff + smmu::kTlbiipas2l)) {
      pianoirq::bump(refusedStores);
      return;
    }
    const uintptr_t reg = bank + off - bankOff;
    __asm__ volatile("str %x0, [%1]" : : "r"(v), "r"(reg) : "memory");
    ++smmuStores;
  }
  uint64_t nowUs() { return pianodpu::nowUs(); }
  void delayUs(uint32_t us) { IODelay(us); }
  void sleepMs(uint32_t ms) { IOSleep(ms); }

  template <class Fn> void withIntrLock(Fn fn)
  {
    IOSimpleLock *gate = __atomic_load_n(&gVblankGate, __ATOMIC_ACQUIRE);
    // With no gate there is no IRQ, still scheduler or registered client.
    const IOInterruptState irq = gate ? IOSimpleLockLockDisableInterrupt(gate) : 0;
    fn();
    if (gate) IOSimpleLockUnlockEnableInterrupt(gate, irq);
  }

  // A thread call, so the look needs no interrupt and no flip. Any context.
  void lookIn(uint32_t ms)
  {
    uint64_t deadline;
    clock_interval_to_deadline(ms, kMillisecondScale, &deadline);
    thread_call_enter_delayed(gStillLook, deadline);
  }

  static void handler(void *context);
  void attachIrq()
  {
    if (!vblankGate()) return;
    if (!gStillLook) gStillLook = thread_call_allocate_with_options(stillLook, nullptr, THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE);
    if (!gStillLook) return;
    const uint32_t id = pianoirq::intid(flip::kSpiMdss);
    const IOReturn r = line.attach(id, false, &KernelHw::handler, this);
    const uint32_t rb = line.readback;
    attached = r == kIOReturnSuccess;
    note("vsync: SPI %u (INTID %u, level) %s (%#x): readback %#x (group 1 %u, enabled %u, edge %u, priority %#x), router %#llx; %s",
         flip::kSpiMdss, id, attached ? "attached" : "NOT attached", r, rb, rb & 1, (rb >> 1) & 1, (rb >> 2) & 1, (rb >> 8) & 0xff,
         (unsigned long long)line.router, attached ? "INTF1 drives latches and still frames"
                                                   : "CTL_FLUSH polled instead");
  }
  bool irqLive() const { return attached && line.live() && !miss.dead; }
  uint32_t clientVsync() const { return vblankClientBits(); }   // the bits a PianoDpuVblank client owns (K11 #6)
  void irqMiss()
  {
    if (miss.dead) return;
    bool dead = false;
    withIntrLock([&] { dead = miss.miss(); });
    if (dead)
      note("vsync: %u waits with an advancing frame counter and no interrupt (SPI 83 count %llu, %llu strays): polled from now on", miss.run,
           (unsigned long long)line.count(), (unsigned long long)line.strays);
  }
  void irqDelivered() { miss.delivered(); }
  uint64_t irqCount() const { return attached ? line.count() : 0; }
  uint32_t takeIrqBits() { return __atomic_exchange_n(&sticky, 0u, __ATOMIC_ACQ_REL); }
  void vsyncArm() { seen = waiter.now(); }
  bool waitVsync(uint32_t us)
  {
    if (!irqLive()) {
      IOSleep(1);
      return false;
    }
    const uint32_t ms = (us + 999) / 1000;
    const bool woke = waiter.wait(seen, ms ? ms : 1);
    seen = waiter.now();
    return woke;
  }

  void sleepLatchPollUs(uint32_t us)
  {
    if (assert_wait_timeout_with_leeway(reinterpret_cast<event_t>(this), THREAD_UNINT,
                                        TIMEOUT_URGENCY_SYS_CRITICAL | TIMEOUT_URGENCY_LEEWAY, us, 0,
                                        NSEC_PER_USEC) == THREAD_WAITING)
      thread_block(THREAD_CONTINUE_NULL);
  }

  void clean(const void *p, size_t n) { cleanRange(p, n); }

  // The tables: one physically contiguous, cacheable buffer (cleaned after every write), kept for the boot.
  IOBufferMemoryDescriptor *tableMemory = nullptr, *guardMemory = nullptr;
  bool contiguous(IOBufferMemoryDescriptor *&bmd, uint64_t bytes, uint64_t *pa)
  {
    if (!bmd)
      bmd = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous) |
                                                                          IOOptionBits(kIOMemoryMapperNone), bytes, 16384);
    if (!bmd) return false;
    IOByteCount length = 0;
    *pa = bmd->getPhysicalSegment(0, &length, kIOMemoryMapperNone);
    return *pa && !(*pa & 0x3fffu) && length >= bytes && bmd->getBytesNoCopy();
  }
  bool allocTables(uint64_t **cpu, uint64_t *pa)
  {
    if (!contiguous(tableMemory, smmu::kTableBytes, pa)) return false;
    *cpu = static_cast<uint64_t *>(tableMemory->getBytesNoCopy());
    return true;
  }
  bool allocGuard(uint64_t *pa)
  {
    if (!contiguous(guardMemory, 16384, pa)) return false;
    bzero(guardMemory->getBytesNoCopy(), 16384);
    cleanRange(guardMemory->getBytesNoCopy(), 16384);
    return true;
  }

  uint64_t surfaceLength(const PianoDpuFlipRequest &r)
  {
    IOMemoryDescriptor *md = OSDynamicCast(IOMemoryDescriptor, static_cast<OSObject *>(r.memory));
    return md ? md->getLength() : 0;
  }
  bool surfaceMap(const PianoDpuFlipRequest &r, uint64_t *pages, unsigned max, unsigned *count, void **cookie, const char **why,
                  bool cursor = false)
  {
    IOMemoryDescriptor *md = OSDynamicCast(IOMemoryDescriptor, static_cast<OSObject *>(r.memory));
    OSObject *surface = static_cast<OSObject *>(r.surface);
    if (!md || !surface) {
      *why = "not an IOMemoryDescriptor";
      return false;
    }
    // The memory's own direction, read-only only when that is refused (PianoDpuFlipClient.h, pianoPrepareSurface): a first prepare of
    // kIODirectionOut would mark WindowServer's frame "prepared read only" while its window keeps it, and NativeGopDisplay's copy of
    // it could not be prepared any more (2026-11-15: black copies for the rest of the boot after the first flips).
    const PianoPrepared how = pianoPrepareSurface(
        [md](bool readOnly) { return md->prepare(readOnly ? kIODirectionOut : kIODirectionNone) == kIOReturnSuccess; });
    if (how == pianoPrepareNone) {
      *why = "prepare failed";
      return false;
    }
    if (!cursor && how == pianoPrepareReadOnly && readOnlyPrepares++ < 4)
      note("flip: a %llux%llu surface's memory could not be prepared with its own direction (prepared read-only elsewhere?): prepared "
           "read-only (%llu so far)", (unsigned long long)r.width, (unsigned long long)r.height, (unsigned long long)readOnlyPrepares);
    if (!listPages(md, pages, max, count, why)) {
      md->complete();
      return false;
    }
    Cookie *c = static_cast<Cookie *>(IOMallocZero(sizeof(Cookie)));
    if (!c) {
      md->complete();
      *why = "no memory";
      return false;
    }
    c->surface = surface;
    c->memory = md;
    c->prepared = true;
    c->references = 1;
    surface->retain();
    md->retain();
    *cookie = c;
    return true;
  }
  // A direct window's producer lease, replaced (nullptr: released) while the mapping stays. Only the shown and pending frames hold
  // one (NativeAdrenoVm keeps two display leases): from the flush that stages the window to the latch that replaces it.
  void surfaceLease(void *cookie, void *lease)
  {
    Cookie *c = static_cast<Cookie *>(cookie);
    if (!c) return;
    OSObject *next = static_cast<OSObject *>(lease);
    if (c->producerLease == next) return;
    if (c->producerLease) c->producerLease->release();
    c->producerLease = next;
    if (c->producerLease) c->producerLease->retain();
  }
  uint32_t surfaceCacheMode(void *cookie)
  {
#if PIANO_DPU_IOSURFACE_CACHE_MODE
    const Cookie *c = static_cast<Cookie *>(cookie);
    const auto *surface = c->surface->metaCast("IOSurface");
    return surface ? ioSurfaceCacheMode(reinterpret_cast<const IOSurface *>(surface)) : 0;
#else
    return 0;
#endif
  }
  // The window holds its own prepare() of the memory from surfaceMap to surfaceRelease.
  uint64_t surfaceWimgGeneration(void *cookie) { return piano_memory_wimg_generation(static_cast<Cookie *>(cookie)->memory); }
  flip::CleanPages surfaceAttributes(const uint64_t *pages, unsigned count)
  {
    return flip::cachePages(count, [&](unsigned i) { return pages[i] & smmu::kOutMask; },
                            [](uint64_t pa, unsigned &attr) {
                              if (!aperturePage(pa)) return false;
                              attr = pmap_cache_attributes(ppnum_t(pa >> 12));
                              return true;
                            }, VM_WIMG_MASK, VM_WIMG_WCOMB);
  }
  bool surfaceDirectClean(const uint64_t *ptes, unsigned count, uint64_t bytes, uint64_t offset = 0)
  {
    for (unsigned i = 0; i < count; ++i) {
      const uint64_t pa = ptes[i] & smmu::kOutMask;
      if (!aperturePage(pa)) return false;
      const unsigned mode = pmap_cache_attributes(ppnum_t(pa >> 12)) & VM_WIMG_MASK;
      if (mode != VM_WIMG_COPYBACK && mode != VM_WIMG_WCOMB) return false;
    }
    if (!surfaceCleanPhysical(ptes, offset, bytes)) return false;
    barrier();
    return true;
  }
  bool surfaceDirectProducer(const PianoDpuDirectRequest &r)
  {
    return native_adreno_display_lease_current(static_cast<OSObject *>(r.lease),&r);
  }
  bool surfaceDirectCurrent(const PianoDpuFlipRequest &r, uint32_t seed)
  {
    const auto *surface = static_cast<OSObject *>(r.surface)->metaCast("IOSurface");
    const auto *io = reinterpret_cast<const IOSurface *>(surface);
    return io && ioSurfaceMemory(io) == r.memory && ioSurfaceUnlockSeed(io) == seed;
  }
  bool surfaceBackingCurrent(const PianoDpuFlipRequest &r)
  {
    const auto *surface = static_cast<OSObject *>(r.surface)->metaCast("IOSurface");
    const auto *io = reinterpret_cast<const IOSurface *>(surface);
    return io && ioSurfaceMemory(io) == r.memory;
  }
  bool surfaceCleanPhysical(const uint64_t *ptes, uint64_t offset, uint64_t bytes, uint64_t window = smmu::kWideBytes)
  {
    if (offset > window || bytes > window - offset) return false;
    // Use the same wired pages the DPU sees. The DRAM aperture is used solely for maintenance.
    // Bound each contiguous run and finish its DSB on the issuing CPU.
    while (bytes) {
      const uint64_t index = offset >> 12, inPage = offset & 4095;
      const uint64_t page = ptes[index] & smmu::kOutMask;
      if (!aperturePage(page)) return false;
      vm_size_t run = bytes < 4096 - inPage ? bytes : 4096 - inPage;
      for (unsigned i = 1; i < 64 && run < bytes; ++i) {
        const uint64_t next = ptes[index + i] & smmu::kOutMask;
        if (next != page + uint64_t(i) * 4096 || !aperturePage(next)) break;
        run += bytes - run < 4096 ? bytes - run : 4096;
      }
      const vm_offset_t va = phystokv_range(page + inPage, &run);
      if (!va || !run || run > bytes || run > UINTPTR_MAX - va) return false;
      disable_preemption();
      cleanRange(reinterpret_cast<const void *>(va), run);
      enable_preemption();
      offset += run;
      bytes -= run;
    }
    return true;
  }
  void surfaceRelease(void *cookie)
  {
    Cookie *c = static_cast<Cookie *>(cookie);
    if (!c || __atomic_sub_fetch(&c->references, 1, __ATOMIC_ACQ_REL)) return;
    if (c->prepared) c->memory->complete();   // a complete's direction only carries its error/valid flags: none here
    c->memory->release();
    c->surface->release();
    if (c->producerLease) c->producerLease->release();
    IOFree(c, sizeof(Cookie));
  }

  bool cursorTestBuffer(uint64_t *pages, unsigned max, unsigned *count, void **cookie)
  {
    constexpr uint32_t size = 128;
    constexpr size_t bytes = size * size * sizeof(uint32_t);
    // Page-size alignment lets the SMMU map discontiguous 4 KiB pages, as for every scanned surface.
    IOBufferMemoryDescriptor *b = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut, bytes, page_size);
    if (!b) return false;
    uint32_t *px = static_cast<uint32_t *>(b->getBytesNoCopy());
    for (uint32_t y = 0; y < size; ++y)
      for (uint32_t x = 0; x < size; ++x) {
        const bool hole = x >= 40 && x < 88 && y >= 40 && y < 88;
        const uint32_t checker = ((x / 16 + y / 16) & 1) ? 0xff101010 : 0xffffffff;
        px[size_t(y) * size + x] = hole ? 0 : checker;
      }
    cleanRange(px, size_t(bytes));
    const char *why = nullptr;
    if (b->prepare(kIODirectionOut) != kIOReturnSuccess) {
      b->release();
      return false;
    }
    Cookie *c = static_cast<Cookie *>(IOMallocZero(sizeof(Cookie)));
    if (!c || !listPages(b, pages, max, count, &why)) {
      if (why) note("flip 5: the test buffer: %s", why);
      if (c) IOFree(c, sizeof(Cookie));
      b->complete(kIODirectionOut);
      b->release();
      return false;
    }
    b->retain();   // as surface and as memory: two references, as surfaceRelease drops them
    *c = Cookie{b, b, nullptr, true};
    *cookie = c;
    return true;
  }

  void note(const char *fmt, ...) __attribute__((format(printf, 2, 3)))
  {
    char text[640];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
    IOLog("PianoDpu: %s\n", text);
  }
};

constinit KernelHw gHw;

// The DisplayPort output's Hw (DpuExternal.h): the panel's mappings and surfaces, its own interrupts and waits.
class ExternalHw {
 public:
  pianoirq::Waiter waiter{};
  pianoirq::MissGuard miss = pianoirq::missGuard(3);
  volatile uint32_t sticky = 0;
  uint32_t seen = 0;

  uint32_t rd(uint64_t pa) { return gHw.rd(pa); }
  void wr(uint64_t pa, uint32_t v) { gHw.store(pa, v); }
  void barrier() { dsb(); }
  uint32_t smmuRd(uint32_t off) { return gHw.smmuRd(off); }
  void smmuWr(uint32_t off, uint32_t v) { gHw.smmuWr(off, v); }
  void smmuWr64(uint32_t off, uint64_t v) { gHw.smmuWr64(off, v); }
  template <class F> void withTlbLock(F f) { gHw.withTlbLock(f); }
  void clean(const void *p, size_t n) { cleanRange(p, n); }
  uint64_t nowUs() { return pianodpu::nowUs(); }
  void delayUs(uint32_t us) { IODelay(us); }
  void sleepMs(uint32_t ms) { IOSleep(ms); }
  void enable(uint32_t bits) { gHw.enableIntr(kExternalIntr, bits); }
  bool vsyncClient() const { return vblankClientBits() & external::kVsync; }
  void vsyncArm() { seen = waiter.now(); }
  bool waitVsync(uint32_t us)
  {
    if (!irqLive()) {
      IOSleep(1);
      return false;
    }
    const uint32_t ms = (us + 999) / 1000;
    const bool woke = waiter.wait(seen, ms ? ms : 1);
    seen = waiter.now();
    return woke;
  }
  bool irqLive() const { return gHw.attached && gHw.line.live() && !miss.dead; }
  void irqMiss()
  {
    if (!miss.dead && miss.miss()) pianodpu::note("external: %u waits with a vsync pending and no interrupt: polled from now on", miss.run);
  }
  void irqDelivered() { miss.delivered(); }
  uint32_t takeIrqBits() { return __atomic_exchange_n(&sticky, 0u, __ATOMIC_ACQ_REL); }
  uint64_t surfaceLength(const PianoDpuFlipRequest &r) { return gHw.surfaceLength(r); }
  bool surfaceMap(const PianoDpuFlipRequest &r, uint64_t *pages, unsigned max, unsigned *count, void **cookie, const char **why,
                  bool cursor)
  {
    return gHw.surfaceMap(r, pages, max, count, cookie, why, cursor);
  }
  void surfaceRelease(void *cookie) { gHw.surfaceRelease(cookie); }
  uint32_t surfaceCacheMode(void *cookie) { return gHw.surfaceCacheMode(cookie); }
  uint64_t surfaceWimgGeneration(void *cookie) { return gHw.surfaceWimgGeneration(cookie); }
  flip::CleanPages surfaceAttributes(const uint64_t *pages, unsigned count) { return gHw.surfaceAttributes(pages, count); }
  bool surfaceCleanPhysical(const uint64_t *ptes, uint64_t offset, uint64_t bytes, uint64_t window)
  {
    return gHw.surfaceCleanPhysical(ptes, offset, bytes, window);
  }
  void note(const char *fmt, ...) __attribute__((format(printf, 2, 3)))
  {
    char text[640];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
    IOLog("PianoDpu: %s\n", text);
  }
};
constinit ExternalHw gExternalHw;

void KernelHw::handler(void *context)
{
  KernelHw *h = static_cast<KernelHw *>(context);
  if (!h->clocksReady()) {
    // Nothing of MDSS may be read, so nothing can drop the line: returning alone, a line that stays up is taken again for ever
    // (gpu-sleep-irq, 2026-12-26). Nothing here switches these clocks off (DpuMdpClock.h moves PLL0 under a running branch), so
    // there is no off and on to tie the line to: such an entry is a stray, and the storm guard takes the line off at the
    // distributor after 2000 in 100 ms, the waits poll.
    pianoirq::bump(h->gated);
    if (h->line.stray()) {
      h->waiter.kick();
      gExternalHw.waiter.kick();
    }
    return;
  }
  uint32_t bits = 0;
  bool panelBits = false, externalBits = false;
  h->withIntrLock([&] {
    bits = flip::serviceIrq([h](uint64_t pa) { return h->rd(pa); },
                            [h](uint64_t pa, uint32_t v) {
                              if (h->clocksReady()) wr32(h->mdss + uintptr_t(pa - kMdss), v);
                            });
    dsb();
    if (!bits) return;
    if (const uint32_t mine = bits & (external::kVsync | external::kUnderrun)) {
      __atomic_fetch_or(&gExternalHw.sticky, mine, __ATOMIC_RELEASE);
      externalBits = true;
    }
    if (const uint32_t panel = bits & ~(external::kVsync | external::kUnderrun)) {
      if (panel & flip::kVsyncIntf1) {
        __atomic_store_n(&h->vsyncAbs, mach_absolute_time(), __ATOMIC_RELEASE);
        __atomic_add_fetch(&h->vsyncSeq, 1ull, __ATOMIC_RELEASE);
      }
      __atomic_fetch_or(&h->sticky, panel, __ATOMIC_RELEASE);
      if (panel & flip::kVsyncIntf1) panelFrameStarted();
      panelBits = true;
    }
    if (bits & vblankClientBits()) fireVblankClients(bits);
  });
  if (bits) {
    if (panelBits) h->waiter.kick();
    if (externalBits) gExternalHw.waiter.kick();
    return;
  }
  if (h->line.stray()) {   // a storm: the line is off at the GIC now, the waits poll
    h->waiter.kick();
    gExternalHw.waiter.kick();
  }
}

constinit flip::Flipper<KernelHw> gFlipper(gHw);
void panelFrameStarted() { gFlipper.still.frameStarted(); }

void stillLook(thread_call_param_t, thread_call_param_t)
{
  gHw.withIntrLock([] { gFlipper.still.look(); });
}

IOLock *volatile gLock;
const OSSymbol *volatile gSymbol;
volatile bool gServing;            // step 4 ready: requests go to the engine (else refused without the lock)
bool gPanelPaused;                 // under gLock: no flips or watch while timing is stopped
IOInterruptEventSource *gScaleClient;  // under gLock, detached before the IOMFB work loop removes it
uint64_t gPanelEpoch;              // under gLock: invalidate readers across complete panel cycles
pianoirq::Waiter gWatch;           // the watch thread's wake-up: a surface came on the panel
IOService *gOwner;
// The DisplayPort output. gExternalLock: its flips, start and stop, taken alone.
constinit external::Output<ExternalHw> gExternal(gExternalHw);
constinit external::Windows gExternalWindows;
IOBufferMemoryDescriptor *gExternalTables;
IOLock *gExternalLock;
uint64_t gExternalGeneration;   // under gExternalLock: the DP service's head whose frames are taken, 0 while the output is down
volatile bool gExternalReady;   // the bank translates with the output's tables under it, for the boot
volatile bool gExternalScanning;   // the output's timing engine runs: its frames and the panel's share the bank

// The bank as its owner found and planned it, and room for the output's tables under its root.
bool reserveExternal(const smmu::Tables &primary)
{
  const auto &plan = gFlipper.plan;
  uint64_t pa = 0;
  return gHw.smmuRd(smmu::cbarOffset(plan.bank)) == plan.cbar && gHw.smmuRd(smmu::cba2rOffset(plan.bank)) == plan.cba2r &&
         gHw.contiguous(gExternalTables, external::kDmaTableBytes, &pa) &&
         gExternalWindows.reserve(primary, static_cast<uint64_t *>(gExternalTables->getBytesNoCopy()), pa, cleanRange);
}

// The boot loader's table memory for the walk of a bank it translates (piano-dpu-smmu=3): pages mapped on demand, read only.
struct TablePage {
  uint64_t pa;
  IOMemoryMap *map;
};
TablePage gTablePages[16];
unsigned gTablePageCount;
uint64_t tableLoad64(uint64_t pa)
{
  if (pa & 7u) return 0;
  const uint64_t base = pa & ~0xfffull;
  uintptr_t va = 0;
  for (unsigned i = 0; i < gTablePageCount && !va; ++i)
    if (gTablePages[i].pa == base) va = uintptr_t(gTablePages[i].map->getVirtualAddress());
  if (!va && gTablePageCount < 16) {
    IOMemoryMap *map = mapIo(base, 0x1000);
    if (map) {
      gTablePages[gTablePageCount++] = {base, map};
      va = uintptr_t(map->getVirtualAddress());
    }
  }
  if (!va) return 0;
  return uint64_t(rd32(va + uintptr_t(pa & 0xfff))) | uint64_t(rd32(va + uintptr_t(pa & 0xfff) + 4)) << 32;
}

void publish(const char *what)
{
  if (!gOwner) return;
  OSString *s = OSString::withCString(what);
  if (s) {
    gOwner->setProperty("piano-dpu-b1b", s);
    s->release();
  }
}

}  // namespace

IOReturn scanoutRead(PianoDpuScanoutRequest *request, PianoDpuScanoutDiagnostics *diagnostics)
{
  if (!request || !request->read) return kIOReturnBadArgument;
  IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
  if (!lock) return kIOReturnNotFound;   // no flip engine
  if (!IOLockTryLock(lock)) {
    if (diagnostics) diagnostics->busy = PianoDpuScanoutBusy::initialLock;
    return kIOReturnBusy;
  }
  if (gPanelPaused || gFlipper.needsNativeCopy() || flipPresentationQuarantined()) {
    IOLockUnlock(lock);
    return kIOReturnOffline;
  }

  const auto target = gFlipper.current;
  const auto state = gFlipper.state;
  const auto generation = [] { return gFlipper.st.flips + gFlipper.st.reshows + gFlipper.st.toBoot; };
  const auto sample = [] {
    const auto &t = gFlipper.current;
    const auto &st = gFlipper.st;
    return PianoDpuScanoutSample{true, t.surface, t.base, t.stride, uint32_t(gFlipper.state), st.flips, st.reshows, st.toBoot};
  };
  const uint64_t before = generation();
  const uint64_t panelEpoch = gPanelEpoch;
  if (diagnostics) diagnostics->before = sample();
  const int shown = gFlipper.slots.shown;
  Cookie *cookie = nullptr;
  uint64_t offset = 0;
  const bool settled = gFlipper.slots.pending < 0 && !gFlipper.directUncertain;
  if (settled && target.surface && (!target.ubwc || request->decode) && state == flip::State::ready && unsigned(shown) < smmu::kSlots)
    cookie = static_cast<Cookie *>(gFlipper.slots.slot[shown].cookie);
  if (cookie) {
    offset = target.base - gFlipper.slotBase(unsigned(shown));
    __atomic_add_fetch(&cookie->references, 1, __ATOMIC_RELAXED);
  }
  const bool boot = settled && flip::sameTarget(target, flip::Target{});
  IOLockUnlock(lock);
  if (!cookie && !boot) return kIOReturnNotReadable;

  if (cookie && target.ubwc) {
    request->error = request->decode(request->context, cookie->surface, cookie->memory, target.compressed);
  } else {
    IOMemoryMap *map = cookie ? cookie->memory->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapReadOnly) : nullptr;
    request->error = request->read(request->context, cookie ? cookie->surface : nullptr, map, offset, target.stride);
    if (map) map->release();
  }
  gHw.surfaceRelease(cookie);
  if (request->error) return kIOReturnSuccess;

  if (!IOLockTryLock(lock)) {
    if (diagnostics) diagnostics->busy = PianoDpuScanoutBusy::finalLock;
    return kIOReturnBusy;
  }
  const bool stable = !gPanelPaused && !gFlipper.needsNativeCopy() && panelEpoch == gPanelEpoch && !flipPresentationQuarantined() &&
                      gFlipper.slots.pending < 0 && !gFlipper.directUncertain && state == gFlipper.state &&
                      before == generation() && flip::sameTarget(target, gFlipper.current);
  if (diagnostics) {
    diagnostics->after = sample();
    if (!stable) diagnostics->busy = PianoDpuScanoutBusy::changed;
  }
  IOLockUnlock(lock);
  return stable ? kIOReturnSuccess : kIOReturnBusy;
}

// The flip and slice workers share CTL_FLUSH. Hold this lock from staging through the latch.
IOLock *flipTransactionLock()
{
  IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
  if (lock) return lock;
  IOLock *fresh = IOLockAlloc();
  if (!fresh) return nullptr;
  if (__atomic_compare_exchange_n(&gLock, &lock, fresh, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return fresh;
  IOLockFree(fresh);
  return lock;
}

bool externalReady() { return __atomic_load_n(&gExternalReady, __ATOMIC_ACQUIRE); }
bool externalScanning() { return __atomic_load_n(&gExternalScanning, __ATOMIC_ACQUIRE); }

bool externalStart(uint64_t generation, const external::Timing &timing)
{
  if (!externalReady() || !generation) return false;
  IOLockLock(gExternalLock);
  const bool ok = gExternal.start(timing, gExternalWindows, gFlipper.plan, gFlipper.guardPa);
  if (ok) {
    gExternalGeneration = generation;
    __atomic_store_n(&gExternalScanning, true, __ATOMIC_RELEASE);
  }
  IOLockUnlock(gExternalLock);
  flipRouteChanged();
  if (ok) gWatch.kick();
  return ok;
}

bool externalStop()
{
  if (!externalReady()) return true;
  IOLockLock(gExternalLock);
  gExternalGeneration = 0;
  const bool ok = gExternal.stop();
  __atomic_store_n(&gExternalScanning, false, __ATOMIC_RELEASE);
  IOLockUnlock(gExternalLock);
  flipRouteChanged();
  return ok;
}

uint32_t externalFrames() { return gExternal.frames(); }

void externalIntfWords(pianodp::IntfWords &w)
{
  const auto rd = [](uint32_t off) { return gHw.rd(external::intf(off)); };
  w = {rd(kIntfEn), rd(kIntfConfig), rd(kIntfConfig2), rd(kIntfPanelFormat), rd(kIntfCountEn), rd(kIntfHsyncCtl), rd(kIntfVsyncPeriod),
       rd(kIntfVsyncWidth), rd(kIntfDispHctl), rd(kIntfActHctl), rd(kIntfDataHctl), rd(kIntfActDataHctl), rd(kIntfDispVStart),
       rd(kIntfDispVEnd), rd(kIntfActVStart), rd(kIntfActVEnd), rd(kIntfPolarity), rd(kIntfBorder), rd(kIntfUnderflowColor),
       rd(kIntfHsyncSkew), rd(kIntfMux), rd(kIntfStatus), rd(kIntfFrameCount)};
}

void flipInvalidateCleanEpochs()
{
  gFlipper.invalidateCleanEpochs();
  gFlipper.invalidateLatchAnchor();
}

void flipSetFramePeriodUs(uint32_t us)
{
  gFlipper.framePeriodUs = us;   // caller holds the flip transaction lock (the latch waits read it under it)
}

uint32_t flipPendingUnderruns(bool clear)
{
  const uint32_t bits = clear ? __atomic_fetch_and(&gHw.sticky, ~flip::kUnderrunBits, __ATOMIC_ACQ_REL)
                              : __atomic_load_n(&gHw.sticky, __ATOMIC_ACQUIRE);
  return bits & flip::kUnderrunBits;
}

bool flipDirectBusy()
{
  return gFlipper.directBusy();  // caller holds the flip transaction lock
}

bool flipPresentationQuarantined()
{
  return gFlipper.quarantined();
}

void flipQuarantinePresentation()
{
  gFlipper.quarantine();
}

void flipHoldPresentation()
{
  gPanelPaused = true;
  ++gPanelEpoch;
}

void flipRouteChanged()
{
  gFlipper.routeChanged();
}

bool flipClearCursor()
{
  return gFlipper.clearCursor();  // caller holds the flip transaction lock
}

static void notifyScaleClient();

void flipActivity()
{
  if (__atomic_load_n(&gServing, __ATOMIC_ACQUIRE))
    gHw.withIntrLock([] { gFlipper.still.activity(); });
}

void flipInput()
{
  if (__atomic_load_n(&gServing, __ATOMIC_ACQUIRE))
    gHw.withIntrLock([] { gFlipper.still.input(); });
}

// PianoTouch and PianoKeyboard, in their non-sleeping delivery contexts. Input holds the selected rate for two seconds.
extern "C" void piano_dpu_display_input(void) { flipInput(); }

IOReturn steadyFunction(bool on)
{
  if (!vblankGate()) return kIOReturnNoMemory;
  gFlipper.still.pen(on);
  return kIOReturnSuccess;
}

bool flipStillActive() { return gFlipper.still.longFrame(); }
bool flipStillHold() { return gFlipper.still.hold(); }
bool flipStillAllowed() { return gFlipper.still.allowed; }
bool flipStillSwitch(bool on)
{
  IOLock *lock = flipTransactionLock();
  if (!lock) return false;
  IOLockLock(lock);
  // The panel's pause held the frames already (flipPanelBegin) and its end resumes them: the wake takes the new word.
  const bool ok = gPanelPaused || (!gFlipper.quarantined() && gFlipper.still.hold());
  if (ok) {
    gFlipper.still.allowed = on;
    if (!gPanelPaused && gFlipper.still.mode) flipStillResume(gFlipper.still.mode);
  }
  IOLockUnlock(lock);
  return ok;
}
void flipStillStats(uint32_t (&words)[6])
{
  gHw.withIntrLock([&] {
    const auto &x = gFlipper.still.stats;
    const uint32_t now[6] = {x.enters, x.exits, x.atOnce, x.lost, x.lastUs, x.maxUs};
    memcpy(words, now, sizeof now);
  });
}

void flipStillResume(unsigned hz)
{
  if (gFlipper.state == flip::State::ready) gFlipper.still.resume(hz, prepareStillTiming);
}

bool flipPanelBegin(bool requireShadow)
{
  IOLock *lock = flipTransactionLock();
  if (!lock) return false;
  IOLockLock(lock);
  if (flipPresentationQuarantined() || gFlipper.needsNativeCopy() || (requireShadow && flipDirectBusy()) || !flipClearCursor()) {
    IOLockUnlock(lock);
    return false;
  }
  if (!gPanelPaused && !flipStillHold()) {
    IOLockUnlock(lock);
    return false;
  }
  gPanelPaused = true;   // drain the current flip, then reject new ones while the panel worker runs
  ++gPanelEpoch;
  flipInvalidateCleanEpochs();
  IOLockUnlock(lock);
  return true;
}

bool flipPanelPaused() { return gPanelPaused; }
uint64_t flipIrqGated() { return __atomic_load_n(&gHw.gated, __ATOMIC_RELAXED); }

void flipPanelEnd(bool paused)
{
  if (IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE)) {
    IOLockLock(lock);
    gPanelPaused = paused;
    if (!paused && gFlipper.still.mode) {
      gFlipper.still.prepared = false;   // replay the two hosts and both timing engines after panel reset
      flipStillResume(gFlipper.still.mode);
    }
    flipRouteChanged();
    IOLockUnlock(lock);
    gWatch.kick();
  }
}

// The driver never calls into the family under the DPU transaction lock.
// Posting its event source is ordered with detach by the same lock.
static void notifyScaleClient()
{
  if (gScaleClient)
    gScaleClient->interruptOccurred(nullptr, nullptr, 0);
}

IOReturn scaleRecoveryFunction(void *operation, void *eventSource)
{
  IOLock *lock = flipTransactionLock();
  if (!lock) return kIOReturnNoResources;
  IOLockLock(lock);
  auto *source = static_cast<IOInterruptEventSource *>(eventSource);
  IOReturn result = kIOReturnSuccess;
  switch (PianoDpuScaleRecovery(reinterpret_cast<uintptr_t>(operation))) {
  case PianoDpuScaleRecovery::attach:
    if (!source || (gScaleClient && gScaleClient != source)) {
      result = kIOReturnBadArgument;
    } else {
      gScaleClient = source;
      if (gFlipper.needsNativeCopy() || gFlipper.quarantined()) notifyScaleClient();
    }
    break;
  case PianoDpuScaleRecovery::detach:
    if (source == gScaleClient) gScaleClient = nullptr;
    break;
  case PianoDpuScaleRecovery::status:
    if (gFlipper.quarantined()) result = kIOReturnOffline;
    else if (gFlipper.needsNativeCopy()) result = kIOReturnNotReady;
    break;
  case PianoDpuScaleRecovery::complete:
    if (source != gScaleClient || !source) result = kIOReturnBadArgument;
    else if (gPanelPaused) result = kIOReturnBusy;
    else if (!gFlipper.finishNativeCopy()) {
      result = kIOReturnOffline;
      notifyScaleClient();
    }
    break;
  default:
    result = kIOReturnBadArgument;
    break;
  }
  IOLockUnlock(lock);
  return result;
}

bool flipFunction(const OSSymbol *name, void *request, void *handoff, void *directCursor, void *fenceObservedUs, IOReturn *result)
{
  const OSSymbol *ours = __atomic_load_n(&gSymbol, __ATOMIC_ACQUIRE);
  if (!name || !ours || !name->isEqualTo(ours)) return false;
  PianoDpuFlipRequest *r = static_cast<PianoDpuFlipRequest *>(request);
  *result = kIOReturnSuccess;
  const auto kind = reinterpret_cast<uintptr_t>(handoff);
  if (kind == kPianoDpuFlipExternal) {
    auto *frame = static_cast<PianoDpuExternalRequest *>(request);
    if (!r || r->size < sizeof *frame || r->version != kPianoDpuExternalVersion) {
      *result = kIOReturnBadArgument;
    } else if (!externalReady()) {
      r->result = kPianoDpuFlipOff;
    } else {
      IOLockLock(gExternalLock);
      if (frame->generation == gExternalGeneration) gExternal.request(*frame);
      else r->result = kPianoDpuFlipPaused;
      IOLockUnlock(gExternalLock);
    }
    return true;
  }
  const bool direct = kind == kPianoDpuFlipDirect;
  const bool scale = kind == kPianoDpuScalePrepare || kind == kPianoDpuScalePresent;
  const bool cursorMove = kind == kPianoDpuFlipCursorMove;
  if (kind == kPianoDpuFlipCursor || cursorMove) {
    const uint32_t version = cursorMove ? kPianoDpuCursorMoveVersion : kPianoDpuCursorVersion;
    if (!r || r->size < sizeof(PianoDpuCursorRequest) || r->version != version) {
      *result = kIOReturnBadArgument;
      return true;
    }
    auto &cursor = *static_cast<PianoDpuCursorRequest *>(request);
    cursor.frame.latchTimeAbs = cursor.frame.latchSeq = 0;
    IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
    IOLockLock(lock);
    const bool before = gFlipper.watching();
    if (cursor.op == PianoDpuCursorOp::update && gPanelPaused)
      cursor.result = PianoDpuCursorResult::paused;
    else if (cursor.op != PianoDpuCursorOp::update || __atomic_load_n(&gServing, __ATOMIC_ACQUIRE))
      gFlipper.requestCursor(cursor, cursorMove);
    else
      flip::Flipper<KernelHw>::cursorNotServing(cursor);   // not serving: "off" (copy fallback), never the zero result "shown"
    cursor.usingBoot = !gFlipper.quarantined() && !gFlipper.current.surface;
    const bool after = gFlipper.watching();
    if (gFlipper.state != flip::State::ready) __atomic_store_n(&gServing, false, __ATOMIC_RELEASE);
    if (gFlipper.quarantined()) {
      *result = kIOReturnOffline;
      notifyScaleClient();
    }
    IOLockUnlock(lock);
    if (after && !before) gWatch.kick();
    return true;
  }
  const bool video = kind == kPianoDpuFlipVideo;
  const bool ubwc = kind == flip::kPianoDpuFlipUbwc;
  const uint32_t version = direct ? kPianoDpuDirectVersion : scale ? kPianoDpuScaleVersion : video ? kPianoDpuVideoVersion :
                           ubwc ? flip::kUbwcVersion : kPianoDpuFlipVersion;
  const size_t minSize = direct ? sizeof(PianoDpuDirectRequest) : video ? sizeof(PianoDpuVideoRequest)
                              : ubwc ? sizeof(flip::UbwcRequest) : sizeof(PianoDpuFlipRequest);
  if (!r || r->size < minSize || r->version != version) {
    if (r && r->size >= sizeof(PianoDpuFlipRequest)) r->result = kPianoDpuFlipVersionMismatch;
    *result = kIOReturnBadArgument;
    return true;
  }
  r->latchTimeAbs = r->latchSeq = 0;
  const auto quarantined = [&] {
    r->result = kPianoDpuFlipIndeterminate;
    r->latchUs = r->workUs = 0;
    *result = kIOReturnOffline;
    return true;
  };
  if (flipPresentationQuarantined()) return quarantined();
  // A direct frame going back to the shadow is no frame to serve. The caller asks until it is told Shown and keeps its lease until
  // then, so the flipper answers it also when flips are off for the boot, and without a direct frame out also under a sleeping panel.
  IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
  const bool retire = direct && !r->surface && lock;
  if (!retire && !__atomic_load_n(&gServing, __ATOMIC_ACQUIRE) && !gFlipper.needsNativeCopy()) {
    if (flipPresentationQuarantined()) return quarantined();
    r->result = r->surface || direct || scale || ubwc ? kPianoDpuFlipOff : kPianoDpuFlipShown;
    r->latchUs = r->workUs = 0;
    return true;
  }
  IOLockLock(lock);
  if (flipPresentationQuarantined()) {
    IOLockUnlock(lock);
    return quarantined();
  }
  if (gFlipper.needsNativeCopy()) {
    r->result = kPianoDpuFlipPaused;
    r->latchUs = r->workUs = 0;
    IOLockUnlock(lock);
    return true;
  }
  if ((!retire && !__atomic_load_n(&gServing, __ATOMIC_ACQUIRE)) || (scale && !gScaleClient)) {
    r->result = r->surface || direct || scale || ubwc ? kPianoDpuFlipOff : kPianoDpuFlipShown;
    r->latchUs = r->workUs = 0;
    IOLockUnlock(lock);
    return true;
  }
  if (gPanelPaused && !(retire && !gFlipper.directBusy())) {
    r->result = kPianoDpuFlipPaused;
    r->latchUs = r->workUs = 0;
    IOLockUnlock(lock);
    return true;
  }
  const bool before = gFlipper.watching();
  bool *cursorVisible = !r->surface && (direct || !kind) &&
                         reinterpret_cast<uintptr_t>(fenceObservedUs) == kPianoDpuFlipKeepCursor
                       ? static_cast<bool *>(directCursor) : nullptr;
  auto &timing = gFlipper.presentTiming;
  timing.pending = r->surface && !scale;
  timing.observedUs = reinterpret_cast<uintptr_t>(fenceObservedUs);
  if (retire && reinterpret_cast<uintptr_t>(fenceObservedUs) == kPianoDpuFlipKeepFrame)
    gFlipper.keepDirect(*r);
  else if (direct)
    gFlipper.requestDirect(*static_cast<PianoDpuDirectRequest *>(request),
                           cursorVisible ? nullptr : static_cast<PianoDpuCursorRequest *>(directCursor), cursorVisible != nullptr);
  else if (scale)
    gFlipper.requestScale(*r, kind == kPianoDpuScalePrepare);
  else if (video)
    gFlipper.requestVideo(*static_cast<PianoDpuVideoRequest *>(request));
  else if (ubwc) {
    auto *cursor = static_cast<PianoDpuCursorRequest *>(directCursor);
    if (cursor && cursor->frame.size < sizeof(*cursor))
      r->result = kPianoDpuFlipVersionMismatch;
    else {
      gFlipper.requestUbwc(*static_cast<flip::UbwcRequest *>(request), cursor);
      if (cursor) cursor->usingBoot = !gFlipper.quarantined() && !gFlipper.current.surface;
    }
  } else
    gFlipper.request(*r, kind == kPianoDpuFlipProducerComplete, cursorVisible != nullptr);
  if (cursorVisible)
    *cursorVisible = r->result == kPianoDpuFlipShown && gFlipper.cursorVisible();
  timing.pending = false;
  const bool after = gFlipper.watching();
  if (gFlipper.state != flip::State::ready) __atomic_store_n(&gServing, false, __ATOMIC_RELEASE);
  if (gFlipper.quarantined()) {
    *result = kIOReturnOffline;
    notifyScaleClient();
  }
  IOLockUnlock(lock);
  if (after && !before) gWatch.kick();
  return true;
}

// K11 #6: the vsync clients' (dis)arm (PianoDpuVblankFunction). The transaction lock around the INTR_EN writes keeps
// them ordered with the flipper's vsyncOn/vsyncOff; the caller's work loop may wait for a latch in flight (bounded by a
// few latch timeouts: a request whose latch did not come settles, and a storm gives up, inside the same call). False
// from the arm when the vsync interrupt is not live: the caller keeps its software timer.
bool vblankFunction(void *p1, void *p2, void *p3, IOReturn *result)
{
  auto *r = static_cast<PianoDpuVblankRequest *>(p1);
  if (!r || r->size < sizeof(PianoDpuVblankRequest) || r->version != kPianoDpuVblankVersion) {
    if (result) *result = kIOReturnBadArgument;
    return true;
  }
  if (result) *result = kIOReturnSuccess;
  r->outLive = gHw.irqLive() && __atomic_load_n(&gServing, __ATOMIC_ACQUIRE) ? 1u : 0u;
  auto *source = static_cast<IOInterruptEventSource *>(p2);
  if (r->arm && (!r->outLive || !source)) {
    if (result) *result = r->outLive ? kIOReturnBadArgument : kIOReturnOffline;
    return true;
  }
  IOLock *lock = flipTransactionLock();
  if (!lock) {   // no flip engine: nothing serves vsyncs
    r->outLive = 0;
    if (result) *result = kIOReturnOffline;
    return true;
  }
  IOLockLock(lock);
  // Review 2026-12-02 F3: the IRQ gate over the client table, taken inside the transaction lock (the handler holds it across
  // the load of an entry and the trigger and never waits on the transaction lock, so this order cannot deadlock). The table
  // mutation is then ordered with the dispatch: an arm publishes a whole entry the handler can trigger, and a disarm returns
  // only after any in-flight trigger of this source has finished — the owner's remove-from-work-loop and release (NativeGopDisplay's
  // stop) run after this call, with no dispatch left to race. Fail-closed (Codex review 2026-12-02 P1 #4): an arm without a
  // gate (the IOSimpleLockAlloc failed) is refused — a published client would leave every dispatch on the pre-fix ungated
  // shape, where disarm/release can race interruptOccurred. A disarm still runs: with arms refused, no client ever entered
  // the table, so the entries are all clear and there is no dispatch to wait for.
  IOSimpleLock *gate = vblankGate();
  if (!gate && r->arm) {
    r->outLive = 0;
    IOLockUnlock(lock);
    if (result) *result = kIOReturnNoResources;
    return true;
  }
  const IOInterruptState irq = gate ? IOSimpleLockLockDisableInterrupt(gate) : 0;
  if (r->arm) {
    int slot = -1;
    for (unsigned i = 0; i < kVblankClients && slot < 0; ++i)
      if (!gVblankClients[i].source && !gVblankClients[i].bits) slot = int(i);
    if (slot < 0) {
      if (gate) IOSimpleLockUnlockEnableInterrupt(gate, irq);
      IOLockUnlock(lock);
      if (result) *result = kIOReturnNoResources;
      return true;
    }
    const uint32_t bits = r->mask & (kPianoDpuVsyncIntf0 | kPianoDpuVsyncIntf1);
    gVblankClients[slot].source = source;   // the source first: a bit enabled before it fires into nothing
    gVblankClients[slot].timestamp = static_cast<uint64_t *>(p3);
    __atomic_store_n(&gVblankClients[slot].bits, bits, __ATOMIC_RELEASE);
    if (bits & kPianoDpuVsyncIntf1) gFlipper.still.activity();
    gFlipper.writeEn(gFlipper.intrEn | bits);
  } else {
    for (auto &c : gVblankClients)
      if (!source || c.source == source) {
        c.source = nullptr;
        c.timestamp = nullptr;
        __atomic_store_n(&c.bits, 0u, __ATOMIC_RELEASE);
      }
    const uint32_t armed = vblankClientBits() | (gFlipper.still.vblank.enabled ? kPianoDpuVsyncIntf1 : 0u);
    gFlipper.writeEn((gFlipper.intrEn & ~(kPianoDpuVsyncIntf0 | kPianoDpuVsyncIntf1)) | armed);   // a remaining client keeps its own bit
  }
  if (gate) IOSimpleLockUnlockEnableInterrupt(gate, irq);
  IOLockUnlock(lock);
  return true;
}

// The slices' waitEdge (DpuSlices.h waitFrameEdge, DpuModeSwitch.h waitPosition): one wait of the vsync wake instead of
// the 50/100 us spins, with the vsync enabled for it and the clients' bits kept on the enable-off. The caller holds the
// flip transaction lock (the slices' mode transactions do; the INTR_EN writes then cannot race an arm/disarm). During a
// panel transaction (gPanelPaused: the lock is deliberately free there, exclusion by the pause) the enable writes would
// be unlocked RMWs against vblankFunction's — those paths keep their spins. False: no live line or a panel transaction.
bool flipVsyncWait(uint32_t us)
{
  if (!gHw.irqLive() || gPanelPaused) return false;
  IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
  if (!lock) return false;
  gFlipper.vsyncOn();
  const bool woke = gHw.waitVsync(us);
  gFlipper.vsyncOff();
  return woke;
}

bool flipStatsSnapshot(flip::Stats &stats, flip::CleanQualification &clean, flip::CursorSnapshot *cursor)
{
  IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
  if (!lock) return false;
  IOLockLock(lock);
  stats = gFlipper.st;
  clean.serving = gFlipper.state == flip::State::ready && !flipPresentationQuarantined();
  clean.pendingUnderruns = flipPendingUnderruns(false);
  if (cursor && gFlipper.plan.ok && gHw.bank) {
    const uint32_t cb = gFlipper.plan.cb;
    cursor->haveBank = true;
    cursor->bank = gFlipper.plan.bank;
    cursor->sctlr = gHw.smmuRd(cb + smmu::kSctlr);
    cursor->ttbrLo = gHw.smmuRd(cb + smmu::kTtbr0Lo);
    cursor->ttbrHi = gHw.smmuRd(cb + smmu::kTtbr0Hi);
    cursor->fsr = gHw.smmuRd(cb + smmu::kFsr);
    if (!gPanelPaused && !flipPresentationQuarantined() && gFlipper.path.ok && gFlipper.path.ctl == 0) {
      cursor->haveMixers = true;
      const uint64_t ctl = kMdp + kCtlBase;
      cursor->pipeActive = gHw.rd(ctl + kCtlPipeActive);
      cursor->fetchActive = gHw.rd(ctl + kCtlFetchActive);
      for (unsigned side = 0; side < 2; ++side) {
        const uint64_t lm = kMdp + kLmBase + side * kLmStride;
        const auto stage = [&](unsigned index) {
          const auto reg = lm + lmStage(index);
          return overlay::BlendStage{gHw.rd(reg + kLmFgSrcSel), gHw.rd(reg + kLmBlendOp), gHw.rd(reg + kLmConstAlpha)};
        };
        cursor->base[side] = stage(overlay::kCursorStage - 1);
        cursor->cursor[side] = stage(overlay::kCursorStage);
      }
    }
  }
  IOLockUnlock(lock);
  return true;
}

bool flipScalerSnapshot(scaler::Snapshot &sample)
{
  IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
  if (!lock || !__atomic_load_n(&gServing, __ATOMIC_ACQUIRE) || !IOLockTryLock(lock)) return false;
  const bool safe = gFlipper.cfg.scaler && !gPanelPaused && !flipPresentationQuarantined() &&
                    gFlipper.path.count == 2 && gFlipper.path.pipe[0].pipe == 0 && gFlipper.path.pipe[1].pipe == 1;
  if (safe) {
    sample.active = gFlipper.current.scale.scaled();
    sample.stride = gFlipper.current.stride;
    for (unsigned side = 0; side < 2; ++side) {
      const auto rd = [&](uint32_t off) { return gHw.rd(kMdp + kPipes[side].base + off); };
      sample.pipe[side] = {rd(kSrcSize), rd(kSrcXy), rd(kOutSize), rd(kOutXy),
                           rd(scaler::kMode), rd(scaler::kStepX), rd(scaler::kStepY), rd(scaler::kPreload)};
    }
  }
  IOLockUnlock(lock);
  return safe;
}

namespace {

// The flip ring's newest records behind a header (DpuFlipRing.h), as many as the caller's buffer holds. The copy
// is made under the readers' lock into a second buffer; the flip thread never waits for a reader.
IOLock *gRingLock = nullptr;
flipring::Entry *gRingCopy = nullptr;
int flipRingSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  using namespace flipring;
  if (req->newptr) return EPERM;   // read only
  if (!gRingLock || !gRingCopy) return ENODEV;
  if (!req->oldptr) return SYSCTL_OUT(req, gRingCopy, sizeof(Header) + size_t(kCapacity) * sizeof(Entry));   // the size asked
  if (req->oldlen < sizeof(Header)) return ENOMEM;
  uint64_t max = (req->oldlen - sizeof(Header)) / sizeof(Entry);
  if (max > kCapacity) max = kCapacity;
  IOLockLock(gRingLock);
  uint64_t first = 0, seen = 0;
  const uint32_t n = gFlipper.ring.snapshot(gRingCopy, uint32_t(max), &first, &seen);
  const Header h = header(gFlipper.ring.capacity, n, first, seen, nowUs(), __atomic_load_n(&gFlipper.ring.lines, __ATOMIC_RELAXED), 0);
  int err = SYSCTL_OUT(req, &h, sizeof h);
  if (!err && n) err = SYSCTL_OUT(req, gRingCopy, size_t(n) * sizeof(Entry));
  IOLockUnlock(gRingLock);
  return err;
}

void registerFlipRing()
{
  using namespace flipring;
  static struct sysctl_oid oid;
  static bool registered = false;
  if (registered) return;
  const size_t bytes = size_t(kCapacity) * sizeof(Entry);
  auto *slots = static_cast<Entry *>(IOMallocData(bytes));
  gRingCopy = static_cast<Entry *>(IOMallocData(bytes));
  gRingLock = IOLockAlloc();
  if (!slots || !gRingCopy || !gRingLock) {
    note("flip ring: no memory: machdep.piano_dpu_flip_ring not registered");
    return;   // kept for the boot either way: the ring stays off
  }
  bzero(slots, bytes);
  bzero(gRingCopy, bytes);
  gFlipper.ring.capacity = kCapacity;
  gFlipper.ring.slots = slots;   // on from here: the next latched new surface is record 0
  oid.oid_parent = &sysctl__machdep_children;
  oid.oid_number = OID_AUTO;
  oid.oid_kind = int(CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
  oid.oid_name = "piano_dpu_flip_ring";
  oid.oid_handler = flipRingSysctl;
  oid.oid_fmt = "S,piano_dpu_flip_ring";
  oid.oid_descr = "PianoDpu: the latched new-surface flips' times and INTF1 counters (read only)";
  oid.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&oid);
  registered = true;
  note("flip ring: machdep.piano_dpu_flip_ring registered (%u records of %u bytes, read only)", kCapacity,
       unsigned(sizeof(Entry)));
}

int presentTimingSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  const auto &timing = gFlipper.presentTiming;
  const auto get = [](const uint64_t &counter) {
    return static_cast<unsigned long long>(__atomic_load_n(&counter, __ATOMIC_RELAXED));
  };
  const auto &edge = gFlipper.edgeCounters;
  const auto lines = get(edge.lines), steps = get(edge.steps);
  char report[1024];
  const int n = snprintf(report, sizeof report,
      "late_vsyncs_0/1/2/3/4+=%llu/%llu/%llu/%llu/%llu latch_timeouts=%llu "
      "fence_to_flush_us_<100/250/500/1000/2000/4000/8000/overflow=%llu/%llu/%llu/%llu/%llu/%llu/%llu/%llu "
      "irq_wait_timeouts=%llu irq_missed_edge_waits=%llu "
      "edge_at_once=%llu edge_another=%llu edge_late_flush=%llu edge_no_lines/unarmed/left/right/pair=%llu/%llu/%llu/%llu/%llu "
      "edge_last_no_line=%u/%u edge_last_no_step=%u/%u window_maps=%llu window_map_us=%llu",
      get(timing.late[0]), get(timing.late[1]), get(timing.late[2]), get(timing.late[3]), get(timing.late[4]),
      get(timing.latchTimeouts), get(timing.fenceToFlush[0]), get(timing.fenceToFlush[1]), get(timing.fenceToFlush[2]),
      get(timing.fenceToFlush[3]), get(timing.fenceToFlush[4]), get(timing.fenceToFlush[5]), get(timing.fenceToFlush[6]),
      get(timing.fenceToFlush[7]), get(gFlipper.irqWaitTimeouts), get(gFlipper.irqMissedEdges),
      get(edge.atOnce), get(edge.another), get(edge.late), get(edge.no[0]), get(edge.no[1]), get(edge.no[2]), get(edge.no[3]), get(edge.no[4]),
      unsigned(lines >> 32), unsigned(lines), unsigned(steps >> 32), unsigned(steps), get(gFlipper.st.maps), get(gFlipper.st.mapUs));
  return SYSCTL_OUT(req, report, n + 1);
}

void registerPresentTimingSysctl()
{
  static struct sysctl_oid oid;
  if (oid.oid_name) return;
  oid.oid_parent = &sysctl__machdep_children;
  oid.oid_number = OID_AUTO;
  oid.oid_kind = int(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
  oid.oid_name = "piano_dpu_present_timing";
  oid.oid_handler = presentTimingSysctl;
  oid.oid_fmt = "A";
  oid.oid_descr = "PianoDpu acceptance lateness and observed producer fence-to-flush latency histograms";
  oid.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&oid);
}

// The DisplayPort output's watch, and its counts in the registry.
bool watchExternal(IOService *owner)
{
  if (!externalReady()) return false;
  IOLockLock(gExternalLock);
  const bool running = gExternal.running();
  if (running) gExternal.watch();
  const uint32_t frames = running ? gExternal.frames() : 0;
  const external::Stats st = gExternal.st;
  IOLockUnlock(gExternalLock);
  owner->setProperty("piano-dpu-external", running);
  owner->setProperty("piano-dpu-external-frames", frames, 32);
  owner->setProperty("piano-dpu-external-flips", st.flips, 64);
  owner->setProperty("piano-dpu-external-compressed-flips", st.compressed, 64);
  owner->setProperty("piano-dpu-external-cursor-flips", st.cursorFlips, 64);
  owner->setProperty("piano-dpu-external-underruns", st.underruns, 64);
  owner->setProperty("piano-dpu-external-latch-timeouts", st.latchTimeouts, 64);
  owner->setProperty("piano-dpu-external-smmu-faults", st.smmuFaults, 64);
  owner->setProperty("piano-dpu-external-decode-errors", st.decodeErrors, 64);
  return running;
}

}  // namespace

void flipRun(IOService *owner, const Survey &s, const SmmuSurvey &m, uint32_t smmuLevel, bool reserveDp, uint32_t measuredFramePeriodUs)
{
  using pianoirq::bootArg;
  uint32_t level = bootArg("piano-dpu-flip", 4);
  if (level < 4) return;   // Keep the boot framebuffer when flips are off.
  if (level > 5) level = 5;
  if (level == 5 && bootArg(kPianoDpuCursorSwitch, 1) != 1) level = 4;
  gOwner = owner;
  flip::Config &cfg = gFlipper.cfg;
  cfg.irq = bootArg("piano-dpu-irq", 1) != 0;
  cfg.scaler = pianoDpuScalerEnabled(bootArg("piano-dpu-scaler", 1));
  char refresh[16] = {};
  const bool autonomousRefresh = PE_parse_boot_arg_str("piano-dpu-refresh", refresh, sizeof refresh) && !strcmp(refresh, "auto");
  const bool hardwarePair = bootArg("native-gop-display-builtin", 1) != 1 && bootArg("piano-dpu-dyn-refresh", 0) == 1;
  cfg.directScanout = pianoDpuDirectEnabled(bootArg("piano-dpu-direct-scanout", kPianoDpuDirectDefault), autonomousRefresh,
                                           hardwarePair);
  cfg.videoVote = voteVideoBandwidth;
  cfg.flush = bootArg("piano-dpu-flush", 0);
  cfg.underrun = bootArg("piano-dpu-underrun", 1) != 0;
  cfg.latchMs = bootArg("piano-dpu-latch", 50);
  if (cfg.latchMs < 10) cfg.latchMs = 10;
  if (cfg.latchMs > 500) cfg.latchMs = 500;
  cfg.latch2Stage = bootArg("piano-dpu-latch-2stage", 1) == 1;
  cfg.watchS = bootArg("piano-dpu-watch", 10);
  if (cfg.watchS > 3600) cfg.watchS = 3600;
  cfg.cadenceS = bootArg("piano-dpu-cadence", 0);
  if (cfg.cadenceS > 3600) cfg.cadenceS = 3600;
  cfg.dpHoldsScanout = externalScanning;
  registerFlipRing();
  stage(6, "B1b: zero-copy flips (docs/drivers/dpu.md section 8)");
  note("B1b: piano-dpu-flip=%u irq=%u flush=%#x underrun=%u latch=%u ms watch=%u s smmu=%u cadence=%u s", level, cfg.irq, cfg.flush,
       cfg.underrun, cfg.latchMs, cfg.watchS, smmuLevel, cfg.cadenceS);
  IOMemoryMap *mdss = mapIo(kMdss, kMdp + kMdpBytes - kMdss);
  IOMemoryMap *gcc = mapIo(kGcc + (kGccDispAhb & ~4095u), 4096);
  IOMemoryMap *dispcc = mapIo(kDispCc, 0xa000);
  if (!mdss || !gcc || !dispcc) {
    OSSafeReleaseNULL(mdss);
    OSSafeReleaseNULL(gcc);
    OSSafeReleaseNULL(dispcc);
    stage(-6, "B1b: the MDSS/DPU or clock registers do not map");
    publish("failed: no mapping");
    return;
  }
  gHw.mdss = uintptr_t(mdss->getVirtualAddress());
  gHw.gccAhb = uintptr_t(gcc->getVirtualAddress()) + (kGccDispAhb & 4095u);
  gHw.dispcc = uintptr_t(dispcc->getVirtualAddress());
  gHw.hwGatedAhb = bootArg("piano-dpu-ahb-vote", 1) == 1;
  // The SMMU pages: page 0, and the bank the survey found for stream 0x800 (its page is the only one ever stored to).
  bool identity = false;
  const SmmuEntry *e = nullptr;
  for (unsigned i = 0; i < m.count && !e; ++i)
    if (smrCovers(m.found[i].smr, kStreamDpu)) e = &m.found[i];
  if (e && !m.error && ((e->s2cr >> 16) & 3u) == 0 && (e->s2cr & 0xffu) < m.banks) {
    IOMemoryMap *p0 = mapIo(kSmmu, 0x1000);
    gHw.bankOff = (m.pages + (e->s2cr & 0xffu)) * 4096;
    IOMemoryMap *pb = gHw.bankOff + 0x1000 <= kSmmuBytes ? mapIo(kSmmu + gHw.bankOff, 0x1000) : nullptr;
    if (!p0 || !pb) {
      stage(-6, "B1b: the SMMU's page 0 or the DPU bank's page does not map");
      publish("failed: SMMU pages");
      return;
    }
    gHw.smmu0 = uintptr_t(p0->getVirtualAddress());
    gHw.bank = uintptr_t(pb->getVirtualAddress());
    if (route(m) == Route::bankOn) {
      if (smmuLevel >= 3) {
        unsigned walks = 0;
        uint64_t bad = 0;
        identity = flip::splashIdentity(e->bank, tableLoad64, &walks, &bad);
        if (identity) note("B1b: the boot loader's tables map the boot framebuffer to itself (%u walks)", walks);
        else note("B1b: the boot loader's tables do NOT map the boot framebuffer to itself (first at iova %#llx, %u walks)", (unsigned long long)bad, walks);
      } else {
        note("B1b: the DPU's bank translates (the boot loader's tables): piano-dpu-smmu=3 walks them before it is taken over");
      }
    }
  }
  IOLock *lock = flipTransactionLock();
  const OSSymbol *symbol = OSSymbol::withCStringNoCopy(kPianoDpuFlipFunction);
  gIntrGate = IOSimpleLockAlloc();
  gTlbLock = IOLockAlloc();
  gExternalLock = IOLockAlloc();
  if (!lock || !symbol || !gIntrGate || !gTlbLock || !gExternalLock) {
    stage(-6, "B1b: no lock");
    publish("failed: no lock");
    return;
  }
  __atomic_store_n(&gSymbol, symbol, __ATOMIC_RELEASE);
  gFlipper.pages = static_cast<uint64_t *>(IOMalloc(smmu::kWidePages * sizeof(uint64_t)));   // kept for the boot
  if (reserveDp) gExternal.pages = static_cast<uint64_t *>(IOMalloc(external::kSurfaces.slotPages() * sizeof(uint64_t)));
  stage(7, "B1b step 4: the DPU's SMMU bank in place and flips for NativeGopDisplay");
  IOLockLock(lock);
  if (flipPresentationQuarantined()) {
    IOLockUnlock(lock);
    return;
  }
  if (smmu::mdssRoutes(m).valid) {
    auto *page = mapIo(kSmmu + 0x1000, 0x1000);
    if (page) gHw.smmu1 = uintptr_t(page->getVirtualAddress());
  }
  gFlipper.measuredFramePeriodUs = measuredFramePeriodUs;
  const bool ok = gFlipper.startServing(s, m, identity, reserveDp && gHw.smmu1 ? reserveExternal : nullptr) &&
                  (level < 5 || gFlipper.cursorProbe());
  const bool dpReady = gFlipper.sharedContext && gExternal.pages;
  __atomic_store_n(&gExternalReady, dpReady, __ATOMIC_RELEASE);
  IOLockUnlock(lock);
  if (reserveDp) owner->setProperty("piano-dpu-dp-arena", dpReady ? "ready" : "unavailable");
  note("B1b: %llu DPU stores, %llu SMMU stores (all to bank page %#x), %llu refused stores", (unsigned long long)gHw.stores,
       (unsigned long long)gHw.smmuStores, gHw.bankOff, (unsigned long long)gHw.refusedStores);
  char what[160];
  snprintf(what, sizeof what, "step %u %s%s%s", level, ok ? "serving" : "failed", gFlipper.failure ? ": " : "",
           gFlipper.failure ? gFlipper.failure : "");
  publish(what);
  if (!ok) {
    stage(-7, "B1b: a step failed (the lines above say which); the boot framebuffer stays");
    return;
  }
  stage(8, "B1b: serving");
  owner->setProperty("piano-dpu-scaler", cfg.scaler ? 1ULL : 0ULL, 32);
  for (const Mode &m : kModes) {   // without the scaler every rate composes a desktop of another size: nothing to choose by
    char key[32];
    snprintf(key, sizeof key, "piano-dpu-scale-rows-%u", m.hz);
    if (cfg.scaler) owner->setProperty(key, flip::scaleRows(m), 32);
  }
  if (cfg.latch2Stage) owner->setProperty("piano-dpu-latch-2stage", 1ULL, 32);
  registerPresentTimingSysctl();
  __atomic_store_n(&gServing, true, __ATOMIC_RELEASE);
  // The watch: every piano-dpu-watch s while a surface is on the panel, else asleep until one is (an idle desktop on the boot
  // framebuffer wakes nothing here).
  for (;;) {
    const uint32_t seen = gWatch.now();   // before the look: a surface shown after it wakes the wait below
    IOLockLock(lock);
    if (!gPanelPaused) gFlipper.watch();
    const bool watching = !gPanelPaused && gFlipper.watching();
    const bool failed = gFlipper.state == flip::State::failed;
    if (failed) __atomic_store_n(&gServing, false, __ATOMIC_RELEASE);
    if (gFlipper.needsNativeCopy() || gFlipper.quarantined()) notifyScaleClient();
    IOLockUnlock(lock);
    const bool outputRuns = watchExternal(owner);
    if (failed && !outputRuns) {
      IOLockLock(lock);
      gFlipper.summary(true);
      IOLockUnlock(lock);
      snprintf(what, sizeof what, "off for the boot: %s", gFlipper.failure ? gFlipper.failure : "?");
      publish(what);
      stage(-8, "B1b: off for the boot (copies); the revert lines above say why");
      return;
    }
    if ((watching || outputRuns) && cfg.watchS) gWatch.wait(seen, cfg.watchS * 1000);
    else gWatch.wait(seen);
  }
}

}  // namespace pianodpu
