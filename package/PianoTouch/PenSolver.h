// SPDX-License-Identifier: Apache-2.0
// The pen's position and tilt out of the four capacitance planes of an NT36532E type-29 frame.
// Modified for the kernel from piano's Ubuntu, xiaomipad-8pro-mainline a43f79c27444faff59576b1309e125f037448abc,
// device/piano-thp/src/nvt_stylus.cpp and nvt_stylus_core.cpp, "Derived from ianchb/xiaomi-sheng-thp, commit
// 34046210932d654a4c0df0121ecc31c008f8148c" (both Apache-2.0; UPSTREAM). Changed here: no library, exceptions or allocation (a result
// past 32 bits sets `overflow`, which rejects the frame and resets the solver as the reference's throw does), the frame's own int16
// planes are read, the axes live in the object and not on the kernel's stack, the filter's floats are PenFloat.h's, the products by the
// transition matrix's zeroes are not written out, and the follower multiplies in 64 bits (its products of two distances pass 32).
// The numbers of the panel are private (PenCalibration, embedded by the build); none is in this file.
#ifndef PIANO_TOUCH_PEN_SOLVER_H
#define PIANO_TOUCH_PEN_SOLVER_H
#include <stdint.h>
#include "PenFloat.h"

namespace pianotouch::stylus {

constexpr unsigned kPenNodes40 = 40, kPenNodes60 = 60;      // the portrait x and y electrodes
constexpr unsigned kPenLines40 = 12, kPenLines60 = 8;       // the scan groups across each
constexpr int32_t kPenPixels40 = 2136, kPenPixels60 = 3200;

// The M80p's section of the panel's configuration, field by field as the reference's calibration file names them.
struct PenCalibration {
  int32_t coordinate_resolution;
  int32_t mapping_40[kPenNodes40], mapping_60[kPenNodes60];
  int32_t coordinate_differences[6], tilt_angles[6];
  bool calibration_enabled;
  int32_t calibration_threshold, calibration_rate;
  int32_t tip_slope_40, tip_slope_60;
  int32_t edge_40_left, edge_40_right, edge_60_left, edge_60_right;
  int32_t edge_limit_40_left, edge_limit_40_right, edge_limit_60_left, edge_limit_60_right;
  int32_t up_threshold, ring_threshold;
  int32_t kalman_q_min, kalman_q_max, kalman_lambda_min, kalman_lambda_max;
  int32_t first_lock_dis, stable_lock_dis, move_lock_dis;
};

template <unsigned N> constexpr bool penIncreasing(const int32_t (&v)[N])
{
  for (unsigned i = 1; i < N; ++i)
    if (v[i] <= v[i - 1]) return false;
  return true;
}
// The reference's validate(), checked when the build embeds a calibration.
constexpr bool penCalibrationValid(const PenCalibration &c)
{
  return c.coordinate_resolution > 0 && penIncreasing(c.mapping_40) && penIncreasing(c.mapping_60) && c.mapping_40[0] >= 0 &&
         c.mapping_40[kPenNodes40 - 1] < kPenPixels40 && c.mapping_60[0] >= 0 && c.mapping_60[kPenNodes60 - 1] < kPenPixels60 &&
         !c.coordinate_differences[0] && !c.tilt_angles[0] && penIncreasing(c.coordinate_differences) && penIncreasing(c.tilt_angles) &&
         c.calibration_threshold >= 0 && c.calibration_rate > 0 && c.tip_slope_40 > 0 && c.tip_slope_40 < 16 && c.tip_slope_60 > 0 &&
         c.tip_slope_60 < 16 && c.up_threshold > 0 && c.ring_threshold > 0 && c.kalman_q_min > 0 && c.kalman_q_max > 0 &&
         c.kalman_lambda_min > 0 && c.kalman_lambda_max > 0;
}

// One frame's planes: tip40 and ring40 are 40 nodes of 12 scan groups each, tip60 and ring60 8 scan groups of 60 nodes each.
struct PenPlanes {
  const int16_t *tip40, *tip60, *ring40, *ring60;
  int32_t rate;      // frames per second
  bool special;      // the reference's special_state: the frame's byte +80
};

struct PenPosition {
  bool active = false, tilt = false;
  int32_t x = 0, y = 0;            // portrait, in 1 / coordinate_resolution pixels
  int32_t tiltX = 0, tiltY = 0;    // portrait, degrees
};

class PenSolver {
public:
  explicit constexpr PenSolver(const PenCalibration &calibration)
      : cal(calibration),
        pitch40((calibration.mapping_40[kPenNodes40 - 1] - calibration.mapping_40[0]) / int32_t(kPenNodes40 - 1) *
                calibration.coordinate_resolution),
        pitch60((calibration.mapping_60[kPenNodes60 - 1] - calibration.mapping_60[0]) / int32_t(kPenNodes60 - 1) *
                calibration.coordinate_resolution)
  {
  }

