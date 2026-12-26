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

static int lower_images(Plan *p, const Unit *src, const Unit *x, Unit op)
{
    // ggml has direct dense and depthwise conv. Other groups are independent
    // dense convolutions over disjoint input channels and output filters.
    int groups = op.kind == kConv && (op.c != op.groups || op.cin != op.groups) ? op.groups : 1;
    const int count = x->batch * x->depth * groups;
    for (int k = 0; k < op.n_in; k++)
        op.in[k] = frames(p, op.in[k], &src[x->in[k]], 0);
    int *values = malloc((size_t)count * sizeof(int));
    if (!values) return -1;
    for (int i = 0; i < count; i++) {
        Unit u = op;
        for (int k = 0; k < op.n_in; k++) {
            const Unit *t = &src[x->in[k]];
            int batch = t->batch == 1 ? 0 : i / groups / x->depth;
            int z = t->depth == 1 ? 0 : i / groups % x->depth;
            int first = ((batch * t->depth + z) * groups + i % groups) * (t->c / groups);
            u.in[k] = slice(p, op.in[k], first, t->c / groups);
        }
        if (groups > 1) {
            u.cin /= groups; u.c /= groups; u.groups = 1;
            u.kernel += (size_t)(i % groups) * u.cin * u.c * u.kh * u.kw;
        }
        values[i] = emit(p, u);
        if (values[i] < 0) { free(values); return -1; }
    }
    int result = join(p, values, count);
    free(values);
    return frames(p, result, x, 1);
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
        const int grouped = x->kind == kConv && x->groups > 1 && (x->cin != x->groups || x->c != x->groups);
        if ((!grouped && single) || i < first || x->kind == kReshape || x->kind == kNeuron ||
            x->kind == kPool || x->kind == kResize || (x->kind == kGoc && !x->bias && !x->scale) ||
            (x->kind == kReduce && !(x->axes & 1)) || (x->kind == kSoftmax && x->axis != 0)) {
            op.c *= op.batch * op.depth;
            index[i] = emit(&p, op);
        } else {
            index[i] = lower_images(&p, g->v, x, op);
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
