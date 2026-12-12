# Native kext SDK

Prepare once on a Mac with a configured XNU 12377 tree. Point `--tree` or
`PIANO_K27_TREE` at the checkout that produced the native compiler recipes.
Keep the SDK private. It contains local XNU and Apple header material. The
repository carries only the tooling and a [path inventory](k27-kext-inputs.txt).
Do not publish the directory or its archive with the release assets.

```sh
python3 tooling/k27/prepare-kext-sdk.py --tree "$PIANO_K27_TREE" \
    --archive out/k27-kext-sdk.tar.zst
unset PIANO_K27_TREE
python3 tooling/k27/prepare-kext-sdk.py --verify
bash tooling/k27/build-native-null-ethernet.sh
```

The archive is optional and requires `zstd`. A second preparation with the same
inputs reuses the verified directory. For changed inputs, choose a fresh
`--out` or `PIANO_K27_SDK`. Use a git-ignored directory such as `out/` or a
private location outside a checkout. Keep the printed archive SHA-256 with
your trusted build record. Check it before unpacking into a clean directory.

```sh
mkdir -p out
zstd -dc /path/to/k27-kext-sdk.tar.zst | tar -xf - -C out
python3 tooling/k27/prepare-kext-sdk.py --verify
(cd out/k27-kext-sdk && shasum -a 256 -c SHA256SUMS)
```

The wrappers look for `PIANO_K27_SDK`, then `out/k27-kext-sdk` in this
checkout and then beside the common Git directory. An explicitly selected
missing or damaged SDK reports an error. Without a bundle, existing
`K27_RECIPE_DIR` and verified header inputs still work, followed by the
legacy `PIANO_K27_TREE` fallback. For direct Python compiler calls,
`--recipe-dir` always selects raw recipes. A direct `K27_RECIPE_DIR` also
takes precedence over automatic discovery so kernel platform builds use
their own freshly generated recipes.

## Building and linking

Use Apple Clang and the normal driver inputs, including the two Sm8750Platform
headers under `UNIXNU_RESEARCH`, the board DTB and pinned firmware.
See [CI inputs](../../docs/ci.md). The SDK replaces the kext compile tree.
Each KC still needs its matched linked kernel and Apple collection. For
the mac17j line, provide the vma2 reference for framebuffer ABI generation.
Use the pins and xHCI ABI fixture for the selected collection.

```sh
export K27_KERNEL=/path/to/linked-kernel.macho
export KC_BASE=/path/to/decoded-mac17j.bin
export IOMFB_ABI_REFERENCE_KC=/path/to/kc27.bin
# For alternate inputs also set K273_PINS and PIANO_XHCI_ABI.
PIANO_K27_TREE=/nonexistent KC_LINE=k273 KC_COMPACT_LINKEDIT=1 \
  PIANO_KC_ONLY=1 bash tooling/k27/build-native-image.sh
```

For the two CI lines, `tooling/ci/build-kexts.sh` accepts prelinked
`K27_REFERENCE_KERNEL` with `K27_REFERENCE_KERNEL_SHA256` and `K273_KERNEL`,
plus `K27_KC` and `K273_KC`. Omitting a kernel runs its existing build step.
The default A2 xHCI fixture applies to the mac17j pass.

## Measured inputs

Clang dependency files from 33 wrappers cover 245 C and C++ compilations.
The xHCI wrapper also assembles its generated thunks. The SDK holds 811
headers, one sanitizer ignorelist and two relocated recipes. Preparation
replaces the old build-host prefix of XNU sanitizer source patterns with
a wildcard and preserves the path below `xnu/`. The SDK preserves
the following search order. Each entry under `EXPORT_HDRS` is a separate
`-I` directory.

| Recipe | Working directory and first includes | `obj/EXPORT_HDRS` order |
| --- | --- | --- |
| `bsd_init.o.json` | `.` in `bsd/DEVELOPMENT`, `xnu/bsd` | bsd, osfmk, libkern, iokit, pexpert, san |
| `IOPlatformExpert.cpo.json` | `.` in `iokit/DEVELOPMENT`, `xnu/iokit` | iokit, osfmk, bsd, libkern, pexpert, san |

Both then use `xnu/EXTERNAL_HEADERS` and `headers/fakeroot/usr/local/include`.
Each recipe forces its own `meta_features.h`. Availability comes from
`Availability.h`, `AvailabilityInternal.h` and
`AvailabilityProhibitedInternal.h`. The BSD KPI headers used are
`net/kpi_interface.h`, `net/kpi_interfacefilter.h`, `sys/kpi_mbuf.h`,
`sys/kpi_socket.h` and `sys/kpi_socketfilter.h`. The inventory distinguishes
source and exported copies. Clang provides its built-in headers.

Wrappers add `inc-hid`, `inc-net-piano`, `inc-gfx` and `storage-abi/include`
as needed. Graphics for PianoA830 and NativeSoftGpu come from the bundled
graphics subset. The storage wrappers' legacy private osfmk search path
contributed no extra files. No direct KDK include, libsa or security export
was read. The inventory records logical names and preparation dereferences
the selected files so no SDK symlink points back to the source machine.

The compiler preserves the recipes' arm64e iOS target, kernel flags, C++
`-fapple-kext`, sanitizer flags and `-mlinker-version`. It strips debug,
dependency and warning arguments as in the original wrapper. There is no
tree linker, library, KPI export list or binary in the bundle.
`check-kext-imports.py` reads kernel section symbols. NativeUfs and
PianoTouch probe `_piano_cpuidle_latency_hold`. GOP and DPU probe IOSurface,
GOP generates framebuffer declarations, PianoAudio checks IOAudio2Family
and PianoXhciHost checks the target ABI. The repo KC linker resolves
imports against the kernel, kept libraries and preceding native objects.

## Refreshing the inventory

When a driver adds includes, run the legacy wrappers in a checkout with no
local or shared SDK and no raw recipe override. Supply the same kernel,
KC, ABI and driver inputs as for the build. Use a fresh dependency directory
to avoid stale entries.

```sh
set -e
export K27_KEXT_DEPS="$PWD/out/kext-deps-$(date +%s)"
export PIANO_STOP_AFTER=kexts
for wrapper in tooling/k27/build-native-*.sh; do
    [ "$wrapper" = tooling/k27/build-native-image.sh ] || bash "$wrapper"
done
python3 tooling/k27/prepare-kext-sdk.py --list-deps "$K27_KEXT_DEPS" > out/kext-inputs.txt
diff -u tooling/k27/k27-kext-inputs.txt out/kext-inputs.txt
```

Review the paths before updating the inventory. Reprepare and verify the
bundle, compare the native objects and run the KC checks on each supported
input set. Run the isolated tests with
`python3 tooling/k27/tests/test-prepare-kext-sdk.py`.
