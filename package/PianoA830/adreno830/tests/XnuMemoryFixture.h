/* SPDX-License-Identifier: MIT */
/* Deliberately small authored host doubles, not original XNU headers or ABI. */
#ifndef NATIVE_ADRENO_XNU_MEMORY_FIXTURE_H
#define NATIVE_ADRENO_XNU_MEMORY_FIXTURE_H
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <chrono>
#include <map>
#include <memory>
#include <mutex>
#include <vector>
using IOReturn=int;
using IOOptionBits=unsigned;
using IOByteCount=size_t;
using addr64_t=uint64_t;
inline void *IOMallocZero(size_t bytes) {return std::calloc(1,bytes);}
inline void IOFree(void *ptr,size_t) {std::free(ptr);}
inline thread_local unsigned io_data_fail_on_alloc=0;
inline void *IOMallocData(size_t bytes)
{
    if(io_data_fail_on_alloc && !--io_data_fail_on_alloc)return nullptr;
    return std::malloc(bytes);
}
inline void IOFreeData(void *ptr,size_t) {std::free(ptr);}
constexpr IOReturn kIOReturnSuccess=0,kIOReturnBadArgument=1,kIOReturnBusy=2,
 kIOReturnNoResources=3,kIOReturnNoMemory=4,kIOReturnUnsupported=5,
 kIOReturnNotReady=6,kIOReturnIOError=7,kIOReturnTimeout=8,kIOReturnNotFound=9,kIOReturnAborted=static_cast<IOReturn>(0xe00002ebu),
 kIOReturnNotPermitted=static_cast<IOReturn>(0xe00002e2u),kIOReturnNotResponding=static_cast<IOReturn>(0xe00002edu);
using IODirection=unsigned;
constexpr unsigned kIODirectionOut=2,kIODirectionInOut=3,kIOMemoryMapperNone=0x800,kIOMemoryPhysicallyContiguous=0x10,kIOMemoryPersistent=0x10000;
constexpr unsigned kIOMemoryPageable=0x100000,kIOMapWriteCombineCache=0x200000,kIOMemoryKernelUserShared=0x400000;
constexpr unsigned kIOMapAnywhere=1,kIOMapUserOptionsMask=0xfff,kIOMapReadOnly=0x1000,kIOMapCacheMask=0xf00,kIOMapCacheShift=8;   /* IOTypes.h's values */
constexpr unsigned kIOMemoryPurgeable=0x40,kIOMemoryPurgeableKeepCurrent=1,
 kIOMemoryPurgeableNonVolatile=2,kIOMemoryPurgeableVolatile=3,kIOMemoryPurgeableEmpty=4;
inline void *kernel_task=reinterpret_cast<void *>(1);
using task_t=void *;
using IOVirtualAddress=uintptr_t;
struct _vm_map;   /* the kernel's vm_map_t points to it; the host's is a port */
/* libkern's class macros, as far as a subclass of a double needs them. */
#ifndef OSDeclareDefaultStructors
#define OSDeclareDefaultStructors(name)
#endif
#define OSTypeAlloc(type) (new type)
/* UniXNU-piano (2026-12-08, memory policy A1): the two constants the driver's setOwnership call names, with their xnu values
 * (IOKit/IOMemoryDescriptor.h, mach/vm_statistics.h), and kern's answer to a named entry that is not fully owned. */
