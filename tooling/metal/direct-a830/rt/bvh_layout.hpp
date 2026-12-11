/* SPDX-License-Identifier: MIT */
#pragma once

#include "bvh.hpp"
#include "bvh/tu_bvh_defines.h"
#include "ray_query.h"

#include <cstring>
#include <functional>

namespace piano::a830::rt {

static_assert(sizeof(tu_accel_struct_header) == 128);
static_assert(sizeof(tu_instance_descriptor) == 128);
static_assert(sizeof(tu_internal_node) == 64);
static_assert(sizeof(tu_leaf_node) == 64);
static_assert(offsetof(tu_accel_struct_header, bvh_ptr) == 24);
static_assert(offsetof(tu_accel_struct_header, self_ptr) == 80);
static_assert(offsetof(tu_instance_descriptor, wto_matrix) == 16);
static_assert(offsetof(tu_instance_descriptor, otw_matrix) == 80);
static_assert(offsetof(tu_leaf_node, type_flags) == 60);
static_assert(offsetof(tu_internal_node, mantissas) == 10);
static_assert(offsetof(tu_internal_node, exponents) == 58);
static_assert(offsetof(tu_internal_node, type_flags) == 62);

template<class Record>
Record read_record(std::span<const std::byte> image, size_t offset)
{
    Record record{};
    std::memcpy(&record, image.data() + offset, sizeof(record));
    return record;
}

using Resolve = std::function<std::span<const std::byte>(uint64_t address, size_t bytes)>;

// Resolve must return only mapped bytes owned by the caller (in the mock,
// only from the Submit IB list). Read each referenced BLAS through that view.
bool validate_bvh(std::span<const std::byte> image, uint64_t iova, unsigned kind,
                  const Resolve& resolve);

} // namespace piano::a830::rt
