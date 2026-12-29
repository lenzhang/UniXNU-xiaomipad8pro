// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
#include "anenpu.h"

#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "AEEStdErr.h"
#include "anegraph_cpu.h"
#include "anegraph_internal.h"
#include "npu_skel_abi.h"
#include "remote.h"
#include "rpcmem.h"

// The arguments of one EXEC_GRAPH call. The skeleton does not write arguments 1 and 2 back to memory at the end of a
// graph (they are its constants and its working memory); it does for the ones after them.
enum { kPlan, kWeights, kWork, kInputs, kOutputs, kBuffers, kNear = kBuffers };      // kNear: in the DSP's own tightly coupled memory
enum { kMostTensors = 2048, kMostOps = 2048, kLine = 128, kGuard = 256 };
// What the skeleton's matrix product keeps for itself at the start of that memory; the rest holds intermediate tensors.
enum { kNearScratch = 4096 + 3840 * 1024 };

struct ANDevice {
    remote_handle64 handle;
    uint32_t near_bytes;                 // for intermediate tensors
    char about[160];
};

typedef struct { int place, first, last; uint64_t offset, bytes; } Tensor;       // first, last: the operations that use it

struct ANPlan {
    ANDevice *d;
    void *buffer[kBuffers];
    size_t bytes[kBuffers];
    int n_in, n_out, n_ops;
    size_t *in_at, *in_n, *out_at, *out_n;       // byte offsets and element counts per port
    double seconds;                              // of the last call
};

typedef struct {
    const AGGraph *g;
    x1e_npu_graph_tensor_t *t; Tensor *where; int n_t;
    x1e_npu_graph_op_t *op; int n_op;
    unsigned char *weights; size_t n_weights, room;
    int *value;                                  // per graph value: its tensor, -1 none yet
    int no_memory;
    char *err; size_t errlen;
} Build;

