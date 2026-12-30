# Boot flag: SDAM 0x7100 byte 0x49, protocol v2

One byte selects the next or the persistent boot OS among macOS, Android (HyperOS) and Ubuntu on piano's combined
boot_a. The codec is `firmware/selector/bootflag.h` (read-only spec here); the shell CLI is
[bootflag.sh](../tooling/switch/bootflag.sh) and the platform wrappers are
[piano-boot (Android)](../tooling/android/piano-boot/piano-boot) and
`tooling/ubuntu/piano-boot/piano-boot` (Ubuntu). [Switcher UI](switch-apple-ui.md).

## The cell

PMIC SID 0 SDAM `0x7100` (`PPID 0x071`), offset `0x49`, between ABL's restart reason (`0x48`) and the pre-XNU
boot-guard byte (`0x4A`, [bootguard_sdam.h](../firmware/selector/bootguard_sdam.h)). It went live with the
v13.1y12u switcher install after the read-only survey showed `0x00` across boots.

## Values (v2; v1 values keep their meaning byte for byte)

| Byte | Meaning |
| --- | --- |
| `0x00` | baseline: nothing pending, default macOS (also the stored form of "default macOS, no one-shot") |
| `0xA0 \| bits` | v1 family, frozen, honoured as input, never written by a v2 writer; ours = `0xA1`, `0xA2`, `0xA4`, `0xA5`, `0xA6`; `0xA3`/`0xA7` (both ONCE bits) stay foreign |
| `0xE0 \| bits` | v2 family, what every writer stores: bits 1:0 ONCE field (0 none, 1 Android, 2 macOS, 3 Ubuntu), bits 3:2 DEFAULT field (0 macOS, 1 Android, 2 Ubuntu, 3 Windows reserved); stored as `0x00` when both fields are none/macOS, else `0xE0 \| once \| default << 2` |
| `0xB0 \| default << 2` | once maintenance: the next boot starts the ESP's `maint-linux` entry without the picker, then the DEFAULT field stands again ([tablet-update.md](tablet-update.md)) |
| anything else | foreign: never written by any of our writers; the selector boots macOS |

A v1 selector reads a v2 byte as foreign and boots macOS without writing (fail-safe); a v2 selector honours both
families, so a byte written before a firmware update still works.

## Requests (the writer-side API)

