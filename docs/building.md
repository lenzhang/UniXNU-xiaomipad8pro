# Building the macOS 27.3 line

The local image build targets macOS 27.3 (`26C5035r`) using the `mac17j` kernel collection base. Run the commands from the
repository root on an Apple silicon Mac in a native arm64 shell. The build produces local files under `out/`. For the full
input recovery procedure and installation prerequisites, see the [27.3 line](k273-line.md) and the [computer procedure](BUILD.en.md). An x86_64 Linux computer can do the compiling: [linux-build](linux-build.md).

## Host tools and inputs

- Run `bash tooling/repro/check-host.sh`. It checks the host, Xcode SDKs, tools and local input gaps. Use the full Xcode 27
  toolchain with the macOS and iPhoneOS SDKs. Check the `ld-classic` entry for the kernel linker. [Host preflight](../tooling/repro/check-host.sh)
- Put Python **3.11 or newer** on `PATH`. The preflight lists Homebrew's `llvm`, `gnu-sed`,
  `mtools`, `dtc` and `zstd`, and the `ipsw` utility for AEA key lookup.
  [Prebuilt enhancements](directmetal-directinfer.md) · [Host preflight](../tooling/repro/check-host.sh)
- Run `python3 scripts/fetch-pins.py` with `UNIXNU_RESEARCH` set to the pinned checkout parent.
  Supply verified KDK and kext headers and ld-classic for the standalone kernel build. The build stages pinned XNU
  sources and patches under `K27_BUILD_ROOT`. [Lockfile](../unixnu.lock) · [Standalone inputs](ci.md#phase-3-standalone-kernel-build)
- The IPSW fetcher verifies Apple inputs against `tooling/repro/pins.json`. The SystemOS and root steps assemble the local
  root image and verify its contents. The base trust bundle and Data seed are local inputs. The install guide records
  input gaps and their prerequisites. [IPSW fetcher](../tooling/repro/fetch-ipsw.py) · [Install guide](../skills/install-piano-macos/SKILL.md)

## Build and verify

```sh
bash tooling/repro/fetch-and-build.sh --dry-run
bash tooling/repro/fetch-and-build.sh
bash tooling/repro/fetch-and-build.sh --check
```

The wrapper runs `host`, `inputs`, `systemos`, `root`, `kernel`, `fd` and `image` in order. Pass step names to run only those
steps. `--check` verifies existing outputs offline. The SystemOS step needs `sudo` in a terminal.
[Build wrapper](../tooling/repro/fetch-and-build.sh)

With the root, seed, trust cache and IPSW-derived inputs in place, the main build steps are:

1. Run `bash tooling/repro/fetch-and-build.sh kernel` to obtain vma2 and build both kernels, or run
   `bash tooling/k273/prepare-k27-tree.sh` with a verified reference kernel. It builds patched XNU in the 27.3 build directory
   and relinks the native kernel at the segment addresses of the 27.3 base. Set `K273_KERNEL` to the kernel path it prints if you need to
   select that kernel explicitly. [Kernel preparation](../tooling/k273/prepare-k27-tree.sh)
2. Run `bash tooling/firmware/build-fd.sh` to build the bundled UEFI FD from the pinned firmware sources.
   [FD builder](../tooling/firmware/build-fd.sh)
3. Run `bash tooling/k273/build-k273-image.sh`. It selects the 27.3 compile recipes, kernel, collection base and ADT identity, then drives
   the native kext, kernel collection, ADT and RAM image recipes. On the reference disk layout, set
   `K273_ROOT_PART=linux_rootfs`. The builder's default is `linux_data` for the initial second-unit layout. Data is volatile
   unless persistence is explicitly selected. [27.3 image builder](../tooling/k273/build-k273-image.sh) · [Root layouts](k273-line.md#4-ram-images-and-the-historical-first-boots)
4. Run `python3 tooling/bootimg/verify-ram-images.py out/ram/build-A-bundled.json`. The verifier reads the images beside
   the build record and uses `mtools` to inspect the payload FAT. It compares the Android boot v2 header fields with the
   reference, recomputes the image ID, checks the FD and boot DTB, and verifies the recorded payload hashes and the macOS
   boot arguments, store settings and addon consistency. Use `--reference`, `--fd` and `--dtb` to select the matching
   inputs for an archived build. For signed images, supply `--avbtool` and `--pubkey` to verify the AVB signature. Success
   is exit 0 and `PASS: 0 failure(s)`. Keep the default **250,000,000-byte** image cap used by both builder and verifier.
   [RAM image verifier](../tooling/bootimg/verify-ram-images.py)

For another 27.3 build, set `K273_PINS` to its pins document and `K273_INPUTS` to a separate directory. The directory holds
the IPSW members under their build number, the decoded KC at `kc/kc273-mac17j.bin`, and the matching root under `root/`.
`tooling/k273/ipsw-members.py fetch --archive VERIFIED.ipsw --out DIR` stages members from a local IPSW after its whole-file
SHA-256 has been checked. The xHCI build finds the ABI data of the collection by its SHA-256
([ABI data](../data/usb-xhci/README.md)).
Set `PIANO_KC_ONLY=1` to build the collection before the matching root and Data seed are ready, and `PIANO_KC_OUT` to place the
collection and its link records on a separate volume.
The RC (26C60) pins are in `tooling/repro/pins-26c60.json`, those of macOS 27.3.1 (26C91) in `tooling/repro/pins-26c91.json`.
`python3 tooling/repro/pin-pieces.py tooling/repro/pins-BUILD.json IPSW` adds the digests of the 32 MiB pieces of a build's large
archives, from the IPSW on this computer. With them the installer fetches only the wrong pieces of an archive again; without them it
fetches the whole archive again.
Images built with these pins target the windowed root on `linux_rootfs` by default. Nobody has built the SystemOS volume of 26C91
yet, so its file manifest is not pinned: the `systemos` step prints the digest and leaves it in `root/systemos.manifest.json`. Pass `--root-record PATH/root.json` to the RAM verifier to check that the packed ADT names both windows.

## Kernel collection and staged userland

The default collection lists **30 native kexts**, including `PianoIR`. Wrapper scripts compile the sources under `package/`
into `out/native-kexts/`. The image recipe resolves `@OUT@` in the descriptors and passes them to
`tooling/kc/build-kc-k27.sh KERNEL OUTPUT.bin`. The 27.3 wrapper selects the matching `KC_BASE` and
`KC_LINE=k273` and enables `__LINKEDIT` compaction by default.
[Native kext manifest](../configs/k27-native-kexts.txt) · [Descriptor templates](../tooling/k27/kext/) · [Kernel collection builder](../tooling/kc/build-kc-k27.sh)

The collection builder checks the segment layout, validates native descriptors before linking and checks the link log for
VM-era bundles afterwards. It uses best-fit placement by default and reports remaining space.
It produces the collection, a link log, a native-placement record, a symbol listing and SHA-256 checksums. The Bluetooth
codeless metadata is normalized in memory before the owned linker emits the XML prelink metadata. [Native kext rule](bringup-debugging.md#5-the-native-kext-rule-2026-11-11) · [Collection layout](kc-space.md)

The userland manifest builds **14 arm64 Mach-Os** across its non-planned units. Thirteen use `build = "cc"` and
`piano-rotated` comes from a build script. Planned entries such as `piano-wifi` and optional bundled apps are outside that
count. The staging tool installs into a copy of the Data seed, records the files, and adds trusted Mach-Os' CDHashes to the
trust cache. [Userland manifest](../configs/userland.toml) · [Staging tool](../tooling/userland/stage.py) · [Userland reference](userland.md)

## The dev trust cache without an ESP rebuild

The trust cache is an ESP image and the kernel loads it read-only at boot, so a rebuilt
`NativeAdrenoMetal` bundle or a re-signed tool previously needed an ESP write and a reboot
before AMFI called it a platform binary again. For the owner's own device k27 patch 0170 adds
the dev-loop path (see the [k27 series](../patches/k27/README.md#the-runtime-dev-trust-cache-0170)):
on a RAM boot, with no boot argument (it ships ON), root adds the 40-hex cdhash of the
re-signed copy and the next fresh copy of that file — a fresh vnode, a fresh AMFI check — gets
the platform verdict at run time, up to 64 entries, append-only until reboot.

```sh
codesign -f -s - /newpath/tool            # re-sign at a new path: a new inode
codesign -d /newpath/tool                 # its cdhash
sudo sysctl -w machdep.piano_dev_trustcache_add=<that 40-hex cdhash>
sysctl -n machdep.piano_dev_trustcache    # 1/64 with the hash listed
```

The console line of the add is `piano-dev-trustcache: add 1/64 cdhash ... hash_type sha256
(via pid ... uid 0)`; read it with [xnu-log.py](../tooling/native/xnu-log.py) (patch 0055's
mailbox). The copy at its new path must exec. A same-path overwrite is not the loop: the old
vnode's blob keeps its old verdict (nothing is removed until reboot, which is the
cache-invalidation bound). Negative checks: the same write from a non-root uid answers EPERM
with its own refusal line; re-adding the same cdhash is refused as a duplicate without
consuming a slot; the 65th add is refused as full. The bundle loop is the iteration this buys:
add the copied bundle's cdhash, `killall WindowServer`, and the bundle loads within ~30 s
without a reboot (AMFI's constraint-category and userspace-cache behavior on this path is a
tablet-only check; the table itself is host-tested by
[test-piano-dev-trustcache.sh](../tooling/k27/test-piano-dev-trustcache.sh) under `-Werror`
with ASan and UBSan).

## Camera and DisplayPort tables

Both sets of checked-in data come from the same pinned Ubuntu piano kernel revision. Their provenance files identify the
source files and hashes. Generation validates the repository manifests before emitting headers for the builds.

| Inputs | Build-time check and output |
| --- | --- |
| S5KJN1 rear sensor, OV32D40 front sensor and CSIPHY lane tuning | `python3 tooling/camera/sensor-tables.py check data/camera`. The tool's `header` step emits `CameraTables.h` for `PianoCamera`. [Camera provenance](../data/camera/README.md) |
| SM8750 QMP DisplayPort PHY tuning and piano's per-lane rate cap | `python3 tooling/dp/dp-phy-tables.py check data/dp`. The tool's `header` step emits `DpPhyTables.h` for `PianoDp` and its host tests. [DisplayPort provenance](../data/dp/README.md) |
| NT36532 panel on-command and DSC PPS configuration (the M5 wake replay) | `python3 tooling/panel/panel-tables.py check data/panel`. The tool's `header` step emits `PanelTables.h` for `PianoDpu` and its host tests. [Panel provenance](../data/panel/README.md) |

For host validation of an existing checkout or build, use the [host checklist](host-checklist.md). The [CI reference](ci.md)
describes the GitHub-hosted checks and release artifacts.
