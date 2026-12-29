# The release a tablet installs itself from

`fastboot boot installer.img` starts Maintenance Linux from memory. It fetches the rest of the release and macOS over Wi-Fi, puts macOS
together on the tablet and installs it. A computer is needed for that one command only.

State on 2026-12-28: the archives and `installer.img` were built and passed the gate; `assembly.update()` ran to its end inside the
environment's own root file system on an arm64 computer. A whole installation has not run on a tablet with this release. The kernel of this
tree also does not start such a system yet: it does not know `/chosen/owner-preboot-uuid`, so it does not mount the Preboot volume that has
macOS's cryptexes. The branch `claude/hazfix-volume-1227` has that kernel patch and the store driver's part.

## The files

| File | Contents |
| --- | --- |
| `piano-prebuilt-kernel.tar.zst` | `kernel/K.macho` and its build record |
| `piano-prebuilt-kexts.tar.zst` | `native-kexts/NAME/`: the objects of the 32 drivers and their link order, `objects.json` |
| `piano-prebuilt-userland.tar.zst` | `userland/`: the Metal driver bundle, `userland-update.tar` and `apply-update.sh` |
| `piano-prebuilt-setup.tar.zst` | `setup/`: `selector.bin`, the UEFI's recipe, `kernel.adt` without any tablet's values, `userland-update.tar`, `apply-update.sh` |
| `prebuilt-manifest.json`, `PREBUILT-SHA256SUMS` | the version, the commit and the digests of all of these files |
| `installer.img` | Maintenance Linux. It holds the digests of the archives and takes no others |

The same kernel, initramfs, device tree and command line stay on the ESP in `EFI/UniXNU/Installer/`, for updates without a computer.

Three things are left out of the release, and the tablet puts them in ([assembly.py](../tooling/installer/assembly.py)):

- **Apple's files.** The tablet fetches the members of the IPSW it needs from Apple.
- **The vendor's firmware.** The drivers' objects have empty places for it, and `installer.img` has none. Both are filled from the tablet's
  own Android partitions, by [known digests](../firmware/known-sets/).
- **The vendor's UEFI drivers.** `uefi.recipe.json` names 175 files at the commits of `unixnu.lock` in their publishers' repositories, and
  `uefi.own.bin` has the bytes that are ours. The tablet makes the same image again, byte for byte
  ([uefi_recipe.py](../tooling/firmware/uefi_recipe.py)).

The tablet also makes its own `EFI/UniXNU/identity.toml`, and keeps it at every update. Its chip identity is never the default of the
builds, and its `rom` is the Wi-Fi address. Boot partition and ESP are read back after they are written. The way back is to Android: no
older macOS is kept.

## Making one

CI makes it in [build.yml](../.github/workflows/build.yml), in the jobs `fd`, `kernel-kexts` and `maint-release`. On one computer, after a
build of the kernel, the kexts and the FD (`tooling/firmware/build-fd.sh --allow-neutral-sprites`):

```sh
export UNIXNU_RESEARCH=RESEARCH          # the checkouts of scripts/fetch-pins.py
tooling/firmware/release-uefi.py out/fd/piano-uefi-A-bundled.fd WORK/uefi --dtb piano-boot.dtb
tooling/release/pack-maint-release.py --dist DIST \
  --kernel BUILD/kernel.macho --kexts out/native-kexts --uefi WORK/uefi \
  --live out/userland/live --metal NativeAdrenoMetal6.bundle --inputs WORK/inputs --work WORK/installer
```

[pack-maint-release.py](../tooling/release/pack-maint-release.py) takes the steps `products`, `setup`, `installer` and `check` by name, for
parts made on different computers. `installer` needs Docker, about 14 GB of memory and the network; it took under two minutes with its
inputs in place. `DIST` must be outside the repository, which holds no built files. Kexts and kernel must come from the same build.

`--live` is what `tooling/userland/stage.py --live DIR` writes, and `--metal` is the Metal driver bundle. Both are signed on a Mac, so CI
takes them as one archive, made on the Mac with

```sh
tar -czf userland.tar.gz -C DIR live NativeAdrenoMetal6.bundle
```

from the repository variables `PIANO_USERLAND_URL` and `PIANO_USERLAND_SHA256`. Without them the job does not run, and
`release-assets.sh` refuses a release without this set unless `PIANO_ALLOW_NO_INSTALLER` is `1`.

## The gate

`pack-maint-release.py check` reads every file inside the archives and the initramfs of `installer.img`
([guard.py](../tooling/build/support/guard.py)). It refuses files of Apple's or the vendor's, by digest, name and content; a tablet's or a
person's values; paths of the build computer; an environment made for other archives; and a set that is not whole. The packer makes a
driver's firmware empty by its symbol and refuses a touch driver with one tablet's calibration. `release-assets.sh` runs the gate again.