  void reset()
  {
    reacquire = false;
    difference = {};
    history = {};
    status = previousStatus = level = 0;
    positionKalman = tiltKalman = {};
    positionFollower = tiltFollower = {};
  }

  // False: a result past 32 bits, the frame is worth nothing and the pen starts anew.
  bool process(const PenPlanes &raw, PenPosition &out)
  {
    out = {};
    overflow = false;
    selectTip<kPenNodes40, kPenLines40, kPenLines40, 1>(raw.tip40, tip.axis40);
    selectTip<kPenNodes60, kPenLines60, 1, kPenNodes60>(raw.tip60, tip.axis60);
    tip.energy60 = removeBackground(tip.axis60, 3);
    tip.energy40 = removeBackground(tip.axis40, 3);
    if (!acceptEnergy()) {
      reject();
      return settle();
    }
    // The tip planes only guide the choice of the ring's scan group.
    selectRing<kPenNodes40, kPenLines40, kPenLines40, 1>(raw.tip40, raw.ring40, ring.axis40);
    selectRing<kPenNodes60, kPenLines60, 1, kPenNodes60>(raw.tip60, raw.ring60, ring.axis60);
    // A second, narrower background pass replaces the tip's energies.
    tip.energy60 = removeBackground(tip.axis60, 1);
    tip.energy40 = removeBackground(tip.axis40, 1);
    ring.energy60 = removeBackground(ring.axis60, 3);
    ring.energy40 = removeBackground(ring.axis40, 3);
    const bool tilted = ring.energy60 > cal.ring_threshold && ring.energy40 > cal.ring_threshold;
    if (!acceptEdges()) {
      reject();
      return settle();
    }
    smoothAxes(raw.special);
    if (raw.special) status = 3;
    else if (status == 0 || status == 3) status = 1;
    else if (status == 1) status = 2;
    coordinates(tilted, out);
    filter(tilted, raw.special, raw.rate, out);
    difference.rejected = false;
    previousStatus = status;
    out.active = true;
    out.tilt = tilted;
    if (!settle()) {
      out = {};
      return false;
    }
    return true;
  }

private:
  struct Axes {
    int32_t axis40[kPenNodes40] = {}, axis60[kPenNodes60] = {};
    int32_t energy40 = 0, energy60 = 0;
  };
  struct Point {
    int32_t x, y;
  };
  struct Kalman {
    Float state[4], covariance[4][4];
    Float scale = Float::of(1), residualX, residualY, noise = Float::ratio(1, 100), previousX, previousY;
  };
  struct Follower {
    int64_t outputX = 0, outputY = 0, offsetX = 0, offsetY = 0, limit = 0, previousLimit = 0, averageX = 0, averageY = 0;
    int32_t age = 0;
    bool active = false, previousActive = false;
  };

  const PenCalibration &cal;
  const int32_t pitch40, pitch60;
  bool overflow = false;
  bool reacquire = false;
  Axes tip{}, ring{};
  struct Difference {
    int32_t x = 0, y = 0, previousX = 0, previousY = 0;
    bool rejected = false, initialized = false;
  } difference{};
  struct History {
    Axes tip{}, ring{};
    int32_t blend = 100;
  } history{};
  int32_t status = 0, previousStatus = 0, level = 0;
  Kalman positionKalman{}, tiltKalman{};
  Follower positionFollower{}, tiltFollower{};

  bool settle()
  {
    if (!overflow) return true;
    reset();
    return false;
  }
  void reject()
  {
    difference.x = difference.y = 0;
    difference.rejected = true;
    history.blend = 100;
    status = previousStatus = level = 0;
  }

