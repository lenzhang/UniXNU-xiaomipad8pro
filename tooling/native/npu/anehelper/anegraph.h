// SPDX-License-Identifier: BSD-2-Clause-Patent
// A neural-engine program read into units, for the translation that runs it on the DSP (anenpu.c): a compiler input graph
// (net.plist + weights), or the model.mil of a Core ML "ML Program" (anemil.c) named by a store entry. Unit kinds we have no
// checked meaning for are refused at load; such a program runs on the CPU, where the system's own runtime reads the network.
// The units' semantics: tooling/native/npu/anegraph/graph.py, checked against the system runtime on a Mac.
#ifndef PIANO_ANEGRAPH_H
#define PIANO_ANEGRAPH_H
#include <stddef.h>
#include <stdint.h>

typedef struct AGGraph AGGraph;

typedef struct {
    const char *name;   // input name, or the output's name ("x@output"); owned by the graph
    int c, h, w;
    long long row_stride, plane_stride;   // bytes, as the graph states them for the surface layout; 0 = not stated
    int elem_bytes;     // 4: float32 elements; 2: float16; 1: 8-bit unsigned (an input fed from a pixel buffer)
    int interleave;     // channels stored side by side in a row (1: one plane per channel)
} AGPort;

// Load DIR/net.plist and map the weight files it names: the file of that base name in DIR, else the absolute path
// itself when that file is readable by everyone (a model's own weight file, read in place).
// Returns NULL and writes a reason into err when the graph uses anything this reader does not know or references bytes
// outside a weight file.
// A DIR that holds a program table instead (kAGTableName, see anemil.h) is loaded from the model.mil the table names.
AGGraph *ag_load(const char *dir, char *err, size_t errlen);
// The same with the caller's own rule for opening a weight file: named is the string in the graph (a base name or an
// absolute path); return a descriptor (closed by the loader) or -1 for "not available".
typedef int (*AGOpenWeights)(void *ctx, const char *dir, const char *named);
// The caller's rule for a file of a model folder: rel is relative to bundle, without "..".
typedef int (*AGOpenModel)(void *ctx, const char *bundle, const char *rel);
// a NULL member: the default rule. cache_root (NULL: no cache of the lowered graph), cache_version (NULL: the helper's
// build version) and cache_limit (0: the cache's own bound): the persistent compiled-graph cache of an ML Program.
typedef struct { AGOpenWeights weights; AGOpenModel model; void *ctx;
                 const char *cache_root; const char *cache_version; uint64_t cache_limit; } AGOpeners;
AGGraph *ag_load_with(const char *dir, const AGOpeners *openers, char *err, size_t errlen);
int ag_is_mil(const AGGraph *g);             // 1: built from a model.mil
void ag_free(AGGraph *g);

int ag_input_count(const AGGraph *g);
int ag_output_count(const AGGraph *g);
AGPort ag_input(const AGGraph *g, int i);
AGPort ag_output(const AGGraph *g, int i);   // name is the output's name ("x@output"); shape known after ag_load
int ag_unit_count(const AGGraph *g);
const char *ag_network_name(const AGGraph *g);
int ag_from_cache(const AGGraph *g);         // 1: ag_load_mil read the graph from its persistent cache

// A graph as one pointerless payload for the disk cache (anecache.c): all fields, units and their weights. ag_pack
// allocates *out (free with free()); ag_unpack takes ownership of block (also when it returns NULL, when block is not one
// ag_pack of the same build made). 0, or -1 on an invalid graph or no memory.
int ag_pack(const AGGraph *g, void **out, size_t *len);
AGGraph *ag_unpack(void *block, size_t len);

#endif
