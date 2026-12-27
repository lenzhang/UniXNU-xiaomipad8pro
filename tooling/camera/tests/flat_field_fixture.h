// SPDX-License-Identifier: GPL-2.0-or-later
// Offline RAW10 model only. No sensor calibration or production coefficients.
// Synthetic gains in sensor coordinates. Each Bayer phase has a different,
// asymmetric slope. The rear uses one field under both synthetic lights.
static void flat(Fixture *f, int rear, float warm, float signal)
{
  for (unsigned y = 0; y < f->h; ++y)
    for (unsigned x = 0; x < f->w; ++x) {
      const unsigned phase = (y % 2) * 2 + x % 2;
      const unsigned ch = pianoBayerChannel(f->bayer, y, x);
      const float neutral = pianoLiveMix(f->color.neutral[0][ch], f->color.neutral[1][ch], warm);
      const float u = ((int)(x / 2) - 16) / 16.f, v = ((int)(y / 2) - 12) / 12.f;
      const float gain = 1 + fabsf(u) * (.1f + .12f * phase) + fabsf(v) * (rear ? .3f : .1f + .3f * warm)
                         + .08f * u - .06f * v;
      setCode(f, x, y, kPianoLiveBlack + (unsigned)lroundf(signal * neutral / gain));
    }
}

static int cornerError(const Fixture *f)
{
  const unsigned w = f->w / 2, h = f->h / 2;
  const uint8_t *center = f->bgra + h / 2 * f->pitch + w / 2 * 4;
  int worst = 0;
  for (unsigned i = 0; i < 4; ++i) {
    const uint8_t *p = f->bgra + (i / 2 ? h - 1 : 0) * f->pitch + (i % 2 ? w - 1 : 0) * 4;
    for (unsigned ch = 0; ch < 3; ++ch) {
      const int error = abs(p[ch] - center[ch]);
      if (error > worst) worst = error;
    }
  }
  return worst;
}

typedef struct { float node[3][3][4]; } Field;

static int flatCode(const Fixture *f, unsigned x, unsigned y, unsigned phase)
{
  return pianoLiveCode(f->raw + (2 * y + phase / 2) * f->stride, 2 * x + phase % 2);
}

// Measure per-phase ratios on noiseless training frames. A clipped or
// missing node cannot establish a correction. Never fit on the test frame.
static int fitFlat(Field *field, const Fixture *f)
{
  const unsigned xs[] = {0, 16, 31}, ys[] = {0, 12, 23};
  assert(f->w == 64 && f->h == 48);
  for (unsigned phase = 0; phase < 4; ++phase) {
    const int center = flatCode(f, 16, 12, phase);
    for (unsigned y = 0; y < 3; ++y)
      for (unsigned x = 0; x < 3; ++x) {
        const int code = flatCode(f, xs[x], ys[y], phase);
        if (!code || code == kPianoLiveRange) return 0;
        field->node[y][x][phase] = (float)center / code;
      }
  }
  return 1;
}

static float fieldGain(const Field *field, unsigned x, unsigned y, unsigned phase)
{
  const unsigned i = x >= 16, j = y >= 12;
  const float u = (x - i * 16) / (16.f - i), v = (y - j * 12) / (12.f - j);
  const float a = pianoLiveMix(field->node[j][i][phase], field->node[j][i + 1][phase], u);
  const float b = pianoLiveMix(field->node[j + 1][i][phase], field->node[j + 1][i + 1][phase], u);
  return pianoLiveMix(a, b, v);
}

// Repack a private frame so both production metering and SIMD decode see
// exactly the same corrected values. Strength is a synthetic noise control.
static unsigned applyFlat(Fixture *f, const Field *day, const Field *warm, float light, float strength)
{
  unsigned clipped = 0;
  assert(f->w == 64 && f->h == 48);
  for (unsigned y = 0; y < f->h; ++y)
    for (unsigned x = 0; x < f->w; ++x) {
      const unsigned phase = (y % 2) * 2 + x % 2;
      const float gain = pianoLiveMix(fieldGain(day, x / 2, y / 2, phase), fieldGain(warm, x / 2, y / 2, phase), light);
      const int above = pianoLiveCode(f->raw + y * f->stride, x);
      const long value = lroundf(above * pianoLiveMix(1, gain, strength));
      clipped += value > kPianoLiveRange;
      setCode(f, x, y, kPianoLiveBlack + (value > kPianoLiveRange ? kPianoLiveRange : value));
    }
  return clipped;
}

