// SPDX-License-Identifier: MIT
// Buffer bandwidth loops: sixteen vectors per thread, each thread's own. The memory limits them, not the code:
// a load waits for no other load, and a store for nothing.
#include <metal_stdlib>
using namespace metal;

kernel void read_turns(device const uint4 *words [[buffer(0)]], device uint *found [[buffer(1)]],
                       uint at [[thread_position_in_grid]])
{
    uint4 sum = 0;
    for (uint i = 0; i < 16; i++)
        sum ^= words[at * 16 + i];
    if (all(sum == uint4(0x9e3779b9)))
        found[0] = at;
}

kernel void write_turns(device uint4 *words [[buffer(0)]], uint at [[thread_position_in_grid]])
{
    for (uint i = 0; i < 16; i++)
        words[at * 16 + i] = uint4(at);
}
