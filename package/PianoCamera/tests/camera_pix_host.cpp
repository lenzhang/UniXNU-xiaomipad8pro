// SPDX-License-Identifier: GPL-2.0-or-later
// Host test of CameraPix.h: the pixel path's geometry, buffer slots and register plan against values worked out by hand from
// the register formats (the register plan of docs/drivers/camera.md section 4.6).
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include "CameraPix.h"
#include "CameraStream.h"

using namespace pianocamera::pix;

static const Write *find(const Write *w, unsigned n, uint32_t off, unsigned nth = 0)
{
  for (unsigned i = 0; i < n; ++i)
    if (w[i].off == off && !nth--) return &w[i];
  return nullptr;
}

// The stream's own parts (CameraStream.h's pixel path uses them as they are): facts, slot rotation, metering, white balance.
static void streamParts()
{
  // ---- the stream's facts: both sensors' blocks and clocks, the CFA order per orientation.
  assert(kTfe[0].csid == 0x0ad27000 && kTfe[0].tfe == 0x0ac86000 && kTfe[1].csid == 0x0ad2a000 && kTfe[1].tfe == 0x0ac96000);
  assert(kTfe[0].pll == 0x3000 && kTfe[1].pll == 0x4000 && kTfe[0].rcg == 0x11018 && kTfe[1].rcg == 0x11098);
  assert(kTfe[0].branch[4] == kCamnocRtTfeMain[0] && kTfe[1].branch[4] == kCamnocRtTfeMain[1]);
  assert((kTfePllL & 0xffff) == 0x25 && kTfeRcgCfg == 0x601);
  // 19.2 MHz x (0x25 + 0x8777 / 65536) / 2 = 360.28 MHz, the reference's first TFE rate.
  const uint64_t tfeHz = 19200000ull * ((0x25ull << 16) + kTfePllAlpha) >> 17;
  assert(tfeHz > 360270000 && tfeHz < 360290000);
  assert(kIppCfa[kRearBayerByFlip[0]] == 1 && kIppCfa[kRearBayerByFlip[3]] == 3 && kRearBayerByFlip[3] == 2);

  // ---- slot rotation: one armed at a time, round robin, never a held slot, re-arm possible while the last frame is held.
  Slots slots;
  slots.reset(5);
  assert(slots.count() == 5 && slots.armed() == Slots::kNone && slots.complete() == Slots::kNone);
  assert(slots.arm() == 0 && slots.arm() == Slots::kNone && slots.armed() == 0);
  unsigned previous = Slots::kNone;
  for (unsigned i = 0; i < 23; ++i) {
    const unsigned done = slots.complete();          // BUF_DONE
    assert(done == i % 5 && slots.held(done) && slots.armed() == Slots::kNone);
    const unsigned next = slots.arm();               // the next target at once, the completed one still held
    assert(next == (i + 1) % 5 && next != done && !slots.held(next));
    if (previous != Slots::kNone) assert(!slots.held(previous));
    slots.release(done);                             // after the copy
    previous = done;
  }
  // A slow reader: with every other slot held, arming skips them; with all held nothing can be armed.
  slots.reset(3);
  assert(slots.arm() == 0 && slots.complete() == 0 && slots.arm() == 1 && slots.complete() == 1);
  assert(slots.arm() == 2 && slots.complete() == 2 && slots.arm() == Slots::kNone);
  slots.release(1);
  assert(slots.arm() == 1 && slots.complete() == 1);
  slots.release(7);                                  // out of range: ignored
  slots.reset(99);
  assert(slots.count() == Slots::kMax);

  // ---- the tone curve's inverse and the meter.
  static Linear lin;
  linearTable(0, lin);
  assert(lin.of[0] == 0 && lin.of[255] >= 1000 && lin.of[255] <= 1023);
  for (unsigned v = 1; v < 256; ++v) assert(lin.of[v] >= lin.of[v - 1]);
  // 18 % grey is sRGB 118: about 184 of 1023.
  assert(lin.of[118] >= 170 && lin.of[118] <= 200);
  static Linear contrast;
  linearTable(kDefaultContrast, contrast);
  for (unsigned v = 1; v < 256; ++v) assert(contrast.of[v] >= contrast.of[v - 1]);
  for (unsigned i = 0; i <= 64; i += 8) {             // the inverse undoes the curve the plan loads, within a segment
    const unsigned encoded = tone(i, kDefaultContrast) * 255 / 1023, back = contrast.of[encoded];
    assert(back + 20 >= i * 16 && back <= i * 16 + 20);
  }
  enum { w = 1920, h = 1080 };
  static uint8_t y[w * h], uv[w * h / 2];
  const auto fill = [&](uint8_t Y, uint8_t U, uint8_t V) {
    memset(y, Y, sizeof y);
    for (unsigned i = 0; i < sizeof uv; i += 2) {
      uv[i] = U;
      uv[i + 1] = V;
    }
  };
  Meter m;
  fill(118, 128, 128);
  meter(y, uv, w, w, h, lin, m);
  assert(m.samples > 1500 && m.linearMean == lin.of[118] && m.brightPermille == 0 && m.rgbSamples == m.samples);
  assert(m.r == m.g && m.g == m.b && m.p99 >= lin.of[118] && m.p99 < lin.of[118] + 16u);
  Controls c;
  assert(!whiteBalance(m, c) && c.redGain == kGainUnity && c.blueGain == kGainUnity);   // neutral: no change
  fill(255, 128, 128);
  meter(y, uv, w, w, h, lin, m);
  assert(m.brightPermille == 1000 && m.rgbSamples == 0 && !whiteBalance(m, c));          // clipped: no colour evidence
  meter(nullptr, uv, w, w, h, lin, m);
  assert(m.samples == 0);
  // A warm cast (red up, blue down): the gains move the other way, bounded per step, and settle when repeated on a scene whose
  // cast shrinks with them.
  fill(118, 110, 150);
  meter(y, uv, w, w, h, lin, m);
  assert(m.r > m.g && m.b < m.g);
  c = Controls{};
  assert(whiteBalance(m, c) && c.redGain < kGainUnity && c.redGain >= kGainUnity * 9 / 10 && c.blueGain > kGainUnity &&
         c.blueGain <= kGainUnity * 11 / 10);
  double red = 1.5, blue = 0.7;                       // the scene's cast as the sensor sees it
  c = Controls{};
  for (unsigned i = 0; i < 60; ++i) {
    Meter s;
    s.rgbSamples = 1000;
    s.g = 100000;
    s.r = uint64_t(100000 * red * c.redGain / kGainUnity);
    s.b = uint64_t(100000 * blue * c.blueGain / kGainUnity);
    whiteBalance(s, c);
  }
  assert(c.redGain > 1024 / 1.5 * 0.97 && c.redGain < 1024 / 1.5 * 1.03 && c.blueGain > 1024 / 0.7 * 0.97 && c.blueGain < 1024 / 0.7 * 1.03);
  Meter extreme;
  extreme.rgbSamples = 1000;
  extreme.g = 1000000;
  extreme.r = extreme.b = 1;
  c = Controls{};
  for (unsigned i = 0; i < 200; ++i) whiteBalance(extreme, c);
  assert(c.redGain == 4 * kGainUnity && c.blueGain == 4 * kGainUnity);                   // bounded at 4x

  // ---- white balance from the near-neutral samples (piano-camera-awb-neutral): a correctly balanced scene whose left 60 % is a
  // red object. Grey-world pulls red down and blue up; the neutral rule sees the grey part alone and changes nothing.
  const auto split = [&](uint8_t U, uint8_t V) {
    fill(118, 128, 128);
    for (unsigned r = 0; r < h / 2; ++r)
      for (unsigned x = 0; x < w * 6 / 10; x += 2) {
        uv[r * w + x] = U;
        uv[r * w + x + 1] = V;
      }
  };
  split(108, 176);
  meter(y, uv, w, w, h, lin, m);
  assert(m.rgbSamples == m.samples && m.neutralSamples > m.samples * 35 / 100 && m.neutralSamples < m.samples * 45 / 100);
  assert(m.nr == m.ng && m.ng == m.nb && m.r > m.g);
  c = Controls{};
  assert(whiteBalance(m, c) && c.redGain < kGainUnity);                                  // the old rule: a cast is introduced
  c = Controls{};
  assert(!whiteBalance(m, c, true) && c.redGain == kGainUnity && c.blueGain == kGainUnity);
  // A real cast over the whole frame (grey reads warm, nothing qualifies as neutral): the whole frame is used, as before.
  fill(118, 100, 160);
  meter(y, uv, w, w, h, lin, m);
  assert(m.neutralSamples == 0);
  Controls a, b;
  assert(whiteBalance(m, a) && whiteBalance(m, b, true) && a.redGain == b.redGain && a.blueGain == b.blueGain);
  // A slight cast on the grey part beside the red object: the neutral rule corrects the grey (red down a little), not the object.
  split(108, 176);
  for (unsigned r = 0; r < h / 2; ++r)
    for (unsigned x = w * 6 / 10; x < w; x += 2) {
      uv[r * w + x] = 124;
      uv[r * w + x + 1] = 131;
    }
  meter(y, uv, w, w, h, lin, m);
  assert(m.neutralSamples > m.samples * 35 / 100 && m.nr > m.ng && m.nb < m.ng);
  a = b = Controls{};
  assert(whiteBalance(m, a) && whiteBalance(m, b, true) && b.redGain < kGainUnity && b.redGain > a.redGain && b.blueGain > kGainUnity);
  // Too few neutral samples (a twentieth of the frame): the whole frame again.
  fill(118, 108, 176);
  for (unsigned r = 0; r < h / 2; ++r)
    for (unsigned x = 0; x < w / 20; x += 2) {
      uv[r * w + x] = 128;
      uv[r * w + x + 1] = 128;
    }
  meter(y, uv, w, w, h, lin, m);
  a = b = Controls{};
  assert(m.neutralSamples * 8 < m.rgbSamples && whiteBalance(m, a) && whiteBalance(m, b, true) && a.redGain == b.redGain);

  // ---- portrait metering (the front camera): a dim face (Y 70) in the seated subject region (30..88 % height, 25..75 % width)
  // in front of a blown-out background and ceiling (Y 252 everywhere else, including the 0..30 % overhead ceiling band). The
  // plain meter sees a bright frame with most of it clipped (exposure would go down); the portrait meter sees the face: a low
  // mean, no highlight in its region (exposure goes up).
  memset(y, 252, sizeof y);
  for (unsigned r = h * 3 / 10; r < h * 22 / 25; ++r) memset(y + r * w + w / 4, 70, w / 2);
  for (unsigned i = 0; i < sizeof uv; ++i) uv[i] = 128;
  Meter plain, face;
  meter(y, uv, w, w, h, lin, plain);
  meter(y, uv, w, w, h, lin, face, true);
  assert(plain.samples == face.samples && plain.brightPermille > 600 && plain.p99 > 900);
  assert(face.brightPermille == 0 && face.p99 < lin.of[70] + 16u && face.p99 >= lin.of[70] && face.p85 == lin.of[70]);
  // The plain mean stays far above any exposure target (the clipped background outweighs the face); the portrait mean is the face.
  assert(plain.linearMean > 400 && face.linearMean == lin.of[70] && face.p50 == lin.of[70]);
  // The same face off to the left edge, a mid-grey wall in the region: the region is what is metered (the limit of a fixed region).
  memset(y, 118, sizeof y);
  for (unsigned r = 0; r < h; ++r) memset(y + r * w, 30, w / 5);
  meter(y, uv, w, w, h, lin, face, true);
  assert(face.linearMean == lin.of[118]);
  // A uniform frame meters the same luma either way; portrait white balance weights the subject zone higher while staying neutral.
  fill(118, 128, 128);
  meter(y, uv, w, w, h, lin, plain);
  meter(y, uv, w, w, h, lin, face, true);
  assert(plain.linearMean == face.linearMean && plain.p99 == face.p99 && plain.rgbSamples == face.rgbSamples);
  assert(face.g > plain.g && face.r == face.g && face.b == face.g);
}

