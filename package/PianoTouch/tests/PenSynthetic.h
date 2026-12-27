// SPDX-License-Identifier: BSD-2-Clause-Patent
// A made-up panel and pen for the solver: no number here is a real unit's. The planes are a blob of the pen's tip and one of its ring,
// in integers, so that every host makes the same frames.
#pragma once
#include "PenSolver.h"
#include <vector>

namespace pensynthetic {
using namespace pianotouch::stylus;

constexpr PenCalibration makeCalibration()
{
  PenCalibration c{};
  c.coordinate_resolution = 100;
  for (int i = 0; i < 40; ++i) c.mapping_40[i] = 27 + 53 * i;
  for (int i = 0; i < 60; ++i) c.mapping_60[i] = 25 + 53 * i;
  const int steps[6] = {0, 20, 38, 60, 85, 120}, angles[6] = {0, 1500, 3000, 4500, 5500, 6100};
  for (int i = 0; i < 6; ++i) {
    c.coordinate_differences[i] = steps[i];
    c.tilt_angles[i] = angles[i];
  }
  c.calibration_enabled = true;
  c.calibration_threshold = 10;
  c.calibration_rate = 18;
  c.tip_slope_40 = 9;
  c.tip_slope_60 = 10;
  c.edge_40_left = 11;
  c.edge_40_right = 13;
  c.edge_60_left = 12;
  c.edge_60_right = 14;
  c.edge_limit_40_left = c.edge_limit_40_right = 900;
  c.edge_limit_60_left = c.edge_limit_60_right = 1000;
  c.up_threshold = 420;
  c.ring_threshold = 210;
  c.kalman_q_min = 900;
  c.kalman_q_max = 2600;
  c.kalman_lambda_min = 7;
  c.kalman_lambda_max = 30;
  c.first_lock_dis = 8;
  c.stable_lock_dis = 5;
  c.move_lock_dis = 1;
  return c;
}
inline constexpr PenCalibration kCalibration = makeCalibration();
static_assert(penCalibrationValid(kCalibration));

struct Planes {
  int16_t tip40[480] = {}, tip60[480] = {}, ring40[480] = {}, ring60[480] = {};
  int rate = 240;
  bool special = false;
  PenPlanes view() const { return {tip40, tip60, ring40, ring60, rate, special}; }
};

struct Random {
  uint32_t state;
  uint32_t next()
  {
    state ^= state << 13;
    state ^= state >> 17;
    return state ^= state << 5;
  }
  int upTo(int n) { return int(next() % uint32_t(n)); }
};

// Tip at (x, y) portrait pixels with its ring (rx, ry) from it.
inline Planes pen(int x, int y, int rx, int ry, int tip, int ring, int noise, Random &random)
{
  Planes p;
  auto blob = [&](int strength, int along, int nodeAt, int across, int lineAt, int width) {
    const long long a = along - nodeAt, l = across - lineAt;
    const long long d = a * a * 4 + l * l;
    return int(strength * (long long)(width) * width / (width * (long long)width + d * 6));
  };
  for (int n = 0; n < 40; ++n)
    for (int l = 0; l < 12; ++l) {
      const int at = 27 + 53 * n, group = 133 + 266 * l;
      p.tip40[n * 12 + l] = int16_t(blob(tip, x, at, y, group, 110) + random.upTo(2 * noise + 1) - noise);
      p.ring40[n * 12 + l] = int16_t(blob(ring, x + rx, at, y + ry, group, 140) + random.upTo(2 * noise + 1) - noise);
    }
  for (int l = 0; l < 8; ++l)
    for (int n = 0; n < 60; ++n) {
      const int at = 25 + 53 * n, group = 133 + 266 * l;
      p.tip60[l * 60 + n] = int16_t(blob(tip, y, at, x, group, 110) + random.upTo(2 * noise + 1) - noise);
      p.ring60[l * 60 + n] = int16_t(blob(ring, y + ry, at, x + rx, group, 140) + random.upTo(2 * noise + 1) - noise);
    }
  return p;
}

// Strokes, hovers with special_state, edges, a pen that goes and comes back, a missing ring, pure noise.
constexpr uint32_t kReferenceSeed = 2654435761u;
inline std::vector<Planes> script(uint32_t seed, unsigned frames)
{
  Random random{seed};
  std::vector<Planes> all;
  int x = 1000, y = 1500, vx = 4, vy = -3, rx = 15, ry = -20, tip = 3000, ring = 1500, noise = 6, rate = 240;
  bool special = false;
  for (unsigned f = 0; f < frames; ++f) {
    if (f % 37 == 0) {
      static constexpr int kRates[] = {120, 180, 240, 360, 60, 480, 144};
      x = random.upTo(5) ? random.upTo(2136) : random.upTo(2) ? random.upTo(30) : 2106 + random.upTo(30);
      y = random.upTo(5) ? random.upTo(3200) : random.upTo(2) ? random.upTo(30) : 3170 + random.upTo(30);
      vx = random.upTo(61) - 30;
      vy = random.upTo(61) - 30;
      if (!random.upTo(3)) vx = vy = 0;
      rx = random.upTo(241) - 120;
      ry = random.upTo(241) - 120;
      tip = random.upTo(6) ? 300 + random.upTo(9000) : random.upTo(300);
      ring = random.upTo(5) ? 200 + random.upTo(4000) : 0;
      noise = random.upTo(12);
      rate = kRates[random.upTo(7)];
      special = random.upTo(2);
    }
    if (random.upTo(50) == 0) special = !special;
    x += vx;
    y += vy;
    all.push_back(pen(x, y, rx, ry, f % 97 < 4 ? 0 : tip, ring, noise, random));
    all.back().rate = rate;
    all.back().special = special;
  }
  return all;
}
}  // namespace pensynthetic
