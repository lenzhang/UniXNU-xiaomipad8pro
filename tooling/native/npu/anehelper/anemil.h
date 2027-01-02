// SPDX-License-Identifier: BSD-2-Clause-Patent
// Build the executor's graph from the model.mil of a Core ML "ML Program" and its weight file. The compiled program
// says which tensors the callers bind (anehwx.h); the part of the model's function between those tensors is translated
// into the same units a compiler input graph gives. An operation without a translation refuses the model by name.
#ifndef PIANO_ANEMIL_H
#define PIANO_ANEMIL_H
#include <stddef.h>
#include <stdio.h>

#include "anegraph.h"
#include "anehwx.h"
#include "aneport.h"

// model_mil: absolute path of the file; its folder is the bundle that weight paths ("@model_path/...") are relative to.
AGGraph *ag_load_mil(const char *model_mil, const AHWProgram *program, const AGOpeners *openers, char *err, size_t errlen);

// Does the model.mil that is open as fd define this function? (By its text alone: nothing is parsed.)
int ag_mil_has_function(int fd, const char *name, size_t len);

// The same part of the function each procedure selects as a MIL program of its own, for the system's runtime: the
// statements between the procedure's tensors, unchanged, with those tensors as the function's inputs and results. Sets
// each port's blob to the tensor's name in the model, and each procedure's configuration, segment and function (its entry
// function in the cut: "main" when there is only one). Each weight file the statements name is handed to keep, open (rel is not NUL-terminated,
// relative to the model's folder and without ".."); keep returns 0, or anything else to refuse.
typedef int (*AGKeepFile)(void *ctx, const char *rel, int rel_len, int fd);
int ag_cut_mil(const char *model_mil, APProgram *program, const AGOpeners *openers, FILE *out, AGKeepFile keep, void *ctx, char *err, size_t errlen);

// The program table: a store entry's only file for such a model. Text: "mil-source 2", the model path, the number of
// procedures, then for each in the compiled file's order its name, its tensor count and one tensor per line; no model content.
#define kAGTableName "mil-source"
int ag_write_table(const char *path, const char *model_mil, const AHWProgram *program);     // creates path; 0 or -1
int ag_read_table(const char *path, char *model_mil, size_t len, AHWProgram *program, char *err, size_t errlen);
// The graph of one of its procedures, by name; NULL: of the only one there is.
AGGraph *ag_load_table(const char *path, const char *procedure, const AGOpeners *openers, char *err, size_t errlen);

#endif
