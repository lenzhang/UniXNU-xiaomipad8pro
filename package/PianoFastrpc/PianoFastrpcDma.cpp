// SPDX-License-Identifier: BSD-2-Clause-Patent
// The DSP's memory in the kernel (PianoFastrpcDma.h). One lock, gLock, covers the budget, the address spaces, every bank's
// table, its TLB maintenance, the banks' fault registers and the counters. It is a leaf: nothing here calls out while it is
// held. The host tests build this file against tests/dma_shim.h: IOKit's descriptors over fake scattered pages, and an SMMU
// model that walks what cleanTable() published.
#include "PianoFastrpcDma.h"
#include "FastrpcSmmu.h"
#include <sys/errno.h>
#ifndef PF_DMA_HOST_TEST
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <string.h>
#include <PianoRam.h>
#include <kern/clock.h>
#include <kern/cpu_data.h>
#include <mach/mach_vm.h>
#include <mach/vm_region.h>
extern "C" vm_offset_t phystokv(uint64_t pa);
extern "C" vm_map_t get_task_map(task_t);
extern "C" struct vm_page *vm_pages;        // XNU's record of every page of memory, and its counts (osfmk/vm/vm_page.h)
extern "C" unsigned int vm_pages_count, vm_pages_first_pnum, vm_page_free_count, vm_page_free_reserved;
#endif

namespace {
#ifndef PF_DMA_HOST_TEST
constexpr uint64_t kSmmu = 0x15000000;      // the apps SMMU, as PianoSensors' (arm-smmu-500)
volatile uint8_t *gSmmuVa;                  // mapped once for the boot: a buffer's last reference can end after the worker

bool mapSmmu(uint64_t bytes) {
    IODeviceMemory *m = IODeviceMemory::withRange(kSmmu, bytes);
    if (!m) return false;
    IOMemoryMap *map = m->map(kIOMapAnywhere | kIOMapInhibitCache);
    m->release();
    gSmmuVa = map ? reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress()) : nullptr;
    return gSmmuVa != nullptr;
}

struct SmmuIo {
    uint32_t rd(uint32_t off) {return *reinterpret_cast<volatile uint32_t *>(gSmmuVa + off);}
    void wr(uint32_t off, uint32_t v) {
        // Gunyah traps these stores. Use a general register even for SCTLR = 0.
        __asm__ volatile("str %w0, [%1]" :: "r"(v), "r"(gSmmuVa + off) : "memory");
        __asm__ volatile("dsb sy" ::: "memory");
    }
    bool idle(uint32_t off) {
        for (unsigned us = 0; us < 100000; ++us) {
            if (!(rd(off) & 1u)) return true;
            IODelay(1);
        }
        return false;
    }
};

uintptr_t cacheLineBytes() {
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    return uintptr_t(4) << ((ctr >> 16) & 15);
}
void cacheBarrier() {__asm__ volatile("dsb sy" ::: "memory");}
void cacheLine(PfCacheOp op, uintptr_t at) {
    if (op == PfCacheOp::Clean) __asm__ volatile("dc cvac, %0" :: "r"(at) : "memory");
    else if (op == PfCacheOp::Invalidate) __asm__ volatile("dc ivac, %0" :: "r"(at) : "memory");
    else __asm__ volatile("dc civac, %0" :: "r"(at) : "memory");
}

uint64_t uptimeUs() {
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000;
}

// The SMMU walks the tables without looking into the CPU's caches.
void cleanTable(const uint64_t *entries, uint64_t bytes) {
    const uintptr_t line = cacheLineBytes(), end = uintptr_t(entries) + bytes;
    __asm__ volatile("dsb sy" ::: "memory");
    for (uintptr_t at = uintptr_t(entries) & ~(line - 1); at < end; at += line)
        __asm__ volatile("dc civac, %0" :: "r"(at) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}
#endif

using fastrpcsmmu::kPage;
static_assert(kPage == PF_POOL_ALIGN);
constexpr uint64_t kRootBytes = fastrpcsmmu::kRootPages * kPage;
// The caller may already have unmapped its VA. The immutable SMMU leaves name the prepared physical pages.
// Use their permanent kernel aliases. Keep the CTR read, line operations and completing barrier on the same CPU,
// re-enabling preemption every 64 pages even for a multi-GiB import. No DMA or process lock is needed.
template <class PageAt>
void maintainPages(uint64_t pages, PfCacheOp op, PageAt pageAt) {
    for (uint64_t page = 0; page < pages;) {
        disable_preemption();
        const uintptr_t line = cacheLineBytes();
        cacheBarrier();
        for (unsigned run = 0; run < 64 && page < pages; ++run, ++page) {
            const uintptr_t base = phystokv(pageAt(page));
            for (uintptr_t off = 0; off < kPage; off += line) cacheLine(op, base + off);
        }
        cacheBarrier();
        enable_preemption();
    }
}

constexpr uint64_t kSmmuBytes = 0x100000;
IOLock *gLock;
PfDmaBudget gBudget;
uint64_t gRam;                      // the managed memory the budget is made of
uint32_t gReserveMb;
PfIova gSpace[PF_CLIENTS];                  // one 3.5 GiB 32-bit space per compute-cb bank
fastrpcsmmu::Bank gBanks[PF_CLIENTS];       // the SMMU state of each bank
uint64_t *gRoots[PF_CLIENTS];               // each bank walks its root table from the start on, so it is never freed
IOBufferMemoryDescriptor *gRootMem[PF_CLIENTS];
uint64_t gRootPa[PF_CLIENTS];               // each root table's physical address (off the start's stack frame)
unsigned gBanksUp;                          // banks installed and translating
IOLock *gSearchLock;                        // one look and one search at a time. Before gLock, and never held with it
// Both under gSearchLock.
uint64_t gMissed;                           // when a search for a contiguous piece last failed (uptime, us; 0: never)
uint64_t gNextBlock;                        // where XNU's search for a contiguous piece goes on, as far as we know (physical, 2 MiB)
PfDmaFacts gFacts;                          // the counters and the last fault; pf_dma_facts() fills in the rest

uint64_t pagePa(IOBufferMemoryDescriptor *memory, uint64_t offset, IOByteCount *run = nullptr) {
    return memory->getPhysicalSegment(offset, run, kIOMemoryMapperNone);
}
// Table pages: wired kernel memory, each page at any physical address (but it has one: entries are made from it unchecked).
IOBufferMemoryDescriptor *tablePages(uint32_t pages) {
    IOBufferMemoryDescriptor *memory = IOBufferMemoryDescriptor::inTaskWithOptions(
        kernel_task, IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryMapperNone), pages * kPage, kPage);
    if (!memory) return nullptr;
    for (uint32_t i = 0; i < pages; ++i) if (!pagePa(memory, i * kPage)) {memory->release(); return nullptr;}
    bzero(memory->getBytesNoCopy(), pages * kPage);
    return memory;
}

