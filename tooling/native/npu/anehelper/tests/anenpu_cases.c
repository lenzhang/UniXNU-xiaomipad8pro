// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// The translation for the DSP (anenpu.c) and the skeleton's own operators (../../dsp-skel, on the model of its units) against
// the plain executor, over many shapes of every unit kind.
// usage: anenpu_cases KIND FIRST COUNT     cases FIRST .. FIRST+COUNT-1 of KIND (the case number is the random seed)
//        anenpu_cases probe                the four programs of a session's start
//        anenpu_cases open                 only opens and closes a session
//        anenpu_cases entry DIR            the program of a store entry: how many operations, and the comparison
// Prints one line per case that is refused or wrong, then "KIND cases=N same=N refused=N wrong=N worst=X". Status 1: a wrong one.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#include "../anemake.h"
#include "../anenpu.h"

static unsigned g_seed;
static unsigned rnd(void) { g_seed = g_seed * 1664525u + 1013904223u; return g_seed >> 8; }
static int in(int lo, int hi) { return lo + (int)(rnd() % (unsigned)(hi - lo + 1)); }
static int one(int n) { return rnd() % (unsigned)n == 0; }
static int size(int most) { return one(4) ? in(1, 4) : one(3) ? 32 * in(1, most / 32 > 1 ? most / 32 : 1) : in(1, most); }
static float *g_mem[64];
static int g_n_mem;
static float *numbers(size_t n, float s)
{
    float *p = malloc(n * sizeof *p + 4);
    for (size_t i = 0; i < n; i++) p[i] = s * ((float)(rnd() & 0xffff) / 32768.f - 1.f);
    return g_mem[g_n_mem++] = p;
}
static Unit *like(AMGraph *m, int kind, int sub, Unit *a) { return am_unit(m, kind, sub, a->c, a->h, a->w, 1, a); }

