/* SPDX-License-Identifier: MIT */
#pragma once

#include <stddef.h>
#include <stdint.h>

inline constexpr uint32_t hostService = 0x1000;
inline constexpr uint32_t hostConnection = 0x2000;
inline constexpr uint32_t scanoutWidth = 128;
inline constexpr uint32_t scanoutHeight = 64;

struct DirectHostStats {
    unsigned openAttempts = 0, opens = 0, closes = 0;
    unsigned icdLoads = 0, legacy = 0, compute = 0, dispatches = 0, renders = 0, blits = 0;
    unsigned waits = 0, busy = 0;
    unsigned boImports = 0, boMaps = 0;
    uint64_t boAllocatedBytes = 0;
    unsigned retired = 0, draws = 0, binDraws = 0, tiles = 0, resolves = 0, importedWrites = 0;
    unsigned dependencyBarriers = 0, cachedReadDispatches = 0, pipelinedDispatches = 0;
    unsigned scratchDispatches = 0, scratchChanges = 0;
    uint64_t scratchAddress = 0;
    unsigned inlineBlits = 0, dispatchesAtLastInlineBlit = 0;
    uint64_t waitTimeoutNs = 0;
    unsigned swaps = 0, scanoutSuccess = 0;
    uint32_t pixel = 0;
    uint64_t order = 0; // Four-bit operation IDs, appended at fence retirement.
    unsigned peakInFlight = 0;
    uint32_t fragmentDescriptor[7]{};
};

struct DirectHostFenceEvent {
    uint64_t fence = 0;
    uint64_t tailFence = 0;
    uint32_t inFlightBefore = 0;
    uint32_t inFlightAfter = 0;
    uint32_t retired = 0;
    uint32_t ibBytes = 0;
    uint64_t ibHash = 0;
    uint8_t isWait = 0;
    uint8_t timedOut = 0;
};

enum class DirectHostMode : unsigned { native, scanout, legacy, timeout, hold_fence, single_slot, two_slot, benchmark, no_rt, coherent_benchmark };
enum class DirectHostOp : unsigned { compute = 1, blit = 2, render = 3 };

extern "C" void piano_phase3_host_setup(DirectHostMode);
extern "C" void piano_phase3_host_stats(DirectHostStats*);
extern "C" void piano_phase3_host_offer(const void*, uint64_t, uint64_t, uint32_t);
extern "C" bool piano_phase3_host_second_open_refused();
extern "C" bool piano_phase3_host_wait_for_fence();
extern "C" void piano_phase3_host_release_fence();
extern "C" void piano_phase3_host_record_stream(bool);
extern "C" size_t piano_phase3_host_events(DirectHostFenceEvent*, size_t);
extern "C" size_t piano_phase3_host_command_stream(uint8_t*, size_t);

namespace piano::a830::detail { struct MockDispatch; }
using DirectHostCompletion = void (*)(const piano::a830::detail::MockDispatch&);
extern "C" void piano_phase3_host_completion(DirectHostCompletion);
