// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "aneggml.h"

#include <math.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#include "anegraph_internal.h"
#include <ggml-backend.h>
#include <ggml.h>

enum { kGraphNodes = 1 << 15 };

struct AGGml {
    const AGGraph *g;
    struct ggml_context *wctx, *gctx;     // weights and constants; the graph's nodes
    ggml_backend_t backend[2];
    int n_backends;
    ggml_backend_buffer_t wbuf;
    ggml_backend_sched_t sched;
    struct ggml_cgraph *graph;
    struct ggml_tensor **val;             // per value (inputs, constants, units)
    int total;
};

static int fail(char *err, size_t n, const char *fmt, ...)
{
    if (err && n) { va_list ap; va_start(ap, fmt); vsnprintf(err, n, fmt, ap); va_end(ap); }
    return -1;
}

// Tensors are [W, H, C, 1] in the library's order, which is the same memory layout as our [C][H][W].
static struct ggml_tensor *weight(AGGml *m, enum ggml_type type, int w, int h, int c, int n)
{
    return ggml_new_tensor_4d(m->wctx, type, w, h, c, n);
}

static struct ggml_tensor *contiguous(AGGml *m, struct ggml_tensor *t) { return ggml_is_contiguous(t) ? t : ggml_cont(m->gctx, t); }

// Move our axis (0 channel, 1 height, 2 width) to the library's first dimension and back (the permutation is its own inverse).
static struct ggml_tensor *axis_first(AGGml *m, struct ggml_tensor *t, int axis)
{
    if (axis == 2) return t;
    return ggml_cont(m->gctx, axis == 0 ? ggml_permute(m->gctx, t, 2, 1, 0, 3) : ggml_permute(m->gctx, t, 1, 0, 2, 3));
}

static struct ggml_tensor *per_channel(AGGml *m, int c) { return weight(m, GGML_TYPE_F32, 1, 1, c, 1); }

// Pass 1 creates every weight tensor (so that one buffer can hold them), pass 2 fills them and builds the nodes.
typedef struct { struct ggml_tensor *kernel, *scale, *bias, *constant; } Weights;

static int make_weights(AGGml *m, Weights *wt, char *err, size_t n)
{
    const AGGraph *g = m->g;
    for (int i = 0; i < m->total; i++) {
        const Unit *x = &g->v[i];
        if (x->kind == -2) wt[i].constant = weight(m, GGML_TYPE_F32, x->w, x->h, x->c, 1);
        else if (x->kind == kConv) {
            const int cg = x->cin / x->groups;
            if (x->groups != 1 && !(cg == 1 && x->c == x->groups)) return fail(err, n, "unit %s: grouped convolution (%d groups)", x->name, x->groups);
            wt[i].kernel = weight(m, GGML_TYPE_F16, x->kw, x->kh, cg, x->c);
        } else if (x->kind == kGoc) {
            if (x->scale) wt[i].scale = per_channel(m, x->c);
            if (x->bias) wt[i].bias = per_channel(m, x->c);
        }
        if ((x->kind == -2 && !wt[i].constant) || (x->kind == kConv && !wt[i].kernel)) return fail(err, n, "out of memory");
    }
    return 0;
}

static void fill_weights(AGGml *m, const Weights *wt)
{
    const AGGraph *g = m->g;
    for (int i = 0; i < m->total; i++) {
        const Unit *x = &g->v[i];
        if (wt[i].constant) ggml_backend_tensor_set(wt[i].constant, x->data, 0, ggml_nbytes(wt[i].constant));
        if (wt[i].kernel) {
            // ours [kh][kw][cout][cin/groups] -> the library's [cout][cin/groups][kh][kw], as float16
            const int cg = x->cin / x->groups;
            const size_t count = (size_t)x->c * cg * x->kh * x->kw;
            ggml_fp16_t *k = malloc(count * sizeof *k);
            if (!k) continue;
            for (int o = 0; o < x->c; o++) for (int ci = 0; ci < cg; ci++) for (int r = 0; r < x->kh; r++) for (int s = 0; s < x->kw; s++)
                k[(((size_t)o * cg + ci) * x->kh + r) * x->kw + s] = ggml_fp32_to_fp16(x->kernel[(((size_t)r * x->kw + s) * x->c + o) * cg + ci]);
            ggml_backend_tensor_set(wt[i].kernel, k, 0, count * sizeof *k);
            free(k);
        }
        if (wt[i].scale || wt[i].bias) {
            // y = (x + bias) * scale = x * scale + bias * scale
            float *t = malloc((size_t)x->c * sizeof *t);
            if (!t) continue;
            if (wt[i].scale) { for (int c = 0; c < x->c; c++) t[c] = x->scale[c] * x->scale_s; ggml_backend_tensor_set(wt[i].scale, t, 0, (size_t)x->c * sizeof *t); }
            if (wt[i].bias) {
                for (int c = 0; c < x->c; c++) t[c] = (x->bias[c] + x->bias_s) * (x->scale ? x->scale[c] : 1.f) * x->scale_s;
                ggml_backend_tensor_set(wt[i].bias, t, 0, (size_t)x->c * sizeof *t);
            }
            free(t);
        }
    }
}

