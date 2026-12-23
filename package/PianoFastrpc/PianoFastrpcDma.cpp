// SPDX-License-Identifier: BSD-2-Clause-Patent
// The DSP's memory in the kernel (PianoFastrpcDma.h). One lock, gLock, covers the budget, the address space, the table, its
// TLB maintenance, the bank's fault registers and the counters. It is a leaf: nothing here calls out while it is held.
// The host tests build this file against tests/dma_shim.h: IOKit's descriptors over fake scattered pages, and an SMMU model
// that walks what cleanTable() published.
#include "PianoFastrpcDma.h"
#include "FastrpcSmmu.h"
#ifndef PF_DMA_HOST_TEST
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <string.h>
#include <PianoRam.h>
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

// The SMMU walks the tables without looking into the CPU's caches.
void cleanTable(const uint64_t *entries, uint64_t bytes) {
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uintptr_t line = uintptr_t(4) << ((ctr >> 16) & 15), end = uintptr_t(entries) + bytes;
    __asm__ volatile("dsb sy" ::: "memory");
    for (uintptr_t at = uintptr_t(entries) & ~(line - 1); at < end; at += line)
        __asm__ volatile("dc civac, %0" :: "r"(at) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}
#endif

using fastrpcsmmu::kPage;
constexpr uint64_t kSmmuBytes = 0x100000;
IOLock *gLock;
PfDmaBudget gBudget;
PfIova gSpace;
fastrpcsmmu::Bank gBank;
uint64_t *gRoot;                            // the bank walks it from the start on, so it is never freed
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
fastrpcsmmu::Fault takeFaultLocked() {
    SmmuIo io;
    const fastrpcsmmu::Fault f = fastrpcsmmu::takeFault(gBank, io);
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

// Point the blocks of a buffer at its level-3 tables (null: at nothing). gLock is held.
void setBlocks(uint64_t iova, uint32_t blocks, IOBufferMemoryDescriptor *tables) {
    uint64_t *const entry = fastrpcsmmu::blockEntry(gRoot, iova);
    for (uint32_t i = 0; i < blocks; ++i) entry[i] = tables ? fastrpcsmmu::tableEntry(pagePa(tables, i * kPage)) : 0;
    cleanTable(entry, blocks * sizeof *entry);
}
uint64_t mapBlocks(uint64_t bytes, IOBufferMemoryDescriptor *tables) {
    IOLockLock(gLock);
    const uint64_t iova = pf_iova_alloc(&gSpace, bytes);
    if (iova) {
        setBlocks(iova, pf_iova_blocks(bytes), tables);
        ++gFacts.maps;
    } else ++gFacts.no_address;
    IOLockUnlock(gLock);
    return iova;
}
// False when the SMMU did not confirm: a translation can be left, so the run stays taken.
bool unmapBlocks(uint64_t iova, uint64_t bytes) {
    SmmuIo io;
    IOLockLock(gLock);
    setBlocks(iova, pf_iova_blocks(bytes), nullptr);
    const bool synced = fastrpcsmmu::bankSync(gBank, io);
    if (synced) {
        pf_iova_free(&gSpace, iova, bytes);
        ++gFacts.unmaps;
    }
    const fastrpcsmmu::Fault f = takeFaultLocked();
    IOLockUnlock(gLock);
    sayFault(f);
    return synced;
}

bool chargeBudget(uint64_t bytes) {
    IOLockLock(gLock);
    const bool fits = bytes <= PF_IOVA_BYTES;           // else no page needs to be wired to know that no run is free
    const bool charged = bytes && fits && pf_dma_budget_charge(&gBudget, bytes);
    if (!charged) ++gFacts.failed;
    if (!fits) ++gFacts.no_address;
    IOLockUnlock(gLock);
    return charged;
}
void returnBudget(uint64_t bytes, bool failed) {
    IOLockLock(gLock);
    pf_dma_budget_return(&gBudget, bytes);
    if (failed) ++gFacts.failed;
    IOLockUnlock(gLock);
}

// One try to take a bank and route the streams to it: nullptr, else what failed, with the SMMU as it was found.
__attribute__((noinline)) const char *takeBank(uint64_t rootPa, uint32_t *sctlr, uint32_t *actlr) {
    SmmuIo io;
    IOLockLock(gLock);
    gBank = fastrpcsmmu::plan(io, kSmmuBytes, pianoram::gate().top);
    const char *error = fastrpcsmmu::install(gBank, rootPa, io);
    if (!error) {
        gFacts.translating = 1;
        *sctlr = io.rd(gBank.cb() + fastrpcsmmu::kSctlr);
        *actlr = io.rd(gBank.cb() + fastrpcsmmu::kActlr);
    } else if (!gBank.error) fastrpcsmmu::withdraw(gBank, rootPa, io);
    IOLockUnlock(gLock);
    return error;
}
} // namespace

bool pf_dma_init(uint64_t ram) {
    gBank = {};
    gRoot = nullptr;
    gFacts = {};
    pf_iova_init(&gSpace);
    pf_dma_budget_init(&gBudget, ram);
    gLock = IOLockAlloc();                  // last: the state text can be read from here on
    return gLock != nullptr;
}

int pf_dma_start() {
    using namespace fastrpcsmmu;
    IOBufferMemoryDescriptor *root = tablePages(kRootPages);
    if (!root || !mapSmmu(kSmmuBytes)) {
        if (root) root->release();
        return -12;
    }
    uint64_t pa[kRootPages];
    for (unsigned i = 0; i < kRootPages; ++i) pa[i] = pagePa(root, i * kPage);
    gRoot = static_cast<uint64_t *>(root->getBytesNoCopy());
    initRoot(gRoot, pa);
    cleanTable(gRoot, kRootPages * kPage);
    // Several kexts program this SMMU in the same second and share no lock: a lost race is planned again.
    for (unsigned attempt = 0; attempt < 5; ++attempt) {
        if (attempt) IOSleep(50);
        uint32_t sctlr = 0, actlr = 0;
        const char *const error = takeBank(pa[0], &sctlr, &actlr);
        if (!error) {
            IOLog("PianoFastrpc: SMMU: streams %#x %#x %#x %#x translate through bank %u (groups %u %u %u %u, output %u bits, "
                  "table %#llx, SCTLR %#x, ACTLR %#x)\n", kStream[0], kStream[1], kStream[2], kStream[3], gBank.bank,
                  gBank.group[0], gBank.group[1], gBank.group[2], gBank.group[3], kPaBits[gBank.pasize],
                  (unsigned long long)pa[0], sctlr, actlr);
            return 0;
        }
        IOLog("PianoFastrpc: SMMU: bank %d: %s\n", (int)gBank.bank, error);
    }
    return -16;                             // the root stays: a bank a foreign stream uses was left on over it
}

void pf_dma_check_fault() {
    IOLockLock(gLock);
    const fastrpcsmmu::Fault f = gFacts.translating ? takeFaultLocked() : fastrpcsmmu::Fault{};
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
    facts.blocks = gSpace.used;
    facts.bank = gBank.bank;
    IOLockUnlock(gLock);
    return facts;
}

OSDefineMetaClassAndStructors(PfBufferMemory, IOBufferMemoryDescriptor)

PfBufferMemory *PfBufferMemory::make(uint64_t requested, bool kernelView) {
    const uint64_t bytes = pf_dma_allocation_bytes(requested);
    if (!chargeBudget(bytes)) return nullptr;
    PfBufferMemory *memory = new PfBufferMemory;
    if (memory) {
        if (memory->initDma(bytes, kernelView)) return memory;
        memory->release();
    }
    returnBudget(bytes, true);
    return nullptr;
}

// The VM's own zero-filled, write-combined pages, as PianoA830 takes its user buffers: prepare() wires them wherever they
// are. Without a kernel view the buffer costs no kernel address space.
bool PfBufferMemory::initDma(uint64_t bytes, bool kernelView) {
    if (!initWithPhysicalMask(kernelView ? kernel_task : nullptr,
                              IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPageable) |
                              IOOptionBits(kIOMemoryMapperNone) | IOOptionBits(kIOMapWriteCombineCache),
                              bytes, PF_POOL_ALIGN, 0)) return false;
    if (prepare() != kIOReturnSuccess) return false;
    wired = true;
    const uint32_t blocks = pf_iova_blocks(bytes);
    tables = tablePages(blocks);
    if (!tables) return false;
    uint64_t *const leaf = static_cast<uint64_t *>(tables->getBytesNoCopy());
    for (uint64_t offset = 0; offset < bytes;) {
        IOByteCount run = 0;
        uint64_t pa = pagePa(this, offset, &run);
        if (!pa || (pa & (kPage - 1)) || run < kPage) return false;
        for (; run >= kPage && offset < bytes; run -= kPage) {
            leaf[offset / kPage] = fastrpcsmmu::pageEntry(pa);
            pa += kPage;
            offset += kPage;
        }
    }
    cleanTable(leaf, blocks * kPage);
    iova = mapBlocks(bytes, tables);
    if (!iova) return false;
    charged = bytes;                        // from here on free() returns the charge
    return true;
}

void PfBufferMemory::free() {
    if (iova && !unmapBlocks(iova, charged)) {
        // The DSP can still reach these pages. They stay wired for the rest of the boot.
        IOLog("PianoFastrpc: buffer at %#llx: the SMMU did not confirm the unmap, memory retained\n", (unsigned long long)iova);
        pf_dma_unconfirmed();
        return;
    }
    if (wired) complete();
    if (tables) tables->release();
    const uint64_t bytes = charged;
    IOBufferMemoryDescriptor::free();
    if (bytes) returnBudget(bytes, false);
}
