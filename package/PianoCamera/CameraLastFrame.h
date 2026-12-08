// SPDX-License-Identifier: GPL-2.0-or-later
// The ABI 1 last frame's buffer (memory type 0, 16 MiB) as a lease of the system's memory: POLICY-system-memory.md
// (private/host-checks/20261207-memory) rule 2.1 M3 and gap C1. Before: the buffer was taken when the camera thread started and
// held for the boot, 16 MiB of wired memory with the camera unused. Now:
//
//   before the first capture   no buffer. Info says status 1 (no capture yet); memory type 0 answers kIOReturnBadArgument.
//   a capture                  the camera thread allocates the buffer when the lease has none (the first capture, or the first
//                              after one went back): pageable, scattered, page aligned. An alignment above the page size makes an
//                              IOBufferMemoryDescriptor one physically contiguous run on this 4 KiB-page kernel, so the lease is
//                              never asked for one. The frame is copied in by the CPU; no hardware touches this buffer.
//   idle                       30 s after the capture the buffer goes back (the frame backing's idle time on the memory line,
//                              IMPL-WP6), by the camera thread's serve loop: the one owner of the release.
//   mapped                     a client connection that was handed memory type 0 keeps the buffer: the idle time passes, the
//                              lease answers `kept` and stops waiting. The next capture reuses the buffer. When the last such
//                              connection is gone the buffer is due at once. (IOConnectUnmapMemory64 gives a driver no call
//                              back, so "mapped" is kept per connection, from its first mapping to its close.)
//
// The pure half, host-tested (tests/camera_lastframe_host.cpp). PianoCamera.cpp keeps the descriptor and calls these under
// gServeLock; times are mach_absolute_time ticks and deadlines are absolute.
#pragma once
#include <stdint.h>

namespace pianocamera::lastframe {

// The idle time of the last frame's buffer, in milliseconds.
constexpr uint32_t kIdleMs = 30000;

enum class Expire { none, released, kept };

class Lease {
 public:
  bool backed() const { return backed_; }           // a buffer exists (the descriptor is published)
  bool busy() const { return busy_; }               // a capture runs: the frame copy may write the buffer
  unsigned maps() const { return maps_; }           // connections that keep the buffer
  uint64_t deadline() const { return deadline_; }   // when an idle, unmapped buffer goes back; 0: no pending release
  uint32_t allocations() const { return allocations_; }
  uint32_t releases() const { return releases_; }

  // The camera thread takes a request: true when this capture must allocate the buffer first. No release until endCapture().
  bool beginCapture()
  {
    busy_ = true;
    deadline_ = 0;
    return !backed_;
  }
  // The buffer this capture allocated is published.
  void allocated()
  {
    backed_ = true;
    ++allocations_;
  }
  // The capture is over (a frame kept, or none): the buffer, if any, is idle until `deadline`.
  void endCapture(uint64_t deadline)
  {
    busy_ = false;
    deadline_ = backed_ ? deadline : 0;
  }

  // A connection was handed memory type 0 (once per connection).
  void mapped() { ++maps_; }
  // The last keeping connection is gone: the buffer is due at once when its idle time had passed and nothing waits for it.
  void unmapped(uint64_t now)
  {
    if (maps_) --maps_;
    if (backed_ && !busy_ && !maps_ && !deadline_) deadline_ = now;
  }

  // The serve loop's deadline passed. `released`: the caller releases the descriptor (the lease has no buffer now);
  // `kept`: a connection maps the buffer, the lease stops waiting (unmapped() makes it due later); `none`: nothing to do.
  Expire expire(uint64_t now)
  {
    if (!backed_ || busy_ || !deadline_) return Expire::none;
    if (now < deadline_) return Expire::none;
    deadline_ = 0;
    if (maps_) return Expire::kept;
    backed_ = false;
    ++releases_;
    return Expire::released;
  }

 private:
  bool backed_ = false, busy_ = false;
  unsigned maps_ = 0;
  uint64_t deadline_ = 0;
  uint32_t allocations_ = 0, releases_ = 0;
};

}  // namespace pianocamera::lastframe
