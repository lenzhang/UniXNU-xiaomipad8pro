# PR #20 out-of-process A/B: Turnip with and without Mesa 0024, 0025, 0026

[build-turnip-ab.sh](build-turnip-ab.sh) builds the same Turnip driver twice from the nam2-r4a standalone
recipe (pinned Droid-VM Mesa `cecc0e96`, the 23 VM patches, the 22-patch Piano series `0001-0019`, `0021`,
`0022`, `0090`; no seed staging), so that the PR's tablet gate can swap only the driver:

| arm | patch list | script the build runs |
|---|---|---|
| A (control) | the recipe unchanged | byte-identical copy of the recipe's `scripts/build-turnip-r4a.sh` |
| B | + `0024`, `0025`, `0026` from `tooling/metal/turnip-a830/mesa`, after `0090`, in that order | the same copy with its patch list extended (header comment, patch glob, count guards 22->25 and 45->48) |

Every patch is applied by the recipe's own `LC_ALL=C /usr/bin/patch -f -s -F 0 -V never -r /dev/null -p1`.
A hunk that does not apply at fuzz 0 fails that patch (exit 1, the count of failed hunks is printed even with
`-s`) and the build stops before meson runs: nothing is hand-merged. `replay` repeats the three PR patches
verbosely on a copy of A's Mesa tree (`PATCH_VERBOSE=1`, one result line per hunk) and diffs that tree
against B's.

## Build and record

```sh
export TURNIP_AB_RECIPE=<nam2-r4a checkout>            # PINS, inputs/, scripts/, and a git object store with the Mesa pin
export NAM2_MESON_BIN=<bin dir with meson 1.12.1, mako 1.4.3, PyYAML 6.0.3, packaging 26.3>
tooling/metal/turnip-a830/ab-pr20/build-turnip-ab.sh stage   # copies the script and inputs to $TURNIP_AB_OUT/recipe
tooling/metal/turnip-a830/ab-pr20/build-turnip-ab.sh build A  # -> out/A-control/libvulkan_freedreno.dylib
tooling/metal/turnip-a830/ab-pr20/build-turnip-ab.sh build B  # -> out/B-pr20/libvulkan_freedreno.dylib
tooling/metal/turnip-a830/ab-pr20/build-turnip-ab.sh replay   # per-hunk log of 0024-0026, replay tree == B tree
tooling/metal/turnip-a830/ab-pr20/build-turnip-ab.sh inspect  # SHA256SUMS per arm, FACTS.txt: arch, signature, CDHash, size, otool -L
tooling/metal/turnip-a830/ab-pr20/build-turnip-ab.sh clean    # Mesa trees and meson directories; dylibs, stamps, logs stay
```

`TURNIP_AB_OUT` moves the build root (default `out/turnip-pr20-ab`: recipe copy, Mesa and meson work
directories, logs) and `TURNIP_AB_ARMS` the two arm directories (default `out`). The source checkout is only read:
the recipe's `git fetch` of the pin is not used because `stage` gives the copy an object store that borrows
the source's (`objects/info/alternates`, shallow boundary copied). `build` hands the recipe the environment
its own `build-nam2.sh` does (`SDKROOT`, deployment target 14.0, a local `TMPDIR`); cross file and meson
options are the recipe's. The dylib name, the weak self-binding fix and the ad hoc signature are the recipe's.

## Results of the 2026-12-08 build (branch `claude/build-turnip-pr20-ab`, PR head `1dd4539a5`)

| arm | sha256 | CDHash | bytes | equals a recipe pin? |
|---|---|---|---|---|
| A-control | `4bfd3ee20fa3722fbb4aa4f429f8038759fbfad3c2d3d23cd1d6643d0d376c8a` | `40db4ca16a3dabd6b509c5013d3e964ce987b07c` | 17,731,312 | yes: `inputs/turnip/R4A.sha256` |
| B-pr20 | `d56fdc0473767f6d19c971521e88d9021a7dc56b6d189314a26153642af6bac5` | `f37f1165b00adc04d285d604e5bb94a2ec5cd87a` | 17,735,472 | no (new); `QUALIFIED.sha256` `267bba7a...` is the R3 digest, matched by neither |

