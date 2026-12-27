// SPDX-License-Identifier: GPL-2.0-only
// Adapted from drivers/soc/camera/tests/camera_sensor_host.cpp (see NOTICE.full-pipeline-1227.md).
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

static unsigned powers;
static float measuredPower(float v, float e)
{
  ++powers;
  return powf(v, e);
}
#define powf measuredPower
#include "../../CameraLiveIsp.h"
#undef powf

int main(void)
{
  PianoLiveColor front, rear;
  pianoLiveColorInit(&front, &pianoLiveFront);
  const unsigned first = powers;
  pianoLiveColorInit(&rear, &pianoLiveRear);
  printf("sRGB powers first=%u second=%u\n", first, powers - first);
  assert(first && powers == first && front.gamma == rear.gamma);
  int worst = 0, prev = 0;
  for (uint32_t i = 0; i <= (1u << 20); ++i) {
    const float v = (float)i / (1u << 20);
    const int code = pianoLiveGamma(&front, v);
    const int diff = abs(code - pianoSrgb8(v));
    if (diff > worst) worst = diff;
    assert(code >= prev);
    prev = code;
  }
  assert(worst <= 1 && prev == 255);
  assert(!pianoLiveGamma(&front, NAN) && !pianoLiveGamma(&rear, -INFINITY));
  assert(pianoLiveGamma(&front, INFINITY) == 255 && pianoLiveGamma(&rear, nextafterf(1, 0)) == 255);

  const uint32_t w = kPianoRearWidth, h = kPianoRearHeight, stride = kPianoRearStride;
  const size_t bytes = (size_t)stride * h;
  uint8_t *raw = calloc(1, bytes);
  assert(raw);
  for (uint32_t y = 0; y < h; ++y)
    for (uint32_t g = 0; g < w / 4; ++g) {
      uint8_t *q = raw + (size_t)y * stride + g * 5;
      for (uint32_t k = 0; k < 4; ++k) {
        const uint32_t v = ((g * 4 + k) * 1024u / w + y) & 1023u;
        q[k] = (uint8_t)(v >> 2);
        q[4] |= (uint8_t)((v & 3u) << (2 * k));
      }
    }
  PianoIspLayout layout;
  assert(!pianoIspLayout(w, h, stride, bytes, 1, &layout));
  float *work = malloc(layout.samples * sizeof(*work));
  uint8_t *rgb = malloc(layout.samples);
  PianoIspStats st;
  powers = 0;
  assert(!pianoIsp(raw, bytes, w, h, stride, kPianoCameraGRBG, 64, 1, work, layout.samples, rgb, layout.samples, &st));
  assert(!powers);
  for (size_t i = 0; i < layout.samples; ++i) {
    const float v = work[i] * st.gain[i % 3] * st.digital / (1023.f - 64.f);
    assert(rgb[i] == pianoLiveGamma(&rear, v));
  }
  printf("PASS sRGB 1048577 levels max error %d, %zu channels, no per-frame powers\n", worst, layout.samples);
  free(rgb);
  free(work);
  free(raw);
  return 0;
}