| # | Request | Effect |
| --- | --- | --- |
| 1 | `once-android` | next boot Android (replaces any pending one-shot) |
| 2 | `once-macos` | next boot macOS |
| 3 | `once-clear` | drop a pending one-shot |
| 4 | `default-android` | persistent default Android: every start shows the start menu with HyperOS preselected ([below](#default-android-w-425)) |
| 5 | `default-macos` | persistent default macOS (the factory state) |
| 6 | `reset` | everything back to `0x00` |
| 7 | `once-ubuntu` | next boot Ubuntu |
| 8 | `default-ubuntu` | persistent default Ubuntu |
| 9 | `once-windows` | reserved; refused everywhere (no writer may emit it — see below) |
| 10 | `default-windows` | reserved; refused everywhere (no writer may emit it — see below) |
| 11 | `once-maintenance` | next boot the maintenance Linux; written by `piano-update` on macOS. A selector without it reads the byte as foreign and boots macOS |

## Decision (2026-12-01, selector merge): Windows never rides the flag

With the Windows tile merged ([windows-picker.md](windows-picker.md)), requests 9/10 and the v2 DEFAULT
code 3 stay reserved and REFUSED: `piano_bootflag_apply` rejects them, every writer (FD menu actions,
macOS sysctl requests 1..8 and 11, `bootflag.sh`, both `piano-boot` wrappers, the tools' Default Boot OS
cycler) refuses to emit them, and no flag writer may emit them until a lane explicitly re-opens this.
Windows is launched only from the picker tile — the tile's own detection already answers "is Windows
there?", a flag would add a second source of truth the selector cannot act on (it boots the FD, not
bootmgfw), and a stale once-windows byte would dead-end a fastboot-booted FD. The selector still
treats a hand-written Windows DEFAULT code as macOS (fail-safe).

## Who writes

- The FD menu: the picker's `android` action entry and the macOS/Ubuntu paths, which check ownership before
  writing and verify by reading back ([menu-actions patch](../firmware/patches/unixnu/0003-UniXNULib-piano-boot-flag-menu-actions.patch)).
- macOS: the kext sysctl `machdep.piano_bootflag`, gated by the boot argument `piano-bootflag-write=1`
  (default off, [PianoBootFlagSdam.h](../package/include/PianoBootFlagSdam.h)).
- Android and Ubuntu: `piano-boot` / `bootflag.sh` through the kernel's qcom-sdam nvmem node (`CONFIG_NVMEM_QCOM_SDAM`;
  no raw `/dev/spmi` fallback — the kernel's SPMI framework owns the arbiter, raw writes would race it, [spmi-lock](spmi-lock.md)).
  Stock HyperOS 3 (GKI 6.6.77) exposes those nodes with size 0: there `bootflag.sh` only READS (SPMI regmap debugfs) and
  refuses every write with exit 4 — Android cannot set the flag on the stock kernel (pad1, 2026-12-05).
- The pre-UEFI [selector](../firmware/selector/selector.c) itself, only when consuming a one-shot.

A writer only writes over `0x00` or one of our values, then reads the byte back; a byte that is not ours is never
written (the CLI exits 3).

## Who clears

The pre-UEFI selector is the only clearer of ONCE bits: it consumes a one-shot (writes the default-only byte and
reads it back) before it jumps; if that write or its read-back fails it boots macOS. DEFAULT bits persist until a
writer changes them. Whenever nothing is pending the byte is back at `0x00`. The FD's picker learns the macOS/Ubuntu
choice from the selector's decision record, not from the byte — the one-shot is already consumed when the picker runs.

## Boot-guard interaction

The guard counts failed pre-XNU macOS attempts in `0x4A` and may halt to fastboot/shutdown; it never touches `0x49`.
A default-Ubuntu boot is not an XNU entry, so a broken Ubuntu install cannot trip the guard. The escape from a bad
Ubuntu default is vol-up at the next selector pass (Ubuntu's flip pair is macOS) or a writer on any OS clearing the
flag. [Boot guard](boot-guard.md).

## The selector's decision (order)

1. Guards: not EL1 with the MMU off, ABL's recovery/off-mode-charging bootmode, or no UEFI payload → stock.
2. Volume-down held → ABL fastboot (a second road; ABL's own vol-down at power-on runs before us, unchanged).
3. The flag unreadable or foreign → macOS, nothing written (vol-up still reaches Android).
4. The ONCE field picks the system, else the DEFAULT field (the reserved Windows code falls back to macOS);
   vol-up overrides with the flip pair Android↔macOS and Ubuntu→macOS.
5. A one-shot is consumed (written back without it); if the write fails → macOS.

A one-shot Android (and vol-up from macOS) starts the stock kernel at once. A **default** Android does not: it goes to the FD's start menu.

## Default Android (W-425)

Stock HyperOS cannot write the flag, so a default that skipped the menu had no way back on the tablet. It now takes this road:

1. DEFAULT = Android and no one-shot: the selector starts the FD, and its decision record names target 6 (`PIANO_TARGET_ANDROID_MENU`). Target 1
   still means "the stock kernel, now".
2. The FD's menu preselects the ESP's `android` action. It keeps the ESP's countdown; a `timeout = 0` becomes 3 seconds. A key stops the
   countdown; volume keys choose another system, power confirms. After 15 seconds without a key the countdown starts again.
3. With no key pressed the action runs: it writes `once-android` (`0xE5`), reads it back, disarms the pre-XNU guard (its restart reason
   would stop ABL in fastboot, W-431) and restarts. The selector consumes the one-shot (the
   byte is `0xE4` again) and starts the stock kernel directly. The next start shows the menu again. A cold start of HyperOS therefore
   passes the selector twice.

Guards come first, so recovery, off-mode charging and Android's own restarts to recovery or the bootloader never see the menu. An ordinary
restart from within HyperOS does.

| Failure | Result |
| --- | --- |
| The menu cannot write or verify `once-android` | no restart; the entry counts as failed and the menu falls back to macOS |
| The selector cannot clear the one-shot | the menu with a notice, then macOS |
| No `android` entry on the ESP | the menu with a notice, then macOS |
| The FD is missing from `boot_a` | the stock kernel (guard 1) |

The selector and the FD are installed together in `boot_a`. Mixed pairs, by the code of both sides:

- **Old FD, new selector**: the old FD does not know target 6 and treats the record as stale. It starts macOS as with no preference, and its
  menu has no HyperOS tile. HyperOS starts through `once-android` from macOS.
- **New FD, old selector**: a default Android starts the stock kernel at once, as before v1.3.3.

**Way back for v1.3.2 and older**: update from a computer, or `fastboot boot back-to-macos.img` ([FAQ](FAQ.en.md#slot-a)). Volume-up belongs to the
selector's own pass and is not a way back to recommend: held at power-on together with power it opens Mi Recovery, which offers to wipe the data.

## Zero-write tablet test plan (needs the tablet; not run in this lane)

pad1's installed selector lineage is the locally AVB-signed selector `boot_a` (`ef51f723…`) running the installed
ESP `v13.1y12u` (`490164bd…`) ([three-partition deployment](uefi-switch-y12t-rebase.md#installed-three-partition-deployment-2026-11-27-owner-1038));
the read-only `sdam-a0` survey confirmed `machdep.piano_bootflag=0` and the SDAM `0x49 = 00` baseline
([daily1](results-2026-11-27.md#v131y12u-daily1-2026-11-27)). Every leg uses `fastboot boot` of the new cand-osswitch
selector: zero flash writes.

- (a) Baseline: `machdep.piano_sdam_survey` reads flag `0x49 = 0x00` across 3 boots (already qualified, cited above).
- (b) `0xE3` (once-ubuntu): write it via the macOS sysctl with `piano-bootflag-write=1`, RAM-boot the new selector: it
  honours the byte, boots the FD with a Ubuntu picker preference, and the decision record at `0xD7FFF000` is readable
  (`r[3] target=4`, `r[5]` shows the one-shot consumed back to `0x00`).
- (c) `0xE8` (default-ubuntu): write via the same sysctl; the value persists across two RAM boots (byte stays `0xE8`,
  both land Ubuntu by default); a `default-macos` request then resets it to `0x00`.
- (d) Android leg: `su -c piano-boot once-android` writes `0xE1`; RAM-boot lands in Android; the byte is consumed back
  to `0x00`.
- (e) Negative: hand-write a foreign byte (`0xB1`): no writer touches it and the selector boots macOS.
