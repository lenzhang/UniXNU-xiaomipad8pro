/* SPDX-License-Identifier: MIT */
/* The rule and the figures are those of the OnePlus Pad 2 Pro port's Adreno driver (NOTICE.md, the GPU memory budget). */
#ifndef NATIVE_ADRENO_GPU_BUDGET_H
#define NATIVE_ADRENO_GPU_BUDGET_H
#include <stddef.h>
#include <stdint.h>
/* The memory all clients' buffers and imports hold wired, against one limit. The GPU's pages cannot be paged out, so without a limit the
 * apps together wire what XNU needs, and what fails then is whoever asks next: the kernel, or WindowServer, whose failed import ends the
 * session. The limit is 75 % of the memory XNU manages, at least 2 GiB below it; the last ReserveBytes of it go to the render server alone,
 * less what its own buffers hold already.
 * A buffer is charged before its pages are wired and given back when they are not wired any more (freed, parked). An IOSurface is charged
 * once however many connections import it (NativeAdrenoSurfaceSync.cpp). The driver's own memory and the scanout are not charged.
 * Lock free: connections charge under their own locks. */
struct NativeAdrenoGpuBudget {
    enum : uint64_t {MiB=UINT64_C(1)<<20,ReserveBytes=1536*MiB};
    enum class For : uint8_t {
        App,Render,
        RenderOwn,   /* the render server's own buffer: it uses up the reserve, and an import does not */
    };
    uint64_t limit=0,used=0,render_own=0,high_water=0,refused=0;
    static constexpr uint64_t share(uint64_t managed)
    {
        const uint64_t have=managed/MiB,most=have*3/4,spare=have>2048?have-2048:0;
        const uint64_t mib=(most<spare?most:spare)/256*256;
        return (mib<4096?4096:mib)*MiB;
    }
    /* Before any charge. */
    void init(uint64_t managed) {__atomic_store_n(&limit,share(managed),__ATOMIC_RELAXED);}
    /* What the render server has yet to take of its reserve. */
    uint64_t kept() const
    {
        const uint64_t own=__atomic_load_n(&render_own,__ATOMIC_ACQUIRE);
        return own<ReserveBytes?ReserveBytes-own:0;
    }
    bool charge(uint64_t bytes,For who)
    {
        const uint64_t most=__atomic_load_n(&limit,__ATOMIC_RELAXED);
        uint64_t now=__atomic_load_n(&used,__ATOMIC_ACQUIRE);
        do {
            const uint64_t need=bytes+(who==For::App?kept():0);
            if(need>most || now>most-need) {__atomic_fetch_add(&refused,uint64_t(1),__ATOMIC_RELAXED);return false;}
        } while(!__atomic_compare_exchange_n(&used,&now,now+bytes,true,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE));
        took(now+bytes,bytes,who);
        return true;
    }
    /* A parked buffer's pages are wired again: its owner was promised them when it was made. */
    void restore(uint64_t bytes,For who) {took(__atomic_add_fetch(&used,bytes,__ATOMIC_ACQ_REL),bytes,who);}
    /* In the opposite order to a charge: an app that charges meanwhile sees too little room, never too much. */
    void give(uint64_t bytes,For who)
    {
        if(who==For::RenderOwn)__atomic_fetch_sub(&render_own,bytes,__ATOMIC_ACQ_REL);
        __atomic_fetch_sub(&used,bytes,__ATOMIC_ACQ_REL);
    }
    uint64_t inUse() const {return __atomic_load_n(&used,__ATOMIC_RELAXED);}
    uint64_t most() const {return __atomic_load_n(&limit,__ATOMIC_RELAXED);}
    uint64_t peak() const {return __atomic_load_n(&high_water,__ATOMIC_RELAXED);}
    uint64_t refusals() const {return __atomic_load_n(&refused,__ATOMIC_RELAXED);}
private:
    void took(uint64_t now,uint64_t bytes,For who)
    {
        if(who==For::RenderOwn)__atomic_fetch_add(&render_own,bytes,__ATOMIC_ACQ_REL);
        for(uint64_t high=__atomic_load_n(&high_water,__ATOMIC_RELAXED);
            now>high && !__atomic_compare_exchange_n(&high_water,&high,now,true,__ATOMIC_RELAXED,__ATOMIC_RELAXED);) {}
    }
};
static_assert(NativeAdrenoGpuBudget::share(UINT64_C(6)<<30)==4096*NativeAdrenoGpuBudget::MiB &&
              NativeAdrenoGpuBudget::share(UINT64_C(12)<<30)==9216*NativeAdrenoGpuBudget::MiB &&
              NativeAdrenoGpuBudget::share(UINT64_C(15144)<<20)==11264*NativeAdrenoGpuBudget::MiB &&
              NativeAdrenoGpuBudget::share(UINT64_C(16)<<30)==12288*NativeAdrenoGpuBudget::MiB,"three quarters of the memory, 2 GiB left");
#endif
