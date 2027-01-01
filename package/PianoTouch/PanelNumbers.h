// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// The numbers of the fitted panel, the fingers' and the pen's, as this tablet's own Android has them: the installer reads and packs them
// (tooling/installer/panel_numbers.py, the form is tooling/k27/gen-touch-calibration.py pack), root hands them to PianoTouch at the
// start of macOS (tooling/update/piano-update.sh, piano-pen numbers) and the frame thread takes them between two frames. Our packages
// have none. Everything is checked again here, as the generator checks it; portable, host-tested (tests/pen_delivery_host.cpp).
//
// The form, little-endian 32-bit words:
//    0  magic "PianoTN1"          20  1: the M80p's numbers follow the fingers', 2: the P81c's, 0: none
//    8  version 1                 24  the fingers': Calibration's words from rowMap to edgeGain
//   12  bytes of the whole form       the pen's: PenCalibration's words, in its order
//   16  the panel: 26 BOE, 4 CSOT     CRC-32 of all bytes before it
// There is no orientation in it: which way Y goes stays the driver's (TouchMatrix.h chooseOrientation).
#ifndef PIANO_TOUCH_PANEL_NUMBERS_H
#define PIANO_TOUCH_PANEL_NUMBERS_H
#include <stddef.h>
#include <stdint.h>
#include "PenSolver.h"
#include "TouchMatrix.h"

namespace pianotouch {

constexpr const char *kNumbersProperty = "PianoTouchNumbers";   // OSData, written by root

struct PanelNumbers {
  Calibration fingers;
  stylus::PenCalibration pen, pro;   // the M80p's, the P81c's: each comes in a form of its own, so that an older driver still reads the first
  bool hasPen, hasPro;