  int32_t narrow(int64_t v)
  {
    if (v < INT32_MIN || v > INT32_MAX) {
      overflow = true;
      return 0;
    }
    return int32_t(v);
  }
  int64_t product(int64_t a, int64_t b)
  {
    int64_t v = 0;
    if (__builtin_mul_overflow(a, b, &v)) {
      overflow = true;
      return 0;
    }
    return v;
  }
  static constexpr int64_t magnitude(int64_t v) { return v < 0 ? -v : v; }
  template <class T> static constexpr T least(T a, T b) { return b < a ? b : a; }
  template <class T> static constexpr T most(T a, T b) { return a < b ? b : a; }
  static constexpr int64_t between(int64_t v, int64_t lo, int64_t hi) { return v < lo ? lo : v > hi ? hi : v; }

  template <unsigned N> static unsigned peakOf(const int32_t (&axis)[N])
  {
    unsigned peak = 0;
    for (unsigned n = 1; n < N; ++n)
      if (axis[n] > axis[peak]) peak = n;
    return peak;
  }

  // The strongest node of a plane whose node n of scan group l is at n * NodeStep + l * LineStep. Of equals, the first in memory's
  // order across the long axis of the reference's own scans: by node for tip60 and ring60, by group for tip40 and ring40.
  struct Peak {
    int32_t value = 0;
    unsigned line = 0, node = 0;
  };
  template <unsigned Nodes, unsigned Lines, unsigned NodeStep, unsigned LineStep> static Peak planePeak(const int16_t *plane)
  {
    Peak peak;
    auto look = [&](unsigned node, unsigned line) {
      const int32_t v = plane[node * NodeStep + line * LineStep];
      if (v > peak.value) peak = {v, line, node};
    };
    if constexpr (LineStep == 1) {
      for (unsigned line = 0; line < Lines; ++line)
        for (unsigned node = 0; node < Nodes; ++node) look(node, line);
    } else {
      for (unsigned node = 0; node < Nodes; ++node)
        for (unsigned line = 0; line < Lines; ++line) look(node, line);
    }
    return peak;
  }

  template <unsigned Nodes, unsigned Lines, unsigned NodeStep, unsigned LineStep>
  static void selectTip(const int16_t *plane, int32_t (&axis)[Nodes])
  {
    const Peak peak = planePeak<Nodes, Lines, NodeStep, LineStep>(plane);
    auto at = [&](unsigned node, unsigned line) -> int32_t { return plane[node * NodeStep + line * LineStep]; };
    for (unsigned n = 0; n < Nodes; ++n) axis[n] = at(n, peak.line);
    const bool outer = peak.line == 0 || peak.line + 1 == Lines;
    if (!outer && (peak.node == 0 || peak.node + 1 == Nodes)) {
      for (unsigned n = 0; n < Nodes; ++n) axis[n] += at(n, peak.line - 1) + at(n, peak.line + 1);
      return;
    }
    const unsigned beside = peak.line == 0 ? 1
        : outer || at(peak.node, peak.line - 1) > at(peak.node, peak.line + 1) ? peak.line - 1 : peak.line + 1;
    if (at(peak.node, beside) > peak.value / 6)
      for (unsigned n = 0; n < Nodes; ++n) axis[n] += at(n, beside) - at(n, peak.line) / 6;
  }

  template <unsigned Nodes, unsigned Lines, unsigned NodeStep, unsigned LineStep>
  static void selectRing(const int16_t *guide, const int16_t *plane, int32_t (&axis)[Nodes])
  {
    const Peak tipPeak = planePeak<Nodes, Lines, NodeStep, LineStep>(guide), own = planePeak<Nodes, Lines, NodeStep, LineStep>(plane);
    const bool aligned = most(tipPeak.node, own.node) - least(tipPeak.node, own.node) < 3;
    const Peak peak = aligned ? own : tipPeak;
    auto at = [&](unsigned node, unsigned line) -> int32_t { return plane[node * NodeStep + line * LineStep]; };
    for (unsigned n = 0; n < Nodes; ++n) axis[n] = at(n, peak.line);
    const unsigned beside = peak.line == 0 ? 1
        : peak.line + 1 == Lines || at(peak.node, peak.line - 1) > at(peak.node, peak.line + 1) ? peak.line - 1 : peak.line + 1;
    if (at(peak.node, beside) > own.value / 8)
      for (unsigned n = 0; n < Nodes; ++n) axis[n] += at(n, beside) - at(n, peak.line) / 8;
  }

