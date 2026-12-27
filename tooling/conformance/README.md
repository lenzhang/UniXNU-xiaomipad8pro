# Conformance by comparison

[Direct Metal](direct-metal/README.md) uses independent expectations, stops on the first defect and writes a paired ledger.
It runs first in the default int sweep. Supply WORK/pair.json before starting. The following comparison model applies to the other suites.

The same test binary and the same case list run on an Apple-silicon Mac (the **oracle**: Apple's GPU and driver) and on the
tablet (our userland Metal driver "Direct" over the PianoA830 GPU kext). A case that passes on the Mac and fails, crashes,
hangs or differs in pixels on the tablet is a defect of ours, or a capability we report differently; `report` classifies it.
There is no reference renderer and no hand-written expected image: the Mac result is the expectation.

```
conformance.py run    --suite suites/S.json --target mac|padN --run-dir DIR --bin-root BIN [--filter=GLOB] [--cases FILE]
conformance.py report --oracle ORACLE_DIR --run DIR [--expectations expectations/S.txt] [--out DIR]
conformance.py triage --suite suites/S.json --target padN --run-dir DIR [--per-group 2]
conformance.py status --run-dir DIR
recipes/suites.sh fetch|build|stage dawn|vkgl|moltenvk|metalmatrix|direct-metal ; recipes/suites.sh manifest
tests/test-conformance.py          # host self-test (fake suite); CONFORMANCE_SANITIZE=1 for ASan/UBSan
direct-webgpu/README.md             # the WebGPU workload for Safari, Chrome and Dawn, and its Dawn case join
direct-perf/README.md               # frame, picture and GPU job costs on shared marks, and the paired table of two builds
```

## Pieces

| file | role |
|---|---|
| `conformance.py` | runner (Mac and tablet), oracle diff, grouping, expectations, triage reruns. Python 3 stdlib only, runs on the host. |
| `padside.sh` | target side (bash 3.2, no Python on the tablet): `probe`, `shard` (watchdog), `logwin`, `fetch`, `sums`. |
| `suites/*.json` | suite specs: kind (gtest, deqp, percase, matrix), program, list/run arguments, name normalization, shard size, timeouts. |
| `metalmatrix/` | our Metal-level differential matrix (1350 cases; canonical float readback + hash + raw image). |
| `redirect/redirect_nam.c` | `DYLD_INSERT_LIBRARIES` interposer: loads a candidate `NativeAdrenoMetal*.bundle` (any submit ABI's name) into the suite processes only. |
| `fake/fake_suite.c` | fake gtest/percase/matrix suite that passes, fails, skips, crashes, aborts and hangs on command (self-test). |
| `recipes/pins.txt`, `recipes/suites.sh` | upstream revisions and the build recipe (all trees and outputs outside the repository). |
| `expectations/S.txt` | known differences: `PATTERN<TAB>CLASSES<TAB>LEDGER-ID[<TAB>NOTE]`; the regression gate. |

## Run model

* **Out of process, in shards.** A shard is one suite process over N cases (gtest filter, dEQP case file or matrix case file),
  or one process per case (`percase`). `padside.sh shard` runs it in its own process group with a no-output-growth watchdog
  (`case_timeout`) and a shard limit; on a stall it kills the group (TERM, then KILL). The case in progress when a shard
  crashes or stalls is the **culprit**; the rest of the shard is queued again and the run continues after it.
* **Resumable.** Every shard appends its cases to `RUN_DIR/results.jsonl`; a second `run` with the same `--run-dir` skips
  what is recorded. A run stops (exit 2) after `--max-setup-failures` shards in a row that make no progress (the suite cannot
  start), on `--max-shards`, or when the pad lock could not be had for `--max-wait-min`.
* **Per shard evidence**: `SID.{out,err}`, the kext counters before/after (`machdep.piano_gpu_recovery`, `_state`,
  `_refusals`; deltas in keys naming fault/recover/lost/hang/refus/reset/terminat are `gpu_events`), GUI pids before/after,
  the newest crash report of the suite program (redacted), and on a tablet the unified log of the shard's time window
  (`com.unixnu.piano.direct` lines of the suite process, kernel lines of `PianoA830`, and the suite's errors).
* **GUI-alive**: a WindowServer/Dock/Finder pid change or a new WindowServer crash report stops the run at once (`GUI-DOWN`
  file in the run dir, exit 4). That shard is the most valuable finding; the tablet is never rebooted from here.
* **Tablet discipline**: the run holds the pad lock (`/tmp/padN.lock`, a directory on the host, owner file with the PID),
  never breaks a held lock, waits while a pipeline tmux session (`autogo*`, `rerun*`, `chain-*`, `c1f*`) exists, releases
  the lock after `--max-hold-min` (default 15) and takes it again after `--hold-gap-s`. Files go under
  `--pad-root` (default `/private/var/tmp/conformance-1223`); nothing is installed, nothing outside that folder is written.
* **Candidate driver**: `--candidate PATH/NativeAdrenoMetal6.bundle --redirect-dylib redirect_nam.dylib` pushes the bundle and
  the interposer next to the suite and sets `DYLD_INSERT_LIBRARIES` + `PIANO_ALT_NAM_EXEC` for the suite processes only.
  Build the interposer with `clang -dynamiclib -O2 redirect/redirect_nam.c -o redirect_nam.dylib`.
* **GUI session** (`--gui-session SECRET_FILE`, tablet): an ssh login has no window-server bootstrap, and ANGLE's tests
  (an `OSWindow` per test or per dEQP context), piglit (GLUT) and Dawn's surface tests open windows. With this option the
  listing and every shard run as the console user inside the GUI session: `sudo -S` (the secret file is the call's only
  stdin), `launchctl asuser UID`, `sudo -n -H -u #UID`, the same method as the project's on-screen tools. The shard's case
  file is stored first by a plain call (`padside.sh put`, MODE `batch+put` / `percase+put`), so the secret is never read by
  padside or the suite. A refused launch stops the run (exit 2, resumable) with nothing recorded. Pass the same file to
  `--log-sudo` when the unified log needs root.

## Diff classes (`report`)

`same`; `regress` (Mac pass, tablet fail); `crash`; `timeout`; `pixel` (both pass, images differ beyond the case tolerance:
matrix); `capability` (Mac pass, tablet skip / not supported); `overclaim` (Mac skip, tablet fail: we claim a feature we
do not deliver); `device-better`, `oracle-bad` (Mac failure); `not-run`; `absent-device` / `absent-oracle` (case lists
differ: a feature or format reported differently). Differences are grouped by suite group, class and **signature** (the first
failure message with numbers and addresses folded, or for a crash/hang the first driver log line without its process id
and numbers, and the top frame of the crash report), each group with its case list (`G###.cases`) and, after `triage`, a
solo-rerun verdict for its first cases (`solo_repro`; a triage stopped at the wait limit resumes where it stopped).
`report` re-makes the case ids of both sides from the actual names with one spec (`--suite`, else the run's own), each
side with its own adapter names and list order. Rows of the expectation file mark a group *known*; `report` exits 3 when a NEW group exists and lists the
expectation rows that now pass (FIXED) or match nothing (stale).

## What each layer can and cannot find

* Dawn end2end: WebGPU semantics over Metal (bind groups, copies, formats, depth/stencil, compute, queries, robustness).
  It cannot reach what Dawn never asks Metal for (GL-only state, point sprites, line width, some legacy formats).
* VK-GL-CTS: `glcts` on CGL (Apple GL 4.1 over our Metal) covers the GL path that apps like Firefox use; `deqp-vk` over
  MoltenVK covers Vulkan semantics translated to Metal. Both are indirect: a difference may be in Apple's GL or in MoltenVK
  reacting to a capability we report, so a group is a lead, confirmed by a Metal-level case.
* Metal matrix: direct Metal API cases, small, fast, deterministic, image-exact on Apple; ours, so its coverage is what
  we wrote (no tessellation, ray tracing or argument-buffer tier tests yet).
* None of these exercises the display path, power states, long-run residency pressure or multi-process GPU sharing; the
  kext counters per shard only show that a fault happened, not where.

## Suites

| spec | suite | cases | notes |
|---|---|---|---|
| `direct-metal.json` | Direct public Metal contracts | 232 ordinary | Four more offline only. No Mac oracle or live recovery probes. |
| `metalmatrix.json` | our Metal matrix | 1,438 | seconds; image-exact; `attach.*` and `iosurf.*` port the host bundle's attachment/IOSurface scenarios |
| `dawn-end2end.json` | Dawn `dawn_end2end_tests` (Metal) | 17,325 | adapter names normalized to `Metal_GPU`; Dawn shortens long parameter names at an adapter-dependent cut, so `param_index: 100` keys a case by its first 100 parameter characters + gtest index |
| `angle-gles2.json`, `angle-gles3.json` | ANGLE (Metal) dEQP-GLES2/3 | 17,165 / 44,8xx | NotSupported arrives as OK after "Not supported!" (`skip_marker`) |
| `angle-end2end.json` | ANGLE end2end (Metal parameterizations) | 12,425 | |
| `glcts-gl41.json` | Khronos GL CTS KHR-GL41 on CGL | 2,136 | Apple's GL over the device's Metal; needs the state-reset patch |
| `vk-cts-sel1.json` | Vulkan CTS over MoltenVK, 13 groups | 141,555 | about 2/3 NotSupported on the Mac (MoltenVK); use `--oracle-select DIR:pass,fail` on a tablet |
| `piglit-quick-gl.json` | piglit `quick_gl` on CGL (GLUT) | 7,528 | one process per case (`percase`); the GLX/WGL-only cases have no macOS binary and are left out at staging |

Suites that open windows (ANGLE, piglit, Dawn's surface tests) need `--gui-session` on a tablet.

## Night run (lead)

`night.sh PAD WORK [SUITE ...]` runs the suites one after another against their newest Mac oracle
(`WORK/oracle/SUITE-mac-r*`): run (resumable), report, triage of the NEW groups, report again. GUI-DOWN ends the night at once
(exit 4); a resumable stop (wait limit, setup failure) moves on to the next suite, and calling `night.sh` again continues every
suite where it stopped. The default order starts with direct-metal, metalmatrix, dawn-end2end, angle-gles2, angle-gles3, angle-end2end, glcts-gl41,
vk-cts-sel1 (the last with `--oracle-select ORACLE:pass,fail`).

```
tooling/conformance/night.sh pad2 /Volumes/<ssd>/gpu-conformance-1223                      # all suites, no hold limit
CONFORMANCE_NIGHT_ARGS="--max-hold-min 15" tooling/conformance/night.sh pad2 /Volumes/<ssd>/gpu-conformance-1223 metalmatrix
CONFORMANCE_NIGHT_ARGS="--max-hold-min 0 --gui-session SECRET_FILE --log-sudo SECRET_FILE" \
  tooling/conformance/night.sh pad2 /Volumes/<ssd>/gpu-conformance-1223                    # suites that open windows
```

Exit status of `conformance.py run`: 0 complete, 2 stopped and resumable (wait limit, max shards, setup failure), 4 GUI-DOWN
(`RUN_DIR/GUI-DOWN` names the shard). `report` exits 3 when there are NEW groups; its `report.md` has one row per group with
the class, signature, GPU events, first driver line and the smallest reproducing case list (`G###.repro`).
