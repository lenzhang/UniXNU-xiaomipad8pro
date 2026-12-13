// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "../adreno830/A830Recovery.h"
#ifdef KERNEL
#include <libkern/libkern.h>
#include <sys/errno.h>
#else
#include <errno.h>
#include <stdio.h>
#endif

namespace pianogpu {

template <typename HandleInt>
inline int legacyBoardSysctl(uint32_t &mode, bool write, bool root, HandleInt handleInt)
{
  if (write && !root) return EPERM;
  int value = int(__atomic_load_n(&mode, __ATOMIC_ACQUIRE));
  const int error = handleInt(value);
  if (error || !write) return error;
  if (value != 0 && value != 1) return EINVAL;
  __atomic_store_n(&mode, uint32_t(value), __ATOMIC_RELEASE);
  return 0;
}

// XNU's userland_sysctl() re-runs the handler while it returns EAGAIN (its internal retry sentinel).
// A deterministic refusal returned as EAGAIN pins the caller in an unkillable 100% CPU kernel spin
// (pad2-s36p5-gb71.aLyKxFa9, 2026-12-11: machdep.piano_gpu_input_floor with kAndroidCurve off, so
// the S10 DCVS never started and gDcvs stayed null). Deterministic refusals map to a terminal errno
// here; EAGAIN stays only for the bounded seqlock/ring retries that re-read live state on every pass.

// machdep.piano_gpu_r3b_exit: the trace exists only once a830ExitTrace.start() ran (the R3b
// exit-test boot arg). Before that a read is deterministically unavailable, never retryable.
inline int exitTraceReadError(uint64_t boot) { return boot ? 0 : ENXIO; }

// machdep.piano_gpu_qual607 writes: adreno830_qual607_control() verdicts.
// Success is a flag word >= 1 (the control never returns 0). -1 = qualification not enabled;
// -2 = the command is refused in the current state (the exit test is running, already
// armed/scheduled, or the CAS lost). Both refusals are deterministic.
inline int qual607WriteError(int r) {
  if (r >= 1) return 0;
  if (r == -1) return ENXIO;
  return EINVAL; // -2, and any other non-success word, fail closed
}

// machdep.piano_gpu_input_floor writes: adreno830_dcvs_set_input_floor() verdicts.
// 0 = applied; -2 = MHz outside 160..1100; -1 = the DCVS is not running (kAndroidCurve off /
// the S10 gate). Every refusal is deterministic.
inline int dcvsInputFloorWriteError(int r) {
  if (r == 0) return 0;
  if (r == -2) return EINVAL;
  return ENXIO; // -1, and any other non-zero word, fail closed
}

// machdep.piano_gpu_ext_inflight writes (ext-inflight-6, 2026-12-13): 0..max (Adreno830ExtInflightMax,
// 6) in-flight jobs per external range; anything else is refused unchanged, never clamped.
inline int extInflightWriteError(int value, uint32_t max) {
  return value >= 0 && uint32_t(value) <= max ? 0 : EINVAL;
}

// machdep.piano_gpu_cp_timing writes (cp timing, 2026-12-13): root only; any value starts the CP-side timing's window over.
// Deterministic: EPERM or 0, never EAGAIN.
inline int cpTimingWriteError(bool root) {
  return root ? 0 : EPERM;
}

// The boot's external in-flight admission (ext-inflight default 5, 2026-12-13): absent piano-gpu-ext-inflight is
// kExtInflightDefault, the depth Merge #205/#207 qualified on silicon (kIOReturnBusy retries 4,317 -> 0 with ext_inflight=5);
// an explicit 0..max is taken as given (0/1 the one-job admission, 2..max the A/B depths); anything above max is the default.
// The newest max - 1 shared slots stay the only ones an external range reaches, so the seven oldest stay WindowServer's.
constexpr uint32_t kExtInflightDefault = 5;
inline uint32_t extInflightBoot(uint32_t value, uint32_t max) {
  return value <= max ? value : (kExtInflightDefault <= max ? kExtInflightDefault : max);
}

// snprintf returns the required size. A structured snapshot must fit in its entirety.
inline size_t snapshotLength(int written, size_t capacity, bool withNul = false)
{
  if (written <= 0 || size_t(written) >= capacity) return 0;
  return size_t(written) + withNul;
}

constexpr size_t kRecoverySnapshotBytes = 320;
inline size_t recoverySnapshot(char (&line)[kRecoverySnapshotBytes], uint32_t replay, const A830RecoveryStats &s,
                               uint32_t holds)
{
  const int written = snprintf(line, sizeof line,
      "replay %u recoveries %u replay_recoveries %u jobs_replayed %u jobs_failed %u failures %u "
      "reports %u coalesced %u watchdog %u last_us %u max_us %u last_cause %u lost_cause %u holds %u\n",
      replay, s.recoveries, s.replayRecoveries, s.jobsReplayed, s.jobsFailed, s.failures, s.reports, s.coalesced,
      s.watchdogHangs, s.lastUs, s.maxUs, unsigned(s.lastCause), unsigned(s.lostCause), holds);
  return snapshotLength(written, sizeof line, true);
}

} // namespace pianogpu
