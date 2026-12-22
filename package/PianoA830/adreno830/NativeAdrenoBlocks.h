/* SPDX-License-Identifier: MIT */
#ifndef NATIVE_ADRENO_BLOCKS_H
#define NATIVE_ADRENO_BLOCKS_H
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <IOKit/IOLib.h>
#include "NativeAdrenoMemory.h"   /* NativeAdrenoNewMeta */
#include "NativeAdrenoTableBudget.h"
/* UniXNU-piano (2026-12-23, W-091): a table that grows on demand. prepare() allocates only the directory, one pointer per block up to
 * the limit; reach() adds zeroed blocks of PerBlock elements. An element never moves and a block is never given back before release(),
 * so a reference stays good while the table grows. The owner serialises prepare(), reach() and release(); reached() and the elements
 * below it may be read without the owner's lock. Data: the elements come from the GPU's metadata heap (NativeAdrenoNewMeta); without it
 * from the kernel's ordinary one, for elements that hold kernel object pointers. T must be fine as zero bytes and need no destructor.
 * With a budget (chargeTo, before prepare) the directory and every block are charged to it before they are allocated, and given back
 * by release(); overBudget() tells a refusal of the budget from a lack of memory (W-091 review P1). */
template<class T,uint32_t PerBlock,bool Data=true> class NativeAdrenoBlocks {
    static_assert(PerBlock && !(PerBlock&(PerBlock-1)),"a power of two");
    static_assert(__is_trivially_destructible(T),"release() runs no destructor");
    T **blocks_=nullptr;
    uint32_t directory_=0,reached_=0;   /* blocks the directory has room for; elements that exist */
    NativeAdrenoTableBudget *budget_=nullptr;
    bool over_budget_=false;   /* the last prepare() or reach() was refused by the budget */
    bool charge(uint64_t bytes) {if(!budget_ || budget_->charge(bytes))return true;over_budget_=true;return false;}
    void give(uint64_t bytes) {if(budget_)budget_->give(bytes);}
    static T *newBlock()
    {
        if constexpr(!Data)return static_cast<T *>(IOMallocZero(sizeof(T)*PerBlock));
        else {
            T *block=NativeAdrenoNewMeta(T,PerBlock);
            if(block)memset(static_cast<void *>(block),0,sizeof(T)*PerBlock);
            return block;
        }
    }
    static void deleteBlock(T *block)
    {
        if constexpr(!Data)IOFree(block,sizeof(T)*PerBlock);
        else NativeAdrenoDeleteMeta(block,T,PerBlock);
    }
public:
    NativeAdrenoBlocks()=default;
    NativeAdrenoBlocks(const NativeAdrenoBlocks &)=delete;
    NativeAdrenoBlocks &operator=(const NativeAdrenoBlocks &)=delete;
    /* Only while not prepared. */
    bool chargeTo(NativeAdrenoTableBudget *budget) {if(blocks_)return false;budget_=budget;return true;}
    bool overBudget() const {return over_budget_;}
    bool prepare(uint32_t limit)
    {
        over_budget_=false;
        if(blocks_ || !limit || limit>UINT32_MAX-PerBlock)return false;
        const uint32_t blocks=(limit+PerBlock-1)/PerBlock;
        if(!charge(sizeof(T *)*blocks))return false;
        blocks_=static_cast<T **>(IOMallocZero(sizeof(T *)*blocks));
        if(!blocks_) {give(sizeof(T *)*blocks);return false;}
        directory_=blocks;
        return true;
    }
    /* The first count elements exist. False past the limit or without memory; what exists stays. */
    bool reach(uint32_t count)
    {
        over_budget_=false;
        while(reached_<count) {
            const uint32_t at=reached_/PerBlock;
            if(at>=directory_)return false;
            if(!charge(sizeof(T)*PerBlock))return false;
            T *block=newBlock();
            if(!block) {give(sizeof(T)*PerBlock);return false;}
            blocks_[at]=block;
            __atomic_store_n(&reached_,reached_+PerBlock,__ATOMIC_RELEASE);
        }
        return true;
    }
    bool prepared() const {return blocks_!=nullptr;}
    uint32_t reached() const {return __atomic_load_n(&reached_,__ATOMIC_ACQUIRE);}
    T &operator[](size_t index) const {return blocks_[index/PerBlock][index%PerBlock];}
    size_t bytes() const {return sizeof(T *)*directory_+sizeof(T)*size_t(reached());}
    void release()
    {
        give(bytes());
        for(uint32_t i=0;i<reached_/PerBlock;++i)deleteBlock(blocks_[i]);
        if(blocks_)IOFree(blocks_,sizeof(T *)*directory_);
        blocks_=nullptr;directory_=reached_=0;
    }
};
#endif
