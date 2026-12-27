// SPDX-License-Identifier: BSD-2-Clause-Patent
// CPU execution of a neural-engine compiler input graph (net.plist + weights) for the tablet-side helper.
// Semantics follow tooling/native/npu/anegraph/graph.py, which is checked against the system runtime on a Mac
// and synthetic layer fixtures (see anegraph/tests).
#ifndef PIANO_ANEGRAPH_H
#define PIANO_ANEGRAPH_H
#include <stddef.h>
#include <stdint.h>

typedef struct AGGraph AGGraph;

typedef struct {
    const char *name;   // input name, or the output's name ("x@output"); owned by the graph
    int c, h, w;        // physical planes, height, width. c = batch * logical channels * depth
    long long row_stride, plane_stride;   // bytes, as the graph states them for the surface layout; 0 = not stated
    int elem_bytes;     // 2: float16 elements; 1: 8-bit unsigned (an input fed from a pixel buffer)
    int interleave;     // channels stored side by side in a row (1: one plane per channel)
    int batch, depth;   // packed float buffers in [batch, channel, depth, height, width] order
} AGPort;

// Load DIR/net.plist and map the weight files it names: the file of that base name in DIR, else the absolute path
// itself when that file is readable by everyone (a model's own weight file, read in place).
// Returns NULL and writes a reason into err when the graph uses anything this executor does not implement
// or references bytes outside a weight file: the caller refuses the model.
AGGraph *ag_load(const char *dir, char *err, size_t errlen);
// The same with the caller's own rule for opening a weight file: named is the string in the graph (a base name or an
// absolute path); return a descriptor (closed by the loader) or -1 for "not available".
typedef int (*AGOpenWeights)(void *ctx, const char *dir, const char *named);
AGGraph *ag_load_with(const char *dir, AGOpenWeights open_weights, void *ctx, char *err, size_t errlen);
void ag_free(AGGraph *g);

int ag_input_count(const AGGraph *g);
int ag_output_count(const AGGraph *g);
AGPort ag_input(const AGGraph *g, int i);
AGPort ag_output(const AGGraph *g, int i);   // name is the output's name ("x@output"); shape known after ag_load
int ag_unit_count(const AGGraph *g);
const char *ag_network_name(const AGGraph *g);

// inputs[i]: float32 [c*h*w] for input i. outputs[i]: caller buffer of c*h*w floats for output i.
// fp16 != 0 rounds every tensor to float16 as the hardware format does. Returns 0, or -1 with err filled.
int ag_run(AGGraph *g, const float *const *inputs, float *const *outputs, int fp16, char *err, size_t errlen);

#endif