static int fail(char *err, size_t n, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static int fail(char *err, size_t n, const char *fmt, ...)
{
    if (err && n) { va_list ap; va_start(ap, fmt); vsnprintf(err, n, fmt, ap); va_end(ap); }
    return -1;
}

static size_t lined(size_t v) { return (v + kLine - 1) & ~(size_t)(kLine - 1); }

// ---- tensors and operations of a plan being made. Every tensor is float16 with dimensions [n][c][h][w].

static int tensor(Build *b, int place, uint64_t offset, int n, int c, int h, int w)
{
    const uint64_t bytes = 2ull * (uint64_t)n * (uint64_t)c * (uint64_t)h * (uint64_t)w;
    if (b->n_t == kMostTensors) return fail(b->err, b->errlen, "more than %d tensors", kMostTensors);
    if (!bytes || bytes > INT32_MAX || offset > INT32_MAX) return fail(b->err, b->errlen, "a tensor of %llu bytes", (unsigned long long)bytes);
    const int i = b->n_t++;
    b->t[i] = (x1e_npu_graph_tensor_t){.loc = X1E_NPU_TLOC_EXT_BUF, .dtype = X1E_NPU_DTYPE_FP16, .byte_size = (uint32_t)bytes, .dims = {(uint32_t)n, (uint32_t)c, (uint32_t)h, (uint32_t)w}};
    b->where[i] = (Tensor){.place = place, .first = -1, .last = -1, .offset = offset, .bytes = bytes};
    return i;
}
static int work(Build *b, int n, int c, int h, int w) { return tensor(b, kWork, 0, n, c, h, w); }

static uint16_t half(float f) { const _Float16 h = (_Float16)f; uint16_t u; memcpy(&u, &h, 2); return u; }

// A constant: returns where to put its float16 elements.
static uint16_t *constant(Build *b, int n, int c, int h, int w, int *id)
{
    if ((*id = tensor(b, kWeights, b->n_weights, n, c, h, w)) < 0) return NULL;
    const size_t bytes = lined((size_t)b->where[*id].bytes) + kLine;
    if (b->n_weights + bytes > b->room) {
        const size_t room = (b->n_weights + bytes) * 3 / 2;
        unsigned char *more = realloc(b->weights, room);
        if (!more) { b->no_memory = 1; fail(b->err, b->errlen, "out of memory"); return NULL; }
        b->weights = more; b->room = room;
    }
    uint16_t *at = (uint16_t *)(void *)(b->weights + b->n_weights);
    memset(at, 0, bytes);
    b->n_weights += bytes;
    return at;
}
static int scalar(Build *b, float v)
{
    int id;
    uint16_t *at = constant(b, 1, 1, 1, 1, &id);
    if (!at) return -1;
    *at = half(v);
    return id;
}

static x1e_npu_graph_op_t *emit(Build *b, int opcode, int out, int n_in, const int *in)
{
    if (b->n_op == kMostOps) { fail(b->err, b->errlen, "more than %d operations", kMostOps); return NULL; }
    if (out < 0) return NULL;
    for (int i = 0; i < n_in; i++) if (in[i] < 0) return NULL;
    x1e_npu_graph_op_t *o = &b->op[b->n_op];
    *o = (x1e_npu_graph_op_t){.opcode = (uint16_t)opcode, .n_inputs = (uint16_t)n_in, .in = {0xffff, 0xffff, 0xffff, 0xffff}, .out = (uint16_t)out};
    for (int i = 0; i <= n_in; i++) {
        const int id = i < n_in ? in[i] : out;
        if (i < n_in) o->in[i] = (uint16_t)id;
        if (b->where[id].first < 0) b->where[id].first = b->n_op;
        b->where[id].last = b->n_op;
    }
    b->n_op++;
    return o;
}
#define PUT(o, ...) do { const uint32_t p_[] = {__VA_ARGS__}; memcpy((o)->p, p_, sizeof p_); } while (0)

static int binary(Build *b, int kind, int x, int y, int out)
{
    const uint32_t *p = b->t[x].dims, *q = b->t[y].dims, *r = b->t[out].dims;
    const int same = !memcmp(p, r, 16) && !memcmp(q, r, 16), one = !memcmp(p, r, 16) && b->t[y].byte_size == 2;
    x1e_npu_graph_op_t *o = emit(b, X1E_NPU_GOP_BINARY_EW, out, 2, (int[]){x, y});
    if (!o) return -1;
    PUT(o, (uint32_t)kind, same ? 0u : one ? 1u : 4u);
    return 0;
}

static int copy(Build *b, int from, int to) { return emit(b, X1E_NPU_GOP_RESHAPE_CPY, to, 1, &from) ? 0 : -1; }

// out[i0][i1][i2][i3] takes its dimension k from dimension order[k] of x
static int transpose(Build *b, int x, const uint32_t d[4], const int order[4], int out)
{
    x1e_npu_graph_op_t *o = emit(b, X1E_NPU_GOP_TRANSPOSE, out, 1, &x);
    if (!o) return -1;
    PUT(o, d[0], d[1], d[2], d[3], (uint32_t)order[0], (uint32_t)order[1], (uint32_t)order[2], (uint32_t)order[3]);
    return 0;
}

static int pad(Build *b, int x, int mode, float value, int front, int top, int left, int out)
{
    const uint32_t *d = b->t[x].dims;
    uint32_t bits;
    memcpy(&bits, &value, 4);
    x1e_npu_graph_op_t *o = emit(b, X1E_NPU_GOP_PAD, out, 1, &x);
    if (!o) return -1;
    PUT(o, (uint32_t)mode, bits, d[0], d[1], d[2], d[3], 0, (uint32_t)front, (uint32_t)top, (uint32_t)left);
    return 0;
}

// ---- one unit

// y = (x + bias) * scale of a unit, per channel: gain[c] and offset[c] of y = x * gain + offset
static float gain(const Unit *x, int c) { return (x->scale ? x->scale[c] : 1.f) * x->scale_s; }
static float offset(const Unit *x, int c) { return ((x->bias ? x->bias[c] : 0.f) + x->bias_s) * gain(x, c); }

// The unit that alone reads this one, if it can be computed in the same step. The engine does the same with a
// convolution and its scale and bias: the raw sum (an 8-bit kernel's easily passes 65504) never becomes a float16 value.
static const Unit *joined(const AGGraph *g, const Unit *x, int kind, int sub)
{
    if (x->readers != 1 || x->is_output || x->last_use < 0) return NULL;
    const Unit *next = &g->v[x->last_use];
    return next->kind == kind && next->n_in == 1 && (sub < 0 || next->sub == sub) ? next : NULL;
}

static int conv(Build *b, const Unit *x, int in, int out, const Unit *goc, int relu)
{
    const Unit *a = &b->g->v[x->in[0]];
    const int cg = x->cin / x->groups, kh = (x->kh - 1) * x->dy + 1, kw = (x->kw - 1) * x->dx + 1;      // a dilated kernel with its zeros
    if ((int64_t)cg * kh * kw > 1 << 16) return fail(b->err, b->errlen, "unit %s: a kernel of %d x %d x %d", x->name, cg, kh, kw);
    int id[3] = {in, -1, -1};
    uint16_t *k = constant(b, x->c, cg, kh, kw, &id[1]);
    if (!k) return -1;
    // ours [kh][kw][cout][cin / groups] -> the skeleton's [cout][cin / groups][kh][kw]
    for (int o = 0; o < x->c; o++) {
        const float s = goc ? gain(goc, o) : 1.f;
        for (int i = 0; i < cg; i++) for (int r = 0; r < x->kh; r++) for (int c = 0; c < x->kw; c++)
            k[(((size_t)o * cg + i) * kh + r * x->dy) * kw + c * x->dx] = half(s * x->kernel[(((size_t)r * x->kw + c) * x->c + o) * cg + i]);
    }
    int some = 0;
    for (int o = 0; goc && o < x->c; o++) some |= offset(goc, o) != 0.f;
    if (some) {
        uint16_t *t = constant(b, 1, x->c, 1, 1, &id[2]);
        if (!t) return -1;
        for (int o = 0; o < x->c; o++) t[o] = half(offset(goc, o));
    }
    x1e_npu_graph_op_t *o = emit(b, X1E_NPU_GOP_CONV2D_F16, out, some ? 3 : 2, id);
    if (!o) return -1;
    if (relu) o->act = X1E_NPU_ACT_RELU;
    // The skeleton takes one padding per direction, before the data; what is after it follows from the output's shape.
    if (x->pt != x->pb || x->pl != x->pr || (a->h + 2 * x->pt - kh) / x->sy + 1 != x->h || (a->w + 2 * x->pl - kw) / x->sx + 1 != x->w) o->flags = X1E_NPU_CONV_FLAG_EXPLICIT_HW;
    PUT(o, 1, (uint32_t)x->cin, (uint32_t)a->h, (uint32_t)a->w, (uint32_t)x->c, (uint32_t)kh, (uint32_t)kw, (uint32_t)x->sy, (uint32_t)x->sx, (uint32_t)x->pt, (uint32_t)x->pl, (uint32_t)x->groups);
    return 0;
}

static int per_channel(Build *b, const Unit *x, int in, int out)
{
    int some_gain = 0, some_offset = 0, gains = -1, offsets = -1;
    for (int c = 0; c < x->c; c++) { some_gain |= gain(x, c) != 1.f; some_offset |= offset(x, c) != 0.f; }
    if (!some_gain && !some_offset) return copy(b, in, out);
    for (int k = 0; k < 2; k++) if (k ? some_offset : some_gain) {
        uint16_t *t = constant(b, 1, x->c, 1, 1, k ? &offsets : &gains);
        if (!t) return -1;
        for (int c = 0; c < x->c; c++) t[c] = half(k ? offset(x, c) : gain(x, c));
    }
    const int middle = some_gain && some_offset ? work(b, 1, x->c, x->h, x->w) : out;
    if (middle < 0 || (some_gain && binary(b, X1E_NPU_BIN_MUL, in, gains, middle))) return -1;
    return some_offset ? binary(b, X1E_NPU_BIN_ADD, some_gain ? middle : in, offsets, out) : 0;
}

static int reduce(Build *b, const Unit *x, const Unit *a, int in, int out)
{
    // Runs of neighbouring axes go in one step: [outer][length][inner].
    const int kind = x->sub == kPoolMax ? X1E_NPU_RED_MAX : x->sub == kSum ? X1E_NPU_RED_SUM : X1E_NPU_RED_MEAN;
    int d[3] = {a->c, a->h, a->w}, from = in;
    for (int axis = 0; axis < 3;) {
        if (!(x->axes >> axis & 1)) { axis++; continue; }
        int end = axis, outer = 1, length = 1, inner = 1;
        while (end < 3 && x->axes >> end & 1) length *= d[end++];
        for (int k = 0; k < axis; k++) outer *= d[k];
        for (int k = end; k < 3; k++) inner *= d[k];
        for (int k = axis; k < end; k++) d[k] = 1;
        const int last = !(x->axes >> end), to = last ? out : work(b, 1, d[0], d[1], d[2]);
        x1e_npu_graph_op_t *o = emit(b, X1E_NPU_GOP_REDUCE, to, 1, &from);
        if (!o) return -1;
        PUT(o, (uint32_t)kind, (uint32_t)outer, (uint32_t)length, (uint32_t)inner);
        if (last) return 0;
        from = to; axis = end;
    }
    return copy(b, from, out);
}

static int concat(Build *b, const Unit *x, int out)
{
    // The skeleton joins four at a time.
    int id[kMaxInputs], n = x->n_in;
    for (int i = 0; i < n; i++) id[i] = b->value[x->in[i]];
    while (n > 0) {
        int joined_n = 0;
        for (int i = 0; i < n; i += 4) {
            const int k = n - i < 4 ? n - i : 4;
            if (k == 1 && n > 4) { id[joined_n++] = id[i]; continue; }
            uint32_t d[4], outer = 1, inner = 1;
            memcpy(d, b->t[id[i]].dims, sizeof d);
            for (int j = 1; j < k; j++) d[1 + x->axis] += b->t[id[i + j]].dims[1 + x->axis];
            for (int j = 0; j < 4; j++) *(j < 1 + x->axis ? &outer : &inner) *= j == 1 + x->axis ? 1 : d[j];
            const int to = n <= 4 ? out : work(b, 1, (int)d[1], (int)d[2], (int)d[3]);
            x1e_npu_graph_op_t *o = emit(b, X1E_NPU_GOP_CONCAT, to, k, &id[i]);
            if (!o) return -1;
            PUT(o, (uint32_t)(1 + x->axis), outer, inner);
            id[joined_n++] = to;
        }
        if (n <= 4) return 0;
        n = joined_n;
    }
    return -1;
}

static int pool(Build *b, const Unit *x, const Unit *a, int in, int out)
{
    // The skeleton's average leaves padding out of the count and pads both sides alike; anything else is padded first.
    const int even = x->pt == x->pb && x->pl == x->pr, none = !(x->pt | x->pb | x->pl | x->pr), max = x->sub == kPoolMax;
    int pt = x->pt, pl = x->pl, h = a->h, w = a->w;
    if (!none && !(even && (max || x->exclude_pad))) {
        if (!max && x->exclude_pad) return fail(b->err, b->errlen, "unit %s: an average without its uneven padding", x->name);
        h += x->pt + x->pb; w += x->pl + x->pr;
        const int wide = work(b, 1, a->c, h, w);
        if (wide < 0 || pad(b, in, X1E_NPU_PAD_CONST, max ? -65504.f : 0.f, 0, x->pt, x->pl, wide)) return -1;
        in = wide; pt = pl = 0;
    }
    if ((h + 2 * pt - x->kh) / x->sy + 1 != x->h || (w + 2 * pl - x->kw) / x->sx + 1 != x->w) return fail(b->err, b->errlen, "unit %s: a pooling window that ends outside", x->name);
    x1e_npu_graph_op_t *o = emit(b, X1E_NPU_GOP_POOL, out, 1, &in);
    if (!o) return -1;
    PUT(o, max ? X1E_NPU_POOL_MAX : X1E_NPU_POOL_AVG, 1, (uint32_t)a->c, (uint32_t)h, (uint32_t)w, (uint32_t)x->kh, (uint32_t)x->kw, (uint32_t)x->sy, (uint32_t)x->sx, (uint32_t)pt, (uint32_t)pl);
    return 0;
}

static int resize(Build *b, const Unit *x, const Unit *a, int in, int out)
{
    // The skeleton goes by the two sizes, not by a factor, and has no grid with the first samples aligned.
    if (x->grid == kAsymmetric && x->sub != kNearest) return fail(b->err, b->errlen, "unit %s: resize grid", x->name);
    if (x->sub == kNearest) {
        if (x->h % a->h || x->w % a->w || fabs(x->fy * a->h - x->h) > 1e-6 || fabs(x->fx * a->w - x->w) > 1e-6) return fail(b->err, b->errlen, "unit %s: the nearest element at a factor of %g x %g", x->name, x->fy, x->fx);
    } else if (x->grid == kAlignCorners) {
        if ((x->h == 1 && a->h > 1) || (x->w == 1 && a->w > 1)) return fail(b->err, b->errlen, "unit %s: aligned corners of one element", x->name);
    } else if (fabs(x->fy * a->h - x->h) > 1e-6 || fabs(x->fx * a->w - x->w) > 1e-6) return fail(b->err, b->errlen, "unit %s: a factor of %g x %g that is not the ratio of the sizes", x->name, x->fy, x->fx);
    x1e_npu_graph_op_t *o = emit(b, X1E_NPU_GOP_RESIZE, out, 1, &in);
    if (!o) return -1;
    PUT(o, x->sub == kNearest, 1, (uint32_t)a->c, (uint32_t)a->h, (uint32_t)a->w, (uint32_t)x->h, (uint32_t)x->w, x->sub != kNearest && x->grid == kAlignCorners);
    return 0;
}

// out[c][h][w] = sum over k of p[c][h][k] * q[k][h][w]
static int matmul(Build *b, const Unit *x, const Unit *a, const Unit *u, int p, int q, int out)
{
    const uint32_t rows = (uint32_t)a->c, inner = (uint32_t)a->w, cols = (uint32_t)u->w, sets = (uint32_t)x->h;
    if (sets > 1) {                              // one product per h: it becomes the outermost dimension
        const int order[4] = {0, 2, 1, 3}, p2 = work(b, 1, (int)sets, (int)rows, (int)inner), q2 = work(b, 1, (int)sets, (int)inner, (int)cols), r2 = work(b, 1, (int)sets, (int)rows, (int)cols);
        if (p2 < 0 || q2 < 0 || r2 < 0 || transpose(b, p, (uint32_t[]){1, rows, sets, inner}, order, p2) || transpose(b, q, (uint32_t[]){1, inner, sets, cols}, order, q2)) return -1;
        x1e_npu_graph_op_t *o = emit(b, X1E_NPU_GOP_MATMUL_BATCH, r2, 2, (int[]){p2, q2});
        if (!o) return -1;
        PUT(o, sets, rows, cols, inner);
        return transpose(b, r2, (uint32_t[]){1, sets, rows, cols}, order, out);
    }
    x1e_npu_graph_op_t *o = emit(b, X1E_NPU_GOP_GEMM_F16, out, 2, (int[]){p, q});
    if (!o) return -1;
    PUT(o, rows, cols, inner);
    return 0;
}

static int neuron(Build *b, const Unit *x, int in, int out)
{
    if (x->sub == kClamp) {
        const int middle = work(b, 1, x->c, x->h, x->w), hi = scalar(b, x->hi), lo = scalar(b, x->lo);
        return middle < 0 || hi < 0 || lo < 0 || binary(b, X1E_NPU_BIN_MIN, in, hi, middle) || binary(b, X1E_NPU_BIN_MAX, middle, lo, out) ? -1 : 0;
    }
    if (x->sub == kReplace) {                    // where the comparison gave 1 the new value, else the old one
        const int same = work(b, 1, x->c, x->h, x->w), what = scalar(b, x->lo), with = scalar(b, x->hi);
        x1e_npu_graph_op_t *o = same < 0 || what < 0 || with < 0 ? NULL : emit(b, X1E_NPU_GOP_CMP_SELECT, same, 2, (int[]){in, what});
        if (!o) return -1;
        PUT(o, X1E_NPU_CMP_EQ);
        if (!(o = emit(b, X1E_NPU_GOP_CMP_SELECT, out, 3, (int[]){same, with, in}))) return -1;
        PUT(o, X1E_NPU_CMP_SELECT);
        return 0;
    }
    static const uint16_t act[] = {[kRelu] = X1E_NPU_ACT_RELU, [kSigmoid] = X1E_NPU_ACT_SIGMOID, [kTanh] = X1E_NPU_ACT_TANH, [kRsqrt] = X1E_NPU_ACT_RSQRT, [kExp] = X1E_NPU_ACT_EXP, [kGelu] = X1E_NPU_ACT_GELU};
    x1e_npu_graph_op_t *o = emit(b, X1E_NPU_GOP_UNARY_ACT, out, 1, &in);
    if (!o) return -1;
    o->act = act[x->sub];
    return 0;
}

static int unit(Build *b, const Unit *x, int out)
{
    const Unit *a = &b->g->v[x->in[0]], *u = x->n_in > 1 ? &b->g->v[x->in[1]] : NULL;
    const int in = b->value[x->in[0]], in2 = u ? b->value[x->in[1]] : -1;
    const uint32_t d[4] = {1, (uint32_t)a->c, (uint32_t)a->h, (uint32_t)a->w};
    x1e_npu_graph_op_t *o;
    switch (x->kind) {
    case kGoc: return per_channel(b, x, in, out);
    case kElt: {
        static const int kind[] = {[kAdd] = X1E_NPU_BIN_ADD, [kMul] = X1E_NPU_BIN_MUL, [kMax] = X1E_NPU_BIN_MAX, [kMin] = X1E_NPU_BIN_MIN, [kSub] = X1E_NPU_BIN_SUB, [kDiv] = X1E_NPU_BIN_DIV};
        if (x->scale_s == 1.f) return binary(b, kind[x->sub], in, in2, out);
        const int middle = work(b, 1, x->c, x->h, x->w), s = scalar(b, x->scale_s);
        return middle < 0 || s < 0 || binary(b, kind[x->sub], in, in2, middle) || binary(b, X1E_NPU_BIN_MUL, middle, s, out) ? -1 : 0; }
    case kNeuron: return neuron(b, x, in, out);
    case kReduce: return reduce(b, x, a, in, out);
    case kView:
        if (!(o = emit(b, X1E_NPU_GOP_SLICE, out, 1, &in))) return -1;
        PUT(o, d[0], d[1], d[2], d[3], 0, x->axis == 0 ? (uint32_t)x->off : 0, x->axis == 1 ? (uint32_t)x->off : 0, x->axis == 2 ? (uint32_t)x->off : 0, 1, 1, 1, 1);
        return 0;
    case kConcat: return concat(b, x, out);
    case kPool: return pool(b, x, a, in, out);
    case kResize: return resize(b, x, a, in, out);
    case kPad: return pad(b, in, x->sub == kFill ? X1E_NPU_PAD_CONST : x->sub == kReflect ? X1E_NPU_PAD_REFLECT : X1E_NPU_PAD_REPLICATE, x->lo, x->cf, x->pt, x->pl, out);
    case kReshape: return copy(b, in, out);
    case kTranspose: return transpose(b, in, d, (int[]){0, 1 + x->perm[0], 1 + x->perm[1], 1 + x->perm[2]}, out);
    case kMatMul: return matmul(b, x, a, u, in, in2, out);
    case kSoftmax:
        if (!(o = emit(b, X1E_NPU_GOP_SOFTMAX, out, 1, &in))) return -1;
        PUT(o, d[1 + x->axis], x->axis == 0 ? 1 : x->axis == 1 ? d[1] : d[1] * d[2], x->axis == 0 ? d[2] * d[3] : x->axis == 1 ? d[3] : 1);
        return 0;
    case kNorm: {
        uint32_t eps;
        memcpy(&eps, &x->lo, 4);
        if (!(o = emit(b, X1E_NPU_GOP_NORM, out, 1, &in))) return -1;
        PUT(o, X1E_NPU_NORM_LAYER, eps, d[3]);
        return 0; }
    default: return fail(b->err, b->errlen, "unit %s: no such operation on the DSP (kind %d)", x->name, x->kind);
    }
}

// ---- the whole program

// Where the intermediate tensors live: each keeps its place from the operation that writes it to the last one that reads it.
// The largest gain is in the memory next to the units; what does not fit there goes to the working buffer.
static int place_all(Build *b, uint32_t near_bytes, uint64_t *near_used, uint64_t *work_used)
{
    *near_used = *work_used = 0;
    for (int i = 0; i < b->n_t; i++) {
        Tensor *t = &b->where[i];
        if (t->place != kWork) continue;
        if (t->first < 0) { t->offset = 0; continue; }
        const uint64_t need = lined((size_t)t->bytes) + kLine;
        for (int near = near_bytes ? 1 : 0; near >= 0; near--) {
            uint64_t at = 0;
            for (int again = 1; again;) {        // the lowest place that no tensor in use at the same time holds
                again = 0;
                for (int k = 0; k < i; k++) {
                    const Tensor *o = &b->where[k];
                    if (o->place != (near ? kNear : kWork) || o->first < 0 || o->last < t->first || t->last < o->first) continue;
                    const uint64_t end = o->offset + lined((size_t)o->bytes) + kLine;
                    if (o->offset < at + need && at < end) { at = end; again = 1; }
                }
            }
            if (near && at + need > near_bytes) continue;
            t->offset = at;
            if (near) t->place = kNear;
            uint64_t *used = near ? near_used : work_used;
            if (at + need > *used) *used = at + need;
            break;
        }
    }
    return *work_used > INT32_MAX ? fail(b->err, b->errlen, "%llu MB of intermediate tensors", (unsigned long long)(*work_used >> 20)) : 0;
}

static int translate(Build *b, ANPlan *p)
{
    const AGGraph *g = b->g;
    const int first = g->n_in + g->n_const, total = first + g->n_units;
    size_t at = 0;
    for (int i = 0; i < g->n_in; i++) {
        const Unit *x = &g->v[i];
        p->in_at[i] = at; p->in_n[i] = (size_t)x->c * x->h * x->w;
        if ((b->value[i] = tensor(b, kInputs, at, 1, x->c, x->h, x->w)) < 0) return -1;
        at += lined(p->in_n[i] * 2) + kLine;
    }
    p->bytes[kInputs] = at + kGuard;
    for (int i = g->n_in; i < first; i++) {
        const Unit *x = &g->v[i];
        uint16_t *t = x->last_use < 0 && !x->is_output ? NULL : constant(b, 1, x->c, x->h, x->w, &b->value[i]);
        if (!t) { if (x->last_use < 0 && !x->is_output) continue; return -1; }
        for (size_t k = 0; k < (size_t)x->c * x->h * x->w; k++) t[k] = half(x->data[k]);
    }
    at = 0;
    for (int i = 0; i < g->n_out; i++) {
        const Unit *x = &g->v[g->out_value[i]];
        p->out_at[i] = at; p->out_n[i] = (size_t)x->c * x->h * x->w;
        at += lined(p->out_n[i] * 2) + kLine;
    }
    p->bytes[kOutputs] = at + kGuard;
    for (int i = first; i < total; i++) {
        const Unit *x = &g->v[i];
        if (b->value[i] >= 0) continue;                                  // computed with the unit before it
        const Unit *goc = NULL, *relu = NULL, *end = x;
        if (x->kind == kConv) {
            if ((goc = joined(g, end, kGoc, -1))) end = goc;
            if ((relu = joined(g, end, kNeuron, kRelu))) end = relu;
        }
        // The first output with this value is written in place.
        int port = -1;
        for (int k = g->n_out - 1; k >= 0; k--) if (&g->v[g->out_value[k]] == end) port = k;
        const int out = port >= 0 ? tensor(b, kOutputs, p->out_at[port], 1, x->c, x->h, x->w) : work(b, 1, x->kind == kConv ? end->c : x->c, x->h, x->w);
        if (out < 0) return -1;
        if (x->kind == kConv ? conv(b, x, b->value[x->in[0]], out, goc, relu != NULL) : unit(b, x, out)) return -1;
        b->value[i] = out;
        if (goc) b->value[goc - g->v] = out;
        if (relu) b->value[relu - g->v] = out;
    }
    for (int i = 0; i < g->n_out; i++) {
        const int from = b->value[g->out_value[i]];
        if (b->where[from].place == kOutputs && b->where[from].offset == p->out_at[i]) continue;
        const Unit *x = &g->v[g->out_value[i]];
        const int to = tensor(b, kOutputs, p->out_at[i], 1, x->c, x->h, x->w);
        if (to < 0 || copy(b, from, to)) return -1;
    }
    return 0;
}

ANPlan *np_build(ANDevice *d, const AGGraph *g, int *no_memory, char *err, size_t n)
{
    const int total = g->n_in + g->n_const + g->n_units;
    ANPlan *p = calloc(1, sizeof *p);
    Build b = {.g = g, .err = err, .errlen = n};
    uint64_t near_used = 0, work_used = 0;
    *no_memory = 0;
    if (n) err[0] = 0;
    b.t = calloc(kMostTensors, sizeof *b.t); b.where = calloc(kMostTensors, sizeof *b.where); b.op = calloc(kMostOps, sizeof *b.op);
    b.value = malloc(((size_t)total + 1) * sizeof *b.value);
    if (p) {
        p->d = d; p->n_in = g->n_in; p->n_out = g->n_out;
        p->in_at = calloc((size_t)g->n_in + 1, sizeof(size_t)); p->in_n = calloc((size_t)g->n_in + 1, sizeof(size_t));
        p->out_at = calloc((size_t)g->n_out + 1, sizeof(size_t)); p->out_n = calloc((size_t)g->n_out + 1, sizeof(size_t));
    }
    if (!p || !b.t || !b.where || !b.op || !b.value || !p->in_at || !p->in_n || !p->out_at || !p->out_n) { b.no_memory = 1; fail(err, n, "out of memory"); goto bad; }
    for (int i = 0; i < total; i++) b.value[i] = -1;
    if (translate(&b, p) || place_all(&b, d->near_bytes, &near_used, &work_used)) goto bad;

    const size_t head = sizeof(x1e_npu_graph_hdr_t), tensors = (size_t)b.n_t * sizeof *b.t, ops = (size_t)b.n_op * sizeof *b.op;
    p->n_ops = b.n_op;
    p->bytes[kPlan] = head + tensors + ops;
    p->bytes[kWeights] = b.n_weights + kGuard;
    p->bytes[kWork] = (size_t)work_used + kGuard;
    for (int i = 0; i < b.n_t; i++) {
        b.t[i].loc = b.where[i].place == kNear ? X1E_NPU_TLOC_VTCM_ARENA : X1E_NPU_TLOC_EXT_BUF;
        b.t[i].ext_idx = b.where[i].place == kNear ? 0 : (uint32_t)b.where[i].place;
        b.t[i].byte_offset = (uint32_t)b.where[i].offset;
    }
    for (int i = 0; i < kBuffers; i++) {
        p->buffer[i] = rpcmem_alloc2(RPCMEM_HEAP_ID_SYSTEM, RPCMEM_DEFAULT_FLAGS, p->bytes[i]);
        if (!p->buffer[i]) { b.no_memory = 1; fail(err, n, "no DMA memory for %zu bytes", p->bytes[i]); goto bad; }
        if (i != kPlan && i != kWeights) memset(p->buffer[i], 0, p->bytes[i]);
    }
    const x1e_npu_graph_hdr_t h = {.magic = X1E_NPU_GRAPH_MAGIC, .version = 1, .n_tensors = (uint32_t)b.n_t, .n_ops = (uint32_t)b.n_op, .arena_bytes = (uint32_t)near_used};
    memcpy(p->buffer[kPlan], &h, head);
    memcpy((char *)p->buffer[kPlan] + head, b.t, tensors);
    memcpy((char *)p->buffer[kPlan] + head + tensors, b.op, ops);
    if (b.n_weights) memcpy(p->buffer[kWeights], b.weights, b.n_weights);
    memset((char *)p->buffer[kWeights] + b.n_weights, 0, kGuard);
    goto done;
bad:
    *no_memory = b.no_memory;
    if (n && !err[0]) fail(err, n, "not translated");
    np_free(p);
    p = NULL;
done:
    free(b.t); free(b.where); free(b.op); free(b.value); free(b.weights);
    return p;
}

void np_free(ANPlan *p)
{
    if (!p) return;
    for (int i = 0; i < kBuffers; i++) if (p->buffer[i]) rpcmem_free(p->buffer[i]);
    free(p->in_at); free(p->in_n); free(p->out_at); free(p->out_n);
    free(p);
}

size_t np_bytes(const ANPlan *p) { size_t s = 0; for (int i = 0; p && i < kBuffers; i++) s += p->bytes[i]; return s; }
int np_operations(const ANPlan *p) { return p->n_ops; }
void np_ports(const ANPlan *p, int *n_in, int *n_out) { if (n_in) *n_in = p->n_in; if (n_out) *n_out = p->n_out; }
double np_seconds(const ANPlan *p) { return p->seconds; }

// ---- the disk cache's payload: the plan and weights buffers, and what np_run needs to find the tensors in them

enum { kNPMagic = 0x43504e41, kNPVersion = 1 };      // "ANPC"
typedef struct {
    uint32_t magic, version, n_in, n_out, n_ops, reserved;
    uint64_t bytes[kBuffers];
    uint64_t total;
} NPHead;

static int np_layout(int n_in, int n_out, const uint64_t bytes[kBuffers], size_t *arrays_at, size_t *plan_at, size_t *weights_at, size_t *total)
{
    if (n_in < 0 || n_out < 0 || n_in > kMostTensors || n_out > kMostTensors) return -1;
    if (!bytes[kPlan] || !bytes[kWeights] || !bytes[kWork] || !bytes[kInputs] || !bytes[kOutputs]) return -1;
    for (int i = 0; i < kBuffers; i++) if (bytes[i] > (1ull << 32)) return -1;
    size_t at = sizeof(NPHead);
    *arrays_at = at;
    const size_t one = 2 * ((size_t)n_in + 1 + (size_t)n_out + 1) * sizeof(uint64_t);
    if (at > SIZE_MAX - one) return -1;
    at = (at + one + 7) & ~(size_t)7;
    *plan_at = at;
    if (at > SIZE_MAX - bytes[kPlan]) return -1;
    at = (at + (size_t)bytes[kPlan] + 7) & ~(size_t)7;
    *weights_at = at;
    if (at > SIZE_MAX - bytes[kWeights]) return -1;
    at += (size_t)bytes[kWeights];
    *total = at;
    return 0;
}

int np_pack(const ANPlan *p, void **out, size_t *len)
{
    if (out) *out = NULL;
    if (len) *len = 0;
    if (!p || !out || !len || !p->in_at || !p->in_n || !p->out_at || !p->out_n) return -1;
    uint64_t b[kBuffers];
    for (int i = 0; i < kBuffers; i++) b[i] = p->bytes[i];
    size_t arrays_at, plan_at, weights_at, total;
    if (np_layout(p->n_in, p->n_out, b, &arrays_at, &plan_at, &weights_at, &total) || !p->buffer[kPlan] || !p->buffer[kWeights]) return -1;
    uint8_t *buf = calloc(1, total);
    if (!buf) return -1;
    NPHead h;
    memset(&h, 0, sizeof h);
    h.magic = kNPMagic; h.version = kNPVersion; h.n_in = (uint32_t)p->n_in; h.n_out = (uint32_t)p->n_out; h.n_ops = (uint32_t)p->n_ops;
    for (int i = 0; i < kBuffers; i++) h.bytes[i] = b[i];
    h.total = total;
    memcpy(buf, &h, sizeof h);
    uint64_t *a = (uint64_t *)(void *)(buf + arrays_at);
    size_t at = 0;
    for (int i = 0; i <= p->n_in; i++) a[at++] = p->in_at[i];
    for (int i = 0; i <= p->n_in; i++) a[at++] = p->in_n[i];
    for (int i = 0; i <= p->n_out; i++) a[at++] = p->out_at[i];
    for (int i = 0; i <= p->n_out; i++) a[at++] = p->out_n[i];
    memcpy(buf + plan_at, p->buffer[kPlan], (size_t)b[kPlan]);
    memcpy(buf + weights_at, p->buffer[kWeights], (size_t)b[kWeights]);
    *out = buf; *len = total;
    return 0;
}

ANPlan *np_unpack(ANDevice *d, const void *buf, size_t len, char *err, size_t errlen)
{
    const uint8_t *b = buf;
    NPHead h;
    size_t arrays_at, plan_at, weights_at, total;
    ANPlan *p = NULL;
    const char *why = "not one this build made";
    if (!b || len < sizeof h) { why = "short header"; goto bad; }
    memcpy(&h, b, sizeof h);
    if (h.magic != kNPMagic || h.version != kNPVersion || h.n_in > kMostTensors || h.n_out > kMostTensors || h.n_ops > kMostOps) { why = "header fields"; goto bad; }
    if (np_layout((int)h.n_in, (int)h.n_out, h.bytes, &arrays_at, &plan_at, &weights_at, &total) || total != len || h.total != len) { why = "layout"; goto bad; }
    x1e_npu_graph_hdr_t gh;
    if (h.bytes[kPlan] < sizeof gh) { why = "plan size"; goto bad; }
    memcpy(&gh, b + plan_at, sizeof gh);
    if (gh.magic != X1E_NPU_GRAPH_MAGIC || gh.version != 1 || gh.n_ops != h.n_ops || gh.n_tensors < 1 || gh.n_tensors > kMostTensors) { why = "plan header"; goto bad; }
    if (!(p = calloc(1, sizeof *p))) goto bad;
    p->d = d; p->n_in = (int)h.n_in; p->n_out = (int)h.n_out; p->n_ops = (int)h.n_ops;
    for (int i = 0; i < kBuffers; i++) p->bytes[i] = (size_t)h.bytes[i];
    p->in_at = calloc((size_t)p->n_in + 1, sizeof(size_t)); p->in_n = calloc((size_t)p->n_in + 1, sizeof(size_t));
    p->out_at = calloc((size_t)p->n_out + 1, sizeof(size_t)); p->out_n = calloc((size_t)p->n_out + 1, sizeof(size_t));
    if (!p->in_at || !p->in_n || !p->out_at || !p->out_n) { why = "memory"; goto bad; }
    const uint64_t *a = (const uint64_t *)(const void *)(b + arrays_at);
    size_t at = 0;
    for (int i = 0; i <= p->n_in; i++) p->in_at[i] = (size_t)a[at++];
    for (int i = 0; i <= p->n_in; i++) p->in_n[i] = (size_t)a[at++];
    for (int i = 0; i <= p->n_out; i++) p->out_at[i] = (size_t)a[at++];
    for (int i = 0; i <= p->n_out; i++) p->out_n[i] = (size_t)a[at++];
    for (int i = 0; i < p->n_in; i++) if (p->in_at[i] > p->bytes[kInputs] || p->in_n[i] > (p->bytes[kInputs] - p->in_at[i]) / 2) { why = "inputs"; goto bad; }
    for (int i = 0; i < p->n_out; i++) if (p->out_at[i] > p->bytes[kOutputs] || p->out_n[i] > (p->bytes[kOutputs] - p->out_at[i]) / 2) { why = "outputs"; goto bad; }
    for (int i = 0; i < kBuffers; i++) {
        if (!(p->buffer[i] = rpcmem_alloc2(RPCMEM_HEAP_ID_SYSTEM, RPCMEM_DEFAULT_FLAGS, p->bytes[i]))) { why = "DMA memory"; goto bad; }
        if (i != kPlan && i != kWeights) memset(p->buffer[i], 0, p->bytes[i]);
    }
    memcpy(p->buffer[kPlan], b + plan_at, (size_t)h.bytes[kPlan]);
    memcpy(p->buffer[kWeights], b + weights_at, (size_t)h.bytes[kWeights]);
    return p;
bad:
    if (p) np_free(p);
    if (err && errlen) fail(err, errlen, "compiled plan: %s", why);
    return NULL;
}

int np_run(ANPlan *p, const float *const *inputs, float *const *outputs, char *err, size_t n)
{
    for (int i = 0; i < p->n_in; i++) {
        _Float16 *to = (_Float16 *)(void *)((char *)p->buffer[kInputs] + p->in_at[i]);
        for (size_t k = 0; k < p->in_n[i]; k++) to[k] = (_Float16)inputs[i][k];
    }
    remote_arg a[kBuffers];
    for (int i = 0; i < kBuffers; i++) a[i].buf = (remote_buf){p->buffer[i], p->bytes[i]};
    const uint64_t since = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);              // the helper's clock for a run (aneworker.c)
    const int rc = remote_handle64_invoke(p->d->handle, X1E_NPU_SCALARS_MAKE(X1E_NPU_SKEL_METHOD_EXEC_GRAPH, kOutputs, 1), a);
    p->seconds = (double)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - since) * 1e-9;
    if (rc) {
        // The skeleton's own refusals are small negative numbers; everything else came from the way to it.
        const int refused = rc < 0 && rc > -1000;
        fail(err, n, refused ? "the skeleton refuses the plan (%d)" : "the DSP call ended with 0x%x", refused ? rc : (int)(unsigned)rc);
        return refused ? kNPRefused : kNPLost;
    }
    for (int i = 0; i < p->n_out; i++) {
        const _Float16 *from = (const _Float16 *)(const void *)((const char *)p->buffer[kOutputs] + p->out_at[i]);
        for (size_t k = 0; k < p->out_n[i]; k++) outputs[i][k] = (float)from[k];
    }
    return kNPGood;
}

