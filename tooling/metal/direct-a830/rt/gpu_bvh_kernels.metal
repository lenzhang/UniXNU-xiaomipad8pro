// SPDX-License-Identifier: MIT
#include <metal_stdlib>
using namespace metal;
#include "gpu_bvh.hpp"

namespace {

constant constexpr uint node_words = 16;
constant constexpr uint record_words = 32;
constant constexpr uint bounds_words = 7;
constant constexpr uint type_tlas = 1u << 24;
constant constexpr uint type_leaf = 1u << 25;
constant constexpr uint type_nonopaque = 1u << 26;
constant constexpr uint type_aabb = 1u << 27;
constant constexpr uint all_opaque = 1u << 2;
constant constexpr uint all_nonopaque = 1u << 3;
constant constexpr uint all_aabb = 1u << 6;
constant constexpr uint invalid = ~0u;
constant constexpr uint infinity_bits = 0x7f800000;

struct Bounds {
    uint3 lo, hi;
    uint flags;
};

uint ordered(uint bits)
{
    return bits ^ (bits >> 31 ? 0xffffffff : 0x80000000);
}

uint canonical(uint bits)
{
    return (bits & 0x7fffffff) ? bits : 0;
}

uint3 canonical(uint3 bits)
{
    return uint3(canonical(bits.x), canonical(bits.y), canonical(bits.z));
}

uint bmin(uint a, uint b) { return ordered(a) < ordered(b) ? a : b; }
uint bmax(uint a, uint b) { return ordered(a) > ordered(b) ? a : b; }

uint3 bmin(uint3 a, uint3 b)
{
    return uint3(bmin(a.x, b.x), bmin(a.y, b.y), bmin(a.z, b.z));
}

uint3 bmax(uint3 a, uint3 b)
{
    return uint3(bmax(a.x, b.x), bmax(a.y, b.y), bmax(a.z, b.z));
}

uint3 load3(device const uint* buffer, uint offset)
{
    return uint3(buffer[offset], buffer[offset + 1], buffer[offset + 2]);
}

void store3(device uint* buffer, uint offset, uint3 v)
{
    buffer[offset] = v.x;
    buffer[offset + 1] = v.y;
    buffer[offset + 2] = v.z;
}

bool finite(uint3 bits)
{
    return all((bits & 0x7fffffff) < infinity_bits);
}

bool valid_box(uint3 lo, uint3 hi)
{
    return finite(lo) && finite(hi) && ordered(lo.x) <= ordered(hi.x) &&
           ordered(lo.y) <= ordered(hi.y) && ordered(lo.z) <= ordered(hi.z);
}

Bounds load_bounds(device const uint* buffer, uint offset)
{
    return {load3(buffer, offset), load3(buffer, offset + 3), buffer[offset + 6]};
}

void store_bounds(device uint* buffer, uint offset, Bounds box)
{
    store3(buffer, offset, box.lo);
    store3(buffer, offset + 3, box.hi);
    buffer[offset + 6] = box.flags;
}

Bounds empty_bounds(uint flags)
{
    return {uint3(infinity_bits), uint3(0xff800000), flags};
}

Bounds combine(Bounds a, Bounds b)
{
    return {bmin(a.lo, b.lo), bmax(a.hi, b.hi), a.flags | b.flags};
}

uint vertex_index(device const uint* indices, GpuBvhParameters p, uint i)
{
    if (!p.index_kind)
        return i;
    if (p.index_kind == 2)
        return indices[p.index_offset / 4 + i];
    const uint halfword = p.index_offset / 2 + i;
    return (indices[halfword / 2] >> (16 * (halfword & 1))) & 0xffff;
}

struct GeometryLeaf {
    uint3 a, b, c;
    Bounds box;
};

GeometryLeaf geometry_leaf(device const uint* data, device const uint* indices,
                           GpuBvhParameters p, uint i)
{
    GeometryLeaf result{uint3(0), uint3(0), uint3(0), empty_bounds(invalid)};
    if (i >= p.count)
        return result;
    const uint start = p.data_offset / 4;
    const uint stride = p.stride / 4;
    if (p.kind == 1) {
        result.a = load3(data, start + i * stride);
        result.b = load3(data, start + i * stride + 3);
        const uint3 lo = canonical(result.a), hi = canonical(result.b);
        if (valid_box(lo, hi))
            result.box = {lo, hi, 0};
        return result;
    }

    const uint a = vertex_index(indices, p, 3 * i);
    const uint b = vertex_index(indices, p, 3 * i + 1);
    const uint c = vertex_index(indices, p, 3 * i + 2);
    if (max(a, max(b, c)) >= p.vertices)
        return result;
    result.a = load3(data, start + a * stride);
    result.b = load3(data, start + b * stride);
    result.c = load3(data, start + c * stride);
    if (finite(result.a) && finite(result.b) && finite(result.c)) {
        const uint3 va = canonical(result.a), vb = canonical(result.b), vc = canonical(result.c);
        result.box = {bmin(va, bmin(vb, vc)), bmax(va, bmax(vb, vc)), 0};
    }
    return result;
}

uint geometry_type(GpuBvhParameters p)
{
    return type_leaf | (p.opaque ? 0 : type_nonopaque) | (p.kind == 1 ? type_aabb : 0);
}

void write_leaf(device uint* dst, uint offset, uint id, uint3 a, uint3 b, uint3 c,
                uint geometry, uint flags)
{
    dst[offset] = id;
    store3(dst, offset + 1, a);
    store3(dst, offset + 4, b);
    store3(dst, offset + 7, c);
    dst[offset + 10] = geometry;
    dst[offset + 11] = 0;
    dst[offset + 12] = 0;
    dst[offset + 13] = 0;
    dst[offset + 14] = 0;
    dst[offset + 15] = flags;
}

ulong address(uint lo, uint hi) { return ulong(lo) | (ulong(hi) << 32); }

ulong load_address(device const uint* data, uint offset)
{
    return address(data[offset], data[offset + 1]);
}

void store_address(device uint* data, uint offset, ulong value)
{
    data[offset] = uint(value);
    data[offset + 1] = uint(value >> 32);
}

ulong destination_address(GpuBvhParameters p) { return address(p.destination_lo, p.destination_hi); }
ulong source_address(GpuBvhParameters p) { return address(p.source_lo, p.source_hi); }

bool valid_image(device const uint* data, ulong expected, uint max_bytes)
{
    const ulong size = load_address(data, 12);
    const ulong self = load_address(data, 20);
    const ulong root = load_address(data, 6);
    return self == expected && size <= max_bytes && size >= 256 &&
           root >= self && root - self >= 192 && (root - self) % 64 == 0 &&
           root - self <= size - 64 && (size - (root - self)) % 64 == 0;
}

bool valid_refit(device const uint* dst, GpuBvhParameters p)
{
    const ulong base = destination_address(p);
    return load_address(dst, 20) == base && load_address(dst, 6) == base + ulong(p.root) * 4 &&
           load_address(dst, 12) == p.words * 4 && !load_address(dst, 18) &&
           (p.count || dst[p.root + 15] == 0);
}

// Scale tiny floats before arithmetic so flush-to-zero does not erase input
// bits in a subnormal BVH extent. The equivalent normal value is exact.
float scale_tiny(uint bits)
{
    const uint mag = bits & 0x7fffffff;
    if (mag < 0x00800000) {
        const float value = float(mag) * 0x1p-117f;
        return bits >> 31 ? -value : value;
    }
    return as_type<float>(bits + (32u << 23));
}

uint positive_distance(uint x, uint base)
{
    if (ordered(x) <= ordered(base))
        return 0;
    if (((x | base) & 0x7fffffff) < 0x20000000) {
        const uint scaled = as_type<uint>(scale_tiny(x) - scale_tiny(base));
        const uint e = scaled >> 23;
        if (e > 32)
            return scaled - (32u << 23);
        const uint shift = 33 - e;
        if (shift > 24)
            return 0;
        return ((scaled & 0x7fffff) | 0x800000) >> shift;
    }
    return as_type<uint>(as_type<float>(x) - as_type<float>(base));
}

uint round_distance(uint x, uint base, bool upper)
{
    if (ordered(x) <= ordered(base))
        return 0;
    const uint bits = positive_distance(x, base);
    if (bits >= infinity_bits)
        return infinity_bits;
    return upper ? bits + 1 : max(bits, 1u) - 1;
}

uint mantissa(uint delta, uint exponent, bool upper)
{
    if (!delta)
        return 0;
    const uint e = delta >> 23;
    const uint shift = 16 + exponent - max(1u, e);
    const uint sig = (delta & 0x7fffff) | (e ? 0x800000 : 0);
    if (shift >= 32)
        return upper ? 1 : 0;
    return (sig + (upper ? (1u << shift) - 1 : 0)) >> shift;
}

uint bfloat_floor(uint bits) { return (bits + (bits >> 31 ? 0xffff : 0)) >> 16; }

uint shared_exponent(uint hi, uint base)
{
    const uint extent = round_distance(hi, base, true);
    return extent ? max(1u, (extent + 0xffff) >> 23) : 0;
}

uint pack24(uint3 v) { return v.x | (v.y << 8) | (v.z << 16); }

uint2 quantized_child(device const uint* scratch, uint first, uint count, uint i,
                      uint3 base, uint3 exp)
{
    if (i >= count)
        return uint2(0x00ffffff, 0);
    const Bounds b = load_bounds(scratch, first + i * bounds_words);
    const uint3 lo(mantissa(round_distance(b.lo.x, base.x, false), exp.x, false),
                   mantissa(round_distance(b.lo.y, base.y, false), exp.y, false),
                   mantissa(round_distance(b.lo.z, base.z, false), exp.z, false));
    const uint3 hi(mantissa(round_distance(b.hi.x, base.x, true), exp.x, true),
                   mantissa(round_distance(b.hi.y, base.y, true), exp.y, true),
                   mantissa(round_distance(b.hi.z, base.z, true), exp.z, true));
    return uint2(pack24(lo), pack24(hi));
}

void write_node(device uint* dst, uint offset, uint first, uint child_count, bool top,
                device const uint* scratch, uint child_bounds, uint3 bases, uint3 exp)
{
    dst[offset] = first;
    dst[offset + 1] = bases.x | (bases.y << 16);
    const uint3 base = bases << 16;
    uint carry = bases.z;
    for (uint i = 0; i < 4; ++i) {
        const uint2 a = quantized_child(scratch, child_bounds, child_count, 2 * i, base, exp);
        const uint2 b = quantized_child(scratch, child_bounds, child_count, 2 * i + 1, base, exp);
        dst[offset + 2 + 3 * i] = carry | (a.x << 16);
        dst[offset + 3 + 3 * i] = (a.x >> 16) | (a.y << 8);
        dst[offset + 4 + 3 * i] = b.x | (b.y << 24);
        carry = b.y >> 8;
    }
    dst[offset + 14] = carry | (exp.x << 16) | (exp.y << 24);
    dst[offset + 15] = exp.z | (child_count << 8) | (top ? type_tlas : 0);
}

Bounds child_union(device const uint* scratch, GpuBvhParameters p, uint i)
{
    Bounds box = empty_bounds(0);
    const uint start = i * 8;
    const uint count = min(8u, p.child_count - start);
    for (uint c = 0; c < count; ++c)
        box = combine(box, load_bounds(scratch, p.child_bounds + (start + c) * bounds_words));
    return box;
}

uint spread(uint x)
{
    x = (x | (x << 16)) & 0x030000ff;
    x = (x | (x << 8)) & 0x0300f00f;
    x = (x | (x << 4)) & 0x030c30c3;
    return (x | (x << 2)) & 0x09249249;
}

float product(float a, float b)
{
    const uint ab = as_type<uint>(a), bb = as_type<uint>(b);
    if ((ab & 0x7fffffff) < 0x00800000)
        return (scale_tiny(ab) * b) * 0x1p-32f;
    if ((bb & 0x7fffffff) < 0x00800000)
        return (a * scale_tiny(bb)) * 0x1p-32f;
    return a * b;
}

float outward(float x, bool upper)
{
    const uint bits = as_type<uint>(x);
    const uint mag = bits & 0x7fffffff;
    // Cover any arithmetic underflow even on implementations using FTZ.
    if (mag < 0x01000000)
        return x + (upper ? 0x1p-126f : -0x1p-126f);
    if (mag >= infinity_bits)
        return x;
    return as_type<float>(bits + ((bits >> 31) == uint(upper) ? -1u : 1u));
}

float bound_row(float4 row, uint3 ends, bool upper)
{
    float result = row.w;
    if (canonical(as_type<uint>(row.x)) && ends.x)
        result = outward(result + outward(product(row.x, as_type<float>(ends.x)), upper), upper);
    if (canonical(as_type<uint>(row.y)) && ends.y)
        result = outward(result + outward(product(row.y, as_type<float>(ends.y)), upper), upper);
    if (canonical(as_type<uint>(row.z)) && ends.z)
        result = outward(result + outward(product(row.z, as_type<float>(ends.z)), upper), upper);
    return result;
}

float2 transform_bounds(float4 row, float3 lo, float3 hi)
{
    const bool3 flipped = (as_type<uint3>(row.xyz) >> 31) != 0;
    return float2(bound_row(row, as_type<uint3>(select(lo, hi, flipped)), false),
                  bound_row(row, as_type<uint3>(select(hi, lo, flipped)), true));
}

void store_matrix_row(device uint* dst, uint offset, float4 row)
{
    store3(dst, offset, as_type<uint3>(row.xyz));
    dst[offset + 3] = as_type<uint>(row.w);
}

float max_abs(float3 row) { return max(abs(row.x), max(abs(row.y), abs(row.z))); }

Bounds make_instance(device uint* dst, device const uint* data, device const uint* heap,
                     device const uint* indices, GpuBvhParameters p, uint i)
{
    const uint record = record_words * (1 + i);
    const uint in = (p.data_offset + i * p.stride) / 4;
    ulong blas;
    if (p.index_kind == 2) {
        blas = load_address(data, in + 16);
    } else {
        const uint index = data[in + 15];
        if (index >= p.index_count)
            return empty_bounds(invalid);
        blas = load_address(indices, p.index_offset / 4 + index * 2);
    }
    const ulong heap_address = source_address(p);
    if (blas < heap_address || blas % 256 || blas - heap_address > p.heap_bytes - 128)
        return empty_bounds(invalid);
    const uint offset = uint(blas - heap_address);
    const ulong target = destination_address(p);
    const ulong target_end = target + ulong(p.words) * 4;
    if (blas < target_end && target < blas + 128)
        return empty_bounds(invalid);
    device const uint* header = heap + offset / 4;
    if (!valid_image(header, blas, p.heap_bytes - offset) || load_address(header, 18))
        return empty_bounds(invalid);
    if (blas < target_end && target < blas + load_address(header, 12))
        return empty_bounds(invalid);

    // Metal descriptors store four packed columns of three floats.
    const float4 a = as_type<float4>(uint4(data[in], data[in + 3], data[in + 6], data[in + 9]));
    const float4 b = as_type<float4>(uint4(data[in + 1], data[in + 4], data[in + 7], data[in + 10]));
    const float4 c = as_type<float4>(uint4(data[in + 2], data[in + 5], data[in + 8], data[in + 11]));
    if (!all(isfinite(a)) || !all(isfinite(b)) || !all(isfinite(c)))
        return empty_bounds(invalid);
    const float3 scale(max_abs(a.xyz), max_abs(b.xyz), max_abs(c.xyz));
    if (any(scale == 0))
        return empty_bounds(invalid);
    const float3 x = a.xyz / scale.x, y = b.xyz / scale.y, z = c.xyz / scale.z;
    const float3 u = cross(y, z), v = cross(z, x), w = cross(x, y);
    const float determinant = dot(x, u);
    if (determinant == 0)
        return empty_bounds(invalid);
    const float3 r0 = (float3(u.x, v.x, w.x) / determinant) / scale;
    const float3 r1 = (float3(u.y, v.y, w.y) / determinant) / scale;
    const float3 r2 = (float3(u.z, v.z, w.z) / determinant) / scale;
    const float3 t(a.w, b.w, c.w);
    const float4 inv0(r0, -dot(r0, t)), inv1(r1, -dot(r1, t)), inv2(r2, -dot(r2, t));
    if (!all(isfinite(inv0)) || !all(isfinite(inv1)) || !all(isfinite(inv2)))
        return empty_bounds(invalid);

    const ulong root = load_address(header, 6);
    const uint relative_root = uint(root - blas);
    const uint options = data[in + 12] & 15;
    uint flag = header[8] & (all_opaque | all_nonopaque | all_aabb);
    if (options & (all_opaque | all_nonopaque))
        flag = (flag & all_aabb) | (options & (all_opaque | all_nonopaque));
    uint mask = data[in + 13] & 0xff;
    uint3 lo = canonical(load3(header, 0)), hi = canonical(load3(header, 3));
    if (valid_box(lo, hi)) {
        const float3 lower = as_type<float3>(lo), upper = as_type<float3>(hi);
        const float2 bx = transform_bounds(a, lower, upper);
        const float2 by = transform_bounds(b, lower, upper);
        const float2 bz = transform_bounds(c, lower, upper);
        lo = canonical(as_type<uint3>(float3(bx.x, by.x, bz.x)));
        hi = canonical(as_type<uint3>(float3(bx.y, by.y, bz.y)));
        if (!valid_box(lo, hi))
            return empty_bounds(invalid);
    } else {
        // A valid empty BLAS has an empty root and contributes no hits.
        if (header[relative_root / 4 + 15] != 0)
            return empty_bounds(invalid);
        lo = hi = canonical(as_type<uint3>(t));
        mask = 0;
    }

    store_address(dst, record, root);
    dst[record + 2] = p.index_kind == 0 ? i : data[in + 15 + uint(p.index_kind == 1)];
    dst[record + 3] = (data[in + 14] & 0xffffff) | (options << 24);
    store_matrix_row(dst, record + 4, inv0);
    store_matrix_row(dst, record + 8, inv1);
    store_matrix_row(dst, record + 12, inv2);
    dst[record + 16] = relative_root;
    dst[record + 17] = 0;
    dst[record + 18] = 0;
    dst[record + 19] = 0;
    store_matrix_row(dst, record + 20, a);
    store_matrix_row(dst, record + 24, b);
    store_matrix_row(dst, record + 28, c);
    return {lo, hi, (mask << 8) | flag};
}

} // namespace

