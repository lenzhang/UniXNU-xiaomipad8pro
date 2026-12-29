// SPDX-License-Identifier: BSD-2-Clause-Patent
// The CPU half of the helper: a program's network as a private folder the CPU child computes from (piano-ane-cpu,
// anecpu_child.c), and one of its procedures as work for that child (aneworker.h).
// The folder holds the network cut at the program's tensors and its weights (net/), the runtime's cache (cache/) and what
// the runtime said about it (proof). Its name is a hash of everything the computation depends on, so the network is never
// changed once it is there, and what the runtime said about it stays true.
#ifndef PIANO_ANECPU_H
#define PIANO_ANECPU_H
#include <stddef.h>
#include <stdio.h>

#include "aneport.h"
#include "anestore.h"
#include "aneworker.h"

typedef struct {
    char dir[1024], name[48];      // the folder; its name in the store, which is held (anestore.h) until ac_release
    int proven;                    // the runtime ran it before: all output shapes and run times in the program are set
    char refused[200];             // the runtime refused it before, in these words
} ACNetwork;

// source: the model as the daemon's record names it. rights: whose files may be read. 0, or -1 with the reason in why.
int ac_prepare(const ASConfig *cfg, const char *source, ASRights *rights, APProgram *program, ACNetwork *out, char *why, size_t why_len);
void ac_release(ACNetwork *network);         // the program is gone: the store may give the folder up
// Keeps the runtime's answer with the folder: refused NULL = every procedure was built, with the shapes and times in program.
int ac_remember(const ACNetwork *network, const APProgram *program, const char *refused);
// The folder all networks are in: the only one the child may write to.
int ac_root(const ASConfig *cfg, char *out, size_t len);

// A procedure as the child's program. prove: one run on zeros belongs to the build. What the pointers name must outlive it.
typedef struct { const ACNetwork *network; const APProgram *program; APProcedure *procedure; int prove; } ACWork;
AWSpec ac_spec(ACWork *work, double build_limit_s);
// Where the values of tensor i start in the memory of all inputs / all outputs, in floats.
size_t ac_input_at(const APProcedure *q, int i);
size_t ac_output_at(const APProcedure *q, int i);

#endif