// What of a made-up input element is left: 0 all, 1 what is above 0, 2 nothing.
static int hole(const Unit *x, int inputs, int port, size_t k)
{
    if (inputs == kNPInTurn && port % 3 < 2) return 2 - port % 3;
    const size_t w = (size_t)x->w, h = (size_t)x->h, plane = w * h;
    // Quarters of every axis, so that a patch of a picture holds whole windows of zeros and a list of numbers has some too.
    static const int left[4] = {0, 1, 2, 0};
    return left[(k / plane + 4 * (k % plane / w) / h + 4 * (k % w) / w) % 4];
}

// The size of got - want, and of want, by their root mean squares; where want is a number. -1: got is none there (*at).
static double distance(const float *got, const float *want, size_t n, double *size, size_t *at)
{
    double square = 0, off = 0;
    for (size_t k = 0; k < n; k++) {
        const double w = want[k], v = got[k];
        if (!isfinite(w)) continue;                                      // past float16 on the engine's own terms
        if (!isfinite(v)) { *at = k; return -1; }
        square += w * w; off += (v - w) * (v - w);
    }
    *size = sqrt(square / (double)n);
    return sqrt(off / (double)n);
}

int np_check(ANPlan *p, AGGraph *g, int inputs, double tolerance, double most, double *worst, char *err, size_t n)
{
    size_t total = 0;
    int result = kNPRefused;
    *worst = 0;
    for (int i = 0; i < p->n_in; i++) total += p->in_n[i];
    for (int i = 0; i < p->n_out; i++) total += 3 * p->out_n[i];
    float *data = malloc((total + 1) * sizeof *data), *at = data;
    const float **in = calloc((size_t)p->n_in + 1, sizeof *in);
    float **got = calloc((size_t)p->n_out + 1, sizeof *got), **want = calloc((size_t)p->n_out + 1, sizeof *want), **fine = calloc((size_t)p->n_out + 1, sizeof *fine);
    int have_fine = 0;
    if (!data || !in || !got || !want || !fine) { fail(err, n, "out of memory"); goto done; }
    uint32_t seed = 0x9e3779b9;
    for (int i = 0; i < p->n_in; i++) {
        const int bytes = g->in_bytes ? g->in_bytes[i] : 2;
        in[i] = at;
        for (size_t k = 0; k < p->in_n[i]; k++) {
            seed = seed * 1664525u + 1013904223u;
            const float v = bytes == 1 ? (float)(seed >> 24) : (float)(int)(seed >> 16) / 32768.f - 1.f;       // a pixel, or -1 to 1
            const int cut = hole(&g->v[i], inputs, i, k);
            *at++ = cut == 2 || (cut == 1 && v < (bytes == 1 ? 128.f : 0.f)) ? 0.f : v;
        }
    }
    for (int i = 0; i < p->n_out; i++) { got[i] = at; at += p->out_n[i]; want[i] = at; at += p->out_n[i]; fine[i] = at; at += p->out_n[i]; }
    if ((result = np_run(p, in, got, err, n))) goto done;
    result = kNPRefused;
    if (ag_run(g, in, want, 1, err, n)) goto done;
    for (int i = 0; i < p->n_out; i++) {
        double size, own_size;
        size_t k = 0;
        const double off = distance(got[i], want[i], p->out_n[i], &size, &k), by = off / (size > 1e-3 ? size : 1e-3);
        if (off < 0) { fail(err, n, "output %d element %zu is not a number, the CPU has %g", i, k, want[i][k]); goto done; }
        if (by > *worst) *worst = by;
        if (by > tolerance && by <= most) {
            if (!have_fine && ag_run(g, in, fine, 0, err, n)) goto done;
            have_fine = 1;
            const double own = distance(want[i], fine[i], p->out_n[i], &own_size, &k);
            if (own > 0 && off <= 4 * own) continue;
        }
        if (!(by <= tolerance)) { fail(err, n, "output %d differs from the CPU's by %.3g of its size (at most %.3g)", i, by, tolerance); goto done; }
    }
    result = kNPGood;
done:
    free(data); free(in); free(got); free(want); free(fine);
    return result;
}

