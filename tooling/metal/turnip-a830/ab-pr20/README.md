# PR #20 out-of-process A/B on claude/next: Turnip with and without Mesa 0025, 0026, 0027

[build-turnip-ab.sh](build-turnip-ab.sh) builds the same Turnip driver twice from the nam2-r4a standalone
recipe (pinned Droid-VM Mesa `cecc0e96`, 23 VM patches; no seed staging). The control is advanced to the
`claude/next` source and ABI before the PR is added, so the tablet gate swaps only the PR behavior:

| arm | patch list | script the build runs |
|---|---|---|
| A (control) | the recipe's 22 Piano patches (`0001-0019`, `0021`, `0022`, `0090`) + next `0023`, `0024`: 47 patches total | derived `build-turnip-control.sh` |
| B | A + `0025`, `0026`, `0027` from `tooling/metal/turnip-a830/mesa`: 50 patches total | derived `build-turnip-pr20.sh` |
| D / E (diagnostic only) | A + exactly one patch from `variants/`: 48 patches total | derived `build-turnip-var-D-ibsize.sh` / `build-turnip-var-E-indexzero.sh` |

`stage` replaces the standalone recipe's old ABI v2 wrapper with the in-tree native ABI header (v5 since the Maps line) and the same
compatibility wrapper as the real builder. D and E are never built by `build A`, `build B`, or any default target.

Every patch is applied by the recipe's own `LC_ALL=C /usr/bin/patch -f -s -F 0 -V never -r /dev/null -p1`.
A hunk that does not apply at fuzz 0 fails that patch (exit 1, the count of failed hunks is printed even with
`-s`) and the build stops before meson runs: nothing is hand-merged. `replay` repeats only 0025-0027 verbosely
on a copy of A's Mesa tree (`PATCH_VERBOSE=1`, one result line per hunk) and diffs that tree against B's.

## Build and record

```sh
export TURNIP_AB_RECIPE=<nam2-r4a checkout>            # PINS, inputs/, scripts/, and a git object store with the Mesa pin
export NAM2_MESON_BIN=<bin dir with meson 1.12.1, mako 1.4.3, PyYAML 6.0.3, packaging 26.3>
tooling/metal/turnip-a830/ab-pr20/build-turnip-ab.sh stage   # copies the recipe, derives A/B/D/E, stages the in-tree ABI
tooling/metal/turnip-a830/ab-pr20/build-turnip-ab.sh build A  # -> out/A-control/libvulkan_freedreno.dylib
tooling/metal/turnip-a830/ab-pr20/build-turnip-ab.sh build B  # -> out/B-pr20/libvulkan_freedreno.dylib
tooling/metal/turnip-a830/ab-pr20/build-turnip-ab.sh replay   # per-hunk log of 0025-0027, replay tree == B tree
tooling/metal/turnip-a830/ab-pr20/build-turnip-ab.sh inspect  # SHA256SUMS per arm, FACTS.txt: arch, signature, CDHash, size, otool -L
tooling/metal/turnip-a830/ab-pr20/build-turnip-ab.sh clean    # Mesa trees and meson directories; dylibs, stamps, logs stay
```

`TURNIP_AB_OUT` moves the build root (default `out/turnip-pr20-ab`: recipe copy, Mesa and meson work
directories, logs) and `TURNIP_AB_ARMS` the arm directories (default `out`). The source checkout is only read:
the recipe's `git fetch` of the pin is not used because `stage` gives the copy an object store that borrows
the source's (`objects/info/alternates`, shallow boundary copied). `build` hands the recipe the environment
its own `build-nam2.sh` does (`SDKROOT`, deployment target 14.0, a local `TMPDIR`); cross file and meson
options are the recipe's. The dylib name, the weak self-binding fix and the ad hoc signature are the recipe's.
The 2026-12-08 R4a/PR hashes in the original branches predate this next/ABI-v3 reconciliation and are not the
hashes of these arms; use `inspect` to record the new outputs.

## Pad1 tablet recipe (out of process, installed next NAM, gmi injector)

Six lines for the GPU-lane lead; `$kit` is the staged gmi-kit directory holding `libgminject.dylib`, `$ab` this
checkout's `out` (the directory holding `A-control` and `B-pr20`). The installed NAM and kext must be the
`claude/next` ABI-v3 line used by A. As the logged-in user on pad1, from a writable directory:

