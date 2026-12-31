# Charging while switched off (W-516)

**Status: host tested only; no tablet has run it.** Tablet rows: §5.

A tablet switched off from macOS started macOS again as soon as a charger came. Now it shows HyperOS's charging picture, goes dark and
charges, as it does when HyperOS switched it off. Hold the power button to start as usual.

## 1. What starts the tablet, and who decides (read in ABL 3.0.303, `LinuxLoader`)

A charger always starts the hardware; the PMIC cannot charge "off". ABL then chooses between a normal start and stock's charging mode:

| Step | Where |
|---|---|
| The partition `charger` (LUN 0) has a header (magic `0x20240725`, version 2) and at offset `0x1000` the word `power_off_mode`. ABL reads it and **writes 2 back at every start** | `0x14678`-`0x149c8`, `0x14a70`-`0x14a90` |
| Charging mode only if the word was 1, the charger driver says "off-mode charging", and it is no recovery start | `0x14b80`-`0x14bf4` |
| "Off-mode charging": a charger is there, no warm reset, the power-on reason has a charger bit and neither the power button's nor a hard reset's | `ChargerExDxe` `0x18e0` |
| Then the kernel gets `bootmonitor.bootmode=poweroff_cg` and `androidboot.mode=charger` | `0x12eb4`, `0x16ef0` |

HyperOS writes the 1 when it is switched off. macOS never did, so ABL always chose a normal start. Our selector already hands
`poweroff_cg` to the stock kernel ([boot-flag.md](../boot-flag.md)), in every release so far: only the 1 was missing.

A restart, a start with the button and an update that continues cannot end in the charging mode: macOS writes the 1 only at a power-off,
ABL takes it back at the next start of any kind, and ABL itself refuses for a button or a reset.

## 2. Why HyperOS's own charging mode, and not one of ours

It starts Xiaomi's charger authentication (`batterysecret`), its thermal daemon and suspend with the screen off (its init files,
`on charger`): stock's full rate and stock's own limits. The start menu has no display timeout, no suspend and only the charge the
firmware set up. The maintenance system would need a charging mode, a picture and the authentication written anew. This way is one word in
one partition. It is also what [Project-SunUEFI](https://github.com/slwyts/Project-SunUEFI) (slwyts) does for Linux; their notes on the
stock modules gave the partition's meaning. No code of theirs is here (their patch is GPL-2.0-only).

## 3. What we do

1. **Installer** (`tooling/installer/off_charge.py`, at each installation and update): if slot A holds a whole HyperOS, by its own
   verification data, and `vendor_boot_a` belongs to it, the ESP gets `EFI/UniXNU/off-charge` with a checksum of slot B's table in
   `super`. Otherwise 0. Without this a tablet with no HyperOS left in slot A would end in fastboot when a charger comes.
2. **`piano-update boot`** hands the number to `machdep.native_ufs_off_charge` at each start of macOS.
3. **`NativeUfs`** (`OffCharge.h`) allows it for this start if the checksum still fits (an update of HyperOS rewrites that table first)
   and the partition `charger` has exactly the known form. At a power-off, never at a restart, it writes the 1 before the storage closes
   and reads it back. It can write that one block only. Any doubt or error: nothing is written, and a charger starts macOS as before.

To have a charger start macOS: `sudo touch /private/var/piano/start-on-charger`, then restart. Remove the file to go back.
`sysctl machdep.native_ufs_off_charge`: 0 off, any other number on.

## 4. Limits

- As before (a charger starts macOS): forced off with the button, switched off in the start menu or from Linux, or a crash. Also tablets
  without a whole HyperOS in slot A or with its verification off, and until the first update with the installer.
- HyperOS writes the 1 only when it is switched off with a charger connected; macOS writes it always, so that a charger connected later
  counts too.
- In the charging mode HyperOS's charge limit applies, not the one set in macOS.
- **Battery at 0 to 3 %**: macOS switches the tablet off in an orderly way at 3 % ([charging.md](charging.md)), which writes the 1. The
  next charger then charges it in the dark instead of starting macOS on an empty battery. Below the voltage ABL needs, the firmware
  charges first, as always; nothing here changes that.

## 5. To check on a tablet

Before the first row: note `sudo sysctl machdep.native_ufs_off_charge` after an update with the installer and one start (not 0).

| # | Who does what | What is read |
|---|---|---|
| 1 | Charger connected, Shut Down in macOS | charging picture, then dark; stays off for 10 minutes |
| 2 | Shut Down without a charger, connect one after a minute | as row 1 |
| 3 | In that state: press the button briefly; then hold it | the picture again; then the usual start, macOS as the default |
| 4 | In that state: take the charger away; connect it again after a minute | switches itself off; note whether it charges or starts macOS (not known) |
| 5 | Charger connected: Restart; start with the button; an update with its restarts | never the charging picture |
| 6 | Row 1 on a tablet with macOS alone, and on one with HyperOS beside it | the same (with macOS alone HyperOS's data partitions are empty: expected to work, not known) |
| 7 | HyperOS as the default: shut down HyperOS with a charger, then connect again | as before this change |
| 8 | Row 1 from 20 %, with the 120 W charger, for 30 minutes | percent before and after, a USB meter's watts, how warm the back is |
| 9 | Let macOS run down to its own shutdown at 3 %, connect a charger | charging picture; macOS starts later with the button |
| 10 | `start-on-charger` made, restart, Shut Down, connect a charger | macOS starts |

After rows 1 and 2 the log of the start before has `power-off: a charger will show HyperOS's charging picture`. If row 1 ends in fastboot:
hold the button to start macOS, make the file of row 10 and report it.
