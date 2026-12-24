/* SPDX-License-Identifier: MIT */
// SP_CS_WGE_CNTL of real dispatches against Turnip's tu_cs_wge_cntl
// (Mesa 38c71656bed and be1c90639d6): the workgroup order and the tile height.
#include "PianoGpuInputs.h"
#include "compiler.h"
#include "pm4.hpp"
#include "RegisterPack.hpp"

#include <cstdlib>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <vector>

#define REQUIRE(test) do { if (!(test)) throw std::runtime_error(#test); } while (false)

using namespace piano::a830;
using namespace piano::a830::detail;

namespace {
struct Shader {
    piano_direct_shader code{};
    const char* error = nullptr;
    ~Shader() { std::free(code.binary); }
};

void compile(const std::vector<uint8_t>& air, const char* entry, Shader& shader)
{
    const auto consume = +[](void* context, const uint32_t* words, size_t count, const char* name,
                             const piano_direct_air_abi* abi) {
        auto& s = *static_cast<Shader*>(context);
        return piano_direct_compile_air_spirv(PIANO_GPU_CHIP_ID, 0, words, count, name, abi, &s.code, &s.error);
    };
    const uint32_t local[] = {8, 8, 1};
    char error[2048]{};
    if (piano_direct_translate_air(air.data(), air.size(), entry, local, false, nullptr, 0,
                                   consume, &shader, error, sizeof(error)))
        throw std::runtime_error(shader.error ? shader.error : error);
}

struct Order {
    bool z_column;
    uint32_t width, height;
    bool operator==(const Order&) const = default;
};

Order order(piano_direct_shader shader, Size local, Size groups, bool indirect = false)
{
    std::copy(local.begin(), local.end(), shader.local);
    Dispatch dispatch{
        shader, groups,
        {0x10000, build_preamble().size() * sizeof(uint32_t)},
        {0x20000, (shader.binary_bytes + 127u) & ~127u},
        {0x40000, sizeof(ArgumentTable)},
        {0x41000, 256},
        {0x42000, 4},
        {},
        1,
    };
    dispatch.root_table = {0x50000, sizeof(RootTable)};
    dispatch.air_data = {0x52000, sizeof(AirData)};
    dispatch.descriptors = {0x54000, 64 * 64};
    dispatch.storage = {0x5a000, sizeof(ArgumentTable)};
    dispatch.ibo_table = {0x5c000, 64 * 64};
    for (unsigned slot = 0; slot < PIANO_DIRECT_BINDINGS; ++slot)
        if (shader.bindings & (1u << slot))
            dispatch.arguments[slot] = {0x60000 + 0x1000 * slot, 256};
    if (indirect)
        dispatch.indirect = {0x58000, sizeof(Size)};
    const auto words = build_dispatch(dispatch);
    REQUIRE(validate_dispatch(words, dispatch, pack_arguments(dispatch)));
    std::span<const uint32_t> stream(words);
    Order found{};
    unsigned count = 0;
    const uint32_t wge_cntl = SP_CS_WGE_CNTL(A8XX, 0).reg;
    while (!stream.empty()) {
        Packet packet{};
        REQUIRE(read_packet(stream, packet));
        if (!packet.register_write || packet.id != wge_cntl)
            continue;
        const uint32_t value = packet.payload.front();
        found = {bool(value & A7XX_SP_CS_WGE_CNTL_WORKGROUPRASTORDERZFIRSTEN),
                 (value & A7XX_SP_CS_WGE_CNTL_WGTILEWIDTH__MASK) >> A7XX_SP_CS_WGE_CNTL_WGTILEWIDTH__SHIFT,
                 (value & A7XX_SP_CS_WGE_CNTL_WGTILEHEIGHT__MASK) >> A7XX_SP_CS_WGE_CNTL_WGTILEHEIGHT__SHIFT};
        ++count;
    }
    REQUIRE(count == 1);
    return found;
}

constexpr Order column(uint32_t y)
{
    return {true, 4, y % 8 == 0 ? 3u : y % 4 == 0 ? 5u : y % 2 == 0 ? 9u : 17u};
}

// The smallest tile that is a multiple of 16 invocations tall.
constexpr Order slices(uint32_t y)
{
    uint32_t height = 1;
    while (height * y % 16)
        ++height;
    return {false, 4, height};
}

void test(const char* path)
{
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    REQUIRE(input && input.tellg() > 0);
    std::vector<uint8_t> air(static_cast<size_t>(input.tellg()));
    input.seekg(0);
    REQUIRE(input.read(reinterpret_cast<char*>(air.data()), air.size()));

    for (const char* entry : {"order_write_3d", "order_write_array", "order_write_heap_3d"}) {
        Shader shader;
        compile(air, entry, shader);
        REQUIRE(shader.code.writes_3d_image);
        for (uint32_t y = 1; y <= 128; ++y) {
            REQUIRE(order(shader.code, {8, y, 1}, {2, 2, 32}) == slices(y));
            // A group that spans slices never uses the column order.
            REQUIRE(order(shader.code, {8, y, 4}, {512, 512, 8}) == slices(y));
            REQUIRE(order(shader.code, {8, y, 4}, {1, 1, 1}, true) == slices(y));
            // An indirect group count is not known while encoding.
            REQUIRE(order(shader.code, {8, y, 1}, {1, 1, 1}, true) == column(y));
        }
        // 128 x 128 invocations are the largest slice in slice order.
        REQUIRE(order(shader.code, {8, 8, 1}, {16, 16, 64}) == slices(8));
        REQUIRE(order(shader.code, {8, 8, 1}, {16, 17, 64}) == column(8));
        REQUIRE(order(shader.code, {8, 8, 1}, {17, 16, 64}) == column(8));
        // The product exceeds 32 bits.
        REQUIRE(order(shader.code, {8, 8, 1}, {1u << 16, 1u << 16, 1}) == column(8));
    }
    for (const char* entry : {"order_write_2d", "order_read_3d"}) {
        Shader shader;
        compile(air, entry, shader);
        REQUIRE(!shader.code.writes_3d_image);
        for (uint32_t y = 1; y <= 128; ++y)
            for (const uint32_t z : {1u, 4u})
                REQUIRE(order(shader.code, {8, y, z}, {2, 2, 32}) == column(y));
    }
    std::cout << "3D and array writes run slice by slice, everything else keeps the z column order\n";
}
} // namespace

int main(int argc, char** argv)
{
    try {
        REQUIRE(argc == 2);
        test(argv[1]);
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
