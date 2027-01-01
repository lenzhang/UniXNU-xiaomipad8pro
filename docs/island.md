# macOS's Dynamic Island on the tablet (W-460)

macOS 27.3 has a Dynamic Island of its own for the 14 and 16 inch MacBook Pro. On this tablet it comes up with two values in the device
tree; nothing of Apple's is changed, and we draw nothing. It is off by default (W-584), and a switch turns it on.

Marks: **M** measured on tablet 1 (2026-12-31), **D** read from macOS's data or our source, **I** inferred, to be seen on a tablet.

## 1. What makes it appear

`/product` of the device tree. "On" has the values of the real Mac17,11, whose identity the tablet has:

| Property | On | Off | Who reads it |
|---|---|---|---|
| `artwork-device-subtype` | 1986 | 0 | MobileGestalt, then the system's appearance: the picture of the screen's outline, `Eraserhead_1986` (D) |
| `partially-occluded-display` | 1 | not there | MobileGestalt: the display has something in front of it (D) |

Off is what a release's device tree says (`configs/k273-adt.toml`), the same as in `v1.3.7` and before. The first use of these two values on a machine without the camera housing is
sqlsec/Snapdragon-Hackintosh's (MIT), for the Yoga Slim 7x.

What shows (M): a pill of 61 x 33 points in the middle, 8.8 to 42.4 points below the top edge. With music it is 147 points wide, with
the cover and a wave; a tap opens the player's controls.

## 2. The switch

Piano Monitor > All Settings > Display & Flashlight > "Dynamic Island". It counts from the next restart, and the panel says so. On the command line:

```sh
sudo piano-update island          # how it is now, and from the next restart on
sudo piano-update island on       # or off
```

One word of macOS's entry in the boot menu (`EFI/UniXNU/unixnu.toml`) is the choice: `piano-island=1` is on, no word is off. "Off" takes the
word out, also a `piano-island=0` of a test build from before W-584, which means off as well.

1. Piano Monitor asks `piano-power-settings` (key `DynamicIsland`, [policy.md](policy.md)), which runs `piano-update island`.
2. That writes the menu with `piano-esp-fat`: the new contents first, then one directory sector, then the old contents are freed. A power
   cut leaves the old menu or the new one. One writer at a time; while an update is being prepared it refuses, and the switch says so.
3. At the next start `ARMPlatformStandIn` finds the word and puts the two values of "on" into `/product` before any program runs
   (`package/include/PianoIsland.h`): both, or none. `ioreg -rc PianoNvramIdentityStandIn` has the outcome as `PianoIsland`: `on`, `off`,
   `no-product-node` or `refused` (the last two: no island).
4. An update carries the word over (`boot_args.KEEP`, `menu_config.carry_args`). If a menu comes without it all the same, the daemon
   sees at its start that this boot does not follow the choice and writes it once more, for the restart after. Only a choice somebody made
   counts: with none in the plist the daemon writes nothing.

The switch needs the kernel collection, the userland and the device tree of the same release. An older kernel collection ignores the word, and
there is no island. What is told as "now" (Piano Monitor, `piano-update island`) is read from the device tree of the running system, not from
the word, so both say after the restart that the island is not there yet.

## 3. What of ours is at the top of the screen

The island's size in points goes with the screen's long side. The shared numbers are in `tooling/native/piano-island/IslandStrip.h`: a strip
of 45 points at 1600 x 1068. Without the island everything is where it was in `v1.3.7`.

| What | With the island |
|---|---|
| Piano Monitor's menu bar item | as wide as the room right of the pill at its widest. Left out first: GPU clock, CPU clock, memory, network, temperature, CPU load, power. The gauge always stays |
| face unlock hint on the unlock page | 6 points below the strip (was 12 below the top edge, under the pill) |
| three fingers down in a full-screen app: pill and card | 8 points below the strip (were 20 and 36 below the edge) |
| on-screen keyboard at the top (lock screen, password page) | below the strip where there is no menu bar; else below the menu bar as before |
| PIN, pattern and password page | the clock and the keys begin below the strip at every scaling. At the largest text in portrait the clock is 11 points lower, clear of the hint |
| panel, settings, reports, first start, update notes, floating keyboard, selection bar | inside the area macOS leaves free; nothing to do |
| notes of the panel, brightness and torch | at the bottom |

Readings of the menu bar item at the widths macOS 27.3 gives (host, both languages alike):

| Scaling, landscape | Room | What shows beside the gauge |
|---|---|---|
| Default, 1600 x 1068 | 244 to 317 | CPU load, temperature, power; network too from 258 |
| More Space, 1800 x 1202 | 365 | the same and memory |
| Larger Text, 1280 x 854 | 183 | CPU load, temperature, power |
| portrait | 0 to 8 | the gauge alone |

The room is taken from the item's own place once it is known. The right edge measured was 1180 and 1223 in Chinese; 1150 is assumed for
English (I). macOS makes the item's window 16 points wider than the length the app asks for (M), and the room is less by that.

When macOS has put the item behind "«" all the same, the item leaves out one reading after the other, about one a second, until macOS
shows it. It gets wider when other menu bar items make room, on another screen size, and for one new try after the screen was locked or
asleep. The rule, and why it does not swing between two widths, is in `tooling/native/piano-monitor-app/Panel/BarPlace.h` (W-583).
An item behind "«" has lost only `NSWindowOcclusionStateVisible`: `isVisible` stays true and its window's frame can stay the old one (measured on macOS 27.2).

## 4. The black strip in full screen

A full-screen app leaves 45 points black at the top (M), as on the real machine. No public preference and no device tree value of the real
Mac17,11 takes the strip away while the island is on (D): the height comes with the outline picture, and the only other outline with an island is the 16 inch's.

- System Settings > Menu Bar > "Automatically hide and show the menu bar": "Never" keeps the menu bar in the strip instead of black. It gives no room back.
- An app can draw beside the pill by itself (`NSScreen.safeAreaInsets`, `auxiliaryTopLeftArea`, `auxiliaryTopRightArea`).
- Whoever wants the 45 points leaves the island off.

## 5. Other screens and scalings

MobileGestalt's two answers are for the whole machine, not per display (D). The menu bar's program keeps its sizes per display, and the outline
belongs to the built-in panel (D).

| Case | What to expect |
|---|---|
| External display | no pill and no strip there, full height in full screen (I). Our menu bar item is fitted to the built-in panel's room on every display |
| More Space, 1800 x 1202 | the same size on the glass, more points: 69 wide, 165 with music, strip 51 (I) |
| Larger Text, 1280 x 854 | 49 wide, 118 with music, strip 36 (I) |
| Portrait | the outline is drawn for landscape. Whether the pill turns along, stays at the long edge or goes is not known. Our things keep clear as if it were at the top (I) |

## 6. Tests

| What | Where |
|---|---|
| the two values, on and off, odd trees | `package/include/tests/island_host.cpp` |
| the word over an update | `tooling/installer/tests/test_board_files.py`, `tooling/adt/boot_args.py --self-test` |
| `piano-update island`, the menu byte for byte | `tooling/update/tests/test_piano_update.py` |
| a power cut in every write, two writers | `tooling/native/piano-esp-fat/tests/test_piano_esp_fat.py` |
| the daemon | `tooling/native/piano-power-settings/tests/run-power-settings-host.sh` |
| the switch and the item's width in both languages | `tooling/native/piano-monitor-app/Panel/tests/run-panel-host.sh` |
| hint, the clock on the PIN page, pull cards, keyboard | `tooling/native/piano-unlock/tests/run-unlock-host.sh`, `tooling/native/piano-osk/tests/run-osk-host.sh` |
