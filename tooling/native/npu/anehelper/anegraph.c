// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "anegraph.h"
#include "anegraph_internal.h"

#include <Accelerate/Accelerate.h>
#include <CoreFoundation/CoreFoundation.h>
#include <fcntl.h>
#include <math.h>
#include <limits.h>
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

static char *cfstr(CFTypeRef s)
{
    if (!s || CFGetTypeID(s) != CFStringGetTypeID()) return NULL;
    CFIndex max = CFStringGetMaximumSizeForEncoding(CFStringGetLength(s), kCFStringEncodingUTF8) + 1;
    char *b = malloc((size_t)max);
    if (b && !CFStringGetCString(s, b, max, kCFStringEncodingUTF8)) { free(b); b = NULL; }
    return b;
}

static CFTypeRef dget(CFDictionaryRef d, const char *key)
{
    CFStringRef k = CFStringCreateWithCString(NULL, key, kCFStringEncodingUTF8);
    CFTypeRef v = d ? CFDictionaryGetValue(d, k) : NULL;
    CFRelease(k);
    return v;
}

static int dint(CFDictionaryRef d, const char *key, long long *out)
{
    CFTypeRef v = dget(d, key);
    if (!v || CFGetTypeID(v) != CFNumberGetTypeID()) return 0;
    return CFNumberGetValue(v, kCFNumberSInt64Type, out);
}

static int dstr_is(CFDictionaryRef d, const char *key, const char *want)
{
    CFTypeRef v = dget(d, key);
    char *s = cfstr(v);
    int eq = s && !strcmp(s, want);
    free(s);
    return eq;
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
    const int a = !t ? -1 : !strcmp(t, "Channel") ? 0 : !strcmp(t, "Height") ? 1 : !strcmp(t, "Width") ? 2 :
                  !strcmp(t, "Batch") ? 3 : !strcmp(t, "Depth") ? 4 : -1;
    free(t);
    return a;
}

static int find_value(const AGGraph *g, int upto, const char *name)
{
    for (int i = upto - 1; i >= 0; i--) if (!strcmp(g->v[i].name, name)) return i;
    return -1;
}

static int bottoms(const AGGraph *g, int self, CFDictionaryRef u, Unit *x, char *err, size_t n)
{
    CFTypeRef bt = dget(u, "Bottom");
    CFIndex count = 0;
    if (bt && CFGetTypeID(bt) == CFStringGetTypeID()) count = 1;
    else if (bt && CFGetTypeID(bt) == CFArrayGetTypeID()) count = CFArrayGetCount(bt);
    if (count < 1 || count > kMaxInputs) return fail(err, n, "unsupported Bottom");
    for (CFIndex i = 0; i < count; i++) {
        char *s = cfstr(CFGetTypeID(bt) == CFStringGetTypeID() ? bt : CFArrayGetValueAtIndex(bt, i));
        x->in[i] = s ? find_value(g, self, s) : -1;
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
        if (CFGetTypeID(d) != CFDictionaryGetTypeID() || !dstr_is(d, key, want)) return 0;
        const int a = axis_of(dget(d, "Coordinate"));
        if (a != 1 && a != 2) return 0;
        seen |= 1 << a;
    }
    return seen == 6;
}

// A present geometry attribute is data. Never silently use a default for an
// unrepresentable CFNumber, or truncate a wide integer before checking it.
static int optional_int(CFDictionaryRef d, const char *key, long long *v)
{
    return !dget(d, key) || dint(d, key, v);
}

static int pair(CFDictionaryRef p, const char *key, int *y, int *x)
{
    CFArrayRef list = dget(p, key);
    if (!list) return 0;
    if (CFGetTypeID(list) != CFArrayGetTypeID() || CFArrayGetCount(list) != 2) return -1;
    for (int i = 0; i < 2; i++) {
        CFNumberRef v = CFArrayGetValueAtIndex(list, i);
        int *dst = i ? x : y;
        if (CFGetTypeID(v) != CFNumberGetTypeID() || !CFNumberGetValue(v, kCFNumberIntType, dst) || *dst < 1) return -1;
    }
    return 0;
}

