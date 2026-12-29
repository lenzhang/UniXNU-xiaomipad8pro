// SPDX-License-Identifier: BSD-2-Clause-Patent
// The job the helper gives its CPU children (anecpu.c, anecpu_child.c): a network in a folder of the store, one of its
// configurations, and the tensors that go in and out as float32 in shared memory, one after another.
#ifndef PIANO_ANECPU_WIRE_H
#define PIANO_ANECPU_WIRE_H
#include <stddef.h>
#include <stdint.h>

// The job's folder has two folders in it: the network's files, whose names may be a client's choice, and the cache. What is
// beside them belongs to the helper.
#define kACNetFolder "net"
#define kACNetFile "model.espresso.net"
#define kACShapeFile "model.espresso.shape"
#define kACWeightsFile "model.espresso.weights"
#define kACMilFile "model.mil"
#define kACCacheFolder "cache"                  // the one place the child may write to: the runtime's compiled form
enum { kACNet = 1, kACMil = 2 };

typedef struct {
    char name[512];                            // in the network
    uint32_t shape[4];                         // batch, channels, height, width; an output's is written by the child
} ACTensor;

typedef struct {
    uint32_t kind, n_in, n_out;
    uint32_t prove;                            // run once as a part of the build
    char dir[1024], config[128], function[128];      // an ML Program: the configuration key and the cut's function ("main")
    ACTensor tensor[];                         // inputs, then outputs
} ACJob;

static inline size_t ac_count(const uint32_t s[4]) { return (size_t)s[0] * s[1] * s[2] * s[3]; }
// Where the tensor after one at `at` of count elements starts.
static inline size_t ac_after(size_t at, size_t count) { return (at + count * sizeof(float) + 63) & ~(size_t)63; }

#endif
