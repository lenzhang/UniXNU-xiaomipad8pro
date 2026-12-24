// SPDX-License-Identifier: MIT
#include <metal_stdlib>
using namespace metal;

kernel void order_write_3d(texture3d<float, access::write> target [[texture(0)]],
                           uint3 i [[thread_position_in_grid]])
{
    target.write(float4(i.xyzz), i);
}

kernel void order_write_array(texture2d_array<float, access::write> target [[texture(0)]],
                              uint3 i [[thread_position_in_grid]])
{
    target.write(float4(i.xyzz), i.xy, i.z);
}

// The same write through an argument buffer: a bindless store in ir3.
struct OrderHeap {
    texture3d<float, access::write> target [[id(0)]];
};
kernel void order_write_heap_3d(constant OrderHeap& heap [[buffer(0)]],
                                uint3 i [[thread_position_in_grid]])
{
    heap.target.write(float4(i.xyzz), i);
}

kernel void order_write_2d(texture2d<float, access::write> target [[texture(0)]],
                           uint3 i [[thread_position_in_grid]])
{
    target.write(float4(i.xyzz), i.xy);
}

kernel void order_read_3d(texture3d<float, access::read> source [[texture(0)]],
                          texture2d<float, access::write> target [[texture(1)]],
                          uint3 i [[thread_position_in_grid]])
{
    target.write(source.read(i), i.xy);
}
