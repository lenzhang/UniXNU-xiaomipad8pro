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

// Offline calibration, one fixed lens/mode/light at a time. Fit constant
// corrected signal S + a*S*t + b*S*t² = C by least squares, t = radius².
// Eliminate C by centering the columns. Its four values (including the
// scene white and exposure) are nuisance parameters, never camera gains.
typedef struct {
  double n, s, x, z, xx, xz, zz, xs, zs;
} FlatMoments;

static int fitRadial(const Fixture *f, PianoLiveRadial *result, unsigned *excluded)
{
  FlatMoments phase[4] = {0};
  *excluded = 0;
  for (unsigned y = 0; y < f->h; ++y)
    for (unsigned x = 0; x < f->w; ++x) {
      const int s = pianoLiveCode(f->raw + (size_t)y * f->stride, x);
      if (!s || s == kPianoLiveRange) {
        ++*excluded;
        continue;
      }
      FlatMoments *m = &phase[(y & 1) * 2 + (x & 1)];
      const double t = pianoLiveRadius2(f->w, f->h, x, y)[0];
      const double u = s * t, v = u * t;
      ++m->n;
      m->s += s;
      m->x += u;
      m->z += v;
      m->xx += u * u;
      m->xz += u * v;
      m->zz += v * v;
      m->xs += u * s;
      m->zs += v * s;
    }
  PianoLiveRadial field = {.width = f->w, .height = f->h, .bayer = f->bayer};
  for (unsigned i = 0; i < 4; ++i) {
    const FlatMoments m = phase[i];
    if (m.n < 3) return 0;
    const double xx = m.xx - m.x * m.x / m.n, zz = m.zz - m.z * m.z / m.n;
    const double xz = m.xz - m.x * m.z / m.n;
    const double xs = m.xs - m.x * m.s / m.n, zs = m.zs - m.z * m.s / m.n;
    const double det = xx * zz - xz * xz;
    if (!(det > 0)) return 0;
    const float a = (float)((xz * zs - zz * xs) / det);
    const float b = (float)((xz * xs - xx * zs) / det);
    // Require positive transmission throughout the fitted disk, including
    // any interior minimum. A singular or nonphysical fit gives no profile.
    if (!isfinite(a) || !isfinite(b) || 1 + a + b <= 0 ||
        (b > 0 && a < 0 && -a < 2 * b && 4 * b <= a * a)) return 0;
    field.r2[i] = a;
    field.r4[i] = b;
  }
  *result = field;
  return 1;
}

typedef struct {
  double rgb[3], luma, green[2];  // Worst absolute corner error in percent.
  double noise, edge[5];          // Corner pair RMS in codes, normalized edge slopes.
  unsigned clipped;
} FlatScore;

static int fieldSample(const Fixture *f, unsigned x, unsigned y, const PianoLiveRadial *field)
{
  return pianoLiveSample(f->raw + (size_t)y * f->stride, x, y, field);
}

// Five equal patches in complete Bayer quads, centre then TL/TR/BL/BR.
// A vertical dark-to-light step crosses the middle of each edge patch.
// Average columns before measuring slope relative to plateau contrast.
static double edgeSlope(const Fixture *edge, const PianoLiveRadial *field,
                        unsigned x0, unsigned y0, unsigned w, unsigned h)
{
  double previous = 0, peak = 0, contrast = 0;
  const unsigned green = edge->bayer ^ 1;
  for (unsigned i = 0; i < w; ++i) {
    double column = 0;
    for (unsigned j = 0; j < h; ++j) {
      const unsigned x = 2 * (x0 + i), y = 2 * (y0 + j);
      column += fieldSample(edge, x + green % 2, y + green / 2, field);
      column += fieldSample(edge, x + 1 - green % 2, y + 1 - green / 2, field);
    }
    if (i < w / 4) contrast -= column;
    else if (i >= w - w / 4) contrast += column;
    else peak = fmax(peak, column - previous);
    previous = column;
  }
  return contrast > 0 ? peak * (w / 4) / contrast : NAN;
}

