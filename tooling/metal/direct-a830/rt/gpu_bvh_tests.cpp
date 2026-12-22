/* SPDX-License-Identifier: MIT */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include "bvh_layout.hpp"
#include "gpu_bvh.hpp"
#include "transport.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <fstream>
#include <iostream>
#include <limits>
#include <source_location>
#include <stdexcept>

using namespace piano::a830;
using namespace piano::a830::rt;

namespace {

using BvhPoint = piano::a830::rt::Point;
using Grid = piano::a830::Size;

void require(bool success, const char* expression,
             std::source_location loc = std::source_location::current())
{
    if (!success)
        throw std::runtime_error(std::string(expression) + " at line " + std::to_string(loc.line()));
}

#define REQUIRE(expression) require(bool(expression), #expression)

template<class F>
void rejects(F operation)
{
    try {
        operation();
    } catch (const std::invalid_argument&) {
        return;
    }
    throw std::runtime_error("invalid GPU BVH range or extent accepted");
}

GpuBvhBuffer full(Buffer buffer)
{
    return {buffer, 0, buffer.contents().size()};
}

void check_sizes()
{
    size_t checked = 0;
    Sizes previous_blas{}, previous_tlas{};
    for (uint32_t count = 0; count <= 10000; ++count) {
        const auto blas = query_blas_sizes(count);
        const auto tlas = query_tlas_sizes(count);
        REQUIRE(blas.acceleration_structure_bytes >= previous_blas.acceleration_structure_bytes);
        REQUIRE(blas.build_scratch_bytes >= previous_blas.build_scratch_bytes);
        REQUIRE(blas.refit_scratch_bytes >= previous_blas.refit_scratch_bytes);
        REQUIRE(tlas.acceleration_structure_bytes >= previous_tlas.acceleration_structure_bytes);
        REQUIRE(tlas.build_scratch_bytes >= previous_tlas.build_scratch_bytes);
        REQUIRE(blas.refit_scratch_bytes <= blas.build_scratch_bytes);
        for (const auto sizes : {blas, tlas}) {
            REQUIRE(sizes.acceleration_structure_bytes && sizes.build_scratch_bytes);
            REQUIRE((sizes.acceleration_structure_bytes | sizes.build_scratch_bytes |
                     sizes.refit_scratch_bytes) % 256 == 0);
        }
        previous_blas = blas;
        previous_tlas = tlas;
        ++checked;
    }
    REQUIRE(query_blas_sizes(1).acceleration_structure_bytes == 256);
    REQUIRE(query_blas_sizes(7).acceleration_structure_bytes == 768);
    REQUIRE(query_tlas_sizes(0).acceleration_structure_bytes == 512);
    rejects([] { query_blas_sizes(UINT32_MAX); });
    rejects([] { query_tlas_sizes(UINT32_MAX); });

    GpuBvhRanges ranges{};
    const GpuGeometry indexed{.count = 7, .data_offset = 12, .stride = 20,
                              .index_kind = IndexKind::uint16, .index_offset = 2};
    ranges[bvh_scratch] = {0x100000000, 768};
    ranges[bvh_dst] = {0x200000000, 768};
    ranges[bvh_input] = {0x300000000, 128};
    ranges[bvh_aux] = {0x400000000, 44};
    REQUIRE(!plan_blas(indexed, ranges).empty());
    const auto singleton = plan_blas({1}, ranges);
    REQUIRE(singleton.size() == 2);
    REQUIRE(singleton.front().kernel == GpuBvhKernel::encode_geometry);
    REQUIRE(singleton.back().kernel == GpuBvhKernel::header);
    auto tlas_ranges = ranges;
    tlas_ranges[bvh_aux].bytes = 256;
    const auto instance = plan_tlas({1}, tlas_ranges);
    REQUIRE(instance.size() == 3);
    REQUIRE(instance.front().kernel == GpuBvhKernel::instance_bounds);
    REQUIRE(instance[1].kernel == GpuBvhKernel::encode_instances);
    REQUIRE(instance.back().kernel == GpuBvhKernel::header);
    auto broken = ranges;
    broken[bvh_aux].bytes -= 4;
    rejects([&] { plan_blas(indexed, broken); });
    broken = ranges;
    broken[bvh_dst].bytes -= 4;
    rejects([&] { plan_blas(indexed, broken); });
    broken = ranges;
    broken[bvh_scratch].bytes = 4;
    rejects([&] { plan_blas(indexed, broken); });
    broken = ranges;
    broken[bvh_dst].address += 4;
    rejects([&] { plan_blas(indexed, broken); });
    broken = ranges;
    broken[bvh_input].address = broken[bvh_dst].address + 256;
    rejects([&] { plan_blas(indexed, broken); });
    broken = ranges;
    broken[bvh_input].address = UINT64_MAX - 3;
    rejects([&] { plan_blas(indexed, broken); });
    broken = ranges;
    broken[bvh_input] = broken[bvh_dst];
    rejects([&] { plan_as_copy(broken); });
    std::cout << "size pairs=" << checked << " checked overflow, alignment, overlap and capacity\n";
}

std::vector<std::byte> load_file(const char* file)
{
    std::ifstream stream(file, std::ios::binary | std::ios::ate);
    REQUIRE(stream);
    const auto bytes = stream.tellg();
    REQUIRE(bytes > 0);
    std::vector<std::byte> result(static_cast<size_t>(bytes));
    stream.seekg(0);
    REQUIRE(stream.read(reinterpret_cast<char*>(result.data()), bytes));
    return result;
}

void check_mock(const char* file)
{
    struct Trace { Grid copy_grid{}; size_t dispatches = 0; } trace;
    const detail::MockOptions options{.context = &trace,
        .complete = +[](void* context, const detail::MockDispatch& dispatch) {
            auto& trace = *static_cast<Trace*>(context);
            ++trace.dispatches;
            const auto params = dispatch.arguments[bvh_params].bytes;
            if (params.size() != sizeof(GpuBvhParameters) ||
                !read_record<GpuBvhParameters>(params, 0).source_words)
                return;
            const auto grid = dispatch.arguments[bvh_scratch].bytes;
            if (grid.size() == sizeof(Grid)) {
                // The mock does not execute shaders. Supply the grid from a
                // fixture to observe the independently decoded indirect packet.
                const Grid fixture{3, 1, 1};
                std::memcpy(grid.data(), fixture.data(), sizeof(fixture));
            } else {
                trace.copy_grid = dispatch.groups;
            }
        }};
    auto engine = detail::make_mock_engine(options);
    REQUIRE(engine->backend() == Backend::mock);
    const auto air = load_file(file);
    for (unsigned i = 0; i < unsigned(GpuBvhKernel::count); ++i) {
        const auto name = gpu_bvh_entry(static_cast<GpuBvhKernel>(i));
        const auto pipeline = engine->compile_air(air, name, {gpu_bvh_threads, 1, 1});
        REQUIRE(pipeline.thread_execution_width() == 64 && pipeline.binary_bytes() &&
                pipeline.uses_physical_addresses());
        std::cout << name << " wave=64 machine_bytes=" << pipeline.binary_bytes() << '\n';
    }

    GpuBvhBuilder build(*engine, air);
    const GpuGeometry geometry{.count = 10000, .stride = 16, .index_kind = IndexKind::uint32};
    const auto blas_sizes = query_blas_sizes(geometry.count);
    const GpuInstances instances{.count = 17};
    const auto tlas_sizes = query_tlas_sizes(instances.count);
    auto data = full(engine->allocate(geometry.count * 16));
    auto indices = full(engine->allocate(geometry.count * 12));
    auto blas_scratch = full(engine->allocate(blas_sizes.build_scratch_bytes));
    auto tlas_scratch = full(engine->allocate(tlas_sizes.build_scratch_bytes));
    const auto heap = full(engine->allocate(blas_sizes.acceleration_structure_bytes +
                                            tlas_sizes.acceleration_structure_bytes));
    const GpuBvhBuffer blas{heap.buffer, 0, blas_sizes.acceleration_structure_bytes};
    const GpuBvhBuffer tlas{heap.buffer, blas.bytes, tlas_sizes.acceleration_structure_bytes};
    auto descriptors = full(engine->allocate(instances.count * instances.stride));
    auto copy = full(engine->allocate(tlas.bytes));

    const auto rs = [](const GpuBvhBuffer& v) {
        return GpuBvhRange{v.buffer.gpu_address() + v.offset, v.bytes};
    };
    GpuBvhRanges ranges{rs(blas_scratch), rs(blas), rs(data), rs(indices)};
    const auto expected = plan_blas(geometry, ranges).size() + plan_blas_refit(geometry, ranges).size() +
        plan_tlas(instances, GpuBvhRanges{rs(tlas_scratch), rs(tlas), rs(descriptors), rs(heap)}).size() + 2;
    build.gpu_build_blas(geometry, data, indices, blas_scratch, blas);
    build.gpu_refit_blas(geometry, data, indices, blas_scratch, blas);
    build.gpu_build_tlas(instances, descriptors, heap, {}, tlas_scratch, tlas);
    REQUIRE(engine->wait(build.gpu_copy_as(tlas, copy)));
    const auto stats = engine->queue_stats();
    REQUIRE(stats.submitted == 4 && !stats.in_flight && stats.peak_in_flight == queue_depth);
    REQUIRE(trace.dispatches == expected);
    REQUIRE(trace.copy_grid == (Grid{3, 1, 1}));
    REQUIRE(blas.buffer.gpu_address() > UINT32_MAX && copy.buffer.gpu_address() > UINT32_MAX);
    REQUIRE(engine->device_status().faults == 0);
    std::cout << "ABI v5 mock dispatches=" << trace.dispatches << " submissions=" << stats.submitted
              << " kernels=" << unsigned(GpuBvhKernel::count)
              << " peak_in_flight=" << stats.peak_in_flight << '\n';
}

struct MetalBuffer {
    id<MTLBuffer> buffer = nil;
    Buffer mapping;
    size_t offset = 0;
    size_t bytes = 0;

