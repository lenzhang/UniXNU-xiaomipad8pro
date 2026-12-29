// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "anegraph.h"
#include "anegraph_internal.h"
#include "anemil.h"
#include "aneplist.h"

#include <fcntl.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

static int fail(char *err, size_t n, const char *fmt, ...)
{
    if (err && n) { va_list ap; va_start(ap, fmt); vsnprintf(err, n, fmt, ap); va_end(ap); }
    return -1;
}

// float32 copy of `count` little-endian values of `type` at `offset` in weight file `index`.
static float *weights(AGGraph *g, long long index, long long offset, long long count, CFTypeRef type, char *err, size_t n)
{
    char *t = cfstr(type);
    const int f16 = t && !strcmp(t, "Float16"), f32 = t && !strcmp(t, "Float32"), i8 = t && !strcmp(t, "Int8"), u8 = t && !strcmp(t, "UInt8");
    const size_t item = f16 ? 2 : f32 ? 4 : (i8 || u8) ? 1 : 0;
    if (!item) { fail(err, n, "weight type %s", t ? t : "?"); free(t); return NULL; }
    free(t);
    if (index < 0 || index >= g->n_wf || !g->wf[index].base) { fail(err, n, "weight file %lld not present", index); return NULL; }
    if (offset < 0 || count <= 0 || count > kMaxElems || (size_t)offset > g->wf[index].size ||
        (size_t)count * item > g->wf[index].size - (size_t)offset) {
        fail(err, n, "weights [%lld, +%lld x %zu) outside file of %zu bytes", offset, count, item, g->wf[index].size);
        return NULL;
    }
    float *out = malloc((size_t)count * sizeof(float));
    if (!out) { fail(err, n, "out of memory"); return NULL; }
    const unsigned char *p = (const unsigned char *)g->wf[index].base + offset;
    if (f16) for (long long i = 0; i < count; i++) { _Float16 h; memcpy(&h, p + i * 2, 2); out[i] = (float)h; }
    else if (f32) memcpy(out, p, (size_t)count * 4);
    else if (i8) for (long long i = 0; i < count; i++) out[i] = (float)(signed char)p[i];
    else for (long long i = 0; i < count; i++) out[i] = (float)p[i];
    return out;
}

// A scalar parameter stored as the bit pattern of a float16 in a signed 16-bit integer.
static int half_bits(CFDictionaryRef d, const char *key, float *out)
{
    long long v;
    CFTypeRef x = dget(d, key);
    if (!x || CFGetTypeID(x) != CFNumberGetTypeID() || CFNumberIsFloatType(x) || !CFNumberGetValue(x, kCFNumberSInt64Type, &v) ||
        v < -32768 || v > 32767) return -1;
    const short bits = (short)v;
    _Float16 h;
    memcpy(&h, &bits, 2);
    *out = (float)h;
    return 0;
}

static int axis_of(CFTypeRef s)
{
    char *t = cfstr(s);
    const int a = !t ? -1 : !strcmp(t, "Channel") ? 0 : !strcmp(t, "Height") ? 1 : !strcmp(t, "Width") ? 2 : -1;
    free(t);
    return a;
}

static int find_value(const AGGraph *g, const char *name) { return an_get(&g->number, name, strlen(name)); }        // the latest of that name

static int bottoms(const AGGraph *g, CFDictionaryRef u, Unit *x, char *err, size_t n)
{
    CFTypeRef bt = dget(u, "Bottom");
    CFIndex count = 0;
    if (bt && CFGetTypeID(bt) == CFStringGetTypeID()) count = 1;
    else if (bt && CFGetTypeID(bt) == CFArrayGetTypeID()) count = CFArrayGetCount(bt);
    if (count < 1 || count > kMaxInputs) return fail(err, n, "unsupported Bottom");
    for (CFIndex i = 0; i < count; i++) {
        char *s = cfstr(CFGetTypeID(bt) == CFStringGetTypeID() ? bt : CFArrayGetValueAtIndex(bt, i));
        x->in[i] = s ? find_value(g, s) : -1;
        free(s);
        if (x->in[i] < 0) return fail(err, n, "unknown input");
    }
    x->n_in = (int)count;
    return 0;
}

// Both descriptions of a Resize unit must name height and width once each with the wanted mode.
static int sampling_is(CFTypeRef list, const char *key, const char *want)
{
    int seen = 0;
    if (!list || CFGetTypeID(list) != CFArrayGetTypeID() || CFArrayGetCount(list) != 2) return 0;
    for (CFIndex i = 0; i < 2; i++) {
        CFDictionaryRef d = CFArrayGetValueAtIndex(list, i);
        if (CFGetTypeID(d) != CFDictionaryGetTypeID() || CFDictionaryGetCount(d) != 2 || !dstr_is(d, key, want)) return 0;
        const int a = axis_of(dget(d, "Coordinate"));
        if (a != 1 && a != 2) return 0;
        seen |= 1 << a;
    }
    return seen == 6;
}

static int pads_and_steps(CFDictionaryRef p, Unit *x)
{
    long long v;
    x->sy = x->sx = x->dy = x->dx = 1;
    CFTypeRef step = dget(p, "Step");
    if (step) {
        if (CFGetTypeID(step) != CFArrayGetTypeID() || CFArrayGetCount(step) != 2 ||
            !CFNumberGetValue(CFArrayGetValueAtIndex(step, 0), kCFNumberIntType, &x->sx) ||       // width first, then height
            !CFNumberGetValue(CFArrayGetValueAtIndex(step, 1), kCFNumberIntType, &x->sy)) return -1;
    }
    x->pt = dint(p, "PadTop", &v) ? (int)v : 0; x->pb = dint(p, "PadBot", &v) ? (int)v : 0;
    x->pl = dint(p, "PadLeft", &v) ? (int)v : 0; x->pr = dint(p, "PadRight", &v) ? (int)v : 0;
    if (x->sy < 1 || x->sx < 1 || x->sy > 8 || x->sx > 8 || x->pt < 0 || x->pb < 0 || x->pl < 0 || x->pr < 0 ||
        x->pt > 15 || x->pb > 15 || x->pl > 15 || x->pr > 15) return -1;
    return 0;
}

static int only_keys(CFDictionaryRef d, const char *const *allowed, char *err, size_t n, const char *what)
{
    CFIndex count = d ? CFDictionaryGetCount(d) : 0;
    if (!count) return 0;
    const void **keys = malloc(sizeof(void *) * (size_t)count);
    CFDictionaryGetKeysAndValues(d, keys, NULL);
    int rc = 0;
    for (CFIndex i = 0; i < count && !rc; i++) {
        char *k = cfstr(keys[i]); int ok = 0;
        for (const char *const *a = allowed; k && *a; a++) if (!strcmp(*a, k)) ok = 1;
        if (!ok) rc = fail(err, n, "%s key %s", what, k ? k : "?");
        free(k);
    }
    free(keys);
    return rc;
}