kernel void bvh_geometry_bounds(device uint* scratch [[buffer(0)]],
                                device const uint* data [[buffer(2)]],
                                device const uint* indices [[buffer(3)]],
                                device const GpuBvhParameters* params [[buffer(4)]],
                                uint i [[thread_position_in_grid]])
{
    const auto p = *params;
    if (i < p.count)
        store_bounds(scratch, p.raw_bounds + i * bounds_words,
                     geometry_leaf(data, indices, p, i).box);
}

kernel void bvh_instance_bounds(device uint* scratch [[buffer(0)]], device uint* dst [[buffer(1)]],
                                device const uint* data [[buffer(2)]],
                                device const uint* heap [[buffer(3)]],
                                device const GpuBvhParameters* params [[buffer(4)]],
                                device const uint* indices [[buffer(5)]],
                                uint i [[thread_position_in_grid]])
{
    const auto p = *params;
    if (i < p.count)
        store_bounds(scratch, p.raw_bounds + i * bounds_words,
                     make_instance(dst, data, heap, indices, p, i));
}

kernel void bvh_reduce(device uint* scratch [[buffer(0)]],
                       device const GpuBvhParameters* params [[buffer(4)]],
                       uint i [[thread_position_in_grid]])
{
    const auto p = *params;
    if (i < p.level_count)
        store_bounds(scratch, (p.first + i) * bounds_words, child_union(scratch, p, i));
}

