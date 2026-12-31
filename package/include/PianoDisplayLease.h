// SPDX-License-Identifier: MIT
#pragma once

#include <stdint.h>

// The leases whose pages an earlier one had compared, and those that compared every page (NativeAdrenoVm::beginDisplayLease,
// machdep.piano_gpu_busy).
extern "C" uint64_t native_adreno_lease_pages[2];

namespace pianodisplay {

// First failure from native-adreno-display-lease, returned through its optional
// kernel caller's output argument. The order follows acquisition. preRingBusy
// is no longer given, and lockedRingBusy says that a job which may write this
// buffer is unfinished: until W-203 either meant any unfinished job at all.
enum class LeaseFailure : uint32_t {
    none, noService,
    requestNull, requestVersion, requestSize, requestSurface, requestMemory, requestSeed, requestProducer, requestOccupied,
    preFenceUnpublished, preFenceReset, preFenceRecovering, preFenceLost, preFencePoisoned, preFenceRead,
    preFenceResetChanged, preFenceProducerChanged, preRingBusy, preProducer, preCoverage, allocation, initialization,
    descriptorType, lengthZero, lengthAlign, lengthLimit, initialSurface, initialMemory, initialSeed,
    prepare, preparedSurface, preparedMemory, preparedSeed,
    lockedFenceUnpublished, lockedFenceReset, lockedFenceRecovering, lockedFenceLost, lockedFencePoisoned, lockedFenceRead,
    lockedFenceResetChanged, lockedFenceProducerChanged, lockedRingBusy, lockedProducer, lockedCoverage,
    vmDetached, vmMemory, vmLength, vmPoisoned, vmIndex, vmSlots,
    firstMissing, firstAlign, firstShort, firstUnmapped, firstAlias,
    mappingHandle, mappingBuffer, mappingWritable,
    importLive, importDescriptor, importPrepared, importQuarantined, importLength,
    importPage, importSegmentShort, importSegmentAlign, importSpans,
    pageUnmapped, pageAlias, bufferHeld,
    finalRequest, finalNoBuffer, finalRetiring, finalSurface, finalMemory, finalSeed,
    finalFenceUnpublished, finalFenceReset, finalFenceRecovering, finalFenceLost, finalFencePoisoned, finalFenceRead,
    finalFenceResetChanged, finalFenceProducerChanged, finalProducer, finalCoverage,
    platform, emptyToken, cursorCurrent, count
};

struct LeaseDiagnostic {
    LeaseFailure failure = LeaseFailure::none;
    uint32_t usage = 0; // GPU mapping access flags, zero until a mapping has been identified
};

} // namespace pianodisplay