  // A delivery has one pen's numbers at most: the other's stay.
  void keep(const PanelNumbers &before)
  {
    if (before.fingers.projectVendorId != fingers.projectVendorId) return;
    if (!hasPen && before.hasPen) pen = before.pen, hasPen = true;
    if (!hasPro && before.hasPro) pro = before.pro, hasPro = true;
  }
  // The numbers for the pen of MODEL (PenKind.h); nullptr without any. They differ in the tilt's correction only: the other pen's will do.
  const stylus::PenCalibration *forPen(uint8_t model) const
  {
    return hasPro && (model == 3 || !hasPen) ? &pro : hasPen ? &pen : nullptr;
  }
};

constexpr uint32_t kNumbersVersion = 1, kNumbersHeadWords = 6, kFingerWords = 40 + 60 + 5, kPenWords = 135;
constexpr size_t kNumbersBytes = 4 * (kNumbersHeadWords + kFingerWords + 1), kNumbersPenBytes = kNumbersBytes + 4 * kPenWords;
constexpr int32_t kNumbersMost = 1000000;   // the generator's bound on a finger's number
constexpr int32_t kPenResolutionMost = 1000;

inline uint32_t numbersCrc(const uint8_t *p, size_t bytes)
{
  uint32_t crc = ~0u;
  for (size_t i = 0; i < bytes; ++i) {
    crc ^= p[i];
    for (unsigned bit = 0; bit < 8; ++bit) crc = crc >> 1 ^ (crc & 1 ? 0xedb88320u : 0);
  }
  return ~crc;
}

// The generator's load_pen.
inline bool penNumbersValid(const stylus::PenCalibration &c)
{
  auto rising = [](const int32_t *v, unsigned n) {
    for (unsigned i = 1; i < n; ++i)
      if (v[i] <= v[i - 1]) return false;
    return true;
  };
  if (!rising(c.mapping_40, 40) || c.mapping_40[0] < 0 || c.mapping_40[39] >= stylus::kPenPixels40) return false;
  if (!rising(c.mapping_60, 60) || c.mapping_60[0] < 0 || c.mapping_60[59] >= stylus::kPenPixels60) return false;
  if (!rising(c.coordinate_differences, 6) || c.coordinate_differences[0]) return false;
  if (!rising(c.tilt_angles, 6) || c.tilt_angles[0]) return false;
  if (c.calibration_threshold < 0 || c.tip_slope_40 <= 0 || c.tip_slope_40 >= 16 || c.tip_slope_60 <= 0 || c.tip_slope_60 >= 16) return false;
  return c.coordinate_resolution > 0 && c.coordinate_resolution <= kPenResolutionMost && c.calibration_rate > 0 && c.up_threshold > 0 &&
         c.ring_threshold > 0 && c.kalman_q_min > 0 && c.kalman_q_max > 0 && c.kalman_lambda_min > 0 && c.kalman_lambda_max > 0;
}

// nullptr and OUT filled, or why not. OUT is not to be used then.
inline const char *readNumbers(const uint8_t *p, size_t bytes, PanelNumbers &out)
{
  auto word = [p](size_t i) {
    return uint32_t(p[4 * i]) | uint32_t(p[4 * i + 1]) << 8 | uint32_t(p[4 * i + 2]) << 16 | uint32_t(p[4 * i + 3]) << 24;
  };
  if (!p || (bytes != kNumbersBytes && bytes != kNumbersPenBytes)) return "not the length of version 1";
  for (unsigned i = 0; i < 8; ++i)
    if (p[i] != uint8_t("PianoTN1"[i])) return "not a file of panel numbers";
  if (word(2) != kNumbersVersion) return "another version";
  if (word(3) != bytes || word(5) > 2 || (word(5) != 0) != (bytes == kNumbersPenBytes)) return "its length is not what it says";
  if (word(bytes / 4 - 1) != numbersCrc(p, bytes - 4)) return "damaged (checksum)";
  const uint32_t panel = word(4);
  if (panel != uint32_t(kVendorBoe) && panel != uint32_t(kVendorCsot)) return "of no panel we know";

  size_t at = kNumbersHeadWords;
  auto next = [&] { return int32_t(word(at++)); };
  out = {};
  Calibration &f = out.fingers;
  f.present = true;
  f.projectVendorId = int32_t(panel);
  f.invertY = -1;
  for (int32_t &v : f.rowMap) v = next();
  for (int32_t &v : f.columnMap) v = next();
  int32_t *const edges[] = {&f.rowMaximum, &f.columnMaximum, &f.edgeBase, &f.edgeSize, &f.edgeGain};
  for (int32_t *v : edges) {
    *v = next();
    if (*v < 0 || *v > kNumbersMost) return "a finger's number out of range";
  }
  if (!calibrationValid(f)) return "the fingers' maps are not in order";
  if (!word(5)) return nullptr;

  stylus::PenCalibration &c = word(5) == 1 ? out.pen : out.pro;
  c.coordinate_resolution = next();
  for (int32_t &v : c.mapping_40) v = next();
  for (int32_t &v : c.mapping_60) v = next();
  for (int32_t &v : c.coordinate_differences) v = next();
  for (int32_t &v : c.tilt_angles) v = next();
  const int32_t enabled = next();
  if (enabled != 0 && enabled != 1) return "a pen's number out of range";
  c.calibration_enabled = enabled;
  int32_t *const rest[] = {&c.calibration_threshold, &c.calibration_rate, &c.tip_slope_40, &c.tip_slope_60, &c.edge_40_left,
                           &c.edge_40_right, &c.edge_60_left, &c.edge_60_right, &c.edge_limit_40_left, &c.edge_limit_40_right,
                           &c.edge_limit_60_left, &c.edge_limit_60_right, &c.up_threshold, &c.ring_threshold, &c.kalman_q_min,
                           &c.kalman_q_max, &c.kalman_lambda_min, &c.kalman_lambda_max, &c.first_lock_dis, &c.stable_lock_dis,
                           &c.move_lock_dis};
  for (int32_t *v : rest) {
    *v = next();
    if (*v == INT32_MIN) return "a pen's number out of range";
  }
  if (!penNumbersValid(c)) return "the pen's numbers are out of range";
  (word(5) == 1 ? out.hasPen : out.hasPro) = true;
  return nullptr;
}

}  // namespace pianotouch
#endif
