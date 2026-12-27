// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "anegraph_cpu.h"

#include <Accelerate/Accelerate.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "anegraph_internal.h"

static int fail(char *err, size_t n, const char *fmt, ...)
{
    if (err && n) { va_list ap; va_start(ap, fmt); vsnprintf(err, n, fmt, ap); va_end(ap); }
    return -1;
}

static void round16(float *v, size_t n) { for (size_t i = 0; i < n; i++) v[i] = (float)(_Float16)v[i]; }

static int conv(const Unit *x, const Unit *a, const float *in, float *out)
{
    const int cg = x->cin / x->groups, og = x->c / x->groups, N = x->h * x->w;
    const int direct = x->sy == 1 && x->sx == 1 && !x->pt && !x->pb && !x->pl && !x->pr;
    float *tap = (x->kh == 1 && x->kw == 1 && direct) ? NULL : malloc((size_t)x->cin * N * sizeof(float));
    if (!(x->kh == 1 && x->kw == 1 && direct) && !tap) return -1;
    memset(out, 0, (size_t)x->c * N * sizeof(float));
    for (int r = 0; r < x->kh; r++) for (int s = 0; s < x->kw; s++) {
        const float *src = in;
        if (tap) {
            for (int c = 0; c < x->cin; c++) for (int oy = 0; oy < x->h; oy++) {
                const int iy = oy * x->sy + r * x->dy - x->pt;
                float *dst = tap + ((size_t)c * x->h + oy) * x->w;
                if (iy < 0 || iy >= a->h) { memset(dst, 0, (size_t)x->w * sizeof(float)); continue; }
                const float *row = in + ((size_t)c * a->h + iy) * a->w;
                for (int ox = 0; ox < x->w; ox++) { const int ix = ox * x->sx + s * x->dx - x->pl; dst[ox] = (ix < 0 || ix >= a->w) ? 0.f : row[ix]; }
            }
            src = tap;
        }
        const float *k = x->kernel + (size_t)(r * x->kw + s) * x->c * cg;
        if (x->groups == 1) {
            cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasNoTrans, x->c, N, x->cin, 1.f, k, x->cin, src, N, 1.f, out, N);
        } else if (cg == 1 && og == 1) {
            for (int c = 0; c < x->c; c++) cblas_saxpy(N, k[c], src + (size_t)c * N, 1, out + (size_t)c * N, 1);
        } else {
            for (int gi = 0; gi < x->groups; gi++)
                cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasNoTrans, og, N, cg, 1.f, k + (size_t)gi * og * cg, cg,
                            src + (size_t)gi * cg * N, N, 1.f, out + (size_t)gi * og * N, N);
        }
    }
    free(tap);
    return 0;
}

static void pool(const Unit *x, const Unit *a, const float *in, float *out)
{
    for (int c = 0; c < x->c; c++) for (int oy = 0; oy < x->h; oy++) for (int ox = 0; ox < x->w; ox++) {
        double acc = x->sub == kPoolMax ? -INFINITY : 0.0;
        int cnt = 0;
        for (int r = 0; r < x->kh; r++) {
            const int iy = oy * x->sy + r - x->pt;
            if (iy < 0 || iy >= a->h) continue;
            const float *row = in + ((size_t)c * a->h + iy) * a->w;
            for (int s = 0; s < x->kw; s++) {
                const int ix = ox * x->sx + s - x->pl;
                if (ix < 0 || ix >= a->w) continue;
                if (x->sub == kPoolMax) { if (row[ix] > acc) acc = row[ix]; } else acc += row[ix];
                cnt++;
            }
        }
        // a max window always holds a real element (the geometry check), so -inf never leaves
        out[((size_t)c * x->h + oy) * x->w + ox] =
            (float)(x->sub == kPoolMax ? acc : acc / (double)(x->exclude_pad ? (cnt ? cnt : 1) : x->kh * x->kw));
    }
}

// Linear resampling, clamped to the edge. Where output sample i of n_out sits on n_in input samples: aligned pixel
// centres (i + 0.5) / factor - 0.5; both ends aligned i * (n_in - 1) / (n_out - 1); first samples aligned i / factor.
static double grid_at(int grid, int i, double f, int n_in, int n_out)
{
    return grid == kAlignCorners ? (n_out > 1 ? (double)i * (n_in - 1) / (n_out - 1) : 0) : grid == kAsymmetric ? i / f : (i + 0.5) / f - 0.5;
}

