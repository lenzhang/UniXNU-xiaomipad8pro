// SPDX-License-Identifier: BSD-2-Clause-Patent
// What a neural-engine program exchanges with its callers: its procedures (one per configuration of the network), and for
// each the tensors with their place in a surface. Read from the compiler's input (net.plist), from the table of an ML
// Program (anemil.h), or from the compiled file of a program compiled ahead of time. Nothing of the network itself is read here, so this says nothing about who can compute it.
#ifndef PIANO_ANEPORT_H
#define PIANO_ANEPORT_H
#include <stddef.h>
#include <stdint.h>

#include "anegraph.h"

enum { kAPMaxProcedures = 256, kAPMaxPorts = 255, kAPMaxPixel = 4, kAPNameBytes = 512 };

typedef struct {
    char name[kAPNameBytes];       // as the program names it ("x", "y@output")
    char blob[kAPNameBytes];       // as the network names it
    int output, elem_bytes;        // 1: 8-bit (pixels, outputs in whole numbers), 2: float16, 4: float32
    // An 8-bit output: the byte is the network's value times steps, -128..127 when below_zero, else 0..255. steps is the
    // network's own number (anecut.h); 0 until the cut has read it.
    int below_zero;
    float steps;
    int n, c, d, h, w;             // an older-format network does not state an output's shape: 0 until ap_set_shape
    int interleave;                // channels side by side in a row
    long long batch, plane, depth, row;   // strides in bytes
    int deep;                      // the tensor has a depth axis: the runtime keeps it as channels, and the channels as batch
    // An 8-bit input is fed from a picture. The program itself turns its c values per pixel into the network's net_c:
    // v = matrix[net_c][c] * pixel + bias. net_c is 0 for every other port.
    int net_c;
    float matrix[kAPMaxPixel][kAPMaxPixel], bias[kAPMaxPixel];
} APPort;

typedef struct {
    char name[128];                // as the clients are told
    char config[128];              // the network's configuration, "" = its default
    char function[128];            // an ML Program: the function's name in the cut ("main")
    int segment;                   // an ML Program: which of the engine's parts of its function (anemil.c), 0 = the first
    char failed[200];              // an ML Program: why its proof did not build it, "" = built
    double seconds;                // one run on the CPU, about, from the program's proof
    int n_in, n_out;
    APPort *port;                  // inputs, then outputs; each side in the order of the program's symbols (names by bytes)
} APProcedure;

typedef struct {
    int is_mil;
    char model[1100];              // ML Program: path of its model.mil
    int n_proc;
    APProcedure *proc;
} APProgram;

// Read the store entry dir. The opener is the one the graph loader uses for weight files (the colour matrix of an 8-bit
// input lies in one). Returns 0, or -1 with the reason in err (then nothing has to be freed).
int ap_read(const char *dir, const AGOpeners *openers, APProgram *out, char *err, size_t errlen);
// A program compiled ahead of time: its compiled file (anehwx.h) and the network beside it, both opened by the
// openers' model rule (the helper's: with the client's rights). The network is computed in the older format (is_mil 0); net receives
// its path, also when the program is then refused. Returns 0, or -1 with the reason in err.
int ap_read_compiled(const char *file, const AGOpeners *openers, APProgram *out, char *net, size_t net_len, char *err, size_t errlen);
void ap_free(APProgram *p);

// The shape the runtime gives an output: batch, channels, height, width of its blob. Returns 0, or -1 when the surface the
// program states cannot hold it, or when the shape is known and is another one.
int ap_set_shape(APPort *port, const uint32_t blob[4], char *err, size_t errlen);
// The runtime's blob for a port: batch, channels, height, width.
void ap_blob_shape(const APPort *port, uint32_t blob[4]);

size_t ap_count(const APPort *port);          // elements
uint64_t ap_span(const APPort *port);         // bytes from the surface's start to the last element's end, 0 = the strides cannot hold it
uint64_t ap_surface(const APPort *port);      // bytes the strides describe, padding included

// Between a surface and packed float32 in the order batch, channel, depth, height, width.
void ap_load(const APPort *port, const void *surface, float *packed);          // as stored: pixels stay 0..255
void ap_load_net(const APPort *port, const void *surface, float *packed);      // as the network wants it: net_c channels of a picture
void ap_store(const APPort *port, const float *packed, void *surface);
// Whether every value is a number: a byte says nothing of one that is none.
int ap_numbers(const APPort *port, const float *packed);
size_t ap_net_count(const APPort *port);      // elements of ap_load_net

#endif
