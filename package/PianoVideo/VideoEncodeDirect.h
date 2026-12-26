// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
#pragma once
#include "VideoDirect.h"
#include "VideoEncode.h"

namespace pianovideo::enc {

inline session::DirectPlan planRawInput(uint32_t format, const session::DirectSurface &surface, const Geometry &g,
                                        bool fullRange = false)
{
  // NV12 and P010 have the same plane layout for either range. Their samples must
  // already match the session's color signaling before DMA can use them.
  if ((g.tenBit ? !isP010(format) : format != k420f && format != k420v) || isFullRange(format) != fullRange)
    return {0, 0, "format"};
  return session::directPlan(surface, g.stride, g.scanlines, g.rawBytes);
}

// The VT worker owns a prepared source until the transaction consumes this pointer. Retirement returns it to the worker
// only after the arena leaves and bank TLB are confirmed, so the worker can complete/unlock outside the core-operation lock.
struct DirectInput {
  const uint64_t *pages = nullptr;
  const uint8_t *cpu = nullptr;  // plane 0, for cache maintenance
  unsigned count = 0;
  bool (*release)(DirectInput *) = nullptr;
};
constexpr int kCopyRawInput = 2;  // direct admission refused before touching the RAW slot

struct RetiredInputs {
  DirectInput *input[kRaws] = {};
  bool release()
  {
    bool ok = true;
    for (auto *&source : input) {
      if (source && !source->release(source)) ok = false;
      source = nullptr;
    }
    return ok;
  }
};

} // namespace pianovideo::enc