static int resize(const Unit *x, const Unit *a, const float *in, float *out)
{
    if (x->sub == kNearest) {       // the sample under the output pixel's centre
        for (int c = 0; c < x->c; c++) for (int i = 0; i < x->h; i++) {
            int yi = (int)floor((i + 0.5) / x->fy);
            yi = yi < 0 ? 0 : yi > a->h - 1 ? a->h - 1 : yi;
            const float *row = in + ((size_t)c * a->h + yi) * a->w;
            float *q = out + ((size_t)c * x->h + i) * x->w;
            for (int j = 0; j < x->w; j++) {
                int xi = (int)floor((j + 0.5) / x->fx);
                q[j] = row[xi < 0 ? 0 : xi > a->w - 1 ? a->w - 1 : xi];
            }
        }
        return 0;
    }
    int *i0 = malloc((size_t)(x->h + x->w) * 2 * sizeof(int));
    float *wt = malloc((size_t)(x->h + x->w) * sizeof(float));
    float *rows = malloc((size_t)x->h * a->w * sizeof(float));
    if (!i0 || !wt || !rows) { free(i0); free(wt); free(rows); return -1; }
    int *y0 = i0, *y1 = i0 + x->h, *x0 = i0 + 2 * x->h, *x1 = x0 + x->w;
    float *wy = wt, *wx = wt + x->h;
    for (int pass = 0; pass < 2; pass++) {
        const int n_out = pass ? x->w : x->h, n_in = pass ? a->w : a->h;
        const double f = pass ? x->fx : x->fy;
        for (int i = 0; i < n_out; i++) {
            double src = grid_at(x->grid, i, f, n_in, n_out);
            if (src < 0) src = 0;
            if (src > n_in - 1) src = n_in - 1;
            const int lo = (int)floor(src);
            (pass ? x0 : y0)[i] = lo; (pass ? x1 : y1)[i] = lo + 1 < n_in ? lo + 1 : n_in - 1; (pass ? wx : wy)[i] = (float)(src - lo);
        }
    }
    for (int c = 0; c < x->c; c++) {
        const float *p = in + (size_t)c * a->h * a->w;
        for (int oy = 0; oy < x->h; oy++) {
            const float *r0 = p + (size_t)y0[oy] * a->w, *r1 = p + (size_t)y1[oy] * a->w;
            float *d = rows + (size_t)oy * a->w;
            for (int j = 0; j < a->w; j++) d[j] = r0[j] * (1.f - wy[oy]) + r1[j] * wy[oy];
        }
        float *q = out + (size_t)c * x->h * x->w;
        for (int oy = 0; oy < x->h; oy++) {
            const float *d = rows + (size_t)oy * a->w;
            for (int ox = 0; ox < x->w; ox++) q[(size_t)oy * x->w + ox] = d[x0[ox]] * (1.f - wx[ox]) + d[x1[ox]] * wx[ox];
        }
    }
    free(i0); free(wt); free(rows);
    return 0;
}

// Fill around the input; the edge modes read the nearest or the mirrored input element.
static int pad_index(int i, int n, int mode)
{
    if (i >= 0 && i < n) return i;
    if (mode == kFill) return -1;
    if (mode == kReplicate) return i < 0 ? 0 : n - 1;
    return i < 0 ? -i : 2 * (n - 1) - i;            // the loader keeps the amount below n
}

static void pad(const Unit *x, const Unit *a, const float *in, float *out)
{
    for (int c = 0; c < x->c; c++) for (int i = 0; i < x->h; i++) {
        const int ic = pad_index(c - x->cf, a->c, x->sub), iy = pad_index(i - x->pt, a->h, x->sub);
        float *q = out + ((size_t)c * x->h + i) * x->w;
        if (ic < 0 || iy < 0) { for (int j = 0; j < x->w; j++) q[j] = x->lo; continue; }
        const float *p = in + ((size_t)ic * a->h + iy) * a->w;
        for (int j = 0; j < x->w; j++) { const int ix = pad_index(j - x->pl, a->w, x->sub); q[j] = ix < 0 ? x->lo : p[ix]; }
    }
}

