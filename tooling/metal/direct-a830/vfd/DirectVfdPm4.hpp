/* SPDX-License-Identifier: MIT */
#pragma once

// Standalone Gen8 (Adreno 830) vertex fetch, primitive and draw PM4 builder
// for MTLVertexDescriptor and MTLRenderCommandEncoder draws. Host-only: no
// IOKit, no Vulkan, no Mesa.
//
// Register and packet numbers are the Mesa values at cecc0e96
// (a6xx.xml, adreno_pm4.xml, fd6_format_table.c, tu_pipeline.cc
// tu6_emit_vertex_input, tu_shader.cc tu6_emit_vfd_dest, tu_cmd_buffer.cc
// tu_CmdDraw / tu_CmdDrawIndexed):
//   VFD_CNTL_0..6          0xa000  FETCH_CNT [5:0], DECODE_CNT [13:8];
//                                  REGID4VTX [7:0], REGID4INST [15:8]
//   VFD_MODE_CNTL          0xa009  VERTEX bit 0, INSTANCE bit 1
//   VFD_INDEX_OFFSET       0xa00e  VFD_INSTANCE_START_OFFSET 0xa00f
//   VFD_VERTEX_BUFFER[i]   0xa010 + 4*i: BASE (qword), SIZE, STRIDE [11:0]
//   VFD_FETCH_INSTR[i]     0xa090 + 2*i: INSTR, STEP_RATE
//     INSTR: IDX [4:0], OFFSET [16:5] (bytes), INSTANCED bit 17,
//            FORMAT [27:20], SWAP [29:28], UNK30 bit 30, FLOAT bit 31
//   VFD_DEST_CNTL[i]       0xa0d0 + i: WRITEMASK [3:0], REGID [11:4]
//   PC_VS_INPUT_CNTL       0x9b0c  INSTR_CNT [5:0], SIDEBAND_CNT [8:6]
//   PC_CNTL 0x9b01, VPC_PC_CNTL 0x930f (same dword), PC_RESTART_INDEX 0x9b15
//   CP_DRAW_INDX_OFFSET 0x38, CP_DRAW_INDIRECT 0x28, CP_DRAW_INDX_INDIRECT
//   0x29, CP_DRAW_INDIRECT_MULTI 0x2a, CP_LOAD_STATE6_GEOM 0x32,
//   CP_WAIT_FOR_IDLE 0x26, CP_WAIT_FOR_ME 0x13
// The newer spellings VFD_FETCH_BASE / VFD_FETCH_SIZE / VFD_BINDING_STRIDE are
// the three fields of VFD_VERTEX_BUFFER[i]; VFD_BINDING_CNTL is the
// INSTANCED bit with VFD_FETCH_INSTR[i].STEP_RATE; VFD_DECODE is
// VFD_FETCH_INSTR[i].INSTR and VFD_CONTROL_1 is VFD_CNTL_1. No separate
// register of those names exists at cecc0e96.
//
// Every stream is self-contained state followed by draws. It does not write
// VFD_RENDER_MODE, thread control, markers or visibility: the pass framing
// and the tile engine own those.
//
// Nothing is encoded before the whole state is proved: IOVAs are non-zero and
// below 2^48, and index buffers are aligned to their index size. Draws with
// CPU-known bounds prove their vertex fetches. Metal draws with GPU-read
// indices or indirect arguments use MAX_INDICES and VFD_FETCH_SIZE at execution.

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace piano::a830::detail { class PacketWriter; }