static int build_unit(AGGraph *g, int idx, CFDictionaryRef u, char *err, size_t n)
{
    static const char *const unit_keys[] = {"Bottom", "Params", "EspressoLayerName", "OutputType", "UnescapedName", "Type",
                                            "Name", "UnescapedBottom", "OutputChannels", "NumGroups", NULL};
    static const char *const conv_keys[] = {"KernelGroupReuse", "KernelHeight", "KernelIndex", "KernelMode", "KernelOffset",
                                            "KernelType", "KernelWidth", "Step", "Type", "PadBot", "PadLeft", "PadRight",
                                            "PadTop", "PaddingMode", NULL};
    static const char *const goc_keys[] = {"BiasScaleGroupData", "BiasScalar", "ScaleScalar", NULL};
    static const char *const goc_data_keys[] = {"BiasOffset", "BiasIndex", "BiasCount", "BiasType", "ScaleOffset", "ScaleIndex",
                                                "ScaleCount", "ScaleType", NULL};
    static const char *const pool_keys[] = {"AverageCountExcludePadding", "KernelHeight", "KernelWidth", "Step", "Type",
                                            "PadBot", "PadLeft", "PadRight", "PadTop", "PaddingMode", NULL};
    Unit *x = &g->v[idx];
    if (only_keys(u, unit_keys, err, n, "unit")) return -1;
    if (!dstr_is(u, "OutputType", "Float16")) return fail(err, n, "output type");
    CFDictionaryRef p = dget(u, "Params");
    if (p && CFGetTypeID(p) != CFDictionaryGetTypeID()) return fail(err, n, "Params");
    if (bottoms(g, u, x, err, n)) return -1;
    const int nb = x->n_in;
    const CFIndex np = p ? CFDictionaryGetCount(p) : 0;
    const Unit *a = &g->v[x->in[0]], *b = nb == 2 ? &g->v[x->in[1]] : NULL;
    char *type = cfstr(dget(u, "Type"));
    char *sub = p ? cfstr(dget(p, "Type")) : NULL;
    int rc = 0;
    x->scale_s = 1.f; x->bias_s = 0.f;
    if (type && !strcmp(type, "Conv") && nb == 1) {
        long long cout = 0, kh = 0, kw = 0, ki = 0, ko = 0, groups = 1;
        x->kind = kConv;
        if (only_keys(p, conv_keys, err, n, "Conv")) rc = -1;
        else if (!sub || (strcmp(sub, "Conv") && strcmp(sub, "ChannelWiseConv"))) rc = fail(err, n, "Conv type %s", sub ? sub : "?");
        else if (!dstr_is(p, "KernelMode", "Dense") || dget(p, "KernelGroupReuse") == kCFBooleanTrue) rc = fail(err, n, "kernel mode");
        else if (dget(p, "PaddingMode") && !dstr_is(p, "PaddingMode", "Zero")) rc = fail(err, n, "padding mode");
        else if (!dint(u, "OutputChannels", &cout) || !dint(p, "KernelHeight", &kh) || !dint(p, "KernelWidth", &kw) ||
                 !dint(p, "KernelIndex", &ki) || !dint(p, "KernelOffset", &ko)) rc = fail(err, n, "Conv parameters");
        if (!rc) {
            dint(u, "NumGroups", &groups);
            if (pads_and_steps(p, x) || cout < 1 || cout > kMaxDim || kh < 1 || kh > 15 || kw < 1 || kw > 15 || groups < 1 ||
                a->c % groups || cout % groups || a->h + x->pt + x->pb < kh || a->w + x->pl + x->pr < kw)
                rc = fail(err, n, "Conv geometry");
        }
        if (!rc) {
            x->kh = (int)kh; x->kw = (int)kw; x->groups = (int)groups; x->cin = a->c;
            x->c = (int)cout; x->h = (a->h + x->pt + x->pb - x->kh) / x->sy + 1; x->w = (a->w + x->pl + x->pr - x->kw) / x->sx + 1;
            int cg = a->c / x->groups;
            long long count = cout * cg * kh * kw;
            float *k = weights(g, ki, ko, count, dget(p, "KernelType"), err, n);
            if (!k) rc = -1;
            else {   // file order [cout][cg][kh][kw] -> [kh][kw][cout][cg]
                x->kernel = malloc((size_t)count * sizeof(float));
                if (!x->kernel) rc = fail(err, n, "out of memory");
                else for (long long o = 0; o < cout; o++) for (int i = 0; i < cg; i++) for (int r = 0; r < kh; r++) for (int s = 0; s < kw; s++)
                    x->kernel[((r * kw + s) * cout + o) * cg + i] = k[((o * cg + i) * kh + r) * kw + s];
                free(k);
            }
        }
    } else if (type && !strcmp(type, "GOC") && nb == 1) {
        x->kind = kGoc; x->c = a->c; x->h = a->h; x->w = a->w;
        CFDictionaryRef d = p ? dget(p, "BiasScaleGroupData") : NULL;
        long long cnt, off, ind;
        if (!np || only_keys(p, goc_keys, err, n, "GOC")) rc = rc ? rc : fail(err, n, "GOC params");
        else if (d && (CFGetTypeID(d) != CFDictionaryGetTypeID() || only_keys(d, goc_data_keys, err, n, "GOC data"))) rc = -1;
        else if ((dget(p, "BiasScalar") && d && dget(d, "BiasCount")) || (dget(p, "ScaleScalar") && d && dget(d, "ScaleCount")))
            rc = fail(err, n, "GOC scalar and table for the same term");
        else {
            if (dget(p, "BiasScalar") && half_bits(p, "BiasScalar", &x->bias_s)) rc = fail(err, n, "scalar");
            if (!rc && dget(p, "ScaleScalar") && half_bits(p, "ScaleScalar", &x->scale_s)) rc = fail(err, n, "scalar");
            if (!rc && d && dint(d, "ScaleCount", &cnt)) {
                if ((cnt != a->c && cnt != 1) || !dint(d, "ScaleOffset", &off) || !dint(d, "ScaleIndex", &ind)) rc = fail(err, n, "GOC scale count");
                else if (!(x->scale = weights(g, ind, off, cnt, dget(d, "ScaleType"), err, n))) rc = -1;
                else if (cnt == 1 && a->c != 1) { x->scale_s = x->scale[0]; free(x->scale); x->scale = NULL; }
            }
            if (!rc && d && dint(d, "BiasCount", &cnt)) {
                if ((cnt != a->c && cnt != 1) || !dint(d, "BiasOffset", &off) || !dint(d, "BiasIndex", &ind)) rc = fail(err, n, "GOC bias count");
                else if (!(x->bias = weights(g, ind, off, cnt, dget(d, "BiasType"), err, n))) rc = -1;
                else if (cnt == 1 && a->c != 1) { x->bias_s = x->bias[0]; free(x->bias); x->bias = NULL; }
            }
        }
    } else if (type && !strcmp(type, "ScaledElementWise") && nb == 2 && sub && (np == 1 || (np == 2 && dget(p, "Scale"))) &&
               (!strcmp(sub, "Add") || !strcmp(sub, "Mult") || !strcmp(sub, "Max") || !strcmp(sub, "Min"))) {
        x->kind = kElt; x->sub = !strcmp(sub, "Add") ? kAdd : !strcmp(sub, "Mult") ? kMul : !strcmp(sub, "Max") ? kMax : kMin;
        if (np == 2 && half_bits(p, "Scale", &x->scale_s)) rc = fail(err, n, "scalar");      // y = (a op b) * scale
        // every dimension equal, or 1 on one side
        if ((a->c != b->c && a->c != 1 && b->c != 1) || (a->h != b->h && a->h != 1 && b->h != 1) || (a->w != b->w && a->w != 1 && b->w != 1))
            rc = fail(err, n, "elementwise shapes");
        x->c = a->c > b->c ? a->c : b->c; x->h = a->h > b->h ? a->h : b->h; x->w = a->w > b->w ? a->w : b->w;
    } else if (type && !strcmp(type, "Neuron") && nb == 1 && sub) {
        x->kind = kNeuron; x->c = a->c; x->h = a->h; x->w = a->w;
        if (!strcmp(sub, "ClampedReLU")) {
            x->sub = kClamp;
            if (np != 3 || half_bits(p, "ReluMin", &x->lo) || half_bits(p, "ReluMax", &x->hi) || !(x->lo <= x->hi)) rc = fail(err, n, "Neuron params");
        } else if (np != 1) rc = fail(err, n, "Neuron params");
        else if (!strcmp(sub, "ReLU")) x->sub = kRelu;
        else if (!strcmp(sub, "SigmoidHighPrecision") || !strcmp(sub, "Sigmoid")) x->sub = kSigmoid;
        else if (!strcmp(sub, "Rsqrt")) x->sub = kRsqrt;
        else if (!strcmp(sub, "Tanh")) x->sub = kTanh;
        else rc = fail(err, n, "Neuron params");
    } else if (type && !strcmp(type, "Reduction") && nb == 1 && sub && np == 2 && (!strcmp(sub, "Avg") || !strcmp(sub, "Sum"))) {
        CFTypeRef dims = dget(p, "Dimension");
        x->kind = kReduce; x->sub = !strcmp(sub, "Avg") ? kAvg : kSum;
        if (!dims || CFGetTypeID(dims) != CFArrayGetTypeID() || CFArrayGetCount(dims) < 1 || CFArrayGetCount(dims) > 3) rc = fail(err, n, "Reduction params");
        for (CFIndex i = 0; !rc && i < CFArrayGetCount(dims); i++) {
            const int ax = axis_of(CFArrayGetValueAtIndex(dims, i));
            if (ax < 0 || (x->axes & (1 << ax))) rc = fail(err, n, "Reduction params");
            else x->axes |= 1 << ax;
        }
        x->c = (x->axes & 1) ? 1 : a->c; x->h = (x->axes & 2) ? 1 : a->h; x->w = (x->axes & 4) ? 1 : a->w;
    } else if (type && !strcmp(type, "InputView") && nb == 1 && np == 3) {
        long long off = -1, size = 0;
        x->kind = kView; x->axis = axis_of(dget(p, "Dimension"));
        const int dim = x->axis == 0 ? a->c : x->axis == 1 ? a->h : a->w;
        if (x->axis < 0 || !dint(p, "Offset", &off) || !dint(p, "Size", &size)) rc = fail(err, n, "InputView params");
        else if (off < 0 || size < 1 || off > dim || size > dim - off) rc = fail(err, n, "view [%lld, +%lld) of %d", off, size, dim);
        x->off = (int)off; x->c = a->c; x->h = a->h; x->w = a->w;
        if (!rc) { if (x->axis == 0) x->c = (int)size; else if (x->axis == 1) x->h = (int)size; else x->w = (int)size; }
    } else if (type && !strcmp(type, "Concat") && nb >= 2 && np == 1) {
        long long total = 0;
        x->kind = kConcat; x->axis = axis_of(dget(p, "Dimension"));
        if (x->axis < 0) rc = fail(err, n, "Concat params");
        for (int i = 0; !rc && i < nb; i++) {
            const Unit *t = &g->v[x->in[i]];
            if ((x->axis != 0 && t->c != a->c) || (x->axis != 1 && t->h != a->h) || (x->axis != 2 && t->w != a->w)) rc = fail(err, n, "Concat shapes");
            total += x->axis == 0 ? t->c : x->axis == 1 ? t->h : t->w;
        }
        x->c = a->c; x->h = a->h; x->w = a->w;
        if (!rc && total > kMaxDim) rc = fail(err, n, "Concat shapes");
        if (!rc) { if (x->axis == 0) x->c = (int)total; else if (x->axis == 1) x->h = (int)total; else x->w = (int)total; }
    } else if (type && !strcmp(type, "Pooling") && nb == 1 && sub && (!strcmp(sub, "Avg") || !strcmp(sub, "Max"))) {
        long long kh = 0, kw = 0;
        x->kind = kPool; x->sub = !strcmp(sub, "Avg") ? kAvg : kPoolMax;
        if (only_keys(p, pool_keys, err, n, "Pooling")) rc = -1;
        else if (dget(p, "PaddingMode") && !dstr_is(p, "PaddingMode", "Zero")) rc = fail(err, n, "padding mode");
        else if (!dint(p, "KernelHeight", &kh) || !dint(p, "KernelWidth", &kw) || pads_and_steps(p, x) || kh < 1 || kw < 1 || kh > 64 || kw > 64 ||
                 a->h + x->pt + x->pb < kh || a->w + x->pl + x->pr < kw) rc = fail(err, n, "Pooling geometry");
        x->exclude_pad = dget(p, "AverageCountExcludePadding") == kCFBooleanTrue;
        x->kh = (int)kh; x->kw = (int)kw; x->c = a->c;
        if (!rc) { x->h = (a->h + x->pt + x->pb - x->kh) / x->sy + 1; x->w = (a->w + x->pl + x->pr - x->kw) / x->sx + 1; }
    } else if (type && !strcmp(type, "Resize") && nb == 1 && np == 4) {
        CFTypeRef fy = dget(p, "ScaleFactorY"), fx = dget(p, "ScaleFactorX");
        x->kind = kResize;
        x->sub = sampling_is(dget(p, "SamplingMethodInfo"), "SamplingMethod", "NearestNeighbor") ? kNearest : kLinear;
        if (!sampling_is(dget(p, "SamplingGridInfo"), "SamplingGridMode", "UnalignedCorners") ||
            (x->sub == kLinear && !sampling_is(dget(p, "SamplingMethodInfo"), "SamplingMethod", "Linear"))) rc = fail(err, n, "Resize sampling");
        else if (!fy || !fx || CFGetTypeID(fy) != CFNumberGetTypeID() || CFGetTypeID(fx) != CFNumberGetTypeID() ||
                 !CFNumberGetValue(fy, kCFNumberDoubleType, &x->fy) || !CFNumberGetValue(fx, kCFNumberDoubleType, &x->fx) ||
                 !(x->fy >= 0.01 && x->fy <= 64) || !(x->fx >= 0.01 && x->fx <= 64)) rc = fail(err, n, "Resize factors");
        else { x->c = a->c; x->h = (int)floor(a->h * x->fy + 1e-3); x->w = (int)floor(a->w * x->fx + 1e-3); }
    } else if (type && !strcmp(type, "MatrixMultiplication") && nb == 2 && np == 0) {
        // Matrices are [channel x width], one per row (height): out[c, h, w] = sum over k of a[c, h, k] * b[k, h, w].
        long long oc = a->c;
        x->kind = kMatMul;
        dint(u, "OutputChannels", &oc);
        if (a->w != b->c || a->h != b->h || oc != a->c) rc = fail(err, n, "MatrixMultiplication shapes");
        x->c = a->c; x->h = a->h; x->w = b->w;
    } else if (type && !strcmp(type, "Softmax") && nb == 1 && np >= 1 && np <= 2 && (np == 1 || dget(p, "SubtractMax"))) {
        x->kind = kSoftmax; x->axis = axis_of(dget(p, "Dimension"));
        if (x->axis < 0) rc = fail(err, n, "Softmax params");
        x->c = a->c; x->h = a->h; x->w = a->w;
    } else if (type && !strcmp(type, "Padding") && nb == 1) {
        static const char *const keys[] = {"BackgroundValue", "PaddingInfo", "PadBatchFront", "PadBatchBack", "PadFront", "PadBack", "PadChannelFront",
                                           "PadChannelBack", "PadTop", "PadBot", "PadLeft", "PadRight", NULL};
        static const char *const amount[] = {"PadChannelFront", "PadChannelBack", "PadTop", "PadBot", "PadLeft", "PadRight", "PadBatchFront", "PadBatchBack", "PadFront", "PadBack"};
        long long v[10] = {0};
        CFTypeRef info = dget(p, "PaddingInfo"), bg = dget(p, "BackgroundValue");
        double fill = 0;
        x->kind = kPad;
        if (only_keys(p, keys, err, n, "Padding")) rc = -1;
        for (int i = 0; !rc && i < 10; i++) { dint(p, amount[i], &v[i]); if (v[i] < 0 || v[i] > 4096 || (i >= 6 && v[i])) rc = fail(err, n, "Padding amount"); }
        if (!rc && bg && (CFGetTypeID(bg) != CFNumberGetTypeID() || !CFNumberGetValue(bg, kCFNumberDoubleType, &fill))) rc = fail(err, n, "Padding fill");
        // Only filling with the background value is implemented: every padded axis must ask for it (or say nothing).
        for (CFIndex i = 0; !rc && info && CFGetTypeID(info) == CFArrayGetTypeID() && i < CFArrayGetCount(info); i++) {
            CFDictionaryRef e = CFArrayGetValueAtIndex(info, i);
            const int ax = e && CFGetTypeID(e) == CFDictionaryGetTypeID() ? axis_of(dget(e, "Coordinate")) : -1;
            if (ax >= 0 && (v[2 * ax] || v[2 * ax + 1]) && !dstr_is(e, "PaddingMode", "Background")) rc = fail(err, n, "Padding mode");
        }
        x->cf = (int)v[0]; x->cb = (int)v[1]; x->pt = (int)v[2]; x->pb = (int)v[3]; x->pl = (int)v[4]; x->pr = (int)v[5]; x->lo = (float)fill;
        x->c = a->c + x->cf + x->cb; x->h = a->h + x->pt + x->pb; x->w = a->w + x->pl + x->pr;
    } else if (type && !strcmp(type, "Reshape") && nb == 1 && np == 5) {
        long long c = 0, h = 0, w = 0, bt = 0, dp = 0;
        x->kind = kReshape;
        if (!dint(p, "ReshapedChannel", &c) || !dint(p, "ReshapedHeight", &h) || !dint(p, "ReshapedWidth", &w) || !dint(p, "ReshapedBatch", &bt) ||
            !dint(p, "ReshapedDepth", &dp) || bt != 1 || dp != 1 || c < 1 || h < 1 || w < 1 || c > kMaxDim || h > kMaxDim || w > kMaxDim ||
            c * h * w != (long long)a->c * a->h * a->w) rc = fail(err, n, "Reshape params");
        x->c = (int)c; x->h = (int)h; x->w = (int)w;
    } else if (type && !strcmp(type, "Transpose") && nb == 1 && np == 1) {
        CFTypeRef dims = dget(p, "TransposeDimensions");
        const int shape[3] = {a->c, a->h, a->w};
        x->kind = kTranspose;
        x->perm[0] = 0; x->perm[1] = 1; x->perm[2] = 2;
        if (!dims || CFGetTypeID(dims) != CFArrayGetTypeID() || CFArrayGetCount(dims) > 3) rc = fail(err, n, "Transpose params");
        for (CFIndex i = 0; !rc && i < CFArrayGetCount(dims); i++) {
            CFDictionaryRef e = CFArrayGetValueAtIndex(dims, i);
            const int ok = e && CFGetTypeID(e) == CFDictionaryGetTypeID() && CFDictionaryGetCount(e) == 2;
            const int dst = ok ? axis_of(dget(e, "TransposeDestinationDimension")) : -1, src = ok ? axis_of(dget(e, "TransposeSourceDimension")) : -1;
            if (dst < 0 || src < 0) rc = fail(err, n, "Transpose params");
            else x->perm[dst] = src;
        }
        if (!rc && (x->perm[0] + x->perm[1] + x->perm[2] != 3 || x->perm[0] == x->perm[1] || x->perm[1] == x->perm[2] || x->perm[0] == x->perm[2]))
            rc = fail(err, n, "Transpose is not a permutation");
        if (!rc) { x->c = shape[x->perm[0]]; x->h = shape[x->perm[1]]; x->w = shape[x->perm[2]]; }
    } else {
        rc = fail(err, n, "unit kind %s/%s", type ? type : "?", sub ? sub : "-");
    }
    free(type); free(sub);
    if (!rc && (x->c < 1 || x->h < 1 || x->w < 1 || x->c > kMaxDim || x->h > kMaxDim || x->w > kMaxDim || (long long)x->c * x->h * x->w > kMaxElems))
        rc = fail(err, n, "tensor size");
    return rc;
}

