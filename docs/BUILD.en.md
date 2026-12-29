<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
<!-- Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
Origin: yzddmr6/onepluspad-2pro-macos docs/BUILD.en.md at 8ba1bacd308cd8c9f370867ffa0f331450a854c4
Piano adaptation. See upstream/NOTICE-full-guide-1227.md and ../LICENSES/BSD-2-Clause-Patent.txt. -->
# Piano from a computer

[简体中文](BUILD.md) · [Choose an operation](INSTALL.en.md) · [First install](#first-install) · [Daily update](#daily-update) · [Interruption](#interruption)

Examples are individual steps from the checkout root, for an authorized operator. **Do not paste a whole section.** Replace uppercase placeholders with actual values each time and quote paths containing spaces. `SERIAL` is the exact ABL serial (lowercase for the identity directory), `PROFILE` the absolute private profile path. Keep one unit per workspace. Keep an attached Terminal and private logs. Wait for each exit status. Silent hashing, downloads, APFS assembly, readback and reboot can take time.

## Host

Use a clean checkout at the exact commit recorded by the release. Save its ID, [lock](../unixnu.lock), [pins](../tooling/repro/pins.json) and asset checksums with the kit. Set `UNIXNU_RESEARCH` to the same private dependency directory in every build shell. The [host check](../tooling/repro/check-host.sh) targets Apple silicon, full Xcode with macOS and iOS SDKs, Python 3.11+, Homebrew tools and about 90 GiB for building, plus separate space for backups. Tested toolchain examples are macOS 27.2.1 and Xcode 27.2. Linux host work is incomplete.

```sh
bash tooling/repro/check-host.sh
python3 scripts/fetch-pins.py --dry-run
python3 scripts/fetch-pins.py
```

Resolve `FAIL` before building. Review `WARN` and supply the `GAP` inputs for each selected stage even with `0 FAIL`. The owner handles installation of tools and privileged prompts. Use platform-tools for the tablet and allow the attached session to reach its USB network. No security settings need changing for these checks.

| Required input | Source and check |
| --- | --- |
| Apple system, kernel and SDK inputs | [Build recipe](building.md), [standalone kernel inputs](ci.md#phase-3-standalone-kernel-build). Obtain IPSW members and AEA keys from Apple. Supply `K27_KDK_HEADERS`, `K27_KEXT_HEADERS` and `LD_CLASSIC` with trusted SHA-256 values. Keep separate `K273_INPUTS` per `K273_PINS`. |
| RAM maintenance and DTB | [Companion Ubuntu port](https://github.com/yzddmr6/xiaomipad-8pro-mainline), `piano-ubuntu-v1.1.0-boot.zip` checked with `SHA256SUMS.assets`. Set `PIANO_V110` to the unpacked directory. [boot-dtb.py](../tooling/repro/boot-dtb.py) checks both the maintenance image and its DTB. |
| Desktop and Data | [Metal inputs](directmetal-directinfer.md), matching `K273_BASE_TRUST` and clean `K273_SEED` with verified digests. For updates retain the installed seed byte for byte, its binding, trust and UUIDs. A new seed can leave you looking at volatile Data. |
| Hardware and identity | [Unit pack](install-per-unit.md) for private stock records, own AVB key and boot profile, Wi-Fi and Bluetooth addresses, touch, sensors, speaker protection and vendor inputs. Confirm region, language, time zone, administrator and login policy for this seed. Never borrow a seed or a signing key. |

## Layout

Gather stock records **before** repartitioning. Use the companion backup procedure and retain the original GPTs. Substitute `CAPTURES` and `STOCK` with those private directories. The [offline detector](../tooling/repro/detect-unit.py) needs captures from different modes. ABL reports the boot variables, Android supplies properties and memory, and the stock GPT supplies the actual sector count.

```sh
python3 tooling/repro/detect-unit.py --no-device --getvar CAPTURES/getvar-all.txt --getprop CAPTURES/getprop.txt --meminfo CAPTURES/meminfo.txt --gpt-head STOCK/sda-gpt-head.bin --out PROFILE
```

Require `verdict: OK`. Exit 2 can still leave a `REFUSED` file. Correct the reported serial, fingerprint, geometry, battery or capture issue at its source. Check active slot independently. Complete `stock_gpt.head_sha256` from the whole head and `stock_gpt.tail_sha256` from the last five 4 KiB blocks of the six-block tail as in the unit pack. Never replace the original pins with post-write measurements.

[Automatic sizing](../tooling/persist/layout_pad2.py) uses `full-disk-macos` below 160 GiB usable (Android plus macOS), otherwise `triple-os`. The default reserves a 2 GiB ESP and at least a 2 GiB tail. Android gets roughly one eighth rounded to a power of two within 16–128 GiB. Read the actual `macos_data` pool, seed, optional `linux_rootfs` and `shared_data` sizes from the plan. Account for any Windows reservation. For custom sizes use the [explicit spec](../tooling/persist/pad2-triple-os.template.json) and regenerate the profile with the planner's `--triple-os` and `--json` options. Recheck all extents after a change. Keep an existing [recorded table](../tooling/persist/unit_profile.py) intact. The older `size-rule` names are unsuitable for a fresh install.

## RAM preview

For a **new** identity only, create it once and back it up. Set `PIANO_HW_SERIAL` to the matching hardware serial. Confirm [the builder](../tooling/k27/build-native-image.sh) passes `--unit-identity`. Missing identity can silently use old shared values.

```sh
python3 tooling/identity/gen-unit-identity.py "$HOME/.config/piano/SERIAL/mac-identity.toml"
```

Review the [build stages](../tooling/repro/fetch-and-build.sh) first. Dry run still probes the host. After input verification build locally, then verify the outputs. The standard RAM path uses `PIANO_DATA_PERSIST=0`. Check the intended root partition against this layout. An old split-root recipe cannot describe an installed APFS pool.

For the verifier, put a copy of that same pinned maintenance image at `out/inputs/ubuntu-boot-ram-maintenance.img`. The DTB extractor writes only the DTB. The examples use the standard bundled FD and ADT. With a sensor pack, use the emitted `piano-k27-addon.adt` in the RAM window check. Match every path to the actual build record.

```sh
bash tooling/repro/fetch-and-build.sh --dry-run
bash tooling/repro/fetch-and-build.sh host inputs systemos root
bash tooling/repro/fetch-and-build.sh kernel fd image
bash tooling/repro/fetch-and-build.sh --check
python3 tooling/k27/check-piano-bootargs-kc.py --kc out/k27/kc-k27-native.bin
python3 tooling/adt/check-ram-window.py --adt out/adt/piano-k27.adt --kc out/k27/kc-k27-native.bin --fd out/fd/piano-uefi-A-bundled.fd
python3 tooling/bootimg/verify-ram-images.py out/ram/build-A-bundled.json
```

Require successful exits, matching pinned inputs, root manifest, compatible FD, ADT and KC, and the intended effective RAM arguments in the [image record](../tooling/bootimg/verify-ram-images.py). For a failed download or hash, check connectivity, free space and selected pins. Preserve the failed stage log, correct the input and repeat that stage before using its output.

At [ABL](INSTALL.en.md#enter-bootloader-fastboot), recheck the target and prepare an authorized console capture. Only for the verified volatile image, with consent to reboot, use these commands separately.

```sh
python3 tooling/persist/maint-session.py --serial SERIAL --profile PROFILE abl-check
fastboot -s SERIAL boot out/ram/boot-piano-macos-ram-A-bundled.img
```

Follow DarwinBoot → XNU → `NativeRamBlock` and the selected root. Without the matching disk root expect a wait and the RAM test's configured reset. With one, check [the desktop](INSTALL.en.md#first-boot). A failed handoff, unexpected memory plan or persistent write request stops qualification. Preserve the console. For a new public unit stop here.

## First install

**Qualified stock profile and complete private kit only.** [install-pad2.sh](../tooling/persist/install-pad2.sh) is a staged maintainer caller. It has no global preview or automatic resume. Its default state is `out/persistent/SERIAL`. Set `PIANO_BACKUP_DIR` to separate protected storage. Use the same profile and output directory throughout. Keep every `runs/<time>-<stage>/run.log` and `session/`. Check each stage's `DONE` and its actual evidence.

1. In ABL run `detect`. For `backup` the owner returns to Android with authorized privileged ADB access. The [backup tool](../tooling/persist/backup-partitions.sh) reads partitions and GPTs. Check `manifest.json`, `SHA256SUMS.txt`, GPT pins and [what is excluded](FAQ.en.md#backups). Preserve the original set even on subsequent runs.

```sh
bash tooling/persist/install-pad2.sh -s SERIAL --profile PROFILE detect
bash tooling/persist/install-pad2.sh -s SERIAL --profile PROFILE backup
```

2. Offline, `build` uses the newest backup for that serial. Verify which set it picked. Stage the unit's pool ESP and JSON, `boot.json` and its signed selector, matching pool pages, runs and bitmap as needed, and only the intended optional `shared-data.img` and `root.ext4`. Review `pad2-write-plan.txt` and recheck the JSON with `PLAN` set to the emitted `pad2-write-plan.json`.

```sh
bash tooling/persist/install-pad2.sh -s SERIAL --profile PROFILE build
python3 tooling/persist/write-plan-pad2.py --profile PROFILE --check PLAN
```

The [plan check](../tooling/persist/write-plan-pad2.py) checks layout, ESP arguments and write bounds. `build: PASS` can include `MISSING`. Require `READY` for planned writes, compare [the live map](#inspect), confirm the unit signature, loader window, backup hashes and rollback set. **Before any write**, show the owner the exact extents, filesystems to be lost and preserved, and obtain explicit consent. Keep firmware, calibration, slot B and Android system partitions out of the write plan.

3. From ABL, `gpt` enters RAM maintenance, maps and backs up, writes the LUN 0 backup GPT then primary, checks them and exits. Check readback. The `android` stage checks the resized partition in ABL. Despite its completion message, the operator must separately boot Android once, observe the new setup after `userdata` reformats, then return to ABL.

```sh
bash tooling/persist/install-pad2.sh -s SERIAL --profile PROFILE gpt
bash tooling/persist/install-pad2.sh -s SERIAL --profile PROFILE android
```

4. Recheck ABL and the approved plan. `system` writes optional Linux root, fresh pool (header and bitmap last), optional shared volume, then `boot_a` **before** ESP for loader compatibility. It checks the result and handles a missing success bit through maintenance. Verify actual slot state separately. After an attended [first boot](INSTALL.en.md#first-boot), return to ABL for `verify`. This runs `map check` and prints reminders. Confirm what actually mounted. Finish a successful maintenance session with `maint-exit` and check ABL.

```sh
bash tooling/persist/install-pad2.sh -s SERIAL --profile PROFILE system
bash tooling/persist/install-pad2.sh -s SERIAL --profile PROFILE verify
python3 tooling/persist/maint-session.py --serial SERIAL --profile PROFILE maint-exit
```

## Daily update

For an installed, registered unit, use its sealed release instructions. Compare the current ledger, new ESP, desktop ABI, userland manifest, seed, trust and rollback generation privately. When using the [host pair journal](../tooling/persist/pair_journal.py), take both products from the same verified `current` generation. Host selection does not update the tablet.

[pad-install.sh](../tooling/w49-ultimate-installer/pad-install.sh) runs [pad_install.py](../tooling/w49-ultimate-installer/pad_install.py). `UNIT` is the registry label verified against the serial, `KIT` the directory with `esp.img`, checksum and record, `LAYER` the deployment directory with `deployment.tsv` and `INSTALLED` the prior build record. Follow the [private setup](../tooling/w49-ultimate-installer/README.md). The ABL preflight checks successful, bootable A, at least 3 retries and 3700 mV. Read the plan and get approval **before** this live invocation. There is no dry run. Omit the userland option only for a matching unchanged layer.

```sh
bash tooling/w49-ultimate-installer/pad-install.sh --pad UNIT --esp KIT --userland LAYER --expect-record INSTALLED
```

Save `Run folder` as `RUN`. The updater compares the live manifest via macOS or maintenance, records `install-intent.json`, backs up and verifies the ESP delta, then qualifies boots and userland. A deployment needs the next boot after `DEPLOYED`. Check `boot-*/outcome`, `PASS`, the expected digest in `install-complete.json` and the [cold boot](INSTALL.en.md#first-boot). `PASS-PENDING-LOGIN` leaves session checks outstanding. Have the owner log in and complete the reported checks. Never supply passwords in a transcript.

## Inspect

At ABL, with the matching state, use [maint-session.py](../tooling/persist/maint-session.py). The first command sends nothing, even if it prints a map command. Read any host failures above `done (dry run: nothing was sent)`. The second actually boots maintenance, checks unmounted storage and both GPTs against the profile, then returns to ABL on success. It can update local records. Get consent for the reboot first.

```sh
python3 tooling/persist/maint-session.py --serial SERIAL --profile PROFILE --dry-run maint-boot map maint-exit
python3 tooling/persist/maint-session.py --serial SERIAL --profile PROFILE maint-boot map maint-exit
```

If already in maintenance, use `maint-attach` in place of `maint-boot` after identifying the session. A `STOPPED` (exit 3) can leave the tablet there. Keep any `HOLD`, logs and backups. Confirm the actual state before exiting or power cycling. Never run two writers.

### Read the stop message

| Message or observation | What to check |
| --- | --- |
| `no base trust bundle` or `no Data seed` | Supply the private inputs for this build. Never create an empty file to clear a check. |
| `no manifest.json` or `the stock sda bins differ` | Incomplete backup or wrong profile. Preserve the set, check serial and original GPT pins. The backup tool can recheck completed files in the same directory. The staged caller starts a new timestamped directory. |
| `install writes are on HOLD` or `another maintenance session is active` | Keep the state and consult the operator responsible for the current session. The session file is `session/state.json`. |
| `Slot A must be current, successful and bootable` | Read [slot A](FAQ.en.md#slot-a). Charging can resolve a battery refusal but cannot repair a slot. |
| `Pre-write return could not be verified` | The updater attempted to return from maintenance before writing. Check the actual boot and `prewrite-return-ssh.log`. A disconnected session does not prove a reboot. |
| `Missing verified ESP write` or `Install intent differs from the verified write` | Keep `esp-install.log`, `esp-install.stdout`, the original kit and intent. Check the serial, new and backup digests and actual readback. Do not edit a receipt. |
| `Resume requires the original installer launcher` | Reopen the same release with its original bindings and deployment. Do not substitute the generic launcher for a packaged command. |

A live maintenance write checks the recovery source, flushes the write, drops cached pages and compares the region read back from storage. A failed comparison is a stop. The host closes its transfer server and session lock on exit. It can still take an explicit maintenance exit to return the tablet to ABL.

## Interruption

| Last evidence | Decision |
| --- | --- |
| No write started | Resolve power, cable, permissions, disk space, profile or input mismatch. Recheck the plan and target. |
| GPT or initial system write began | No generic resume. Compare both GPTs, boot and ESP with saved records. With incomplete tables or an unverified write, stop and escalate before rebooting. Keep the same session. |
| Daily ESP write started | `ESP_WRITE_STARTED` alone cannot establish success. Locate `ESP_WRITE_OK` or a verified readback and the [receipts](../tooling/w49-ultimate-installer/pad_resume.py). With an unknown generation stop. |
| Verified new ESP, old userland or late boot | Inspect the original intent, deployment and boot identity. Follow the printed resume instruction for that run after approval. A GUI timeout alone cannot prove a dead system. |
| Failed candidate with verified predecessor | Use the original `rollback.json` or the writer's verified backup receipt. Follow the printed rollback action. Stop on missing backup, serial disagreement or a prior incomplete rollback. |

These are **alternatives**, each live. Use the original `RUN` and matching `UNIT`. Do not add a new kit or layer.

```sh
bash tooling/w49-ultimate-installer/pad-install.sh --pad UNIT --resume RUN
```

```sh
bash tooling/w49-ultimate-installer/pad-install.sh --pad UNIT --rollback RUN
```

The daily rollback records `rollback-started.json`, restores the verified ESP, then deploys and qualifies its matching userland across two boots. This invalidates resume of the failed candidate. If you see `Rollback incomplete. ESP restored and tablet parked in ABL fastboot`, keep it parked. Recover the checksum-bound deployment for the backup ESP, follow the recorded operator instruction for that original run and verify the layer before use. Never boot for daily use on the ESP readback alone.

Check rollback readback, compatible userland and GUI. `ROLLBACK OK, PENDING-LOGIN` still needs the owner. For a manual [trust transition](install-esp-v3.md#daily-update-and-rollback) restore the old layer while both are trusted before reverting the ESP.

For first-install damage the `rollback` stage lists choices. Restore only affected regions with verified backups. Observe the loader pair check, restoring ESP first if the old selector cannot load the new ESP. `rollback-store` clears the fresh header and bitmap and `rollback-shared` zeros filesystem metadata. Both destroy access to data. `rollback-gpt` goes last for a separately authorized full undo and cannot recover files. [Android and factory recovery](FAQ.en.md#android) · [Report a stop](INSTALL.en.md#recover)