// gLock is held. The caller logs the fault once the lock is free.
fastrpcsmmu::Fault takeFaultLocked(unsigned bank) {
    SmmuIo io;
    const fastrpcsmmu::Fault f = fastrpcsmmu::takeFault(gBanks[bank], io);
    if (f.fsr) {
        ++gFacts.faults;
        gFacts.fsr = f.fsr;
        gFacts.fsynr0 = f.fsynr0;
        gFacts.fault_address = f.far;
    }
    return f;
}
void sayFault(const fastrpcsmmu::Fault &f) {
    if (f.fsr)
        IOLog("PianoFastrpc: SMMU fault: fsr %#x fsynr0 %#x address %#llx\n", f.fsr, f.fsynr0, (unsigned long long)f.far);
}

// The first `large` blocks of a buffer get their own entries, the others point at its level-3 tables. All were invalid.
uint64_t mapBlocks(unsigned bank, uint64_t bytes, IOBufferMemoryDescriptor *tables, const uint64_t *own = nullptr,
                   uint32_t large = 0) {
    const uint32_t blocks = pf_iova_blocks(bytes);
    IOLockLock(gLock);
    const uint64_t iova = pf_iova_alloc(&gSpace[bank], bytes);
    if (iova) {
        uint64_t *const entry = fastrpcsmmu::blockEntry(gRoots[bank], iova);
        for (uint32_t i = 0; i < blocks; ++i)
            entry[i] = i < large ? own[i] : fastrpcsmmu::tableEntry(pagePa(tables, (i - large) * kPage));
        cleanTable(entry, blocks * sizeof *entry);
        ++gFacts.maps;
    } else ++gFacts.no_address;
    IOLockUnlock(gLock);
    return iova;
}
// The blocks of a window: the import's own entries. They were invalid, and the SMMU keeps nothing of an invalid entry, so there
// is no TLB work, as for every other map.
uint64_t mapWindow(unsigned bank, const PfReadImport *from, uint64_t block, uint64_t bytes) {
    const uint32_t blocks = pf_iova_blocks(bytes);
    IOLockLock(gLock);
    const uint64_t iova = pf_iova_alloc(&gSpace[bank], bytes);
    if (iova) {
        uint64_t *const entry = fastrpcsmmu::blockEntry(gRoots[bank], iova);
        from->copyEntries(entry, block, blocks);
        cleanTable(entry, blocks * sizeof *entry);
        ++gFacts.maps;
    } else ++gFacts.no_address;
    IOLockUnlock(gLock);
    return iova;
}
// Break before make, for every kind of entry: the level-2 entries go, and only when the SMMU confirmed that its TLB holds nothing
// of the bank may the addresses get other entries or the pages another owner. False when it did not confirm: a translation can
// be left, so the run stays taken.
bool unmapBlocks(unsigned bank, uint64_t iova, uint64_t bytes) {
    SmmuIo io;
    const uint32_t blocks = pf_iova_blocks(bytes);
    IOLockLock(gLock);
    uint64_t *const entry = fastrpcsmmu::blockEntry(gRoots[bank], iova);
    for (uint32_t i = 0; i < blocks; ++i) entry[i] = 0;
    cleanTable(entry, blocks * sizeof *entry);
    const bool synced = fastrpcsmmu::bankSync(gBanks[bank], io);
    if (synced) {
        pf_iova_free(&gSpace[bank], iova, bytes);
        ++gFacts.unmaps;
    }
    const fastrpcsmmu::Fault f = bank < gBanksUp ? takeFaultLocked(bank) : fastrpcsmmu::Fault{};
    IOLockUnlock(gLock);
    sayFault(f);
    return synced;
}

bool chargeBudget(uint64_t cost, uint64_t payload = 0) {
    IOLockLock(gLock);
    const bool charged = cost && pf_dma_budget_charge(&gBudget, cost);
    if (!charged) ++gFacts.failed;
    if (payload > PF_IOVA_BYTES) ++gFacts.no_address;
    IOLockUnlock(gLock);
    return charged;
}
void returnBudget(uint64_t bytes, bool failed) {
    IOLockLock(gLock);
    pf_dma_budget_return(&gBudget, bytes);
    if (failed) ++gFacts.failed;
    IOLockUnlock(gLock);
}
// The pages of a buffer of the driver's own, in what maps them.
void countPages(uint64_t m2, uint64_t k64, uint64_t bytes, bool added, uint64_t searchUs = 0) {
    const PfDmaFacts::PfDmaPages pages = {m2, k64, bytes - m2 - k64};
    IOLockLock(gLock);
    PfDmaFacts::PfDmaPages &now = gFacts.now;
    now.m2 += added ? pages.m2 : -pages.m2;
    now.k64 += added ? pages.k64 : -pages.k64;
    now.k4 += added ? pages.k4 : -pages.k4;
    if (added && bytes >= PF_IOVA_BLOCK) {
        gFacts.last = pages;
        gFacts.last_search_us = searchUs;
    }
    IOLockUnlock(gLock);
}
bool chargeImport(uint64_t bytes) {
    IOLockLock(gLock);
    const bool charged = pf_dma_budget_charge_import(&gBudget, bytes);
    if (!charged) ++gFacts.failed;
    IOLockUnlock(gLock);
    return charged;
}
void returnImport(uint64_t bytes, bool failed) {
    IOLockLock(gLock);
    pf_dma_budget_return_import(&gBudget, bytes);
    if (failed) ++gFacts.failed;
    IOLockUnlock(gLock);
}

// Each root stays charged as long as a bank can still walk it, even after a failed install.
void releaseRoot(unsigned bank) {
    gRootMem[bank]->release();
    gRootMem[bank] = nullptr;
    gRoots[bank] = nullptr;
    returnBudget(kRootBytes, false);
}

// One try to take a free context bank and route the CB's streams to it: nullptr, else what failed, with the SMMU as it
// was found. Banks below index are already installed.
__attribute__((noinline)) const char *takeBank(unsigned index, uint64_t rootPa, const uint16_t *streams, unsigned nstreams,
                                               uint32_t *sctlr, uint32_t *actlr, bool *retained) {
    SmmuIo io;
    IOLockLock(gLock);
    fastrpcsmmu::Bank p = fastrpcsmmu::plan(io, kSmmuBytes, pianoram::gate().top, streams, nstreams, gBanks, index);
    gBanks[index] = p;                      // for the failure log's bank number; replaced below on success
    const char *error = fastrpcsmmu::install(p, rootPa, io);
    if (!error) {
        *sctlr = io.rd(p.cb() + fastrpcsmmu::kSctlr);
        *actlr = io.rd(p.cb() + fastrpcsmmu::kActlr);
    } else if (!p.error) {
        fastrpcsmmu::withdraw(p, rootPa, io);
        // A foreign stream may have taken this bank. Never reuse its still-live root on a retry.
        *retained = fastrpcsmmu::bankOurs(p, rootPa, io) && (io.rd(p.cb() + fastrpcsmmu::kSctlr) & fastrpcsmmu::kSctlrM);
    }
    IOLockUnlock(gLock);
    return error;
}
} // namespace

