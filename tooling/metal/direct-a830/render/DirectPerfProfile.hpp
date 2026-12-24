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
//
// Trigger keys (one line, root-owned file): token= seconds= max_mb= as before, and
//   set=work|sp|ras|cp      the countable set (counter_sets; default work), each within the kernel's per-group limits;
//   format=full|compact     "pass N ... r.name=v" lines, or "p N ... r=us,v,v,..." in the header's counter order;
//   draws=NAME              passes whose fragment functions include NAME also write one "fsv" line per new fragment
//                           variant (ir3 statistics) and one "draw" facts line per draw (no counters needed);
//   brackets=draw           with draws=: each draw of such a pass gets its own bracket inside the draw IB and a "drawc"
//                           line. Overhead per draw and tile: begin_words(n) + end_words(n) IB words (n = 32:
//                           135 + 469 = 604), three WFI + CP_BARRIER drains and a WAIT_MEM_WRITES, so the draws of
//                           that pass no longer overlap: per-draw times are serialized times, read them as shares.
// "frame N kind= fence=" lines mark each submitted frame (WindowServer: the swap; apps: the present): a pass belongs
// to the first frame whose fence is at or after its own. The end line counts passes, frames and dropped lines.

#include "../pm4.hpp"
#include "../transport.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <vector>