static struct ggml_tensor *node(AGGml *m, int idx, const Weights *wt, char *err, size_t n)
{
    struct ggml_context *c = m->gctx;
    const AGGraph *g = m->g;
    const Unit *x = &g->v[idx], *ua = &g->v[x->in[0]];
    struct ggml_tensor *a = m->val[x->in[0]], *b = x->n_in > 1 ? m->val[x->in[1]] : NULL, *y = NULL;
    switch (x->kind) {
    case kConv: {
        int p0 = x->pl, p1 = x->pt;
        if (x->pl != x->pr || x->pt != x->pb) {      // the library pads both sides alike: pad explicitly
            a = ggml_pad_ext(c, a, x->pl, x->pr, x->pt, x->pb, 0, 0, 0, 0);
            p0 = p1 = 0;
        }
        y = x->groups == 1 ? ggml_conv_2d_direct(c, wt[idx].kernel, contiguous(m, a), x->sx, x->sy, p0, p1, 1, 1)
                           : ggml_conv_2d_dw_direct(c, wt[idx].kernel, contiguous(m, a), x->sx, x->sy, p0, p1, 1, 1);
        break; }
    case kGoc:
        y = a;
        if (wt[idx].scale) y = ggml_mul(c, y, wt[idx].scale);
        if (wt[idx].bias) y = ggml_add(c, y, wt[idx].bias);
        if (!wt[idx].scale || !wt[idx].bias) {
            const float s = wt[idx].scale ? 1.f : x->scale_s, off = wt[idx].bias ? 0.f : x->bias_s * (wt[idx].scale ? 1.f : x->scale_s);
            // with a per-channel scale the scalar offset still has to be scaled per channel: not seen, refuse
            if (wt[idx].scale && !wt[idx].bias && x->bias_s != 0.f) { fail(err, n, "unit %s: scalar offset with per-channel gain", x->name); return NULL; }
            if (s != 1.f || off != 0.f || y == a) y = ggml_scale_bias(c, y, s, off);
        }
        break;
    case kElt: {
        const Unit *ub = &g->v[x->in[1]];
        const long ea = (long)ua->c * ua->h * ua->w, eb = (long)ub->c * ub->h * ub->w, ey = (long)x->c * x->h * x->w;
        if (ea != ey && eb != ey) { fail(err, n, "unit %s: both operands are broadcast", x->name); return NULL; }
        if (ea != ey) { struct ggml_tensor *t = a; a = b; b = t; }                 // the full-size operand first
        if (x->sub == kAdd) y = ggml_add(c, a, b);
        else if (x->sub == kMul) y = ggml_mul(c, a, b);
        else if (x->sub == kMax) y = ggml_add(c, a, ggml_relu(c, ggml_neg(c, ggml_sub(c, a, b))));    // a + relu(b - a)
        else y = ggml_sub(c, a, ggml_relu(c, ggml_sub(c, a, b)));                                    // a - relu(a - b)
        if (x->scale_s != 1.f) y = ggml_scale(c, y, x->scale_s);
        break; }
    case kNeuron:
        if (x->sub == kRelu) y = ggml_relu(c, a);
        else if (x->sub == kClamp) y = ggml_clamp(c, ggml_cont(c, a), x->lo, x->hi);
        else if (x->sub == kSigmoid) y = ggml_sigmoid(c, a);
        else if (x->sub == kTanh) y = ggml_tanh(c, a);
        else y = ggml_exp(c, ggml_scale(c, ggml_log(c, a), -0.5f));               // x^(-1/2)
        break;
    case kReduce:
        if (x->axes == 6) {                           // height and width: one pooling window over the plane
            y = ggml_pool_2d(c, contiguous(m, a), GGML_OP_POOL_AVG, ua->w, ua->h, ua->w, ua->h, 0, 0);
            if (x->sub == kSum) y = ggml_scale(c, y, (float)ua->w * ua->h);
        } else {
            y = a;
            for (int axis = 0; axis < 3; axis++) if (x->axes & (1 << axis)) {
                const int len = axis == 0 ? ua->c : axis == 1 ? ua->h : ua->w;
                y = axis_first(m, ggml_sum_rows(c, axis_first(m, y, axis)), axis);
                if (x->sub == kAvg) y = ggml_scale(c, y, 1.f / len);
            }
        }
        break;
    case kView: {
        a = contiguous(m, a);
        const size_t off = (size_t)x->off * (x->axis == 0 ? a->nb[2] : x->axis == 1 ? a->nb[1] : a->nb[0]);
        y = ggml_view_4d(c, a, x->w, x->h, x->c, 1, a->nb[1], a->nb[2], x->axis == 0 ? (size_t)x->c * a->nb[2] : a->nb[3], off);
        y = contiguous(m, y);
        break; }
    case kConcat:
        y = a;
        for (int k = 1; k < x->n_in; k++) y = ggml_concat(c, y, m->val[x->in[k]], 2 - x->axis);
        break;
    case kPool:
        if (x->pl != x->pr || x->pt != x->pb || x->exclude_pad) { fail(err, n, "unit %s: pooling form", x->name); return NULL; }
        y = ggml_pool_2d(c, contiguous(m, a), x->sub == kPoolMax ? GGML_OP_POOL_MAX : GGML_OP_POOL_AVG, x->kw, x->kh, x->sx, x->sy, (float)x->pl, (float)x->pt);
        break;
    case kResize:
        y = ggml_interpolate(c, contiguous(m, a), x->w, x->h, x->c, 1, x->sub == kNearest ? GGML_SCALE_MODE_NEAREST : GGML_SCALE_MODE_BILINEAR);
        break;
    case kPad:
        if (x->lo != 0.f) { fail(err, n, "unit %s: padding with a value", x->name); return NULL; }
        y = ggml_pad_ext(c, a, x->pl, x->pr, x->pt, x->pb, x->cf, x->cb, 0, 0);
        break;
    case kReshape:
        y = ggml_reshape_4d(c, contiguous(m, a), x->w, x->h, x->c, 1);
        break;
    case kTranspose: {
        int axes[4] = {0, 1, 2, 3};                   // the library's dimension d of the source goes to axes[d]
        for (int dst = 0; dst < 3; dst++) axes[2 - x->perm[dst]] = 2 - dst;
        y = ggml_cont(c, ggml_permute(c, a, axes[0], axes[1], axes[2], axes[3]));
        break; }
    case kMatMul: {
        // ours: out[ca][w] = sum over k of a[ca][k] * b[k][w] (height 1). The library: r[n][m] = sum over k of A[m][k] * B[n][k].
        const Unit *ub = &g->v[x->in[1]];
        if (ua->h == 1) {
            struct ggml_tensor *A = ggml_cont(c, ggml_transpose(c, ggml_reshape_2d(c, contiguous(m, b), ub->w, ub->c)));
            struct ggml_tensor *B = ggml_reshape_2d(c, contiguous(m, a), ua->w, ua->c);
            y = ggml_reshape_4d(c, ggml_mul_mat(c, A, B), x->w, 1, x->c, 1);
        } else {                                      // one product per row: the rows become the library's batch dimension
            struct ggml_tensor *A = ggml_cont(c, ggml_permute(c, b, 1, 2, 0, 3));      // [W, H, C] -> [C, W, H]
            struct ggml_tensor *B = ggml_cont(c, ggml_permute(c, a, 0, 2, 1, 3));      // [W, H, C] -> [W, C, H]
            y = ggml_cont(c, ggml_permute(c, ggml_mul_mat(c, A, B), 0, 2, 1, 3));      // [W, C, H] -> [W, H, C]
        }
        break; }
    case kSoftmax:
        y = axis_first(m, ggml_soft_max(c, axis_first(m, a, x->axis)), x->axis);
        break;
    }
    if (!y) { fail(err, n, "unit %s: not translated", x->name); return NULL; }
    if (y->ne[0] != x->w || y->ne[1] != x->h || y->ne[2] != x->c || y->ne[3] != 1) {
        fail(err, n, "unit %s: translated shape %lldx%lldx%lld, expected %dx%dx%d", x->name, (long long)y->ne[2], (long long)y->ne[1], (long long)y->ne[0], x->c, x->h, x->w);
        return NULL;
    }
    return y;
}

