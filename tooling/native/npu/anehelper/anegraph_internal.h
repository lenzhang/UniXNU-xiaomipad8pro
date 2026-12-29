// SPDX-License-Identifier: BSD-2-Clause-Patent
// The loaded form of a compiler input graph, shared by its readers (anegraph.c, anemil.c), the translation for the DSP
// (anenpu.c) and the plain executor (anegraph_cpu.c). Not an interface for anything else.
#ifndef PIANO_ANEGRAPH_INTERNAL_H
#define PIANO_ANEGRAPH_INTERNAL_H
#include <stddef.h>

#include "anegraph.h"
#include "anenames.h"

enum { kConv, kGoc, kElt, kNeuron, kReduce, kView, kConcat, kPool, kResize, kPad, kReshape, kTranspose, kMatMul, kSoftmax, kSample, kNorm };
enum { kAdd, kMul, kMax, kMin, kSub, kDiv };             // kElt
enum { kRelu, kClamp, kSigmoid, kRsqrt, kTanh, kExp, kGelu, kReplace };      // kNeuron; kGelu: by tanh; kReplace: hi where the value is lo
enum { kAvg, kSum, kPoolMax };                           // kReduce, kPool
enum { kLinear, kNearest };                              // kResize
enum { kHalfPixel, kAlignCorners, kAsymmetric };         // kResize, kSample: where the output grid sits on the input
enum { kFill, kReplicate, kReflect };                    // kPad
enum { kMaxWeightFiles = 4, kMaxDim = 1 << 14, kMaxElems = 1 << 28, kMaxInputs = 64 };

typedef struct {
    int kind, sub;           // kind -1: graph input, -2: graph constant
    char *name;
    int in[kMaxInputs], n_in; // value indices (inputs, then constants, then units)
    int c, h, w;             // output shape
    int last_use;            // last unit index reading this value (-1: never)
    int is_output;
    int readers;        // units that read this value
    float *data;             // constants: the values (owned)
    // Conv, Pooling
    int kh, kw, sy, sx, dy, dx, pt, pb, pl, pr, groups, cin, exclude_pad;
    float *kernel;           // [kh][kw][cout][cin/groups]
    // GOC: y = (x + bias) * scale
    float *scale, *bias;     // per channel (or NULL)
    float scale_s, bias_s;   // scalar terms (1, 0 when absent)
    float lo, hi;            // clamp range
    int axes;                // Reduction: bit 0 channel, 1 height, 2 width
    int axis, off;           // InputView, Concat: 0 channel, 1 height, 2 width
    double fy, fx;           // Resize
    int grid;                // Resize
    int cf, cb;              // Padding: channels added in front / behind (pt, pb, pl, pr as for Conv; sub = the mode; lo = the fill value)
    int perm[3];             // Transpose: perm[destination axis] = source axis
    // Sample: in[1] holds one (x, y) position per output pixel as [height][width][2], from -1 (first sample) to 1 (last);
    // linear between the four neighbours, a neighbour outside the input counts as lo.
    // Norm: every row (the width) less its mean, by the root of its variance + lo.
} Unit;

struct AGGraph {
    int n_in, n_const, n_units, n_out;
    Unit *v;                 // n_in inputs, n_const constants, n_units units
    int *out_value;          // value index per output
    char **out_name;
    long long *out_row, *out_plane, *in_row, *in_plane;   // stated surface strides (0 = not stated)
    int *in_bytes, *in_interleave;                         // input element size (4: float32, 2: float16, 1: 8-bit) and channels side by side
    int *out_bytes;                                        // output element size (2 or 4)
    int from_mil;                                          // built from a model.mil (anemil.c)
    struct { void *base; size_t size; } wf[kMaxWeightFiles];
    int n_wf;
    ANNames number;          // of a value by its name, while a net.plist is read
    char net_name[128];      // the network's name in the graph file (the procedure name the clients are told)
    void *packed;            // ag_unpack: the block the units' own memory points into (freed with the graph)
    unsigned char digest[32];// of the model.mil and weight files the graph was built from (anemil.c): an ML Program
    int has_digest;          // 1 when digest is set
    int from_cache;          // 1 when ag_load_mil read the graph from its persistent cache
};

#endif