namespace piano::a830::vfd {

inline constexpr uint32_t kMaxBindings = 31;
inline constexpr uint32_t kMaxAttributes = 31;
inline constexpr uint32_t kFetchSlots = 32;             // hardware array length
inline constexpr uint32_t kMaxStride = 4095;            // STRIDE [11:0]
inline constexpr uint32_t kMaxAttributeOffset = 4095;   // OFFSET [16:5], bytes
inline constexpr uint32_t kInvalidRegid = 0xf8;         // regid(63, 0) in 8 bits
inline constexpr uint32_t kRegisters = 256;             // the a3xx_regid space
inline constexpr uint32_t kMaxBaseParamsOffset = 0x3fff;  // CP_LOAD_STATE6 DST_OFF
inline constexpr uint64_t kIovaLimit = UINT64_C(1) << 48;
inline constexpr uint32_t kUnwrittenRegister = 0xc0ffee00u;

inline constexpr uint32_t kOpcodeWaitForIdle = 0x26;
inline constexpr uint32_t kOpcodeWaitForMe = 0x13;
inline constexpr uint32_t kOpcodeLoadState6Geom = 0x32;
inline constexpr uint32_t kOpcodeSetSubdrawSize = 0x35;
inline constexpr uint32_t kOpcodeDrawIndxOffset = 0x38;
inline constexpr uint32_t kOpcodeDrawIndirect = 0x28;
inline constexpr uint32_t kOpcodeDrawIndxIndirect = 0x29;
inline constexpr uint32_t kOpcodeDrawIndirectMulti = 0x2a;

inline constexpr uint32_t kRegVfdCntl = 0xa000;               // .. 0xa006
inline constexpr uint32_t kRegVfdModeCntl = 0xa009;
inline constexpr uint32_t kRegVfdIndexOffset = 0xa00e;        // and instance start
inline constexpr uint32_t kRegVfdVertexBuffer = 0xa010;       // BASE, SIZE, STRIDE
inline constexpr uint32_t kRegVfdDecode = 0xa090;             // INSTR, STEP_RATE
inline constexpr uint32_t kRegVfdDestCntl = 0xa0d0;
inline constexpr uint32_t kRegPcCntl = 0x9b01;
inline constexpr uint32_t kRegPcVsInputCntl = 0x9b0c;
inline constexpr uint32_t kRegPcRestartIndex = 0x9b15;
inline constexpr uint32_t kRegVpcPcCntl = 0x930f;

// Gen8 PKT7 / PKT4 headers with odd parity, the layout the AdrenoPM4 kit
// decodes. The caller keeps opcode <= 127, payload <= 0x3fff and register
// <= 0x3ffff with 1..127 values.
uint32_t pkt7_header(uint32_t opcode, uint32_t payload_words);
uint32_t pkt4_header(uint32_t reg, uint32_t payload_words);

// MTLVertexFormat: every enumerator keeps the Metal raw value (the 27.2 SDK's
// MTLVertexDescriptor.h), so the Metal descriptor maps by cast.
enum class VertexFormat : uint8_t {
    kInvalid = 0,
    UChar2 = 1, UChar3 = 2, UChar4 = 3,
    Char2 = 4, Char3 = 5, Char4 = 6,
    UChar2Normalized = 7, UChar3Normalized = 8, UChar4Normalized = 9,
    Char2Normalized = 10, Char3Normalized = 11, Char4Normalized = 12,
    UShort2 = 13, UShort3 = 14, UShort4 = 15,
    Short2 = 16, Short3 = 17, Short4 = 18,
    UShort2Normalized = 19, UShort3Normalized = 20, UShort4Normalized = 21,
    Short2Normalized = 22, Short3Normalized = 23, Short4Normalized = 24,
    Half2 = 25, Half3 = 26, Half4 = 27,
    Float = 28, Float2 = 29, Float3 = 30, Float4 = 31,
    Int = 32, Int2 = 33, Int3 = 34, Int4 = 35,
    UInt = 36, UInt2 = 37, UInt3 = 38, UInt4 = 39,
    Int1010102Normalized = 40, UInt1010102Normalized = 41,
    UChar4NormalizedBgra = 42,
    UChar = 45, Char = 46, UCharNormalized = 47, CharNormalized = 48,
    UShort = 49, Short = 50, UShortNormalized = 51, ShortNormalized = 52,
    Half = 53,
    // FloatRG11B10 fetches as FMT6_11_11_10_FLOAT (fd6_format_table.c VTC row). FloatRGB9E5 fetches as
    // FMT6_9_9_9_E5_FLOAT (0x35, a6xx_format in adreno_pm4/a6xx.xml); Mesa's row is _TC (no vertex column, Turnip
    // never offers it as a vertex format), so the VFD's decode of 0x35 is a tablet check (conformance M06, G025).
    FloatRG11B10 = 54, FloatRGB9E5 = 55,
};
inline constexpr uint32_t kVertexFormatCount = 56;

enum class FormatKind : uint8_t {
    Float, Half, UInt, SInt, Unorm, Snorm, PackedUnorm1010102, PackedSnorm1010102, PackedFloat111110,
    PackedFloat999E5
};

struct FormatInfo {
    uint32_t hw_format = 0xff;   // a6xx_format, 0xff = none
    uint32_t swap = 0;           // a3xx_color_swap: WZYX 0, WXYZ 1
    uint32_t components = 0;     // 1..4
    uint32_t bytes = 0;          // bytes per component (the packed formats: of the 32-bit word)
    uint32_t size = 0;           // bytes of one fetch: components * bytes, 4 for the packed formats
    FormatKind kind = FormatKind::Float;
    bool is_int = false;         // pure integer: FLOAT bit clear, raw integers
};

FormatInfo format_info(VertexFormat format) noexcept;
bool vertex_format_supported(VertexFormat format) noexcept;
const char* format_name(VertexFormat format) noexcept;
// Every supported format, in Metal raw-value order.
std::span<const VertexFormat> supported_vertex_formats() noexcept;

// MTLVertexStepFunction raw values.
enum class StepFunction : uint8_t { Constant = 0, PerVertex = 1, PerInstance = 2 };

struct VertexBuffer {
    bool bound = false;
    uint64_t iova = 0;
    uint64_t byte_size = 0;
    uint32_t stride = 0;
    StepFunction step_function = StepFunction::PerVertex;
    uint32_t step_rate = 1;      // PerInstance divisor, 1..2^32-1
};

struct VertexAttribute {
    bool enabled = false;
    VertexFormat format = VertexFormat::kInvalid;
    uint32_t offset = 0;
    uint32_t buffer_index = 0;
    uint32_t shader_regid = kInvalidRegid;   // a3xx_regid: register * 8 + component; .x of one
    uint8_t used_mask = 0;                   // components the shader reads; 0 = all
};

// vertex_id and instance_id are the VFD sideband registers. base_vertex and
// base_instance have no fetch register: they are the VS driver parameters
// {0, base_vertex, base_instance, 0} (ir3 IR3_DP_VS) loaded to the VS
// constant RAM before each direct draw that needs them.
struct SystemValues {
    bool vertex_id = false;
    uint32_t vertex_id_regid = kInvalidRegid;
    bool instance_id = false;
    uint32_t instance_id_regid = kInvalidRegid;
    bool base_vertex = false;
    bool base_instance = false;
    uint32_t base_params_offset = 0;         // VS const RAM, in vec4 units
};

// A GPU range the builder proves: inside one buffer, below 2^48.
struct GpuRange {
    uint64_t iova = 0;
    uint64_t byte_size = 0;
};

// The two patch types draw patches of one control point (Metal's drawPatches:, whose control points
// the shaders fetch): vertex_count is the patch count and base_vertex the first patch.
enum class PrimitiveType : uint8_t { Point, Line, LineStrip, Triangle, TriangleStrip, TrianglePatch, QuadPatch };
constexpr bool is_patch(PrimitiveType type) noexcept
{
    return type == PrimitiveType::TrianglePatch || type == PrimitiveType::QuadPatch;
}
enum class IndexType : uint8_t { None, UInt16, UInt32 };

struct Draw {
    bool indirect = false;
    PrimitiveType primitive = PrimitiveType::Triangle;
    IndexType index_type = IndexType::None;
    // Direct draw: the vertex count, or the index count when indexed. An indirect draw's counts are
    // the CP's to read from its arguments; VFD_VERTEX_BUFFER_SIZE bounds every fetch (check_draw).
    uint32_t vertex_count = 0;
    uint32_t instance_count = 0;             // direct only
    uint32_t base_vertex = 0;                // direct only
    uint32_t base_instance = 0;              // direct only
    uint32_t first_index = 0;                // direct indexed draw only
    uint32_t args_offset = 0;                // indirect: byte offset of the arguments
    bool indirect_multi = false;            // single full Metal record, including baseInstance
    bool runtime_index_bounds = false;      // direct draw with GPU-read index values
    // Patch draws: the patches the CP hands the tessellator at once (CP_SET_SUBDRAW_SIZE), which
    // the shared factor and parameter buffer must hold. Not zero.
    uint32_t subdraw_size = 0;
};

struct VertexState {
    std::array<VertexBuffer, kMaxBindings> buffers{};
    std::array<VertexAttribute, kMaxAttributes> attributes{};
    SystemValues system_values{};
    bool primitive_restart = true;           // indexed draws restart on the largest index
    bool provoking_vertex_last = true;       // Metal: the last vertex of a primitive
    GpuRange index_buffer{};                 // indexed draws
    GpuRange indirect_args{};                // indirect draws: {count, instances, first[s]}
    std::vector<Draw> draws{};
};

uint32_t index_size(IndexType type) noexcept;
uint32_t restart_index(IndexType type) noexcept;

// True when the range is non-empty, aligned, below 2^48 and ends below it.
bool valid_gpu_range(uint64_t iova, uint64_t byte_size, uint32_t alignment) noexcept;

// The register image of one stream, as the packets leave it.
struct VfdRegisters {
    uint32_t cntl[7] = {};                   // VFD_CNTL_0..6
    uint32_t pc_vs_input_cntl = 0;
    uint32_t mode_cntl = 0;
    uint32_t index_offset = 0;
    uint32_t instance_start_offset = 0;
    uint32_t pc_cntl = 0;
    uint32_t vpc_pc_cntl = 0;
    uint32_t restart_index = 0;
    struct Binding {
        uint64_t base = 0;
        uint32_t size = 0;
        uint32_t stride = 0;
    } binding[kFetchSlots] = {};
    struct Decode {
        uint32_t instr = 0;
        uint32_t step_rate = 0;
        uint32_t dest = 0;
    } decode[kFetchSlots] = {};
};

struct VfdDraw {
    uint32_t opcode = 0;
    uint32_t word = 0;                       // header word in the stream
    bool indexed = false;
    bool indirect = false;
    uint32_t index_bytes = 0;                // 2 or 4 when indexed
    uint32_t initiator = 0;
    uint32_t instances = 0;                  // direct draws
    uint32_t count = 0;                      // direct draws
    uint32_t first_index = 0;                // direct indexed draws
    uint32_t max_indices = 0;                // indexed draws
    uint64_t index_address = 0;              // indexed draws: the index buffer
    uint64_t args_address = 0;               // indirect draws: the arguments
    uint32_t subdraw_size = 0;               // patch draws: CP_SET_SUBDRAW_SIZE
    bool base_params = false;                // a CP_LOAD_STATE6_GEOM precedes the draw
    uint32_t base_vertex = 0;
    uint32_t base_instance = 0;
    VfdRegisters regs{};                     // the registers as this draw executes
};

struct VfdStream {
    VfdRegisters final{};                    // after the last packet
    std::vector<VfdDraw> draws;
};

// The composed graphics shader uses component register IDs. The source
// layout is still validated under the standalone VFD register convention.
struct ShaderRegisters {
    std::array<uint32_t, kMaxAttributes> destinations;
    uint32_t system_values;
    // VFD_CNTL_2..4: the hull and domain stages' system values (none without those stages).
    std::array<uint32_t, 3> patch_values{0x0000f8f8u, 0xf8f8f8f8u, 0x000000f8u};
};

// The three parts of a stream, in this order. Each throws std::invalid_argument for anything unproved
// before it writes a packet of its part.
//
// 1. The layout: VFD_CNTL, the decodes and destinations, VFD_MODE_CNTL. It depends on the attributes, the
//    system values and which buffers are bound with what step function; not on their ranges or strides, nor on
//    a draw. What the other two parts need of it is returned: a pipeline encodes its layout once.
struct FetchLayout {
    struct Use {
        uint8_t attribute, buffer;
        uint32_t end; // Bytes of the buffer the attribute's first fetch needs.
    };
    uint32_t buffers = 0;       // Bit n: vertex buffer n is bound.
    uint32_t constant_step = 0; // Bit n: with StepFunction::Constant.
    std::vector<Use> uses;
};
FetchLayout encode_fetch_layout(detail::PacketWriter out, const VertexState& state,
                                const ShaderRegisters* registers = nullptr);

// 2. The bound buffers (VFD_VERTEX_BUFFER); `buffers` is read at the layout's bits only.
struct BufferRange {
    uint64_t iova, byte_size;
    uint32_t stride;
};
void encode_fetch_buffers(detail::PacketWriter out, const FetchLayout& layout,
                          std::span<const BufferRange, kMaxBindings> buffers);

// 3. One draw. `at` names it in a refusal.
struct DrawInputs {
    bool primitive_restart = true;
    bool provoking_vertex_last = true;
    GpuRange index_buffer{};
    GpuRange indirect_args{};
};
void encode_draw(detail::PacketWriter out, const DrawInputs& inputs, const SystemValues& system_values,
                 const Draw& draw, size_t at = 0);

// Encodes the state and its draws: a wait for idle and the three parts. Throws std::invalid_argument for
// anything unproved: an IOVA, a stride or offset that cannot be encoded, an attribute
// outside its binding, a fetch a draw could make outside a binding, two
// inputs on one register, a count outside the index buffer, an indirect
// range, or a base value input on an indirect draw.
std::vector<uint32_t> encode_vfd_stream(const VertexState& state);

// Structural decode: the AdrenoPM4 kit's parity plan, the packet whitelist,
// field rules (encodeable stride, offset and format, a non-zero step rate)
// and the address rules. Fills the register image and the draws.
bool decode_vfd_stream(std::span<const uint32_t> words, VfdStream& stream, std::string* error);

// Full check of one stream against the state it claims to be: decode, packet
// order, and equality with the state's own encoding.
bool validate_vfd_stream(std::span<const uint32_t> words, const VertexState& state,
                         std::string* error = nullptr);

// Reference simulator. Memory is a set of regions; every access must land
// inside one of them, otherwise the fetch faults.
struct MemoryRegion {
    uint64_t iova = 0;
    std::span<const uint8_t> bytes;
};

struct VertexMemory {
    std::vector<MemoryRegion> regions;
};

// One vertex fetch: the destination registers after the write masks, and the
// values the sideband registers receive. Registers nothing wrote keep
// kUnwrittenRegister.
struct FetchRecord {
    uint32_t index = 0;        // index-buffer value or vertex number, before the base
    uint32_t vertex_id = 0;    // index + VFD_INDEX_OFFSET
    uint32_t instance_id = 0;  // instance + VFD_INSTANCE_START_OFFSET
    uint32_t base_vertex = 0;  // the VS driver parameters the draw carries
    uint32_t base_instance = 0;
    bool restart = false;      // the index was the restart index: nothing is fetched
    uint32_t fetched_offset[kFetchSlots] = {};   // byte offset read in the binding
    std::array<uint32_t, kRegisters> regs{};
};

// Decodes one vertex of one instance from the register image into *record,
// which must exist. The image is checked first: a fetch outside every region
// is a fault.
bool simulate_vertex_fetch(const VfdRegisters& regs, const VertexMemory& memory, uint32_t index,
                           uint32_t instance, FetchRecord* record, std::string* error = nullptr);

// Runs a decoded draw: every index and vertex it names, in order. An
// indirect draw reads its arguments from memory (the CP applies their bases
// to VFD_INDEX_OFFSET and VFD_INSTANCE_START_OFFSET: assumed, not seen on
// silicon). At most max_records vertices are produced. A draw that faults or
// exceeds that returns false and leaves no records.
bool simulate_draw(const VfdStream& stream, size_t draw, const VertexMemory& memory,
                   uint32_t max_records, std::vector<FetchRecord>* records, std::string* error);

} // namespace piano::a830::vfd
