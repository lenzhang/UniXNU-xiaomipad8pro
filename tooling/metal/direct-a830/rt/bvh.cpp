/* SPDX-License-Identifier: MIT */
#include "bvh_layout.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <stdexcept>

namespace piano::a830::rt {
namespace {

constexpr size_t header_alignment = 256;
constexpr size_t fanout = 8;
constexpr float infinity = std::numeric_limits<float>::infinity();
constexpr Aabb empty_box{{infinity, infinity, infinity}, {-infinity, -infinity, -infinity}};

struct Leaf {
    Aabb bounds;
    tu_leaf_node node{};
};

struct Node {
    std::array<std::byte, AS_NODE_SIZE> bytes{};
    uint32_t parent = VK_BVH_INVALID_NODE;
};

struct Tree {
    Aabb bounds = empty_box;
    std::vector<Node> nodes{1};
    unsigned flags = TU_INSTANCE_ALL_OPAQUE | TU_INSTANCE_ALL_NONOPAQUE;
    bool has_geometry = false;
};

size_t align_up(size_t bytes, size_t alignment) { return (bytes + alignment - 1) & ~(alignment - 1); }

void include(Aabb& box, const Aabb& other)
{
    for (unsigned axis = 0; axis < 3; ++axis) {
        box.min[axis] = std::min(box.min[axis], other.min[axis]);
        box.max[axis] = std::max(box.max[axis], other.max[axis]);
    }
}

bool valid(const Aabb& box)
{
    for (unsigned axis = 0; axis < 3; ++axis)
        if (!std::isfinite(box.min[axis]) || !std::isfinite(box.max[axis]) ||
            box.min[axis] > box.max[axis])
            return false;
    return true;
}

Aabb bounds(std::span<const Leaf> leaves)
{
    Aabb result = empty_box;
    for (const auto& leaf : leaves)
        include(result, leaf.bounds);
    return result;
}

uint32_t delta(float x, float base, bool upper)
{
    const float diff = x - base;
    const uint32_t bits = std::bit_cast<uint32_t>(diff);
    if (diff == 0)
        return 0;
    if (!std::isfinite(diff))
        return bits;
    return upper ? bits + 1 : bits - 1;
}

unsigned mantissa(uint32_t diff, unsigned exponent, bool upper)
{
    if (!diff)
        return 0;
    const unsigned float_exponent = diff >> 23;
    const unsigned shift = 16 + exponent - std::max(1u, float_exponent);
    const uint32_t significand = (diff & 0x7fffff) | (float_exponent ? 0x800000 : 0);
    if (shift >= 32)
        return upper && significand ? 1 : 0;
    const uint32_t bias = upper ? (uint32_t{1} << shift) - 1 : 0;
    return (significand + bias) >> shift;
}

tu_internal_node encode_box(uint32_t first, std::span<const Aabb> children, bool top)
{
    tu_internal_node box{};
    box.id = first;
    box.child_count = uint8_t(children.size());
    box.type_flags = top ? TU_NODE_TYPE_TLAS >> 16 : 0;
    for (auto& endpoints : box.mantissas)
        std::ranges::fill(endpoints[0], uint8_t{0xff});
    if (children.empty())
        return box;

    Aabb group = empty_box;
    for (const auto& child : children)
        include(group, child);

    for (unsigned axis = 0; axis < 3; ++axis) {
        const uint32_t bits = std::bit_cast<uint32_t>(group.min[axis]);
        box.bases[axis] = uint16_t((bits + (bits >> 31 ? 0xffff : 0)) >> 16);
        const float base = std::bit_cast<float>(uint32_t(box.bases[axis]) << 16);
        const uint32_t extent = delta(group.max[axis], base, true);
        // A nonzero subnormal extent uses the smallest normal shared exponent.
        const unsigned exponent = extent ? std::max(1u, (extent + 0xffff) >> 23) : 0;
        if (!std::isfinite(base) || exponent >= 255)
            throw std::invalid_argument("A830 BVH bounds exceed the representable node extent");
        box.exponents[axis] = uint8_t(exponent);

        for (size_t i = 0; i < children.size(); ++i) {
            const unsigned lo = mantissa(delta(children[i].min[axis], base, false), exponent, false);
            const unsigned hi = mantissa(delta(children[i].max[axis], base, true), exponent, true);
            if (lo > 255 || hi > 255)
                throw std::invalid_argument("A830 BVH box offsets exceed the mantissa");
            box.mantissas[i][0][axis] = uint8_t(lo);
            box.mantissas[i][1][axis] = uint8_t(hi);
        }
    }
    return box;
}

void encode_tree(Tree& tree, size_t index, std::span<Leaf> leaves, bool top)
{
    if (leaves.size() == 1) {
        std::memcpy(tree.nodes[index].bytes.data(), &leaves.front().node, AS_NODE_SIZE);
        return;
    }

    const size_t count = std::min(leaves.size(), fanout);
    const auto first = uint32_t(tree.nodes.size());
    if (count) {
        Aabb box = bounds(leaves);
        unsigned axis = 0;
        for (unsigned i = 1; i < 3; ++i)
            if (double(box.max[i]) - box.min[i] > double(box.max[axis]) - box.min[axis])
                axis = i;
        if (leaves.size() > fanout)
            std::stable_sort(leaves.begin(), leaves.end(), [axis](const Leaf& a, const Leaf& b) {
                return double(a.bounds.min[axis]) + a.bounds.max[axis] <
                       double(b.bounds.min[axis]) + b.bounds.max[axis];
            });
    }

    tree.nodes.resize(first + count);
    std::array<Aabb, fanout> boxes;
    for (size_t i = 0; i < count; ++i) {
        auto child = leaves.subspan(leaves.size() * i / count,
            leaves.size() * (i + 1) / count - leaves.size() * i / count);
        tree.nodes[first + i].parent = uint32_t(index);
        boxes[i] = bounds(child);
        encode_tree(tree, first + i, child, top);
    }

    const auto box = encode_box(count ? first : 0, std::span(boxes).first(count), top);
    std::memcpy(tree.nodes[index].bytes.data(), &box, AS_NODE_SIZE);
}

Leaf triangle_leaf(const Triangle& triangle)
{
    Leaf leaf{empty_box};
    for (unsigned i = 0; i < 3; ++i) {
        const auto& v = triangle.vertices[i];
        if (!valid(Aabb{v, v}))
            throw std::invalid_argument("non-finite A830 triangle coordinate");
        include(leaf.bounds, Aabb{v, v});
        std::ranges::copy(v, leaf.node.coords[i]);
    }
    leaf.node.type_flags = TU_NODE_TYPE_LEAF | (triangle.opaque ? 0 : TU_NODE_TYPE_NONOPAQUE);
    leaf.node.id = triangle.primitive_id;
    leaf.node.geometry_id = triangle.geometry_id;
    return leaf;
}

Leaf box_leaf(const Aabb& box)
{
    if (!valid(box))
        throw std::invalid_argument("invalid A830 AABB bounds");
    Leaf leaf{box};
    std::ranges::copy(box.min, leaf.node.coords[0]);
    std::ranges::copy(box.max, leaf.node.coords[1]);
    leaf.node.type_flags = TU_NODE_TYPE_LEAF | TU_NODE_TYPE_AABB |
                           (box.opaque ? 0 : TU_NODE_TYPE_NONOPAQUE);
    leaf.node.id = box.primitive_id;
    leaf.node.geometry_id = box.geometry_id;
    return leaf;
}

Tree make_blas(const Geometry& geometry)
{
    constexpr size_t max_leaves = UINT32_MAX / (AS_NODE_SIZE + sizeof(uint32_t));
    if (geometry.triangles.size() > max_leaves ||
        geometry.boxes.size() > max_leaves - geometry.triangles.size())
        throw std::invalid_argument("A830 BLAS leaves exceed the representable extent");

    std::vector<Leaf> leaves;
    leaves.reserve(geometry.triangles.size() + geometry.boxes.size());
    for (const auto& triangle : geometry.triangles)
        leaves.push_back(triangle_leaf(triangle));
    for (const auto& box : geometry.boxes)
        leaves.push_back(box_leaf(box));

    Tree tree;
    if (!geometry.boxes.empty() && geometry.triangles.empty())
        tree.flags |= TU_INSTANCE_ALL_AABB;
    for (const auto& leaf : leaves)
        tree.flags &= ~(leaf.node.type_flags & TU_NODE_TYPE_NONOPAQUE ?
                        TU_INSTANCE_ALL_OPAQUE : TU_INSTANCE_ALL_NONOPAQUE);
    tree.has_geometry = !leaves.empty();
    tree.bounds = bounds(leaves);
    encode_tree(tree, 0, leaves, false);
    return tree;
}

Transform inverse(const Transform& in)
{
    double m[3][6]{};
    for (unsigned row = 0; row < 3; ++row) {
        for (unsigned col = 0; col < 4; ++col)
            if (!std::isfinite(in[row][col]))
                throw std::invalid_argument("non-finite A830 instance transform");
        std::copy_n(in[row].begin(), 3, m[row]);
        m[row][3 + row] = 1;
    }

    for (unsigned col = 0; col < 3; ++col) {
        unsigned pivot = col;
        for (unsigned row = col + 1; row < 3; ++row)
            if (std::abs(m[row][col]) > std::abs(m[pivot][col]))
                pivot = row;
        if (m[pivot][col] == 0)
            throw std::invalid_argument("singular A830 instance transform");
        std::swap(m[col], m[pivot]);
        const double scale = m[col][col];
        for (double& v : m[col])
            v /= scale;
        for (unsigned row = 0; row < 3; ++row) {
            if (row == col)
                continue;
            const double factor = m[row][col];
            for (unsigned j = 0; j < 6; ++j)
                m[row][j] -= factor * m[col][j];
        }
    }

    Transform out{};
    for (unsigned row = 0; row < 3; ++row) {
        double translation = 0;
        for (unsigned col = 0; col < 3; ++col) {
            out[row][col] = float(m[row][3 + col]);
            translation -= m[row][3 + col] * in[col][3];
        }
        out[row][3] = float(translation);
        for (float x : out[row])
            if (!std::isfinite(x))
                throw std::invalid_argument("A830 inverse instance transform overflows");
    }
    return out;
}

Aabb transformed(const Aabb& box, const Transform& matrix)
{
    Aabb result{};
    for (unsigned row = 0; row < 3; ++row) {
        double min = matrix[row][3], max = min;
        for (unsigned col = 0; col < 3; ++col) {
            const double a = double(box.min[col]) * matrix[row][col];
            const double b = double(box.max[col]) * matrix[row][col];
            min += std::min(a, b);
            max += std::max(a, b);
        }
        result.min[row] = float(min);
        result.max[row] = float(max);
        if (result.min[row] > min)
            result.min[row] = std::nextafter(result.min[row], -infinity);
        if (result.max[row] < max)
            result.max[row] = std::nextafter(result.max[row], infinity);
    }
    return result;
}

struct Layout {
    size_t offset;
    size_t root;
    size_t bytes;
};

Layout layout(const Tree& tree, size_t records, size_t offset)
{
    const size_t root = align_up(AS_RECORD_SIZE * (1 + records) +
                                 tree.nodes.size() * sizeof(uint32_t), AS_NODE_SIZE);
    const size_t bytes = root + AS_NODE_SIZE * tree.nodes.size();
    // The encoder's offsets, node extents and copy metadata are 32-bit.
    if (bytes > UINT32_MAX - records * sizeof(uint64_t))
        throw std::invalid_argument("A830 BVH exceeds the representable extent");
    return {offset, root, bytes};
}

template<class Record>
void store(std::span<std::byte> image, size_t offset, const Record& record)
{
    std::memcpy(image.data() + offset, &record, sizeof(record));
}

void write_image(std::span<std::byte> storage, const Tree& tree, const Layout& layout,
                 uint64_t gpu_base, std::span<const tu_instance_descriptor> instances)
{
    auto image = storage.subspan(layout.offset, layout.bytes);
    const uint64_t address = gpu_base + layout.offset;
    tu_accel_struct_header header{};
    header.aabb = {{tree.bounds.min[0], tree.bounds.min[1], tree.bounds.min[2]},
                   {tree.bounds.max[0], tree.bounds.max[1], tree.bounds.max[2]}};
    header.bvh_ptr = address + layout.root;
    header.instance_flags = tree.flags;
    header.copy_dispatch_size[0] = uint32_t((layout.bytes + 2047) / 2048);
    header.copy_dispatch_size[1] = header.copy_dispatch_size[2] = 1;
    header.compacted_size = layout.bytes;
    header.serialization_size = layout.bytes + instances.size() * sizeof(uint64_t);
    header.size = layout.bytes - sizeof(vk_accel_struct_serialization_header);
    header.instance_count = instances.size();
    header.self_ptr = address;
    store(image, 0, header);

    for (size_t i = 0; i < instances.size(); ++i)
        store(image, AS_RECORD_SIZE * (i + 1), instances[i]);
    for (size_t i = 0; i < tree.nodes.size(); ++i) {
        store(image, layout.root - sizeof(uint32_t) * (i + 1), tree.nodes[i].parent);
        store(image, layout.root + AS_NODE_SIZE * i, tree.nodes[i].bytes);
    }
}

} // namespace

AccelerationStructure::AccelerationStructure(Buffer storage, size_t offset, size_t length,
                                             bool top_level)
    : storage_(std::move(storage)), offset_(offset), length_(length), top_level_(top_level) {}

std::shared_ptr<const AccelerationStructure> AccelerationStructure::from_gpu_build(
    Buffer storage, bool top_level, std::shared_ptr<const void> lifetime)
{
    return from_gpu_build(std::move(storage), top_level, std::move(lifetime), {});
}

std::shared_ptr<const AccelerationStructure> AccelerationStructure::from_gpu_build(
    Buffer storage, bool top_level, std::shared_ptr<const void> lifetime, Buffer blas_heap)
{
    const size_t length = storage.size();
    if (length < sizeof(tu_accel_struct_header) || storage.gpu_address() % header_alignment)
        throw std::invalid_argument("invalid native acceleration structure storage");
    auto structure = std::shared_ptr<AccelerationStructure>(
        new AccelerationStructure(std::move(storage), 0, length, top_level));
    structure->blas_heap_ = std::move(blas_heap);
    structure->lifetime_ = std::move(lifetime);
    return structure;
}

size_t AccelerationStructure::compacted_size() const
{
    tu_accel_struct_header header{};
    const auto bytes = storage_.contents();
    if (offset_ <= bytes.size() && sizeof(header) <= bytes.size() - offset_)
        std::memcpy(&header, bytes.data() + offset_, sizeof(header));
    return header.compacted_size <= length_ ? size_t(header.compacted_size) : 0;
}

uint64_t AccelerationStructure::gpu_resource_id() const { return storage_.gpu_address() + offset_; }

std::vector<std::byte> AccelerationStructure::snapshot() const
{
    const auto bytes = storage_.contents().subspan(offset_, length_);
    return {bytes.begin(), bytes.end()};
}

Binding AccelerationStructure::bind(unsigned slot) const
{
    return {slot, {}, 0, 0, shared_from_this()};
}

Scene build_scene(Engine& engine, std::span<const Geometry> geometry,
                  std::span<const Instance> instances)
{
    if (!engine.supports_raytracing())
        throw std::runtime_error("PianoA830 raytracing fuse is clear");
    if (instances.size() > UINT32_MAX / AS_RECORD_SIZE)
        throw std::invalid_argument("too many A830 instance records");

    std::vector<Tree> blases;
    std::vector<Layout> placements;
    size_t bytes = 0;
    for (const auto& input : geometry) {
        blases.push_back(make_blas(input));
        placements.push_back(layout(blases.back(), 0, align_up(bytes, header_alignment)));
        bytes = placements.back().offset + placements.back().bytes;
    }

    std::vector<Leaf> leaves;
    std::vector<tu_instance_descriptor> descriptors(instances.size());
    for (size_t i = 0; i < instances.size(); ++i) {
        const auto& instance = instances[i];
        if (instance.blas >= blases.size())
            throw std::invalid_argument("invalid A830 instance BLAS index");
        auto& desc = descriptors[i];
        const auto wto = inverse(instance.object_to_world);
        std::memcpy(desc.wto_matrix.values, wto.data(), sizeof(desc.wto_matrix));
        std::memcpy(desc.otw_matrix.values, instance.object_to_world.data(), sizeof(desc.otw_matrix));
        const auto& blas = blases[instance.blas];
        desc.bvh_offset = uint32_t(placements[instance.blas].root);

        if (blas.has_geometry) {
            const auto box = transformed(blas.bounds, instance.object_to_world);
            Leaf leaf = box_leaf(box);
            leaf.node.type_flags = TU_NODE_TYPE_LEAF | TU_NODE_TYPE_TLAS;
            leaf.node.id = uint32_t(i);
            leaf.node.coords[2][0] = std::bit_cast<float>((uint32_t(instance.mask) << 8) | blas.flags);
            leaves.push_back(leaf);
        }
        desc.custom_instance_index = instance.user_id;
    }

    Tree tlas;
    tlas.bounds = bounds(leaves);
    encode_tree(tlas, 0, leaves, true);
    // Traversal initializes the committed instance index to zero on misses.
    // Keep that record readable even when the TLAS is empty.
    const auto top = layout(tlas, std::max(size_t{1}, instances.size()),
                            align_up(bytes, header_alignment));
    Buffer storage = engine.allocate(top.offset + top.bytes);
    const uint64_t base = storage.gpu_address();
    if (base % header_alignment)
        throw std::logic_error("A830 allocator returned an unaligned BVH header IOVA");
    const auto memory = storage.contents();
    for (size_t i = 0; i < instances.size(); ++i) {
        const auto& placement = placements[instances[i].blas];
        descriptors[i].bvh_ptr = base + placement.offset + placement.root;
    }

    Scene scene;
    for (size_t i = 0; i < blases.size(); ++i) {
        const auto& placement = placements[i];
        write_image(memory, blases[i], placement, base, {});
        scene.blas.emplace_back(new AccelerationStructure(storage, placement.offset, placement.bytes, false));
    }
    write_image(memory, tlas, top, base, descriptors);
    scene.tlas.reset(new AccelerationStructure(storage, top.offset, top.bytes, true));
    return scene;
}

} // namespace piano::a830::rt