  // Subtracts the mean of the nodes further than `radius` from the peak; the energy is the peak with its neighbours.
  template <unsigned N> int32_t removeBackground(int32_t (&axis)[N], unsigned radius)
  {
    const unsigned peak = peakOf(axis);
    int64_t sum = 0;
    int32_t nodes = 0;
    for (unsigned n = 0; n < N; ++n)
      if (n + radius < peak || n > peak + radius) {
        sum += axis[n];
        ++nodes;
      }
    const int64_t background = sum / nodes;   // N is 40 or 60, at most 7 nodes are left out
    for (int32_t &v : axis) v = narrow(v - background);
    int64_t energy = axis[peak];
    if (peak > 0) energy += most(axis[peak - 1], 0);
    if (peak + 1 < N) energy += most(axis[peak + 1], 0);
    return narrow(energy);
  }

  // A pen that was gone needs 1.3 times the threshold to be back.
  bool acceptEnergy()
  {
    const int64_t threshold = reacquire ? int64_t(cal.up_threshold) * 13 / 10 : cal.up_threshold;
    reacquire = tip.energy40 < threshold || tip.energy60 < threshold;
    return !reacquire;
  }

  // On an outermost electrode below its limit, a neighbour under a quarter of the peak is no pen.
  template <unsigned N> static bool edgeHolds(const int32_t (&axis)[N], int32_t first, int32_t last)
  {
    const unsigned peak = peakOf(axis);
    if (peak == 0 && axis[0] < first) return axis[1] >= axis[0] / 4;
    if (peak + 1 == N && axis[N - 1] < last) return axis[N - 2] >= axis[N - 1] / 4;
    return true;
  }
  bool acceptEdges() const
  {
    return edgeHolds(tip.axis60, cal.edge_limit_60_left, cal.edge_limit_60_right) &&
           edgeHolds(tip.axis40, cal.edge_limit_40_left, cal.edge_limit_40_right);
  }

  template <unsigned N> static void blendAxis(int32_t (&axis)[N], int32_t (&past)[N], int32_t blend, bool copy)
  {
    for (unsigned n = 0; n < N; ++n) {
      if (!copy) axis[n] = int32_t((int64_t(past[n]) * (100 - blend) + int64_t(axis[n]) * blend) / 100);
      past[n] = axis[n];
    }
  }
  void smoothAxes(bool special)
  {
    const int32_t units = tip.energy60 / 200 + tip.energy40 / 200;
    level = units < 12 ? units / 2 : 5;
    if (!special) {
      history.blend = 100;
      return;
    }
    int32_t blend = level > 0 && level < 4 ? level * 10 : 100;
    if (history.blend < blend) blend = history.blend + 1;
    const bool copyTip = previousStatus != 3, copyRing = previousStatus == 0 || status != 3;
    blendAxis(tip.axis40, history.tip.axis40, blend, copyTip);
    blendAxis(tip.axis60, history.tip.axis60, blend, copyTip);
    blendAxis(ring.axis40, history.ring.axis40, blend, copyRing);
    blendAxis(ring.axis60, history.ring.axis60, blend, copyRing);
    history.blend = blend;
  }

  template <unsigned N> int32_t tipCoordinate(const int32_t (&axis)[N], const int32_t (&map)[N], int32_t pitch, int32_t slope,
                                              int32_t firstEdge, int32_t lastEdge)
  {
    const int32_t resolution = cal.coordinate_resolution;
    const unsigned peak = peakOf(axis);
    const int64_t top = axis[peak];
    if (peak > 0 && peak + 1 < N) {
      // Three nodes about the peak and, on the stronger side, the fourth (estimated where the panel ends).
      const int64_t left = axis[peak - 1], right = axis[peak + 1], lean = left - right;
      const bool toRight = left <= right;
      const int64_t strong = toRight ? right : left, weak = toRight ? left : right;
      int64_t far = 0;
      if (toRight ? peak + 2 < N : peak >= 2) {
        far = axis[toRight ? peak + 2 : peak - 2];
      } else if (top) {
        far = narrow(right * left / top);
        if (strong < far && far) far = narrow(strong * strong / far);
      }
      const int64_t sum = (weak - top) * slope + (far - strong) * (16 - slope);
      const int64_t denominator = (sum < 0 ? sum + 7 : sum) >> 3;
      const int64_t offset = denominator ? lean * pitch / denominator : 0;
      return narrow(int64_t(map[peak]) * resolution + between(offset, -int64_t(pitch) / 2, pitch / 2));
    }
    const int64_t beside = most<int64_t>(magnitude(peak ? axis[N - 2] : axis[1]), 1);
    const int64_t raw = product(product(pitch, peak ? lastEdge : firstEdge), top - beside) / beside;
    const int64_t correction = least<int64_t>(pitch, raw / 100);
    return peak ? narrow(int64_t(map[N - 1]) * resolution - pitch / 2 + correction)
                : narrow(int64_t(map[0]) * resolution + pitch / 2 - correction);
  }

