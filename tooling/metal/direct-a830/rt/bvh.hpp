/* SPDX-License-Identifier: MIT */
#pragma once

#include "piano_a830_direct.hpp"

namespace piano::a830::rt {

using Point = std::array<float, 3>;
// Three row-major affine rows. The last element of each row is a translation.
using Transform = std::array<std::array<float, 4>, 3>;
inline constexpr Transform identity{{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}}};

struct Triangle {
    std::array<Point, 3> vertices;
    uint32_t primitive_id = 0;
    uint32_t geometry_id = 0;
    bool opaque = true;
};

struct Aabb {
    Point min, max;
    uint32_t primitive_id = 0;
    uint32_t geometry_id = 0;
    bool opaque = true;
};

struct Geometry {
    std::span<const Triangle> triangles;
    std::span<const Aabb> boxes{};
};

struct Instance {
    size_t blas;
    Transform object_to_world = identity;
    uint32_t user_id = 0;
    uint8_t mask = 0xff;
};

struct Scene;

class AccelerationStructure : public std::enable_shared_from_this<AccelerationStructure> {
public:
    static std::shared_ptr<const AccelerationStructure> from_gpu_build(
        Buffer storage, bool top_level, std::shared_ptr<const void> lifetime);
    static std::shared_ptr<const AccelerationStructure> from_gpu_build(
        Buffer storage, bool top_level, std::shared_ptr<const void> lifetime, Buffer blas_heap);
    uint64_t gpu_resource_id() const;
    size_t compacted_size() const;
    Binding bind(unsigned slot) const;
    std::vector<std::byte> snapshot() const;

private:
    AccelerationStructure(Buffer storage, size_t offset, size_t length, bool top_level);
    AccelerationStructure(const AccelerationStructure&) = delete;
    Buffer storage_, blas_heap_;
    size_t offset_;
    size_t length_;
    bool top_level_;
    std::shared_ptr<const void> lifetime_;

    friend struct detail::EngineState;
    friend Scene build_scene(Engine&, std::span<const Geometry>, std::span<const Instance>);
};

struct Scene {
    std::vector<std::shared_ptr<const AccelerationStructure>> blas;
    std::shared_ptr<const AccelerationStructure> tlas;
};

// Builds a single-level scene. All referenced headers, instance records,
// parents and nodes live in one allocation retained by each scene binding.
Scene build_scene(Engine& engine, std::span<const Geometry> geometry,
                  std::span<const Instance> instances = {});

} // namespace piano::a830::rt