kernel void bvh_morton(device uint* scratch [[buffer(0)]],
                       device const GpuBvhParameters* params [[buffer(4)]],
                       uint i [[thread_position_in_grid]])
{
    const auto p = *params;
    if (i >= p.count)
        return;
    const Bounds scene = load_bounds(scratch, p.bounds);
    const Bounds b = load_bounds(scratch, p.raw_bounds + i * bounds_words);
    uint morton = 0;
    if (scene.flags != invalid && b.flags != invalid) {
        const float3 lower = as_type<float3>(scene.lo) * 0.5f;
        const float3 extent = as_type<float3>(scene.hi) * 0.5f - lower;
        const float3 center = as_type<float3>(b.lo) * 0.25f + as_type<float3>(b.hi) * 0.25f;
        const float3 size = select(float3(1), extent, extent > 0);
        const uint3 q = uint3(clamp((center - lower) / size, 0.0f, 1.0f) * 1023.0f);
        morton = spread(q.x) | (spread(q.y) << 1) | (spread(q.z) << 2);
    }
    scratch[p.keys_in + 2 * i] = morton;
    scratch[p.keys_in + 2 * i + 1] = i;
}

kernel void bvh_merge(device uint* scratch [[buffer(0)]],
                      device const GpuBvhParameters* params [[buffer(4)]],
                      uint i [[thread_position_in_grid]])
{
    const auto p = *params;
    if (i >= p.count)
        return;
    // Each key finds its rank in the neighboring run. Primitive ID is the
    // tie-breaker so equal Morton codes still write distinct output slots.
    const uint start = i / p.width * p.width;
    const bool right = (i & p.width) != 0;
    const uint other = right ? start - p.width : start + p.width;
    uint first = min(other, p.count);
    uint last = min(other + p.width, p.count);
    const uint key = scratch[p.keys_in + 2 * i];
    const uint id = scratch[p.keys_in + 2 * i + 1];
    while (first < last) {
        const uint mid = first + (last - first) / 2;
        const uint k = scratch[p.keys_in + 2 * mid];
        const uint j = scratch[p.keys_in + 2 * mid + 1];
        if (k < key || (k == key && j < id))
            first = mid + 1;
        else
            last = mid;
    }
    const uint rank = (start & ~(p.width)) + (i - start) + (first - min(other, p.count));
    scratch[p.keys_out + 2 * rank] = key;
    scratch[p.keys_out + 2 * rank + 1] = id;
}

