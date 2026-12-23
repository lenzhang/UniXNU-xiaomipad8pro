/* SPDX-License-Identifier: MIT */
/* Host tests of the standalone Gen8 blit PM4 engine. test_blit.sh builds this
 * file for arm64 and arm64e, plain and with -fsanitize=address,undefined.
 * `--opcodes` prints the packet table for the Mesa XML cross-check.
 */
#include "DirectBlitPm4.hpp"

#include "AdrenoPM4.h"
#include "A830Regs.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using namespace piano::a830::blit;

uint64_t checks = 0;

#define REQUIRE(test) \
    do { \
        ++checks; \
        if (!(test)) \
            throw std::runtime_error(std::string(__func__) + ": " #test); \
    } while (false)

template<class Got, class Want>
void same(Got got, Want want, const char* what)
{
    ++checks;
    if (!(got == want))
        throw std::runtime_error(std::string(what) + ": got " + std::to_string(uint64_t(got)) +
                                 " want " + std::to_string(uint64_t(want)));
}

template<class Call>
std::string refusal(Call call)
{
    try {
        call();
    } catch (const std::exception& e) {
        return e.what();
    }
    throw std::runtime_error("expected a refusal");
}

std::vector<uint8_t> pattern_bytes(size_t bytes, uint32_t seed)
{
    std::vector<uint8_t> out(bytes);
    uint32_t x = seed;
    for (uint8_t& value : out) {
        x = x * 1664525u + 1013904223u;
        value = uint8_t(x >> 24);
    }
    return out;
}

uint8_t* region_data(std::vector<BlitRegion>& regions, uint64_t address)
{
    for (BlitRegion& region : regions)
        if (region.address == address)
            return region.bytes.data();
    throw std::runtime_error("no region at " + std::to_string(address));
}

uint32_t opcode_of(BlitPacketKind kind)
{
    switch (kind) {
    case BlitPacketKind::ThreadControl: return A8XX_PM4_CP_THREAD_CONTROL;
    case BlitPacketKind::Event: return A8XX_PM4_CP_EVENT_WRITE7;
    case BlitPacketKind::WaitForIdle: return A8XX_PM4_CP_WAIT_FOR_IDLE;
    case BlitPacketKind::WaitMemWrites: return A8XX_PM4_CP_WAIT_MEM_WRITES;
    case BlitPacketKind::WaitForMe: return kOpcodeWaitForMe;
    case BlitPacketKind::Memcpy: return kOpcodeMemcpy;
    case BlitPacketKind::MemToMem: return A8XX_PM4_CP_MEM_TO_MEM;
    case BlitPacketKind::MemWrite: return A8XX_PM4_CP_MEM_WRITE;
    }
    return ~0u;
}

// The kit decodes the IB and agrees with our decoder on every packet.
void kit_matches(std::span<const uint32_t> words)
{
    std::vector<AdrenoPM4Packet> plan(words.size());
    size_t count = 0;
    REQUIRE(AdrenoPM4Plan(words.data(), words.size(), plan.data(), plan.size(), &count) ==
            AdrenoPM4Success);
    std::vector<BlitPacket> packets;
    std::string error = "unset";
    if (!decode_blit_stream(words, {}, packets, &error))
        throw std::runtime_error("decode: " + error);
    same(count, packets.size(), "kit packet count");
    for (size_t i = 0; i < count; ++i) {
        same(plan[i].type, 7u, "kit packet type");
        same(plan[i].payload_words, packets[i].payload_words, "kit payload words");
        same(plan[i].header_word, packets[i].header_word, "kit header word");
        same(plan[i].identifier, opcode_of(packets[i].kind), "kit opcode");
    }
}

// Encodes a batch and runs the full validator and the kit decoder on it.
std::vector<std::vector<uint32_t>> checked_encode(const BlitBatch& batch)
{
    const std::vector<std::vector<uint32_t>> ibs = encode_blit_batch(batch);
    REQUIRE(!ibs.empty());
    std::string error = "unset";
    if (!validate_blit_batch(ibs, batch, &error))
        throw std::runtime_error("validate: " + error);
    for (size_t i = 0; i < ibs.size(); ++i) {
        REQUIRE(ibs[i].size() <= batch.max_ib_dwords);
        kit_matches(ibs[i]);
    }
    return ibs;
}

std::vector<BlitPacket> decoded(std::span<const uint32_t> words)
{
    std::vector<BlitPacket> packets;
    std::string error;
    if (!decode_blit_stream(words, {}, packets, &error))
        throw std::runtime_error("decode: " + error);
    return packets;
}

BlitBuffer buffer_at(uint64_t address, uint64_t bytes)
{
    return BlitBuffer{address, bytes};
}

BlitFence fence_at(uint64_t address, uint32_t tag = 0x51u)
{
    return BlitFence{address, tag};
}

void simulate(const std::vector<std::vector<uint32_t>>& ibs, std::vector<BlitRegion>& regions,
              BlitSimStats* stats = nullptr)
{
    std::string error = "unset";
    if (!simulate_blit_stream(ibs, regions, stats, &error))
        throw std::runtime_error("simulate: " + error);
}

void header_parity_test()
{
    for (uint32_t opcode = 0; opcode != 128; ++opcode) {
        for (uint32_t count = 0; count <= 0x3fff; ++count) {
            uint32_t kit = 0;
            REQUIRE(AdrenoPM4Type7(opcode, count, &kit) == AdrenoPM4Success);
            if (pkt7_header(opcode, count) != kit)
                throw std::runtime_error("PKT7 differs from the kit: opcode " +
                                         std::to_string(opcode) + " count " + std::to_string(count));
        }
    }
    const auto type4 = [](uint32_t reg, uint32_t count) {
        uint32_t kit = 0;
        REQUIRE(AdrenoPM4Type4(reg, count, &kit) == AdrenoPM4Success);
        if (pkt4_header(reg, count) != kit)
            throw std::runtime_error("PKT4 differs from the kit: reg " + std::to_string(reg) +
                                     " count " + std::to_string(count));
    };
    for (uint32_t reg = 0; reg <= 0x3ffff; ++reg) {
        type4(reg, 1);
        type4(reg, std::min(127u, 0x40000u - reg));
    }
    for (uint32_t count = 1; count <= 127; ++count)
        for (uint32_t reg = 0; reg <= 0x3ffff; reg += 251)
            type4(reg, std::min(count, 0x40000u - reg));

    uint32_t header = 0;
    REQUIRE(AdrenoPM4Type4(0x3ffff, 2, &header) == AdrenoPM4InvalidArgument);
    REQUIRE(AdrenoPM4Type4(7, 0, &header) == AdrenoPM4InvalidArgument);
    REQUIRE(AdrenoPM4Type4(0x40000, 1, &header) == AdrenoPM4InvalidArgument);
    REQUIRE(AdrenoPM4Type7(128, 0, &header) == AdrenoPM4InvalidArgument);
    REQUIRE(AdrenoPM4Type7(127, 0x4000, &header) == AdrenoPM4InvalidArgument);

    // A flipped parity bit fails the kit decoder and ours, for both types.
    for (uint32_t bit : {15u, 23u}) {
        std::vector<uint32_t> words{pkt7_header(kOpcodeMemToMem, 5), 0, 0x1000, 0, 0x2000, 0};
        words[0] ^= 1u << bit;
        std::vector<AdrenoPM4Packet> plan(8);
        size_t count = 9;
        REQUIRE(AdrenoPM4Plan(words.data(), words.size(), plan.data(), plan.size(), &count) ==
                AdrenoPM4InvalidHeader);
        std::string error;
        std::vector<BlitPacket> packets;
        REQUIRE(!decode_blit_stream(words, {}, packets, &error));
    }
    for (uint32_t bit : {7u, 27u}) {
        std::vector<uint32_t> words{pkt4_header(0x1234, 2), 1, 2};
        words[0] ^= 1u << bit;
        std::vector<AdrenoPM4Packet> plan(4);
        size_t count = 4;
        REQUIRE(AdrenoPM4Plan(words.data(), words.size(), plan.data(), plan.size(), &count) ==
                AdrenoPM4InvalidHeader);
    }
    // PKT7 bits 27..24 are reserved and no parity bit covers them.
    for (uint32_t bit = 24; bit <= 27; ++bit) {
        const std::vector<uint32_t> words{pkt7_header(kOpcodeWaitForIdle, 0) | (1u << bit)};
        std::vector<AdrenoPM4Packet> plan(2);
        size_t count = 2;
        REQUIRE(AdrenoPM4Plan(words.data(), words.size(), plan.data(), plan.size(), &count) ==
                AdrenoPM4InvalidHeader);
        std::string error;
        std::vector<BlitPacket> packets;
        REQUIRE(!decode_blit_stream(words, {}, packets, &error));
        REQUIRE(error.find("parity or reserved bits") != std::string::npos);
    }
}

void opcode_constants_test()
{
    // Against the kernel register file and the Mesa XML field positions.
    same(kOpcodeNop, A8XX_PM4_CP_NOP, "CP_NOP");
    same(kOpcodeWaitMemWrites, A8XX_PM4_CP_WAIT_MEM_WRITES, "CP_WAIT_MEM_WRITES");
    same(kOpcodeThreadControl, A8XX_PM4_CP_THREAD_CONTROL, "CP_THREAD_CONTROL");
    same(kOpcodeWaitForIdle, A8XX_PM4_CP_WAIT_FOR_IDLE, "CP_WAIT_FOR_IDLE");
    same(kOpcodeMemWrite, A8XX_PM4_CP_MEM_WRITE, "CP_MEM_WRITE");
    same(kOpcodeEventWrite7, A8XX_PM4_CP_EVENT_WRITE7, "CP_EVENT_WRITE7");
    same(kOpcodeMemToMem, A8XX_PM4_CP_MEM_TO_MEM, "CP_MEM_TO_MEM");
    same(kEventCacheClean, A8XX_EVENT_CACHE_CLEAN, "CACHE_CLEAN");
    same(kEventCacheFlush7, A8XX_EVENT_CACHE_FLUSH7, "CACHE_FLUSH7");
    same(kEventCacheInvalidate7, A8XX_EVENT_CACHE_INVALIDATE7, "CACHE_INVALIDATE7");
    same(kEventWriteEnabled, A8XX_CP_EVENT_WRITE7_WRITE_ENABLED, "WRITE_ENABLED");
    same(kThreadControlBlit, A8XX_CP_THREAD_BR | A8XX_CP_THREAD_CONCURRENT_BIN_DISABLE,
         "thread control word");
    // The closing event word is the kernel ring's own fence event.
    same(kEventCacheClean | kEventWriteEnabled, uint32_t(A830_FENCE_EVENT), "fence event word");
    // adreno_pm4.xml: CP_MEM_TO_MEM WAIT_FOR_MEM_WRITES pos 30, CP_EVENT_WRITE7
    // WRITE_SRC [22:20] EV_WRITE_USER_32B = 0, WRITE_DST pos 24 EV_DST_RAM = 0.
    same(kMemToMemWaitForMemWrites, 1u << 30, "WAIT_FOR_MEM_WRITES");
    same(kEventWriteUser32b, 0u, "EV_WRITE_USER_32B");
    same(kEventDstRam, 0u, "EV_DST_RAM");

    // Header literals, each equal to the kit's packing.
    same(pkt7_header(kOpcodeWaitForIdle, 0), 0x70268000u, "WFI header");
    same(pkt7_header(kOpcodeEventWrite7, 1), 0x70460001u, "event header");
    same(pkt7_header(kOpcodeThreadControl, 1), 0x70970001u, "thread control header");
    same(pkt7_header(kOpcodeMemToMem, 5), 0x70738005u, "mem-to-mem header");
}

BlitOp copy_op(uint64_t src, uint64_t dst, uint64_t bytes)
{
    BlitOp op;
    op.kind = BlitKind::CopyBuffer;
    op.src = src;
    op.dst = dst;
    op.bytes = bytes;
    return op;
}

BlitOp fill_op(uint64_t dst, uint64_t bytes, uint32_t value)
{
    BlitOp op;
    op.kind = BlitKind::FillBuffer;
    op.dst = dst;
    op.bytes = bytes;
    op.value = value;
    return op;
}

BlitOp linear_op(uint64_t src, uint64_t dst, uint32_t width_bytes, uint32_t height,
                 uint32_t src_pitch, uint32_t dst_pitch)
{
    BlitOp op;
    op.kind = BlitKind::CopyLinear2D;
    op.src = src;
    op.dst = dst;
    op.width_bytes = width_bytes;
    op.height = height;
    op.src_pitch = src_pitch;
    op.dst_pitch = dst_pitch;
    return op;
}

struct PacketCounts {
    size_t copies = 0;
    size_t waited = 0;
    std::vector<size_t> fills;   // dwords per CP_MEM_WRITE
};

PacketCounts count_packets(const std::vector<std::vector<uint32_t>>& ibs)
{
    PacketCounts counts;
    for (const std::vector<uint32_t>& ib : ibs)
        for (const BlitPacket& packet : decoded(ib)) {
            if (packet.kind == BlitPacketKind::MemToMem || packet.kind == BlitPacketKind::Memcpy) {
                ++counts.copies;
                counts.waited += packet.waited;
            } else if (packet.kind == BlitPacketKind::MemWrite) {
                counts.fills.push_back(packet.data.size());
            }
        }
    return counts;
}

// Three bound buffers; A -> B, fill in B, B -> C (reads the fill's neighbour),
// then a strided 2D copy out of A.
BlitBatch mixed_batch(uint32_t budget = kMaxIbDwords)
{
    BlitBatch batch;
    batch.buffers = {buffer_at(0x100000, 0x40000), buffer_at(0x200000, 0x40000),
                     buffer_at(0x300000, 0x10000)};
    batch.fence = fence_at(0x300000);
    batch.max_ib_dwords = budget;
    batch.ops = {copy_op(0x100000, 0x200000, 0x100), fill_op(0x200800, 0x400, 0xdeadbeef),
                 copy_op(0x200000, 0x300004, 0x100),
                 linear_op(0x100400, 0x202000, 0x20, 8, 0x40, 0x80)};
    return batch;
}

void stream_shape_test()
{
    const BlitBatch batch = mixed_batch();
    const std::vector<std::vector<uint32_t>> ibs = checked_encode(batch);
    same(ibs.size(), 1u, "IB count");
    const std::vector<BlitPacket> packets = decoded(ibs[0]);
    const size_t n = packets.size();
    // prologue(3), A->B memcpy(1), fill(1), ROQ read barrier(3), B->C memcpy(1), 8 row memcpys,
    // WFI, flush, fence
    same(n, 3u + 1u + 1u + 3u + 1u + 8u + 3u, "packet count");
    same(packets[0].kind, BlitPacketKind::ThreadControl, "prologue thread control");
    same(packets[1].event, kEventCacheInvalidate7, "prologue invalidate");
    same(packets[2].kind, BlitPacketKind::WaitForIdle, "prologue wait");
    same(packets[n - 3].kind, BlitPacketKind::WaitForIdle, "epilogue wait");
    same(packets[n - 2].event, kEventCacheFlush7, "epilogue flush");
    REQUIRE(!packets[n - 2].write_enabled);
    same(packets[n - 1].event, kEventCacheClean, "epilogue clean");
    same(packets[n - 1].address, batch.fence.writeback_iova, "fence address");
    same(packets[n - 1].payload0, batch.fence.tag, "fence tag");
    REQUIRE(packets[n - 1].write_enabled);

    const PacketCounts counts = count_packets(ibs);
    same(counts.copies, 10u, "copy packets");
    same(counts.fills.size(), 1u, "fill packets");
    same(counts.fills[0], 256u, "fill dwords");
    // First copy: one 0x100-byte CP_MEMCPY.
    same(packets[3].kind, BlitPacketKind::Memcpy, "first copy kind");
    same(packets[3].src, 0x100000u, "copy source");
    same(packets[3].address, 0x200000u, "copy destination");
    same(packets[3].copy_bytes, 0x100u, "copy bytes");
    // One fill packet of the repeated dword.
    const BlitPacket& fill = packets[4];
    same(fill.kind, BlitPacketKind::MemWrite, "fill kind");
    same(fill.address, 0x200800u, "fill address");
    for (uint32_t value : fill.data)
        same(value, 0xdeadbeefu, "fill value");
    // A -> B writes 0x200000..0x200100; B -> C reads it back through the
    // ROQ after the write drain, the idle wait and the SQE queue wait.
    same(packets[5].kind, BlitPacketKind::WaitMemWrites, "dependent copy wait");
    same(packets[6].kind, BlitPacketKind::WaitForIdle, "dependent copy idle");
    same(packets[7].kind, BlitPacketKind::WaitForMe, "dependent copy ME wait");
    same(packets[8].kind, BlitPacketKind::Memcpy, "second copy kind");
    same(packets[8].src, 0x200000u, "second copy source");
    same(packets[8].address, 0x300004u, "second copy destination");
    same(packets[8].copy_bytes, 0x100u, "second copy bytes");
    // Strided rows: 8 rows of 0x20 bytes, source pitch 0x40, destination 0x80.
    const BlitPacket& row1 = packets[9 + 1];
    same(row1.kind, BlitPacketKind::Memcpy, "row 1 kind");
    same(row1.src, 0x100440u, "row 1 source");
    same(row1.address, 0x202080u, "row 1 destination");
    same(row1.copy_bytes, 0x20u, "row 1 bytes");
}

// Byte-exact simulation of a copy, a dword fill and a byte fill.
void copy_and_fill_test()
{
    const uint64_t a = 0x100000, b = 0x200000, slot = 0x300000;
    std::vector<uint8_t> src = pattern_bytes(0x1000, 7), dst = pattern_bytes(0x1000, 9);
    std::vector<uint8_t> expect_src = src, expect_dst = dst;
    BlitEncoder encoder({buffer_at(a, 0x1000), buffer_at(b, 0x1000), buffer_at(slot, 16)},
                        fence_at(slot));
    encoder.copy_buffer(a, b, 0x1000);
    encoder.fill_buffer(b + 0x800, 0x100, 0xdeadbeef);
    encoder.fill_buffer_bytes(b + 0xc00, 0x40, 0xa5);
    const auto ibs = checked_encode(encoder.batch());

    std::memmove(expect_dst.data(), expect_src.data(), 0x1000);
    for (size_t at = 0x800; at < 0x900; at += 4) {
        const uint32_t value = 0xdeadbeefu;
        std::memcpy(expect_dst.data() + at, &value, 4);
    }
    std::memset(expect_dst.data() + 0xc00, 0xa5, 0x40);

    std::vector<BlitRegion> regions{{a, src}, {b, dst}, {slot, std::vector<uint8_t>(16)}};
    BlitSimStats stats;
    simulate(ibs, regions, &stats);
    REQUIRE(std::memcmp(region_data(regions, b), expect_dst.data(), 0x1000) == 0);
    REQUIRE(std::memcmp(region_data(regions, a), expect_src.data(), 0x1000) == 0);
    uint32_t tag = 0;
    std::memcpy(&tag, region_data(regions, slot), 4);
    same(tag, 0x51u, "fence slot");
    same(stats.copied_dwords, 0x400u, "copied dwords");
    same(stats.filled_dwords, 0x50u, "filled dwords");
    same(stats.mem_write, 2u, "fill packets");
    same(stats.fences, 1u, "fence writes");
    same(stats.invalidates, 1u, "invalidates");
    same(stats.flushes, 1u, "flushes");
    same(stats.packets, decoded(ibs[0]).size(), "simulated packets");
}

// Overlapping copies inside one buffer follow memmove in both directions: 1D
// copies, full-pitch 2D copies, and same-pitch strided 2D copies are all
// direction-safe (disjoint same-pitch tiles even keep CP_MEMCPY); only a
// mismatched-pitch strided 2D overlap has no safe row order at the PM4 layer.
void overlap_test()
{
    const uint64_t a = 0x100000;
    for (const int64_t shift : {int64_t(64), int64_t(-64), int64_t(4), int64_t(-4)}) {
        std::vector<uint8_t> data = pattern_bytes(0x2000, 11), expect = data;
        const uint64_t from = a + 0x800, to = uint64_t(int64_t(from) + shift);
        BlitEncoder encoder({buffer_at(a, 0x2000)}, fence_at(a + 0x1ff0));
        encoder.copy_buffer(from, to, 0x400);
        const auto ibs = checked_encode(encoder.batch());
        // Descending dwords when the copy shifts up.
        const std::vector<BlitPacket> packets = decoded(ibs[0]);
        same(packets[3].src, shift > 0 ? from + 0x3fcu : from, "first copied dword");
        std::memmove(expect.data() + (to - a), expect.data() + (from - a), 0x400);
        const uint32_t tag = 0x51;   // the fence slot lies inside the buffer
        std::memcpy(expect.data() + 0x1ff0, &tag, 4);
        std::vector<BlitRegion> regions{{a, data}};
        simulate(ibs, regions);
        REQUIRE(std::memcmp(region_data(regions, a), expect.data(), 0x2000) == 0);
    }
    {
        // Full-pitch rows are contiguous: same-buffer overlap is direction-safe.
        BlitEncoder encoder({buffer_at(a, 0x4000)}, fence_at(a + 0x3ff0));
        encoder.copy_linear_2d(a + 0x100, a + 0x140, 16, 4, 64, 64, 4);
        encoder.copy_linear_2d(a + 0x2000, a + 0x1fc0, 16, 4, 64, 64, 4);
        checked_encode(encoder.batch());
    }
    {
        // Same-pitch disjoint side-by-side tiles in one buffer: 1D spans overlap,
        // but rows are disjoint mod pitch -> uses fast CP_MEMCPY and preserves padding.
        constexpr uint32_t pitch = 128, width = 16, height = 4, row_bytes = width * 4;
        std::vector<uint8_t> data = pattern_bytes(0x1000, 17), expect = data;
        BlitEncoder encoder({buffer_at(a, 0x1000)}, fence_at(a + 0xff0));
        encoder.copy_linear_2d(a + 0x100, a + 0x140, width, height, pitch, pitch, 4);
        const auto ibs = checked_encode(encoder.batch());
        for (uint32_t r = 0; r < height; ++r)
            std::memcpy(expect.data() + 0x140 + r * pitch, data.data() + 0x100 + r * pitch, row_bytes);
        const uint32_t tag = 0x51;
        std::memcpy(expect.data() + 0xff0, &tag, 4);
        std::vector<BlitRegion> regions{{a, data}};
        BlitSimStats stats;
        simulate(ibs, regions, &stats);
        same(stats.mem_to_mem, 0u, "disjoint same-pitch tiles use CP_MEMCPY");
        same(stats.copied_dwords, uint64_t(width) * height, "disjoint tile dwords");
        REQUIRE(std::memcmp(region_data(regions, a), expect.data(), 0x1000) == 0);
    }
    {
        // Same-pitch strided 2D overlap in every direction (and identity):
        // constant (dst - src) delta makes lexicographical ascending/descending order exact.
        constexpr uint32_t pitch = 128, width = 16, height = 4, row_bytes = width * 4;
        const int64_t shifts[] = {
            0, 16, -16, 32, -32, 128, -128,
            128 + 16, -128 - 16, 128 - 16, -128 + 16,
            256 + 4, -256 - 4,
        };
        for (const int64_t shift : shifts) {
            std::vector<uint8_t> data = pattern_bytes(0x2000, 29), expect = data;
            const uint64_t from = a + 0x800, to = uint64_t(int64_t(from) + shift);
            BlitEncoder encoder({buffer_at(a, 0x2000)}, fence_at(a + 0x1ff0));
            encoder.copy_linear_2d(from, to, width, height, pitch, pitch, 4);
            const auto ibs = checked_encode(encoder.batch());
            // CPU snapshot reference for overlapping 2D copy.
            std::vector<uint8_t> snap(size_t(row_bytes) * height);
            for (uint32_t r = 0; r < height; ++r)
                std::memcpy(snap.data() + r * row_bytes, data.data() + (from - a) + r * pitch, row_bytes);
            for (uint32_t r = 0; r < height; ++r)
                std::memcpy(expect.data() + (to - a) + r * pitch, snap.data() + r * row_bytes, row_bytes);
            const uint32_t tag = 0x51;
            std::memcpy(expect.data() + 0x1ff0, &tag, 4);
            std::vector<BlitRegion> regions{{a, data}};
            simulate(ibs, regions);
            REQUIRE(std::memcmp(region_data(regions, a), expect.data(), 0x2000) == 0);
        }
    }
    {
        // Mismatched-pitch strided overlap has no safe row order without scratch staging.
        BlitEncoder encoder({buffer_at(a, 0x4000)}, fence_at(a + 0x3ff0));
        // Refused when the operation is recorded, not when the batch closes.
        REQUIRE(!refusal([&] {
            encoder.copy_linear_2d(a + 0x100, a + 0x120, 16, 4, 128, 96, 4);
        }).empty());
        same(encoder.batch().ops.size(), 0u, "ops after a refusal");
    }
}

// Positional pattern: byte i depends on its index alone, so a reference image
// never needs a second copy.
uint8_t byte_at(size_t index, uint32_t seed)
{
    return uint8_t(((uint32_t(index) * 0x9e3779b1u) >> 13) ^ seed);
}

std::vector<uint8_t> positional_bytes(size_t bytes, uint32_t seed)
{
    std::vector<uint8_t> out(bytes);
    for (size_t i = 0; i < bytes; ++i)
        out[i] = byte_at(i, seed);
    return out;
}

// Times consecutive CP_MEM_TO_MEM packets do not advance by one dword.
size_t dst_gaps(const std::vector<std::vector<uint32_t>>& ibs)
{
    size_t gaps = 0;
    bool previous = false;
    uint64_t at = 0;
    for (const std::vector<uint32_t>& ib : ibs)
        for (const BlitPacket& packet : decoded(ib)) {
            if (packet.kind != BlitPacketKind::MemToMem && packet.kind != BlitPacketKind::Memcpy)
                continue;
            gaps += previous && packet.address != at + 4;
            previous = true;
            at = packet.address + packet.copy_bytes - 4;
        }
    return gaps;
}

// 3048x2032 BGRA8 rows inside a 12288-byte pitch: row by row, padding kept;
// the same image at full pitch is one contiguous copy.
void linear_2d_test()
{
    constexpr uint32_t height = 2032, pitch = 12288;
    constexpr uint64_t image = uint64_t(pitch) * height;
    const uint64_t src = 0x10000000, dst = 0x20000000, slot = 0x30000000;
    for (const uint32_t width : {3048u, 3072u}) {
        const uint32_t row = width * 4;
        std::vector<uint8_t> a = positional_bytes(image, 0x5a), b = positional_bytes(image, 0x27);
        BlitEncoder encoder({buffer_at(src, image), buffer_at(dst, image), buffer_at(slot, 16)},
                            fence_at(slot));
        encoder.copy_linear_2d(src, dst, width, height, pitch, pitch, 4);
        const auto ibs = checked_encode(encoder.batch());
        const PacketCounts counts = count_packets(ibs);
        same(counts.copies, width == pitch / 4 ? (image + kMaxMemcpyBytes - 1) / kMaxMemcpyBytes : height, "2D copy packets");
        same(counts.waited, 0u, "2D waits");
        same(dst_gaps(ibs), width == pitch / 4 ? 0u : height - 1, "row gaps");
        // A strided copy leaves a gap at every row end; the full-pitch one is
        // one contiguous run of dwords.
        std::vector<BlitRegion> regions{{src, a}, {dst, b}, {slot, std::vector<uint8_t>(16)}};
        BlitSimStats stats;
        simulate(ibs, regions, &stats);
        same(stats.copied_dwords, uint64_t(width) * height, "simulated 2D dwords");
        for (uint32_t y = 0; y < height; ++y) {
            const uint8_t* out = region_data(regions, dst) + uint64_t(y) * pitch;
            const uint8_t* in = region_data(regions, src) + uint64_t(y) * pitch;
            REQUIRE(std::memcmp(out, in, row) == 0);
            for (uint32_t x = row; x < pitch; ++x)
                same(out[x], byte_at(uint64_t(y) * pitch + x, 0x27), "untouched padding");
        }
    }
}

// IOVAs above 4 GiB, up to a buffer that ends exactly at 2^48.
void high_iova_test()
{
    const uint64_t a = 0x100001000ull, b = kIovaLimit - 0x10000, slot = a + 0x8000;
    std::vector<uint8_t> data_a = positional_bytes(0x10000, 0x33), data_b = positional_bytes(0x10000, 0x44);
    std::vector<uint8_t> expect_a = data_a, expect_b = data_b;
    BlitEncoder encoder({buffer_at(a, 0x10000), buffer_at(b, 0x10000)}, fence_at(slot));
    encoder.copy_buffer(a, b, 0x1000);
    encoder.copy_buffer(b + 0x8000, a + 0x4000, 0x1000);
    encoder.fill_buffer(b + 0x2000, 0x400, 0x13572468);
    encoder.fill_buffer_bytes(a + 0x6000, 0x20, 0x7e);
    const auto ibs = checked_encode(encoder.batch());
    std::memmove(expect_b.data(), expect_a.data(), 0x1000);
    std::memmove(expect_a.data() + 0x4000, expect_b.data() + 0x8000, 0x1000);
    for (size_t at = 0x2000; at < 0x2400; at += 4) {
        const uint32_t value = 0x13572468u;
        std::memcpy(expect_b.data() + at, &value, 4);
    }
    std::memset(expect_a.data() + 0x6000, 0x7e, 0x20);
    const uint32_t tag = 0x51;
    std::memcpy(expect_a.data() + 0x8000, &tag, 4);
    std::vector<BlitRegion> regions{{a, data_a}, {b, data_b}};
    BlitSimStats stats;
    simulate(ibs, regions, &stats);
    REQUIRE(std::memcmp(region_data(regions, a), expect_a.data(), 0x10000) == 0);
    REQUIRE(std::memcmp(region_data(regions, b), expect_b.data(), 0x10000) == 0);
    same(stats.copied_dwords, 0x800u, "high IOVA dwords");
    // Address words carry the high bits: the copy into b ends at 2^48.
    BlitPacket last = decoded(ibs[0]).back();
    same(last.address, slot, "fence address");
}

void bulk_boundaries_test()
{
    constexpr uint32_t limit = 1048576;
    constexpr uint64_t a = 0x100001000, b = a + 8 * limit;
    for (auto length : {limit - 4, limit, limit + 4, 5 * limit + 28}) {
        BlitEncoder encoder({{a, length}, {b, length}}, fence_at(a));
        encoder.copy_buffer(a, b, length);
        encoder.copy_buffer(b, a, length);
        auto ibs = checked_encode(encoder.batch());
        auto packets = decoded(ibs.front());
        uint32_t offset = 0, drains = 0;
        for (const auto& packet : packets) {
            if (packet.kind == BlitPacketKind::WaitMemWrites) {
                REQUIRE(offset == length);
                ++drains;
                offset = 0;
            }
            if (packet.kind != BlitPacketKind::Memcpy)
                continue;
            REQUIRE(packet.src == (drains ? b : a) + offset);
            REQUIRE(packet.address == (drains ? a : b) + offset);
            REQUIRE(packet.copy_bytes == std::min(limit, length - offset));
            offset += packet.copy_bytes;
        }
        REQUIRE(drains == 1 && offset == length);
        ibs.front()[kPrologueDwords + 1] = limit / 4 + 1;
        REQUIRE(!decode_blit_stream(ibs.front(), {}, packets, nullptr));
        refusal([&] { encoder.copy_buffer(a + 1, b, length - 4); });
        refusal([&] { encoder.copy_buffer(a, b, length - 1); });
    }
}

// 16 MiB in one copy stays byte-exact.
void large_copy_test()
{
    constexpr uint64_t bytes = 16u << 20;
    const uint64_t a = 0x40000000, b = 0x80000000;
    std::vector<uint8_t> src = positional_bytes(bytes, 1), dst(bytes, 0);
    BlitEncoder encoder({buffer_at(a, bytes), buffer_at(b, bytes)}, fence_at(a));
    encoder.copy_buffer(a + 4, b, bytes - 4);
    const auto ibs = checked_encode(encoder.batch());
    const uint64_t dwords = (bytes - 4) / 4;
    same(ibs.size(), 1u, "IB count");
    same(count_packets(ibs).copies, 16u, "16 bounded bulk copies");
    std::vector<BlitRegion> regions{{a, src}, {b, dst}};
    BlitSimStats stats;
    simulate(ibs, regions, &stats);
    REQUIRE(std::memcmp(region_data(regions, b), region_data(regions, a) + 4, bytes - 4) == 0);
    same(stats.copied_dwords, dwords, "copied dwords");
    uint32_t tag = 0;
    std::memcpy(&tag, region_data(regions, a), 4);
    same(tag, 0x51u, "fence slot");
}

// The minimum budget: one 1024-dword fill packet per IB, clean splits.
void budget_test()
{
    const uint64_t a = 0x100000;
    BlitEncoder encoder({buffer_at(a, 0x10000)}, fence_at(a + 0xff00), kMinIbDwords);
    encoder.copy_buffer(a + 0x100, a + 0x8000, 680);
    encoder.fill_buffer(a + 0x2000, 4120, 0x600df00d);
    const auto ibs = checked_encode(encoder.batch());
    same(ibs.size(), 2u, "IB count");
    const PacketCounts counts = count_packets(ibs);
    REQUIRE(counts.fills == std::vector<size_t>({1018, 12}));
    // Every IB reserves the seven fence dwords; a wait-only IB leaves them out.
    same(ibs.front().size(), size_t(kMinIbDwords) - (kEpilogueDwords - 1), "first IB size");
    std::vector<BlitRegion> regions{{a, std::vector<uint8_t>(0x10000)}};
    simulate(ibs, regions);
    const uint8_t* data = region_data(regions, a);
    for (size_t at = 0x2000; at < 0x2000 + 4120; at += 4) {
        uint32_t value = 0;
        std::memcpy(&value, data + at, 4);
        same(value, 0x600df00du, "split fill value");
    }
    same(data[0x2000 + 4120], 0, "byte after the fill");

    // Overlapping 1000-dword copy stays on directional CP_MEM_TO_MEM and splits cleanly.
    BlitEncoder copies({buffer_at(a, 0x10000)}, fence_at(a + 0xff00), kMinIbDwords);
    copies.copy_buffer(a, a + 4, 4000);
    const auto split = checked_encode(copies.batch());
    same(split.size(), 6u, "IB count");
    same(count_packets(split).copies, 1000u, "split copies");

    // Strided 2D copy with 200 rows splits its CP_MEMCPY packets cleanly across IBs.
    BlitEncoder rows({buffer_at(a, 0x10000)}, fence_at(a + 0xff00), kMinIbDwords);
    rows.copy_linear_2d(a, a + 0x8000, 4, 200, 32, 32, 4);
    const auto row_split = checked_encode(rows.batch());
    same(row_split.size(), 2u, "strided 2D IB count");
    same(count_packets(row_split).copies, 200u, "strided 2D CP_MEMCPY count");
}

// Every single-bit flip of a multi-op IB (and of a multi-IB batch) is refused.
void fuzz_test()
{
    const BlitBatch batch = mixed_batch();
    const std::vector<std::vector<uint32_t>> ibs = checked_encode(batch);
    std::vector<uint32_t> words = ibs[0];
    size_t decode_refused = 0, grammar_refused = 0, encoding_refused = 0;
    for (size_t w = 0; w < words.size(); ++w) {
        for (uint32_t bit = 0; bit < 32; ++bit) {
            words[w] ^= 1u << bit;
            std::string error;
            std::vector<BlitPacket> packets;
            if (!decode_blit_stream(words, batch.buffers, packets, &error))
                ++decode_refused;
            else if (!check_blit_grammar(packets, BlitIbRole::Final, batch.fence, &error))
                ++grammar_refused;
            else
                ++encoding_refused;
            if (validate_blit_stream(words, batch, 0, &error))
                throw std::runtime_error("flip at word " + std::to_string(w) + " bit " +
                                         std::to_string(bit) + " was accepted");
            words[w] ^= 1u << bit;
        }
    }
    const size_t flips = words.size() * 32;
    same(decode_refused + grammar_refused + encoding_refused, flips, "flips");
    REQUIRE(decode_refused != 0 && grammar_refused != 0 && encoding_refused != 0);
    REQUIRE(validate_blit_stream(words, batch, 0));
    std::cout << "fuzz ib_words=" << words.size() << " flips=" << flips
              << " decode=" << decode_refused << " grammar=" << grammar_refused
              << " encoding=" << encoding_refused << '\n';

    const uint64_t a = 0x100000;
    BlitBatch split;
    split.buffers = {buffer_at(a, 0x10000)};
    split.fence = fence_at(a + 0xff00);
    split.max_ib_dwords = kMinIbDwords;
    split.ops = {copy_op(a + 0x100, a + 0x104, 680), fill_op(a + 0x2000, 4120, 0x600df00d),
                 copy_op(a + 0x5000, a + 0xa000, 96)};
    const std::vector<std::vector<uint32_t>> parts = checked_encode(split);
    REQUIRE(parts.size() > 2);
    size_t part_flips = 0;
    for (size_t i = 0; i < parts.size(); ++i) {
        std::vector<uint32_t> part = parts[i];
        for (size_t w = 0; w < part.size(); ++w) {
            for (uint32_t bit = 0; bit < 32; ++bit) {
                part[w] ^= 1u << bit;
                std::string error;
                if (validate_blit_stream(part, split, i, &error))
                    throw std::runtime_error("IB " + std::to_string(i) + " flip at word " +
                                             std::to_string(w) + " bit " + std::to_string(bit) +
                                             " was accepted");
                part[w] ^= 1u << bit;
                ++part_flips;
            }
        }
    }
    std::cout << "fuzz batch_ibs=" << parts.size() << " flips=" << part_flips << '\n';
}

// Out-of-range, overflow, alignment and frame refusals leave the encoder as it was.
void refusal_test()
{
    const uint64_t a = 0x100000, b = 0x200000;
    const std::vector<BlitBuffer> buffers{buffer_at(a, 0x10000), buffer_at(b, 0x10000)};
    const auto copy_refused = [&](uint64_t src, uint64_t dst, uint64_t bytes) {
        BlitEncoder encoder(buffers, fence_at(a));
        encoder.fill_buffer(a + 0x4000, 4, 1);
        REQUIRE(!refusal([&] { encoder.copy_buffer(src, dst, bytes); }).empty());
        same(encoder.batch().ops.size(), 1u, "ops after a refusal");
    };
    copy_refused(a, b, 0);                               // empty
    copy_refused(a, b, 3);                               // not whole dwords
    copy_refused(a + 1, b, 4);                           // unaligned source
    copy_refused(a, b + 2, 8);                           // unaligned destination
    copy_refused(0, b, 4);                               // null address
    copy_refused(0x180000, b, 4);                        // between the bound buffers
    copy_refused(a - 4, b, 4);                           // below the buffer
    copy_refused(a, b + 0x10000, 4);                     // one dword past the end
    copy_refused(b + 0xfffc, a, 8);                      // straddles the end
    copy_refused(kIovaLimit, b, 4);                      // at 2^48
    copy_refused(kIovaLimit - 4, b, 8);                  // crosses 2^48
    copy_refused(a, b, UINT64_MAX - 3);                  // length overflow

    const auto fill_refused = [&](uint64_t dst, uint64_t bytes) {
        BlitEncoder encoder(buffers, fence_at(a));
        REQUIRE(!refusal([&] { encoder.fill_buffer(dst, bytes, 1); }).empty());
        same(encoder.batch().ops.size(), 0u, "ops after a refusal");
    };
    fill_refused(a, 0);
    fill_refused(a, 6);
    fill_refused(a + 4, 0x10000);                        // past the end
    fill_refused(a + 2, 4);
    fill_refused(0x180000, 4);

    const auto linear_refused = [&](uint64_t src, uint64_t dst, uint32_t width, uint32_t height,
                                    uint32_t src_pitch, uint32_t dst_pitch, uint32_t bpp) {
        BlitEncoder encoder(buffers, fence_at(a));
        REQUIRE(!refusal([&] {
            encoder.copy_linear_2d(src, dst, width, height, src_pitch, dst_pitch, bpp);
        }).empty());
        same(encoder.batch().ops.size(), 0u, "ops after a refusal");
    };
    linear_refused(a, b, 16, 4, 64, 64, 3);              // no 3-byte pixels
    linear_refused(a, b, 16, 4, 64, 64, 0);
    linear_refused(a, b, 0, 4, 64, 64, 4);               // empty extent
    linear_refused(a, b, 16, 0, 64, 64, 4);
    linear_refused(a, b, 3, 4, 64, 64, 1);               // 3-byte rows
    linear_refused(a, b, 16, 4, 32, 64, 4);              // source pitch below the row
    linear_refused(a, b, 16, 4, 64, 32, 4);              // destination pitch below the row
    linear_refused(a, b, 16, 4, 12290, 64, 4);           // unaligned pitch
    linear_refused(a, b, 3072, 2048, 12288, 12288, 4);   // 25 MiB out of a 64 KiB buffer
    linear_refused(a, b, 16, kMaxPitch / 64 + 1, 64, 64, 4);
    linear_refused(a, b, kMaxDimension + 1, 1, 0x800000, 64, 1);

    const auto frame_refused = [&](std::vector<BlitBuffer> bound, BlitFence fence, uint32_t budget) {
        REQUIRE(!refusal([&] { BlitEncoder encoder(std::move(bound), fence, budget); }).empty());
    };
    frame_refused({buffer_at(a, 0x20000), buffer_at(a + 0x18000, 0x10000)}, fence_at(a), kMaxIbDwords);
    frame_refused({buffer_at(0, 0x10000)}, fence_at(a), kMaxIbDwords);
    frame_refused({buffer_at(a + 2, 0x10000)}, fence_at(a), kMaxIbDwords);
    frame_refused({buffer_at(a, 0)}, fence_at(a), kMaxIbDwords);
    frame_refused({buffer_at(kIovaLimit - 0x10000, 0x10004)}, fence_at(a), kMaxIbDwords);
    frame_refused({buffer_at(a, 0x10000)}, fence_at(0x180000), kMaxIbDwords);
    frame_refused({buffer_at(a, 0x10000)}, fence_at(a + 2), kMaxIbDwords);
    frame_refused({buffer_at(a, 0x10000)}, fence_at(a, 0), kMaxIbDwords);
    frame_refused({buffer_at(a, 0x10000)}, fence_at(a), kMinIbDwords - 1);
    frame_refused({buffer_at(a, 0x10000)}, fence_at(a), kMaxIbDwords + 1);
    // The plan API refuses the same batch.
    BlitBatch batch;
    batch.buffers = {buffer_at(a, 0x10000)};
    batch.fence = fence_at(a);
    batch.ops = {copy_op(a, b, 4)};
    REQUIRE(!refusal([&] { encode_blit_batch(batch); }).empty());

    // The limit itself: a range may end at 2^48 and never cross it.
    REQUIRE(valid_iova_range(kIovaLimit - 4, 4));
    REQUIRE(!valid_iova_range(kIovaLimit - 4, 8));
    REQUIRE(!valid_iova_range(kIovaLimit - 0x1000, 0x1004));
    {
        BlitEncoder encoder(buffers, fence_at(a));
        const std::string why = refusal([&] { encoder.copy_linear_2d(a, b, 3, 4, 64, 64, 1); });
        REQUIRE(why.find("width must be a multiple of 4") != std::string::npos);
    }
}

// A -> B then B -> A: the second single-dword copy reads what the first wrote.
// Prologue 0..4, first CP_MEM_TO_MEM 5..10, second CP_MEM_TO_MEM 11..16, then
// CP_WAIT_FOR_IDLE at 17, CACHE_FLUSH7 at 18..19, and the CACHE_CLEAN fence at
// 20..24 (header, event word, address low and high, tag).
std::vector<uint32_t> hazarded_ib(BlitBatch& batch)
{
    const uint64_t a = 0x100000, b = 0x200000;
    batch = BlitBatch{};
    batch.buffers = {buffer_at(a, 0x10000), buffer_at(b, 0x10000)};
    batch.fence = fence_at(a + 0x8000);
    batch.ops = {copy_op(a, b, 4), copy_op(b, a + 0x100, 4)};
    return checked_encode(batch)[0];
}

const std::vector<BlitBuffer> two_buffers{buffer_at(0x100000, 0x10000),
                                          buffer_at(0x200000, 0x10000)};

// decode_blit_stream on a hand-assembled packet.
bool decodes(std::span<const uint32_t> words, std::string* error = nullptr)
{
    std::vector<BlitPacket> packets;
    return decode_blit_stream(words, two_buffers, packets, error);
}

bool decodes(std::initializer_list<uint32_t> words, std::string* error = nullptr)
{
    return decodes(std::span<const uint32_t>(words.begin(), words.size()), error);
}

void grammar_negative_test()
{
    BlitBatch batch;
    const std::vector<uint32_t> base = hazarded_ib(batch);
    same(base.size(), 25u, "base IB");
    REQUIRE(validate_blit_stream(base, batch, 0));
    const auto refused = [&](std::vector<uint32_t> words, const char* needle) {
        std::string error = "unset";
        if (validate_blit_stream(words, batch, 0, &error))
            throw std::runtime_error(std::string("accepted a bad stream, wanted: ") + needle);
        if (error.find(needle) == std::string::npos)
            throw std::runtime_error(std::string("wanted '") + needle + "', got '" + error + "'");
    };
    {
        auto w = base; w[1] = 0x00000002; refused(w, "must select BR alone");          // BV
        w = base; w[1] = 0x08000003; refused(w, "must select BR alone");               // BOTH
        w = base; w[1] = 0x88000001; refused(w, "must select BR alone");               // + SYNC
        w = base; w[3] = kEventCacheFlush7; refused(w, "prologue");
        w = base; w[3] = kEventCacheClean; refused(w, "prologue");
        w = base; w[4] = pkt7_header(kOpcodeWaitMemWrites, 0); refused(w, "prologue");
        w = base; w[0] = pkt7_header(kOpcodeWaitForIdle, 0); w.erase(w.begin() + 1);
        refused(w, "prologue");
        w = base; w.erase(w.begin() + 17); refused(w, "epilogue");                      // no WFI
        w = base; w.erase(w.begin() + 18, w.begin() + 20); refused(w, "epilogue");      // no flush
        w = base; w[19] = kEventCacheInvalidate7; refused(w, "epilogue must end");
        w = base; w.back() ^= 1u; refused(w, "epilogue");                             // tag
        w = base; w[21] = kEventCacheClean | kEventWriteEnabled | (1u << 31);
        refused(w, "event word is outside");                                           // IRQ
        w = base; w[22] = 0x00108004; refused(w, "epilogue must end");                 // slot moved
        w = base; w[22] = 0x00180000; refused(w, "leaves every bound buffer");
        w = base; w[22] = 0x00108002; refused(w, "event writeback address is invalid");
        w = base; w[23] = 0x00010000; refused(w, "event writeback address is invalid"); // 2^48
        w = base; w.push_back(pkt7_header(kOpcodeWaitForIdle, 0)); refused(w, "epilogue");   // trailing
        w = base; w.resize(5); refused(w, "shorter");
        w = base; w.erase(w.begin(), w.begin() + 5); refused(w, "prologue");         // no prologue
    }
    {
        // The second copy must wait for the first one's writes.
        auto w = base; w[12] = 0; refused(w, "without WAIT_FOR_MEM_WRITES");
        w = base; w[12] = 2; refused(w, "flags are outside");                          // NEG_B
        w = base; w[12] = 1; refused(w, "flags are outside");                          // NEG_A
        w = base; w[12] = 1u << 29; refused(w, "flags are outside");                   // DOUBLE
        w = base; w[12] = 1u << 31; refused(w, "flags are outside");                   // UNK31
        w = base; w[12] = 0;
        w.insert(w.begin() + 11, pkt7_header(kOpcodeWaitMemWrites, 0));                 // explicit wait
        {
            std::vector<BlitPacket> packets = decoded(w);
            REQUIRE(check_blit_grammar(packets, BlitIbRole::Final, batch.fence));
            refused(w, "IB has 26 dwords");                    // valid, but not the plan's
        }
        // First copy packet at word 5: flags 6, destination 7..8, source 9..10.
        w = base; w[7] = 0x00200001; refused(w, "address is invalid");                 // unaligned
        w = base; w[7] = 0x00180000; refused(w, "leaves every bound buffer");
        w = base; w[8] = 0x00010000; refused(w, "address is invalid");                 // 2^48
        w = base; w[9] = 0; w[10] = 0; refused(w, "address is invalid");               // null source
        w = base; w[5] = pkt7_header(kOpcodeMemToMem, 7); refused(w, "5-dword");
        w = base; w[5] = pkt4_header(0x1234, 2); refused(w, "register write");
        w = base; w[5] = pkt7_header(kOpcodeNop, 0); refused(w, "opcode is outside");
        w = base; w[5] = 0x30000000; refused(w, "not PKT7");
        w = base; w[5] ^= 1u << 15; refused(w, "parity or reserved bits");
        w = base; w.resize(10); refused(w, "truncated");
        w = base; w.insert(w.begin() + 11, pkt7_header(kOpcodeThreadControl, 1));
        w.insert(w.begin() + 12, kThreadControlBlit);
        refused(w, "control packet sits inside the body");
        w = base; w.insert(w.begin() + 11, pkt7_header(kOpcodeEventWrite7, 1));
        w.insert(w.begin() + 12, kEventCacheFlush7);
        refused(w, "control packet sits inside the body");
        // Roles: the closing IB is not an intermediate one, nor the reverse.
        const std::vector<BlitPacket> packets = decoded(base);
        REQUIRE(!check_blit_grammar(packets, BlitIbRole::Intermediate, batch.fence));
        BlitBatch split;
        split.buffers = {buffer_at(0x100000, 0x10000)};
        split.fence = fence_at(0x10ff00);
        split.max_ib_dwords = kMinIbDwords;
        split.ops = {fill_op(0x102000, 4120, 0x600df00d)};
        const auto parts = checked_encode(split);
        REQUIRE(parts.size() > 1);
        REQUIRE(!check_blit_grammar(decoded(parts.front()), BlitIbRole::Final, split.fence));
        REQUIRE(validate_blit_stream(parts.front(), split, 0));
        REQUIRE(!validate_blit_stream(parts.back(), split, 0));
        REQUIRE(!validate_blit_stream(parts.front(), split, parts.size()));
    }
    {
        // Packet shapes the decoder takes on its own.
        const uint64_t b = 0x200000;
        std::string error;
        REQUIRE(!decodes({pkt7_header(kOpcodeMemWrite, 2), uint32_t(b), 0}, &error));
        REQUIRE(error.find("CP_MEM_WRITE size") != std::string::npos);
        std::vector<uint32_t> big{pkt7_header(kOpcodeMemWrite, 2 + kFillDwordsPerPacket + 1),
                                  uint32_t(b), 0};
        big.resize(3 + kFillDwordsPerPacket + 1);
        REQUIRE(!decodes(big, &error));
        REQUIRE(!decodes({pkt7_header(kOpcodeMemWrite, 4), uint32_t(b + 0xfffc), 0, 1, 2}, &error));
        REQUIRE(decodes({pkt7_header(kOpcodeMemWrite, 3), uint32_t(b + 0xfffc), 0, 1}));
        REQUIRE(!decodes({pkt7_header(kOpcodeThreadControl, 0)}));
        REQUIRE(!decodes({pkt7_header(kOpcodeThreadControl, 2), kThreadControlBlit, 0}));
        REQUIRE(!decodes({pkt7_header(kOpcodeWaitForIdle, 1), 0}));
        REQUIRE(!decodes({pkt7_header(kOpcodeEventWrite7, 1), kEventCacheClean | kEventWriteEnabled}));
        REQUIRE(!decodes({pkt7_header(kOpcodeEventWrite7, 1), kEventCacheFlush7 | (1u << 31)}));
        REQUIRE(!decodes({pkt7_header(kOpcodeEventWrite7, 1), kEventCacheInvalidate7 | (1u << 24)}));
        REQUIRE(!decodes({pkt7_header(kOpcodeEventWrite7, 1), 0x10}));
        REQUIRE(!decodes({pkt7_header(kOpcodeEventWrite7, 2), kEventCacheClean | kEventWriteEnabled, 0}));
        REQUIRE(!decodes({pkt7_header(kOpcodeEventWrite7, 4), kEventCacheFlush7 | kEventWriteEnabled,
                          uint32_t(b), 0, 1}));
        REQUIRE(!decodes({pkt7_header(kOpcodeEventWrite7, 4), kEventCacheClean | kEventWriteEnabled,
                          uint32_t(b + 2), 0, 1}));
        REQUIRE(decodes({pkt7_header(kOpcodeEventWrite7, 4), kEventCacheClean | kEventWriteEnabled,
                         uint32_t(b), 0, 1}));
        // A write that would cross 2^48 is not an address; one that ends there is.
        std::vector<BlitPacket> at_limit;
        const std::vector<uint32_t> crossing{pkt7_header(kOpcodeMemWrite, 4), 0xfffffffcu, 0xffffu,
                                             1, 2};
        REQUIRE(!decode_blit_stream(crossing, {}, at_limit, &error));
        REQUIRE(error.find("address is invalid") != std::string::npos);
        const std::vector<uint32_t> ending{pkt7_header(kOpcodeMemWrite, 3), 0xfffffffcu, 0xffffu, 1};
        REQUIRE(decode_blit_stream(ending, {}, at_limit, &error));
    }
}

// A read waits for an earlier write it touches anywhere, the first dword of
// a merged span included, and for nothing else.
void hazard_test()
{
    const uint64_t a = 0x100000, b = 0x200000, c = 0x300000;
    BlitEncoder encoder({buffer_at(a, 0x1000), buffer_at(b, 0x1000), buffer_at(c, 0x1000)},
                        fence_at(a + 0xf00));
    encoder.copy_buffer(a, b, 12);
    encoder.copy_buffer(b, c, 4);              // first dword of the span above
    encoder.copy_buffer(b + 4, c + 4, 4);
    encoder.copy_buffer(b + 8, c + 8, 4);      // last dword
    encoder.copy_buffer(a + 0x100, c + 0x100, 4);
    encoder.fill_buffer(b + 0x100, 0x10, 7);
    encoder.copy_buffer(b + 0x100, c + 0x200, 4);   // first dword of the fill
    encoder.copy_buffer(a + 0x104, c + 0x204, 4);
    const auto ibs = checked_encode(encoder.batch());
    const std::vector<BlitPacket> packets = decoded(ibs[0]);
    std::vector<uint8_t> waited;
    size_t memcpy_count = 0;
    for (const BlitPacket& packet : packets) {
        if (packet.kind == BlitPacketKind::Memcpy)
            ++memcpy_count;
        else if (packet.kind == BlitPacketKind::MemToMem)
            waited.push_back(packet.waited);
    }
    // 1 CP_MEMCPY (12 B), then 1 + 1 + 1 + 1 4-byte copies, one fill, then 1 + 1 4-byte copies.
    same(memcpy_count, 1u, "initial 12-byte CP_MEMCPY");
    REQUIRE(waited == std::vector<uint8_t>({1, 1, 1, 0, 1, 0}));

    // The wait flag removed from the first-dword read is a dataflow fault.
    std::vector<uint32_t> words = ibs[0];
    for (const BlitPacket& packet : packets) {
        if (packet.kind == BlitPacketKind::MemToMem && packet.waited) {
            words[packet.header_word + 1] = 0;
            break;
        }
    }
    std::string error;
    if (validate_blit_stream(words, encoder.batch(), 0, &error))
        throw std::runtime_error("accepted an unwaited read of the first written dword");
    REQUIRE(error.find("without WAIT_FOR_MEM_WRITES") != std::string::npos);

    // A dependent CP_MEMCPY needs the whole ROQ read barrier in order:
    // removing any of its three packets, or reordering them, is a dataflow
    // fault (the lone CP_WAIT_MEM_WRITES read old bytes on A830).
    BlitEncoder dep({buffer_at(a, 0x1000), buffer_at(b, 0x1000), buffer_at(c, 0x1000)},
                    fence_at(a + 0xf00));
    dep.copy_buffer(a, b, 16);
    dep.copy_buffer(b, c, 16);
    const std::vector<uint32_t> dep_words = checked_encode(dep.batch())[0];
    const auto dep_packets = decoded(dep_words);
    size_t barrier_at = 0;
    for (const BlitPacket& p : dep_packets) {
        if (p.kind == BlitPacketKind::WaitMemWrites) {
            barrier_at = p.header_word;
            break;
        }
    }
    REQUIRE(barrier_at);
    REQUIRE(dep_words[barrier_at + 1] == pkt7_header(kOpcodeWaitForIdle, 0));
    REQUIRE(dep_words[barrier_at + 2] == pkt7_header(kOpcodeWaitForMe, 0));
    for (size_t drop = 0; drop < 3; ++drop) {
        auto mutant = dep_words;
        mutant.erase(mutant.begin() + barrier_at + drop);
        REQUIRE(!validate_blit_stream(mutant, dep.batch(), 0, &error));
        REQUIRE(error.find("without the ROQ read barrier") != std::string::npos);
    }
    {
        auto mutant = dep_words;   // CP_WAIT_FOR_ME before CP_WAIT_FOR_IDLE
        std::swap(mutant[barrier_at + 1], mutant[barrier_at + 2]);
        REQUIRE(!validate_blit_stream(mutant, dep.batch(), 0, &error));
        REQUIRE(error.find("without the ROQ read barrier") != std::string::npos);
    }
}

void simulator_fault_test()
{
    const uint64_t a = 0x100000, b = 0x200000, slot = 0x300000;
    BlitEncoder encoder({buffer_at(a, 0x100), buffer_at(b, 0x100), buffer_at(slot, 16)},
                        fence_at(slot));
    encoder.copy_buffer(a, b, 0x40);
    const auto ibs = checked_encode(encoder.batch());
    std::string error;
    std::vector<BlitRegion> no_target{{a, std::vector<uint8_t>(0x100)}};
    REQUIRE(!simulate_blit_stream(ibs, no_target, nullptr, &error));
    REQUIRE(error.find("CP_MEM_TO_MEM fault") != std::string::npos);
    std::vector<BlitRegion> short_source{{a, std::vector<uint8_t>(0x20)},
                                         {b, std::vector<uint8_t>(0x100)}};
    REQUIRE(!simulate_blit_stream(ibs, short_source, nullptr, &error));
    std::vector<BlitRegion> no_fence{{a, std::vector<uint8_t>(0x100)},
                                     {b, std::vector<uint8_t>(0x100)}};
    REQUIRE(!simulate_blit_stream(ibs, no_fence, nullptr, &error));
    REQUIRE(error.find("fence write fault") != std::string::npos);
    std::vector<uint32_t> broken = ibs[0];
    broken[5] = pkt7_header(kOpcodeMemToMem, 7);
    REQUIRE(!simulate_blit_stream({broken}, no_fence, nullptr, &error));
    std::vector<BlitRegion> whole{{a, std::vector<uint8_t>(0x100)}, {b, std::vector<uint8_t>(0x100)},
                                  {slot, std::vector<uint8_t>(16)}};
    simulate(ibs, whole);
}

void empty_batch_test()
{
    const uint64_t a = 0x100000;
    BlitEncoder encoder({buffer_at(a, 0x1000)}, fence_at(a));
    const auto ibs = checked_encode(encoder.batch());
    same(ibs.size(), 1u, "IB count");
    same(ibs[0].size(), size_t(kPrologueDwords + kEpilogueDwords), "fence-only IB");
    std::vector<BlitRegion> regions{{a, std::vector<uint8_t>(0x1000)}};
    BlitSimStats stats;
    simulate(ibs, regions, &stats);
    same(stats.fences, 1u, "fence writes");
    same(stats.copied_dwords + stats.filled_dwords, 0u, "no data moved");
    // Only the closing IB of a split batch carries the fence.
    BlitBatch split;
    split.buffers = {buffer_at(a, 0x10000)};
    split.fence = fence_at(a + 0xff00);
    split.max_ib_dwords = kMinIbDwords;
    split.ops = {fill_op(a + 0x2000, 4120, 0x600df00d)};
    const auto parts = checked_encode(split);
    REQUIRE(parts.size() > 1);
    for (size_t i = 0; i + 1 < parts.size(); ++i) {
        size_t fences = 0;
        for (const BlitPacket& packet : decoded(parts[i]))
            fences += packet.kind == BlitPacketKind::Event && packet.write_enabled;
        same(fences, 0u, "fences before the last IB");
    }
}

// Narrow strided 2D repacks (< 4096 bytes/row, e.g. 500x500 or 192x233 BGRA8)
// and small non-overlapping copies (>= 8 B) must use CP_MEMCPY instead of
// per-dword CP_MEM_TO_MEM, keeping 1-MiB linear repacks in a single IB.
void narrow_linear_2d_uses_memcpy_test()
{
    struct Shape {
        uint32_t width, height, bpp, src_pitch, dst_pitch;
    };
    const Shape shapes[] = {
        {500, 500, 4, 2000, 2048},
        {250, 250, 4, 1000, 1024},
        {192, 233, 4, 768, 832},
        {2, 6, 4, 8, 64},       // minimum 2-dword CP_MEMCPY row (width_bytes == 8)
        {3, 4, 4, 12, 64},      // odd dword count (3 dwords)
        {1023, 3, 4, 4092, 4160}, // just below the old 4096-byte cutoff
    };
    for (const Shape& s : shapes) {
        const uint64_t src_bytes = uint64_t(s.src_pitch) * s.height;
        const uint64_t dst_bytes = uint64_t(s.dst_pitch) * s.height;
        const uint64_t src = 0x10000000, dst = 0x20000000, slot = 0x30000000;
        BlitEncoder encoder({buffer_at(src, src_bytes), buffer_at(dst, dst_bytes), buffer_at(slot, 16)},
                            fence_at(slot), 65536);
        encoder.copy_linear_2d(src, dst, s.width, s.height, s.src_pitch, s.dst_pitch, s.bpp);
        const auto ibs = checked_encode(encoder.batch());
        same(ibs.size(), 1u, "narrow 2D repack IB count");
        size_t memcpy_pkts = 0, m2m_pkts = 0;
        for (const BlitPacket& p : decoded(ibs[0])) {
            memcpy_pkts += (p.kind == BlitPacketKind::Memcpy);
            m2m_pkts += (p.kind == BlitPacketKind::MemToMem);
        }
        same(memcpy_pkts, size_t(s.height), "one CP_MEMCPY per row");
        same(m2m_pkts, 0u, "zero per-dword CP_MEM_TO_MEM packets");
        if (s.height <= 233) {
            std::vector<uint8_t> a = positional_bytes(src_bytes, 0x31);
            std::vector<uint8_t> b = positional_bytes(dst_bytes, 0x77);
            std::vector<BlitRegion> regions{{src, a}, {dst, b}, {slot, std::vector<uint8_t>(16)}};
            BlitSimStats stats;
            simulate(ibs, regions, &stats);
            same(stats.copied_dwords, uint64_t(s.width) * s.height * s.bpp / 4, "copied dwords");
            const uint32_t row_bytes = s.width * s.bpp;
            for (uint32_t y = 0; y < s.height; ++y) {
                const uint8_t* out = region_data(regions, dst) + uint64_t(y) * s.dst_pitch;
                const uint8_t* in = region_data(regions, src) + uint64_t(y) * s.src_pitch;
                REQUIRE(std::memcmp(out, in, row_bytes) == 0);
                for (uint32_t x = row_bytes; x < s.dst_pitch; ++x)
                    same(out[x], byte_at(uint64_t(y) * s.dst_pitch + x, 0x77), "untouched padding");
            }
        }
    }
    // Single-dword (4 B) copies stay on CP_MEM_TO_MEM; 2-dword (8 B) uses CP_MEMCPY.
    {
        const uint64_t a = 0x100000, b = 0x200000, slot = 0x300000;
        BlitEncoder encoder({buffer_at(a, 0x1000), buffer_at(b, 0x1000), buffer_at(slot, 16)},
                            fence_at(slot));
        encoder.copy_linear_2d(a, b, 1, 3, 16, 64, 4);      // 4 B/row -> 3 CP_MEM_TO_MEM
        encoder.copy_buffer(b, a + 0x100, 8);               // 8 B dependent -> ROQ read barrier + CP_MEMCPY
        const auto ibs = checked_encode(encoder.batch());
        const auto packets = decoded(ibs[0]);
        size_t m2m = 0, memcpy_pkts = 0, waits = 0, me = 0;
        for (const BlitPacket& p : packets) {
            m2m += (p.kind == BlitPacketKind::MemToMem);
            memcpy_pkts += (p.kind == BlitPacketKind::Memcpy);
            waits += (p.kind == BlitPacketKind::WaitMemWrites);
            me += (p.kind == BlitPacketKind::WaitForMe);
        }
        same(m2m, 3u, "4-byte rows keep CP_MEM_TO_MEM");
        same(memcpy_pkts, 1u, "8-byte copy uses CP_MEMCPY");
        same(waits, 1u, "dependent narrow CP_MEMCPY drains the writes");
        same(me, 1u, "dependent narrow CP_MEMCPY waits for the SQE queue");
        same(packets[6].kind, BlitPacketKind::WaitMemWrites, "barrier write drain");
        same(packets[7].kind, BlitPacketKind::WaitForIdle, "barrier idle");
        same(packets[8].kind, BlitPacketKind::WaitForMe, "barrier ME");
        same(packets[9].kind, BlitPacketKind::Memcpy, "barrier precedes the read");
    }
}

// Byte ranges written since the last read barrier, for the dataflow tests.
struct IntervalSet {
    std::vector<std::pair<uint64_t, uint64_t>> ranges;
    void add(uint64_t at, uint64_t bytes) { ranges.emplace_back(at, at + bytes); }
    void clear() { ranges.clear(); }
    bool touches(uint64_t at, uint64_t bytes) const
    {
        for (const auto& [start, end] : ranges)
            if (at < end && start < at + bytes)
                return true;
        return false;
    }
};

// Dawn's writeBuffer followed by a readback copy in one blit encoder (D07):
// staging -> buffer, then buffer -> readback, for every WGSL buffer size the
// layout test uses (scalar through arrays of mat4x3), at offset 0 and inside
// a larger buffer, plus a fill read back (lazy clear) and a staged chain.
// Every read of a byte written earlier in the IB is a 4-byte CP_MEM_TO_MEM
// with its wait flag or a CP_MEMCPY behind the complete ROQ read barrier.
void write_then_read_test()
{
    const uint64_t staging = 0x100000, buffer = 0x200000, readback = 0x300000, slot = 0x400000;
    const auto barrier_before_reads = [](const std::vector<BlitPacket>& packets) {
        IntervalSet written;
        for (size_t i = 3; i < packets.size(); ++i) {
            const BlitPacket& p = packets[i];
            if (p.kind == BlitPacketKind::Memcpy && written.touches(p.src, p.copy_bytes)) {
                REQUIRE(i >= 6 && packets[i - 3].kind == BlitPacketKind::WaitMemWrites &&
                        packets[i - 2].kind == BlitPacketKind::WaitForIdle &&
                        packets[i - 1].kind == BlitPacketKind::WaitForMe);
                written.clear();
            }
            if (p.kind == BlitPacketKind::MemToMem && written.touches(p.src, 4))
                REQUIRE(p.waited);
            if (p.kind == BlitPacketKind::Memcpy || p.kind == BlitPacketKind::MemToMem)
                written.add(p.address, p.copy_bytes);
            else if (p.kind == BlitPacketKind::MemWrite)
                written.add(p.address, 4 * uint64_t(p.data.size()));
        }
    };
    const uint32_t sizes[] = {4, 8, 12, 16, 24, 32, 48, 64, 72, 96, 128, 144, 192, 4096, 65536};
    for (const uint32_t size : sizes) {
        for (const uint32_t offset : {0u, 16u, 256u}) {
            BlitEncoder encoder({buffer_at(staging, 0x20000), buffer_at(buffer, 0x20000),
                                 buffer_at(readback, 0x20000), buffer_at(slot, 16)},
                                fence_at(slot));
            encoder.copy_buffer(staging + 0x40, buffer + offset, size);   // writeBuffer
            encoder.copy_buffer(buffer + offset, readback, size);         // readback expectation
            encoder.fill_buffer_bytes(buffer + 0x10000, size, 0x01);      // lazy (nonzero) clear
            encoder.copy_buffer(buffer + 0x10000, readback + 0x10000, size);
            const auto ibs = checked_encode(encoder.batch());
            for (const auto& ib : ibs)
                barrier_before_reads(decoded(ib));
            std::vector<BlitRegion> regions{{staging, pattern_bytes(0x20000, 3)},
                                            {buffer, std::vector<uint8_t>(0x20000)},
                                            {readback, std::vector<uint8_t>(0x20000, 0xff)},
                                            {slot, std::vector<uint8_t>(16)}};
            const std::vector<uint8_t> source = regions[0].bytes;
            std::string error;
            REQUIRE(simulate_blit_stream(ibs, regions, nullptr, &error));
            for (uint32_t i = 0; i < size; ++i) {
                same(regions[2].bytes[i], source[0x40 + i], "readback of the written bytes");
                same(regions[2].bytes[0x10000 + i], uint8_t(1), "readback of the fill");
            }
            if (size < 0x10000)
                same(regions[2].bytes[size], uint8_t(0xff), "readback past the copy");
        }
    }
}

const struct {
    const char* name;
    void (*run)();
} tests[] = {
    {"header-parity", header_parity_test},
    {"opcode-constants", opcode_constants_test},
    {"stream-shape", stream_shape_test},
    {"copy-and-fill", copy_and_fill_test},
    {"overlap", overlap_test},
    {"linear-2d", linear_2d_test},
    {"narrow-linear-2d-memcpy", narrow_linear_2d_uses_memcpy_test},
    {"write-then-read", write_then_read_test},
    {"high-iova", high_iova_test},
    {"bulk-boundaries", bulk_boundaries_test},
    {"large-copy", large_copy_test},
    {"budget", budget_test},
    {"hazard", hazard_test},
    {"fuzz", fuzz_test},
    {"refusal", refusal_test},
    {"grammar-negative", grammar_negative_test},
    {"simulator-fault", simulator_fault_test},
    {"empty-batch", empty_batch_test},
};

// The packet table test_blit.sh compares with adreno_pm4.xml: one row per
// constant, so the XML check covers the values the encoder really emits.
void print_opcodes()
{
    struct Row {
        const char* kind;
        const char* name;
        uint32_t value;
    };
    const Row rows[] = {
        {"value", "CP_NOP", kOpcodeNop},
        {"value", "CP_WAIT_MEM_WRITES", kOpcodeWaitMemWrites},
        {"value", "CP_WAIT_FOR_ME", kOpcodeWaitForMe},
        {"value", "CP_THREAD_CONTROL", kOpcodeThreadControl},
        {"value", "CP_WAIT_FOR_IDLE", kOpcodeWaitForIdle},
        {"value", "CP_MEM_WRITE", kOpcodeMemWrite},
        {"value", "CP_EVENT_WRITE7", kOpcodeEventWrite7},
        {"value", "CP_MEMCPY", kOpcodeMemcpy},
        {"value", "CP_MEM_TO_MEM", kOpcodeMemToMem},
        {"event", "CACHE_CLEAN", kEventCacheClean},
        {"event", "CACHE_FLUSH7", kEventCacheFlush7},
        {"event", "CACHE_INVALIDATE7", kEventCacheInvalidate7},
        // Field positions the decoder accepts or rejects.
        {"bit", "CP_MEM_TO_MEM NEG_A", 0},
        {"bit", "CP_MEM_TO_MEM NEG_B", 1},
        {"bit", "CP_MEM_TO_MEM NEG_C", 2},
        {"bit", "CP_MEM_TO_MEM DOUBLE", 29},
        {"bit", "CP_MEM_TO_MEM WAIT_FOR_MEM_WRITES", uint32_t(std::countr_zero(kMemToMemWaitForMemWrites))},
        {"bit", "CP_MEM_TO_MEM UNK31", 31},
        {"bit", "CP_EVENT_WRITE7 WRITE_ENABLED", uint32_t(std::countr_zero(kEventWriteEnabled))},
        {"bit", "CP_EVENT_WRITE7 IRQ", 31},
        {"bit", "CP_THREAD_CONTROL CONCURRENT_BIN_DISABLE", uint32_t(std::countr_zero(kThreadControlBlit & ~3u))},
        {"bitvalue", "CP_THREAD_CONTROL CP_SET_THREAD_BR", kThreadControlBlit & 3u},
        {"bitvalue", "CP_EVENT_WRITE7 EV_WRITE_USER_32B", kEventWriteUser32b >> 20},
        {"bitvalue", "CP_EVENT_WRITE7 EV_DST_RAM", kEventDstRam >> 24},
    };
    for (const Row& row : rows)
        std::cout << row.kind << ' ' << row.name << ' ' << row.value << '\n';
}

} // namespace

int main(int argc, char** argv)
{
    if (argc == 2 && std::string(argv[1]) == "--opcodes") {
        print_opcodes();
        return 0;
    }
    const std::string filter = argc == 2 ? argv[1] : "";
    size_t failed = 0, ran = 0;
    for (const auto& test : tests) {
        if (!filter.empty() && std::string(test.name).find(filter) == std::string::npos)
            continue;
        ++ran;
        try {
            test.run();
            std::cout << "PASS " << test.name << '\n';
        } catch (const std::exception& e) {
            ++failed;
            std::cout << "FAIL " << test.name << ": " << e.what() << '\n';
        }
    }
    std::cout << (failed ? "RESULT FAILED " : "RESULT PASSED ") << ran - failed << " passed, "
              << failed << " failed, " << checks << " checks\n";
    return failed ? 1 : 0;
}