    MetalBuffer view(size_t start, size_t length) const
    {
        REQUIRE(start <= bytes && length <= bytes - start);
        return {buffer, mapping, offset + start, length};
    }

    std::span<std::byte> contents() const
    {
        REQUIRE(buffer.contents);
        return {static_cast<std::byte*>(buffer.contents) + offset, bytes};
    }

    GpuBvhRange range() const { return {mapping.gpu_address() + offset, bytes}; }
};

using MetalBindings = std::array<MetalBuffer, bvh_slot_count>;

GpuBvhRanges ranges(const MetalBindings& bindings)
{
    GpuBvhRanges result{};
    for (size_t i = 0; i < bindings.size(); ++i)
        result[i] = bindings[i].range();
    return result;
}

struct MetalHost {
    explicit MetalHost(const char* file) : addresses(Backend::mock)
    {
        device = MTLCreateSystemDefaultDevice();
        REQUIRE(device);
        queue = [device newCommandQueue];
        REQUIRE(queue);
        NSError* error = nil;
        const auto url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:file]];
        const auto library = [device newLibraryWithURL:url error:&error];
        if (!library)
            throw std::runtime_error(error.localizedDescription.UTF8String);
        for (unsigned i = 0; i < kernels.size(); ++i) {
            const auto name = gpu_bvh_entry(static_cast<GpuBvhKernel>(i));
            const auto function = [library newFunctionWithName:[NSString stringWithUTF8String:name.data()]];
            REQUIRE(function);
            kernels[i] = [device newComputePipelineStateWithFunction:function error:&error];
            if (!kernels[i])
                throw std::runtime_error(error.localizedDescription.UTF8String);
            REQUIRE(kernels[i].maxTotalThreadsPerThreadgroup >= gpu_bvh_threads);
        }
        std::cout << "Apple Metal device=" << device.name.UTF8String << '\n';
    }

    MetalBuffer allocate(size_t bytes, MTLResourceOptions options = MTLResourceStorageModeShared)
    {
        auto buffer = [device newBufferWithLength:bytes options:options];
        REQUIRE(buffer);
        return {buffer, addresses.allocate(bytes), 0, bytes};
    }

    id<MTLCommandBuffer> begin()
    {
        auto command = [queue commandBuffer];
        REQUIRE(command);
        return command;
    }

    void encode(id<MTLCommandBuffer> command, const GpuBvhPlan& plan, const MetalBindings& buffers)
    {
        for (const auto& p : plan) {
            auto encoder = [command computeCommandEncoder];
            REQUIRE(encoder);
            [encoder setComputePipelineState:kernels[static_cast<unsigned>(p.kernel)]];
            for (unsigned i = 0; i < buffers.size(); ++i) {
                if (!(p.slots & (1u << i)))
                    continue;
                const auto& b = buffers[i];
                if (b.buffer && i != bvh_params)
                    [encoder setBuffer:b.buffer offset:b.offset atIndex:i];
                else
                    [encoder setBytes:&p.parameters length:sizeof(p.parameters) atIndex:i];
            }
            const auto local = MTLSizeMake(gpu_bvh_threads, 1, 1);
            if (p.groups) {
                [encoder dispatchThreadgroups:MTLSizeMake(p.groups, 1, 1) threadsPerThreadgroup:local];
            } else {
                const auto& grid = buffers[bvh_scratch];
                [encoder dispatchThreadgroupsWithIndirectBuffer:grid.buffer indirectBufferOffset:grid.offset
                                           threadsPerThreadgroup:local];
            }
            [encoder endEncoding];
        }
        dispatches += plan.size();
    }

    void finish(id<MTLCommandBuffer> command)
    {
        [command commit];
        [command waitUntilCompleted];
        if (command.status != MTLCommandBufferStatusCompleted)
            throw std::runtime_error(command.error.localizedDescription.UTF8String);
    }

    std::span<const std::byte> validate(const MetalBuffer& buffer, unsigned kind, const Resolve& resolve = {})
    {
        const auto bytes = buffer.contents();
        const auto header = read_record<tu_accel_struct_header>(bytes, 0);
        REQUIRE(header.compacted_size >= 256 && header.compacted_size <= bytes.size());
        const auto image = bytes.first(header.compacted_size);
        REQUIRE(validate_bvh(image, buffer.range().address, kind, resolve));
        ++images;
        return image;
    }

    Engine addresses;
    id<MTLDevice> device;
    id<MTLCommandQueue> queue;
    std::array<id<MTLComputePipelineState>, unsigned(GpuBvhKernel::count)> kernels{};
    unsigned dispatches = 0, images = 0;
    size_t rays = 0;
};

