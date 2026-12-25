/* SPDX-License-Identifier: MIT */
// DM_DEFAULT_MODES: +real
// dm-197 (W-220): WindowServer draws a screenshot into a fresh IOSurface, calls commitAndWaitUntilSubmitted and hands the
// surface to its reader. A display hold keeps back display swaps only, so that call may return on a hold only when every
// surface the queue still has to write has been on the display; otherwise it waits for the submission. +real: the same
// against a kernel that does not know shown surfaces. It reuses dm42Fixture, so dm197() is defined in
// 42-surface-wait-scheduled.inc.
