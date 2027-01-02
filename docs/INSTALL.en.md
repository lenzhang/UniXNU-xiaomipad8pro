<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
<!-- Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
Origin: yzddmr6/onepluspad-2pro-macos docs/INSTALL.en.md at 8ba1bacd308cd8c9f370867ffa0f331450a854c4
Piano adaptation. See upstream/NOTICE-full-guide-1227.md and ../LICENSES/BSD-2-Clause-Patent.txt. -->
# Install, upgrade and recover Piano

[简体中文](INSTALL.md) · [Guide for an assistant](AGENT-INSTALL.en.md) · [Computer procedure](BUILD.en.md) · [Recovery](#recover)

> [!CAUTION]
> **Disclaimer & Risk Warning: Flashing carries real risk — non-professionals should proceed with extreme caution!**
> This experimental open-source project is provided strictly **"AS IS" without warranty**. Unlocking the bootloader, modifying GPT partitions, and flashing boot images carry risks of **total data loss, unbootable hardware, or voided warranty**. Proceed only if you are experienced with Fastboot recovery; you assume all risks.

**Xiaomi Pad 8 Pro, `piano`, SM8750, native macOS 27.3.** Unlocking wipes the tablet. Changing the partition table can cost every system its files. Back up to another machine **before unlocking**. If a write stopped, start at [Recover](#recover) and keep the original run folder.

## Choose the operation

| What you want | Where to start | What can change |
| --- | --- | --- |
| Try it on your own unit | [Prepare](#prepare), then the [Mac and RAM preview](BUILD.en.md#ram-preview) | The preview boots a temporary payload with volatile Data. It does not install a desktop on disk. |
| First disk install | [Attended install](BUILD.en.md#first-install) with a qualified per-unit kit | Repartitioning shrinks Android. Its first boot reformats `userdata`. Fresh store and optional filesystem writes destroy prior contents. |
| Update a running installation | [Upgrade](#upgrade) | Keep layout, identity and owner Data. System components and files in the managed userland layer can change. |
| Repair or erase macOS | [Recover](#recover) | Restore the matching desktop pair first. Fresh provisioning loses macOS accounts and files. There is no general keep-Android-and-Linux reinstall command in this tree. |
| Use HyperOS or Ubuntu | [Switch systems](#switch-systems) | A boot choice leaves the layout in place. Returning to factory storage is separate and destructive. |

## Prepare

- Confirm the model in [board.toml](../board.toml) and the actual ABL product. The [reference configurations](../README.en.md) are 16 GB / 512 GB and 24 GB / 1 TB on HyperOS OS3.0.303.0. [Detection](../tooling/repro/detect-unit.py) also knows OS4.0.5. Recognition alone says nothing about a successful installation. Keep the unit's matching regional firmware and Wi-Fi data.
- Use the measured 4 KiB LUN 0 block count. The [layout planner](../tooling/persist/layout_pad2.py) covers 128 GB, 256 GB, 512 GB, 1 TB and 2 TB classes. The small layout omits Linux and shared space. See the [size decisions](BUILD.en.md#layout). The loader probes RAM. [16 GB](../tooling/adt/fixtures/16g-measured.json) and [24 GB](../tooling/adt/fixtures/24g-pad2-measured.json) are measured, [8 GB](../tooling/adt/fixtures/8g-inferred.json) and [12 GB](../tooling/adt/fixtures/12g-inferred.json) are inferred.
- Charge first. Use a direct USB-C data cable, reliable power and an attached Mac terminal. Keep the cable connected during host-controlled work. The owner handles Xiaomi unlock and any credential prompts privately. Prepare [the unit pack](install-per-unit.md), [backups](FAQ.en.md#backups) and the [Mac inputs](BUILD.en.md#host). The companion Ubuntu project supplies maintenance tools even if Ubuntu will never be a boot choice.

### Not yet in place (for new users)

This is a source preview. The public tree lacks a complete fresh-unit packager and the private seed, trust, signing and hardware inputs described in [Build](BUILD.en.md#host). Disk installation is qualified only on the reference units. For other units the public path ends at offline checks or, with complete inputs, a RAM preview. Do not use another unit's kit to continue.

### Enter bootloader fastboot

Outside a write, hold power and volume down together until the fastboot screen appears (about 15–20 s in the [Piano procedure](../skills/install-piano-macos/SKILL.md)). On the Mac, read the first column, substitute that same hardware serial for `SERIAL` each time, and read stderr too.

```sh
fastboot devices
fastboot -s SERIAL getvar product
fastboot -s SERIAL getvar is-userspace
fastboot -s SERIAL getvar unlocked
fastboot -s SERIAL getvar current-slot
fastboot -s SERIAL getvar slot-unbootable:a
fastboot -s SERIAL getvar slot-successful:a
fastboot -s SERIAL getvar slot-retry-count:a
fastboot -s SERIAL getvar battery-soc-ok
```

Expect `piano`, `is-userspace: no` (ABL), `unlocked: yes`, `current-slot: a`, `slot-unbootable:a: no` and `battery-soc-ok: yes`. With no device or an ambiguous identity, check cable, port and the selected unit. In fastbootd (`yes`), return to the bootloader and repeat. For a locked unit, stop before planning writes. [Slot success and retry count](FAQ.en.md#slot-a) matter separately. Never erase, flash, force the active slot or relock to clear an error.

## Install

1. **Computer.** Work through [host checks, profile and RAM boot](BUILD.en.md). Keep the old kit and all original backups. A RAM boot waiting for an absent root is a diagnostic result only.
2. **Computer and owner.** For a qualified fresh install, compare the actual write plan with the requested systems and sizes. Read the erase list aloud and get explicit approval for that plan. Follow [one stage at a time](BUILD.en.md#first-install), including the attended Android boot. An existing Ubuntu layout needs its own records. Never put a stock plan over it.
3. **Tablet.** In maintenance the tablet performs the writes under host control. Keep it powered through readback. After the verified selector and ESP are in place, start the installed macOS entry and [check the result](#first-boot). A Linux reservation alone contains no bootable Ubuntu.

## First boot

In Terminal on the **tablet**, compare the system to the selected build receipt. The [default pins](../tooling/repro/pins.json) describe 27.3 / 26C5035r. Keep the project revision and ESP digest separately.

```sh
sw_vers
sysctl machdep.piano_boot_guard
```

The [daily ESP](../tooling/persist/build-esp.py) normally arms the [boot guard](boot-guard.md) for a decision after 180 seconds **awake**. `armed` is pending. `healthy` normally means `launchd` ran and the CPU checks passed. A failed decision can reset to ABL. A timed RAM test can show `deferred`. Neither a countdown nor a healthy guard proves a usable desktop or a committed update.

The welcome guide opens on the first desktop, and its second page sets the lock screen: draw an unlock pattern and draw it again, choose a PIN of 4 to 8 digits instead, or tap **Later**. Setting one ends the automatic login: the lock screen and every restart then show this page first, and the Mac password keeps working. **Later** changes nothing; `Piano Monitor` › **Touch Lock** offers the same at any time. If you change the Mac password in System Settings afterwards, the lock screen says so and asks for the new password; then set the pattern or PIN again under **Touch Lock**.

Confirm the memory plan, expected pool and persistent Data (resumed state 2), correct owner, login window and responsive desktop. Check a saved file after a cold start, touch, [cover and shortcuts](FAQ.en.md#cover-keys), Wi-Fi, sound, charging and any installed companion systems. Use the account supplied with the private seed. Change any shared initial password locally and verify a working administrator before removing an account.

## Upgrade

Check the installed and target versions, free space, battery (at least 30% unplugged), network and backups first. `v1.2.1` (and the `v1.2.0+` series) provides the following upgrade paths:

1. **1-click single-flow wireless OTA (`v1.2.0+`, e.g. `v1.2.0 → v1.2.1`, recommended).** When `Piano Monitor` detects a newer GitHub Release (blue dot / `New Version…`), click **`Piano Monitor → All Settings → Updates → Install & Update`** directly (or run `sudo piano-update stage-system --restart`): running macOS heals any dirty FAT bit on the hidden `ESP` partition (`fsck_msdos -y`), pre-downloads and SHA-256-verifies packages into hidden `ESP`, updates ESP's resident installer in place, reboots once to upgrade offline without prompting for Wi-Fi, and deletes temporary archives automatically while keeping all user data and accounts. **Note for `v1.0.0` users:** Because the initial `1.0.0` resident UEFI installer lacked `androidboot.serialno` fallback on direct UEFI boots, upgrade from `v1.0.0` to `v1.2.1` by booting into **Fastboot (Power + Volume Down)**, running `install.cmd` / `./install.sh` from `UniXNU-piano-1.2.1-{windows,macos,linux}.zip`, and tapping **`Update to 1.2.1`** (100% lossless, permanently fixing wireless OTA for future releases). Users migrating from `v0.2.x` early dual-volume previews should back up macOS files first and choose **`Reinstall macOS`**.
2. **GPU driver pack (`DirectMetal`).** A newer driver comes with the full update above. `sudo piano-update install --pack directmetal --from <dir>` takes only a pack the tablet trusts at its start, refuses others unchanged, and needs a restart. `v1.3.1` and older lack this check: do not run it there. No desktop after a restart: [repair](directmetal-directinfer.md#no-desktop-after-a-pack).
3. **LAN server one-click `Restart and Update`.** After pairing once with `tooling/pipeline/serve` via `sudo /usr/local/bin/piano-update setup <UNIT> <URL>`, the **`Restart and Update`** button appears directly inside `Piano Monitor`, rebooting through maintenance Linux with 180-second desktop boot-guard rollback (see [tablet-update.md](tablet-update.md)).

| Tablet phase | What to do |
| --- | --- |
| Before restart | Compare the advertised version with your intended target. If Wi-Fi has no address, the publisher is unreachable, or there is too little space, resolve that first. Keep backups off the tablet. |
| Restart into maintenance | Follow the installed release's progress. Record the last completed phase on error. Do not power off during a write or launch a computer update over this transaction. |
| Return to the desktop | Check [first boot](#first-boot) and the updater's verdict. A pending candidate still needs confirmation by the installed health checks. If the previous version returned, retain its rollback set and the failed update record. If neither boots, use [recovery](#recover). |

**From the computer (maintainer pipeline).** Maintainers can still run the [registered unit update](BUILD.en.md#daily-update) with a matching sealed ESP and desktop to update the ESP and managed userland on the existing pool. For a different OS build, use a release that explicitly provides the matching system migration and preserves Data. Back up even for a preserving update; newer app libraries may no longer open after rolling back.

Avoid Apple Software Update and HyperOS OTA on the modified layout. Android can change the active slot or replace the boot chain. An update, a repair that preserves Data and a fresh install require separate decisions.

## Switch systems

In [the start menu](switch-apple-ui.md), choose a detected system with the volume keys, the arrow keys of the keyboard cover or a tap. After the keys, the power button or Enter confirms; a tap on an icon starts it at once. Options has Install or Repair, Restart and Shut Down. Install or Repair opens the installer on the tablet, without a computer: update or repair and keep your data, reinstall only macOS, or go back to the start menu. Opening it changes nothing, and it asks once more before it erases anything. A tablet with macOS only normally starts macOS without showing the menu: open the installer from `Piano Monitor → Install & Update`; the menu appears by itself when macOS did not start twice in a row. The keyboard cover works there after an installation or update with a version newer than `v1.3.3`. The selector runs before the picker. [Startup Disk and the boot flag](boot-flag.md) distinguish a one-time choice from the persistent default. Neither selects Android slot B. From `v1.3.3` on, a HyperOS default still shows the start menu first, with HyperOS preselected and 3 seconds to choose macOS; older versions go straight to HyperOS ([the way back to macOS](FAQ.en.md#slot-a)). An absent entry can mean missing files or an unconfigured target. Check the installed layout before changing anything. Do not depend on touch or a keyboard for recovery: volume-down + power, held for Fastboot, is the way that always works.

## Recover

| Symptom or goal | Next decision |
| --- | --- |
| Stuck, panic or no menu | Once writes have stopped, use [ABL](#enter-bootloader-fastboot). Check [slot A](FAQ.en.md#slot-a) even if Android starts. A known-good matching RAM payload takes precedence over the ESP. |
| Unknown state, reset or cable loss | Save the last stage and logs. [Inspect without a storage write](BUILD.en.md#inspect). A partial GPT, unknown boot set or failed readback requires the matching backups and maintainer assessment. |
| New desktop fails | For a tablet update check whether the previous version came back. For a computer update follow [resume or rollback](BUILD.en.md#interruption) with the original run. Never start a fresh install to complete a failed update. |
| macOS needs reinstalling | First recover the previous ESP and compatible userland. If fresh Data is necessary, export files first, confirm erasure and use only a qualified plan for this layout. Restore personal files after the system works. |
| Return to Android | Prefer a one-time HyperOS boot. If the installed boot chain must be replaced, see [Android versus factory restore](FAQ.en.md#android). |

When the installer stays on a page or touch does nothing in it, leave the tablet there with the computer connected and run `install.cmd` or `./install.sh` again: it saves a log without serial numbers ([how](FAQ.en.md#touch-does-nothing-in-the-installer)). Without a log a photo of the screen is enough: the version and the current step are at the bottom.

If blocked, report the source revision, OS build, route, last successful stage, exact redacted error, guard and slot state and whether readback completed. Keep the original logs locally. Remove serials, addresses, account details, keys, calibration, private paths and network names. Never attach images, partition dumps or the kit. [Source and licence](upstream/NOTICE-full-guide-1227.md)
