/* SPDX-License-Identifier: MIT
 * Blit PM4 for Adreno 830 (Gen8). Opcode and field numbers are the Mesa
 * adreno_pm4.xml values at cecc0e96d7193c72356a31abb0cc589e4fc0415e; the
 * header parity is the one package/PianoA830/kits/AdrenoPM4 decodes.
 */
#include "DirectBlitPm4.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <map>

namespace piano::a830::blit {

namespace {

using IntervalMap = std::map<uint64_t, uint64_t>;   // start -> end (exclusive)

bool intersects(const IntervalMap& intervals, uint64_t start, uint64_t end)
{
    if (intervals.empty() || start >= end)
        return false;
    auto next = intervals.lower_bound(start);
    if (next != intervals.begin()) {
        auto previous = std::prev(next);
        if (previous->second > start)
            return true;
    }
    return next != intervals.end() && next->first < end;
}

// Adds [start, end), merging every interval it touches or bridges.
void insert(IntervalMap& intervals, uint64_t start, uint64_t end)
{
    if (start >= end)
        return;
    auto it = intervals.lower_bound(start);
    uint64_t first = start;
    if (it != intervals.begin() && std::prev(it)->second >= start) {
        it = std::prev(it);
        first = it->first;
    }
    uint64_t last = end;
    while (it != intervals.end() && it->first <= last) {
        last = std::max(last, it->second);
        it = intervals.erase(it);
    }
    intervals[first] = last;
}

std::string hex(uint64_t value)
{
    std::string out = "0x";
    for (int shift = 60; shift >= 0; shift -= 4)
        out.push_back("0123456789abcdef"[(value >> shift) & 0xf]);
    return out;
}

} // namespace

// PKT7: count [13:0] with odd parity at bit 15, opcode [22:16] with odd
// parity at bit 23, type 0b0111 at the top. Same layout as AdrenoPM4Type7.
uint32_t pkt7_header(uint32_t opcode, uint32_t payload_words)
{
    return 0x70000000u | payload_words | (((std::popcount(payload_words) + 1) & 1) << 15) |
           (opcode << 16) | (((std::popcount(opcode) + 1) & 1) << 23);
}

// PKT4: count [6:0] with odd parity at bit 7, register [25:8] with odd
// parity at bit 27, type 0b0100 at the top. Same layout as AdrenoPM4Type4.
uint32_t pkt4_header(uint32_t reg, uint32_t payload_words)
{
    return 0x40000000u | payload_words | (((std::popcount(payload_words) + 1) & 1) << 7) |
           (reg << 8) | (((std::popcount(reg) + 1) & 1) << 27);
}

bool valid_iova_range(uint64_t address, uint64_t bytes)
{
    return address && bytes && !(address & 3) && !(bytes & 3) && address < kIovaLimit &&
           bytes <= kIovaLimit - address;
}

namespace {

int find_buffer(std::span<const BlitBuffer> buffers, uint64_t address, uint64_t bytes)
{
    for (size_t i = 0; i < buffers.size(); ++i) {
        const BlitBuffer& buffer = buffers[i];
        if (address >= buffer.address && address - buffer.address < buffer.bytes &&
            bytes <= buffer.bytes - (address - buffer.address))
            return int(i);
    }
    return -1;
}

// Resolved 2D extents: (height - 1) * pitch + width_bytes, overflow-free for
// the capped fields.
void linear_extents(const BlitOp& op, uint64_t& src_bytes, uint64_t& dst_bytes)
{
    src_bytes = uint64_t(op.height - 1) * op.src_pitch + op.width_bytes;
    dst_bytes = uint64_t(op.height - 1) * op.dst_pitch + op.width_bytes;
}

bool overlaps(uint64_t a, uint64_t a_bytes, uint64_t b, uint64_t b_bytes)
{
    return a < b + b_bytes && b < a + a_bytes;
}

void check_buffers(const std::vector<BlitBuffer>& buffers)
{
    for (size_t i = 0; i < buffers.size(); ++i) {
        const BlitBuffer& buffer = buffers[i];
        if (!valid_iova_range(buffer.address, buffer.bytes))
            throw std::invalid_argument("blit buffer " + std::to_string(i) +
                                        " is not a 4-byte-aligned range below 2^48");
        for (size_t j = 0; j < i; ++j)
            if (overlaps(buffer.address, buffer.bytes, buffers[j].address, buffers[j].bytes))
                throw std::invalid_argument("blit buffers " + std::to_string(j) + " and " +
                                            std::to_string(i) + " overlap");
    }
}

[[noreturn]] void refuse(const char* what, uint64_t address)
{
    throw std::invalid_argument(std::string(what) + " at " + hex(address));
}

// Checks one operation against the bound buffers. Returns the buffer index
// of the source and the destination (-1 when the op has none).
void check_op(const std::vector<BlitBuffer>& buffers, const BlitOp& op, int& src_buffer,
              int& dst_buffer)
{
    src_buffer = dst_buffer = -1;
    if (op.kind == BlitKind::FillBuffer) {
        if (!valid_iova_range(op.dst, op.bytes))
            throw std::invalid_argument("fill range must be a non-zero 4-byte-aligned length at "
                                        "a 4-byte-aligned address below 2^48");
        dst_buffer = find_buffer(buffers, op.dst, op.bytes);
        if (dst_buffer < 0)
            refuse("fill range leaves every bound buffer", op.dst);
        return;
    }

    uint64_t src_bytes = op.bytes, dst_bytes = op.bytes;
    if (op.kind == BlitKind::CopyLinear2D) {
        if (!op.width_bytes || !op.height)
            throw std::invalid_argument("2D copy needs a non-zero width and height");
        if (op.width_bytes % 4)
            throw std::invalid_argument("2D copy width must be a multiple of 4 bytes");
        for (uint32_t pitch : {op.src_pitch, op.dst_pitch}) {
            if (pitch % 4 || pitch < op.width_bytes)
                throw std::invalid_argument("2D copy pitch must be 4-byte-aligned and at least "
                                            "the row width");
            if (pitch > kMaxPitch)
                throw std::invalid_argument("2D copy pitch is too large");
        }
        if (op.width_bytes > kMaxDimension || op.height > kMaxDimension)
            throw std::invalid_argument("2D copy dimensions are too large");
        linear_extents(op, src_bytes, dst_bytes);
    } else if (!op.bytes) {
        throw std::invalid_argument("copy length must be non-zero");
    }
    if (!valid_iova_range(op.src, src_bytes) || !valid_iova_range(op.dst, dst_bytes))
        throw std::invalid_argument("copy ranges must be 4-byte-aligned, non-zero, and below "
                                    "2^48 without overflow");

    src_buffer = find_buffer(buffers, op.src, src_bytes);
    dst_buffer = find_buffer(buffers, op.dst, dst_bytes);
    if (src_buffer < 0 || dst_buffer < 0)
        refuse("copy range leaves every bound buffer", src_buffer < 0 ? op.src : op.dst);

    if (src_buffer == dst_buffer && op.src < op.dst + dst_bytes && op.dst < op.src + src_bytes) {
        // Same buffer. 1D copies, single-row 2D copies, and same-pitch strided
        // 2D copies share a single displacement (dst - src), so ascending or
        // descending traversal is exact. Only mismatched-pitch multi-row 2D
        // overlaps lack a safe row order without scratch staging.
        if (op.kind == BlitKind::CopyBuffer || op.height == 1 || op.src_pitch == op.dst_pitch)
            return;
        throw std::invalid_argument("overlapping 2D copy in one buffer has no safe row order");
    }
}

uint32_t low(uint64_t address) { return uint32_t(address); }
uint32_t high(uint64_t address) { return uint32_t(address >> 32); }

// Body of one IB plus the sealed bodies before it. The dirty set is the bytes
// written since the last barrier of the current IB.
struct Writer {
    uint32_t capacity = 0;
    IntervalMap dirty;
    std::vector<uint32_t> body;
    std::vector<std::vector<uint32_t>> sealed;

