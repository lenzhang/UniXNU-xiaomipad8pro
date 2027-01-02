// SPDX-License-Identifier: BSD-2-Clause-Patent
// The DSP's memory in the kernel: one stage-1 context bank per client compute-cb (FastrpcSmmu.h) and the buffers behind them.
#pragma once
#include <stdint.h>
enum class PfCacheOp {Clean, Invalidate, CleanInvalidate};
#ifdef PF_DMA_HOST_TEST
#include "tests/dma_shim.h"
#else
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOMultiMemoryDescriptor.h>
#include <IOKit/IOSubMemoryDescriptor.h>
#endif
#include "PianoFastrpcPool.h"
#include "PianoFastrpcPlan.h"
#include "tests/fastrpc_sysctl_text.h"   // PfDmaFacts and its text (shared with the host tests)

// Before the first thread that uses any of this. ram: the managed memory, for the budget.
bool pf_dma_init(uint64_t ram);
// Install a contiguous prefix of compute banks. Resource exhaustion after the first leaves that prefix usable.
int pf_dma_start();
// Published once at start. Safe to query under the process lock.
unsigned pf_dma_bank_count();
// Log and clear what the banks recorded: the first access the DSP made outside its buffers since the last look. A transport
// error, an unmap and a read of the state look.
void pf_dma_check_fault();
PfDmaFacts pf_dma_facts();
// The RAM in MiB that buffers and read-only imports together leave to everything else. Setting it: errno, EINVAL outside
// PF_DMA_RESERVE_MB_LEAST..the RAM. It counts for what is allocated from then on.
uint32_t pf_dma_reserve_mb();
int pf_dma_set_reserve_mb(uint32_t mb);
// The driver's: the SMMU did not confirm that a buffer's translation is gone. No lock is held.
void pf_dma_unconfirmed();

// A caller's range that the DSP may only read (the blocks of a model file): its pages wired for reading, which is all that a
// read-only mapping allows, and the level-2 entries that map them, read-only and not executable. It belongs to no bank and takes
// no DSP addresses, so its size is limited by the budget alone. A window (PfBufferMemory::window) copies a span of the entries into a
// bank. The CPU's caches are cleaned here once: the DSP cannot write these pages, and the CPU must not while they are imported.
// The process's import set (PfImportSet) and every window, in any bank, hold a reference; the pages are unwired after the last one, so after every window's SMMU fence.
class PfReadImport {
    // One wiring call and one look at the caller's death per piece. IOMemoryDescriptor keeps 8 bytes per page in ONE allocation,
    // 36 MB for a file of 18.6 GB; for a piece it is 512 KiB.
    static constexpr uint32_t kPieceBlocks = 128;
    struct Piece {
        Piece *next;
        IOMemoryDescriptor *pages;             // retained and prepared
        IOBufferMemoryDescriptor *tables;      // a level-3 page per block that is not one contiguous, aligned 2 MiB. Or null
        uint64_t bytes;
        uint64_t entries[kPieceBlocks];        // level 2
    };
    Piece *first;
    uint64_t payload, cost;
    uint32_t refs, contiguous, tablePageCount;
    int addPiece(task_t task, uint64_t address, uint64_t bytes, Piece **end);
    int findBlocks(Piece *piece);
    int fillTables(Piece *piece);
    void destroy(bool failed);
public:
    // [address, address + bytes) of task, whole 4 KiB pages. stop: asked between pieces; true ends the work with EINTR. 0 or an
    // errno: EINVAL, ENOMEM (the budget, or no memory for the tables), EFAULT (not a readable range, or a page could not be read),
    // ENOTSUP (a part is copy-on-write, as every MAP_PRIVATE mapping of a file is).
    static int make(task_t task, uint64_t address, uint64_t bytes, bool (*stop)(), PfReadImport **out);
    uint64_t bytes() const {return payload;}
    uint32_t largeBlocks() const {return contiguous;}
    uint32_t tablePages() const {return tablePageCount;}
    void copyEntries(uint64_t *to, uint64_t block, uint32_t blocks) const;
    addr64_t physical(uint64_t offset, IOByteCount *length) const;
    void retain();
    void release();
};

