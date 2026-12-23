// SPDX-License-Identifier: BSD-2-Clause-Patent
// The DSP's memory in the kernel: the compute bank and its table (FastrpcSmmu.h) and the buffers behind it.
#pragma once
#include <stdint.h>
#ifdef PF_DMA_HOST_TEST
#include "tests/dma_shim.h"
#else
#include <IOKit/IOBufferMemoryDescriptor.h>
#endif
#include "PianoFastrpcPool.h"
#include "tests/fastrpc_sysctl_text.h"   // PfDmaFacts and its text (shared with the host tests)

// Before the first thread that uses any of this. ram: the managed memory, for the budget.
bool pf_dma_init(uint64_t ram);
// Route the compute streams through our bank. 0, or -errno with the SMMU as it was found.
int pf_dma_start();
// Log and clear what the bank recorded: the first access the DSP made outside its buffers since the last look. A transport
// error, an unmap and a read of the state look.
void pf_dma_check_fault();
PfDmaFacts pf_dma_facts();
// The driver's: the SMMU did not confirm that a buffer's translation is gone. No lock is held.
void pf_dma_unconfirmed();

// One DSP buffer: its wired pages, its level-3 tables, its address and its budget charge. The table slot, every invoke
// that uses the buffer and every CPU mapping hold a reference, so all four go back together at the last one.
class PfBufferMemory : public IOBufferMemoryDescriptor {
    OSDeclareDefaultStructors(PfBufferMemory)
    IOBufferMemoryDescriptor *tables = nullptr;
    uint64_t charged = 0;
    bool wired = false;
    bool initDma(uint64_t bytes, bool kernelView);
public:
    uint64_t iova = 0;
    uint64_t bytes() const {return charged;}
    static PfBufferMemory *make(uint64_t requested, bool kernelView = false);
    void free() override;
};