using D3 = std::array<double, 3>;

D3 as_double(const float (&p)[3]) { return {p[0], p[1], p[2]}; }
D3 as_double(BvhPoint p) { return {p[0], p[1], p[2]}; }

D3 subtract(D3 a, D3 b)
{
    return {a[0] - b[0], a[1] - b[1], a[2] - b[2]};
}

D3 cross(D3 a, D3 b)
{
    return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
}

double dot(D3 a, D3 b)
{
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

D3 transform(const Transform& rows, D3 p, bool point)
{
    D3 result{};
    for (unsigned i = 0; i < 3; ++i)
        result[i] = rows[i][0] * p[0] + rows[i][1] * p[1] + rows[i][2] * p[2] + (point ? rows[i][3] : 0);
    return result;
}

struct Ray {
    D3 origin, direction;
    uint8_t mask = 0xff;
};

struct Hit {
    double distance = std::numeric_limits<double>::infinity();
    double u = 0, v = 0;
    uint32_t primitive = UINT32_MAX, geometry = 0, instance = 0, user_id = 0;
};

bool intersects(const Ray& ray, D3 lo, D3 hi, double max_distance)
{
    double minimum = 0;
    for (unsigned axis = 0; axis < 3; ++axis) {
        if (ray.direction[axis] == 0) {
            if (ray.origin[axis] < lo[axis] || ray.origin[axis] > hi[axis])
                return false;
            continue;
        }
        const double a = (lo[axis] - ray.origin[axis]) / ray.direction[axis];
        const double b = (hi[axis] - ray.origin[axis]) / ray.direction[axis];
        minimum = std::max(minimum, std::min(a, b));
        max_distance = std::min(max_distance, std::max(a, b));
        if (minimum > max_distance)
            return false;
    }
    return true;
}

void intersect_triangle(const tu_leaf_node& leaf, const Ray& ray, Hit& hit,
                        uint32_t instance, uint32_t user)
{
    const auto a = as_double(leaf.coords[0]);
    const auto e1 = subtract(as_double(leaf.coords[1]), a);
    const auto e2 = subtract(as_double(leaf.coords[2]), a);
    const auto p = cross(ray.direction, e2);
    const double det = dot(e1, p);
    if (det == 0)
        return;
    const auto t = subtract(ray.origin, a);
    const auto q = cross(t, e1);
    const double u = dot(t, p) / det, v = dot(ray.direction, q) / det, distance = dot(e2, q) / det;
    if (u >= 0 && v >= 0 && u + v <= 1 && distance >= 0 && distance < hit.distance)
        hit = {distance, u, v, leaf.id, leaf.geometry_id, instance, user};
}

void trace_node(std::span<const std::byte> image, size_t root, uint32_t node, const Ray& ray,
                const Resolve& resolve, Hit& hit, uint32_t instance = 0, uint32_t user = 0)
{
    const size_t at = root + AS_NODE_SIZE * node;
    REQUIRE(at <= image.size() && AS_NODE_SIZE <= image.size() - at);
    const auto leaf = read_record<tu_leaf_node>(image, at);
    if (!(leaf.type_flags & TU_NODE_TYPE_LEAF)) {
        const auto box = read_record<tu_internal_node>(image, at);
        for (unsigned i = 0; i < box.child_count; ++i) {
            D3 lo{}, hi{};
            for (unsigned axis = 0; axis < 3; ++axis) {
                const double base = std::bit_cast<float>(uint32_t(box.bases[axis]) << 16);
                const double unit = std::ldexp(1.0, int(box.exponents[axis]) - 134);
                lo[axis] = base + box.mantissas[i][0][axis] * unit;
                hi[axis] = base + box.mantissas[i][1][axis] * unit;
            }
            if (intersects(ray, lo, hi, hit.distance))
                trace_node(image, root, box.id + i, ray, resolve, hit, instance, user);
        }
        return;
    }

    if (leaf.type_flags & TU_NODE_TYPE_TLAS) {
        const auto flags = std::bit_cast<uint32_t>(leaf.coords[2][0]);
        if (!((flags >> 8) & ray.mask) ||
            !intersects(ray, as_double(leaf.coords[0]), as_double(leaf.coords[1]), hit.distance))
            return;
        const auto desc = read_record<tu_instance_descriptor>(image, 128 * (leaf.id + 1));
        const uint64_t child = desc.bvh_ptr - desc.bvh_offset;
        const auto h = read_record<tu_accel_struct_header>(resolve(child, 128), 0);
        Transform inv;
        std::memcpy(inv.data(), desc.wto_matrix.values, sizeof(inv));
        const Ray local{transform(inv, ray.origin, true), transform(inv, ray.direction, false), ray.mask};
        trace_node(resolve(child, h.compacted_size), desc.bvh_offset, 0, local,
                   resolve, hit, leaf.id, desc.custom_instance_index);
    } else if (leaf.type_flags & TU_NODE_TYPE_AABB) {
        if (intersects(ray, as_double(leaf.coords[0]), as_double(leaf.coords[1]), hit.distance))
            hit.primitive = leaf.id;
    } else {
        intersect_triangle(leaf, ray, hit, instance, user);
    }
}

Hit trace(std::span<const std::byte> image, uint64_t address, const Ray& ray, const Resolve& resolve = {})
{
    const auto header = read_record<tu_accel_struct_header>(image, 0);
    REQUIRE(header.self_ptr == address && header.bvh_ptr >= address);
    Hit hit{};
    trace_node(image, header.bvh_ptr - address, 0, ray, resolve, hit);
    return hit;
}

void parity(MetalHost& host, const Hit& a, const Hit& b, uint32_t expected, double u = 0.25,
            double v = 0.375, uint32_t instance = 0, uint32_t user = 0)
{
    if (a.primitive != expected || b.primitive != expected)
        throw std::runtime_error("ray comparison " + std::to_string(host.rays) +
                                 ", instance " + std::to_string(instance) +
                                 ", GPU image primitive " + std::to_string(a.primitive) +
                                 ", CPU image primitive " + std::to_string(b.primitive) +
                                 ", expected " + std::to_string(expected));
    if (expected != UINT32_MAX) {
        REQUIRE(a.geometry == b.geometry && a.instance == instance && b.instance == instance &&
                a.user_id == user && b.user_id == user);
        REQUIRE(std::abs(a.distance - b.distance) < 2e-5);
        REQUIRE(std::abs(a.u - u) < 2e-5 && std::abs(b.u - u) < 2e-5);
        REQUIRE(std::abs(a.v - v) < 2e-5 && std::abs(b.v - v) < 2e-5);
    }
    ++host.rays;
}

std::vector<Triangle> mesh(uint32_t count)
{
    std::vector<Triangle> triangles;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t cell = (i * 313u) % count;
        const float x = float(cell % 103) * 2 - 101.125f;
        const float y = float(cell / 103) * 2 - 85.25f;
        const float z = float(-int(i % 5)) * 0.125f;
        Triangle t{{BvhPoint{x, y, z}, BvhPoint{x + 1, y, z}, BvhPoint{x, y + 1, z}}, i, 17};
        if (i % 521 == 7)
            t.vertices[2] = t.vertices[1];
        triangles.push_back(t);
    }
    return triangles;
}

