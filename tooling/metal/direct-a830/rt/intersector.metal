// SPDX-License-Identifier: MIT
#include <metal_stdlib>
#include <metal_raytracing>
using namespace metal;
using namespace metal::raytracing;

struct Ray {
    packed_float3 origin;
    float tmin;
    packed_float3 direction;
    float tmax;
    uint mask;
};

struct Hit {
    float t, u, v;
    uint type, primitive, instance, user;
    float object_x, object_y, object_z;
};

static_assert(sizeof(Ray) == 36 && sizeof(Hit) == 40, "ray and hit record layout");

kernel void trace_primitive(device const Ray* input [[buffer(0)]],
                            primitive_acceleration_structure scene [[buffer(7)]],
                            device Hit* output [[buffer(1)]],
                            uint tid [[thread_position_in_grid]])
{
    Ray in = input[tid];
    intersector<triangle_data> query;
    query.assume_geometry_type(geometry_type::triangle);
    auto hit = query.intersect(ray(in.origin, in.direction, in.tmin, in.tmax), scene);
    output[tid].type = uint(hit.type);
    output[tid].t = hit.distance;
    output[tid].u = hit.triangle_barycentric_coord.x;
    output[tid].v = hit.triangle_barycentric_coord.y;
    output[tid].primitive = hit.primitive_id;
}

kernel void trace_instanced(device const Ray* input [[buffer(0)]],
                            instance_acceleration_structure scene [[buffer(7)]],
                            device Hit* output [[buffer(1)]],
                            uint tid [[thread_position_in_grid]])
{
    Ray in = input[tid];
    intersector<triangle_data, instancing, world_space_data> query;
    query.assume_geometry_type(geometry_type::triangle);
    auto hit = query.intersect(ray(in.origin, in.direction, in.tmin, in.tmax), scene, in.mask);
    output[tid].type = uint(hit.type);
    output[tid].t = hit.distance;
    output[tid].u = hit.triangle_barycentric_coord.x;
    output[tid].v = hit.triangle_barycentric_coord.y;
    output[tid].primitive = hit.primitive_id;
    output[tid].instance = hit.instance_id;
    output[tid].user = hit.user_instance_id;
    float3 object_origin = hit.world_to_object_transform * float4(float3(in.origin), 1.0f);
    output[tid].object_x = object_origin.x;
    output[tid].object_y = object_origin.y;
    output[tid].object_z = object_origin.z;
}

struct Path {
    uint rays, hits;
    float radiance;
};

static_assert(sizeof(Path) == 12, "path record layout");

static float random01(thread uint& state)
{
    state = 1664525u * state + 1013904223u;
    return float(state >> 8) * (1.0f / 16777216.0f);
}

kernel void trace_paths(device Path* output [[buffer(1)]],
                        instance_acceleration_structure scene [[buffer(7)]],
                        uint tid [[thread_position_in_grid]])
{
    uint rng = tid + 1;
    float3 origin = float3(random01(rng) - 0.5f, random01(rng) - 0.5f, 0.5f);
    float3 direction = float3(0.0f, 0.0f, -1.0f);
    float weight = 1.0f;
    Path path = {0, 0, 0.0f};
    intersector<triangle_data, instancing> query;
    query.assume_geometry_type(geometry_type::triangle);
    for (uint bounce = 0; bounce < 4; ++bounce) {
        ++path.rays;
        auto hit = query.intersect(ray(origin, direction, 0.001f, 20.0f), scene, 0xffu);
        if (hit.type != intersection_type::triangle) {
            path.radiance += 0.25f * weight;
            break;
        }
        ++path.hits;
        path.radiance += weight * (0.1f + 0.2f * hit.triangle_barycentric_coord.x);
        weight *= 0.7f;
        origin += direction * hit.distance;
        direction = normalize(float3(random01(rng) - 0.5f, random01(rng) - 0.5f,
                                     direction.z < 0.0f ? 1.0f : -1.0f));
    }
    output[tid].rays = path.rays;
    output[tid].hits = path.hits;
    output[tid].radiance = path.radiance;
}

kernel void trace_to_texture(constant float4& camera [[buffer(4)]],
                             instance_acceleration_structure scene [[buffer(7)]],
                             texture2d<float, access::write> output [[texture(7)]],
                             uint2 pixel [[thread_position_in_grid]],
                             uint2 grid [[threads_per_grid]])
{
    if (any(pixel >= grid))
        return;
    float2 xy = camera.xy + (float2(pixel) + 0.5f) * camera.w;
    ray primary(float3(xy, camera.z), float3(0.0f, 0.0f, -1.0f), 0.001f, 20.0f);
    intersector<triangle_data, instancing> query;
    query.assume_geometry_type(geometry_type::triangle);
    auto hit = query.intersect(primary, scene, 0xffu);
    float4 rgba(0.125f, 0.25f, 0.5f, 1.0f);
    if (hit.type == intersection_type::triangle)
        rgba = float4(hit.triangle_barycentric_coord, 0.25f * hit.distance, 1.0f);
    output.write(rgba, pixel);
}
