/* SPDX-License-Identifier: MIT */
#pragma once

#include "../transport.hpp"

namespace piano::a830::render::test {

struct SubmissionStats {
    uint32_t submitted = 0, retired = 0, draws = 0, bin_draws = 0, ib_calls = 0;
    uint32_t imported_writes = 0, max_manifest = 0, max_buffers = 0;
    uint32_t blits = 0, resolves = 0, tiles = 0;
    std::array<uint32_t, 7> fragment_descriptor{};
};

// Extends the stock compute-only MockTransport at the test boundary. BO,
// IOVA, CPU mapping, and import calls exercise the stock implementation.
class GraphicsMock final : public a830::detail::Transport {
public:
    explicit GraphicsMock(bool tagged = true, a830::detail::MockOptions options = {});
    ~GraphicsMock() override;

    IOReturn call(unsigned method, const void* in, size_t in_bytes,
                  void* out, size_t* out_bytes) override;
    IOReturn map_cpu(unsigned token, bool coherent, uintptr_t& address, size_t& bytes) override;
    IOReturn unmap_cpu(unsigned token, uintptr_t address) override;
    SubmissionStats stats() const;
    void overflow_next_binning_pass();

private:
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace piano::a830::render::test
