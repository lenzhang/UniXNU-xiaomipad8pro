// SPDX-License-Identifier: MIT
#pragma once

// Per-pass GPU performance counters, on a root-owned trigger only.
//
// The kernel programs the counter selects (NativeAdrenoMethodPerfCounters: the selects are protected from command
// streams) and answers each counter's register offset. While a capture runs, every render pass's draw IB call (the
// binning call and each tile's rendering call) is bracketed by a begin and an end sample, the shape of Mesa's raw
// performance query (tu_query_pool.cc @cecc0e96d emit_begin_perf_query_raw / emit_end_perf_query_raw): a counter
// barrier (WFI + CP_BARRIER), CP_REG_TO_MEM of every counter, the call, the barrier, CP_REG_TO_MEM again, the barrier,
// then sum += end - begin per counter (CP_MEM_TO_MEM DOUBLE | NEG_C). Each tile adds to the same sums, as Turnip's
// per-tile draw_cs does. When no capture runs nothing here touches a command stream.

#include "../pm4.hpp"
#include "../transport.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <sys/types.h>
#include <vector>

namespace piano::a830::render::perf {

using a830::detail::Transport;

struct Counter {
    uint16_t group, countable;
    const char* name;
};

// Group: index in Mesa's a8xx_perfcntr_groups (a8xx_perfcntrs.json @cecc0e96d), which is the kernel's group number.
// Countable: a8xx_perfcntrs.xml @cecc0e96d. The set answers: shading (SP), texturing (TP, its UCHE traffic), memory
// (UCHE to and from DRAM), raster/blend/tile memory (RAS, RB, LRZ, CCU) and the command processor (CP).
enum Group : uint16_t { CP = 0, RAS = 7, UCHE = 8, TP = 9, SP = 10, RB = 11, CCU = 13, LRZ = 14 };
inline constexpr std::array<Counter, 29> counters{{
    {CP, 3, "cp_busy"},                   // A8XX_PERF_CP_BUSY_CYCLES
    {SP, 1, "sp_busy"},                   // SP_BUSY_CYCLES
    {SP, 2, "sp_alu_cycles"},             // SP_ALU_WORKING_CYCLES
    {SP, 44, "sp_fs_instr"},              // SP_FS_INSTRUCTIONS
    {SP, 4, "sp_stall_tp"},               // SP_STALL_CYCLES_TP
    {SP, 101, "sp_pixels"},               // SP_PIXELS
    {TP, 1, "tp_busy"},                   // TP_BUSY_CYCLES
    {TP, 7, "tp_l1_req"},                 // TP_L1_CACHELINE_REQUESTS
    {TP, 8, "tp_l1_miss"},                // TP_L1_CACHELINE_MISSES
    {UCHE, 12, "uche_rd_req_tp"},         // UCHE_READ_REQUESTS_TP
    {UCHE, 26, "uche_vbif_rd_tp"},        // UCHE_VBIF_READ_BEATS_TP
    {UCHE, 32, "uche_vbif_rd_ch0"},       // UCHE_VBIF_READ_BEATS_CH0
    {UCHE, 33, "uche_vbif_rd_ch1"},       // UCHE_VBIF_READ_BEATS_CH1
    {UCHE, 34, "uche_vbif_wr_ch0"},       // UCHE_VBIF_WRITE_BEATS_CH0
    {UCHE, 35, "uche_vbif_wr_ch1"},       // UCHE_VBIF_WRITE_BEATS_CH1
    {UCHE, 1, "uche_busy"},               // UCHE_BUSY_CYCLES
    {RAS, 1, "ras_busy"},                 // RAS_BUSY_CYCLES
    {RAS, 6, "ras_8x4_tiles"},            // RAS_8X4_TILES
    {RAS, 9, "ras_full_8x4_tiles"},       // RAS_FULLY_COVERED_8X4_TILES
    {RB, 1, "rb_busy"},                   // RB_BUSY_CYCLES
    {RB, 27, "rb_3d_pixels"},             // RB_3D_PIXELS
    {RB, 22, "rb_blend_fp16"},            // RB_BLENDED_FP16_COMPONENTS
    {RB, 28, "rb_blender_cycles"},        // RB_BLENDER_WORKING_CYCLES
    {RB, 15, "rb_c_read"},                // RB_C_READ
    {LRZ, 18, "lrz_total_pixel"},         // LRZ_TOTAL_PIXEL
    {LRZ, 19, "lrz_visible_pixel"},       // LRZ_VISIBLE_PIXEL_AFTER_LRZ
    {CCU, 9, "ccu_gmem_read"},            // CCU_GMEM_READ
    {CCU, 10, "ccu_gmem_write"},          // CCU_GMEM_WRITE
    {CP, 1, "cp_always"},                 // A8XX_PERF_CP_ALWAYS_COUNT: GPU core cycles (fd_pps_a7xx.cc "Clocks / Second")
}};
// Value 0 of a sample is the always-on clock (19.2 MHz), then the counters in table order.
inline constexpr size_t values = counters.size() + 1;

enum class Site : uint8_t { binning = 0, rendering = 1 };
// Per site: begin[values], end[values], sum[values], 64-bit each. Only the sums are read back.
inline constexpr size_t site_bytes = 3 * values * sizeof(uint64_t);
inline constexpr size_t sample_bytes = 2 * site_bytes;
constexpr uint64_t begin_offset(Site site) { return uint64_t(site) * site_bytes; }
constexpr uint64_t end_offset(Site site) { return begin_offset(site) + values * sizeof(uint64_t); }
constexpr uint64_t sum_offset(Site site) { return end_offset(site) + values * sizeof(uint64_t); }

// Words of one bracket: begin (barrier 3, reads 4 each), end (barrier, reads, barrier, sums 10 each, wait 1).
inline constexpr size_t begin_words = 3 + 4 * values;
inline constexpr size_t end_words = 3 + 4 * values + 3 + 10 * values + 1;

enum class Refusal : uint8_t { none, no_call, conditional, nested, too_large, malformed };
const char* refusal_name(Refusal);

struct Wraps {
    uint32_t binning = 0, rendering = 0;
};
// Where instrument() inserted words. shift() is what an original offset moves by: a range that starts at an
// insertion point starts after the inserted words, one that ends there ends before them (range_end).
struct Insertions {
    std::vector<std::pair<size_t, size_t>> at;   // (original offset, words inserted there)
    size_t shift(size_t offset, bool range_end = false) const;
};

// Rewrites words into out, bracketing each CP_INDIRECT_BUFFER whose address is render_ib (rendering) or
// binning_ib (binning). registers: the counters' lo register offsets in table order. Leaves out empty unless it
// returns Refusal::none. A call inside a CP_COND_REG_EXEC / CP_COND_EXEC body is refused (its skip count would
// change), as is a stream that already carries samples (nested), one over max_words, or one without a call.
Refusal instrument(std::span<const uint32_t> words, uint64_t render_ib, uint64_t binning_ib, uint64_t samples,
                   std::span<const uint16_t> registers, size_t max_words, std::vector<uint32_t>& out, Wraps& wraps,
                   Insertions* insertions = nullptr);

// Checks an instrumented stream against the bracket shape and recovers the stream it came from. error is empty
// when every bracket is whole, not nested, reads each counter into its site's begin and end and sums it once.
struct Shape {
    Wraps wraps;
    std::vector<uint32_t> plain;
    std::string error;
};
Shape parse(std::span<const uint32_t> words, uint64_t render_ib, uint64_t binning_ib, uint64_t samples,
            std::span<const uint16_t> registers);

// What the line for one profiled chunk says besides its counters; filled at encode time.
struct PassInfo {
    uint32_t width = 0, height = 0, draws = 0, tiles = 0, first_tile = 0, ibs = 0;
    const char* mode = "sysmem";   // "gmem" or "sysmem"
    std::string fragments;         // distinct fragment function names, comma separated
};

// Owned by a render chunk: the sample memory (in the chunk's manifest) and what the line needs.
struct Sample {
    std::shared_ptr<const void> keep;   // the sample BO
    std::byte* cpu = nullptr;
    uint64_t pass = 0, capture = 0;
    Wraps wraps;
    PassInfo info;
};

// The sums of one site, the clock first; decoded from the sample memory after the fence.
std::array<uint64_t, values> sums(const std::byte* cpu, Site site);
// One output line: "pass ..." with the counters of each site that ran (b.* binning, r.* rendering).
std::string format_line(const Sample&, std::span<const uint64_t, values> binning,
                        std::span<const uint64_t, values> rendering, uint64_t chunk_ticks, double t_ms);

class Profiler {
public:
    // The process's profiler: trigger <temp dir>/piano-gpu-profile.<program>.
    static Profiler& shared() noexcept;
    // The trigger must belong to owner (root for shared(); tests pass their own user). Tests install one as
    // shared() for a Scope.
    Profiler(const char* program, const char* directory, uid_t owner = 0) noexcept;
    ~Profiler();
    class Scope {
    public:
        explicit Scope(Profiler&) noexcept;
        ~Scope();
        Scope(const Scope&) = delete;
        Scope& operator=(const Scope&) = delete;

