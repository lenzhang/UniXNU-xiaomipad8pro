/* SPDX-License-Identifier: MIT */
#ifndef NATIVE_ADRENO_FENCE_SEQ_H
#define NATIVE_ADRENO_FENCE_SEQ_H

#include <stdint.h>

/* Fence zero is reserved by the ABI. Relative ordering uses the raw 32-bit
 * counter within a half range. Walks and counts omit the hole at rollover. */
constexpr uint32_t NativeAdrenoNextFence(uint32_t fence)
{
    return fence==UINT32_MAX?1u:fence+1;
}
constexpr uint32_t NativeAdrenoFenceDistance(uint32_t from,uint32_t to)
{
    return to-from-uint32_t(to<from);
}

/* The ring and replay queue hold far fewer than half a fence cycle of work.
 * The CP may already have written the next fence before its CPU publication.
 * Bound that observation by issued until the write record has been published. */
constexpr bool NativeAdrenoCompletedSequence(uint64_t issued, uint32_t written, uint64_t &completed)
{
    const uint32_t behind = uint32_t(issued) - written;
    if (behind < (UINT32_C(1) << 31) && behind <= issued) {
        completed = issued - behind;
        return true;
    }
    if (written != NativeAdrenoNextFence(uint32_t(issued)))
        return false;
    completed = issued;
    return true;
}

#endif
