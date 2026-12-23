/* SPDX-License-Identifier: MIT */
#pragma once

// Standalone Gen8 (Adreno 830) PM4 generator, validator and reference
// simulator for MTLBlitCommandEncoder buffer copies, buffer fills and 2D
// linear row-pitched copies. Host-only: no IOKit, no Vulkan, no Mesa.
//
// Packet forms (Mesa adreno_pm4.xml at cecc0e96, A830Regs.h):
//   CP_THREAD_CONTROL 0x17  payload 1: THREAD[1:0], CONCURRENT_BIN_DISABLE bit 27
//   CP_EVENT_WRITE7   0x46  payload 1: EVENT[7:0]; payload 4: event, waddress qword,
//                                 PAYLOAD_0 (EV_WRITE_USER_32B -> EV_DST_RAM)
//   CP_WAIT_FOR_IDLE  0x26  payload 0
//   CP_WAIT_MEM_WRITES 0x12 payload 0
//   CP_WAIT_FOR_ME    0x13  payload 0
//   CP_MEM_TO_MEM     0x73  payload 5: flags, DST qword, SRC_A qword. One 32-bit
//                                 dword per packet. WAIT_FOR_MEM_WRITES is bit 30.
//   CP_MEMCPY        0x75  payload 5: dword count, SRC qword, DST qword. The source
//                                 is read through the ROQ, the SQE's prefetching DMA
//                                 (Mesa docs/drivers/freedreno.rst), so a source
//                                 written earlier in the IB needs the ROQ read barrier
//                                 CP_WAIT_MEM_WRITES / CP_WAIT_FOR_IDLE / CP_WAIT_FOR_ME
//                                 (the wait the firmware implies before the ROQ read of
//                                 CP_MEM_TO_REG); CP_WAIT_MEM_WRITES alone lets the
//                                 read see the old bytes.
//   CP_MEM_WRITE      0x3d  payload 2+n: ADDR qword, then n dwords.
//
// Every IB is self-contained:
//   prologue  CP_THREAD_CONTROL(BR) / CP_EVENT_WRITE7(CACHE_INVALIDATE7) / CP_WAIT_FOR_IDLE /
//             CP_WAIT_FOR_ME
//   body      copy, fill and 2D packets, split so the IB stays within its dword budget
//   epilogue  CP_WAIT_MEM_WRITES / CP_WAIT_FOR_IDLE; the last IB adds CP_EVENT_WRITE7(CACHE_FLUSH7)
//             and CP_EVENT_WRITE7(CACHE_CLEAN | WRITE_ENABLED, writeback_iova, tag).
// Only the last IB writes the tag, so a tag visible to the CPU means the whole
// batch retired.
//
// CP stores (CP_MEMCPY, CP_MEM_TO_MEM, CP_MEM_WRITE) start in order but land
// asynchronously; a WFI does not wait for them (Mesa tu_cmd_buffer.h,
// TU_ACCESS_CP_WRITE). CP_WAIT_MEM_WRITES orders later pipe work (events, the
// fence tag, the next job's draws) after them. The CP's own reads (CP_MEMCPY,
// an unflagged CP_MEM_TO_MEM) do not wait for pending WFIs or memory-write
// waits (Mesa TU_STAGE_BV_CP) until a CP_WAIT_FOR_ME. So the prologue's
// WAIT_FOR_ME orders this IB's reads after earlier jobs, a dependent CP_MEMCPY
// is preceded by CP_WAIT_MEM_WRITES + CP_WAIT_FOR_ME, and every IB ends with
// CP_WAIT_MEM_WRITES so that its last bytes land before the fence and before
// any later reader.
//
// Granularity: CP_MEM_TO_MEM and CP_MEM_WRITE move whole 32-bit dwords, so
// every address, pitch and length must be a multiple of 4 (refused otherwise).

#include <cstdint>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