void mesh_data(const MetalBuffer& data, const MetalBuffer& indices, GpuGeometry g,
               std::span<const Triangle> triangles)
{
    auto memory = data.contents();
    for (uint32_t i = 0; i < triangles.size(); ++i) {
        for (uint32_t corner = 0; corner < 3; ++corner) {
            const uint32_t j = 3 * i + corner;
            const uint32_t vertex = g.index_kind == IndexKind::none ? j : g.count * 3 - j - 1;
            std::memcpy(memory.data() + g.data_offset + g.stride * vertex,
                        triangles[i].vertices[corner].data(), sizeof(BvhPoint));
            if (g.index_kind == IndexKind::uint16) {
                const uint16_t index = uint16_t(vertex);
                std::memcpy(indices.contents().data() + g.index_offset + 2 * j, &index, sizeof(index));
            } else if (g.index_kind == IndexKind::uint32) {
                std::memcpy(indices.contents().data() + g.index_offset + 4 * j, &vertex, sizeof(vertex));
            }
        }
    }
}

Ray triangle_ray(const Triangle& t, bool miss = false)
{
    const auto a = as_double(t.vertices[0]);
    return {{a[0] + (miss ? 1.25 : 0.25), a[1] + 0.375, a[2] + 7}, {0, 0, -1}};
}

void check_mesh(MetalHost& host, std::span<const Triangle> triangles, const MetalBuffer& gpu)
{
    const auto actual = host.validate(gpu, PIANO_RT_BLAS);
    const auto scene = build_scene(host.addresses, std::array{Geometry{triangles}});
    const auto expected = scene.blas.front()->snapshot();
    const uint64_t reference = scene.blas.front()->gpu_resource_id();
    if (triangles.size() == 1) {
        auto header = read_record<tu_accel_struct_header>(actual, 0);
        header.bvh_ptr = reference + (header.bvh_ptr - header.self_ptr);
        header.self_ptr = reference;
        REQUIRE(std::ranges::equal(std::as_bytes(std::span(&header, 1)),
                                   std::span(expected).first(sizeof(header))));
        REQUIRE(std::ranges::equal(actual.subspan(sizeof(header)), std::span(expected).subspan(sizeof(header))));
    }
    for (const auto& t : triangles) {
        const auto hit_ray = triangle_ray(t);
        const auto miss_ray = triangle_ray(t, true);
        parity(host, trace(actual, gpu.range().address, hit_ray), trace(expected, reference, hit_ray),
               t.vertices[1] == t.vertices[2] ? UINT32_MAX : t.primitive_id);
        parity(host, trace(actual, gpu.range().address, miss_ray), trace(expected, reference, miss_ray),
               UINT32_MAX);
    }
}