constexpr int kIOMemoryLedgerTagGraphics=4;
constexpr IOOptionBits VM_LEDGER_FLAG_FROM_KERNEL=1u<<2;
constexpr IOReturn kKernInvalidArgument=4;
/* ScatterUnlessContiguous: what the tablet does, one physical page per span unless the caller asked for contiguous memory. */
enum SegmentMode {Contiguous,Scattered,ZeroPhysical,UnalignedPhysical,ShortSegment,HighPhysical,Paired,ScatterUnlessContiguous};
class IOBufferMemoryDescriptor;
class IOMemoryDescriptor;
struct MemoryFixture {
    unsigned created=0,prepared=0,completed=0,released=0,cache_calls=0,segment_calls=0;
    unsigned allocation_fail_count=0;
    bool sparse_pageable=false;  // Capacity tests walk PAs without touching stored contents.
    bool allocation_fail=false,prepare_fail=false,complete_fail=false,metadata_fail=false,purgeable_fail=false;
    bool write_protected_imports=false;   /* user ranges that can only be pinned for reading: prepare() of a writable one reports KERN_PROTECTION_FAILURE */
    IODirection persistent_import_fail_direction=0;
    struct TaskRange {task_t task=nullptr;uint64_t address=0,physical=0;} task_range;
    bool null_mapping=false,unaligned_mapping=false,wrong_length=false;
    unsigned cache_fail_call=0;
    uint64_t next_physical=0x30000000;
    size_t contiguous_limit=0;   /* nonzero: physically contiguous requests above this many bytes fail (a fragmented tablet) */
    size_t wrong_import_page=0;   /* nonzero: a user range's descriptor names another frame for this page */
    unsigned imported=0,imports_live=0;
    unsigned physical_calls=0;size_t physical_bytes=0;   /* NativeAdrenoMaintainPhysicalPages doubles */
    void (*zero_physical)(uint64_t,size_t)=nullptr;
    void (*allocation_hook)(unsigned options,size_t bytes)=nullptr;   /* sees every IOBufferMemoryDescriptor request, refused ones too */
    /* UniXNU-piano (GPU-PAGED P1b): prepare() of a pageable object spends this long per 4 KiB page (the tablet's wiring is 0.5-3 us per
     * page); prepare call number prepare_fail_at (1-based, all objects) fails. prepare() may run on several threads at once. */
    unsigned prepare_ns_per_page=0,prepare_fail_at=0,prepare_calls=0;
    void (*release_hook)()=nullptr;
    IOReturn (*prepare_hook)(size_t bytes)=nullptr;
    unsigned multi_created=0,multi_live=0;
    IOReturn cpu_status=kIOReturnSuccess;
    SegmentMode mode=Contiguous;
    /* UniXNU-piano (2026-12-08, memory policy A1): every setOwnership call in order. XNU makes a named entry fully owned only when it
     * is created purgeable or ledger-tagged (mach_make_memory_entry_named_create) and refuses the call for any other
     * (mach_memory_entry_ownership: KERN_INVALID_ARGUMENT). claude/next's BO entries are kIOMemoryPageable|kIOMemoryPurgeable, so the
     * double follows the entry's own kind: it qualifies exactly when the descriptor was created with kIOMemoryPurgeable.
     * entries_not_purgeable makes the factory drop that option (the kind of a line whose entries are not purgeable, main's). */
    struct Ownership {IOBufferMemoryDescriptor *descriptor;task_t task;int tag;IOOptionBits flags;IOReturn status;};
    std::vector<Ownership> ownership;
    bool entries_not_purgeable=false;
    unsigned task_references=0,task_deallocates=0;
    std::vector<IOBufferMemoryDescriptor *> live;
    std::vector<IOMemoryDescriptor *> import_descriptors;
    std::vector<void *> metadata;
    std::map<size_t,unsigned> metadata_requests;   /* by size */
    std::vector<unsigned> cache_operations;
};
inline MemoryFixture fixture;
/* UniXNU-piano (GPU-PAGED P1b): the doubles' shared lists under one lock (BOs are allocated and released on several threads). */
inline std::recursive_mutex &fixtureLock() {static std::recursive_mutex m;return m;}
/* The task reference a charged BO takes when it is charged and gives back when it is released (kern/task_ref.h's pair). A test
 * that carries its own doubles of the pair (GLSurfaceFixture.h, for the publish shell's hand-off task) defines
 * NATIVE_ADRENO_OWN_TASK_REF_DOUBLE before its first include. */