// Spatial coordinates are [height, width]. Window extent includes the gaps
// between taps. Keep products wide until all loop indices fit in an int.
static int window(CFDictionaryRef p, Unit *x, const Unit *a, long long kh, long long kw, int *dy, int *dx)
{
    long long pt = 0, pb = 0, pl = 0, pr = 0, kd = 1;
    x->sy = x->sx = *dy = *dx = 1;
    if (kh < 1 || kw < 1 || kh > INT_MAX || kw > INT_MAX ||
        pair(p, "Step", &x->sy, &x->sx) || pair(p, "Dilation", dy, dx) ||
        !optional_int(p, "KernelDepth", &kd) || kd != 1 ||
        !optional_int(p, "PadTop", &pt) || !optional_int(p, "PadBot", &pb) ||
        !optional_int(p, "PadLeft", &pl) || !optional_int(p, "PadRight", &pr) ||
        pt < 0 || pb < 0 || pl < 0 || pr < 0 || pt > INT_MAX || pb > INT_MAX || pl > INT_MAX || pr > INT_MAX) return -1;
    const long long h = a->h + pt + pb, w = a->w + pl + pr;
    const long long eh = (kh - 1) * *dy + 1, ew = (kw - 1) * *dx + 1;
    if (h > INT_MAX || w > INT_MAX || eh > h || ew > w ||
        (h - eh) / x->sy >= kMaxDim || (w - ew) / x->sx >= kMaxDim) return -1;
    x->kh = (int)eh; x->kw = (int)ew;
    x->h = (int)((h - eh) / x->sy + 1); x->w = (int)((w - ew) / x->sx + 1);
    x->pt = (int)pt; x->pb = (int)pb; x->pl = (int)pl; x->pr = (int)pr;
    return 0;
}

static int shape_ok(long long b, long long c, long long d, long long h, long long w)
{
    // Four dimensions fit in int64, five need a division before multiplication.
    return b > 0 && b <= kMaxDim && c > 0 && c <= kMaxDim && d > 0 && d <= kMaxDim &&
           h > 0 && h <= kMaxDim && w > 0 && w <= kMaxDim && b * c * d * h <= kMaxElems / w;
}

static int elements(const Unit *x)
{
    return x->batch * x->c * x->depth * x->h * x->w;
}

// Keep the original CHW axis numbers for the execution primitives.
static int extent(const Unit *x, int axis)
{
    const int dims[] = {x->c, x->h, x->w, x->batch, x->depth};
    return dims[axis];
}

static void set_extent(Unit *x, int axis, int size)
{
    int *const dims[] = {&x->c, &x->h, &x->w, &x->batch, &x->depth};
    *dims[axis] = size;
}