    private:
        Profiler* previous_;
    };

    // Cheap check for the encode path: false without a single lock or system call until the next poll second.
    static bool gate() noexcept;
    // At most once a second, looks at the trigger; on a new token reserves the counters on this transport.
    // True while a capture runs on this transport; registers() then holds the counter offsets.
    bool active(const std::shared_ptr<Transport>&) noexcept;
    std::span<const uint16_t> registers() const noexcept { return {registers_.data(), registers_.size()}; }
    // A profiled chunk: its pass number and the capture it belongs to.
    void claim(Sample&) noexcept;
    void skipped(Refusal) noexcept;
    // After the chunk's fence: one line when the chunk ran in the open capture.
    void retired(const Sample&, bool ok, uint64_t chunk_ticks) noexcept;
    // Ends the capture now (exit, tests); releases the counters.
    void stop(const char* reason) noexcept;

    // Tests.
    void poll_now_for_test() noexcept;
    bool capturing_for_test() noexcept;
    std::string file_for_test();

private:
    void poll_locked(const std::shared_ptr<Transport>&, uint64_t now);
    bool reserve_locked(Transport&, const char* token);
    void release_locked();
    void close_locked(const char* reason);
    void line_locked(const std::string&);
    void flush_locked();
    void summary_locked(uint64_t now, bool force);

    std::mutex lock_;
    char program_[64] = {}, directory_[512] = {}, trigger_[96] = {}, name_[192] = {}, used_token_[33] = {};
    int dir_fd_ = -1, fd_ = -1;
    bool directory_failed_ = false, unsupported_ = false, exit_hook_ = false;
    int open_errno_ = 0;
    uid_t owner_ = 0;
    uint64_t seen_key_ = 0, next_poll_ = 0, start_ = 0, end_ = 0, next_summary_ = 0, second_ = 0;
    uint64_t cap_ = 0, bytes_ = 0, capture_ = 0, passes_ = 0, lines_ = 0, gpu_ticks_ = 0;
    uint64_t skipped_[6] = {}, late_ = 0, lost_ = 0, dropped_ = 0;
    uint64_t window_passes_ = 0, window_ticks_ = 0;
    uint32_t generation_ = 0, reapplies_ = 0, end_reapplies_ = 0, deferred_ = 0;
    std::weak_ptr<Transport> transport_;   // the connection holding the selects while capturing
    std::string buffer_;
    std::array<uint16_t, counters.size()> registers_{};
    bool capturing_ = false;
};

} // namespace piano::a830::render::perf
