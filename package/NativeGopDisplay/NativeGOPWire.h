// SPDX-License-Identifier: GPL-2.0-or-later
// Actual firmware scanout transfer, not a compositor or hardware vblank ABI.
#pragma once
#include <stdint.h>
// Scanout format (NGPMode) and frame formats (NGPSwap.format). A half-float frame is RGBA 16F rows, converted to the scanout's BGRX by the
// client on the GPU: LINEAR holds linear light (encoded to sRGB on the way), ENCODED holds values already sRGB-encoded.
enum { NGP_BGRX8888=1,NGP_RGBA16F_LINEAR=2,NGP_RGBA16F_ENCODED=3,NGP_VERSION=1 };
struct NGPMode {uint32_t version,format;uint64_t width,height,stride,bytes;};
struct NGPTransfer {uint64_t sequence,bytes;};
// GPU hand-off (boot-arg fb-gpu=1): the display driver offers a finished frame instead of copying it. A privileged client waits for it
// (selector 2: the frame's pages are mapped read/write into the caller, at address), lets the GPU copy it into the scanout mapping (client
// memory type 1, writable) and then completes it (selector 3), which retires the swap. Nothing here copies pixels.
enum { NGP_METHOD_MODE=0,NGP_METHOD_WAIT_SWAP=2,NGP_METHOD_COMPLETE_SWAP=3,NGP_MEMORY_SCANOUT_RW=1 };
// Display hold (UniXNU-piano 2026-12-14, GopDisplayHold.h): selector 6 takes a hold for the calling task (in ticket 0, out its ticket) or
// ends the caller's own ticket (in and out that ticket). A swap submitted while a hold taken before it is outstanding is programmed only
// once the hold ended: WindowServer's frontend commits without waiting for the scheduling. 4 and 5 are PianoA830's BAND and WAIT_SWAP2.
// An end with NGP_HOLD_FAILED set in the ticket fails the hold instead (its frame never got a covering submission): the swaps it covers
// are dropped, never programmed. Tickets count up from 1 and never reach the bit; a driver without it treats such an end as a stray.
enum { NGP_METHOD_HOLD=6 };
static constexpr uint64_t NGP_HOLD_FAILED = 1ull << 63;
struct NGPHold {uint64_t ticket;};
// Shown surfaces (UniXNU-piano 2026-12-25, W-220): with selector 7 the caller hands over what it drew into the IOSurface with this id, as its
// task knows it, and learns whether that is for the display (in: the id; out: shown). A hold keeps swaps back and nothing else, so
// WindowServer's frontend takes one only when every surface it hands over is; a picture drawn for another reader waits for its submission.
// PianoA830 answers from the state of the surface at this moment (NativeAdrenoScanout.h): asked at every hand-over, never kept. Render
// server only.
enum { NGP_METHOD_SURFACE_SHOWN=7 };
struct NGPSurface {uint32_t surface_id,shown;};
// PianoA830 alone asks 8, for each connection it opens (GopDesktopTiles.h): in the pid of a WindowServer, 0 for anyone else; out whether the
// desktop is tiles. No process can call it.
enum { NGP_METHOD_DESKTOP_TILES=8 };
struct NGPDesktopTiles {uint32_t window_server,tiles;};
struct NGPWait {uint64_t timeout_ms;};
struct NGPSwap {uint64_t sequence,address,bytes,stride;uint32_t width,height,format,reserved;};
struct NGPComplete {uint64_t sequence;uint32_t status,reserved;};
static_assert(sizeof(NGPWait)==8 && sizeof(NGPSwap)==48 && sizeof(NGPComplete)==16 && sizeof(NGPHold)==8 && sizeof(NGPSurface)==8,"GOP hand-off ABI");
static_assert(sizeof(NGPMode)==40 && sizeof(NGPTransfer)==16,"GOP transfer ABI");

// A decoded frame for a CPU reader (a capture, software composition): the source is the UBWC frame at NGPSource.layout, the answer
// a new, completed IOSurface of rows. The panel scans the source itself. The mapping id remains in NGPSwap.
enum { NGP_DECODE_BGRA = 5 };
struct NGPImage {
    uint64_t modifier, offset, pitch, bytes, flagsOffset, flagsPitch, flagsBytes;
};
struct NGPSource { NGPSwap frame; NGPImage layout; };
struct NGPProduced { NGPComplete done; NGPImage layout; uint32_t surfaceID, padding; };
