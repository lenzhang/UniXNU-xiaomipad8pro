<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
<!-- Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
Origin: yzddmr6/onepluspad-2pro-macos docs/FAQ.en.md at 8ba1bacd308cd8c9f370867ffa0f331450a854c4
Piano adaptation. See upstream/NOTICE-full-guide-1227.md and ../LICENSES/BSD-2-Clause-Patent.txt. -->
# Piano installation questions

[简体中文](FAQ.md) · [Installation and recovery](INSTALL.en.md) · [Computer steps](BUILD.en.md) · [Known issues](known-issues.md)

## Slot A

**Why can Android start without the picker?** ABL chooses an Android boot slot before Piano can offer a system. The combined selector lives in `boot_a`. A boot from B skips it. With A active, a one-time request, persistent HyperOS default, charging or recovery can also select Android. Check [the boot flag](boot-flag.md) and [ABL variables](INSTALL.en.md#enter-bootloader-fastboot) before inferring damage.

**HyperOS is the default and macOS cannot be reached?** Up to `v1.3.2`, "Set Default and Restart" made every start go straight to HyperOS without the start menu, and HyperOS cannot change that setting itself. Either way back leaves your data alone:

- **Update to `v1.3.3` or newer (recommended).** With the tablet off, hold volume-down and power to enter Fastboot, connect the computer, run `install.cmd` or `./install.sh` from the new package and choose the update on the tablet. From then on every start shows the start menu with HyperOS preselected: within 3 seconds, tap the macOS icon, or choose macOS with the volume keys and confirm with the power button; if you do nothing, HyperOS starts. Versions newer than `v1.3.3` also take the arrow keys and Enter of the keyboard cover.
- **Only return to macOS.** Download [`back-to-macos.img`](https://github.com/lenzhang/UniXNU-xiaomipad8pro/releases/download/v1.3.2/back-to-macos.img), enter Fastboot the same way and run `fastboot boot back-to-macos.img`. The tablet restarts into macOS by itself, and macOS is the default again.

**The installer says HyperOS is in slot B?** An official update always goes to the slot that is not in use, so a tablet that has taken updates is often in slot B, and a dual boot needs it in slot A. The installer has written nothing at this point. Do this:

1. Go back to HyperOS: tap "Reboot to Android" when the error screen has it. Without that button, run `fastboot --set-active=b && fastboot reboot` on a computer with the tablet in Fastboot; if the script on the computer stopped, `fastboot reboot` is enough.
2. Install one official update in System update. Any update moves HyperOS to slot A; the full package is needed only when no update is offered.
3. After the restart, wait 5 minutes on the desktop with the screen on, then run the install script again.

macOS alone needs no move: run `install.cmd --fix-slot-a` or `./install.sh --fix-slot-a`; HyperOS will not start afterwards. If the script says that slot A holds an unfinished update, finish it first with steps 1 and 2 and do not switch slots yourself: the boot firmware in slot A may be only half written.

| Observation | What it means and what to do |
| --- | --- |
| B before installation | The A boot set may belong to another Android version. A manual slot flip cannot make the kernel, vendor boot and Android system match. Have the owner establish a supported, bootable stock A through the matching Xiaomi recovery procedure, boot it and recheck the variables. Without that procedure, stop. |
| B after installation, `slot-unbootable:a: yes` or a load error | Preserve both slots and the last receipts. Do not take an OTA, switch slots, erase `boot_a` or keep trying a rejected RAM image. Check the exact boot set and GPT with the maintainer. If RAM maintenance cannot start, stop before any write. |
| Bootable A but `slot-successful:a: no` | ABL may consume attempts. Record `slot-retry-count:a`. [abl-check](../tooling/persist/maint-session.py) reports the missing mark. The daily updater requires success. For a qualified maintenance repair, `slot-success-crc` uses the saved ABL state, mapped and backed-up boot image and verified GPT. It sets bit 54 of the LUN 4 `boot_a` entry and recomputes checksums in both copies with readback. Recheck in ABL. It cannot fix a bad image or activate A. |

**What if the screen goes dark?** The [pre-XNU guard](../firmware/selector/bootguard_sdam.h) can select a valid rollback entry after a failed primary, then stop the loop in fastboot or power off. The [installed XNU guard](boot-guard.md) can also retry an early failed health decision. A panic or watchdog bite may go directly to ABL. Neither mechanism restores personal data. Keep the last observed stage and use [recovery](INSTALL.en.md#recover) instead of assuming a fixed wait or automatic recovery.

## Touch does nothing in the installer

The installation can be finished without it:

- The **volume keys** move to a button and the **power key** selects it; "Start installation" wants the power key held for 2 seconds. A short press does not switch the tablet off; do not hold it much longer.
- Or connect a USB mouse. If that needs the port the computer is on, unplug the computer only after the files have been copied.

When the installer finds that touch does not work, every page says so in one line at the top right. The number at its end is the reason:

| Number | Reason |
| --- | --- |
| T1 | No touch controller was found |
| T2 | HyperOS's `odm` partition has no touch firmware for this panel, in either slot |
| T3 | The touch program ends as soon as it starts, three times in a row |
| T4 | The controller sends nothing, also after its firmware was loaded again twice |
| T5 | There is data but no finger in it; water, a film or an object on the glass does this too, so dry it first |
| T6 | There has been no touch device for 15 seconds |
| T7 | Not one touch since the start, while the keys are being used or a page has waited for a minute |

**To give us the log**: leave the tablet on the installer's page with the computer connected and run `install.cmd` (or `./install.sh`) again; `install.cmd --log` does nothing else. The script changes nothing on the tablet and saves the log beside itself as `installer-log-DATE-TIME.txt`. It has no serial number, network name, address, account or password. It works with the installers of `v1.3.6` and `v1.3.7` too, with less in it. After an ordinary start of the installer the script saves one by itself once the files are copied.

## Backups

| Keep off the tablet | What it can recover |
| --- | --- |
| Personal files from **each** OS, including shared storage | Unlocking, shrinking Android, fresh pool creation and a factory restore can all lose files. Open sample files from the copy before proceeding. |
| Immutable original GPTs, partition images, manifest, checksums and known stock boot set | [backup-partitions.sh](../tooling/persist/backup-partitions.sh) skips `userdata` and whole-LUN nodes. When present its `android-set` is copied from `boot_b`, `init_boot_b` and `vendor_boot_b`. Check provenance and compatibility with the stock system on this unit. Preserve the original slot A files separately. An installed selector backup cannot stand in for stock Android. |
| Private identity, AVB key, calibration, profile, old and new sealed kits, seed, trust, deployment and run folders | Reproduce or undo a specific release on this unit. Keep separate protected copies of the originals. Never publish these materials. |
| Verified matched Data and ESP backups | A store restore rewinds everything to the backup point. Keep later files separately. An ESP backup alone cannot recover Data. |

### Can I use Time Machine?

Treat **Time Machine** as an additional macOS file backup. A full Piano backup and restore is unqualified. Try a compatible Mac or NAS Time Machine destination over SMB on a trusted LAN. Save an expendable file, back it up, change it, restore the earlier copy and compare it. Keep an independent copy. USB host storage is not a dependable recovery path on the [reference build](../README.en.md).

After losing macOS, first recover a working Piano system and matching boot chain. Then try Migration Assistant for accounts, applications, settings and files, or restore individual files. Time Machine does not rebuild this system, the ESP, GPT, Android, Linux, firmware or per-unit signing material. Back up even when an update intends to keep Data.

## Android

For one boot choose HyperOS in [Startup Disk or the picker](switch-apple-ui.md) where configured. For a damaged selector, the [companion switch procedure](persistent-boot.md#7-roll-back-least-invasive-first) uses the Ubuntu release's `tools/piano-switch.py` in ABL. It replaces the slot A boot set. Use only the unit's verified, matching stock triplet and save its current macOS triplet as the inverse rollback set. Verify the target, both sets and explicit consent first. Returning to Piano needs its matching set, slot-success check and a cold boot.

Factory recovery is a separate operation using the original full backup and matching maintenance procedure. Restoring only the partition table will not undo Android's reformat. If the stock set, original geometry or device identity is uncertain, preserve the evidence and stop. Never relock a modified device.

## Cover keys

On the desktop use **Command+C** and **Command+V**. With the attached Xiaomi cover open, press the key that lights ⌘ in Keyboard Viewer. With standard HID mapping that is GUI (often the Win key), Alt is Option (⌥) and Ctrl is Control. Try copying a word in TextEdit first. Do not guess a printed key from the position beside the space bar.

To swap Command and Option, open System Settings → Keyboard → Keyboard Shortcuts → Modifier Keys. Select the attached cover, record the original assignments, change those two and test. To undo, restore the recorded assignments on that same keyboard. If it is absent, reseat the open cover and use the [on-screen keyboard](on-screen-keyboard.md) while checking it. Avoid changing every keyboard.

[PianoKeyboard](../package/PianoKeyboard/PianoKeyboard.cpp) exposes an I2C keyboard over the contacts ([HID IDs](../package/PianoKeyboard/HidDescriptors.h) `0x1af4:0x504b`, page 1, usage 6). [Wn8030Piano.h](../package/PianoKeyboard/Wn8030Piano.h) passes modifier bits through, with an optional right-Control function row. Detached Bluetooth operation of this cover is unverified. A separately paired Bluetooth keyboard has its own mappings. For firmware controls see [Switch systems](INSTALL.en.md#switch-systems).

## How do I type and take a screenshot without a keyboard

Tap a text field with a finger or the pen and the on-screen keyboard (`PianoTouchKeyboard`) rises; on the lock screen and at the login window it is always there, at the top of the screen (not on the touch lock's page for the PIN or the pattern, where "使用系统密码", the system password, brings it). A click with a mouse does not raise it, and the keyboard icon in the menu bar opens or hides it at any time. If it should not come up by itself: in Piano Monitor's panel tap "Keyboard" and choose "Only from the keyboard icon in the menu bar"; where the lock screen or the login window asks for a password, the keyboard is there all the same. In landscape, hold the hide key at the bottom right to split the keyboard into two thumb halves, and hold it again to join them.

Press the power key and the volume-down key beside it together, briefly, for a picture of the whole screen, as ⇧⌘3 does.

The system's own Accessibility Keyboard is up to you: on the desktop in System Settings → Accessibility → Keyboard, at the login window in its accessibility menu.

## Text looks a little blurry

- Choose "1600 × 1068" (the default) in System Settings → Displays. Only at this size is one pixel of the picture one point of the panel, which is the sharpest. Every other size is scaled and a little softer, as on a real Mac.
- With "Show all resolutions" on, the entries marked "(low resolution)" are clearly blurry. Do not choose them.
- Only one app is blurry: in an iPad app, choose Settings → General → Window Size → "Larger (default)"; set a remote desktop to this tablet's own size or turn Retina/HiDPI on; put a web page back to 100 % (Command-0). A very old app has no sharp picture of its own until it is updated.