// Compiler annotations can occur on the unit, its parameters and axis records.
// Read the fields used by each operation, independently of dictionary size.
static int build_unit(AGGraph *g, int idx, CFDictionaryRef u, char *err, size_t n)
{
    Unit *x = &g->v[idx];
    if (!dstr_is(u, "OutputType", "Float16")) return fail(err, n, "output type");
    CFDictionaryRef p = dget(u, "Params");
    if (p && CFGetTypeID(p) != CFDictionaryGetTypeID()) return fail(err, n, "Params");
    if (bottoms(g, idx, u, x, err, n)) return -1;
    const int nb = x->n_in;
    const Unit *a = &g->v[x->in[0]], *b = nb == 2 ? &g->v[x->in[1]] : NULL;
    char *type = cfstr(dget(u, "Type"));
    char *sub = p ? cfstr(dget(p, "Type")) : NULL;
    int rc = 0;
    x->batch = a->batch; x->depth = a->depth;
    x->scale_s = 1.f; x->bias_s = 0.f;
    if (type && !strcmp(type, "Conv") && nb == 1) {
        long long cout = 0, kh = 0, kw = 0, ki = 0, ko = 0, groups = 1;
        x->kind = kConv;
        if (!sub || (strcmp(sub, "Conv") && strcmp(sub, "ChannelWiseConv"))) rc = fail(err, n, "Conv type %s", sub ? sub : "?");
        else if (!dstr_is(p, "KernelMode", "Dense") || dget(p, "KernelGroupReuse") == kCFBooleanTrue) rc = fail(err, n, "kernel mode");
        else if (dget(p, "PaddingMode") && !dstr_is(p, "PaddingMode", "Zero")) rc = fail(err, n, "padding mode");
        else if (!dint(u, "OutputChannels", &cout) || !dint(p, "KernelHeight", &kh) || !dint(p, "KernelWidth", &kw) ||
                 !dint(p, "KernelIndex", &ki) || !dint(p, "KernelOffset", &ko)) rc = fail(err, n, "Conv parameters");
        int dy, dx;
        if (!rc && (!optional_int(u, "NumGroups", &groups) || groups < 1 || cout < 1 || cout > kMaxDim ||
                    a->c % groups || cout % groups || window(p, x, a, kh, kw, &dy, &dx) ||
                    !shape_ok(a->batch, cout, a->depth, x->h, x->w)))
            rc = fail(err, n, "Conv geometry");
        if (!rc) {
            x->groups = (int)groups; x->cin = a->c; x->c = (int)cout;
            x->dy = dy; x->dx = dx;
            const int cg = a->c / x->groups;
            const long long channels = cout * cg;
            // The two executors share dense kernels. Materialize dilation once
            // while transposing file [out,in,y,x] to [y,x,out,in].
            if ((long long)x->kh * x->kw > kMaxElems / channels) rc = fail(err, n, "Conv kernel size");
            else {
                float *k = weights(g, ki, ko, channels * kh * kw, dget(p, "KernelType"), err, n);
                if (!k) rc = -1;
                else {
                    x->kernel = calloc((size_t)channels * x->kh * x->kw, sizeof(float));
                    if (!x->kernel) rc = fail(err, n, "out of memory");
                    else {
                        const int split = groups > 1 && (a->c != groups || cout != groups);
                        const long long block = split ? channels / groups : channels;
                        for (long long i = 0; i < channels; i++) for (int r = 0; r < kh; r++) for (int s = 0; s < kw; s++) {
                            const long long tap = (i / block * x->kh + r * dy) * x->kw + s * dx;
                            x->kernel[tap * block + i % block] = k[(i * kh + r) * kw + s];
                        }
                    }
                    free(k);
                }
            }
        }
    } else if (type && !strcmp(type, "GOC") && nb == 1) {
        x->kind = kGoc; x->c = a->c; x->h = a->h; x->w = a->w;
        CFDictionaryRef d = p ? dget(p, "BiasScaleGroupData") : NULL;
        long long cnt, off, ind;
        if (!d && !dget(p, "BiasScalar") && !dget(p, "ScaleScalar")) rc = fail(err, n, "GOC params");
        else if (d && CFGetTypeID(d) != CFDictionaryGetTypeID()) rc = fail(err, n, "GOC data");
        else if ((dget(p, "BiasScalar") && d && dget(d, "BiasCount")) || (dget(p, "ScaleScalar") && d && dget(d, "ScaleCount")))
            rc = fail(err, n, "GOC scalar and table for the same term");
        else {
            if (dget(p, "BiasScalar") && half_bits(p, "BiasScalar", &x->bias_s)) rc = fail(err, n, "scalar");
            if (!rc && dget(p, "ScaleScalar") && half_bits(p, "ScaleScalar", &x->scale_s)) rc = fail(err, n, "scalar");
            if (!rc && d && dget(d, "ScaleCount")) {
                if (!dint(d, "ScaleCount", &cnt) || (cnt != a->c && cnt != 1) || !dint(d, "ScaleOffset", &off) || !dint(d, "ScaleIndex", &ind)) rc = fail(err, n, "GOC scale count");
                else if (!(x->scale = weights(g, ind, off, cnt, dget(d, "ScaleType"), err, n))) rc = -1;
                else if (cnt == 1 && a->c != 1) { x->scale_s = x->scale[0]; free(x->scale); x->scale = NULL; }
            }
            if (!rc && d && dget(d, "BiasCount")) {
                if (!dint(d, "BiasCount", &cnt) || (cnt != a->c && cnt != 1) || !dint(d, "BiasOffset", &off) || !dint(d, "BiasIndex", &ind)) rc = fail(err, n, "GOC bias count");
                else if (!(x->bias = weights(g, ind, off, cnt, dget(d, "BiasType"), err, n))) rc = -1;
                else if (cnt == 1 && a->c != 1) { x->bias_s = x->bias[0]; free(x->bias); x->bias = NULL; }
            }
        }
        if (!rc && x->scale && !x->bias && x->bias_s != 0) {
            x->bias = malloc((size_t)a->c * sizeof(float));
            if (!x->bias) rc = fail(err, n, "out of memory");
            else for (int c = 0; c < a->c; c++) x->bias[c] = x->bias_s;
            x->bias_s = 0;
        }
    } else if (type && !strcmp(type, "ScaledElementWise") && nb == 2 && sub &&
               (!strcmp(sub, "Add") || !strcmp(sub, "Mult") || !strcmp(sub, "Max") || !strcmp(sub, "Min"))) {
        x->kind = kElt; x->sub = !strcmp(sub, "Add") ? kAdd : !strcmp(sub, "Mult") ? kMul : !strcmp(sub, "Max") ? kMax : kMin;
        if (dget(p, "Scale") && half_bits(p, "Scale", &x->scale_s)) rc = fail(err, n, "scalar");      // y = (a op b) * scale
        // every dimension equal, or 1 on one side
        if ((a->batch != b->batch && a->batch != 1 && b->batch != 1) ||
            (a->depth != b->depth && a->depth != 1 && b->depth != 1)) rc = fail(err, n, "elementwise shapes");
        x->batch = a->batch > b->batch ? a->batch : b->batch;
        x->depth = a->depth > b->depth ? a->depth : b->depth;
        if ((a->c != b->c && a->c != 1 && b->c != 1) || (a->h != b->h && a->h != 1 && b->h != 1) || (a->w != b->w && a->w != 1 && b->w != 1))
            rc = fail(err, n, "elementwise shapes");
        x->c = a->c > b->c ? a->c : b->c; x->h = a->h > b->h ? a->h : b->h; x->w = a->w > b->w ? a->w : b->w;
    } else if (type && !strcmp(type, "Neuron") && nb == 1 && sub) {
        x->kind = kNeuron; x->c = a->c; x->h = a->h; x->w = a->w;
        if (!strcmp(sub, "ClampedReLU")) {
            x->sub = kClamp;
            if (half_bits(p, "ReluMin", &x->lo) || half_bits(p, "ReluMax", &x->hi) || !(x->lo <= x->hi)) rc = fail(err, n, "Neuron params");
        } else if (!strcmp(sub, "ReLU")) x->sub = kRelu;
        else if (!strcmp(sub, "SigmoidHighPrecision") || !strcmp(sub, "Sigmoid")) x->sub = kSigmoid;
        else if (!strcmp(sub, "Rsqrt")) x->sub = kRsqrt;
        else if (!strcmp(sub, "Tanh")) x->sub = kTanh;
        else rc = fail(err, n, "Neuron params");
    } else if (type && !strcmp(type, "Reduction") && nb == 1 && sub &&
               (!strcmp(sub, "Avg") || !strcmp(sub, "Sum") || !strcmp(sub, "Max") || !strcmp(sub, "Min"))) {
        CFTypeRef dims = dget(p, "Dimension");
        x->kind = kReduce;
        x->sub = !strcmp(sub, "Avg") ? kAvg : !strcmp(sub, "Sum") ? kSum : !strcmp(sub, "Max") ? kPoolMax : kReduceMin;
        if (!dims || CFGetTypeID(dims) != CFArrayGetTypeID() || CFArrayGetCount(dims) < 1) rc = fail(err, n, "Reduction params");
        for (CFIndex i = 0; !rc && i < CFArrayGetCount(dims); i++) {
            const int ax = axis_of(CFArrayGetValueAtIndex(dims, i));
            if (ax < 0 || (x->axes & (1 << ax))) rc = fail(err, n, "Reduction params");
            else x->axes |= 1 << ax;
        }
        for (int ax = 0; ax < 5; ax++) set_extent(x, ax, (x->axes & (1 << ax)) ? 1 : extent(a, ax));
    } else if (type && !strcmp(type, "InputView") && nb == 1) {
        long long off = -1, size = 0;
        x->kind = kView; x->axis = axis_of(dget(p, "Dimension"));
        const int dim = x->axis < 0 ? 0 : extent(a, x->axis);
        if (x->axis < 0 || !dint(p, "Offset", &off) || !dint(p, "Size", &size)) rc = fail(err, n, "InputView params");
        else if (off < 0 || size < 1 || off > dim || size > dim - off) rc = fail(err, n, "view [%lld, +%lld) of %d", off, size, dim);
        else {
            x->off = (int)off;
            for (int ax = 0; ax < 5; ax++) set_extent(x, ax, ax == x->axis ? (int)size : extent(a, ax));
        }
    } else if (type && !strcmp(type, "Concat") && nb >= 2) {
        int total = 0;
        x->kind = kConcat; x->axis = axis_of(dget(p, "Dimension"));
        if (x->axis < 0) rc = fail(err, n, "Concat params");
        for (int i = 0; !rc && i < nb; i++) {
            const Unit *t = &g->v[x->in[i]];
            for (int ax = 0; ax < 5; ax++) if (ax != x->axis && extent(t, ax) != extent(a, ax)) rc = fail(err, n, "Concat shapes");
            total += extent(t, x->axis);
        }
        for (int ax = 0; ax < 5; ax++) set_extent(x, ax, ax == x->axis ? total : extent(a, ax));
    } else if (type && !strcmp(type, "Pooling") && nb == 1 && sub && (!strcmp(sub, "Avg") || !strcmp(sub, "Max"))) {
        long long kh = 0, kw = 0;
        x->kind = kPool; x->sub = !strcmp(sub, "Avg") ? kAvg : kPoolMax;
        if (dget(p, "PaddingMode") && !dstr_is(p, "PaddingMode", "Zero")) rc = fail(err, n, "padding mode");
        int dy, dx;
        if (!rc && (!dint(p, "KernelHeight", &kh) || !dint(p, "KernelWidth", &kw) ||
                    window(p, x, a, kh, kw, &dy, &dx) || (kh > 1 && dy != 1) || (kw > 1 && dx != 1) ||
                    kh * kw > INT_MAX)) rc = fail(err, n, "Pooling geometry");
        x->exclude_pad = dget(p, "AverageCountExcludePadding") == kCFBooleanTrue;
        x->c = a->c;
    } else if (type && !strcmp(type, "Resize") && nb == 1) {
        CFTypeRef fy = dget(p, "ScaleFactorY"), fx = dget(p, "ScaleFactorX");
        x->kind = kResize;
        x->sub = sampling_is(dget(p, "SamplingMethodInfo"), "SamplingMethod", "NearestNeighbor") ? kNearest : kLinear;
        if (!sampling_is(dget(p, "SamplingGridInfo"), "SamplingGridMode", "UnalignedCorners") ||
            (x->sub == kLinear && !sampling_is(dget(p, "SamplingMethodInfo"), "SamplingMethod", "Linear"))) rc = fail(err, n, "Resize sampling");
        else if (!fy || !fx || CFGetTypeID(fy) != CFNumberGetTypeID() || CFGetTypeID(fx) != CFNumberGetTypeID() ||
                 !CFNumberGetValue(fy, kCFNumberDoubleType, &x->fy) || !CFNumberGetValue(fx, kCFNumberDoubleType, &x->fx) ||
                 !(x->fy >= 0.01 && x->fy <= 64) || !(x->fx >= 0.01 && x->fx <= 64)) rc = fail(err, n, "Resize factors");
        else { x->c = a->c; x->h = (int)floor(a->h * x->fy + 1e-3); x->w = (int)floor(a->w * x->fx + 1e-3); }
    } else if (type && !strcmp(type, "MatrixMultiplication") && nb == 2) {
        // Matrices are [channel x width], one per row (height): out[c, h, w] = sum over k of a[c, h, k] * b[k, h, w].
        long long oc = a->c;
        x->kind = kMatMul;
        if (!optional_int(u, "OutputChannels", &oc) || a->batch != b->batch || a->depth != b->depth || a->w != b->c || a->h != b->h || oc != a->c) rc = fail(err, n, "MatrixMultiplication shapes");
        x->c = a->c; x->h = a->h; x->w = b->w;
    } else if (type && !strcmp(type, "Softmax") && nb == 1) {
        x->kind = kSoftmax; x->axis = axis_of(dget(p, "Dimension"));
        if (x->axis < 0) rc = fail(err, n, "Softmax params");
        x->c = a->c; x->h = a->h; x->w = a->w;
    } else if (type && !strcmp(type, "Padding") && nb == 1) {
        static const char *const amount[] = {"PadChannelFront", "PadChannelBack", "PadTop", "PadBot", "PadLeft", "PadRight", "PadBatchFront", "PadBatchBack", "PadFront", "PadBack"};
        long long v[10] = {0};
        CFTypeRef info = dget(p, "PaddingInfo"), bg = dget(p, "BackgroundValue");
        double fill = 0;
        x->kind = kPad;
        for (int i = 0; !rc && i < 10; i++)
            if (!optional_int(p, amount[i], &v[i]) || v[i] < 0 || v[i] > kMaxDim) rc = fail(err, n, "Padding amount");
        if (!rc && bg && (CFGetTypeID(bg) != CFNumberGetTypeID() || !CFNumberGetValue(bg, kCFNumberDoubleType, &fill))) rc = fail(err, n, "Padding fill");
        // Only filling with the background value is implemented: every padded axis must ask for it (or say nothing).
        for (CFIndex i = 0; !rc && info && CFGetTypeID(info) == CFArrayGetTypeID() && i < CFArrayGetCount(info); i++) {
            CFDictionaryRef e = CFArrayGetValueAtIndex(info, i);
            const int ax = e && CFGetTypeID(e) == CFDictionaryGetTypeID() ? axis_of(dget(e, "Coordinate")) : -1;
            if (ax >= 0 && (v[2 * ax] || v[2 * ax + 1]) && !dstr_is(e, "PaddingMode", "Background")) rc = fail(err, n, "Padding mode");
        }
        if (rc) { free(type); free(sub); return rc; }
        x->bf = (int)v[6]; x->bb = (int)v[7]; x->df = (int)v[8]; x->db = (int)v[9];
        x->batch += x->bf + x->bb; x->depth += x->df + x->db;
        x->cf = (int)v[0]; x->cb = (int)v[1]; x->pt = (int)v[2]; x->pb = (int)v[3]; x->pl = (int)v[4]; x->pr = (int)v[5]; x->lo = (float)fill;
        x->c = a->c + x->cf + x->cb; x->h = a->h + x->pt + x->pb; x->w = a->w + x->pl + x->pr;
    } else if (type && !strcmp(type, "Reshape") && nb == 1) {
        long long c = 0, h = 0, w = 0, bt = 0, dp = 0;
        x->kind = kReshape;
        if (!dint(p, "ReshapedChannel", &c) || !dint(p, "ReshapedHeight", &h) || !dint(p, "ReshapedWidth", &w) || !dint(p, "ReshapedBatch", &bt) ||
            !dint(p, "ReshapedDepth", &dp) || !shape_ok(bt, c, dp, h, w) ||
            bt * c * dp * h * w != elements(a)) rc = fail(err, n, "Reshape params");
        x->batch = (int)bt; x->depth = (int)dp; x->c = (int)c; x->h = (int)h; x->w = (int)w;
    } else if (type && !strcmp(type, "Transpose") && nb == 1) {
        CFTypeRef dims = dget(p, "TransposeDimensions");
        x->kind = kTranspose;
        for (int ax = 0; ax < 5; ax++) x->perm[ax] = ax;
        if (!dims || CFGetTypeID(dims) != CFArrayGetTypeID() || CFArrayGetCount(dims) < 1) rc = fail(err, n, "Transpose params");
        for (CFIndex i = 0; !rc && i < CFArrayGetCount(dims); i++) {
            CFDictionaryRef e = CFArrayGetValueAtIndex(dims, i);
            const int ok = e && CFGetTypeID(e) == CFDictionaryGetTypeID();
            const int dst = ok ? axis_of(dget(e, "TransposeDestinationDimension")) : -1, src = ok ? axis_of(dget(e, "TransposeSourceDimension")) : -1;
            if (dst < 0 || src < 0) rc = fail(err, n, "Transpose params");
            else x->perm[dst] = src;
        }
        int seen = 0;
        for (int ax = 0; !rc && ax < 5; ax++) {
            if (seen & (1 << x->perm[ax])) rc = fail(err, n, "Transpose is not a permutation");
            seen |= 1 << x->perm[ax];
            set_extent(x, ax, extent(a, x->perm[ax]));
        }
    } else {
        rc = fail(err, n, "unit kind %s/%s", type ? type : "?", sub ? sub : "-");
    }
    free(type); free(sub);
    if (!rc && !shape_ok(x->batch, x->c, x->depth, x->h, x->w))
        rc = fail(err, n, "tensor size");
    return rc;
}