static int build_constant(AGGraph *g, Unit *x, CFDictionaryRef d, char *err, size_t n)
{
    long long c = 0, h = 0, w = 0, il = 1, off = -1, index = -1, row = 0, plane = 0;
    x->kind = -2; x->last_use = -1;
    if (!d || CFGetTypeID(d) != CFDictionaryGetTypeID() || !dint(d, "ConstantChannels", &c) || !dint(d, "ConstantHeight", &h) ||
        !dint(d, "ConstantWidth", &w) || !dint(d, "ConstantByteOffset", &off) || !dint(d, "ConstantIndex", &index) ||
        (dint(d, "ConstantInterleave", &il) && il != 1) || c < 1 || h < 1 || w < 1 || c > kMaxDim || h > kMaxDim || w > kMaxDim ||
        c * h * w > kMaxElems) return fail(err, n, "description");
    char *t = cfstr(dget(d, "ConstantType"));
    const long long item = t && !strcmp(t, "Float16") ? 2 : t && !strcmp(t, "Float32") ? 4 : 0;
    free(t);
    if (!item) return fail(err, n, "type");
    if (!dint(d, "ConstantRowStride", &row)) row = w * item;
    if (!dint(d, "ConstantPlaneStride", &plane)) plane = h * row;
    if (row < w * item || plane < h * row || row > ((long long)1 << 32) || plane > ((long long)1 << 40) || off < 0) return fail(err, n, "strides");
    x->c = (int)c; x->h = (int)h; x->w = (int)w;
    x->data = malloc((size_t)(c * h * w) * sizeof(float));
    if (!x->data) return fail(err, n, "out of memory");
    for (long long i = 0; i < c; i++) for (long long j = 0; j < h; j++) {
        float *rowv = weights(g, index, off + i * plane + j * row, w, dget(d, "ConstantType"), err, n);
        if (!rowv) return -1;
        memcpy(x->data + (size_t)((i * h + j) * w), rowv, (size_t)w * sizeof(float));
        free(rowv);
    }
    return 0;
}

