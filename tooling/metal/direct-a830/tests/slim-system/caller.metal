// SPDX-License-Identifier: MIT
// Calls a function of tables.metal that the pipeline links.
#include <metal_stdlib>
using namespace metal;
[[visible]] extern uint first(uint shape);
kernel void calls_first(device uint *out [[buffer(0)]], device const uint *in [[buffer(1)]],
                        uint at [[thread_index_in_threadgroup]]) {
    out[at] = first(in[at]);
}
