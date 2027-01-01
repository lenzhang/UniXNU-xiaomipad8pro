# Prepare a private per-unit install pack

Use this guide to collect and verify your own Xiaomi Pad 8 Pro (piano, SM8750) inputs before a first
install. The public build and the private inputs are separate. Full builds still require the inputs
listed in the [install guide](INSTALL.en.md). Disk installation is qualified on the developers'
reference units. A new owner can prepare the pack and, with all the build inputs, qualify a RAM boot.
Stop there until a first-install path has been qualified for your unit and layout.

## 1. Collect your unit's stock records

Start with the [install prerequisites and companion Ubuntu port](INSTALL.en.md#prepare).
Follow the Ubuntu port's backup and extraction procedure. Collect the original records before
repartitioning, while Android still reports the stock layout. Unlocking erases user data, and Android
can reformat the resized `userdata` at its first boot after repartitioning. Back up your personal
files separately and keep the stock partition and GPT backups on a separate drive.

On your build Mac, use one private directory per hardware serial. Replace the placeholders below.
The hardware serial is the tablet's ABL serial, recorded from that unit. The Mac serial is generated separately.

```sh
umask 077
unit="$HOME/.config/piano/<lowercase-hardware-serial>"
mkdir -p "$unit"/captures "$unit"/inputs "$unit"/build
```

Under `captures/`, save ABL `getvar all` (including stderr), Android
`getprop`, Android `/proc/meminfo`, and, if diagnosing RAM, the raw Android device-tree
`/memory/reg`. Keep the verified stock backup set as a separate, immutable directory. Its original
LUN 0 primary GPT is normally named `sda-gpt-head.bin`. Its matching tail is `sda-gpt-tail.bin`.

```sh
stock="<absolute-path-to-directory-with-stock-GPT-bins>"
python3 tooling/repro/detect-unit.py --no-device \
  --getvar "$unit/captures/getvar-all.txt" \
  --getprop "$unit/captures/getprop.txt" \
  --meminfo "$unit/captures/meminfo.txt" \
  --gpt-head "$stock/sda-gpt-head.bin" --out "$unit/unit-profile.json"
```

Run these commands from the source checkout. The detector checks the hardware facts and computes
a layout from the unit's own LUN 0 size. Read its verdict locally. For `REFUSED`, correct the specific
input or stop. The profile alone authorizes no writes. With a current loader FD, the tablet's device
tree determines the RAM window at boot. The captured RAM size is a cross-check.

For offline GPT planning with [build-gpt-pad2.py](../tooling/persist/build-gpt-pad2.py), the profile
also needs `stock_gpt.head_sha256` and `stock_gpt.tail_sha256` from this verified backup. Hash the whole original head and only
the last five 4 KiB blocks of the original six-block tail:

```sh
shasum -a 256 "$stock/sda-gpt-head.bin"
tail -c 20480 "$stock/sda-gpt-tail.bin" | shasum -a 256
```

Record the results in the private profile. Keep the original files unchanged. A maintenance
`tablet.sh map` capture from the same unit can be analyzed offline with
[unit_probe.py](../tooling/persist/unit_probe.py). Its `--check-plan` checks a prepared write plan
against the observed geometry. Keep its probe record alongside the layout profile. Each has a
different schema and purpose. [Layout and maintenance checks](persistent-boot.md#live-unit-probe-unit_probepy)

## 2. Generate and back up the private inputs

| Input | How to obtain it and where it goes |
| --- | --- |
| Mac identity | The builds create this file once on the first build for the unit (mode 0600, never overwritten): `build-native-image.sh` with `PIANO_HW_SERIAL` uses `~/.config/piano/<hw-serial>/mac-identity.toml` (aligning ROM to `private/wifi-address` when present), Linux `build_linux.py` with `--hw-serial` uses `$PIANO_DEV_HOME/units/<hw-serial>/mac-identity.toml`, and the pipeline kit creates the pad's configured identity file if absent. To pre-provision it or for a unit that already runs macOS and has no file, run `python3 tooling/identity/gen-unit-identity.py "$unit/mac-identity.toml"` once (add `--installed` for an existing macOS store, or its keychain items become unreadable). A direct ADT build takes `--unit-identity "$unit/mac-identity.toml"`. Keep this file for every rebuild of the same unit. |
| Hardware serial and radio addresses | Capture the ABL serial and collect the unit's Bluetooth address with the Ubuntu prerequisites. Keep the stock Android `wlan/wlan_mac.bin` from the `persist` backup for the factory Wi-Fi address. For [make-piano-adt.py](../tooling/adt/make-piano-adt.py), pass `--hw-serial`, `--wifi-address-file` and `--bt-address-file`, with each address in a separate file as one line of six colon-separated hex pairs. For an already built ADT, [set-wifi-address.py](../tooling/adt/set-wifi-address.py) takes the stock file directly with `--from-wlan-mac`. Its output includes an address suffix. Keep that output private. |
| Touch calibration | The installer takes it from the tablet's Android by itself ([touch.md](drivers/touch.md) §7). Only for a private build with the numbers compiled in: use the companion Ubuntu port's `extract-thp-calibration.py` on your panel's vendor configuration. Point `PIANO_TOUCH_CALIBRATION` at the resulting `inputs/thp-calibration.json` for the native touch kext build. |
| Sensors | Use your backed-up sensor registry and matching stock ROM sensor configuration (including `source.json`). Run `python3 package/PianoSensors/tools/make-sensor-pack.py --registry-tar "<registry-tar>" --rom-config "<stock-config-dir>" --out out/per-unit/sensors.pack`. The tool requires a destination in the checkout's ignored `out/` or `private/`. Keep a copy under `inputs/`. Supply the pack as `PIANO_SENSOR_PACK` in the RAM build or `--sensor-pack` to the ESP builder. Keep calibration partitions read-only. |
| Speaker protection | The installer takes it from the tablet's HyperOS by itself ([audio.md](drivers/audio.md) §12.2). Only for a private build with pinned files: use [spk-prot-extract.py](../tooling/audio/spk-prot-extract.py) `params` with the matching stock ACDB and `re25` with the unit's saved `fsalgo_rdc.bin`. Keep the outputs in `inputs/PianoAudio/` as `spk-prot.bin` and `spk-re25.bin`. Follow the firmware staging instructions in [Audio §12](drivers/audio.md). |
| Stock firmware | Keep the matching vendor inputs, such as GPU, touch, keyboard, sensor and radio firmware, under your private build inputs. Use the extraction paths and build variables in the [build guide](../skills/install-piano-macos/SKILL.md#24-per-device-data-only-from-this-unit-never-from-another). |
| Boot signing and recovery | The Ubuntu prerequisite makes your AVB `boot-signing.pem`, `boot-profile.json` and Android boot set. Keep them and the AVB public half. Sign locally with your own key and verify with `avbtool verify_image` against the public half. Retain the original boot images and hashes for recovery. The private key stays separate from the build artifacts and from the common download. |
| Data seed and trust | Use a clean local Data seed sized for your layout and the matching base trust bundle. The build takes `K273_SEED`, `K273_SEED_SHA256` and the base trust inputs. Keep the exact seed and trust cache used at first install. Updates that resume Data must preserve its binding and trust the files already on it. |

The Mac identity file supplies the serial, MLB and ROM to the ADT and NVRAM path. A new unit's file also
carries its own `unique-chip-id`, which the current XNU path hashes into the live `IOPlatformUUID` and
uses for the version-2 UDID; it also affects keychain access. Units that already ran macOS before their
identity file keep the chip identity their keychain was wrapped under (`--installed`). Verify the three
applied values locally and report only pass/fail. [Identity and NVRAM](identity.md#10-the-per-unit-mac-identity-file-2026-12-13)

Never share or commit this directory, raw captures, serials, addresses, calibration, keys, credentials,
partition dumps, Apple or vendor payloads, or the derived ADT, KC, ESP, install records or Data backups.
Treat the unit's GPT pins, UUIDs and hashes of its private files as private records as well. Keep a
separate protected backup of the signing key, identity and rollback set. Share only redacted results.

## 3. Combine the common build and the pack

Use the source and build recipes for one release, with the pinned dependencies and the release's
`SHA256SUMS` for any downloadable assets. A common release image or base in the build instructions
means the shared OS and code inputs for local assembly. Public source releases can provide recipes
and audited build assets. The Apple payload is rebuilt from your own inputs. [Release assets](ci.md)

Build in an isolated checkout for this unit and keep the resulting images and receipts under
`build/` or in that checkout's ignored `out/`. The KC has your unit's touch calibration, the ADT
carries its identity, and firmware/add-on payloads supply its hardware data. The ESP pairs that KC
and ADT with the matching trust cache, Data seed and disk layout. The signed boot selector, ESP and
FD must form the verified pair for this unit. These artifacts need to be built together. An ESP,
signed boot image or KC copied from a reference unit cannot serve as the common base.
[ESP and loader pairing](install-esp-v3.md#loader-step-the-loader-boot_a-and-the-boot-logo-ship-with-the-kit-2026-12-19)

The release compose tools update an installed unit. They expect an existing per-unit ledger,
predecessor ESP, seed/store and signed boot image. The loader script checks its key against the
already installed signed boot image, and the logo fetch reads an already running macOS install.
The public tree still lacks an end-to-end first-install packager that builds a fresh seed and
trust, binds the unit's calibrated KC and ADT to a new ESP and write plan, signs the first loader
against the unit's stock boot contract, and proves the Android rollback. These steps span the
build, partition and boot chains and need a first-install qualification on hardware. The
[reference updater](../tooling/w49-ultimate-installer/README.md) is for existing installs.
The [new-unit host test](../tooling/persist/test-new-unit-no-env.py) rehearses detection,
layout, identity and GPT preparation using synthetic records. [Release compose and loader tools](../tooling/release/loader-kit/README.md)

## 4. Verify before writing anything

1. Verify the downloads against the release checksums. Rehash the stock backup against its saved
   manifest and keep the rollback copies available. Check that the layout, serial, radio addresses
   and calibration records all came from this unit. Record the expected hashes of the new and
   rollback images.
2. Verify the exact RAM image with
   `python3 tooling/bootimg/verify-ram-images.py "<path-to-RAM-build-record.json>"`. Review its effective
   menu and ADT arguments for `data-persist=0`. Use the [RAM qualification procedure](INSTALL.en.md)
   to check cold boot to the GUI, touch, keyboard, USB recovery, Wi-Fi, audio and battery readings.
3. Before any qualified disk session, compare the live maintenance map to the prepared write plan
   and check the boot signature with the unit's public key. Any disagreement needs investigation.
   For an approved write, use the maintenance session's read-back verification. A subsequent cold
   boot must show the expected release and disk entry, the unit's own identity and the expected
   Data binding. Keep the verification logs private.
   [Maintenance gates](persistent-boot.md#current-maintenance-and-verification-gates)

## 5. Roll back

- **RAM rehearsal:** reboot back to the stock OS or ABL. Hold Power + Volume Down for about 15–20
  seconds if the tablet hangs. Run the rehearsal with persistence disabled to leave the disk untouched.
- **Installed macOS update:** use the same unit's verified predecessor. If the update changed the
  Data-side userland layer, restore that layer first while its trust cache is in place. Then restore
  the matching ESP with the maintenance session's `rollback esp-final`, and verify read-back and
  cold boot. Restore `boot-a` only if it changed and the recovery procedure calls for it. Restore
  a saved Data store only when needed, with the matching seed. Restoring a store discards changes
  made after its backup. [Daily rollback](install-esp-v3.md#daily-update-and-rollback) ·
  [Data binding](data-store.md#93-the-design)
- **First install or return to Android:** keep the original GPT and partition backups and the
  unit's verified Android boot set. Use the companion Ubuntu port's recovery procedure for that
  layout and the [partition safety rules](persistent-boot.md#partition-safety). Keep firmware,
  calibration and slot B untouched. Never relock the bootloader with a modified layout.