// ---- the disk cache's payload: the whole graph, pointerless

enum { kPackMagic = 0x43504741, kPackVersion = 1 };       // "AGPC"
typedef struct {
    uint32_t magic, version, n_in, n_const, n_units, n_out, from_mil, has_digest;
    char net_name[128];
    unsigned char digest[32];
} PackHead;

typedef struct {
    size_t ov, orow, oplane, irow, iplane, obytes, ibytes, iinter, names, units, blob, stride;
} PackLay;

static size_t pad8(size_t n) { return (n + 7) & ~(size_t)7; }

static int layer(size_t *at, size_t bytes, size_t *off)
{
    if (*at > SIZE_MAX - bytes) return -1;
    *off = *at;
    *at = pad8(*at + bytes);
    return 0;
}

static int pack_layout(int n_in, int n_const, int n_units, int n_out, PackLay *l)
{
    if (n_in < 0 || n_const < 0 || n_units < 0 || n_out < 0) return -1;
    const size_t total = (size_t)n_in + (size_t)n_const + (size_t)n_units;
    l->stride = pad8(sizeof(Unit) + 5 * sizeof(uint64_t));
    size_t at = pad8(sizeof(PackHead));
    if (layer(&at, (size_t)n_out * sizeof(int), &l->ov) || layer(&at, (size_t)n_out * sizeof(long long), &l->orow) ||
        layer(&at, (size_t)n_out * sizeof(long long), &l->oplane) || layer(&at, (size_t)n_in * sizeof(long long), &l->irow) ||
        layer(&at, (size_t)n_in * sizeof(long long), &l->iplane) || layer(&at, (size_t)n_out * sizeof(int), &l->obytes) ||
        layer(&at, (size_t)n_in * sizeof(int), &l->ibytes) || layer(&at, (size_t)n_in * sizeof(int), &l->iinter) ||
        layer(&at, (size_t)n_out * sizeof(uint64_t), &l->names)) return -1;
    if (total > 1u << 24 || total > SIZE_MAX / l->stride) return -1;
    l->units = at;
    if (at > SIZE_MAX - total * l->stride) return -1;
    at = pad8(at + total * l->stride);
    l->blob = at;
    return 0;
}

