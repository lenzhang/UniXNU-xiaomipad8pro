# prod-bench kit

The qualification kit runs on the tablet's macOS (host-checkable with `--check` / `--self-test`):

- `oryon_isa_stream_bench.c`: standalone arm64 C11 binary. Reads every `hw.optional.*` sysctl (ADVERTISED), runs a
  known-answer kernel per optional ISA family behind a SIGILL guard (TESTED_EL0; `--probe-el0` also tries the
  unadvertised ones), then measures SIMD/crypto Gop/s, LSE core-pair latency and STREAM Copy/Scale/Add/Triad
  (single thread and all `--threads`). `--json [FILE]`, `--quick`, `--self-test`; header comment has the full list.
  Version 1.1 prints `CLOCK` even with `--no-throughput --no-lse --no-stream`. A solo sample precedes pool
  creation. Each worker warms for 25 ms then times nine 200,000-add chains using Mach ticks. Best and median
  MHz assume one cycle per dependent add. Worker numbers do not identify CPUs. Migration, interrupts and
  clock changes can affect results. The best solo TPUT trial includes adjacent `pre_mhz` and `post_mhz`
  estimates outside its timed region (best of three chains). Other workers sleep between jobs. All-thread
  TPUT sums worker rates. Compare like versions because 1.0 kept idle workers spinning and counted twice
  the actual BF16 BFMMLA FLOPs. Use the kernel clock sweep in docs/drivers/thermal.md for CPU attribution.
  Build: `clang -arch arm64 -O3 -o oryon_isa_stream_bench oryon_isa_stream_bench.c`.
- `qualify-pad2-3d-and-creator-bench.sh`: `--check`, `--self-test`, `--run`. `--run` SIGSTOPs VS Code, the aerial
  wallpaper extension and Spotlight (continued on EXIT, `--restore FILE` after a kill), samples
  `machdep.piano_cpufreq_state` and `machdep.piano_gpu_state` every 2 s, runs the C tool, Blender headless Cycles (CPU and
  Metal GPU, embedded procedural scene, PNG integrity check) and GravityMark, then writes `results.json` and
  `SUMMARY.txt` (per-phase GPU/CPU MHz and residency, FPS, 1 % low). The runner prefers the GravityMark engine in
  `Contents/MacOS` and starts it from that directory. It detects the supported flags in the selected binary.

Facts a reader should not assume:

- It changes no power, thermal or policy setting. It records `pmset -g custom` before and after and fails on drift.
- GPU faults are detected as any change of the `machdep.piano_gpu_recovery` text across a phase.
- GravityMark FPS and frame-time percentiles use `gravitymark-times.txt` when the engine emits valid samples and
  fall back to the figures printed in `gravitymark.log`.
- The LSE core-pair "cluster" label is inferred from measured clocks: macOS cannot pin or name a core.
- `--self-test` never launches an app bundle; Blender and GravityMark are replaced by stubs, so the Blender script
  is only parse-checked until it has run once on the tablet.

## Geekbench 7.1 CPU workload observer

Build and test the separate macOS observer locally with

```sh
clang -std=c11 -O2 -Wall -Wextra -Werror gb71-observe.c -o gb71-observe
python3 test-gb71-observe.py
```

For an instrumented run, prefix the original command with
`./gb71-observe NEW.tsv`. Use the actual executable as the direct child.
A launcher that forks another process will give the launcher's counters.
The observer passes arguments through unchanged, including any result
saving and upload settings. Keep the detailed benchmark export separately.
Only progress lines and aggregate scores may appear on the console.

The observer uses a pseudo-terminal for stdout to encourage line buffering.
It mirrors the console and records snapshots at the start of each workload.
Subtract consecutive rows, including the final `end` row. Convert user and
system time deltas to nanoseconds with the header's Mach numerator and
denominator. Divide their sum by the uptime delta for average core use.
Divide system time by the sum for the process's kernel time fraction.
Missing counters show as `NA`, including after a fast child exit. Faults
include more than zero-fill faults. CPU ticks, scheduling picks, GPU and
governor state are system-wide. They cannot establish worker affinity.
Counters are sampled sequentially, and intervals can include setup, pauses
and buffered output. Compare against uninstrumented controls.