AGGml *agg_build(const AGGraph *g, const char *backend_dir, const char *want, char *err, size_t n)
{
    AGGml *m = calloc(1, sizeof *m);
    Weights *wt = NULL;
    if (!m) { fail(err, n, "out of memory"); return NULL; }
    m->g = g; m->total = g->n_in + g->n_const + g->n_units;
    ggml_backend_load_all_from_path(backend_dir);
    if (want && strcmp(want, "CPU")) {
        m->backend[m->n_backends] = ggml_backend_init_by_name(want, NULL);
        if (!m->backend[m->n_backends]) { fail(err, n, "backend %s is not available", want); goto bad; }
        m->n_backends++;
    }
    m->backend[m->n_backends] = ggml_backend_init_by_name("CPU", NULL);
    if (!m->backend[m->n_backends]) { fail(err, n, "the library's CPU backend is not in %s", backend_dir); goto bad; }
    m->n_backends++;

    const size_t tensors = (size_t)m->total * 3 + 16;
    m->wctx = ggml_init((struct ggml_init_params){tensors * ggml_tensor_overhead(), NULL, true});
    m->gctx = ggml_init((struct ggml_init_params){(size_t)kGraphNodes * ggml_tensor_overhead() + ggml_graph_overhead_custom(kGraphNodes, false), NULL, true});
    m->val = calloc((size_t)m->total, sizeof *m->val);
    wt = calloc((size_t)m->total, sizeof *wt);
    if (!m->wctx || !m->gctx || !m->val || !wt) { fail(err, n, "out of memory"); goto bad; }
    if (make_weights(m, wt, err, n)) goto bad;
    if (ggml_get_first_tensor(m->wctx)) {                                  // a graph may have no weights at all
        m->wbuf = ggml_backend_alloc_ctx_tensors(m->wctx, m->backend[0]);  // weights live with the preferred device
        if (!m->wbuf) { fail(err, n, "the device could not hold the weights"); goto bad; }
        fill_weights(m, wt);
    }

    for (int i = 0; i < m->total; i++) {
        const Unit *x = &g->v[i];
        if (x->kind == -1) { m->val[i] = ggml_new_tensor_4d(m->gctx, GGML_TYPE_F32, x->w, x->h, x->c, 1); if (m->val[i]) ggml_set_input(m->val[i]); }
        else if (x->kind == -2) m->val[i] = wt[i].constant;
        else m->val[i] = node(m, i, wt, err, n);
        if (!m->val[i]) { if (err && !err[0]) fail(err, n, "out of memory at %s", x->name); goto bad; }
        if (x->kind >= 0) ggml_set_name(m->val[i], x->name);
    }
    m->graph = ggml_new_graph_custom(m->gctx, kGraphNodes, false);
    for (int i = 0; i < g->n_out; i++) {
        // an output that is a graph input or a constant is copied, so that every output is a computed node
        struct ggml_tensor *t = m->val[g->out_value[i]];
        ggml_set_output(t);
        ggml_build_forward_expand(m->graph, t);
    }
    m->sched = ggml_backend_sched_new(m->backend, NULL, m->n_backends, kGraphNodes, false, true);
    if (!m->sched || !ggml_backend_sched_alloc_graph(m->sched, m->graph)) { fail(err, n, "the scheduler could not place the graph"); goto bad; }
    free(wt);
    return m;
bad:
    free(wt);
    agg_free(m);
    return NULL;
}

