// SPDX-License-Identifier: BSD-2-Clause-Patent
// A loaded graph as one block of bytes without pointers, so that another process built from the same sources can
// use it from shared memory: the helper loads and checks a program once and hands the result to its DSP child.
// Also the one layout both sides use for a program's tensors in shared memory.
#ifndef PIANO_ANEGRAPH_FLAT_H
#define PIANO_ANEGRAPH_FLAT_H
#include <stddef.h>

#include "anegraph.h"

size_t ag_flat_bytes(const AGGraph *g);
void ag_flat_write(const AGGraph *g, void *block);              // ag_flat_bytes(g) bytes

// The graph in a block: weights, constants and names stay in the block, which must outlive the result. NULL when the
// block is not one that ag_flat_write of the same build made. Freed with ag_flat_close (not ag_free).
AGGraph *ag_flat_open(void *block, size_t bytes);
void ag_flat_close(AGGraph *g);

// Where port i's float32 [c*h*w] starts in the region of all inputs (outputs = 0) or all outputs, in bytes;
// i = the port count gives the region's size.
size_t ag_flat_port(const AGGraph *g, int outputs, int i);

#endif
