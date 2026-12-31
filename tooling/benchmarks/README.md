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
The observer also records the 64-bit commpage word via libsyscall when
available. Compare it with the optional sysctls. BF16 and I8MM have no
dedicated bits in the k27 word. The `system_faults` and
`system_zero_fill_pages` columns come from HOST_VM_INFO64. Their deltas
include background work and can reflect cached statistics. Do not use
them as the child's zero-fill count.

The header includes the effective `machdep.piano_oryon_prime_pull` value.
The `prime_stats` column flattens the [0153 counters](../../patches/k27/README.md#oryon-prime-spill-experiment)
into one cell per marker. Older kernels report `NA`. Stats 0 reports just
the boot settings. The `gb71-windows.py` summary gives system time as a
percentage of the child's total CPU time for each interval. Never divide a
marker delta by an upload's per-iteration runtime.

The `vmfault_census` column gives the [0157 control](../../patches/k27/README.md#vm-fault-census)
at each marker. When enabled, `vmfault_stats` holds the system-wide per-CPU
rows in one cell. The observer skips that query when counting is off and
reports `NA` for unavailable fields.

Use `python3 gb71-upload.py RESULT` on a saved JSON document or multipart
body. Compare the reported runtime with the mean of the samples and retain
the warmup separately. The iteration total sums the warmup and samples,
excluding setup and gaps. It can differ from the observer interval even
on a matched run. Missing timing fields stay blank.

Counters are sampled sequentially, and intervals can include setup, pauses
and buffered output. Compare against uninstrumented controls.

## Oryon latency probe

Build in this directory on an arm64 Mac. The executable needs no privileges or
input files. Allow about 272 MiB for the largest ring and its shuffle array.
The Python tests build optimized and ASan/UBSan variants and run full sweeps.

```sh
clang -arch arm64 -O3 -Wall -Wextra -Werror oryon_tlb_lat_probe.c -o tlb
./tlb --self-test
./tlb
./tlb --json > latency.json
./tlb --copy-sweep --json > copy.json
./tlb --density-sweep --json > density.json
python3 test-oryon-tlb-lat-probe.py -v
```

`--self-test` checks single-cycle rings, unaligned large clears, DCZID decoding
and CPU labels. `--json` writes one array of records, also with `--self-test`.
Exit 1 indicates a failed check or runtime error and 2 a usage error. An
unavailable instruction or rejected superpage request has its own status.
Compare repeated optimized runs with similar temperature, workload and clocks.
Sanitizers affect timing, fault counts and libc calls.

- **chase** uses one shuffled cycle, a warm lap, then whole timed laps.
  `line` covers every 64-byte slot. `sparse` visits one line per 4096-byte
  region, rotating offsets to reduce set conflicts. `packed` replays that
  permutation with one node per reported cache line. `span_kib` names the
  original sweep point, while `nodes * stride` gives the actual allocation.
  `pages` uses the local VM page size. Compare sparse minus packed to screen for
  translation pressure. Dense and sparse cover the same address span with
  very different data footprints. No subtraction isolates a stage-2 miss.
  `cycles_est` assumes one cycle per dependent ADD and uses the mean of
  adjacent 200,000-ADD samples. Check CPU endpoints and both MHz estimates.
- **density** is an optional matched chase. It first populates a single
  256 MiB mapping, then measures seven spans down to 4 MiB and back. Each
  point visits the same shuffled 65,536 nodes with the same low 12 address
  bits per node. One through 64 distinct 64-byte slots in each 4 KiB region
  keep the active line count fixed on Piano. Check the reported native page
  and line sizes before interpreting other machines. On a 128-byte line
  two slots may share a line. Each point warms one lap and times four.
  Compare both directions, CPU endpoints, fault deltas and estimated MHz.
  Allocation reuse reduces variation, but cache indexing, physical placement,
  prefetch and nested translation can still affect the curve.
- **touch** writes one byte per 4096 bytes. `span_gbs` counts address span
  in decimal GB/s. `ns_fault` divides elapsed time by the task fault delta
  and is -1 for zero or unavailable counts. `faults=-1` means unavailable.
  Compare fresh mappings with a second pass on prefaulted pages. Advice
  can succeed without immediate reclamation. **vm** includes advice status,
  separate timings and the combined map, first write and unmap rate.
  `superpage_2mb.kr` is the Mach result. A successful request alone cannot
  establish hardware leaf size.
- **system** reports the commpage capability word as two unsigned halves,
  cache and page sizes, Mach frequency, raw CNTFRQ and checked ZVA extent.
  A nonzero signal records a failed optional instruction probe and
  `zva_signal=-1` means skipped. **primitive** gives elapsed ns per iteration
  including loop cost. ZVA targets a hot block, the lock includes unlock,
  and SEVL supplies an event before WFE. Latency alone cannot identify a
  hypervisor exit. **library** reports verified decimal payload GB/s.
  `cntvct_ordered_5_4` times ISB, CNTVCT and the 0154 shift and add.
  It omits the sleep offset, epoch retry and trap. It is an arithmetic
  control only, even on a host with a different clock ratio.
- **primitive**, **library**, **copy**, **chase** and **density** include
  `wall_ns` for the complete timed loop. The calling thread's CPU time
  (`thread_ns`), CPU endpoints and task-wide fault delta bracket that
  interval. Unavailable counters report -1. Bracketing adds overhead
  outside the wall timer, so CPU time can slightly exceed wall time.
  A large wall excess suggests time off CPU. Keep those rows separate,
  along with faults and endpoint changes. Equal endpoints cannot rule
  out migration. Clock estimates are neighboring samples only.
- **copy** (separate `--copy-sweep` run) compares disjoint libc memcpy with
  four 32-byte vector loops that vary only LDP/LDNP and STP/STNP. On the
  decoded 27.3 arm64e caches disjoint memcpy uses LDNP at 4 KiB, switches
  from STP to STNP at 16 KiB and keeps LDNP. Compare the three points
  around 16 KiB, then hold the size and destination offset fixed to isolate
  each hint. The 64-byte destination skew changes low address bits while
  preserving line alignment on piano. Each trial reverses the previous
  order. Check endpoints, clocks, payload and both destination guards.
  `payload_gbs` counts one copy like **library**. `stream_gbs` counts the
  logical read plus write like STREAM Copy. Neither measures bus traffic
  or identifies a cache bypass. The large sizes include cold and warm
  effects, with one timed copy at 64 MiB. Repeat for a distribution.
- **ping** uses one pair and two padded mailboxes. Each name gives the
  poll and publish instructions in order. The last variant matches the
  v1.1 atomic primitives. `one_way_est_ns` halves a full round trip.
  `same_cluster_est` uses piano's 0–5 and 6–7 grouping only on a matching
  4 KiB 6+2 layout. Values 1 and 0 mean same and different clusters at
  distinct stable endpoints. Ignore -1 for placement analysis. Darwin
  can migrate either worker within the timed loop. Six trials per protocol
  run in rotating order with bounded extra attempts on piano. If there are
  no valid same-cluster trials, report placement as unresolved.

## Oryon burst placement, first writes and time traps

Build on Darwin arm64. Output is JSON Lines. No affinity, privileged counters,
sysctl writes or external program are required.

```sh
clang -arch arm64 -O3 -std=gnu11 -Wall -Wextra -Werror oryon_residency.c -o residency
./residency > host.jsonl
python3 test-oryon-residency.py -v
```

Use `./residency --piano` only when logical CPUs 0–5 are d0 and 6–7 are d1.
Otherwise leave labels off. Unknown CPUs retain their raw IDs, with -1 on
query failure. Repeat optimized runs under matched load and temperature.

* Each group creates fresh pthreads. Compare plain (NULL attributes) with
  explicit default QoS. Check the worker's reported `qos` against `default_qos`.
  This samples the class at the end and cannot detect all priority overrides.
  Three-worker groups test contention. In alternate triples the first two
  workers have half the work. Check actual overlap before inferring a spill.
* A burst records TID and `runs` as [block index, CPU, ns since group launch].
  The first CPU query occurs at worker entry, after pthread startup. The probe
  samples each 65,536 dependent adds and at completion. It reads Mach time
  only on the first observation, changes and completion. Each block counts
  toward its starting CPU's cluster. `first_d1_ns` measures from the first
  sample to the first Prime observation, or -1 if absent. `crossings` counts
  observed d0/d1 changes between adjacent known samples. Short migrations
  can be missed. Descheduling enters elapsed time. Use a switch trace for
  precise on-CPU residency or placement of an actual benchmark thread.
* Add `--trace-parent` in a separate diagnostic run to record the parent TID,
  group start in Mach ticks and [CPU, elapsed ns] samples immediately before
  each create and the first join. Correlate with scheduler events by TID.
  Sampling adds work and a join call may return without blocking. These
  samples cannot establish the idle state of another CPU.
* Group counters include creation and joins. Touch rows compare first writes
  and resident rewrites on separate 16 MiB mappings for strides of one and
  four native pages. Compare faults per write and ns per write. Task event
  deltas include observer overhead and use -1 for invalid or saturated counts.
* Clock rows use the same indirect-call loop for a control, absolute time,
  the Darwin arm64 trap -3 and continuous time. `explicit_svc3` counts only
  timed direct calls. Each loop also warms its function once. The library
  may issue traps internally. In k27 the time handlers return before generic
  Mach syscall accounting, so `mach_calls` cannot measure their frequency.
  Compare CPU endpoints, switches and control overhead before timing claims.

## Frame timeline: `piano-bench`

`PianoA830` and `NativeGopDisplay` each keep a ring of timed events (`package/include/PianoFrameTrace.h`). Both are off until root
asks for them; while off, a trace point is one relaxed load and a branch. Origin and licences: `FRAME-TRACE.UPSTREAM`.

- `piano-bench trace capture [s=10] [prefix]` (root): turns both rings on, waits, reads them and prints JSON. With a prefix it also
  writes `PREFIX.gpu.bin` and `PREFIX.disp.bin`, which `trace analyze` reads on any machine. `trace on|off|dump` do the parts.
  - `submit_to_program_ms` and, inside it, `hold_ms`: from `swap_submit` to the end of the last display hold taken before it. A swap that
    waits for no hold is not in `hold_ms`; `held_swaps` counts the others.
  - `gpu_render_ms`: from the submission to the observed retirement of the fence the display waited for. When that fence retired alone,
    `gpu_prior_overlap_ms` is the part spent behind the job before it and `gpu_final_tail_ms` the rest.
  - `fence_wait_ms`, `fence_to_flip_ms`, `flip_latch_ms`, `dpu_latch_us`, `program_to_shown_ms`, `submit_to_shown_ms`.
  - `shown_frames` and `frame_ms` count new frames only. Every change of the pointer, with a frame or without, is in `pointer_updates`
    and `pointer_ms`.
  Each distribution has its own sample count `n`, and percentiles do not add. The rings hold the panel only.
- `piano-bench frames [s=10]`: the new frames and pointer updates counted by the driver itself (`frames-shown` and `pointer-updates` of
  each `NativeGopDisplay`), one line for the panel and one, starting with `external`, for the display on the USB-C port.
- `piano-bench touchlat [samples=50] [settle_ms=150] [x y dx [pen|hover]]` (root): from the injected move to the
  first presentation after it, for a finger, the pen on the glass (`pen`) or above it (`hover`). A pointer that was only flushed counts
  from the next vsync.
- `piano-bench faults` (under 15 s, no root): what new memory, a system call and a process start cost, the same rows on the tablet and on a
  Mac; the middle of five rounds with the lowest and highest. Every round of the first row maps fresh memory. A loop in perl does not:
  malloc keeps large blocks, and on a Mac 18 of 20 rounds touched old pages (0.33 us a page; 1.2 us with `MallocLargeCache=0`). The
  counts are the machine's, the lowest of three rounds: run it at rest.
- `piano-bench cpu|freq|wakeup|stream|storage|telemetry|modes`: as `piano-bench` without arguments lists them. On Ubuntu:
  `gcc -O2 -pthread piano-bench.c -o piano-bench`, with `drmframes` in place of the live trace.

`piano-metal-bench` (`metal/`) times submissions, encoding, passes, memory and pipelines through the public Metal API. `piano-mem-bw`,
`piano-gpu-microbench`, `piano-pixel-regression`, `piano-mouse-drag`, `piano-window-drag` and `piano-safari-drag` are
Snapdragon-Hackintosh's tools, unchanged (`snapdragon-hackintosh/ORIGIN.toml`); `frame-pacing.html`, `receive.py` and `report.py` beside
them measure a browser. Test: `clang -std=c11 -Wall -Wextra -Werror tests/test_bench_host.c -o /tmp/t && /tmp/t`.