kernel void bvh_encode_geometry(device uint* scratch [[buffer(0)]], device uint* dst [[buffer(1)]],
                                device const uint* data [[buffer(2)]],
                                device const uint* indices [[buffer(3)]],
                                device const GpuBvhParameters* params [[buffer(4)]],
                                uint i [[thread_position_in_grid]])
{
    const auto p = *params;
    if (i >= p.count)
        return;
    const uint node = p.leaf_first + i;
    const uint offset = p.root + node * node_words;
    const uint type = geometry_type(p);
    uint id = invalid;
    if (!p.refit)
        id = p.count == 1 ? 0u : scratch[p.keys_in + 2 * i + 1];
    else if (valid_refit(dst, p) && (dst[offset + 15] & ~type_nonopaque) == (type & ~type_nonopaque))
        id = dst[offset];
    const auto leaf = geometry_leaf(data, indices, p, id);
    store_bounds(scratch, node * bounds_words, leaf.box);
    write_leaf(dst, offset, id, leaf.a, leaf.b, leaf.c, p.geometry_id, type);
}

kernel void bvh_encode_instances(device uint* scratch [[buffer(0)]], device uint* dst [[buffer(1)]],
                                 device const GpuBvhParameters* params [[buffer(4)]],
                                 uint i [[thread_position_in_grid]])
{
    const auto p = *params;
    if (i >= p.count)
        return;
    const uint id = p.count == 1 ? 0u : scratch[p.keys_in + 2 * i + 1];
    const uint node = p.leaf_first + i;
    const Bounds box = load_bounds(scratch, p.raw_bounds + id * bounds_words);
    store_bounds(scratch, node * bounds_words, box);
    write_leaf(dst, p.root + node * node_words, id, box.lo, box.hi,
               uint3(box.flags, 0, 0), 0, type_leaf | type_tlas);
}

