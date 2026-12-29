// SPDX-License-Identifier: BSD-2-Clause-Patent
// What the helper (aneworker.c) and its children (anedsp_child.c, anecpu_child.c) say to each other: fixed-size messages
// on a stream socket. Jobs and tensors travel in shared memory whose descriptors come with BUILD and with the first RUN.
#ifndef PIANO_ANEWORKER_WIRE_H
#define PIANO_ANEWORKER_WIRE_H
#include <stdint.h>

enum { kAWSocket = 3, kAWSlots = 64, kAWMaxFds = 2 };      // the child's end of the socket; programs a child can hold
enum {
    kAWUp = 1,       // child, once: ready to work (or why not)
    kAWBuild,        // helper: slot, sizes; descriptors: the job, the inputs
    kAWBuilt,        // child: result, sizes; the CPU child has written the output shapes into the job
    kAWRun,          // helper: slot; the inputs are in place. out_bytes not 0: the descriptor of the outputs comes with it
    kAWRan,          // child: result; the outputs are in place
    kAWDrop,         // helper: slot, which is not at work; no answer
};
enum { kAWGood, kAWRefused, kAWNoMemory, kAWFailed,
       kAWLost,         // never sent: the child ended or did not answer
       kAWUnfit };      // never sent: the child built it, and the helper found that this program cannot use it

typedef struct {
    uint32_t kind, slot, result;
    uint32_t device_nodes, nodes;
    uint32_t reserved;
    uint64_t job_bytes, in_bytes, out_bytes;
    uint64_t bytes;              // child: memory this program holds
    uint64_t total_bytes;        // child: all its memory (0: the sum of its programs)
    double seconds;              // child: the time the work took. The helper believes no more than its own clock saw
    char text[160];
} AWMessage;
#endif