namespace piano::a830::render::perf {

using a830::detail::Transport;

struct Counter {
    uint16_t group, countable;
    const char* name;
};

// Group: index in Mesa's a8xx_perfcntr_groups (a8xx_perfcntrs.json @cecc0e96d), which is the kernel's group number.
// Countable: a8xx_perfcntrs.xml @cecc0e96d. Per-group counter limits: the kernel's A830PerfctrTable.h (CP 13 after
// the kernel's own counter 0, PC 8, HLSQ 6, VPC 6, TSE 4, RAS 4, UCHE 24, TP 12, SP 24, RB 8, CCU 5, LRZ 4).
enum Group : uint16_t { CP = 0, PC = 2, HLSQ = 4, VPC = 5, TSE = 6, RAS = 7, UCHE = 8, TP = 9, SP = 10, RB = 11,
                        CCU = 13, LRZ = 14 };

// "work": what each unit did. The busy counters are summed over their block's instances (SP/TP 12 uSPTP, RB 6,
// RAS 3) and read 96-100 % per instance in every known-positive row: non-idle, never a bound (12-24 pad1 rows).
inline constexpr std::array<Counter, 29> work_counters{{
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

// "sp": why the shader cores hold waves without issuing (SP 24, HLSQ 6, RB 1, CP 1).
inline constexpr std::array<Counter, 32> sp_counters{{
    {SP, 1, "sp_busy"},                   // SP_BUSY_CYCLES
    {SP, 3, "sp_stall_vpc"},              // SP_STALL_CYCLES_VPC_BE
    {SP, 4, "sp_stall_tp"},               // SP_STALL_CYCLES_TP
    {SP, 5, "sp_stall_uche"},             // SP_STALL_CYCLES_UCHE
    {SP, 6, "sp_stall_rb"},               // SP_STALL_CYCLES_RB
    {SP, 7, "sp_nonexec"},                // SP_NON_EXECUTION_CYCLES
    {SP, 9, "sp_wave_ctx_cycles"},        // SP_WAVE_CONTEXT_CYCLES (resident waves x cycles)
    {SP, 10, "sp_fs_wave_cycles"},        // SP_FS_STAGE_WAVE_CYCLES
    {SP, 11, "sp_fs_wave_samples"},       // SP_FS_STAGE_WAVE_SAMPLES
    {SP, 24, "sp_long_sync"},             // SP_WAVE_LONG_SYNC_CYCLES
    {SP, 25, "sp_short_sync"},            // SP_WAVE_SHORT_SYNC_CYCLES
    {SP, 37, "sp_fs_tex"},                // SP_FS_STAGE_TEX_INSTRUCTIONS
    {SP, 38, "sp_fs_cflow"},              // SP_FS_STAGE_CFLOW_INSTRUCTIONS
    {SP, 39, "sp_fs_efu"},                // SP_FS_STAGE_EFU_INSTRUCTIONS
    {SP, 40, "sp_fs_full_alu"},           // SP_FS_STAGE_FULL_ALU_INSTRUCTIONS
    {SP, 41, "sp_fs_half_alu"},           // SP_FS_STAGE_HALF_ALU_INSTRUCTIONS
    {SP, 42, "sp_fs_bary"},               // SP_FS_STAGE_BARY_INSTRUCTIONS
    {SP, 44, "sp_fs_instr"},              // SP_FS_INSTRUCTIONS
    {SP, 50, "sp_pixels_killed"},         // SP_PIXELS_KILLED
    {SP, 51, "sp_icl1_req"},              // SP_ICL1_REQUESTS
    {SP, 52, "sp_icl1_miss"},             // SP_ICL1_MISSES
    {SP, 99, "sp_quads"},                 // SP_QUADS
    {SP, 151, "sp_efu_cycles"},           // SP_EFU_WORKING_CYCLES
    {SP, 154, "sp_branch_diverge"},       // SP_BRANCH_INS_DIVERGENCY_COUNT
    {HLSQ, 3, "hlsq_stall_sp_fs"},        // HLSQ_STALL_CYCLES_SP_FS_STAGE
    {HLSQ, 22, "hlsq_fs_stall"},          // HLSQ_FS_STALL_CYCLES
    {HLSQ, 39, "hlsq_fs_starving_sp"},    // HLSQ_FS_STARVING_SP
    {HLSQ, 45, "hlsq_fs_wave_ctx_cycles"},// HLSQ_STPROC_WAVE_CONTEXT_CYCLES_FS
    {HLSQ, 81, "hlsq_l0_ins_miss"},       // HLSQ_STPROC_L0_INS_MISS
    {HLSQ, 82, "hlsq_l0_ins_hit"},        // HLSQ_STPROC_L0_INS_HIT
    {RB, 27, "rb_3d_pixels"},             // RB_3D_PIXELS (= SP_PIXELS in every 12-24 pass)
    {CP, 1, "cp_always"},                 // A8XX_PERF_CP_ALWAYS_COUNT
}};

// "ras": geometry, raster coverage and depth (PC 7, TSE 4, RAS 4, LRZ 4, SP 4, RB 6, VPC 1, CP 1).
inline constexpr std::array<Counter, 31> ras_counters{{
    {PC, 13, "pc_draws"},                 // PC_US_3D_DRAWCALLS
    {PC, 10, "pc_instances"},             // PC_US_INSTANCES
    {PC, 11, "pc_dead_prim"},             // PC_US_DEAD_PRIM
    {PC, 12, "pc_live_prim"},             // PC_US_SLICE_LIVE_PRIM
    {PC, 69, "pc_ia_vertices"},           // PC_S_IA_VERTICES
    {PC, 70, "pc_ia_prims"},              // PC_S_IA_PRIMITIVES
    {PC, 73, "pc_vs_invocations"},        // PC_S_VS_INVOCATIONS
    {TSE, 7, "tse_input_prim"},           // TSE_BE_INPUT_PRIM
    {TSE, 9, "tse_trivial_rej"},          // TSE_BE_TRIVAL_REJ_PRIM
    {TSE, 13, "tse_zero_pixel"},          // TSE_BE_ZERO_PIXEL_PRIM
    {TSE, 15, "tse_visible_prim"},        // TSE_BE_OUTPUT_VISIBLE_PRIM
    {RAS, 5, "ras_super_tiles"},          // RAS_SUPER_TILES
    {RAS, 6, "ras_8x4_tiles"},            // RAS_8X4_TILES
    {RAS, 8, "ras_full_super_tiles"},     // RAS_FULLY_COVERED_SUPER_TILES
    {RAS, 9, "ras_full_8x4_tiles"},       // RAS_FULLY_COVERED_8X4_TILES
    {LRZ, 13, "lrz_prim_killed"},         // LRZ_PRIM_KILLED_BY_LRZ
    {LRZ, 15, "lrz_full_8x8"},            // LRZ_FULL_8X8_TILES
    {LRZ, 16, "lrz_partial_8x8"},         // LRZ_PARTIAL_8X8_TILES
    {LRZ, 17, "lrz_tile_killed"},         // LRZ_TILE_KILLED
    {SP, 99, "sp_quads"},                 // SP_QUADS
    {SP, 101, "sp_pixels"},               // SP_PIXELS
    {SP, 44, "sp_fs_instr"},              // SP_FS_INSTRUCTIONS
    {SP, 50, "sp_pixels_killed"},         // SP_PIXELS_KILLED
    {RB, 27, "rb_3d_pixels"},             // RB_3D_PIXELS
    {RB, 23, "rb_ps_invocations"},        // RB_PS_INVOCATIONS
    {RB, 18, "rb_z_pass"},                // RB_Z_PASS
    {RB, 19, "rb_z_fail"},                // RB_Z_FAIL
    {RB, 40, "rb_early_z"},               // RB_EARLY_Z_ARB3_GRANT
    {RB, 41, "rb_late_z"},                // RB_LATE_Z_ARB3_GRANT
    {VPC, 52, "vpc_rb_visible_prims"},    // VPC_BE_RB_VISIBLE_PRIMITIVES
    {CP, 1, "cp_always"},                 // A8XX_PERF_CP_ALWAYS_COUNT
}};

// "cp": the command processor's busy, starve, sync and wait-for-idle time (CP 13, PC 4, SP 3, HLSQ 2, RB 1).
inline constexpr std::array<Counter, 23> cp_counters{{
    {CP, 3, "cp_busy"},                   // CP_BUSY_CYCLES
    {CP, 2, "cp_busy_gfx_idle"},          // CP_BUSY_GFX_CORE_IDLE
    {CP, 13, "cp_cache_flush"},           // CP_CACHE_FLUSH
    {CP, 18, "cp_starve_ib1"},            // CP_SQE_PM4_STARVE_IB1
    {CP, 19, "cp_starve_ib2"},            // CP_SQE_PM4_STARVE_IB2
    {CP, 27, "cp_pipe_out_stall"},        // CP_SQE_PIPE_OUT_STALL
    {CP, 28, "cp_sync_stall"},            // CP_SQE_SYNC_STALL
    {CP, 29, "cp_pm4_wfi_stall"},         // CP_SQE_PM4_WFI_STALL
    {CP, 30, "cp_sys_wfi_stall"},         // CP_SQE_SYS_WFI_STALL
    {CP, 31, "cp_wait_other_pipe"},       // CP_WAIT_ON_OTHER_PIPE
    {CP, 36, "cp_draw_exec"},             // CP_SQE_DRAW_EXEC
    {CP, 39, "cp_mempool_empty"},         // CP_MEMORY_POOL_EMPTY
    {PC, 1, "pc_busy"},                   // PC_US_BUSY_CYCLES
    {PC, 8, "pc_starve_di"},              // PC_US_STARVE_CYCLES_DI
    {PC, 13, "pc_draws"},                 // PC_US_3D_DRAWCALLS
    {PC, 26, "pc_predraw_stalls"},        // PC_US_PREDRAW_STALLS
    {SP, 1, "sp_busy"},                   // SP_BUSY_CYCLES
    {SP, 7, "sp_nonexec"},                // SP_NON_EXECUTION_CYCLES
    {SP, 44, "sp_fs_instr"},              // SP_FS_INSTRUCTIONS
    {HLSQ, 1, "hlsq_busy"},               // HLSQ_BUSY_CYCLES
    {HLSQ, 2, "hlsq_stall_sp_state"},     // HLSQ_STALL_CYCLES_SP_STATE
    {RB, 27, "rb_3d_pixels"},             // RB_3D_PIXELS
    {CP, 1, "cp_always"},                 // A8XX_PERF_CP_ALWAYS_COUNT
}};

// A set the trigger names (set=NAME; default work). Every set ends with cp_always, the GPU clock of its rates.
struct CounterSet {
    const char* name;
    std::span<const Counter> counters;
};
inline constexpr std::array<CounterSet, 4> counter_sets{{
    {"work", work_counters}, {"sp", sp_counters}, {"ras", ras_counters}, {"cp", cp_counters},
}};
const CounterSet* find_set(std::string_view name) noexcept;

// The highest submit fence this process has issued, for the frame lines. Fences are one ring-wide seqno (the kernel's
// A830Fence), so every connection of the process counts on the same scale.
inline std::atomic<uint64_t> issued_fence{0};
inline void note_issued(uint64_t fence) noexcept
{
    uint64_t seen = issued_fence.load(std::memory_order_relaxed);
    while (fence > seen && !issued_fence.compare_exchange_weak(seen, fence, std::memory_order_relaxed)) {
    }
}

// Two kernel calls of NativeAdrenoAbiPerfMaxEntries each.
inline constexpr size_t max_counters = 32;
// Value 0 of a sample is the always-on clock (19.2 MHz), then the set's counters in table order.
inline constexpr size_t max_values = max_counters + 1;

enum class Site : uint8_t { binning = 0, rendering = 1 };
// Per site: begin[max_values], end[max_values], sum[max_values], 64-bit each. Only the sums are read back.
inline constexpr size_t site_bytes = 3 * max_values * sizeof(uint64_t);
inline constexpr size_t sample_bytes = 2 * site_bytes;
constexpr uint64_t begin_offset(Site site) { return uint64_t(site) * site_bytes; }
constexpr uint64_t end_offset(Site site) { return begin_offset(site) + max_values * sizeof(uint64_t); }
constexpr uint64_t sum_offset(Site site) { return end_offset(site) + max_values * sizeof(uint64_t); }

// Words of one bracket around a set of n counters: begin (barrier 3, reads 4 each), end (barrier, reads, barrier,
// sums 10 each, wait 1).
constexpr size_t begin_words(size_t n) { return 3 + 4 * (n + 1); }
constexpr size_t end_words(size_t n) { return 3 + 4 * (n + 1) + 3 + 10 * (n + 1) + 1; }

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

// One draw of a rendering draw IB as lower_draws emitted it: its words [begin, end) (the syncs before it, its state,
// the draw packet) and two facts of that emission.
struct DrawWords {
    uint32_t begin = 0, end = 0;
    bool fbf = false;      // the fragment stage reads its own colour attachments (framebuffer fetch)
    bool params = false;   // indirect base vertex / instance copied into the draw's constants (WFI per draw)
};
// The sample memory of n per-draw brackets: one rendering-shaped site per draw.
constexpr size_t draw_sample_bytes(size_t draws) { return draws * site_bytes; }
// Brackets each draw's words in place, draw i's sums at samples + i * site_bytes (its begin/end/sum layout as one
// site). Refused (ib unchanged) when a draw boundary is not a packet boundary (malformed) or lies inside a
// CP_COND_REG_EXEC / CP_COND_EXEC body (conditional), or the result exceeds max_words (too_large). When insertions
// is non-null it receives every original begin/end offset and its inserted word count, for rebasing draw-IB patches.
Refusal instrument_draws(std::vector<uint32_t>& ib, std::span<const DrawWords> draws, uint64_t samples,
                         std::span<const uint16_t> registers, size_t max_words, Insertions* insertions = nullptr);

// Packets of one draw's words that order or flush the GPU, as emitted (counted only while a capture asks for draws).
struct DrawSyncs {
    uint16_t wfi = 0, wait_for_me = 0, wait_mem_writes = 0, events = 0, memcpy = 0;
};
DrawSyncs count_syncs(std::span<const uint32_t> words);

// The facts of one draw of a detailed pass (trigger draws=NAME): no counters needed.
struct DrawFacts {
    uint64_t fsv = 0;                    // the fragment variant (an fsv line of the capture)
    uint32_t vertices = 0, instances = 0;   // indirect: the most the arguments can name
    uint8_t primitive = 0, index_type = 0;  // vfd::PrimitiveType, vfd::IndexType
    bool indirect = false, blend = false, fbf = false, params = false, depth_test = false, depth_write = false;
    uint32_t samples = 1, words = 0;
    DrawSyncs syncs;
};

// What the line for one profiled chunk says besides its counters; filled at encode time.
struct PassInfo {
    uint32_t width = 0, height = 0, draws = 0, tiles = 0, first_tile = 0, ibs = 0;
    const char* mode = "sysmem";   // "gmem" or "sysmem"
    std::string fragments;         // distinct fragment function names, comma separated
    std::string variants;          // their fragment variants (fsv ids, hex), in the same order
    std::vector<DrawFacts> draw_facts;   // a detailed pass only
};

// Owned by a render chunk: the sample memory (in the chunk's manifest) and what the line needs.
struct Sample {
    std::shared_ptr<const void> keep;   // the sample BO
    std::byte* cpu = nullptr;
    std::shared_ptr<const void> draw_keep;   // per-draw brackets (brackets=draw): one site per draw
    std::byte* draw_cpu = nullptr;
    size_t draw_bytes = 0;
    uint64_t pass = 0, capture = 0;
    Wraps wraps;
    PassInfo info;
};

// The ir3 statistics of a fragment variant (its fsv line).
struct VariantStats {
    std::string name;
    uint32_t instrs = 0, nops = 0, preamble = 0, mov = 0, cov = 0, loops = 0, ss = 0, sy = 0, sstall = 0, systall = 0;
    uint32_t cat[8] = {};
    uint32_t full_regs = 0, half_regs = 0, max_waves = 0, wave = 0, constlen = 0, branchstack = 0;
    uint64_t private_bytes = 0;
    bool discard = false;
};
std::string format_variant(uint64_t id, const VariantStats&);

// The sums of one site, the clock first; decoded from the sample memory after the fence (max_values slots; the
// first set-size + 1 are meaningful).
std::array<uint64_t, max_values> sums(const std::byte* site);
std::array<uint64_t, max_values> sums(const std::byte* cpu, Site site);
// One output line: "pass ..." (full) or "p ..." (compact: values in the header's counter order) with the counters of
// each site that ran (b binning, r rendering), the fence of its submission.
std::string format_line(const Sample&, const CounterSet&, std::span<const uint64_t> binning,
                        std::span<const uint64_t> rendering, uint64_t chunk_ticks, double t_ms, uint64_t fence,
                        bool compact);
// The draw lines of a detailed pass: "draw P I ..." facts, and "drawc P I us=.. v,v,.." with per-draw brackets.
std::string format_draws(const Sample&, const CounterSet&);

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
    std::span<const uint16_t> registers() const noexcept { return {registers_.data(), set_->counters.size()}; }
    const CounterSet& set() const noexcept { return *set_; }
    // While capturing: whether a pass with these fragment functions gets draw lines (trigger draws=NAME, one of
    // them), and per-draw brackets on top (brackets=draw).
    bool wants_draws(std::string_view fragments) noexcept;
    bool draw_brackets() noexcept;
    // While capturing: the fsv line of a fragment variant, once per capture.
    bool variant_known(uint64_t id) noexcept;
    void variant(uint64_t id, const VariantStats&) noexcept;
    // A frame boundary (WindowServer's commitAndWaitUntilSubmitted, a drawable present): every pass whose fence is
    // at most fence belongs to this frame or an earlier one.
    void frame(const char* kind, uint64_t fence) noexcept;
    // A profiled chunk: its pass number and the capture it belongs to.
    void claim(Sample&) noexcept;
    void skipped(Refusal) noexcept;
    // After the chunk's fence: one line when the chunk ran in the open capture.
    void retired(const Sample&, bool ok, uint64_t chunk_ticks, uint64_t fence) noexcept;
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
    std::array<uint16_t, max_counters> registers_{};
    const CounterSet* set_ = &counter_sets[0];
    bool capturing_ = false, compact_ = false, brackets_ = false;
    char draws_[64] = {};
    uint64_t frames_ = 0;
    std::vector<uint64_t> variants_;   // fsv ids written in this capture
};

} // namespace piano::a830::render::perf
