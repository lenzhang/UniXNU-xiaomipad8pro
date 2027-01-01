# The secure-call lock: one owner of the secure world across kexts

Status, 2026-11-11: **built, host-tested and linked** (`package/include/PianoScmLock.h`; PianoA830, PianoPower and PianoVideo
(from its level 3, built the same day: `drivers/video.md` §12.2) take it); not run on the tablet. Code side and the full
protocol: the header's comment.

## Why

Each kext that calls the secure world (SCM: SMCCC SMC64 yielding SiP calls) has its own `Sm8750Scm` (one shared source:
`package/PianoPower/Sm8750Scm.c|.h`, built by PianoPower, PianoA830, PianoVideo and PianoCdsp) and serialises only its own
calls (its `ops->lock`): PianoA830 (GPU_INIT_REGS, the SMMU aperture, PAS 13 for the ZAP shader, SET_REMOTE_STATE on slumber exit)
and PianoPower (PAS 36 and 1 for the DSP, PAS shutdown) could be in the secure world at the same time, and a PAS load is several
calls that belong together (init_image → mem_setup → the segments → auth_and_reset). Linux has one global lock per call
(qcom_scm's); the K90 port issued its DSP's PAS calls only after the GPU's ZAP load "so no two secure calls overlap"; on piano the
first DSP start stalled the whole system with a secure call as the leading suspect (`drivers/charging.md` §5a). PianoVideo adds PAS 9
and MP_VIDEO_VAR (`drivers/video.md` §4.3).

## The lock

| Item | What |
|---|---|
| Word | `sm8750_scm_owner`, 32 bits, defined by PianoA830 (`board/PianoA830.cpp`), next to its DRV-2 word `sm8750_rpmh_drv2_owner`: PianoA830 links before every user (`configs/k27-native-kexts.txt`), each user's descriptor names `com.unixnu.driver.PianoA830` as a library, so the KC resolves every import to this one copy. 0 free, else the holder's tag |
| Beat | `sm8750_scm_beat`, 32 bits, beside it (same file, same import rule); the holder bumps it through `piano_scm_lock_beat(l)` while it owns the word: the `Sm8750Scm` `alive` op calls it at every INTERRUPTED resume of a yielding call and every WAITQ wait slice |
| Tags | `A830` 0x41383330, `POWR` 0x504f5752, `VIDE` 0x56494445, `CDSP` 0x43445350, `KBRD` 0x4b425244 (`PianoScmTag*`) |
| Take | compare-exchange 0 → tag. A kext that already holds it (its own sequence, or another of its threads in a call) only counts one more hold: the count is the kext's, under its own hold mutex, held while waiting, so its threads queue behind its first waiter |
| Wait | 1 ms sleeps (callers are in thread context; yielding SCM calls already sleep); one line at the first wait, every second and when it comes free (`<kext>: secure-call lock (sm8750_scm_owner, ours ...): held by ... `) |
| Bound | 30 s without a beat, then the waiter **takes the word over** (a line, counted): the bound restarts whenever the beat word or the owner changed since the waiter's last look, so a call legitimately still inside the secure world (INTERRUPTED resumes, a WAITQ wait with no deadline) keeps its lock, and only a holder that shows no sign of life (leaked lock; the Gunyah watchdog resets a stuck board soon anyway) is taken over; taking over keeps the system running and gives no caller a new failure path |
| Give | the kext's last hold compare-exchanges tag → 0; a word taken over meanwhile is counted and left alone |
| Held | while a kext holds it, idle CPUs stay in WFI: the optional `PianoScmLockOps::held(context, on)` callback is called under the hold mutex with 1 on the kext's first hold and 0 on its last give (also on a lost give after a takeover), so every first hold has its last give. The kernel lock (`PianoScmKernelLock`) always sets it: `piano_cpuidle_latency_hold(1)` on 1 (`k27 0061`, WFI only; 1 us exit limit) and `piano_cpuidle_latency_release(handle)` on 0, so the firmware is not asked to suspend a CPU while a yielding secure call runs (upstream: 2 of 84 boots lost a CPU whose first PSCI suspend fell inside the DSP's ~2 ms authentication; `onepluspad-2pro-macos` `3d363530`). At boot `k27 0228` makes every CPU's first CPU_SUSPEND only while nobody holds it (5 s at most), and the take waits for a CPU that is in its first ([power.md](power.md) §3.5). `k27 0228` still keeps cpu0-5 in WFI while awake, until the tablet confirms `cpuidle=1` is safe for them |
| Where | every yielding request: the kext's `Sm8750Scm` `ops->lock`/`unlock` take/give one hold after/before its own SCM mutex (lock order: SCM mutex → hold mutex). Every multi-call sequence: one hold around the whole sequence (the calls inside only count). Fast calls (GET_WQ_CTX in the wait-queue interrupt) take nothing |
| SCM waits | INTERRUPTED resumes and the WAITQ_SLEEP wait have no deadline (the request budget bounds only the EBUSY retry loop); the holder beats while it waits, so the takeover does not fire on a live call |
| Limit | opt-in, for calls the system can do without: `Sm8750ScmSetLimit(scm, limit_us, trylock)`. Only PianoKeyboard's devauth client uses it (5 s). An INTERRUPTED or sleeping call past the limit ends with `Sm8750ScmTimeout`, the lock is free, and the caller keeps its buffers and makes no further call. With a `trylock` the lock is also free while a call sleeps in a wait queue ("A sleeping call and the other callers"). Never for a PAS sequence. An SMC instruction that does not return cannot be ended; its holder stops beating and is taken over after 30 s |
| Wait queues | `sm8750_scm_waitq` (`Sm8750ScmWaitq`), PianoA830's, beside the words above: per queue, who sleeps in it and whose a wake is, and the loan below. Every kext compiles its own `Sm8750Scm.c`, PianoA830's interrupt handler (INTID 994) fetches most wakes, and `GET_WQ_CTX` tells a wake once, so this is one for all. A sleeping call has a ticket: WAKE_ONE is the oldest ticket's, WAKE_ALL everybody's who sleeps (`complete` and `complete_all` in Qualcomm's `scm_waitq_flag_handler`). A wake that finds nobody asleep is for the call that is in the secure world at that moment, if any. A call that reaches its limit gives its ticket up and later wakes skip it; if the wake was already its own it goes on. Each queue is one 64-bit word changed by compare-exchange, also by the handler. All five kexts must be built from the same `Sm8750Scm.h` |

Liveness rule, in three lines: (1) the holder beats while it owns the word (`piano_scm_lock_beat`, through `Sm8750Scm`'s `alive`
op at every INTERRUPTED resume of a yielding call and every WAITQ wait slice); (2) the waiter's 30 s bound restarts whenever the
beat word or the owner changed since its last look; (3) a holder that stops beating is taken over 30 s after its last beat, and
one that never beats behaves as before.

| Kext | Requests | Sequences |
|---|---|---|
| PianoA830 | `scmLock`/`scmUnlock` in `Adreno830Start.cpp` through the board hook `adreno830_board_scm_hold` (ADRENO830_MACOS; a weak no-op for the host tests) | `stageZap`: `zap.load` (PAS 13 parse, metadata, init_image, mem_setup, the segment, auth_and_reset) |
| PianoPower | `scmLock`/`scmUnlock` in `PianoAdsp.cpp` | `startImage` (DTB PAS 36, then DSP PAS 1: metadata, init_image, mem_setup, segments, auth_and_reset) |
| PianoVideo | level 3+: `scmLock`/`scmUnlock` in `PianoVideo.cpp`, its own `Sm8750Scm` (the shared `package/PianoPower/Sm8750Scm.c`) | `KernelHw::scmHold` around `VideoFirmware.h`'s PAS 9 init_image .. mem_setup .. segments .. auth_and_reset .. MP_VIDEO_VAR (and a failure's PAS shutdown) as one section; PAS shutdown and SET_REMOTE_STATE (collapse, resume) alone |
| PianoCdsp | `scmLock`/`scmUnlock` in `PianoCdsp.cpp` (builds PianoPower's shared SCM and protocol sources and takes the common lock with tag `CDSP`) | `startImage` (DTB PAS 0x25, then DSP PAS 18) and the stop's PAS shutdowns (DSP first, then DTB) |
| PianoKeyboard | `scmLock`/`scmUnlock` in `PianoDevauth.cpp`: the QTEE object calls for a cover's token, each call and each callback response alone, as Linux does | the SHM bridge enable and the bridges of its three buffers |

Without contention a take is one compare-exchange, so nothing else changes. A new user: define `PIANO_SCM_LOCK_KERNEL`, include
`<PianoScmLock.h>`, declare `PIANO_SCM_KERNEL_LOCK(name, tag, "Label")` with a tag of its own, name PianoA830 as a library in its
descriptor, list it after PianoA830, and add `--library-prefix _sm8750_scm_owner --library-prefix _sm8750_scm_beat` to its build script's import check.

## SHM bridges (W-434)

`package/include/PianoScmBridge.h`. QTEE object calls need the secure world's SHM bridges on, and that switch is global: from then on
every secure call that names a buffer outside PAS needs a bridge for it. PianoKeyboard turns them on when a cover first asks for a
token and then sets PianoA830's word `sm8750_scm_bridged` (off, on, or unknown while the enable call has no answer), both under one hold
of the lock. As in Linux, "no such call" and NOTSUPP mean plain addresses; any other refusal ends the attempt (there `qcom_tzmem_enable`
fails the whole SCM driver's probe). Unless the word is off, a call that names a buffer is made only with a bridge. The two other callers that pass a buffer
(PianoPower's audio heap assignment, PianoCdsp's global-sync) look at the word and make their bridge under one hold too. While the
word is 0 they make no extra call. PAS metadata gets no bridge from us: the hypervisor makes it (Linux `qcom_scm_pas_init_image`). A new
caller that passes a buffer uses `piano_scm_bridge_around`, which also says whether the pages may go back to the system (not after a call
or a bridge deletion without a certain end), and adds `--library-prefix _sm8750_scm_bridged`.

## A sleeping call and the other callers

QTEE object calls are the ones likely to sleep (`WAITQ_SLEEP`). Upstream Linux holds `qcom_scm_lock` through the sleep and waits without a
timeout (`qcom_scm-smc.c __scm_smc_do`, `qcom_scm.c qcom_scm_wait_for_wq_completion`); on SM8750 and its successor that has hung GPU and
video opens behind a sleeping QTEE call (qualcomm-linux/kernel issue 1361). Qualcomm's own SM8750 driver marks the object calls
`multicall_allowed` and, once `WAITQ_GET_INFO` answers, runs them without that mutex. The devauth client takes the smaller step: it gives
the lock back only while its call sleeps, and only if the firmware tells of two or more queues; else the 5 s limit alone bounds the wait.

Every other caller keeps the lock through its sleep, since it may be inside a PAS sequence, but it offers a **loan** for that time. The
devauth client, which takes the lock by `piano_scm_lock_try`, may then make its secure calls under that hold: the sleeper may be waiting
for the very object call that devauth has to resume or answer, and with the lock alone both would wait for ever. The sleeper takes the loan
back before its own resume, so two yielding SMCs never overlap. In Qualcomm's driver such a call needs no mutex at any time.

## Tests

`package/PianoPower/tests/scm_waitq_host.c` (run by `run-platform-host.sh`): several calls asleep at once, whose each wake is, wakes before the
sleep and at a give-up, and the loan. `devauth_service_host.cpp` has the same with the real devauth client beside a sleeping GPU call.

`package/PianoKeyboard/tests/scm_bridge_host.cpp` (run by `run-devauth-host.py`): the bridge calls' words, refusals, and no call while off.

`package/include/tests/run.sh` (run by the PianoA830, PianoPower and PianoVideo build scripts): nesting, waits and
their reports, the bound and the take-over (also the liveness beat: a holder that beats is never taken over, a holder that stops is
taken over 30 s after its last beat, a holder that never beats as before), the lost give, unbalanced gives, bad arguments, the
optional held callback (nested takes/gives call it only on the first hold and last give, under the hold mutex; a lost give after
a takeover releases the old holder's hold; a take that still finds its own tag holds once; NULL works), and two kexts with one and
two threads each doing sequences with nested calls and lone calls: never both inside, every first hold has its last give (held 0
or 1, never unbalanced), the word free at the end. On the tablet: a boot with `piano-gpu=2` and `piano-power=2` together shows
either no lock line (no overlap) or `held by 0x...: waiting` followed by `free again`, and no `TAKEN OVER`.
