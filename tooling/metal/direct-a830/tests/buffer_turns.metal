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

// Two runs in one block.
kernel void copy_turns(device const uint4 *from [[buffer(0)]], device uint4 *to [[buffer(1)]],
                       uint at [[thread_position_in_grid]])
{
    for (uint i = 0; i < 16; i++)
        to[at * 16 + i] = from[at * 16 + i] + at;
}

// A run in a loop whose count only the dispatch knows: what it reads goes around the loop.
kernel void chain_turns(device const uint4 *words [[buffer(0)]], device uint4 *sums [[buffer(1)]],
                        constant uint &turns [[buffer(2)]], uint at [[thread_position_in_grid]])
{
    uint4 sum = at;
    for (uint turn = 0; turn < turns; turn++)
        for (uint i = 0; i < 8; i++)
            sum = sum * 3 + words[(at + turn) * 8 + i];
    sums[at] = sum;
}