```sh
cd /Applications/GravityMark_1.89.app/Contents/MacOS && run=$(mktemp -d) && mkdir "$run"/{gmi-A,gmi-B,cache-A,cache-B} && ws=$(pgrep -x WindowServer) && ( log stream --style compact --predicate 'eventMessage CONTAINS "NativeAdreno BO report"' >"$run/bo-report.log" & )
export GMI_NAM=/Library/GPUBundles/NativeAdrenoMetal.bundle/Contents/MacOS/NativeAdrenoMetal GMI_FRAMES='' GMI_STAGING_MB=4 TU_DARWIN_SERVICE=AGXAccelerator TU_DARWIN_BO_REPORT=1 NMB_LOG_STDERR=1 CA_DISABLE_FRAMEBUFFER_COMPRESSION=1 NATIVE_METAL_WARNINGS=1 DYLD_INSERT_LIBRARIES=$kit/libgminject.dylib
args=(-temporal 1 -fps 1 -info 1 -benchmark 1 -close 1 -asteroids 50000)
GMI_TURNIP=$ab/A-control/libvulkan_freedreno.dylib GMI_DIR="$run/gmi-A" GMI_NAM_CACHE="$run/cache-A/" ./GravityMark "${args[@]}" -image "$run/A.png" -times "$run/A-times.txt" >"$run/A.log" 2>&1
GMI_TURNIP=$ab/B-pr20/libvulkan_freedreno.dylib GMI_DIR="$run/gmi-B" GMI_NAM_CACHE="$run/cache-B/" ./GravityMark "${args[@]}" -image "$run/B.png" -times "$run/B-times.txt" >"$run/B.log" 2>&1
for a in A B; do grep -hF "own NAM $GMI_NAM (Turnip " "$run/gmi-$a"/gmi-*.log | grep NativeBridgeMetalDevice; grep -aE 'Score:|FPS:' "$run/$a.log"; done; [[ $(pgrep -x WindowServer) == "$ws" ]] && ! grep -aE 'VK_ERROR_DEVICE_LOST|GPU context is lost|GPU recovery' "$run"/*.log
```

- `TU_DARWIN_BO_REPORT=1` is read by Turnip (`getenv`, once, at the first report) inside the injected
  GravityMark process, so it belongs on the launch line as above, not in a later shell; the report is one
  `NativeAdreno BO report: cs ... | cache lookups ... flushes N aged N reclaims N/N | retiring N` unified-log
  line every 10 s, captured by the `log stream` of line 1 (stop it with `killall log`; or use
  `log show --last 20m --predicate ...` afterwards).
- The `own NAM ... (Turnip ...` line must show the installed NAM path and the arm's dylib path; without it the
  process did not open the injected driver and the arm's numbers do not count.
- Per-arm cold shader caches as the kit does; give each arm one untimed warm-up run first, then run A, B, A
  again for the thermal baseline. Compare FPS, `bo-report.log` (B should show the aged/reclaimed counts move
  without the reserve growing) and `A.png` against `B.png` (the 0025 GMEM autotune visual check). Add a 120 Hz
  soak and a WAIT_ANY fence-watcher teardown check before closing the tablet gate.

## Diagnostic variants for the part-8 fault FAR `0x8dd00000000`

`variants/*.patch` are one-hunk-per-file patches that `stage` copies to `inputs/turnip-var/` and the builder
applies after next 0023/0024 (A's 47 patches + 1). Build them only with the explicit commands below; neither
variant is a candidate default driver:

```sh
tooling/metal/turnip-a830/ab-pr20/build-turnip-ab.sh build D
tooling/metal/turnip-a830/ab-pr20/build-turnip-ab.sh build E
tooling/metal/turnip-a830/ab-pr20/build-turnip-ab.sh vdiff
```

| variant | edit (one each, nothing else) | effect |
|---|---|---|
| D-ibsize | `MAX_IB_DWORDS 0x0fffff` -> `0x01ffff` in `tu_device_generated_commands.cc` | `sequences_per_ib` for a 462-dword stride: 2269 -> 283 |
| E-indexzero | `TU_DGC_PATCHPOINT_INDEX_VULKAN` and `_INDEX_DX` arms of `dgc/preprocess.comp` write size 0 when `cmd.address == 0` | mirrors the VBO arm; the SPIR-V header `preprocess.spv.h` changes (D's and A's are byte-identical) |

`build D` and `build E` write `out/D-ibsize` and `out/E-indexzero`; `vdiff` writes the A-tree-against-variant-tree
diff to `out/turnip-pr20-ab/variant-diffs.txt`.