static void sample(const Unit *x, const Unit *a, const float *in, const float *at, float *out)
{
    for (int i = 0; i < x->h; i++) for (int j = 0; j < x->w; j++) {
        const float *xy = at + ((size_t)i * x->w + j) * 2;
        const double px = (xy[0] + 1.0) * 0.5 * (a->w - 1), py = (xy[1] + 1.0) * 0.5 * (a->h - 1);
        // positions far outside (and NaN) read only the fill value; the test also keeps the conversion to int defined
        const int inside = px > -1 && px < a->w && py > -1 && py < a->h;
        const int x0 = inside ? (int)floor(px) : 0, y0 = inside ? (int)floor(py) : 0;
        const double wx = px - x0, wy = py - y0;
        for (int c = 0; c < x->c; c++) {
            const float *p = in + (size_t)c * a->h * a->w;
            double v = x->lo;
            if (inside) {
                v = 0;
                for (int k = 0; k < 4; k++) {
                    const int xx = x0 + (k & 1), yy = y0 + (k >> 1);
                    const double w = ((k & 1) ? wx : 1 - wx) * ((k >> 1) ? wy : 1 - wy);
                    v += w * (xx < 0 || yy < 0 || xx >= a->w || yy >= a->h ? x->lo : p[(size_t)yy * a->w + xx]);
                }
            }
            out[((size_t)c * x->h + i) * x->w + j] = (float)v;
        }
    }
}

static int reduce(const Unit *x, const Unit *a, const float *in, float *out)
{
    const size_t no = (size_t)x->c * x->h * x->w;
    if (x->sub == kPoolMax) {
        for (size_t i = 0; i < no; i++) out[i] = -INFINITY;
        for (int c = 0; c < a->c; c++) for (int i = 0; i < a->h; i++) {
            const float *row = in + ((size_t)c * a->h + i) * a->w;
            float *q = out + ((size_t)((x->axes & 1) ? 0 : c) * x->h + ((x->axes & 2) ? 0 : i)) * x->w;
            for (int j = 0; j < a->w; j++) { float *o = q + ((x->axes & 4) ? 0 : j); if (row[j] > *o) *o = row[j]; }
        }
        return 0;
    }
    double *acc = calloc(no, sizeof(double));
    if (!acc) return -1;
    for (int c = 0; c < a->c; c++) for (int i = 0; i < a->h; i++) {
        const float *row = in + ((size_t)c * a->h + i) * a->w;
        const size_t base = ((size_t)((x->axes & 1) ? 0 : c) * x->h + ((x->axes & 2) ? 0 : i)) * x->w;
        if (x->axes & 4) { double s = 0; for (int j = 0; j < a->w; j++) s += row[j]; acc[base] += s; }
        else for (int j = 0; j < a->w; j++) acc[base + j] += row[j];
    }
    const double div = x->sub == kAvg ? (double)((x->axes & 1) ? a->c : 1) * ((x->axes & 2) ? a->h : 1) * ((x->axes & 4) ? a->w : 1) : 1.0;
    for (size_t i = 0; i < no; i++) out[i] = (float)(acc[i] / div);
    free(acc);
    return 0;
}

