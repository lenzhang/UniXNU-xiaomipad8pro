/* SPDX-License-Identifier: MIT */
#pragma once
#include "NativeAdrenoMemory.h"

/* UniXNU-piano adaptation of yzddmr6/onepluspad-2pro-macos 980a235,
 * drivers/soc/gpu/PianoA830/adreno830/NativeAdrenoVm.{h,cpp} at e96b233.
 * A sparse radix directory covers all 36 PFN bits (48-bit output PA).
 * Unlike a single owner hint, class and multiplicity survive alias removal.
 * XOR recovers the unique mapping slot after arbitrary removal order.
 *
 * Only the grow lock's holder allocates. Publish zeroed nodes once and keep
 * them until teardown so readers holding the VM's table lock need no grow lock.
 * Only the VM table lock's holder reads or changes entries in published leaves. */
class NativeAdrenoPagedAliases final {
    // A 48-bit VA can alias a page up to 2^36 times, including repeated
    // pages within a span list. Reserve 45 bits for the count and 16 for
    // the XOR of live slots. Low bits encode WB | (shareability << 1).
    static constexpr unsigned ownerShift=48;
    static constexpr uint64_t refsMask=(UINT64_C(1)<<ownerShift)-1;
    using Entry=uint64_t;
    struct AliasBucket { Entry page[512]; };
    struct Directory { AliasBucket *buckets[512]; };
    struct Region { Directory *dirs[512]; };
    Region *regions_[512]{};
    uint64_t shared_=0;
    static_assert(sizeof(AliasBucket)==4096, "one 4 KiB leaf");

    template<class T> T *ensure(T *&link) {
        if(auto *p=__atomic_load_n(&link,__ATOMIC_ACQUIRE))return p;
        T *p=IONew(T,1);
        if(!p)return nullptr;
        memset(p,0,sizeof(T));
        __atomic_store_n(&link,p,__ATOMIC_RELEASE);
        return p;
    }
    AliasBucket *lookup(uint64_t pfn) const {
        auto *r=__atomic_load_n(&regions_[pfn>>27],__ATOMIC_ACQUIRE);
        if(!r)return nullptr;
        auto *d=__atomic_load_n(&r->dirs[(pfn>>18)&511],__ATOMIC_ACQUIRE);
        return d?__atomic_load_n(&d->buckets[(pfn>>9)&511],__ATOMIC_ACQUIRE):nullptr;
    }
public:
    // Spans have already passed the VM's output width and alignment checks.
    bool prepare(const NativeAdrenoMemory &mem) {
        for(size_t i=0;i<mem.spanCount();++i) {
            const auto &s=mem.spans()[i];
            const uint64_t end=s.physical+s.bytes;
            for(uint64_t k=s.physical>>21;k<=((end-1)>>21);++k) {
                Region *r=ensure(regions_[k>>18]);
                Directory *d=r?ensure(r->dirs[(k>>9)&511]):nullptr;
                if(!d || !ensure(d->buckets[k&511]))return false;
            }
        }
        return true;
    }
    bool ready(const NativeAdrenoMemory &mem) const {
        for(size_t i=0;i<mem.spanCount();++i) {
            const auto &s=mem.spans()[i];
            for(uint64_t k=s.physical>>21;k<=((s.physical+s.bytes-1)>>21);++k)
                if(!lookup(k<<9))return false;
        }
        return true;
    }
    // conflict: the first page another class maps.
    bool compatible(const NativeAdrenoMemory &mem,unsigned cls,uint64_t *conflict=nullptr) const {
        for(size_t i=0;i<mem.spanCount();++i) {
            const auto &s=mem.spans()[i];
            const uint64_t end=(s.physical+s.bytes)>>12;
            for(uint64_t p=s.physical>>12;p<end;++p) {
                auto *b=lookup(p);
                if(!b)continue;
                const Entry word=b->page[p&511];
                if(word && (word&7)!=cls) {
                    if(conflict)*conflict=p<<12;
                    return false;
                }
            }
        }
        return true;
    }
    bool compatiblePage(uint64_t pfn,unsigned cls) const {
        const Entry word=lookup(pfn)->page[pfn&511];   // prepared
        return !word || (word&7)==cls;
    }
    // reader: a mapping known to have the page. The other one owns it then, if there is just one.
    bool findPage(uint64_t pfn,uint32_t &owner,uint32_t reader=UINT32_MAX) const {
        if(pfn>>36)return false; // external display descriptor
        auto *b=lookup(pfn);
        if(!b)return false;
        const Entry &e=b->page[pfn&511];
        const uint64_t refs=(e&refsMask)>>3;
        owner=refs==1?uint32_t(e>>ownerShift):refs==2 && reader!=UINT32_MAX?uint32_t(e>>ownerShift)^reader:UINT32_MAX;
        return e!=0;
    }
    // Pages mapped while something else had them mapped. A page with one owner keeps it for as long as this stands still and the
    // owner's mapping lives.
    uint64_t shared() const {return shared_;}
    void changePage(uint64_t pfn,uint32_t slot,unsigned cls,bool add) {
        Entry &e=lookup(pfn)->page[pfn&511];
        shared_+=add && e;
        e^=uint64_t(slot)<<ownerShift;
        if(add)e=(e+8)|cls;
        else e=((e&refsMask)>>3)==1?0:e-8;
    }
    void change(const NativeAdrenoMemory &mem,uint32_t slot,unsigned cls,bool add) {
        for(size_t i=0;i<mem.spanCount();++i) {
            const auto &s=mem.spans()[i];
            const uint64_t end=(s.physical+s.bytes)>>12;
            for(uint64_t p=s.physical>>12;p<end;++p)changePage(p,slot,cls,add);
        }
    }
    void release() {
        for(auto *&r:regions_)if(r) {
            for(auto *&d:r->dirs)if(d) {
                for(auto *&b:d->buckets)if(b)IODelete(b,AliasBucket,1);
                IODelete(d,Directory,1);
            }
            IODelete(r,Region,1);
            r=nullptr;
        }
    }
};