kernel void bvh_encode_level(device uint* scratch [[buffer(0)]], device uint* dst [[buffer(1)]],
                             device const GpuBvhParameters* params [[buffer(4)]],
                             uint i [[thread_position_in_grid]])
{
    const auto p = *params;
    if (i >= p.level_count)
        return;
    const uint node = p.first + i;
    const uint first = p.child_first + 8 * i;
    const uint count = min(8u, p.child_count - 8 * i);
    const uint child_bounds = p.child_bounds + 8 * i * bounds_words;
    Bounds box = child_union(scratch, p, i);
    if (box.flags != invalid) {
        const uint3 base(bfloat_floor(box.lo.x), bfloat_floor(box.lo.y), bfloat_floor(box.lo.z));
        const uint3 exp(shared_exponent(box.hi.x, base.x << 16),
                        shared_exponent(box.hi.y, base.y << 16),
                        shared_exponent(box.hi.z, base.z << 16));
        if (all(exp < 255) && finite(base << 16)) {
            write_node(dst, p.root + node * node_words, first, count, p.kind == 2,
                       scratch, child_bounds, base, exp);
            for (uint c = 0; c < count; ++c)
                dst[p.root - (first + c + 1)] = node;
        } else {
            box.flags = invalid;
        }
    }
    store_bounds(scratch, node * bounds_words, box);
}