static void maybe_scale_relu(AMGraph *m, Unit **x)
{
    if (!one(3)) {
        Unit *g = like(m, kGoc, 0, *x);
        if (!one(3)) g->scale = numbers((size_t)g->c, 2); else g->scale_s = 0.75f;
        if (!one(3)) g->bias = numbers((size_t)g->c, 1);
        *x = g;
    }
    if (!one(3)) *x = like(m, kNeuron, kRelu, *x);
}
static void do_conv(AMGraph *m, int groups_kind)      // 0: one group, 1: depthwise, 2: groups
{
    const int kh = one(2) ? 3 : one(2) ? 1 : in(1, 7), kw = one(3) ? in(1, 7) : kh, sy = one(3) ? 2 : one(9) ? 3 : 1, sx = one(9) ? 3 - (sy == 1) : sy;
    const int dy = groups_kind == 0 && one(6) ? 2 : 1, dx = one(9) ? 2 : dy, ek = (kh - 1) * dy + 1, el = (kw - 1) * dx + 1;
    int g = 1, cin, c;
    if (groups_kind == 0) { cin = size(96); c = size(96); }
    else if (groups_kind == 1) { g = cin = c = size(96); }
    else { g = in(2, 8); cin = g * in(1, 16); c = g * in(1, 16); }
    Unit *x = am_input(m, cin, ek + in(0, 40), el + in(0, 90));
    int pt = in(0, ek / 2), pb = one(3) ? in(0, ek / 2) : pt, pl = one(3) ? in(0, el / 2) : pt <= el / 2 ? pt : 0, pr = one(3) ? in(0, el / 2) : pl;
    Unit *y = am_unit(m, kConv, 0, c, (x->h + pt + pb - ek) / sy + 1, (x->w + pl + pr - el) / sx + 1, 1, x);
    y->kh = kh; y->kw = kw; y->sy = sy; y->sx = sx; y->dy = dy; y->dx = dx; y->pt = pt; y->pb = pb; y->pl = pl; y->pr = pr; y->groups = g;
    y->kernel = numbers((size_t)kh * kw * c * (cin / g), 1.5f / sqrtf((float)(kh * kw * (cin / g))));
    if (one(4)) am_output(m, y);                       // then nothing is computed together with it
    maybe_scale_relu(m, &y);
    am_output(m, y);
}
static void do_pool(AMGraph *m)
{
    const int kh = one(2) ? 2 : in(1, 5), kw = one(3) ? in(1, 5) : kh, sy = one(2) ? kh : in(1, 3), sx = one(3) ? in(1, 3) : sy;
    Unit *x = am_input(m, size(70), kh + in(0, 40), kw + in(0, 80));
    const int pt = one(2) ? 0 : in(0, kh - 1), pl = one(2) ? 0 : in(0, kw - 1), pb = one(3) ? in(0, kh - 1) : pt, pr = one(3) ? in(0, kw - 1) : pl;
    Unit *y = am_unit(m, kPool, one(2) ? kPoolMax : kAvg, x->c, (x->h + pt + pb - kh) / sy + 1, (x->w + pl + pr - kw) / sx + 1, 1, x);
    y->kh = kh; y->kw = kw; y->sy = sy; y->sx = sx; y->pt = pt; y->pb = pb; y->pl = pl; y->pr = pr; y->exclude_pad = one(2);
    am_output(m, y);
}
static void do_elt(AMGraph *m)
{
    const int c = size(70), h = size(40), w = size(130), swap = one(2), both = one(6);
    int d[3] = {c, h, w}, e[3] = {c, h, w};
    if (!one(3)) for (int k = 0; k < 3; k++) { if (one(2)) d[k] = 1; else if (both && one(2)) e[k] = 1; }
    Unit *x = am_input(m, e[0], e[1], e[2]), *y;
    if (one(3)) {
        float *data = numbers((size_t)d[0] * d[1] * d[2], 2);
        y = am_constant(m, d[0], d[1], d[2], data);
    } else y = am_input(m, d[0], d[1], d[2]);
    const int sub = in(kAdd, kDiv);
    if (sub == kDiv) {                                  // not by numbers near zero
        Unit *plus = like(m, kGoc, 0, swap ? x : y);
        plus->bias_s = 3;
        *(swap ? &x : &y) = plus;
    }
    Unit *z = am_unit(m, kElt, sub, d[0] > e[0] ? d[0] : e[0], d[1] > e[1] ? d[1] : e[1], d[2] > e[2] ? d[2] : e[2], 2, swap ? y : x, swap ? x : y);
    if (one(4)) z->scale_s = 0.375f;
    am_output(m, z);
}
static void do_neuron(AMGraph *m)
{
    Unit *x = am_input(m, size(40), size(40), size(130)), *g = like(m, kGoc, 0, x);
    g->scale_s = (float)in(1, 9);
    const int sub = in(kRelu, kReplace);
    if (sub == kRsqrt) g->bias_s = g->scale_s + 0.5f;   // near zero float16's own rounding is most of the result
    Unit *y = like(m, kNeuron, sub, g);
    if (sub == kReplace && one(2)) g->bias_s = 1;       // the inputs' zeros are then another number
    y->lo = sub == kReplace ? g->bias_s * g->scale_s : one(2) ? 0.f : -1.5f; y->hi = one(2) ? 6.f : 0.5f;
    am_output(m, y);
}
static void do_goc(AMGraph *m)
{
    Unit *x = am_input(m, size(70), size(40), size(130)), *y = like(m, kGoc, 0, x);
    if (one(2)) y->scale = numbers((size_t)y->c, 3); if (one(2)) y->bias = numbers((size_t)y->c, 3);
    if (one(3)) y->scale_s = -1.25f; if (one(3)) y->bias_s = 0.5f;
    am_output(m, y);
}
static void do_norm(AMGraph *m)
{
    Unit *x = am_input(m, size(70), size(40), in(2, 200)), *g = like(m, kGoc, 0, x);
    g->scale_s = (float)in(1, 30); g->bias_s = one(2) ? 0.f : 0.25f;
    Unit *y = like(m, kNorm, 0, g);
    y->lo = one(2) ? 1e-5f : 1e-3f;
    am_output(m, y);
}
static void do_reduce(AMGraph *m)
{
    Unit *x = am_input(m, size(70), size(40), size(130));
    const int axes = in(1, 7);
    Unit *y = am_unit(m, kReduce, in(kAvg, kPoolMax), axes & 1 ? 1 : x->c, axes & 2 ? 1 : x->h, axes & 4 ? 1 : x->w, 1, x);
    y->axes = axes;
    am_output(m, y);
}
static void do_view(AMGraph *m)
{
    Unit *x = am_input(m, size(70), size(40), size(130));
    int d[3] = {x->c, x->h, x->w};
    const int axis = in(0, 2), n = d[axis], off = in(0, n - 1);
    d[axis] = in(1, n - off);
    Unit *y = am_unit(m, kView, 0, d[0], d[1], d[2], 1, x);
    y->axis = axis; y->off = off;
    am_output(m, y);
}
static void do_concat(AMGraph *m)
{
    const int axis = in(0, 2), n = in(1, 11);
    int d[3] = {size(40), size(40), size(100)}, sum = 0;
    Unit *x[12];
    for (int i = 0; i < n; i++) { d[axis] = size(33); sum += d[axis]; x[i] = am_input(m, d[0], d[1], d[2]); }
    d[axis] = sum;
    Unit *y = am_unit(m, kConcat, 0, d[0], d[1], d[2], 0);
    for (int i = 0; i < n; i++) y->in[i] = am_id(m, x[i]);
    y->n_in = n; y->axis = axis;
    am_output(m, y);
}
static void do_resize(AMGraph *m)
{
    Unit *x = am_input(m, size(40), size(40), size(70));
    const int up = one(2), fh = in(1, 4), fw = one(2) ? fh : in(1, 4), h = up ? x->h * fh : in(1, 90), w = up ? x->w * fw : in(1, 150);
    Unit *y = am_unit(m, kResize, one(3) ? kNearest : kLinear, x->c, h, w, 1, x);
    y->grid = one(3) ? kAlignCorners : kHalfPixel; y->fy = (double)h / x->h; y->fx = (double)w / x->w;
    am_output(m, y);
}
static void do_pad(AMGraph *m)
{
    Unit *x = am_input(m, in(3, 40), in(3, 40), in(3, 130));
    const int mode = in(kFill, kReflect), cf = one(2) ? 0 : in(0, 2), cb = one(2) ? 0 : in(0, 2), pt = in(0, 2), pb = in(0, 2), pl = in(0, 2), pr = in(0, 2);
    Unit *y = am_unit(m, kPad, mode, x->c + cf + cb, x->h + pt + pb, x->w + pl + pr, 1, x);
    y->cf = cf; y->cb = cb; y->pt = pt; y->pb = pb; y->pl = pl; y->pr = pr; y->lo = one(2) ? 0.f : 1.5f;
    am_output(m, y);
}
static void do_transpose(AMGraph *m)
{
    static const int perm[6][3] = {{0, 1, 2}, {0, 2, 1}, {1, 0, 2}, {1, 2, 0}, {2, 0, 1}, {2, 1, 0}};
    Unit *x = am_input(m, size(70), size(40), size(130));
    const int d[3] = {x->c, x->h, x->w}, *p = perm[in(0, 5)];
    Unit *y = am_unit(m, kTranspose, 0, d[p[0]], d[p[1]], d[p[2]], 1, x);
    memcpy(y->perm, p, sizeof y->perm);
    am_output(m, y);
}
static void do_matmul(AMGraph *m)
{
    const int h = one(2) ? 1 : in(2, 9), k = size(130);
    Unit *x = am_input(m, size(130), h, k), *y = am_input(m, k, h, size(130));
    am_output(m, am_unit(m, kMatMul, 0, x->c, h, y->w, 2, x, y));
}
static void do_softmax(AMGraph *m)
{
    Unit *x = am_input(m, size(130), size(40), size(130)), *g = like(m, kGoc, 0, x);
    g->scale_s = (float)in(1, 12);
    Unit *y = like(m, kSoftmax, 0, g);
    y->axis = in(0, 2);
    am_output(m, y);
}
// Several units in a row, values with several readers and as several outputs: the places of the intermediate tensors.
static void do_network(AMGraph *m)
{
    Unit *x = am_input(m, 32, 24, 48), *kept[3] = {x, x, x};
    for (int i = 0; i < 9; i++) {
        Unit *y;
        if (one(3)) y = am_unit(m, kElt, in(kAdd, kMin), 32, 24, 48, 2, x, kept[in(0, 2)]);
        else if (one(3)) { y = am_unit(m, kConcat, 0, 64, 24, 48, 2, x, kept[in(0, 2)]); y = am_unit(m, kView, 0, 32, 24, 48, 1, y); y->off = in(0, 32); }
        else {
            y = like(m, kConv, 0, x);
            y->cin = 32; y->kh = y->kw = one(2) ? 3 : 1; y->pt = y->pb = y->pl = y->pr = y->kh / 2;
            y->kernel = numbers((size_t)y->kh * y->kw * 32 * 32, 1.f / sqrtf((float)(y->kh * y->kw * 32)));
            maybe_scale_relu(m, &y);
        }
        kept[in(0, 2)] = x; x = y;
        if (one(4)) am_output(m, x);
    }
    am_output(m, x); am_output(m, x);
    if (one(2)) am_output(m, &m->v[0]);                 // an input that is an output
}
// Over the sizes at which one pass of the matrix unit ends: 512 columns, 512 output channels, 2048 inputs, the 3.75 MiB.
static void do_large(AMGraph *m)
{
    const int k = one(2) ? 1 : 3, wide = one(2), cin = wide ? in(1, 90) : in(200, 1100), c = wide ? in(1, 90) : in(200, 1300), s = one(3) ? 2 : 1;
    Unit *x = am_input(m, cin, wide ? in(k, 24) : in(k, 9), wide ? in(400, 1500) : in(k, 14));
    if (one(4)) {
        Unit *b = am_input(m, 1100, 1, 700), *a = am_input(m, in(1, 600), 1, 1100);
        am_output(m, am_unit(m, kMatMul, 0, a->c, 1, 700, 2, a, b));
    }
    const int p = one(2) ? k / 2 : 0;
    Unit *y = am_unit(m, kConv, 0, c, (x->h + 2 * p - k) / s + 1, (x->w + 2 * p - k) / s + 1, 1, x);
    y->kh = y->kw = k; y->sy = y->sx = s; y->pt = y->pb = y->pl = y->pr = p;
    y->kernel = numbers((size_t)k * k * c * cin, 1.5f / sqrtf((float)(k * k * cin)));
    maybe_scale_relu(m, &y);
    am_output(m, y);
}
static void conv1(AMGraph *m) { do_conv(m, 0); }
static void convd(AMGraph *m) { do_conv(m, 1); }
// The sizes at which a depthwise 3 x 3 convolution was wrong on the tablet, where a window is all zeros, and those around.
static void do_window(AMGraph *m)
{
    static const int side[] = {15, 16, 30, 31, 32, 33, 48, 63, 64, 65};
    const int c = size(96), h = side[in(0, 9)], w = one(2) ? h : side[in(0, 9)], p = !one(5), s = one(5) ? 2 : 1;
    Unit *x[3];
    for (int i = 0; i < 3; i++) x[i] = am_input(m, c, h, w);
    for (int i = 0; i < 3; i++) {
        Unit *y = am_unit(m, kConv, 0, c, (h + 2 * p - 3) / s + 1, (w + 2 * p - 3) / s + 1, 1, x[i]);
        y->kh = y->kw = 3; y->sy = y->sx = s; y->pt = y->pb = y->pl = y->pr = p; y->groups = c;
        y->kernel = numbers((size_t)9 * c, 0.5f);
        if (one(4)) maybe_scale_relu(m, &y);
        am_output(m, y);
    }
}
static void convg(AMGraph *m) { do_conv(m, 2); }

