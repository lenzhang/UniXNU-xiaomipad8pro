/* SPDX-License-Identifier: MIT */
#pragma once

#include "../gfx/DirectGraphicsPipeline.hpp"
#include "DirectBrspAblation.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace piano::a830::render {

enum ImageFlags : uint32_t {
    kImageFlagTiled = 1u << 0,
    kImageFlagUbwc = 1u << 1,
    kImageFlagSampledTexture = 1u << 2,
    kImageFlagResolve = 1u << 3,
    kImageFlagPrePassSnapshot = 1u << 4,
};

// Fixed 64-byte little-endian header written before linear pixel rows in each
// .pimg file under /var/tmp/piano-direct-images/.
struct alignas(8) ImageFileHeader {
    char magic[8];            // "PIMG0001"
    uint32_t header_bytes;    // sizeof(ImageFileHeader) == 64
    uint32_t width;           // texel width
    uint32_t height;          // texel height
    uint32_t row_bytes;       // linear payload row stride in bytes
    uint32_t metal_format;    // MTLPixelFormat numeric value
    uint32_t bytes_per_pixel; // texel/block size in bytes
    uint32_t src_row_pitch;   // original GPU surface row_pitch in bytes
    uint32_t flags;           // ImageFlags bitmask
    uint64_t iosurface_id;    // IOSurfaceGetID (0 if private/non-IOSurface)
    uint64_t pass_id;         // capture-local pass id
    uint64_t bo_handle;       // GPU BO handle
};
static_assert(sizeof(ImageFileHeader) == 64, "ImageFileHeader must be 64 bytes");

struct ImageTextureKey {
    uint64_t bo_handle = 0;
    uint64_t iosurface_id = 0;
    uint64_t offset = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t metal_format = 0;
    uint32_t mip = 0;
    uint32_t layer = 0;
    auto operator<=>(const ImageTextureKey&) const = default;
};

enum class TraceScalar : uint8_t { boolean, signed_int, unsigned_int, floating, raw };
struct TraceConstant {
    uint32_t index = 0;
    TraceScalar type = TraceScalar::raw;
    uint8_t width = 0, components = 1;
    uint64_t value = 0;
    std::vector<std::byte> bytes; // Original packed Metal lanes, when available.
    std::string name;
};

// Immutable compiler-owned metadata, built once with the pipeline. Formatting
// is deferred until a capture matches it; the first-draw path also supplies
// the vertex buffer slots that are actually bound for that draw.
struct PipelineTrace {
    struct Stage {
        std::vector<TraceConstant> constants;
        std::vector<gfx::Varying> inputs, outputs;
        uint32_t shader_buffers = 0;
    };
    std::string vertex_name, fragment_name;
    std::array<Stage, 2> stages;
};

