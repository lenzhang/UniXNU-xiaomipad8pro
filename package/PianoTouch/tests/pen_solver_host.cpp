// SPDX-License-Identifier: BSD-2-Clause-Patent
// PenSolver.h against the positions and tilts the reference's own StylusDecoder gives for the same synthetic frames
// (PenSolverReference.inc; how it was made is in its header), and PenFloat.h against the host's floats.
//
// Build: c++ -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -I.. pen_solver_host.cpp -o /tmp/pen_solver_host && /tmp/pen_solver_host
#include "PenSynthetic.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>

using namespace pensynthetic;
static unsigned checks, failures;
#define CHECK(c) do { ++checks; if (!(c)) { ++failures; std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

struct Expected {
  int active, tilt, x, y, tiltX, tiltY;
};
static const Expected kReference[] = {
#include "PenSolverReference.inc"
};

static bool same(Float a, float b) { return std::isnan(b) ? a.nan() : a.bits == std::bit_cast<uint32_t>(b); }

static void testFloat()
{
  Random random{0x51f7a3d1};
  // Every pair of the corner values, then patterns of all exponents and pairs whose exponents are close.
  std::vector<uint32_t> corner = {0, 0x80000000, 1, 0x80000001, 0x7fffff, 0x800000, 0x800001, 0x3f800000, 0xbf800000, 0x3f7fffff,
                                  0x4b7fffff, 0x4b800000, 0x4f000000, 0xcf000000, 0x4effffff, 0x7f7fffff, 0xff7fffff, 0x7f800000,
                                  0xff800000, 0x7fc00000};
  unsigned wrong = 0;
  auto pair = [&](uint32_t a, uint32_t b) {
    const float x = std::bit_cast<float>(a), y = std::bit_cast<float>(b);
    const Float p = Float::raw(a), q = Float::raw(b);
    volatile float sum = x + y, difference = x - y, times = x * y, over = x / y;
    wrong += !same(p + q, sum) + !same(p - q, difference) + !same(p * q, times) + !same(p / q, over) + ((p < q) != (x < y));
    if (!std::signbit(x)) wrong += !same(sqrt(p), std::sqrt(x));
    if (std::isfinite(x) && std::fabs(x) < 2147483648.0F) wrong += p.toInt() != int32_t(x);
  };
  for (uint32_t a : corner)
    for (uint32_t b : corner) pair(a, b);
  for (unsigned i = 0; i < 400000; ++i) {
    const uint32_t a = random.next();
    pair(a, random.next());
    pair(a, (a & 0xff800000) + (random.next() & 0x83ffffff));
  }
  CHECK(wrong == 0);
  for (unsigned i = 0; i < 100000; ++i) {
    const int32_t v = int32_t(random.next()) >> (i % 32);
    wrong += !same(Float::of(v), float(v));
  }
  CHECK(wrong == 0);
  CHECK(Float::raw(0x4f000000).toInt() == INT32_MAX && Float::raw(0xcf000001).toInt() == INT32_MIN && Float::raw(0x7fc00000).toInt() == 0);
  CHECK(same(Float::ratio(95, 100), 0.95F) && same(Float::ratio(195, 100), 1.95F) && same(Float::ratio(1, 100), 0.01F) &&
        same(Float::ratio(16, 10), 1.6F) && same(Float::ratio(2, 100), 0.02F) && same(Float::ratio(1, 10), 0.1F));
}

static void testReference()
{
  const auto frames = script(kReferenceSeed, std::size(kReference));
  PenSolver solver(kCalibration);
  unsigned wrong = 0, active = 0, tilted = 0;
  for (unsigned f = 0; f < frames.size(); ++f) {
    PenPosition p;
    const Expected &e = kReference[f];
    const bool ok = solver.process(frames[f].view(), p);
    const bool match = ok && p.active == bool(e.active) && p.tilt == bool(e.tilt) && p.x == e.x && p.y == e.y && p.leanY == e.tiltX &&
                       p.leanX == e.tiltY;
    if (!match && !wrong++)
      std::printf("frame %u: %d %d %d,%d %d,%d; the reference %d %d %d,%d %d,%d\n", f, p.active, p.tilt, p.x, p.y, p.leanY, p.leanX,
                  e.active, e.tilt, e.x, e.y, e.tiltX, e.tiltY);
    active += p.active;
    tilted += p.tilt;
  }
  CHECK(wrong == 0);
  CHECK(active > frames.size() / 3 && tilted > frames.size() / 4);
  std::printf("pen solver: %zu frames as the reference, %u with a position, %u with a tilt\n", frames.size(), active, tilted);
}

// The frames are the pen's: a still pen is where it was put, and the tilt says to which side the ring is.
static void testMeaning()
{
  Random random{7};
  PenSolver solver(kCalibration);
  PenPosition p;
  for (int i = 0; i < 20; ++i) CHECK(solver.process(pen(1000, 1500, 0, 60, 4000, 2500, 0, random).view(), p) && p.active && p.tilt);
  CHECK(std::abs(p.x - 100000) < 1500 && std::abs(p.y - 150000) < 1500);
  CHECK(p.leanY > 10 && std::abs(p.leanX) < 5);
  solver.reset();
  for (int i = 0; i < 20; ++i) CHECK(solver.process(pen(1000, 1500, -60, 0, 4000, 2500, 0, random).view(), p) && p.active);
  CHECK(p.leanX < -10 && std::abs(p.leanY) < 5);
  CHECK(solver.process(Planes{}.view(), p) && !p.active && !p.tilt);
}

// A result past 32 bits is reported, and the solver starts anew: the next frame of a good panel is a first one, unfiltered.
static void testOverflow()
{
  Random random{9};
  const Planes frame = pen(1000, 1500, 0, 60, 4000, 2500, 0, random), beside = pen(1040, 1500, 0, 60, 4000, 2500, 0, random);
  PenCalibration panel = kCalibration;
  PenSolver solver(panel), fresh(kCalibration);
  PenPosition p, first;
  CHECK(solver.process(frame.view(), p) && p.active && fresh.process(beside.view(), first) && first.active);
  for (int32_t &at : panel.mapping_60) at += 30000000;   // x 100 units is past 2^31
  CHECK(!solver.process(frame.view(), p) && !p.active);
  panel = kCalibration;
  CHECK(solver.process(beside.view(), p) && p.active && p.x == first.x && p.y == first.y && p.leanY == first.leanY);
}

int main()
{
  testFloat();
  testReference();
  testMeaning();
  testOverflow();
  std::printf("pen_solver_host: %u checks, %u failures\n", checks, failures);
  return failures != 0;
}
