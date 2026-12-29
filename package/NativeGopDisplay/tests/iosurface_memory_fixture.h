// SPDX-License-Identifier: GPL-2.0-or-later
// Host tests only: an IOSurface's memory descriptor with XNU's two wiring rules. The read-only prepare rule is prepare_model.h's.
// The other is IOGeneralMemoryDescriptor::dmaCommandOperation's: a physical lookup while nobody has the memory wired is a kernel
// panic, not an error return, so it aborts here. A surface starts unwired, as WindowServer hands a new one over.
#pragma once

#include "../../PianoDpu/PianoDpuFlipClient.h"
#include "../../PianoDpu/tests/prepare_model.h"
#include <cstdint>
#include <cstdio>
#include <cstdlib>

using IOReturn = int;
using IOByteCount = uint64_t;
using IOOptionBits = uint32_t;
enum IODirection : uint32_t { kIODirectionNone = 0, kIODirectionIn = 1, kIODirectionOut = 2, kIODirectionInOut = 3 };
constexpr IOReturn kIOReturnSuccess = 0;
constexpr IOOptionBits kIOMemoryMapperNone = 0x800;

struct IOMemoryDescriptor {
    PrepareModel wiring;
    uint64_t pa = 0x40001000;
    uint64_t lastOffset = ~0ull;
    unsigned prepares = 0, completes = 0, lookups = 0;
    IODirection ownDirection = kIODirectionInOut;   // an IOSurface's memory is InOut
    unsigned preparesOut = 0, completesOut = 0, mismatches = 0;
    unsigned outstanding[4] = {};

    IODirection getDirection() const { return ownDirection; }
    IOReturn prepare(IODirection direction = kIODirectionNone)
    {
        if (!wiring.prepare(direction == kIODirectionOut))
            return -1;
        ++prepares;
        if (direction == kIODirectionOut)
            ++preparesOut;
        ++outstanding[unsigned(direction) & 3u];
        return kIOReturnSuccess;
    }
    IOReturn complete(IODirection direction = kIODirectionNone)
    {
        if (!wiring.wired)
            die("complete() without a prepare()");
        const unsigned slot = unsigned(direction) & 3u;
        if (!outstanding[slot])
            ++mismatches;
        else
            --outstanding[slot];
        if (direction == kIODirectionOut)
            ++completesOut;
        wiring.complete();
        ++completes;
        return kIOReturnSuccess;
    }
    uint64_t getPhysicalSegment(IOByteCount offset, IOByteCount *length, IOOptionBits options)
    {
        if (!wiring.wired)
            die("panic: IOGMD: not wired for the IODMACommand");
        if (options != kIOMemoryMapperNone)
            die("physical segment asked through a mapper");
        ++lookups;
        lastOffset = offset;
        *length = 4096;
        return pa;
    }

private:
    [[noreturn]] static void die(const char *why)
    {
        std::fprintf(stderr, "FAIL: %s\n", why);
        std::abort();
    }
};
