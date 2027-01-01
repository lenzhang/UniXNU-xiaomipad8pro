// SPDX-License-Identifier: GPL-2.0-or-later
// The scaler's program (DpuScaler.h, DpuScaleFilter.h): the filter's words against the formula in floating point, and a line of pixels
// drawn from nothing but the registers of both pipes, which has to be one picture without a seam, and sharper than the bilinear mode.
// How the hardware reads the registers is a model here: the preload says how many pixels are in the filter before the first output.
#include "DpuScaler.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <functional>
#include <vector>
using namespace pianodpu;

static unsigned checks, failures;
#define CHECK(x) (++checks, (x) ? (void)0 : (++failures, (void)std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x)))

using Line = std::vector<double>;
constexpr overlay::BaseSize kDesktops[] = {{3600, 2403}, {2800, 1869}, {2400, 1602}, {2000, 1335}};

static double keys(double x)
{
  constexpr double a = -0.75;
  x = std::fabs(x);
  return x < 1 ? ((a + 2) * x - (a + 3)) * x * x + 1 : x < 2 ? a * (((x - 5) * x + 8) * x - 4) : 0;
}
// The weights the hardware takes from a word: outer bytes signed, inner ones not, and the second what is left of 256.
static void weights(unsigned phase, int (&w)[4])
{
  const bool mirrored = phase > 32;
  const uint32_t word = scaler::kFilter.word[mirrored ? 64 - phase : phase];
  const int t[4] = {int8_t(word >> 24), int(word >> 16 & 0xff), int(word >> 8 & 0xff), int8_t(word & 0xff)};
  for (unsigned i = 0; i < 4; ++i) w[i] = t[mirrored ? 3 - i : i];
  int &lone = w[mirrored ? 2 : 1];
  if (!lone) lone = 256;
}

static void filterWords()
{
  for (unsigned p = 0; p <= 64; ++p) {
    int w[4];
    weights(p, w);
    CHECK(w[0] + w[1] + w[2] + w[3] == 256);
    for (int i = 0; i < 4; ++i) CHECK(std::fabs(w[i] - 256 * keys(i - 1 - p / 64.0)) <= 1.5);
  }
  CHECK(scaler::kFilter.word[0] == 0);   // a pixel on its own place stays as it is
  CHECK(scaler::kFilter.word[32] == 0xe89898e8u);   // -24 152 152 -24
}

// One direction, from the registers: what output pixel o of this pipe reads, `at` giving a fetched pixel by its place in the fetch.
struct Stage {
  uint32_t step, phase, preload, support, fetched;
  double out(unsigned o, const std::function<double(uint32_t)> &at) const
  {
    const uint64_t pos = uint64_t(phase) + uint64_t(o) * step;
    const int64_t middle = int64_t(preload) - support - 2 + int64_t(pos >> 21);
    int w[4];
    weights(unsigned(pos >> 15 & 63), w);
    double sum = 0;
    for (int i = 0; i < 4; ++i) sum += w[i] * at(uint32_t(std::clamp<int64_t>(middle - 1 + i, 0, int64_t(fetched) - 1)));
    return std::clamp(sum / 256, 0.0, 255.0);
  }
};
static Stage across(const scaler::Registers &r)
{
  return {scaler::value(r, scaler::kStepX), scaler::value(r, 0xa90), scaler::value(r, scaler::kPreload) & 0x7f, scaler::kSupportX,
          scaler::value(r, 0x108) & 0xffff};
}
static Stage down(const scaler::Registers &r)
{
  return {scaler::value(r, scaler::kStepY), scaler::value(r, 0xa94), scaler::value(r, scaler::kPreload) >> 8 & 0x7f, scaler::kSupportY,
          scaler::value(r, 0x108) >> 16};
}
static Line drawAcross(const Line &source, overlay::BaseSize size)
{
  Line panel;
  for (unsigned side = 0; side < 2; ++side) {
    const auto r = scaler::rgb(side, size, 0);
    const uint32_t first = (scaler::value(r, kSrcXy) & 0xffff) - (scaler::value(r, 0x100) >> 8 & 0xff);
    for (unsigned o = 0; o < 1600; ++o) panel.push_back(across(r).out(o, [&](uint32_t i) { return source.at(first + i); }));
  }
  return panel;
}
static Line drawDown(const Line &source, overlay::BaseSize size)
{
  const auto r = scaler::rgb(1, size, 0);
  Line panel;
  for (unsigned o = 0; o < kPanelHeight; ++o) panel.push_back(down(r).out(o, [&](uint32_t i) { return source.at(i); }));
  return panel;
}
// The same picture by any kernel, in floating point and centred.
static Line ideal(const Line &source, unsigned count, const std::function<double(double)> &kernel, double reach, bool widen)
{
  const double step = double(source.size()) / count, wide = widen ? std::max(step, 1.0) : 1;
  Line panel;
  for (unsigned o = 0; o < count; ++o) {
    const double pos = (o + 0.5) * step - 0.5;
    double sum = 0, all = 0;
    for (int i = int(std::ceil(pos - reach * wide)); i <= pos + reach * wide; ++i) {
      const double w = kernel((i - pos) / wide);
      all += w;
      sum += w * source[size_t(std::clamp(i, 0, int(source.size()) - 1))];
    }
    panel.push_back(std::clamp(sum / all, 0.0, 255.0));
  }
  return panel;
}
static double lanczos3(double x)
{
  const double t = M_PI * x;
  return std::fabs(x) >= 3 ? 0 : std::fabs(x) < 1e-9 ? 1 : std::sin(t) / t * std::sin(t / 3) / (t / 3);
}
static double distance(const Line &a, const Line &b)
{
  double sum = 0;
  for (size_t i = 0; i < a.size(); ++i) sum += (a[i] - b[i]) * (a[i] - b[i]);
  return std::sqrt(sum / double(a.size()));
}
// Stems of 2 to 4 pixels with soft sides, as letters have at two pixels a point, at every place relative to the panel's pixels.
static Line strokes(unsigned width)
{
  Line l(width, 255);
  unsigned seed = 7;
  const auto next = [&] { return seed = seed * 1103515245u + 12345u, seed >> 16 & 0x7fff; };
  for (unsigned x = 3; x + 8 < width; x += 6 + next() % 7) {
    const unsigned stem = 2 + next() % 3;
    for (unsigned i = 0; i < stem; ++i) l[x + i] = 0;
    l[x - 1] = 64 + next() % 192;
    l[x + stem] = 64 + next() % 192;
  }
  return l;
}

