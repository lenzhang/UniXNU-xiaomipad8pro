// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// A loaded program translated into a plan for libpiano_npu_skel.so (../dsp-skel) and run by it on the DSP's matrix and
// vector units, over FastRPC (../../fastrpc). The program's units are the ones anegraph_internal.h lists; one the skeleton
// has no matching operation for is refused with a reason, and the program is then computed on the CPU.
// Not thread safe; one session per process.
#ifndef PIANO_ANENPU_H
#define PIANO_ANENPU_H
#include <stddef.h>

#include "anegraph.h"

typedef struct ANDevice ANDevice;
typedef struct ANPlan ANPlan;

// Opens the DSP session and asks the skeleton who it is: its version, and that it holds the matrix unit and enough of the
// tightly coupled memory. NULL with a reason.
ANDevice *np_open(char *err, size_t errlen);
void np_close(ANDevice *d);                  // after np_free of every plan; ends the DSP process, and with it its power votes
const char *np_about(const ANDevice *d);     // one line: version, memory, units, clock

// NULL with a reason: the program uses something this translation or the skeleton does not cover (*no_memory 0), or there is no
// memory for it (*no_memory 1). The graph itself is not needed any more once this returns.
ANPlan *np_build(ANDevice *d, const AGGraph *g, int *no_memory, char *err, size_t errlen);
void np_free(ANPlan *p);
size_t np_bytes(const ANPlan *p);            // DMA memory it holds
int np_operations(const ANPlan *p);

// inputs / outputs: float32 [C, H, W] per port, in the graph's order. The DSP computes in float16.
// 0; kNPRefused: the skeleton refused the plan (the session is fine); kNPLost: the session is gone.
enum { kNPGood, kNPRefused, kNPLost };
int np_run(ANPlan *p, const float *const *inputs, float *const *outputs, char *err, size_t errlen);
double np_seconds(const ANPlan *p);          // how long the last np_run's call to the DSP took: its computing and the way there and back

// Runs the plan and the plain executor (anegraph_cpu.h) on the same made-up inputs and compares every output: its elements must
// be finite where the reference is, and differ by no more than `tolerance` of the output's root mean square, on the root mean
// square. The graph must be the one the plan was built from. *worst: the largest difference found, by that measure.
// Returns like np_run; kNPRefused also when they differ.
int np_check(ANPlan *p, AGGraph *g, double tolerance, double *worst, char *err, size_t errlen);

// The session computes: three small programs that between them use every operation np_build can emit, each compared with
// the plain executor (aneprobe.c). 0, or -1 with the pass and the reason. log: one line per pass, or NULL.
int np_probe(ANDevice *d, void (*log)(const char *line), char *err, size_t errlen);
#endif