static const struct { const char *name; void (*make)(AMGraph *); } g_kind[] = {
    {"conv", conv1}, {"depthwise", convd}, {"groups", convg}, {"window", do_window}, {"pool", do_pool}, {"elementwise", do_elt}, {"neuron", do_neuron}, {"goc", do_goc}, {"norm", do_norm}, {"reduce", do_reduce},
    {"view", do_view}, {"concat", do_concat}, {"resize", do_resize}, {"pad", do_pad}, {"transpose", do_transpose}, {"matmul", do_matmul}, {"softmax", do_softmax}, {"network", do_network}, {"large", do_large}};
enum { kKinds = sizeof g_kind / sizeof *g_kind };

static void say(const char *line) { puts(line); }

int main(int argc, char **argv)
{
    static AMGraph m;
    char err[300] = "";
    ANDevice *d = np_open(err, sizeof err);
    if (!d) { printf("open: %s\n", err); return 1; }
    printf("open: %s\n", np_about(d));
    if (argc == 2) {
        const int bad = !strcmp(argv[1], "probe") && np_probe(d, say, err, sizeof err);
        if (bad) printf("probe: %s\n", err);
        np_close(d);
        return bad;
    }
    if (argc == 3 && !strcmp(argv[1], "entry")) {
        double worst = 0;
        int no_memory = 0, bad = 1;
        AGGraph *g = ag_load(argv[2], err, sizeof err);
        ANPlan *p = g ? np_build(d, g, &no_memory, err, sizeof err) : NULL;
        if (p) bad = np_check(p, g, kNPPatches, 0.004, 0.004, &worst, err, sizeof err);
        printf("entry: %s, %d operations, worst=%.2g\n", bad ? err : "same", p ? np_operations(p) : 0, worst);
        np_free(p); ag_free(g); np_close(d);
        return bad;
    }
    int k = 0, same = 0, refused = 0, wrong = 0;
    double most = 0;
    while (argc == 4 && k < kKinds && strcmp(argv[1], g_kind[k].name)) k++;
    if (argc != 4 || k == kKinds) { fprintf(stderr, "usage: anenpu_cases KIND FIRST COUNT | probe | open | entry DIR\n"); return 2; }
    const int first = atoi(argv[2]), count = atoi(argv[3]);
    for (int i = first; i < first + count; i++) {
        double worst = 0;
        int no_memory = 0, result = 1;
        g_seed = (unsigned)i * 2654435761u + 12345u;
        for (int j = 0; j < 4; j++) rnd();
        memset(&m, 0, sizeof m);
        g_kind[k].make(&m);
        ANPlan *p = np_build(d, am_done(&m), &no_memory, err, sizeof err);
        // What is wrong must show: the tolerance here is a third of the helper's. (Not less: inputs with holes and a rectifier
        // can leave one small element of an output, and what a sum in float16 rounds away is then 0.9 % of its size.)
        if (p) result = np_check(p, &m.g, i & 1 ? kNPInTurn : kNPPatches, 0.01, 0.01, &worst, err, sizeof err);
        const int is_wrong = p && (worst > 0.01 || strstr(err, "not a number"));
        if (result) {
            printf("%s %d %s: %s |", argv[1], i, is_wrong ? "WRONG" : "refused", err);
            for (int j = 0; j < m.g.n_in + m.g.n_const + m.g.n_units; j++) {
                const Unit *x = &m.v[j];
                printf(" %s=%d.%d[%d %d %d]", x->name, x->kind, x->sub, x->c, x->h, x->w);
                if (x->kind == kConv || x->kind == kPool) printf("k%dx%d s%dx%d d%dx%d p%d,%d,%d,%d g%d", x->kh, x->kw, x->sy, x->sx, x->dy, x->dx, x->pt, x->pb, x->pl, x->pr, x->groups);
            }
            puts("");
        }
        if (!result) same++; else if (is_wrong) wrong++; else refused++;
        if (worst > most) most = worst;
        np_free(p);
        while (g_n_mem) free(g_mem[--g_n_mem]);
        err[0] = 0;
    }
    printf("%s cases=%d same=%d refused=%d wrong=%d worst=%.2g\n", argv[1], count, same, refused, wrong, most);
    np_close(d);
    return wrong != 0;
}
