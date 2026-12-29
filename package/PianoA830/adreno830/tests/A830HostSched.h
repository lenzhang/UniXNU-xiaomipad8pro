/* SPDX-License-Identifier: MIT */
/* Test controls of tests/A830HostSched.cpp, the thread-based host double of A830Sched.h (authored, not XNU code). */
#ifndef A830_HOST_SCHED_H
#define A830_HOST_SCHED_H
#include "A830Sched.h"
#include <cstdint>
#include <thread>
#include <vector>

/* thread_abort_safely() on a thread: a wait it is blocked in (or its next assert_wait) ends with THREAD_INTERRUPTED. */
void a830HostAbort(std::thread::id thread);
/* Test-only observation of the wait deadlines (test_a830fence's deadline assertion): while recording is on, every
 * a830AssertWait deadline is kept; turning recording on clears the record, a830HostWaitDeadlines returns it. Off by
 * default: no other test observes it. */
void a830HostRecordWaits(bool record);
std::vector<uint64_t> a830HostWaitDeadlines(void);
/* Threads currently waiting (asserted, not yet woken) on event. */
unsigned a830HostWaiting(void *event);
/* Thread calls: manual mode runs nothing by itself; a830HostRunCalls runs every pending call whose deadline passed (or all
 * pending ones with ignore_deadline) once, in the caller's thread, and returns how many ran. */
void a830HostManualCalls(bool manual);
/* Those allocated so far stay manual, whatever the mode is later. */
void a830HostKeepManual(void);
unsigned a830HostRunCalls(bool ignore_deadline);
/* Runs what is due and waits for what runs, on whatever thread, until no call is left. */
void a830HostDrainCalls(void);
/* Pending/started state and run count of one call. */
bool a830HostCallPending(A830Call *call);
uint64_t a830HostCallRuns(A830Call *call);
/* Wait until no threaded call is pending with an expired deadline or running (bounded by timeout_ms); true when idle. */
bool a830HostCallsIdle(unsigned timeout_ms);
/* Stop and join every call worker (end of a test program). */
void a830HostShutdown(void);
/* While clock is set, a830Now() is what it holds: a test with manual calls and no threads decides when time passes. */
void a830HostClock(const uint64_t *clock);
/* Total a830DelayUs microseconds requested (the top half's AHB fence poll). */
uint64_t a830HostDelayed(void);
#endif