kernel void bvh_header(device const uint* scratch [[buffer(0)]], device uint* dst [[buffer(1)]],
                       device const GpuBvhParameters* params [[buffer(4)]],
                       uint i [[thread_position_in_grid]])
{
    if (i)
        return;
    const auto p = *params;
    const bool top = p.kind == 2;
    Bounds box = p.count ? load_bounds(scratch, 0) : empty_bounds(0);
    const bool failed = box.flags == invalid || (p.refit && !valid_refit(dst, p));
    if (!p.count || failed) {
        box = empty_bounds(0);
        write_node(dst, p.root, 0, 0, top, scratch, 0, uint3(0), uint3(0));
    }

    // Clear alignment padding and make instance record zero readable for an
    // empty TLAS (the ray-query miss path may access it).
    const uint nodes = (p.words - p.root) / node_words;
    for (uint w = record_words * (1 + p.records); w < p.root - nodes; ++w)
        dst[w] = 0;
    if (failed && top)
        for (uint w = record_words; w < 2 * record_words; ++w)
            dst[w] = 0;
    dst[p.root - 1] = invalid;

    const ulong base = destination_address(p);
    const uint bytes = failed ? 0u : p.words * 4;
    store3(dst, 0, box.lo);
    store3(dst, 3, box.hi);
    store_address(dst, 6, base + ulong(p.root) * 4);
    dst[8] = top || !p.count ? all_opaque | all_nonopaque : (p.opaque ? all_opaque : all_nonopaque);
    if (p.count && p.kind == 1)
        dst[8] |= all_aabb;
    dst[9] = bytes / 2048 + uint(bytes % 2048 != 0);
    dst[10] = dst[11] = 1;
    store_address(dst, 12, bytes);
    store_address(dst, 14, bytes ? ulong(bytes) + 8 * ulong(p.records) : 0);
    store_address(dst, 16, bytes ? bytes - 56 : 0);
    store_address(dst, 18, failed ? 0u : p.records);
    store_address(dst, 20, base);
    for (uint w = 22; w < record_words; ++w)
        dst[w] = 0;
}