bool pf_dma_init(uint64_t ram) {
    for (unsigned b = 0; b < PF_CLIENTS; ++b) {
        gBanks[b] = {};
        gRoots[b] = nullptr;
        gRootMem[b] = nullptr;
        pf_iova_init(&gSpace[b]);
    }
    __atomic_store_n(&gBanksUp, 0u, __ATOMIC_RELEASE);
    gFacts = {};
    gMissed = 0;
    pf_dma_budget_init(&gBudget, ram);
    gRam = ram;
    gReserveMb = PF_DMA_RESERVE_MB;
    if (!gSearchLock) gSearchLock = IOLockAlloc();
    if (gSearchLock) gLock = IOLockAlloc();     // last: the state text can be read from here on
    return gLock != nullptr;
}

uint32_t pf_dma_reserve_mb() {
    if (!gLock) return PF_DMA_RESERVE_MB;
    IOLockLock(gLock);
    const uint32_t mb = gReserveMb;
    IOLockUnlock(gLock);
    return mb;
}

int pf_dma_set_reserve_mb(uint32_t mb) {
    if (!gLock) return ENXIO;
    if (mb < PF_DMA_RESERVE_MB_LEAST || mb > gRam >> 20) return EINVAL;
    IOLockLock(gLock);
    gReserveMb = mb;
    pf_dma_budget_reserve(&gBudget, gRam, mb);
    IOLockUnlock(gLock);
    return 0;
}

unsigned pf_dma_bank_count() {
    return __atomic_load_n(&gBanksUp, __ATOMIC_ACQUIRE);
}

int pf_dma_start() {
    using namespace fastrpcsmmu;
    for (unsigned b = 0; b < PF_CLIENTS; ++b) {
        const bool reserved = chargeBudget(kRootBytes);
        IOBufferMemoryDescriptor *root = reserved ? tablePages(kRootPages) : nullptr;
        if (!root) {
            if (reserved) returnBudget(kRootBytes, true);
            for (unsigned k = 0; k < b; ++k) releaseRoot(k);
            return -12;
        }
        gRootMem[b] = root;
        uint64_t pa[kRootPages];
        for (unsigned i = 0; i < kRootPages; ++i) pa[i] = pagePa(root, i * kPage);
        gRootPa[b] = pa[0];
        gRoots[b] = static_cast<uint64_t *>(root->getBytesNoCopy());
        initRoot(gRoots[b], pa);
        cleanTable(gRoots[b], kRootPages * kPage);
    }
    if (!mapSmmu(kSmmuBytes)) {
        for (unsigned b = 0; b < PF_CLIENTS; ++b) releaseRoot(b);
        return -12;
    }
    unsigned installed = 0;
    int failed = 0;
    for (unsigned b = 0; b < PF_CLIENTS && !failed; ++b) {
        const PfComputeCb *const cb = pf_compute_cb(b);
        uint16_t streams[PF_CB_STREAMS];
        const unsigned nstreams = pf_compute_cb_streams(cb, streams);
        uint32_t sctlr = 0, actlr = 0;
        const char *error = nullptr;
        bool retained = false;
        // Several kexts program this SMMU in the same second and share no lock: a lost race is planned again.
        for (unsigned attempt = 0; attempt < 5; ++attempt) {
            if (attempt) IOSleep(50);
            error = takeBank(b, gRootPa[b], streams, nstreams, &sctlr, &actlr, &retained);
            if (!error) break;
            IOLog("PianoFastrpc: SMMU: cb %u bank %d: %s\n", cb->reg, (int)gBanks[b].bank, error);
            if (retained) break;
        }
        if (!error) {
            IOLog("PianoFastrpc: SMMU: cb %u streams %u translate through bank %u (table %#llx, SCTLR %#x, ACTLR %#x)\n",
                  cb->reg, nstreams, gBanks[b].bank, (unsigned long long)gRootPa[b], sctlr, actlr);
            ++installed;
            continue;
        }
        if (installed && gBanks[b].exhausted) {
            IOLog("PianoFastrpc: SMMU: keeping %u compute banks after resource exhaustion\n", installed);
            break;
        }
        failed = -16;
        for (unsigned k = 0; k < installed; ++k) {
            SmmuIo io;
            IOLockLock(gLock);
            withdraw(gBanks[k], gRootPa[k], io);
            IOLockUnlock(gLock);
        }
    }
    if (installed < PF_CLIENTS) {
        // A bank a foreign stream still uses stays on over its root: keep that table, release the rest.
        SmmuIo io;
        for (unsigned b = failed ? 0 : installed; b < PF_CLIENTS; ++b) {
            bool on = false;
            if (gRoots[b] && gBanks[b].bank != ~0u) {
                IOLockLock(gLock);
                on = fastrpcsmmu::bankOurs(gBanks[b], gRootPa[b], io) && (io.rd(gBanks[b].cb() + kSctlr) & kSctlrM);
                IOLockUnlock(gLock);
            }
            if (on) continue;
            releaseRoot(b);
        }
        if (failed) return failed;
    }
    IOLockLock(gLock);
    __atomic_store_n(&gBanksUp, installed, __ATOMIC_RELEASE);
    gFacts.translating = 1;
    IOLockUnlock(gLock);
    return 0;
}

void pf_dma_check_fault() {
    fastrpcsmmu::Fault f{};
    IOLockLock(gLock);
    if (gFacts.translating)
        for (unsigned b = 0; b < gBanksUp; ++b) {
            const fastrpcsmmu::Fault seen = takeFaultLocked(b);
            if (seen.fsr) f = seen;
        }
    IOLockUnlock(gLock);
    sayFault(f);
}

PfDmaFacts pf_dma_facts() {
    if (!gLock) return {};
    pf_dma_check_fault();
    IOLockLock(gLock);
    PfDmaFacts facts = gFacts;
    facts.bytes = gBudget.used;
    facts.high = gBudget.high_water;
    facts.limit = gBudget.limit;
    facts.read_only = gBudget.imported;
    facts.total = gBudget.total;
    uint64_t blocks = 0;
    for (unsigned b = 0; b < PF_CLIENTS; ++b) blocks += gSpace[b].used;
    facts.blocks = (unsigned)blocks;
    facts.bank = gBanksUp ? gBanks[0].bank : 0;
    facts.banks = gBanksUp;
    IOLockUnlock(gLock);
    return facts;
}