int ag_run(AGGraph *g, const float *const *inputs, float *const *outputs, int fp16, char *err, size_t n)
{
    const int first = g->n_in + g->n_const, total = first + g->n_units;
    float **val = calloc((size_t)total, sizeof(float *));
    int rc = val ? 0 : fail(err, n, "out of memory");
    for (int i = g->n_in; !rc && i < first; i++) val[i] = g->v[i].data;
    for (int i = 0; !rc && i < total; i++) {
        Unit *x = &g->v[i];
        if (x->kind == -2) continue;
        const size_t elems = (size_t)x->c * x->h * x->w;
        float *y = val[i] = malloc(elems * sizeof(float));
        if (!y) { rc = fail(err, n, "out of memory"); break; }
        if (x->kind == -1) {
            memcpy(y, inputs[i], elems * sizeof(float));
        } else {
            const Unit *a = &g->v[x->in[0]];
            const float *pa = val[x->in[0]];
            const size_t hw = (size_t)x->h * x->w;
            switch (x->kind) {
            case kConv: if (conv(x, a, pa, y)) rc = fail(err, n, "out of memory"); break;
            case kGoc:
                for (int c = 0; c < x->c; c++) {
                    const float b = (x->bias ? x->bias[c] : 0.f) + x->bias_s, s = (x->scale ? x->scale[c] : 1.f) * x->scale_s;
                    const float *p = pa + c * hw; float *q = y + c * hw;
                    for (size_t j = 0; j < hw; j++) q[j] = (p[j] + b) * s;
                }
                break;
            case kElt: {
                const Unit *b = &g->v[x->in[1]];
                const float *pb = val[x->in[1]];
                for (int c = 0; c < x->c; c++) for (int i2 = 0; i2 < x->h; i2++) {
                    const float *ra = pa + ((size_t)(a->c == 1 ? 0 : c) * a->h + (a->h == 1 ? 0 : i2)) * a->w;
                    const float *rb = pb + ((size_t)(b->c == 1 ? 0 : c) * b->h + (b->h == 1 ? 0 : i2)) * b->w;
                    float *q = y + ((size_t)c * x->h + i2) * x->w;
                    const int sa = a->w == 1 ? 0 : 1, sb = b->w == 1 ? 0 : 1;
                    switch (x->sub) {
                    case kAdd: for (int j = 0; j < x->w; j++) q[j] = ra[j * sa] + rb[j * sb]; break;
                    case kMul: for (int j = 0; j < x->w; j++) q[j] = ra[j * sa] * rb[j * sb]; break;
                    case kSub: for (int j = 0; j < x->w; j++) q[j] = ra[j * sa] - rb[j * sb]; break;
                    case kDiv: for (int j = 0; j < x->w; j++) q[j] = ra[j * sa] / rb[j * sb]; break;
                    case kMax: for (int j = 0; j < x->w; j++) q[j] = ra[j * sa] > rb[j * sb] ? ra[j * sa] : rb[j * sb]; break;
                    default:   for (int j = 0; j < x->w; j++) q[j] = ra[j * sa] < rb[j * sb] ? ra[j * sa] : rb[j * sb]; break;
                    }
                }
                if (x->scale_s != 1.f) for (size_t j = 0; j < elems; j++) y[j] *= x->scale_s;
                break; }
            case kNeuron: {
                const int m = (int)elems;
                switch (x->sub) {
                case kRelu: for (size_t j = 0; j < elems; j++) y[j] = pa[j] > 0.f ? pa[j] : 0.f; break;
                case kClamp: for (size_t j = 0; j < elems; j++) y[j] = pa[j] < x->lo ? x->lo : pa[j] > x->hi ? x->hi : pa[j]; break;
                case kSigmoid:
                    for (size_t j = 0; j < elems; j++) y[j] = -pa[j];
                    vvexpf(y, y, &m);
                    for (size_t j = 0; j < elems; j++) y[j] = 1.f / (1.f + y[j]);
                    break;
                case kRsqrt: vvrsqrtf(y, pa, &m); break;
                case kExp: vvexpf(y, pa, &m); break;
                case kGelu:
                    for (size_t j = 0; j < elems; j++) y[j] = 0.7978845608f * (pa[j] + 0.044715f * pa[j] * pa[j] * pa[j]);
                    vvtanhf(y, y, &m);
                    for (size_t j = 0; j < elems; j++) y[j] = 0.5f * pa[j] * (1.f + y[j]);
                    break;
                case kReplace: for (size_t j = 0; j < elems; j++) y[j] = pa[j] == x->lo ? x->hi : pa[j]; break;
                default: vvtanhf(y, pa, &m); break;
                }
                break; }
            case kNorm:
                for (size_t r = 0; r < elems; r += (size_t)x->w) {
                    double mean = 0, var = 0;
                    for (int j = 0; j < x->w; j++) mean += pa[r + (size_t)j];
                    mean /= x->w;
                    for (int j = 0; j < x->w; j++) var += (pa[r + (size_t)j] - mean) * (pa[r + (size_t)j] - mean);
                    const double by = 1 / sqrt(var / x->w + x->lo);
                    for (int j = 0; j < x->w; j++) y[r + (size_t)j] = (float)((pa[r + (size_t)j] - mean) * by);
                }
                break;
            case kReduce: if (reduce(x, a, pa, y)) rc = fail(err, n, "out of memory"); break;
            case kView:
                for (int c = 0; c < x->c; c++) for (int i2 = 0; i2 < x->h; i2++)
                    memcpy(y + ((size_t)c * x->h + i2) * x->w,
                           pa + ((size_t)(c + (x->axis == 0 ? x->off : 0)) * a->h + i2 + (x->axis == 1 ? x->off : 0)) * a->w + (x->axis == 2 ? x->off : 0),
                           (size_t)x->w * sizeof(float));
                break;
            case kConcat: {
                int at = 0;
                for (int k = 0; k < x->n_in; k++) {
                    const Unit *t = &g->v[x->in[k]];
                    const float *pt = val[x->in[k]];
                    for (int c = 0; c < t->c; c++) for (int i2 = 0; i2 < t->h; i2++)
                        memcpy(y + ((size_t)(c + (x->axis == 0 ? at : 0)) * x->h + i2 + (x->axis == 1 ? at : 0)) * x->w + (x->axis == 2 ? at : 0),
                               pt + ((size_t)c * t->h + i2) * t->w, (size_t)t->w * sizeof(float));
                    at += x->axis == 0 ? t->c : x->axis == 1 ? t->h : t->w;
                }
                break; }
            case kPool: pool(x, a, pa, y); break;
            case kResize: if (resize(x, a, pa, y)) rc = fail(err, n, "out of memory"); break;
            case kPad: pad(x, a, pa, y); break;
            case kSample: sample(x, a, pa, val[x->in[1]], y); break;
            case kReshape: memcpy(y, pa, elems * sizeof(float)); break;
            case kMatMul: {
                const Unit *b = &g->v[x->in[1]];
                const float *pb = val[x->in[1]];
                for (int i2 = 0; i2 < x->h; i2++)      // row i2 of every channel is one matrix row: the leading dimension skips the other rows
                    cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasNoTrans, a->c, b->w, a->w, 1.f, pa + (size_t)i2 * a->w, a->h * a->w,
                                pb + (size_t)i2 * b->w, b->h * b->w, 0.f, y + (size_t)i2 * x->w, x->h * x->w);
                break; }
            case kSoftmax: {
                const int dims[3] = {x->c, x->h, x->w};
                const size_t step[3] = {hw, (size_t)x->w, 1};
                const int len = dims[x->axis], o1 = (x->axis + 1) % 3, o2 = (x->axis + 2) % 3;
                const size_t st = step[x->axis];
                for (int i1 = 0; i1 < dims[o1]; i1++) for (int i2 = 0; i2 < dims[o2]; i2++) {
                    const float *p = pa + i1 * step[o1] + i2 * step[o2];
                    float *q = y + i1 * step[o1] + i2 * step[o2];
                    float top = p[0];
                    double sum = 0;
                    for (int k = 1; k < len; k++) if (p[k * st] > top) top = p[k * st];
                    for (int k = 0; k < len; k++) { q[k * st] = expf(p[k * st] - top); sum += q[k * st]; }
                    for (int k = 0; k < len; k++) q[k * st] = (float)(q[k * st] / sum);
                }
                break; }
            case kTranspose: {
                const size_t step[3] = {(size_t)a->h * a->w, (size_t)a->w, 1};
                const size_t s0 = step[x->perm[0]], s1 = step[x->perm[1]], s2 = step[x->perm[2]];
                for (int c = 0; c < x->c; c++) for (int i2 = 0; i2 < x->h; i2++) {
                    const float *p = pa + c * s0 + i2 * s1;
                    float *q = y + ((size_t)c * x->h + i2) * x->w;
                    for (int j = 0; j < x->w; j++) q[j] = p[j * s2];
                }
                break; }
            }
        }
        if (rc) break;
        // A convolution read by nothing but its scale/bias unit is one step on the engine: the raw sum (an 8-bit kernel's
        // easily passes 65504) never becomes a Float16 value.
        const int joined = x->kind == kConv && x->readers == 1 && !x->is_output && g->v[x->last_use].kind == kGoc;
        if (fp16 && !joined) round16(y, elems);
        // free values whose last reader this unit was (never a constant, an output or a value read twice by this unit)
        for (int k = 0; x->kind >= 0 && k < x->n_in; k++) {
            const int s = x->in[k];
            if (val[s] && g->v[s].kind != -2 && g->v[s].last_use == i && !g->v[s].is_output) { free(val[s]); val[s] = NULL; }
        }
    }
    for (int i = 0; !rc && i < g->n_out; i++) {
        const Unit *x = &g->v[g->out_value[i]];
        memcpy(outputs[i], val[g->out_value[i]], (size_t)x->c * x->h * x->w * sizeof(float));
    }
    for (int i = 0; val && i < total; i++) if (g->v[i].kind != -2) free(val[i]);
    free(val);
    return rc;
}
