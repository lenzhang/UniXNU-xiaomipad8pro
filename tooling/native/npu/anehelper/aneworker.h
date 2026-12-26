// SPDX-License-Identifier: BSD-2-Clause-Patent
// One child process that computes for the helper: started, watched and replaced here. The DSP session's child and the
// system CPU runtime's children are three uses of this file. A library in a child may abort, hang or be fed a malformed
// file: whatever happens to it, every call made here ends with exactly one done(), within its limit.
// Nothing here waits, except aw_destroy. Not thread safe: everything is called from the helper's service loop.
#ifndef PIANO_ANEWORKER_H
#define PIANO_ANEWORKER_H
#include <stdint.h>
#include <stdio.h>

#include "aneworker_wire.h"

typedef struct AWorker AWorker;
typedef struct AWProgram AWProgram;
typedef struct AWCall AWCall;

enum { kAWMaxArgs = 6 };
typedef struct {
    const char *name;                // in the log and in the state line
    const char *child;               // path of the child's binary
    const char *args[kAWMaxArgs];    // after the path, up to the first NULL
    const char *const *env;          // NULL: the helper's own
    int confined;                    // start it without a bootstrap port: it finds no system service, the engine's daemons included
    int on_demand;                   // start with the first call, end when no program is left in it; else: hold a session (started at
                                     // once; after a loss or an idle end a call starts it again, see aw_call)
    int patient;                     // calls wait for a child that is being started; else they are only taken by one that is up
    int lanes;                       // programs at work at one time (1)
    uint64_t budget;                 // memory for all programs
    int max_programs;                // kAWSlots
    double open_limit_s;             // from the start to kAWUp: 20
    double retry_s, retry_max_s;     // the earliest a lost child is replaced, by a call (never by the clock alone): 30, doubling to 3600
    int forget;                      // so many good runs, and the next loss is retried early again: 100
    double hold_s;                   // a program is not run after a failure in it: 60, times 10 for each in a row
    double release_s;                // a program not used for so long gives its memory back: 600
    // A child that has taken no call for so long ends in order and forgets its programs (state "idle"): no hold, no
    // retry delay. A worker that is not patient takes no call then (its callers go elsewhere); a call within idle_s of
    // the call before it that found the child idle starts it again, the ones after find it up and build their programs
    // again. 0: never.
    double idle_s;
} AWConfig;

// Failures in one program, kept by the caller for as long as it knows the program (longer than an AWProgram lives).
typedef struct { int failures; double until; } AWHold;

// A program as its child needs it. The functions get ctx; job, in and out are shared memory.
typedef struct {
    size_t job_bytes, in_bytes, out_bytes;
    void (*write_job)(void *ctx, void *job);
    // After a good build: read what the child wrote into the job. Returns the size of the outputs, 0 with a reason to refuse (kAWUnfit). May be NULL.
    size_t (*built)(void *ctx, const void *job, char *why, size_t why_len);
    void *ctx;
    double build_limit_s;
} AWSpec;

// One piece of work. The caller keeps it until done(); done() may make new calls.
struct AWCall {
    void (*fill)(AWCall *, void *in);                         // puts the inputs in place, just before the run. NULL: build only
    void (*done)(AWCall *, int result, const char *why);      // kAWGood: the outputs are at aw_output() until it returns
    double limit_s;                                           // for the run
    double seconds;                                           // out: what the run (or the build) took in the child, by the helper's clock at most
    AWCall *next;                                             // from here on: aneworker.c's own
    uint64_t order;
    int result;
    char why[200];
    AWProgram *program;
};

AWorker *aw_create(const AWConfig *config, FILE *log);     // NULL: out of memory
void aw_destroy(AWorker *const *w, int n, double end);     // ends and reaps the children of all n (NULL: none); SIGKILL for one still there at END (aw_awake)
int aw_poll(AWorker *w);                                   // call often: moves everything on, delivers done(). 1: something happened
int aw_fd(const AWorker *w);                               // readable: call aw_poll. -1: no child
double aw_wake(const AWorker *w);                          // seconds until aw_poll has something to do by the clock
int aw_outlook(const AWorker *w);                          // 1 = up, 0 = being started, 2 = a call may start it (idle, or down past its
                                                           // retry time), -1 = down until its retry time, -2 = never

AWProgram *aw_add(AWorker *w, const AWSpec *spec, AWHold *hold);   // what they point to must outlive it. hold may be NULL
void aw_remove(AWProgram *p);                              // its calls are dropped without done()
int aw_usable(AWProgram *p);                               // a call would be taken; else aw_info says why not
int aw_call(AWProgram *p, AWCall *call);                   // 0: done() will come, from aw_poll. -1: not taken (it may start the child: aneworker.c wake)
int aw_cancel(AWCall *call);                               // 1: it had not been started and is dropped, without done(). 0: done() will come
const void *aw_output(const AWProgram *p);

typedef struct { uint64_t bytes; int device_nodes, nodes; const char *because; } AWInfo;   // because: why it is not usable ("" = it is)
AWInfo aw_info(const AWProgram *p);
void aw_write_state(const AWorker *w, FILE *out);          // one line

double aw_now(void);                                       // seconds, monotonic; runs on while the system sleeps: for delays and idle times
double aw_awake(void);                                     // the same without the time asleep: for the limits of work, which stands still then too
#endif