// ---- read-only imports ----
// ENOTSUP when a part of the range is copy-on-write: a file mapped with MAP_PRIVATE, or the program's own memory after a fork.
// XNU wires such a page by copying it first (vm_object_iopl_request always faults for writing), so the import would silently
// take the file's size in memory a second time. A MAP_SHARED mapping is never copy-on-write. The query looks at no page.
__attribute__((noinline)) static int checkShared(task_t task, uint64_t address, uint64_t bytes) {
    for (uint64_t at = address; at < address + bytes;) {
        mach_vm_address_t start = at;
        mach_vm_size_t size = 0;
        vm_region_top_info_data_t info = {};
        mach_msg_type_number_t count = VM_REGION_TOP_INFO_COUNT;
        if (mach_vm_region(get_task_map(task), &start, &size, VM_REGION_TOP_INFO, reinterpret_cast<vm_region_info_t>(&info),
                           &count, nullptr) != KERN_SUCCESS || start > at || start + size <= at) return EFAULT;
        if (info.share_mode == SM_COW) return ENOTSUP;
        at = start + size;
    }
    return 0;
}

int PfReadImport::make(task_t task, uint64_t address, uint64_t bytes, bool (*stop)(), PfReadImport **out) {
    // Every block could need a table. What contiguous memory saves goes back at the end.
    const uint64_t most = pf_dma_read_import_bytes(bytes, pf_import_blocks(bytes));
    if (!task || !address || (address & (kPage - 1)) || !most || address + bytes < address) return EINVAL;
    if (const int rc = checkShared(task, address, bytes)) return rc;
    if (!chargeImport(most)) return ENOMEM;
    PfReadImport *const import = static_cast<PfReadImport *>(IOMallocType(PfReadImport));
    if (!import) {returnImport(most, true); return ENOMEM;}
    import->refs = 1;
    import->payload = bytes;
    import->cost = most;
    constexpr uint64_t kPieceBytes = kPieceBlocks * PF_IOVA_BLOCK;
    Piece **end = &import->first;
    int rc = 0;
    for (uint64_t done = 0; !rc && done < bytes; done += kPieceBytes) {
        if (stop && stop()) {rc = EINTR; break;}
        const uint64_t left = bytes - done;
        rc = import->addPiece(task, address + done, left < kPieceBytes ? left : kPieceBytes, end);
        if (!rc) end = &(*end)->next;
    }
    if (rc) {import->destroy(true); return rc;}
    if (import->contiguous) {
        import->cost -= import->contiguous * kPage;
        returnImport(import->contiguous * kPage, false);
    }
    *out = import;
    return 0;
}

// Links the piece first: destroy() undoes whatever part of it was done.
__attribute__((noinline)) int PfReadImport::addPiece(task_t task, uint64_t address, uint64_t bytes, Piece **end) {
    Piece *const piece = static_cast<Piece *>(IOMallocType(Piece));
    if (!piece) return ENOMEM;
    *end = piece;
    piece->bytes = bytes;
    // kIODirectionOut: the pages are only read. The VM then asks for a readable range, not a writable one, copies nothing and marks
    // no page dirty. kIOMemoryPersistent keeps the pages' object when the caller unmaps its range.
    IOMemoryDescriptor *const pages = IOMemoryDescriptor::withAddressRange(
        address, bytes, static_cast<IOOptionBits>(kIODirectionOut) | static_cast<IOOptionBits>(kIOMemoryMapperNone) |
                            static_cast<IOOptionBits>(kIOMemoryPersistent), task);
    if (!pages) return EFAULT;
    if (pages->getLength() != bytes || pages->prepare(kIODirectionOut) != kIOReturnSuccess) {
        pages->release();
        return EFAULT;
    }
    piece->pages = pages;
    const int rc = findBlocks(piece);
    return rc ? rc : fillTables(piece);
}

// Checks every page, and makes a block entry of each 2 MiB that is contiguous and aligned in memory.
__attribute__((noinline)) int PfReadImport::findBlocks(Piece *piece) {
    constexpr uint64_t kBlockMask = PF_IOVA_BLOCK - 1;
    for (uint64_t offset = 0; offset < piece->bytes;) {
        IOByteCount segment = 0;
        const uint64_t pa = piece->pages->getPhysicalSegment(offset, &segment, kIOMemoryMapperNone);
        if (!pa || (pa & (kPage - 1)) || segment < kPage) return EFAULT;
        const uint64_t left = piece->bytes - offset, run = segment < left ? segment & ~(kPage - 1) : left;
        // phystokv, for the cache, requires a linear mapping. Only RAM has one, so no device can be imported.
        for (uint64_t at = 0; at < run; at += kPage) if (!pianoram::linearMapped(pa + at)) return EFAULT;
        for (uint64_t at = (offset + kBlockMask) & ~kBlockMask; at + PF_IOVA_BLOCK <= offset + run; at += PF_IOVA_BLOCK) {
            if ((pa + (at - offset)) & kBlockMask) break;      // the whole run has this misalignment
            piece->entries[at / PF_IOVA_BLOCK] = fastrpcsmmu::readOnlyBlock(pa + (at - offset));
            ++contiguous;
        }
        offset += run;
    }
    return 0;
}

// The level-3 tables of the other blocks, and the one clean of the pages.
__attribute__((noinline)) int PfReadImport::fillTables(Piece *piece) {
    const uint32_t blocks = pf_iova_blocks(piece->bytes);
    uint32_t count = 0, next = 0;
    for (uint32_t b = 0; b < blocks; ++b) count += !piece->entries[b];
    if (count && !(piece->tables = ::tablePages(count))) return ENOMEM;
    tablePageCount += count;
    uint64_t *const leaves = count ? static_cast<uint64_t *>(piece->tables->getBytesNoCopy()) : nullptr;
    for (uint32_t b = 0; b < blocks; ++b) {
        const uint64_t from = b * PF_IOVA_BLOCK, left = piece->bytes - from, bytes = left < PF_IOVA_BLOCK ? left : PF_IOVA_BLOCK;
        if (const uint64_t pa = piece->entries[b] & fastrpcsmmu::kOutMask) {
            maintainPages(bytes / kPage, PfCacheOp::Clean, [pa](uint64_t page) {return pa + page * kPage;});
            continue;
        }
        uint64_t *const leaf = leaves + next * (kPage / sizeof *leaves);
        for (uint64_t offset = 0; offset < bytes;) {
            IOByteCount run = 0;
            uint64_t pa = piece->pages->getPhysicalSegment(from + offset, &run, kIOMemoryMapperNone);
            for (; run >= kPage && offset < bytes; run -= kPage, pa += kPage, offset += kPage)
                leaf[offset / kPage] = fastrpcsmmu::readOnlyPage(pa);
        }
        maintainPages(bytes / kPage, PfCacheOp::Clean, [leaf](uint64_t page) {return leaf[page] & fastrpcsmmu::kOutMask;});
        piece->entries[b] = fastrpcsmmu::tableEntry(pagePa(piece->tables, next++ * kPage));
    }
    if (count) cleanTable(leaves, count * kPage);
    return 0;
}

