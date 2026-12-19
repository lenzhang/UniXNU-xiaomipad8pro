[简体中文](INSTALL.md) | English

# Install, upgrade and recover (v0.2.0-dp2 developer preview)

What to do after you get this project, start to finish: what to prepare, how to build, how to try it safely, how to get
back to Android. Every step points at the script or document that does it. Where a step is not possible yet for people
outside the project, this page says **not available yet** instead of guessing.

> [!CAUTION]
> **This is an experimental developer preview, not a product.** The drivers are written from scratch; expect bugs, missing
> features and possible data loss on the tablet.
> - You need an **unlocked bootloader**, which wipes the tablet and may affect warranty.
> - **The escape hatch that always works:** hold **power + volume-down for 15-20 s** to reach ABL fastboot (ABL is never written).
> - **Never copy another unit's files** (kernel collection, ADT, GPT pins, Data seed, ESP, Android boot set) onto yours (the
>   never-copy table in [quick-start.md](quick-start.md)).

**In one sentence:** this release is source only. From the public repository alone you can read and test the code, fetch and
verify Apple's inputs and check your unit's partition layout; a complete image build still needs four inputs that are not
public yet, so the zero-write RAM boot waits for those, and a disk install is supported only on the developers' two
reference units.

## Prepare

### The tablet

