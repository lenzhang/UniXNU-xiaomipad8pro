// SPDX-License-Identifier: MIT
#pragma once

#include "../gfx/DirectGraphicsPipeline.hpp"
#include "compiler/shader_enums.h"

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

// A software model of a patch pipeline's hull and domain stages for the host tests: it runs the NIR
// the Direct compiler hands to ir3's back end, one invocation at a time, against the driver block the
// engine uploads and memory of exact extents. A subgroup is the one invocation. A load outside those extents throws, whatever the shader
// would have done with the value.
namespace piano::a830::model {

struct ModelMemory {
    uint64_t iova;
    std::vector<uint8_t> bytes;
};

// The textures of a stage, by the entries of its descriptor heap that the shader names.
struct ModelSampling {
    std::function<std::array<float, 4>(uint32_t texture, std::optional<uint32_t> sampler)> sample; // No sampler: a fetch.
    std::function<std::array<uint32_t, 2>(uint32_t texture)> size;
};

// Values by varying slot and component, as bits.
using ModelValues = std::map<std::pair<unsigned, unsigned>, uint32_t>;

struct ModelRun {
    ModelValues outputs;
    unsigned loads = 0; // The loads of the bound memory.
};

struct PatchLevels {
    std::array<float, 4> outer{};
    std::array<float, 2> inner{};
    ModelValues patch; // What the domain stage reads.
    unsigned loads = 0;
};

class PatchModel {
public:
    PatchModel(std::span<const uint8_t> library, const std::string& vertex, const std::string& fragment,
               const gfx::Options& options);
    ~PatchModel();

    // One patch: its position (patchStart included) and its instance (the base instance included).
    PatchLevels hull(uint32_t position, uint32_t instance, std::span<const uint32_t> block,
                     std::span<const ModelMemory> memory) const;
    // One point of the patch.
    ModelRun domain(const PatchLevels& patch, std::array<float, 3> at, std::span<const uint32_t> block,
                    std::span<const ModelMemory> memory, const ModelSampling& sampling = {}) const;

private:
    struct Native;
    std::unique_ptr<Native> native_;
};

} // namespace piano::a830::model
