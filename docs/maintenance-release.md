# The release a tablet installs itself from

`fastboot boot installer.img` starts Maintenance Linux from memory. It fetches the rest of the release and macOS over Wi-Fi, puts macOS
together on the tablet and installs it. A computer is needed for that one command only.

As of 2026-12-28, the archives and `installer.img` passed the packaging checks. On an arm64 host, `assembly.update()` completed
inside the maintenance environment's own root filesystem. A full install, first boot and update on a tablet still need Batch G testing.

Since `4672e98a3` on `main`, the kernel mounts the APFS group's Preboot volume before launchd when the device tree supplies
`/chosen/owner-preboot-uuid`. Otherwise it keeps the existing SystemOS mount. The matching storage driver changes, built-in
NPU/FastRPC userland drivers and [DirectMetal](directmetal-directinfer.md) pack tools are also on `main`. The trust cache covers its
own driver; others are refused.

The device tree has `lp-sip0 = 3` (`csr_config = 0x803`): `CSR_ALLOW_UNTRUSTED_KEXTS`, with which `sysextd` accepts the
[ad-hoc PianoCamera extension](drivers/camera.md#zero-team-id-ad-hoc-extension-2026-12-28) without a Team ID or a manual SIP change, and
`CSR_ALLOW_UNRESTRICTED_FS`. Both hold system-wide, for other system extensions too. The
[December 20 FairPlay playback failure](results-20261220.md) predates all of this.

### Not an Apple-internal system (W-530)

v1.0.0 to v1.3.7 also set bit 4 (`lp-sip0 = 0x13` with `internal-use-only-unit = 1`), `CSR_ALLOW_APPLE_INTERNAL`. It was there for one
answer. `launchd` of 27.3 is a hardened program, and AMFI lets such a program read `DYLD_SHARED_CACHE_DIR` only on an Apple-internal
system that also has `amfi_unrestrict_task_for_pid=1`; our kernel gives `launchd` that variable, as the shared cache is on `Preboot`. But
every program can ask for the bit. MobileAsset then used Apple's internal servers, which nobody outside Apple reaches, so nothing that
macOS loads on demand ever arrived: wallpapers, voices, fonts, dictionaries, models.

Now the kernel adds that one permission to AMFI's answer, for process 1 and only when the kernel itself set the variable
(`patches/k27-full-volume/0002`), and the device tree has no bit 4.

- **The kernel and the device tree belong together.** A new kernel starts with an old device tree; a kernel without the patch does not
  start macOS with the new one. A payload folder holds both, so an update and a return to the version before change both. Gate G5.2 of
  `rehearse-release.py` refuses bit 4, `internal-use-only-unit`, and a kernel without the patch.
- **A kept macOS** (installed by a computer, `adopted.System`) keeps its device tree in an update. `device_tree.with_release()` brings it
  the release's `lp-sip0` and takes `internal-use-only-unit` out.
- **What to look at:** `csrutil status` must not say "Apple Internal", and `sysctl kern.osvariant_status` must have 2 (no), not 3 (yes),
  in bits 2 and 3. `tooling/native/piano-public-mac-check.sh` does this, as root on the tablet, and waits for one wallpaper that somebody
  clicks in System Settings, in each folder where macOS may put one (27.3.1 puts a movie in the user's Library or in the container of
  one of its wallpaper extensions, not in `AssetsV2`).
- **What an installed tablet keeps from before:** MobileAsset works out its server at each request and stores none, so nothing of it is
  removed. The empty folder `/AppleInternal`, which our installer made, goes at the next boot (`piano-boot-quiet`); new volumes have none.
- **What changes in macOS:** everything that asked for the bit now behaves as on a sold Mac. None of our programs needed it. Gatekeeper and
  kernel extensions follow the customer policy; the exceptions our ad-hoc signed extensions use ask for the two bits that stay
  (`lp-sip0 = 3`). Read in the programs, not yet seen on a tablet.

## The files

| File | Contents |
| --- | --- |
| `piano-prebuilt-kernel.tar.zst` | `kernel/K.macho` and its build record |
| `piano-prebuilt-kexts.tar.zst` | `native-kexts/NAME/`: the objects of the 33 drivers and their link order, `objects.json` |
| `piano-prebuilt-userland.tar.zst` | `userland/`: the Metal driver bundle, `userland-update.tar` and `apply-update.sh` |
| `piano-prebuilt-setup.tar.zst` | `setup/`: `selector.bin`, the UEFI's recipe, `kernel.adt` without any tablet's values, `userland-update.tar`, `apply-update.sh` |
| `prebuilt-manifest.json`, `PREBUILT-SHA256SUMS` | the version, the commit and the digests of all of these files |
| `installer.img` | Maintenance Linux. It holds the digests of the archives and takes no others |

The same kernel, initramfs, device tree and command line stay on the ESP in `EFI/UniXNU/Installer/`, for updates without a computer.

Three things are left out of the release, and the tablet puts them in ([assembly.py](../tooling/installer/assembly.py)):

- **Apple's files.** The tablet fetches the members of the IPSW it needs from Apple. The four an update needs (31 MiB) come from Apple
  through the computer: `install.sh` and `install.cmd` fetch their raw byte ranges, which `prebuilt-manifest.json` names (`remote_apple`),
  and the tablet inflates and checks them. The ranges are in `tooling/repro/apple-pieces.json`. After `pins.json` has gone to another
  macOS, `tooling/build/support/apple_pieces.py --update` makes that file again; until then the build stops.
- **The vendor's firmware.** The drivers' objects have empty places for it, and `installer.img` has none. Both are filled from the tablet's
  own Android partitions, by [known digests](../firmware/known-sets/).
- **The vendor's UEFI drivers.** `uefi.recipe.json` names 175 files at the commits of `unixnu.lock` in their publishers' repositories and
  the two images of the touch controller, which the tablet takes from its own Android (`release-uefi.py` refuses to go on without them), and
  `uefi.own.bin` has the bytes that are ours. The tablet makes the same image again, byte for byte
  ([uefi_recipe.py](../tooling/firmware/uefi_recipe.py)).

On install and update, the installer writes `EFI/UniXNU/boot-logo.bin` for the early firmware and DarwinBoot. The
[asset baker](../tooling/bootmenu/bake-assets.py) makes the installer's PBLG v1 alpha mask from the macOS picker logo.
The full-color menu lives in the FD. Rebuild the FD and its recipe when the picker artwork changes.

The tablet also makes its own `EFI/UniXNU/identity.toml`, and keeps it at every update. Its chip identity is never the default of the
builds, and its `rom` is the Wi-Fi address. Boot partition and ESP are read back after they are written. The way back is to Android: no
older macOS is kept.

A macOS that a computer installed (`tooling/persist`, the pipeline) is updated too, with its Data
([adopted.py](../tooling/installer/adopted.py)). Its kernel arguments, device tree, store seed and trusted code stay; the kernel collection,
the programs and the boot partition become the release's. Apple's trust caches must all be in the installed one, which tells that it is the
macOS of the release. Any other one is refused, with macOS unchanged. The entry of its boot menu becomes `macos`.

## Working in it from a computer

`tooling/persist/maint-shell.py` runs commands and copies files over the USB cable (macOS and Linux):

```sh
P=tooling/persist/maint-shell.py
python3 $P run 'cat /proc/partitions'      # output, and the command's exit status; --timeout SECONDS, -i for standard input
python3 $P push FILE /run/FILE             # and: pull /run/FILE FILE
python3 $P screen screen.png               # what the tablet shows
```

The environment starts with its serial port alone, as `install.sh` and `install.cmd` expect it. The first call switches the USB
network on ([net_shell.py](../tooling/installer/net_shell.py)): the gadget is bound again once, with a network function (NCM) behind the
serial one, and the serial port comes back with the same identity. Do not do this while `install.sh` or `install.cmd` copies files. It
lasts until the tablet restarts. It is not the default because Windows 10 has no driver of its own for NCM
([Microsoft's list](https://learn.microsoft.com/en-us/windows-hardware/drivers/usbcon/supported-usb-classes) has one from Windows 11 on)
and every computer would get a second network connection.

Each tablet's link is a `/30` in `NETWORK` of [net_shell.py](../tooling/installer/net_shell.py), and its MACs are its own; both come from a digest of the serial number. The computer
gets its address by DHCP, without a router or a DNS server. The shell on port 2323 has no login, like the serial port. Its socket is
bound to the USB interface, so it does not answer on Wi-Fi. When the network does not come up, everything goes over the serial port.
`--serial-only` leaves the network alone, and `--tablet ADDRESS` chooses between two tablets.

Host test: `tooling/installer/tests/test_net_shell.py`.

## Making one

CI makes it in [build.yml](../.github/workflows/build.yml), in the jobs `fd`, `kernel-kexts` and `maint-release`. On one computer, after a
build of the kernel, the kexts and the FD (`tooling/firmware/build-fd.sh`):

```sh
export UNIXNU_RESEARCH=RESEARCH          # the checkouts of scripts/fetch-pins.py
tooling/firmware/release-uefi.py out/fd/piano-uefi-A-bundled.fd WORK/uefi --dtb piano-boot.dtb
tooling/release/pack-maint-release.py --dist DIST \
  --kernel BUILD/kernel.macho --kexts out/native-kexts --uefi WORK/uefi \
  --live out/userland/live --inputs WORK/inputs --work WORK/installer
```

The FD has the paths of its checkouts in it (`__FILE__`, the names of the `.pdb` files). For a release, put this repository's files and the
checkouts below a folder that names neither a user nor a drive, such as `/private/tmp/piano-fd`, and build there; `build-release` stops at an
`uefi.own.bin` that names them. The same sources at the same place give the same bytes.

[pack-maint-release.py](../tooling/release/pack-maint-release.py) takes the steps `products`, `setup`, `installer` and `check` by name, for
parts made on different computers. `installer` needs Docker, about 14 GB of memory and the network; it took under two minutes with its
inputs in place. `DIST` must be outside the repository, which holds no built files. Kexts and kernel must come from the same build.

Stage `live/` with `tooling/userland/stage.py --live DIR/live` on a Mac. The packer fetches the
[pinned DirectMetal bundle](directmetal-directinfer.md). An optional `--metal` copy must match it.
CI takes the live tree as one archive made on the Mac with

```sh
tar -czf userland.tar.gz -C DIR live
```

from the repository variables `PIANO_USERLAND_URL` and `PIANO_USERLAND_SHA256`. Without them the job does not run, and
`release-assets.sh` refuses a release without this set unless `PIANO_ALLOW_NO_INSTALLER` is `1`.

### On one Mac

The releases from v1.3.1 on were made on a Mac, without Docker. One command does it
([build-release](../tooling/release/build-release)):

```sh
tooling/release/build-release --rev main --out DIST                          # the release: the commit's own VERSION
tooling/release/build-release --rev main --out DIST --version 1.3.10-rc1     # a test build
```

`DIST` gets the complete public set: `installer.img`, `install.sh`, `install.cmd`, the four archives, the manifest and
`PREBUILT-SHA256SUMS`, the DirectMetal pair, the three host bundles with `HOST-BUNDLES-SHA256SUMS`, and `SHA256SUMS`. It works in a
checkout of its own, sends nothing, and writes `DIST` only after the release gate, the rehearsal and its own checks have passed.

- **Where things come from:** the drivers, the userland, the device tree, the selector, the installer's programs and its interface are
  built from the commit. `[release]` of `private/pipeline/site.toml` names the rest; the head of the script says what each line is for.
- **The set before this one** (`base`) gives the parts of Maintenance Linux that are not ours. When a file that defines them has changed
  (`build-environment`, `environment.lock.toml`, the Linux patches), the command stops and names it. Then an `installer.img` has to
  be made from that commit with `tooling/installer/build-environment` and Docker, and given with `--environment IMG`. It has to pass the
  same test, and the log names every file in it that is not as in the base. The sets after that one have it from their base.
- **The kernel** is the finished archive or a finished `daily-kernel.sh` build. The command stops when its patches are not the commit's.
- **A test build needs its own version.** A tablet that misses a file of its set fetches the published one of the same version, without
  an error. So a published version stays with its commit, and a test build gets an `-rcN` of its own, which is in its address too.
- **Public only:** no driver is built with a charger key. The command looks in every archive, and in the archives in them, for the charger
  keys and the digest of the key file, for files of `private/`, and for the names of the Mac, its user and its volumes. It stops at each,
  published before or not. Only the owner lets a file out, by its digest in `accepted` of `[release]`.

After a release, `base` and `kernel` get the new set's folder. Host test: `tooling/release/test-build-release.py`.

## The gate

`pack-maint-release.py check` reads every file inside the archives and the initramfs of `installer.img`
([guard.py](../tooling/build/support/guard.py)). It refuses files of Apple's or the vendor's, by digest, name and content; a tablet's or a
person's values; paths of the build computer; an environment made for other archives; and a set that is not whole. The packer makes a
driver's firmware empty by its symbol and refuses a touch driver with one tablet's calibration. `release-assets.sh` runs the gate again.

## Preflight and virtual tablet rehearsal

Before the kexts are packed, link them once with the collection the tablets have: `python3 tooling/kc/check-kexts-fit.py KEXTDIR`
([Space](kc-space.md#2-the-measuring-tool-toolingk27kc-spacepy)). A release whose kexts do not fit stops the installer on every tablet.
`python3 tooling/kc/check-mac-hooks.py KC` compares the security hooks of Apple's extensions in a linked collection with our kernel's: one
of another type stops the kernel at its first call. `build-release` runs both.

Before publishing or testing a packed `DIST` directory on hardware, run
[rehearse-release.py](../tooling/release/rehearse-release.py):

```sh
python3 tooling/release/rehearse-release.py --dist DIST --prev-dist PREV_DIST --kc BOOT_KC.bin
```

It audits the packed bytes of `DIST` across seven historical pitfall gates (`G1`–`G7`: `installer.img` boot-v2 and initramfs
metadata/SHA-256 consistency, mandatory runtime tools and charging/display kernel modules, BOE and CSOT touch Y-orientation without
single-unit overrides, cross-kext symbol resolution and GPU ABI v6 match against `--kc`, userland `SHA256SUMS` plus pre-trusted
`PianoCamera` system extension, `lp-sip0` and no Apple-internal system, `install.sh` / `install.cmd` syntax and Slot-B protection, and `guard.py` privacy/blob
compliance), then unpacks `/opt/piano/src/tooling/installer` and `/bin/piano-self-image` from `DIST/installer.img` to rehearse six
virtual-tablet scenarios over a local mock HTTP server (64-entry factory GPT fresh install, Slot-B / HyperOS 4.0.5 cross-set
`vpu35_4v.mbn` extraction, modified `boot_a` recovery, two-pass wireless OTA from `--prev-dist` with zero Pass-2 `installer.img`
re-downloads, custom `Shared` and four-OS Windows/Ubuntu partition preservation, and Mainland China zero-proxy `ghfast.top` mirror
fallback).