// Bytes behind pointer k of a unit: 0 name, 1 data, 2 kernel, 3 scale, 4 bias. -1 on a bad shape.
static int blob_bytes(const Unit *u, int k, size_t *out)
{
    *out = 0;
    if (k == 0) return 0;
    if (k == 1) {
        if (u->c < 0 || u->h < 0 || u->w < 0) return -1;
        *out = (size_t)u->c * (size_t)u->h * (size_t)u->w * sizeof(float);
        return 0;
    }
    if (k == 2) {
        if (u->c < 0 || u->cin < 0 || u->kh < 0 || u->kw < 0 || u->groups <= 0 || u->cin % u->groups) return -1;
        *out = (size_t)u->c * (size_t)(u->cin / u->groups) * (size_t)u->kh * (size_t)u->kw * sizeof(float);
        return 0;
    }
    if (u->c < 0) return -1;
    *out = (size_t)u->c * sizeof(float);
    return 0;
}

static void *ptr_of(Unit *u, int k)
{
    return k == 0 ? (void *)u->name : k == 1 ? (void *)u->data : k == 2 ? (void *)u->kernel : k == 3 ? (void *)u->scale : (void *)u->bias;
}
static void set_ptr(Unit *u, int k, void *p)
{
    if (k == 0) u->name = p; else if (k == 1) u->data = p; else if (k == 2) u->kernel = p; else if (k == 3) u->scale = p; else u->bias = p;
}