    void push(uint32_t word) { body.push_back(word); }

    // A fixed-size packet never splits: it moves to the next IB.
    void packet(std::initializer_list<uint32_t> words)
    {
        if (body.size() + words.size() > capacity)
            seal();
        body.insert(body.end(), words.begin(), words.end());
    }

    // Intermediate epilogue: wait for idle drains every outstanding memory
    // write before the next IB starts.
    void seal()
    {
        push(pkt7_header(kOpcodeWaitForIdle, 0));
        sealed.push_back(std::move(body));
        body.clear();
        dirty.clear();
    }
};

void copy_dword(Writer& w, uint64_t src, uint64_t dst, bool waited)
{
    w.packet({pkt7_header(kOpcodeMemToMem, 5), waited ? kMemToMemWaitForMemWrites : 0u,
              low(dst), high(dst), low(src), high(src)});
}

void emit_fill(Writer& w, const BlitOp& op)
{
    uint64_t remaining = op.bytes / 4;
    uint64_t at = op.dst;
    while (remaining) {
        uint64_t count = std::min<uint64_t>(remaining, kFillDwordsPerPacket);
        if (w.body.size() + 3 + count > w.capacity) {
            // Guarded: an over-full IB has no room, never a huge count.
            const uint64_t room =
                w.body.size() < w.capacity ? w.capacity - w.body.size() : 0;
            if (room >= 4)
                count = room - 3;   // clean split: fill what this IB still holds
            else {
                w.seal();
                count = std::min<uint64_t>(remaining, kFillDwordsPerPacket);
            }
        }
        w.push(pkt7_header(kOpcodeMemWrite, uint32_t(2 + count)));
        w.push(low(at));
        w.push(high(at));
        for (uint64_t i = 0; i < count; ++i)
            w.push(op.value);
        at += 4 * count;
        remaining -= count;
    }
    insert(w.dirty, op.dst, op.dst + op.bytes);
}

// A copy op resolved against the bound buffers.
struct Plan {
    BlitOp op;
    uint64_t src_bytes = 0;
    uint64_t dst_bytes = 0;
    bool ascending = true;
};

void emit_copy(Writer& w, const Plan& plan)
{
    const BlitOp& op = plan.op;
    // A read of anything this IB has written needs the packet's own wait.
    const bool waited = intersects(w.dirty, op.src, op.src + plan.src_bytes);
    const bool rows = op.kind == BlitKind::CopyLinear2D;
    const uint64_t width = rows ? op.width_bytes : op.bytes;
    // Keep directional dword copies for aliases and single-dword transfers
    // (where CP_MEM_TO_MEM has the same 6-word size and an inline wait flag).
    // Any non-overlapping 2+ dword span (1D, disjoint 2D spans, or same-pitch
    // 2D tiles whose column ranges are disjoint mod pitch) uses CP_MEMCPY so
    // narrow strided repacks and side-by-side tile copies emit 1 packet per row.
    auto same_pitch_disjoint = [&]() {
        if (!rows || op.src_pitch != op.dst_pitch)
            return false;
        const uint64_t diff = op.dst >= op.src ? op.dst - op.src : op.src - op.dst;
        const uint64_t rem = diff % op.src_pitch;
        return rem >= width && op.src_pitch - rem >= width;
    };
    const bool disjoint = !overlaps(op.src, plan.src_bytes, op.dst, plan.dst_bytes) || same_pitch_disjoint();
    if (width >= 8 && disjoint) {
        if (waited) {
            // CP_MEMCPY reads through the ROQ: drain the writes, then the
            // engine, then the SQE queue, as the firmware does before the ROQ
            // read of CP_MEM_TO_REG. CP_WAIT_MEM_WRITES alone read old bytes
            // on A830 (Dawn writeBuffer followed by a readback copy).
            w.packet({pkt7_header(kOpcodeWaitMemWrites, 0), pkt7_header(kOpcodeWaitForIdle, 0),
                      pkt7_header(kOpcodeWaitForMe, 0)});
            w.dirty.clear();
        }
        for (uint32_t row = 0; row < (rows ? op.height : 1); ++row) {
            for (uint64_t offset = 0; offset < width; offset += kMaxMemcpyBytes) {
                const auto bytes = std::min<uint64_t>(width - offset, kMaxMemcpyBytes);
                const auto src = op.src + uint64_t(row) * op.src_pitch + offset;
                const auto dst = op.dst + uint64_t(row) * op.dst_pitch + offset;
                w.packet({pkt7_header(kOpcodeMemcpy, 5), uint32_t(bytes / 4),
                          low(src), high(src), low(dst), high(dst)});
            }
        }
    } else if (rows) {
        // Traverse both rows and columns in the memmove direction so constant-delta
        // same-pitch overlaps never overwrite an unread source dword.
        const uint32_t dwords = op.width_bytes / 4;
        for (uint32_t step = 0; step < op.height; ++step) {
            const uint32_t row = plan.ascending ? step : op.height - 1 - step;
            const uint64_t src = op.src + uint64_t(row) * op.src_pitch;
            const uint64_t dst = op.dst + uint64_t(row) * op.dst_pitch;
            for (uint32_t col_step = 0; col_step < dwords; ++col_step) {
                const uint32_t column = plan.ascending ? col_step : dwords - 1 - col_step;
                copy_dword(w, src + 4 * column, dst + 4 * column, waited);
            }
        }
    } else {
        // Descending dwords are the memmove direction for an upward shift.
        const uint64_t count = op.bytes / 4;
        for (uint64_t step = 0; step < count; ++step) {
            const uint64_t index = plan.ascending ? step : count - 1 - step;
            copy_dword(w, op.src + 4 * index, op.dst + 4 * index, waited);
        }
    }
    insert(w.dirty, op.dst, op.dst + plan.dst_bytes);
}

Plan resolve(const std::vector<BlitBuffer>& buffers, const BlitOp& op)
{
    int src_buffer = -1, dst_buffer = -1;
    check_op(buffers, op, src_buffer, dst_buffer);
    Plan plan;
    plan.op = op;
    plan.src_bytes = plan.dst_bytes = op.bytes;
    if (op.kind == BlitKind::CopyLinear2D) {
        linear_extents(op, plan.src_bytes, plan.dst_bytes);
        if (op.height == 1 || (op.src_pitch == op.width_bytes && op.dst_pitch == op.width_bytes)) {
            // Single-row or full-pitch rows are contiguous: one 1D copy.
            plan.op.kind = BlitKind::CopyBuffer;
            plan.op.bytes = uint64_t(op.width_bytes) * op.height;
        }
    }
    plan.ascending = !(op.kind != BlitKind::FillBuffer && src_buffer == dst_buffer &&
                       op.dst > op.src);
    return plan;
}

void prologue(std::vector<uint32_t>& ib)
{
    ib.push_back(pkt7_header(kOpcodeThreadControl, 1));
    ib.push_back(kThreadControlBlit);
    ib.push_back(pkt7_header(kOpcodeEventWrite7, 1));
    ib.push_back(kEventCacheInvalidate7);
    ib.push_back(pkt7_header(kOpcodeWaitForIdle, 0));
}

// Closing fence: CACHE_FLUSH7, then CACHE_CLEAN with the tag. Every IB body
// already ends with CP_WAIT_FOR_IDLE.
void fence_epilogue(std::vector<uint32_t>& ib, const BlitFence& fence)
{
    ib.push_back(pkt7_header(kOpcodeEventWrite7, 1));
    ib.push_back(kEventCacheFlush7);
    ib.push_back(pkt7_header(kOpcodeEventWrite7, 4));
    ib.push_back(kEventCacheClean | kEventWriteUser32b | kEventDstRam | kEventWriteEnabled);
    ib.push_back(low(fence.writeback_iova));
    ib.push_back(high(fence.writeback_iova));
    ib.push_back(fence.tag);
}

// Everything about a batch that does not depend on its operations.
void check_frame(const BlitBatch& batch)
{
    check_buffers(batch.buffers);
    if (batch.max_ib_dwords < kMinIbDwords || batch.max_ib_dwords > kMaxIbDwords)
        throw std::invalid_argument("IB dword budget is outside [kMinIbDwords, kMaxIbDwords]");
    if (!valid_iova_range(batch.fence.writeback_iova, 4) || !batch.fence.tag)
        throw std::invalid_argument("fence needs a 4-byte-aligned writeback below 2^48 and a "
                                    "non-zero tag");
    if (find_buffer(batch.buffers, batch.fence.writeback_iova, 4) < 0)
        refuse("fence writeback leaves every bound buffer", batch.fence.writeback_iova);
}

} // namespace

std::vector<std::vector<uint32_t>> encode_blit_batch(const BlitBatch& batch)
{
    check_frame(batch);

    Writer w;
    w.capacity = batch.max_ib_dwords - kPrologueDwords - kEpilogueDwords;
    for (const BlitOp& op : batch.ops) {
        const Plan plan = resolve(batch.buffers, op);
        if (plan.op.kind == BlitKind::FillBuffer)
            emit_fill(w, plan.op);
        else
            emit_copy(w, plan);
    }
    w.seal();

    std::vector<std::vector<uint32_t>> ibs;
    if (w.sealed.empty()) {
        // A batch without operations is the fence alone.
        ibs.emplace_back();
        prologue(ibs.back());
        ibs.back().push_back(pkt7_header(kOpcodeWaitForIdle, 0));
    } else {
        for (const std::vector<uint32_t>& body : w.sealed) {
            ibs.emplace_back();
            prologue(ibs.back());
            ibs.back().insert(ibs.back().end(), body.begin(), body.end());
        }
    }
    fence_epilogue(ibs.back(), batch.fence);
    return ibs;
}

BlitEncoder::BlitEncoder(std::vector<BlitBuffer> buffers, BlitFence fence, uint32_t max_ib_dwords)
{
    batch_.buffers = std::move(buffers);
    batch_.fence = fence;
    batch_.max_ib_dwords = max_ib_dwords;
    check_frame(batch_);
}

void BlitEncoder::add(const BlitOp& op)
{
    resolve(batch_.buffers, op);   // throws before anything is recorded
    batch_.ops.push_back(op);
}

void BlitEncoder::copy_buffer(uint64_t src, uint64_t dst, uint64_t bytes)
{
    BlitOp op;
    op.kind = BlitKind::CopyBuffer;
    op.src = src;
    op.dst = dst;
    op.bytes = bytes;
    add(op);
}

void BlitEncoder::fill_buffer(uint64_t dst, uint64_t bytes, uint32_t value)
{
    BlitOp op;
    op.kind = BlitKind::FillBuffer;
    op.dst = dst;
    op.bytes = bytes;
    op.value = value;
    add(op);
}

void BlitEncoder::fill_buffer_bytes(uint64_t dst, uint64_t bytes, uint8_t value)
{
    fill_buffer(dst, bytes, 0x01010101u * value);
}

void BlitEncoder::copy_linear_2d(uint64_t src, uint64_t dst, uint32_t width, uint32_t height,
                                 uint32_t src_pitch, uint32_t dst_pitch, uint32_t bytes_per_pixel)
{
    if (bytes_per_pixel != 1 && bytes_per_pixel != 2 && bytes_per_pixel != 4 &&
        bytes_per_pixel != 8 && bytes_per_pixel != 16)
        throw std::invalid_argument("bytes_per_pixel must be 1, 2, 4, 8 or 16");
    if (!width || width > kMaxDimension)
        throw std::invalid_argument("2D copy width is zero or too large");
    BlitOp op;
    op.kind = BlitKind::CopyLinear2D;
    op.src = src;
    op.dst = dst;
    op.width_bytes = width * bytes_per_pixel;
    op.height = height;
    op.src_pitch = src_pitch;
    op.dst_pitch = dst_pitch;
    add(op);
}

std::vector<std::vector<uint32_t>> BlitEncoder::finish() const
{
    return encode_blit_batch(batch_);
}

bool decode_blit_stream(std::span<const uint32_t> words, std::span<const BlitBuffer> bounds,
                        std::vector<BlitPacket>& packets, std::string* error)
{
    packets.clear();
    size_t at = 0;
    const auto fail = [&](const char* why, uint32_t header) {
        if (error)
            *error = std::string(why) + " (word " + std::to_string(at) + ", header " +
                      hex(header) + ")";
        packets.clear();
        return false;
    };
    const auto in_bounds = [&](uint64_t address, uint64_t bytes) {
        return bounds.empty() || find_buffer(bounds, address, bytes) >= 0;
    };

    while (at < words.size()) {
        const uint32_t header = words[at];
        if (header >> 28 != 7)
            return fail(header >> 28 == 4 ? "register write is outside the blit profile"
                                           : "header is not PKT7", header);
        const uint32_t opcode = (header >> 16) & 0x7f;
        const uint32_t count = header & 0x3fff;
        if ((header & 0x0f004000u) ||
            (std::popcount(opcode) + ((header >> 23) & 1)) % 2 != 1 ||
            (std::popcount(count) + ((header >> 15) & 1)) % 2 != 1)
            return fail("PKT7 parity or reserved bits", header);
        if (count > words.size() - at - 1)
            return fail("truncated packet", header);
        const std::span<const uint32_t> payload = words.subspan(at + 1, count);
        const auto qword = [&](size_t index) {
            return uint64_t(payload[index]) | (uint64_t(payload[index + 1]) << 32);
        };

        BlitPacket packet;
        packet.header_word = uint32_t(at);
        packet.payload_words = count;
        switch (opcode) {
        case kOpcodeThreadControl:
            packet.kind = BlitPacketKind::ThreadControl;
            if (count != 1)
                return fail("CP_THREAD_CONTROL needs one dword", header);
            packet.thread_control = payload[0];
            if ((payload[0] & 3) != 1 || (payload[0] & ~kThreadControlBlit))
                return fail("CP_THREAD_CONTROL must select BR alone", header);
            break;
        case kOpcodeWaitForIdle:
        case kOpcodeWaitMemWrites:
        case kOpcodeWaitForMe:
            packet.kind = opcode == kOpcodeWaitForIdle    ? BlitPacketKind::WaitForIdle
                          : opcode == kOpcodeWaitMemWrites ? BlitPacketKind::WaitMemWrites
                                                           : BlitPacketKind::WaitForMe;
            if (count)
                return fail("wait packet needs no payload", header);
            break;
        case kOpcodeEventWrite7: {
            packet.kind = BlitPacketKind::Event;
            if (count != 1 && count != 4)
                return fail("CP_EVENT_WRITE7 needs 1 or 4 dwords", header);
            packet.event = payload[0] & 0xff;
            packet.write_enabled = (payload[0] & kEventWriteEnabled) != 0;
            if ((payload[0] & ~(0xffu | kEventWriteEnabled)) ||
                (packet.event != kEventCacheClean && packet.event != kEventCacheFlush7 &&
                 packet.event != kEventCacheInvalidate7))
                return fail("event word is outside the blit profile", header);
            if (count == 1) {
                if (packet.write_enabled)
                    return fail("event write without an address", header);
            } else {
                // Only the closing CACHE_CLEAN carries the tag.
                if (!packet.write_enabled || packet.event != kEventCacheClean)
                    return fail("only the CACHE_CLEAN fence writes a payload", header);
                packet.address = qword(1);
                packet.payload0 = payload[3];
                if (!valid_iova_range(packet.address, 4))
                    return fail("event writeback address is invalid", header);
                if (!in_bounds(packet.address, 4))
                    return fail("event writeback leaves every bound buffer", header);
            }
            break;
        }
        case kOpcodeMemcpy:
            packet.kind = BlitPacketKind::Memcpy;
            if (count != 5 || !payload[0] || payload[0] > kMaxMemcpyBytes / 4)
                return fail("invalid CP_MEMCPY size", header);
            packet.copy_bytes = payload[0] * 4;
            packet.src = qword(1);
            packet.address = qword(3);
            if (!valid_iova_range(packet.src, packet.copy_bytes) ||
                !valid_iova_range(packet.address, packet.copy_bytes) ||
                !in_bounds(packet.src, packet.copy_bytes) || !in_bounds(packet.address, packet.copy_bytes) ||
                overlaps(packet.src, packet.copy_bytes, packet.address, packet.copy_bytes))
                return fail("invalid CP_MEMCPY range", header);
            break;
        case kOpcodeMemToMem:
            packet.kind = BlitPacketKind::MemToMem;
            if (count != 5)
                return fail("CP_MEM_TO_MEM needs the 5-dword single-source form", header);
            packet.waited = payload[0] == kMemToMemWaitForMemWrites;
            if (payload[0] != 0 && !packet.waited)
                return fail("CP_MEM_TO_MEM flags are outside the blit profile", header);
            packet.address = qword(1);
            packet.src = qword(3);
            if (!valid_iova_range(packet.address, 4) || !valid_iova_range(packet.src, 4))
                return fail("CP_MEM_TO_MEM address is invalid", header);
            if (!in_bounds(packet.address, 4) || !in_bounds(packet.src, 4))
                return fail("CP_MEM_TO_MEM leaves every bound buffer", header);
            break;
        case kOpcodeMemWrite: {
            packet.kind = BlitPacketKind::MemWrite;
            if (count < 3 || count > 2 + kFillDwordsPerPacket)
                return fail("CP_MEM_WRITE size is outside the blit profile", header);
            // ADDR qword at payload 0, then the dwords to write.
            packet.address = qword(0);
            packet.data = payload.subspan(2, count - 2);
            if (!valid_iova_range(packet.address, uint64_t(count - 2) * 4))
                return fail("CP_MEM_WRITE address is invalid", header);
            if (!in_bounds(packet.address, uint64_t(count - 2) * 4))
                return fail("CP_MEM_WRITE leaves every bound buffer", header);
            break;
        }
        default:
            return fail("opcode is outside the blit profile", header);
        }
        packets.push_back(packet);
        at += 1 + count;
    }
    if (error)
        error->clear();
    return true;
}

bool check_blit_grammar(const std::vector<BlitPacket>& packets, BlitIbRole role, BlitFence fence,
                        std::string* error)
{
    const auto fail = [&](const char* why) {
        if (error)
            *error = why;
        return false;
    };
    const size_t epilogue_packets = role == BlitIbRole::Final ? 3 : 1;
    if (packets.size() < 3 + epilogue_packets)
        return fail("IB is shorter than its prologue and epilogue");

    const BlitPacket& control = packets[0];
    const BlitPacket& invalidate = packets[1];
    if (control.kind != BlitPacketKind::ThreadControl || control.thread_control != kThreadControlBlit ||
        invalidate.kind != BlitPacketKind::Event || invalidate.write_enabled ||
        invalidate.event != kEventCacheInvalidate7 ||
        packets[2].kind != BlitPacketKind::WaitForIdle)
        return fail("prologue must be CP_THREAD_CONTROL(BR), CACHE_INVALIDATE7, CP_WAIT_FOR_IDLE");

    const size_t end = packets.size();
    const BlitPacket& drain = packets[end - epilogue_packets];
    if (drain.kind != BlitPacketKind::WaitForIdle)
        return fail("epilogue must start with CP_WAIT_FOR_IDLE");
    if (role == BlitIbRole::Final) {
        const BlitPacket& flush = packets[end - 2];
        const BlitPacket& clean = packets[end - 1];
        if (flush.kind != BlitPacketKind::Event || flush.write_enabled ||
            flush.event != kEventCacheFlush7 ||
            clean.kind != BlitPacketKind::Event || !clean.write_enabled ||
            clean.event != kEventCacheClean || clean.payload_words != 4 ||
            clean.address != fence.writeback_iova || clean.payload0 != fence.tag)
            return fail("epilogue must end with CACHE_FLUSH7 and the CACHE_CLEAN tag write");
    }

    // Dataflow: a read may not touch a dword written earlier in this IB
    // unless its packet waits for those writes first. CP_MEM_TO_MEM reads
    // after any write wait; a CP_MEMCPY (ROQ) read only after the complete
    // CP_WAIT_MEM_WRITES / CP_WAIT_FOR_IDLE / CP_WAIT_FOR_ME barrier.
    IntervalMap dirty, roq_dirty;
    unsigned barrier = 0;   // packets of the ROQ read barrier seen in order
    for (size_t i = 3; i < end - epilogue_packets; ++i) {
        const BlitPacket& packet = packets[i];
        const unsigned step = barrier;
        barrier = 0;
        switch (packet.kind) {
        case BlitPacketKind::Memcpy:
            if (intersects(roq_dirty, packet.src, packet.src + packet.copy_bytes))
                return fail("CP_MEMCPY reads an earlier write without the ROQ read barrier");
            insert(dirty, packet.address, packet.address + packet.copy_bytes);
            insert(roq_dirty, packet.address, packet.address + packet.copy_bytes);
            break;
        case BlitPacketKind::MemToMem:
            if (intersects(dirty, packet.src, packet.src + 4) && !packet.waited)
                return fail("CP_MEM_TO_MEM reads an earlier write without WAIT_FOR_MEM_WRITES");
            if (packet.waited)
                dirty.clear();
            insert(dirty, packet.address, packet.address + 4);
            insert(roq_dirty, packet.address, packet.address + 4);
            break;
        case BlitPacketKind::MemWrite:
            insert(dirty, packet.address, packet.address + 4 * uint64_t(packet.data.size()));
            insert(roq_dirty, packet.address, packet.address + 4 * uint64_t(packet.data.size()));
            break;
        case BlitPacketKind::WaitMemWrites:
            dirty.clear();
            barrier = 1;
            break;
        case BlitPacketKind::WaitForIdle:
            dirty.clear();
            barrier = step == 1 ? 2 : 0;
            break;
        case BlitPacketKind::WaitForMe:
            if (step == 2)
                roq_dirty.clear();
            break;
        default:
            return fail("a control packet sits inside the body of the IB");
        }
    }
    if (error)
        error->clear();
    return true;
}

namespace {

// One IB against its canonical encoding: decode, grammar, then equality.
bool check_ib(std::span<const uint32_t> words, std::span<const BlitBuffer> bounds, BlitIbRole role,
              BlitFence fence, std::span<const uint32_t> canonical, std::string* error)
{
    std::vector<BlitPacket> packets;
    if (!decode_blit_stream(words, bounds, packets, error))
        return false;
    if (!check_blit_grammar(packets, role, fence, error))
        return false;
    if (words.size() != canonical.size()) {
        if (error)
            *error = "IB has " + std::to_string(words.size()) + " dwords, the batch encodes " +
                     std::to_string(canonical.size());
        return false;
    }
    for (size_t i = 0; i < words.size(); ++i) {
        if (words[i] == canonical[i])
            continue;
        if (error)
            *error = "IB differs from the batch's canonical encoding at word " + std::to_string(i) +
                     " (" + hex(words[i]) + " instead of " + hex(canonical[i]) + ")";
        return false;
    }
    if (error)
        error->clear();
    return true;
}

} // namespace

bool validate_blit_batch(const std::vector<std::vector<uint32_t>>& ibs, const BlitBatch& batch,
                         std::string* error)
{
    try {
        const std::vector<std::vector<uint32_t>> canonical = encode_blit_batch(batch);
        if (ibs.size() != canonical.size()) {
            if (error)
                *error = "batch has " + std::to_string(ibs.size()) + " IBs, the plan encodes " +
                         std::to_string(canonical.size());
            return false;
        }
        for (size_t i = 0; i < ibs.size(); ++i) {
            if (!check_ib(ibs[i], batch.buffers, i + 1 == ibs.size() ? BlitIbRole::Final
                                                                     : BlitIbRole::Intermediate,
                          batch.fence, canonical[i], error))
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

bool validate_blit_stream(std::span<const uint32_t> words, const BlitBatch& batch, size_t index,
                          std::string* error)
{
    try {
        const std::vector<std::vector<uint32_t>> ibs = encode_blit_batch(batch);
        if (index >= ibs.size()) {
            if (error)
                *error = "IB index " + std::to_string(index) + " is outside the batch (" +
                         std::to_string(ibs.size()) + " IBs)";
            return false;
        }
        return check_ib(words, batch.buffers, index + 1 == ibs.size() ? BlitIbRole::Final
                                                                      : BlitIbRole::Intermediate,
                        batch.fence, ibs[index], error);
    } catch (const std::exception& e) {
        if (error)
            *error = e.what();
        return false;
    }
}

namespace {

uint8_t* locate(std::vector<BlitRegion>& regions, uint64_t address, uint64_t bytes)
{
    for (BlitRegion& region : regions) {
        if (address >= region.address && address - region.address < region.bytes.size() &&
            bytes <= region.bytes.size() - (address - region.address))
            return region.bytes.data() + (address - region.address);
    }
    return nullptr;
}

} // namespace

bool simulate_blit_stream(const std::vector<std::vector<uint32_t>>& ibs,
                          std::vector<BlitRegion>& regions, BlitSimStats* stats,
                          std::string* error)
{
    const auto fail = [&](const std::string& why) {
        if (error)
            *error = why;
        return false;
    };
    for (size_t i = 0; i < ibs.size(); ++i) {
        std::vector<BlitPacket> packets;
        if (!decode_blit_stream(ibs[i], {}, packets, error))
            return false;
        for (const BlitPacket& packet : packets) {
            if (stats)
                ++stats->packets;
            switch (packet.kind) {
            case BlitPacketKind::Memcpy:
            case BlitPacketKind::MemToMem: {
                if (stats && packet.kind == BlitPacketKind::MemToMem)
                    ++stats->mem_to_mem;
                uint8_t* source = locate(regions, packet.src, packet.copy_bytes);
                uint8_t* target = locate(regions, packet.address, packet.copy_bytes);
                if (!source || !target)
                    return fail("CP_MEM_TO_MEM fault at " + hex(!source ? packet.src : packet.address));
                std::memmove(target, source, packet.copy_bytes);
                if (stats)
                    stats->copied_dwords += packet.copy_bytes / 4;
                break;
            }
            case BlitPacketKind::MemWrite: {
                const uint64_t bytes = 4 * uint64_t(packet.data.size());
                if (stats)
                    ++stats->mem_write;
                uint8_t* target = locate(regions, packet.address, bytes);
                if (!target)
                    return fail("CP_MEM_WRITE fault at " + hex(packet.address));
                std::memcpy(target, packet.data.data(), size_t(bytes));
                if (stats)
                    stats->filled_dwords += packet.data.size();
                break;
            }
            case BlitPacketKind::Event:
                if (packet.write_enabled) {
                    uint8_t* target = locate(regions, packet.address, 4);
                    if (!target)
                        return fail("fence write fault at " + hex(packet.address));
                    std::memcpy(target, &packet.payload0, 4);
                    if (stats)
                        ++stats->fences;
                } else if (stats) {
                    stats->invalidates += packet.event == kEventCacheInvalidate7;
                    stats->flushes += packet.event == kEventCacheFlush7;
                }
                break;
            default:
                break;
            }
        }
    }
    return true;
}

} // namespace piano::a830::blit
