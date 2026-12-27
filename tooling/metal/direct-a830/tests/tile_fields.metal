// SPDX-License-Identifier: MIT
// Halves and bytes in threadgroup memory, in the shapes a matrix block loader stores them (written from scratch): two
// per turn of a loop, through a pointer that steps, zeros, and neighbours of one word from different threads.
#include <metal_stdlib>
using namespace metal;

kernel void tile_fields(device const uchar *in [[buffer(0)]], device uint *out [[buffer(1)]],
                        device const uint &step [[buffer(2)]], uint lane [[thread_index_in_threadgroup]])
{
    threadgroup uint words[80];
    for (uint i = 0; i < 8; i++)
        words[lane * 8 + i] = 0xa5a5a5a5;
    words[64 + lane] = 0x5a5a5a5a;
    words[72 + lane] = 0x5a5a5a5a;
    threadgroup_barrier(mem_flags::mem_threadgroup);

    threadgroup half *halves = reinterpret_cast<threadgroup half *>(words);
    threadgroup ushort *shorts = reinterpret_cast<threadgroup ushort *>(words);
    threadgroup uchar *bytes = reinterpret_cast<threadgroup uchar *>(words);
    // Words 0 and 1: two halves a turn.
    for (uint i = 0; i < 2; i++) {
        const uint both = in[lane * 4 + i];
        halves[lane * 16 + i * 2] = half(both & 15);
        halves[lane * 16 + i * 2 + 1] = half(both >> 4) * 0.5h;
    }
    // Words 2 to 4: a pointer that steps by what the caller says.
    threadgroup ushort *at = shorts + lane * 16 + 4;
    for (uint i = 0; i < 3; i++, at += step)
        *at = ushort(in[lane * 4 + i] * 257 + i);
    // Words 5 and 6: bytes, one of them of a word by its high bits.
    for (uint i = 0; i < 4; i++)
        bytes[lane * 32 + 20 + ((i * 3 + lane) & 7)] = in[lane * 4 + i];
    // Word 7: zeros at a place that depends on the thread.
    shorts[lane * 16 + 14 + (lane & 1)] = 0;
    // Words 64 to 71: each word's halves, then its bytes, belong to different threads.
    shorts[128 + lane] = ushort(0x1100 * lane + 7);
    bytes[272 + lane] = uchar(0x30 + lane);
    // Words 72 to 79: the upper half of a float, as a bfloat is stored, above one of another thread's.
    shorts[144 + lane * 2 + 1] = as_type<ushort2>(float(in[lane * 4]) * 1.1f).y;
    shorts[144 + (lane ^ 1) * 2] = as_type<ushort2>(float(in[lane * 4 + 1]) * 1.1f).y;
    threadgroup_barrier(mem_flags::mem_threadgroup);

    for (uint i = 0; i < 8; i++)
        out[lane * 8 + i] = words[lane * 8 + i];
    out[64 + lane] = words[64 + lane];
    out[72 + lane] = words[72 + lane];
}
