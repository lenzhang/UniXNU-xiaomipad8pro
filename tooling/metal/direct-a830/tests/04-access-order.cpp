// SPDX-License-Identifier: MIT
#include "AccessOrder.hpp"

#include <cassert>
#include <initializer_list>
#include <limits>
#include <optional>

using piano::a830::order::Access;
using piano::a830::order::Domain;
using piano::a830::order::Edge;
using piano::a830::order::Plan;
using piano::a830::order::transition;

namespace {

constexpr bool noAction(Plan p)
{
    return !p.order && !p.cleanColor && !p.cleanDepth && !p.cleanUche &&
           !p.invalidateUche && !p.invalidateCcu && !p.waitIdle && !p.waitMe &&
           !p.retire && !p.invalidateCche && !p.fullInvalidate && !p.waitMemWrites &&
           !p.tileBarrier && !p.acquire && !p.suspend && !p.spill;
}

constexpr Access a{1, 0, 4, Domain::uche, true, false};
constexpr Access adjacent{1, 4, 8, Domain::uche, false, false};
constexpr Access independent{2, 0, 4, Domain::uche, false, false};
constexpr Access sample{1, 0, 4, Domain::uche, false, false};

static_assert(noAction(transition(a, adjacent, Edge::implicit)));
static_assert(noAction(transition(a, independent, Edge::implicit)));
static_assert(noAction(transition(sample, adjacent, Edge::implicit)));
static_assert(noAction(transition(sample, sample, Edge::implicit)));

void cacheDomains()
{
    const Access color{1, 0, 4, Domain::color, true, false};
    const auto colorToSample = transition(color, sample, Edge::implicit);
    assert(colorToSample.order && colorToSample.cleanColor && colorToSample.invalidateUche);
    assert(colorToSample.waitIdle && !colorToSample.cleanDepth && !colorToSample.retire);

    const Access depth{1, 0, 4, Domain::depth, true, false};
    const Access copy{1, 0, 4, Domain::copy, false, false};
    const auto depthToCopy = transition(depth, copy, Edge::implicit);
    assert(depthToCopy.cleanDepth && depthToCopy.invalidateUche && !depthToCopy.cleanColor);
    const auto depthToColor = transition(depth, color, Edge::implicit);
    assert(depthToColor.order && depthToColor.cleanDepth && depthToColor.invalidateCcu);

    auto compressed = a;
    compressed.compressed = true;
    const Access host{1, 0, 4, Domain::host, false, false};
    const auto toHost = transition(compressed, host, Edge::implicit);
    assert(toHost.order && toHost.cleanUche && toHost.retire && !toHost.invalidateUche);

    const auto coherent = transition(a, sample, Edge::implicit);
    assert(coherent.order && coherent.waitIdle && coherent.invalidateCche);
    assert(!coherent.fullInvalidate && !coherent.invalidateUche && !coherent.cleanUche);
    const auto compressedReuse = transition(compressed, a, Edge::implicit);
    assert(compressedReuse.cleanUche && compressedReuse.invalidateCche && compressedReuse.waitIdle);

    auto hostWrite = host;
    hostWrite.write = true;
    const auto fromHost = transition(hostWrite, sample, Edge::implicit);
    assert(fromHost.order && fromHost.invalidateUche && !fromHost.cleanUche && !fromHost.retire);
}

void aliasesAndLineScope()
{
    auto unknown = independent;
    unknown.root = 0;
    assert(transition(a, unknown, Edge::implicit).order);
    auto unproven = adjacent;
    unproven.hi = unproven.lo;
    assert(transition(a, unproven, Edge::implicit).order);

    Access importedA{1, 0, 4, Domain::color, true, false};
    Access importedB{2, 0, 4, Domain::uche, false, false};
    importedA.accessHostLo = importedB.accessHostLo = 0x1000;
    importedA.accessHostHi = importedB.accessHostHi = 0x1004;
    importedA.accessIovaLo = 0x3000;
    importedA.accessIovaHi = 0x3004;
    importedB.accessIovaLo = 0x5000;
    importedB.accessIovaHi = 0x5004;
    auto alias = transition(importedA, importedB, Edge::implicit);
    assert(alias.order && alias.cleanColor && alias.invalidateUche && !alias.fullInvalidate);
    importedB.accessHostLo = 0x1004;
    importedB.accessHostHi = 0x1008;
    assert(noAction(transition(importedA, importedB, Edge::implicit)));
    importedB.accessIovaLo = importedA.accessIovaLo;
    importedB.accessIovaHi = importedA.accessIovaHi;
    assert(transition(importedA, importedB, Edge::implicit).order);

    const Access colorWord{.root = 1, .lo = 56, .hi = 60, .domain = Domain::color,
                           .write = true, .compressed = false, .partialLine = true};
    auto depthHalf = colorWord;
    depthHalf.domain = Domain::depth;
    depthHalf.lo = 60;
    depthHalf.hi = 62;
    auto line = transition(colorWord, depthHalf, Edge::implicit);
    assert(line.order && line.cleanColor && line.invalidateCcu && !line.fullInvalidate);

    auto endOfLine = colorWord;
    endOfLine.lo = 60;
    endOfLine.hi = 64;
    depthHalf.lo = 64;
    depthHalf.hi = 66;
    assert(noAction(transition(endOfLine, depthHalf, Edge::implicit)));

    endOfLine.accessIovaLo = 61;
    endOfLine.accessIovaHi = 65;
    depthHalf.accessIovaLo = 65;
    depthHalf.accessIovaHi = 67;
    assert(transition(endOfLine, depthHalf, Edge::implicit).order);

    const auto limit = std::numeric_limits<uint64_t>::max();
    endOfLine = colorWord;
    endOfLine.lo = limit - 7;
    endOfLine.hi = limit - 3;
    depthHalf = colorWord;
    depthHalf.lo = limit - 3;
    depthHalf.hi = limit;
    assert(transition(endOfLine, depthHalf, Edge::implicit).order);
}

void pendingWriterAndIndirect()
{
    const auto war = transition(sample, a, Edge::implicit);
    assert(war.order && war.waitIdle && !war.cleanUche && !war.invalidateCche);
    assert(!war.invalidateUche && !war.waitMemWrites && !war.waitMe && !war.retire);

    auto indirect = sample;
    indirect.domain = Domain::cp;
    auto cpWriter = a;
    cpWriter.domain = Domain::cp;
    const auto cpToCp = transition(cpWriter, indirect, Edge::implicit);
    assert(cpToCp.order && cpToCp.waitMemWrites && cpToCp.waitMe && !cpToCp.cleanUche);
    const auto cpToSample = transition(cpWriter, sample, Edge::implicit);
    assert(cpToSample.waitMemWrites && !cpToSample.waitMe && cpToSample.invalidateUche);

    std::optional<Access> pending = a;
    constexpr uint32_t storedWord = 73;
    uint32_t visibleWord = 0;
    const auto completeUche = [&](Plan plan) {
        if (plan.cleanUche) {
            visibleWord = storedWord;
            pending.reset();
        }
    };
    assert(noAction(transition(*pending, independent, Edge::implicit)));
    const auto stateWait = transition(independent, independent, Edge::barrier);
    assert(stateWait.order && stateWait.waitIdle && !stateWait.cleanUche && !stateWait.invalidateCche);
    completeUche(stateWait);
    assert(pending.has_value() && visibleWord == 0);

    assert(noAction(transition(independent, indirect, Edge::implicit)));
    const auto toIndirect = transition(*pending, indirect, Edge::implicit);
    assert(toIndirect.order && toIndirect.cleanUche && toIndirect.waitIdle && toIndirect.waitMe);
    assert(!toIndirect.waitMemWrites && !toIndirect.retire);
    completeUche(toIndirect);
    assert(!pending.has_value() && visibleWord == storedWord);
}

void mappingHistory()
{
    Access mapA{1, 0, 4, Domain::uche, true, false};
    mapA.mapping = 11;
    mapA.hostLo = 0x1000;
    mapA.hostHi = 0x1100;
    mapA.iovaLo = 0x3000;
    mapA.iovaHi = 0x3100;
    mapA.accessHostLo = 0x1000;
    mapA.accessHostHi = 0x1004;
    mapA.accessIovaLo = 0x3000;
    mapA.accessIovaHi = 0x3004;

    auto mapB = mapA;
    mapB.root = 2;
    mapB.lo = 8;
    mapB.hi = 12;
    mapB.mapping = 12;
    mapB.iovaLo = 0x5000;
    mapB.iovaHi = 0x5100;
    mapB.accessHostLo = 0x1008;
    mapB.accessHostHi = 0x100c;
    mapB.accessIovaLo = 0x5008;
    mapB.accessIovaHi = 0x500c;

    const auto toB = transition(mapA, mapB, Edge::implicit);
    assert(toB.order && toB.cleanUche && toB.fullInvalidate && toB.waitIdle && toB.waitMe);
    assert(!toB.invalidateCche && !toB.retire);
    auto sampleB = mapB;
    sampleB.write = false;
    const auto cche = transition(mapB, sampleB, Edge::implicit);
    assert(cche.invalidateCche && cche.waitIdle && !cche.fullInvalidate);
    // The caller still has B's full mapping after the CCHE-only dependency.
    auto sampleA = mapA;
    sampleA.write = false;
    const auto backToA = transition(sampleB, sampleA, Edge::implicit);
    assert(backToA.order && backToA.fullInvalidate && backToA.waitIdle && backToA.waitMe);
    assert(!backToA.cleanUche && !backToA.invalidateCche && !backToA.retire);

    sampleA.mapping = sampleB.mapping = 0;
    assert(transition(sampleB, sampleA, Edge::implicit).fullInvalidate);
    auto reusedIova = sampleB;
    reusedIova.hostLo = 0x7000;
    reusedIova.hostHi = 0x7100;
    reusedIova.accessHostLo = 0x7010;
    reusedIova.accessHostHi = 0x7014;
    reusedIova.accessIovaLo = 0x5010;
    reusedIova.accessIovaHi = 0x5014;
    assert(transition(sampleB, reusedIova, Edge::implicit).fullInvalidate);

    auto adjacentRead = sampleB;
    adjacentRead.lo = 12;
    adjacentRead.hi = 16;
    adjacentRead.accessHostLo = 0x100c;
    adjacentRead.accessHostHi = 0x1010;
    adjacentRead.accessIovaLo = 0x500c;
    adjacentRead.accessIovaHi = 0x5010;
    assert(noAction(transition(sampleB, adjacentRead, Edge::implicit)));
}

void explicitEdgesAndTiles()
{
    auto writer = a;
    writer.stages = uint64_t{1} << 58;
    auto target = independent;
    target.stages = uint64_t{1} << 42;
    for (Edge edge : {Edge::barrier, Edge::fence}) {
        const auto barrier = transition(writer, target, edge);
        assert(barrier.order && barrier.waitIdle && !barrier.retire);
        assert(barrier.srcStages == writer.stages && barrier.dstStages == target.stages);
    }

    const auto signal = transition(writer, target, Edge::signal);
    assert(signal.order && signal.cleanUche && signal.retire && !signal.acquire && !signal.suspend);
    const auto present = transition(writer, target, Edge::present);
    assert(present.order && present.cleanUche && present.retire && !present.suspend);
    const auto reached = transition(writer, target, Edge::satisfiedWait);
    assert(reached.order && reached.acquire && reached.invalidateUche && !reached.suspend);
    assert(!reached.retire && !reached.cleanUche);
    const auto pending = transition(writer, target, Edge::pendingWait);
    assert(pending.order && pending.suspend && !pending.retire && !pending.acquire);
    assert(!pending.waitIdle && !pending.waitMe && !pending.cleanUche && !pending.invalidateUche);
    assert(pending.srcStages == writer.stages && pending.dstStages == target.stages);

    writer.domain = Domain::color;
    writer.tileLocal = true;
    target = sample;
    target.tileLocal = true;
    const auto tile = transition(writer, target, Edge::barrier);
    assert(tile.order && tile.tileBarrier && !tile.spill && !tile.cleanColor && !tile.waitIdle);
    target.tileLocal = false;
    const auto spill = transition(writer, target, Edge::barrier);
    assert(spill.order && spill.spill && spill.cleanColor && spill.invalidateUche);
    assert(!spill.tileBarrier && !spill.retire);
    target.tileLocal = true;
    const auto presentTile = transition(writer, target, Edge::present);
    assert(presentTile.spill && presentTile.retire && !presentTile.tileBarrier);
}

} // namespace

int main()
{
    cacheDomains();
    aliasesAndLineScope();
    pendingWriterAndIndirect();
    mappingHistory();
    explicitEdgesAndTiles();
}
