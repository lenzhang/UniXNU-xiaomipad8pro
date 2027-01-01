# piano-pen-pair

Pairs the Focus Pen (M80p) or Focus Pen Pro (P81c) that lies on the tablet's charger, and names the first missing step on the way to a working pen.

System Settings lists only some of the Bluetooth LE devices macOS hears. `piano-pen-pair` hears them all and picks out the one whose
address the charger's driver read (`PenCharger`, `BleMacAddress`). It connects to no other: a name is not enough. bluetoothd makes the
connection, the encryption and the bond.

The way for a user is Piano Monitor, All Settings, Touch & Keyboard, the row "Stylus" with its button "Pair". The button runs `pair` and is
the one yes: from then on the program waits for a pen on the charger, 120 s at most, and finds, connects and pairs it by itself.

| Command | What it does |
|---|---|
| `status` | the registry only: charger, HID device, driver. No Bluetooth |
| `scan [SECONDS]` | what the pen advertises, and whether this macOS has the private calls below. Connects to nothing |
| `pair [SECONDS]` | asks for a `y` on stdin, then pairs. An end of the input is a no |
| `keep` | `piano-pen-agent`'s: the radio setup of a connected Focus Pen Pro, then `lifted=0\|1 screen=0\|1` lines from stdin to the pen, until stdin ends |

SECONDS, 10 to 600, is the time to wait for the pen on the charger, and again to find it on the air.

| Step (`phase:`) | Limit | Then |
|---|---|---|
| `radio`: Bluetooth ready | 20 s | ends |
| `dock`: the charger read a pen | SECONDS | ends |
| `ask`: the yes; asked again when another pen is put there. An address that changes while the pen stays on the charger is the same pen's | 300 s | ends, nothing paired |
| `scan`: found | SECONDS, 30 s on another try | ends |
| `connect` | 15 s | again, 3 connections in all |
| `pair` | 40 s for a word of the agent, then 60 s | ends |
| `hid`: macOS made the HID device | 45 s; at 15 s this program lets go of the link | ends |
| the driver took it | 10 s after the HID device | ends |

## The radio setup of a Focus Pen Pro

A Pro that is connected is told the tablet's Bluetooth address, two radio slots and the time before it writes on the panel
([stylus.md](../../../docs/drivers/stylus.md), "The pens"). `PenRadioProtocol.h` has the commands, `PenKeep.h` sends them over the connection
macOS has. A setup that stops before the pen gave a slot is tried five times, 2 s apart; after that it waits for the pen's next connection.
Log: `radio setup: begins`, then `radio setup: done, the pen can write`, or the step that failed. The address is never printed.

## The private calls

macOS has no public call that pairs a LE device. These of CoreBluetooth are used, each checked for its existence, argument count and types
before the first use. On macOS 27.2.1 (26B131) all six have that shape.

| Call | For |
|---|---|
| `-[CBCentralManager retrieveAddressForPeripheral:]` | the pen's address, to compare with the charger's |
| `-[CBCentralManager sharedPairingAgent]`, `CBPairingAgent` `setDelegate:`, `isPeerPaired:`, `pairPeer:`, `respondToPairingRequest:type:accept:data:` | the bond |

When one is missing or changed, `pair` ends at once with `result=no-agent` and connects to nothing; `scan` still works and prints
`pairing: agent=0` or `address=0`. If the agent refuses or stays silent, the result is `pairing`. It says yes to macOS only for the pen on
the charger and only to the plain question (type 0): a code to compare or type is macOS's own to handle.

The program carries `com.apple.private.tcc.allow` for Bluetooth, as `piano-bt-probe` does, and the two `com.apple.bluetooth` keys of the
build that paired an M80p on the sister tablet ([NOTICE.md](NOTICE.md)). AMFI ends it unless the boot's trust cache has its CDHash; the kit's
stage puts it there.

## The log

`~/Library/Logs/PianoPenPair.log`, readable by the user alone, a new file at 512 KB (the last one stays as `PianoPenPair.old.log`). The same
lines go to stdout. Piano Monitor's "Report a problem" takes the end of it along. Lines to look for: `phase:`, `found:`, `connection:`,
`pairing:`, `hid:` (the pen's IDs and its whole report map), `touch:`, `radio setup:`, `stages: ... missing=`, `end: result=` and `exit:`. A run without an `exit:` line crashed or was killed. No address,
peripheral identifier or other device's name is written, and of an error only its domain and code.

Exit status: 0 done, 2 usage, 3 no radio, 4 a step is missing, 5 Bluetooth not allowed, 6 cancelled or not answered, 128 and up a signal.

## State

The contributor paired an M80p with the first form of this program, an application that macOS asked about Bluetooth, on a CSOT tablet with
v1.3.2 ([pull request 32](https://github.com/lenzhang/UniXNU-xiaomipad8pro/pull/32)). This form, the bare program with entitlements started by
Piano Monitor, has not met a pen yet. Known: with a USB cable in, the charger's driver reads no pen, so the texts ask to take it out.

`tests/run-tests.sh` runs the whole program over a made-up Bluetooth and registry.

SPDX-License-Identifier: BSD-2-Clause-Patent.
