/* SPDX-License-Identifier: MIT */
#ifndef A830_COMPUTE_HOLD_H
#define A830_COMPUTE_HOLD_H
#include <IOKit/IOTypes.h>
#include <stddef.h>
#include <stdint.h>
#ifdef KERNEL
#include <libkern/libkern.h>
#else
#include <stdio.h>
#endif

/* GPU compute hold (W-396, NativeAdrenoMethodComputeHold; docs/drivers/gpu.md "GPU compute hold").
 *
 * Why. A program that computes on the GPU in bursts (an inference engine: a few hundred microseconds to a few milliseconds of work,
 * then a gap of up to tens of milliseconds) is no load the governor or the idle states see: its windows are mostly idle, so the
 * clock stays at the floor, GX collapses 300 us after each burst (IFPC) and the full slumber takes the GPU down after its quiet time.
 * Measured on the tablet, the same 64 MiB job: 33.9 GB/s back to back, 26.9 after 1 ms of idle, 18.2 after 5 ms, 9.6 after 30 ms,
 * 2.7 after 200 ms.
 *
 * What. A connection takes a lease: a GMU level as a floor, for at most A830ComputeHoldMaxMs, renewed by the next call. While any
 * lease is live and the system is not going to sleep (A830PowerState::computeHoldLevel):
 *   - the DCVS's level is at least the highest lease's (A830Dcvs::wanted), under every ceiling as a boost is;
 *   - the service thread enters no slumber, the active-idle vote stays away and the host's idle votes stay up;
 *   - with IFPC the power state keeps one OOB_GPU reference, so GX stays up between the bursts.
 * A lease ends when its time is over, when its connection gives it back (a zero request) or closes, and it is not in force while the
 * system sleeps: a suspend takes the OOB_GPU reference back before the slumber's S2 and never waits for a lease.
 *
 * This table is the leases alone. Writers (set, release) are serialized by the caller, A830PowerState under its mutex; level() and
 * has() are lock-free for any thread: a lease is one word, its end in milliseconds above its level, so a reader sees each lease
 * whole. A slot belongs to its owner until the owner gives it back or its lease is over, then to whoever asks next: a connection
 * that died without a release costs nothing after its lease ended. */
enum : uint32_t {A830ComputeHoldLeases=16,A830ComputeHoldMaxMs=10000};

class A830ComputeHold {
public:
    void reset()
    {
        for(uint32_t i=0;i<A830ComputeHoldLeases;++i) {
            __atomic_store_n(&word_[i],0ull,__ATOMIC_RELEASE);
            __atomic_store_n(&owner_[i],0ull,__ATOMIC_RELEASE);
        }
    }
    /* The owner's lease is `level` (1..255) until untilNs, in place of the one it had. False: every slot holds another owner's live
     * lease, nothing changed. */
    bool set(uint64_t owner,uint8_t level,uint64_t untilNs,uint64_t now)
    {
        uint32_t slot=A830ComputeHoldLeases;
        for(uint32_t i=0;i<A830ComputeHoldLeases;++i) {
            if(owner_[i]==owner) {slot=i;break;}
            if(slot==A830ComputeHoldLeases && !live(__atomic_load_n(&word_[i],__ATOMIC_RELAXED),now))slot=i;
        }
        if(slot==A830ComputeHoldLeases)return false;
        __atomic_store_n(&owner_[slot],owner,__ATOMIC_RELEASE);
        /* The end rounded up to a whole millisecond: never shorter than asked. */
        __atomic_store_n(&word_[slot],(((untilNs+NsPerMs-1)/NsPerMs)<<8)|level,__ATOMIC_RELEASE);
        return true;
    }
    /* True when the owner had a slot (its lease may have been over already). */
    bool release(uint64_t owner)
    {
        for(uint32_t i=0;i<A830ComputeHoldLeases;++i) {
            if(owner_[i]!=owner)continue;
            __atomic_store_n(&word_[i],0ull,__ATOMIC_RELEASE);
            __atomic_store_n(&owner_[i],0ull,__ATOMIC_RELEASE);
            return true;
        }
        return false;
    }
    /* Whether the owner has a slot: a look without the writers' serialization, for a release that then need not take it (every
     * connection's close asks). A set of the same owner that races it is the caller's to order. */
    bool has(uint64_t owner) const
    {
        for(uint32_t i=0;i<A830ComputeHoldLeases;++i)
            if(__atomic_load_n(&owner_[i],__ATOMIC_ACQUIRE)==owner)return true;
        return false;
    }
    /* The highest level of the leases live at `now`, 0 without one. *next: when the first of them ends (the answer may change then);
     * *last: when the last one does; *leases: how many. All 0 without one. */
    uint8_t level(uint64_t now,uint64_t *next=nullptr,uint64_t *last=nullptr,uint32_t *leases=nullptr) const
    {
        uint8_t highest=0;
        uint64_t first=0,latest=0;
        uint32_t count=0;
        for(uint32_t i=0;i<A830ComputeHoldLeases;++i) {
            const uint64_t word=__atomic_load_n(&word_[i],__ATOMIC_ACQUIRE);
            if(!live(word,now))continue;
            const uint64_t end=(word>>8)*NsPerMs;
            if(uint8_t(word)>highest)highest=uint8_t(word);
            if(!first || end<first)first=end;
            if(end>latest)latest=end;
            ++count;
        }
        if(next)*next=first;
        if(last)*last=latest;
        if(leases)*leases=count;
        return highest;
    }

private:
    static constexpr uint64_t NsPerMs=1000000;
    static bool live(uint64_t word,uint64_t now) {return (word>>8)*NsPerMs>now;}
    uint64_t owner_[A830ComputeHoldLeases]={};   /* written under the caller's serialization */
    uint64_t word_[A830ComputeHoldLeases]={};    /* end in ms << 8 | level; 0: none */
};

