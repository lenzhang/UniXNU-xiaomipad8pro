/* SPDX-License-Identifier: MIT */
// DM_DEFAULT_MODES: +real
// dm-197 (W-220): WindowServer draws a screenshot into an IOSurface, calls commitAndWaitUntilSubmitted and hands the
// surface to its reader. A display hold keeps back display swaps only, so that call may return on a hold only when the
// display is the reader of every surface the device still has to write: one of the few it turns over, off the screen now
// (NativeAdrenoScanout.h). A picture in any other surface, also in one that was on the display before, waits. +real: the same
// against a kernel that does not know shown surfaces. It reuses dm42Fixture, so dm197() is defined in
// 42-surface-wait-scheduled.inc.
