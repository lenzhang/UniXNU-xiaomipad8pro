/* SPDX-License-Identifier: MIT */
#pragma once
#include "rt/bvh.hpp"

struct DirectRange;

namespace {
namespace bvh = direct::rt;
struct DirectASHeap;
struct DirectASPlacement {
    // A retired build never keeps its own placement alive.
    std::weak_ptr<const bvh::AccelerationStructure> completed;
    std::shared_ptr<DirectASHeap> pool;
    direct::Buffer buffer;
    size_t offset;
    ~DirectASPlacement();
};

// Recording takes a reference to this generation. A nonzero header might
// still belong to a previous build at the very same GPU address.
struct DirectScene;
using DirectSceneRef = std::shared_ptr<const DirectScene>;
struct DirectScene {
    std::shared_ptr<DirectASPlacement> placement;
    std::shared_ptr<const bvh::AccelerationStructure> structure;
    std::vector<DirectSceneRef> children;
    bool top = false;

    DirectRange range() const;

    void checkCurrent() const
    {
        if (placement->completed.lock() != structure)
            throw std::invalid_argument("Direct acceleration structure build did not complete or was replaced");
    }

    void checkReady() const
    {
        checkCurrent();
        for (const auto& child : children)
            child->checkReady();
    }

    // Called on the serial NAM worker or under the bridge AS lock. The
    // callback returns only after the last GPU writer's fence has retired.
    template<class Write> void write(Write&& encode) const
    {
        for (const auto& child : children)
            child->checkReady();
        placement->completed.reset();
        encode();
        if (!structure->compacted_size())
            throw std::runtime_error("Direct GPU rejected BVH input");
        placement->completed = structure;
    }
};
} // namespace
