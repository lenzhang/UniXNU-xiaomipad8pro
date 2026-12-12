/* SPDX-License-Identifier: MIT */
#include "bvh_layout.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <unordered_map>

namespace piano::a830::rt {
namespace {

bool fits(size_t extent, size_t offset, size_t bytes)
{
    return offset <= extent && bytes <= extent - offset;
}

bool finite_bounds(const Aabb& box)
{
    for (unsigned i = 0; i < 3; ++i)
        if (!std::isfinite(box.min[i]) || !std::isfinite(box.max[i]) || box.min[i] > box.max[i])
            return false;
    return true;
}

Aabb leaf_bounds(const tu_leaf_node& leaf)
{
    Aabb box{};
    for (unsigned i = 0; i < 3; ++i) {
        box.min[i] = leaf.coords[0][i];
        box.max[i] = leaf.coords[1][i];
        if (!(leaf.type_flags & (TU_NODE_TYPE_TLAS | TU_NODE_TYPE_AABB))) {
            box.min[i] = std::min({box.min[i], box.max[i], leaf.coords[2][i]});
            box.max[i] = std::max({leaf.coords[0][i], box.max[i], leaf.coords[2][i]});
        }
    }
    return box;
}

bool encloses(const tu_internal_node& node, unsigned child, const Aabb& box)
{
    for (unsigned axis = 0; axis < 3; ++axis) {
        const double base = std::bit_cast<float>(uint32_t(node.bases[axis]) << 16);
        const double unit = std::ldexp(1.0, int(node.exponents[axis]) - 134);
        const double min = base + node.mantissas[child][0][axis] * unit;
        const double max = base + node.mantissas[child][1][axis] * unit;
        if (!std::isfinite(min) || !std::isfinite(max) || min > box.min[axis] || max < box.max[axis])
            return false;
    }
    return true;
}

bool check_tree(std::span<const std::byte> image, size_t root, size_t count, bool top,
                const tu_accel_struct_header& header)
{
    std::vector<uint32_t> parents(count, VK_BVH_INVALID_NODE);
    std::vector<Aabb> bounds(count);
    std::vector<bool> instance_leaves(header.instance_count);
    for (size_t i = 0; i < count; ++i) {
        const size_t offset = root + i * AS_NODE_SIZE;
        const auto leaf = read_record<tu_leaf_node>(image, offset);
        if ((i && parents[i] == VK_BVH_INVALID_NODE) ||
            read_record<uint32_t>(image, root - 4 * (i + 1)) != parents[i])
            return false;
        if (leaf.type_flags & TU_NODE_TYPE_LEAF) {
            if (bool(leaf.type_flags & TU_NODE_TYPE_TLAS) != top)
                return false;
            if (top) {
                if (leaf.id >= header.instance_count || instance_leaves[leaf.id])
                    return false;
                instance_leaves[leaf.id] = true;
            }
            continue;
        }
        const auto box = read_record<tu_internal_node>(image, offset);
        if (box.type_flags != (top ? TU_NODE_TYPE_TLAS >> 16 : 0) || box.child_count > 8 ||
            (box.child_count ? box.id <= i || !fits(count, box.id, box.child_count) : count != 1))
            return false;
        for (unsigned c = 0; c < box.child_count; ++c) {
            auto& parent = parents[box.id + c];
            if (parent != VK_BVH_INVALID_NODE)
                return false;
            parent = uint32_t(i);
        }
        for (unsigned c = box.child_count; c < 8; ++c)
            for (unsigned axis = 0; axis < 3; ++axis)
                if (box.mantissas[c][0][axis] != 0xff || box.mantissas[c][1][axis])
                    return false;
    }

    for (size_t i = count; i--;) {
        const size_t offset = root + i * AS_NODE_SIZE;
        const auto leaf = read_record<tu_leaf_node>(image, offset);
        if (leaf.type_flags & TU_NODE_TYPE_LEAF) {
            bounds[i] = leaf_bounds(leaf);
            if (!finite_bounds(bounds[i]))
                return false;
            continue;
        }
        const auto box = read_record<tu_internal_node>(image, offset);
        if (!box.child_count)
            return true;
        bounds[i] = bounds[box.id];
        for (unsigned c = 0; c < box.child_count; ++c) {
            const auto& child = bounds[box.id + c];
            if (!encloses(box, c, child))
                return false;
            for (unsigned axis = 0; axis < 3; ++axis) {
                bounds[i].min[axis] = std::min(bounds[i].min[axis], child.min[axis]);
                bounds[i].max[axis] = std::max(bounds[i].max[axis], child.max[axis]);
            }
        }
    }
    return bounds.front().min == Point{header.aabb.min.x, header.aabb.min.y, header.aabb.min.z} &&
           bounds.front().max == Point{header.aabb.max.x, header.aabb.max.y, header.aabb.max.z};
}

} // namespace

bool validate_bvh(std::span<const std::byte> image, uint64_t iova, unsigned kind,
                  const Resolve& resolve)
{
    if (!iova || iova % 256 || image.size() < AS_RECORD_SIZE || image.size() > UINT32_MAX ||
        iova > UINT64_MAX - image.size() || (kind != PIANO_RT_BLAS && kind != PIANO_RT_TLAS))
        return false;
    const auto header = read_record<tu_accel_struct_header>(image, 0);
    if (header.self_ptr != iova || header.bvh_ptr < iova || header.compacted_size < AS_RECORD_SIZE ||
        header.compacted_size > image.size())
        return false;

    // Metal binds the allocation, which may include alignment padding. Only
    // the compacted prefix belongs to the tree and may satisfy an offset.
    image = image.first(size_t(header.compacted_size));
    const size_t root = header.bvh_ptr - iova;
    if (root % AS_NODE_SIZE || !fits(image.size(), root, AS_NODE_SIZE) ||
        (image.size() - root) % AS_NODE_SIZE)
        return false;
    const size_t count = (image.size() - root) / AS_NODE_SIZE;
    const bool top = kind == PIANO_RT_TLAS;
    const size_t records = top ? std::max(uint64_t{1}, header.instance_count) : 0;
    if ((!top && header.instance_count) || root < AS_RECORD_SIZE ||
        records > (root - AS_RECORD_SIZE) / AS_RECORD_SIZE ||
        count > (root - AS_RECORD_SIZE * (1 + records)) / sizeof(uint32_t) ||
        header.copy_dispatch_size[0] != (image.size() + 2047) / 2048 ||
        header.copy_dispatch_size[1] != 1 || header.copy_dispatch_size[2] != 1 ||
        header.serialization_size != image.size() + header.instance_count * sizeof(uint64_t) ||
        header.size != image.size() - sizeof(vk_accel_struct_serialization_header))
        return false;

    std::unordered_map<uint64_t, uint64_t> child_roots;
    for (size_t i = 0; i < header.instance_count; ++i) {
        const auto desc = read_record<tu_instance_descriptor>(image, AS_RECORD_SIZE * (i + 1));
        if (desc.bvh_ptr < desc.bvh_offset)
            return false;
        const uint64_t child = desc.bvh_ptr - desc.bvh_offset;
        auto [it, inserted] = child_roots.try_emplace(child, desc.bvh_ptr);
        if (!inserted) {
            if (it->second != desc.bvh_ptr)
                return false;
            continue;
        }
        const auto bytes = resolve(child, AS_RECORD_SIZE);
        if (bytes.size() != AS_RECORD_SIZE)
            return false;
        const auto blas = read_record<tu_accel_struct_header>(bytes, 0);
        if (blas.bvh_ptr != desc.bvh_ptr || blas.compacted_size > UINT32_MAX)
            return false;
        const auto full = resolve(child, size_t(blas.compacted_size));
        if (full.size() != blas.compacted_size || !validate_bvh(full, child, PIANO_RT_BLAS, resolve))
            return false;
    }

    return check_tree(image, root, count, top, header);
}

} // namespace piano::a830::rt