void PfReadImport::copyEntries(uint64_t *to, uint64_t block, uint32_t blocks) const {
    const Piece *piece = first;
    for (; block >= kPieceBlocks; block -= kPieceBlocks) piece = piece->next;
    for (uint32_t i = 0; i < blocks; ++i, ++block) {
        if (block == kPieceBlocks) {piece = piece->next; block = 0;}
        to[i] = piece->entries[block];
    }
}

addr64_t PfReadImport::physical(uint64_t offset, IOByteCount *length) const {
    const Piece *piece = first;
    for (; piece && offset >= piece->bytes; piece = piece->next) offset -= piece->bytes;
    return piece ? piece->pages->getPhysicalSegment(offset, length, kIOMemoryMapperNone) : 0;
}

void PfReadImport::retain() {__atomic_fetch_add(&refs, 1u, __ATOMIC_RELAXED);}
void PfReadImport::release() {
    if (__atomic_sub_fetch(&refs, 1u, __ATOMIC_ACQ_REL) == 0) destroy(false);
}
// Nothing to clean or invalidate: no window is left and the DSP never wrote.
void PfReadImport::destroy(bool failed) {
    while (Piece *const piece = first) {
        first = piece->next;
        if (piece->pages) {
            piece->pages->complete(kIODirectionOut);
            piece->pages->release();
        }
        if (piece->tables) piece->tables->release();
        Piece *gone = piece;
        IOFreeType(gone, Piece);
    }
    const uint64_t charged = cost;
    PfReadImport *gone = this;
    IOFreeType(gone, PfReadImport);
    returnImport(charged, failed);
}

OSDefineMetaClassAndStructors(PfBufferMemory, IOBufferMemoryDescriptor)

PfBufferMemory *PfBufferMemory::make(uint64_t requested, bool kernelView, unsigned bank, bool ordinary) {
    const uint64_t bytes = pf_dma_allocation_bytes(requested);
    if (bank >= pf_dma_bank_count()) return nullptr;
    const uint64_t cost = pf_dma_buffer_bytes(bytes, false);
    if (!chargeBudget(cost, bytes)) return nullptr;
    PfBufferMemory *memory = new PfBufferMemory;
    if (memory) {
        memory->bank = bank;
        if (memory->initDma(bytes, kernelView, ordinary)) return memory;
        memory->release();
    }
    returnBudget(cost, true);
    return nullptr;
}

// ---- a buffer's memory ----
// The DSP's large buffers want few TLB entries: one covers 2 MiB behind a level-2 block entry, else 4 KiB. So a buffer of 2 MiB or
// more asks for contiguous 2 MiB pieces, and the VM's pages from anywhere fill the rest.
//
// XNU has no list of contiguous memory. Its search (vm_page_find_contiguous) goes from page to page under three locks of the whole
// system: the compressor's, the page queues' and the free pages'. It lets go of them for 10 us after every 1000 pages. Nothing can
// stop it, and if there is no piece it passes over all memory three times: 0.42 s on a 24 GB tablet. So the driver looks first,
// without a lock, and asks only where the pieces save the DSP more time than XNU takes to get to them. If a search fails all the
// same, no buffer asks for 5 s (PianoA830 has the same rule).
constexpr uint64_t kPassUs = 12;            // XNU passes 2 MiB: 28 failed searches took 11,690 ms, each 3 times 11,786 blocks
// A piece saves the DSP 2.3 ms, once, and costs 0.1 ms more than ordinary pages even without a walk (DirectInfer, tablet 2,
// 2027-01-02: 352 MiB in 41 to 44 ms, and 20 to 22 ms).
constexpr uint64_t kWorthUs = 2200;
constexpr uint64_t kMissPauseUs = 5000000, kNoPiece = ~0ull;
constexpr IOOptionBits kWired = IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryMapperNone);
constexpr IOOptionBits kPageable = kWired | IOOptionBits(kIOMemoryPageable) | IOOptionBits(kIOMapWriteCombineCache);

// The work space of one make(), too large for a kernel stack.
struct PfBatch {
    static constexpr unsigned kPieces = 64;             // at most 128 MiB of kernel addresses, for a moment
    unsigned searches, dear;                            // dear: those that took longer than their piece is worth
    bool missed, none, paused;                          // why it stopped: a search failed; no piece was worth it; one failed lately
    IOBufferMemoryDescriptor *piece[kPieces];
    IOAddressRange range[kPieces];
    uint64_t block[PF_IOVA_BLOCKS];                     // the buffer's level-2 block entries
};

