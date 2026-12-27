/* SPDX-License-Identifier: MIT */
#pragma once

// Standalone Gen8 (Adreno 830) fixed-function raster-operand state builder
// for MTLRenderCommandEncoder: viewport, scissor, rasterizer, depth/stencil
// and per-MRT blending, emitted as PKT4 register writes, with a decoder and a
// reference pixel simulator. Host-only: no IOKit, no Vulkan, no Mesa, no
// Metal framework.
//
// Register addresses and field positions are Mesa a6xx.xml at
// cecc0e96d7193c72356a31abb0cc589e4fc0415e (variants A8XX and A8XX-); enum
// values are adreno_common.xml and a6xx_enums.xml at the same revision. Every
// packet is PKT4 with odd parity, the layout AdrenoPM4Type4 produces. The
// stream carries no framing: the owner's IB supplies thread control, markers
// and waits.
//
// Brief names -> Gen8 registers (Mesa has no GRAS_CL_VPORT_*, no single
// RB_VIEWPORT_ZCLAMP pair, no RB_MRT_BLEND_CONTROL array, no PC_RASTER_CNTL):
//   GRAS_CL_VPORT_*        GRAS_CL_VIEWPORT[0]        0x82d0  XOFFSET..ZSCALE
//   GRAS_CL_VPORT_ZMIN/MAX GRAS_CL_VIEWPORT_ZCLAMP[0] 0x80c0  MIN, MAX
//   RB_VIEWPORT_ZCLAMP_*   RB_VIEWPORT_ZCLAMP_MIN[0]  0x88b0, MAX[0] 0x88c0
//   RB_MRT_CONTROL[n]      RB_MRT[n] + 0              0x8820 + 8n
//   RB_MRT_BLEND_CONTROL   RB_MRT[n] + 1              0x8821 + 8n
//   RB_BLEND_CONSTANT_*    RB_BLEND_CONSTANT_{RED,GREEN,BLUE,ALPHA}_FP32
//   RB_STENCILREF          RB_STENCIL_REF_CNTL       0x8887
//   RB_STENCILMASK         RB_STENCIL_MASK            0x8888
//   RB_STENCILWRMASK       RB_STENCIL_WRITE_MASK      0x8889
//   PC_RASTER_CNTL         PC_DGEN_RAST_CNTL 0x9812 controls degenerate
//                          primitive handling. GRAS_RAST_CNTL, VPC_RAST_CNTL
//                          and VPC_PS_RAST_CNTL carry the draw's polygon mode.
//
// Conventions, each with its pinned source in the .cpp:
//  * Metal clip space has y up and z in [0, 1] and the framebuffer origin is
//    the top-left pixel. The viewport negates the y scale, the form the
//    project's translator already runs on this hardware (metal2vulkan-runtime
//    render_encoder.rs:85-88), so Metal's winding names carry over unchanged.
//  * Depth clip: Clip enables the near and far clip planes of the viewport's
//    depth range, Clamp disables them; both clamp to that range (gen8 always
//    enables the clamp). A reversed range (znear > zfar) is Turnip's: a
//    negative ZSCALE (zfar - znear) and the clamp's ordered pair.
//  * The viewport scissor is the viewport's whole pixels cut to the render
//    area, and the screen scissor is Metal's rectangle cut to those pixels and
//    to that area; an empty cut emits Turnip's empty scissor (1, 1, 0, 0).
//  * Blend state carries the gen8 SP mirrors Turnip emits in tu6_emit_blend
//    (SP_BLEND_CNTL, SP_MRT_BLEND_CNTL, SP_PS_MRT_CNTL and RB_PS_MRT_CNTL). RB_SRGB_CNTL / SP_SRGB_CNTL (one bit
//    per target whose format_info() class is Srgb), the RB_MRT buffer info and
//    the depth buffer info belong to the framebuffer state.
//  * Out of scope and left alone: LRZ, GRAS_SC_CNTL single-prim mode,
//    RB_PS_OUTPUT_CNTL, TPL1 MSAA, tile and bin registers.
//  * The pass emitters that landed beside this module write the window
//    scissor, the window offset, the six MSAA registers and the attachment
//    buffer info (DirectSysmemPass.cpp, DirectGmemPm4.cpp,
//    DirectGraphicsPipeline.cpp). The MSAA values agree with the rasterizer
//    group here; whoever wires the stream together emits them once.
//  * Everything is for viewport 0 and a (0, 0) window offset; the GMEM tile
//    engine re-bases scissor and viewport for its bins.
//  * Points: the rasterizer group writes GRAS_SU_POINT_MINMAX and
//    GRAS_SU_POINT_SIZE, as Turnip's tu6_emit_rast does. Never written, both
//    read zero and every point clamps to size 0 and draws nothing. MIN and
//    the size of a point whose vertex shader exports none are Turnip's
//    (1/16 and 1.0); MAX is kMaxPointSize, the device's maxPointSize, where
//    Turnip clamps to its own pointSizeRange (4092).
//  * Lines: GRAS_SU_CNTL.LINEHALFWIDTH is half the line width in the field's
//    quarters of a pixel (radix 2), as Turnip writes line.width / 2;
//    RECTANGULAR lines then cover each pixel centre within half the width of
//    the line. Metal's lines are one pixel; OpenGL's renderer sets glLineWidth.
//  * Rasterization stream: the rasterizer group writes VPC_RAST_STREAM_CNTL
//    (stream 0, DISCARD clear) on every draw, as Turnip's tu6_emit_rast does
//    for a rasterizing pipeline, so a draw never inherits the value another
//    process or pipeline left in the register.
//  * Logic operation (OpenGL's glLogicOp): it replaces blending on every
//    attachment and has no effect of its own on a float or sRGB one, Turnip's
//    tu6_emit_blend and OpenGL's rule.

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace piano::a830::detail { class PacketWriter; }

