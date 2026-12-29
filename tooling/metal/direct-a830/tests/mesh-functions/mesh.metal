// SPDX-License-Identifier: MIT
#include <metal_stdlib>
using namespace metal;

struct Payload {
    float4 origin[4];
    uint count;
};
struct V {
    float4 position [[position]];
    float2 uv;
};
struct P {
    float4 color [[flat]];
    uint slice [[render_target_array_index]];
};
using Quad = mesh<V, P, 4, 2, topology::triangle>;

[[object, max_total_threads_per_threadgroup(4), max_total_threadgroups_per_mesh_grid(16)]]
void quads_object(object_data Payload& out [[payload]], mesh_grid_properties grid,
                  constant float4* origins [[buffer(0)]], uint3 group [[threadgroup_position_in_grid]],
                  uint lane [[thread_index_in_threadgroup]])
{
    out.origin[lane & 3] = origins[group.x * 4 + (lane & 3)];
    if (lane == 0) {
        out.count = 4;
        grid.set_threadgroups_per_grid(uint3(4, 1, 1));
    }
}

static void fill(Quad out, float4 origin, uint slice)
{
    for (uint i = 0; i < 4; ++i) {
        const float2 corner(i & 1, i >> 1);
        out.set_vertex(i, V{origin + float4(corner * 0.25f, 0, 0), corner});
    }
    const uchar index[6] = {0, 1, 2, 2, 1, 3};
    for (uint i = 0; i < 6; ++i)
        out.set_index(i, index[i]);
    out.set_primitive(0, P{float4(1, 0, 0, 1), slice});
    out.set_primitive(1, P{float4(0, 1, 0, 1), slice});
    out.set_primitive_count(2);
}

[[mesh, max_total_threads_per_threadgroup(1)]]
void quads_mesh(Quad out, const object_data Payload& in [[payload]], constant uint& slice [[buffer(2)]],
                uint3 group [[threadgroup_position_in_grid]])
{
    fill(out, in.origin[group.x & 3], slice);
}

[[mesh, max_total_threads_per_threadgroup(1)]]
void alone_mesh(Quad out, constant float4* origins [[buffer(0)]], uint3 group [[threadgroup_position_in_grid]])
{
    fill(out, origins[group.x], 0);
}

// Uses the slots Direct keeps for the draw's own buffers.
[[mesh, max_total_threads_per_threadgroup(1)]]
void taken_mesh(Quad out, constant float4* origins [[buffer(29)]], uint3 group [[threadgroup_position_in_grid]])
{
    fill(out, origins[group.x], 0);
}

struct In {
    V vertex_;
    P primitive_;
};
fragment float4 quads_fragment(In in [[stage_in]])
{
    return in.primitive_.color * float4(in.vertex_.uv, 1, 1);
}