// Runtime trace trigger for the Direct render engine. This complements, and
// never replaces, the env-only switches (PIANO_DIRECT_TRACE,
// PIANO_METAL_DIRECT_TRACE, PIANO_DIRECT_RD_DUMP): those are read once at
// engine creation and can never reach an already-running WindowServer.
//
// Trigger: the file /var/tmp/piano-direct-trace. The submit path stats it at
// most once per second (monotonic-clock compare; no thread, no extra syscall
// more often than 1 Hz). An absent file is zero work beyond that stat: no
// allocation, no formatting, no open.
//
// File contents (all optional, whitespace- or newline-separated key=value tokens):
//   frames=N       frames to trace, default 3
//   match=S        function-name substring for the per-draw dump; empty = no
//                  per-draw dump
//   descriptors=1  dump matching draws' descriptor heaps and submit mappings
//   programs=1     dump complete shader objects and actual child-IB PM4 bytes
//                  (bounded by the hard output byte cap: 16 MiB/capture,
//                  64 MiB cumulative file cap)
//   heap=1         log Direct heap creation, >= 1 MiB placement/aliasable/
//                  dealloc/lease-release events, and full refusal dumps
//                  (bounded by frames= and a 4 MiB per-capture byte cap)
//   ablate=<L>     live BR_SP ablation switches (subset of A-G, or "none");
//                  remains active while the trigger file is present and
//                  restores normal behaviour at the next submit when removed
//   submits=1      emit one compact wall-clock line per synchronous submit
//                  with submit id, start/end timestamps, pass and draw pipelines
//   split=1        live control: one render pass (and encoder) per submit;
//                  remains active while the trigger file is present
//   images=1       after pass completion, dump post-pass color0 (linear layout,
//                  64-byte PIMG0001 header), sampled textures (once each), and
//                  one manifest line per pass to /var/tmp/piano-direct-images/
//                  (hard caps: 512 MiB total, 64 passes; filterable with match=)
//   images_max=N   maximum passes to dump when images=1, clamped to [0, 64]
//
// Host tests may override the default /var/tmp paths with
// PIANO_DIRECT_TRACE_TRIGGER, PIANO_DIRECT_TRACE_OUTPUT, and
// PIANO_DIRECT_TRACE_IMAGES_DIR.
//
// A frame is one DirectRenderEngine::submit() call — the command-buffer
// commit, with or without a display present, as the engine sees it. The
// submit that detects the file is NOT itself traced; the next N submits'
// frames are, so the pass lines for an armed capture are emitted at their
// encode time (encode happens after the detecting submit returns).
//
// After the N frames the capture closes and re-arms only when the trigger
// file's mtime changes: one touch is one capture, not an endless stream.
// Output appends to /var/tmp/piano-direct-trace.out, opened per capture and
// closed at the end. If the open fails (the iconservicesagent/WindowServer
// sandbox denies the path), every line goes to os_log instead (subsystem
// com.unixnu.piano.direct, category "trace", %{public}s); the first os_log
// line says so. A write or open failure never aborts or blocks a frame.
class RuntimeTrace {
public:
    RuntimeTrace();
    ~RuntimeTrace();
    RuntimeTrace(const RuntimeTrace&) = delete;
    RuntimeTrace& operator=(const RuntimeTrace&) = delete;

    // Host-test injection; the defaults are the /var/tmp paths and the real
    // CLOCK_MONOTONIC. set_clock lets tests drive the rate limit directly.
    void set_trigger_path(std::string path);
    void set_output_path(std::string path);
    void set_images_dir(std::string path);
    void set_clock(std::function<uint64_t()> clock);
    void set_wall_clock(std::function<int64_t()> clock);
    void set_uptime_clock(std::function<uint64_t()> clock);
    void set_heap_byte_limit(size_t bytes);
    void set_output_byte_limit(size_t bytes);
    void set_max_file_bytes(size_t bytes);
    void set_image_byte_limit(size_t bytes);
    void set_image_pass_limit(uint32_t passes);

    // Submit-path rate-limited trigger check. Returns true when the capture
    // was armed by this call; the caller must not count that submit as a
    // traced frame.
    bool check();

    // Encode-path live-control refresh. Zero work (one atomic load) unless a
    // live control (ablate=) is currently active; when active, re-stats the
    // trigger so deleting or editing the file takes effect on the next encode
    // and submit without waiting for the 1 Hz idle poll.
    void refresh_controls();

    // Active runtime BR_SP ablation bitmask (PIANO_BRSP_ABLATE_*). Lock-free.
    uint32_t ablate_mask() const noexcept { return ablate_mask_.load(std::memory_order_acquire); }
    // Active runtime one-pass-per-submit split control. Lock-free.
    bool split() const noexcept { return split_.load(std::memory_order_acquire); }
    static uint32_t parse_ablate_mask(std::string_view value);
    static std::string format_ablate_mask(uint32_t mask);

    // Rate-limited trigger check for heap entry points (newHeapWithDescriptor
    // and heap refusals). Arms immediately only when the trigger file enables
    // heap=1; leaves non-heap triggers for submit()'s check().
    bool check_heap();

    // Submit-path frame consumption; closes the capture when the quota is
    // exhausted.
    void frame();

    struct PassOptions {
        bool locked = false;
        bool text = false, images = false, images_requested = false, details = false;
        bool programs = false, descriptors = false, submits = false, has_match = false;
    };