#ifndef NATIVE_ADRENO_OWN_TASK_REF_DOUBLE
inline void task_reference(task_t) {std::lock_guard<std::recursive_mutex> guard(fixtureLock());++fixture.task_references;}
inline void task_deallocate(task_t) {std::lock_guard<std::recursive_mutex> guard(fixtureLock());++fixture.task_deallocates;}
#endif
inline void *fixtureMetadata(size_t bytes) {
    std::lock_guard<std::recursive_mutex> guard(fixtureLock());
    if(fixture.metadata_fail)return nullptr;
    ++fixture.metadata_requests[bytes];
    void *p=std::calloc(1,bytes);if(p)fixture.metadata.push_back(p);return p;
}
inline void fixtureMetadataFree(void *p) {
    std::lock_guard<std::recursive_mutex> guard(fixtureLock());
    auto at=std::find(fixture.metadata.begin(),fixture.metadata.end(),p);
    if(at==fixture.metadata.end())std::abort();fixture.metadata.erase(at);std::free(p);
}
#define IONewData(type,count) static_cast<type *>(fixtureMetadata(sizeof(type)*(count)))
#define IODeleteData(ptr,type,count) do {fixtureMetadataFree(ptr);ptr=nullptr;}while(0)
#ifndef IONew
#define IONew(type,count) static_cast<type *>(fixtureMetadata(sizeof(type)*(count)))
#define IODelete(ptr,type,count) do {fixtureMetadataFree(ptr);ptr=nullptr;}while(0)
#endif
class IOBufferMemoryDescriptor {
public:
    void *raw=nullptr;
    std::shared_ptr<void> host_view;   // only when a host client maps a multi-descriptor
    size_t bytes=0;
    uint64_t mask=0;
    uint64_t physical_base=0;
    bool contiguous=false,vm_object=false,write_combined=false;
    bool memref=false;   /* prepare() succeeded once: the descriptor's memory reference exists (xnu keeps it through complete() until free) */
    task_t owner=nullptr;   /* the object's owner (vo_owner): set by a successful setOwnership, kept through complete/volatile/empty */
    unsigned purgeable=0;
    unsigned direction=kIODirectionInOut;   /* of a kernel page shared with a client: what its memory entry grants */
    unsigned references=1;
    void retain() {std::lock_guard<std::recursive_mutex> guard(fixtureLock());++references;}
    static IOBufferMemoryDescriptor *inTaskWithPhysicalMask(void *task,unsigned options,size_t bytes,uint64_t mask) {
        if(task!=kernel_task || !(options&kIOMemoryMapperNone))std::abort();
        std::lock_guard<std::recursive_mutex> guard(fixtureLock());
        if(fixture.allocation_hook)fixture.allocation_hook(options,bytes);
        if(fixture.allocation_fail)return nullptr;
        if(fixture.allocation_fail_count) {--fixture.allocation_fail_count;return nullptr;}
        if(fixture.contiguous_limit && (options&kIOMemoryPhysicallyContiguous) && bytes>fixture.contiguous_limit)return nullptr;
        auto *d=new IOBufferMemoryDescriptor;
        d->bytes=bytes;d->mask=mask;d->physical_base=fixture.next_physical;d->contiguous=options&kIOMemoryPhysicallyContiguous;
        if(fixture.mode==ScatterUnlessContiguous && d->contiguous && mask) {
            // The low set bit of the physical mask requests the start alignment.
            const uint64_t alignment=mask&-mask;
            d->physical_base=(d->physical_base+alignment-1)&~(alignment-1);
        }
        fixture.next_physical=d->physical_base+2*bytes+0x10000;
        const size_t stored=fixture.sparse_pageable && (options&kIOMemoryPageable)?4096:bytes+4096;
        if(posix_memalign(&d->raw,4096,stored))std::abort();
        std::memset(d->raw,0xa5,stored);++fixture.created;fixture.live.push_back(d);return d;
    }
    IOBufferMemoryDescriptor()=default;
    virtual ~IOBufferMemoryDescriptor()=default;
    /* Kernel pages shared with clients. A descriptor whose init failed is still released by its maker. */
    bool initWithPhysicalMask(void *task,unsigned options,uint64_t capacity,uint64_t alignment,uint64_t physical_mask) {
        if(task!=kernel_task || !(options&kIOMemoryKernelUserShared) || !alignment || !capacity || capacity%alignment || physical_mask)std::abort();
        std::lock_guard<std::recursive_mutex> guard(fixtureLock());
        ++fixture.created;fixture.live.push_back(this);
        if(fixture.allocation_fail)return false;
        bytes=capacity;direction=options&kIODirectionInOut;cache_mode=(options&kIOMapCacheMask)>>kIOMapCacheShift;
        if(posix_memalign(&raw,bytes,bytes+4096))std::abort();   /* shared memory is whole pages of this host too */
        std::memset(raw,0xa5,bytes+4096);
        return true;
    }
    unsigned cache_mode=0;   /* kIODefaultCache */
    /* What the memory entry grants (memoryReferenceProt): a direction-Out descriptor is read-only unless it names a cache mode. */
    bool entryWritable() const {return direction!=kIODirectionOut || cache_mode;}
    unsigned null_handle_stores=0;   /* each one a kernel panic on the tablet */
    /* xnu's IOGeneralMemoryDescriptor::memoryReferenceMap: a cache mode other than the default one goes to mach_make_memory_entry
     * (MAP_MEM_ONLY) with a null object handle; an entry of another mode and without write refuses it, and the cleanup of the
     * refusal stores through the handle. */
    virtual IOReturn doMap(struct _vm_map *,IOVirtualAddress *,IOOptionBits options,IOByteCount=0,IOByteCount=0) {
        const unsigned asked=(options&kIOMapCacheMask)>>kIOMapCacheShift;
        if(asked && asked!=cache_mode && !entryWritable()) {++null_handle_stores;return kIOReturnNotPermitted;}
        return kIOReturnSuccess;
    }
    static IOBufferMemoryDescriptor *inTaskWithOptions(void *task,unsigned options,size_t bytes,size_t alignment) {
        if(task || !(options&kIOMemoryPageable) || alignment!=4096)std::abort();
        auto *d=inTaskWithPhysicalMask(kernel_task,options,bytes,UINT64_C(0xFFFFFFFFFFFFF000));
        if(d) {d->vm_object=true;d->write_combined=options&kIOMapWriteCombineCache;
            if((options&kIOMemoryPurgeable) && !fixture.entries_not_purgeable)d->purgeable=kIOMemoryPurgeableNonVolatile;
            std::memset(d->raw,0,fixture.sparse_pageable?4096:bytes);}
        return d;
    }
    IOReturn setPurgeable(unsigned state,unsigned *previous) {
        if(!purgeable)return kIOReturnUnsupported;
        *previous=purgeable;
        if(state!=kIOMemoryPurgeableKeepCurrent)purgeable=state;
        if(state==kIOMemoryPurgeableEmpty)std::memset(raw,0,bytes);
        return fixture.purgeable_fail?kIOReturnIOError:kIOReturnSuccess;
    }
    static std::recursive_mutex &lock() {return fixtureLock();}
    IOReturn prepare() {
        bool fail;
        {
            std::lock_guard<std::recursive_mutex> guard(lock());
            ++fixture.prepared;fail=fixture.prepare_fail || (fixture.prepare_fail_at && ++fixture.prepare_calls==fixture.prepare_fail_at);
        }
        if(fixture.prepare_ns_per_page && vm_object) {   /* the wiring's time, busy (it is CPU work on the tablet) */
            const auto until=std::chrono::steady_clock::now()+std::chrono::nanoseconds(uint64_t(fixture.prepare_ns_per_page)*(bytes/4096));
            while(std::chrono::steady_clock::now()<until) {}
        }
        IOReturn status=fail?kIOReturnIOError:kIOReturnSuccess;
        if(!fail && fixture.prepare_hook)status=fixture.prepare_hook(bytes);
        if(!status){std::lock_guard<std::recursive_mutex> guard(lock());memref=true;}
        return status;
    }
    /* UniXNU-piano (2026-12-08, memory policy A1): xnu's rules (IOMemoryDescriptor.cpp setOwnership, vm_memory_entry.c
     * mach_memory_entry_ownership): no memory reference before prepare() answers Unsupported; then only a named entry that is fully
     * owned (created purgeable) is charged; anything else, a kernel-wired buffer's entry included, is KERN_INVALID_ARGUMENT. Every
     * call is recorded. A purgeable entry keeps its state (nonvolatile/volatile/empty) and the owner set here. */
    IOReturn setOwnership(task_t task,int tag,IOOptionBits flags) {
        std::lock_guard<std::recursive_mutex> guard(lock());
        IOReturn status=kKernInvalidArgument;
        if(!memref)status=kIOReturnUnsupported;
        else if(vm_object && purgeable)status=kIOReturnSuccess;
        if(status==kIOReturnSuccess)owner=task;
        fixture.ownership.push_back({this,task,tag,flags,status});
        return status;
    }
    IOReturn complete() {std::lock_guard<std::recursive_mutex> guard(lock());++fixture.completed;return fixture.complete_fail?kIOReturnIOError:kIOReturnSuccess;}
    void release() {
        std::lock_guard<std::recursive_mutex> guard(lock());
        if(--references)return;
        if(fixture.release_hook)fixture.release_hook();
        ++fixture.released;auto at=std::find(fixture.live.begin(),fixture.live.end(),this);
        if(at==fixture.live.end())std::abort();fixture.live.erase(at);if(!host_view)std::free(raw);delete this;
    }
    void *getBytesNoCopy() {return vm_object || fixture.null_mapping?nullptr:static_cast<char *>(raw)+(fixture.unaligned_mapping?8:0);}
    size_t getLength() {return bytes+(fixture.wrong_length?4096:0);}
    uint64_t getPhysicalSegment(size_t offset,size_t *length,unsigned options) {
        if((offset&4095) || offset>=bytes || options!=kIOMemoryMapperNone)std::abort();
        {std::lock_guard<std::recursive_mutex> guard(fixtureLock());++fixture.segment_calls;}
        *length=bytes-offset;
        uint64_t base=physical_base,physical=base+offset;
        if(fixture.mode==Scattered || (fixture.mode==ScatterUnlessContiguous && !contiguous)) {
            physical=base+2*offset;
            if(fixture.mode==ScatterUnlessContiguous)*length=4096;
        }
        if(fixture.mode==Paired)physical=base+offset+((offset/8192)*4096);
        if(offset==4096) {
            if(fixture.mode==ZeroPhysical)physical=0;
            if(fixture.mode==UnalignedPhysical)++physical;
            if(fixture.mode==ShortSegment)*length=4095;
            if(fixture.mode==HighPhysical)physical=(mask|4095)+1;
        }
        return physical;
    }
};
/* UniXNU-piano (GPU-PAGED P1b): the CPU view of a BO made of several named entries: it holds a reference on each part, its length is
 * theirs end to end. */