namespace {
// Whether XNU's search would take a page, as vm_page_is_relocatable() says. These are the fields of its struct vm_page, 48 bytes
// for each page from vm_pages_first_pnum on: the queue at 0x2a (not: none, wired, a CPU's own free list, being written out, wired
// for I/O), gobbled and laundry at 0x2b, at 0x2c the flags (bad: 0xa202; a page that is not free has an owner and is not busy).
const volatile uint8_t *vmPage(uint64_t page) {
    return reinterpret_cast<const volatile uint8_t *>(vm_pages) + (page - vm_pages_first_pnum) * 48;
}
bool takeable(uint64_t page) {
    const volatile uint8_t *const at = vmPage(page);
    const unsigned queue = at[0x2a] & 15, flags = *reinterpret_cast<const volatile uint32_t *>(at + 0x2c);
    return !(0x4093u >> queue & 1) && !(at[0x2b] & 3) && !(flags & 0xa202) && (queue == 3 || (flags & 5) == 4);
}
// Whether XNU's search for the next piece is worth its time, for a buffer that wants `want` of them: how many 2 MiB blocks it
// passes until the pieces there pay for the way, or kNoPiece.
// XNU goes on behind the last piece that it gave, and a buffer that does not ask leaves that place as it is. A buffer that is
// freed lies right before it, so the next one finds the same pieces only after a whole lap of the memory. That is too long a way
// for one piece, and a good one for many that lie together. Each further piece is asked for only if it pays from there.
// Only a guess: no lock of XNU's is held, and another driver's search may have moved its place.
uint64_t walkToPiece(uint64_t want) {
    constexpr uint64_t kPages = PF_IOVA_BLOCK / kPage;
    const uint64_t spare = vm_page_free_count > vm_page_free_reserved ? vm_page_free_count - vm_page_free_reserved : 0;
    if (want > spare / kPages) want = spare / kPages;                          // XNU wants a free page for each one it takes
    const uint64_t first = (vm_pages_first_pnum + kPages - 1) / kPages;
    const uint64_t end = (uint64_t(vm_pages_first_pnum) + vm_pages_count) / kPages;
    uint64_t block = gNextBlock, found = 0;
    for (uint64_t passed = 0; passed < end - first && passed * kPassUs < want * kWorthUs; ++passed, ++block) {
        if (block < first || block >= end) block = first;
        uint64_t page = 0;
        while (page < kPages && takeable(block * kPages + page)) ++page;
        if (page == kPages && passed * kPassUs < ++found * kWorthUs) return passed;
    }
    return kNoPiece;
}
// One piece for a buffer that wants `want` more, or null. Under gSearchLock: of two buffers that look at the same last piece, one
// would start a search that finds nothing.
__attribute__((noinline)) IOBufferMemoryDescriptor *nextPiece(PfBatch *batch, uint64_t want) {
    const uint64_t start = uptimeUs();
    batch->paused = gMissed && start - gMissed < kMissPauseUs;
    if (batch->paused) return nullptr;
    const uint64_t walk = walkToPiece(want);
    batch->none = walk == kNoPiece;
    if (batch->none) return nullptr;
    ++batch->searches;
    // PIANOMEM-CONTIG: 2 MiB each, which the SMMU maps with one block entry. A buffer goes on with ordinary pages without it.
    IOBufferMemoryDescriptor *const got = IOBufferMemoryDescriptor::inTaskWithOptions(
        kernel_task, kWired | IOOptionBits(kIOMemoryPhysicallyContiguous) | IOOptionBits(kIOMapWriteCombineCache),
        PF_IOVA_BLOCK, PF_IOVA_BLOCK);
    const uint64_t now = uptimeUs();
    batch->missed = !got;
    gNextBlock = 0;                         // after a miss XNU begins again at the start of memory
    if (got) {
        // XNU's place is now behind this piece. Its first page must read as wired, here for I/O (14) or not (1): if not, struct
        // vm_page is no longer what takeable() thinks, and that ends the asking like a failed search.
        const uint64_t page = got->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone) / kPage;
        gNextBlock = page / (PF_IOVA_BLOCK / kPage) + 1;
        batch->missed = page < vm_pages_first_pnum || page - vm_pages_first_pnum >= vm_pages_count ||
                        !(0x4002u >> (vmPage(page)[0x2a] & 15) & 1);
    }
    if (batch->missed) gMissed = now;
    // What the look cannot know: XNU's place was another, pages in use had to be copied out of the way, or a lock was taken.
    if (now - start > walk * kPassUs + kWorthUs) ++batch->dear;
    return got;
}
} // namespace

// The time it took, in microseconds.
uint64_t PfBufferMemory::takeRuns(uint64_t bytes, PfBatch *batch) {
    const uint64_t start = uptimeUs();
    while (bytes - runBytes >= PF_IOVA_BLOCK && addRun(batch, (bytes - runBytes) / PF_IOVA_BLOCK)) {}
    // A piece was zeroed through the CPU's cache, before its pages became write-combined: nothing may write those lines back
    // over the program's data, and the DSP does not see them.
    maintain(runBytes, PfCacheOp::CleanInvalidate);
    const uint64_t took = uptimeUs() - start;
    IOLockLock(gLock);
    gFacts.searches += batch->searches;
    gFacts.search_us += took;
    gFacts.none += batch->none;
    gFacts.misses += batch->missed;
    gFacts.paused += batch->paused;
    IOLockUnlock(gLock);
    return took;
}
// Up to kPieces pieces as one run. False: no more.
// Each piece comes with a kernel mapping. All of a program's buffers together would fill the kernel's address range that the
// GPU's buffers need too, so the run gets a descriptor of its own over the same VM objects (kIOMemoryPersistent), wires the
// pages through it, and the pieces go back: that ends their mappings and their wiring, not the pages.
__attribute__((noinline)) bool PfBufferMemory::addRun(PfBatch *batch, uint64_t want) {
    unsigned count = 0;
    while (count < want && count < PfBatch::kPieces) {
        IOLockLock(gSearchLock);
        IOBufferMemoryDescriptor *const got = nextPiece(batch, want - count);
        IOLockUnlock(gSearchLock);
        if (!got) break;
        // Highest kernel address first. IOKit joins ranges that follow each other into one memory entry, and XNU panics when an
        // entry of the kernel map covers two of its guard object slots, as pieces of up to 256 KiB are.
        unsigned at = count++;
        for (; at && batch->piece[at - 1]->getBytesNoCopy() < got->getBytesNoCopy(); --at) batch->piece[at] = batch->piece[at - 1];
        batch->piece[at] = got;
        if (batch->missed || batch->dear > 1) break;
    }
    const bool kept = count && keepRun(batch, count);
    for (unsigned i = 0; i < count; ++i) batch->piece[i]->release();
    return kept && !batch->missed && !batch->none && !batch->paused && batch->dear <= 1;
}
__attribute__((noinline)) bool PfBufferMemory::keepRun(PfBatch *batch, unsigned count) {
    constexpr uint64_t piece = PF_IOVA_BLOCK;
    for (unsigned i = 0; i < count; ++i) {
        batch->range[i].address = reinterpret_cast<uintptr_t>(batch->piece[i]->getBytesNoCopy());
        batch->range[i].length = piece;
    }
    Run *run = static_cast<Run *>(IOMallocType(Run));
    if (!run) return false;
    run->bytes = count * piece;
    run->pages = IOMemoryDescriptor::withAddressRanges(batch->range, count, kWired | IOOptionBits(kIOMemoryPersistent), kernel_task);
    bool ok = run->pages && run->pages->getLength() == run->bytes;
    const bool prepared = ok && run->pages->prepare(kIODirectionInOut) == kIOReturnSuccess;
    ok = prepared;
    // What the entries will say is checked here, against the pages as they are wired.
    for (uint64_t at = 0; ok && at < run->bytes; at += piece) {
        IOByteCount segment = 0;
        const uint64_t pa = run->pages->getPhysicalSegment(at, &segment, kIOMemoryMapperNone);
        ok = pa && !(pa & (piece - 1)) && segment >= piece;
        for (uint64_t page = 0; ok && page < piece; page += kPage) ok = pianoram::linearMapped(pa + page);
        if (ok) batch->block[large + at / piece] = fastrpcsmmu::blockOf(fastrpcsmmu::pageEntry(pa));
    }
    if (!ok) {
        if (prepared) run->pages->complete(kIODirectionInOut);
        if (run->pages) run->pages->release();
        IOFreeType(run, Run);
        return false;
    }
    Run **end = &runs;
    while (*end) end = &(*end)->next;
    *end = run;
    runBytes += run->bytes;
    large += count;
    return true;
}

