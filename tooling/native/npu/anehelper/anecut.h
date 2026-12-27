// SPDX-License-Identifier: BSD-2-Clause-Patent
// Cut an older-format network at a program's tensors: only the layers between them stay, so that the system's CPU runtime
// takes the program's inputs as the network's own (it ignores an input that is declared in the middle of a network). The
// text comes from a file a client chose and is read in the root helper: every size is bounded, nothing in it is trusted,
// and what stays of it is copied unchanged for a process without rights to interpret. (An ML Program: ag_cut_mil.)
#ifndef PIANO_ANECUT_H
#define PIANO_ANECUT_H
#include <stddef.h>

#include "aneport.h"

typedef struct { char *text; size_t len; } ACText;       // NUL-terminated; free with ac_free
void ac_free(ACText *t);

// The text of a file's content: as it is, or unpacked when it is a "pbz" container. 0, or -1 with the reason in err.
int ac_unpack(const void *file, size_t len, ACText *out, char *err, size_t errlen);

// The 8-bit outputs in program receive their scale from the network (APPort.steps), for every procedure.
// net and shape: the two texts of the network (shape may have no text). The new network names weights_name as its weight
// file; stored_name receives the name the old one gives, a plain file name ("" when it gives none).
typedef struct { int layers, kept; char stored_name[256]; } ACInfo;
int ac_cut_net(const ACText *net, const ACText *shape, APProgram *program, const char *weights_name, ACText *net_out, ACText *shape_out,
               ACInfo *info, char *err, size_t errlen);

#endif
