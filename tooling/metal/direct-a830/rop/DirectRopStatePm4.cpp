/*
 * SPDX-License-Identifier: MIT
 * Raster-operand PM4 for Adreno 830 (Gen8). Register addresses, field
 * positions and enum values are the Mesa XML at
 * cecc0e96d7193c72356a31abb0cc589e4fc0415e; the header parity is the one
 * package/PianoA830/kits/AdrenoPM4 decodes.
 */
#include "DirectRopStatePm4.hpp"
#include "../PacketWriter.hpp"
#include "../tex/FormatCaps.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <stdexcept>

namespace piano::a830::rop {

namespace {

// ---- Register addresses (a6xx.xml, A8XX variants) ------------------------
enum Reg : uint32_t {
    kGrasSuDepthCntl = 0x8086,
    kGrasSuStencilCntl = 0x8087,
    kGrasSuDepthPlaneCntl = 0x8089,
    kGrasSuPolyOffsetScale = 0x808a,       // OFFSET at +1, OFFSET_CLAMP at +2
    kGrasClViewportZclamp = 0x80c0,        // [16] stride 2: MIN, MAX
    kGrasClCntl = 0x8200,
    kGrasClGuardbandClipAdj = 0x8205,
    kGrasSuCntl = 0x8209,
    kGrasRastCntl = 0x8211,
    kGrasScRasMsaaCntl = 0x8232,
    kGrasScDestMsaaCntl = 0x8233,
    kGrasScScreenScissor = 0x8240,         // [16] stride 2: TL, BR
    kGrasScViewportScissor = 0x8270,       // [16] stride 2: TL, BR
    kGrasClViewport = 0x82d0,              // [16] stride 6: XOFFSET..ZSCALE
    kRbRasMsaaCntl = 0x8802,
    kRbDestMsaaCntl = 0x8803,
    kRbPsMrtCntl = 0x880c,
    kRbMrt = 0x8820,                       // [8] stride 8: CONTROL, BLEND_CONTROL
    kRbBlendConstantRed = 0x8860,          // GREEN, BLUE, ALPHA at +1..+3
    kRbBlendCntl = 0x8865,
    kRbDepthPlaneCntl = 0x8870,
    kRbDepthCntl = 0x8871,
    kRbDepthBoundMin = 0x8878,             // BOUND_MAX at +1
    kRbStencilCntl = 0x8880,
    kRbStencilRefCntl = 0x8887,
    kRbStencilMask = 0x8888,               // WRITE_MASK at +1
    kRbViewportZclampMin = 0x88b0,         // [16] stride 1
    kRbViewportZclampMax = 0x88c0,         // [16] stride 1
    kVpcPsRastCntl = 0x9306,
    kVpcRastCntl = 0x930e,
    kPcDgenRastCntl = 0x9812,
    kSpBlendCntl = 0xa989,
    kSpPsMrtCntl = 0xa98d,
    kSpMrtBlendCntl = 0xaa04               // [8] stride 1
};

// Every register this module writes, and nothing else, is in this list. Any
// other address (another viewport's array slot, a render target's buffer
// info, depth bounds) is outside the ROP profile.
constexpr bool is_rop_address(uint32_t address)
{
    if (address == kGrasSuDepthCntl || address == kGrasSuStencilCntl ||
        address == kGrasSuDepthPlaneCntl || address == kGrasClCntl ||
        address == kGrasClGuardbandClipAdj || address == kGrasSuCntl ||
        address == kGrasRastCntl || address == kRbPsMrtCntl || address == kRbBlendCntl ||
        address == kRbDepthPlaneCntl || address == kRbDepthCntl || address == kRbStencilCntl ||
        address == kRbStencilRefCntl || address == kRbViewportZclampMin ||
        address == kRbViewportZclampMax || address == kVpcPsRastCntl ||
        address == kVpcRastCntl || address == kPcDgenRastCntl || address == kSpBlendCntl ||
        address == kSpPsMrtCntl)
        return true;
    for (uint32_t i = 0; i < 3; ++i)                                 // POLY_OFFSET scale/offset/clamp
        if (address == kGrasSuPolyOffsetScale + i)
            return true;
    for (uint32_t i = 0; i < 6; ++i)                                 // GRAS_CL_VIEWPORT[0]
        if (address == kGrasClViewport + i)
            return true;
    for (uint32_t i = 0; i < 2; ++i) {
        if (address == kGrasClViewportZclamp + i || address == kGrasScScreenScissor + i ||
            address == kGrasScViewportScissor + i || address == kGrasScRasMsaaCntl + i ||
            address == kRbRasMsaaCntl + i || address == kRbDepthBoundMin + i ||
            address == kRbStencilMask + i)
            return true;
    }
    for (uint32_t i = 0; i < 4; ++i)                                 // blend constants
        if (address == kRbBlendConstantRed + i)
            return true;
    for (uint32_t i = 0; i < kMaxColorAttachments; ++i)
        if (address == kRbMrt + 8 * i || address == kRbMrt + 8 * i + 1 ||
            address == kSpMrtBlendCntl + i)
            return true;
    return false;
}

// ---- Bit helpers ---------------------------------------------------------
constexpr uint32_t low_mask(uint32_t width)
{
    return width == 32 ? ~0u : (1u << width) - 1u;
}
constexpr uint32_t field(uint32_t value, uint32_t low, uint32_t width)
{
    return (value & low_mask(width)) << low;
}
constexpr uint32_t extract(uint32_t word, uint32_t low, uint32_t width)
{
    return (word >> low) & low_mask(width);
}
uint32_t float_bits(float value) { return std::bit_cast<uint32_t>(value); }
float bits_float(uint32_t bits) { return std::bit_cast<float>(bits); }

// PKT4: count [6:0] with odd parity at bit 7, register [25:8] with odd
// parity at bit 27, type 0b0100 at the top. Same layout as AdrenoPM4Type4.
uint32_t pkt4_header(uint32_t reg, uint32_t payload_words)
{
    return 0x40000000u | payload_words | (((std::popcount(payload_words) + 1) & 1) << 7) |
           (reg << 8) | (((std::popcount(reg) + 1) & 1) << 27);
}

bool finite(float value) { return std::isfinite(value); }

[[noreturn]] void refuse(const std::string& what)
{
    throw std::invalid_argument(what);
}

// Metal blend factor -> adreno_rb_blend_factor (adreno_common.xml).
HwBlendFactor blend_factor_code(BlendFactor factor)
{
    switch (factor) {
    case BlendFactor::Zero: return HwBlendFactor::Zero;
    case BlendFactor::One: return HwBlendFactor::One;
    case BlendFactor::SourceColor: return HwBlendFactor::SrcColor;
    case BlendFactor::OneMinusSourceColor: return HwBlendFactor::OneMinusSrcColor;
    case BlendFactor::SourceAlpha: return HwBlendFactor::SrcAlpha;
    case BlendFactor::OneMinusSourceAlpha: return HwBlendFactor::OneMinusSrcAlpha;
    case BlendFactor::DestinationColor: return HwBlendFactor::DstColor;
    case BlendFactor::OneMinusDestinationColor: return HwBlendFactor::OneMinusDstColor;
    case BlendFactor::DestinationAlpha: return HwBlendFactor::DstAlpha;
    case BlendFactor::OneMinusDestinationAlpha: return HwBlendFactor::OneMinusDstAlpha;
    case BlendFactor::SourceAlphaSaturated: return HwBlendFactor::SrcAlphaSaturate;
    case BlendFactor::BlendColor: return HwBlendFactor::ConstantColor;
    case BlendFactor::OneMinusBlendColor: return HwBlendFactor::OneMinusConstantColor;
    case BlendFactor::BlendAlpha: return HwBlendFactor::ConstantAlpha;
    case BlendFactor::OneMinusBlendAlpha: return HwBlendFactor::OneMinusConstantAlpha;
    case BlendFactor::Source1Color: return HwBlendFactor::Src1Color;
    case BlendFactor::OneMinusSource1Color: return HwBlendFactor::OneMinusSrc1Color;
    case BlendFactor::Source1Alpha: return HwBlendFactor::Src1Alpha;
    case BlendFactor::OneMinusSource1Alpha: return HwBlendFactor::OneMinusSrc1Alpha;
    }
    refuse("blend factor is not a Metal blend factor (" + std::to_string(uint32_t(factor)) + ")");
}

// Metal blend operation -> a3xx_rb_blend_opcode. Subtract is source -
// destination and ReverseSubtract destination - source (measured on Apple's
// GPU), as Vulkan's and OpenGL's are (fd6_blend.cc blend_func).
HwBlendOp blend_operation_code(BlendOperation operation)
{
    switch (operation) {
    case BlendOperation::Add: return HwBlendOp::DstPlusSrc;
    case BlendOperation::Subtract: return HwBlendOp::SrcMinusDst;
    case BlendOperation::ReverseSubtract: return HwBlendOp::DstMinusSrc;
    case BlendOperation::Min: return HwBlendOp::Min;
    case BlendOperation::Max: return HwBlendOp::Max;
    }
    refuse("blend operation is not a Metal blend operation (" +
           std::to_string(uint32_t(operation)) + ")");
}

bool valid_compare(CompareFunction function)
{
    return uint32_t(function) <= uint32_t(CompareFunction::Always);
}
bool valid_stencil_operation(StencilOperation operation)
{
    return uint32_t(operation) <= uint32_t(StencilOperation::DecrementWrap);
}

// ---- Pixel formats -------------------------------------------------------
// Adreno code, swap and class of each format. Color rows are fd6_format_table.c
// (the `rb` column) and a6xx_enums.xml FMT6_*; depth rows are a6xx_depth_format
// as tu6_pipe2depth picks it (tu_util.h), where a stencil-only attachment takes
// DEPTH6_32.
struct FormatRow {
    PixelFormat format;
    uint32_t adreno;
    uint32_t swap;          // a3xx_color_swap: WZYX 0, WXYZ 1
    uint32_t bytes;
    FormatClass format_class;
    uint8_t depth_bits;
    bool stencil;
    const char* name;
};

constexpr FormatClass color_class(tex::Numeric numeric)
{
    switch (numeric) {
    case tex::Numeric::Unorm: return FormatClass::Unorm;
    case tex::Numeric::Srgb: return FormatClass::Srgb;
    case tex::Numeric::Float: return FormatClass::Float;
    case tex::Numeric::Uint: return FormatClass::Uint;
    case tex::Numeric::Sint: return FormatClass::Sint;
    case tex::Numeric::Snorm: return FormatClass::Snorm;
    default: return FormatClass::None;
    }
}

constexpr FormatRow project_rop(uint32_t metal, const char* name)
{
    const auto key = tex::metalKey(metal).value();
    const auto format = tex::ropFormat<PixelFormat>(key);
    if (!format)
        return {};
    const auto& row = tex::requireCaps(key);
    if (row.aspects & uint8_t(tex::AspectMask::color))
        return {*format, row.rb, row.rbSwap, row.bytes, color_class(row.numeric), 0, false, name};

    const auto depth = tex::formatProjection(key, tex::Aspect::depth);
    const auto stencil = tex::formatProjection(key, tex::Aspect::stencil);
    const uint8_t depth_bits = depth ? depth->bits : 0;
    // RB's depth-buffer register uses DEPTH6_* rather than the color code.
    const uint32_t depth_encoding = depth_bits == 16 ? 1 : depth_bits == 24 ? 2 : 4;
    return {*format, depth_encoding, 0, 0, FormatClass::None, depth_bits, bool(stencil), name};
}

constexpr std::array<FormatRow, tex::caps_table.size()> kFormats = {
#define DIRECT_FORMAT(name, metal, id, ...) project_rop(id, #metal),
#include "../tex/DirectFormats.inc"
#undef DIRECT_FORMAT
};

const FormatRow* find_format(PixelFormat format)
{
    const auto key = tex::metalKey(to_metal(format));
    if (!key)
        return nullptr;
    const auto index = tex::caps(*key) - tex::caps_table.data();
    const auto& row = kFormats[index];
    return row.format == format ? &row : nullptr;
}

// ---- Validation and the resolved plan ------------------------------------
// The guardband of a4xx+ (freedreno_guardband.h), which is also Turnip's
// viewportBoundsRange [INT16_MIN, INT16_MAX] (tu_device.cc): clipping happens
// in normalized device coordinates, so these are the pixels a vertex may reach.
constexpr double kGuardbandMin = -32768.0;
constexpr double kGuardbandMax = 32767.0;
constexpr uint32_t kMaxGuardbandAdjust = 0x1ff;

bool is_dual_source(BlendFactor factor)
{
    return factor >= BlendFactor::Source1Color && factor <= BlendFactor::OneMinusSource1Alpha;
}

void check_viewport(const Viewport& v)
{
    const double fields[6] = {v.origin_x, v.origin_y, v.width, v.height, v.znear, v.zfar};
    for (double value : fields)
        if (!std::isfinite(value))
            refuse("viewport has a field that is not finite");
    // A dimension may be negative: Metal's rectangle then runs backwards. Apple's OpenGL renderer draws
    // every GL frame that way (GL's lower-left origin is a viewport of height -h at originY h): measured on
    // an Apple GPU, clip y = -1 lands on originY and y = +1 on originY + height, and the front face turns
    // around with the picture (a triangle that is counter-clockwise in clip space is culled with
    // frontFacingWinding counterClockwise). The transform below is Turnip's with that signed height, whose
    // positive Y scale gives the hardware the same picture and the same winding.
    if (std::abs(v.width) > kMaxRenderSize || std::abs(v.height) > kMaxRenderSize)
        refuse("viewport width or height exceeds 16384 pixels");
    const double x0 = std::min(v.origin_x, v.origin_x + v.width), x1 = std::max(v.origin_x, v.origin_x + v.width);
    const double y0 = std::min(v.origin_y, v.origin_y + v.height), y1 = std::max(v.origin_y, v.origin_y + v.height);
    if (x0 < kGuardbandMin || x1 > kGuardbandMax || y0 < kGuardbandMin || y1 > kGuardbandMax)
        refuse("viewport leaves the [-32768, 32767] pixel guardband");
    if (v.znear > v.zfar)
        refuse("reversed depth range (znear > zfar) needs a negative ZSCALE, which the "
               "pinned Turnip never emits");
}

void check_formats(const RopState& s)
{
    if (s.color_attachment_count > kMaxColorAttachments)
        refuse("color_attachment_count " + std::to_string(s.color_attachment_count) +
               " exceeds 8 render targets");
    for (uint32_t i = 0; i < kMaxColorAttachments; ++i) {
        const FormatRow* row = find_format(s.color_formats[i]);
        if (i >= s.color_attachment_count) {
            if (s.color_formats[i] != PixelFormat::Invalid)
                refuse("color attachment " + std::to_string(i) +
                       " has a format past color_attachment_count");
            continue;
        }
        if (!row)
            refuse("color attachment " + std::to_string(i) + " has an unknown pixel format " +
                   std::to_string(uint32_t(s.color_formats[i])));
        if (row->format_class == FormatClass::None)
            refuse(std::string(row->name) + " is a depth or stencil format, not a color "
                   "attachment format");
    }
    if (s.depth_stencil_format == PixelFormat::Invalid)
        return;
    const FormatRow* row = find_format(s.depth_stencil_format);
    if (!row)
        refuse("depth-stencil attachment has an unknown pixel format " +
               std::to_string(uint32_t(s.depth_stencil_format)));
    if (row->format_class != FormatClass::None)
        refuse(std::string(row->name) + " is a color format, not a depth or stencil "
               "attachment format");
}

bool same_blend(const BlendAttachment& a, const BlendAttachment& b)
{
    return a.rgb_blend_operation == b.rgb_blend_operation &&
           a.alpha_blend_operation == b.alpha_blend_operation &&
           a.source_rgb_blend_factor == b.source_rgb_blend_factor &&
           a.destination_rgb_blend_factor == b.destination_rgb_blend_factor &&
           a.source_alpha_blend_factor == b.source_alpha_blend_factor &&
           a.destination_alpha_blend_factor == b.destination_alpha_blend_factor;
}

void check_blend_attachment(const RopState& s, uint32_t i)
{
    const BlendAttachment& a = s.blend.attachments[i];
    const std::string where = "color attachment " + std::to_string(i);
    if (a.write_mask > 0xf)
        refuse(where + " write mask has bits beyond red, green, blue and alpha");
    // The tables throw on a value that is not a Metal blend factor or operation.
    const BlendFactor factors[4] = {a.source_rgb_blend_factor, a.destination_rgb_blend_factor,
                                    a.source_alpha_blend_factor, a.destination_alpha_blend_factor};
    for (BlendFactor factor : factors)
        (void)blend_factor_code(factor);
    (void)blend_operation_code(a.rgb_blend_operation);
    (void)blend_operation_code(a.alpha_blend_operation);
    // Integer targets take no blend: the spec disables it there whatever the
    // descriptor says, so nothing of the descriptor reaches a register.
    if (!a.blending_enabled)
        return;
    const FormatRow& row = *find_format(s.color_formats[i]);
    if (row.format_class == FormatClass::Uint || row.format_class == FormatClass::Sint)
        return;
    for (int slot = 1; slot < 4; ++slot)
        if (factors[slot] == BlendFactor::SourceAlphaSaturated)
            refuse(where + " uses SourceAlphaSaturated outside the source RGB factor");
    for (BlendFactor factor : factors)
        if (is_dual_source(factor) && !s.caps.dual_source_blend)
            refuse(where + " uses a dual-source blend factor the device does not support");
    // Without independent blending every attachment shares attachment 0's
    // operations and factors; write masks stay their own.
    if (!s.caps.independent_blend && i > 0 && !same_blend(a, s.blend.attachments[0]))
        refuse(where + " blends differently from attachment 0 without independent blending");
}

void check_enums(const RopState& s)
{
    const RasterizerState& r = s.rasterizer;
    if (uint32_t(r.cull_mode) > uint32_t(CullMode::Back))
        refuse("cull mode is not a Metal cull mode");
    if (uint32_t(r.front_face_winding) > uint32_t(Winding::CounterClockwise))
        refuse("winding is not a Metal winding");
    if (uint32_t(r.triangle_fill_mode) > uint32_t(TriangleFillMode::Lines))
        refuse("triangle fill mode is not a Metal triangle fill mode");
    if (uint32_t(r.depth_clip_mode) > uint32_t(DepthClipMode::Clamp))
        refuse("depth clip mode is not a Metal depth clip mode");
    if (r.sample_count != SampleCount::Count1 && r.sample_count != SampleCount::Count2 &&
        r.sample_count != SampleCount::Count4)
        refuse("sample count must be 1, 2 or 4");
    if (uint32_t(r.depth_plane) > uint32_t(DepthPlaneMode::ForceLateZ))
        refuse("depth plane mode is not known");
    for (float value : {r.depth_bias, r.slope_scale, r.clamp})
        if (!finite(value))
            refuse("depth bias, slope scale and clamp must be finite");
    for (float value : s.blend.blend_color)
        if (!finite(value))
            refuse("blend color must be finite");
    const DepthStencilState& d = s.depth_stencil;
    if (!valid_compare(d.depth_compare_function))
        refuse("depth compare function is not a Metal compare function");
    for (const StencilDescriptor* face : {&d.front_face_stencil, &d.back_face_stencil}) {
        if (!valid_compare(face->stencil_compare))
            refuse("stencil compare function is not a Metal compare function");
        for (StencilOperation op : {face->stencil_failure_operation, face->depth_failure_operation,
                                    face->depth_stencil_pass_operation})
            if (!valid_stencil_operation(op))
                refuse("stencil operation is not a Metal stencil operation");
    }
    if (s.scissor.width < 0)
        refuse("scissor width is negative");
    if (s.scissor.height < 0)
        refuse("scissor height is negative");
}

// fd_calc_guardband (freedreno_guardband.h), 3.6 floating point, rounded down.
uint32_t guardband_adjust(float offset, float scale)
{
    if (scale == 0.0f)
        return kMaxGuardbandAdjust;    // degenerate viewport: turnip's infinities
    const float low = float((kGuardbandMin - offset) / std::abs(double(scale)));
    const float high = float((kGuardbandMax - offset) / std::abs(double(scale)));
    const float adjust = std::min(-low, high);
    if (!(adjust >= 1.0f) || std::isinf(adjust))
        return kMaxGuardbandAdjust;
    int exponent = 0;
    const float mantissa = std::frexp(adjust, &exponent);
    if (exponent <= 0 || exponent > 8)
        return kMaxGuardbandAdjust;
    return uint32_t(((exponent - 1) << 6) | (int(std::trunc(mantissa * 128.0f)) - 64));
}

// Turnip's tu6_stencil_written_on_depth_fail.
bool writes_on_depth_fail(const HwStencilFace& face)
{
    switch (face.compare) {
    case HwCompare::Always: return face.depth_fail != HwStencilOp::Keep;
    case HwCompare::Never: return face.stencil_fail != HwStencilOp::Keep;
    default:
        return face.stencil_fail != HwStencilOp::Keep || face.depth_fail != HwStencilOp::Keep;
    }
}

// Everything the emitter writes, resolved from a validated state.
struct Plan {
    bool cull_front = false;
    bool cull_back = false;
    bool front_cw = false;
    bool poly_offset = false;
    bool near_clip_disabled = false;
    bool far_clip_disabled = false;
    HwPolygonMode polygon_mode = HwPolygonMode::Triangles;
    float offset_scale = 0.0f;
    float offset_offset = 0.0f;
    float offset_clamp = 0.0f;
    HwSamples samples = HwSamples::One;
    float x_offset = 0.0f;
    float x_scale = 0.0f;
    float y_offset = 0.0f;
    float y_scale = 0.0f;
    float z_offset = 0.0f;
    float z_scale = 0.0f;
    float z_clamp_min = 0.0f;
    float z_clamp_max = 0.0f;
    HwScissor viewport_scissor;
    HwScissor screen_scissor;
    uint32_t guardband = 0;
    bool z_test = false;
    bool z_write = false;
    bool z_read = false;
    HwCompare z_compare = HwCompare::Always;
    HwDepthMode depth_mode = HwDepthMode::EarlyZ;
    bool stencil = false;
    HwStencilFace stencil_front;
    HwStencilFace stencil_back_face;
    uint8_t stencil_reference = 0;
    uint8_t stencil_back_reference = 0;
    uint8_t stencil_mask = 0;
    uint8_t stencil_back_mask = 0;
    uint8_t stencil_write_mask = 0;
    uint8_t stencil_back_write_mask = 0;
    std::array<HwMrt, kMaxColorAttachments> mrt;
    uint8_t blend_enable_mask = 0;
    bool dual_color_in = false;
    bool alpha_to_coverage = false;
    bool alpha_to_one = false;
    uint16_t sample_mask = 0xffff;
    uint32_t mrt_count = 0;
    std::array<float, 4> blend_constant = {0.0f, 0.0f, 0.0f, 0.0f};
};

Plan make_plan(const RopState& s)
{
    check_formats(s);
    check_viewport(s.viewport);
    check_enums(s);
    if (s.framebuffer_width < 1 || s.framebuffer_height < 1 ||
        s.framebuffer_width > kMaxRenderSize || s.framebuffer_height > kMaxRenderSize)
        refuse("framebuffer width and height must be in [1, 16384]");
    for (uint32_t i = 0; i < s.color_attachment_count; ++i)
        check_blend_attachment(s, i);

    Plan p;
    const RasterizerState& r = s.rasterizer;
    p.cull_front = r.cull_mode == CullMode::Front;
    p.cull_back = r.cull_mode == CullMode::Back;
    p.front_cw = r.front_face_winding == Winding::Clockwise;
    // Metal Clip keeps the near and far planes, Clamp drops them; gen8 always
    // enables the clamp and both modes clamp to the viewport depth range.
    p.near_clip_disabled = p.far_clip_disabled = r.depth_clip_mode == DepthClipMode::Clamp;
    p.polygon_mode = r.triangle_fill_mode == TriangleFillMode::Fill ? HwPolygonMode::Triangles
                                                                     : HwPolygonMode::Lines;
    p.poly_offset = r.depth_bias_enabled;
    p.offset_scale = r.slope_scale;
    p.offset_offset = r.depth_bias;
    p.offset_clamp = r.clamp;
    p.samples = HwSamples(uint32_t(r.sample_count) >> 1);   // 1 -> 0, 2 -> 1, 4 -> 2

    // Viewport: Metal's doubles narrowed to float in the translator's
    // vk_viewport (x, y + height, width, -height), then Turnip's float
    // arithmetic in tu6_emit_viewport: scale = extent / 2, offset = start + scale.
    const Viewport& v = s.viewport;
    const float vx = float(v.origin_x);
    const float vy = float(v.origin_y + v.height);
    const float vw = float(v.width);
    const float vh = float(-v.height);
    p.x_scale = vw / 2.0f;
    p.y_scale = vh / 2.0f;
    p.x_offset = vx + p.x_scale;
    p.y_offset = vy + p.y_scale;
    p.z_offset = float(v.znear);
    p.z_scale = float(v.zfar) - float(v.znear);
    p.z_clamp_min = float(v.znear);
    p.z_clamp_max = float(v.zfar);
    // Turnip's viewport scissor: the pixels the viewport covers, whole.
    int32_t min_x = 0;
    int32_t max_x = 0;
    if (vw >= 0.0f) {
        min_x = int32_t(vx);
        max_x = int32_t(std::ceilf(vx + vw));
    } else {
        min_x = int32_t(vx + vw);
        max_x = int32_t(std::ceilf(vx));
    }
    int32_t min_y = 0;
    int32_t max_y = 0;
    if (vh >= 0.0f) {
        min_y = int32_t(vy);
        max_y = int32_t(std::ceilf(vy + vh));
    } else {
        min_y = int32_t(vy + vh);
        max_y = int32_t(std::ceilf(vy));
    }
    if (min_x == max_x)
        max_x++;
    if (min_y == max_y)
        max_y++;
    min_x = std::max(min_x, 0);
    min_y = std::max(min_y, 0);
    max_x = std::max(max_x, 1);
    max_y = std::max(max_y, 1);
    // Those pixels cut to the render area: the fields are 14 bits wide, and
    // a viewport reaching past 16384 pixels would otherwise wrap into a
    // scissor that shows pixels Metal draws nothing to.
    const int64_t view_left = min_x;
    const int64_t view_top = min_y;
    const int64_t view_right = std::min<int64_t>(max_x, s.framebuffer_width);
    const int64_t view_bottom = std::min<int64_t>(max_y, s.framebuffer_height);
    const bool viewport_empty = v.width == 0.0 || v.height == 0.0 || view_right <= view_left ||
                                view_bottom <= view_top;
    if (viewport_empty) {
        // Nothing of the viewport lies in the render area: keep Turnip's
        // one-pixel form for a viewport of no size and let the screen scissor
        // carry the emptiness.
        const uint16_t x = uint16_t(std::clamp<int64_t>(view_left, 0, s.framebuffer_width - 1));
        const uint16_t y = uint16_t(std::clamp<int64_t>(view_top, 0, s.framebuffer_height - 1));
        p.viewport_scissor = {x, y, x, y};
    } else {
        p.viewport_scissor = {uint16_t(view_left), uint16_t(view_top), uint16_t(view_right - 1),
                              uint16_t(view_bottom - 1)};
    }
    p.guardband = guardband_adjust(p.x_offset, p.x_scale) |
                  guardband_adjust(p.y_offset, p.y_scale) << 10;

    // Screen scissor: Metal clips a draw to the pixels its viewport covers,
    // and the rectangle is cut to the render area.
    const int64_t left = std::max<int64_t>({s.scissor.x, view_left, 0});
    const int64_t top = std::max<int64_t>({s.scissor.y, view_top, 0});
    const int64_t right = std::min<int64_t>({int64_t(s.scissor.x) + s.scissor.width, view_right,
                                             int64_t(s.framebuffer_width)});
    const int64_t bottom = std::min<int64_t>({int64_t(s.scissor.y) + s.scissor.height, view_bottom,
                                              int64_t(s.framebuffer_height)});
    if (viewport_empty || right <= left || bottom <= top)
        p.screen_scissor = {1, 1, 0, 0};
    else
        p.screen_scissor = {uint16_t(left), uint16_t(top), uint16_t(right - 1), uint16_t(bottom - 1)};

    // Depth and stencil. Without the attachment there is no test and no write.
    const FormatRow* depth_row =
        s.depth_stencil_format == PixelFormat::Invalid ? nullptr : find_format(s.depth_stencil_format);
    const bool has_depth = depth_row && depth_row->depth_bits;
    const bool has_stencil = depth_row && depth_row->stencil;
    const DepthStencilState& d = s.depth_stencil;
    p.z_test = has_depth;
    p.z_compare = HwCompare(d.depth_compare_function);
    p.z_write = has_depth && d.depth_write_enabled;
    p.z_read = p.z_test && p.z_compare != HwCompare::Never && p.z_compare != HwCompare::Always;
    auto take_face = [&](bool wanted, const StencilDescriptor& from, HwStencilFace& to, uint8_t& mask,
                        uint8_t& write_mask) {
        if (!wanted)
            return;
        p.stencil = true;
        to.compare = HwCompare(from.stencil_compare);
        to.stencil_fail = HwStencilOp(from.stencil_failure_operation);
        to.depth_fail = HwStencilOp(from.depth_failure_operation);
        to.depth_pass = HwStencilOp(from.depth_stencil_pass_operation);
        mask = from.read_mask;
        write_mask = from.write_mask;
    };
    // A face without a descriptor keeps the all-zero default: Always, Keep,
    // Keep, Keep and no masks, a test that passes and writes nothing. The
    // reference values are the encoder's, whichever face is active.
    p.stencil_front.compare = HwCompare::Always;
    p.stencil_back_face.compare = HwCompare::Always;
    take_face(has_stencil && d.has_front_face_stencil, d.front_face_stencil, p.stencil_front,
              p.stencil_mask, p.stencil_write_mask);
    take_face(has_stencil && d.has_back_face_stencil, d.back_face_stencil, p.stencil_back_face,
              p.stencil_back_mask, p.stencil_back_write_mask);
    p.stencil_reference = s.stencil_reference;
    p.stencil_back_reference = s.back_stencil_reference;

    // Blend. An attachment past the count, an integer target or a descriptor
    // without blending leaves every field zero: no blend, no write.
    for (uint32_t i = 0; i < kMaxColorAttachments; ++i) {
        if (i >= s.color_attachment_count)
            break;
        const BlendAttachment& a = s.blend.attachments[i];
        const FormatRow& row = *find_format(s.color_formats[i]);
        HwMrt& m = p.mrt[i];
        m.write_mask = a.write_mask;
        const bool integer = row.format_class == FormatClass::Uint || row.format_class == FormatClass::Sint;
        if (!a.blending_enabled || integer)
            continue;
        m.color_blend = m.alpha_blend = true;
        m.rgb_source = blend_factor_code(a.source_rgb_blend_factor);
        m.rgb_destination = blend_factor_code(a.destination_rgb_blend_factor);
        m.rgb_operation = blend_operation_code(a.rgb_blend_operation);
        m.alpha_source = blend_factor_code(a.source_alpha_blend_factor);
        m.alpha_destination = blend_factor_code(a.destination_alpha_blend_factor);
        m.alpha_operation = blend_operation_code(a.alpha_blend_operation);
        p.blend_enable_mask |= uint8_t(1u << i);
        p.dual_color_in = p.dual_color_in || is_dual_source(a.source_rgb_blend_factor) ||
                          is_dual_source(a.destination_rgb_blend_factor) ||
                          is_dual_source(a.source_alpha_blend_factor) ||
                          is_dual_source(a.destination_alpha_blend_factor);
    }
    p.alpha_to_coverage = s.blend.alpha_to_coverage;
    p.alpha_to_one = s.blend.alpha_to_one;
    p.sample_mask = s.blend.sample_mask;
    p.blend_constant = s.blend.blend_color;
    p.mrt_count = s.blend.alpha_to_coverage ? std::max(s.color_attachment_count, 1u)
                                            : s.color_attachment_count;

    // Depth plane: Turnip's tu6_build_depth_plane_z_mode with the fragment
    // facts it takes from the shader, Metal having no LRZ or occlusion query.
    // Early Z is correct only when nothing the shader does can undo a write
    // the early test already made.
    const bool depth_write = p.z_test && p.z_write && p.z_compare != HwCompare::Never;
    auto face_writes = [](const HwStencilFace& face, uint8_t write_mask) {
        return write_mask != 0 && (face.stencil_fail != HwStencilOp::Keep ||
                                   face.depth_fail != HwStencilOp::Keep ||
                                   face.depth_pass != HwStencilOp::Keep);
    };
    const bool front_write = face_writes(p.stencil_front, p.stencil_write_mask);
    const bool back_write = face_writes(p.stencil_back_face, p.stencil_back_write_mask);
    const bool any_test = p.z_test || p.stencil;
    HwDepthMode mode = HwDepthMode::EarlyZ;
    const bool kills = s.shader.kills_fragments || s.shader.reads_depth_stencil || p.alpha_to_coverage;
    // A shader depth output is the value the tests must see, so it needs the
    // late test; Turnip reaches the same mode through its LRZ rule.
    if ((kills && (depth_write || front_write || back_write)) || (s.shader.writes_depth && any_test))
        mode = HwDepthMode::EarlyZLateZ;
    if (mode == HwDepthMode::EarlyZLateZ &&
        ((front_write && writes_on_depth_fail(p.stencil_front)) ||
         (back_write && writes_on_depth_fail(p.stencil_back_face)) ||
         s.shader.per_sample_shading || !has_depth || !any_test))
        mode = HwDepthMode::LateZ;
    if ((p.stencil && !has_depth) || (any_test && r.depth_plane == DepthPlaneMode::ForceLateZ))
        mode = HwDepthMode::LateZ;
    // Turnip tu_cmd_buffer.cc:8171: FS bypass requires early Z, overriding the
    // stencil-only S8_UINT late-Z rule when no fragment stage runs.
    if (s.shader.disable_fs) {
        if (kills || s.shader.writes_depth)
            refuse("FS bypass is unsafe when the fragment stage kills fragments, writes depth "
                   "or uses alpha-to-coverage");
        mode = HwDepthMode::EarlyZ;
    }
    if (r.depth_plane == DepthPlaneMode::ForceEarlyZ && mode != HwDepthMode::EarlyZ)
        refuse("the early depth plane is unsafe here: the fragment stage kills fragments or reads "
               "the depth-stencil attachment while the state writes depth or stencil, or the "
               "state needs the late plane");
    p.depth_mode = mode;
    return p;
}

} // namespace

FormatInfo format_info(PixelFormat format)
{
    const FormatRow* row = find_format(format);
    if (!row)
        refuse("unknown pixel format " + std::to_string(uint32_t(format)));
    FormatInfo info;
    info.adreno_format = row->adreno;
    info.color_swap = row->swap;
    info.bytes_per_pixel = row->bytes;
    info.format_class = row->format_class;
    const bool color = row->format_class != FormatClass::None;
    info.blendable = color && row->format_class != FormatClass::Uint &&
                     row->format_class != FormatClass::Sint;
    info.has_depth = row->depth_bits != 0;
    info.has_stencil = row->stencil;
    info.depth_bits = row->depth_bits;
    return info;
}

const char* format_name(PixelFormat format)
{
    const FormatRow* row = find_format(format);
    return row ? row->name : "unknown pixel format";
}

void validate_rop_state(const RopState& state)
{
    (void)make_plan(state);
}

// ---- Emitter -------------------------------------------------------------
namespace {

struct Writer : detail::PacketWriter {
    explicit Writer(detail::PacketWriter out) : detail::PacketWriter(out) {}

