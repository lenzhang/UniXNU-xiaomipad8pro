/* SPDX-License-Identifier: MIT */
#pragma once
#include "DirectRayScene.inc"
#include <shared_mutex>

namespace {
// Hybrid queues can execute deferred callbacks concurrently. Keep a writer
// out from the generation check through ray retirement. Ordinary compute
// batches take no lock, and independent readers can overlap.
[[clang::no_destroy]] static std::shared_mutex gBridgeASLock;

struct DirectBridgeScene : DirectScene {
    size_t compacted_size() const
    {
        std::shared_lock guard(gBridgeASLock);
        checkCurrent();
        return structure->compacted_size();
    }
};

struct DirectRayBatch : direct::Engine::Batch {
    std::vector<DirectSceneRef> scenes;

    void append(Dispatch dispatch, const auto& slots)
    {
        for (const auto& binding : dispatch.bindings)
            if (binding.acceleration_structure)
                scenes.push_back(slots[binding.index].acceleration);
        dispatches.push_back(std::move(dispatch));
    }

    auto acquire() const
    {
        std::shared_lock lock(gBridgeASLock, std::defer_lock);
        if (!scenes.empty()) {
            lock.lock();
            for (const auto& scene : scenes)
                scene->checkReady();
        }
        return lock;
    }
};
} // namespace