static void renderField(Fixture *f, int rotate)
{
  PianoLiveRenderFrame frame;
  pianoLiveColorInit(&f->color, f->cal);
  assert(pianoLivePrepare(&frame, f->raw, (size_t)f->stride * f->h, f->w, f->h, f->stride, f->bayer,
                          rotate, f->cal, &f->color, f->analog, f->bgra, f->pitch));
  frame.polish.shading = 0;  // The field replaces the radial term in this model.
  pianoLiveRenderRows(&frame, f->rows, 0, frame.height);
}

// Two noisy observations of the same dim corner. Attenuating the
// correction must reduce temporal excursion before the ISP tone curve.
static int dimExcursion(Fixture *f, const Field *field, float strength)
{
  int signal[2];
  for (unsigned t = 0; t < 2; ++t) {
    setCode(f, 1, 1, kPianoLiveBlack + (t ? 48 : 16));
    assert(!applyFlat(f, field, field, 0, strength));
    signal[t] = flatCode(f, 0, 0, 3);
  }
  return signal[1] - signal[0];
}

static void flatFields(void)
{
  unsigned cases = 0;
  int worst = 0;
  for (int rear = 0; rear <= 1; ++rear)
    for (unsigned bayer = 0; bayer < 4; ++bayer) {
      Fixture f = fixture(64, 48, 88, bayer, rear);
      Field day, warm, identity;
      flat(&f, rear, 0, 650);
      assert(fitFlat(&day, &f));
      if (rear) warm = day;
      else {
        flat(&f, rear, 1, 650);
        assert(fitFlat(&warm, &f));
      }
      for (unsigned k = 0; k < 3; ++k) {
        const float light = k * .5f;
        flat(&f, rear, light, 410);
        pianoLiveColorInit(&f.color, f.cal);
        render(&f, 0);
        const int before = cornerError(&f);
        assert(before > 12);
        assert(!applyFlat(&f, &day, &warm, light, 1));
        renderField(&f, 0);
        const int after = cornerError(&f);
        assert(after <= 4);
        assert(fabsf(f.color.warm - light) < .02f);
        if (after > worst) worst = after;
        if (!rear && bayer == kPianoCameraBGGR && !k)
          printf("  front daylight worst corner channel error %d -> %d codes\n", before, after);
        uint8_t upright[24][32][4];
        for (unsigned y = 0; y < 24; ++y) memcpy(upright[y], f.bgra + y * f.pitch, sizeof upright[y]);
        renderField(&f, 1);
        for (unsigned y = 0; y < 24; ++y)
          for (unsigned x = 0; x < 32; ++x)
            assert(!memcmp(upright[23 - y][31 - x], f.bgra + y * f.pitch + 4 * x, 4));
        ++cases;
      }

      // All phases share a uniform field. Repacking must preserve every
      // active code, the RAW10 low bits and the poisoned row padding.
      memset(f.raw, 0xaa, f.h * f.stride);
      assert(fitFlat(&identity, &f));
      flat(&f, rear, .5f, 410);
      uint8_t original[48 * 88];
      memcpy(original, f.raw, sizeof original);
      assert(!applyFlat(&f, &identity, &identity, 0, 1) && !memcmp(original, f.raw, sizeof original));
      memset(f.raw, 0, sizeof original);
      const int full = dimExcursion(&f, &day, 1);
      const int partial = dimExcursion(&f, &day, .5f);
      const int dark = dimExcursion(&f, &day, 0);
      assert(full > partial && partial > dark && dark == 32);

      // Alternate clipped black and full-scale noise at adjacent sites.
      for (unsigned y = 0; y < f.h; ++y)
        for (unsigned x = 0; x < f.w; ++x) setCode(&f, x, y, (x + y) % 2 ? 1023 : 7);
      assert(!fitFlat(&identity, &f));
      assert(!applyFlat(&f, &day, &warm, .5f, 0));
      for (unsigned y = 0; y < f.h; ++y)
        for (unsigned x = 0; x < f.w; ++x)
          assert(pianoRaw10(f.raw + y * f.stride, x) == ((x + y) % 2 ? 1023u : 64u));
      assert(applyFlat(&f, &day, &warm, .5f, 1) > 0);
      renderField(&f, rear);
      dispose(&f);
    }
  printf("PASS %u synthetic held-out flats, both rotations, worst residual %d/255\n", cases, worst);
}

