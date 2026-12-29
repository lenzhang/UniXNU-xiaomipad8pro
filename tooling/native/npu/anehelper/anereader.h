// SPDX-License-Identifier: BSD-2-Clause-Patent
// Work with files, away from the helper's service loop. Opening a client's file can take any time (a slow disk, a network
// volume, a file system that is the client's own program), and in the loop every other client's calls would wait for it.
// A job is handed over whole: its thread sees nothing but the job, and the loop does not touch it until it comes back.
#ifndef PIANO_ANEREADER_H
#define PIANO_ANEREADER_H
#include <stdio.h>

typedef struct AReader AReader;
typedef struct ARJob ARJob;
struct ARJob {
    const char *key;                 // two jobs with one key never run at the same time; the first one goes first
    void (*work)(ARJob *);           // on a reader's thread
    void (*drop)(ARJob *);           // frees a job that nobody will take back, on any thread
    ARJob *next;                     // from here on: anereader.c's own
    double since;
};

AReader *ar_create(void);                       // NULL: no memory, descriptors or threads
void ar_destroy(AReader *r, double end);        // drops all jobs. A thread that is still in a file at END (aw_awake) is left to itself
// The loop's side:
void ar_add(AReader *r, ARJob *job);
ARJob *ar_take(AReader *r);                     // a job that is done, or NULL. Call often: it also starts further readers
int ar_fd(const AReader *r);                    // readable: call ar_take
double ar_wake(AReader *r);                     // seconds until ar_take has something to do by the clock
void ar_write_state(AReader *r, FILE *out);     // one line
#endif