    // A pass sees one set of options. Idle encoding only loads the atomic;
    // trigger polling and frame accounting still belong to submission.
    PassOptions pass_options() const;

    // True while a capture is active, i.e. its pass and draw lines are being
    // emitted.
    bool capturing() const;

    // Per-draw match for the armed capture: the substring must occur in the
    // vertex or the fragment function name. Empty match never hits.
    bool matches(std::string_view vertex_name, std::string_view fragment_name);
    // Pure pattern check for images=1 pass filtering: empty match matches every
    // pass; non-empty matches vertex or fragment substring without side effects.
    bool matches_pattern(std::string_view vertex_name, std::string_view fragment_name) const;
    bool has_match() const;
    bool descriptors() const;
    bool programs() const;
    bool submits() const;
    bool pass_detail_enabled() const;
    bool heap() const;
    // Lock-free fast check for encode/submit paths when images=1 is inactive.
    bool images_active() const noexcept { return images_active_.load(std::memory_order_acquire); }
    bool images_capturing() const;

    // Live image capture helpers (/var/tmp/piano-direct-images/).
    bool begin_image_pass(uint64_t& capture_id);
    std::optional<std::string> find_dumped_texture(const ImageTextureKey& key) const;
    std::string write_image_file(const std::string& filename, const ImageFileHeader& header,
                                 std::span<const std::byte> pixels,
                                 const ImageTextureKey* dedup_key = nullptr);
    void emit_image_manifest_line(std::string_view line);
    std::string image_process_tag() const;

    // Graphics compiler hooks. Both return immediately when no capture is
    // active. Creation is logged immediately for a match; otherwise the first
    // matching draw logs the saved metadata and its actual VS buffer slots.
    static bool any_capturing();
    static bool any_heap_capturing();
    static void pipeline_created(std::shared_ptr<const PipelineTrace> pipeline);
    static void pipeline_prepared(std::shared_ptr<const PipelineTrace> pipeline,
                                  gfx::Program stage, std::span<const gfx::GpuRange> buffers);

    // Direct heap trace hooks. Return immediately when no heap=1 capture is
    // active; bounded by the active capture's frames quota and byte cap.
    static void emit_heap(std::string_view line);
    static void emit_heap_lines(std::span<const std::string> lines);
    bool emit_heap_line(std::string_view line);

    // Append one line to the capture output (os_log fallback when the output
    // could not be opened). Returns false once the hard output byte cap is hit.
    bool emit(std::string_view line);

    // Capture-local pass and submit ids; both reset when a capture is armed.
    uint64_t next_pass_id();
    uint64_t next_submit_id();

    // Wall-clock timestamp (CLOCK_REALTIME, microseconds since Unix epoch) and
    // local-time formatter matching macOS `log show` wall clock.
    int64_t wall_us() const;
    // Monotonic uptime timestamp (CLOCK_UPTIME_RAW, microseconds since boot),
    // matching PianoA830 kernel `kNowUs()` (`mach_absolute_time()`).
    uint64_t uptime_us() const;
    static std::string format_wall_time_us(int64_t epoch_us);

    // Hex of the first `limit` bytes, space-separated byte pairs.
    static void append_hex(std::string& line, std::span<const std::byte> bytes, size_t limit);

    // Observability for the host tests.
    uint64_t captures() const;
    uint64_t file_lines() const;
    uint64_t os_log_lines() const;
    uint64_t heap_bytes() const;
    bool heap_truncated() const;
    uint64_t output_bytes() const;
    bool output_truncated() const;
    uint32_t image_passes_written() const;
    uint32_t image_textures_written() const;
    uint64_t image_bytes_written() const;
    bool images_truncated() const;
    uint32_t image_pass_limit() const;
    static constexpr size_t kDefaultOutputByteLimit = 16u * 1024u * 1024u;
    static constexpr size_t kDefaultMaxFileBytes = 64u * 1024u * 1024u;
    static constexpr size_t kDefaultMaxImageBytes = 512ull * 1024ull * 1024ull;
    static constexpr uint32_t kHardMaxImagePasses = 64u;
    bool output_open_failed() const;
    // Last line routed through os_log (tests assert the fallback notice).
    std::string last_log_line() const;

private:
    enum class State { idle, active, done };
    struct ImageCaptureState;

