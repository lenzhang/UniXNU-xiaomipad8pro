// SPDX-License-Identifier: GPL-2.0-or-later
// k27 0177: the "waits" command of the USB debug console (PianoDwc3): the kernel wait of every user thread, folded.
#ifndef PIANO_WAITS_H
#define PIANO_WAITS_H
#ifdef __cplusplus
extern "C" {
#endif
/*
 * piano_print_waits(name, emit, ctx): one line per folded group of user threads, for every process or for those whose name
 * begins with name (NULL or "": all), then at most one "more" line and a summary line (piano_waits_core.h has the format).
 * emit gets each line without its newline, with no lock held, and returns nonzero to stop (Ctrl-C). Past the output cap it
 * gets NULL instead of a line: print nothing, only answer whether to stop. Nothing is allocated;
 * tasks_threads_lock and each task's lock are taken by try-lock only (the call waits at most 1 s for each, sleeping between
 * tries with no lock held, then prints "busy"), so the caller must be a thread that may sleep. One call at a time: a second
 * one prints "waits: busy" and returns.
 */
void piano_print_waits(const char *name, int (*emit)(const char *line, void *ctx), void *ctx);
#ifdef __cplusplus
}
#endif
#endif /* PIANO_WAITS_H */
