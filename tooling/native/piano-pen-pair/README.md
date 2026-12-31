# piano-pen-pair

Pairs the Focus Pen (M80p) that lies on the tablet's charger, and names the first missing step on the way to a working pen.

System Settings lists only some of the Bluetooth LE devices macOS hears. `piano-pen-pair` hears them all and picks out the one whose
address the charger's driver read (`PenCharger`, `BleMacAddress`). It connects to no other: a name is not enough. bluetoothd makes the
connection, the encryption and the bond.

| Command | What it does |
|---|---|
| `status` | the registry only: charger, HID device, driver. No Bluetooth, no window |
| `scan [SECONDS]` | what the pen advertises. Connects to nothing |
| `pair [SECONDS]` | asks the user, then pairs through CoreBluetooth's agent (private, checked for its shape); if that is refused or silent, as `system` |
| `system [SECONDS]` | asks the user, then reads the pen until a value needs a bond, so that macOS puts its own question. Uses no pairing agent |

Opened from the Finder it is `pair`. SECONDS, 10 to 600, is the time to find the pen.

## The window

It shows the step, the time left, six check marks (charger, found, connected, paired, HID device, driver) and Pair, Cancel, Try Again or
Close. It stays open with the result, that of a `scan` for five seconds. In a terminal the same run asks and answers in lines; the time
limit, the charger and Ctrl-C work there while the question is open.

| Step | Limit | Then |
|---|---|---|
| Bluetooth ready | 20 s, 120 s while macOS asks for permission | ends |
| the pen on the charger | SECONDS | ends |
| the user's yes | 300 s | ends, nothing paired |
| found | SECONDS, 30 s on another try | ends |
| connected | 15 s | again, 3 connections for each way |
| paired | 40 s for a word of the agent, then 60 s | the public way, then ends |
| HID device | 45 s; at 15 s this program lets go of the link | ends |
| driver | 10 s after the HID device | ends |

The public way reads one value at a time. One that wants a bond is read again every 5 s until the 60 s are over, for as long as the user
takes to answer macOS. A value that takes longer than 2 s counts as held back by macOS only once all the others were read and none wanted
a bond.

## The log

`~/Library/Logs/PianoPenPair.log`, readable by the user alone, a new file at 512 KB (the last one stays as `PianoPenPair.old.log`). The
same lines go to stdout. Lines to look for: `phase:`, `found:`, `connection:`, `pairing:`, `hid:`, `stages: ... missing=`, `end:` and
`exit: code=... reason=...`. A run without an `exit:` line crashed or was killed. No address, peripheral identifier, other device's name or
value read from the pen is written, and of an error only its domain and code.

Exit status: 0 done, 2 usage, 3 no radio, 4 a step is missing, 5 Bluetooth not allowed, 6 cancelled or not answered, 70 the run loop does
not stay, 128 and up a signal.

## The driver's check mark

Up to v1.3.3 `PianoPenReports` does not register itself, so `ioreg` shows it as `!registered` and matching by class does not find it. The
tool then looks for it under the pen's HID device and says once `driver: under the HID device, not registered`. The mark means that the
driver opened the pen's reports, not that the panel sees the pen: that is `penframes=` in `sysctl machdep.piano_touch_native`.

## Why the question is no NSAlert

Version 1.0 ran an `NSAlert` from a timer inside `CFRunLoopRun()`. The end of a modal session leaves a stop for the run loop; it ended the
outer loop, `main` came to its last line and the program was gone a moment after "Pair", with the exit status of a missing step. Now the
question is a part of the window, `[NSApp run]` is the loop, a loop that returns is entered again and only `penLeave` ends the program.
`tests/modal_loop.m` shows the old arrangement on the Mac it runs on.

## Build and run

```sh
bash tooling/native/piano-pen-pair/tests/run-tests.sh
bash tooling/native/piano-pen-pair/build.sh app out/piano-pen-pair
```

Copy `PianoPenPair.app` to the tablet's Applications folder. It has no entitlement and needs no trust cache entry. Take the USB cable
out, put the pen on the edge and open it. For a scan:

```sh
open -n -W /Applications/PianoPenPair.app --args scan 60
```

`open` makes the application, not Terminal, the one macOS asks about Bluetooth. `status` runs from any shell.

`build.sh image` makes the bare program with entitlements. AMFI ends it unless the boot's trust cache has its CDHash, so it is for a
system image, if `pair` from the application is refused what it needs.

SPDX-License-Identifier: BSD-2-Clause-Patent. Origin of the pairing calls: [NOTICE.md](NOTICE.md).
