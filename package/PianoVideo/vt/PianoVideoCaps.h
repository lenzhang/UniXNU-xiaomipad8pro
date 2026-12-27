// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro commit 3365412ecd7bfe63fd7a7c83e309a25c8bec6119
// Copyright (c) 2026 Leo Zhang.
// Authoritative SM8750 Iris VPU 3.5 decoder capability table derived from Linux
// drivers/media/platform/qcom/iris/ (iris_platform_sm8550.h, iris_platform_vpu3x.c,
// iris_platform_common.h, iris_hfi_gen2.c, iris_hfi_gen2_defines.h, iris_hfi_gen2_command.c).
#pragma once
#include <stdint.h>

namespace pianovideo { namespace caps {

// Platform instance & core capabilities for SM8750 (qcom,sm8750-iris):
//   iris_platform_sm8550.h:17-28 (sm8750_data.inst_caps in iris_platform_vpu3x.c:218)
//   iris_platform_common.h:25-26 (MAXIMUM_FPS, NUM_MBS_8K)
//   iris_platform_vpu3x.c:198-228 (num_vpp_pipe, max_session_count, core mbpf/mbps)
constexpr uint32_t kMinWidth = 96;
constexpr uint32_t kMaxWidth = 8192;
constexpr uint32_t kMinHeight = 96;
constexpr uint32_t kMaxHeight = 8192;
constexpr uint32_t kMaxMbpf = 139264;       // (8192 * 4352) / 256 (NUM_MBS_8K)
inline bool dimensionsSupported(uint32_t width, uint32_t height) {
  if (width < kMinWidth || height < kMinHeight || width > kMaxWidth || height > kMaxHeight || ((width | height) & 1u))
    return false;
  const uint64_t mbw = (uint64_t(width) + 15u) / 16u;
  const uint64_t mbh = (uint64_t(height) + 15u) / 16u;
  return mbw * mbh <= kMaxMbpf;
}

inline bool codedDimensionsSupported(uint32_t width, uint32_t height) {
  if (!width || !height || width > kMaxWidth || height > kMaxHeight) return false;
  const uint64_t mbw = (uint64_t(width) + 15u) / 16u;
  const uint64_t mbh = (uint64_t(height) + 15u) / 16u;
  return mbw * mbh <= kMaxMbpf;
}

} }