struct PfBatch;                            // PianoFastrpcDma.cpp: the work space of one make()
// One DSP buffer: its wired pages (or a caller's imported, wired pages), its level-3 tables, its address and its budget
// charge. The table slot, every invoke that uses the buffer and every CPU mapping hold a reference, so all four go back
// together at the last one. bank is the compute-cb index (0..PF_CLIENTS-1); dsp() is (cb reg << 32) | iova.
class PfBufferMemory : public IOBufferMemoryDescriptor {
    OSDeclareDefaultStructors(PfBufferMemory)
    IOBufferMemoryDescriptor *tables = nullptr;
    IOMemoryDescriptor *imported = nullptr;   // retained and prepared; complete()d only after the SMMU fence
    PfReadImport *source = nullptr;           // a window: the import it shows, retained until after the SMMU fence
    uint64_t sourceOffset = 0;
    uint64_t payload = 0;                  // mapped bytes only, excluding tables and any import stub
    bool wired = false;                    // the pages are this descriptor's own
    // A buffer of 2 MiB or more, as far as contiguous memory was there in time: runs of 2 MiB pieces, then the rest in pages. The
    // base is then an empty stub. A run has no kernel address.
    struct Run {
        Run *next;
        IOMemoryDescriptor *pages;         // retained and prepared
        uint64_t bytes;
    };
    Run *runs = nullptr;
    IOBufferMemoryDescriptor *rest = nullptr;  // retained and prepared
    uint64_t runBytes = 0;                 // the runs' together
    uint64_t hinted = 0;                   // the bytes behind level-3 entries with the contiguous bit
    uint32_t large = 0;                    // the first blocks, which are level-2 block entries and have no table
    uint64_t takeRuns(uint64_t bytes, PfBatch *batch);
    bool addRun(PfBatch *batch, uint64_t want);
    bool keepRun(PfBatch *batch, unsigned count);
    bool takePages(uint64_t bytes, bool kernelView);
    bool fillTables(uint64_t bytes);
    bool fillLeaves(IOMemoryDescriptor *pages, uint64_t bytes, uint64_t *leaves);
    uint64_t ownSegment(uint64_t offset, IOByteCount *length);
    void maintain(uint64_t bytes, PfCacheOp op);
    bool initDma(uint64_t bytes, bool kernelView, bool ordinary);
    bool initImport(task_t task, uint64_t address, uint64_t bytes);
    int initWindow(PfReadImport *from, uint64_t offset, uint64_t bytes);
public:
    uint64_t iova = 0;
    unsigned bank = 0;
    uint64_t bytes() const {return payload;}
    uint64_t dsp() const {return pf_dsp_addr(pf_compute_cb(bank)->reg, iova);}
    // The driver's own zero-filled write-combined pages in bank (default 0: compute-cb@1). ordinary: no search for contiguous ones.
    static PfBufferMemory *make(uint64_t requested, bool kernelView = false, unsigned bank = 0, bool ordinary = false);
    // Zero-copy import of a caller's already-mapped, page-aligned range: the pages are pinned (prepared) here and stay
    // wired until unmap is confirmed; complete() and release() follow the SMMU fence. The caller may unmap its VA
    // meanwhile (kIOMemoryPersistent), as PianoA830's BoImport does. The imported pages belong to the caller: this
    // buffer is their single owner in the budget charge (charged once, returned once on free; kept on an unconfirmed
    // unmap) and never frees them itself.
    static PfBufferMemory *import(task_t task, uint64_t address, uint64_t bytes, unsigned bank = 0);
    // [offset, offset + bytes) of an import at an address of bank: level-2 entries only. The addresses go back at the last
    // reference, as every buffer's. Offset and length are whole 4 KiB pages; the table works in 2 MiB blocks, so the DSP can also
    // read the rest of the first and the last block when that belongs to the import. 0 or an errno: EINVAL, ENOMEM, ENOSPC (no run
    // of addresses is free).
    static int window(PfReadImport *from, uint64_t offset, uint64_t bytes, unsigned bank, PfBufferMemory **out);
    const PfReadImport *shows() const {return source;}
    // Full-page ownership transfers. The DSP may write even a nominal input. WC allocations need only dmaBarrier().
    bool isImport() const {return imported != nullptr;}
    // What a program maps: this buffer's pages as one range. Retained; it holds a reference to the buffer. Null: no memory.
    // Every call can make another one, and XNU unmaps only through the descriptor that was mapped: the owner of the buffer's
    // handle keeps the first and uses it for every mapping (viewOf in PianoFastrpcProcess.cpp).
    IOMemoryDescriptor *cpuView();
    void cleanForDsp();
    void invalidateForCpu();
    // Imported pages are read from the source descriptor; an imported buffer has no kernel view of its own.
    IOByteCount getLength() const override;
    addr64_t getPhysicalSegment(IOByteCount offset, IOByteCount *length, IOOptionBits options = 0) override;
    vm_size_t getCapacity() const override;
    void *getBytesNoCopy() override;
    void free() override;
};

// A program's view of a buffer that is made of several descriptors. Its mapping holds it, and it holds the buffer.
class PfBufferView : public IOMultiMemoryDescriptor {
    OSDeclareDefaultStructors(PfBufferView)
public:
    PfBufferMemory *buffer = nullptr;
    void free() override;
};
