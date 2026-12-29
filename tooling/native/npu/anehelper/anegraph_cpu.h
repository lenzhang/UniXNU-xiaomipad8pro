// SPDX-License-Identifier: BSD-2-Clause-Patent
// Plain CPU execution of a loaded graph. The tests check the reader (anegraph.c, anemil.c) with it, against
// tooling/native/npu/anegraph/graph.py and a Mac's engine; the DSP's child checks with it that the DSP computes a program
// correctly before it is used (np_check in anenpu.h). It answers no request: what the DSP does not compute, the system's own
// CPU runtime does (anecpu_child.c).
#ifndef PIANO_ANEGRAPH_CPU_H
#define PIANO_ANEGRAPH_CPU_H
#include <stddef.h>

#include "anegraph.h"

// inputs[i]: float32 [c*h*w] for input i. outputs[i]: caller buffer of c*h*w floats for output i.
// fp16 != 0 rounds every tensor to float16 as the hardware format does. Returns 0, or -1 with err filled.
int ag_run(AGGraph *g, const float *const *inputs, float *const *outputs, int fp16, char *err, size_t errlen);

#endif