// Score held-out data in the linear sensor domain with no AWB, AE, tone
// curve or sharpening. Normalize each channel to its own centre. The
// luma proxy uses the same linear weights as the reference software ISP.
static int scoreRadial(const Fixture *a, const Fixture *b, const Fixture *edge,
                       const PianoLiveRadial *field, FlatScore *out)
{
  FlatScore score = {0};
  const unsigned w = a->w / 2, h = a->h / 2, pw = w / 8, ph = h / 8;
  const unsigned r = a->bayer, g1 = r ^ 1, g2 = r ^ 2, blue = r ^ 3;
  double centre[4] = {0}, diff2 = 0;
  for (unsigned y = 0; y < a->h; ++y)
    for (unsigned x = 0; x < a->w; ++x) {
      score.clipped += fieldSample(a, x, y, field) == kPianoLiveRange;
      score.clipped += fieldSample(b, x, y, field) == kPianoLiveRange;
    }
  for (unsigned patch = 0; patch < 5; ++patch) {
    const unsigned x0 = !patch ? (w - pw) / 2 : (patch - 1) % 2 ? w - pw : 0;
    const unsigned y0 = !patch ? (h - ph) / 2 : patch > 2 ? h - ph : 0;
    score.edge[patch] = edgeSlope(edge, field, x0, y0, pw, ph);
    double sum[4] = {0};
    for (unsigned y = 2 * y0; y < 2 * (y0 + ph); ++y)
      for (unsigned x = 2 * x0; x < 2 * (x0 + pw); ++x) {
        const int s = fieldSample(a, x, y, field), t = fieldSample(b, x, y, field);
        sum[(y & 1) * 2 + (x & 1)] += s + t;
        if (patch) diff2 += (s - t) * (s - t);
      }
    if (!patch) {
      for (unsigned i = 0; i < 4; ++i)
        if (!sum[i]) return 0;
      memcpy(centre, sum, sizeof sum);
      continue;
    }
    const double rgb[] = {sum[r] / centre[r], (sum[g1] + sum[g2]) / (centre[g1] + centre[g2]),
                          sum[blue] / centre[blue]};
    for (unsigned i = 0; i < 3; ++i) score.rgb[i] = fmax(score.rgb[i], 100 * fabs(rgb[i] - 1));
    score.green[0] = fmax(score.green[0], 100 * fabs(sum[g1] / centre[g1] - 1));
    score.green[1] = fmax(score.green[1], 100 * fabs(sum[g2] / centre[g2] - 1));
    const double luma = .2126 * rgb[0] + .7152 * rgb[1] + .0722 * rgb[2];
    score.luma = fmax(score.luma, 100 * fabs(luma - 1));
  }
  score.noise = sqrt(diff2 / (2. * 4 * 4 * pw * ph));
  *out = score;
  return 1;
}

static void printScore(const char *name, FlatScore s)
{
  printf("  %s worst %% Y %.3f RGB %.3f/%.3f/%.3f Gr/Gb %.3f/%.3f clip %u noise %.3f edge",
         name, s.luma, s.rgb[0], s.rgb[1], s.rgb[2], s.green[0], s.green[1], s.clipped, s.noise);
  for (unsigned i = 0; i < 5; ++i) printf(" %.4f", s.edge[i]);
  putchar('\n');
}

// Synthetic optics only. Independent shot patterns, a non-quadratic
// falloff, different site throughput and separate white points. Generate
// an edge chart independently of the featureless training/validation set.
static void radialScene(Fixture *f, int rear, unsigned warm, unsigned shot)
{
  const unsigned w = f->w / 2, pw = w / 8;
  unsigned seed = 1 + shot;
  for (unsigned y = 0; y < f->h; ++y)
    for (unsigned x = 0; x < f->w; ++x) {
      const double dx = 2. * x + 1 - f->w, dy = 2. * y + 1 - f->h;
      const double t = (dx * dx + dy * dy) / (f->w * f->w + f->h * f->h);
      const unsigned site = y % 2 * 2 + x % 2, ch = pianoBayerChannel(f->bayer, y, x);
      const double slope = .14 + .04 * site + .09 * rear + .025 * warm * (3 - site);
      const double falloff = pow(1 + slope * t, 2.2);
      double level = shot ? 410 : 570;
      if (shot >= 3) {
        const unsigned q = x / 2;
        const unsigned mid = q < pw ? pw / 2 : q >= w - pw ? w - pw + pw / 2 : (w - pw) / 2 + pw / 2;
        level = q < mid ? 115 : 470;
        if (shot == 4 && (q == mid || q + 1 == mid)) level = q == mid ? 355 : 230;
      }
      seed = 1664525u * seed + 1013904223u;
      const int noise = (int)(seed >> 29) - 4;
      const double signal = level * f->color.neutral[warm][ch] / falloff;
      setCode(f, x, y, kPianoLiveBlack + lround(signal) + noise);
    }
}