  template <unsigned N> int32_t ringCoordinate(const int32_t (&axis)[N], const int32_t (&map)[N])
  {
    const unsigned peak = peakOf(axis);
    const bool edge = peak < 4 || peak >= N - 4;
    const int32_t search = edge ? 300 : 100, floor = edge ? 105 : 35;
    unsigned first = peak, last = peak;
    while (first > 0 && axis[first - 1] >= search) --first;
    if (first > 0 && axis[first - 1] >= floor) --first;
    while (last + 1 < N && axis[last + 1] >= search) ++last;
    if (last + 1 < N && axis[last + 1] >= floor) ++last;
    int64_t weighted = 0, total = 0;
    for (unsigned n = first; n <= last; ++n) {
      const int64_t weight = most<int64_t>(int64_t(axis[n]) - floor, 0);
      total += weight;
      weighted += int64_t(map[n]) * cal.coordinate_resolution * weight;
    }
    return total ? narrow(weighted / total) : 0;
  }

  int32_t calibrateTip(int32_t coordinate, int32_t apart)
  {
    const int64_t threshold = int64_t(cal.calibration_threshold) * cal.coordinate_resolution;
    if (!cal.calibration_enabled || magnitude(apart) <= threshold) return coordinate;
    return narrow(coordinate - (int64_t(apart) + (apart < 0 ? threshold : -threshold)) / cal.calibration_rate);
  }

  // The angle of the tip's and the ring's distance, piecewise linear; `apart` is held inside the table.
  int32_t tiltOf(int32_t &apart, bool secondAxis)
  {
    const int32_t sign = apart < 0 ? -1 : 1, resolution = cal.coordinate_resolution;
    const int32_t (&steps)[6] = cal.coordinate_differences;
    int64_t size = magnitude(apart);
    if (size >= int64_t(steps[5]) * resolution) {
      size = (int64_t(steps[5]) - 1) * resolution;
      apart = narrow(sign * size);
      if (secondAxis && sign < 0) ++apart;   // the original's second negative axis is 1 - limit
    }
    unsigned k = 0;
    while (k < 4 && size >= int64_t(steps[k + 1]) * resolution) ++k;
    const int64_t perUnit = (int64_t(cal.tilt_angles[k + 1]) - cal.tilt_angles[k]) / (int64_t(steps[k + 1]) - steps[k]);
    const int64_t angle = cal.tilt_angles[k] + (size - int64_t(steps[k]) * resolution) * perUnit / resolution;
    return narrow(sign * (angle / 100));
  }

  void coordinates(bool tilted, PenPosition &out)
  {
    out.x = tipCoordinate(tip.axis40, cal.mapping_40, pitch40, cal.tip_slope_40, cal.edge_40_left, cal.edge_40_right);
    out.y = tipCoordinate(tip.axis60, cal.mapping_60, pitch60, cal.tip_slope_60, cal.edge_60_left, cal.edge_60_right);
    if (!tilted) return;
    const int32_t ringX = ringCoordinate(ring.axis40, cal.mapping_40), ringY = ringCoordinate(ring.axis60, cal.mapping_60);
    const unsigned peak40 = peakOf(tip.axis40), peak60 = peakOf(tip.axis60);
    Difference &d = difference;
    if (peak40 != 0 && peak40 + 1 != kPenNodes40 && peak60 != 0 && peak60 + 1 != kPenNodes60) {
      d.x = narrow(int64_t(ringX) - out.x);
      d.y = narrow(int64_t(ringY) - out.y);
      if (d.rejected) {
        d.previousX = d.x;
        d.previousY = d.y;
        d.initialized = true;
      }
    }
    if (d.initialized) {
      const int64_t jump = int64_t(50) * cal.coordinate_resolution;
      if (magnitude(int64_t(d.x) - d.previousX) > jump) d.x = d.previousX;
      if (magnitude(int64_t(d.y) - d.previousY) > jump) d.y = d.previousY;
    }
    d.initialized = true;
    out.x = calibrateTip(out.x, d.x);
    out.y = calibrateTip(out.y, d.y);
    out.tiltX = tiltOf(d.y, false);
    out.tiltY = tiltOf(d.x, true);
    d.previousX = d.x;
    d.previousY = d.y;
  }

