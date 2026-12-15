// SPDX-License-Identifier: BSD-2-Clause-Patent
// c++ -std=c++20 -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. test_gpu_sysctl.cpp -o /tmp/test_gpu_sysctl && /tmp/test_gpu_sysctl
#include "PianoGpuSysctl.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #x); std::exit(1); } } while (0)

static uint64_t hostTraceClock(void *) { return 1000; }

int main()
{
  using namespace pianogpu;
  CHECK(snapshotLength(-1, 4) == 0 && snapshotLength(0, 4) == 0);
  CHECK(snapshotLength(3, 4) == 3 && snapshotLength(3, 4, true) == 4);
  CHECK(snapshotLength(4, 4, true) == 0 && snapshotLength(5, 4) == 0);

  A830RecoveryStats s{};
  s.recoveries = s.replayRecoveries = s.jobsReplayed = s.jobsFailed = s.failures = s.reports = UINT32_MAX;
  s.coalesced = s.watchdogHangs = s.lastUs = s.maxUs = UINT32_MAX;
  s.lastCause = s.lostCause = UINT8_MAX;
  char line[kRecoverySnapshotBytes];
  const size_t bytes = recoverySnapshot(line, 1, s, UINT32_MAX);
  const char expected[] =
      "replay 1 recoveries 4294967295 replay_recoveries 4294967295 jobs_replayed 4294967295 jobs_failed 4294967295 "
      "failures 4294967295 reports 4294967295 coalesced 4294967295 watchdog 4294967295 last_us 4294967295 "
      "max_us 4294967295 last_cause 255 lost_cause 255 holds 4294967295\n";
  CHECK(bytes == sizeof expected && !std::memcmp(line, expected, bytes));

  // pad2-s36p5-gb71.aLyKxFa9 (2026-12-11): XNU's userland_sysctl() re-runs the handler while it
  // returns EAGAIN, so a deterministic refusal must never use it (an unkillable 100% CPU kernel
  // spin). Every deterministic verdict maps to a terminal errno instead.
  CHECK(exitTraceReadError(0) == ENXIO && exitTraceReadError(0) != EAGAIN);
  CHECK(exitTraceReadError(1000) == 0);
  CHECK(dcvsInputFloorWriteError(-1) == ENXIO && dcvsInputFloorWriteError(-1) != EAGAIN); // DCVS not running
  CHECK(dcvsInputFloorWriteError(-2) == EINVAL && dcvsInputFloorWriteError(-2) != EAGAIN); // MHz out of range
  CHECK(dcvsInputFloorWriteError(0) == 0);
  CHECK(qual607WriteError(-1) == ENXIO && qual607WriteError(-1) != EAGAIN); // qualification inactive
  CHECK(qual607WriteError(-2) == EINVAL && qual607WriteError(-2) != EAGAIN); // refused in the current state
  CHECK(qual607WriteError(1) == 0 && qual607WriteError(15) == 0); // flag words are success
  CHECK(qual607WriteError(0) == EINVAL);                          // the impossible word fails closed
  CHECK(dcvsInputFloorWriteError(-3) == ENXIO);                   // ditto for the floor
  // machdep.piano_gpu_ext_inflight (ext-inflight-6): 0..6 accepted, everything else refused (EINVAL, never EAGAIN).
  for (int v = 0; v <= 6; ++v) CHECK(extInflightWriteError(v, 6) == 0);
  CHECK(extInflightWriteError(-1, 6) == EINVAL && extInflightWriteError(7, 6) == EINVAL);
  CHECK(extInflightWriteError(1 << 30, 6) == EINVAL && extInflightWriteError(3, 2) == EINVAL);
  // machdep.piano_gpu_cp_timing (cp timing, 2026-12-13): the reset write is root's; a refusal is terminal.
  CHECK(cpTimingWriteError(false) == EPERM && cpTimingWriteError(false) != EAGAIN && cpTimingWriteError(true) == 0);
  // The boot's depth (ext-inflight default 5): absent = 5; an explicit 0..6 as given (0 the one-job admission); above 6 = 5.
  static_assert(kExtInflightDefault == 5, "the installed out-of-the-box depth");
  CHECK(extInflightBoot(kExtInflightDefault, 6) == 5);
  for (uint32_t v = 0; v <= 6; ++v) CHECK(extInflightBoot(v, 6) == v);
  CHECK(extInflightBoot(7, 6) == 5 && extInflightBoot(UINT32_MAX, 6) == 5 && extInflightBoot(9, 2) == 2);
  // WindowServer's seven exclusive shared slots: the external window is the newest max - 1 = 5 of the 12 shared, and a depth of
  // 5 reaches the newest 4 of them, so at least 7 (here 8) shared slots are never an external range's.
  CHECK(12u - (kExtInflightDefault - 1u) >= 7u && 12u - (6u - 1u) == 7u);

  // The exit-trace class behind the read path: !boot is the pre-start state, and each slot is
  // published exactly once — records past Capacity advance head() but never overwrite a slot, so
  // the handler's EAGAIN retry (which re-reads boot() and head() on every pass) always converges.
  A830ExitTrace trace;
  CHECK(exitTraceReadError(trace.boot()) == ENXIO);
  trace.start(hostTraceClock, nullptr);
  CHECK(trace.boot() == 1000 && trace.head() == 1); // start() publishes the Ready record
  A830ExitTrace::Record row;
  CHECK(trace.copy(1, row) && row.stage == unsigned(A830ExitStage::Ready));
  for (uint32_t i = 0; i < A830ExitTrace::Capacity + 5; ++i) trace.add(A830ExitStage::Request);
  CHECK(trace.head() == A830ExitTrace::Capacity + 6);
  CHECK(trace.copy(1, row) && trace.copy(A830ExitTrace::Capacity, row)); // never overwritten
  CHECK(!trace.copy(A830ExitTrace::Capacity + 1, row)); // refused past the ring

  // Source guard: the board sysctl file routes its three deterministic refusals through the
  // mappers above, and keeps EAGAIN only for the three bounded seqlock/ring retries (the two
  // exit-trace copy loops and the qualification-log copy). A reverted handler would bump the
  // EAGAIN count or drop a mapper call, and fail here.
  std::ifstream src("../PianoA830.cpp");
  const std::string text{std::istreambuf_iterator<char>(src), std::istreambuf_iterator<char>()};
  CHECK(src.good() && !text.empty());
  const auto count = [&](const char *needle) {
    size_t n = 0;
    for (size_t at = text.find(needle); at != std::string::npos; at = text.find(needle, at + 1)) ++n;
    return n;
  };
  CHECK(count("return EAGAIN") == 3);
  CHECK(count("pianogpu::exitTraceReadError(boot)") == 1);
  CHECK(count("pianogpu::qual607WriteError(adreno830_qual607_control(value))") == 1);
  CHECK(count("pianogpu::dcvsInputFloorWriteError(adreno830_dcvs_set_input_floor(uint32_t(value)))") == 1);
  // The ext-inflight handler bounds its write by the submit object's maximum (6, Adreno830Status.h).
  CHECK(count("pianogpu::extInflightWriteError(value,Adreno830ExtInflightMax)") == 1);
  // The CP-side timing's reset write goes through the same root check, once, and its handler adds no EAGAIN.
  CHECK(count("pianogpu::cpTimingWriteError(kauth_cred_issuser(kauth_cred_get()))") == 1);
  CHECK(count("oid_name=\"piano_gpu_cp_timing\"") == 1);
  CHECK(count("value<0 || value>2") == 0);
  // The board boots the depth from piano-gpu-ext-inflight through the bounded reader, once.
  CHECK(count("pianogpu::extInflightBoot(bootArg(\"piano-gpu-ext-inflight\", pianogpu::kExtInflightDefault), Adreno830ExtInflightMax)") == 1);
  // fix-waitfence-export-1216: machdep.piano_gpu_busy's third line carries the WaitFence round trip split (fix-waitfence-timer-1215's
  // native_adreno_wait_split[6]) in the slot order NativeAdrenoMeter.h documents. The pad A/B reads the tokens, so a reordering,
  // a dropped slot or a lock on this read path fails here rather than on the unit.
  CHECK(count("waitsplit: calls %llu fast_hits %llu sleep_sum_us %llu sleep_max_us %llu notice_sum_us %llu notice_max_us %llu\\n") == 1);
  for (int slot = 0; slot < 6; ++slot) {   // every slot read once, in order: a swapped or doubled read fails here
    const std::string needle = std::string("native_adreno_wait_split[") + std::to_string(slot) + "]";
    CHECK(count(needle.c_str()) == 1);
  }
  CHECK(count("__atomic_load_n(&native_adreno_fence_notice_us") == 0); // the notice is the shell's, not this line's
  std::ifstream status("../../adreno830/Adreno830Status.h");
  const std::string statusText{std::istreambuf_iterator<char>(status), std::istreambuf_iterator<char>()};
  CHECK(status.good() && statusText.find("enum : uint32_t {Adreno830ExtInflightMax=6};") != std::string::npos);
  CHECK(statusText.find("extern volatile uint64_t native_adreno_wait_split[6],native_adreno_fence_notice_us;") != std::string::npos);
  std::puts("PASS: structured GPU sysctl bounds, recovery counters, deterministic no-EAGAIN verdicts, ext-inflight 0..6 and its boot default 5");
}
