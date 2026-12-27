// SPDX-License-Identifier: MIT
// File-scope constants worked out from function constants. constants.rs has what each must be.
#include <metal_stdlib>
using namespace metal;

constant uint given_a [[function_constant(0)]];
constant uint given_b [[function_constant(1)]];
constant float given_f [[function_constant(2)]];
constant uint a = is_function_constant_defined(given_a) ? given_a : 12;
constant uint b = is_function_constant_defined(given_b) ? given_b : 5;
constant float f = is_function_constant_defined(given_f) ? given_f : 0.3f;

constant uint most = max(a, b);
constant int apart = abs(int(a) - int(b));
constant uint held = clamp(a, 1u, 9u);
constant uint groups = uint(ceil(float(a) / float(max(b, 1u))));
constant float inverse = 1.0f / float(b);
constant half narrow = half(f);
constant int tens = int(round(f * 10.0f));
constant float power = exp2(float(b));
constant uint leading = clz(a);
constant uint high = mulhi(a, 0x80000000u);
constant uint turned = rotate(a, b);
constant uint2 pair = max(uint2(a, b) * 3 + 1, uint2(b, a));
constant float2 halves = float2(a, b) * 0.5f;
constant bool usual = all(uint2(a, b) == uint2(12, 5));
constant uint chunks = (a + b - 1) / b;
constant bool wide = max(a, b) > 10;

kernel void worked_out(device uint *o [[buffer(0)]], constant uint &extra [[buffer(1), function_constant(wide)]],
                       uint i [[thread_index_in_threadgroup]]) {
    if (i) return;
    o[0] = most;
    o[1] = uint(apart);
    o[2] = held;
    o[3] = groups;
    o[4] = as_type<uint>(inverse);
    o[5] = as_type<ushort>(narrow);
    o[6] = uint(tens);
    o[7] = as_type<uint>(power);
    o[8] = leading;
    o[9] = high;
    o[10] = turned;
    o[11] = pair.x;
    o[12] = pair.y;
    o[13] = as_type<uint>(halves.x);
    o[14] = as_type<uint>(halves.y);
    o[15] = usual;
    o[16] = b ? chunks : 0;
    o[17] = wide ? extra : 0;
}