static int build_constant(AGGraph *g, Unit *x, CFDictionaryRef d, char *err, size_t n)
{
    long long c = 0, h = 0, w = 0, il = 1, off = -1, index = -1, row = 0, plane = 0;
    x->kind = -2; x->last_use = -1; x->batch = x->depth = 1;
    if (!d || CFGetTypeID(d) != CFDictionaryGetTypeID() || !dint(d, "ConstantChannels", &c) || !dint(d, "ConstantHeight", &h) ||
        !dint(d, "ConstantWidth", &w) || !dint(d, "ConstantByteOffset", &off) || !dint(d, "ConstantIndex", &index) ||
        (dint(d, "ConstantInterleave", &il) && il != 1) || c < 1 || h < 1 || w < 1 || c > kMaxDim || h > kMaxDim || w > kMaxDim ||
        c * h * w > kMaxElems) return fail(err, n, "description");
    char *t = cfstr(dget(d, "ConstantType"));
    const long long item = t && !strcmp(t, "Float16") ? 2 : t && !strcmp(t, "Float32") ? 4 : 0;
    free(t);
    if (!item) return fail(err, n, "type");
    row = w * item;
    if (!optional_int(d, "ConstantRowStride", &row) || row < w * item || row > (1LL << 32)) return fail(err, n, "strides");
    plane = h * row;
    if (!optional_int(d, "ConstantPlaneStride", &plane) || plane < h * row || plane > (1LL << 40) ||
        off < 0 || off > LLONG_MAX - (c - 1) * plane - (h - 1) * row) return fail(err, n, "strides");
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

void ag_free(AGGraph *g)
{
    if (!g) return;
    Unit *source = g->source ? g->source : g->v;
    const int total = g->source ? g->n_source : g->n_in + g->n_const + g->n_units;
    for (int i = 0; source && i < total; i++) {
        free(source[i].name); free(source[i].kernel); free(source[i].scale); free(source[i].bias); free(source[i].data);
    }
    for (int i = 0; g->out_name && i < g->n_out; i++) free(g->out_name[i]);
    for (int i = 0; i < g->n_wf; i++) if (g->wf[i].base) munmap(g->wf[i].base, g->wf[i].size);
    free(g->source); free(g->v); free(g->out_value); free(g->out_name); free(g->out_row); free(g->out_plane); free(g->in_row); free(g->in_plane); free(g->in_bytes); free(g->in_interleave); free(g);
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

#include "anegraph_lower.h"

// The transport addresses consecutive planes using one pitch. A raw tensor
// can still be executed offline if the declared surface has gaps between
// batches or a different depth layout. Do not export a misleading pitch.
static void surface_layout(CFDictionaryRef d, const Unit *x, int input, int il, long long *row, long long *plane)
{
    long long r = 0, p = 0, bs = 0, ds = 0;
    const int planes = x->batch * x->c * x->depth / il;
    if (!dint(d, input ? "InputRowStride" : "OutputRowStride", &r) ||
        !dint(d, input ? "InputPlaneStride" : "OutputPlaneStride", &p) ||
        r < 1 || r > LLONG_MAX / x->h || p < r * x->h || p > LLONG_MAX / planes) return;
    if (x->depth > 1 && (il > 1 || !optional_int(d, input ? "InputDepthStride" : "OutputDepthStride", &ds) ||
                         (ds && ds != p))) return;
    if (x->batch > 1 && (!optional_int(d, input ? "InputBatchStride" : "OutputBatchStride", &bs) ||
                         (bs && bs != p * (planes / x->batch)))) return;
    *row = r; *plane = p;
}

AGGraph *ag_load(const char *dir, char *err, size_t n) { return ag_load_with(dir, NULL, NULL, err, n); }

AGGraph *ag_load_with(const char *dir, AGOpenWeights open_weights, void *ctx, char *err, size_t n)
{
    char path[1024];
    snprintf(path, sizeof path, "%s/net.plist", dir);
    int fd = open(path, O_RDONLY);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) || st.st_size <= 0 || st.st_size > (64 << 20)) { if (fd >= 0) close(fd); fail(err, n, "cannot read net.plist"); return NULL; }
    void *buf = malloc((size_t)st.st_size);
    ssize_t got = buf ? read(fd, buf, (size_t)st.st_size) : -1;
    close(fd);
    if (got != st.st_size) { free(buf); fail(err, n, "cannot read net.plist"); return NULL; }
    CFDataRef data = CFDataCreateWithBytesNoCopy(NULL, buf, st.st_size, kCFAllocatorNull);
    CFPropertyListRef top = CFPropertyListCreateWithData(NULL, data, kCFPropertyListImmutable, NULL, NULL);
    CFRelease(data); free(buf);
    AGGraph *g = calloc(1, sizeof *g);
    if (!g) { if (top) CFRelease(top); fail(err, n, "out of memory"); return NULL; }
    CFDictionaryRef net = NULL;
    CFArrayRef names = top && CFGetTypeID(top) == CFDictionaryGetTypeID() ? dget(top, "Networks") : NULL;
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
        g->in_bytes = calloc((size_t)g->n_in + 1, sizeof(int)); g->in_interleave = calloc((size_t)g->n_in + 1, sizeof(int));
        if (!g->v || !g->out_value || !g->out_name || !g->out_row || !g->out_plane || !g->in_row || !g->in_plane || !g->in_bytes || !g->in_interleave)
            rc = fail(err, n, "out of memory");
    }
    for (int i = 0; !rc && i < g->n_in; i++) {
        Unit *x = &g->v[i];
        x->kind = -1; x->last_use = -1;
        x->name = cfstr(CFArrayGetValueAtIndex(ins, i));
        CFDictionaryRef d = x->name ? dget(net, x->name) : NULL;
        long long c = 0, h = 0, w = 0, b = 1, dp = 1, il = 1;
        if (!d || CFGetTypeID(d) != CFDictionaryGetTypeID() || !dint(d, "InputChannels", &c) || !dint(d, "InputHeight", &h) || !dint(d, "InputWidth", &w) ||
            !optional_int(d, "BatchSize", &b) || !optional_int(d, "InputDepth", &dp) ||
            !shape_ok(b, c, dp, h, w)) rc = fail(err, n, "input %d description", i);
        else {
            // Float16 planes, or 8-bit pixels with the channels side by side (a pixel buffer); [C, H, W] either way.
            const int f16 = dstr_is(d, "InputType", "Float16"), u8 = dstr_is(d, "InputType", "UInt8");
            x->batch = (int)b; x->depth = (int)dp;
            if (!optional_int(d, "InputInterleave", &il) || !((f16 && il == 1) || (u8 && (il == 1 || il == c)))) rc = fail(err, n, "input %d batch/interleave/type", i);
            g->in_bytes[i] = u8 ? 1 : 2; g->in_interleave[i] = (int)il;
        }
        x->c = (int)c; x->h = (int)h; x->w = (int)w;
        if (!rc) surface_layout(d, x, 1, (int)il, &g->in_row[i], &g->in_plane[i]);
    }
    for (int i = 0; !rc && i < g->n_const; i++) {
        Unit *x = &g->v[g->n_in + i];
        char sub[200] = "";
        x->name = cfstr(CFArrayGetValueAtIndex(consts, i));
        if (!x->name) { x->kind = -2; rc = fail(err, n, "constant %d has no name", i); }
        else if (build_constant(g, x, dget(net, x->name), sub, sizeof sub)) rc = fail(err, n, "constant %s: %s", x->name, sub);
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
    }
    for (int i = 0; !rc && i < g->n_out; i++) {
        g->out_name[i] = cfstr(CFArrayGetValueAtIndex(outs, i));
        CFDictionaryRef d = g->out_name[i] ? dget(net, g->out_name[i]) : NULL;
        char *b = d && CFGetTypeID(d) == CFDictionaryGetTypeID() ? cfstr(dget(d, "Bottom")) : NULL;
        g->out_value[i] = b ? find_value(g, first + g->n_units, b) : -1;
        free(b);
        long long il = 1;
        if (g->out_value[i] < 0) rc = fail(err, n, "output %d source", i);
        else if ((dget(d, "OutputType") && !dstr_is(d, "OutputType", "Float16")) || !optional_int(d, "OutputInterleave", &il) || il != 1)
            rc = fail(err, n, "output %d type/interleave", i);
        else surface_layout(d, &g->v[g->out_value[i]], 0, 1, &g->out_row[i], &g->out_plane[i]);
    }
    if (!rc) rc = lower_graph(g, err, n);
    if (top) CFRelease(top);
    if (rc) { ag_free(g); return NULL; }
    return g;
}

