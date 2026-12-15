// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace piano::a830::order {

// Copy describes the transfer data path. Classify CP writes and CCU stores
// made by a copy under their respective producer domains.
enum class Domain : uint8_t { host, cp, uche, color, depth, copy, display };
enum class Edge : uint8_t { implicit, barrier, fence, signal, satisfiedWait, pendingWait, present };

struct Access {
    // A zero root aliases any allocation. Ranges without lo < hi are unproven.
    uint64_t root, lo, hi;
    Domain domain;
    bool write, compressed;
    uint64_t stages = 0;
    uint64_t mapping = 0;
    // Full mapping bounds. A zero epoch means the mapping identity is unknown.
    uint64_t hostLo = 0, hostHi = 0;
    uint64_t iovaLo = 0, iovaHi = 0;
    bool tileLocal = false;
    bool partialLine = false;
    // Half-open intervals touched by the access, in each address space.
    uint64_t accessHostLo = 0, accessHostHi = 0;
    uint64_t accessIovaLo = 0, accessIovaHi = 0;
};

struct Plan {
    bool order = false;
    bool cleanColor = false, cleanDepth = false, cleanUche = false;
    bool invalidateUche = false, invalidateCcu = false;
    bool waitIdle = false, waitMe = false, retire = false;
    bool invalidateCche = false, fullInvalidate = false, waitMemWrites = false;
    bool tileBarrier = false, acquire = false;
    uint64_t srcStages = 0, dstStages = 0;
    bool suspend = false, spill = false;
};

namespace detail {

struct Range {
    uint64_t lo, hi;

    constexpr bool known() const noexcept { return lo < hi; }
};

constexpr bool overlaps(Range a, Range b) noexcept
{
    return a.known() && b.known() && a.lo < b.hi && b.lo < a.hi;
}

constexpr Range lines(Range bytes) noexcept
{
    constexpr uint64_t lineBytes = 64;
    if (!bytes.known())
        return {};
    return {bytes.lo / lineBytes, (bytes.hi - 1) / lineBytes + 1};
}

constexpr bool ccu(Domain domain) noexcept
{
    return domain == Domain::color || domain == Domain::depth;
}

constexpr bool gpu(Domain domain) noexcept
{
    return domain != Domain::host && domain != Domain::display;
}

struct Aliasing {
    bool bytes = false;
    bool ccuLine = false;
};

constexpr Aliasing aliasing(Access a, Access b) noexcept
{
    if (!a.root || !b.root)
        return {.bytes = true};

    const bool sameRoot = a.root == b.root;
    const Range rootA{a.lo, a.hi}, rootB{b.lo, b.hi};
    if (sameRoot && (!rootA.known() || !rootB.known() || overlaps(rootA, rootB)))
        return {.bytes = true};

    Range hostA{a.accessHostLo, a.accessHostHi}, hostB{b.accessHostLo, b.accessHostHi};
    Range iovaA{a.accessIovaLo, a.accessIovaHi}, iovaB{b.accessIovaLo, b.accessIovaHi};
    // Distinct roots can name the same imported memory. If a touched interval
    // is unavailable, its full mapping is a conservative bound.
    if (!sameRoot) {
        if (!hostA.known())
            hostA = {a.hostLo, a.hostHi};
        if (!hostB.known())
            hostB = {b.hostLo, b.hostHi};
        if (!iovaA.known())
            iovaA = {a.iovaLo, a.iovaHi};
        if (!iovaB.known())
            iovaB = {b.iovaLo, b.iovaHi};
    }
    if (overlaps(hostA, hostB) || overlaps(iovaA, iovaB))
        return {.bytes = true};

    if (!a.write || !b.write || !ccu(a.domain) || !ccu(b.domain) ||
        (!a.partialLine && !b.partialLine))
        return {};

    // Use an absolute address for line alignment when the pair supplies one.
    if ((hostA.known() && hostB.known()) || (iovaA.known() && iovaB.known()))
        return {.ccuLine = overlaps(lines(hostA), lines(hostB)) ||
                           overlaps(lines(iovaA), lines(iovaB))};
    return {.ccuLine = sameRoot && overlaps(lines(rootA), lines(rootB))};
}

constexpr bool changesMapping(Access a, Access b, bool accessAliases) noexcept
{
    if (!gpu(a.domain))
        return false;
    const Range hostA{a.hostLo, a.hostHi}, hostB{b.hostLo, b.hostHi};
    const Range iovaA{a.iovaLo, a.iovaHi}, iovaB{b.iovaLo, b.iovaHi};
    if (a.root && b.root && a.root != b.root && !accessAliases &&
        !overlaps(hostA, hostB) && !overlaps(iovaA, iovaB))
        return false;

    if (a.mapping && b.mapping && a.mapping != b.mapping)
        return true;
    if (hostA.known() && hostB.known() && iovaA.known() && iovaB.known()) {
        // Compare both sign and displacement over the entire uint64_t space.
        return (iovaA.lo < hostA.lo) != (iovaB.lo < hostB.lo) ||
               iovaA.lo - hostA.lo != iovaB.lo - hostB.lo;
    }
    return a.root && a.root == b.root && iovaA.known() && iovaB.known() &&
           !overlaps(iovaA, iovaB);
}

} // namespace detail

