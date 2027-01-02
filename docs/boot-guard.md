# Boot guard (k27 0063, `piano-boot-guard=SECS`)

## Status as of 2026-11-27

**The boot guard is part of the installed daily profile.** The ESP builder defaults to `piano-boot-guard=180` for the daily macOS
entries. The November 26 installed round on v13.1y12l covered the boot guard. [ESP builder](../tooling/persist/build-esp.py) · [November 26 install results](results-2026-11-26.md#install)

**Installed boot on v13.1y12q.** Three consecutive November 27 disk boots reached the login window at +32 s and verified that
the owner's Data store resumed. The `inst-y12q-obs3` console confirmed `cs-native4k-skip=1` (k27 0067), with 896 files and
7496 MiB skipped. These were regular disk boots. G5 (watchdog bite after the healthy milestone) and G6 (guard across sleep)
are separate cases in the original RAM test plan below. [November 27 installed boot results](results-2026-11-27.md#installed-boot) · [Hardware backlog](BACKLOG-hardware.md#4-owner-decisions)

## Original guard bring-up and design (2026-11-11 to 2026-11-14)

On 2026-11-12, **G1–G4 behaved as designed on RAM**. No pings, a hang and a missing healthy exec each returned to ABL fastboot.
The healthy boot reached the 60 s milestone with restart reason normal, six watchdog pings and a longest gap of 10.0 s. G5 and
G6 were pending at that checkpoint. ESP v3 (`persistent-boot.md` §11) was the first installed system with the guard.

Facts are marked **verified** (read from source, a binary, the running system or a run's log), **spec** (Gunyah or Linux read as
the specification only; nothing copied), **inferred** or **needs-boot**.

### 1. Why

The installed system boots from the ESP without `piano-reset-after`, and nothing else arms the Gunyah watchdog. On 2026-11-11 a
hang during a GPU boot (one boot in three; the console showed stage S1, which with the asynchronous trace is the logger's
backlog rather than the hang: `forensics-2026-11-11.md` §2) left the tablet stuck on the console until someone held power +
volume-down for 15-20 s. The RAM test images never had that problem: 0056 pings the watchdog and resets on time, and 0057 sends
every reset to ABL fastboot. The boot guard gives the installed system the same backstop, but with an end: once the boot is
healthy the restart reason goes back to normal, so a later hang restarts macOS rather than parking the tablet in fastboot.

### 2. Facts

| Fact | State | Source |
|---|---|---|
| The hypervisor watchdog is a Gunyah SMCCC vendor-hypervisor service: CONTROL 0x86000005 (3 enable, 2 disable), STATUS 0x86000006, PING 0x86000007, SET_TIME 0x86000008 (bark, bite in ms, at most 0x8000) | verified (source) | `el1-hyp-notes.md` §1 |
| It is not armed when the HLOS starts | inferred | `el1-hyp-notes.md` §1; every installed boot without `piano-reset-after` that hung stayed hung |
| A bite resets the tablet: a secure-world stall during a test with 0056 armed ended in a reset about 30 s later, and so did the evening's "power1" stall in a RAM test (first read as a GPU_CC read at S1.7; the bring-up had in fact returned about 1 s before the system stopped, and the reset's timing fits a bite only if a ping 3 s before the bring-up already failed: `forensics-2026-11-11.md` §2.3): the whole system stopped, 0056's pings included | verified (runs) | `drivers/charging.md` §6; `results-2026-11-11.md` |
| The restart reason is bits 1-7 of byte 0x48 of the SID 0 SDAM (PPID 0x071), 2 = bootloader; after 0057 wrote 2, every PSCI reset of a RAM test landed in ABL fastboot | verified (runs) | k27 0057; `bringup-debugging.md` §3 |
| The bootloader reason survives a watchdog bite and ABL honours it | verified (2026-11-12 RAM run) | §7 test G1 (`ping0`) |
| `fastboot reboot` from ABL fastboot boots the installed system | verified (a run) | `persistent-boot.md` (session of 09:05) |
| XNU counts every IRQ and FIQ a CPU takes in `cpu_stat.irq_ex_cnt` (the shared interrupt prologue in `locore.s`); `cpu_signal(SIGPnop)` is a bare IPI | verified (source) | `osfmk/arm64/locore.s` BEGIN_INTERRUPT_HANDLER, `osfmk/arm/cpu_common.c` |
| launchd's exec comes before 45 s with the verbose console (its `hello` at 47.8-50.2 s, up to 67.5 s with several USB drivers), the login window at about 90-110 s, the login screen at about 150 s | verified (logs) | `boot-time.md` §2, §3.1 |
| `mach_absolute_time()` does not advance across k27 0062's suspend: the guard counts awake time | verified (source) | `power.md` §3.4 |

### 3. Design

**One owner of the watchdog** (`machine_routines.c`, `piano_watchdog_hold/release/ping/enabled`). Before 0063 three pieces
programmed the watchdog on their own: 0056 for a test run, 0062 around a suspend, and now the guard. 0062 turned it off 240 s
after a wake unless `piano-reset-after` was set, which would have silently ended the guard. Now each is a holder (0056 and the
guard for the whole boot, 0062 from a suspend's entry to the end of its wake window). The first holder enables the watchdog
(STATUS, SET_TIME bark 30 s / bite 32 s, CONTROL 3); the last one out disables it. Anyone may ping it. 0062's suspend loop pings
it every 5 s whoever holds it, since every thread call, the guard's included, is frozen during a suspend.

**The guard** (`piano-boot-guard=SECS`, `STARTUP(EARLY_BOOT)`):

1. At EARLY_BOOT: the restart reason becomes bootloader (2) and the guard takes its hold on the watchdog (32 s bite). A thread
   call (kernel-high priority) ticks every 10 s and pings.
2. Each tick also checks the CPUs. Every other running CPU (processor state idle or running, cpu_data started) gets a nop IPI,
   and its interrupt count must have moved by the next tick. A CPU that took no interrupt across two ticks in a row is stuck:
   interrupts masked forever, or a load stalled on an unclocked bus, which is what a bring-up hang on one CPU looks like while
   the others still run. The guard then stops pinging and resets through PSCI (if PSCI refuses, the unpinged watchdog bites).
   A whole-system hang needs no check: there are no more ticks, so the watchdog bites 32 s after the last ping.
3. At SECS of uptime the health decision runs, in the same thread call, so it also says that the pinger still runs. The boot is
   **healthy** when the exec of the milestone process has been seen by then: `launchd` unless `piano-boot-guard-exec=` names
   another, or `none` for the uptime alone. A kernel-visible event: every exec's `p_comm` is compared until the first match,
   next to `exec-log`. Healthy: the restart reason goes back to normal (0), and the pings and CPU checks go on for the rest of
   the boot. **Not healthy** (no such exec by SECS, such as a root that never mounted): a PSCI reset into ABL fastboot, because a
   boot that never reached userland should not sit there.
4. Deferral: with `piano-reset-after=N` (N > 0) the guard stays off, since that run owns the watchdog and the restart reason as
   before. With `piano-reset-to=bootloader` alone the guard runs but leaves the reason at bootloader when healthy, so the
   argument's promise (every reset into ABL) holds.
5. A restart that has begun keeps its reason (k27 0069, `halt.md`): once `PEHaltRestart` was entered for a restart or
   power-off, or PianoDwc3's `reset` wrote `machdep.piano_restart_started=1` (it does so before its own reason), the health
   decision does not write the reason. Before 0069 a `reset fastboot` sent at 170 s set bootloader, the restart hung for its
   30 s, the decision at 180 s set normal during the hang and the panic restart booted the installed system
   (2026-11-14). With `piano-psci-halt` (0069, default on) the restart no longer hangs, so the window was the 0.25 s of the
   shutdown notifications; the word closes it too (`tooling/k27/test-piano-halt.sh`).

The original design picked launchd because it executed well before 180 s in the bring-up logs. The CPU check also detects a
bring-up hang on one CPU while launchd goes on. `piano-boot-guard-exec=loginwindow` is a stricter test milestone. The verbose
bring-up logs put that milestone at about 90–110 s.

What each event lands in:

| Event | Before the decision (reason bootloader) | After healthy (reason normal) |
|---|---|---|
| Whole-system hang (no tick) | bite within 32 s of the last ping → ABL fastboot | bite → the installed system boots again |
| One CPU stuck (masked or stalled) | 2 ticks, then a PSCI reset → ABL fastboot | the same → the installed system |
| Panic (restarts: no `panic-spin`) | → ABL fastboot | → the installed system |
| No milestone by SECS | PSCI reset → ABL fastboot | — |
| A restart from macOS, or the USB console's `reset` | → ABL fastboot (`fastboot reboot` goes on to macOS) | → the installed system |
| The USB console's `reset fastboot` | → ABL fastboot (since 0069 also when it falls on the decision: the decision leaves the reason) | → ABL fastboot (PianoDwc3 writes 2 itself) |
| A userland hang with the kernel well (ticks on time, every CPU takes interrupts, launchd ran) | not caught | not caught |

### 4. Boot arguments

| Argument | Default | Meaning |
|---|---|---|
| `piano-boot-guard=SECS` | off | the guard; SECS is the uptime of the health decision. The daily ESP profile: 180 (`build-esp.py --boot-guard`, 0 for none; under 60 refused there) |
| `piano-boot-guard-exec=NAME` | `launchd` | the milestone: the first exec whose process name (`p_comm`, its first 16 characters) is NAME; `none`: the uptime alone |
| `piano-boot-guard-cpus=0` | 1 | skip the per-CPU interrupt check |
| `piano-boot-guard-ping=0` | 1 | test: arm and never ping (the bite about 32 s later) |
| `piano-boot-guard-test=hang-at=N` | — | test: at N s of uptime every CPU masks interrupts and spins (`cpu_broadcast_xcall`), refused while the watchdog is off |
| `piano-reset-after=N` (0056) | — | N > 0: the guard stays off (`deferred`) |
| `piano-reset-to=bootloader` (0057) | — | without `piano-reset-after`: the guard keeps the reason at bootloader when healthy |
| `piano-reset-to=system` (0229) | — | only with `piano-reset-after`: the reason is normal from EARLY_BOOT, so every reset of a RAM run starts the installed system |
| `piano-sleep-wdt=0` (0062) | 1 | 0062 takes no hold of its own; its loop still pings whatever another holder armed |

### 5. Lines and `sysctl machdep.piano_boot_guard`

```
piano-boot-guard: SDAM restart reason 0x00 -> 0x04 (APID n)
piano-boot-guard: armed: restart reason bootloader until healthy, Gunyah watchdog armed (32 s bite), pinged every 10 s, CPU check on; health at 180 s: the exec of launchd, else a PSCI reset into ABL fastboot
piano-boot-guard: exec of launchd at 31 s (the milestone)
piano-boot-guard: SDAM restart reason 0x04 -> 0x00 (APID n)
piano-boot-guard: healthy after 180 s, restart reason normal
piano-boot-guard: healthy; restart reason normal; health at 180 s (decided at 180 s): exec of launchd at 31 s; watchdog on (32 s bite), holders guard; 18 pings, longest gap 10.0 s
```

The last line is also what `sysctl machdep.piano_boot_guard` prints at any time (`armed; ...` before the decision, `holders guard
sleep` inside a wake window of 0062, `deferred: piano-reset-after=N owns ...` in a test run, `off` without the argument). The
failures:

```
piano-boot-guard: not healthy after 60 s (no exec of piano-nosuch yet): PSCI reset into ABL fastboot
piano-boot-guard: CPU 3 took no interrupt across 2 ticks (a nop IPI each): hung; no more pings, PSCI reset into ABL fastboot
piano-boot-guard: test: no pings (piano-boot-guard-ping=0): the watchdog bites about 32 s from now, into ABL fastboot
piano-boot-guard: test: every CPU stops now with interrupts masked (piano-boot-guard-test=hang-at=40): the watchdog resets into ABL fastboot within 32 s
```

A restart begun before the decision (k27 0069; the first line only while the guard is armed):

```
piano-boot-guard: a restart began at 171234 ms (machdep.piano_restart_started): the health decision will leave the restart reason alone
piano-boot-guard: healthy after 180 s, but a restart began at 171234 ms (machdep.piano_restart_started): the restart reason is left as it is
```

0062's wake window now ends with `piano-sleep: the wake went through: the Gunyah watchdog stays on (held by piano-reset-after or
piano-boot-guard)` when another holder keeps it.

### 5b. The hung-CPU dump (k27 0141)

Until 0141 the verdict above was all the guard said: the CPU's number. Four boots were reset that way (r5u9q ram1 CPU 4, r5u9r-b
CPU 3, r5u9w-K2 pad1 CPU 5, pad2 inferred) and none of the hypotheses could be settled from it (a masked spin, a lost SGI at the
GIC CPU interface, a PSCI idle that never woke, a CPU that never cleared `SIGPdisabled`, a stalled SPMI holder). 0141 is
diagnostic only: the guard's course is the one above; the dump is printed after the verdict line and **before** the 200 ms
delay and the PSCI reset. It has no boot argument and no switch of its own: it runs with the CPU check
(`piano-boot-guard-cpus=0` turns both off).

**The records.** Every CPU keeps one 64-byte record (`osfmk/arm64/piano_guard_dump.h`, `struct piano_hb`), written by that CPU
alone, only while the guard's CPU check is armed: from `cpu_signal_handler_internal` (the IPI it took) and around its idle entry.

| Field | Written | Meaning |
|---|---|---|
| `sgi_at`, `sgi_count` | each IPI | `mach_absolute_time` of the last IPI the CPU took (0: none yet), IPIs taken |
| `sgi_pc`, `sgi_cpsr` | each IPI | the interrupted PC (`ELR_EL1`) and PSTATE (DAIF in bits 9..6, mode in 3..0) from `cpu_int_state` |
| `sgi_thread`, flag IDLE_THREAD | each IPI | `current_thread()`, and whether it was the CPU's idle thread |
| `sgi_pmr`, `sgi_rpr`, `sgi_igrpen1` | each IPI | `ICC_PMR_EL1`, `ICC_RPR_EL1`, `ICC_IGRPEN1_EL1` as the SGI was taken |
| `idle_at`, `idle_entries`, `in_idle` | idle entry (`cpu_idle`) | time of the last idle entry, entries, 1 until the exit |
| `idle_level`, `idle_param`, flag IDLE_PD | `piano_idle_do` | the piano-cpuidle level (0 = WFI), the PSCI `power_state`, a power-down request |
| `exit_at` | idle exit | time of the last exit (after the WFI, or the power-down resume) |

Nothing calls into another CPU: the guard reads the records as they are, so a stopped CPU answers with what it wrote last (the
record of a CPU that still runs may be torn between two fields; a hung CPU's is not). The cost is a few stores and three
system register reads per IPI and per idle entry.

**The block** (one `printf` per line, every line starts `piano-boot-guard: dump:`; the lines below are what the host test
`tooling/kernel/test-boot-guard-hung-dump.py` pins, with the values of its fixture):

```
piano-boot-guard: CPU 5 took no interrupt across 2 ticks (a nop IPI each): hung; no more pings, PSCI reset into ABL fastboot
piano-boot-guard: dump: CPU 5 hung (no interrupt across 2 ticks), uptime 30312 ms, 8 CPUs, kernel slide 0x1a2b4000 (pc - slide = the unslid address)
piano-boot-guard: dump: cpu 5 HUNG: proc-state 4 flags 0x3000 sigp 0x0 irq_ex 1234 quiet 2 ticks ipi_cnt 3 nops_sent 2 armcpu sgi 3 timer 9000
piano-boot-guard: dump: cpu 5 HUNG: last sgi #3 20102 ms ago pc 0xfffffff0071234a8 cpsr 0x604003c5 daif DAIF mode 0x5 thread 0xfffffe2a1b0c3000 (idle thread)
piano-boot-guard: dump: cpu 5 HUNG: pmr 0xf8 rpr 0x80 igrpen1 1 | idle IN level 1 psci 0x40000001 entry 20099 ms ago exit 20103 ms ago entries 812
piano-boot-guard: dump: cpu 0 self: ...   (three lines per CPU, the same fields; "up", "self" or "not up")
piano-boot-guard: dump: gate: level 0 of 1, in force n (the gate is still waiting: WFI only), 29 checks, 1 up in a row, armed at 412 ms, now 30310 ms
piano-boot-guard: dump: ipi_sent 52 ipi_taken 50 (ArmCpu, machdep.armcpu_timer_stats), guard nops sent 12 in 3 ticks
piano-boot-guard: dump: spmi lock held by tag 0x48414c54 "HALT" depth 1 thread 0xfffffe2a1b0c3000 (cpu 5), the same hold as at the tick before (held since at least then); takes 100 contended 4 taken_over 0 hold_max 33 us wait_max 1881 us
piano-boot-guard: dump: end (the lines are in the pstore mailbox too)
```

`flags` is `cpu_data.cpu_flags` (0x3000 = `InitState|StartedState`), `sigp` the CPU's `cpu_signal` (0x80000000 = `SIGPdisabled`:
the guard never pokes such a CPU, so it can never be named, but the dump shows it), `proc-state` the processor state (4 =
idle, 6 = running), `irq_ex`/`quiet` the count the guard compares and the ticks it has not moved. `last sgi ... ago` is the age of
the last *IPI* (the guard's nop, an AST, an xcall), not of the last interrupt: a CPU that only takes its timer keeps an old record.
`pc - slide` is the unslid kernel address for symbolication. The SPMI line reads the kexts' shared word (`piano_spmi_words`: owner
tag, depth, holder thread, counts) without taking it, finds the CPU that runs the holder thread now, and says whether owner,
holder and take count are the same as at the previous tick (the same hold for at least one tick, 10 s). `ipi_sent`/`ipi_taken` are
ArmCpu's counts (the two numbers `machdep.armcpu_timer_stats` prints), the per-CPU `armcpu sgi/timer` its per-core counts.

**Where it lands.** Every line goes through `printf`, and `console_write` copies each string into the pstore RAM mailbox (k27
0055: the cvp ring at 0x9cb00000, stored 11 times, which survives the PSCI reset) before any serial output, so a park with no
console capture still answers: read the mailbox from the maintenance image (`tooling/w49-ultimate-installer/read-xnu-mailbox`) and
grep `piano-boot-guard: dump:`. The block is about 4 KiB for 8 CPUs (three lines per CPU, each under 200 characters: the kernel console drops whatever one printf writes past 255 characters, osfmk/console/serial_general.c SERIAL_CONS_BUF_SIZE). A guard reset console (or the mailbox) is checked with
`grep -c 'piano-boot-guard: dump: ' console.txt`: the head, three lines per CPU, the gate, ipi, spmi and end lines (29 for 8 CPUs).

**Reading it** (against REA-k2-stuckcpu-r5u9w.md's ranking):

| The hung CPU's line | Class |
|---|---|
| `idle IN level N>0 psci 0x...`, `exit` older than `entry` | H1: a PSCI CPU_SUSPEND whose wake was lost |
| `idle IN level 0` (WFI) and `quiet 2` | H3: the SGI and the timer PPI never reach a CPU in WFI; compare `pmr`/`rpr`/`igrpen1` of its last IPI with a healthy CPU's, and `armcpu sgi` against the nops sent |
| `idle out`, a thread that is not the idle thread, the SPMI line names this CPU, `same hold` | H4: an IRQ-masked spin in the SPMI holder |
| `idle out` and no SPMI holder | H4 elsewhere (a masked spin): the record is where the CPU was last alive, not where it stopped; `pc` says in which code it ran |
| `last sgi ... never`, `sigp` with 0x80000000, `not up` | H2: the CPU never took its first IPI (`SIGPdisabled` still set) |
| the 0140 line says `in force n` | the level stayed WFI-only, so H1 is out for this boot |

**Limits.** The PC and DAIF are those of the last IPI, not of the stop (nothing may call into the stopped CPU). The records only exist
when the guard's CPU check is armed (`piano-boot-guard=SECS`, not deferred, not `piano-boot-guard-cpus=0`). A CPU that took no IPI
since the guard armed has no record (`never`). The dump is not printed for the health-decision reset (no CPU is named there).
Tests: `tooling/kernel/test-boot-guard-hung-dump.py` (the record layout, every line, the order before the reset, no new boot
argument, no cross-CPU call, no write to the SPMI word; with `PIANO_XNU_TREE` also `git apply --check` on a tree with the
series through 0140). Not run on a tablet yet.

### 6. Build

```sh
tooling/k273/prepare-k27-tree.sh 0063                             # current 27.3 kernel and tree
tooling/k27/test-piano-guard.sh                                   # host tests (the policy header, and the patch carries it)
python3 tooling/persist/test-data-store.py                        # build-esp.py's --boot-guard among its checks
K273_KERNEL=<prepared kernel-k273-0063-...-native.macho> PIANO_GPU=2 PIANO_VMM_PRESENT=0 tooling/k273/build-k273-image.sh
tooling/k27/build-guard-test-images.sh                            # out/ram-guard-{ping0,hang,nohealth,healthy,latehang,sleep}
```

`build-esp.py --profile daily` refuses a collection whose kernel lacks 0063 (unless `--boot-guard 0`).

Built offline on 2026-11-11 from an APFS clone of the k27 tree with its own object directory: kernel sha256 `8e945149325a0272…`;
the KC with the 21 kexts of the list `2af25c3377b8ac8f…` (layout check passed; Turnip's staged seed and trust cache taken as they
were, `PIANO_A830_METAL=0`); images `ram-guard-ping0` `705ccd9a75814526…`, `-hang` `3d6631ae84e9bb89…`, `-nohealth`
`c5b26888f56a561c…`, `-healthy` `66f609bb57f1227a…`, `-latehang` `9616d20a9a7884ee…`, `-sleep` `c44f6407a0b856f6…`; a daily ESP
from that KC carries `piano-boot-guard=180` on macos and macos-diag, none on fastboot. Rebuild in the main checkout before a run.

### 7. RAM test procedure

Every image is a RAM boot of the GPU profile with the USB console (`piano-usb=2`), `PIANO_FAST_BOOT=1`, Data volatile
(`data-persist=0`), and **neither `piano-reset-after` nor `piano-reset-to`** (`PIANO_RESET_AFTER=0`): the guard is the only thing
that resets the tablet, as on the installed system. Start each from ABL fastboot: `fastboot boot out/ram-guard-<name>/boot-piano-
macos-ram-A-bundled.img`, with `python3 tooling/native/usb-console.py --capture 300` running (the log also stays in the pstore
mailbox: `tooling/native/native-loop.sh` with `out/ram-guard-dump`). Order of risk:

| # | Image | Arguments (besides the profile) | Pass | On failure |
|---|---|---|---|---|
| G1 | `ram-guard-ping0` | `piano-boot-guard=60 piano-boot-guard-ping=0` | the `armed` and `test: no pings` lines, then **back in ABL fastboot** about 32-40 s after XNU started, by itself | the tablet boots the installed system instead: the byte did not survive the bite or ABL ignores it after one: keep the guard off the ESP and report; stuck on the console: the watchdog did not bite (STATUS/SET_TIME refused: the `armed` line says "not available") |
| G2 | `ram-guard-hang` | `piano-boot-guard=60 piano-boot-guard-test=hang-at=40` | `test: every CPU stops now ...` at 40 s, nothing after it, **ABL fastboot** by about 75 s | as G1 |
| G3 | `ram-guard-nohealth` | `piano-boot-guard=60 piano-boot-guard-exec=piano-nosuch` | `not healthy after 60 s (no exec of piano-nosuch yet): PSCI reset into ABL fastboot`, ABL fastboot within a few seconds | — |
| G4 | `ram-guard-healthy` | `piano-boot-guard=60` | `exec of launchd at N s`, then **`piano-boot-guard: healthy after 60 s, restart reason normal`**, the state line `healthy; restart reason normal; ...` (the text of `sysctl machdep.piano_boot_guard`; a shell needs `GUARD_EXTRA=piano-usb-shell=1` and the root image's helper, `usb-device-debug.md`), the login screen as usual. Then `reset fastboot` on the console | `not healthy after 60 s`: launchd came later than 60 s in this boot (the line's time says when): G4 with `piano-boot-guard=90` |
| G5 | `ram-guard-latehang` | `piano-boot-guard=60 piano-boot-guard-test=hang-at=100` | `healthy after 60 s, restart reason normal`, the hang at 100 s, and then the **installed system** boots (not fastboot): the normal reason survived the bite | ABL fastboot instead: the write of 0 did not take (the `SDAM restart reason 0x04 -> 0x00` line), or ABL keeps a reason across boots |
| G6 | `ram-guard-sleep` (after `power.md` S1 passed) | `piano-boot-guard=60 piano-sleep=1 piano-sleep-state=1 piano-sleep-test=90 piano-sleep-test-count=3 piano-sleep-max=30` | three `woke after 30.0 s by timer`; 240 s after the last wake `the Gunyah watchdog stays on (held by ...)`; the sysctl line keeps `watchdog on`, its pings count on; no reset. Then `reset fastboot` | a reset during a suspend: 0062's loop did not ping (report the last mailbox lines) |

In the G5 procedure, the expected return to the installed system is followed by
`python3 tooling/native/usb-console.py --send 'reset fastboot' --capture 5` to return to ABL for the next image. The original
checklist called for G1, G2, G4 and G5 before deploying the guard. The installed profile and newer evidence are described above.

### 8. Risks and limits

- G1 exercised the watchdog bite with the bootloader reason and returned to ABL fastboot. G5 covers the separate case of a bite
  with the normal reason after the healthy milestone.
- **A restart within the window lands in ABL fastboot**: the USB console's `reset`, a panic or a bite in the first SECS seconds
  (180 s in the daily ESP builder). `fastboot reboot` goes on. Before k27 0080 an orderly restart or power-off from macOS did
  too (2026-11-29 04:49, a scripted `shutdown -r` at 76 s). With 0080 (`piano-boot-guard-orderly`, default 1) `reboot_kernel()`,
  the reboot(2) path launchd takes for Restart, Shut Down, `shutdown` and `reboot`, sets the reason normal once the milestone's
  exec was seen, unless the call is `RB_PANIC`, `piano-reset-to=bootloader` is set, or a restart has begun (0069's word, so
  PianoDwc3's `reset fastboot` keeps bootloader). Console line: `piano-boot-guard: an orderly restart (reboot(2), howto 0x..) at
  N ms after the exec of launchd: restart reason normal`. `piano-boot-guard-orderly=0` is the course before. Confirmed on the installed system on 2026-11-29 (`combined7`):
  `shutdown -r now` 65 s into the boot, with the guard armed, came back to macOS directly.
- **A boot loop after health** (a hang that comes every time after 180 s) restarts macOS over and over, as a panic loop does today;
  power + volume-down still ends it.
- **A userland hang with a healthy kernel** (WindowServer waiting forever on a stuck driver thread while every CPU takes
  interrupts) is not caught: nothing kernel-visible says the desktop came up. A kext-set milestone (PianoA830's bring-up done,
  NativeGopDisplay's first frame) is the next step if such hangs show up.
- The CPU check reads one counter per CPU and sends one IPI each every 10 s (about 0.7 wake-ups a second in all). A CPU masked
  for more than two ticks in a sound system would be reset as stuck; nothing in XNU does that on purpose (0062's frozen CPUs run
  no tick at all). `piano-boot-guard-cpus=0` turns the check off.
- Before k27 0069, the guard's health decision could override the SDAM byte written by PianoDwc3's `reset fastboot`. The restart
  marker now preserves that reason (§3).
- The watchdog's bark (30 s) is not handled by XNU, as before.

### 9. Files

`patches/k27/0063-*.patch` (`osfmk/arm64/machine_routines.c`: the watchdog owner, 0056/0057 as holders, the guard;
`osfmk/arm64/piano_guard_policy.h`; `piano_pm.c`/`piano_pm.h`: 0062 as a holder; `bsd/kern/kern_exec.c`: the milestone hook;
`bsd/dev/arm64/sysctl.c`: `machdep.piano_boot_guard`), `tooling/k27/piano-guard/` (the policy header and its host test),
`tooling/k27/test-piano-guard.sh`, `patches/k27/0080-*.patch` (the orderly reboot(2) path; `osfmk/arm64/piano_orderly_policy.h`, host-tested by `tooling/k27/test-piano-halt.sh`), `tooling/k27/build-guard-test-images.sh`, `tooling/persist/build-esp.py` (`--boot-guard`),
`tooling/bootimg/build-ram-images.py` (`PIANO_RESET_AFTER=0` drops both reset arguments).

## 10. Retained pre-XNU stage byte (2026-12-10, host-tested only)

FD patch 0009, UniXNU patch 0013 and DarwinBoot patch 0007 share `firmware/bootmenu/piano_gh_wdt.h`. They stamp one-shot
progress in PMIC SID 0 SDAM `0x7100[0x71]`, which survives the reset that destroys the hypervisor watchdog's state. At the next
FD's `DeviceBootManagerAfterConsole`, before the arm and the first new stamp, the FD reads the old stage, halt site `0x70`,
restart reason `0x48` and bootloop guard `0x4A`. It prints this line to both ConOut and the DEBUG ring, then clears a known old
stage and stamps `0x01`:

```
piano-guard: previous boot: stage 0x%02x site 0x%02x reason 0x%02x guard 0x%02x
```

Every restart, power-off and non-XNU hand-off of the menus disarms the guard first and arms it again if the call returns. With the
restart reason left at bootloader, ABL stops in fastboot instead (W-431: choosing HyperOS did). Only the two sites that ask for
fastboot keep it. `tooling/switch/check-fd-patch.py` checks every restart site.

The periodic fastboot poll and menu tick still only ping; they do not stamp. The stage table (the twelve post-AfterConsole
stamps plus that initial `0x01`) is:

| Code | One-shot progress point |
|---|---|
| `0x01` | FD reached `DeviceBootManagerAfterConsole` (stamped after the previous-boot line is logged and cleared) |
| `0x10` | UniXNU printed its startup banner |
| `0x11` | `unixnu.toml` was loaded from the selected config volume |
| `0x12` | an XNU entry was chosen and its persistent bootloop-guard preparation finished |
| `0x13` | UniXNU is calling the DarwinBoot loader's `Boot` callback |
| `0x21` | DarwinBoot loaded, parsed and prelink-checked the kernel |
| `0x22` | DarwinBoot read the boot plan from the ADT |
| `0x23` | DarwinBoot allocated the kernel window |
| `0x24` | DarwinBoot placed the kernel segments |
| `0x25` | DarwinBoot placed the device tree and ramdisk |
| `0x26` | DarwinBoot placed every input in the window |
| `0x27` | DarwinBoot reached the last progress point before `ExitBootServices` |
| `0x30` | `ExitBootServices` returned; the XNU jump follows |

The cell is shared PMIC storage, not an unconditionally owned byte. `0x00` and the allocated codes above are ours. A different
non-zero value is logged as foreign and is never cleared or overwritten; all later stamps refuse as well. An unreadable field is
printed as `0xff`. The REA's live `machdep.piano_sdam_survey` qualification of cell `0x71` and the RAM-only device checks remain
required: this change has not been built into an FD or run on a tablet.

### Reader command

After a miss, boot the qualified UEFI-only reader image in RAM and take its 1 MiB `Piano_Log` dump as in the 2026-12-10
installed-preXNU evidence REA §5.3. With that dump at `$D/piano-log-1.bin`, decode the retained stage and the other three
previous-boot bytes with:

```sh
LC_ALL=C strings -n 6 "$D/piano-log-1.bin" | grep -a 'piano-guard: previous boot:'
```

The line is in the reader FD's own `AfterConsole` output, before its UniXNU/DarwinBoot portion, not in the easily overwritten
stale tail. The soak-boot/install-runner MISS branches that automate this capture live in the external harness, not this
repository; no runner change is claimed here.

## 11. The installed boot's retry (k27 0145, host-tested only)

The two installed-miss parks of 2026-12-10 (04:02 at T+64 s and 10:29 at about 54 s, both a stuck-CPU verdict; the hang itself
is ledger row 2 and stays open) left the pads black until hands and a USB host came: every guard reset inside the undecided
window left the restart reason bootloader (written at EARLY_BOOT), so one early hang always parked. k27 0145 gives an installed
boot a bounded second chance, and nothing else changes.

**The rule.** `piano-boot-guard-retry=N` (default 2; clamped to 2, the pre-XNU 0x4A guard's `MAX_FAILS`, so the two boot-loop
bounds agree; 0: off, today's course) and `data-persist=2` (every installed ESP `macos` entry carries it, every RAM image and
the ESP `fastboot` entry are 0: the same discriminator the pre-XNU guard uses) gate the retry. On a guard reset inside the
undecided window — a stuck CPU, the no-milestone verdict, and the `hang-at` test before it stops the CPUs (no XNU code runs at
the bite, so the reason and the count are decided while they can still be written) — with the count below N, one line goes out
before anything is written, then the count advances and the reason goes normal, so the next boot is macOS:

```
piano-boot-guard: retry 2 (installed boot, data-persist=2); previous guard resets 1 (SDAM 0x4b 0x51)
piano-boot-guard: reset 1 of 2, reason normal, next boot: macOS
piano-boot-guard: reset 3 of 2, reason bootloader, next boot: fastboot
piano-boot-guard: retry count cleared (0x4b 0x52 -> 0x00)
```

From the (N+1)-th reset on, and on every RAM image, the reason stays bootloader and the park in ABL fastboot keeps its USB
recoverability (`fastboot reboot` goes on to macOS, which boots healthy and clears). The refusals have their own lines: a
foreign cell (`retry count cell foreign (0x4b 0x..): no retry, next boot: fastboot`), a count or reason write that failed
(`reset N of M: the count write failed (-d): parking, next boot: fastboot`), a restart that already began (0069's word keeps
its own reason) and a cell that does not read. The healthy decision clears the cell (ours only, never a foreign byte), and
`sysctl machdep.piano_boot_guard` gains `; retry 2/1, resets 1` on an installed boot.

**The pre-XNU count and an orderly restart (W-450).** The start code sets `0x7100[0x4A]` to 1 and parks in fastboot when it finds a
start of its own still counted. `piano-update.sh` clears the count when the desktop session runs, PianoDwc3's timer after 60 s. A restart
ordered before both looked like a failed start (tablet, 2026-12-31: restart at 53 s, fastboot). `PianoDwc3::systemWillShutdown` now
clears the count for a restart and a power-off. A panic, a hang and a forced power-off do not pass there and stay counted.

**The boot menu's count of failed starts (W-654).** The menu keeps its own count in `macos_nvram` (`PianoSession.h`, `boot_bin`): one for
each start of macOS, and from two on it starts the version before. `org.unixnu.piano.boot-healthy` (`boot-switch clear-attempts`) clears it
30 s after the login window or the desktop is there, the figure of onepluspad-2pro-macos `6b7fe901`. It was cleared at once before, so
a version whose desktop ended the system a few seconds later started again each time and never fell back. `piano-update.sh` calls a
version healthy after the same 30 s, and clears the menu's count for a restart that macOS is asked for before they are over.

**The count cell.** One byte of the PMIC SDAM next to 0057's reason: `0x7100[0x4B]` (the pre-XNU anti-bootloop guard's count is
0x4A, 0097's halt trace 0xA4..0xBF, the firmware's site and stage 0x70/0x71, the RTC offset 0x72..0x75). `0x00` clean,
`0x50 | count` ours, anything else foreign and never written — the 0x4A discipline without its flag bits, so 0x54..0xff are
foreign here. The cell survives the warm PSCI reset the way the reason byte demonstrably does (`0x04 -> 0x04` across the 10:29
miss) and is read and written under 0097's SPMI bus word with the same read-back. **The live `sysctl
machdep.piano_sdam_survey` read that qualifies 0x4B as free has not been taken**; if 0x4B turns out claimed, the count moves
to the 0x4A cell and the sequence becomes the pre-XNU guard's primary -> rollback -> park.

**What retries and what parks** (§3's table, class by class):

| Class | With the retry |
|---|---|
| One CPU stuck (the guard's own reset) | retries while the count is below N; the (N+1)-th parks |
| No milestone by SECS (the guard's own reset) | the same |
| `piano-boot-guard-test=hang-at` (the bite) | the same: the decision is written before the CPUs stop |
| Whole-system hang (the bite with the reason still bootloader) | parks on the first occurrence (no XNU code runs: nothing to write) |
| Panic (`halt_all_cpus` -> PSCI) | parks on the first occurrence, as before |
| The count cell foreign or unreadable, a write that fails | parks, never a retry forever |
| A RAM image (`data-persist != 2`), `piano-boot-guard-retry=0` | today's course exactly: no line, no write |
| `piano-reset-after` (deferred), `piano-reset-to=bootloader` | their promises stand; no retry |
| `piano-reset-after` with `piano-reset-to=system` (0229) | the installed system starts, after a panic, a bite or the timer |
| Android (the 0x49 switch byte) | untouched: a retried macOS reset leaves reason 0, so a pending Android switch boots Android; the rollback pair is not written |

**The tablet gate** (none of it run): the `machdep.piano_sdam_survey` read above; `out/ram-guard-hang` and `out/ram-guard-retry`
(the retry argument present) still park on the first guard reset (G2 unchanged, the count cell untouched); then the ESP entry
with `piano-boot-guard=60 piano-boot-guard-retry=2 piano-boot-guard-test=hang-at=40`: boot 1 `reset 1 of 2, ... next boot:
macOS`, boot 2 `reset 2 of 2`, boot 3 `reset 3 of 2, reason bootloader, next boot: fastboot` and the park; then remove the
injected argument and boot clean: `retry count cleared`, and `sysctl machdep.piano_boot_guard` and the survey read say 0x4b is
0x00. Host test: `tooling/k27/test-piano-guard.sh` (the retry policy under `-Werror` and the sanitizers, and 0063 + 0145 give
the host header byte for byte).
