// SPDX-License-Identifier: MIT
// The particle scan shape with source unroll counts, compiled from MSL so
// the count reaches the translator as a real unroll request (SPIR-V
// LoopControl PartialCount). The x4 and x3 kernels differ only in the
// pragma's factor: the unroller must take its factor from the count, not
// from a fixed four. The plain kernel carries no pragma and stays a
// single-iteration loop. The mutable-bound kernel repeats the x4 shape with
// a loop-carried bound: its cloned tests are not proven redundant and must
// survive the unroll.
#include <metal_stdlib>
using namespace metal;

kernel void unroll_count4_scan(device const uint* count [[buffer(0)]],
                               device const float2* pos [[buffer(1)]],
                               device float* force [[buffer(2)]],
                               uint tid [[thread_position_in_threadgroup]],
                               uint gid [[thread_position_in_grid]])
{
    const uint n = count[0];
    const float2 position = pos[gid];
    float acc = 0.0f;
#pragma clang loop unroll_count(4)
    for (uint other = tid; other < n; other += 32u) {
        if (other != gid) {
            const float2 rel = position - pos[other];
            const float d2 = dot(rel, rel);
            if (d2 > 0.0f && d2 < 100.0f)
                acc += (1.0f / sqrt(d2)) * rel.x;
        }
    }
    force[gid] = acc;
}

kernel void unroll_count3_scan(device const uint* count [[buffer(0)]],
                               device const float2* pos [[buffer(1)]],
                               device float* force [[buffer(2)]],
                               uint tid [[thread_position_in_threadgroup]],
                               uint gid [[thread_position_in_grid]])
{
    const uint n = count[0];
    const float2 position = pos[gid];
    float acc = 0.0f;
#pragma clang loop unroll_count(3)
    for (uint other = tid; other < n; other += 32u) {
        if (other != gid) {
            const float2 rel = position - pos[other];
            const float d2 = dot(rel, rel);
            if (d2 > 0.0f && d2 < 100.0f)
                acc += (1.0f / sqrt(d2)) * rel.x;
        }
    }
    force[gid] = acc;
}

kernel void unroll_plain_scan(device const uint* count [[buffer(0)]],
                              device const float2* pos [[buffer(1)]],
                              device float* force [[buffer(2)]],
                              uint tid [[thread_position_in_threadgroup]],
                              uint gid [[thread_position_in_grid]])
{
    const uint n = count[0];
    const float2 position = pos[gid];
    float acc = 0.0f;
    for (uint other = tid; other < n; other += 32u) {
        if (other != gid) {
            const float2 rel = position - pos[other];
            const float d2 = dot(rel, rel);
            if (d2 > 0.0f && d2 < 100.0f)
                acc += (1.0f / sqrt(d2)) * rel.x;
        }
    }
    force[gid] = acc;
}

// The loop-carried bound variant: the entry guard proves the clones stay
// below the bound it was computed from, but this loop's bound changes
// inside the loop, so the cloned tests are NOT proven redundant and must
// be kept. Structurally identical to unroll_count4_scan otherwise.
kernel void unroll_mutable_bound_scan(device const uint* count [[buffer(0)]],
                                      device const float2* pos [[buffer(1)]],
                                      device float* force [[buffer(2)]],
                                      uint tid [[thread_position_in_threadgroup]],
                                      uint gid [[thread_position_in_grid]])
{
    uint n = count[0];
    const float2 position = pos[gid];
    float acc = 0.0f;
#pragma clang loop unroll_count(4)
    for (uint other = tid; other < n; other += 32u) {
        n -= 128u;
        if (other != gid) {
            const float2 rel = position - pos[other];
            const float d2 = dot(rel, rel);
            if (d2 > 0.0f && d2 < 100.0f)
                acc += (1.0f / sqrt(d2)) * rel.x;
        }
    }
    force[gid] = acc;
}