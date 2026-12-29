// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "anegraph_flat.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "anegraph_internal.h"

enum { kMagic = 0x32464741, kAlign = 64, kPointers = 5 };      // "AGF2"

typedef struct {
    uint32_t magic, unit_bytes;
    int32_t n_in, n_const, n_units, n_out;
    uint64_t total;                  // of the whole block
    uint64_t out_value, units;       // offsets
    unsigned char digest[32];        // of the model.mil and weights the graph came from, when has_digest
    uint32_t has_digest;
} Header;

static size_t aligned(size_t n) { return (n + kAlign - 1) & ~(size_t)(kAlign - 1); }
static int values(const AGGraph *g) { return g->n_in + g->n_const + g->n_units; }

// A unit's own memory: the address of each pointer member and the bytes behind it.
static void owned(Unit *u, void **at[kPointers], size_t bytes[kPointers])
{
    const size_t channels = (size_t)u->c * sizeof(float);
    at[0] = (void **)&u->name;   bytes[0] = u->name ? strlen(u->name) + 1 : 0;
    at[1] = (void **)&u->data;   bytes[1] = u->data ? channels * (size_t)u->h * (size_t)u->w : 0;
    at[2] = (void **)&u->kernel; bytes[2] = u->kernel ? channels * (size_t)(u->cin / u->groups) * (size_t)u->kh * (size_t)u->kw : 0;
    at[3] = (void **)&u->scale;  bytes[3] = u->scale ? channels : 0;
    at[4] = (void **)&u->bias;   bytes[4] = u->bias ? channels : 0;
}

size_t ag_flat_bytes(const AGGraph *g)
{
    size_t total = aligned(sizeof(Header)) + aligned((size_t)g->n_out * sizeof(int)) + aligned((size_t)values(g) * sizeof(Unit));
    void **at[kPointers];
    size_t bytes[kPointers];
    for (int i = 0; i < values(g); i++) {
        Unit u = g->v[i];
        owned(&u, at, bytes);
        for (int k = 0; k < kPointers; k++) total += aligned(bytes[k]);
    }
    return total;
}

void ag_flat_write(const AGGraph *g, void *block)
{
    uint8_t *b = block;
    Header h;
    memset(&h, 0, sizeof h);
    h.magic = kMagic; h.unit_bytes = sizeof(Unit);
    h.n_in = g->n_in; h.n_const = g->n_const; h.n_units = g->n_units; h.n_out = g->n_out;
    h.out_value = aligned(sizeof(Header));
    memcpy(h.digest, g->digest, sizeof h.digest);
    h.has_digest = (uint32_t)!!g->has_digest;
    h.units = h.out_value + aligned((size_t)g->n_out * sizeof(int));
    memcpy(b + h.out_value, g->out_value, (size_t)g->n_out * sizeof(int));
    size_t next = h.units + aligned((size_t)values(g) * sizeof(Unit));
    void **at[kPointers];
    size_t bytes[kPointers];
    for (int i = 0; i < values(g); i++) {
        Unit u = g->v[i];
        owned(&u, at, bytes);
        for (int k = 0; k < kPointers; k++) {
            if (!bytes[k]) { *at[k] = NULL; continue; }
            memcpy(b + next, *at[k], bytes[k]);
            *at[k] = (void *)(uintptr_t)next;             // in the block a pointer member holds the offset (0: none)
            next += aligned(bytes[k]);
        }
        memcpy(b + h.units + (size_t)i * sizeof u, &u, sizeof u);
    }
    h.total = next;
    memcpy(b, &h, sizeof h);
}

AGGraph *ag_flat_open(void *block, size_t bytes)
{
    uint8_t *b = block;
    Header h;
    if (bytes < sizeof h) return NULL;
    memcpy(&h, b, sizeof h);
    if (h.magic != kMagic || h.unit_bytes != sizeof(Unit) || h.total > bytes || h.n_in < 0 || h.n_const < 0 || h.n_units < 0 || h.n_out < 0) return NULL;
    AGGraph *g = calloc(1, sizeof *g);
    if (!g) return NULL;
    g->n_in = h.n_in; g->n_const = h.n_const; g->n_units = h.n_units; g->n_out = h.n_out;
    memcpy(g->digest, h.digest, sizeof g->digest);
    g->has_digest = (int)!!h.has_digest;
    g->v = malloc((size_t)values(g) * sizeof *g->v + 1);
    g->out_value = malloc((size_t)g->n_out * sizeof *g->out_value + 1);
    if (!g->v || !g->out_value) { ag_flat_close(g); return NULL; }
    memcpy(g->v, b + h.units, (size_t)values(g) * sizeof *g->v);
    memcpy(g->out_value, b + h.out_value, (size_t)g->n_out * sizeof *g->out_value);
    void **at[kPointers];
    size_t unused[kPointers];
    for (int i = 0; i < values(g); i++) {
        Unit *u = &g->v[i];
        void *none[kPointers] = {u->name, u->data, u->kernel, u->scale, u->bias};
        u->name = NULL; u->data = u->kernel = u->scale = u->bias = NULL;
        owned(u, at, unused);
        for (int k = 0; k < kPointers; k++) {
            const uint64_t off = (uintptr_t)none[k];
            if (off >= h.total) { ag_flat_close(g); return NULL; }
            if (off) *at[k] = b + off;
        }
    }
    return g;
}

void ag_flat_close(AGGraph *g)
{
    if (!g) return;
    free(g->v); free(g->out_value);
    free(g);
}

size_t ag_flat_port(const AGGraph *g, int outputs, int i)
{
    size_t at = 0;
    for (int k = 0; k < i; k++) {
        const Unit *u = &g->v[outputs ? g->out_value[k] : k];
        at += aligned((size_t)u->c * (size_t)u->h * (size_t)u->w * sizeof(float));
    }
    return at;
}