    void pkt4(uint32_t reg, std::initializer_list<uint32_t> payload)
    {
        registers(reg, payload);
    }
};

uint32_t xy(uint16_t x, uint16_t y)
{
    return uint32_t(x) | uint32_t(y) << 16;    // a6xx_scissor_xy: X [13:0], Y [29:16]
}

uint32_t stencil_face_word(const HwStencilFace& face)
{
    return field(uint32_t(face.compare), 0, 3) << 8 | field(uint32_t(face.stencil_fail), 0, 3) << 11 |
           field(uint32_t(face.depth_pass), 0, 3) << 14 |
           field(uint32_t(face.depth_fail), 0, 3) << 17;
}

void emit_rasterizer(Writer& w, const Plan& p)
{
    // GRAS_SU_CNTL: CULL_FRONT 0, CULL_BACK 1, FRONT_CW 2, LINEHALFWIDTH [10:3]
    // (fixed, radix 2: one = half a pixel, Metal's 1-pixel lines), POLY_OFFSET
    // 11, LINE_MODE 13 (RECTANGULAR, the Vulkan default; Bresenham needs MSAA off).
    w.pkt4(kGrasSuCntl, {uint32_t(p.cull_front) | uint32_t(p.cull_back) << 1 |
                         uint32_t(p.front_cw) << 2 | 1u << 3 | uint32_t(p.poly_offset) << 11 |
                         1u << 13});
    // GRAS_CL_CNTL: ZNEAR_CLIP_DISABLE 1, ZFAR_CLIP_DISABLE 2, Z_CLAMP_ENABLE 5
    // (always on, gen8), ZERO_GB_SCALE_Z 6 (near z is 0, Metal's clip space),
    // VP_CLIP_CODE_IGNORE 7 (Turnip sets it).
    w.pkt4(kGrasClCntl, {uint32_t(p.near_clip_disabled) << 1 | uint32_t(p.far_clip_disabled) << 2 |
                         1u << 5 | 1u << 6 | 1u << 7});
    w.pkt4(kGrasSuPolyOffsetScale, {float_bits(p.offset_scale), float_bits(p.offset_offset),
                                    float_bits(p.offset_clamp)});
    const uint32_t mode = uint32_t(p.polygon_mode);
    w.pkt4(kGrasRastCntl, {mode});
    w.pkt4(kVpcRastCntl, {mode});
    w.pkt4(kVpcPsRastCntl, {mode});
    // On A830, let downstream rasterization discard repeated-index triangles.
    // Discarding them in PC can fault without a visibility stream.
    const auto pc_mode = p.polygon_mode == HwPolygonMode::Triangles
                             ? HwPolygonMode::Lines : p.polygon_mode;
    w.pkt4(kPcDgenRastCntl, {uint32_t(pc_mode)});
    // SAMPLES [1:0] in the GRAS and RB pairs; MSAA_DISABLE is set for one
    // sample (tu6_emit_msaa).
    const uint32_t samples = field(uint32_t(p.samples), 0, 2);
    const uint32_t dest = samples | uint32_t(p.samples == HwSamples::One) << 2;
    w.pkt4(kGrasScRasMsaaCntl, {samples, dest});
    w.pkt4(kRbRasMsaaCntl, {samples, dest});
}

void emit_viewport(Writer& w, const Plan& p)
{
    w.pkt4(kGrasClViewport, {float_bits(p.x_offset), float_bits(p.x_scale), float_bits(p.y_offset),
                             float_bits(p.y_scale), float_bits(p.z_offset), float_bits(p.z_scale)});
    w.pkt4(kGrasScViewportScissor, {xy(p.viewport_scissor.left, p.viewport_scissor.top),
                                    xy(p.viewport_scissor.right, p.viewport_scissor.bottom)});
    w.pkt4(kGrasClViewportZclamp, {float_bits(p.z_clamp_min), float_bits(p.z_clamp_max)});
    w.pkt4(kRbViewportZclampMin, {float_bits(p.z_clamp_min)});
    w.pkt4(kRbViewportZclampMax, {float_bits(p.z_clamp_max)});
    w.pkt4(kGrasClGuardbandClipAdj, {p.guardband});
}

void emit_scissor(Writer& w, const Plan& p)
{
    w.pkt4(kGrasScScreenScissor, {xy(p.screen_scissor.left, p.screen_scissor.top),
                                  xy(p.screen_scissor.right, p.screen_scissor.bottom)});
}

void emit_depth_stencil(Writer& w, const Plan& p)
{
    // RB_DEPTH_CNTL: Z_TEST_ENABLE 0, Z_WRITE_ENABLE 1, ZFUNC [4:2],
    // Z_CLAMP_ENABLE 5, Z_READ_ENABLE 6 (test reads the buffer: neither NEVER
    // nor ALWAYS; Metal has no depth bounds test), O_DEPTH_01_CLAMP_EN 8.
    w.pkt4(kRbDepthCntl, {uint32_t(p.z_test) | uint32_t(p.z_write) << 1 |
                          field(uint32_t(p.z_compare), 0, 3) << 2 | 1u << 5 |
                          uint32_t(p.z_read) << 6 | 1u << 8});
    w.pkt4(kGrasSuDepthCntl, {uint32_t(p.z_test)});
    w.pkt4(kRbDepthBoundMin, {0, 0});
    w.pkt4(kRbDepthPlaneCntl, {uint32_t(p.depth_mode)});
    w.pkt4(kGrasSuDepthPlaneCntl, {uint32_t(p.depth_mode)});
    // RB_STENCIL_CNTL: STENCIL_ENABLE 0, STENCIL_ENABLE_BF 1, STENCIL_READ 2,
    // then FUNC / FAIL / ZPASS / ZFAIL at 8 / 11 / 14 / 17 and the back-face
    // copies 12 bits higher. A face without a descriptor shares the enable
    // bits (the form Turnip emits) and carries a test that always passes.
    w.pkt4(kRbStencilCntl, {stencil_face_word(p.stencil_front) |
                            stencil_face_word(p.stencil_back_face) << 12 |
                            (p.stencil ? 7u : 0u)});
    w.pkt4(kGrasSuStencilCntl, {uint32_t(p.stencil)});
    w.pkt4(kRbStencilMask, {uint32_t(p.stencil_mask) | uint32_t(p.stencil_back_mask) << 8,
                            uint32_t(p.stencil_write_mask) | uint32_t(p.stencil_back_write_mask) << 8});
}

void emit_stencil_reference(Writer& w, const Plan& p)
{
    w.pkt4(kRbStencilRefCntl, {uint32_t(p.stencil_reference) | uint32_t(p.stencil_back_reference) << 8});
}

void emit_blend(Writer& w, const Plan& p)
{
    // RB_BLEND_CNTL: BLEND_READS_DEST [7:0] (one bit per blending target),
    // INDEPENDENT_BLEND 8 (Turnip sets it), DUAL_COLOR_IN_ENABLE 9,
    // ALPHA_TO_COVERAGE 10, ALPHA_TO_ONE 11, SAMPLE_MASK [31:16].
    const uint32_t low = uint32_t(p.blend_enable_mask) | 1u << 8 |
                         uint32_t(p.dual_color_in) << 9 | uint32_t(p.alpha_to_coverage) << 10 |
                         uint32_t(p.alpha_to_one) << 11;
    w.pkt4(kRbBlendCntl, {low | uint32_t(p.sample_mask) << 16});
    for (uint32_t i = 0; i < kMaxColorAttachments; ++i) {
        const HwMrt& m = p.mrt[i];
        // RB_MRT_CONTROL: COLOR_BLEND_EN 0, ALPHA_BLEND_EN 1, COMPONENT_ENABLE [10:7]
        // (bit 0 red .. bit 3 alpha).
        const uint32_t control = uint32_t(m.color_blend) | uint32_t(m.alpha_blend) << 1 |
                                 field(uint32_t(m.write_mask), 0, 4) << 7;
        // RB_MRT_BLEND_CONTROL: RGB_SRC_FACTOR [4:0], RGB_BLEND_OPCODE [7:5],
        // RGB_DEST_FACTOR [12:8], ALPHA_SRC_FACTOR [20:16], ALPHA_BLEND_OPCODE
        // [23:21], ALPHA_DEST_FACTOR [28:24].
        const uint32_t blend = field(uint32_t(m.rgb_source), 0, 5) |
                               field(uint32_t(m.rgb_operation), 0, 3) << 5 |
                               field(uint32_t(m.rgb_destination), 0, 5) << 8 |
                               field(uint32_t(m.alpha_source), 0, 5) << 16 |
                               field(uint32_t(m.alpha_operation), 0, 3) << 21 |
                               field(uint32_t(m.alpha_destination), 0, 5) << 24;
        w.pkt4(kRbMrt + 8 * i, {control, blend});
    }
    // The gen8 mirrors of tu6_emit_blend: SP_BLEND_CNTL carries the low 12
    // bits of RB_BLEND_CNTL, SP_MRT_BLEND_CNTL[n] COLOR_BLEND_EN 0,
    // ALPHA_BLEND_EN 1 and COMPONENT_WRITE_MASK [10:7] mirror RB_MRT_CONTROL.
    w.pkt4(kSpBlendCntl, {low});
    std::array<uint32_t, kMaxColorAttachments> mirrors{};
    for (uint32_t i = 0; i < kMaxColorAttachments; ++i)
        mirrors[i] = uint32_t(p.mrt[i].color_blend) | uint32_t(p.mrt[i].alpha_blend) << 1 |
                     field(uint32_t(p.mrt[i].write_mask), 0, 4) << 7;
    w.pkt4(kSpMrtBlendCntl, {mirrors[0], mirrors[1], mirrors[2], mirrors[3], mirrors[4],
                             mirrors[5], mirrors[6], mirrors[7]});
    w.pkt4(kSpPsMrtCntl, {p.mrt_count});
    w.pkt4(kRbPsMrtCntl, {p.mrt_count});
}

void emit_blend_color(Writer& w, const Plan& p)
{
    w.pkt4(kRbBlendConstantRed, {float_bits(p.blend_constant[0]), float_bits(p.blend_constant[1]),
                                 float_bits(p.blend_constant[2]), float_bits(p.blend_constant[3])});
}

} // namespace

std::vector<uint32_t> emit_rop_state(const RopState& state, uint32_t groups)
{
    std::vector<uint32_t> words;
    emit_rop_state(detail::PacketWriter(words), state, groups);
    return words;
}

void emit_rop_state(detail::PacketWriter out, const RopState& state, uint32_t groups)
{
    const Plan p = make_plan(state);    // throws before anything is emitted
    if (groups & ~kRopAllGroups)
        refuse("unknown ROP state group bit " + std::to_string(groups & ~kRopAllGroups));
    Writer w(out);
    if (groups & kRopRasterizer)
        emit_rasterizer(w, p);
    if (groups & kRopViewport)
        emit_viewport(w, p);
    if (groups & kRopScissor)
        emit_scissor(w, p);
    if (groups & kRopDepthStencil)
        emit_depth_stencil(w, p);
    if (groups & kRopStencilReference)
        emit_stencil_reference(w, p);
    if (groups & kRopBlend)
        emit_blend(w, p);
    if (groups & kRopBlendColor)
        emit_blend_color(w, p);
}

// ---- Decoder -------------------------------------------------------------
namespace {

std::string hex(uint32_t value)
{
    std::string out = "0x";
    for (int shift = 28; shift >= 0; shift -= 4)
        out.push_back("0123456789abcdef"[(value >> shift) & 0xf]);
    return out;
}

bool valid_blend_factor_code(uint32_t code)
{
    switch (HwBlendFactor(code)) {
    case HwBlendFactor::Zero: case HwBlendFactor::One: case HwBlendFactor::SrcColor:
    case HwBlendFactor::OneMinusSrcColor: case HwBlendFactor::SrcAlpha:
    case HwBlendFactor::OneMinusSrcAlpha: case HwBlendFactor::DstColor:
    case HwBlendFactor::OneMinusDstColor: case HwBlendFactor::DstAlpha:
    case HwBlendFactor::OneMinusDstAlpha: case HwBlendFactor::ConstantColor:
    case HwBlendFactor::OneMinusConstantColor: case HwBlendFactor::ConstantAlpha:
    case HwBlendFactor::OneMinusConstantAlpha: case HwBlendFactor::SrcAlphaSaturate:
    case HwBlendFactor::Src1Color: case HwBlendFactor::OneMinusSrc1Color:
    case HwBlendFactor::Src1Alpha: case HwBlendFactor::OneMinusSrc1Alpha:
        return true;
    }
    return false;
}

bool dual_source_code(uint32_t code)
{
    return code >= uint32_t(HwBlendFactor::Src1Color) && code <= uint32_t(HwBlendFactor::OneMinusSrc1Alpha);
}

struct RegisterWrite {
    uint32_t address;
    uint32_t value;
};

struct Image {
    std::vector<RegisterWrite> writes;