void check_meshes(MetalHost& host)
{
    for (uint32_t count : {1u, 7u, 64u, 10000u}) {
        for (IndexKind index : {IndexKind::none, IndexKind::uint16, IndexKind::uint32}) {
            @autoreleasepool {
                const GpuGeometry g{.count = count, .data_offset = 12, .stride = 20,
                                    .index_kind = index, .index_offset = index == IndexKind::uint16 ? 2u : 4u,
                                    .geometry_id = 17};
                const auto sizes = query_blas_sizes(count);
                auto data = host.allocate(g.data_offset + g.stride * count * 3);
                const size_t index_bytes = g.index_offset + (index == IndexKind::uint16 ? 2 : 4) * count * 3;
                const auto indices = index == IndexKind::none ? MetalBuffer{} :
                                     host.allocate((index_bytes + 3) & ~size_t{3});
                const auto scratch = host.allocate(sizes.build_scratch_bytes, MTLResourceStorageModePrivate);
                const auto blas = host.allocate(sizes.acceleration_structure_bytes);
                const MetalBindings bindings{scratch, blas, data, indices};
                auto triangles = mesh(count);
                mesh_data(data, indices, g, triangles);
                auto command = host.begin();
                host.encode(command, plan_blas(g, ranges(bindings)), bindings);
                host.finish(command);
                check_mesh(host, triangles, blas);
                if (count != 10000 || index != IndexKind::uint32)
                    continue;

                const auto before = read_record<tu_accel_struct_header>(blas.contents(), 0);
                const size_t root = before.bvh_ptr - before.self_ptr;
                const std::vector<std::byte> old_parents(blas.contents().begin() + 128,
                                                         blas.contents().begin() + root);
                std::vector<uint32_t> old_ids;
                for (size_t n = root; n < before.compacted_size; n += AS_NODE_SIZE)
                    old_ids.push_back(read_record<tu_leaf_node>(blas.contents(), n).id);
                for (auto& t : triangles)
                    for (auto& v : t.vertices) {
                        v[0] += 0.5f;
                        v[2] += 1.5f + float(t.primitive_id % 7) * 0.125f;
                    }
                mesh_data(data, indices, g, triangles);
                const auto refit_scratch = host.allocate(sizes.refit_scratch_bytes, MTLResourceStorageModePrivate);
                const MetalBindings refit{refit_scratch, blas, data, indices};
                const auto copy = host.allocate(before.compacted_size);
                REQUIRE(copy.range().address > UINT32_MAX && copy.range().address != blas.range().address);
                const MetalBindings relocate{host.allocate(sizeof(Grid), MTLResourceStorageModePrivate), copy, blas};
                command = host.begin();
                host.encode(command, plan_blas_refit(g, ranges(refit)), refit);
                host.encode(command, plan_as_copy(ranges(relocate)), relocate);
                host.finish(command);
                check_mesh(host, triangles, blas);
                check_mesh(host, triangles, copy);
                REQUIRE(std::ranges::equal(old_parents, blas.contents().subspan(128, root - 128)));
                for (size_t n = root, i = 0; n < before.compacted_size; n += AS_NODE_SIZE, ++i)
                    REQUIRE(read_record<tu_leaf_node>(blas.contents(), n).id == old_ids[i]);
                const auto copied = read_record<tu_accel_struct_header>(copy.contents(), 0);
                REQUIRE(copied.self_ptr == copy.range().address && copied.bvh_ptr == copied.self_ptr + root);
                REQUIRE(std::ranges::equal(std::span(blas.contents()).subspan(128, before.compacted_size - 128),
                                           copy.contents().subspan(128)));
            }
        }
    }
}

static_assert(sizeof(MTLAccelerationStructureInstanceDescriptor) == 64);
static_assert(sizeof(MTLAccelerationStructureUserIDInstanceDescriptor) == 68);
static_assert(sizeof(MTLIndirectAccelerationStructureInstanceDescriptor) == 72);
static_assert(offsetof(MTLAccelerationStructureUserIDInstanceDescriptor, userID) == 64);
static_assert(offsetof(MTLIndirectAccelerationStructureInstanceDescriptor, accelerationStructureID) == 64);

template<class T>
void upload_instance(MetalBuffer output, size_t offset, const Instance& reference, uint64_t address,
                     unsigned index)
{
    T descriptor{};
    const auto& m = reference.object_to_world;
    for (unsigned c = 0; c < 4; ++c)
        descriptor.transformationMatrix.columns[c] = MTLPackedFloat3(m[0][c], m[1][c], m[2][c]);
    descriptor.options = MTLAccelerationStructureInstanceOptions(
        MTLAccelerationStructureInstanceOptionDisableTriangleCulling | (1u << 30));
    descriptor.mask = reference.mask;
    descriptor.intersectionFunctionTableOffset = 73 + index;
    if constexpr (std::is_same_v<T, MTLIndirectAccelerationStructureInstanceDescriptor>) {
        descriptor.accelerationStructureID = MTLResourceID{address};
        descriptor.userID = reference.user_id;
    } else {
        descriptor.accelerationStructureIndex = uint32_t(reference.blas);
        if constexpr (std::is_same_v<T, MTLAccelerationStructureUserIDInstanceDescriptor>)
            descriptor.userID = reference.user_id;
    }
    std::memcpy(output.contents().data() + offset, &descriptor, sizeof(descriptor));
}

Resolve resolver(std::span<const MetalBuffer> allocations)
{
    return [allocations](uint64_t address, size_t bytes) -> std::span<const std::byte> {
        for (const auto& buffer : allocations)
            if (buffer.range().address == address && bytes <= buffer.bytes)
                return buffer.contents().first(bytes);
        return {};
    };
}

