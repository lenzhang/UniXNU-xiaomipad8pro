// SPDX-License-Identifier: BSD-2-Clause-Patent
// Lower logical B,C,D,H,W to the CHW primitives common to ag_run and ggml.
// At a port or unit boundary a physical plane is (b*C + c)*D + d.
// All extra views, reshapes and permutations are exact, including in fp16.
// Included once by anegraph.c after the shape and weight readers.

typedef struct {
    Unit *v;
    int count, capacity;
    char *name;
} Plan;

static int emit(Plan *p, Unit op)
{
    for (int i = 0; i < op.n_in; i++) if (op.in[i] < 0) return -1;
    if (p->count == p->capacity) {
        if (p->capacity > INT_MAX / 2) return -1;
        int next = p->capacity ? p->capacity * 2 : 16;
        Unit *more = realloc(p->v, (size_t)next * sizeof(Unit));
        if (!more) return -1;
        p->v = more;
        p->capacity = next;
    }
    op.name = p->name;
    op.is_output = 0;
    op.last_use = -1;
    for (int i = 0; i < op.n_in; i++) p->v[op.in[i]].last_use = p->count;
    p->v[p->count] = op;
    return p->count++;
}

static int reshape(Plan *p, int a, int c, int h, int w)
{
    if (a < 0 || (p->v[a].c == c && p->v[a].h == h && p->v[a].w == w)) return a;
    return emit(p, (Unit){.kind=kReshape, .in={a}, .n_in=1, .c=c, .h=h, .w=w});
}

static int slice(Plan *p, int a, int off, int c)
{
    if (a < 0 || p->v[a].c == c) return a;
    return emit(p, (Unit){.kind=kView, .in={a}, .n_in=1, .off=off, .c=c, .h=p->v[a].h, .w=p->v[a].w});
}

// Collect B*D independent images. Swap B and C, then C and (B,D).
// Inverse conversion visits the same permutations in reverse order.
static int swap_first(Plan *p, int a, int c, int h, int w)
{
    if (a < 0) return -1;
    if (c == 1 || h == 1) return reshape(p, a, h, c, w);
    a = reshape(p, a, c, h, w);
    return emit(p, (Unit){.kind=kTranspose, .perm={1,0,2}, .in={a}, .n_in=1, .c=h, .h=c, .w=w});
}

static int frames(Plan *p, int a, const Unit *shape, int inverse)
{
    if (shape->depth == 1 || shape->c == 1) return a;
    const int b = shape->batch, c = shape->c, d = shape->depth, hw = shape->h * shape->w;
    if (inverse) {
        a = swap_first(p, a, b*d, c, hw);
        a = swap_first(p, a, c, b, d*hw);
    } else {
        a = swap_first(p, a, b, c, d*hw);
        a = swap_first(p, a, c, b*d, hw);
    }
    return reshape(p, a, b*c*d, shape->h, shape->w);
}

// Balanced joins keep the live working set and graph depth small.
static int join(Plan *p, const int *values, int n)
{
    if (n == 1) return values[0];
    int a = join(p, values, n / 2);
    int b = join(p, values + n / 2, n - n / 2);
    if (a < 0 || b < 0) return -1;
    return emit(p, (Unit){.kind=kConcat, .in={a,b}, .n_in=2,
                         .c=p->v[a].c+p->v[b].c, .h=p->v[a].h, .w=p->v[a].w});
}

// Grouped filters are stored as consecutive dense blocks. A depthwise
// layer with multiplier one is already a native operation in both engines.
static int convolution(Plan *p, Unit op)
{
    if (op.groups == 1 || (op.c == op.groups && op.cin == op.groups)) return emit(p, op);
    const int groups = op.groups, input = op.in[0];
    int *values = malloc((size_t)groups * sizeof(int));
    if (!values) return -1;
    op.cin /= groups; op.c /= groups; op.groups = 1;
    for (int i = 0; i < groups; i++) {
        op.in[0] = slice(p, input, i * op.cin, op.cin);
        values[i] = emit(p, op);
        if (values[i] < 0) { free(values); return -1; }
        op.kernel += (size_t)op.cin * op.c * op.kh * op.kw;
    }
    int result = join(p, values, groups);
    free(values);
    return result;
}

// Storage order, from slowest varying to fastest.
static const int order[5] = {3, 0, 4, 1, 2};

static int flat(Plan *p, int value, const Unit *x)
{
    return reshape(p, value, x->batch * x->c * x->depth, x->h, x->w);
}

// Put B alongside D and H. A row-wise product or a channel table now
// covers every image with one set of weights and one primitive.
static int channel_first(Plan *p, int v, const Unit *x)
{
    v = swap_first(p, v, x->batch, x->c, x->depth * x->h * x->w);
    return reshape(p, v, x->c, x->batch * x->depth * x->h, x->w);
}

static int channel_back(Plan *p, int v, const Unit *x)
{
    v = swap_first(p, v, x->c, x->batch, x->depth * x->h * x->w);
    return flat(p, v, x);
}

