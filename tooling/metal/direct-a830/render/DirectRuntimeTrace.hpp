/* SPDX-License-Identifier: MIT */
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <span>
#include <string>
#include <string_view>

namespace piano::a830::render {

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
// File contents (all optional, key=value lines):
//   frames=N     frames to trace, default 3
//   match=S      function-name substring for the per-draw dump; empty = no
//                per-draw dump
//   descriptors=1  dump matching draws' descriptor heaps and submit mappings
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
    RuntimeTrace(const RuntimeTrace&) = delete;
    RuntimeTrace& operator=(const RuntimeTrace&) = delete;

    // Host-test injection; the defaults are the /var/tmp paths and the real
    // CLOCK_MONOTONIC. set_clock lets tests drive the rate limit directly.
    void set_trigger_path(std::string path);
    void set_output_path(std::string path);
    void set_clock(std::function<uint64_t()> clock);

    // Submit-path rate-limited trigger check. Returns true when the capture
    // was armed by this call; the caller must not count that submit as a
    // traced frame.
    bool check();

    // Submit-path frame consumption; closes the capture when the quota is
    // exhausted.
    void frame();

    // True while a capture is active, i.e. its pass and draw lines are being
    // emitted.
    bool capturing() const;

    // Per-draw match for the armed capture: the substring must occur in the
    // vertex or the fragment function name. Empty match never hits.
    bool matches(std::string_view vertex_name, std::string_view fragment_name) const;
    bool descriptors() const;

    // Append one line to the capture output (os_log fallback when the output
    // could not be opened).
    void emit(std::string_view line);

    // Capture-local pass id for the pass/draw trace lines; resets when a
    // capture is armed.
    uint64_t next_pass_id();

    // Hex of the first `limit` bytes, space-separated byte pairs.
    static void append_hex(std::string& line, std::span<const std::byte> bytes, size_t limit);

    // Observability for the host tests.
    uint64_t captures() const;
    uint64_t file_lines() const;
    uint64_t os_log_lines() const;
    bool output_open_failed() const;
    // Last line routed through os_log (tests assert the fallback notice).
    std::string last_log_line() const;

private:
    enum class State { idle, active, done };

    bool arm_locked();
    void close_locked();
    void emit_locked(std::string_view line);

    mutable std::mutex mutex_;
    std::function<uint64_t()> clock_;
    std::string trigger_path_;
    std::string output_path_;
    void* output_ = nullptr; // FILE*, owned while the capture is active.
    bool open_failed_ = false;
    State state_ = State::idle;
    uint64_t next_check_ns_ = 0;
    long mtime_sec_ = 0, mtime_nsec_ = 0;
    int frames_left_ = 0;
    bool descriptors_ = false;
    uint64_t captures_ = 0, file_lines_ = 0, os_log_lines_ = 0, pass_seq_ = 0;
    std::string match_;
    std::string last_log_line_;
    void* log_ = nullptr; // os_log_t
};

} // namespace piano::a830::render
