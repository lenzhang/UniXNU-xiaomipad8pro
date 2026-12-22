/* SPDX-License-Identifier: MIT */
#ifndef NATIVE_ADRENO_TABLE_BUDGET_H
#define NATIVE_ADRENO_TABLE_BUDGET_H
#include <stddef.h>
#include <stdint.h>
/* UniXNU-piano (2026-12-23, W-091 review P1): the kernel memory the GPU driver wires for its own bookkeeping of connections: every
 * connection's object table, handle index and CPU view table, its core, and the registry of places with the tables that follow it.
 * All of them grow with use, and the GPU address space has room for 26213 connections, so without a bound one process could wire the
 * kernel's memory away (a connection's tables alone reach about 5 MiB). One budget covers them all: a share of the memory XNU manages,
 * derived as PianoFastrpc derives its DMA budget (pf_dma_budget_init): 1/64, so 256 MiB with 16 GiB. A table asks before it
 * allocates (charge) and gives back what it frees (give); a refusal changes nothing, and its caller answers kIOReturnNoResources.
 * Lock free: the connections grow their tables under their own locks. */
enum : uint64_t {NativeAdrenoTableShare=64};
struct NativeAdrenoTableBudget {
    uint64_t limit=0,used=0,high_water=0,refused=0;
    /* After each refusal, with the bytes asked for and the budget then (the kext's log line). Set before the first charge. */
    void (*note)(uint64_t bytes,uint64_t used,uint64_t limit)=nullptr;
    static constexpr uint64_t share(uint64_t managed) {return (managed/NativeAdrenoTableShare)&~uint64_t(4095);}
    /* Before any table charges. */
    void init(uint64_t managed) {__atomic_store_n(&limit,share(managed),__ATOMIC_RELAXED);}
    bool charge(uint64_t bytes)
    {
        const uint64_t most=__atomic_load_n(&limit,__ATOMIC_RELAXED);
        uint64_t now=__atomic_load_n(&used,__ATOMIC_RELAXED);
        do {
            if(bytes>most || now>most-bytes) {
                __atomic_fetch_add(&refused,uint64_t(1),__ATOMIC_RELAXED);
                if(note)note(bytes,now,most);
                return false;
            }
        } while(!__atomic_compare_exchange_n(&used,&now,now+bytes,true,__ATOMIC_RELAXED,__ATOMIC_RELAXED));
        const uint64_t after=now+bytes;
        for(uint64_t high=__atomic_load_n(&high_water,__ATOMIC_RELAXED);
            after>high && !__atomic_compare_exchange_n(&high_water,&high,after,true,__ATOMIC_RELAXED,__ATOMIC_RELAXED);) {}
        return true;
    }
    void give(uint64_t bytes) {__atomic_fetch_sub(&used,bytes,__ATOMIC_RELAXED);}
    uint64_t inUse() const {return __atomic_load_n(&used,__ATOMIC_RELAXED);}
    uint64_t most() const {return __atomic_load_n(&limit,__ATOMIC_RELAXED);}
    uint64_t peak() const {return __atomic_load_n(&high_water,__ATOMIC_RELAXED);}
    uint64_t refusals() const {return __atomic_load_n(&refused,__ATOMIC_RELAXED);}
};
static_assert(NativeAdrenoTableBudget::share(UINT64_C(16)<<30)==UINT64_C(256)<<20,"256 MiB of tables with 16 GiB");
#endif