// Desk-tilted Photo Booth selfie regression (W-386): a bright round ceiling LED lamp + warm/green-saturated halo at
// (x = 62 %, y = 22 %, r = 7 %) and a seated human face at (x = 50 %, y = 58 %). Proves the old 15..75 % untrimmed meter + 1 %
// highlight cut + Y > 24 unbounded WB crushes the face dark and skews WB pinkish-red, while the new portrait meter + p85/trimmed
// AE + Planckian-bounded AWB converges the face cleanly to target with neutral white balance.
static void ceilingLampSelfie()
{
  constexpr unsigned w = 1920, h = 1080;
  static uint8_t y[w * h], uv[w * h / 2];
  static Linear lin;
  linearTable(kDefaultContrast, lin);

  const auto encodeTone = [](int64_t v) -> int {
    const uint32_t cl = v <= 0 ? 0 : v >= 1023 ? 1023 : uint32_t(v);
    const unsigned seg = cl >> 4 < 63 ? cl >> 4 : 63;
    const uint32_t a = tone(seg, kDefaultContrast), b = tone(seg + 1, kDefaultContrast);
    const uint32_t out10 = a + (b - a) * (cl - seg * 16) / 16;
    return clamp255(int((out10 * 255 + 511) / 1023));
  };

  // Render the scene through OV32D40's 4000 K indoor response (raw R = 0.80 G, B = 0.69 G -> true neutral gains ~1280, ~1484),
  // kFrontCcm, the TFE gamma LUT, and full-range BT.601 into NV12.
  const auto renderScene = [&](double evScale, const Controls &ctl, bool extraWindowHighlight, int &outFaceY, int &outCardCb,
                               int &outCardCr) {
    // 64x32 coarse tiles expanded to 1920x1080 so every meter() grid sample sees the exact geometric feature at (col, row).
    const auto evalPixel = [&](double fx, double fy, double reflR, double reflG, double reflB, double lux, int &Y, int &Cb,
                               int &Cr) {
      // Raw sensor channels before TFE WB (green clips at sensor full well 1023 first, creating green-clipped lamp halos!).
      const double rawG = std::min(1023.0, lux * evScale * reflG * 1.00);
      const double rawR = std::min(1023.0, lux * evScale * reflR * 0.80);
      const double rawB = std::min(1023.0, lux * evScale * reflB * 0.69);
      (void)fx;
      (void)fy;
      const int64_t wbR = std::min<int64_t>(1023, int64_t(rawR * ctl.redGain * ctl.digitalGain / (1024.0 * 1024.0)));
      const int64_t wbG = std::min<int64_t>(1023, int64_t(rawG * ctl.digitalGain / 1024.0));
      const int64_t wbB = std::min<int64_t>(1023, int64_t(rawB * ctl.blueGain * ctl.digitalGain / (1024.0 * 1024.0)));
      const int64_t linR = (kFrontCcm[0] * wbR + kFrontCcm[1] * wbG + kFrontCcm[2] * wbB) / 1024;
      const int64_t linG = (kFrontCcm[3] * wbR + kFrontCcm[4] * wbG + kFrontCcm[5] * wbB) / 1024;
      const int64_t linB = (kFrontCcm[6] * wbR + kFrontCcm[7] * wbG + kFrontCcm[8] * wbB) / 1024;
      const int R = encodeTone(linR), G = encodeTone(linG), B = encodeTone(linB);
      Y = clamp255((306 * R + 601 * G + 117 * B + 512) / 1024);
      Cb = clamp255(128 + (-173 * R - 339 * G + 512 * B) / 1024);
      Cr = clamp255(128 + (512 * R - 429 * G - 83 * B) / 1024);
    };

    for (unsigned ty = 0; ty < 54; ++ty) {
      const double fy = (ty + 0.5) / 54.0;
      for (unsigned tx = 0; tx < 96; ++tx) {
        const double fx = (tx + 0.5) / 96.0;
        // Default: dim neutral 4000 K indoor background wall (lux = 22).
        double lux = 22.0, rR = 1.0, rG = 1.0, rB = 1.0;
        // Round ceiling LED lamp at (x = 62 %, y = 22 %, r = 7 % of width -> col ~ 55..69 %, row ~ 10..34 %) with ceiling halo
        // out to 2.1 * r (cool-white 6500 K emitter + green-clipping inner ring, contrasting with 4000 K ambient room light).
        const double dxPx = (fx - 0.62) * w, dyPx = (fy - 0.22) * h;
        const double rLamp = 0.07 * w;
        const double distPx = std::sqrt(dxPx * dxPx + dyPx * dyPx);
        if (distPx <= rLamp) {
          lux = 5200.0;   // clipped LED disc (Y = 255)
          rR = 0.68;
          rG = 1.00;
          rB = 1.12;
        } else if (distPx <= 2.1 * rLamp) {
          // Ceiling bounce halo around the LED: stays in 24 < Y < 230 even when AE crushes the room below Y <= 24.
          const double t = (distPx - rLamp) / (1.1 * rLamp);
          lux = 1150.0 * std::exp(-2.1 * t);
          rR = 0.68;
          rG = 1.00;
          rB = 1.12;
        } else if (extraWindowHighlight && fy >= 0.31 && fy <= 0.39 && fx >= 0.62 && fx <= 0.73) {
          // Optional secondary highlight inside the portrait zone (~7 % of the portrait zone).
          lux = 3600.0;
        } else {
          // Seated human face at (x = 50 %, y = 58 %) and neutral grey collar/shirt below (y = 74..88 %).
          const double dxFace = (fx - 0.50) / 0.11, dyFace = (fy - 0.56) / 0.17;
          if (dxFace * dxFace + dyFace * dyFace <= 1.0) {
            lux = 52.0;
            rR = 1.18;
            rG = 0.94;
            rB = 0.76;
          } else if (fy >= 0.72 && fy <= 0.88 && fx >= 0.32 && fx <= 0.68) {
            lux = 46.0;   // neutral grey jacket/shirt
          }
        }
        int Y = 0, Cb = 128, Cr = 128;
        evalPixel(fx, fy, rR, rG, rB, lux, Y, Cb, Cr);
        const unsigned y0 = ty * 20, x0 = tx * 20;
        for (unsigned dy = 0; dy < 20 && y0 + dy < h; ++dy)
          for (unsigned dx = 0; dx < 20 && x0 + dx < w; ++dx) y[(y0 + dy) * w + (x0 + dx)] = uint8_t(Y);
        for (unsigned dy = 0; dy < 10 && (y0 / 2 + dy) < h / 2; ++dy)
          for (unsigned dx = 0; dx < 20 && x0 + dx < w; dx += 2) {
            uv[(y0 / 2 + dy) * w + x0 + dx] = uint8_t(Cb);
            uv[(y0 / 2 + dy) * w + x0 + dx + 1] = uint8_t(Cr);
          }
      }
    }
    int dummyCb = 0, dummyCr = 0, cardY = 0;
    evalPixel(0.50, 0.58, 1.18, 0.94, 0.76, 52.0, outFaceY, dummyCb, dummyCr);
    // Measure white-balance chromaticity on a midtone neutral 4000 K grey patch (fixed midtone sensor level so crushed AE
    // darkness does not hide a large R/B gain error near Y = 0).
    evalPixel(0.50, 0.78, 1.00, 1.00, 1.00, 220.0 / evScale, cardY, outCardCb, outCardCr);
  };

  // 1. Prove the OLD algorithm (15..75 % portrait box, untrimmed linearMean, 10-permille highlight cut, Y > 24 & RGB <= 254 AWB)
  // crushes the face into darkness and skews white balance toward red/pink from the green-clipped ceiling-lamp halo.
  {
    double ev = 3.5;   // initial default exposure before ceiling-lamp AE reacts
    Controls oldCtl;
    int faceY = 0, cardCb = 128, cardCr = 128;
    for (unsigned step = 0; step < 30; ++step) {
      renderScene(ev, oldCtl, false, faceY, cardCb, cardCr);
      uint64_t sum = 0, weight = 0, mr = 0, mg = 0, mb = 0;
      uint32_t hist[64] = {}, bright = 0, counted = 0, rgbN = 0;
      for (uint32_t row = h / 32; row < h; row += h / 32)
        for (uint32_t col = w / 64; col < w; col += w / 64) {
          const uint32_t r = row & ~1u, c = col & ~1u;
          const int Y = y[size_t(r) * w + c];
          const int U = int(uv[size_t(r / 2) * w + c]) - 128, V = int(uv[size_t(r / 2) * w + c + 1]) - 128;
          const bool oldCentre = row > h * 3 / 20 && row < 3 * h / 4 && col > w / 4 && col < 3 * w / 4;
          const uint32_t l = lin.of[Y];
          if (oldCentre) {
            sum += l;
            ++weight;
            ++hist[l >> 4];
            ++counted;
            bright += Y >= 250;
          }
          if (Y > 24 && Y < 230) {
            const int R = Y + (1436 * V) / 1024, G = Y - (352 * U + 731 * V) / 1024, B = Y + (1815 * U) / 1024;
            if (R >= 0 && R <= 254 && G >= 0 && G <= 254 && B >= 0 && B <= 254) {
              mr += lin.of[R];
              mg += lin.of[G];
              mb += lin.of[B];
              ++rgbN;
            }
          }
        }
      uint32_t p99 = 0, cum = 0, rank = counted - counted / 100;
      for (unsigned i = 0; i < 64; ++i) {
        if (cum < rank && cum + hist[i] >= rank) p99 = i * 16 + 15;
        cum += hist[i];
      }
      pianocamera::AeStep st;
      st.exposure = uint32_t(ev * 1000);
      st.gain = 100;
      st.samples = 1953;
      st.above = uint32_t(sum / weight) * (1023 - pianocamera::kRawBlack) / 1023;
      st.p99 = pianocamera::kRawBlack + p99 * (1023 - pianocamera::kRawBlack) / 1023;
      st.satPermille = bright * 1000u / counted;
      const uint64_t curEv = uint64_t(st.exposure) * st.gain;
      const uint64_t nextEv = pianocamera::aeLiveTarget(st, 160, false);
      ev = std::clamp(ev * double(nextEv) / double(curEv), 0.1, 40.0);
      if (rgbN > 64 && mr && mg && mb) {
        Meter oldM;
        oldM.rgbSamples = 300;
        oldM.r = mr;
        oldM.g = mg;
        oldM.b = mb;
        whiteBalance(oldM, oldCtl, false, &kLegacyWbBounds);
      }
    }
    // Old code crushes the face dark (< 40 codes) and over-boosts redGain from the ceiling-lamp halo (pink/red cast: Cr >= 138).
    assert(faceY < 40);
    assert(oldCtl.redGain > 1500 && cardCr >= 138);
  }

  // 2. Prove the NEW algorithm converges the face brightly to aeTarget (Y ~ 105..155) with neutral white balance
  // (|Cb - 128| <= 5, |Cr - 128| <= 5), BOTH for the ceiling lamp at (62 %, 22 %) AND with an extra highlight inside the zone.
  for (bool extraHighlight : {false, true}) {
    double ev = 0.5;   // even starting crushed dark, AE recovers cleanly!
    Controls ctl;
    int faceY = 0, cardCb = 128, cardCr = 128;
    for (unsigned step = 0; step < 30; ++step) {
      renderScene(ev, ctl, extraHighlight, faceY, cardCb, cardCr);
      Meter m;
      meter(y, uv, w, w, h, lin, m, true);
      whiteBalance(m, ctl, true, &kFrontWbBounds);
      pianocamera::AeStep st;
      st.exposure = uint32_t(ev * 1000);
      st.gain = 100;
      st.samples = m.samples;
      st.above = m.linearMean * (1023 - pianocamera::kRawBlack) / 1023;
      st.p99 = pianocamera::kRawBlack + m.p85 * (1023 - pianocamera::kRawBlack) / 1023;
      st.satPermille = m.brightPermille;
      const uint64_t curEv = uint64_t(st.exposure) * st.gain;
      const uint64_t nextEv = pianocamera::aeLiveTarget(st, 160, true);
      ev = std::clamp(ev * double(nextEv) / double(curEv), 0.1, 40.0);
    }
    assert(faceY >= 105 && faceY <= 160);
    assert(cardCb >= 123 && cardCb <= 133 && cardCr >= 123 && cardCr <= 133);
    assert(ctl.redGain >= kFrontWbBounds.redMin && ctl.redGain <= kFrontWbBounds.redMax);
    assert(ctl.blueGain >= kFrontWbBounds.blueMin && ctl.blueGain <= kFrontWbBounds.blueMax);
    assert(ctl.redGain + ctl.blueGain <= kFrontWbBounds.maxSum);
  }

  // 3. Planckian diagonal & range bounds: a strongly green-dominated scene cannot push both R and B to pink/magenta extremes.
  Controls bounded;
  Meter greenScene;
  greenScene.rgbSamples = 800;
  greenScene.g = 800000;
  greenScene.r = 200000;
  greenScene.b = 200000;
  for (unsigned i = 0; i < 60; ++i) whiteBalance(greenScene, bounded, true, &kFrontWbBounds);
  assert(bounded.redGain <= kFrontWbBounds.redMax && bounded.blueGain <= kFrontWbBounds.blueMax);
  assert(bounded.redGain + bounded.blueGain <= kFrontWbBounds.maxSum);
}

