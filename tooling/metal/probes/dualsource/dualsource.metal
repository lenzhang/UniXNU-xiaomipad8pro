// SPDX-License-Identifier: MIT
#include <metal_stdlib>
using namespace metal;

// test-dualsource.sh builds a library whose second colour is wrong: the program must say so.
#ifndef SECOND
#define SECOND in.second
#endif

// Sixteen cells, 4 x 4, each with a first and a second colour of its own.
struct Cell { float4 first, second; };
struct Corner {
    float4 position [[position]];
    float4 first [[flat]];
    float4 second [[flat]];
};
vertex Corner cell_vs(uint id [[vertex_id]], uint cell [[instance_id]], device const Cell* cells [[buffer(0)]])
{
    const float2 xy = (float2(cell & 3, cell >> 2) + float2(id & 1, id >> 1)) * 0.5f - 1.0f;
    return {float4(xy.x, -xy.y, 0.5f, 1.0f), cells[cell].first, cells[cell].second};
}

struct Dual { float4 first [[color(0), index(0)]]; float4 second [[color(0), index(1)]]; };
struct DualHalf { half4 first [[color(0), index(0)]]; half4 second [[color(0), index(1)]]; };
struct DualAndOther { float4 first [[color(0), index(0)]]; float4 second [[color(0), index(1)]]; float4 other [[color(1)]]; };

fragment Dual dual_fs(Corner in [[stage_in]]) { return {in.first, SECOND}; }
fragment DualHalf half_fs(Corner in [[stage_in]]) { return {half4(in.first), half4(in.second)}; }
fragment Dual constant_fs(Corner in [[stage_in]]) { return {in.first, float4(0.25f, 0.5f, 0.75f, 1.0f)}; }
fragment DualAndOther other_fs(Corner in [[stage_in]]) { return {in.first, in.second, in.first.wzyx}; }
fragment float4 single_fs(Corner in [[stage_in]]) { return in.first; }