namespace piano::a830::blit {

inline constexpr uint32_t kOpcodeNop = 0x10;
inline constexpr uint32_t kOpcodeWaitMemWrites = 0x12;
inline constexpr uint32_t kOpcodeWaitForMe = 0x13;
inline constexpr uint32_t kOpcodeThreadControl = 0x17;
inline constexpr uint32_t kOpcodeWaitForIdle = 0x26;
inline constexpr uint32_t kOpcodeMemWrite = 0x3d;
inline constexpr uint32_t kOpcodeEventWrite7 = 0x46;
inline constexpr uint32_t kOpcodeMemcpy = 0x75;
inline constexpr uint32_t kMaxMemcpyBytes = 1u << 20;
inline constexpr uint32_t kOpcodeMemToMem = 0x73;

inline constexpr uint32_t kEventCacheClean = 0x31;
inline constexpr uint32_t kEventCacheFlush7 = 0x32;
inline constexpr uint32_t kEventCacheInvalidate7 = 0x33;

// BR thread (1) with concurrent binning disabled: the same word the Phase 1
// compute preamble writes.
inline constexpr uint32_t kThreadControlBlit = 0x08000001u;
inline constexpr uint32_t kMemToMemWaitForMemWrites = 1u << 30;
inline constexpr uint32_t kEventWriteEnabled = 1u << 27;
inline constexpr uint32_t kEventWriteUser32b = 0u << 20;
inline constexpr uint32_t kEventDstRam = 0u << 24;

inline constexpr uint64_t kIovaLimit = UINT64_C(1) << 48;
inline constexpr uint32_t kMaxIbDwords = 0xfffff;
inline constexpr uint32_t kFillDwordsPerPacket = 1024;
inline constexpr uint32_t kPrologueDwords = 6;
// Every IB ends with the seal (CP_WAIT_MEM_WRITES, CP_WAIT_FOR_IDLE); the last
// one adds the fence (CACHE_FLUSH7, then the CACHE_CLEAN tag write).
inline constexpr uint32_t kSealDwords = 2;
inline constexpr uint32_t kFenceDwords = 7;
inline constexpr uint32_t kEpilogueDwords = kSealDwords + kFenceDwords;
inline constexpr uint32_t kMinIbDwords = kPrologueDwords + kEpilogueDwords + 3 + kFillDwordsPerPacket;
inline constexpr uint32_t kMaxDimension = 1u << 20;
inline constexpr uint32_t kMaxPitch = 1u << 24;

// Gen8 PKT7 / PKT4 headers with odd parity over every variable field, the
// layout AdrenoPM4Type7 / AdrenoPM4Type4 produce. The caller keeps opcode
// <= 127 and payload_words <= 0x3fff (reg <= 0x3ffff, payload <= 127).
uint32_t pkt7_header(uint32_t opcode, uint32_t payload_words);
uint32_t pkt4_header(uint32_t reg, uint32_t payload_words);

struct BlitBuffer {
    uint64_t address = 0;
    uint64_t bytes = 0;
};

enum class BlitKind : uint8_t { CopyBuffer, FillBuffer, CopyLinear2D };

struct BlitOp {
    BlitKind kind = BlitKind::CopyBuffer;
    uint64_t src = 0;      // CopyBuffer, CopyLinear2D
    uint64_t dst = 0;
    uint64_t bytes = 0;    // CopyBuffer, FillBuffer
    uint32_t value = 0;    // FillBuffer dword pattern
    uint32_t width_bytes = 0;   // CopyLinear2D
    uint32_t height = 0;        // CopyLinear2D
    uint32_t src_pitch = 0;     // CopyLinear2D
    uint32_t dst_pitch = 0;     // CopyLinear2D
};

struct BlitFence {
    uint64_t writeback_iova = 0;
    uint32_t tag = 0;
};

// A validated plan: disjoint bound buffers, ordered operations, one fence.
struct BlitBatch {
    std::vector<BlitBuffer> buffers;
    std::vector<BlitOp> ops;
    BlitFence fence;
    uint32_t max_ib_dwords = kMaxIbDwords;
};

// Encodes a whole batch. Throws std::invalid_argument for any buffer, address,
// alignment, overlap, pitch or fence rule the batch breaks.
std::vector<std::vector<uint32_t>> encode_blit_batch(const BlitBatch& batch);

// Batchable front-end. The constructor and every operation validate before
// anything is recorded, so a refused call leaves the encoder unchanged.
class BlitEncoder {
public:
    BlitEncoder(std::vector<BlitBuffer> buffers, BlitFence fence,
                uint32_t max_ib_dwords = kMaxIbDwords);
    void copy_buffer(uint64_t src, uint64_t dst, uint64_t bytes);
    void fill_buffer(uint64_t dst, uint64_t bytes, uint32_t value);
    void fill_buffer_bytes(uint64_t dst, uint64_t bytes, uint8_t value);
    // bytes_per_pixel is one of 1, 2, 4, 8, 16; width is in pixels.
    void copy_linear_2d(uint64_t src, uint64_t dst, uint32_t width, uint32_t height,
                        uint32_t src_pitch, uint32_t dst_pitch, uint32_t bytes_per_pixel);
    std::vector<std::vector<uint32_t>> finish() const;
    const BlitBatch& batch() const { return batch_; }

private:
    void add(const BlitOp& op);
    BlitBatch batch_;
};

enum class BlitPacketKind : uint8_t {
    ThreadControl, Event, WaitForIdle, WaitMemWrites, WaitForMe, MemToMem, Memcpy, MemWrite
};

struct BlitPacket {
    BlitPacketKind kind = BlitPacketKind::WaitForIdle;
    uint32_t header_word = 0;   // index of the header in the IB
    uint32_t payload_words = 0;
    uint32_t event = 0;         // Event: EVENT[7:0]
    uint32_t thread_control = 0;
    uint32_t payload0 = 0;      // Event: PAYLOAD_0 (the tag)
    uint64_t address = 0;       // Event writeback, MemToMem dst, MemWrite addr
    uint64_t src = 0;           // MemToMem SRC_A
    uint32_t copy_bytes = 4;
    bool waited = false;        // MemToMem WAIT_FOR_MEM_WRITES
    bool write_enabled = false; // Event WRITE_ENABLED (bit 27)
    std::span<const uint32_t> data;   // MemWrite dwords
};

// True when address is a non-zero 4-byte-aligned IOVA below 2^48 that holds
// bytes (also 4-byte aligned) without reaching the limit.
bool valid_iova_range(uint64_t address, uint64_t bytes);

// Structural decode of one IB: parity-checked headers, the blit packet
// whitelist, payload shapes and the address rule above. Bounds, when given,
// must contain every memory access. On failure returns false and sets *error.
bool decode_blit_stream(std::span<const uint32_t> words, std::span<const BlitBuffer> bounds,
                        std::vector<BlitPacket>& packets, std::string* error);

enum class BlitIbRole : uint8_t { Intermediate, Final };

// Full check of one IB of a batch: decode, grammar (prologue, hazard-free
// dataflow, epilogue) and equality with the batch's canonical encoding.
bool validate_blit_stream(std::span<const uint32_t> words, const BlitBatch& batch, size_t index,
                          std::string* error = nullptr);

// The same check over every IB, against one canonical encoding.
bool validate_blit_batch(const std::vector<std::vector<uint32_t>>& ibs, const BlitBatch& batch,
                         std::string* error = nullptr);

// The grammar half on its own, for a decoded IB. dirty tracking is exact.
bool check_blit_grammar(const std::vector<BlitPacket>& packets, BlitIbRole role, BlitFence fence,
                        std::string* error = nullptr);

// Reference simulator. Memory is a set of disjoint regions; every packet
// access must land inside one of them, otherwise the stream faults.
struct BlitRegion {
    uint64_t address = 0;
    std::vector<uint8_t> bytes;
};

struct BlitSimStats {
    uint64_t packets = 0;
    uint64_t mem_to_mem = 0;
    uint64_t mem_write = 0;
    uint64_t copied_dwords = 0;
    uint64_t filled_dwords = 0;
    uint64_t fences = 0;
    uint64_t invalidates = 0;
    uint64_t flushes = 0;
    uint64_t lost_stores = 0;   // CP stores no CP_WAIT_MEM_WRITES covered (not landed)
};

// Decodes and executes the IBs of a batch in order, with the CP's stores
// landing only where a CP_WAIT_MEM_WRITES / CP_WAIT_FOR_ME (or a flagged
// CP_MEM_TO_MEM) makes them visible: regions end as the next reader sees them.
// Returns false (and sets *error) on a structural fault or an access outside
// every region.
bool simulate_blit_stream(const std::vector<std::vector<uint32_t>>& ibs,
                          std::vector<BlitRegion>& regions, BlitSimStats* stats,
                          std::string* error = nullptr);

} // namespace piano::a830::blit