// Stack images vertically on stride-aligned boundaries. Keep only windows
// entirely contained in each padded image. No cross-image result escapes.
// This avoids B*D copies of the kernel in ggml. If a packed intermediate
// would exceed tensor capacity, use independent image views instead.
static int lower_conv(Plan *p, const Unit *a, const Unit *x, Unit op)
{
    const int count = a->batch * a->depth;
    if (count == 1) return convolution(p, op);
    const long long height = (long long)a->h + x->pt + x->pb;
    const long long rows = (height + x->sy - 1) / x->sy;
    const long long pitch = rows * x->sy;
    if (pitch > kMaxElems / count / a->c / a->w || rows > kMaxElems / count / x->c / x->w) {
        const int input = frames(p, op.in[0], a, 0);
        int *values = malloc((size_t)count * sizeof(int));
        if (!values) return -1;
        for (int i = 0; i < count; i++) {
            op.in[0] = slice(p, input, i * a->c, a->c);
            values[i] = convolution(p, op);
            if (values[i] < 0) { free(values); return -1; }
        }
        int v = join(p, values, count);
        free(values);
        return frames(p, v, x, 1);
    }
    int v = channel_first(p, op.in[0], a);
    if (pitch != a->h) {
        v = reshape(p, v, a->c * count, a->h, a->w);
        v = emit(p, (Unit){.kind=kPad, .in={v}, .n_in=1, .c=a->c * count, .h=(int)pitch, .w=a->w,
                           .pt=op.pt, .pb=(int)pitch - a->h - op.pt});
    }
    op.in[0] = reshape(p, v, a->c, count * (int)pitch, a->w);
    op.pt = op.pb = 0;
    op.h = (count * (int)pitch - op.kh) / op.sy + 1;
    v = convolution(p, op);
    const int full = count * (int)rows;
    if (op.h != full)
        v = emit(p, (Unit){.kind=kPad, .in={v}, .n_in=1, .c=x->c, .h=full, .w=x->w, .pb=full - op.h});
    if (rows != x->h) {
        v = reshape(p, v, x->c * count, (int)rows, x->w);
        v = emit(p, (Unit){.kind=kView, .in={v}, .n_in=1, .c=x->c * count, .h=x->h, .w=x->w, .axis=1});
    }
    return channel_back(p, v, x);
}

// Repeat a singleton logical axis with a logarithmic number of concats.
static int repeat(Plan *p, int v, int outer, int length, int inner)
{
    int block = reshape(p, v, outer, 1, inner), result = -1;
    for (int n = 1; n <= length; n *= 2) {
        if (block < 0) return -1;
        if (length & n) {
            result = result < 0 ? block : emit(p, (Unit){.kind=kConcat, .in={result,block}, .n_in=2,
                                                       .axis=1, .c=outer, .h=p->v[result].h+n, .w=inner});
            if (result < 0) return -1;
        }
        if (n <= length / 2)
            block = emit(p, (Unit){.kind=kConcat, .in={block,block}, .n_in=2, .axis=1, .c=outer, .h=n*2, .w=inner});
    }
    return result;
}

static int lower_elt(Plan *p, const Unit *src, const Unit *x, Unit op)
{
    // ggml broadcasts the second operand. Expand one operand if neither
    // covers the full output, and any partially repeated B,C,D prefix.
    const int target = elements(x);
    const int expand = elements(&src[x->in[0]]) != target && elements(&src[x->in[1]]) != target;
    for (int k = 0; k < 2; k++) {
        const Unit *t = &src[x->in[k]];
        const int planes = t->batch * t->c * t->depth, all = k == 0 && expand;
        if (!all && (planes == 1 || planes == x->batch * x->c * x->depth)) continue;
        int outer = 1, inner = elements(t), v = op.in[k];
        for (int i = 0; i < (all ? 5 : 3); i++) {
            int dim = extent(t, order[i]), want = extent(x, order[i]);
            inner /= dim;
            if (dim != want) v = repeat(p, v, outer, want, inner);
            outer *= want;
        }
        op.in[k] = reshape(p, v, x->batch * x->c * x->depth, all ? x->h : t->h, all ? x->w : t->w);
    }
    op.c *= x->batch * x->depth;
    return emit(p, op);
}

// A view, concatenation or softmax along one logical dimension is an
// ordinary height operation on [outer, extent, inner].
static int lower_axis(Plan *p, const Unit *src, const Unit *x, Unit op)
{
    int outer = 1;
    for (int i = 0; order[i] != x->axis; i++) outer *= extent(x, order[i]);
    const int size = extent(x, x->axis), inner = elements(x) / outer / size;
    for (int k = 0; k < x->n_in; k++)
        op.in[k] = reshape(p, op.in[k], outer, extent(&src[x->in[k]], x->axis), inner);
    op.axis = 1; op.c = outer; op.h = size; op.w = inner;
    return flat(p, emit(p, op), x);
}

