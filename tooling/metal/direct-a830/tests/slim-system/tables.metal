// SPDX-License-Identifier: MIT
// Tables of tables in constant memory, read at indices only the GPU knows. held.rs has what each kernel must give.
#include <metal_stdlib>
using namespace metal;

constant uint line_points[] = {5, 6};
constant uint square_points[] = {11, 12, 13, 14};
struct Shape { uint count; constant uint *points; };
constant Shape shapes[] = {{2, line_points}, {3, square_points + 1}, {0, nullptr}};
struct Drawing { uint count; constant Shape *shapes; };
constant Drawing drawings[] = {{2, shapes}, {1, shapes + 1}, {1, shapes + 2}};

// Two tables deep, each with its own length.
kernel void nested(device uint *out [[buffer(0)]], device const uint *in [[buffer(1)]],
                   uint at [[thread_index_in_threadgroup]]) {
    constant Drawing &drawing = drawings[in[at]];
    uint sum = 0;
    for (uint i = 0; i < drawing.count; i++) {
        constant Shape &shape = drawing.shapes[i];
        for (uint j = 0; j < shape.count; j++) sum = sum * 3 + shape.points[j];
    }
    out[at] = sum;
}

// One that may be null, asked before it is read.
kernel void nullable(device uint *out [[buffer(0)]], device const uint *in [[buffer(1)]],
                     uint at [[thread_index_in_threadgroup]]) {
    constant uint *points = shapes[in[at]].points;
    out[at] = points ? points[at & 1] : 99;
}

// The row a function constant names.
constant uint which [[function_constant(0)]];
kernel void chosen(device uint *out [[buffer(0)]], uint at [[thread_index_in_threadgroup]]) {
    out[at] = drawings[which].shapes->points[at & 1];
}

// A held pointer and a table's own address meet in a loop.
kernel void walked(device uint *out [[buffer(0)]], device const uint *in [[buffer(1)]],
                   uint at [[thread_index_in_threadgroup]]) {
    constant uint *p = square_points;
    uint sum = 0;
    for (uint i = 0; i < in[at] + 1; i++) {
        sum = sum * 5 + p[i & 1];
        p = shapes[i & 1].points;
    }
    out[at] = sum;
}

// A held pointer or a buffer, whichever the input says.
kernel void either(device uint *out [[buffer(0)]], constant uint *in [[buffer(1)]],
                   uint at [[thread_index_in_threadgroup]]) {
    constant uint *p = in[at] ? shapes[in[at] & 1].points : in + 3;
    out[at] = p[at & 1];
}

// Rows copied whole into the thread's own array, which it then indexes.
kernel void copied(device uint *out [[buffer(0)]], device const uint *in [[buffer(1)]],
                   uint at [[thread_index_in_threadgroup]]) {
    Shape mine[2] = {shapes[in[at] & 1], shapes[in[at + 1] & 1]};
    out[at] = mine[at & 1].points[(at >> 1) & 1] * 8 + mine[in[at + 2] & 1].count;
}

// The thread's own list of held and named pointers, one of which it replaces.
constant uint *constant lists[] = {line_points, square_points};
kernel void listed(device uint *out [[buffer(0)]], device const uint *in [[buffer(1)]],
                   uint at [[thread_index_in_threadgroup]]) {
    constant uint *mine[3] = {lists[in[at] & 1], square_points + 2, line_points};
    if (in[at] > 1) mine[in[at + 1]] = lists[1];
    out[at] = mine[at % 3][in[at + 2] & 1];
}

// What a linked function reads.
[[visible]] uint first(uint shape) { return shapes[shape].points[0]; }
