// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// What a DSP session has to compute before the helper offers an engine: four fixed programs, each run on the DSP and by the
// plain executor on the same inputs. Between them they use every operation np_build emits, on the matrix unit and on the
// vector units, with sizes that are not multiples of the units' own 32 and 64, and with inputs that are partly or wholly zero.
#include <math.h>
#include <stdlib.h>

#include "anemake.h"
#include "anenpu.h"

static float g_weights[80000];
static size_t g_used;
// Weights are fixed numbers of ordinary size, no two passes with the same ones.
static float *fixed(size_t n, float size)
{
    static unsigned seed = 1;
    float *at = g_weights + g_used;
    if (g_used + n > sizeof g_weights / sizeof *g_weights) abort();
    g_used += n;
    for (size_t i = 0; i < n; i++) { seed = seed * 1103515245u + 12345u; at[i] = size * ((float)(seed >> 16 & 0x7fff) / 16384.f - 1.f); }
    return at;
}
static Unit *conv(AMGraph *m, Unit *a, int c, int k, int stride, int pad, int groups)
{
    Unit *x = am_unit(m, kConv, 0, c, (a->h + 2 * pad - k) / stride + 1, (a->w + 2 * pad - k) / stride + 1, 1, a);
    x->kh = x->kw = k; x->sy = x->sx = stride; x->pt = x->pb = x->pl = x->pr = pad; x->groups = groups;
    x->kernel = fixed((size_t)k * k * c * (a->c / groups), 1.2f / sqrtf((float)(k * k * (a->c / groups))));
    return x;
}
static Unit *scaled(AMGraph *m, Unit *a, float scale, float bias)
{
    Unit *x = am_unit(m, kGoc, 0, a->c, a->h, a->w, 1, a);
    x->scale = fixed((size_t)a->c, scale); x->bias = fixed((size_t)a->c, bias);
    return x;
}
static Unit *like(AMGraph *m, int kind, int sub, Unit *a) { return am_unit(m, kind, sub, a->c, a->h, a->w, 1, a); }
static Unit *both(AMGraph *m, int sub, Unit *a, Unit *b) { return am_unit(m, kElt, sub, a->c, a->h, a->w, 2, a, b); }

// The matrix unit: convolutions with their scale, bias and rectifier, a strided and a grouped one, and matrix products.
static void matrices(AMGraph *m)
{
    Unit *x = am_input(m, 24, 21, 37), *p = am_input(m, 45, 1, 70), *q = am_input(m, 70, 1, 33), *r = am_input(m, 19, 3, 40), *s = am_input(m, 40, 3, 35);
    Unit *a = like(m, kNeuron, kRelu, scaled(m, conv(m, x, 48, 3, 1, 1, 1), 1.5f, 0.5f));
    Unit *b = conv(m, a, 40, 1, 1, 0, 1), *c = conv(m, b, 32, 3, 2, 1, 1), *d = conv(m, a, 48, 5, 1, 2, 4);
    am_output(m, c); am_output(m, d);
    am_output(m, am_unit(m, kMatMul, 0, 45, 1, 33, 2, p, q));
    am_output(m, am_unit(m, kMatMul, 0, 19, 3, 35, 2, r, s));
}

// The vector units: element by element, broadcasts, the curves, a depthwise convolution.
static void vectors(AMGraph *m)
{
    Unit *x = am_input(m, 20, 17, 45), *y = am_input(m, 20, 17, 45), *line = am_input(m, 20, 1, 1);
    Unit *dw = scaled(m, conv(m, x, 20, 3, 1, 1, 20), 2.f, 0.25f), *g = scaled(m, y, 1.5f, 0.5f);
    Unit *sum = both(m, kAdd, dw, g), *most = both(m, kMax, sum, y), *least = both(m, kMin, most, x), *product = both(m, kMul, least, line);
    Unit *clamp = like(m, kNeuron, kClamp, product);
    clamp->lo = -0.75f; clamp->hi = 0.5f;
    Unit *sigmoid = like(m, kNeuron, kSigmoid, sum), *tanh = like(m, kNeuron, kTanh, both(m, kSub, sigmoid, clamp)), *root = like(m, kNeuron, kRsqrt, sigmoid);
    Unit *share = both(m, kDiv, tanh, root), *relu = like(m, kNeuron, kRelu, share);
    share->scale_s = 0.5f;
    Unit *rows = like(m, kNorm, 0, sum), *bump = like(m, kNeuron, kGelu, rows), *power = like(m, kNeuron, kExp, clamp), *other = like(m, kNeuron, kReplace, relu);
    rows->lo = 1e-5f; other->lo = 0; other->hi = 0.125f;
    am_output(m, bump); am_output(m, power); am_output(m, other);
    for (int axis = 0; axis < 3; axis++) { Unit *s = like(m, kSoftmax, 0, sum); s->axis = axis; am_output(m, s); }
    am_output(m, relu); am_output(m, clamp);
}