int ag_pack(const AGGraph *g, void **out, size_t *len)
{
    if (out) *out = NULL;
    if (len) *len = 0;
    if (!g || !out || !len) return -1;
    PackLay l;
    if (pack_layout(g->n_in, g->n_const, g->n_units, g->n_out, &l)) return -1;
    const size_t total = (size_t)g->n_in + (size_t)g->n_const + (size_t)g->n_units;
    size_t blob_total = 0;
    for (int i = 0; i < g->n_out; i++) if (g->out_name && g->out_name[i]) {
        const size_t n = strlen(g->out_name[i]) + 1;
        if (blob_total > SIZE_MAX - n - 8) return -1;
        blob_total = pad8(blob_total + n);
    }
    for (size_t i = 0; i < total; i++) for (int k = 0; k < 5; k++) {
        const void *p = ptr_of(&g->v[i], k);
        if (!p) continue;
        size_t bytes = 0;
        if (k == 0) bytes = strlen((const char *)p) + 1;
        else if (blob_bytes(&g->v[i], k, &bytes)) return -1;
        if (blob_total > SIZE_MAX - bytes - 8) return -1;
        blob_total = pad8(blob_total + bytes);
    }
    if (l.blob > SIZE_MAX - blob_total) return -1;
    const size_t whole = l.blob + blob_total;
    uint8_t *p = calloc(1, whole);
    if (!p) return -1;
    PackHead h;
    memset(&h, 0, sizeof h);
    h.magic = kPackMagic; h.version = kPackVersion; h.n_in = (uint32_t)g->n_in; h.n_const = (uint32_t)g->n_const; h.n_units = (uint32_t)g->n_units;
    h.n_out = (uint32_t)g->n_out; h.from_mil = (uint32_t)g->from_mil; h.has_digest = (uint32_t)!!g->has_digest;
    memcpy(h.net_name, g->net_name, sizeof h.net_name);
    memcpy(h.digest, g->digest, sizeof h.digest);
    memcpy(p, &h, sizeof h);
    if (g->n_out) {
        if (!g->out_value || !g->out_row || !g->out_plane || !g->out_bytes || !g->out_name) { free(p); return -1; }
        memcpy(p + l.ov, g->out_value, (size_t)g->n_out * sizeof(int));
        memcpy(p + l.orow, g->out_row, (size_t)g->n_out * sizeof(long long));
        memcpy(p + l.oplane, g->out_plane, (size_t)g->n_out * sizeof(long long));
        memcpy(p + l.obytes, g->out_bytes, (size_t)g->n_out * sizeof(int));
    }
    if (g->n_in) {
        if (!g->in_row || !g->in_plane || !g->in_bytes || !g->in_interleave) { free(p); return -1; }
        memcpy(p + l.irow, g->in_row, (size_t)g->n_in * sizeof(long long));
        memcpy(p + l.iplane, g->in_plane, (size_t)g->n_in * sizeof(long long));
        memcpy(p + l.ibytes, g->in_bytes, (size_t)g->n_in * sizeof(int));
        memcpy(p + l.iinter, g->in_interleave, (size_t)g->n_in * sizeof(int));
    }
    size_t cur = l.blob;
    for (int i = 0; i < g->n_out; i++) {
        const char *s = g->out_name[i];
        uint64_t off = 0;
        if (s) {
            const size_t n = strlen(s) + 1;
            if (cur > SIZE_MAX - n) { free(p); return -1; }
            off = cur; memcpy(p + cur, s, n); cur = pad8(cur + n);
        }
        memcpy(p + l.names + (size_t)i * sizeof off, &off, sizeof off);
    }
    for (size_t i = 0; i < total; i++) {
        Unit u = g->v[i];
        u.name = NULL; u.data = NULL; u.kernel = NULL; u.scale = NULL; u.bias = NULL;
        uint8_t *rec = p + l.units + i * l.stride;
        memcpy(rec, &u, sizeof u);
        for (int k = 0; k < 5; k++) {
            const void *src = ptr_of(&g->v[i], k);
            uint64_t off = 0;
            if (src) {
                size_t bytes = 0;
                if (k == 0) bytes = strlen((const char *)src) + 1;
                else if (blob_bytes(&g->v[i], k, &bytes)) { free(p); return -1; }
                if (cur > SIZE_MAX - bytes) { free(p); return -1; }
                off = cur; memcpy(p + cur, src, bytes); cur = pad8(cur + bytes);
            }
            memcpy(rec + sizeof(Unit) + (size_t)k * sizeof off, &off, sizeof off);
        }
    }
    *out = p; *len = whole;
    return 0;
}

AGGraph *ag_unpack(void *block, size_t len)
{
    PackHead h;
    PackLay l;
    AGGraph *g = NULL;
    uint8_t *p = block;
    int made_names = 0;
    if (!p || len < sizeof(PackHead)) goto bad;
    memcpy(&h, p, sizeof h);
    if (h.magic != kPackMagic || h.version != kPackVersion || h.n_in > (1u << 16) || h.n_out > (1u << 16) || h.n_const > (1u << 24) || h.n_units > (1u << 24)) goto bad;
    if ((uint64_t)h.n_in + h.n_const + h.n_units > (1u << 24)) goto bad;
    if (pack_layout((int)h.n_in, (int)h.n_const, (int)h.n_units, (int)h.n_out, &l) || l.blob > len) goto bad;
    const size_t total = (size_t)h.n_in + h.n_const + h.n_units;
    if (!(g = calloc(1, sizeof *g))) goto bad;
    g->n_in = (int)h.n_in; g->n_const = (int)h.n_const; g->n_units = (int)h.n_units; g->n_out = (int)h.n_out;
    g->from_mil = (int)(h.from_mil != 0); g->has_digest = (int)(h.has_digest != 0);
    memcpy(g->net_name, h.net_name, sizeof g->net_name);
    g->net_name[sizeof g->net_name - 1] = 0;
    memcpy(g->digest, h.digest, sizeof g->digest);
    const size_t nin = (size_t)g->n_in ? (size_t)g->n_in : 1, nout = (size_t)g->n_out ? (size_t)g->n_out : 1, nval = total ? total : 1;
    g->v = calloc(nval, sizeof *g->v); g->out_value = calloc(nout, sizeof *g->out_value);
    g->out_name = calloc(nout, sizeof *g->out_name); g->out_row = calloc(nout, sizeof *g->out_row); g->out_plane = calloc(nout, sizeof *g->out_plane);
    g->out_bytes = calloc(nout, sizeof *g->out_bytes); g->in_row = calloc(nin, sizeof *g->in_row); g->in_plane = calloc(nin, sizeof *g->in_plane);
    g->in_bytes = calloc(nin, sizeof *g->in_bytes); g->in_interleave = calloc(nin, sizeof *g->in_interleave);
    if (!g->v || !g->out_value || !g->out_name || !g->out_row || !g->out_plane || !g->out_bytes || !g->in_row || !g->in_plane || !g->in_bytes || !g->in_interleave) goto bad;
    if (g->n_out) {
        memcpy(g->out_value, p + l.ov, (size_t)g->n_out * sizeof(int));
        memcpy(g->out_row, p + l.orow, (size_t)g->n_out * sizeof(long long));
        memcpy(g->out_plane, p + l.oplane, (size_t)g->n_out * sizeof(long long));
        memcpy(g->out_bytes, p + l.obytes, (size_t)g->n_out * sizeof(int));
    }
    if (g->n_in) {
        memcpy(g->in_row, p + l.irow, (size_t)g->n_in * sizeof(long long));
        memcpy(g->in_plane, p + l.iplane, (size_t)g->n_in * sizeof(long long));
        memcpy(g->in_bytes, p + l.ibytes, (size_t)g->n_in * sizeof(int));
        memcpy(g->in_interleave, p + l.iinter, (size_t)g->n_in * sizeof(int));
    }
    for (int i = 0; i < g->n_out; i++) {
        uint64_t off;
        memcpy(&off, p + l.names + (size_t)i * sizeof off, sizeof off);
        if (!off) continue;
        if (off < l.blob || off >= len || (off & 7) || !memchr(p + off, 0, len - (size_t)off)) goto bad;
        if (!(g->out_name[i] = strdup((const char *)p + off))) goto bad;
        made_names++;
    }
    for (size_t i = 0; i < total; i++) {
        Unit *u = &g->v[i];
        const uint8_t *rec = p + l.units + i * l.stride;
        memcpy(u, rec, sizeof *u);
        u->name = NULL; u->data = NULL; u->kernel = NULL; u->scale = NULL; u->bias = NULL;
        if (u->kind < -2 || u->kind > kNorm || u->n_in < 0 || u->n_in > kMaxInputs || u->c < 0 || u->h < 0 || u->w < 0) goto bad;
        if ((uint64_t)u->c * u->h * u->w > (uint64_t)kMaxElems) goto bad;
        for (int k = 0; k < u->n_in; k++) if (u->in[k] < 0 || (size_t)u->in[k] >= total) goto bad;
        if (u->kind == kConv && (u->groups <= 0 || u->cin < 0 || u->kh < 0 || u->kw < 0 || u->cin % u->groups)) goto bad;
        for (int k = 0; k < 5; k++) {
            uint64_t off;
            memcpy(&off, rec + sizeof(Unit) + (size_t)k * sizeof off, sizeof off);
            if (!off) continue;
            if (k == 0) {
                if (off < l.blob || off >= len || (off & 7) || !memchr(p + off, 0, len - (size_t)off)) goto bad;
                u->name = (char *)(p + off);
                continue;
            }
            size_t bytes = 0;
            if (blob_bytes(u, k, &bytes) || !bytes || off < l.blob || (off & 7) || off > len || bytes > len - (size_t)off) goto bad;
            set_ptr(u, k, p + off);
        }
    }
    for (int i = 0; i < g->n_out; i++) if (g->out_value[i] < 0 || (size_t)g->out_value[i] >= total) goto bad;
    g->packed = block;
    return g;
bad:
    if (g) {
        for (int i = 0; i < made_names && g->out_name; i++) free(g->out_name[i]);
        free(g->out_name); free(g->out_value); free(g->out_row); free(g->out_plane); free(g->out_bytes);
        free(g->in_row); free(g->in_plane); free(g->in_bytes); free(g->in_interleave); free(g->v); free(g);
    }
    free(block);
    return NULL;
}

