// SPDX-License-Identifier: MIT
#pragma once

#include "piano_a830_direct.hpp"

#include <algorithm>
#include <iterator>
#include <stdexcept>

namespace piano::a830::gb71 {

using Bytes = std::vector<std::byte>;

template<class T>
std::span<const std::byte> bytes(const T& object)
{
    return std::as_bytes(std::span(&object, 1));
}

template<class T>
Bytes copy(const T& object)
{
    const auto view = bytes(object);
    return {view.begin(), view.end()};
}

struct BufferData {
    Bytes initial;
    Bytes expected;
    std::optional<size_t> alias;

    size_t size() const { return std::max(initial.size(), expected.size()); }
};

struct ImageData {
    PixelFormat format;
    uint32_t width;
    uint32_t height;
    Bytes initial;
    Bytes expected;

    size_t row_bytes() const { return std::max(initial.size(), expected.size()) / height; }
};

struct Step {
    const char* entry;
    Size local;
    Size groups;
    // Each array position is the Metal index. A negative resource index is unused.
    std::vector<int> buffers;
    std::vector<int> textures;
    std::vector<ThreadgroupMemory> shared;
    std::vector<FunctionConstant> constants;
    bool dependency = false;
};

struct Fixture {
    std::vector<BufferData> buffers;
    std::vector<ImageData> images;
    std::vector<Step> steps;
    bool heap = false;
};

inline Fixture background_blur()
{
    constexpr uint32_t width = 16;
    std::array<float, width> input{}, first{}, twice{};
    for (uint32_t x = 0; x < width; ++x)
        input[x] = float((x * 3) % 11);
    const auto blur = [=](const auto& source, auto& output) {
        for (uint32_t x = 0; x < width; ++x)
            output[x] = (source[x ? x - 1 : 0] + 2 * source[x] +
                         source[std::min(x + 1, width - 1)]) * 0.25f;
    };
    blur(input, first);
    blur(first, twice);
    return {
        .buffers = {{copy(input)}, {{}, copy(first)}, {{}, copy(first)},
                    {{}, copy(twice)}, {{}, copy(first), 1}, {copy(width)}},
        .steps = {{"gb_background_blur", {width,1,1}, {1,1,1}, {0,1,-1,-1,5}},
                  {"gb_background_blur", {width,1,1}, {1,1,1}, {0,2,-1,-1,5}},
                  {"gb_background_blur", {width,1,1}, {1,1,1}, {4,3,-1,-1,5}, {}, {}, {}, true}},
        .heap = true,
    };
}

inline Fixture fluid()
{
    std::array<std::array<float, 4>, 16> input{}, expected{};
    for (unsigned x = 0; x < input.size(); ++x)
        for (unsigned c = 0; c < 4; ++c)
            input[x][c] = float(x + c);
    for (unsigned x = 0; x < input.size(); ++x)
        for (unsigned c = 0; c < 4; ++c)
            expected[x][c] = (input[x][c] + input[x ^ 1][c]) * 0.5f;
    return {.buffers = {{copy(input)}, {{}, copy(expected)}},
            .steps = {{"gb_fluid", {16,1,1}, {1,1,1}, {0,1}}}};
}

inline Fixture photo_filter()
{
    std::array<std::array<float, 4>, 8> input{}, expected{};
    const std::array lut{std::array{0.f, 2.f, 4.f, 8.f}, std::array{8.f, 10.f, 12.f, 16.f}};
    for (unsigned x = 0; x < input.size(); ++x) {
        input[x][0] = float(x);
        for (unsigned c = 0; c < 4; ++c)
            expected[x][c] = lut[0][c] + float(x);
    }
    return {.buffers = {{copy(input)}, {{}, copy(expected)}, {copy(lut)}},
            .steps = {{"gb_photo_filter", {8,1,1}, {1,1,1}, {0,1,2}}}};
}

inline Fixture face_tracking()
{
    std::array<uint32_t, 128> scores{};
    for (unsigned lane = 0; lane < scores.size(); ++lane)
        scores[lane] = lane + 1;
    return {.buffers = {{{}, copy(scores)}, {{}, copy(uint32_t(40))}},
            .steps = {{"gb_face_tracking", {128,1,1}, {1,1,1}, {0,1}}}};
}

template<class Pixel>
std::array<ImageData, 2> image_pair(PixelFormat format, Pixel input, Pixel expected)
{
    constexpr uint32_t width = 48, height = 2;
    std::array<Pixel, width * height> src, dst;
    src.fill(input);
    dst.fill(expected);
    return {ImageData{format, width, height, copy(src), {}},
            ImageData{format, width, height, {}, copy(dst)}};
}

inline Fixture horizon()
{
    Fixture fixture;
    const auto add = [&](auto pair, const char* entry) {
        const int index = int(fixture.images.size());
        std::ranges::move(pair, std::back_inserter(fixture.images));
        fixture.steps.push_back({entry, {16,2,1}, {3,1,1}, {}, {index,index + 1}});
    };
    add(image_pair(PixelFormat::r16_float, uint16_t(0x3c00), uint16_t(0x4000)), "gb_horizon_half");
    add(image_pair(PixelFormat::rg16_float, std::array<uint16_t, 2>{0x4000, 0x4200},
                   std::array<uint16_t, 2>{0x4200, 0x4600}), "gb_horizon_half");
    add(image_pair(PixelFormat::r16_uint, uint16_t(65000), uint16_t(65003)), "gb_horizon_ushort");
    add(image_pair(PixelFormat::rgba8_uint, std::array<uint8_t, 4>{253, 252, 0, 17},
                   std::array<uint8_t, 4>{255, 255, 255, 17}), "gb_horizon_uint");
    std::array<uint32_t, 64> edges{};
    std::array<uint32_t, 4> votes{};
    for (unsigned lane = 0; lane < edges.size(); ++lane)
        edges[lane] = (lane * 7) ^ (lane / 9);
    for (unsigned lane = 0; lane < edges.size(); ++lane)
        votes[edges[lane ^ 32] & 3] += edges[lane] >> 2;
    fixture.buffers = {{copy(edges)}, {{}, copy(votes)}};
    fixture.steps.push_back({"gb_horizon_scores", {64,1,1}, {1,1,1}, {0,1}, {}, {{0,1024},{1,2048}}});
    return fixture;
}

inline Fixture super_resolution()
{
    std::array<float, 128> scores{}, expected{};
    for (unsigned lane = 0; lane < scores.size(); ++lane) {
        scores[lane] = lane % 2 ? 3.0f : 1.0f;
        expected[lane] = scores[lane] / 256.0f;
    }
    return {.buffers = {{copy(scores)}, {{}, copy(expected)}},
            .steps = {{"gb_super_resolution", {128,1,1}, {1,1,1}, {0,1}, {}, {{0,2048}}}}};
}

inline Fixture video_filter()
{
    std::array<std::array<uint8_t, 4>, 64> input{}, expected{};
    for (unsigned lane = 0; lane < input.size(); ++lane)
        for (unsigned c = 0; c < 4; ++c) {
            input[lane][c] = uint8_t(lane + c);
            expected[lane][c] = uint8_t((lane + (lane ^ 32)) / 2 + c);
        }
    return {.buffers = {{copy(input)}, {{}, copy(expected)}},
            .steps = {{"gb_video_filter", {64,1,1}, {1,1,1}, {0,1}, {}, {{0,1024},{1,2048}}}}};
}

inline Fixture raw()
{
    std::array<uint32_t, 256> input{};
    std::array<int32_t, 4> expected{};
    for (unsigned i = 0; i < input.size(); ++i) {
        input[i] = (i * 13) ^ (i / 7);
        const unsigned bin = input[i] & 3;
        expected[bin] -= int32_t(bin + 1);
    }
    return {.buffers = {{copy(input)}, {{}, copy(expected)}},
            .steps = {{"gb_raw", {128,1,1}, {2,1,1}, {0,1}, {}, {{0,2048},{1,2048}}}}};
}

inline Fixture feature_matching()
{
    std::array<uint32_t, 128> keys{};
    for (unsigned i = 0; i < keys.size(); ++i)
        keys[i] = ((i * 61) ^ 123u) % 97;
    auto expected = keys;
    std::ranges::sort(expected);
    return {.buffers = {{copy(keys), copy(expected)}},
            .steps = {{"gb_feature_matching", {128,1,1}, {1,1,1}, {0}}}};
}

inline Fixture particle_physics()
{
    // These ordinals are MTLDataType values carried by the frontend ABI.
    static constexpr std::array<uint16_t, 3> shape{5, 11, 17};
    static constexpr bool reverse = true;
    static constexpr int32_t impulse = -4;
    static constexpr uint32_t multiplier = 3;
    static constexpr float scale = 0.5f;
    constexpr unsigned width = 64;
    std::array<std::array<float, 2>, width> input{}, normal{}, specialized{};
    for (unsigned lane = 0; lane < width; ++lane) {
        input[lane] = {float(lane), float(lane + 1)};
        const float next = float((lane + 1) % width);
        normal[lane] = {next + 2, next + 1 + 3};
        const float peer = float((lane + shape[0]) % width);
        specialized[lane] = {-peer * 1.5f + 7, -(peer + 1) * 1.5f + 17};
    }
    return {
        .buffers = {{copy(input)}, {{}, copy(normal)}, {{}, copy(specialized)}},
        .steps = {
            {"gb_particle_physics", {width,1,1}, {1,1,1}, {0,1}, {}, {{0,2048}}},
            {"gb_particle_physics", {width,1,1}, {1,1,1}, {0,2}, {}, {{0,2048}},
             {{0,43,bytes(shape)}, {1,53,bytes(reverse),"reverse_force"}, {2,29,bytes(impulse)},
              {3,33,bytes(multiplier)}, {4,3,bytes(scale)}}},
        },
    };
}

inline Fixture path_tracer()
{
    return {
        .buffers = {{{}, copy(std::array{4.0f, 17.0f})}},
        .images = {{PixelFormat::r32_float, 2, 2, copy(std::array{2.f, 6.f, 10.f, 14.f}), {}},
                   {PixelFormat::r32_uint, 2, 2, copy(std::array{17u, 23u, 31u, 43u}), {}}},
        .steps = {{"gb_path_tracer", {1,1,1}, {1,1,1}, {0}, {0,1}}},
    };
}

inline Fixture make_fixture(std::string_view name)
{
    if (name == "background-blur") return background_blur();
    if (name == "fluid-simulation") return fluid();
    if (name == "photo-filter") return photo_filter();
    if (name == "face-tracking") return face_tracking();
    if (name == "horizon-detection") return horizon();
    if (name == "super-resolution") return super_resolution();
    if (name == "video-filter") return video_filter();
    if (name == "raw") return raw();
    if (name == "feature-matching") return feature_matching();
    if (name == "particle-physics") return particle_physics();
    if (name == "path-tracer") return path_tracer();
    throw std::invalid_argument("unknown Geekbench representative fixture");
}

} // namespace piano::a830::gb71