void agg_free(AGGml *m)
{
    if (!m) return;
    if (m->sched) ggml_backend_sched_free(m->sched);
    if (m->wbuf) ggml_backend_buffer_free(m->wbuf);
    if (m->gctx) ggml_free(m->gctx);
    if (m->wctx) ggml_free(m->wctx);
    for (int i = 0; i < m->n_backends; i++) ggml_backend_free(m->backend[i]);
    free(m->val);
    free(m);
}

int agg_run(AGGml *m, const float *const *inputs, float *const *outputs, char *err, size_t n)
{
    const AGGraph *g = m->g;
    for (int i = 0; i < g->n_in; i++) ggml_backend_tensor_set(m->val[i], inputs[i], 0, ggml_nbytes(m->val[i]));
    const enum ggml_status st = ggml_backend_sched_graph_compute(m->sched, m->graph);
    if (st != GGML_STATUS_SUCCESS) return fail(err, n, "the library's compute returned %d", (int)st);
    for (int i = 0; i < g->n_out; i++) {
        struct ggml_tensor *t = m->val[g->out_value[i]];
        ggml_backend_tensor_get(t, outputs[i], 0, ggml_nbytes(t));
    }
    return 0;
}

void agg_write_placement(AGGml *m, FILE *out)
{
    const int nodes = ggml_graph_n_nodes(m->graph);
    for (int b = 0; b < m->n_backends; b++) {
        int count[GGML_OP_COUNT] = {0}, total = 0;
        for (int i = 0; i < nodes; i++) {
            struct ggml_tensor *t = ggml_graph_node(m->graph, i);
            if (ggml_backend_sched_get_tensor_backend(m->sched, t) == m->backend[b]) { count[t->op]++; total++; }
        }
        fprintf(out, "placement %s: %d of %d nodes:", ggml_backend_name(m->backend[b]), total, nodes);
        for (int op = 0; op < GGML_OP_COUNT; op++) if (count[op]) fprintf(out, " %s=%d", ggml_op_name((enum ggml_op)op), count[op]);
        fputc('\n', out);
    }
}