void ag_free(AGGraph *g)
{
    if (!g) return;
    const int total = g->n_in + g->n_const + g->n_units;
    for (int i = 0; g->v && !g->packed && i < total; i++) {
        free(g->v[i].name); free(g->v[i].kernel); free(g->v[i].scale); free(g->v[i].bias); free(g->v[i].data);
    }
    for (int i = 0; g->out_name && i < g->n_out; i++) free(g->out_name[i]);
    for (int i = 0; i < g->n_wf; i++) if (g->wf[i].base) munmap(g->wf[i].base, g->wf[i].size);
    free(g->v); free(g->out_value); free(g->out_name); free(g->out_row); free(g->out_plane); free(g->in_row); free(g->in_plane); free(g->in_bytes); free(g->in_interleave);
    free(g->out_bytes); free(g->packed); free(g);
}

// The file of that base name next to the graph; else the absolute path the graph names (a model's own weight file,
// read in place) when its mode lets everyone read it. The helper replaces this rule with its own (anestore.c).
static int default_open_weights(const char *dir, const char *named)
{
    char path[1280];
    struct stat st;
    const char *base = strrchr(named, '/') ? strrchr(named, '/') + 1 : named;
    snprintf(path, sizeof path, "%s/%s", dir, base);
    int fd = open(path, O_RDONLY);
    if (fd >= 0 || named[0] != '/') return fd;
    fd = open(named, O_RDONLY);
    if (fd >= 0 && (fstat(fd, &st) || !(st.st_mode & S_IROTH))) { close(fd); fd = -1; }
    return fd;
}

AGGraph *ag_load(const char *dir, char *err, size_t n) { return ag_load_with(dir, NULL, err, n); }

