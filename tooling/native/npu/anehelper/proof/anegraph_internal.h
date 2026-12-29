// SPDX-License-Identifier: BSD-2-Clause-Patent
// The loaded form of a compiler input graph, shared by the executors (anegraph.c: plain CPU; aneggml.c: the graph
// library with its DSP backend). Not an interface for anything else.
#ifndef PIANO_ANEGRAPH_INTERNAL_H
#define PIANO_ANEGRAPH_INTERNAL_H
#include <stddef.h>

#include "anegraph.h"

enum { kConv, kGoc, kElt, kNeuron, kReduce, kView, kConcat, kPool, kResize, kPad, kReshape, kTranspose, kMatMul, kSoftmax };
enum { kAdd, kMul, kMax, kMin };                         // kElt
enum { kRelu, kClamp, kSigmoid, kRsqrt, kTanh };         // kNeuron
enum { kAvg, kSum, kPoolMax, kReduceMin };                           // kReduce, kPool
enum { kLinear, kNearest };                              // kResize
enum { kMaxWeightFiles = 4, kMaxDim = 1 << 14, kMaxElems = 1 << 28, kMaxInputs = 64 };

typedef struct {
    int kind, sub;           // kind -1: graph input, -2: graph constant
    char *name;
    int in[kMaxInputs], n_in; // value indices (inputs, then constants, then units)
    int c, h, w;             // physical output shape after lowering
    int batch, depth;        // logical B,C,D,H,W before lowering
    int last_use;            // last unit index reading this value (-1: never)
    int is_output;
    float *data;             // constants: the values (owned)
    // Conv, Pooling
    int kh, kw, sy, sx, pt, pb, pl, pr, groups, cin, exclude_pad;
    int dy, dx;              // distance between non-inserted convolution taps
    float *kernel;           // [kh][kw][cout][cin/groups]
    // GOC: y = (x + bias) * scale
    float *scale, *bias;     // per channel (or NULL)
    float scale_s, bias_s;   // scalar terms (1, 0 when absent)
    float lo, hi;            // clamp range
    int axes;                // Reduction bits in axis order C,H,W,B,D
    int axis, off;           // InputView, Concat, Softmax: C,H,W,B,D
    double fy, fx;           // Resize
    int cf, cb;              // Padding: channels added in front / behind (pt, pb, pl, pr as for Conv; lo = the fill value)
    int bf, bb, df, db;      // Padding: batch and depth
    int perm[5];             // Transpose: perm[destination axis] = source axis
} Unit;

struct AGGraph {
    int n_in, n_const, n_units, n_out;
    Unit *source;            // owns names, kernels and weights borrowed by the lowered units
    int n_source;
    Unit *v;                 // n_in inputs, n_const constants, n_units units
    int *out_value;          // value index per output
    char **out_name;
    long long *out_row, *out_plane, *in_row, *in_plane;   // stated surface strides (0 = not stated)
    int *in_bytes, *in_interleave;                         // input element size (2: float16, 1: 8-bit) and channels side by side
    struct { void *base; size_t size; } wf[kMaxWeightFiles];
    int n_wf;
    char net_name[128];      // the network's name in the graph file (the procedure name the clients are told)
};

#endif