int main()
{
  Geometry rear, front, g;
  // Rear binned 4:3 -> 1080p: scale to 1920x1448 (2.125 x 2.1215: the scalers' sizes are multiples of 4), crop the middle 1080 lines.
  assert(plan(4080, 3072, 1920, 1080, rear));
  assert(rear.scaleW == 1920 && rear.scaleH == 1448 && rear.cropX == 0 && rear.cropY == 184);
  assert(rear.stride == 1920 && rear.yBytes == 2073600 && rear.cBytes == 1036800 && rear.frameBytes == 3110400);
  // Front binned 16:9 -> 1080p: exactly 1.7, no crop.
  assert(plan(3264, 1836, 1920, 1080, front));
  assert(front.scaleW == 1920 && front.scaleH == 1080 && !front.cropX && !front.cropY);
  // The sizes Ubuntu runs (4:3, 1920x1440) and 720p.
  assert(plan(4080, 3072, 1920, 1440, g) && g.scaleH == 1448 && g.cropY == 4);
  assert(plan(3264, 2448, 1920, 1440, g) && g.scaleH == 1440 && g.cropY == 0);
  assert(plan(4080, 3072, 1280, 720, g) && g.scaleW == 1280 && g.scaleH == 964 && g.cropY == 122);
  // A source wider than the output aspect: fit the height, crop the sides.
  assert(plan(3264, 1836, 640, 480, g) && g.scaleH == 480 && g.scaleW == 856 && g.cropX == 108);
  // Refused: wider than the proven FD output, upscaling, odd sizes, the full-resolution modes (BDS2 needed).
  assert(!plan(4080, 3072, 3840, 2160, g));
  assert(!plan(1280, 720, 1920, 1080, g));
  assert(!plan(4080, 3072, 1918, 1080, g));
  assert(!plan(8160, 6144, 1920, 1080, g));
  assert(!plan(0, 0, 0, 0, g));

  // Five 1080p NV12 frames fit today's 16 MiB reserve behind its 256 KiB guard; one RAW10 frame filled it.
  assert(frameSlotBytes(rear) == 3112960);
  assert(frameSlots(rear, 16u << 20, 256u << 10) == 5);
  assert(frameSlots(rear, 256u << 10, 256u << 10) == 0);
  uint32_t y = 0, c = 0;
  assert(frameAddr(rear, 0x10000000, 1, y, c) && y == (0x10000000u + 3112960u) >> 8 && c == (0x10000000u + 3112960u + 2073600u) >> 8);
  assert(!frameAddr(rear, 0x10000080, 0, y, c));

  // Fixed-point words.
  assert(mndsStep(4080, 1920) == 0xc0440000u);          // 2.125 in Q21, range 3
  assert(mndsStep(4080, 960) == 0xc0880000u);           // chroma: 4.25
  assert(mndsStep(3072, 1448) == (0xc0000000u | 4449206u));
  assert(mndsStep(4080, 120) >> 30 == 1 && mndsStep(4080, 200) >> 30 == 2 && mndsStep(8000, 100) >> 30 == 0);
  assert(wbGain(1024, 1024) == 68 && wbGain(2048, 1024) == 136 && wbGain(1024, 8192) == 544);
  assert(wbGain(1u << 20, 1u << 20) == 0x7fff);
  assert(kSrgb[0] == 0 && kSrgb[1] == 135 && kSrgb[32] == 752 && kSrgb[64] == 1023);
  for (unsigned i = 0; i < kGlutEntries; ++i) assert(kSrgb[i] < kSrgb[i + 1] && kSrgb[i + 1] - kSrgb[i] < 0x400);
  assert(glutEntry(0, 0) == 135u << 10);
  assert(tone(0, 256) == 0 && tone(64, 256) == 1023 && tone(1, 256) < kSrgb[1] && tone(63, 256) > kSrgb[63]);
  assert(ippCfg0(false) == 0x002b2260u && ippCfg0(true) == 0x802b2260u);

  // CSID IPP: the rear's GRBG and the front's BGGR.
  Write ipp[kCsidIppWrites];
  assert(csidIpp(1, ipp) == kCsidIppWrites);
  assert(find(ipp, kCsidIppWrites, kCsidIppCamifFrameCfg)->val == 1u << 24);
  assert(find(ipp, kCsidIppWrites, kCsidIppPixStore)->val == 9 && find(ipp, kCsidIppWrites, kCsidIppCompCfg0)->val == 0x11);
  csidIpp(3, ipp);
  assert(find(ipp, kCsidIppWrites, kCsidIppCamifFrameCfg)->val == 2u << 24);

  // The start program: identity colour, unity gains.
  static Write w[kStartWrites];
  Controls ctl;
  const unsigned n = start(rear, ctl, w);
  assert(n == kStartWrites && n == 308);
  assert(w[0].off == 0x808 && w[0].val == 0x7ffffff && w[1].off == 0x928 && w[2].off == 0x924);
  for (unsigned i = 0; i < n; ++i) assert(!(w[i].off & 3) && w[i].off >= 0x800 && w[i].off < 0x10000);
  assert(find(w, n, kWbGainG)->val == 68 && find(w, n, kWbGainB)->val == 68 && find(w, n, kWbGainR)->val == 68);
  assert(find(w, n, kWbOffset)->val == 1024 && find(w, n, kWbOffset + 12)->val == 0);
  // BT.601 full range, inputs (G, B, R): Y = 601 G + 117 B + 306 R; Cb = -339 G + 512 B - 173 R; Cr = -429 G - 83 B + 512 R.
  assert(find(w, n, 0x6d68)->val == 0x00750259u && find(w, n, 0x6d6c)->val == 0x132);
  assert(find(w, n, 0x6d80)->val == 0x02001eadu && find(w, n, 0x6d84)->val == 0x1f53);
  assert(find(w, n, 0x6d98)->val == 0x1fad1e53u && find(w, n, 0x6d9c)->val == 0x200);
  assert(find(w, n, 0x6d70)->val == 0 && find(w, n, 0x6d88)->val == 0x200 && find(w, n, 0x6da0)->val == 0x200 &&
         find(w, n, 0x6d7c)->val == 0x3ff && find(w, n, 0x6dac)->val == 0x3ff);
  // Gamma: three tables of 64 entries through the DMI port, then enabled.
  unsigned dmi = 0;
  for (unsigned i = 0; i < n; ++i) dmi += w[i].off == kGlutDmiData;
  assert(dmi == 192 && find(w, n, kGlutDmiSel, 2)->val == 3 && find(w, n, kGlutDmiSel, 3)->val == 0 && find(w, n, kGlutEn)->val == 1);
  // Scalers and crop.
  assert(find(w, n, kMndsY + 0x68)->val == (4079u << 16 | 3071u) && find(w, n, kMndsY + 0x6c)->val == 0xc0440000u);
  assert(find(w, n, kMndsC + 0x6c)->val == 0xc0880000u && find(w, n, kMndsC + 0x74)->val == mndsStep(3072, 724) && find(w, n, kMndsY + 0x74)->val == mndsStep(3072, 1448));
  assert(find(w, n, kCrcY + 0x68)->val == (184u << 16 | 1263u) && find(w, n, kCrcY + 0x6c)->val == 1919u);
  assert(find(w, n, kCrcC + 0x68)->val == (92u << 16 | 631u) && find(w, n, kCrcC + 0x6c)->val == 959u);
  // Write masters 7 (Y) and 8 (C), line mode, hardware context 0; the enable is each one's last word.
  assert(find(w, n, 0x140c)->val == (1080u << 16 | 1920u) && find(w, n, 0x1408)->val == 8100 && find(w, n, 0x1400)->val == 1);
  assert(find(w, n, 0x150c)->val == (540u << 16 | 1920u) && find(w, n, 0x1508)->val == 4050 && find(w, n, 0x1518)->val == 3);
  assert(w[n - 1].off == 0x1500 && w[n - 1].val == 1);

  // No scaling (a same-size request): both scalers written off, the rest unchanged.
  assert(plan(1920, 1080, 1920, 1080, g));
  const unsigned m = start(g, ctl, w);
  assert(m == 308 - 18 && find(w, m, kMndsY + 0x60)->val == 0 && !find(w, m, kMndsY + 0x6c));

  // Controls: red/blue/digital gain, saturation 0 (grey: zero chroma rows), a camera matrix (Ubuntu's rear mean).
  Write u[kUpdateWrites];
  Controls warm;
  warm.redGain = 2048;
  warm.blueGain = 1536;
  warm.digitalGain = 2048;
  warm.saturation = 0;
  assert(update(warm, u) == kUpdateWrites);
  assert(find(u, kUpdateWrites, kWbGainG)->val == 136 && find(u, kUpdateWrites, kWbGainR)->val == 272 &&
         find(u, kUpdateWrites, kWbGainB)->val == 204);
  assert(find(u, kUpdateWrites, 0x6d80)->val == 0 && find(u, kUpdateWrites, 0x6d9c)->val == 0);
  Controls matrix;
  const int32_t rearCcm[9] = {1732, -667, -40, -230, 1337, -82, -93, -989, 2106};
  memcpy(matrix.ccm, rearCcm, sizeof rearCcm);
  update(matrix, u);
  // Y row: R 306*1732 + 601*-230 + 117*-93 = 380881 -> 372; G 306*-667 + 601*1337 + 117*-989 = 483722 -> 472;
  // B 306*-40 + 601*-82 + 117*2106 = 184880 -> 181 (each / 1024, rounded).
  assert(find(u, kUpdateWrites, 0x6d68)->val == (181u << 16 | 472u) && find(u, kUpdateWrites, 0x6d6c)->val == 372);
  streamParts();
  ceilingLampSelfie();
  puts("camera_pix_host: OK");
  return 0;
}