int ag_input_count(const AGGraph *g) { return g->n_in; }
int ag_output_count(const AGGraph *g) { return g->n_out; }
int ag_unit_count(const AGGraph *g) { return g->n_source - g->n_in - g->n_const; }
const char *ag_network_name(const AGGraph *g) { return g->net_name; }
AGPort ag_input(const AGGraph *g, int i)
{
    const Unit *x = &g->v[i];
    return (AGPort){x->name, x->c, x->h, x->w, g->in_row[i], g->in_plane[i], g->in_bytes[i], g->in_interleave[i], x->batch, x->depth};
}
AGPort ag_output(const AGGraph *g, int i)
{
    const Unit *x = &g->v[g->out_value[i]];
    return (AGPort){g->out_name[i], x->c, x->h, x->w, g->out_row[i], g->out_plane[i], 2, 1, x->batch, x->depth};
}

static void round16(float *v, size_t n) { for (size_t i = 0; i < n; i++) v[i] = (float)(_Float16)v[i]; }

static int conv(const Unit *x, const Unit *a, const float *in, float *out)
{
    const int cg = x->cin / x->groups, N = x->h * x->w;
    const int direct = x->sy == 1 && x->sx == 1 && !x->pt && !x->pb && !x->pl && !x->pr;
    float *tap = (x->kh == 1 && x->kw == 1 && direct) ? NULL : malloc((size_t)x->cin * N * sizeof(float));
    if (!(x->kh == 1 && x->kw == 1 && direct) && !tap) return -1;
    memset(out, 0, (size_t)x->c * N * sizeof(float));
    // Do not evaluate zero-filled dilation gaps (in particular, 0 * infinity).
    for (int r = 0; r < x->kh; r += x->dy) for (int s = 0; s < x->kw; s += x->dx) {
        const float *src = in;
        if (tap) {
            for (int c = 0; c < x->cin; c++) for (int oy = 0; oy < x->h; oy++) {
                const int iy = oy * x->sy + r - x->pt;
                float *dst = tap + ((size_t)c * x->h + oy) * x->w;
                if (iy < 0 || iy >= a->h) { memset(dst, 0, (size_t)x->w * sizeof(float)); continue; }
                const float *row = in + ((size_t)c * a->h + iy) * a->w;
                for (int ox = 0; ox < x->w; ox++) { const int ix = ox * x->sx + s - x->pl; dst[ox] = (ix < 0 || ix >= a->w) ? 0.f : row[ix]; }
            }
            src = tap;
        }
        const float *k = x->kernel + (size_t)(r * x->kw + s) * x->c * cg;
        if (x->groups == 1) {
            cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasNoTrans, x->c, N, x->cin, 1.f, k, x->cin, src, N, 1.f, out, N);
        } else { // multiplier-one depthwise. General groups were split by convolution().
            for (int c = 0; c < x->c; c++) cblas_saxpy(N, k[c], src + (size_t)c * N, 1, out + (size_t)c * N, 1);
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
        // An all-padding max window keeps the max identity. An empty average contributes zero.
        out[((size_t)c * x->h + oy) * x->w + ox] =
            (float)(x->sub == kPoolMax ? acc : acc / (double)(x->exclude_pad ? (cnt ? cnt : 1) : x->kh * x->kw));
    }
}

// Linear resampling with aligned pixel centres: src = (dst + 0.5) / factor - 0.5, clamped to the edge.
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
            double src = (i + 0.5) / f - 0.5;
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

static int reduce(const Unit *x, const Unit *a, const float *in, float *out)
{
    const size_t no = (size_t)x->c * x->h * x->w;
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
                default: vvtanhf(y, pa, &m); break;
                }
                break; }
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
            case kPad:
                for (size_t j = 0; j < elems; j++) y[j] = x->lo;
                for (int c = 0; c < a->c; c++) for (int i2 = 0; i2 < a->h; i2++)
                    memcpy(y + ((size_t)(c + x->cf) * x->h + i2 + x->pt) * x->w + x->pl, pa + ((size_t)c * a->h + i2) * a->w, (size_t)a->w * sizeof(float));
                break;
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
        if (fp16) round16(y, elems);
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
