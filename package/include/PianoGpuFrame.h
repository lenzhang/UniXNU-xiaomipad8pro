// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

// A frame's reader (a display) to PianoA830 when the GPU has finished the frame it waited for: callPlatformFunction(
// kPianoGpuFrameFunction, false, PianoGpuFrame *). The GPU's clock follows wanted; NotReady when the frame's GPU time is not known.
// After yzddmr6/onepluspad-2pro-macos drivers/soc/gpu/GpuFrame.h, whose call also waits for the surfaces: here the display's own fence
// wait, which serves the cursor meanwhile, has done that.
constexpr const char *kPianoGpuFrameFunction = "piano-gpu-frame";

struct PianoGpuFrame {
  uint32_t fence;    // the frame's last job on the ring
  uint64_t wanted;   // when the reader needed it (mach_absolute_time)
  uint64_t period;   // a frame that misses wanted is needed this much later
};