void check_tlas(MetalHost& host, InstanceKind kind)
{
    const std::array geometry{mesh(7), mesh(64)};
    const auto a = query_blas_sizes(geometry[0].size()), b = query_blas_sizes(geometry[1].size());
    constexpr uint32_t count = 17;
    const auto sizes = query_tlas_sizes(count);
    // Retain the real BLAS heap as one bounded Direct argument. Each GPU
    // descriptor names one aligned view into this allocation by its BoMap IOVA.
    const size_t top_offset = 256 + a.acceleration_structure_bytes + b.acceleration_structure_bytes;
    const auto heap = host.allocate(top_offset + sizes.acceleration_structure_bytes);
    const std::array blas{heap.view(256, a.acceleration_structure_bytes),
                          heap.view(256 + a.acceleration_structure_bytes, b.acceleration_structure_bytes)};
    auto command = host.begin();
    std::array<MetalBindings, 2> builds{};
    for (unsigned i = 0; i < geometry.size(); ++i) {
        const GpuGeometry g{.count = uint32_t(geometry[i].size()), .geometry_id = 17};
        const auto sizes = query_blas_sizes(g.count);
        const auto vertices = host.allocate(g.count * 3 * sizeof(BvhPoint));
        mesh_data(vertices, {}, g, geometry[i]);
        builds[i] = {host.allocate(sizes.build_scratch_bytes, MTLResourceStorageModePrivate), blas[i], vertices};
        host.encode(command, plan_blas(g, ranges(builds[i])), builds[i]);
    }

    const GpuInstances t{.count = count, .kind = kind, .data_offset = 8, .stride = 80,
                         .index_offset = 12, .index_count = 2};
    const auto descriptors = host.allocate(t.data_offset + t.stride * t.count);
    const auto index = host.allocate(t.index_offset + t.index_count * 8);
    std::array<Instance, count> instances{};
    for (unsigned i = 0; i < count; ++i) {
        Transform tr = identity;
        if (i % 2 == 0) {
            tr[0][0] = 0;
            tr[1][1] = 0;
            tr[0][1] = -2;
            tr[1][0] = 0.5;
        } else {
            tr[0][0] = 0.5;
            tr[1][1] = 2;
        }
        tr[2][2] = 4;
        tr[0][3] = float(i) * 512 - 1024;
        tr[1][3] = 16.25f - float(i);
        tr[2][3] = 2.0f + float(i);
        const uint32_t user = kind == InstanceKind::indexed ? i : 0xf17c0000u + i;
        instances[i] = Instance{i % 2, tr, user, uint8_t(1u << (i % 8))};
        const size_t offset = t.data_offset + t.stride * i;
        const uint64_t address = blas[instances[i].blas].range().address;
        switch (kind) {
        case InstanceKind::indexed:
            upload_instance<MTLAccelerationStructureInstanceDescriptor>(descriptors, offset, instances[i],
                                                                        address, i);
            break;
        case InstanceKind::indexed_user_id:
            upload_instance<MTLAccelerationStructureUserIDInstanceDescriptor>(descriptors, offset, instances[i],
                                                                              address, i);
            break;
        case InstanceKind::indirect:
            upload_instance<MTLIndirectAccelerationStructureInstanceDescriptor>(descriptors, offset, instances[i],
                                                                                address, i);
            break;
        }
    }
    for (unsigned i = 0; i < blas.size(); ++i) {
        const uint64_t address = blas[i].range().address;
        std::memcpy(index.contents().data() + t.index_offset + 8 * i, &address, sizeof(address));
    }

    const auto top = heap.view(top_offset, sizes.acceleration_structure_bytes);
    const auto copy = host.allocate(sizes.acceleration_structure_bytes);
    const MetalBindings build{host.allocate(sizes.build_scratch_bytes, MTLResourceStorageModePrivate),
                              top, descriptors, heap, {}, index};
    const MetalBindings relocate{host.allocate(sizeof(Grid), MTLResourceStorageModePrivate), copy, top};
    host.encode(command, plan_tlas(t, ranges(build)), build);
    host.encode(command, plan_as_copy(ranges(relocate)), relocate);
    host.finish(command);

    for (const auto& buffer : blas)
        host.validate(buffer, PIANO_RT_BLAS);
    const auto resolve = resolver(blas);
    const auto actual = host.validate(top, PIANO_RT_TLAS, resolve);
    const auto relocated = host.validate(copy, PIANO_RT_TLAS, resolve);
    REQUIRE(std::ranges::equal(actual.subspan(128), relocated.subspan(128)));
    const std::array input{Geometry{geometry[0]}, Geometry{geometry[1]}};
    const auto scene = build_scene(host.addresses, input, instances);
    const std::array images{scene.blas[0]->snapshot(), scene.blas[1]->snapshot()};
    const auto expected = scene.tlas->snapshot();
    const Resolve cpu_resolve = [&](uint64_t address, size_t bytes) -> std::span<const std::byte> {
        for (size_t i = 0; i < images.size(); ++i)
            if (scene.blas[i]->gpu_resource_id() == address && bytes <= images[i].size())
                return std::span(images[i]).first(bytes);
        return {};
    };

    for (unsigned i = 0; i < count; ++i) {
        const auto& m = instances[i].object_to_world;
        const auto desc = read_record<tu_instance_descriptor>(actual, 128 * (i + 1));
        REQUIRE(desc.custom_instance_index == instances[i].user_id);
        REQUIRE(desc.sbt_offset_and_flags == ((1u << 24) | (73 + i)));
        REQUIRE(desc.bvh_ptr - desc.bvh_offset == blas[instances[i].blas].range().address);
        REQUIRE(std::memcmp(desc.otw_matrix.values, m.data(), sizeof(m)) == 0);
        const auto ref = read_record<tu_instance_descriptor>(expected, 128 * (i + 1));
        for (unsigned r = 0; r < 3; ++r)
            for (unsigned c = 0; c < 4; ++c)
                REQUIRE(std::abs(desc.wto_matrix.values[r][c] - ref.wto_matrix.values[r][c]) < 1e-6f);

        for (const auto& triangle : geometry[instances[i].blas]) {
            const auto r = triangle_ray(triangle);
            Ray ray{transform(m, r.origin, true), transform(m, r.direction, false), instances[i].mask};
            const uint32_t id = triangle.vertices[1] == triangle.vertices[2] ? UINT32_MAX : triangle.primitive_id;
            const auto cpu = trace(expected, scene.tlas->gpu_resource_id(), ray, cpu_resolve);
            parity(host, trace(actual, top.range().address, ray, resolve), cpu,
                   id, 0.25, 0.375, i, instances[i].user_id);
            parity(host, trace(relocated, copy.range().address, ray, resolve), cpu,
                   id, 0.25, 0.375, i, instances[i].user_id);
            ray.mask = uint8_t(~ray.mask);
            parity(host, trace(actual, top.range().address, ray, resolve),
                   trace(expected, scene.tlas->gpu_resource_id(), ray, cpu_resolve), UINT32_MAX);
        }
    }
}