// Classifies one pair from the caller's scope. The caller compares every
// pending producer and retains mapping history until a covering full invalidate
// completes. waitIdle and invalidateCche alone leave that history live.
constexpr Plan transition(Access before, Access after, Edge edge) noexcept
{
    Plan plan{};
    plan.srcStages = before.stages;
    plan.dstStages = after.stages;
    if (edge == Edge::pendingWait) {
        plan.order = plan.suspend = true;
        return plan;
    }

    const auto alias = detail::aliasing(before, after);
    const bool remap = detail::changesMapping(before, after, alias.bytes);
    const bool hazard = (alias.bytes || alias.ccuLine) && (before.write || after.write);
    if (edge == Edge::implicit && !remap && !hazard)
        return plan;

    const bool publishes = edge == Edge::signal || edge == Edge::present;
    const bool sourceInScope = hazard || remap || edge != Edge::satisfiedWait;
    const Domain consumer = publishes ? Domain::host : after.domain;
    const bool gpuProducer = detail::gpu(before.domain);
    const bool gpuConsumer = detail::gpu(consumer);
    plan.order = true;
    plan.acquire = edge == Edge::satisfiedWait;
    plan.retire = publishes || (!plan.acquire && gpuProducer && !gpuConsumer);

    // The caller sets tileLocal for accesses within the active tile scope.
    // A local dependency can use a slice fence. Exporting a dirty tile
    // requires a store before its memory-side visibility actions.
    plan.tileBarrier = before.tileLocal && after.tileLocal && !remap &&
                       !plan.acquire && gpuProducer && gpuConsumer &&
                       before.domain != Domain::cp && consumer != Domain::cp;
    if (plan.tileBarrier)
        return plan;

    const bool publishWriter = sourceInScope && before.write;
    const bool crossesDomains = before.domain != consumer;
    plan.spill = publishWriter && before.tileLocal;
    plan.cleanColor = publishWriter && before.domain == Domain::color &&
                      (crossesDomains || remap || plan.spill);
    plan.cleanDepth = publishWriter && before.domain == Domain::depth &&
                      (crossesDomains || remap || plan.spill);
    plan.cleanUche = publishWriter &&
                     (before.domain == Domain::uche || before.domain == Domain::copy) &&
                     (crossesDomains || remap || before.compressed || plan.spill);
    plan.waitMemWrites = publishWriter && before.domain == Domain::cp;

    // The full UCHE/CCHE invalidate supersedes individual invalidates for
    // those caches. CCU invalidation uses the selected bank's clean sequence.
    plan.fullInvalidate = remap;
    if (remap)
        plan.invalidateCcu = detail::ccu(before.domain) || detail::ccu(consumer);
    if ((publishWriter && crossesDomains) || plan.acquire) {
        plan.invalidateCcu |= detail::ccu(consumer);
        plan.invalidateUche = !remap && (consumer == Domain::uche || consumer == Domain::copy);
    }
    // UCHE reuse can retain L2. Emit WFI on both sides of CCHE invalidate.
    plan.invalidateCche = !remap && !plan.invalidateUche && publishWriter &&
                          before.domain == Domain::uche && consumer == Domain::uche;
    plan.waitIdle = (sourceInScope && gpuProducer) || plan.invalidateUche || plan.invalidateCcu;
    // A830 indirect parameter fetch needs ME ordering independently of
    // whether the earlier producer used the CP memory write queue.
    plan.waitMe = remap || consumer == Domain::cp;
    return plan;
}

} // namespace piano::a830::order