// The VM's own zero-filled, write-combined pages, as PianoA830 takes its user buffers: prepare() wires them wherever they
// are. Without a kernel view the buffer costs no kernel address space. Behind runs they are a descriptor of their own.
__attribute__((noinline)) bool PfBufferMemory::takePages(uint64_t bytes, bool kernelView) {
    if (!runs) {
        if (!initWithPhysicalMask(kernelView ? kernel_task : nullptr, kPageable, bytes, PF_POOL_ALIGN, 0)) return false;
        wired = prepare() == kIOReturnSuccess;
        return wired;
    }
    if (!initWithPhysicalMask(nullptr, kPageable, kPage, PF_POOL_ALIGN, 0)) return false;     // the stub: never wired, no page
    if (bytes == runBytes) return true;
    rest = IOBufferMemoryDescriptor::inTaskWithOptions(nullptr, kPageable, bytes - runBytes, PF_POOL_ALIGN);
    if (!rest || rest->prepare() == kIOReturnSuccess) return rest != nullptr;
    rest->release();
    rest = nullptr;
    return false;
}

// Level-3 entries for all of pages. Where 64 KiB are contiguous and aligned they get the
// contiguous bit: a table covers an aligned 2 MiB of the DSP's addresses, so every sixteenth entry starts an aligned 64 KiB.
__attribute__((noinline)) bool PfBufferMemory::fillLeaves(IOMemoryDescriptor *pages, uint64_t bytes, uint64_t *leaves) {
    using namespace fastrpcsmmu;
    uint64_t index = 0;
    for (uint64_t offset = 0; offset < bytes;) {
        IOByteCount run = 0;
        uint64_t pa = pages->getPhysicalSegment(offset, &run, kIOMemoryMapperNone);
        if (!pa || (pa & (kPage - 1)) || run < kPage) return false;
        if (run > bytes - offset) run = bytes - offset;
        while (run >= kPage) {
            const bool group = run >= kContiguousBytes && !(pa & (kContiguousBytes - 1)) && !(index & 15);
            const uint64_t step = group ? kContiguousBytes : kPage;
            for (uint64_t at = 0; at < step; at += kPage) leaves[index++] = pageEntry(pa + at) | (group ? kContiguous : 0);
            if (group) hinted += step;
            pa += step;
            run -= step;
            offset += step;
        }
    }
    return true;
}
bool PfBufferMemory::fillTables(uint64_t bytes) {
    const uint32_t count = pf_iova_blocks(bytes) - large;
    if (!count) return true;
    tables = tablePages(count);
    if (!tables) return false;
    uint64_t *const leaves = static_cast<uint64_t *>(tables->getBytesNoCopy());
    if (!fillLeaves(rest ? rest : this, bytes - runBytes, leaves)) return false;
    cleanTable(leaves, count * kPage);
    return true;
}

bool PfBufferMemory::initDma(uint64_t bytes, bool kernelView, bool ordinary) {
    // The arena keeps its one kernel view and its pages: the messages in it are small.
    PfBatch *batch = nullptr;
    uint64_t took = 0;
    if (bytes >= PF_IOVA_BLOCK && !kernelView && !ordinary) batch = static_cast<PfBatch *>(IOMallocType(PfBatch));
    if (batch) took = takeRuns(bytes, batch);
    const bool ready = takePages(bytes, kernelView) && fillTables(bytes);
    if (ready) iova = mapBlocks(bank, bytes, tables, batch ? batch->block : nullptr, large);
    if (batch) IOFreeType(batch, PfBatch);
    if (!iova) return false;
    payload = bytes;                        // from here on free() returns the charge
    if (large) returnBudget(large * kPage, false);     // the tables that were not needed
    countPages(large * PF_IOVA_BLOCK, hinted, bytes, true, took);
    return true;
}

PfBufferMemory *PfBufferMemory::import(task_t task, uint64_t address, uint64_t bytes, unsigned bank) {
    if (!bytes || (bytes & (kPage - 1)) || !address || (address & (kPage - 1)) || bytes > PF_IOVA_BYTES ||
        bank >= pf_dma_bank_count()) return nullptr;
    const uint64_t cost = pf_dma_buffer_bytes(bytes, true);
    if (!chargeBudget(cost, bytes)) return nullptr;
    PfBufferMemory *memory = new PfBufferMemory;
    if (memory) {
        memory->bank = bank;
        if (memory->initImport(task, address, bytes)) return memory;
        memory->release();
    }
    returnBudget(cost, true);
    return nullptr;
}

// The caller's range, pinned in its task: kIOMemoryPersistent keeps the VM object alive while the caller unmaps its VA.
// The pages are wired (prepare) until free(); the IOBufferMemoryDescriptor base keeps a 4 KiB stub only so its own
// free() has an initialized object, and the imported pages are exposed through the overrides below.
bool PfBufferMemory::initImport(task_t task, uint64_t address, uint64_t bytes) {
    if (!task) return false;
    IOMemoryDescriptor *source = IOMemoryDescriptor::withAddressRange(
        address, bytes, static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryMapperNone) |
                             static_cast<IOOptionBits>(kIOMemoryPersistent), task);
    if (!source) return false;
    if (source->getLength() != bytes || source->prepare(kIODirectionInOut) != kIOReturnSuccess) {
        source->release();
        return false;
    }
    if (!initWithPhysicalMask(nullptr, IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryMapperNone),
                              kPage, PF_POOL_ALIGN, 0)) {
        source->complete(kIODirectionInOut);
        source->release();
        return false;
    }
    const uint32_t blocks = pf_iova_blocks(bytes);
    tables = tablePages(blocks);
    bool ok = tables != nullptr;
    if (ok) {
        uint64_t *const leaf = static_cast<uint64_t *>(tables->getBytesNoCopy());
        for (uint64_t offset = 0; offset < bytes;) {
            IOByteCount run = 0;
            uint64_t pa = source->getPhysicalSegment(offset, &run, kIOMemoryMapperNone);
            if (!pa || (pa & (kPage - 1)) || run < kPage) {ok = false; break;}
            for (; run >= kPage && offset < bytes; run -= kPage) {
                // phystokv requires a linear mapping, including on the late completion path.
                if (!pianoram::linearMapped(pa)) {ok = false; break;}
                leaf[offset / kPage] = fastrpcsmmu::pageEntry(pa);
                pa += kPage;
                offset += kPage;
            }
            if (!ok) break;
        }
        if (ok) {
            cleanTable(leaf, blocks * kPage);
            maintain(bytes, PfCacheOp::Clean);
        }
    }
    if (ok) iova = mapBlocks(bank, bytes, tables);
    if (!ok || !iova) {
        if (tables) {tables->release(); tables = nullptr;}
        source->complete(kIODirectionInOut);
        source->release();
        iova = 0;
        return false;
    }
    imported = source;                      // retained and prepared; free() completes it after the SMMU fence
    payload = bytes;
    return true;
}

