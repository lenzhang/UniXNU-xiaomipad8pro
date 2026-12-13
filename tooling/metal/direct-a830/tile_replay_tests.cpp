/* SPDX-License-Identifier: MIT */
// Optional private compiler fixtures. Ordinals below refer only to the
// capture order. No names or fingerprints enter compiler decisions.
#include "cache/ComputeArtifact.hpp"
#include "pm4.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>

using namespace piano::a830;

namespace {
struct Fixture {
    const char* file;
    unsigned units, folded_units;
    bool tile = false;
};

constexpr Fixture cases[] = {
    {"0533", 125, 125, true}, {"0550", 124, 124, true}, {"0552", 216, 127, true},
    {"0946", 25, 25}, {"0947", 27, 27}, {"0948", 25, 25}, {"0949", 27, 27},
    {"0950", 25, 25}, {"0951", 28, 28}, {"0952", 25, 25}, {"0953", 28, 28},
    {"0954", 25, 25}, {"1595", 111, 111}, {"1605", 24, 24},
};

struct Compile {
    const Fixture& fixture;
    uint32_t chip, mask;
    uint64_t trap;
    piano_grid_part part;
};

int replay(void* context, const uint32_t* words, size_t count, const char* entry,
           const piano_direct_air_abi* abi)
{
    const auto& [fixture, chip, mask, trap, part] = *static_cast<Compile*>(context);
    const char* error = nullptr;
    piano_direct_shader shader{};
    if (piano_direct_compile_grid_partition(chip, trap, words, count, entry, abi, mask, part, &shader, &error))
        throw std::runtime_error(error ? error : "compilation failed");
    std::free(shader.binary);
    const bool fold = piano_direct_fold_tile_exports_enabled();
    const bool pipeline = detail::can_pipeline(shader, false);
    std::cout << fixture.file << " units=" << shader.instruction_units << " pipeline=" << pipeline << '\n';
    return shader.instruction_units != (fold ? fixture.folded_units : fixture.units) ||
           (fixture.tile && pipeline != fold);
}
} // namespace

int main()
{
    const char* directory = std::getenv("PIANO_DIRECT_TEST_CAPTURE_DIR");
    if (!directory || !*directory)
        return 77;
    for (const auto& fixture : cases) {
        const auto path = std::filesystem::path(directory) / (std::string(fixture.file) + ".input");
        // Two artifact::append fields (chip/mask/part/reserved and trap)
        // followed by the normal store_translation payload.
        const auto length = std::filesystem::file_size(path);
        constexpr size_t prefix = 2 * sizeof(uint32_t) + 4 * sizeof(uint32_t) + sizeof(uint64_t);
        if (length <= prefix || length > artifact::max_artifact_bytes)
            return 1;
        std::vector<std::byte> bytes(length);
        std::ifstream file(path, std::ios::binary);
        if (!file.read(reinterpret_cast<char*>(bytes.data()), length))
            return 1;
        artifact::Reader reader(std::span<const std::byte>(bytes).first(prefix));
        const auto fields = reader.read<uint32_t>();
        const auto trap = reader.read<uint64_t>();
        Compile input{fixture, fields.at(0), fields.at(1), trap.at(0), piano_grid_part(fields.at(2))};
        DirectCachedShader packet({}, bytes.data() + prefix, length - prefix);
        if (!artifact::restore_translation(packet, replay, &input))
            return 1;
    }
}
