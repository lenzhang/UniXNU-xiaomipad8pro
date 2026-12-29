/* SPDX-License-Identifier: MIT */
/* Sparse objects: a mapping whose pages are given one by one. The mechanism (addresses that all translate to one page the SMMU drops
 * writes to, break before make, memory kept while a page of it is bound) is onepluspad-2pro-macos 4df2e7c0 (yzddmr6),
 * drivers/soc/gpu/Sm8750Gpu/core/GpuResidency.cpp, written again for this driver's paged VM. The end of NativeAdrenoVm.cpp.
 * An object's spans stay the truth about its leaves, so the audit, the alias index and the unmap need to know nothing of this. */
namespace {
/* The pages of a sparse object from its page `first` on, one run each: they never carry the contiguous hint, so any of them can change alone. */
struct SparseRun {const NativeAdrenoPhysicalSpan *first;};
int sparseRun(void *cookie,uint64_t offset,uint64_t *physical,uint64_t *bytes)
{
    *physical=static_cast<const SparseRun *>(cookie)->first[offset/4096].physical;*bytes=4096;
    return 0;
}
}
IOReturn NativeAdrenoVm::sparsePage(uint64_t *physical)
{
    if(!sparse())return kIOReturnUnsupported;
    if(!__atomic_load_n(&discarding_,__ATOMIC_ACQUIRE)) {   /* twice does no harm */
        if(const IOReturn status=power_.discard(pg_->null_page))return status;
        __atomic_store_n(&discarding_,true,__ATOMIC_RELEASE);
    }
    *physical=pg_->null_page;
    return kIOReturnSuccess;
}
/* The address of a memory object's page; at: a span to look from, for ascending pages. */
static uint64_t pageOf(const NativeAdrenoMemory &memory,uint64_t page,size_t &at)
{
    const uint64_t offset=page*4096;
    while(memory.spans()[at].offset+memory.spans()[at].bytes<=offset)++at;
    return memory.spans()[at].physical+(offset-memory.spans()[at].offset);
}
/* Whether these ranges can be bound; their pages and the end of the last. */
IOReturn __attribute__((noinline)) NativeAdrenoVm::bindable(const Mapping &record,const NativeAdrenoMemory *source,
    const NativeAdrenoAbiBindRange *ranges,size_t count,uint64_t *total,uint64_t *end) const
{
    *total=*end=0;
    for(size_t i=0;i<count;++i) {
        const auto &r=ranges[i];
        if(r.reserved || !r.pages || r.page<*end || uint64_t(r.page)+r.pages>record.memory->spanCount() ||
            (source?(uint64_t(r.memory_page)+r.pages)*4096>source->bytes():r.memory_page!=0))return kIOReturnBadArgument;
        *end=uint64_t(r.page)+r.pages;*total+=r.pages;
    }
    if(!source)return kIOReturnSuccess;
    /* One set of attributes for a page, wherever it is mapped. */
    unsigned writeback=0,shareability=0;
    attributes(*source,record.permissions,record.writeback,record.shareability,&writeback,&shareability);
    if(writeback!=record.writeback || shareability!=record.shareability)return kIOReturnBadArgument;
    const unsigned cls=aliasClass(record.permissions,record.writeback,record.shareability);
    for(size_t i=0;i<count;++i) {
        size_t at=0;
        for(uint64_t page=0;page<ranges[i].pages;++page)
            if(!pg_->aliases.compatiblePage(pageOf(*source,ranges[i].memory_page+page,at)>>12,cls))return kIOReturnBadArgument;
    }
    return kIOReturnSuccess;
}
/* The references of the pages about to be bound: all, or none. */
IOReturn NativeAdrenoVm::holdSource(NativeAdrenoMemory *source,uint64_t pages)
{
    if(!source)return kIOReturnSuccess;
    RECORDS_LOCKED;
    if(source->displayLease().held())return kIOReturnBusy;
    if(source->deviceReferences()+pages>=UINT32_MAX)return kIOReturnNoResources;
    for(uint64_t i=0;i<pages;++i)if(const IOReturn status=source->holdForDevice())return status;   /* at the first page, or never */
    return kIOReturnSuccess;
}
/* Between the old leaves and the new ones: the object's pages, the alias index, and the references of what it had. */
void __attribute__((noinline)) NativeAdrenoVm::rebind(const Mapping &record,NativeAdrenoMemory *source,const NativeAdrenoAbiBindRange *ranges,
    size_t count)
{
    NativeAdrenoMemory &sparse=*record.memory;
    const uint32_t slot=uint32_t(&record-mappings_);
    const unsigned cls=aliasClass(record.permissions,record.writeback,record.shareability);
    RECORDS_LOCKED;
    for(size_t i=0;i<count;++i) {
        size_t at=0;
        for(uint64_t n=0;n<ranges[i].pages;++n) {
            const size_t page=size_t(ranges[i].page+n);
            const uint64_t physical=source?pageOf(*source,ranges[i].memory_page+n,at):pg_->null_page;
            pg_->aliases.changePage(sparse.spans()[page].physical>>12,slot,0,false);
            if(NativeAdrenoMemory *const old=sparse.sourceOf(page))(void)old->retireAfterQuiescence();
            sparse.setPage(page,physical,source);
            pg_->aliases.changePage(physical>>12,slot,cls,true);
        }
    }
}
/* The leaves of the ranges, cleared or written from the object's pages. The tables stay. */
ArmSmmu4KStatus __attribute__((noinline)) NativeAdrenoVm::sparseLeaves(const Mapping &record,const NativeAdrenoAbiBindRange *ranges,
    size_t count,bool valid)
{
    const ArmSmmu4KPagedAttrs attrs={record.permissions,record.writeback,record.shareability};
    ArmSmmu4KStatus status=ArmSmmu4KSuccess;
    for(size_t i=0;i<count && !status;++i) {
        const uint64_t iova=record.iova+uint64_t(ranges[i].page)*4096,bytes=uint64_t(ranges[i].pages)*4096;
        SparseRun cookie={record.memory->spans()+ranges[i].page};
        const ArmSmmu4KPagedRuns runs={&cookie,sparseRun};
        ArmSmmu4KPagedReservation none{};
        ArmSmmu4KPagedPlan plan;
        status=valid?ArmSmmu4KPagedMap(&pg_->space,&none,iova,bytes,&runs,&attrs,&plan):
            ArmSmmu4KPagedUnmap(&pg_->space,iova,bytes,&attrs,nullptr,0,&plan);
    }
    return status;
}
IOReturn NativeAdrenoVm::bindPages(uint64_t handle,NativeAdrenoMemory *source,const NativeAdrenoAbiBindRange *ranges,size_t count)
{
    if(!sparse())return kIOReturnUnsupported;
    if(!ranges || !count || (source && (!source->backed() || source->sparse() || source->imported() || source->scanout())))
        return kIOReturnBadArgument;
    if(source && !aliasRoom(*source))return kIOReturnNoMemory;
    VM_LOCKED;
    if(poisoned_)return kIOReturnNotReady;
    Mapping *record=nullptr;
    {RECORDS_LOCKED;record=find(handle);}
    if(!record || !record->memory->sparse())return kIOReturnBadArgument;
    uint64_t total=0,end=0;
    if(const IOReturn status=bindable(*record,source,ranges,count,&total,&end))return status;
    /* As in unmap, exclude new holds in the same critical section that
     * checks retirement. Never keep the records lock over the table work. */
    {
        RECORDS_LOCKED;
        if(record->jobs || !completed(record->last_use))return kIOReturnBusy;
        record->unmapping=true;
    }
    struct Sync {
        NativeAdrenoVm &vm;Mapping &record;TlbSync kind;
        ~Sync() {
            vm.tlbEnd(kind);
            vm.lockRecords();
            record.unmapping=false;
            vm.unlockRecords();
        }
    } sync{*this,*record,tlbBegin()};
    if(sync.kind==TlbSync::Refused)return kIOReturnBusy;
    if(const IOReturn status=holdSource(source,total))return status;
    /* What the CPU wrote reaches memory before the GPU can see it, as in a map. */
    if(source && !coherentMapping(record->writeback))for(size_t i=0;i<count;++i)
        if(source->publishForDevice(size_t(ranges[i].memory_page)*4096,size_t(ranges[i].pages)*4096,record->permissions&ArmSmmu4KWrite,
            distrust_write_combined_))return fail(ArmSmmu4KIoError);
    /* Break: every leaf, then their translations. Only then may the memory they had go, and new leaves come. */
    if(const auto status=sparseLeaves(*record,ranges,count,false))return fail(status);
    if(sync.kind==TlbSync::Now) {
        ArmSmmu4KProgramResult synced;
        const uint64_t first=ranges[0].page;
        const ArmSmmu4KRange all={record->iova+first*4096,0,(end-first)*4096,record->permissions,record->writeback,record->shareability};
        if(const auto status=end-first<=ArmSmmu4KTlbPageLimit?
            ArmSmmu4KSyncContextTlbPages(&io_,context_offset_,context_->asid,&all,1,budget_,&synced):
            ArmSmmu4KSyncContextTlb(&io_,context_offset_,context_->asid,0,budget_,&synced))return fail(status);
    } else ++pg_->stats.deferred;
    rebind(*record,source,ranges,count);
    if(const auto status=sparseLeaves(*record,ranges,count,true))return fail(status);
    return kIOReturnSuccess;
}
/* The end of an unmap: nothing translates to the pages any more, so the memory they belong to may go. */
void NativeAdrenoVm::unbindAll(NativeAdrenoMemory &sparse)
{
    RECORDS_LOCKED;
    for(size_t page=0;page<sparse.spanCount();++page)
        if(NativeAdrenoMemory *const source=sparse.sourceOf(page)) {
            (void)source->retireAfterQuiescence();
            sparse.setPage(page,pg_->null_page,nullptr);
        }
}
