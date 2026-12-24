/* SPDX-License-Identifier: MIT */
#ifndef A830_PERFCTR_H
#define A830_PERFCTR_H
#include <IOKit/IOTypes.h>
#include <stddef.h>
#include <stdint.h>
#include "A830PerfctrTable.h"

/* Client performance counters (NativeAdrenoMethodPerfCounters; KGSL adreno_perfcounter_get/put and gen8_perfcounter_update,
 * the reference). The counter selects are CP_PROTECT "no access" for command streams, so a client names (group, countable)
 * pairs and the kernel programs the selects with its own MMIO; the client reads the counters (read-only for its command
 * stream) with CP_REG_TO_MEM at the offsets returned.
 *
 * This class is the bookkeeping only (no MMIO, no lock: the caller serializes every call):
 *  - the allowlist is A830PerfctrTable.h: a group outside it, a counter outside [first, count) and a countable at or above
 *    the group's bound are refused, and nothing a client sends is ever used as a register offset;
 *  - KGSL's sharing: a request for a countable already counting in the group shares that counter, otherwise the first free
 *    counter of the group is taken; references are counted per owner (one connection) and per counter;
 *  - a call is all-or-nothing: on any refusal nothing changes and the per-entry status says which entry and why;
 *  - release(owner) drops everything an owner holds (connection close, client death);
 *  - the programming image: KGSL's power-up list triplets {pipe << 12, register, value} for every counting select and its
 *    dependency (slice) registers, then RBBM_PERFCTR_CNTL = 1 and RBBM_SLICE_PERFCTR_CNTL = 1 last (gen8_perfcounter_update). */
struct A830PerfctrRequest {uint16_t group,countable;};
struct A830PerfctrResult {uint16_t lo,hi;uint8_t status,counter;};
enum : uint8_t {
    A830PerfctrOk=0,
    A830PerfctrBadGroup=1,       /* group id outside the table */
    A830PerfctrNotAllowed=2,     /* a group of the table the kernel never programs for a client (RBBM, BV_VPC, BV_TSE) */
    A830PerfctrBadCountable=3,   /* countable at or above the group's bound */
    A830PerfctrGroupFull=4,      /* every allowed counter of the group counts another countable (KGSL -EBUSY) */
    A830PerfctrNotHeld=5,        /* put of a (group, countable) this owner does not hold */
    A830PerfctrOwnersFull=6,     /* MaxOwners connections already hold counters */
    A830PerfctrActiveFull=7,     /* MaxActive counters already count (bounds the power-up list) */
    A830PerfctrSkipped=8,        /* not looked at: an earlier entry was refused */
    A830PerfctrRefsFull=9,       /* this owner already holds 65,535 references to the counter (a 16-bit count per owner) */
};
class A830Perfctr final {
public:
    enum : uint32_t {
        MaxRequests=16,   /* entries per call (the ABI record's array) */
        MaxOwners=8,      /* connections holding counters at the same time */
        MaxActive=64,     /* counting counters: at most 64 selects + 44 dependency + 2 control triplets in the power-up list */
        MaxTriplets=MaxActive*3+2,
    };
    /* Reserve n requests for owner (nonzero). result[i] receives the counter's lo/hi offsets and status. activated (may be
     * null, room for MaxRequests) receives the global counter indices that started counting (their selects must be written),
     * *activated_count their number. kIOReturnBadArgument (n, owner), kIOReturnNotPermitted (allowlist/bounds refusal),
     * kIOReturnBusy (group, owner table or active limit full). */
    IOReturn get(uint64_t owner,const A830PerfctrRequest *requests,uint32_t n,A830PerfctrResult *result,
                 uint16_t *activated=nullptr,uint32_t *activated_count=nullptr);
    /* Drop one reference per request; kIOReturnNotFound when one is not held (nothing changes). No register is written (KGSL
     * gen8_perfcounter_remove only removes the list entries; the select keeps its last countable). */
    IOReturn put(uint64_t owner,const A830PerfctrRequest *requests,uint32_t n,A830PerfctrResult *result);
    /* Everything owner holds; returns the number of references dropped. */
    uint32_t release(uint64_t owner);
    /* The power-up list tail / the full programming image: triplets for every counting counter in table order, then the two
     * control triplets; none at all when nothing counts. out holds room for MaxTriplets * 3 words. Returns the triplet count. */
    uint32_t image(uint32_t *out) const;
    /* The writes for the given counters (from get's activated list) followed by the two control triplets. */
    uint32_t writesFor(const uint16_t *counters,uint32_t n,uint32_t *out) const;
    uint32_t active() const {return active_;}
    uint32_t owners() const;
    uint32_t generation() const {return generation_;}   /* changes whenever the image changes */
    uint32_t refusals() const {return refusals_;}
    /* "groups=CP:2,SP:3 active=5 owners=1 refs=7 gen=4 refused=0": the counting counters per group. Returns the length. */
    size_t describe(char *out,size_t bytes) const;
private:
    enum : uint32_t {Counters=A830_PERFCTR_COUNTERS};
    struct Owner {uint64_t id;uint16_t refs[Counters];uint32_t total;};
    /* All zero at load (a global of the device; no constructor runs before the first use). */
    uint16_t countable_[Counters]={};   /* valid while refs_ > 0 */
    uint32_t refs_[Counters]={};
    Owner owner_[MaxOwners]={};
    uint32_t active_=0,generation_=0,refusals_=0;
    Owner *find(uint64_t id);
    uint8_t check(const A830PerfctrRequest &) const;
    static uint32_t group(uint32_t counter);
    uint32_t emit(uint32_t counter,uint32_t *out) const;
};
#endif
