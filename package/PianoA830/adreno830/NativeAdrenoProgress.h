/* SPDX-License-Identifier: MIT */
#ifndef NATIVE_ADRENO_PROGRESS_H
#define NATIVE_ADRENO_PROGRESS_H
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <string.h>
#include "NativeAdrenoStatus.h"

/* One connection's progress page (NativeAdrenoAbiProgress): made when its client first maps it, and gone with the connection's
 * box, which outlives every job that names status. A client's mapping holds its own reference, so a process that keeps the page
 * mapped past its connection reads a page that says nothing (generation 0), never freed memory. */
class NativeAdrenoProgressPage final {
    IOBufferMemoryDescriptor *memory_=nullptr;
public:
    NativeAdrenoProgressPage()=default;
    ~NativeAdrenoProgressPage() {if(memory_)memory_->release();}
    NativeAdrenoProgressPage(const NativeAdrenoProgressPage &)=delete;
    NativeAdrenoProgressPage &operator=(const NativeAdrenoProgressPage &)=delete;
    /* The page, retained for the caller, and its map options; null without memory. The connection's lock is held. The same
     * descriptor every time: IOConnectUnmapMemory64 only finds a mapping of the descriptor it was made from.
     * Direction out: the memory entry itself grants the client no write, so neither its own map options (kIOMapReadOnly is not
     * one of kIOMapUserOptionsMask's) nor a later vm_protect can. The kernel writes through its own mapping. */
    IOBufferMemoryDescriptor *share(NativeAdrenoStatus &status,IOOptionBits *options)
    {
        if(!memory_) {
            /* As long as the record, in whole pages: this kernel's pages are 4 KiB, the record is almost 16. */
            const size_t bytes=(sizeof(NativeAdrenoAbiProgress)+PAGE_SIZE-1)&~size_t(PAGE_SIZE-1);
            memory_=IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,IOOptionBits(kIODirectionOut)|IOOptionBits(kIOMemoryKernelUserShared),bytes,PAGE_SIZE);
            if(!memory_)return nullptr;
            static uint64_t generations;
            void *page=memory_->getBytesNoCopy();
            memset(page,0,bytes);
            status.attachProgress(static_cast<NativeAdrenoAbiProgress *>(page),__atomic_add_fetch(&generations,1ull,__ATOMIC_RELAXED));
        }
        memory_->retain();
        *options=kIOMapAnywhere|kIOMapReadOnly;
        return memory_;
    }
};
#endif