AGGraph *ag_load_with(const char *dir, const AGOpeners *openers, char *err, size_t n)
{
    char path[1800];
    const AGOpenWeights open_weights = openers ? openers->weights : NULL;
    void *ctx = openers ? openers->ctx : NULL;
    struct stat st;
    snprintf(path, sizeof path, "%s/%s", dir, kAGTableName);
    const int table = !access(path, F_OK);
    snprintf(path, sizeof path, "%s/net.plist", dir);
    if (table && access(path, F_OK)) {                            // the compiler's input first, as every other reader of the folder
        snprintf(path, sizeof path, "%s/%s", dir, kAGTableName);
        return ag_load_table(path, NULL, openers, err, n);
    }
    CFPropertyListRef top = plist_read(path);
    if (!top) { fail(err, n, "cannot read net.plist"); return NULL; }
    AGGraph *g = calloc(1, sizeof *g);
    if (!g) { CFRelease(top); fail(err, n, "out of memory"); return NULL; }
    CFDictionaryRef net = NULL;
    CFArrayRef names = CFGetTypeID(top) == CFDictionaryGetTypeID() ? dget(top, "Networks") : NULL;
    if (names && CFGetTypeID(names) == CFArrayGetTypeID() && CFArrayGetCount(names) == 1) {
        CFTypeRef name = CFArrayGetValueAtIndex(names, 0);
        net = CFDictionaryGetValue(top, name);
        if (CFGetTypeID(name) != CFStringGetTypeID() || !CFStringGetCString(name, g->net_name, sizeof g->net_name, kCFStringEncodingUTF8)) g->net_name[0] = 0;
    }
    CFArrayRef ins = net && CFGetTypeID(net) == CFDictionaryGetTypeID() ? dget(net, "Inputs") : NULL;
    CFArrayRef outs = ins ? dget(net, "Outputs") : NULL, units = ins ? dget(net, "Units") : NULL, wfs = ins ? dget(net, "Weights") : NULL;
    CFArrayRef consts = ins ? dget(net, "Constants") : NULL;
    int rc = 0;
    if (!ins || !outs || !units || CFGetTypeID(ins) != CFArrayGetTypeID() || CFGetTypeID(outs) != CFArrayGetTypeID() ||
        CFGetTypeID(units) != CFArrayGetTypeID() || CFArrayGetCount(units) > 100000 || CFArrayGetCount(ins) > 64 || CFArrayGetCount(outs) > 256 ||
        (consts && (CFGetTypeID(consts) != CFArrayGetTypeID() || CFArrayGetCount(consts) > 4096)))
        rc = fail(err, n, "not a single-network graph");
    for (CFIndex i = 0; !rc && wfs && CFGetTypeID(wfs) == CFArrayGetTypeID() && i < CFArrayGetCount(wfs) && i < kMaxWeightFiles; i++) {
        char *w = cfstr(CFArrayGetValueAtIndex(wfs, i));
        const char *base = w && strrchr(w, '/') ? strrchr(w, '/') + 1 : w;
        g->n_wf = (int)i + 1;
        if (base && *base) {
            const int wfd = open_weights ? open_weights(ctx, dir, w) : default_open_weights(dir, w);
            if (wfd >= 0 && !fstat(wfd, &st) && S_ISREG(st.st_mode) && st.st_size > 0) {
                void *m = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, wfd, 0);
                if (m != MAP_FAILED) { g->wf[i].base = m; g->wf[i].size = (size_t)st.st_size; }
            }
            if (wfd >= 0) close(wfd);
        }
        free(w);
    }
    if (!rc) {
        g->n_in = (int)CFArrayGetCount(ins); g->n_units = (int)CFArrayGetCount(units); g->n_out = (int)CFArrayGetCount(outs);
        g->n_const = consts ? (int)CFArrayGetCount(consts) : 0;
        g->v = calloc((size_t)(g->n_in + g->n_const + g->n_units), sizeof(Unit));
        g->out_value = calloc((size_t)g->n_out + 1, sizeof(int)); g->out_name = calloc((size_t)g->n_out + 1, sizeof(char *));
        g->out_row = calloc((size_t)g->n_out + 1, sizeof(long long)); g->out_plane = calloc((size_t)g->n_out + 1, sizeof(long long));
        g->in_row = calloc((size_t)g->n_in + 1, sizeof(long long)); g->in_plane = calloc((size_t)g->n_in + 1, sizeof(long long));
        g->out_bytes = calloc((size_t)g->n_out + 1, sizeof(int));
        g->in_bytes = calloc((size_t)g->n_in + 1, sizeof(int)); g->in_interleave = calloc((size_t)g->n_in + 1, sizeof(int));
        if (!g->v || !g->out_value || !g->out_name || !g->out_row || !g->out_plane || !g->in_row || !g->in_plane || !g->in_bytes || !g->in_interleave || !g->out_bytes)
            rc = fail(err, n, "out of memory");
    }
    for (int i = 0; !rc && i < g->n_in; i++) {
        Unit *x = &g->v[i];
        x->kind = -1; x->last_use = -1;
        x->name = cfstr(CFArrayGetValueAtIndex(ins, i));
        CFDictionaryRef d = x->name ? dget(net, x->name) : NULL;
        long long c = 0, h = 0, w = 0, b = 1, il = 1;
        if (!d || CFGetTypeID(d) != CFDictionaryGetTypeID() || !dint(d, "InputChannels", &c) || !dint(d, "InputHeight", &h) || !dint(d, "InputWidth", &w) ||
            c < 1 || h < 1 || w < 1 || c > kMaxDim || h > kMaxDim || w > kMaxDim || c * h * w > kMaxElems) rc = fail(err, n, "input %d description", i);
        else {
            // Float16 planes, or 8-bit pixels with the channels side by side (a pixel buffer); [C, H, W] either way.
            const int f16 = dstr_is(d, "InputType", "Float16"), u8 = dstr_is(d, "InputType", "UInt8");
            dint(d, "BatchSize", &b); dint(d, "InputInterleave", &il);
            if (b != 1 || !((f16 && il == 1) || (u8 && (il == 1 || il == c)))) rc = fail(err, n, "input %d batch/interleave/type", i);
            g->in_bytes[i] = u8 ? 1 : 2; g->in_interleave[i] = (int)il;
        }
        x->c = (int)c; x->h = (int)h; x->w = (int)w;
        if (!rc && an_put(&g->number, x->name, strlen(x->name), i)) rc = fail(err, n, "out of memory");
        if (!rc) { dint(d, "InputRowStride", &g->in_row[i]); dint(d, "InputPlaneStride", &g->in_plane[i]); }
    }
    for (int i = 0; !rc && i < g->n_const; i++) {
        Unit *x = &g->v[g->n_in + i];
        char sub[200] = "";
        x->name = cfstr(CFArrayGetValueAtIndex(consts, i));
        if (!x->name) { x->kind = -2; rc = fail(err, n, "constant %d has no name", i); }
        else if (build_constant(g, x, dget(net, x->name), sub, sizeof sub)) rc = fail(err, n, "constant %s: %s", x->name, sub);
        else if (an_put(&g->number, x->name, strlen(x->name), g->n_in + i)) rc = fail(err, n, "out of memory");
    }
    const int first = g->n_in + g->n_const;
    for (int i = 0; !rc && i < g->n_units; i++) {
        int idx = first + i;
        Unit *x = &g->v[idx];
        x->last_use = -1;
        x->name = cfstr(CFArrayGetValueAtIndex(units, i));
        CFDictionaryRef u = x->name ? dget(net, x->name) : NULL;
        char sub[200] = "";
        if (!u || CFGetTypeID(u) != CFDictionaryGetTypeID()) rc = fail(err, n, "unit %d has no description", i);
        else if (build_unit(g, idx, u, sub, sizeof sub)) rc = fail(err, n, "unit %s: %s", x->name, sub);
        else if (an_put(&g->number, x->name, strlen(x->name), idx)) rc = fail(err, n, "out of memory");
        else for (int k = 0; k < x->n_in; k++) { g->v[x->in[k]].last_use = idx; g->v[x->in[k]].readers++; }
    }
    for (int i = 0; !rc && i < g->n_out; i++) {
        g->out_name[i] = cfstr(CFArrayGetValueAtIndex(outs, i));
        CFDictionaryRef d = g->out_name[i] ? dget(net, g->out_name[i]) : NULL;
        char *b = d && CFGetTypeID(d) == CFDictionaryGetTypeID() ? cfstr(dget(d, "Bottom")) : NULL;
        g->out_value[i] = b ? find_value(g, b) : -1;
        free(b);
        if (g->out_value[i] < 0) rc = fail(err, n, "output %d source", i);
        else if ((dget(d, "OutputType") && !dstr_is(d, "OutputType", "Float16")) || (dint(d, "OutputInterleave", &g->out_row[i]) && g->out_row[i] != 1))
            rc = fail(err, n, "output %d type/interleave", i);
        else { g->v[g->out_value[i]].is_output = 1; g->out_bytes[i] = 2; g->out_row[i] = 0; dint(d, "OutputRowStride", &g->out_row[i]); dint(d, "OutputPlaneStride", &g->out_plane[i]); }
    }
    CFRelease(top);
    an_free(&g->number);
    if (rc) { ag_free(g); return NULL; }
    return g;
}

int ag_input_count(const AGGraph *g) { return g->n_in; }
int ag_output_count(const AGGraph *g) { return g->n_out; }
int ag_unit_count(const AGGraph *g) { return g->n_units; }
const char *ag_network_name(const AGGraph *g) { return g->net_name; }
AGPort ag_input(const AGGraph *g, int i)
{
    const Unit *x = &g->v[i];
    return (AGPort){x->name, x->c, x->h, x->w, g->in_row[i], g->in_plane[i], g->in_bytes[i], g->in_interleave[i]};
}
AGPort ag_output(const AGGraph *g, int i)
{
    const Unit *x = &g->v[g->out_value[i]];
    return (AGPort){g->out_name[i], x->c, x->h, x->w, g->out_row[i], g->out_plane[i], g->out_bytes[i], 1};
}
int ag_is_mil(const AGGraph *g) { return g->from_mil; }
int ag_from_cache(const AGGraph *g) { return g && g->from_cache; }
