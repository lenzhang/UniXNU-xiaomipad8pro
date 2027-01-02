# Xiaomi Focus Pen (M80p) and Focus Pen Pro (P81c)

PianoTouch takes the pen in macOS as a graphics tablet: hover, pressure, tilt, both side buttons. Written 2026-12-27 on the host. We own no
pen. What was seen comes from a user with an M80p on a CSOT tablet and v1.3.2 (pull requests 32 and 35, 2026-12-31): paired, hover, click,
drag, the hand kept out and the lower side button as a right click work with the controller's bus at 19.2 MHz, now the default
([touch.md](touch.md) 3.1). At 9.6 MHz no pen packet came through whole. **Nobody has checked yet**: the pressure's course, tilt, all four
rotations, a long sleep, a BOE tablet. The analysis of 2026-11-27 below is the background.

The Focus Pen Pro was added on 2027-01-01 (W-538), after a user's report: it paired, and the driver, which knew one product ID, refused it.
**Everything about the Pro is host tested only**: no Pro has written on a tablet with this driver yet.

## The pens

| | Focus Pen (M80p) | Focus Pen Pro (P81c) | another pen of the vendor |
|---|---|---|---|
| Bluetooth ID | 0x0022 / 0x4d80 (a user's pen) | 0x0022 / 0x5081 (a user's report) | 0x0022, any product |
| Taken when | always | always | its HID report map has report 5 (force, 16 bits first) and report 2 (one byte) |
| Force, report 5 | 0..8191 | 0..16383 (Ubuntu's driver) | 0..16383 |
| Report 2 | 0x4e lower button, 0x4b upper; 0x6e a third key, which only the user's own choice uses | 0x6e squeezed: the lower button; 0x58 tapped twice: the upper; 0x61 and 0x5b, a finger's slide up and down: unused | both pens' |
| Scan, `7b` | 1 | 3 (Xiaomi's driver, Ubuntu's) | 2, the model Xiaomi names N83P (inferred: the only one left) |
| The vendor file's profile | vendor 1 | vendor 3; the tilt's correction differs, the electrodes are the same | the M80p's |
| Setup over Bluetooth | none | at each connection, below | none |

Both pens declare the same range of force and of buttons in their report maps, so the map says that a pen can be read and the product says how.
`package/PianoTouch/PenKind.h` is the one place for it: the driver, `piano-pen-pair`, `piano-pen` and Piano Monitor use it.

**The Pro's radio setup.** Xiaomi's BluetoothExtension tells the Pro, at each connection and before it writes, the tablet's Bluetooth address,
two radio slots with their timing and frequencies, and the time, over the GATT service FE10 (write FE11, answers FE12); then "on the charger"
and "display off" as they change. `piano-pen-agent` starts `piano-pen-pair keep` for it while a Pro is connected
(`tooling/native/piano-pen-pair/PenKeep.h`). The commands come from Allenwdk/NativeFocusPenPro, which publishes them under
BSD-2-Clause-Patent; the values in them are the ones Xiaomi's program sends. Not proven on this tablet: whether the pen stays silent on the panel
without it.

## How it works

```mermaid
flowchart LR
    P[M80p] -- capacitance --> N[NT36532E type-29 frames]
    P -- Bluetooth LE HID: force, side buttons --> B[bluetoothd, IOHIDInterface]
    N --> F[StylusFrame.h, PenSolver.h]
    B --> R[PianoPenReports]
    F --> E[PenEvents.h]
    R --> E
    E --> S[PianoPenService: tablet events] --> W[WindowServer, AppKit]
    E --> T[touches cancelled, the hand kept out]
```

| Part | Where | What it does |
|---|---|---|
| Position and tilt | `StylusFrame.h`, `PenSolver.h` | A type-29 packet has four capacitance planes, no coordinates. The solver is piano's Ubuntu's, frame for frame the same result, in integers. Its numbers are this tablet's own: the installer takes them from its Android and root hands them to the driver at each start ([touch.md](touch.md) §7), or a private build has them compiled in |
| Force and side buttons | `PianoPenReports`, `PenFrame.h` `PenForce` | The pen is an ordinary Bluetooth HID device that macOS pairs and connects; it is taken by its report map. Report 5: force. Report 2: the buttons ("The pens" above). The newest force counts, and only for how hard the tip presses |
| Contact | `StylusFrame.h` `hover`, `PenEvents.h` `PenInput` | The panel says in each frame whether the tip touches, and that alone begins and ends a stroke ("Who says that the pen touches" below) |
| Scanning | `Nt36532.h` `setPenScan`, `PianoTouch.cpp` `penStep` | `BF 04=1`, then `7b` with the pen's model while a pen is connected and not on its charger; `BF 04=0` otherwise. Sent again after the display's return and after a firmware download |
| Tablet events | `PenEvents.h`, `PianoPenService` | Proximity, moves, presses and drags as a tablet driver posts them. The lower side button held at the press makes it a right one. WindowServer turns the position with the display; the driver turns the tilt. A tablet event's full scale is 90 degrees, and the pen's own 60 are two thirds of it: scaled to the full range, a pen held low gives an iPad app no angle at all, and Notability ends |
| The hand | `PianoTouch.cpp` `penHere` | When the pen comes near, the touches going on are cancelled and no new one begins. A hand that stays on the glass after the pen left is no touch until the glass was clear |
| The end | `penGone`, `penPass` | The display off, sleep, the controller's restart, the pen disconnected or docked, or 100 ms without a frame: the press ends, then the pen leaves |
| The buttons for the user's own use | `tooling/native/piano-pen/PenButtons.h`, `tooling/native/piano-osk/PenButtonWatch.h` | Undo, the screenshot tool or the on-screen keyboard on the upper and the third button, below |
| The user's session | `tooling/native/piano-pen` | `piano-pen-agent`: no scan while the pen lies on its charger (`Docked`, the magnets; a lift counts after a second), the cursor to the panel when the pen comes near, the Pro's radio setup. `piano-pen status\|on\|off` |

PianoTouch's registry entry carries `PianoPenScan` (writable by root and the console user: false keeps the scan off) and
`PianoPenInUse` (the scan is on: what the panel's refresh rate follows; its clients get `kIOMessageServicePropertyChange`).

**Buttons for the user's own use (W-621).** Piano Monitor, Touch & Keyboard, has a choice for the upper button (the Pro's double tap) and for the
M80p's third key: nothing more (the default, as up to v1.3.10), undo (⌘Z), macOS's screenshot tool (⇧⌘5), or show and hide the on-screen
keyboard. It is kept in `com.unixnu.piano.pen` (`UpperButton`, `ThirdButton`) and done by `PianoTouchKeyboard`, which has a keyboard to type
with and the leave to listen. It opens the pen's HID device beside the driver and asks for its key usages only, so the force reports wake
nobody, and not at all while nothing is chosen. The driver is unchanged: it drops the third key, and goes on passing the upper one to
applications in the tablet events, so an application that uses it does its own beside the user's choice. Nothing happens on a locked screen.
**Nobody has tried it with a pen yet**: that macOS hands the reports to both is from IOHIDFamily's way with other Bluetooth keyboards.

**The pen needs 120 Hz or less.** With the panel at 144 Hz the controller sends no type-29 packet at all; back at 120 Hz it does, without
a restart (#37: CSOT panel, Focus Pen M80p). No command found in Xiaomi's driver sets a pen scan rate, so `piano-panel-rate` runs the panel
at 120 Hz while a pen is in use and 144 Hz was chosen. The change is for the running system only: macOS keeps the user's rate, which comes
back when the pen is on its charger or gone, or when the program ends. 60, 90 and 120 Hz stay as they are. A desktop size that 144 Hz
cannot carry holds it at 120 Hz as well ([dpu-m3.md](dpu-m3.md), "A size a rate cannot carry"): 144 Hz comes back when neither holds.
Without the panel's numbers for a pen there is no pen: the log says so, `piano-pen status` shows `numbers MISSING`, and Piano Monitor says it in the row "Stylus". **So it was on every tablet installed from our packages up to v1.3.6**: the published driver had no numbers and nothing delivered them. The driver takes the pen's Bluetooth reports from its start on, so its side buttons are never keys.

Taken from the OnePlus Pad 2 Pro port (`yzddmr6/onepluspad-2pro-macos`), which has the events, the arbitration and the session; its
controller reports finished coordinates, so the solver and the Bluetooth force come from piano's Ubuntu. Files and commits:
[UPSTREAM](../../package/PianoTouch/UPSTREAM).

Two places differ from piano's Ubuntu on purpose:

- **Tilt axes.** Its `pen.cpp` exchanges tilt X and Y a second time after the solver did. The solver's own origin
  (`ianchb/xiaomi-sheng-thp`) does not, and the electrodes agree with it: a ring off along the 60 nodes is a lean along the long side.
- **Orientation.** Its pen is mirrored in Y for every panel; its fingers only for CSOT. Both use the same electrodes, so the pen here
  has the fingers' orientation.

### Who says that the pen touches

Up to v1.3.10 the force from Bluetooth did, through a queue of ten that gave one force to each frame of the panel (after piano's Ubuntu).
Bluetooth is late by its link's interval and by more when the radio is busy, so a stroke began late, and after the lift it went on through the
air until the "none" came (#59, #60). Stock does it otherwise. Its `libtouchreport_alg.so` (`stylus_hover_pressure_judge`) takes byte +80 of the type-29 packet: 0
is contact, anything else hover. Bluetooth's force gives the width only, at least 1 in contact; its zero does not lift, its silence does not either. There is no
branch for the model of the pen. So it is here now, and a stroke ends at the last point at which the pen touched.

- **Not seen yet**: this byte from a real Focus Pen M80p on our driver. That it means the same there is what stock's code says; `marks=` shows it.
- **Not taken**: stock also learns the signal of a very light contact and draws such a stroke although the byte still says hover (`stylus_hover_report_pressure_en`).
- **The rate of the force.** A user measured about 110 forces a second in good times and 60 to 65 in bad ones, until the pen was connected anew (#60).
  A later lesson had two reports every 15 ms in good times, and batches of 4 to 7 with 110 to 180 ms between them while a headset's voice
  link was open. So 15 ms alone is not slow. Whether the link's timing changes or the voice takes its turns is open:
  `machdep.piano_bt_links` tells ([bluetooth.md](bluetooth.md#the-pens-reports-come-slower-during-a-voice-call-w-660-github-60-2027-01-03), `W-660`). HyperOS asks for the fast interval only while it updates the pen's firmware. macOS opens the link with 7.5 to 15 ms or 10 to
  30 ms, and may change it later (both read from macOS 27.2's `bluetoothd`). We ask for nothing: a slow link now costs changes of width and no stroke, and
  `force_steps=` says how the reports came.

`sysctl machdep.piano_touch_pen` is the driver's word on the pen:

| Field | Meaning |
|---|---|
| `connected= model= kind=` | a pen is there, and which (1 M80p, 2 another, 3 the Pro) |
| `scan= allowed= scan_failed=` | the model the controller looks for (0: none); the agent's leave (0 on the charger or turned off); a command the controller did not take |
| `r0=` … `r7= rother=` | the pen's Bluetooth reports by ID since the start: `r5` force, `r2` buttons |
| `force_refused= force_hardest= force_gap_ms=` | forces past the pen's range, the hardest one as sent, the longest pause between two with the tip down: that long the line keeps its width |
| `force_hz= force_hz_low=` | forces a second with the tip down, over the last half second of them and at the lowest |
| `force_steps=a/b/c/d/e/f` | the pauses between two forces with the tip down: below 5 ms, 5 to 9, 10 to 13, 14 to 18, 19 to 35, longer. A radio link of 15 ms fills the fourth |
| `lifts= lift_pressed=` | lifts the panel told of, and those at which Bluetooth's newest force still pressed: the ones Bluetooth would have ended late |
| `lift_age_ms= lift_late_ms=` | the longest: how old that force was at the lift (none when it came with the lift), and how long after the lift Bluetooth's first "none" came. Up to v1.3.11 the first could read 4294967295, and the second counted the pen's time away from the panel (W-660) |
| `marks=a/b/c/d` | frames by panel and Bluetooth: touches and presses, touches without a force, in the air with a force, in the air without |
| `penframes= penrel= penbad= pengap= penlost=` | what the panel saw: frames of a pen, its leavings, damaged frames, the longest gap, pens lost by silence |

**"Another pen" for the same pen.** The charger chip has the pen's address in two registers and fills them one after the other. Our driver published
the first half as an address, for about a second, so the pairing program found the pen "with another address" and asked again; Piano
Monitor's one yes was spent, and the run ended as cancelled (inferred from the log's times and Xiaomi's driver, which rejects such a half).
`PianoPenCharger` now waits for both, and the program keeps the yes while the pen has not left the charger.

## First run on the tablet

In this order; stop at the first line that fails.

| Check | Pass | Fails or missing |
|---|---|---|
| `piano-pen status` with no pen | `scan off`, fingers as before | `driver not reported`: the new kext is not loaded |
| Log | `calibration: this tablet's own numbers taken (... panel): fingers and pen`, then the same with `and the Pro pen` | `fingers` only: this Android's file has no numbers for the pen; no line: see [touch.md](touch.md) §7 |
| No USB cable, the pen on the edge; Piano Monitor, Touch & Keyboard, "Stylus", "Pair" ([piano-pen-pair](../../tooling/native/piano-pen-pair/README.md)) | the row says "Connected"; lifted: `bluetooth connected`, `scan on`; the log has `pen: scan on taken` | the row names the step; `piano-pen-pair status` shows it from a shell |
| Hover, then tap the same corner with a finger and the pen | both in the same corner | mirrored: the orientation rule above is wrong for this panel |
| 144 Hz chosen, then lift the pen | after about a second the panel runs 120 Hz and the pen writes; on the charger again: 144 Hz, and no change while it lies there | `piano-panel-rate` is not running, or `Docked` in PianoPenCharger is wrong. At "More Space" it stays at 120 Hz with the pen put away: that is the size's |
| Lean the pen right, then towards you, in a drawing app | the brush leans with it, in all four rotations | exchanged axes: the tilt rule above is wrong |
| Press lightly, then hard | a thin, then a thick line | `marks=` has nothing in its first two: the panel tells of no contact; a line of one width: no force report arrives |
| Write with the hand on the glass | no touch, no scroll | note whether the finger frames go on during the pen's |
| Close the cover, open it; sleep and wake; dock and lift | no press stays down, the pen works again | the last `pen:` lines of the log |

### What the owner of a Focus Pen Pro does and sees

1. Update with the installer once (not only inside macOS): it reads the Pro's numbers from the tablet's Android. Without them the pen works with
   the M80p's, and only the tilt is a little off.
2. Take the USB cable out. A pen that is paired needs no pairing: lift it and press it with two fingers. Piano Monitor, Touch & Keyboard, "Stylus" says
   "Connected". Otherwise put it on the edge and press "Pair" or "Pair again".
3. Hold the pen over the glass: the pointer follows. Write lightly, then hard: a thin, then a thick line. Squeeze it and tap: a right click.
4. Good or bad, send one report: Piano Monitor, "Report a Problem", "Start Recording", write for 20 seconds, "Stop", "Send Feedback". It has all of the lines below.

| In the report | What it says |
|---|---|
| `pen-pair.txt`: `hid: vid=0x0022 pid=0x5081 … driver_takes_it=1` | the driver knows the pen; `report_map=` is its whole report map |
| `pen-pair.txt`: `radio setup: done, the pen can write` | the setup went through. Else the line names the step: `no answer to 30 in step 7` |
| `sysctls.txt`, `piano_touch_pen`: `connected=1 model=3 scan=3` | the panel looks for a Pro |
| the same: `r5=` grows, `penframes=0` | Bluetooth works, the panel does not see the pen: the setup or the model |
| the same: `penframes=` grows, `r5=0` | a line of one thin width: no force arrives |
| the same: `force_hz_low=` near 65, `lift_late_ms=` above 30 | Bluetooth is slow or late; the strokes still begin and end with the panel |
| the same: `marks=` with a small first and a large third number | this pen's contact is not where the other pens have it: strokes are missing |

### What a pen owner sends us

Piano Monitor, "Report a problem" has the pairing's log and the counters. From a shell the same, while the pen writes for a minute:

```sh
piano-pen status
piano-pen-pair status
cat ~/Library/Logs/PianoPenPair.log
log show --last 15m --predicate 'eventMessage CONTAINS "PianoTouch:"' | grep -E 'pen: |frames at |geni: |firmware: |does not get through'
```

| Line | Good |
|---|---|
| `PianoPenPair.log`: `end: result=` | `done`. Else `stages: ... missing=` names the step |
| `piano-pen status` | `bluetooth  connected: …`, `scan       on`, `penframes=` and `r5=` growing |
| `PianoTouch: geni: SE2 clock` | `GENI divider 1 -> 19200000 Hz`, and no line `does not get through` |
| `PianoTouch: frames at` | `checksum bad` stays near 0, the mean read about 2.4 ms |
| `PianoTouch: firmware: lcd-id` | the panel: 1 is BOE, 0 is CSOT |

---

# Background: static path analysis of 2026-11-27

Analysis date: **2026-11-27**. Target: Xiaomi Pad 8 Pro (`piano`, SM8750),
macOS 27.3 (`26C5035r`). **Analysis only; no tablet access or pen qualification.**
Pen work stays postponed until the daily items and **Goal 11 Bluetooth hands-on
pairing** close, followed by a separately scheduled, owner-attended pen session.
The [hardware backlog](../BACKLOG-hardware.md#3-order-does-not-preempt-the-power-work)
puts daily power, battery and owner checks first and explicitly excludes stylus
work from its current scope. Goal 11 is the prerequisite named for this analysis;
the repository tracks the corresponding pairing work under B9 and the
[Bluetooth owner session](../tools/bt-session.md).

## Scope, pins and evidence rules

The inspected Darwin sources are those at repository commit
`c332164f6845db5b423404b4496469449742502b`. The Ubuntu reference is
`linux-sm8750-piano` at **`7f8d6bedde479a01f4a05d6d0581b43c7fd20a01`**.
All Linux citations below refer to that object, read with `git show`/`git grep`
against the commit, independently of the reference checkout's working files.
Relative source links refer to this repository; Linux links contain the full
commit and repository-relative path. No firmware, calibration, peer identity or
bond material is reproduced.

Three findings set the limits of the analysis:

1. **The implemented touch controller is Novatek NT36532E THP, not FTS.**
   The board DTS names `novatek,nt36532e`; our parser reads raw electrode
   matrices, then derives finger contacts. There is no FocalTech/FTS pen report
   parser in this path. [Board touchscreen][k-touch-dt];
   [Nt36532.h:Chip, readFrame, packetFields][t-protocol];
   [TouchMatrix.h:matrixFeed][t-matrix].
2. **Bluetooth pressure and button transport is unproven.** PianoBluetooth
   supplies HCI transport to Apple's host stack, not a native ATT/GATT/HOGP
   implementation. Neither these packages nor the pinned THP transport contains
   an M80p BLE Report Map. Pressure, tilt, hover and side-button ownership must
   be established from source or attended captures; they cannot be assigned to
   BLE merely because the pen pairs. [PianoBluetooth.cpp:publishRadio, pump][b-driver];
   [HciH4.h][b-h4]; [Linux THP transport][k-thp-core].
3. **Magnetic charging has a concrete Linux reference.** The board describes
   Southchip SC96231, its Hall inputs and a charger-managed 6.5 V boost supply.
   Linux also reads pen battery state and a Bluetooth address over this charging
   interface. These are source facts, not evidence of Darwin support or a working
   BLE connection. [Dock DTS][k-dock-dt]; [boost supply][k-boost-dt];
   [SC96231 binding][k-dock-binding];
   [sc96231_update_pen][k-dock-telemetry].

Here, **verified in source** means the cited implementation or DTS contains the
fact; it does not mean tested on this tablet. **Inferred** identifies a proposed
connection between documented pieces. **Unknown** means the inspected evidence
does not settle the question. Product name Focus Pen / M80p is the task's target;
the Linux API spells its controller model `M80P`. An owner's actual pen model
and firmware still need confirmation. [piano-touch.h][k-touch-uapi].

## End-to-end path and its breaks

```mermaid
flowchart TD
    P[Focus Pen / M80p]
    P --> S[Active stylus sensing at the panel]
    S --> N[NT36532E firmware and raw SPI frames]
    N --> T[PianoTouch finger transport and matrix decoder]
    N -. missing pen decoder .-> F[Future pen state and touch handoff]
    P -. BLE services and report contents unknown .-> W[WCN7860]
    W --> B[PianoBluetooth UART / H4 transport]
    B --> A[macOS Bluetooth host: security and GATT / HOGP]
    A -. pen mapping unverified .-> F
    F -. missing stylus report .-> H[IOHID digitizer / stylus]
    H -. needs target validation .-> E[WindowServer and AppKit tablet events]
    D[Hall and keyboard-position inputs] --> C[SC96231 dock transmitter]
    Q[ADSP / MCA pen boost] --> C
    C --> R[Wireless power and dock battery telemetry]
    R --> P
```

Solid connections describe source-backed subsystems; dotted connections mark
missing or unverified pen-specific boundaries. The diagram does **not** establish
that coordinates use SPI while pressure uses BLE. There may be one authoritative
pen report stream, separate control and telemetry streams, or a vendor protocol
requiring processing outside the kernel. Selecting among them remains open.
[THP stream contract][k-thp-readme]; [H4 transport][b-driver];
[charging telemetry][k-dock-telemetry].

## Panel, SPI reports and scan control

### Hardware and transport already present

The board's `spi2/touchscreen@0` uses SPI chip select 0, a 19.2 MHz maximum,
TLMM GPIO162 rising-edge interrupt and GPIO100 for panel-module selection.
Firmware names select CSOT or BOE. The SoC node is QUP1 SE2, `spi@a88000`,
GIC SPI 355, with `GCC_QUPV3_WRAP1_S2_CLK` and GPI DMA channels for SE2.
These are DTS facts; 19.2 MHz is a ceiling, not an assertion of our active bus
rate. The base board gates the touchscreen off; the desktop DTS enables it.
[Board touchscreen][k-touch-dt]; [SM8750 SPI node][k-spi];
[desktop enablement][k-desktop].

Our implementation supplies the GENI SPI engine, DMA/cache handling and GPIO
IRQ/latch handling, identifies the NT36532 variant, downloads the selected
host firmware into controller SRAM and starts capture. It maps the touch bus to
GPIO40–43 and uses the QUP1 stream `0xa3`. Panel power and timing matter because
this is a touch/display integrated controller. The Linux panel follower stops
capture before panel disable and reruns its startup sequence after panel enable.
[PianoTouch.cpp:geniUp, firmware, startScanning, armIrq][t-driver];
[GeniSpi.c][t-spi]; [Linux panel/stream contract][k-thp-readme].

The normal Darwin frame path follows announced frames through GPIO162's edge
or asserted level. `TouchPace.h:readOn` also contains blind-read fallbacks when
the latch is unavailable and an opt-in `piano-touch-noedge` mode; therefore
"never reads without an IRQ" is too strong for all configurations. The
default no-edge argument is zero. Pen work must preserve the existing pacing
and measure scan behavior before changing it. [TouchPace.h:ReadCue, readOn][t-pace];
[PianoTouch.cpp:readArgs, serve][t-driver].

### What the SPI report actually contains

`Nt36532.h` pages addresses using `ff, address >> 15, address >> 7`.
Writes set bit 7 in the offset; reads send the low seven-bit offset and a dummy
byte, then take received data after those two bytes. The cascade-E event
buffer is `0x11c400`; payload length comes from firmware poll information at
`0x1093d8`, not from a fixed assumption about a pen report size.
[Nt36532.h:setPage, read, write, identify, start][t-protocol].

The assembled frame has a zero placeholder followed by 256 bytes of controller
prefix, then the THP payload. Below, offsets are from the start of that payload,
`frame + 257`, **not** from the start of the SPI transaction.
[Nt36532.h:kTransportBytes, frameBytes, readFrame, packetChecksum, packetFields][t-protocol];
[PianoTouch.cpp:frame][t-driver].

| Payload offset | Interpretation in our parser |
|---|---|
| `+0` | Protocol marker, logged as a byte. Linux validity checks require `0xa5`. |
| `+2` | Little-endian 16-bit packet counter. |
| `+4`, `+12` | 16-bit checksum and its complement. |
| `+8`, `+16` | 32-bit checksum-region length in words and its complement. |
| `+20` | Start of covered region: `words * 4` bytes; its 16-bit word sum cancels the checksum modulo 65536. |
| `+24`, `+28` | Scan-mode byte and 16-bit frame number. These are not decoded hover coordinates. |
| `+48`, `+49` | Column and row counts. The panel calibration expects 60 columns by 40 rows. |
| `+56` | Data-type byte. |
| `+64` | Row-major little-endian signed 16-bit matrix samples, subject to dimensions and checksum-region bounds. |

The prefix's repeated `0x77` and `0xfd`/`0xfe` values identify handshake and
watchdog traffic, respectively. These are not pen proximity reports.
Our `packetChecksum` checks complements and bounds but does not itself enforce
the marker; `matrixFeed` performs additional geometry/coverage checks. Linux
adds an NTP1 record header with sequence, completion timestamp, validity and
firmware-epoch flags around the raw frame. That 32-byte userspace transport
header is not an on-wire pen report and is not part of Darwin's buffer format.
[Nt36532.h:frameKind, packetChecksum][t-protocol];
[TouchMatrix.h:matrixFeed][t-matrix]; [Linux core:nvt_irq][k-thp-core];
[NTP1 stream contract][k-thp-readme].

**Pen coordinates, tilt and hover are not decoded here.** `matrixFeed` learns
the predominant eligible matrix type, builds a median reference and extracts
finger peaks, centroids and blobs. While learning it excludes types `6`, `7`,
`9` and `0x1d`; after locking it rejects other types. This exclusion does not
document those types as a supported pen format. The 256-byte controller prefix
is likewise not parsed as an M80p stylus record by `PianoTouch::frame`.
Neither source establishes the pen's coordinate offsets, pressure encoding,
tilt units, hover distance or sample rate. [TouchMatrix.h:lockType, matrixFeed][t-matrix];
[PianoTouch.cpp:frame][t-driver].

`MatrixPoint::peak` is electrode delta, not measured tip force. The helper
named `Tip` in `TouchMatrix.h` debounces a derived pointer contact; its name
does not imply an active-pen decoder. Similarly, the cover trackpad model's
`kMtPressure` and `kMtPressureButton` are synthetic finger values, unsuitable
as pen pressure. [TouchMatrix.h:MatrixPoint, Tip, tipUpdate][t-matrix];
[MtHid.h:40–41][t-mt].

### The start sequence, and what Linux adds

After its calibration wait the driver
sends host command `BF 04=0`, then `BF 19=1` for idle-baseline update and
`BF 01=2` for operation mode. Host commands live at event-buffer `+0x50`.
The unused-pen default follows the stock behavior described by Linux and avoids
introducing unconsumed pen scans into the finger path. No source measurement
here establishes a specific power saving or proves this alone fixes interference.
[PianoTouch.cpp:readArgs, startScanning][t-driver];
[Nt36532.h:hostCommand, start][t-protocol];
[Linux firmware:nvt_thp_apply_host_commands][k-touch-command].

Our host-command helper retries a write up to five times and
continues startup on command timeouts while retaining their status; the pinned
Linux startup instead requires bounded command completion after REK, first-frame
and NORMAL_RUN readiness. These paths must not be described as identical.
[Nt36532.h:hostCommand, start][t-protocol];
[PianoTouch.cpp:startScanning][t-driver]; [Linux startup][k-thp-readme].

The pinned Linux reference has a further runtime contract:

- `PIANO_TOUCH_SET_PEN` operates on the exclusive raw-stream file descriptor.
  Model `0` disables scanning; models `1..3` select M80P, N83P and P81C in the
  API's documented order. Requests survive firmware reload, defer while inactive,
  and are discarded when the stream closes. [piano-touch.h][k-touch-uapi];
  [core:nvt_ioctl, nvt_release][k-thp-core].
- `nvt_thp_set_pen` sends `BF 04=!!model`; a nonzero model then sends
  `7b, model` at the host-command register and waits for the command byte to
  clear. Values above 3 are rejected. This is the missing model-selection
  operation, not a coordinate-format specification. [firmware.c:371–392][k-touch-model].
- `nvt_apply_pen` serializes with lifecycle state, skips unavailable or already
  applied settings and records failure without stopping finger capture.
  Startup first disables scanning, then reapplies the requested model.
  Read-only `pen_scan_model` distinguishes inactive, applied and failed state.
  [core.c:398–424, 528–530, 861–873][k-thp-core].

## Palm rejection, touch handoff and existing HID delivery

The current input chain is:
`PianoTouch::frame` → `matrixFeed` → `trackerUpdate` → `contacts` / `gestures`
→ one of the finger output paths. `TouchTrack.h` classifies palms by blob area
and peak count, keeps palm classification sticky until lift, and retains recent
palm zones. This is useful finger rejection, but it has no pen-in-range input.
[PianoTouch.cpp:frame, contacts, touches][t-driver];
[TouchTrack.h:palmPoint, palmZone, trackerUpdate][t-track].

| Existing output | Actual descriptor/event path | Pen limitation |
|---|---|---|
| Native touchscreen (the panel's only output since 2026-12-24) | `TouchScreenHid.h:makeScreenDescriptor` declares Digitizer/Touch Screen with ten Finger collections; `deliverNative` submits 61-byte reports through `sendNative`. | Slots contain flags, contact ID and X/Y, without Tip Pressure, tilt, Barrel Switch or Eraser. |

The absolute pointer (`TouchHid.h`) and the panel's multitouch trackpad (`TouchMt.h`) were deleted on 2026-12-24
([touch.md](touch.md) §17.7). `MtHid.h` stays as the model of the keyboard cover's trackpad, which is not a pen path.

Sources: [TouchScreenHid.h:makeScreenDescriptor, ScreenSlot][t-screen];
[PianoTouch.cpp:publishNative, deliverNative, sendNative][t-driver].

If a tracked native finger turns palm, `TouchNative.h` cancels active touches
using Untouch plus a release report, then blocks until contacts lift.
Loss, mute and power transitions already have cancellation machinery.
There is no arbitration between pen and fingers and no cross-driver stream
joining SPI samples to BLE samples. [TouchNative.h:cancelAll, nativeCancel,
nativeUpdate][t-native]; [PianoTouch.cpp:lost, park, powerStep][t-driver].

## BLE, HOGP, security and connection state

### Transport that we own

The BLE hardware endpoint is WCN7860. DTS names `qcom,wcn7860-bt` under
`uart14`, a four-wire GENI UART at `0x898000` with a 3.2 Mbit/s operating limit.
Our driver initializes rails, UART and controller firmware, then level 5
provides the POSIX H4 endpoint `/dev/cu.BLTH` to the version-locked macOS
Bluetooth runtime. Shared WCN rails belong to the common Wi-Fi/BT owner
contract. They are separate from the pen-charging boost supply.
[Board Bluetooth node][k-bt-dt]; [SM8750 UART node][k-uart];
[BtHw.h][b-hw]; [PianoBluetooth.cpp:levels, publishRadio, pump][b-driver];
[PianoWcnRails.h][b-rails]. Linux's transport reference is
[hci_qca.c:qca_power_on, qca_setup][k-bt-qca].

`H4Decoder` frames controller events and ACL packets. `pump` carries the
bidirectional byte stream and handles backpressure; Apple's host stack owns
L2CAP, ATT/GATT, SMP pairing, key persistence and HOGP interpretation on the
selected path. The driver does not look into ATT or SMP.
There is no M80p GATT parser or pen-specific `IOHIDDevice` in PianoBluetooth.
[HciH4.h:H4Decoder][b-h4];
[PianoBluetooth.cpp:pump][b-driver]; [Bluetooth architecture/status](bluetooth.md).

### Event masks are a prerequisite, not pairing evidence

`StockH4` rewrites every LE Set Event Mask (`0x2001`) that enables Connection
Complete: bit 6, Data Length Change, and bit 11, PHY Update Complete, for what
the controller's features support. The documented mask `0x101f` becomes
`0x185f`. Linux enables the same events. [HciH4.h:leEventMask][b-h4];
[PianoBluetooth.cpp:pump][b-driver];
[hci_sync.c:hci_le_set_event_mask_sync][k-bt-mask].

For a peer that starts neither procedure, the driver adds the two events
directly after the link's remote features, with the values such a link has
(27 octets, 328 us, LE 1M), unless the controller reported them. Captures must
distinguish added events (`piano-bt-h4-le-ready-synth`) from the controller's
(`-le-length-changes`, `-le-phy-updates`). Neither shows successful encryption,
bonding or HOGP initialization. [Bluetooth 8.5](bluetooth.md).

`linkEvent` counts connection-complete events, length/PHY changes and disconnects
and logs status/handle/reason. A connection-event count alone does not prove a
successful connection; the status and matching timeline matter. These counters
do not establish authenticated peer identity or HID input. The
[November 27 daily status](bluetooth.md#daily-status-2026-11-27) records a
32/32 preflight pass, while hands-on keyboard/mouse pairing and reconnect still
await the owner session. **That pending Goal 11 gate remains ahead of pen work.**
[PianoBluetooth.cpp:linkEvent, transportResult][b-driver];
[owner-session interpretation](../tools/bt-session.md#read-the-capture).

### What a pen HOGP path would require

For a standard Report Host, HOGP requires service/characteristic discovery,
Report Map interpretation, Report/Report Reference association, notification
configuration and its pairing/security procedures. Battery characteristics may
be related through external report references. These are profile requirements,
not a discovery result for M80p. [Bluetooth SIG HOGP 1.0, §§4–5][hogp].

| Standard object to look for later | Assigned UUID | What it would establish |
|---|---|---|
| HID service; Report Map; Report | `0x1812`; `0x2a4b`; `0x2a4d` | Which usages, fields and report IDs the pen actually offers. |
| Report Reference; External Report Reference; Client Characteristic Configuration | `0x2908`; `0x2907`; `0x2902` | Report ID/type, external report association and notification subscription. |
| HID Information; HID Control Point; Protocol Mode | `0x2a4a`; `0x2a4c`; `0x2a4e` | Advertised capabilities and supported operating controls. |
| Battery service; Battery Level | `0x180f`; `0x2a19` | Standard battery telemetry, if present and readable. |

The identifiers are from [Bluetooth SIG Assigned Numbers][bt-numbers]. They
are not hardcoded peer handles and are not evidence that M80p exposes those
objects. A vendor service, consumer-control/keyboard report, or proprietary
control protocol is also possible; failure to find standard HOGP must remain
an observation rather than be worked around by guessing bytes.

| Pen property | What the inspected sources establish | Remaining provenance question |
|---|---|---|
| X/Y, hover/in-range and tilt | The panel transport has a pen scan selector but no decoded pen geometry. | Which SPI prefix/payload or BLE report supplies each field, its units and validity rules? |
| Tip pressure | No calibrated force field in the Darwin finger parser; no pen BLE Report Map inspected. | SPI, BLE or another vendor path? What are the actual logical range and zero/lift semantics? |
| Side buttons / eraser action | No M80p button decoder or mapping. | Digitizer switches, keyboard/consumer usages, or vendor notifications? Is an eraser tool actually reported? |
| Battery | Linux SC96231 can supply dock-side capacity and full state. | Is BLE Battery Level also present, and which source is authoritative when detached? |
| Bonding | Apple host-stack route exists; ordinary HID pairing/reconnect is still pending. | Does M80p complete SMP/encryption, retain a bond and reconnect with input after a controlled restart? |

Sources: [Linux pen selector][k-touch-model]; [our matrix fields][t-matrix];
[our HID reports][t-screen]; [H4 host boundary][b-h4];
[SC96231 telemetry][k-dock-telemetry]; [Bluetooth status](bluetooth.md).

Treat pairing, encryption, persistent bonding and HID publication as separate
milestones. Use the actual security capabilities and Report Map; do not invent
a fixed passkey or bypass security. A dock-supplied Bluetooth address is an
identity hint, not proof of SMP authentication. Bond keys, peer addresses and
raw identity-bearing captures stay local. The existing owner script notes
that peripheral off/on reconnect alone does not establish key persistence
across a reboot. [HOGP security requirements][hogp];
[SC96231 identity read][k-dock-telemetry];
[owner reconnect checklist](../tools/bt-session.md#the-20-minute-owner-script).

## macOS 27.3 digitizer contract and application events

A future logical stylus needs a truthful descriptor and coherent reports,
irrespective of whether its inputs arrive through SPI, HOGP or both. The
following are standard HID usages, not an extracted Xiaomi descriptor.
Digitizer page is **`0x0d`**; X/Y use Generic Desktop `0x01`.
[USB HID Usage Tables 1.5, §16][hid-usages].

| Usage | ID | Required meaning in a proposed pen report |
|---|---|---|
| Pen / Stylus | `0x02` / `0x20` | Pen application and logical transducer collection. |
| Tip Switch | `0x42` | Actual tip contact; balanced release on loss or cancellation. |
| In Range | `0x32` | Valid transducer proximity, independent of tip contact. |
| Tip Pressure | `0x30` | Measured force with truthful logical bounds; zero at lift. |
| X Tilt / Y Tilt | `0x3d` / `0x3e` | Signed orientation with declared units/ranges and a consistent screen transform. |
| Barrel Switch | `0x44` | A decoded barrel control, if the hardware reports one. |
| Eraser / Invert | `0x45` / `0x3c` | Supported eraser action/orientation; do not infer an eraser end from a shortcut button. |
| X / Y | `0x30` / `0x31`, page `0x01` | Absolute position, mapped to the correct display and orientation. |

Do not substitute a Finger collection or a Mouse absolute pointer for the
stylus collection. Existing source demonstrates how we publish an
`IOHIDDevice`, submit reports and match `IOHIDEventDriver`; the native finger
service additionally supplies `DisplayIntegrated` and display association.
That is a reusable publication pattern, not proof of pen handling on 27.3.
A future implementation must verify the matched service, transducer type,
pressure/tilt elements and target display on this exact build. If SPI and BLE
both describe the same pen, avoid two independent pointer producers and use
one timestamped state owner with explicit stale-data handling.
[PianoTouch.cpp:publish, publishNative, deliverNative][t-driver];
[TouchScreenHid.h][t-screen].

The intended host route is HID report parsing → digitizer events → system
event routing → AppKit. Tablet-aware applications receive `tabletProximity`
and tablet-point information, including pressure, tilt, button mask and pointing
device type. Point data can also accompany mouse events with a tablet subtype,
so testing only `tabletPoint(with:)` is insufficient. Monitor the tablet
events and relevant mouse events and inspect their attributes.
[Apple: Handling Tablet Events][apple-tablets];
[Apple: NSEvent properties][apple-nsevent].

The acceptance probe should correlate range transitions with
`isEnteringProximity`, X/Y with `absoluteX`/`absoluteY` and the mapped window
location, force with `pressure`, orientation with `tilt`, and supported switches
with `buttonMask`. For an actual eraser transducer, inspect `pointingDeviceType`
in proximity events. These are fields to verify together, not a guaranteed
one-to-one mapping from every raw usage on 27.3.
[Apple: NSEvent properties][apple-nsevent].

This establishes the application API to test, not a verified 27.3
Focus Pen-to-AppKit pipeline. Generic touch gestures and `NSTouch` delivery
do not prove tablet pressure or hover. Apple's `changeMode(with:)` documents
an Apple Pencil side double-tap; a Xiaomi Barrel Switch does not automatically
become that event or acquire Apple Pencil identity. Pencil-specific gestures,
Scribble and drawing-framework behavior require separate evidence. The first
acceptance target should be accurate tablet events and strokes in a tablet-aware
AppKit view. [Apple: changeMode(with:)][apple-pencil];
[existing finger descriptor][t-screen].

## Magnetic attachment and wireless charging

### Board facts present in the pinned reference

| Item | Source-backed description |
|---|---|
| Transmitter | `i2c13/pen-transmitter@38`, compatible `southchip,sc96231`, I2C address `0x38`. |
| Host bus | QUP2 SE5, `i2c@894000`, GIC SPI 587, `GCC_QUPV3_WRAP2_S5_CLK`, GPI I2C channels. |
| Supply | `vin-supply = pen_boost`; regulator under `pmic-glink`, fixed 6,500,000 µV. |
| Controls | GPIO14 active-high enable; GPIO99 active-high low-power enable. Pinctrl starts them low/high, respectively. |
| Interrupt | GPIO78 falling edge. |
| Magnetic inputs | Active-low Hall array: GPIO200, 196, 201, 197, 55, 59. |
| Keyboard-position inputs | Active-low GPIO80 and GPIO11; GPIO80 is shared with the lid switch. |

Sources: [dock DTS][k-dock-dt]; [boost supply][k-boost-dt]; [SoC I2C node][k-i2c];
[SC96231 pinctrl][k-dock-pins]; [binding input order][k-dock-binding].

The binding distinguishes north-pole detection, south-pole/wrong-placement
detection and keyboard-position inputs. `sc96231_hall_docked` accepts either
north input while rejecting misplaced south/error indications, with an exception
for the Hall4 south indication when the keyboard is folded front/back.
Therefore a single lid signal is not sufficient pen attachment detection.
The driver publishes `SW_PEN_INSERTED`; its battery `PRESENT` instead depends
on receiver identification. Dock placement, receiver identification, charging
and BLE connection are distinct states.
[sc96231_hall_docked, sc96231_new_session][k-dock-state];
[sc96231_notify, sc96231_get_property, sc96231_probe][k-dock-driver].

### Reference sequencing and telemetry

The Linux supply provider is `xiaomi_mca_pen_on/off`, not a generic WCN rail
vote. It checks service generation, sleep/OTG state and wired VBUS, coordinates
SC8541 isolation, then uses MCA properties `0x200f` (enable) and `0x2010`
(voltage). Its reference sequence starts at 5 V and steps to 6.5 V; shutdown
lowers the request, disables boost and restores the charge-pump path. A newly
attached wired source takes priority over optional pen charging. These are
descriptions of the pinned Linux policy, not authorized register-write recipes
for Darwin. [xiaomi_mca.c:623–624, 2961–3131, 3498–3520][k-mca].

After enabling its supply and GPIO, `sc96231_start` performs a register
handshake, validates installed firmware, clears pending interrupts and enables
the transmitter. It does not program MTP firmware. The device uses 16-bit
big-endian register addresses with byte values; multi-byte protocol values
are decoded explicitly. Its register definitions include firmware version,
command/IRQ state, battery state and peer identity. The Linux implementation
has an I2C handshake **write**, IRQ-clear writes and power transitions; it must
not be treated as a read-only identification probe.
[sc96231_start, sc96231_stop, sc96231_regmap][k-dock-driver].

`sc96231_update_pen` can read capacity/full state at `0x01d0` and receiver
Bluetooth identity at `0x01dc`. It publishes a device-scope pen battery,
including capacity and charging status; its identity-bearing property must
never be copied into public evidence. The interrupt name `SC_IRQ_BLE_CONNECT`
does not prove a host HCI connection or a bond. Faults, loss of supply, missing
receiver and full charge terminate transmission; the reference includes a
20-second receiver deadline and a 180-second 100%-capacity deadline.
Prepare stops charging before the MCA provider's sleep restrictions; complete
starts a fresh session. [SC96231 telemetry][k-dock-telemetry];
[state/deadline policy][k-dock-state];
[sc96231_work, sc96231_prepare, sc96231_complete][k-dock-driver].

### Darwin driver and limits of the hardware evidence

`package/PianoPower/PenCharger/` is the client, on by default whenever PianoPower
may write to the charger. `PianoPenCharger` owns I2C13 by bit-bang, the eight dock
interrupts, GPIO14 and GPIO99, and runs the state machine. PianoPower's worker
owns the rail: it reads VBUS, forces the SC8541's OVP gate off, raises the boost
through properties `0x2010` and `0x200f`, and undoes both. USB power, a USB loan,
the charge pump, sleep and shutdown come before the pen; charging policy, MiPPS and
the pump wait until the rail is confirmed off and the gate is back. A protection
stop is kept until the pen is seated again. The charger's MTP is never programmed
and no thermal limit is set here: over-temperature and over-current are the
SC96231's own, reported by its interrupts.

The driver publishes a `PenCharger` dictionary on its IOService (`Phase`, `Docked`,
`Attached`, `Charging`, `Full`, `StopReason`, `StopIrq`, `PenSOC`, `BleMacAddress`
and error counts) and sends `kIOMessageServicePropertyChange` when a pen is seated,
identified or gone. `Docked` is the magnets (Hall sensors), `Attached` the pen's own
answer over the coil: it goes and returns whenever charging starts again, so only
`Docked` says where the pen is. `ChipAnswerMs` is the time from the enable line to
the SC96231's first answer, absent when it never came. `BleMacAddress` identifies a person's pen: keep it out of public evidence.
A user's tablet charges the M80p on the dock with this driver (issue #37); we have no
such pen ourselves. Files and origins: [UPSTREAM](../../package/PianoPower/PenCharger/UPSTREAM).

#### "The chip does not answer" (issue #57, W-614)

On a tablet with HyperOS 4.0.4.0 the charger firmware confirmed the rail, and nobody
acknowledged address 0x38 (`StopReason=bus`, `I2CLast=-6`, `SupplyErrors=0`). Checked in
Xiaomi's own binaries of OS3.0.303 and OS4.0.4.0:

- **The numbers are the same.** `0x200f` and `0x2010` have the same place in the charger
  firmware's table and the same handlers in both. W-525's shift begins at `0x2100b` and
  rightly leaves them alone.
- **The sequence is the same** in both versions of the stock drivers: voltages, 20 ms
  steps, enable line, 20 ms. The transmitter's own firmware went from version 6 to 7; its
  start-up code did not change.
- **Stock looks for the chip up to three times**, about 20, 40 and 60 ms after the enable
  line, whatever the error, and gives it up after the third. So does this driver since
  W-614: the first answer starts the transmitter. Before, it looked only once, as SunUEFI's
  Linux driver does.
- **`SupplyErrors=0` proves no rail.** The firmware answers 0 for an id it does not know
  too, and neither property can be read back. Real failures (a PMIC write, a timeout) are
  reported and counted.

Whether the single look was this tablet's fault is not known. The `dock:` line of
`piano-pen-pair status`, in a report's summary and in its `pen-pair.txt`, tells, with the
pen left on the dock:

| `dock:` line | meaning |
|---|---|
| `stop=none`, `chip_answer_ms` about 20 | the chip answered at once |
| `stop=none`, `chip_answer_ms` about 40 or 60 | it starts late: one look would have missed it |
| `stop=bus error=-6 chip_answer_ms=none` | no answer in stock's whole time: no rail at the chip, or its enable line or bus |
| `stop=bus` with a number in `chip_answer_ms` | the chip is powered and answered; what came after it failed |
| `stop=supply` | the charger firmware or the SC8541 refused the rail |

The `IsWireless=false` adapter field describes the tablet's power-source
presentation, not proof that a pen coil is absent.
[PianoBattery.cpp:adapter properties][p-battery].

The board DTS and binding establish a wireless pen transmitter and magnetic
attachment inputs. They do **not** specify the coil's geometry, inductance,
matching network, physical connector/pinout, electromagnetic protocol,
receiver circuitry, safe measured current/temperature envelope or schematic
revision. No board schematic supplying those details was located in the
inspected pinned tree; those details remain **unknown**. No claim of Qi, USI,
MPP or another pen/power protocol follows from the controller name alone.
[SC96231 binding][k-dock-binding]; [dock DTS][k-dock-dt];
[driver's firmware boundary][k-dock-driver].

## Path & Check Matrix

`ours-OK` means an inspected implementation exists for the stated boundary;
it never implies end-to-end pen qualification. `ours-missing` means the required
Darwin piece is absent in the named source scope. `unknown` means source or
runtime evidence is insufficient. Checks below are future evidence requests,
subject to the gates in the next section.

| Path / check | Status | Exact evidence and boundary | Evidence needed to close the pen item |
|---|---|---|---|
| NT36532E SPI transport, firmware and raw-frame integrity | ours-OK | `Nt36532.h:identify, readFrame, packetChecksum`; `PianoTouch.cpp:geniUp, frame`. [Protocol][t-protocol], [driver][t-driver]. | Reuse existing finger qualification; record pen-mode frame type/length/integrity later. |
| Default pen scan suppression | ours-OK | `startScanning` sends the off command. [Driver][t-driver], [protocol][t-protocol]. | Confirm the future control preserves this default and reports applied state. |
| Runtime M80P enable/model selection and replay | ours-missing | Our `start` can only omit disable; Linux supplies `nvt_thp_set_pen` and owner-scoped `PIANO_TOUCH_SET_PEN`. [Protocol][t-protocol], [model command][k-touch-model], [UAPI][k-touch-uapi]. | Desired/applied model state, bounded completion, lifecycle replay and isolated pen failure. |
| Actual coordinate/tilt/hover report encoding | unknown | Raw THP transport and type-filtering matrix decoder contain no M80p field schema. [Linux core][k-thp-core], [matrixFeed][t-matrix]. | Pen-aware format source or sanitized attended SPI/report correlation. |
| Darwin pen sample decoder | ours-missing | `PianoTouch::frame` feeds only `matrixFeed` and finger tracking. [Driver][t-driver], [MatrixPoint][t-matrix]. | A bounded parser with independent valid/range/tip/pressure/tilt state. |
| Finger palm rejection and cancellation | ours-OK | `palmPoint`, `palmZone`, `trackerUpdate`, native `cancelAll`. [Tracker][t-track], [native router][t-native]. | Confirm unchanged finger behavior with pen absent. |
| Pen-aware palm policy and touch/pen handoff | ours-missing | Native router inputs contain fingers and palm flags, no pen range state. [Native router][t-native]. | Balanced cancellation, one pointer owner and safe re-entry after hover/loss. |
| WCN7860 UART/H4 transport to macOS host | ours-OK | `PianoBluetooth.cpp:publishRadio, pump`; `H4Decoder`; daily preflight. [Driver][b-driver], [H4][b-h4], [status](bluetooth.md#daily-status-2026-11-27). | Goal 11 actual HID pairing/input/reconnect remains prerequisite. |
| LE event-mask correction and connection observation | ours-OK | `leEventMask`, `StockH4`, `linkEvent`; Linux `hci_le_set_event_mask_sync`. [H4][b-h4], [driver][b-driver], [Linux][k-bt-mask]. | Status-aware timeline through real/added events and ATT/SMP start. |
| M80p GATT services, Report Map and report subscriptions | unknown | H4 transport has no pen GATT inventory; HOGP describes only the candidate profile. [H4][b-h4], [HOGP][hogp]. | Discover the actual services after the pairing gate; record field layout and successful notifications. |
| Pressure and side-button transport ownership | unknown | Neither `MatrixPoint` nor existing HID reports contains a real pen force/button source. [Matrix][t-matrix], [screen][t-screen]. | Establish SPI/BLE/vendor origin for each field; do not synthesize force from matrix delta. |
| M80p encryption, bonding and persistent reconnect | unknown | Host route exists; owner HID checks pending. [BT status](bluetooth.md). | Successful security, input and reconnect, then a separate persistence check without publishing keys. |
| Stylus HID descriptor/report and cross-stream state owner | ours-missing | Touch Screen/Finger is the panel's current output. [Screen][t-screen]. | Digitizer/Pen + Stylus fields and coherent timestamps with no duplicate cursor. |
| 27.3 tablet/AppKit and Pencil-specific behavior | unknown | Current source documents finger publication; Apple defines tablet APIs and Pencil change-mode separately. [Driver][t-driver], [tablet API][apple-tablets], [Pencil API][apple-pencil]. | Observe range, tip, real pressure, tilt and supported buttons in an AppKit event probe and drawing app. |
| Magnetic transmitter and Hall wiring in reference | ours, host-tested | `PenCharger/PianoPenCharger.cpp`, `PenChargerSession.h`, `PenBoard.h`. [DTS][k-dock-dt], [binding][k-dock-binding]. | First seat on a tablet: pins, chip handshake, firmware version. |
| Pen boost supply and charge-pump coordination | ours, host-tested | `PenCharger/PenSupply.h` and `PianoPower::servicePen` use `0x200f/0x2010` and SC8541 register `0x40`. [Linux MCA][k-mca], [our MCA][p-mca]. | On a tablet: rail up, a cable during a charge, sleep during a charge. |
| Dock battery/full telemetry publication | ours, host-tested | `PenCharger` property: `PenSOC`, `Full`, `Charging`. [Telemetry][k-dock-telemetry], [driver][k-dock-driver]. | Source reconciliation with any later BLE battery service. |
| Detached BLE battery source | unknown | No pen service inventory; dock capacity alone says nothing about detached GATT telemetry. [Telemetry][k-dock-telemetry], [HOGP][hogp]. | Inspect Battery Level or vendor report, including detached update behavior. |
| Coil electrical design and safe measured charging envelope | unknown | DTS/binding stop at supply/controller/GPIO topology; firmware owns the wireless protocol. [DTS][k-dock-dt], [binding][k-dock-binding], [driver][k-dock-driver]. | Public schematic/datasheet evidence and a separately authorized attended power qualification. |

## Staged bring-up plan: read-only first, deferred

This is a future sequence, **not a request to execute it now**. Stages 1–5 all
require daily-item closure, Goal 11 keyboard/mouse pairing and reconnect closure,
an identified supported pen, the owner physically present and a separately
authorized session. A green BT preflight alone cannot release those gates.
The [existing BT checklist](../tools/bt-session.md) remains the pairing work item.

| Stage | Work and write boundary | Pass evidence / stop condition |
|---|---|---|
| 0 — static baseline, this document | Inspect pinned sources, descriptors, lifecycle and allowlists. No tablet, radio, firmware download, image build or power action. | Reproducible source citations, explicit missing/unknown entries and HOLD gate. |
| 1 — observe existing state | After prerequisites close, read already-published driver/IORegistry counters, boot arguments and BT runtime status. Review existing captures and pen-aware source. Read attachment inputs only through an established safe reader; do not scan I2C, bind the Linux charger driver, enable rails or read a powered-off device. | A timestamped baseline with no identities, no new control writes and an identified safe next boundary. Stop if the baseline or daily power state is unhealthy. |
| 2 — identify BLE services/security | Owner selects the intended pen for a separately approved connection. Initially inspect readable service metadata and the Report Map if offered. Pairing, encryption, CCCD subscriptions and persistent keys are explicit state changes after the observation phase; use the normal host security flow. | A complete path through connection status, link readiness, security, service discovery and actual notifications; distinguish real and assisted events. Stop on any earlier failure rather than changing pen scanning or RF policy to hide it. |
| 3 — isolate scan/model and decode | Only after a reviewed parser/control design and host checks, use an opt-in RAM image with no pen HID output initially. Apply the actual Linux-derived enable/model contract through a new bounded Darwin control; inspect packet types while the owner hovers, touches, tilts and operates one button at a time. | A field-provenance table with sizes, checksum coverage, units, ranges, timestamps and lift/loss rules; fingers recover on disable, reload and panel transitions. Stop on frame corruption, stale state or finger regression. |
| 4 — publish tablet events and arbitrate touch | In a separate reviewed RAM trial, expose the validated pen report and touch handoff. Inspect HID elements and AppKit tablet/mouse-subtype events, then draw with light/heavy contact, hover, tilt and supported buttons. Exercise disconnect, sleep, rotation and panel-off cancellation. | One correctly mapped pointer; measured pressure/tilt; balanced range/tip/button transitions; no palm taps or stale stroke on reconnect. Keep unsupported eraser/Pencil features unknown. |
| 5 — charging as a separate power project | Review SC96231, MCA boost and SC8541 interactions before any power write. Owner-attended RAM qualification must include detach, wrong placement, keyboard magnets, source insertion, full/fault timeout and sleep shutdown, with an explicit stop/rollback path. | Measured supply/current/thermal behavior, battery-state validity and safe shutdown. Charging source presence is not permission to bypass existing power priorities or enable an installed profile. |

Host checks for future code should cover malformed/truncated packets and
complements, report-type separation, model rejection and command timeout,
epoch/stale-data loss, mixed SPI/BLE ordering, balanced release and descriptor
bounds. Existing synthetic injection contains finger frames; passing it alone
cannot validate a pen parser. No driver or test code is added by this analysis.
[TouchInject.h][t-inject]; [Linux model and isolation tests][k-thp-core].

Before stages 3–5, retain a known-good RAM/daily fallback. Failure of a pen
subsystem should leave the default finger path available, release any logical
pen state and stop the optional transmitter through its own owner. Failed
bonding belongs to the BT investigation; it must not trigger guessed scan or
charging commands. No installed-profile change follows from a single successful
stroke or a battery percentage.

## Source and licence notes

Linux files are read as specifications only. This page paraphrases behavior;
it contains no copied Linux implementation, proprietary firmware or Apple
payload. PianoTouch, PianoBluetooth and PianoPower provenance and licences are
recorded in their [touch][t-upstream], [Bluetooth][b-upstream] and
[power][p-upstream] UPSTREAM files. The SC96231 reference identifies its
vendor-driver lineage and retained on-chip firmware; that establishes the
reference's scope, not permission to import vendor code or flash an image.
[SC96231 source header][k-dock-driver].

Local citation targets below are repository-relative files at the Darwin pin
above; function names in the text identify the inspected logic. External Linux
citations are frozen at the full Ubuntu reference commit. USB, Bluetooth SIG
and Apple references define standards/API contracts; none is a claim that
M80p has been qualified on the target macOS build.

[t-protocol]: ../../package/PianoTouch/Nt36532.h
[t-driver]: ../../package/PianoTouch/PianoTouch.cpp
[t-spi]: ../../package/PianoTouch/GeniSpi.c
[t-matrix]: ../../package/PianoTouch/TouchMatrix.h
[t-track]: ../../package/PianoTouch/TouchTrack.h
[t-native]: ../../package/PianoTouch/TouchNative.h
[t-screen]: ../../package/PianoTouch/TouchScreenHid.h
[t-mt]: ../../package/PianoTouch/MtHid.h
[t-pace]: ../../package/PianoTouch/TouchPace.h
[t-inject]: ../../package/PianoTouch/TouchInject.h
[t-upstream]: ../../package/PianoTouch/UPSTREAM
[b-driver]: ../../package/PianoBluetooth/PianoBluetooth.cpp
[b-h4]: ../../package/PianoBluetooth/HciH4.h
[b-hw]: ../../package/PianoBluetooth/BtHw.h
[b-rails]: ../../package/include/PianoWcnRails.h
[b-upstream]: ../../package/PianoBluetooth/UPSTREAM
[p-mca-h]: ../../package/PianoPower/PianoMca.h
[p-mca]: ../../package/PianoPower/PianoMca.c
[p-battery]: ../../package/PianoPower/PianoBattery.cpp
[p-upstream]: ../../package/PianoPower/UPSTREAM
[k-touch-dt]: https://github.com/yzddmr6/linux-sm8750-piano/blob/7f8d6bedde479a01f4a05d6d0581b43c7fd20a01/arch/arm64/boot/dts/qcom/sm8750-xiaomi-piano.dts#L1523-L1540
[k-desktop]: https://github.com/yzddmr6/linux-sm8750-piano/blob/7f8d6bedde479a01f4a05d6d0581b43c7fd20a01/arch/arm64/boot/dts/qcom/sm8750-xiaomi-piano-desktop.dts#L185-L191
[k-spi]: https://github.com/yzddmr6/linux-sm8750-piano/blob/7f8d6bedde479a01f4a05d6d0581b43c7fd20a01/arch/arm64/boot/dts/qcom/sm8750.dtsi#L1726-L1752
[k-thp-core]: https://github.com/yzddmr6/linux-sm8750-piano/blob/7f8d6bedde479a01f4a05d6d0581b43c7fd20a01/drivers/input/touchscreen/nt36532e-thp/core.c
[k-thp-readme]: https://github.com/yzddmr6/linux-sm8750-piano/blob/7f8d6bedde479a01f4a05d6d0581b43c7fd20a01/drivers/input/touchscreen/nt36532e-thp/README.rst
[k-touch-command]: https://github.com/yzddmr6/linux-sm8750-piano/blob/7f8d6bedde479a01f4a05d6d0581b43c7fd20a01/drivers/input/touchscreen/nt36532e-thp/firmware.c#L290-L368
[k-touch-model]: https://github.com/yzddmr6/linux-sm8750-piano/blob/7f8d6bedde479a01f4a05d6d0581b43c7fd20a01/drivers/input/touchscreen/nt36532e-thp/firmware.c#L370-L392
[k-touch-uapi]: https://github.com/yzddmr6/linux-sm8750-piano/blob/7f8d6bedde479a01f4a05d6d0581b43c7fd20a01/include/uapi/linux/piano-touch.h
[k-bt-dt]: https://github.com/yzddmr6/linux-sm8750-piano/blob/7f8d6bedde479a01f4a05d6d0581b43c7fd20a01/arch/arm64/boot/dts/qcom/sm8750-xiaomi-piano.dts#L1739-L1763
[k-uart]: https://github.com/yzddmr6/linux-sm8750-piano/blob/7f8d6bedde479a01f4a05d6d0581b43c7fd20a01/arch/arm64/boot/dts/qcom/sm8750.dtsi#L1145-L1165
[k-bt-qca]: https://github.com/yzddmr6/linux-sm8750-piano/blob/7f8d6bedde479a01f4a05d6d0581b43c7fd20a01/drivers/bluetooth/hci_qca.c#L1877-L2136
[k-bt-mask]: https://github.com/yzddmr6/linux-sm8750-piano/blob/7f8d6bedde479a01f4a05d6d0581b43c7fd20a01/net/bluetooth/hci_sync.c#L4447-L4550
[k-dock-dt]: https://github.com/yzddmr6/linux-sm8750-piano/blob/7f8d6bedde479a01f4a05d6d0581b43c7fd20a01/arch/arm64/boot/dts/qcom/sm8750-xiaomi-piano.dts#L978-L1008
[k-boost-dt]: https://github.com/yzddmr6/linux-sm8750-piano/blob/7f8d6bedde479a01f4a05d6d0581b43c7fd20a01/arch/arm64/boot/dts/qcom/sm8750-xiaomi-piano.dts#L153-L173
[k-dock-pins]: https://github.com/yzddmr6/linux-sm8750-piano/blob/7f8d6bedde479a01f4a05d6d0581b43c7fd20a01/arch/arm64/boot/dts/qcom/sm8750-xiaomi-piano.dts#L1553-L1601
[k-i2c]: https://github.com/yzddmr6/linux-sm8750-piano/blob/7f8d6bedde479a01f4a05d6d0581b43c7fd20a01/arch/arm64/boot/dts/qcom/sm8750.dtsi#L1079-L1105
[k-dock-binding]: https://github.com/yzddmr6/linux-sm8750-piano/blob/7f8d6bedde479a01f4a05d6d0581b43c7fd20a01/Documentation/devicetree/bindings/power/supply/southchip,sc96231.yaml
[k-dock-driver]: https://github.com/yzddmr6/linux-sm8750-piano/blob/7f8d6bedde479a01f4a05d6d0581b43c7fd20a01/drivers/power/supply/sc96231_charger.c
[k-dock-state]: https://github.com/yzddmr6/linux-sm8750-piano/blob/7f8d6bedde479a01f4a05d6d0581b43c7fd20a01/drivers/power/supply/sc96231_charger.c#L175-L240
[k-dock-telemetry]: https://github.com/yzddmr6/linux-sm8750-piano/blob/7f8d6bedde479a01f4a05d6d0581b43c7fd20a01/drivers/power/supply/sc96231_charger.c#L269-L313
[k-mca]: https://github.com/yzddmr6/linux-sm8750-piano/blob/7f8d6bedde479a01f4a05d6d0581b43c7fd20a01/drivers/power/supply/xiaomi_mca.c
[hid-usages]: https://www.usb.org/sites/default/files/hut1_5.pdf
[hogp]: https://www.bluetooth.com/wp-content/uploads/Files/Specification/HTML/HOGP_v1.0/out/en/index-en.html
[bt-numbers]: https://www.bluetooth.com/wp-content/uploads/Files/Specification/HTML/Assigned_Numbers/out/en/index-en.html
[apple-tablets]: https://developer.apple.com/library/archive/documentation/Cocoa/Conceptual/EventOverview/HandlingTabletEvents/HandlingTabletEvents.html
[apple-nsevent]: https://developer.apple.com/documentation/appkit/nsevent
[apple-pencil]: https://developer.apple.com/documentation/appkit/nsresponder/changemode(with:)

## Fix-image gate

Status: HOLD

The driver of 2026-12-27 has host tests only. The gate opens with the table "First run on the tablet" above, with the owner and the
pen present.
