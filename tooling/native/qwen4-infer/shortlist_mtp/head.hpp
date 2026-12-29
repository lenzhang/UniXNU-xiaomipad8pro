// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <vector>

namespace qwen4::mtp {

using Id = std::uint32_t;
constexpr Id vocabulary = 248320;
constexpr std::size_t width = 2048;
using Hidden = std::array<float, width>;
struct Prediction {
    Id id;
    float logit;
};

// The model adapter decodes one original row into the supplied scratch.
// Verification visits each vocabulary row once across the entire batch.
class FullHead {
public:
    using Reader = std::function<void(Id, Hidden &)>;
    explicit FullHead(Reader read, Id vocab = vocabulary);
    Id size() const { return vocab_; }
    void row(Id id, Hidden &out) const;
    std::vector<Prediction> verify(const std::vector<Hidden> &batch) const;
    std::vector<Prediction> top(const Hidden &h, std::size_t count) const;

private:
    Reader read_;
    Id vocab_;
};

// 32 groups of 64 signed six-bit weights with one FP32 scale per group.
// Each set of four codes occupies three consecutive little-endian bytes.
struct alignas(64) PackedRow {
    std::array<float, width / 64> scales;
    std::array<std::uint8_t, width * 6 / 8> codes;
    static PackedRow pack(const Hidden &weights);
    float dot(const Hidden &h) const;
};
static_assert(sizeof(PackedRow) == 1664);

class Shortlist {
public:
    static constexpr std::size_t small = 16384;
    static constexpr std::size_t large = 32768;
    static constexpr std::size_t tile_rows = 2048;
    // The full head must outlive this list. IDs are in descending priority.
    Shortlist(const FullHead &full, const std::vector<Id> &ranked,
              std::size_t limit = small);
    std::size_t size() const { return rows_.size(); }
    std::size_t weight_bytes() const { return rows_.size() * sizeof(PackedRow); }
    const FullHead &full() const { return full_; }
    bool contains(Id id) const;
    float logit(Id id, const Hidden &h) const;
    // Score siblings together while their shared weight tile is hot.
    std::vector<std::vector<Prediction>> draft_batch(
        const std::vector<Hidden> &batch, std::size_t count) const;
    std::vector<Prediction> draft(const Hidden &h, std::size_t count = 1) const;

private:
    const FullHead &full_;
    std::vector<Id> ids_;
    std::vector<Id> slots_;
    std::vector<PackedRow> rows_;
};

} // namespace qwen4::mtp