static void onePicture()
{
  for (const auto size : {kDesktops[0], kDesktops[1], kDesktops[2], kDesktops[3], overlay::BaseSize{2048, 1368}, {1600, 1068}, {2701, 1801}}) {
    for (unsigned side = 0; side < 2; ++side) {
      const auto r = scaler::rgb(side, size, 0);
      const uint32_t own = scaler::value(r, kSrcSize), xy = scaler::value(r, kSrcXy), ext = scaler::value(r, 0x100);
      const uint32_t before = ext >> 8 & 0xff, after = ext >> 24;
      CHECK(own == overlay::baseRect(side, size).srcSize() && xy == overlay::baseRect(side, size).srcXY());
      // Nothing outside the picture is fetched, and the neighbours across the middle are.
      CHECK((xy & 0xffff) >= before && (xy & 0xffff) + (own & 0xffff) + after <= size.width && !(ext & 0x00ff00ffu));
      CHECK(side ? before >= 2 && !after : after >= 2 && !before);
      CHECK(scaler::value(r, 0x108) == (size.height << 16 | (before + (own & 0xffff) + after)) && !scaler::value(r, 0x104));
      CHECK(scaler::value(r, 0xa40) == scaler::value(r, 0x108) && scaler::value(r, scaler::kMode) == 0x80024001u);
    }
    // A ramp stays a ramp through the middle: each pixel where the panel as a whole has it. This cubic bends a ramp by up to 0.048 of a
    // pixel (only a = -1/2 does not), its steps of 1/64 and weights of 1/256 add the rest. A lost or doubled column would be 1.
    Line ramp(size.width);
    for (unsigned x = 0; x < size.width; ++x) ramp[x] = 255.0 * x / size.width;
    const Line drawn = drawAcross(ramp, size);
    const double step = double(size.width) / kPanelWidth;
    for (unsigned o = 8; o < kPanelWidth - 8; ++o)
      CHECK(std::fabs(drawn[o] * size.width / 255 - ((o + 0.5) * step - 0.5)) < 0.08);
    // Letters across the middle and down: the formula's own picture.
    const Line wide = strokes(size.width), high = strokes(size.height);
    CHECK(distance(drawAcross(wide, size), ideal(wide, kPanelWidth, keys, 2, false)) < 2);
    CHECK(distance(drawDown(high, size), ideal(high, kPanelHeight, keys, 2, false)) < 2);
  }
  for (uint32_t w = 800; w <= 12800; w += 7)
    for (const uint32_t h : {534u, 1335u, 2136u, 2403u, 8544u})
      if (overlay::validBaseSize({w, h}))
        for (unsigned side = 0; side < 2; ++side) {
          const auto rect = overlay::baseRect(side, {w, h});
          const auto x = scaler::axis(w, kPanelWidth, uint32_t(rect.dst.x), 1600, scaler::kSupportX);
          CHECK(x.ok && x.first == uint32_t(rect.src.x) && x.count == uint32_t(rect.src.w) && x.preload <= 12 && x.before <= 6 && x.after <= 8);
          CHECK(scaler::axis(h, kPanelHeight, 0, kPanelHeight, scaler::kSupportY).ok);
        }
  CHECK(!scaler::axis(0, 3200, 0, 1600, 5).ok && !scaler::axis(3600, 3200, 1700, 1600, 5).ok && !scaler::axis(3600, 3200, 0, 0, 5).ok);
}

static void sharper()
{
  const auto triangle = [](double x) { return std::max(0.0, 1 - std::fabs(x)); };
  for (const auto size : kDesktops) {
    const Line text = strokes(size.width), best = ideal(text, kPanelWidth, lanczos3, 3, true);
    const double now = distance(drawAcross(text, size), best), before = distance(ideal(text, kPanelWidth, triangle, 1, false), best);
    std::printf("  %ux%u: %.1f from Lanczos-3, bilinear %.1f\n", size.width / 2, (size.height + 1) / 2, now, before);
    CHECK(now < before * 0.6);
  }
}

int main()
{
  filterWords();
  onePicture();
  sharper();
  std::printf("PianoDpu scaler: %u checks, %u failures\n", checks, failures);
  return failures != 0;
}
