/* SPDX-License-Identifier: MIT */
#pragma once

#include "transport.hpp"

namespace piano::a830::detail {

// Counts on accepted primary IBs, excluding nested IBs and retention NOPs.
// The final timestamp clean is distinct from a plain CACHE_CLEAN event.
struct MockPm4Stats {
    std::vector<uint32_t>* capture = nullptr;
    uint64_t unretained_slabs = 0;
    uint64_t ibs = 0, dwords = 0, clean = 0, invalidate = 0, cche = 0;
    uint64_t idle = 0, me = 0, flush = 0, timestamps = 0, counter_reads = 0;
};

// The caller owns the counters for the lifetime of the transport.
std::shared_ptr<Transport> make_counting_mock(MockOptions options, MockPm4Stats& stats);

} // namespace piano::a830::detail
