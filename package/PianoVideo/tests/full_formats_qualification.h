// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// The original fixed AVC qualification vector, used only by host tests.
#pragma once
#include "../vt/PianoVideoVTContract.h"
#include "../VideoFixture.h"
namespace pianovideo { namespace vtcontract {
constexpr uint32_t kFixtureAuBytes = 1u << 20;
constexpr uint32_t kParameterBytes = 35; // start4+SPS22+start4+PPS5
// Read only the bounded slice-header prefix needed for the supported progressive
// Baseline SPS (POC type2). Emulation prevention is skipped without an extra copy.
using nal::Bits;
inline bool idr(const uint8_t *p, uint32_t n, uint32_t cap = kFixtureAuBytes) {
  if (!p || n < 4 || n > cap - kParameterBytes - 4 || p[0] != 0x65) return false;
  Bits b{p + 1, n - 1};
  const uint32_t first = b.ue(), slice = b.ue(), pps = b.ue();
  const uint32_t frame = b.read(4), id = b.ue();
  // No P/B slices or multiple slices/pictures; one IDR starts the only AU.
  return b.good && first == 0 && (slice == 2 || slice == 7) && pps == 0 && frame == 0 && id <= 65535;
}
inline bool sample(const uint8_t *p, uint32_t n, uint32_t cap = kFixtureAuBytes) {
  return p && n >= 8 && n <= cap - kParameterBytes && vtwire::be32(p) == n - 4 && idr(p + 4, n - 4, cap);
}
inline bool normalizedAu(const uint8_t *p, uint32_t n, uint32_t cap = kFixtureAuBytes) {
  if (!p || n < kParameterBytes + 8 || n > cap || memcmp(p, session::kAccessUnit, kParameterBytes)) return false;
  const uint8_t start[4] = {0, 0, 0, 1};
  if (memcmp(p + kParameterBytes, start, 4) || !idr(p + kParameterBytes + 4, n - kParameterBytes - 4, cap)) return false;
  // Another Annex-B start code is a second slice/AU or unsupported NAL. Reject
  // forbidden raw 00 00 {00,01,02}; emulation-prevented fixture passes.
  for (uint32_t i = kParameterBytes + 5; i + 2 < n; ++i)
    if (!p[i] && !p[i+1] && p[i+2] < 3) return false;
  return true;
}
inline uint32_t normalize(const uint8_t *p, uint32_t n, uint8_t *out, uint32_t cap) {
  if (!sample(p, n, cap) || !out || cap < n + kParameterBytes) return 0;
  memcpy(out, session::kAccessUnit, kParameterBytes);
  vtwire::put32(out + kParameterBytes, 1);
  memcpy(out + kParameterBytes + 4, p + 4, n - 4);
  const uint32_t bytes = n + kParameterBytes;
  return normalizedAu(out, bytes, cap) ? bytes : 0;
}
} }