- A reproduces the R4a-qualified driver byte for byte: same source stamp `b26818bf...` as the recipe's own
  R4a build, so the control is exactly what the R4a kit ships. B's stamp is `8ab07f55...`; B is 4,160 bytes larger.
- Both: `Mach-O 64-bit dynamically linked shared library arm64e` (thin), `LC_BUILD_VERSION platform MACOS
  minos 14.0 sdk 27.2`, `Signature=adhoc`, `codesign --verify --strict` valid on disk and satisfies its
  Designated Requirement; 5,620 weak flat-namespace imports bound to the image itself before signing.
- `otool -L` is identical for both: `@rpath/libvulkan_freedreno.dylib`, `/usr/lib/libSystem.B.dylib`,
  `/usr/lib/libz.1.dylib`, `/usr/lib/libc++.1.dylib`, `/usr/lib/libobjc.A.dylib`, IOKit, CoreGraphics,
  QuartzCore, Metal, CoreFoundation.
- Patch log: 48 `Applying` lines per build, no failure output. B's last three: `0024` (8 hunks:
  `tu_autotune.cc` 5, `tu_cmd_buffer.cc` 2, `tu_cmd_buffer.h` 1), `0025` (11: `tu_knl_darwin.cc` 6,
  `vk_sync_timeline.c` 3, `vk_sync_timeline.h` 2), `0026` (15: `tu_knl_darwin.cc`). Every hunk reports
  `succeeded at` its header line, no `(offset N lines)` note, fuzz 0; the verbose replay tree is identical to
  B's tree (the `diff` lines about `bin/ci` and `docs/ci` are the Mesa tree's own symlink loops, in both copies).
- Host tests on the branch: `python3 scripts/ci/self-tests.py --only tooling/metal` = 6 passed, 0 failed,
  14 skipped (`test-metal-host.py`, `test-turnip-abi-contracts.py`, `test-ws-ledger.py`, the nam-ssbo-range
  shadercache, glcoreir and callerimage suites).

## Tablet recipe (out of process, installed NAM, gmi injector)

Six lines for the lead; `$kit` is the staged gmi-kit directory holding `libgminject.dylib`, `$ab` this
checkout's `out` (the directory holding `A-control` and `B-pr20`). As the logged-in user on the tablet, from a writable directory:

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
  without the reserve growing) and `A.png` against `B.png` (the 0024 GMEM autotune visual check).

## Diagnostic variants for the part-8 fault FAR `0x8dd00000000`

`variants/*.patch` are one-hunk-per-file patches that `stage` copies to `inputs/turnip-var/` and the builder
applies after `0090` (A's 45 recipe patches + 1; the derived script differs from A's in the header comment, the
patch list and the count guards 22->23, 45->46). `build D` and `build E` write `out/D-ibsize` and `out/E-indexzero`;
`vdiff` writes the A-tree-against-variant-tree diff to `out/turnip-pr20-ab/variant-diffs.txt`.

| variant | edit (one each, nothing else) | effect |
|---|---|---|
| D-ibsize | `MAX_IB_DWORDS 0x0fffff` -> `0x01ffff` in `tu_device_generated_commands.cc` | `sequences_per_ib` for a 462-dword stride: 2269 -> 283 |
| E-indexzero | `TU_DGC_PATCHPOINT_INDEX_VULKAN` and `_INDEX_DX` arms of `dgc/preprocess.comp` write size 0 when `cmd.address == 0` | mirrors the VBO arm; the SPIR-V header `preprocess.spv.h` changes (D's and A's are byte-identical) |

Built 2026-12-08 on `claude/build-turnip-8dd-diag`: `build A` still hashes `4bfd3ee2...` (the R4a pin); both
variants have the same size as A (17,731,312 bytes), the same `otool -L`, `Signature=adhoc`, `codesign --verify --strict` valid.