  bool starting() const { return status == 1 || (status == 3 && previousStatus == 0); }

  // A constant-velocity Kalman filter on both axes: state {x, dx, y, dy}, its noise and covariance scale following the residuals.
  Point kalman(Kalman &f, Point in, int32_t processDivisor, int32_t covarianceDivisor) const
  {
    const Float one = Float::of(1), x = Float::of(in.x), y = Float::of(in.y);
    if (starting()) {
      f = {};
      f.state[0] = f.previousX = x;
      f.state[2] = f.previousY = y;
      f.covariance[0][0] = f.covariance[2][2] = Float::of(10);
      f.covariance[1][1] = f.covariance[3][3] = Float::of(2);
      return in;
    }
    const Float noise = f.noise;
    const Float predicted[4] = {f.state[0] + f.state[1], f.state[1], f.state[2] + f.state[3], f.state[3]};
    Float moved[4][4], spread[4][4], p[4][4];
    for (unsigned c = 0; c < 4; ++c) {
      moved[0][c] = f.covariance[0][c] + f.covariance[1][c];
      moved[1][c] = f.covariance[1][c];
      moved[2][c] = f.covariance[2][c] + f.covariance[3][c];
      moved[3][c] = f.covariance[3][c];
    }
    for (unsigned r = 0; r < 4; ++r) {
      spread[r][0] = moved[r][0] + moved[r][1];
      spread[r][1] = moved[r][1];
      spread[r][2] = moved[r][2] + moved[r][3];
      spread[r][3] = moved[r][3];
      for (unsigned c = 0; c < 4; ++c) p[r][c] = spread[r][c] * f.scale;
      p[r][r] = p[r][r] + (r & 1 ? noise / Float::of(10) : noise) * Float::ratio(1, 8);
    }
    const Float residualX = x - predicted[0], residualY = y - predicted[2];
    const Float inverseX = one / (one + p[0][0]), inverseY = one / (one + p[2][2]);
    const Float gain[4] = {p[0][0] * inverseX, p[1][0] * inverseX, p[2][2] * inverseY, p[3][2] * inverseY};
    for (unsigned k = 0; k < 4; ++k) f.state[k] = predicted[k] + gain[k] * (k < 2 ? residualX : residualY);
    for (unsigned c = 0; c < 4; ++c) {
      f.covariance[0][c] = (one - gain[0]) * p[0][c];
      f.covariance[1][c] = -gain[1] * p[0][c] + p[1][c];
      f.covariance[2][c] = (one - gain[2]) * p[2][c];
      f.covariance[3][c] = -gain[3] * p[2][c] + p[3][c];
    }
    const Float decay = Float::ratio(95, 100), weight = Float::ratio(195, 100);
    f.residualX = (residualX * residualX + f.residualX * decay) / weight;
    f.residualY = (residualY * residualY + f.residualY * decay) / weight;
    const Float dx = f.state[0] - f.previousX, dy = f.state[2] - f.previousY;
    const Float distance = sqrt(dx * dx + dy * dy), innovation = sqrt(residualX * residualX + residualY * residualY);
    f.noise = processDivisor ? sqrt(distance * innovation) / Float::of(processDivisor) : Float();
    f.previousX = f.state[0];
    f.previousY = f.state[2];
    const Float total = spread[0][0] + spread[2][2];
    Float scale = one;
    if (!total.zero()) {
      scale = (((f.residualX - (noise + one)) + f.residualY) - (noise + one)) / total / Float::of(covarianceDivisor);
      scale = clamp(scale, f.scale - Float::ratio(1, 10), f.scale + Float::ratio(2, 100));
      scale = clamp(scale, one, Float::ratio(16, 10));
    }
    f.scale = scale;
    return {f.state[0].toInt(), f.state[2].toInt()};
  }