    bool written(uint32_t address) const
    {
        for (const RegisterWrite& write : writes)
            if (write.address == address)
                return true;
        return false;
    }
    uint32_t read(uint32_t address) const
    {
        uint32_t value = 0;
        for (const RegisterWrite& write : writes)
            if (write.address == address)
                value = write.value;
        return value;
    }
    bool together(std::initializer_list<uint32_t> addresses) const
    {
        for (uint32_t address : addresses)
            if (!written(address))
                return false;
        return true;
    }
};

// Bits each register may carry. Anything else is outside the profile: logic
// ops, depth bounds, raster ops, multiview.
uint32_t allowed_bits(uint32_t address)
{
    // GRAS_SU_CNTL: CULL_FRONT 0, CULL_BACK 1, FRONT_CW 2, LINEHALFWIDTH [10:3],
    // POLY_OFFSET 11, LINE_MODE 13. No UNK12, UNK15 or multiview.
    if (address == kGrasSuCntl)
        return 0x00002fff;
    if (address == kGrasClCntl)
        return 0x000000ee;
    if (address == kRbDepthCntl)
        return 0x0000017f;
    if (address == kRbBlendCntl)
        return 0xffff0fff;
    if (address == kSpBlendCntl)
        return 0x00000fff;
    for (uint32_t i = 0; i < 2; ++i)
        if (address == kGrasScScreenScissor + i || address == kGrasScViewportScissor + i)
            return 0x3fff3fff;    // a6xx_scissor_xy holds 16 bits a coordinate; the
                                  // profile keeps them below MAX_VIEWPORT_SIZE (16384)
    for (uint32_t i = 0; i < kMaxColorAttachments; ++i) {
        // COLOR_BLEND_EN 0, ALPHA_BLEND_EN 1, COMPONENT_ENABLE [10:7]; no
        // logic ops. SP_MRT_BLEND_CNTL lays its three fields out the same way.
        if (address == kRbMrt + 8 * i)
            return 0x00000783;
        if (address == kRbMrt + 8 * i + 1)
            return 0x1fffffff;
        if (address == kSpMrtBlendCntl + i)
            return 0x00000783;
    }
    return ~0u;
}

// Profile rules on the decoded register image.
bool check_profile(const Image& image, std::string* error)
{
    const auto fail = [&](const std::string& why) {
        if (error)
            *error = why;
        return false;
    };
    const auto read = [&](uint32_t address) { return image.read(address); };
    const auto written = [&](uint32_t address) { return image.written(address); };

    // The gen8 form: the depth clamp is always on, near z is 0 and clip codes
    // are ignored (GRAS_CL_CNTL 5, 6, 7); shader depth clamps to [0, 1]
    // (RB_DEPTH_CNTL 8). Independently of that, a float register must be
    // finite: NaN and infinity reach the hardware otherwise.
    if (written(kGrasClCntl) && (read(kGrasClCntl) & 0xe0) != 0xe0)
        return fail("GRAS_CL_CNTL must enable the depth clamp, zero near z and ignore clip codes");
    if (written(kRbDepthCntl) && (read(kRbDepthCntl) & 0x120) != 0x120)
        return fail("RB_DEPTH_CNTL must enable the depth clamp and the [0, 1] shader depth clamp");
    static const uint32_t floats[] = {
        kGrasSuPolyOffsetScale, kGrasSuPolyOffsetScale + 1, kGrasSuPolyOffsetScale + 2,
        kGrasClViewport, kGrasClViewport + 1, kGrasClViewport + 2, kGrasClViewport + 3,
        kGrasClViewport + 4, kGrasClViewport + 5, kGrasClViewportZclamp, kGrasClViewportZclamp + 1,
        kRbViewportZclampMin, kRbViewportZclampMax, kRbBlendConstantRed, kRbBlendConstantRed + 1,
        kRbBlendConstantRed + 2, kRbBlendConstantRed + 3};
    for (uint32_t address : floats)
        if (written(address) && !std::isfinite(bits_float(read(address))))
            return fail("register " + hex(address) + " holds a float that is not finite");

    struct Range {
        uint32_t address;
        uint32_t limit;
        const char* name;
    };
    static const Range ranges[] = {
        {kGrasSuDepthCntl, 1, "GRAS_SU_DEPTH_CNTL"},
        {kGrasSuStencilCntl, 1, "GRAS_SU_STENCIL_CNTL"},
        {kRbDepthPlaneCntl, 2, "RB_DEPTH_PLANE_CNTL"},
        {kGrasSuDepthPlaneCntl, 2, "GRAS_SU_DEPTH_PLANE_CNTL"},
        {kGrasScRasMsaaCntl, 2, "GRAS_SC_RAS_MSAA_CNTL"},
        {kRbRasMsaaCntl, 2, "RB_RAS_MSAA_CNTL"},
        {kGrasScDestMsaaCntl, 7, "GRAS_SC_DEST_MSAA_CNTL"},
        {kRbDestMsaaCntl, 7, "RB_DEST_MSAA_CNTL"},
        {kSpPsMrtCntl, 8, "SP_PS_MRT_CNTL"},
        {kRbPsMrtCntl, 8, "RB_PS_MRT_CNTL"},
    };
    for (const Range& range : ranges)
        if (written(range.address) && read(range.address) > range.limit)
            return fail(std::string(range.name) + " is out of range");
    static const uint32_t polygon[] = {kGrasRastCntl, kVpcRastCntl, kVpcPsRastCntl, kPcDgenRastCntl};
    for (uint32_t address : polygon)
        if (written(address) && (read(address) == 0 || read(address) > 3))
            return fail("a polygon mode register is not POINTS, LINES or TRIANGLES");

    if (image.together({kGrasRastCntl, kVpcRastCntl, kVpcPsRastCntl, kPcDgenRastCntl})) {
        const uint32_t mode = read(kGrasRastCntl);
        const uint32_t pc_mode = read(kPcDgenRastCntl);
        const bool pc_workaround =
            mode == uint32_t(HwPolygonMode::Triangles) && pc_mode == uint32_t(HwPolygonMode::Lines);
        if (mode != read(kVpcRastCntl) || mode != read(kVpcPsRastCntl) ||
            (pc_mode != mode && !pc_workaround))
            return fail("the polygon mode registers disagree");
    }
    if (image.together({kRbDepthPlaneCntl, kGrasSuDepthPlaneCntl}) &&
        read(kRbDepthPlaneCntl) != read(kGrasSuDepthPlaneCntl))
        return fail("RB_DEPTH_PLANE_CNTL and GRAS_SU_DEPTH_PLANE_CNTL disagree on the depth plane");
    if (image.together({kGrasSuDepthCntl, kRbDepthCntl}) &&
        extract(read(kGrasSuDepthCntl), 0, 1) != extract(read(kRbDepthCntl), 0, 1))
        return fail("GRAS_SU_DEPTH_CNTL and RB_DEPTH_CNTL disagree on the depth test");
    const uint32_t stencil_enables = extract(read(kRbStencilCntl), 0, 3);
    if (written(kRbStencilCntl) && stencil_enables != 0 && stencil_enables != 7)
        return fail("RB_STENCIL_CNTL must switch the stencil test, its back-face copy and its read "
                    "together");
    if (image.together({kRbStencilCntl, kGrasSuStencilCntl}) &&
        (stencil_enables == 7) != (read(kGrasSuStencilCntl) != 0))
        return fail("GRAS_SU_STENCIL_CNTL does not follow RB_STENCIL_CNTL");
    if (image.together({kGrasScRasMsaaCntl, kGrasScDestMsaaCntl, kRbRasMsaaCntl, kRbDestMsaaCntl})) {
        const uint32_t samples = extract(read(kGrasScRasMsaaCntl), 0, 2);
        const uint32_t disable = samples == 0 ? 4u : 0u;
        for (uint32_t address : {kGrasScRasMsaaCntl, kRbRasMsaaCntl})
            if (extract(read(address), 0, 2) != samples)
                return fail("the RAS_MSAA_CNTL registers disagree on the sample count");
        for (uint32_t address : {kGrasScDestMsaaCntl, kRbDestMsaaCntl})
            if (extract(read(address), 0, 2) != samples || (read(address) & 4u) != disable)
                return fail("a DEST_MSAA_CNTL register disagrees on the sample count or sets "
                            "MSAA_DISABLE for a multisampled target");
    }

    // Depth range: ordered, the same in GRAS and RB, never reversed.
    if (image.together({kGrasClViewportZclamp, kGrasClViewportZclamp + 1}) &&
        bits_float(read(kGrasClViewportZclamp)) > bits_float(read(kGrasClViewportZclamp + 1)))
        return fail("GRAS_CL_VIEWPORT_ZCLAMP min is greater than max");
    if (image.together({kRbViewportZclampMin, kRbViewportZclampMax}) &&
        bits_float(read(kRbViewportZclampMin)) > bits_float(read(kRbViewportZclampMax)))
        return fail("RB_VIEWPORT_ZCLAMP_MIN is greater than RB_VIEWPORT_ZCLAMP_MAX");
    if (image.together({kGrasClViewportZclamp, kGrasClViewportZclamp + 1, kRbViewportZclampMin,
                        kRbViewportZclampMax}) &&
        (read(kGrasClViewportZclamp) != read(kRbViewportZclampMin) ||
         read(kGrasClViewportZclamp + 1) != read(kRbViewportZclampMax)))
        return fail("the GRAS and RB viewport z clamps disagree");
    if (written(kGrasClViewport + 5) && bits_float(read(kGrasClViewport + 5)) < 0.0f)
        return fail("a negative GRAS_CL_VIEWPORT ZSCALE is a reversed depth range");
    if (image.together({kGrasClViewport + 4, kGrasClViewportZclamp}) &&
        read(kGrasClViewport + 4) != read(kGrasClViewportZclamp))
        return fail("GRAS_CL_VIEWPORT ZOFFSET is not the z clamp minimum");

    // Blending: the SP mirrors agree, the enable bits match, and the factor
    // combinations the hardware has never been shown to take are refused.
    const uint32_t rb_blend = read(kRbBlendCntl);
    if (written(kRbBlendCntl) && !(rb_blend & 0x100))
        return fail("RB_BLEND_CNTL must set INDEPENDENT_BLEND");
    if (image.together({kRbBlendCntl, kSpBlendCntl}) && (rb_blend & 0xfff) != read(kSpBlendCntl))
        return fail("SP_BLEND_CNTL does not mirror RB_BLEND_CNTL");
    if (image.together({kSpPsMrtCntl, kRbPsMrtCntl}) && read(kSpPsMrtCntl) != read(kRbPsMrtCntl))
        return fail("SP_PS_MRT_CNTL and RB_PS_MRT_CNTL disagree on the render target count");
    if (written(kRbPsMrtCntl) && ((rb_blend & 0xff) >> read(kRbPsMrtCntl)) != 0)
        return fail("a render target past the render target count blends");
    bool dual_source_used = false;
    for (uint32_t i = 0; i < kMaxColorAttachments; ++i) {
        const uint32_t control = read(kRbMrt + 8 * i);
        const uint32_t blend = read(kRbMrt + 8 * i + 1);
        const uint32_t factors[4] = {extract(blend, 0, 5), extract(blend, 8, 5),
                                     extract(blend, 16, 5), extract(blend, 24, 5)};
        for (uint32_t factor : factors)
            if (!valid_blend_factor_code(factor))
                return fail("RB_MRT_BLEND_CONTROL[" + std::to_string(i) +
                            "] holds a factor that is not an adreno_rb_blend_factor");
        if (extract(blend, 5, 3) > 4 || extract(blend, 21, 3) > 4)
            return fail("RB_MRT_BLEND_CONTROL[" + std::to_string(i) +
                        "] holds an opcode that is not an a3xx_rb_blend_opcode");
        if (written(kRbMrt + 8 * i) && (extract(control, 0, 2) == 1 || extract(control, 0, 2) == 2))
            return fail("RB_MRT_CONTROL[" + std::to_string(i) +
                        "] enables color and alpha blending separately");
        if (image.together({kRbMrt + 8 * i, kSpMrtBlendCntl + i}) &&
            (control & 0x783) != read(kSpMrtBlendCntl + i))
            return fail("SP_MRT_BLEND_CNTL[" + std::to_string(i) +
                        "] does not mirror RB_MRT_CONTROL");
        if ((control & 3) == 0)
            continue;
        if (written(kRbBlendCntl) && ((rb_blend >> i) & 1) == 0)
            return fail("a blending render target is missing its BLEND_READS_DEST bit");
        if (factors[1] == 16 || factors[2] == 16 || factors[3] == 16)
            return fail("SourceAlphaSaturated sits outside the source RGB factor of render target " +
                        std::to_string(i));
        const bool dual_source = dual_source_code(factors[0]) || dual_source_code(factors[1]) ||
                                 dual_source_code(factors[2]) || dual_source_code(factors[3]);
        if (dual_source && !(rb_blend & 0x200))
            return fail("a dual-source blend factor without DUAL_COLOR_IN_ENABLE");
        dual_source_used |= dual_source;
    }
    if (written(kRbBlendCntl) && (rb_blend & 0x200) && !dual_source_used)
        return fail("DUAL_COLOR_IN_ENABLE without a dual-source blend factor");
    if (error)
        error->clear();
    return true;
}

HwStencilFace read_stencil_face(uint32_t word, uint32_t shift)
{
    HwStencilFace face;
    face.compare = HwCompare(extract(word, 8 + shift, 3));
    face.stencil_fail = HwStencilOp(extract(word, 11 + shift, 3));
    face.depth_pass = HwStencilOp(extract(word, 14 + shift, 3));
    face.depth_fail = HwStencilOp(extract(word, 17 + shift, 3));
    return face;
}

RopRegisters read_registers(const Image& image)
{
    const auto read = [&](uint32_t address) { return image.read(address); };
    RopRegisters r;
    const uint32_t gras_su = read(kGrasSuCntl);
    const uint32_t gras_cl = read(kGrasClCntl);
    r.cull_front = (gras_su & 1) != 0;
    r.cull_back = (gras_su & 2) != 0;
    r.front_cw = (gras_su & 4) != 0;
    r.poly_offset = (gras_su & (1u << 11)) != 0;
    r.near_clip_disabled = (gras_cl & 2) != 0;
    r.far_clip_disabled = (gras_cl & 4) != 0;
    r.z_clamp = (gras_cl & (1u << 5)) != 0;
    if (read(kGrasRastCntl))
        r.polygon_mode = HwPolygonMode(read(kGrasRastCntl));
    r.offset_scale = bits_float(read(kGrasSuPolyOffsetScale));
    r.offset_offset = bits_float(read(kGrasSuPolyOffsetScale + 1));
    r.offset_clamp = bits_float(read(kGrasSuPolyOffsetScale + 2));
    r.samples = HwSamples(extract(read(kGrasScRasMsaaCntl), 0, 2));
    r.x_offset = bits_float(read(kGrasClViewport));
    r.x_scale = bits_float(read(kGrasClViewport + 1));
    r.y_offset = bits_float(read(kGrasClViewport + 2));
    r.y_scale = bits_float(read(kGrasClViewport + 3));
    r.z_offset = bits_float(read(kGrasClViewport + 4));
    r.z_scale = bits_float(read(kGrasClViewport + 5));
    r.z_clamp_min = bits_float(read(kGrasClViewportZclamp));
    r.z_clamp_max = bits_float(read(kGrasClViewportZclamp + 1));
    const auto read_scissor = [&](uint32_t address, HwScissor& scissor) {
        const uint32_t tl = read(address);
        const uint32_t br = read(address + 1);
        scissor = {uint16_t(extract(tl, 0, 14)), uint16_t(extract(tl, 16, 14)),
                   uint16_t(extract(br, 0, 14)), uint16_t(extract(br, 16, 14))};
    };
    read_scissor(kGrasScViewportScissor, r.viewport_scissor);
    read_scissor(kGrasScScreenScissor, r.screen_scissor);
    const uint32_t rb_depth = read(kRbDepthCntl);
    r.z_test = (rb_depth & 1) != 0;
    r.z_write = (rb_depth & 2) != 0;
    r.z_compare = HwCompare(extract(rb_depth, 2, 3));
    r.z_read = (rb_depth & (1u << 6)) != 0;
    r.depth_mode = HwDepthMode(read(kRbDepthPlaneCntl));
    const uint32_t stencil = read(kRbStencilCntl);
    r.stencil = (stencil & 1) != 0;
    r.stencil_back = (stencil & 2) != 0;
    r.stencil_read = (stencil & 4) != 0;
    r.stencil_front = read_stencil_face(stencil, 0);
    r.stencil_back_face = read_stencil_face(stencil, 12);
    r.stencil_reference = uint8_t(extract(read(kRbStencilRefCntl), 0, 8));
    r.stencil_back_reference = uint8_t(extract(read(kRbStencilRefCntl), 8, 8));
    r.stencil_mask = uint8_t(extract(read(kRbStencilMask), 0, 8));
    r.stencil_back_mask = uint8_t(extract(read(kRbStencilMask), 8, 8));
    r.stencil_write_mask = uint8_t(extract(read(kRbStencilMask + 1), 0, 8));
    r.stencil_back_write_mask = uint8_t(extract(read(kRbStencilMask + 1), 8, 8));
    for (uint32_t i = 0; i < kMaxColorAttachments; ++i) {
        const uint32_t control = read(kRbMrt + 8 * i);
        const uint32_t blend = read(kRbMrt + 8 * i + 1);
        HwMrt& m = r.mrt[i];
        m.color_blend = (control & 1) != 0;
        m.alpha_blend = (control & 2) != 0;
        m.write_mask = uint8_t(extract(control, 7, 4));
        m.rgb_source = HwBlendFactor(extract(blend, 0, 5));
        m.rgb_operation = HwBlendOp(extract(blend, 5, 3));
        m.rgb_destination = HwBlendFactor(extract(blend, 8, 5));
        m.alpha_source = HwBlendFactor(extract(blend, 16, 5));
        m.alpha_operation = HwBlendOp(extract(blend, 21, 3));
        m.alpha_destination = HwBlendFactor(extract(blend, 24, 5));
    }
    const uint32_t rb_blend = read(kRbBlendCntl);
    r.blend_reads_dest = uint8_t(extract(rb_blend, 0, 8));
    r.independent_blend = (rb_blend & (1u << 8)) != 0;
    r.dual_color_in = (rb_blend & (1u << 9)) != 0;
    r.alpha_to_coverage = (rb_blend & (1u << 10)) != 0;
    r.alpha_to_one = (rb_blend & (1u << 11)) != 0;
    r.sample_mask = uint16_t(rb_blend >> 16);
    r.mrt_count = read(kRbPsMrtCntl);
    for (uint32_t i = 0; i < 4; ++i)
        r.blend_constant[i] = bits_float(read(kRbBlendConstantRed + i));
    return r;
}

} // namespace

bool decode_rop_stream(std::span<const uint32_t> words, RopRegisters& registers, std::string* error)
{
    registers = RopRegisters{};
    Image image;
    size_t at = 0;
    const auto fail = [&](const std::string& why) {
        if (error)
            *error = why + " (word " + std::to_string(at) + ")";
        registers = RopRegisters{};
        return false;
    };
    while (at < words.size()) {
        const uint32_t header = words[at];
        const uint32_t reg = (header >> 8) & 0x3ffff;
        const uint32_t count = header & 0x7f;
        if (header >> 28 != 4)
            return fail("header is not PKT4");
        if (pkt4_header(reg, count) != header)
            return fail("PKT4 parity or reserved bits");
        if (count == 0 || count > words.size() - at - 1)
            return fail("PKT4 payload is empty or truncated");
        for (uint32_t i = 0; i < count; ++i) {
            const uint32_t address = reg + i;
            const uint32_t value = words[at + 1 + i];
            if (!is_rop_address(address))
                return fail("register " + hex(address) + " is outside the ROP profile");
            if (value & ~allowed_bits(address))
                return fail("register " + hex(address) + " carries bits outside the ROP profile");
            image.writes.push_back({address, value});
        }
        at += 1 + count;
    }
    if (!check_profile(image, error)) {
        registers = RopRegisters{};
        return false;
    }
    registers = read_registers(image);
    if (error)
        error->clear();
    return true;
}

bool validate_rop_stream(std::span<const uint32_t> words, const RopState& state, uint32_t groups,
                         std::string* error)
{
    try {
        RopRegisters registers;
        if (!decode_rop_stream(words, registers, error))
            return false;
        const std::vector<uint32_t> canonical = emit_rop_state(state, groups);
        if (words.size() != canonical.size()) {
            if (error)
                *error = "stream has " + std::to_string(words.size()) + " dwords, the state encodes " +
                         std::to_string(canonical.size());
            return false;
        }
        for (size_t i = 0; i < words.size(); ++i) {
            if (words[i] == canonical[i])
                continue;
            if (error)
                *error = "stream differs from the state's canonical encoding at word " +
                         std::to_string(i) + " (" + hex(words[i]) + " instead of " + hex(canonical[i]) + ")";
            return false;
        }
    } catch (const std::exception& e) {
        if (error)
            *error = e.what();
        return false;
    }
    if (error)
        error->clear();
    return true;
}

// ---- Reference pixel simulator -------------------------------------------
namespace {

using Color = std::array<float, 4>;

// `incoming` FUNCTION `stored`.
bool hw_compare(HwCompare function, float incoming, float stored)
{
    switch (function) {
    case HwCompare::Never: return false;
    case HwCompare::Less: return incoming < stored;
    case HwCompare::Equal: return incoming == stored;
    case HwCompare::LessEqual: return incoming <= stored;
    case HwCompare::Greater: return incoming > stored;
    case HwCompare::NotEqual: return incoming != stored;
    case HwCompare::GreaterEqual: return incoming >= stored;
    case HwCompare::Always: return true;
    }
    return false;
}

// The stencil operation on the whole 8-bit value; the write mask applies after.
uint8_t stencil_operation(HwStencilOp operation, uint8_t value, uint8_t reference)
{
    switch (operation) {
    case HwStencilOp::Keep: return value;
    case HwStencilOp::Zero: return 0;
    case HwStencilOp::Replace: return reference;
    case HwStencilOp::IncrementClamp: return value < 0xff ? uint8_t(value + 1) : value;
    case HwStencilOp::DecrementClamp: return value > 0 ? uint8_t(value - 1) : value;
    case HwStencilOp::Invert: return uint8_t(~value);
    case HwStencilOp::IncrementWrap: return uint8_t(value + 1);
    case HwStencilOp::DecrementWrap: return uint8_t(value - 1);
    }
    return value;
}

bool inside(const HwScissor& scissor, double x, double y)
{
    if (scissor.left > scissor.right || scissor.top > scissor.bottom)
        return false;
    const double pixel_x = std::floor(x);
    const double pixel_y = std::floor(y);
    return pixel_x >= scissor.left && pixel_x <= scissor.right &&
           pixel_y >= scissor.top && pixel_y <= scissor.bottom;
}

float unorm_code(float value, uint32_t codes)
{
    const float clamped = std::clamp(value, 0.0f, 1.0f);
    return std::round(clamped * float(codes)) / float(codes);
}

float half_round(float value)
{
    const _Float16 half = _Float16(value);
    return float(half);
}

float srgb_to_linear(float code)
{
    return code <= 0.04045f ? code / 12.92f : std::pow((code + 0.055f) / 1.055f, 2.4f);
}

float linear_to_srgb(float linear)
{
    return linear <= 0.0031308f ? 12.92f * linear : 1.055f * std::pow(linear, 1.0f / 2.4f) - 0.055f;
}

// The linear value a color format ends up storing for `value` in `component`.
float store_color(float value, const FormatRow& row, uint32_t component)
{
    switch (row.format) {
    case PixelFormat::R16Float:
    case PixelFormat::RG16Float:
    case PixelFormat::RGBA16Float:
        return half_round(value);
    case PixelFormat::R32Float:
    case PixelFormat::RG32Float:
    case PixelFormat::RGBA32Float:
        return value;
    case PixelFormat::BGRA8Unorm_sRGB:
    case PixelFormat::RGBA8Unorm_sRGB: {
        const float encoded = std::clamp(linear_to_srgb(std::clamp(value, 0.0f, 1.0f)), 0.0f, 1.0f);
        return srgb_to_linear(std::round(encoded * 255.0f) / 255.0f);
    }
    case PixelFormat::BGR10A2Unorm:
        return unorm_code(value, component == 3 ? 3u : 1023u);
    default:
        return unorm_code(value, 255u);
    }
}

Color blend_factor_value(HwBlendFactor code, const Color& source, const Color& source1,
                         const Color& destination, const Color& constant)
{
    const auto splat = [](float value) { return Color{value, value, value, value}; };
    const auto inverse = [](const Color& c) {
        return Color{1.0f - c[0], 1.0f - c[1], 1.0f - c[2], 1.0f - c[3]};
    };
    switch (code) {
    case HwBlendFactor::Zero: return Color{0.0f, 0.0f, 0.0f, 0.0f};
    case HwBlendFactor::One: return Color{1.0f, 1.0f, 1.0f, 1.0f};
    case HwBlendFactor::SrcColor: return source;
    case HwBlendFactor::OneMinusSrcColor: return inverse(source);
    case HwBlendFactor::SrcAlpha: return splat(source[3]);
    case HwBlendFactor::OneMinusSrcAlpha: return splat(1.0f - source[3]);
    case HwBlendFactor::DstColor: return destination;
    case HwBlendFactor::OneMinusDstColor: return inverse(destination);
    case HwBlendFactor::DstAlpha: return splat(destination[3]);
    case HwBlendFactor::OneMinusDstAlpha: return splat(1.0f - destination[3]);
    case HwBlendFactor::ConstantColor: return constant;
    case HwBlendFactor::OneMinusConstantColor: return inverse(constant);
    case HwBlendFactor::ConstantAlpha: return splat(constant[3]);
    case HwBlendFactor::OneMinusConstantAlpha: return splat(1.0f - constant[3]);
    case HwBlendFactor::SrcAlphaSaturate: {
        const float f = std::min(source[3], 1.0f - destination[3]);
        return Color{f, f, f, 1.0f};
    }
    case HwBlendFactor::Src1Color: return source1;
    case HwBlendFactor::OneMinusSrc1Color: return inverse(source1);
    case HwBlendFactor::Src1Alpha: return splat(source1[3]);
    case HwBlendFactor::OneMinusSrc1Alpha: return splat(1.0f - source1[3]);
    }
    return Color{0.0f, 0.0f, 0.0f, 0.0f};
}

// The Metal blend equations. Min and Max take the operands unscaled.
float blend_values(HwBlendOp operation, float source, float destination)
{
    switch (operation) {
    case HwBlendOp::DstPlusSrc: return destination + source;
    case HwBlendOp::SrcMinusDst: return source - destination;
    case HwBlendOp::DstMinusSrc: return destination - source;
    case HwBlendOp::Min: return std::min(source, destination);
    case HwBlendOp::Max: return std::max(source, destination);
    }
    return 0.0f;
}

bool operand_operation(HwBlendOp operation)
{
    return operation != HwBlendOp::Min && operation != HwBlendOp::Max;
}

uint32_t component_count(PixelFormat format)
{
    switch (format) {
    case PixelFormat::R8Unorm:
    case PixelFormat::R8Uint:
    case PixelFormat::R8Sint:
    case PixelFormat::R16Float:
    case PixelFormat::R32Float:
        return 1;
    case PixelFormat::RG8Unorm:
    case PixelFormat::RG8Uint:
    case PixelFormat::RG8Sint:
    case PixelFormat::RG16Float:
    case PixelFormat::RG32Float:
        return 2;
    default:
        return 4;
    }
}

} // namespace

SimOutcome simulate_rop_pixel(const RopRegisters& r, const SimTarget& target, uint32_t mrt,
                              const SimFragment& fragment, const SimPixel& pixel)
{
    if (mrt >= kMaxColorAttachments)
        throw std::invalid_argument("simulate_rop_pixel: the render target index must be below 8");
    if (!(fragment.position.w > 0.0))
        throw std::invalid_argument("simulate_rop_pixel: clip w must be positive");
    const FormatRow* color_row = nullptr;
    if (target.color_format != PixelFormat::Invalid) {
        color_row = find_format(target.color_format);
        if (!color_row || color_row->format_class == FormatClass::None ||
            color_row->format_class == FormatClass::Uint || color_row->format_class == FormatClass::Sint)
            throw std::invalid_argument("simulate_rop_pixel: the color target is not a float or "
                                        "unorm pixel format");
    }
    const FormatRow* depth_row = nullptr;
    if (target.depth_stencil_format != PixelFormat::Invalid) {
        depth_row = find_format(target.depth_stencil_format);
        if (!depth_row || depth_row->format_class != FormatClass::None)
            throw std::invalid_argument("simulate_rop_pixel: the depth-stencil target is not a "
                                        "depth or stencil pixel format");
    }

    SimOutcome outcome;
    outcome.pixel = pixel;
    const SimPoint& position = fragment.position;
    const double ndc_x = position.x / position.w;
    const double ndc_y = position.y / position.w;
    const double ndc_z = position.z / position.w;
    outcome.window[0] = ndc_x * r.x_scale + r.x_offset;
    outcome.window[1] = ndc_y * r.y_scale + r.y_offset;
    outcome.window[2] = ndc_z * r.z_scale + r.z_offset;
    outcome.in_viewport = inside(r.viewport_scissor, outcome.window[0], outcome.window[1]);
    outcome.in_scissor = inside(r.screen_scissor, outcome.window[0], outcome.window[1]);

    // The near and far planes are the viewport depth range. Clip drops what
    // lies outside, Clamp keeps it; both clamp to the range.
    const double low = std::min<double>(r.z_offset, r.z_offset + r.z_scale);
    const double high = std::max<double>(r.z_offset, r.z_offset + r.z_scale);
    outcome.depth_clipped = (!r.near_clip_disabled && outcome.window[2] < low) ||
                            (!r.far_clip_disabled && outcome.window[2] > high);
    double depth_value = outcome.window[2];
    if (r.z_clamp)
        depth_value = std::clamp(depth_value, double(r.z_clamp_min), double(r.z_clamp_max));

    const uint32_t samples = 1u << uint32_t(r.samples);
    outcome.sample_enabled = fragment.covered && fragment.sample < samples &&
                             ((r.sample_mask >> fragment.sample) & 1u) != 0;

    // Depth: the fragment value in the precision of the attachment, compared
    // against the stored one.
    const bool has_depth = depth_row && depth_row->depth_bits != 0;
    const float fragment_depth = depth_row && depth_row->depth_bits == 16
                                     ? unorm_code(float(depth_value), 65535u)
                                     : float(depth_value);
    outcome.depth_test = true;
    if (r.z_test && has_depth)
        outcome.depth_test = hw_compare(r.z_compare, fragment_depth, pixel.depth);

    // Stencil: the face the fragment belongs to, its reference and its masks.
    const bool front = fragment.front_facing;
    const bool stencil_on = depth_row && depth_row->stencil && (front ? r.stencil : r.stencil_back);
    const HwStencilFace& face = front ? r.stencil_front : r.stencil_back_face;
    const uint8_t reference = front ? r.stencil_reference : r.stencil_back_reference;
    const uint8_t read_mask = front ? r.stencil_mask : r.stencil_back_mask;
    const uint8_t write_mask = front ? r.stencil_write_mask : r.stencil_back_write_mask;
    outcome.stencil_test = true;
    if (stencil_on)
        outcome.stencil_test = hw_compare(face.compare, float(reference & read_mask),
                                          float(pixel.stencil & read_mask));

    const bool reaches = outcome.sample_enabled && outcome.in_viewport && outcome.in_scissor &&
                         !outcome.depth_clipped;
    // A failing stencil test still runs its failure operation.
    if (stencil_on && reaches) {
        const HwStencilOp operation = !outcome.stencil_test ? face.stencil_fail
                                   : !outcome.depth_test   ? face.depth_fail
                                                           : face.depth_pass;
        outcome.pixel.stencil = uint8_t((pixel.stencil & uint8_t(~write_mask)) |
                                        (stencil_operation(operation, pixel.stencil, reference) &
                                         write_mask));
    }

    const bool writes = reaches && outcome.depth_test && outcome.stencil_test;
    if (writes && r.z_write && has_depth) {
        outcome.pixel.depth = fragment_depth;
        outcome.depth_written = true;
    }
    if (writes && color_row) {
        const HwMrt& m = r.mrt[mrt];
        Color source = fragment.source;
        if (r.alpha_to_one)
            source[3] = 1.0f;    // alpha-to-one replaces the source alpha before blending
        const Color& destination = pixel.color;
        Color result = source;
        if (m.color_blend) {
            const Color scale = blend_factor_value(m.rgb_source, source, fragment.source1,
                                                   destination, r.blend_constant);
            const Color factor = blend_factor_value(m.rgb_destination, source, fragment.source1,
                                                    destination, r.blend_constant);
            const bool operands = operand_operation(m.rgb_operation);
            for (uint32_t c = 0; c < 3; ++c)
                result[c] = blend_values(m.rgb_operation, operands ? source[c] * scale[c] : source[c],
                                         operands ? destination[c] * factor[c] : destination[c]);
        }
        if (m.alpha_blend) {
            const float scale = blend_factor_value(m.alpha_source, source, fragment.source1,
                                                   destination, r.blend_constant)[3];
            const float factor = blend_factor_value(m.alpha_destination, source, fragment.source1,
                                                    destination, r.blend_constant)[3];
            const bool operands = operand_operation(m.alpha_operation);
            result[3] = blend_values(m.alpha_operation, operands ? source[3] * scale : source[3],
                                     operands ? destination[3] * factor : destination[3]);
        }
        const uint32_t components = component_count(color_row->format);
        for (uint32_t c = 0; c < components; ++c) {
            if (((m.write_mask >> c) & 1u) == 0)
                continue;
            outcome.pixel.color[c] = store_color(result[c], *color_row, c);
            outcome.color_written = true;
        }
    }
    return outcome;
}

SimTriangle simulate_rop_triangle(const RopRegisters& r, const std::array<SimPoint, 3>& vertices)
{
    double x[3];
    double y[3];
    for (uint32_t i = 0; i < 3; ++i) {
        if (!(vertices[i].w > 0.0))
            throw std::invalid_argument("simulate_rop_triangle: clip w must be positive");
        x[i] = vertices[i].x / vertices[i].w * r.x_scale + r.x_offset;
        y[i] = vertices[i].y / vertices[i].w * r.y_scale + r.y_offset;
    }
    // Positive area is clockwise in the top-left framebuffer, the definition
    // Vulkan and Metal share, so FRONT_CW takes it as the front face.
    double twice_area = 0.0;
    for (uint32_t i = 0; i < 3; ++i)
        twice_area += x[i] * y[(i + 1) % 3] - x[(i + 1) % 3] * y[i];
    SimTriangle triangle;
    triangle.degenerate = twice_area == 0.0;
    triangle.front_facing = r.front_cw ? twice_area > 0.0 : twice_area < 0.0;
    triangle.culled = !triangle.degenerate && (triangle.front_facing ? r.cull_front : r.cull_back);
    return triangle;
}

} // namespace piano::a830::rop