| Item | Requirement | Source |
|---|---|---|
| Model | Xiaomi Pad 8 Pro, 25091RP04C, Snapdragon 8 Elite (SM8750); not the SM8950 model | [SKILL §1.3](../skills/install-piano-macos/SKILL.md) |
| Storage | 512 GB (the tooling's default layout); a 1 TB layout exists in the tooling; 256 GB is not covered | SKILL "Known gaps" G10 |
| System | stock HyperOS **OS3.0.303.0** on **slot A**; newer builds must be downgraded first | [quick-start.md](quick-start.md) §0 |
| RAM | one image for every capacity (the on-demand pool). 16 GB: verified on the reference units. The 8 / 12 / 24 GB plans are inferred fixtures only, **not verified on a real unit** | "RAM capacities (8 GB / 12 GB / 16 GB / 24 GB)" below |
| Bootloader | unlocked through Xiaomi's official process (Xiaomi account and waiting period); `fastboot getvar unlocked` says `yes` | SKILL §1.3 |
| Battery and cable | above 50 %; a USB-C data cable straight to the computer, no hub | SKILL §1.3 |

### RAM capacities (8 GB / 12 GB / 16 GB / 24 GB): one image, an on-demand pool

On the unified memory line (2026-12-08, `DESIGN-unified-memory.md`, IMPL-WP2 and IMPL-WP8) there is no per-SKU image and no RAM
boot input: a DarwinBoot with `firmware/patches/darwinboot/0006` probes the unit's own memory at every boot (the FDT's
`/memory`, `/reserved-memory` and `/ddr-regions`) and draws its own window, the kernel sizes its budgets from the memory it
manages (k27 0137), and the drivers are clients of the kernel's VM. Every unit is built and installed with the same universal
ADT (`out/adt/piano-k27.adt`: the old-FD fallback's static values plus the memory-plan placeholders).

The capacities are now **evidence**, not a runtime source: one file per capacity under `tooling/adt/fixtures/`, holding the
probe's input and the plan it must give; the MemoryPlan host tests build from these files:

| fixture | DDR top | probed MAIN | `/pram` | static line an old FD uses | evidence |
|---|---|---|---|---|---|
| `16g-measured` | `0xc00000000` | 14 GiB | `0xbffe00000` | 13308 MiB | measured on pad1's running device tree (2026-11-10) |
| `24g-pad2-measured` | `0xe00000000` | 22 GiB | `0xdffe00000` | none: an old FD boots it with the 16g line | **not verified on a real unit**: pad1's low layout plus 8 GiB, inferred |
| `12g-inferred` | `0xb00000000` | 10 GiB | `0xaffe00000` | 9212 MiB | **not verified on a real unit**: inferred from the SM8750 12 GB maps on disk |
| `8g-inferred` | `0xa00000000` | 6 GiB | `0x9ffe00000` | 5116 MiB | **not verified on a real unit**: inferred by address arithmetic only |

- **Build:** no RAM input is needed. `PIANO_RAM_PROFILE` is no longer an input: left in a shell it stops
  `tooling/k27/build-native-image.sh` with the reason instead of quietly selecting another image, and `build-esp.py` has no `--ram`.
  `make-piano-adt.py --ram 8g|12g|16g` only makes a static line for fixtures and an FD before 0006.
- **The capacity is decided by the tablet's own device tree** (XBL trains the DDR, ABL writes `/memory` from it), never by
  `hw.memsize` and never by a guess. On Android, no root needed:

  ```sh
  adb shell cat /sys/firmware/devicetree/base/memory/reg > memory-reg.bin
  python3 tooling/adt/ram_profiles.py --dt-reg memory-reg.bin
  ```

  It prints the capacity; a top no fixture describes is refused (exit 2) with the measured top. It is a fact for the run log,
  not a build input.
- **The installer** has no SKU gate and no `--unverified-ram`. It still refuses an ADT of mixed geometry and requires the ADT's
  static `/pram` to lie inside the unit's DDR run (an FD before 0006 uses it as it is); after each boot it confirms, it reads the
  plan that boot probed (`/chosen` `dram-base`, `dram-size`, `piano-memory-plan`) and logs the probed DRAM top against the unit's
  own. A log line; it never stops an install.
- **Boot arguments retired with the fixed profiles:** `piano-gpu-mem-cap-mib`, `piano-extra-ram*`, `piano-video-4k`,
  `piano-gpu-tier` (no kext reads them), and `vm_compression_limit=1572864` (the compressor pool's 6 GiB pin: k27 0146 makes the
  pool the memory the kernel manages when the argument is absent; given, it still pins it). `data-volatile-mib` /
  `data-volatile-reserve-mib` are still read by NativeRamBlock and stay.

### Computers and inputs

| Role | Requirement | State |
|---|---|---|
| **Build host** | Apple-silicon Mac (M1 or later), macOS 27.2.1 + **full Xcode 27.2**, Homebrew at `/opt/homebrew`, Python 3.11+, ~90 GiB free; `bash tooling/repro/check-host.sh` must say `0 FAIL` | ready ([SKILL §1.1-1.2](../skills/install-piano-macos/SKILL.md)) |
| Intel Mac / Linux build host | — | **Not available yet.** The Linux pipeline in `tooling/linux-build/` has host unit tests only and no end-to-end run; its kernel and kext stages still call Xcode tools (`tooling/kernel/build-kernel.py` lines 75-84) and it has no firmware, GPU bundle, userland or RAM-image stages |
| **Apple's files** (you download them; this project never distributes them) | the macOS 27.3 (26C5035r) IPSW members and AEA keys: `tooling/repro/fetch-ipsw.py`; the Kernel Debug Kit headers and `ld-classic` (the KDK needs an Apple Developer account) | IPSW ready; the KDK item is under "Not yet in place" |
| **The Ubuntu port's release** (external) | [xiaomipad-8pro-mainline](https://github.com/yzddmr6/xiaomipad-8pro-mainline) v1.1.0: the maintenance RAM image and boot DTB (`tooling/repro/boot-dtb.py`), and `piano-switch.py` for going back to Android | ready (external project) |
| **Install host** (talks to the tablet) | the same Mac: `fastboot`, an attached Terminal session (a background process loses the USB network to Local Network privacy), the settings file `~/.config/piano/env` ([SKILL §1.4](../skills/install-piano-macos/SKILL.md)) | ready; on Linux only `fastboot boot`, `ssh` and a serial terminal work — the bundled console helpers are written for macOS |

### What gets written, what is never written

| Partition / region | Written by | Note |
|---|---|---|
| partition layout, `linux_rootfs`, `linux_data` | the Ubuntu port's installer, first | it backs up every partition and GPT first; Android's `userdata` shrinks and Android reformats it at its next boot (by design) |
| LUN 0 GPT (one new ESP partition cut from the end of `linux_rootfs`), the ESP, `boot_a`, the root image region, the Data store region | this project's `tooling/persist/maint-session.py`, only with `dd` from the maintenance RAM image, backed up before and read back in full after | reference units only — "Install" step 5 |
| `xbl`, `abl`, `tz`, `hyp`, `vbmeta`, `dtbo`, `persist`, modem/EFS/calibration, **any `_b` partition**, `userdata`, `super`, `metadata`, `vendor_boot_a`, `init_boot_a` | **never written** | no `fastboot flash`/`erase`/`set_active`/`oem`, no `flash_all_lock` ([SKILL §5.1](../skills/install-piano-macos/SKILL.md)) |

### The Ubuntu port first

The unlock, the full backup, the partition layout and your unit's own files come from the companion Ubuntu port
[xiaomipad-8pro-mainline](https://github.com/yzddmr6/xiaomipad-8pro-mainline), `docs/INSTALL.en.md`. Complete it first. Keep
forever, off the tablet: the full partition + GPT backup of every LUN; your unit's own AVB key `boot-signing.pem` and
`boot-profile.json`; the slot-A Android boot set (`boot`, `init_boot`, `vendor_boot`).

Then check your layout read-only: `python3 -I tooling/repro/unit-profile.py --lun0 "$LUN0_GPT" --lun4 "$LUN4_GPT"` (SKILL §2.5).

### Your unit's data (only from your own unit)

Touch calibration, sensor pack, speaker-protection values, Bluetooth/Wi-Fi addresses and the stock firmware come from
**your** unit (the Ubuntu port's tools), SKILL §2.4. Keep them in `private/` (ignored by git); never post them. The GPU,
keyboard and touch kext builds read the stock firmware from `PIANO_GPU_FW`, `PIANO_KEYBOARD_FW` and `PIANO_TOUCH_FW_DIR`; point
them at your own copies. **This project ships no vendor firmware in the repository.**

### Not yet in place (for new users)

- **Four build inputs are not public** (SKILL "Known gaps" G1-G4): the KDK headers and `ld-classic`, plus four native
  kext-header sets with no public download or generator yet; the base trust bundle (`K273_BASE_TRUST`); a clean Data seed
  (`K273_SEED`; the developers' seeds hold account data and are never shipped); the GPU driver inputs (Mesa/Turnip, the Metal
  translation layer, the bind helper, the arm64e bridge, [tooling/metal/UPSTREAM](../tooling/metal/UPSTREAM)).
- **Disk install: verified on the two reference units only; four storage classes computed** (G6-G8). The layout tooling no longer pins a
  disk size or one unit's stock GPT: a capacity class is a band over the unit's own LUN 0 block count, and the default table (the bootable
  triple-OS layout) is sized per class from that number alone. The write tools still **refuse** on purpose any tablet whose unit profile is
  missing, whose stock GPT does not hash to its own recorded pins, or whose Android prefix is not the stock one; the daily updater stays
  bound to the reference units' AVB public key and install records.

  | Storage class | Android `userdata` | ESP | macOS pool | Linux | `shared_data` | Reserved tail | Layout |
  |---|---|---|---|---|---|---|---|
  | 128 GB (about 122 GiB) | 16 GiB | 2 GiB | the rest, about 88 GiB (an 80 GiB Data seed) | — | — | 2 GiB | Android + macOS only |
  | 256 GB (about 245 GiB) | 32 GiB | 2 GiB | 128 GiB | 32 GiB | about 34 GiB | 2 GiB | triple-OS |
  | 512 GB (about 475 GiB) | 64 GiB | 2 GiB | 128 GiB | 128 GiB | about 136 GiB | 2 GiB | triple-OS |
  | 1 TB (about 984 GiB) | 128 GiB | 2 GiB | 512 GiB | 128 GiB | about 197 GiB | 2 GiB | triple-OS |

  **Not verified on real 128 / 256 / 512 GB units.** The 512 GB and 1 TB rows are what the rule gives for the block counts the two reference
  units report; no 128 GB or 256 GB unit was ever read, and another UFS part of the same nominal capacity may report another block count (the
  band absorbs that and the sizes shift by the same rule). The installed units keep their own tables: the 1 TB reference unit reserves 199 GiB
  for Windows in its profile, and the 512 GB unit runs its original layout and is not re-tabled. **The 128 GB class gets Android + macOS
  only** (no Linux, no shared volume): macOS needs a Data pool of at least 16 GiB, and a unit that cannot hold Android's 16 GiB `userdata`,
  a 2 GiB ESP, such a pool and the 2 GiB tail is refused by name.
- **No Linux build host** (table above).
- **No public "stock Android → installed" path.** The triple-OS installer in the tooling (`tooling/persist/install-pad2.sh`) runs only
  from a unit profile carrying that unit's own stock-GPT pins and has no user documentation; do not run it.

## Install

### 1. The source and its pinned dependencies

```sh
git clone https://github.com/lenzhang/UniXNU-xiaomipad8pro.git UniXNU-piano && cd UniXNU-piano
git checkout v0.2.0-dp2
export UNIXNU_RESEARCH="$PWD/out/unixnu-research"   # keep it exported in every shell you build from
python3 scripts/fetch-pins.py --dry-run && python3 scripts/fetch-pins.py
bash tooling/repro/check-host.sh                     # continue only with 0 FAIL
```

Some scripts fall back to another default directory when `UNIXNU_RESEARCH` is unset (e.g. `tooling/firmware/build-fd.sh`
line 17), so keep it exported.

### 2. Apple's files

```sh
python3 -I tooling/repro/fetch-ipsw.py --dry-run
python3 -I tooling/repro/fetch-ipsw.py --remove-aea      # only the needed members, each checked against tooling/repro/pins.json
python3 -I tooling/repro/boot-dtb.py "$PIANO_V110/release/boot/boot-ram-maintenance.img"
```

(SKILL §2.2-2.3. KDK headers and `ld-classic`: [ci.md](ci.md) "Phase 3 standalone kernel build".)

### 3. Per-unit identity, then build (Mac only; nothing touches the tablet)

0. Identify the unit read-only and generate its own identity **before the first image build**:
   `python3 tooling/repro/detect-unit.py --getprop getprop.txt --meminfo meminfo.txt` writes `out/profiles/SERIAL.json`;
   `python3 tooling/identity/gen-unit-identity.py ~/.config/piano/SERIAL/mac-identity.toml` creates that unit's serial, MLB,
   ROM and UUID file once, mode 0600, without printing or overwriting it. Keep a private backup. **Release blocker:** omission
   is not yet a hard build error; without the file the builder retains the legacy shared serial, so verify that the build
   passes `--unit-identity`. See [identity.md](identity.md), section 10, including the separate `IOPlatformUUID` limitation.

```sh
bash tooling/repro/fetch-and-build.sh --dry-run                  # every command; nothing fetched, built or written
bash tooling/repro/fetch-and-build.sh host inputs systemos root  # the root image, rebuilt locally from your IPSW
K273_ROOT_PART=linux_data PIANO_GPU=2 PIANO_RESET_AFTER=900 bash tooling/repro/fetch-and-build.sh kernel fd image
```

Then the three image checks (`check-piano-bootargs-kc.py`, `check-ram-window.py`, `verify-ram-images.py`) must exit 0 (SKILL §3,
[building.md](building.md)). Without the four inputs of "Not yet in place" the script refuses at the step that needs them.

### 4. RAM boot: a read-only preview, nothing written

`fastboot boot` loads the image into memory and writes **no partition** (SKILL §4):

0. Confirm that `out/profiles/SERIAL.json` and the identity file from step 3 belong to the one unit `fastboot devices` lists.
   No maintainer variable is needed for a new unit: `tooling/persist/test-new-unit-no-env.py` runs this path with none set;
1. `python3 tooling/persist/maint-session.py --serial SERIAL abl-check` (read only; SERIAL is what `fastboot devices` lists, or
   `PIANO_SERIAL` in `~/.config/piano/env`; without a serial a real run stops at once);
2. `python3 tooling/native/usb-console.py --capture 960` (the kernel log over USB);
3. `fastboot boot out/ram/boot-piano-macos-ram-A-bundled.img`, and check the console lines of SKILL §4 step 3;
4. optional: `maint-session.py --serial SERIAL --dry-run maint-boot map maint-exit`. On a unit other than the reference units
   `map` **stops on purpose** at the GPT checks.

With no root on the disk yet, the boot ends waiting for its root: that is the expected end of a first RAM boot. A boot that
misbehaves needs only a reboot: nothing was written.

### 5. Write to the disk

> **Not available yet for units other than the reference units.** Never force a refusal of the write tools. If you got to step
> 4, open an issue: your build, the RAM-boot result and your Ubuntu-side backup are what an install needs. A read-only unit
> probe can check a write plan against your own unit ([persistent-boot.md](persistent-boot.md) "Live-unit probe"), but the
> writers do not use it yet.

Every write on a reference unit follows: `--dry-run` first and read every line; backup first (three SHA-256 checks); after the
write, drop the cache and read the whole region back; one session at a time; never interrupt a running write (SKILL §5.1-5.2,
[persistent-boot.md](persistent-boot.md)).

### 6. First-boot checks

On the first boots from the disk: boot guard healthy, RAM window, Data store state, `sw_vers` 27.3 26C5035r, `hw.model`
Mac17,11, login window, touch, keyboard cover, Wi-Fi, sound, battery, one cold power cycle (SKILL §6).

## Upgrade

- **New users:** rebuild from each release tag; there is no downloadable binary upgrade.
- **Reference units:** a daily update replaces only the ESP and the Data-side userland layer and keeps the previous ESP as the
  rollback; when the new layer carries signatures the old ESP does not trust, restore the old layer under an ESP that trusts
  both, then the old ESP ([install-esp-v3.md](install-esp-v3.md)). The maintainer tooling it uses (`tooling/w49-ultimate-installer/`)
  is written for the reference units and is not a user installer. The reference build `w49-r5u9d` was installed on both units this
  way (12-06); its panel check also passes with the tablet in portrait. Unit 2's speaker calibration files are taken from its own
  persist backup and placed on the ESP; they are not in the repository.
- Changes: [CHANGELOG.en.md](../CHANGELOG.en.md); this release: [release-notes/v0.2.0-dp2.en.md](release-notes/v0.2.0-dp2.en.md).

## Recover

Least invasive first (SKILL §5.3, [persistent-boot.md](persistent-boot.md) §7):

- **Where the backups are:** the Ubuntu installer's full partition + GPT backup (on your own external disk); this project's
  per-write region backups in `PIANO_BACKUP_DIR`; session state in `out/persistent/<serial>/`.
- **Won't boot / hang / panic:** the boot guard returns to ABL fastboot within 180 s; or hold power + volume-down for 15-20 s. From
  ABL every RAM image boots as before, and a RAM image's own payload wins over the ESP on the disk.
- **Interrupted install:** do not retry the same write. Enter fastboot, look at the state read-only with
  `maint-session.py --serial SERIAL --dry-run maint-boot map maint-exit`, then undo the step from its verified backup with
  `maint-session.py rollback boot-a | esp | store | gpt` (each rollback is read back). Exit code 3 from `maint-session.py` is a
  protective hold: find out the state before going on.
- **Back to Android:** from ABL, the Ubuntu release's `tools/piano-switch.py` with **your own** `android-set` writes the slot-A
  Android boot set back (the Android row of [persistent-boot.md](persistent-boot.md) §7). This project never touches `userdata`,
  `super` or `metadata`. Android is also the charging path when macOS's off-mode charging is not available.
- **Multi-OS switching:** the boot selector on `boot_a` picks the system at power-on; back to Android with `piano-switch.py`
  as above, back to macOS with the same tool and the macOS boot set, then `maint-session.py ... slot-success-crc` fixes the slot
  flag (persistent-boot.md §7).
- **Factory:** restore your own full backup from the maintenance image. Never `flash_all_lock`.

## Known issues

- Everything under "Not yet in place": four non-public build inputs, disk install on the reference units only, no Linux build
  host, no direct stock-Android install path.
- Only the 512 GB and 1 TB models on HyperOS OS3.0.303.0 (slot A) are covered; other regions/firmware use a different Wi-Fi
  `board.bin` (G11).
- The firmware (FD) build is not bit-reproducible (EDK II timestamps); identify it by its hash (G9).
- Going back to Android and the maintenance image depend on the Ubuntu port's v1.1.0 release.
- USB host does not work yet (USB keyboards, mice and hubs fail to enumerate; in progress) and external displays are not
  supported. Use the keyboard cover or the on-screen keyboard during install and recovery, not a USB keyboard.
- System-level issues (Bluetooth pairing, sleep, charging, on-screen keyboard, IR, …): [release notes](release-notes/v0.2.0-dp2.en.md) and
  [known-issues.md](known-issues.md).

**Reporting a problem:** use the GitHub issue forms (build problem / boot report / device or feature report) with the release
tag, the step of this page, the exact command and the console capture; remove serial numbers, MAC addresses, calibration files,
keys and Wi-Fi network names before posting.
