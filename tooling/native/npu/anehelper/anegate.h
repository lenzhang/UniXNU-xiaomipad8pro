// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// What must hold before the helper offers an engine: nobody switched it off, the last proofs did not take the system down, and
// the FastRPC service is up. (The proof itself is the DSP child's: aneprobe.c.) Nothing here depends on the kext's control.
#ifndef PIANO_ANEGATE_H
#define PIANO_ANEGATE_H
#include <stdio.h>

// The emergency switch: while this file is there no engine is offered. Read once, at the start.
#ifndef PIANO_ANE_DISABLED
#define PIANO_ANE_DISABLED "/private/var/db/piano-ane-disabled"
#endif
// How long the FastRPC service may take after the start of this process, in seconds.
#ifndef PIANO_ANE_FASTRPC_SECONDS
#define PIANO_ANE_FASTRPC_SECONDS 180
#endif

int ga_switched_off(void);

// Waits until machdep.piano_fastrpc_ready says that the service is serving, asking less and less often (0.25 s to 8 s).
// stop_fd: readable when this process is asked to go. 1: serving; 0: not in time; -1: asked to go.
int ga_wait_for_fastrpc(FILE *log, int stop_fd, const volatile int *stop);

// A mark on the disk from before the DSP is touched until its proof has ended, whatever its result. Two marks of this same
// program that nobody took away mean that the system went down (or this process was killed) in the proof twice: no third time.
// 0: go on; -1: no more proofs (the reason is in the log; another helper binary, or removing the file, starts over).
int ga_proof_begins(FILE *log, const char *file);
void ga_proof_ended(const char *file);
#endif
