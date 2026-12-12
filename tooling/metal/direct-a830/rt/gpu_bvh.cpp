/* SPDX-License-Identifier: MIT */
#include "gpu_bvh.hpp"
#include "bvh_layout.hpp"

#include <algorithm>
#include <stdexcept>

namespace piano::a830::rt {
namespace {

constexpr uint32_t fanout = 8;
constexpr uint32_t node_words = AS_NODE_SIZE / 4;
constexpr uint32_t bounds_words = 7;
constexpr uint32_t alignment = 256;

constexpr uint64_t div_up(uint64_t value, uint64_t divisor)
{
    return (value + divisor - 1) / divisor;
}

constexpr uint64_t align_up(uint64_t value, uint64_t alignment)
{
    return div_up(value, alignment) * alignment;
}

struct Level {
    uint32_t first;
    uint32_t count;
};

struct Layout {
    std::vector<Level> levels; // Root first, leaves last.
    uint32_t root;
    uint32_t bytes;
    uint32_t records;
    uint32_t raw_bounds;
    uint32_t keys[2];
    Sizes sizes;
};

Layout layout(uint32_t count, bool top)
{
    Layout result{};
    result.records = top ? count : 0;
    for (uint32_t level = std::max(count, 1u);; level = uint32_t(div_up(level, fanout))) {
        result.levels.push_back({0, level});
        if (level == 1)
            break;
    }
    std::ranges::reverse(result.levels);
    uint64_t nodes = 0;
    for (auto& level : result.levels) {
        level.first = uint32_t(nodes);
        nodes += level.count;
    }

    const uint64_t records = top ? std::max(count, 1u) : 0;
    const uint64_t root = align_up(AS_RECORD_SIZE * (1 + records) + 4 * nodes, AS_NODE_SIZE);
    const uint64_t bytes = root + AS_NODE_SIZE * nodes;
    const uint64_t raw_bounds = bounds_words * nodes;
    const uint64_t keys = raw_bounds + bounds_words * uint64_t(count);
    const uint64_t build_bytes = 4 * (keys + 4 * uint64_t(count));
    if (align_up(bytes, alignment) > UINT32_MAX || bytes + 8 * records > UINT32_MAX ||
        align_up(build_bytes, alignment) > UINT32_MAX)
        throw std::invalid_argument("A830 BVH exceeds the 32-bit buffer extent");

    result.root = uint32_t(root / 4);
    result.bytes = uint32_t(bytes);
    result.raw_bounds = uint32_t(raw_bounds);
    result.keys[0] = uint32_t(keys);
    result.keys[1] = uint32_t(keys + 2 * uint64_t(count));
    result.sizes = {size_t(align_up(bytes, alignment)), size_t(align_up(build_bytes, alignment)),
                    top ? 0 : size_t(align_up(4 * raw_bounds, alignment))};
    return result;
}

using Kernel = GpuBvhKernel;
constexpr uint32_t slot(GpuBvhSlot binding) { return 1u << binding; }
constexpr uint32_t scratch = slot(bvh_scratch);
constexpr uint32_t dst = slot(bvh_dst);
constexpr uint32_t input = slot(bvh_input);
constexpr uint32_t aux = slot(bvh_aux);
constexpr uint32_t indices = slot(bvh_instance_indices);

void pass(GpuBvhPlan& plan, Kernel kernel, uint32_t work, uint32_t slots, GpuBvhParameters p)
{
    if (work)
        plan.push_back({kernel, uint32_t(div_up(work, gpu_bvh_threads)),
                        slots | slot(bvh_params), p});
}

void check_range(GpuBvhRange range, uint64_t need, bool acceleration_structure = false)
{
    const uint32_t align = acceleration_structure ? alignment : 4;
    if (!range.address || range.address % align || range.bytes < need ||
        range.bytes > UINT32_MAX || range.bytes % 4 || range.address > UINT64_MAX - range.bytes)
        throw std::invalid_argument("invalid GPU BVH buffer range");
}

bool overlaps(GpuBvhRange a, GpuBvhRange b)
{
    if (!a.bytes || !b.bytes)
        return false;
    return a.address <= b.address ? b.address - a.address < a.bytes : a.address - b.address < b.bytes;
}

void check_aliases(const GpuBvhRanges& ranges, uint32_t used, bool tlas = false)
{
    for (unsigned writer : {bvh_scratch, bvh_dst}) {
        if (!(used & (1u << writer)))
            continue;
        for (unsigned other = writer + 1; other < bvh_slot_count; ++other) {
            // The TLAS can share a heap with its BLASes. Check each actual
            // child extent in the shader before dereferencing the record.
            if (tlas && writer == bvh_dst && other == bvh_aux)
                continue;
            if ((used & (1u << other)) && overlaps(ranges[writer], ranges[other]))
                throw std::invalid_argument("overlapping GPU BVH read/write ranges");
        }
    }
}

void set_address(uint64_t address, uint32_t& lo, uint32_t& hi)
{
    lo = uint32_t(address);
    hi = uint32_t(address >> 32);
}

GpuBvhParameters parameters(const Layout& layout, const GpuBvhRanges& ranges, bool refit)
{
    check_range(ranges[bvh_dst], layout.sizes.acceleration_structure_bytes, true);
    check_range(ranges[bvh_scratch],
                refit ? layout.sizes.refit_scratch_bytes : layout.sizes.build_scratch_bytes);
    GpuBvhParameters p{};
    p.raw_bounds = layout.raw_bounds;
    p.leaf_first = layout.levels.back().first;
    p.root = layout.root;
    p.words = layout.bytes / 4;
    p.records = layout.records;
    p.refit = refit;
    set_address(ranges[bvh_dst].address, p.destination_lo, p.destination_hi);
    return p;
}

void check_strided(GpuBvhRange range, uint64_t offset, uint64_t stride,
                   uint64_t count, uint32_t record_bytes)
{
    if (stride < record_bytes || stride % 4 || stride > UINT32_MAX ||
        offset % 4 || offset > UINT32_MAX)
        throw std::invalid_argument("invalid GPU BVH record stride or offset");
    check_range(range, offset + stride * (count - 1) + record_bytes);
}

void geometry_parameters(GpuBvhParameters& p, const GpuGeometry& g, const GpuBvhRanges& ranges)
{
    p.count = g.count;
    p.kind = uint32_t(g.kind);
    p.geometry_id = g.geometry_id;
    p.opaque = g.opaque;
    p.index_kind = uint32_t(g.index_kind);
    if (!g.count)
        return;

    const auto data = ranges[bvh_input];
    switch (g.kind) {
    case GeometryKind::triangles:
        check_strided(data, g.data_offset, g.stride,
                      g.index_kind == IndexKind::none ? 3ull * g.count : 1, 12);
        p.vertices = uint32_t(1 + (data.bytes - g.data_offset - 12) / g.stride);
        break;
    case GeometryKind::aabbs:
        if (g.index_kind != IndexKind::none)
            throw std::invalid_argument("A830 AABBs use a strided bounds buffer");
        check_strided(data, g.data_offset, g.stride, g.count, 24);
        break;
    default:
        throw std::invalid_argument("invalid A830 BVH geometry kind");
    }

    switch (g.index_kind) {
    case IndexKind::none:
        break;
    case IndexKind::uint16:
    case IndexKind::uint32: {
        const uint32_t element = g.index_kind == IndexKind::uint16 ? 2 : 4;
        if (g.index_offset > UINT32_MAX || g.index_offset % element)
            throw std::invalid_argument("unaligned GPU BVH index offset");
        check_range(ranges[bvh_aux], g.index_offset + 3ull * g.count * element);
        p.index_offset = uint32_t(g.index_offset);
        break;
    }
    default:
        throw std::invalid_argument("invalid A830 BVH index kind");
    }
    p.data_offset = uint32_t(g.data_offset);
    p.stride = uint32_t(g.stride);
}

void levels(GpuBvhPlan& plan, GpuBvhParameters p, const Layout& layout, bool encode)
{
    for (size_t i = layout.levels.size() - 1; i > 0; --i) {
        const Level parent = layout.levels[i - 1];
        const Level child = layout.levels[i];
        p.first = parent.first;
        p.level_count = parent.count;
        p.child_first = child.first;
        p.child_count = child.count;
        p.child_bounds = !encode && i == layout.levels.size() - 1
                       ? p.raw_bounds : child.first * bounds_words;
        pass(plan, encode ? Kernel::encode_level : Kernel::reduce, parent.count,
             scratch | (encode ? dst : 0), p);
    }
}

void sort(GpuBvhPlan& plan, GpuBvhParameters& p, const Layout& layout)
{
    // A sole leaf has implicit ID zero. There is no Morton ordering to compute.
    if (p.count <= 1)
        return;
    levels(plan, p, layout, false);
    p.bounds = layout.levels.size() == 1 ? p.raw_bounds : 0;
    p.keys_in = layout.keys[0];
    p.keys_out = layout.keys[1];
    pass(plan, Kernel::morton, p.count, scratch, p);
    for (uint32_t width = 1; width < p.count; width *= 2) {
        p.width = width;
        pass(plan, Kernel::merge, p.count, scratch, p);
        std::swap(p.keys_in, p.keys_out);
    }
}

GpuBvhPlan geometry_plan(const GpuGeometry& geometry, const GpuBvhRanges& ranges, bool refit)
{
    const auto l = layout(geometry.count, false);
    auto p = parameters(l, ranges, refit);
    geometry_parameters(p, geometry, ranges);
    check_aliases(ranges, scratch | dst | (p.count ? input : 0) |
                         (p.count && p.index_kind ? aux : 0));
    GpuBvhPlan plan;
    // encode_geometry already computes the leaf bounds for the header.
    if (!refit && p.count > 1) {
        pass(plan, Kernel::geometry_bounds, p.count, scratch | input | aux, p);
        sort(plan, p, l);
    }
    pass(plan, Kernel::encode_geometry, p.count, scratch | dst | input | aux, p);
    levels(plan, p, l, true);
    pass(plan, Kernel::header, 1, scratch | dst, p);
    return plan;
}

} // namespace

static_assert(sizeof(GpuBvhParameters) == 32 * sizeof(uint32_t));
static_assert(sizeof(vk_accel_struct_serialization_header) == 56);

Sizes query_blas_sizes(uint32_t count) { return layout(count, false).sizes; }
Sizes query_tlas_sizes(uint32_t count) { return layout(count, true).sizes; }

std::string_view gpu_bvh_entry(GpuBvhKernel kernel)
{
    constexpr std::array entries{
        "bvh_geometry_bounds", "bvh_instance_bounds", "bvh_reduce", "bvh_morton", "bvh_merge",
        "bvh_encode_geometry", "bvh_encode_instances", "bvh_encode_level", "bvh_header",
        "bvh_copy_grid", "bvh_copy"
    };
    static_assert(entries.size() == static_cast<unsigned>(GpuBvhKernel::count));
    return entries.at(static_cast<unsigned>(kernel));
}

GpuBvhPlan plan_blas(const GpuGeometry& geometry, const GpuBvhRanges& ranges)
{
    return geometry_plan(geometry, ranges, false);
}

GpuBvhPlan plan_blas_refit(const GpuGeometry& geometry, const GpuBvhRanges& ranges)
{
    return geometry_plan(geometry, ranges, true);
}

GpuBvhPlan plan_tlas(const GpuInstances& instances, const GpuBvhRanges& ranges)
{
    const auto l = layout(instances.count, true);
    auto p = parameters(l, ranges, false);
    p.count = instances.count;
    p.kind = 2; // Hardware instance leaves, after triangles and AABBs.
    GpuBvhPlan plan;
    if (instances.count) {
        const bool indirect = instances.kind == InstanceKind::indirect;
        uint32_t record = 0;
        switch (instances.kind) {
        case InstanceKind::indexed: record = 64; break;
        case InstanceKind::indexed_user_id: record = 68; break;
        case InstanceKind::indirect: record = 72; break;
        default: throw std::invalid_argument("invalid Metal instance descriptor kind");
        }
        check_strided(ranges[bvh_input], instances.data_offset, instances.stride,
                      instances.count, record);
        check_range(ranges[bvh_aux], AS_RECORD_SIZE, true);
        if (!indirect) {
            if (instances.index_offset % 4 || instances.index_offset > UINT32_MAX)
                throw std::invalid_argument("invalid GPU BLAS index table offset");
            check_range(ranges[bvh_instance_indices],
                        instances.index_offset + 8ull * instances.index_count);
            p.index_offset = uint32_t(instances.index_offset);
            p.index_count = instances.index_count;
        }
        p.data_offset = uint32_t(instances.data_offset);
        p.stride = uint32_t(instances.stride);
        p.index_kind = uint32_t(instances.kind);
        p.heap_bytes = uint32_t(ranges[bvh_aux].bytes);
        set_address(ranges[bvh_aux].address, p.source_lo, p.source_hi);
        pass(plan, Kernel::instance_bounds, p.count, scratch | dst | input | aux | indices, p);
        sort(plan, p, l);
        pass(plan, Kernel::encode_instances, p.count, scratch | dst, p);
        levels(plan, p, l, true);
    }
    const uint32_t read = p.count ? input | aux | (instances.kind == InstanceKind::indirect ? 0 : indices) : 0;
    check_aliases(ranges, scratch | dst | read, true);
    pass(plan, Kernel::header, 1, scratch | dst, p);
    return plan;
}

GpuBvhPlan plan_as_copy(const GpuBvhRanges& ranges)
{
    constexpr size_t minimum_image = AS_RECORD_SIZE + 2 * AS_NODE_SIZE;
    check_range(ranges[bvh_input], minimum_image, true);
    check_range(ranges[bvh_dst], minimum_image, true);
    check_range(ranges[bvh_scratch], sizeof(Size));
    check_aliases(ranges, scratch | dst | input);
    GpuBvhParameters p{};
    p.source_words = uint32_t(ranges[bvh_input].bytes / 4);
    p.destination_words = uint32_t(ranges[bvh_dst].bytes / 4);
    set_address(ranges[bvh_input].address, p.source_lo, p.source_hi);
    set_address(ranges[bvh_dst].address, p.destination_lo, p.destination_hi);
    GpuBvhPlan plan;
    pass(plan, Kernel::copy_grid, 1, scratch | input, p);
    plan.push_back({Kernel::copy, 0, dst | input | slot(bvh_params), p});
    return plan;
}

GpuBvhBuilder::GpuBvhBuilder(Engine& engine, std::span<const std::byte> air) : engine_(engine)
{
    for (unsigned i = 0; i < pipelines_.size(); ++i) {
        const auto entry = gpu_bvh_entry(static_cast<Kernel>(i));
        pipelines_[i] = engine_.compile_air(air, entry, {gpu_bvh_threads, 1, 1});
    }
}

GpuBvhRanges GpuBvhBuilder::ranges(const Buffers& buffers)
{
    GpuBvhRanges result{};
    for (unsigned i = 0; i < buffers.size(); ++i) {
        const auto& [buffer, offset, bytes] = buffers[i];
        if (bytes) {
            const size_t capacity = buffer.size();
            if (offset > capacity || bytes > capacity - offset)
                throw std::invalid_argument("GPU BVH view exceeds its allocation");
            check_range({buffer.gpu_address() + offset, bytes}, 1);
            result[i] = {buffer.gpu_address() + offset, bytes};
        }
    }
    return result;
}

Fence GpuBvhBuilder::submit(const GpuBvhPlan& plan, const Buffers& buffers)
{
    auto parameters = engine_.allocate(alignment * plan.size());
    for (size_t i = 0; i < plan.size(); ++i)
        std::memcpy(parameters.contents().data() + i * alignment, &plan[i].parameters,
                    sizeof(GpuBvhParameters));

    Engine::Batch batch;
    batch.dispatches.reserve(plan.size());
    for (size_t i = 0; i < plan.size(); ++i) {
        const auto& pass = plan[i];
        auto& dispatch = batch.dispatches.emplace_back();
        for (unsigned slot = 0; slot < buffers.size(); ++slot) {
            if (!(pass.slots & (1u << slot)))
                continue;
            const auto& [buffer, offset, bytes] = buffers[slot];
            // Unused index slots are still reflected for kernels that handle
            // both descriptor formats. Their branch never accesses this view.
            dispatch.bindings.push_back(bytes && slot != bvh_params
                ? Binding{slot, buffer, offset, bytes}
                : Binding{slot, parameters, i * alignment, sizeof(GpuBvhParameters)});
        }
        dispatch.pipeline = pipelines_[static_cast<unsigned>(pass.kernel)];
        dispatch.groups = {pass.groups, 1, 1};
        if (!pass.groups) {
            dispatch.indirect = buffers[bvh_scratch].buffer;
            dispatch.indirect_offset = buffers[bvh_scratch].offset;
        }
    }
    return engine_.submit(batch);
}

Fence GpuBvhBuilder::gpu_build_blas(const GpuGeometry& geometry, GpuBvhBuffer data,
                                   GpuBvhBuffer index, GpuBvhBuffer scratch, GpuBvhBuffer destination)
{
    const Buffers buffers{scratch, destination, geometry.count ? data : GpuBvhBuffer{},
                          geometry.count && geometry.index_kind != IndexKind::none ? index : GpuBvhBuffer{}};
    return submit(plan_blas(geometry, ranges(buffers)), buffers);
}

Fence GpuBvhBuilder::gpu_build_tlas(const GpuInstances& instances, GpuBvhBuffer descriptors,
                                   GpuBvhBuffer blas_heap, GpuBvhBuffer blas_indices,
                                   GpuBvhBuffer scratch, GpuBvhBuffer destination)
{
    const Buffers buffers{scratch, destination, instances.count ? descriptors : GpuBvhBuffer{},
                          instances.count ? blas_heap : GpuBvhBuffer{}, {},
                          instances.count && instances.kind != InstanceKind::indirect ? blas_indices : GpuBvhBuffer{}};
    return submit(plan_tlas(instances, ranges(buffers)), buffers);
}

Fence GpuBvhBuilder::gpu_refit_blas(const GpuGeometry& geometry, GpuBvhBuffer data,
                                   GpuBvhBuffer index, GpuBvhBuffer scratch, GpuBvhBuffer destination)
{
    const Buffers buffers{scratch, destination, geometry.count ? data : GpuBvhBuffer{},
                          geometry.count && geometry.index_kind != IndexKind::none ? index : GpuBvhBuffer{}};
    return submit(plan_blas_refit(geometry, ranges(buffers)), buffers);
}

Fence GpuBvhBuilder::gpu_copy_as(GpuBvhBuffer source, GpuBvhBuffer destination)
{
    const GpuBvhBuffer grid{engine_.allocate(sizeof(Size)), 0, sizeof(Size)};
    const Buffers buffers{grid, destination, source};
    return submit(plan_as_copy(ranges(buffers)), buffers);
}

} // namespace piano::a830::rt