namespace piano::a830::rop {

inline constexpr uint32_t kMaxRenderSize = 1u << 14;   // MAX_VIEWPORT_SIZE, Turnip's maxViewportDimensions
inline constexpr uint32_t kMaxColorAttachments = 8;    // MAX_RTS
// The largest point: GRAS_SU_POINT_MINMAX.MAX and the device's maxPointSize.
inline constexpr float kMaxPointSize = 511.0f;
// Metal's line width, the narrowest there is, and the widest: Turnip's line_width_max for the
// A8XX (freedreno_devices.py), the most LINEHALFWIDTH's eight bits hold.
inline constexpr float kLineWidth = 1.0f;
inline constexpr float kMaxLineWidth = 127.5f;

// Metal enumerations. The values are the NS_ENUM values of the SDK headers
// (MTLDepthStencil.h, MTLRenderCommandEncoder.h, MTLRenderPipeline.h,
// MTLPixelFormat.h), so a caller may cast them from the framework's types.
enum class CompareFunction : uint8_t {
    Never = 0, Less = 1, Equal = 2, LessEqual = 3,
    Greater = 4, NotEqual = 5, GreaterEqual = 6, Always = 7
};
enum class StencilOperation : uint8_t {
    Keep = 0, Zero = 1, Replace = 2, IncrementClamp = 3,
    DecrementClamp = 4, Invert = 5, IncrementWrap = 6, DecrementWrap = 7
};
enum class CullMode : uint8_t { None = 0, Front = 1, Back = 2 };
enum class Winding : uint8_t { Clockwise = 0, CounterClockwise = 1 };
enum class TriangleFillMode : uint8_t { Fill = 0, Lines = 1 };
enum class DepthClipMode : uint8_t { Clip = 0, Clamp = 1 };
// Metal 26's Unspecialized values (MTLRenderPipeline.h:47-76) behave as Add,
// as One for a source factor and Zero for a destination factor until the app
// specializes the pipeline.
enum class BlendOperation : uint8_t {
    Add = 0, Subtract = 1, ReverseSubtract = 2, Min = 3, Max = 4, Unspecialized = 5
};
enum class BlendFactor : uint8_t {
    Zero = 0, One = 1, SourceColor = 2, OneMinusSourceColor = 3,
    SourceAlpha = 4, OneMinusSourceAlpha = 5, DestinationColor = 6,
    OneMinusDestinationColor = 7, DestinationAlpha = 8, OneMinusDestinationAlpha = 9,
    SourceAlphaSaturated = 10, BlendColor = 11, OneMinusBlendColor = 12,
    BlendAlpha = 13, OneMinusBlendAlpha = 14, Source1Color = 15,
    OneMinusSource1Color = 16, Source1Alpha = 17, OneMinusSource1Alpha = 18,
    Unspecialized = 19
};
// OpenGL's logic operation, for a pipeline of Apple's OpenGL renderer: MTLLogicOperation (the renderer's
// descriptor property logicOperation) plus one, so that zero is a pipeline without one.
enum class LogicOperation : uint8_t {
    Disabled = 0, Clear, Set, Copy, CopyInverted, Noop, Invert, And, Nand, Or, Nor, Xor, Equivalence,
    AndReverse, AndInverted, OrReverse, OrInverted
};
// 1, 2, 4 and 8 samples: MTLSampleCount values.
enum class SampleCount : uint8_t { Count1 = 1, Count2 = 2, Count4 = 4, Count8 = 8 };
enum class PixelFormat : uint16_t {
    Invalid = 0,
    // Preserve the original closed ROP enum's reserved IDs, including 1
    // and 40. The Metal C boundary translates those to extension values.
#define DIRECT_FORMAT(...)
#define DIRECT_COLOR(name, metal, id, ...) metal = (id == 1 || id == 40 ? 0x8000 | id : id),
#include "../tex/DirectFormats.inc"
#undef DIRECT_FORMAT
    Depth16Unorm = 250, Depth32Float = 252, Stencil8 = 253,
    Depth24Unorm_Stencil8 = 255, Depth32Float_Stencil8 = 260
};

constexpr PixelFormat from_metal(uint32_t metal)
{
    if (metal == 1) return PixelFormat::A8Unorm;
    if (metal == 40) return PixelFormat::B5G6R5Unorm;
    return PixelFormat(metal);
}

constexpr uint32_t to_metal(PixelFormat format)
{
    return uint32_t(format) & 0x7fff;
}

enum class FormatClass : uint8_t { None = 0, Unorm, Srgb, Float, Uint, Sint, Snorm };

// What the device answers about blending: Turnip answers independentBlend true
// for the A830 (tu_device.cc). Dual-source blending is always there.
struct DeviceCaps {
    bool independent_blend = true;
};

// MTLViewport. Pixels, top-left origin; width and height are never negative.
struct Viewport {
    double origin_x = 0.0;
    double origin_y = 0.0;
    double width = 1.0;
    double height = 1.0;
    double znear = 0.0;
    double zfar = 1.0;
};

// MTLScissorRect (NSInteger fields, so negative values are representable and
// a negative size is refused).
struct ScissorRect {
    int32_t x = 0;
    int32_t y = 0;
    int32_t width = 1;
    int32_t height = 1;
};

// MTLStencilDescriptor. Masks are 8 bits: every Metal depth-stencil pixel
// format stores an 8-bit stencil.
struct StencilDescriptor {
    CompareFunction stencil_compare = CompareFunction::Always;
    StencilOperation stencil_failure_operation = StencilOperation::Keep;
    StencilOperation depth_failure_operation = StencilOperation::Keep;
    StencilOperation depth_stencil_pass_operation = StencilOperation::Keep;
    uint8_t read_mask = 0xff;
    uint8_t write_mask = 0xff;
};

// MTLDepthStencilState. A face without a descriptor gets no stencil test; its
// register fields become a test that always passes and never writes.
struct DepthStencilState {
    bool depth_write_enabled = true;                  // isDepthWriteEnabled
    CompareFunction depth_compare_function = CompareFunction::Always;
    bool has_front_face_stencil = false;
    bool has_back_face_stencil = false;
    StencilDescriptor front_face_stencil;
    StencilDescriptor back_face_stencil;
};

// MTLRenderPipelineColorAttachmentDescriptor, with Metal's defaults.
struct BlendAttachment {
    bool blending_enabled = false;
    BlendOperation rgb_blend_operation = BlendOperation::Add;
    BlendOperation alpha_blend_operation = BlendOperation::Add;
    BlendFactor source_rgb_blend_factor = BlendFactor::SourceAlpha;
    BlendFactor destination_rgb_blend_factor = BlendFactor::OneMinusSourceAlpha;
    BlendFactor source_alpha_blend_factor = BlendFactor::One;
    BlendFactor destination_alpha_blend_factor = BlendFactor::Zero;
    uint8_t write_mask = 0xf;                         // MTLColorWriteMask bits
};

// The blend reads the fragment function's [[color(0), index(1)]]: it is enabled
// and one of its four factors is a Source1 one.
bool reads_second_source(const BlendAttachment& attachment);

// The operation's result depends on what the attachment holds (Turnip's tu_logic_op_reads_dst).
bool reads_destination(LogicOperation operation);

// Whether the blend of colours inside a range that holds 0 and of alphas in [0, 1] cannot leave it: the blender
// clamps nothing on a float attachment, Apple's GPUs clamp every blend of an extended-range one. False too for a
// colour that depends on the destination, if the attachment may hold (clamp_destination) or a factor may be
// (BlendColor) a value outside the range.
bool blend_stays_in_range(const BlendAttachment& attachment, bool clamp_destination);

// MTLRenderPipelineDescriptor blend state plus setBlendColor: and the sample
// mask the pipeline carries (all samples enabled by default).
struct BlendState {
    std::array<BlendAttachment, kMaxColorAttachments> attachments;
    bool alpha_to_coverage = false;
    bool alpha_to_one = false;
    std::array<float, 4> blend_color = {0.0f, 0.0f, 0.0f, 0.0f};
    uint16_t sample_mask = 0xffff;
    LogicOperation logic_operation = LogicOperation::Disabled;
};

// What the fragment stage does. The defaults are the worst case and select
// the late depth plane; the pipeline builder clears what its shader cannot do.
struct ShaderHazards {
    bool kills_fragments = true;        // discard, a sample-mask write, alpha-to-coverage
    bool writes_depth = true;           // [[depth(any)]] or [[depth(greater)]]
    bool per_sample_shading = true;
    bool reads_depth_stencil = true;    // the attachment it writes is also its input
    bool disable_fs = false;            // fragment stage bypassed (tu_cmd_buffer.cc:8172)
};

// The selection Turnip's tu6_build_depth_plane_z_mode makes, minus what Metal
// has no counterpart for (LRZ, occlusion queries). ForceEarlyZ is the fragment
// function's [[early_fragment_tests]], which wins over every other rule;
// ForceLateZ is Turnip's force_late_z (a memory write, a depth or stencil export).
enum class DepthPlaneMode : uint8_t { Auto = 0, ForceEarlyZ, ForceLateZ };

struct RasterizerState {
    CullMode cull_mode = CullMode::None;
    Winding front_face_winding = Winding::Clockwise;
    TriangleFillMode triangle_fill_mode = TriangleFillMode::Fill;
    DepthClipMode depth_clip_mode = DepthClipMode::Clip;
    // The pipeline's clip space for z. Metal's is [0, w]. A vertex function from Apple's OpenGL renderer
    // (GLSL) writes GL's raw z, whose space is [-w, w]: the renderer's viewport is (n + f) / 2 .. f, so
    // window depth = znear + z * (zfar - znear) spans n .. f, and an Apple GPU clips such a pipeline at
    // z = -w (Turnip's depth_clip_negative_one_to_one; freedreno's !clip_halfz).
    bool negative_one_to_one = false;
    SampleCount sample_count = SampleCount::Count1;
    // Metal biases triangle primitives alone, and the encoder enables the bias
    // when the constant or the slope scale is nonzero.
    bool depth_bias_enabled = false;
    float depth_bias = 0.0f;
    float slope_scale = 0.0f;
    float clamp = 0.0f;
    float line_width = kLineWidth;    // cut to kLineWidth .. kMaxLineWidth
    DepthPlaneMode depth_plane = DepthPlaneMode::Auto;
};

// One validated encoder state. Every field is checked before anything is
// emitted; a refused call throws std::invalid_argument and emits nothing.
struct RopState {
    DeviceCaps caps;
    uint32_t framebuffer_width = 1;                  // render area, <= 16384
    uint32_t framebuffer_height = 1;
    Viewport viewport;
    ScissorRect scissor;
    RasterizerState rasterizer;
    ShaderHazards shader;
    PixelFormat depth_stencil_format = PixelFormat::Invalid;   // Invalid: none
    // Formats of the first color_attachment_count attachments; the rest stay Invalid.
    std::array<PixelFormat, kMaxColorAttachments> color_formats = {
        PixelFormat::Invalid, PixelFormat::Invalid, PixelFormat::Invalid, PixelFormat::Invalid,
        PixelFormat::Invalid, PixelFormat::Invalid, PixelFormat::Invalid, PixelFormat::Invalid};
    uint32_t color_attachment_count = 0;
    DepthStencilState depth_stencil;
    // setStencilReferenceValues:backStencilReferenceValue: (dynamic, 8 bits).
    uint8_t stencil_reference = 0;
    uint8_t back_stencil_reference = 0;
    BlendState blend;
};

struct FormatInfo {
    uint32_t adreno_format = 0;      // FMT6_* for color, DEPTH6_* for depth
    uint32_t color_swap = 0;          // a3xx_color_swap, color formats only
    uint32_t bytes_per_pixel = 0;     // color formats only
    FormatClass format_class = FormatClass::None;
    bool blendable = false;
    bool has_depth = false;
    bool has_stencil = false;
    uint8_t depth_bits = 0;           // 16 (unorm) or 32 (float)
};

// Throws std::invalid_argument for a format that cannot be a color, depth or
// stencil attachment.
FormatInfo format_info(PixelFormat format);
const char* format_name(PixelFormat format);

enum RopGroup : uint32_t {
    kRopRasterizer = 1u << 0,     // GRAS_SU_CNTL, GRAS_CL_CNTL, polygon mode, bias, MSAA, point size, stream
    kRopViewport = 1u << 1,       // GRAS_CL_VIEWPORT, viewport scissor, z clamps, guardband
    kRopScissor = 1u << 2,        // GRAS_SC_SCREEN_SCISSOR
    kRopDepthStencil = 1u << 3,   // RB_DEPTH_CNTL, RB_STENCIL_CNTL, masks, depth plane
    kRopStencilReference = 1u << 4,   // RB_STENCIL_REF_CNTL
    kRopBlend = 1u << 5,          // RB_BLEND_CNTL with the sample mask, RB_MRT, SP mirrors
    kRopBlendColor = 1u << 6,     // RB_BLEND_CONSTANT_*_FP32
    kRopAllGroups = 0x7fu,
    // The groups a stream copies finished (render::DrawStream); the others change from draw to draw.
    kRopFixedGroups = kRopRasterizer | kRopDepthStencil | kRopBlend
};

// Checks the whole state; throws std::invalid_argument naming the first rule
// it breaks.
void validate_rop_state(const RopState& state);

// Encodes the requested groups in RopGroup order as PKT4 register writes. Checks what those groups read:
// throws as validate_rop_state does, before it writes anything.
void emit_rop_state(detail::PacketWriter out, const RopState& state, uint32_t groups);
// Every field equal, floating-point ones bit for bit (-0.0 is not 0.0), that kRopFixedGroups or the other
// groups read: two such states encode the same words for those groups. Every field is in one of the two.
bool same_fixed_state(const RopState& a, const RopState& b);
bool same_draw_state(const RopState& a, const RopState& b);
std::vector<uint32_t> emit_rop_state(const RopState& state, uint32_t groups = kRopAllGroups);

// Hardware enumerations: adreno_common.xml and a6xx_enums.xml values. The
// simulator reads these, so a wrong Metal -> hardware table in the encoder
// shows up as a wrong pixel, not as a shared misunderstanding.
enum class HwCompare : uint8_t {
    Never = 0, Less = 1, Equal = 2, LessEqual = 3,
    Greater = 4, NotEqual = 5, GreaterEqual = 6, Always = 7
};
enum class HwStencilOp : uint8_t {
    Keep = 0, Zero = 1, Replace = 2, IncrementClamp = 3,
    DecrementClamp = 4, Invert = 5, IncrementWrap = 6, DecrementWrap = 7
};
enum class HwBlendOp : uint8_t { DstPlusSrc = 0, SrcMinusDst = 1, DstMinusSrc = 2, Min = 3, Max = 4 };
enum class HwBlendFactor : uint8_t {
    Zero = 0, One = 1, SrcColor = 4, OneMinusSrcColor = 5, SrcAlpha = 6, OneMinusSrcAlpha = 7,
    DstColor = 8, OneMinusDstColor = 9, DstAlpha = 10, OneMinusDstAlpha = 11,
    ConstantColor = 12, OneMinusConstantColor = 13, ConstantAlpha = 14,
    OneMinusConstantAlpha = 15, SrcAlphaSaturate = 16, Src1Color = 20,
    OneMinusSrc1Color = 21, Src1Alpha = 22, OneMinusSrc1Alpha = 23
};
// a3xx_rop_code: bit (source << 1 | destination) is the result for those two bits.
enum class HwRop : uint8_t {
    Clear = 0, Nor = 1, AndInverted = 2, CopyInverted = 3, AndReverse = 4, Invert = 5, Xor = 6, Nand = 7,
    And = 8, Equiv = 9, Noop = 10, OrInverted = 11, Copy = 12, OrReverse = 13, Or = 14, Set = 15
};
enum class HwSamples : uint8_t { One = 0, Two = 1, Four = 2, Eight = 3 };
enum class HwPolygonMode : uint8_t { Points = 1, Lines = 2, Triangles = 3 };
enum class HwDepthMode : uint8_t { EarlyZ = 0, LateZ = 1, EarlyZLateZ = 2 };

// The register image of one state: what the decoder reads out of a stream.
// A field the stream never wrote reads as zero / false.
struct HwStencilFace {
    HwCompare compare = HwCompare::Never;
    HwStencilOp stencil_fail = HwStencilOp::Keep;
    HwStencilOp depth_fail = HwStencilOp::Keep;
    HwStencilOp depth_pass = HwStencilOp::Keep;
};
struct HwMrt {
    bool color_blend = false;
    bool alpha_blend = false;
    uint8_t write_mask = 0;         // bit 0 red, 1 green, 2 blue, 3 alpha
    HwBlendFactor rgb_source = HwBlendFactor::Zero;
    HwBlendFactor rgb_destination = HwBlendFactor::Zero;
    HwBlendOp rgb_operation = HwBlendOp::DstPlusSrc;
    HwBlendFactor alpha_source = HwBlendFactor::Zero;
    HwBlendFactor alpha_destination = HwBlendFactor::Zero;
    HwBlendOp alpha_operation = HwBlendOp::DstPlusSrc;
    bool logic = false;             // ROP_ENABLE
    HwRop rop = HwRop::Clear;
};
struct HwScissor {
    uint16_t left = 0, top = 0, right = 0, bottom = 0;   // inclusive; left > right is empty
};
struct RopRegisters {
    // GRAS_SU_CNTL, GRAS_CL_CNTL, polygon mode, GRAS_SU_POLY_OFFSET_*, MSAA
    bool cull_front = false;
    bool cull_back = false;
    bool front_cw = false;
    float line_half_width = 0.0f;          // GRAS_SU_CNTL.LINEHALFWIDTH, in pixels
    bool poly_offset = false;
    bool near_clip_disabled = false;
    bool far_clip_disabled = false;
    bool z_clamp = false;
    bool zero_gb_scale_z = false;   // near plane at z = 0 (Metal); clear: z = -w (OpenGL)
    HwPolygonMode polygon_mode = HwPolygonMode::Points;
    float offset_scale = 0.0f;
    float offset_offset = 0.0f;
    float offset_clamp = 0.0f;
    HwSamples samples = HwSamples::One;
    // GRAS_SU_POINT_MINMAX and GRAS_SU_POINT_SIZE, in pixels
    float point_size_min = 0.0f;
    float point_size_max = 0.0f;
    float point_size = 0.0f;
    // GRAS_CL_VIEWPORT[0], GRAS_CL_VIEWPORT_ZCLAMP[0], RB_VIEWPORT_ZCLAMP_[MIN,MAX][0]
    float x_offset = 0.0f;
    float x_scale = 0.0f;
    float y_offset = 0.0f;
    float y_scale = 0.0f;
    float z_offset = 0.0f;
    float z_scale = 0.0f;
    float z_clamp_min = 0.0f;
    float z_clamp_max = 0.0f;
    // GRAS_SC_VIEWPORT_SCISSOR[0] and GRAS_SC_SCREEN_SCISSOR[0]
    HwScissor viewport_scissor;
    HwScissor screen_scissor;
    // RB_DEPTH_CNTL, GRAS_SU_DEPTH_CNTL, the depth plane registers
    bool z_test = false;
    bool z_write = false;
    HwCompare z_compare = HwCompare::Never;
    bool z_read = false;
    HwDepthMode depth_mode = HwDepthMode::EarlyZ;
    // RB_STENCIL_CNTL, RB_STENCIL_MASK, RB_STENCIL_WRITE_MASK, RB_STENCIL_REF_CNTL
    bool stencil = false;
    bool stencil_back = false;
    bool stencil_read = false;
    HwStencilFace stencil_front;
    HwStencilFace stencil_back_face;
    uint8_t stencil_reference = 0;
    uint8_t stencil_back_reference = 0;
    uint8_t stencil_mask = 0;
    uint8_t stencil_back_mask = 0;
    uint8_t stencil_write_mask = 0;
    uint8_t stencil_back_write_mask = 0;
    // RB_BLEND_CNTL, RB_MRT, RB_BLEND_CONSTANT_*_FP32, the MRT count
    std::array<HwMrt, kMaxColorAttachments> mrt;
    uint8_t blend_reads_dest = 0;
    bool independent_blend = false;
    bool dual_color_in = false;
    bool alpha_to_coverage = false;
    bool alpha_to_one = false;
    uint16_t sample_mask = 0;
    uint32_t mrt_count = 0;
    std::array<float, 4> blend_constant = {0.0f, 0.0f, 0.0f, 0.0f};
};

// Structural decode of one emitted stream into a register image: PKT4
// parity, the ROP register whitelist, the bits each register may carry, enum
// codes and the cross-register rules (mirrors agree, z clamps ordered, dual
// source factors only under DUAL_COLOR_IN_ENABLE, ...). On failure returns
// false, clears the image and sets *error.
bool decode_rop_stream(std::span<const uint32_t> words, RopRegisters& registers,
                       std::string* error = nullptr);

// Full check of one stream: decode, then equality with the canonical encoding
// of exactly these groups of the state.
bool validate_rop_stream(std::span<const uint32_t> words, const RopState& state,
                         uint32_t groups = kRopAllGroups, std::string* error = nullptr);

// ---- Reference pixel simulator -------------------------------------------
// Metal pipeline math on the decoded register image. One call is one sample of
// one surviving fragment against one pixel; it throws std::invalid_argument
// for a clip w <= 0, an mrt >= 8, or a target format that is no attachment.

struct SimPoint {
    double x = 0.0;
    double y = 0.0;
    double z = 0.0;
    double w = 1.0;
};

struct SimFragment {
    SimPoint position;                // clip-space position of this sample
    uint32_t sample = 0;
    bool covered = true;              // rasterization and alpha-to-coverage admit the sample
    bool front_facing = true;
    std::array<float, 4> source = {0.0f, 0.0f, 0.0f, 0.0f};    // fragment output 0
    std::array<float, 4> source1 = {0.0f, 0.0f, 0.0f, 0.0f};   // fragment output 1
};

// The stored pixel as linear floats; unorm and half values are the exact
// stored codes. Integer color targets are not simulated.
struct SimPixel {
    float depth = 1.0f;
    uint8_t stencil = 0;
    std::array<float, 4> color = {0.0f, 0.0f, 0.0f, 0.0f};
};

struct SimTarget {
    PixelFormat color_format = PixelFormat::Invalid;                // of render target `mrt`
    PixelFormat depth_stencil_format = PixelFormat::Invalid;
};

struct SimOutcome {
    double window[3] = {0.0, 0.0, 0.0};   // viewport transform, before the depth clamp
    bool in_viewport = false;
    bool in_scissor = false;
    bool depth_clipped = false;
    bool sample_enabled = false;
    bool depth_test = false;               // the depth test result (true when off)
    bool stencil_test = false;
    bool depth_written = false;
    bool color_written = false;
    SimPixel pixel;                        // the pixel afterwards
};

SimOutcome simulate_rop_pixel(const RopRegisters& registers, const SimTarget& target,
                              uint32_t mrt, const SimFragment& fragment, const SimPixel& pixel);

struct SimTriangle {
    bool degenerate = false;               // zero area: nothing rasterizes
    bool culled = false;                   // the winding rule and cull mode drop it
    bool front_facing = false;
};

// Viewport-transforms the three vertices and applies the winding rule.
SimTriangle simulate_rop_triangle(const RopRegisters& registers,
                                  const std::array<SimPoint, 3>& vertices);

// One point primitive: its size is the vertex shader's exported size, or
// GRAS_SU_POINT_SIZE when the shader exports none, clamped to
// GRAS_SU_POINT_MINMAX. The square of that side centred on the viewport
// transform of the vertex covers each pixel whose centre lies in
// [centre - size / 2, centre + size / 2) on both axes; both scissors cut it.
struct SimPointCoverage {
    double size = 0.0;                     // after the clamp
    HwScissor pixels{1, 1, 0, 0};          // inclusive; left > right when nothing is covered
    uint64_t count() const
    {
        return pixels.left > pixels.right || pixels.top > pixels.bottom ? 0 :
            uint64_t(pixels.right - pixels.left + 1) * uint64_t(pixels.bottom - pixels.top + 1);
    }
};

// `exported_size` < 0 stands for a vertex shader without a point size output.
SimPointCoverage simulate_rop_point(const RopRegisters& registers, const SimPoint& vertex,
                                    float exported_size);

// One rectangular line (LINE_MODE RECTANGULAR) from clip-space a to b: the
// rectangle of the segment's length and twice GRAS_SU_CNTL.LINEHALFWIDTH across
// it, after the viewport transform. Pixel (x, y) is covered when its centre lies
// inside (ties count on the side of a and outside across the line) and inside
// both scissors.
bool simulate_rop_line_covers(const RopRegisters& registers, const SimPoint& a, const SimPoint& b,
                              uint32_t x, uint32_t y);

} // namespace piano::a830::rop