// A synthetic profile against a separately packed reference. Include a
// scalar tail, below-black sites, saturation, both greens and strip halos.
static void radialParity(void)
{
  unsigned count = 0;
  for (unsigned bayer = 0; bayer < 4; ++bayer) {
    Fixture f = fixture(68, 46, 89, bayer, bayer == kPianoCameraGRBG);
    Fixture ref = fixture(f.w, f.h, f.stride, bayer, f.cal == &pianoLiveRear);
    PianoLiveCalibration cal = *f.cal;
    cal.radial = (PianoLiveRadial){f.w, f.h, bayer, {.4f, .1f, .25f, -.125f}, {.1f, .5f, .05f, .0625f}};
    f.cal = &cal;
    memset(f.raw, 0xa5, f.h * f.stride);
    for (unsigned y = 0; y < f.h; ++y)
      for (unsigned x = 0; x < f.w; ++x) {
        const unsigned site = (y % 2) * 2 + x % 2;
        const unsigned raw = (x * 17 + y * 31 + site * 83) % 1024;
        setCode(&f, x, y, raw);
        const double u = 2. * x + 1 - f.w, v = 2. * y + 1 - f.h;
        const double t = (u * u + v * v) / (f.w * f.w + f.h * f.h);
        const double gain = 1 + cal.radial.r2[site] * t + cal.radial.r4[site] * t * t;
        const long code = raw == 1023 ? 959 : lround(fmax(0., raw - 64.) * gain);
        setCode(&ref, x, y, 64 + (code > 959 ? 959 : code));
      }
    uint8_t original[46 * 89];
    memcpy(original, f.raw, sizeof original);
    const size_t n = pianoLiveParallelScratchCount(f.w / 2);
    PianoLiveQuad *rows = malloc(n * sizeof(*rows));
    assert(rows);
    for (int rotate = 0; rotate < 2; ++rotate) {
      renderField(&ref, rotate);
      pianoLiveColorInit(&f.color, f.cal);
      assert(pianoLiveRenderParallel(f.raw, sizeof original - 4, f.w, f.h, f.stride, bayer, rotate,
                                     f.cal, &f.color, f.analog, rows, n, f.bgra, f.pitch));
      assert(f.color.warm == ref.color.warm && !memcmp(f.bgra, ref.bgra, f.pitch * (f.h / 2)));
      assert(!memcmp(original, f.raw, sizeof original));
      ++count;
    }
    // A different crop or phase still renders, without reusing this field.
    for (int crop = 0; crop < 2; ++crop) {
      PianoLiveRenderFrame frame;
      cal.radial.width = crop ? f.w - 4 : f.w;
      cal.radial.bayer = crop ? bayer : bayer ^ 3;
      assert(pianoLivePrepare(&frame, f.raw, sizeof original, f.w, f.h, f.stride, bayer,
                              0, f.cal, &f.color, f.analog, f.bgra, f.pitch));
      assert(!frame.radial.width && frame.polish.shading > 0);
    }
    free(rows);
    dispose(&ref);
    dispose(&f);
  }
  printf("PASS %u radial RAW10 meter/decode comparisons with packed references\n", count);
}