// ---- the session

const char *pf_remote_dlerror(void);             // the FastRPC port's: why the DSP refused to load a library

ANDevice *np_open(char *err, size_t n)
{
    ANDevice *d = calloc(1, sizeof *d);
    struct remote_rpc_control_unsigned_module unsigned_pd = {.domain = CDSP_DOMAIN_ID, .enable = 1};
    if (!d) { fail(err, n, "out of memory"); return NULL; }
    int rc = remote_session_control(DSPRPC_CONTROL_UNSIGNED_MODULE, &unsigned_pd, sizeof unsigned_pd);
    if (!rc) rc = remote_handle64_open(X1E_NPU_SKEL_URI, &d->handle);
    if (rc) {
        const char *why = pf_remote_dlerror();
        fail(err, n, "libpiano_npu_skel.so did not open: 0x%x %s", (unsigned)rc, why ? why : "");
        free(d);
        return NULL;
    }
    // Does it answer, and as the skeleton this was built with?
    const uint32_t word = 0x50494e4f;
    uint32_t echo[4] = {0}, info[16] = {0};
    remote_arg e[2] = {{.buf = {(void *)&word, sizeof word}}, {.buf = {echo, sizeof echo}}}, a = {.buf = {info, sizeof info}};
    rc = remote_handle64_invoke(d->handle, X1E_NPU_SCALARS_MAKE(X1E_NPU_SKEL_METHOD_ECHO, 1, 1), e);
    if (!rc && echo[0] != (word ^ 0x5A5A1234u)) rc = -1;
    if (!rc) rc = remote_handle64_invoke(d->handle, X1E_NPU_SCALARS_MAKE(X1E_NPU_SKEL_METHOD_SYS_INFO, 0, 1), &a);
    snprintf(d->about, sizeof d->about, "skeleton 0x%x/0x%x, %u KB of near memory, units 0x%x, %u MHz", info[8], info[9], info[4], info[5], info[7]);
    if (rc) fail(err, n, "the skeleton does not answer (0x%x)", (unsigned)rc);
    else if (info[8] != X1E_NPU_SKEL_ABI_VER || info[9] != X1E_NPU_SKEL_TAG_HASH) fail(err, n, "%s: not the version this was built with", d->about);
    else if ((info[5] & (X1E_NPU_SKEL_HAS_VTCM | X1E_NPU_SKEL_HAS_HMX)) != (X1E_NPU_SKEL_HAS_VTCM | X1E_NPU_SKEL_HAS_HMX)) fail(err, n, "%s: no matrix unit or no memory for it (lock 0x%x)", d->about, info[6]);
    else if (info[4] < 2048) fail(err, n, "%s: too little near memory", d->about);
    else {
        const uint32_t bytes = info[4] * 1024;
        d->near_bytes = bytes > kNearScratch + 65536 ? (bytes - kNearScratch) & ~4095u : 0;
        return d;
    }
    np_close(d);
    return NULL;
}

void np_close(ANDevice *d)
{
    if (!d) return;
    remote_handle64_close(d->handle);
    free(d);
}

const char *np_about(const ANDevice *d) { return d->about; }
