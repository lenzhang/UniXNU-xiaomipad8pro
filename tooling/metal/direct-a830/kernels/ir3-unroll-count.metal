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

// P1-1 counterexample: an unrelated constant add on the induction in the tail
// ahead of the real increment. The tail then holds two `iadd(induction, c)`
// sources -- `other + 1` (feeding the atomic) and `other + 64` (the phi's
// loop-carried source) -- so a stride search that takes the first one reads 1
// while the loop actually steps 64, and the strengthened guard subtracts 3
// instead of 3 * 64. The cloned tests must still be stripped only against the
// phi's own step: the guard's constant is (factor - 1) * 64 = 192.
kernel void unroll_tail_stride_scan(device const uint* count [[buffer(0)]],
                                    device const float2* pos [[buffer(1)]],
                                    device float* force [[buffer(2)]],
                                    device atomic_uint* hits [[buffer(3)]],
                                    uint tid [[thread_position_in_threadgroup]],
                                    uint gid [[thread_position_in_grid]])
{
    const uint n = count[0];
    const float2 position = pos[gid];
    float acc = 0.0f;
#pragma clang loop unroll_count(4)
    for (uint other = tid; other < n; other += 64u) {
        if (other != gid) {
            const float2 rel = position - pos[other];
            const float d2 = dot(rel, rel);
            if (d2 > 0.0f && d2 < 100.0f)
                acc += (1.0f / sqrt(d2)) * rel.x;
        }
        atomic_fetch_add_explicit(&hits[gid], other + 1u, memory_order_relaxed);
    }
    force[gid] = acc;
}

// P1-2 counterexample: the bottom test compares `other + 32 < n`, and the
// body's last statement -- `acc += (float)(other + 32u < n)` -- folds to
// that same comparison, so the compare has a live user (a float conversion
// feeding the loop-carried accumulator) besides the exit branch's inot.
// Deleting the cloned compare while the conversion still reads it would
// leave invalid SSA: the strip must keep the test.
kernel void unroll_live_pred_scan(device const uint* count [[buffer(0)]],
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
        acc += (float)(other + 32u < n);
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