// Moving any axis to the front takes a single CHW transpose. Build a
// permutation back to front, or collect all reduced dimensions in front
// while leaving the others in storage order. Round a reduction only once.
static int lower_permutation(Plan *p, const Unit *a, const Unit *x, Unit op)
{
    int axes[5], v = op.in[0];
    memcpy(axes, order, sizeof axes);
    for (int i = 4; i >= 0; i--) {
        int axis = order[i];
        if (x->kind == kTranspose) axis = x->perm[axis];
        else if (!(x->axes & (1 << axis))) continue;
        int j = 0, outer = 1;
        while (axes[j] != axis) { outer *= extent(a, axes[j]); j++; }
        if (!j) continue;
        const int len = extent(a, axis);
        v = swap_first(p, v, outer, len, elements(a) / outer / len);
        memmove(axes + 1, axes, (size_t)j * sizeof(int));
        axes[0] = axis;
    }
    if (x->kind == kReduce) {
        const int rest = elements(x), len = elements(a) / rest;
        v = reshape(p, v, 1, len, rest);
        if (op.sub == kPoolMax || op.sub == kReduceMin) {
            Unit neg = {.kind=kGoc, .scale_s=-1, .in={v}, .n_in=1, .c=1, .h=len, .w=rest};
            if (op.sub == kReduceMin) v = emit(p, neg);
            v = emit(p, (Unit){.kind=kPool, .sub=kPoolMax, .in={v}, .n_in=1, .kh=len, .kw=1,
                               .sx=1, .sy=len, .c=1, .h=1, .w=rest});
            neg.in[0] = v; neg.h = 1;
            if (op.sub == kReduceMin) v = emit(p, neg);
        } else {
            op.axes = 2; op.c = op.h = 1; op.w = rest; op.in[0] = v;
            v = emit(p, op);
        }
    }
    return flat(p, v, x);
}

static int lower_pad(Plan *p, const Unit *a, const Unit *x, Unit op)
{
    // First pad each image plane, then treat B,C,D as the three outer
    // axes, with a whole padded image plane as the unit of depth.
    const int hw = x->h * x->w;
    int v = op.in[0];
    if (op.pt || op.pb || op.pl || op.pr) {
        op.c = a->batch * a->c * a->depth;
        op.cf = op.cb = 0;
        v = emit(p, op);
    }
    if (x->bf || x->bb || x->cf || x->cb || x->df || x->db) {
        v = reshape(p, v, a->batch, a->c, a->depth * hw);
        op.in[0] = v; op.c = x->batch; op.h = x->c; op.w = x->depth * hw;
        op.cf = x->bf; op.cb = x->bb; op.pt = x->cf; op.pb = x->cb;
        op.pl = x->df * hw; op.pr = x->db * hw;
        v = emit(p, op);
    }
    return flat(p, v, x);
}

static int lower_graph(AGGraph *g, char *err, size_t n)
{
    const int first = g->n_in + g->n_const, total = first + g->n_units;
    Plan p = {0};
    int *index = malloc((size_t)total * sizeof(int));
    if (!index) return fail(err, n, "out of memory");
    for (int i = 0; i < total; i++) {
        const Unit *x = &g->v[i];
        p.name = x->name;
        Unit op = *x;
        for (int k = 0; k < x->n_in; k++) op.in[k] = index[x->in[k]];
        const int single = x->batch == 1 && x->depth == 1;
        const Unit *a = x->n_in ? &g->v[x->in[0]] : NULL;
        if (x->kind == kPad && (!single || x->bf || x->bb || x->df || x->db)) {
            index[i] = lower_pad(&p, a, x, op);
        } else if ((x->kind == kView || x->kind == kSoftmax || x->kind == kConcat) && (x->axis >= 3 || !single)) {
            index[i] = lower_axis(&p, g->v, x, op);
        } else if ((x->kind == kReduce && (x->axes >= 8 || x->sub == kPoolMax || x->sub == kReduceMin ||
                                            (!single && (x->axes & 1)))) ||
                   (x->kind == kTranspose && (!single || x->perm[3] != 3 || x->perm[4] != 4))) {
            index[i] = lower_permutation(&p, a, x, op);
        } else if (x->kind == kConv) {
            index[i] = lower_conv(&p, a, x, op);
        } else if (x->kind == kElt) {
            index[i] = lower_elt(&p, g->v, x, op);
        } else if (!single && (x->kind == kMatMul || (x->kind == kGoc && (x->bias || x->scale)))) {
            for (int k = 0; k < x->n_in; k++)
                op.in[k] = channel_first(&p, op.in[k], &g->v[x->in[k]]);
            op.h *= x->batch * x->depth;
            index[i] = channel_back(&p, emit(&p, op), x);
        } else {
            op.c *= op.batch * op.depth;
            index[i] = emit(&p, op);
        }
        if (index[i] < 0) { free(index); free(p.v); return fail(err, n, "out of memory"); }
    }
    for (int i = 0; i < total; i++) {
        p.v[index[i]].batch = g->v[i].batch;
        p.v[index[i]].depth = g->v[i].depth;
    }
    for (int i = 0; i < g->n_out; i++) {
        g->out_value[i] = index[g->out_value[i]];
        p.v[g->out_value[i]].is_output = 1;
    }
    free(index);
    g->source = g->v; g->n_source = total;
    g->v = p.v; g->n_units = p.count - first;
    return 0;
}