kernel void bvh_copy_grid(device uint* grid [[buffer(0)]], device const uint* src [[buffer(2)]],
                          device const GpuBvhParameters* params [[buffer(4)]],
                          uint i [[thread_position_in_grid]])
{
    if (i)
        return;
    const auto p = *params;
    uint groups = 1;
    if (valid_image(src, source_address(p), min(p.source_words, p.destination_words) * 4)) {
        const uint bytes = src[12];
        // The source may be GPU-written or supplied by the caller. Derive the
        // dispatch count from its bounded extent before handing it to CP.
        groups = bytes / 2048 + uint(bytes % 2048 != 0);
    }
    store3(grid, 0, uint3(groups, 1, 1));
}

kernel void bvh_copy(device uint* dst [[buffer(1)]], device const uint* src [[buffer(2)]],
                     device const GpuBvhParameters* params [[buffer(4)]],
                     uint i [[thread_position_in_grid]])
{
    const auto p = *params;
    const ulong base = source_address(p);
    const ulong target = destination_address(p);
    if (!valid_image(src, base, min(p.source_words, p.destination_words) * 4)) {
        if (i == 0) {
            for (uint w = 0; w < record_words; ++w)
                dst[w] = 0;
            const uint root = record_words + node_words;
            store_address(dst, 6, target + ulong(root) * 4);
            store_address(dst, 20, target);
            dst[root - 1] = invalid;
            write_node(dst, root, 0, 0, false, src, 0, uint3(0), uint3(0));
        }
        return;
    }
    const uint words = src[12] / 4;
    const ulong root = target + (load_address(src, 6) - base);
    const uint first = i * 8;
    for (uint w = first; w < min(first + 8, words); ++w) {
        uint value = src[w];
        if (w == 6)
            value = uint(root);
        else if (w == 7)
            value = uint(root >> 32);
        else if (w == 20)
            value = p.destination_lo;
        else if (w == 21)
            value = p.destination_hi;
        dst[w] = value;
    }
}
