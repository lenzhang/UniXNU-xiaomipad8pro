// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026, UniXNU contributors. All rights reserved.
// The front camera's RAW10 picture as applications see it: the camera extension's renderer, which is C, for the C++ of FaceFrame.h.
#include "../../../camera/CameraLiveIsp.h"
#include "FaceIsp.h"

int pianoFaceRaw(const uint8_t *raw, size_t bytes, uint32_t width, uint32_t height, uint32_t stride, uint32_t bayer, float gain,
                 uint8_t *bgra)
{
  static PianoLiveColor color;
  static int ready;
  if (!ready) {
    pianoLiveColorInit(&color, &pianoLiveFront);
    ready = 1;
  }
  const uint32_t w = width / 2;
  const size_t count = pianoLiveScratchCount(w);
  PianoLiveQuad *rows = malloc(count * sizeof *rows);
  if (!rows) return 0;
  const int ok = pianoLiveRender(raw, bytes, width, height, stride, bayer, 0, &pianoLiveFront, &color, gain, rows, count, bgra, (size_t)w * 4);
  free(rows);
  return ok;
}