/* machdep.piano_gpu_compute_hold (adreno830_compute_hold_state): what is live now and what happened since the boot. */
struct A830ComputeHoldState {
    uint32_t leases,level,mhz,remainingMs;   /* live now: connections, the highest floor, the time until the last lease ends */
    uint32_t inForce,oob;                    /* a live lease applies (0 while the system sleeps); the OOB_GPU reference is held */
    uint32_t sets,releases,refused;          /* leases taken or renewed, given back, refused for a full table */
    uint32_t wakes,oobTakes,oobFailures;     /* slumbers a new lease ended; OOB_GPU references taken, and refused by the GMU */
};
enum : size_t {A830ComputeHoldLineBytes=256};
/* One line, the fields in this order. status: adreno830_compute_hold_state's (-1 before the DCVS runs: every field 0). Returns the
 * characters written (as snprintf: what would have been written), or a negative value on an encoding error. */
inline int A830ComputeHoldLine(char *line,size_t bytes,int status,const A830ComputeHoldState &s)
{
    return snprintf(line,bytes,"status %d leases %u level %u mhz %u remaining_ms %u in_force %u oob %u sets %u releases %u "
                    "refused %u wakes %u oob_takes %u oob_failures %u\n",status,s.leases,s.level,s.mhz,s.remainingMs,s.inForce,s.oob,
                    s.sets,s.releases,s.refused,s.wakes,s.oobTakes,s.oobFailures);
}

extern "C" {
/* NativeAdrenoMethodComputeHold for the connection `owner` (nonzero), in A830Dcvs.cpp. mhz_or_level 0 or hold_ms 0: the owner's
 * lease ends now. Else 1..16 a GMU level (beyond the table: its top), above 16 a floor in MHz (the lowest level at or above it, the
 * top when none), for hold_ms from now. kIOReturnBadArgument: hold_ms above A830ComputeHoldMaxMs; kIOReturnNoResources:
 * A830ComputeHoldLeases other owners hold a lease; kIOReturnNotReady before the DCVS runs. Thread context (the power mutex). */
IOReturn adreno830_compute_hold(uint64_t owner,uint32_t mhz_or_level,uint32_t hold_ms);
/* The owner's lease ends now: its connection closed. Nothing for an owner without one, and before the DCVS runs. */
void adreno830_compute_hold_release(uint64_t owner);
/* machdep.piano_gpu_compute_hold. 0, or -1 before the DCVS runs (out zeroed). Lock-free. */
int adreno830_compute_hold_state(A830ComputeHoldState *out);
}

#endif