int PfBufferMemory::window(PfReadImport *from, uint64_t offset, uint64_t bytes, unsigned bank, PfBufferMemory **out) {
    if (!from || !bytes || ((offset | bytes) & (kPage - 1)) || offset > from->bytes() || bytes > from->bytes() - offset ||
        bytes > PF_IOVA_BYTES - offset % PF_IOVA_BLOCK || bank >= pf_dma_bank_count()) return EINVAL;
    if (!chargeBudget(kPage)) return ENOMEM;            // the descriptor's stub: the pages and the tables are the import's
    PfBufferMemory *memory = new PfBufferMemory;
    int rc = ENOMEM;
    if (memory) {
        memory->bank = bank;
        rc = memory->initWindow(from, offset, bytes);
        if (!rc) {*out = memory; return 0;}
        memory->release();
    }
    returnBudget(kPage, true);
    return rc;
}
int PfBufferMemory::initWindow(PfReadImport *from, uint64_t offset, uint64_t bytes) {
    if (!initWithPhysicalMask(nullptr, IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryMapperNone),
                              kPage, PF_POOL_ALIGN, 0)) return ENOMEM;
    const uint64_t lead = offset % PF_IOVA_BLOCK;
    const uint64_t base = mapWindow(bank, from, offset / PF_IOVA_BLOCK, lead + bytes);
    if (!base) return ENOSPC;
    from->retain();
    source = from;
    sourceOffset = offset;
    iova = base + lead;
    payload = bytes;
    return 0;
}

uint64_t PfBufferMemory::ownSegment(uint64_t offset, IOByteCount *length) {
    for (const Run *run = runs; run; offset -= run->bytes, run = run->next)
        if (offset < run->bytes) return run->pages->getPhysicalSegment(offset, length, kIOMemoryMapperNone);
    return rest ? rest->getPhysicalSegment(offset, length, kIOMemoryMapperNone) : 0;
}
// The first bytes of the buffer, whole pages. A block entry has no table to read the pages from: its run knows them.
void PfBufferMemory::maintain(uint64_t bytes, PfCacheOp op) {
    uint64_t done = 0;
    for (; done < bytes && done < large * PF_IOVA_BLOCK; done += PF_IOVA_BLOCK) {
        const uint64_t pa = ownSegment(done, nullptr);
        maintainPages(PF_IOVA_BLOCK / kPage, op, [pa](uint64_t page) {return pa + page * kPage;});
    }
    if (done >= bytes) return;
    const auto *const leaf = static_cast<const uint64_t *>(tables->getBytesNoCopy());
    maintainPages((bytes - done) / kPage, op, [leaf](uint64_t page) {return leaf[page] & fastrpcsmmu::kOutMask;});
}
void PfBufferMemory::cleanForDsp() {
    if (imported) maintain(payload, PfCacheOp::Clean);
}
void PfBufferMemory::invalidateForCpu() {
    if (imported) maintain(payload, PfCacheOp::Invalidate);
}

OSDefineMetaClassAndStructors(PfBufferView, IOMultiMemoryDescriptor)
void PfBufferView::free() {
    PfBufferMemory *const shown = buffer;
    IOMultiMemoryDescriptor::free();
    if (shown) shown->release();
}
IOMemoryDescriptor *PfBufferMemory::cpuView() {
    if (!runs) {retain(); return this;}
    UInt32 count = 0, filled = 0;
    for (const Run *run = runs; run; run = run->next) ++count;
    count += rest != nullptr;
    IOMemoryDescriptor **parts = IONew(IOMemoryDescriptor *, count);
    if (!parts) return nullptr;
    for (const Run *run = runs; run; run = run->next) parts[filled++] = run->pages;
    // IOMultiMemoryDescriptor refuses to mix pageable and other descriptors. A sub-range descriptor is not marked pageable.
    IOMemoryDescriptor *const tail = rest ? IOSubMemoryDescriptor::withSubRange(rest, 0, rest->getLength(), kIODirectionInOut) : nullptr;
    if (rest) parts[filled] = tail;
    PfBufferView *view = !rest || tail ? new PfBufferView : nullptr;
    if (view && view->initWithDescriptors(parts, count, kIODirectionInOut, false)) {
        retain();
        view->buffer = this;
    } else if (view) {
        view->release();
        view = nullptr;
    }
    if (tail) tail->release();                          // the view has its own references
    IODelete(parts, IOMemoryDescriptor *, count);
    return view;
}

IOByteCount PfBufferMemory::getLength() const {
    return imported || source || runs ? payload : IOBufferMemoryDescriptor::getLength();
}
addr64_t PfBufferMemory::getPhysicalSegment(IOByteCount offset, IOByteCount *length, IOOptionBits options) {
    if (!imported && !source && !runs) return IOBufferMemoryDescriptor::getPhysicalSegment(offset, length, options);
    if (offset >= payload) return 0;
    if (source) {
        IOByteCount run = 0;
        const addr64_t pa = source->physical(sourceOffset + offset, &run);
        if (length) *length = run < payload - offset ? run : payload - offset;
        return pa;
    }
    return imported ? imported->getPhysicalSegment(offset, length, options) : ownSegment(offset, length);
}
vm_size_t PfBufferMemory::getCapacity() const {
    return imported || source || runs ? payload : IOBufferMemoryDescriptor::getCapacity();
}
void *PfBufferMemory::getBytesNoCopy() {
    return imported || source || runs ? nullptr : IOBufferMemoryDescriptor::getBytesNoCopy();
}

void PfBufferMemory::free() {
    // The translation goes first, and only once the SMMU confirmed it is gone may a caller's pages be unwired and
    // released (imported) or the driver's pages completed. An unconfirmed unmap keeps everything wired.
    const uint64_t lead = iova % PF_IOVA_BLOCK;         // only a window starts inside a block
    if (iova && !unmapBlocks(bank, iova - lead, lead + payload)) {
        IOLog("PianoFastrpc: buffer at %#llx (bank %u): the SMMU did not confirm the unmap, memory retained\n",
              (unsigned long long)iova, bank);
        pf_dma_unconfirmed();
        return;
    }
    // payload 0: make() failed, and returns the whole charge itself.
    const uint64_t cost = source ? kPage : payload ? pf_dma_buffer_bytes(payload, imported != nullptr) - large * kPage : 0;
    if (payload && !source && !imported) countPages(large * PF_IOVA_BLOCK, hinted, payload, false);
    if (source) {
        source->release();
        source = nullptr;
    }
    if (imported) {
        // A previous reply already returned ownership. Keep any subsequent CPU stores on this final invalidate.
        maintain(payload, PfCacheOp::CleanInvalidate);
        imported->complete(kIODirectionInOut);
        imported->release();
        imported = nullptr;
    }
    while (Run *run = runs) {
        runs = run->next;
        run->pages->complete(kIODirectionInOut);
        run->pages->release();
        IOFreeType(run, Run);
    }
    if (rest) {
        rest->complete();
        rest->release();
    }
    if (wired) complete();
    if (tables) tables->release();
    IOBufferMemoryDescriptor::free();
    if (cost) returnBudget(cost, false);
}