void check_small_extents_and_empty(MetalHost& host)
{
    const float smallest = std::bit_cast<float>(1u);
    const float negative = std::bit_cast<float>(0x80000003u);
    const float subnormal = std::bit_cast<float>(0x007f0001u);
    const float small = 0x1.2p-120f;
    const std::array<BvhPoint, 7> points{{{0, -small, smallest}, {negative, 0, 0}, {smallest, 0, 0},
                                      {subnormal, -smallest, -small}, {small, small, 0},
                                      {-small, 0, smallest}, {0, 0, 0}}};
    std::array<Triangle, points.size()> triangles{};
    for (uint32_t i = 0; i < points.size(); ++i)
        triangles[i] = Triangle{{points[i], points[i], points[i]}, i, 29};
    const GpuGeometry g{.count = uint32_t(triangles.size()), .geometry_id = 29};
    const auto sizes = query_blas_sizes(g.count);
    const auto data = host.allocate(g.count * 3 * sizeof(BvhPoint));
    mesh_data(data, {}, g, triangles);
    const auto blas = host.allocate(sizes.acceleration_structure_bytes);
    const MetalBindings build{host.allocate(sizes.build_scratch_bytes, MTLResourceStorageModePrivate), blas, data};

    const auto empty_blas_sizes = query_blas_sizes(0);
    const auto empty_blas = host.allocate(empty_blas_sizes.acceleration_structure_bytes);
    const MetalBindings empty_build{host.allocate(empty_blas_sizes.build_scratch_bytes,
                                                  MTLResourceStorageModePrivate), empty_blas};
    const auto empty_top_sizes = query_tlas_sizes(0);
    const auto empty_top = host.allocate(empty_top_sizes.acceleration_structure_bytes);
    const MetalBindings empty_top_build{host.allocate(empty_top_sizes.build_scratch_bytes,
                                                      MTLResourceStorageModePrivate), empty_top};

    const auto one_top_sizes = query_tlas_sizes(1);
    const auto top = host.allocate(one_top_sizes.acceleration_structure_bytes);
    const auto descriptor = host.allocate(sizeof(MTLIndirectAccelerationStructureInstanceDescriptor));
    upload_instance<MTLIndirectAccelerationStructureInstanceDescriptor>(descriptor, 0, Instance{},
                                                                          empty_blas.range().address, 0);
    const MetalBindings with_empty_blas{host.allocate(one_top_sizes.build_scratch_bytes,
                                                      MTLResourceStorageModePrivate),
                                       top, descriptor, empty_blas};
    auto command = host.begin();
    host.encode(command, plan_blas(g, ranges(build)), build);
    host.encode(command, plan_blas({0}, ranges(empty_build)), empty_build);
    host.encode(command, plan_tlas({0}, ranges(empty_top_build)), empty_top_build);
    host.encode(command, plan_tlas({1}, ranges(with_empty_blas)), with_empty_blas);
    host.finish(command);

    const auto image = host.validate(blas, PIANO_RT_BLAS);
    const auto header = read_record<tu_accel_struct_header>(image, 0);
    const size_t root = header.bvh_ptr - header.self_ptr;
    REQUIRE(read_record<tu_internal_node>(image, root).child_count == points.size());
    for (size_t i = 0; i < points.size(); ++i) {
        const auto leaf = read_record<tu_leaf_node>(image, root + (1 + i) * AS_NODE_SIZE);
        REQUIRE(leaf.id < points.size() && leaf.geometry_id == g.geometry_id);
        REQUIRE(std::memcmp(leaf.coords[0], points[leaf.id].data(), sizeof(BvhPoint)) == 0);
    }
    host.validate(empty_blas, PIANO_RT_BLAS);
    host.validate(empty_top, PIANO_RT_TLAS);
    const auto resolve = resolver(std::span(&empty_blas, 1));
    const auto empty_instance = host.validate(top, PIANO_RT_TLAS, resolve);
    REQUIRE(trace(empty_instance, top.range().address, Ray{{0, 0, 8}, {0, 0, -1}}, resolve).primitive ==
            UINT32_MAX);
}

