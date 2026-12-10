# prod-bench kit

Two files, run on the tablet's macOS (host-checkable with `--check` / `--self-test`):

- `oryon_isa_stream_bench.c`: standalone arm64 C11 binary. Reads every `hw.optional.*` sysctl (ADVERTISED), runs a
  known-answer kernel per optional ISA family behind a SIGILL guard (TESTED_EL0; `--probe-el0` also tries the
  unadvertised ones), then measures SIMD/crypto Gop/s, LSE core-pair latency and STREAM Copy/Scale/Add/Triad
  (single thread and all `--threads`). `--json [FILE]`, `--quick`, `--self-test`; header comment has the full list.
  Build: `clang -arch arm64 -O3 -o oryon_isa_stream_bench oryon_isa_stream_bench.c`.
- `qualify-pad2-3d-and-creator-bench.sh`: `--check`, `--self-test`, `--run`. `--run` SIGSTOPs VS Code, the aerial
  wallpaper extension and Spotlight (continued on EXIT, `--restore FILE` after a kill), samples
  `machdep.piano_cpufreq_state` and `machdep.piano_gpu_state` every 2 s, runs the C tool, Blender headless Cycles (CPU and
  Metal GPU, embedded procedural scene, PNG integrity check) and GravityMark (flags taken from the words found in its
  binary), then writes `results.json` and `SUMMARY.txt` (per-phase GPU/CPU MHz and residency, FPS, 1 % low).

Facts a reader should not assume:

- It changes no power, thermal or policy setting. It records `pmset -g custom` before and after and fails on drift.
- GPU faults are detected as any change of the `machdep.piano_gpu_recovery` text across a phase.
- 1 % low and frame times exist only if GravityMark prints FPS or frame-time lines to stdout; otherwise the summary
  says so and the GPU telemetry is the only evidence.
- The LSE core-pair "cluster" label is inferred from measured clocks: macOS cannot pin or name a core.
- `--self-test` never launches an app bundle; Blender and GravityMark are replaced by stubs, so the Blender script
  is only parse-checked until it has run once on the tablet.
