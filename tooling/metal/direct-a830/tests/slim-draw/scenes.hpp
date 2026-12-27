// SPDX-License-Identifier: MIT
// Draws with the image each must leave, worked out here from Metal's rules alone: no driver, compiler or
// register is asked. draw_images.cpp compares the Direct driver's shaders and command streams with them,
// mac_reference.cpp Apple's own GPU.
#pragma once

#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>
#include <cstdint>
#include <functional>
#include <limits>
#include <string>
#include <vector>

namespace scenes {

using Color = std::array<float, 4>;
struct Corner {
    std::array<float, 4> position, value{};
};

// Metal's own numbers.
enum Primitive { triangle = 3, strip = 4 };
enum Compare { never, less, equal, less_equal, greater, not_equal, greater_equal, always };
enum Operation { keep, zero, replace, increment_clamp, decrement_clamp, invert, increment_wrap, decrement_wrap };
enum Cull { cull_none, cull_front, cull_back };
enum Winding { clockwise, counter_clockwise };
enum Load { load_any, load, clear };
enum Store { store_none, store, resolve, store_and_resolve };
enum Format { none = 0, rgba8_srgb = 71, bgra8_srgb = 81, rgba8 = 70, rgba32_float = 125, depth16 = 250, depth32 = 252, stencil8 = 253 };

struct Face {
    Compare compare = always;
    Operation stencil_fail = keep, depth_fail = keep, pass = keep;
    uint8_t read_mask = 0xff, write_mask = 0xff;
};

struct Draw {
    const char *vertex = "corner_vs", *fragment = "flat_fs";
    std::vector<Corner> corners;
    Primitive primitive = triangle;
    uint32_t start = 0, count = 0; // Without indices.
    std::vector<uint32_t> indices;
    unsigned index_bytes = 2;
    int32_t base_vertex = 0;
    uint32_t instances = 1, base_instance = 0;
    bool rasterizes = true;
    Compare depth = always;
    bool depth_write = false;
    bool stencil = false;
    Face front{}, back{};
    uint8_t front_reference = 0, back_reference = 0;
    Cull cull = cull_none;
    Winding winding = clockwise;
};

struct Pass {
    std::vector<Draw> draws;
    Load color_load = clear, depth_load = clear, stencil_load = clear;
    Store color_store = store, depth_store = store_none, stencil_store = store_none;
};

struct Scene {
    std::string name;
    uint32_t width = 32, height = 32, samples = 1;
    Format color = rgba32_float, depth = none;
    bool stencil = false; // A Stencil8 texture beside the depth.
    Color clear_color{0, 0, 0, 0};
    float clear_depth = 1;
    uint8_t clear_stencil = 0;
    std::vector<Pass> passes;
    std::function<Color(uint32_t x, uint32_t y)> image; // What the colour target or its resolve holds.
    float tolerance = 0;
    bool vertex_stores = false;
    std::vector<uint32_t> stored; // Buffer 1 afterwards, and how much of it counts.
};

// ---- What a draw covers -------------------------------------------------------------------------------------

struct Place {
    double x, y;
};
inline Place pixel(const Corner& c, uint32_t width, uint32_t height)
{
    const auto& p = c.position;
    return {(p[0] / p[3] + 1) / 2 * width, (1 - p[1] / p[3]) / 2 * height};
}
inline double turn(Place a, Place b, Place c) { return (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x); }

// The weights of the corners at `at`: linear in space (`perspective`) or on the screen. False outside, where they go on; a point on
// an edge belongs to the triangle whose top or left edge it is.
inline bool weights(const std::array<Corner, 3>& corners, uint32_t width, uint32_t height, Place at, bool perspective,
                    std::array<double, 3>& result)
{
    const std::array p{pixel(corners[0], width, height), pixel(corners[1], width, height), pixel(corners[2], width, height)};
    const double area = turn(p[0], p[1], p[2]), side = area > 0 ? 1 : -1;
    if (area == 0)
        return false;
    double sum = 0;
    bool inside = true;
    for (int i = 0; i < 3; ++i) {
        const Place a = p[(i + 1) % 3], b = p[(i + 2) % 3];
        const double distance = turn(a, b, at) * side, right = (b.x - a.x) * side, down = (b.y - a.y) * side;
        inside &= distance > 0 || (distance == 0 && (down < 0 || (down == 0 && right > 0)));
        result[i] = distance / (area * side) / (perspective ? corners[i].position[3] : 1);
        sum += result[i];
    }
    for (auto& weight : result)
        weight /= sum;
    return inside;
}

// Metal's sample places (getDefaultSamplePositions), in sixteenths of a pixel.
inline Place sample(uint32_t x, uint32_t y, unsigned i, unsigned samples)
{
    static constexpr std::array<std::array<int, 2>, 2> two{{{12, 12}, {4, 4}}};
    static constexpr std::array<std::array<int, 2>, 4> four{{{6, 2}, {14, 6}, {2, 10}, {10, 14}}};
    static constexpr std::array<std::array<int, 2>, 8> eight{{{9, 5}, {7, 11}, {13, 9}, {5, 3}, {3, 13}, {1, 7}, {11, 15}, {15, 1}}};
    const auto at = samples == 8 ? eight[i] : samples == 4 ? four[i] : samples == 2 ? two[i] : std::array{8, 8};
    return {x + at[0] / 16., y + at[1] / 16.};
}

inline double encode_srgb(double x) { return x <= 0.0031308 ? 12.92 * x : 1.055 * std::pow(x, 1 / 2.4) - 0.055; }

// ---- Shapes -------------------------------------------------------------------------------------------------

// A rectangle in pixels as two triangles that turn clockwise, or the other way.
inline std::vector<Corner> rectangle(float x0, float y0, float x1, float y1, float depth, Color value, bool turned = false,
                                     float width = 32, float height = 32)
{
    const auto at = [&](float x, float y) {
        return Corner{{x / width * 2 - 1, 1 - y / height * 2, depth, 1}, value};
    };
    const Corner a = at(x0, y0), b = at(x1, y0), c = at(x1, y1), d = at(x0, y1);
    return turned ? std::vector{a, c, b, a, d, c} : std::vector{a, b, c, a, c, d};
}

inline Draw shape(std::vector<Corner> corners)
{
    Draw draw;
    draw.corners = std::move(corners);
    draw.count = uint32_t(draw.corners.size());
    return draw;
}
inline Draw operator+(Draw draw, const std::vector<Corner>& more)
{
    draw.corners.insert(draw.corners.end(), more.begin(), more.end());
    draw.count = uint32_t(draw.corners.size());
    return draw;
}

// ---- The scenes --------------------------------------------------------------------------------------------

inline std::vector<Scene> all()
{
    std::vector<Scene> scenes;
    constexpr float infinity = std::numeric_limits<float>::infinity();

    // Interpolated infinities are the largest finite numbers, flat ones stay.
    for (const bool perspective : {false, true}) {
        const float w[3] = {1, perspective ? 4.f : 1.f, perspective ? 2.f : 1.f};
        std::vector<Corner> corners;
        const float at[3][2] = {{-.875f, .8125f}, {.875f, .375f}, {-.25f, -.9375f}};
        for (int i = 0; i < 3; ++i)
            corners.push_back({{at[i][0] * w[i], at[i][1] * w[i], .5f * w[i], w[i]}, {infinity, -infinity}});
        Scene s{.name = perspective ? "infinite-varyings-perspective" : "infinite-varyings"};
        Draw draw = shape(corners);
        draw.vertex = "infinite_vs", draw.fragment = "infinite_fs";
        s.passes = {{.draws = {draw}}};
        s.image = [corners](uint32_t x, uint32_t y) -> Color {
            std::array<double, 3> unused;
            if (!weights({corners[0], corners[1], corners[2]}, 32, 32, {x + .5, y + .5}, false, unused))
                return {0, 0, 0, 0};
            return {FLT_MAX, -FLT_MAX, std::numeric_limits<float>::infinity(), 1};
        };
        scenes.push_back(s);
    }

    // The weights of a strip's vertices. Each second triangle turns the other way as drawn, so Metal exchanges its
    // last two vertices; a restart begins with an even one. Indices reach the vertices past a negative base.
    std::vector<Corner> zigzag;
    for (int i = 0; i < 8; ++i) {
        const float w = float(1 + i % 3);
        zigzag.push_back({{(-.90625f + .25f * float(i)) * w, (i & 1 ? .8125f : -.8125f) * w, .5f * w, w}});
    }
    struct Order {
        const char* name;
        std::vector<uint32_t> indices;
        unsigned bytes;
        int32_t base;
        std::vector<std::array<uint32_t, 3>> triangles; // By primitive, as weighted.
    };
    for (const Order& order : {
             Order{"strip", {}, 0, 0, {{0, 1, 2}, {1, 3, 2}, {2, 3, 4}, {3, 5, 4}, {4, 5, 6}, {5, 7, 6}}},
             Order{"strip-restart-16", {5, 6, 7, 8, 0xffff, 8, 9, 10, 11, 12}, 2, -5, {{0, 1, 2}, {1, 3, 2}, {3, 4, 5}, {4, 6, 5}, {5, 6, 7}}},
             Order{"strip-restart-32", {65541, 65542, 65543, 0xffffffff, 65543, 65544, 65545}, 4, -65541, {{0, 1, 2}, {2, 3, 4}}},
             Order{"list-turned", {0, 1, 2, 2, 1, 3, 4, 3, 2}, 2, 0, {{0, 1, 2}, {2, 1, 3}, {4, 3, 2}}}}) {
        Scene s{.name = std::string("weights-") + order.name, .clear_color = {-1, -1, -1, -1}, .tolerance = 2e-4f};
        Draw draw = shape(zigzag);
        draw.vertex = "lit_vs", draw.fragment = "weights_fs";
        draw.primitive = std::string(order.name) == "list-turned" ? triangle : strip;
        draw.indices = order.indices, draw.index_bytes = order.bytes, draw.base_vertex = order.base;
        s.passes = {{.draws = {draw}}};
        s.image = [zigzag, triangles = order.triangles](uint32_t x, uint32_t y) -> Color {
            for (size_t i = triangles.size(); i--;) {
                std::array<double, 3> w;
                const auto& t = triangles[i];
                if (weights({zigzag[t[0]], zigzag[t[1]], zigzag[t[2]]}, 32, 32, {x + .5, y + .5}, true, w))
                    return {float(w[0]), float(w[1]), float(w[2]), float(i)};
            }
            return {-1, -1, -1, -1};
        };
        scenes.push_back(s);
    }

    // At the samples, resolved: the mean of each covered sample's weights and the clear colour's. First of a varying,
    // then the weights themselves, which Apple's GPU takes at the pixel's centre even when they are asked for at a sample.
    for (const bool own : {false, true}) {
        const std::vector<Corner> corners{{{-.875f, .8125f, .5f, 1}, {1, 0, 0, 1}}, {{3.5f, 1.5f, 2, 4}, {0, 1, 0, 1}}, {{-.5f, -1.875f, 1, 2}, {0, 0, 1, 1}}};
        Scene s{.name = own ? "weights-at-samples" : "varying-at-samples", .samples = 4, .tolerance = 2e-4f};
        Draw draw = shape(corners);
        draw.vertex = own ? "lit_vs" : "shares_vs", draw.fragment = own ? "sample_weights_fs" : "shares_fs";
        s.passes = {{.draws = {draw}, .color_store = resolve}};
        s.image = [corners, own](uint32_t x, uint32_t y) -> Color {
            Color sum{};
            for (unsigned i = 0; i < 4; ++i) {
                std::array<double, 3> w;
                if (!weights({corners[0], corners[1], corners[2]}, 32, 32, sample(x, y, i, 4), true, w))
                    continue;
                if (own)
                    weights({corners[0], corners[1], corners[2]}, 32, 32, {x + .5, y + .5}, true, w);
                for (int c = 0; c < 3; ++c)
                    sum[c] += float(w[c] / 4);
                sum[3] += .25f;
            }
            return sum;
        };
        scenes.push_back(s);
    }

    // sRGB samples average as light. A second pass loads the samples, draws over the right half and resolves again.
    for (const Format format : {rgba8_srgb, bgra8_srgb, rgba8}) {
        const std::vector<Corner> corners{{{-.875f, .8125f, .5f, 1}, {1, .25f, .0625f, 1}}, {{.875f, .375f, .5f, 1}, {}}, {{-.25f, -.9375f, .5f, 1}, {}}};
        const Color ground{0, .5f, .0625f, .5f}, late{.0625f, 1, .25f, 1};
        for (const bool later : {false, true}) {
            Scene s{.name = std::string(format == rgba8_srgb ? "resolve-rgba8-srgb" : format == bgra8_srgb ? "resolve-bgra8-srgb" : "resolve-rgba8") +
                        (later ? "-after-a-load" : ""),
                    .samples = 4, .color = format, .clear_color = ground, .tolerance = 1.01f / 255};
            Draw draw = shape(corners);
            s.passes = {{.draws = {draw}, .color_store = later ? store : resolve}};
            if (later)
                s.passes.push_back({.draws = {shape(rectangle(20, 0, 32, 32, .5f, late))}, .color_load = load, .color_store = store_and_resolve});
            s.image = [=](uint32_t x, uint32_t y) -> Color {
                if (later && x >= 20)
                    return format == rgba8 ? late : Color{float(encode_srgb(late[0])), 1, float(encode_srgb(late[2])), 1};
                std::array<double, 4> sum{};
                for (unsigned i = 0; i < 4; ++i) {
                    std::array<double, 3> unused;
                    const bool in = weights({corners[0], corners[1], corners[2]}, 32, 32, sample(x, y, i, 4), false, unused);
                    for (int c = 0; c < 4; ++c)
                        sum[c] += (in ? corners[0].value : ground)[c] / 4;
                }
                Color result;
                for (int c = 0; c < 4; ++c)
                    result[c] = float(format != rgba8 && c < 3 ? encode_srgb(sum[c]) : sum[c]);
                return result;
            };
            scenes.push_back(s);
        }
    }

    // The edges of two and of eight samples.
    for (const uint32_t samples : {2u, 8u}) {
        const std::vector<Corner> corners{{{-.875f, .8125f, .5f, 1}, {1, .25f, .0625f, 1}}, {{.875f, .375f, .5f, 1}, {}}, {{-.25f, -.9375f, .5f, 1}, {}}};
        Scene s{.name = "resolve-of-" + std::to_string(samples), .samples = samples, .color = rgba8, .tolerance = 1.01f / 255};
        s.passes = {{.draws = {shape(corners)}, .color_store = resolve}};
        s.image = [=](uint32_t x, uint32_t y) -> Color {
            float covered = 0;
            std::array<double, 3> unused;
            for (unsigned i = 0; i < samples; ++i)
                covered += weights({corners[0], corners[1], corners[2]}, 32, 32, sample(x, y, i, samples), false, unused);
            covered /= float(samples);
            return {covered, .25f * covered, .0625f * covered, covered};
        };
        scenes.push_back(s);
    }

    // A function that reads its sample's number runs for each covered one.
    {
        const std::vector<Corner> corners{{{-.875f, .8125f, .5f, 1}, {}}, {{.875f, .375f, .5f, 1}, {}}, {{-.25f, -.9375f, .5f, 1}, {}}};
        Scene s{.name = "sample-numbers", .samples = 4};
        Draw draw = shape(corners);
        draw.fragment = "sample_id_fs";
        s.passes = {{.draws = {draw}, .color_store = resolve}};
        s.image = [corners](uint32_t x, uint32_t y) -> Color {
            Color sum{};
            std::array<double, 3> unused;
            for (unsigned i = 0; i < 4; ++i)
                if (weights({corners[0], corners[1], corners[2]}, 32, 32, sample(x, y, i, 4), false, unused))
                    for (int c = 0; c < 4; ++c)
                        sum[c] += std::array{i & 1 ? .25f : 0, i & 2 ? .25f : 0, i == 3 ? .25f : 0, .25f}[c];
            return sum;
        };
        scenes.push_back(s);
    }

    // One value interpolated in space, on the screen and not at all, and the 1/w that a fragment's position holds.
    {
        std::vector<Corner> corners;
        const float at[3][4] = {{-.875f, .8125f, 1, 10}, {.875f, .375f, 4, 20}, {-.25f, -.9375f, 2, 50}};
        for (const auto& [x, y, w, value] : at)
            corners.push_back({{x * w, y * w, .5f * w, w}, {value}});
        Scene s{.name = "interpolation", .tolerance = 1e-3f};
        Draw draw = shape(corners);
        draw.vertex = "modes_vs", draw.fragment = "modes_fs";
        s.passes = {{.draws = {draw}}};
        s.image = [corners](uint32_t x, uint32_t y) -> Color {
            std::array<double, 3> deep, flat;
            const std::array three{corners[0], corners[1], corners[2]};
            if (!weights(three, 32, 32, {x + .5, y + .5}, true, deep))
                return {};
            weights(three, 32, 32, {x + .5, y + .5}, false, flat);
            double space = 0, screen = 0, inverse = 0;
            for (int i = 0; i < 3; ++i) {
                space += deep[i] * three[i].value[0], screen += flat[i] * three[i].value[0];
                inverse += flat[i] / three[i].position[3];
            }
            return {float(space), float(screen), 10, float(inverse)};
        };
        scenes.push_back(s);
    }

    // Each comparison in a column of its own, with depths before, at and behind the one that is there.
    for (const Format format : {depth16, depth32}) {
        Scene s{.name = format == depth16 ? "depth-compare-16" : "depth-compare-32", .depth = format};
        const float there = s.clear_depth = format == depth16 ? .6f : .5f; // Both have a code of their own.
        Pass pass;
        for (int i = 0; i < 8; ++i) {
            const float x = float(4 * i), number = float(i + 1);
            Draw draw = shape(rectangle(x, 0, x + 4, 8, .25f, {number, 1, 0, 1})) + rectangle(x, 8, x + 4, 16, there, {number, 2, 0, 1}) +
                        rectangle(x, 16, x + 4, 24, .75f, {number, 3, 0, 1});
            draw.depth = Compare(i);
            pass.draws.push_back(draw);
        }
        s.passes = {pass};
        s.image = [](uint32_t x, uint32_t y) -> Color {
            const uint32_t compare = x / 4, row = y / 8; // Less, equal and greater are the bits of a comparison.
            return row < 3 && (compare >> row & 1) ? Color{float(compare + 1), float(row + 1), 0, 1} : Color{};
        };
        scenes.push_back(s);
    }

    // Each stencil operation in a column, from both ends of the range.
    for (const uint8_t from : {uint8_t(0), uint8_t(0xff)}) {
        Scene s{.name = from ? "stencil-operations-from-255" : "stencil-operations-from-0", .stencil = true, .clear_stencil = from};
        const uint8_t up = uint8_t(from + 1), down = uint8_t(from - 1);
        const std::array<uint8_t, 8> left{from, 0, 0x5a, from ? from : up, from ? down : from, uint8_t(~from), up, down};
        Pass pass;
        for (const bool shows : {false, true})
            for (int i = 0; i < 8; ++i) {
                Draw draw = shape(rectangle(float(4 * i), 0, float(4 * i + 4), 32, .5f, {float(i + 1), float(left[i]), 0, 1}));
                draw.stencil = true;
                draw.front = shows ? Face{.compare = equal} : Face{.pass = Operation(i)};
                draw.front_reference = shows ? left[i] : 0x5a;
                draw.back = draw.front, draw.back_reference = draw.front_reference;
                pass.draws.push_back(draw);
                if (!shows)
                    for (auto& corner : pass.draws.back().corners)
                        corner.value = {-1, -1, -1, -1}; // Seen where the second draw is not.
            }
        s.passes = {pass};
        s.image = [left](uint32_t x, uint32_t) -> Color { return {float(x / 4 + 1), float(left[x / 4]), 0, 1}; };
        scenes.push_back(s);
    }

    // Depth and stencil in textures of their own: a second pass loads either, or both, and clears the other.
    for (const Format format : {depth16, depth32})
        for (const int loads : {1, 2, 3}) {
            Scene s{.name = std::string(format == depth16 ? "depth16" : "depth32") + "-stencil-load-" + (loads == 1 ? "depth" : loads == 2 ? "stencil" : "both"),
                    .depth = format, .stencil = true, .clear_depth = .75f, .clear_stencil = 9};
            Draw left = shape(rectangle(0, 0, 16, 32, .25f, {})), top = shape(rectangle(0, 0, 32, 16, .5f, {}));
            left.depth_write = true;
            top.stencil = true, top.front.pass = replace, top.front_reference = 7;
            Draw shows = shape(rectangle(0, 0, 32, 32, .5f, {1, 0, 0, 1}));
            shows.depth = less, shows.stencil = true, shows.front.compare = equal, shows.front_reference = loads & 2 ? 7 : 9;
            s.passes = {{.draws = {left, top}, .depth_store = store, .stencil_store = store},
                        {.draws = {shows}, .depth_load = loads & 1 ? load : clear, .stencil_load = loads & 2 ? load : clear}};
            s.image = [loads](uint32_t x, uint32_t y) -> Color {
                return (!(loads & 1) || x >= 16) && (!(loads & 2) || y < 16) ? Color{1, 0, 0, 1} : Color{};
            };
            scenes.push_back(s);
        }

    // A fragment function's sample mask: two of the four.
    {
        Scene s{.name = "sample-mask", .samples = 4, .clear_color = {0, 1, 0, 1}};
        Draw draw = shape(rectangle(8, 8, 24, 24, .5f, {1, 0, 0, 1}));
        draw.fragment = "mask_fs";
        s.passes = {{.draws = {draw}, .color_store = resolve}};
        s.image = [](uint32_t x, uint32_t y) -> Color {
            return x >= 8 && x < 24 && y >= 8 && y < 24 ? Color{.5f, .5f, 0, 1} : Color{0, 1, 0, 1};
        };
        scenes.push_back(s);
    }

    // Both faces of the stencil test, with their own references, masks and operations. The left half shows front
    // faces, the right half back faces; the lower half fails the depth test, the top quarter the stencil test's.
    {
        Scene s{.name = "stencil-faces", .depth = depth32, .stencil = true, .clear_depth = .5f, .clear_stencil = 0x3c};
        Draw first = shape(rectangle(0, 0, 16, 16, .25f, {})) + rectangle(0, 16, 16, 32, .75f, {}) +
                     rectangle(16, 0, 32, 16, .25f, {}, true) + rectangle(16, 16, 32, 32, .75f, {}, true);
        first.depth = less, first.stencil = true;
        first.front = {.compare = equal, .stencil_fail = zero, .depth_fail = invert, .pass = increment_clamp, .read_mask = 0x0f, .write_mask = 0xff};
        first.back = {.compare = not_equal, .stencil_fail = zero, .depth_fail = decrement_wrap, .pass = replace, .read_mask = 0xf0, .write_mask = 0x3f};
        first.front_reference = 0xfc, first.back_reference = 0xc1;
        Pass pass{.draws = {first}};
        const std::array<uint8_t, 4> left{0x3d, uint8_t(~0x3c), 0x01, 0x3b}; // front pass, front depth, back pass, back depth
        for (int i = 0; i < 4; ++i) {
            Draw show = shape(rectangle(0, 0, 32, 32, .5f, {float(i + 1), float(left[i]), 0, 1}));
            show.stencil = true;
            show.front = show.back = {.compare = equal};
            show.front_reference = show.back_reference = left[i];
            pass.draws.push_back(show);
        }
        s.passes = {pass};
        s.image = [left](uint32_t x, uint32_t y) -> Color {
            const int i = (x >= 16 ? 2 : 0) + (y >= 16);
            return {float(i + 1), float(left[i]), 0, 1};
        };
        scenes.push_back(s);
    }

    // The winding decides which faces a cull mode drops.
    for (const Winding winding : {clockwise, counter_clockwise})
        for (const Cull cull : {cull_front, cull_back}) {
            Scene s{.name = std::string("cull-") + (cull == cull_front ? "front-" : "back-") + (winding == clockwise ? "cw" : "ccw")};
            Draw draw = shape(rectangle(0, 0, 16, 32, .5f, {1, 0, 0, 1})) + rectangle(16, 0, 32, 32, .5f, {0, 1, 0, 1}, true);
            draw.cull = cull, draw.winding = winding;
            s.passes = {{.draws = {draw}}};
            const bool keeps_left = (winding == clockwise) == (cull == cull_back);
            s.image = [keeps_left](uint32_t x, uint32_t) -> Color {
                return x < 16 ? (keeps_left ? Color{1, 0, 0, 1} : Color{}) : keeps_left ? Color{} : Color{0, 1, 0, 1};
            };
            scenes.push_back(s);
        }

    // A discarded fragment leaves the depth alone, unless the function asked for its tests before it runs.
    for (const bool early : {false, true}) {
        Scene s{.name = early ? "discard-early-tests" : "discard-late-tests", .depth = depth32};
        Draw first = shape(rectangle(0, 0, 32, 16, .25f, {1, 0, 0, 1}));
        first.fragment = early ? "early_discard_fs" : "discard_fs";
        first.depth = less, first.depth_write = true;
        Draw behind = shape(rectangle(0, 0, 32, 32, .5f, {0, 0, 1, 1}));
        behind.depth = less;
        s.passes = {{.draws = {first, behind}}};
        s.image = [early](uint32_t x, uint32_t y) -> Color {
            if (y >= 16)
                return {0, 0, 1, 1};
            return x >= 16 ? Color{1, 0, 0, 1} : early ? Color{} : Color{0, 0, 1, 1};
        };
        scenes.push_back(s);
    }

    // A fragment function's own depth is the one tested and kept, also over a pass boundary.
    for (const Format format : {depth16, depth32}) {
        Scene s{.name = format == depth16 ? "own-depth-kept-16" : "own-depth-kept-32", .depth = format, .clear_depth = .75f};
        Draw own = shape(rectangle(0, 0, 32, 32, .5f, {1, 0, 0, 1}));
        own.fragment = "depth_fs", own.depth = less, own.depth_write = true;
        Draw middle = shape(rectangle(0, 0, 32, 16, .5f, {0, 1, 0, 1}));
        middle.depth = less;
        s.passes = {{.draws = {own}, .depth_store = store}, {.draws = {middle}, .color_load = load, .depth_load = load}};
        s.image = [](uint32_t x, uint32_t y) -> Color {
            return x < 16 ? Color{1, 0, 0, 1} : y < 16 ? Color{0, 1, 0, 1} : Color{};
        };
        scenes.push_back(s);
    }

    // The base instance counts into instance_id, the vertex start into vertex_id.
    {
        Scene s{.name = "base-instance"};
        auto corners = rectangle(0, 0, 32, 32, .5f, {9, 9, 9, 9});
        const auto small = rectangle(0, 8, 4, 24, .5f, {1, 2, 3, 4});
        corners.insert(corners.end(), small.begin(), small.end());
        Draw draw = shape(corners);
        draw.start = 6, draw.count = 6, draw.instances = 2, draw.base_instance = 1;
        s.passes = {{.draws = {draw}}};
        s.image = [](uint32_t x, uint32_t y) -> Color { // Eight pixels to the right for each instance.
            const bool in = y >= 8 && y < 24 && ((x >= 8 && x < 12) || (x >= 16 && x < 20));
            return in ? Color{1, 2, 3, 4} : Color{};
        };
        scenes.push_back(s);
    }

    // rasterizationEnabled = NO: a vertex function without a result stores, and the next draw is drawn.
    {
        Scene s{.name = "no-rasterization", .vertex_stores = true};
        Draw stores;
        stores.vertex = "store_vs", stores.fragment = nullptr;
        stores.corners = rectangle(0, 0, 1, 1, 0, {});
        stores.count = 3, stores.instances = 2, stores.rasterizes = false;
        s.passes = {{.draws = {stores, shape(rectangle(4, 4, 12, 12, .5f, {1, 0, 0, 1}))}}};
        s.image = [](uint32_t x, uint32_t y) -> Color {
            return x >= 4 && x < 12 && y >= 4 && y < 12 ? Color{1, 0, 0, 1} : Color{};
        };
        s.stored = std::vector<uint32_t>(32);
        for (uint32_t i = 0; i < 2; ++i)
            for (uint32_t id = 0; id < 3; ++id)
                s.stored[id + 16 * i] = 2 * id + 1 + 100 * i;
        scenes.push_back(s);
    }

    // A pass without attachments, of one and of four samples: the fragment function runs once a pixel.
    for (const uint32_t samples : {1u, 4u}) {
        Scene s{.name = "no-attachments-" + std::to_string(samples), .samples = samples, .color = none};
        Draw draw = shape(rectangle(0, 0, 32, 32, .5f, {}));
        draw.vertex = "lit_vs", draw.fragment = "store_fs";
        s.passes = {{.draws = {draw}}};
        for (uint32_t i = 0; i < 32 * 32; ++i)
            s.stored.push_back(1 + i % 32 + 100 * (i / 32));
        scenes.push_back(s);
    }
    return scenes;
}

} // namespace scenes