void check_aabbs(MetalHost& host)
{
    constexpr uint32_t count = 9;
    std::array<Aabb, count> aabbs{};
    const GpuGeometry g{.count = count, .kind = GeometryKind::aabbs, .data_offset = 4, .stride = 28,
                        .geometry_id = 21, .opaque = false};
    const auto s = query_blas_sizes(count);
    const auto data = host.allocate(g.data_offset + g.stride * g.count);
    const auto dst = host.allocate(s.acceleration_structure_bytes);
    const MetalBindings bindings{host.allocate(s.build_scratch_bytes, MTLResourceStorageModePrivate), dst, data};
    for (unsigned i = 0; i < count; ++i) {
        const BvhPoint lo{float(i) * 2 - 7, -1.25f, -0.5f};
        const BvhPoint hi{lo[0] + 1, 0.75f, 0};
        const auto bounds = std::array{lo, hi};
        aabbs[i] = {lo, hi, i, g.geometry_id, g.opaque};
        std::memcpy(data.contents().data() + g.data_offset + i * g.stride, bounds.data(), sizeof(bounds));
    }
    auto command = host.begin();
    host.encode(command, plan_blas(g, ranges(bindings)), bindings);
    host.finish(command);
    const auto image = host.validate(dst, PIANO_RT_BLAS);
    const auto header = read_record<tu_accel_struct_header>(image, 0);
    REQUIRE(header.instance_flags == (TU_INSTANCE_ALL_AABB | TU_INSTANCE_ALL_NONOPAQUE));
    const auto cpu = build_scene(host.addresses, std::array{Geometry{{}, aabbs}});
    const auto expected = cpu.blas[0]->snapshot();
    for (const auto& aabb : aabbs) {
        for (bool miss : {false, true}) {
            const Ray ray{{aabb.min[0] + (miss ? 1.25 : 0.5), 0, 1}, {0, 0, -1}};
            const uint32_t wanted = miss ? UINT32_MAX : aabb.primitive_id;
            REQUIRE(trace(image, dst.range().address, ray).primitive == wanted &&
                    trace(expected, cpu.blas[0]->gpu_resource_id(), ray).primitive == wanted);
            ++host.rays;
        }
    }
}

void check_gpu_input_errors(MetalHost& host)
{
    const GpuGeometry g{.count = 1, .index_kind = IndexKind::uint16};
    const auto s = query_blas_sizes(g.count);
    const auto vertices = host.allocate(3 * sizeof(BvhPoint));
    const auto indices = host.allocate(8);
    const auto dst = host.allocate(s.acceleration_structure_bytes);
    const auto scratch = host.allocate(s.build_scratch_bytes, MTLResourceStorageModePrivate);
    std::ranges::fill(indices.contents(), std::byte{0xff});
    const MetalBindings build{scratch, dst, vertices, indices};
    const auto sizes = query_tlas_sizes(1);
    const auto top = host.allocate(sizes.acceleration_structure_bytes);
    const auto descriptor = host.allocate(sizeof(MTLIndirectAccelerationStructureInstanceDescriptor));
    upload_instance<MTLIndirectAccelerationStructureInstanceDescriptor>(descriptor, 0, Instance{},
                                                                          dst.range().address - 256, 0);
    const MetalBindings bad_instance{host.allocate(sizes.build_scratch_bytes, MTLResourceStorageModePrivate),
                                     top, descriptor, dst};
    const auto copy = host.allocate(s.acceleration_structure_bytes);
    const auto copy_grid = host.allocate(sizeof(Grid), MTLResourceStorageModePrivate);
    const MetalBindings bad_copy{copy_grid, copy, dst};

    const auto seven = query_blas_sizes(7);
    const auto good_vertices = host.allocate(7 * 3 * sizeof(BvhPoint));
    const auto good_blas = host.allocate(seven.acceleration_structure_bytes);
    const GpuGeometry g7{.count = 7};
    mesh_data(good_vertices, {}, g7, mesh(7));
    const MetalBindings good_build{host.allocate(seven.build_scratch_bytes, MTLResourceStorageModePrivate),
                                   good_blas, good_vertices};
    const auto singular_desc = host.allocate(sizeof(MTLIndirectAccelerationStructureInstanceDescriptor));
    upload_instance<MTLIndirectAccelerationStructureInstanceDescriptor>(singular_desc, 0, Instance{0, {}},
                                                                          good_blas.range().address, 0);
    const auto singular_top = host.allocate(sizes.acceleration_structure_bytes);
    const MetalBindings singular{bad_instance[bvh_scratch], singular_top, singular_desc, good_blas};
    const auto too_small = host.allocate(s.acceleration_structure_bytes);
    const MetalBindings short_copy{copy_grid, too_small, good_blas};

    auto command = host.begin();
    host.encode(command, plan_blas(g, ranges(build)), build);
    host.encode(command, plan_tlas({1}, ranges(bad_instance)), bad_instance);
    host.encode(command, plan_as_copy(ranges(bad_copy)), bad_copy);
    host.encode(command, plan_blas(g7, ranges(good_build)), good_build);
    host.encode(command, plan_tlas({1}, ranges(singular)), singular);
    host.encode(command, plan_as_copy(ranges(short_copy)), short_copy);
    host.finish(command);
    host.validate(good_blas, PIANO_RT_BLAS);
    for (const auto& buffer : {dst, top, copy, singular_top, too_small}) {
        const auto header = read_record<tu_accel_struct_header>(buffer.contents(), 0);
        REQUIRE(header.compacted_size == 0 && header.self_ptr == buffer.range().address);
        REQUIRE(header.bvh_ptr >= header.self_ptr &&
                header.bvh_ptr - header.self_ptr <= buffer.bytes - AS_NODE_SIZE);
        const auto empty = read_record<tu_internal_node>(buffer.contents(), header.bvh_ptr - header.self_ptr);
        REQUIRE(empty.child_count == 0);
    }
}

void check_metal(const char* file)
{
    MetalHost host(file);
    check_meshes(host);
    for (auto kind : {InstanceKind::indexed, InstanceKind::indexed_user_id, InstanceKind::indirect}) {
        @autoreleasepool { check_tlas(host, kind); }
    }
    check_small_extents_and_empty(host);
    check_aabbs(host);
    check_gpu_input_errors(host);
    std::cout << "GPU dispatches=" << host.dispatches << " validated AS images=" << host.images
              << " ray comparisons=" << host.rays << '\n';
}

} // namespace

int main(int argc, char** argv)
{
    @autoreleasepool {
        try {
            REQUIRE(argc >= 2);
            const std::string_view mode = argv[1];
            if (argc == 2 && mode == "sizes")
                check_sizes();
            else if (argc == 3 && mode == "mock")
                check_mock(argv[2]);
            else if (argc == 3 && mode == "metal")
                check_metal(argv[2]);
            else
                throw std::invalid_argument("usage: piano-direct-gpu-bvh-tests sizes|mock AIR|metal METALLIB");
        } catch (const std::exception& e) {
            std::cerr << e.what() << '\n';
            return 1;
        }
    }
}