static void radialFlats(void)
{
  for (int rear = 0; rear <= 1; ++rear)
    for (unsigned warm = 0; warm <= 1; ++warm) {
      Fixture frames[4];
      for (unsigned i = 0; i < 4; ++i) {
        frames[i] = fixture(164, 128, 209, rear ? kPianoCameraGRBG : kPianoCameraBGGR, rear);
        radialScene(&frames[i], rear, warm, i);
      }
      Fixture *train = frames, *a = frames + 1, *b = frames + 2, *edge = frames + 3;
      PianoLiveCalibration cal = *a->cal;
      unsigned excluded;
      assert(fitRadial(train, &cal.radial, &excluded) && !excluded);
      FlatScore before, after;
      assert(scoreRadial(a, b, edge, NULL, &before));
      assert(scoreRadial(a, b, edge, &cal.radial, &after));
      printf("  Synthetic %s %s\n", rear ? "rear" : "front", warm ? "warm" : "daylight");
      printScore("before", before);
      printScore("after ", after);
      assert(before.luma > 10 && after.luma < 1 && !before.clipped && !after.clipped);
      for (unsigned i = 0; i < 3; ++i) assert(after.rgb[i] < 1 && after.rgb[i] < before.rgb[i]);
      assert(after.green[0] < 1 && after.green[1] < 1);
      assert(before.noise > 0 && after.noise > before.noise);
      for (unsigned i = 0; i < 5; ++i)
        assert(fabs(after.edge[i] - 1) < .02 && after.edge[i] > before.edge[i] - .1);

      // Also drive the real prepared frame with this fit, including AWB.
      a->cal = &cal;
      render(a, rear);
      assert(fabsf(a->color.warm - warm) < .02f);
      assert(cornerError(a) < 12);

      // Sensitivity controls: one new clip and a deliberately soft chart.
      // Neither should be confused with a change to the flat-field fit.
      setCode(a, 0, 0, 1022);
      radialScene(edge, rear, warm, 4);
      FlatScore soft;
      assert(scoreRadial(a, b, edge, &cal.radial, &soft) && soft.clipped == 1);
      for (unsigned i = 0; i < 5; ++i) assert(soft.edge[i] < after.edge[i] / 2);

      // Spatially uniform phase offsets (even unequal greens) must not
      // become white-balance or exposure corrections.
      for (unsigned y = 0; y < train->h; ++y)
        for (unsigned x = 0; x < train->w; ++x)
          setCode(train, x, y, 160 + 125 * (2 * (y % 2) + x % 2));
      PianoLiveRadial uniform;
      assert(fitRadial(train, &uniform, &excluded) && !excluded);
      for (unsigned i = 0; i < 4; ++i) {
        assert(fabsf(uniform.r2[i]) < 1e-6f);
        assert(fabsf(uniform.r4[i]) < 1e-6f);
      }
      memset(train->raw, 0xff, train->h * train->stride);
      assert(!fitRadial(train, &cal.radial, &excluded) && excluded == train->w * train->h);
      memset(train->raw, 0, train->h * train->stride);
      assert(!fitRadial(train, &cal.radial, &excluded));
      assert(!scoreRadial(train, train, edge, NULL, &before));
      for (unsigned i = 0; i < 4; ++i) dispose(&frames[i]);
    }
  puts("PASS 4 synthetic radial fits, held-out pairs and separate edge charts");
}
