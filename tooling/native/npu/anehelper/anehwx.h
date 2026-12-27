// SPDX-License-Identifier: BSD-2-Clause-Patent
// Reader of the external tensor descriptors in a compiled neural-engine program (model.hwx): which tensors a caller
// binds, their shape, element type and surface strides. Nothing else of the program is read or kept.
#ifndef PIANO_ANEHWX_H
#define PIANO_ANEHWX_H
#include <stddef.h>
#include <stdint.h>

enum { kAHWFloat16 = 2, kAHWFloat32 = 4, kAHWUInt8 = 1 };     // element types served; the value is the element size
enum { kAHWNameBytes = 512, kAHWMaxTensors = 255, kAHWMaxProcedures = 256 };

typedef struct {
    char name[kAHWNameBytes];          // as the callers see it ("x", "y@output")
    char procedure[128];               // the procedure it belongs to ("main", "0@default")
    int output, type;
    int n, c, h, w;                    // batch, channels, height, width
    int interleave;                    // channels stored side by side in a row
    long long batch, plane, row;       // strides in bytes
} AHWTensor;

typedef struct {
    char procedure[128];               // the first tensor's
    int procedures;                    // how many the tensors name
    int count;
    AHWTensor *t;                      // inputs and outputs of every procedure in the file's order (owned)
} AHWProgram;

// Read the descriptors from an open file. Every offset is checked against the command it is relative to, and every
// command against the file. Returns 0, or -1 with the reason in err (then nothing has to be freed).
int ahw_read(int fd, AHWProgram *out, char *err, size_t errlen);
void ahw_free(AHWProgram *p);
// An ML Program's compiled file has one or more procedures, each with inputs and outputs, in the file's order.
// 0, or -1 with the reason in err.
int ahw_check_procedures(const AHWProgram *p, char *err, size_t errlen);

#endif