  int64_t followerLimit(const Follower &f, bool tilt, bool special) const
  {
    if (tilt) return 3;
    int64_t limit = int64_t(!f.active ? cal.move_lock_dis : f.age >= 18 ? cal.stable_lock_dis : cal.first_lock_dis) *
                    cal.coordinate_resolution;
    if (special) limit = limit * 10 / (level + 1);
    return limit;
  }
  static void easeOffset(int64_t &offset, int64_t average, int64_t unit)
  {
    const int64_t base = unit * 50;
    if (unit < average) offset = offset * (base + unit + average) / (base + average * 2);
  }

  // Holds the output still until the pen has left it by the limit, then follows and works the held distance off.
  Point follow(Follower &f, Point in, bool tilt, bool special, int32_t rate)
  {
    if (starting()) {
      f = {};
      f.outputX = in.x;
      f.outputY = in.y;
      f.active = f.previousActive = true;
      f.limit = f.previousLimit = followerLimit(f, tilt, special);
      return in;
    }
    if (f.age < rate) ++f.age;
    f.limit = followerLimit(f, tilt, special);
    if (!f.active) {
      if (f.limit < f.previousLimit && f.previousActive) {
        const int64_t ratio = f.previousLimit ? f.limit * 100 / f.previousLimit : 0;
        f.offsetX -= f.offsetX * ratio / 100;
        f.offsetY -= f.offsetY * ratio / 100;
      } else if (f.limit == f.previousLimit && f.previousActive) {
        f.offsetX = f.offsetY = 0;
      }
      const int64_t unit = tilt ? 1 : cal.coordinate_resolution;
      easeOffset(f.offsetX, f.averageX, unit);
      easeOffset(f.offsetY, f.averageY, unit);
    } else {
      f.offsetX = f.offsetY = 0;
    }
    f.previousActive = f.active;
    int64_t x = in.x - f.offsetX, y = in.y - f.offsetY;   // the offsets of an active one are 0
    const Float dx = Float::of(x - f.outputX), dy = Float::of(y - f.outputY);
    const int64_t distance = sqrt(dx * dx + dy * dy).toInt();
    if (f.limit < distance) {
      const bool wasActive = f.active;
      if (wasActive && f.previousLimit < distance) f.limit = least(f.previousLimit, distance);
      const int64_t ratio = distance ? f.limit * 100 / distance : 0;
      const int64_t stepX = ratio * (x - f.outputX) / 100, stepY = ratio * (y - f.outputY) / 100;
      x -= stepX;
      y -= stepY;
      if (!wasActive) {
        f.averageX = (magnitude(x - f.outputX) + f.averageX * 4) / 5;
        f.averageY = (magnitude(y - f.outputY) + f.averageY * 4) / 5;
      } else {
        f.active = false;
        f.offsetX = stepX;
        f.offsetY = stepY;
      }
    } else {
      x = f.outputX;
      y = f.outputY;
    }
    f.outputX = x;
    f.outputY = y;
    f.previousLimit = f.limit;
    return {narrow(x), narrow(y)};
  }

  void filter(bool tilted, bool special, int32_t rate, PenPosition &out)
  {
    int32_t processDivisor = cal.kalman_q_min, covarianceDivisor = cal.kalman_lambda_min;
    if (special && level > 0) {
      processDivisor = cal.kalman_q_max / (level * 2 + 2);
      covarianceDivisor = cal.kalman_lambda_max / (level * 2 + 2);
    }
    const Point at = follow(positionFollower, kalman(positionKalman, {out.x, out.y}, processDivisor, covarianceDivisor), false, special,
                            rate);
    out.x = at.x;
    out.y = at.y;
    if (!tilted) return;
    const Point angle = follow(tiltFollower, kalman(tiltKalman, {out.tiltY, out.tiltX}, processDivisor, covarianceDivisor), true,
                               special, rate);
    out.tiltY = angle.x;
    out.tiltX = angle.y;
  }
};

}  // namespace pianotouch::stylus
#endif