// Everything that moves or gathers elements.
static void shapes(AMGraph *m)
{
    Unit *x = am_input(m, 18, 22, 38);
    Unit *a = am_unit(m, kPool, kPoolMax, 18, 11, 19, 1, x), *b = am_unit(m, kPool, kAvg, 18, 22, 38, 1, x);
    a->kh = a->kw = a->sy = a->sx = 2;
    b->kh = b->kw = 3; b->pt = b->pb = b->pl = b->pr = 1;
    Unit *big = am_unit(m, kResize, kLinear, 18, 22, 38, 1, a), *near = am_unit(m, kResize, kNearest, 18, 22, 38, 1, a);
    big->fy = big->fx = near->fy = near->fx = 2;
    Unit *all = am_unit(m, kConcat, 0, 90, 22, 38, 5, x, b, big, near, x), *part = am_unit(m, kView, 0, 90, 22, 21, 1, all);
    part->axis = 2; part->off = 9;
    Unit *turned = am_unit(m, kTranspose, 0, 21, 90, 22, 1, part);
    turned->perm[0] = 2; turned->perm[1] = 0; turned->perm[2] = 1;
    Unit *flat = am_unit(m, kReshape, 0, 42, 45, 22, 1, turned), *framed = am_unit(m, kPad, kFill, 43, 48, 27, 1, flat), *mirror = am_unit(m, kPad, kReflect, 42, 47, 25, 1, flat);
    framed->cf = 1; framed->pt = 1; framed->pb = 2; framed->pl = 3; framed->pr = 2; framed->lo = 0.25f;
    mirror->pt = mirror->pb = 1; mirror->pl = 2; mirror->pr = 1;
    static const int axes[4] = {6, 1, 4, 7}, sub[4] = {kAvg, kPoolMax, kSum, kAvg};
    for (int i = 0; i < 4; i++) {
        Unit *r = am_unit(m, kReduce, sub[i], axes[i] & 1 ? 1 : 42, axes[i] & 2 ? 1 : 45, axes[i] & 4 ? 1 : 22, 1, flat);
        r->axes = axes[i];
        am_output(m, r);
    }
    am_output(m, framed); am_output(m, mirror);
}

// Zeros: a sum of nothing but zeros in the vector unit's own format came out as infinity on the tablet (dsp-skel/UPSTREAM),
// in every second row of a depthwise convolution without a bias, at some sizes only. Each size gets an input of zeros, one
// a rectifier has cut and one in patches; the last ones go on through the matrix unit's convolutions.
static void zeros(AMGraph *m)
{
    static const int size[5][2] = {{30, 30}, {30, 31}, {64, 64}, {15, 15}, {32, 32}};
    Unit *x[15], *last = NULL;
    for (int i = 0; i < 15; i++) x[i] = am_input(m, 36, size[i / 3][0], size[i / 3][1]);
    for (int i = 0; i < 15; i++) am_output(m, last = conv(m, x[i], 36, 3, 1, 1, 36));
    am_output(m, conv(m, conv(m, both(m, kMul, last, x[12]), 33, 3, 2, 1, 1), 20, 1, 1, 0, 1));
}

int np_probe(ANDevice *d, void (*log)(const char *line), char *err, size_t n)
{
    static const struct { const char *name; void (*make)(AMGraph *); } pass[] = {{"matrix unit", matrices}, {"vector units", vectors}, {"shapes", shapes}, {"zeros", zeros}};
    static AMGraph m;                            // large; one probe at a time
    for (int i = 0; i < 4; i++) {
        char why[200] = "", line[320];
        int no_memory = 0, result = -1;
        double worst = 0;
        memset(&m, 0, sizeof m);
        g_used = 0;
        pass[i].make(&m);
        ANPlan *p = np_build(d, am_done(&m), &no_memory, why, sizeof why);
        if (p) result = np_check(p, &m.g, pass[i].make == zeros ? kNPInTurn : kNPPatches, 0.02, 0.02, &worst, why, sizeof why);
        if (result) snprintf(err, n, "pass %d of 4 (%s): %s", i + 1, pass[i].name, why);
        else if (log) { snprintf(line, sizeof line, "pass %d of 4 (%s): %d operations, within %.2g of the CPU's results", i + 1, pass[i].name, np_operations(p), worst); log(line); }
        np_free(p);
        if (result) return -1;
    }
    return 0;
}
