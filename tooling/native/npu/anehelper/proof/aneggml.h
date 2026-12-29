// SPDX-License-Identifier: BSD-2-Clause-Patent
// A loaded compiler input graph translated into a ggml graph (llama.cpp's tensor library, MIT), so that the
// library's backends run it: its CPU backend on any host, its Hexagon backend on the tablet's DSP. The plain CPU
// executor (anegraph.c) stays the floor and the reference this one is checked against.
#ifndef PIANO_ANEGGML_H
#define PIANO_ANEGGML_H
#include <stddef.h>
#include <stdio.h>

#include "anegraph.h"

typedef struct AGGml AGGml;

// backend_dir: folder with the library's loadable backends. want: the device to prefer ("HTP0", "CPU", ...); the
// CPU backend is always added behind it for operations the device refuses. Returns NULL with a reason when the
// graph uses something this translation does not cover or the device is not there.
AGGml *agg_build(const AGGraph *g, const char *backend_dir, const char *want, char *err, size_t errlen);
void agg_free(AGGml *m);

// inputs / outputs as for ag_run (float32 [C, H, W] per port).
int agg_run(AGGml *m, const float *const *inputs, float *const *outputs, char *err, size_t errlen);

// One line per backend: how many graph nodes it was given, by operation.
void agg_write_placement(AGGml *m, FILE *out);

#endif
