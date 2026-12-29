/* SPDX-License-Identifier: MIT */
#ifndef NATIVE_ADRENO_PROGRESS_H
#define NATIVE_ADRENO_PROGRESS_H
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <string.h>
#include "NativeAdrenoStatus.h"

/* Whole pages the kernel writes and clients only read: direction Out, so the memory entry itself grants no write.
 * A client picks the cache mode of its own mapping (IOUserClient::mapClientMemory64 puts its flags over the driver's), and XNU
 * takes any but the default one as a request to change the entry (IOGeneralMemoryDescriptor::memoryReferenceMap). A read-only
 * entry refuses that, and mach_make_memory_entry_cleanup then stores through the null handle IOKit gave it: a kernel panic, from
 * any process that can open the GPU. So the flags end here; the pages are ordinary cached memory for everyone. A buffer made with
 * the client's cache mode is no way out: XNU makes such an entry writable (memoryReferenceProt). */
class NativeAdrenoReadOnlyPages final : public IOBufferMemoryDescriptor {
    OSDeclareDefaultStructors(NativeAdrenoReadOnlyPages)
public:
    /* Zeroed; null without memory. bytes: whole pages. */
    static NativeAdrenoReadOnlyPages *make(size_t bytes)
    {
        NativeAdrenoReadOnlyPages *pages=OSTypeAlloc(NativeAdrenoReadOnlyPages);
        if(!pages)return nullptr;
        if(!pages->initWithPhysicalMask(kernel_task,IOOptionBits(kIODirectionOut)|IOOptionBits(kIOMemoryKernelUserShared),bytes,PAGE_SIZE,0)) {
            pages->release();
            return nullptr;
        }
        memset(pages->getBytesNoCopy(),0,bytes);
        return pages;
    }
    IOReturn doMap(struct _vm_map *map,IOVirtualAddress *at,IOOptionBits options,IOByteCount offset=0,IOByteCount length=0) override
    {return IOBufferMemoryDescriptor::doMap(map,at,options&~IOOptionBits(kIOMapCacheMask),offset,length);}
};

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
     * The memory entry itself grants the client no write, so neither its own map options (kIOMapReadOnly is not one of
     * kIOMapUserOptionsMask's) nor a later vm_protect can. The kernel writes through its own mapping. */
    IOBufferMemoryDescriptor *share(NativeAdrenoStatus &status,IOOptionBits *options)
    {
        if(!memory_) {
            /* As long as the record, in whole pages: this kernel's pages are 4 KiB, the record is almost 16. */
            const size_t bytes=(sizeof(NativeAdrenoAbiProgress)+PAGE_SIZE-1)&~size_t(PAGE_SIZE-1);
            memory_=NativeAdrenoReadOnlyPages::make(bytes);
            if(!memory_)return nullptr;
            static uint64_t generations;
            status.attachProgress(static_cast<NativeAdrenoAbiProgress *>(memory_->getBytesNoCopy()),__atomic_add_fetch(&generations,1ull,__ATOMIC_RELAXED));
        }
        memory_->retain();
        *options=kIOMapAnywhere|kIOMapReadOnly;
        return memory_;
    }
};
#endif