    bool arm_locked();
    bool arm_parsed_locked(int frames, std::string pattern, bool descriptors, bool programs,
                           bool heap, bool submits, bool split, uint32_t ablate,
                           bool images, uint32_t images_max);
    bool ensure_image_state_locked();
    void close_image_state_locked();
    void emit_image_manifest_locked(std::string_view line, bool control_line = false);
    void apply_controls_locked(uint32_t ablate, bool split, long sec, long nsec, uint64_t ino, int64_t size);
    void clear_controls_locked();
    bool control_stat_matches_locked(long sec, long nsec, uint64_t ino, int64_t size) const;
    void close_locked();
    bool emit_locked(std::string_view line, bool control_line = false);
    void write_raw_locked(std::string_view line);
    bool emit_heap_locked(std::string_view line);
    bool matches_locked(std::string_view vertex_name, std::string_view fragment_name) const;
    void trace_pipeline(const PipelineTrace& pipeline, std::string_view origin,
                        std::span<const uint8_t> vertex_buffers);
    void trace_pipeline_locked(const PipelineTrace& pipeline, std::string_view origin,
                               std::span<const uint8_t> vertex_buffers);

    mutable std::mutex mutex_;
    std::function<uint64_t()> clock_;
    std::function<int64_t()> wall_clock_;
    std::function<uint64_t()> uptime_clock_;
    std::string trigger_path_;
    std::string output_path_;
    std::string images_dir_;
    void* output_ = nullptr; // FILE*, owned while the capture is active.
    bool open_failed_ = false;
    State state_ = State::idle;
    uint64_t next_check_ns_ = 0;
    long mtime_sec_ = 0, mtime_nsec_ = 0;
    bool control_stat_valid_ = false;
    long control_mtime_sec_ = 0, control_mtime_nsec_ = 0;
    uint64_t control_ino_ = 0;
    int64_t control_size_ = 0;
    std::atomic<uint32_t> ablate_mask_{PIANO_BRSP_ABLATE_NONE};
    std::atomic<bool> split_{false};
    std::atomic<bool> live_controls_{false};
    std::atomic<bool> images_active_{false};
    std::atomic<bool> capture_active_{false};
    int frames_left_ = 0;
    bool descriptors_ = false;
    bool programs_ = false;
    bool submits_ = false;
    bool heap_ = false;
    bool images_ = false;
    bool heap_registered_ = false;
    bool heap_truncated_ = false;
    bool output_truncated_ = false;
    bool images_truncated_ = false;
    size_t heap_bytes_ = 0;
    size_t heap_byte_limit_ = 4 * 1024 * 1024;
    size_t output_bytes_ = 0;
    size_t output_byte_limit_ = kDefaultOutputByteLimit;
    size_t max_file_bytes_ = kDefaultMaxFileBytes;
    size_t effective_output_limit_ = kDefaultOutputByteLimit;
    size_t image_byte_limit_ = kDefaultMaxImageBytes;
    size_t effective_image_byte_limit_ = kDefaultMaxImageBytes;
    uint64_t image_bytes_written_ = 0;
    uint32_t image_pass_cap_override_ = kHardMaxImagePasses;
    uint32_t image_pass_limit_ = kHardMaxImagePasses;
    uint32_t image_passes_written_ = 0;
    uint32_t image_textures_written_ = 0;
    bool file_cap_exhausted_ = false;
    uint64_t captures_ = 0, file_lines_ = 0, os_log_lines_ = 0, pass_seq_ = 0, submit_seq_ = 0;
    std::string match_;
    std::string last_log_line_;
    std::vector<const PipelineTrace*> traced_pipelines_;
    std::unique_ptr<ImageCaptureState> image_state_;
    void* log_ = nullptr; // os_log_t
};

} // namespace piano::a830::render
