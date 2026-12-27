// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// A small graph written in C instead of read from a program: for the first programs a DSP session has to compute
// (aneprobe.c) and for the tests of the translation. Inputs come first, then constants, then units, as in every AGGraph.
#ifndef PIANO_ANEMAKE_H
#define PIANO_ANEMAKE_H
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "anegraph_internal.h"

enum { kMakeValues = 48, kMakeOutputs = 16 };
typedef struct { AGGraph g; Unit v[kMakeValues]; int out[kMakeOutputs], in_bytes[kMakeValues]; char name[kMakeValues][8]; } AMGraph;

static inline Unit *am_new(AMGraph *m, int kind, int sub, int c, int h, int w)
{
    const int i = m->g.n_in + m->g.n_const + m->g.n_units;
    Unit *x = &m->v[i];
    snprintf(m->name[i], sizeof m->name[i], "v%d", i);
    *x = (Unit){.kind = kind, .sub = sub, .name = m->name[i], .c = c, .h = h, .w = w, .last_use = -1, .kh = 1, .kw = 1, .sy = 1, .sx = 1, .dy = 1, .dx = 1, .groups = 1,
                .scale_s = 1, .fy = 1, .fx = 1};
    if (kind == -1) m->in_bytes[i] = 2;
    kind == -1 ? m->g.n_in++ : kind == -2 ? m->g.n_const++ : m->g.n_units++;
    return x;
}
static inline int am_id(const AMGraph *m, const Unit *x) { return (int)(x - m->v); }
static inline Unit *am_input(AMGraph *m, int c, int h, int w) { return am_new(m, -1, 0, c, h, w); }
static inline Unit *am_constant(AMGraph *m, int c, int h, int w, float *data) { Unit *x = am_new(m, -2, 0, c, h, w); x->data = data; return x; }
// n_in units follow.
static inline Unit *am_unit(AMGraph *m, int kind, int sub, int c, int h, int w, int n_in, ...)
{
    Unit *x = am_new(m, kind, sub, c, h, w);
    va_list ap;
    va_start(ap, n_in);
    for (int i = 0; i < n_in; i++) x->in[i] = am_id(m, va_arg(ap, Unit *));
    va_end(ap);
    x->n_in = n_in;
    if (kind == kConv) x->cin = m->v[x->in[0]].c;
    return x;
}
static inline void am_output(AMGraph *m, const Unit *x) { m->out[m->g.n_out++] = am_id(m, x); }
// The graph is complete: who reads what.
static inline AGGraph *am_done(AMGraph *m)
{
    const int total = m->g.n_in + m->g.n_const + m->g.n_units;
    m->g.v = m->v; m->g.out_value = m->out; m->g.in_bytes = m->in_bytes;
    for (int i = 0; i < total; i++) { m->v[i].readers = 0; m->v[i].last_use = -1; m->v[i].is_output = 0; }
    for (int i = 0; i < total; i++) for (int k = 0; k < m->v[i].n_in; k++) {
        Unit *x = &m->v[m->v[i].in[k]];
        x->readers++;
        x->last_use = i;
    }
    for (int i = 0; i < m->g.n_out; i++) m->v[m->out[i]].is_output = 1;
    return &m->g;
}
#endif