class IOMultiMemoryDescriptor {
public:
    std::vector<IOBufferMemoryDescriptor *> parts;
    unsigned references=1;
    static IOMultiMemoryDescriptor *withBuffers(IOBufferMemoryDescriptor **list,unsigned count) {
        std::lock_guard<std::recursive_mutex> guard(fixtureLock());
        if(fixture.allocation_fail || !list || !count)return nullptr;
        auto *m=new IOMultiMemoryDescriptor;
        for(unsigned i=0;i<count;++i) {list[i]->retain();m->parts.push_back(list[i]);}
        ++fixture.multi_created;++fixture.multi_live;return m;
    }
    void retain() {++references;}
    size_t getLength() const {size_t n=0;for(auto *d:parts)n+=d->bytes;return n;}
    // The host service hands its client one pointer. Model the contiguous virtual view
    // by moving storage once at first map, leaving each part's modeled PA unchanged.
    void *mapWiredParts() const {
        std::lock_guard<std::recursive_mutex> guard(fixtureLock());
        if(parts.empty() || parts.front()->vm_object)return nullptr;
        if(parts.size()==1 || parts.front()->host_view)return parts.front()->raw;
        void *base=nullptr;
        if(posix_memalign(&base,4096,getLength()))return nullptr;
        std::shared_ptr<void> storage(base,std::free);
        auto *next=static_cast<unsigned char *>(base);
        for(auto *d:parts) {
            std::memcpy(next,d->raw,d->bytes);
            std::free(d->raw);
            d->host_view=storage;d->raw=next;next+=d->bytes;
        }
        return base;
    }
    void release() {
        std::lock_guard<std::recursive_mutex> guard(fixtureLock());
        if(--references)return;
        for(auto *d:parts)d->release();
        --fixture.multi_live;delete this;
    }
};
/* A user range pinned with withAddressRange/prepare: pages at a fixed physical stride (every other page), so imports are scattered. */
class IOMemoryDescriptor {
    task_t task_=nullptr;
    unsigned wires_=0,references_=1;
    bool tracksTaskRange() const {return task_==fixture.task_range.task && address==fixture.task_range.address;}
public:
    uint64_t address=0,bytes=0,physical_base=0;unsigned options=0;
    static IOMemoryDescriptor *withAddressRange(uint64_t address,uint64_t bytes,unsigned options,task_t task) {
        if(!task || task==kernel_task || !(options&kIOMemoryMapperNone))std::abort();
        if(fixture.allocation_fail)return nullptr;
        if((options&kIOMemoryPersistent) && fixture.persistent_import_fail_direction &&
            (options&kIODirectionInOut)==fixture.persistent_import_fail_direction)
            return nullptr;
        auto *d=new IOMemoryDescriptor;d->task_=task;d->options=options;d->address=address;d->bytes=bytes;
        d->physical_base=d->tracksTaskRange()?fixture.task_range.physical:fixture.next_physical;
        fixture.next_physical+=2*bytes+0x10000;
        fixture.import_descriptors.push_back(d);++fixture.imported;++fixture.imports_live;return d;
    }
    void retain() {++references_;}
    unsigned wires() const {return wires_;}
    unsigned references() const {return references_;}
    /* direction: in place of the descriptor's own. */
    IOReturn prepare(IODirection direction=0) {
        ++fixture.prepared;
        if(fixture.write_protected_imports && ((direction?direction:options)&1))return 2;
        if(fixture.prepare_fail)return kIOReturnIOError;
        // A new wire resolves the current task mapping unless a named entry already holds the backing.
        if(!wires_ && !(options&kIOMemoryPersistent) && tracksTaskRange()) {
            if(!fixture.task_range.physical)return kIOReturnIOError;
            physical_base=fixture.task_range.physical;
        }
        ++wires_;
        return kIOReturnSuccess;
    }
    IOReturn complete() {
        ++fixture.completed;
        if(fixture.complete_fail)return kIOReturnIOError;
        if(wires_)--wires_;
        return kIOReturnSuccess;
    }
    void release() {
        if(--references_)return;
        const auto at=std::find(fixture.import_descriptors.begin(),fixture.import_descriptors.end(),this);
        if(at==fixture.import_descriptors.end())std::abort();
        fixture.import_descriptors.erase(at);--fixture.imports_live;delete this;
    }
    uint64_t getLength() {return bytes;}
    uint64_t getPhysicalSegment(size_t offset,size_t *length,unsigned options) {
        if((offset&4095) || offset>=bytes || options!=kIOMemoryMapperNone)std::abort();
        ++fixture.segment_calls;*length=4096;
        return physical_base+2*offset+(fixture.wrong_import_page && offset==fixture.wrong_import_page*4096?UINT64_C(1)<<32:0);
    }
};
#endif
