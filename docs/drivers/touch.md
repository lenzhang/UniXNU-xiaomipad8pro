# Touch: NT36532E on GENI SPI (`PianoTouch`)

## Daily status (2026-12-24)

- **Final design: the native touch screen carries every finger** (W-174; branch `claude/fix-touch-native-all-fingers-1224`,
  host-tested, not booted yet). At `piano-touch=2` PianoTouch publishes ONE device, the display-integrated Touch Screen
  (§17): every finger is a touch of its own, up to ten, from its first frame to its lift. A second finger cancels nothing.
  macOS makes the gestures. No pointer device and no trackpad are published for the panel any more. The multitouch trackpad
  of 2026-12-02 (`6a248173f`) was deleted with its router, the pointer warp and `piano-touch-mt`. The pointer engine was
  deleted with it (`PianoTouchHID`, the HID mouse with its tap / drag / wheel gestures). §17.7 has the history.
- **Full native gesture set on RAM, `touch-native3`, November 23** (no multitouch device, `piano-touch-mt` off), measured
  at the app:
  - tap = click; long press = right click;
  - pinch = 36 magnify events; rotation = 34 rotate events;
  - two-finger double tap = smart magnify;
  - one- and two-finger pan in a scroll view = scrolling (148 / 84 clip-view moves);
  - direct touches reach a gesture recognizer; palm rejection; the 90° axes.
  - **44 passed, 0 failed.** §17.2 lists what macOS does and does not make of direct touches.
  [Support status](../STATUS.md) · [Hardware backlog](../BACKLOG-hardware.md#1-already-covered-in-flight-or-done--extend-only-where-a-gap-is-listed)

## Host touchscreen audit (2026-11-28)

The daily argument is `piano-touch=2`. `piano-touch-native` and `piano-touch-pinch` have no reader since 2026-12-24, and the
kext ignores them if they are still on the line. The display-bound native digitizer sends direct contacts in panel axes by
default. B3 changes the display rotation, and BackBoard maps those contacts into the rotated desktop. The optional desktop-axis
mode latches the reported rotation at the next touch-down. Native pinch and scrolling are handled by macOS.
[B3 auto-rotate](auto-rotate.md)

The table records the audit as run on 2026-11-28. The pointer and trackpad paths it names were deleted on 2026-12-24 (§17).

| Path | Finding and fix |
| --- | --- |
| THP transport and framing | Frame readers check buffer capacity, packet bounds and checksums. A short DMA receive with DONE set now fails the transfer before the caller can decode it. Duplicate and backward packet counters are rejected. Forward gaps and 16-bit wrap are allowed, and a restart starts a fresh counter epoch. Malformed firmware descriptors fail before download. |
| Contact rollover and palm rejection | The tracker and native HID now carry ten fingers with distinct IDs and a 61-byte report. A slot carries its final lift before reuse, including when a new finger lands in the same frame. Expired palm zones are removed before new palms can join them. Regressing host timestamps are ignored for contact and gesture updates. |
| Rotation and routing | Host replay checks native panel and desktop axes and pointer tap, wheel, pan and pinch at 0°, 90°, 180° and 270°. Pointer double-tap history is cleared when the coordinate map changes. A deferred native publication waits for the active gesture to end, and explicit UUID replacement serializes device ownership with report submission. |
| Sleep, display blank and cover close | The worker cancels live touches and releases pointer buttons and pinch modifiers before parking. Failed HID releases are retained for retry. Reporting after wake waits for a decoded frame showing clear glass. A torn or unreadable frame with a live contact is one dropped frame: the tracker holds through it, while sustained loss and a watchdog cancel. Wake restores the GPIO162 latch and optional IRQ path, and keeps a compatible baseline so fingers held across wake are still visible to the decoder. |
| SPI / ESD recovery | Eleven consecutive watchdog signatures or 50 consecutive unusable reads start recovery. An interrupted signature run resets its watchdog count. Recovery sets up GENI again, reloads the pinned firmware, and retries a failed recovery pass after ten seconds while the display is usable, even if no new IRQ arrives. The panel transport is SPI. The disabled trackpad experiment uses an I2C HID identity. |
| Startup and ownership | Startup failures release partial frame and injection allocations. GCC vote changes require the shared lock. A rejected test injection leaves the previous script intact, and an in-progress injection cancels on a power transition. |

## Fix-image gate

**HOLD under OWNER-1037.** The host gate covers the source, simulated SPI and digitizer behavior, and the arm64e link
against macOS 27.3. The historical 90° RAM result predates these changes. Hardware qualification and deployment require
owner authorization.

- Run an attended RAM session with the daily arguments and B3 auto-rotate. Confirm the internal display UUID and panel axes.
  At each of the four rotations, check taps at the corners and center, scrolling in both directions, pinch in and out, and
  rollover from ten fingers through a lift and replacement.
- Repeat display blank, cover close and system sleep with fingers and a palm already on the glass. Confirm that existing
  contacts are released, the held fingers stay suppressed through wake, and a fresh touch works after clear glass.
- Where fault injection is authorized, verify GPIO162 delivery after wake, recovery from SPI faults and watchdog bursts,
  and the first clean touch after MCU reset. Confirm that recovery pauses while the panel is parked.
- Host checks cover:
  - the calibration generator, the TLMM helpers, GENI SPI, and the THP model with both pinned panel firmware images;
  - the native routing and HID (every finger a slot, ten contacts, lift before reuse, the power cancels);
  - MtHid.h (the cover trackpad's model), the stylus descriptor model, and THP / recovery stress.
  - The PianoTouch C/C++ suites use ASan, UBSan, and `-Wall -Wextra -Werror`.
- The arm64e build of the final design resolves its imports against K-s92: "370 imports from the kernel, 73 from the
  libraries, 0 unresolved". The vtable check names PianoTouchScreen, 334 slots; PianoTouchHID and PianoTouchMT no longer
  exist.

## Historical bring-up notes

The design, boot arguments, test plans and measurements below describe the builds under test at the time. The pointer
gestures (§14) and the multitouch trackpad were deleted on 2026-12-24. The final design is §17, and §6 lists the boot arguments
as they are now.

Status 2026-11-11: **level 1 ran on the tablet** (`package/PianoTouch`, listed in `configs/k27-native-kexts.txt`, inert without
`piano-touch=N`): GENI SPI loopback passed, NT36532 identified, the BOE image downloaded with its CRC, scanning, the unit's
calibration loaded, frames with good checksums. Facts still marked *inferred* or *needs-boot* below wait for a run with a finger.
**Level 2** (`piano-touch=2`): the touch screen for macOS, which has no touch screen interface of its own, as what it understands
from a HID pointer (§14): tap = click, hold = right click, drag = left drag, two-finger scroll (fine, natural), two-finger tap =
right click, palms rejected, a pinch recognised (sent only on request). Multi-contact tracking (§14.2) feeds it; Apple's
multitouch path is not used. **Ran 2026-11-11** (§15.1): contacts, taps, drags and two-finger scrolling worked (12238 frames,
1 bad checksum); the Y axis was reversed on this BOE unit (now `PIANO_TOUCH_INVERT_Y=1` at build, §5); a second run lost touch
after ~5 minutes to the controller's watchdog state (0xfd) that three downloads in a row did not clear.
**The watchdog loop (2026-11-12, desk1 and desk-diag; fixed, host-tested, not run, §13)**: nobody touching, the controller went
into its watchdog state ~2 s after every download and every minute or two at rest, so the firmware was downloaded again every
~10 s (desk-diag: 25 downloads in its first 10 minutes). Cause (evidence: every watchdog onset in every run followed reads the
controller had not announced; inference: those reads are the trigger): the loop read frames by timers without an edge, and an
idling controller (op mode 2, nobody touching) announces only one frame every ~1.5 s. Fix: **a frame is read only when the
controller announces it** (an edge, or the line still high), as piano's stock driver and its Ubuntu read only in their gpio162
interrupt thread; the reference of a quiet controller from its few frames; the stock start sequence (stylus scanning off, the idle
baseline updated with 1, op mode 2). The 20-minute unattended proof image is §15.2. The attended list for the next session is §15.
Battery: at rest an idling controller is read ~0.7 times a second (one look at the latch per 50 ms; §13,
[`../power-irq.md`](../power-irq.md)); `piano-touch-irq=1` takes the edge from the TLMM interrupt.
Display rotation (2026-11-11, host-tested; on by default since 2026-12-30): `piano-touch-rotate=1` maps each contact into the rotated desktop before
the gestures (§5, [sensors.md](sensors.md) §5a.3).
Taps (2026-11-12, host-tested, not run): attend1's short taps became drags (11 of its 16 drags under 310 ms, most pressed 25-100 ms
before the lift and ending 6-70 px from their start: a lifting finger's centre moves on this sensor, whose nodes are 53 px apart).
The slop is 64 px now (32 before) and a drag starts only after the finger stayed past it for 80 ms (`piano-touch-drag-delay`), or
went past three times the slop: lifted before, the touch is the tap at its landing. Holds that wobbled past 32 px (drags of 700-1050
ms ending 20-52 px away) stay right clicks. A two-finger tap may take 700 ms (500 before: two of attend1's took 517-526 ms). The tap
line says how far the finger got (`gesture: tap -> click (N ms, M px at most from the landing[: past the slop, lifted before the
drag])`). The service answers `PianoTouchContact` (`PianoTouchClient.h`): the last frame with a finger, which PianoKeyboard asks
before it sends a touchpad tap ([keyboard.md](keyboard.md) §6a).

### 1. Purpose and gate

The panel as an input device, so the login window and the desktop work by touch ("login by touch", plan §4(d).3). The keyboard
cover ([keyboard.md](keyboard.md)) and the Mac's keyboard and mouse over USB (`piano-usb-hid=1`) are the other input paths.

The NT36532E is host-processed ("THP"): it streams raw 40 x 60 electrode matrices and reports no coordinates. The matrix to
contact work runs **in the kext** (`TouchMatrix.h`, Project-SunUEFI's decoder for this panel); no userspace daemon.

### 2. Hardware facts

| Item | Value | Source | State |
|---|---|---|---|
| Controller | NT36532E, a TDDI (drives the panel too), THP: no flash for the touch firmware, no coordinate mode | DT `touchscreen@0` `novatek,nt36532e` with `panel = <&panel>`; original bring-up plan §1 | verified |
| Bus | QUP1 SE2 `spi@a88000` (0x4000), CS0, `spi-max-frequency` 19.2 MHz, mode 0 | DT; the stock driver's own line on a BOE and on a CSOT tablet: `nvt_ts_probe: mode=0, max_speed_hz=19200000` | verified |
| SE firmware | SPI protocol, FIFO interface disabled ("GSI only"): SE DMA or GPI DMA, no FIFO | SunUEFI `docs/devel/boot/uefi-console.md`; plan §1 | verified elsewhere; read again in step 1 |
| SE DMA with the FIFO off | works on SM8750 QUP1 SE4 (OnePlus 13T) | UniXNU-Odin3 `PaganiInput.cpp` | **needs-boot** on SE2 |
| Pins | GPIO40 MISO, 41 MOSI, 42 CLK, 43 CS; function `qup1_se2` (1), 6 mA, no bias | DT `qup-spi2-*-state` | verified (function number inferred) |
| IRQ | GPIO162 rising edge = frame ready (latched in TLMM INTR_STATUS; with `piano-touch-irq=1` also on the TLMM summary SPI 208, INTID 240, while an idle frame's edge is waited for). Its PDC line (PDC 109 → SPI 620) is not used | DT `interrupts = <162 1>`; `../power-irq.md` §2.3 | verified (DT); summary delivery needs-boot |
| Panel ID | GPIO100 (`novatek,lcd-id-gpios`): 0 CSOT, 1 BOE; this unit is BOE | DT; plan §1 | verified (DT) / needs-boot (level) |
| Power, reset | none of its own: powered with the panel (lit by ABL/UEFI); reset and boot over SPI | DT (no supply, no reset GPIO); SunUEFI | verified (DT) |
| Clocks | GCC vote 0x52008 bits 18-21 (QUP1 wrapper) + 24 (`wrap1_s2`); CBCRs 0x23140/0x23144/0x23148/0x2315c, SE2 0x1827c; rate: QSPI-ref RCG 0x188c0 through the divider 0x1828c | K90 (same SE, same SoC), 13T QUP1 S4 code, mainline names | **inferred** |
| SMMU | QUP1 stream 0xa3 (SE DMA); GPI is 0xb6 (unused here) | DT `geniqup@ac0000 iommus` | verified |
| Protocol | trim ID `0e .. .. 32 65 03`; cascade: event buffer 0x11c400, poll info 0x1093d8; reset state 0xa0..0xaf, calibrated 0xa3 | SunUEFI, ShengNovatekTouch | verified on piano by SunUEFI (download, idle frames) |
| Frame | 257-byte transport block + THP packet (checksum, 40 x 60 int16); BOE payload 5192 B (frame 5449 B); 120 Hz | plan §1; Ubuntu | verified (Ubuntu) |
| Images | `novatek_nt36532_piano_fw_{boe,csot}.bin`, 245,760 B each (sha256 `b7999389…` / `14b30bb7…`) | xiaomipad-8pro-mainline `firmware/piano-input.json` | verified; both download byte-exact into the host model |
| Orientation | X along the 60 columns (3200 px), Y along the 40 rows (row-major matrix); Y reversed on both panels, X never flipped (`piano-touch-flip=auto`; the Linux project has BOE unreversed). **This BOE unit: Y reversed** (the owner at level 2, 2026-11-11; piano's Ubuntu needed a per-device invert_y on it too) | piano-thp `frame.cpp`, `orientation.hpp`; attend1 | verified on the tablet: `PIANO_TOUCH_INVERT_Y=1` (§5) |
| Calibration | from the tablet's own Android, never in our packages (§7 "The numbers of an installed tablet"): electrode centres `row_map[40]`, `column_map[60]` (52-54 px steps, not uniform), maxima 21360 / 32000 (pixels x 10), edge band 600 (60 px), gain 4350 / base 2700; `project_vendor_id` 26 = BOE | the unit's Ubuntu file (§7) | verified (file); its arrays are never written down here |
| Frames at rest | nobody touching: ~0.5 gpio162 edges a second, frame type 3, every read with or without an edge had a good checksum (1074 of 1074 in 210 s), peak delta 9-12 at rest | the first level-1 run, 2026-11-11 | verified; the few edges were the loop's own doing (next row) |
| Frame handshake | active (a finger, a start): gpio162 rises when a frame is ready and the frame waits until the host reads it; the next one is scanned only then: edges = reads, at most ~79 a second under a finger (a 5.1 ms read, ~7.5 ms scan). Idling (op mode 2, nobody touching; about 12 frames after a start): one frame announced every ~1.5 s (39 edges a minute), the event buffer rewritten by the controller in between (the counter advances, reads catch half-written frames). The watchdog state (transport 0xfd/0xfe, the line rising all the time, ~150 a second, no frames until a download) began after reads the controller had not announced, in every run (§13) | attend1, attend2 (2026-11-11), desk1, desk-diag (2026-11-12) | counts verified; the cause **inferred**; §15.2's run tests it. Later logs (both tablets, to 2026-12-31): 119-120 reads a second under a finger, and the frame does not wait: of the logged frames, the 639 with a good checksum were read in 4.5-6.0 ms and the 99 that took longer were all bad |

### 3. Specification sources

Behaviour only, nothing copied from GPL code: piano's Ubuntu (`nt36532e-thp` kernel transport, `device/piano-thp` processing)
as described in the original bring-up plan and, since 2026-11-12, as its transport's source and README
and piano's stock driver (MiCode `p81/nt36532`) behave (§13, `package/PianoTouch/UPSTREAM`); Project-SunUEFI's piano touch producer,
which ran this controller natively in UEFI over GPIO SPI (firmware loaded, idle baseline; touching broke the checksums: GPIO SPI is
too slow). Our start menu had the same fault on tablet 1 (2026-12-31: 23 reads, 21 bad checksums, 0 decoded).

The start menu drives the pins by hand and touches the TLMM only. A start code that read the reports with SE2 as this driver does (SE
DMA, a stream of its own in the apps SMMU, clocks from the firmware's driver; main `2939c1471b`) **stopped tablet 1 in the menu** on
2026-12-31, with an exception text on the screen. Which access did it is not proved. SE2's FIFO is no way round: the engine's firmware
switches it off (`IF_DISABLE 00000001` at all 824 logged starts of both tablets), and the IR engine, set up the same, froze the tablet
with its DMA (`docs/results-2026-12-01.md`). So the menu uses a report that was renewed while it was read: each value in it is a measured
one, and only the sum over all of them is wrong (`mend` in `firmware/bootmenu/touch/controller.cpp`). Its reference is the second frame,
and a node that falls far below it is corrected at once: a finger was in it. `make -C firmware/bootmenu test` replays this against the
controller's own clock; on a tablet it is still to be seen.

### 3.1 The SPI rate

A frame is 5449 bytes: 4.5 ms on the wire at 9.6 MHz, 2.3 ms at 19.2 MHz. With a pen the controller has a frame every 4.17 ms, so at
9.6 MHz it renews the frame while it is read, and the sum over it is wrong. The stock driver runs both panels at 19.2 MHz.

| | 9.6 MHz | 19.2 MHz |
|---|---|---|
| A frame read, average / longest | 5.2 / 8.7 ms | 2.4 / 3.5 ms |
| Bad checksums | 917 of 594,000 | 1 of 88,700 |
| Firmware loaded again | 29 times | once, before the pen was used |
| Pen packets | 0 | 15,559, of them 7 bad |
| Frames a second, a finger down | 119-120 | 119-120 |

Measured by opufaperuxu06-a11y on a CSOT tablet with v1.3.2 (pull request #35, two boots of 6893 s and 686 s). Our own logs at 9.6 MHz
agree: 5.2 ms, and every frame that took longer than 6 ms was bad (§2). For a finger nothing changes but the time: a touch arrives 2.8 ms
earlier, the interrupts stay one per frame, and the read thread, which sleeps in steps of 1 ms while the DMA runs, wakes about twice
for a frame instead of five times (inferred from the two times). At rest there is one frame every 1.5 s either way.

The engine's loopback does not leave the engine, so it passes at any rate. What shows whether the wires carry it is the trim ID and the
CRC the controller checks its firmware with. When one of them fails at the first start, the bus comes up again at 9.6 MHz
(`halfRate`, `tests/bus_rate_host.cpp`), and only after that SPI by hand. Once an image was taken the rate is not doubted any more: a
reload that fails later has another reason.

### 4. Components reused (provenance in `package/PianoTouch/UPSTREAM`)

| Piece | From | How |
|---|---|---|
| `GeniSpi.c/.h`, `tests/geni_spi_host.c` | NativeGeniSpi b5399b5 (QcomGeniSpi lineage), BSD-2-Clause-Patent | unchanged |
| bring-up order, image layout, chip tables, matrix decoder, SPI by hand | Project-SunUEFI `touch-product`, BSD-2-Clause-Patent | re-expressed (`Nt36532.h`, `TouchMatrix.h`, `Se2Bus.h`) |
| SE DMA through stream 0xa3, cache maintenance, vote bits | UniXNU-Odin3 `PaganiInput` (13T), UniXNU-sm8750-common `PeripheralIO.h` | re-expressed |
| start sequence (fw info, idle baseline 0x19, host-command handshake) | ShengNovatekTouch 69fdd62, Apache-2.0 (NOTICE kept) | re-written |
| bypass context bank | `package/PianoDwc3/SmmuStream.h` | included |
| HID class, publication, personality | `package/PianoKeyboard` / the VM-era HID class | same pattern (`TouchScreenHid.h`, §18.1) |
| calibrated position, edge mapping, calibration check | piano-thp `nvt_touch_core.cpp` (Apache-2.0, modified from xiaomi-sheng-thp by ianchb), `calibration.cpp`, `orientation.hpp`, `panel.cpp` (MIT) | re-written (`TouchMatrix.h`, `gen-touch-calibration.py`); the centroid's window widened (§14.2) |
| multi-contact tracker, palm rejection, the native touch router | new for piano | `TouchTrack.h`, `TouchNative.h` |

Not used: the multi-contact trackers of ShengNovatekTouch and piano-thp, and piano-thp's filters (`TouchTrack.h` is written anew).

### 5. IOKit family / ABI

`PianoTouch : IOService` on `IOPlatformExpertDevice`, a kernel thread, polled; in the power tree (`pianopower::join`, §16). At
level 2 a `PianoTouchScreen : IOHIDDevice` (vendor 0x1af4, product 0x5453; `TouchScreenHid.h`, §18.1), matched by a codeless
`IOHIDEventDriver` personality (`PianoTouchScreenEventDriver`); the 334-slot vtable is checked at the KC link. It is the panel's
only HID device since 2026-12-24 (§17).

**Display rotation** (`piano-touch-rotate=1`, the default since 2026-12-30; with 0 both inputs are refused as before and the reports are unchanged). The
rotation is CGDisplayRotation's (degrees clockwise, 90 = the panel's left edge up), told by the rotation agent `piano-rotated`
([sensors.md](sensors.md) §5a.2) after it read it back:
- `callPlatformFunction("PianoTouchRotation", false, (void *)(uintptr_t)degrees, (void *)source, 0, 0)` for a kernel caller, and
  the property `piano-touch-rotation` through `setProperties` (0, 90, 180, 270) from root or the console user (the agent runs as
  the logged-in user; xnu's `"console"` privilege). Both only record the request (`kIOReturnBadArgument` for another value,
  `kIOReturnNotPrivileged` for another caller, `kIOReturnUnsupported` without the argument). `piano-touch-rotation` is also
  published: the rotation in use.
- A new rotation takes effect when no touch is going on (`nativeIdle`), never in the middle of one (`pat_latch`). The native
  positions are the panel's own by default, and BackBoard applies the display's rotation itself (§18.7). With
  `piano-touch-native-axes=0` every contact is mapped into the rotated desktop (`package/PianoAuto/TouchRotation.h`,
  `pat_rotate`) and scaled over its size. One line per change:
  `rotation: 90 degrees from this touch on (was 0; from setProperties, change 1)`.

**Virtual trackpad** (2026-12-30, host-tested, not run on a tablet; `package/PianoTouch/TouchTrackpad.h`). `machdep.piano_touch_mode`
(any user may write it): 0 direct touch, the state at every boot; 1 the whole glass is a multitouch trackpad, a second HID device beside
the cover's (location `PTM`, the cover's is `PKM`). A 4-finger double-tap on the glass switches too. Piano Monitor shows each change for
two seconds, so nobody is in the other mode without knowing (W-615, W-646); the driver's `kIOMessageServicePropertyChange` tells it, nothing
is polled. **While the screen is locked, and at the login window**, the glass is a touch screen: a password or PIN is typed with the fingers,
and Piano Monitor is not there. The driver learns it from the kernel (`IOConsoleSecurityInterest` on the service root: `IOConsoleLocked`, or
the console session's `CGSSessionScreenIsLocked`), so it holds with and without `piano-unlock`. No double-tap switches then, a write of the
sysctl counts from the unlocking on, and the mode from before comes back with the unlocking (`lockChanged`; `by="screen locked"`). A switch ends every touch, and
fingers already down count for nothing until the glass is clear. Without the device (`trackpad: not there` in the log) a write of 1 is
refused with `ENODEV`. The tap's limits are for a hand, not for four fingers in one frame:

| Limit | Value | Why |
|---|---|---|
| first landing to last lift | 400 ms | fingers land over 40-80 ms and lift the same way; the tracker lets go up to 40 ms late |
| last lift to the next landing | 500 ms | relaxed double-taps have gaps up to about 450 ms |
| one finger's travel | 140 px (10.4 mm) | ring and little finger roll 100-120 px |
| the four fingers' mean displacement | 90 px (6.7 mm) | a swipe moves all four one way |
| two fingers against each other | 170 px (12.6 mm) | a pinch, spread or rotation, whose mean is zero |

Repeated 4-finger chords played that fast in a music app look the same and switch too.

**Its taps click** (W-444, 2026-12-31, host-tested, not run on a tablet). Glass cannot be pressed, and macOS's "Tap to click" cannot be
had for this device alone: MultitouchHID reads a device's `TrackpadUserPreferences`, then its `MultitouchPreferences`, and the user's
settings replace the defaults of our personality in them (measured: `Clicking = 0` over a default of 1). So the driver clicks itself
(`VirtualTrackpad`), and the cover's trackpad keeps the user's setting:

| Touch | macOS gets |
|---|---|
| one finger, at most 260 ms and 64 px (4.7 mm) | a primary click |
| two fingers, at most 540 ms and 64 px each | a secondary click, whatever System Settings says |
| a tap, then within 300 ms and 128 px one finger that stays or moves | the primary button held until the glass is clear: a drag |
| anything else | the fingers, from where they are when the touch stops being a possible tap |

- Until then nothing is sent, so the pointer is still where it was when the click comes, and "Tap to click", when it is on, has no tap to
  click a second time. The price: a stroke moves the pointer after its first 4.7 mm, a finger that rests after 260 ms, a scroll likewise
  (540 ms at rest). Two quick two-finger taps are two secondary clicks, not smart zoom.
- The report (from the 27.3 kernel's `AppleMultitouchTrackpadHIDEventDriver::handleInterruptReport` and the 27.2.1 MultitouchHID): the
  buttons in header byte 1 are read only while bit 1 of byte 7 is clear; they reach `dispatchPointingEvent` as the device's own buttons
  (2 is the secondary one as it is), and the next report with the bit set releases them. `mtFrame` always sets it, so the cover's button
  bit still reaches nothing.
- After a three-finger drag (Accessibility's setting) macOS holds the button for 625 ms; the first one-finger movement on the same device ends
  that hold before the pointer moves ([keyboard.md](keyboard.md) §6a, W-539). Here every finger is this one device's, so nothing is to be
  done; the stroke itself starts after its hold-back, as every stroke does (`touch_trackpad_host`).
- While a drag holds the button, MultitouchHID may log `No change in device button state` for each frame (from the binary).

**The pointer stays when the finger lifts** (W-615, 2027-01-02, host-tested, not run on a tablet). A user of v1.3.9 wrote that the pointer
jumps about. Every contact in their recording came from `PianoTouchMT`, so the tablet was in trackpad mode, and its trace of the display
shows, ten times and more, a pointer at rest for 0.1 to 1.3 s that moves for 2 to 6 refreshes and then the finger's lift 40 ms later. A
finger that leaves the glass slides: 1 to 3 mm in its last 100 ms (recorded fingers). Our frames say one size and one pressure for every
finger, so macOS cannot tell it from a movement.

- `TouchTrack.h` `leaving`: the contact's load is more than an eighth below that of its last frames. In 24 recorded contacts it never was
  while a finger rested or moved (2510 frames, 0.926 at the lowest), and it was in the last 1 to 4 frames before every recorded lift.
- `VirtualTrackpad` then leaves the finger where it is (`OneEuro2D::stay`), unless it goes 37 mm/s or more: a flick's last frames carry the
  speed macOS makes momentum of. A finger that only lightened goes on from there, without a jump.
- Seven recorded lifts of a finger that had held a place, each replayed from every third frame on, moved the trackpad's finger by 0.93 mm
  in the median and 1.96 mm at worst; now 0.18 and 0.48 (the slide before the load falls). `tests/LiftingFinger.h` has three of them and a flick.
- Chromium's touchpad library has the same rule: no movement from a slow finger while its pressure changes ("It's likely leaving the
  touchpad", `immediate_interpreter.cc` `StationaryFingerPressureChangingSignificantly`). Read for the rule, no code taken.
- The touch screen is not changed: a touch has its place, and macOS moves no arrow for it (12 users' reports, 38 stretches of 10 s with
  touches only: not one of 15702 pictures moved the pointer alone).
- On a tablet, the injector's area is the load: `sysctl machdep.piano_touch_mode=1`, then
  `sysctl machdep.piano_touch_inject="700:1600,1000,40 40:1604,1018,34 24:1608,1034,24 16:1618,1046,8 80:"`: a lift
  that slides 3.6 mm. In the host's replay the trackpad's finger goes 3.27 mm without the change and 0.28 mm with it.
- Open: a finger that lands at most two empty frames (17 ms) after another lifted, within 88 mm of it, is taken for the same contact
  (`gatePx` grows with each frame missed), and the pointer would fly that far. No recording shows it: the shortest gap is 342 ms.

**"The pointer wanders", a second report** (W-646, 2027-01-02, v1.3.11: with the change above). All 105 activity lines of its 14 s came from
`PianoTouchMT`: trackpad mode again, without a pen, a cover, a charger or a second display. Its summary said direct touch, for the mode was read
when the report was made, 88 s after the recording's end. Nothing in the report tells a pointer that follows a slow finger from one that jumps,
so the cause is open and the driver's behaviour is as it was. The next report tells (§17.3): the mode at the recording's start and end, who set
it, and for each contact how far from its landing it ended and its longest step in one frame. Another finger taken for the same contact (the
open item above) is a step of hundreds of pixels. A finger at 1 m/s makes 110 px (8 mm) in a frame.

### 6. Boot args

| Argument | Default | Meaning |
|---|---|---|
| `piano-touch=N` | 2 (the daily line; `pianoboot::kDefaultTouchLevel`) | 0: inert (probe declines, nothing mapped); 1: steps 1-7, statistics and contacts in the log, nothing for macOS; 2: the same plus the native touch screen, every finger a touch of it (§17). At 2 positions are not logged (taps on an on-screen keyboard at the login window would spell a password) unless `piano-touch-trace=1` |
| `piano-touch-stop=N` | 0 | stop before step N (2: survey only; 4: bus up and self-tested, controller untouched) |
| `piano-touch-bus=N` | 0 | 0 GENI, else SPI by hand; 1 GENI only; 2 SPI by hand only (no SMMU access then) |
| `piano-touch-khz=K` | 19200 | the SPI rate, 1000..19200. 19200 is the device tree's maximum and what the stock driver runs on both panels (§3.1); 9600 until v1.3.4. When the first start's identification or firmware does not get through, it goes on at 9600 |
| `piano-touch-seirq=N` | 2 | engine interrupt outputs while polled: 2 on (13T and K90 keep them on, their status bits follow them; ArmCpu keeps unused SPIs disabled at the GIC); 1 off; 0 off, then on if the DMA loopback times out |
| `piano-touch-smmu=0` | 1 | do not write the SMMU (read only) |
| `piano-touch-loopback=0` | 1 | skip the engine's loopback self-test |
| `piano-touch-mode=V` | 2 | operating-mode command value (65536: not sent); 2 is the stock driver's idle mode (1 its active one) |
| `piano-touch-baseline=0` | 1 | no idle-baseline command (default: sent with 1 as the stock driver and Ubuntu; 0 until 2026-11-12) |
| `piano-touch-threshold=T` | 200 | contact threshold of the decoder |
| `piano-touch-flip=B` | auto | auto: this unit's Y from the build (`PIANO_TOUCH_INVERT_Y`, §7) if given, else Y reversed on both panels (a built-in calibration's `invert_y` wins over that; numbers that come at run time carry none); 0..3: bit 0 X, bit 1 Y flipped (wins over all of them) |
| `piano-touch-poll=MS` | 1 | edge polling interval while the panel is busy |
| `piano-touch-idle=MS` | 50 | at rest the latch looked at once per MS (20..200): an announced frame waits at most that long (§13); 0: every frame at once, never at rest |
| `piano-touch-irq=0` | 1 | at rest the edge polled (a look per idle period) instead of by the TLMM summary interrupt, waited for one idle period at a time (§13); the default flipped to the interrupt 2026-12-01 (the private evidence notes), `=1` remains the explicit opt-in spelling |
| `piano-wake-log=S` | 60 | the `idle: N wakeups in S s` line every S seconds (0 none; shared) |
| `piano-touch-trace=1` | 0 | more frame headers; contact positions also at level 2 |
| `piano-touch-rotate=0` | 1 | do not follow the display's rotation (§5). By default `PianoTouchRotation` and `piano-touch-rotation` are taken and contacts mapped from their touch-down; the virtual trackpad (§5) needs it |
| `piano-touch-inject-ms=MS` | 8 | the injected frames' period (4..50) |
| `piano-touch-noedge=MS` | 0 | A/B only: also read without an announced frame, as before 2026-11-12 (busy MS after the last read, 25..200; at rest the idle period + 50 ms; the display off every 200 ms; never in the 2 s after a start until its first edge). 0: never (§13) |
| `piano-touch-palm=N` | 48 | a blob of N nodes or more (at half the threshold) is a palm (8..2400; 0: no palm rejection by size or peaks) |
| `piano-touch-confirm=N` | 2 | frames a new contact needs before it counts (1..5) |
| `piano-touch-fast=P` | 2 x threshold | a first peak of P or more counts in its first frame (the first report a frame sooner; 0: never) |
| `piano-touch-cpu-hold=US` | 2000 | while the panel is busy no CPU idle state slower than US to leave (`piano_cpuidle_latency_hold`, compiled in only for a kernel that has it, §7); 0: none |
| `piano-touch-pm=0` | 1 | not in the power tree: system sleep and restart do not stop the frames (§16) |
| `piano-touch-display=0` | 1 | ignore NativeGopDisplay's `piano-display-power`: touch reports with the display off as well (§16) |
| `piano-touch-native-axes=0` | 1 | the touch screen's positions in the rotated desktop's axes (default: the panel's own; BackBoard rotates a digitizer's positions itself, §18.7) |
| `piano-touch-native-uuid=U` | the panel's | the display UUID the touch screen's event service carries (default: NativeGopDisplay's IOMFBUUID of the panel, §18.6-18.7) |

Deleted on 2026-12-24 with the pointer and the trackpad (§17.7). These have no reader, and a token left on the line is
ignored: `piano-touch-native`, `piano-touch-mt`, `-mt-scale`, `-mt-tap`, `-mt-trace`, `piano-touch-gestures`, `-hold`,
`-slop`, `-drag-delay`, `-scroll`, `-scroll-res`, `-scroll-invert`, `-pinch`.

### 7. Build and kernel collection

`tooling/k27/build-native-piano-touch.sh`: host tests. The images and objects come after them.
- GeniSpi; the NT36532E model over whole transfers and bit by bit; both real images downloaded into the model with its CRC
  check; the probe after a suspend.
- The decoder, the multi-contact points, the tracker and palms on synthetic frames through the native router (§14.2, §17.6).
- The rotation latch, clocks, the frame pace with and without edges, the burst hold, the power states.
- `touch_native_host`, `mt_hid_host`, `stylus_hid_host`, `touch_stress_host` (§17.6).

Then the pinned images are staged
into the ignored `out/native-kexts/PianoTouch/firmware` and `.incbin`'d, the objects. `tooling/k27/build-native-image.sh` builds it
with the list; PianoTouch links after PianoA830 (it takes A830's `sm8750_gcc_vote_owner` around the 0x52008 write). Without the
images the build warns and step 5 stops on the target ("no usable image"). The CPU latency hold is compiled in only when the
kernel the KC will link (`K27_KERNEL`, default the 0059 one) exports `piano_cpuidle_latency_hold` (k27 0061+): the KC linker takes
no weak imports. The build prints `PianoTouch: CPU latency hold compiled in (kernel-k27-0062-native.macho exports ...)` or `no CPU
latency hold (...)`.

**Calibration.** The unit's Ubuntu touchscreen calibration is a private JSON file (schema 1), made by xiaomipad-8pro-mainline
`tools/extract-thp-calibration.py` from the vendor `piano_nova_<panel>_thp_config.ini`. Its path is `PIANO_TOUCH_CALIBRATION`, in
the environment or `~/.config/piano/env`; no path, hash or value of it is in this repository. The build passes it through
`tooling/k27/gen-touch-calibration.py`, which checks it as piano-thp does (40 x 60, 10 units per pixel, strictly increasing maps
inside their maxima, edge band below half an axis) and writes `out/native-kexts/PianoTouch/gen/PianoTouchCalibration.h` (ignored).
The build prints `calibration: unit file (panel BOE, sha256 xxxxxxxx), electrode maps, edge 60 px`, or `calibration: none (...):
linear map` when the file is absent, unset (`PIANO_TOUCH_CALIBRATION=` in the environment) or invalid (with the reason). With it, a
contact's position is piano-thp's: the electrode positions weighted by max(delta - 25, 0) over the contact's nodes (§14.2), then the
edge stretch, then the orientation, then / 10 to pixels. Without it, the linear map over node centres.

**The numbers of an installed tablet.** The published driver is built without a calibration, for the vendor's file may not be in our
packages. Up to v1.3.6 that was all: fingers used the linear map and the Focus Pen could not write. Now each tablet gives its own:

1. At each installation and update the installer reads the fitted panel's file from this tablet's Android (`tooling/installer/panel_numbers.py`),
   checks it as above and writes `EFI/UniXNU/piano-touch.numbers`: version, panel, length, the numbers, CRC-32 (`PanelNumbers.h`; 988
   bytes, 448 without the pen's), and the same with the Focus Pen Pro's as `piano-touch-pro.numbers`. No such file, or another form of it: a note in the installer's log, the rest goes on.
2. At each start of macOS `piano-update boot` (root) gives the files to `piano-pen numbers`, which sets the property `PianoTouchNumbers`
   of `PianoTouch`; so does the end of a live update. This comes before the wait for the desktop.
3. The driver checks everything again, the panel against gpio100 too, and its frame thread takes the numbers between two frames while
   nothing is on the glass. With a pen's part the pen's service starts; the one part does not replace the other. Nothing is kept across a restart; a second delivery replaces the
   first; sleep and a new firmware download keep them.

The log says `calibration: this tablet's own numbers taken (BOE panel): fingers and pen`, or `calibration: numbers NOT taken: <why>`, and then
the linear map stays. The numbers themselves are never logged. **The orientation is no part of the file**: `invert_y` of the vendor's
file is not carried, and Y stays reversed on both panels as before. Host tests only so far.

**This unit's Y orientation** (`PIANO_TOUCH_INVERT_Y`, in the environment or `~/.config/piano/env`: `1` Y reversed, `0` as the
processor gives it; private like the calibration, never committed). The first level-2 run showed this BOE unit's Y reversed under
the panel's default of that time (no flip; since v1.1.0 the default is Y reversed on both panels); piano's Ubuntu needed a per-device invert_y on it as well. The generator writes it as
`kUnitInvertYOverride` (with or without a calibration file) and `piano-touch-flip=auto` takes it before the file's `invert_y` and
the panel; an explicit `piano-touch-flip=0..3` still wins. The build prints `...; Y reversed by PIANO_TOUCH_INVERT_Y=1`, the boot
`orientation: this unit's Y reversed by the build (PIANO_TOUCH_INVERT_Y=1): ...` and `orientation: flip X 0, Y 1 (this unit: Y
reversed (PIANO_TOUCH_INVERT_Y=1 at build); ...)`. For this unit: add `PIANO_TOUCH_INVERT_Y=1` to `~/.config/piano/env`.

### 8. Hardware test plan

Fails safe: RAM boot, `piano-reset-after=180`, back in ABL fastboot, the installed system untouched. Images as the installed
`gpu` profile, so the login window comes up:

```sh
PIANO_VMM_PRESENT=0 PIANO_GPU=2 PIANO_RESET_AFTER=180 \
  PIANO_EXTRA_ARGS="panic_on_crash_disabled=1 piano-usb=2 piano-touch=1" tooling/k27/build-native-image.sh   # level 1
tooling/native/native-loop.sh out/ram/boot-piano-macos-ram-A-bundled.img
grep 'PianoTouch:' logs/native-runs/*-loop/xnu-console.txt | tail -80      # or live: tooling/native/usb-console.py
```

During the run, once the login window shows (verification, not calibration: the unit's maps are built in): press a fingertip as
far into each corner as it goes (top-left, top-right, bottom-left, bottom-right), then once in the middle, then drag left to right.
Level 2: the images and the attended list of §15 (tap, hold, drag, two-finger scroll and tap, palm, the display off, a suspend).
Level 1 ran on 2026-11-11 (§2 "Frames at rest"): everything up to the frames passed, nobody touched the panel.

Level 1, expected in order: `start: piano-touch=1 ... flip auto ...`; `calibration: unit file (panel BOE, sha256 xxxxxxxx),
electrode maps, edge 60 px`; `step 1` with six `pins:` lines, `gcc: vote 0x52008 = ...`,
`gcc: SE2 clock: ...` (a hardware-gated AHB branch reads `hw-gated`, which counts as running), `se2: FW_REVISION ... (protocol 1: SPI) IF_DISABLE 00000001 (FIFO disabled: SE DMA)` (or `registers not
read (a QUP1/SE2 clock is off)`), two `firmware CSOT|BOE: 245760 bytes ... parsed`; `step 2`, `smmu: ... bypass set`; `step 3`,
`geni: votes ... (set under the lock | already set) ... branches on`, `geni: SE2 clock N Hz ... divider ...`, `geni: SE DMA through ...`,
`geni: init (SE DMA, engine interrupt outputs on): 0; ... DELAY 00000000`,
`geni: loopback PASSED`, `geni: pins qup1_se2`; `step 4`, `identify (GENI): NT36532 ... id 0e .. .. 32 65 03, table 0 (E),
cascade, event buffer 0x11c400`; `step 5`, `firmware: lcd-id gpio100 = 1: BOE panel`, `firmware: download 1 done ... reset state
0xa0..0xaf`; `step 6`, `start: scanning ...; payload 5192 ...; ... calibrated ...; stylus off taken, baseline command (1) taken,
mode 2 taken`; `step 7`, `frames: gpio162 CTL ... (rising edge latched since step 5, not enabled), level 0, latched 0|1`,
`orientation: flip X 0, Y 0 (BOE panel: as processor Y; panel BOE by the calibration), position from the unit's electrode maps
and edge mapping`, `frames: a frame read only when the controller announces it (a gpio162 edge, or the line still high after 25
ms), none without one: ...`, `frames: first gpio162 edge after N ms`, three `frame N ... checksum ok` lines, `frames: the
controller quiet (no edge for 400 ms) 1: N frames since the last start ...` (about 12 after a start), `matrix: reference of N frames
...` (formed once the controller went quiet, or of 32), `frames at 5 s: ...` every 5 s for 30 s then every 60 s (nobody touching,
the controller idles: ~1 read/s, ~1 edge/s; while touching ~80 of each), each with `frames: reads N: E on an edge, L on the line
still high, B without either` (B stays 0), and per contact `contact N down at (x, y) px, peak P,
area A nodes, frame F` / `contact N up at (x, y) px after T ms (F frames, peak up to P, area up to A nodes)`; every minute
`idle: N wakeups in 60 s, irq M (R frame reads; S idle sleeps; ...)` (~1200 at rest, R ~40). Pass: checksum ok >= 99 %;
the corner presses land within about 10 px of the panel's corners, (0, 0), (3199, 0), (0, 2135), (3199, 2135) (the edge stretch
reaches the border), the middle one near (1600, 1068), Y growing downward. A corner on the wrong side means the orientation is
wrong (`piano-touch-flip=2` reverses Y, `=1` X, `=3` both); corners 20-60 px short of the border mean the edge mapping is not in
use (`calibration: none` in the log). Level 2 adds `native: touch screen published: ... every finger is a touch of it ...` and
`native: event service IOHIDEventDriver published on the touch screen ...` (§17.3). Touches land under the fingertip, with no
pointer, and give what §17.2 lists (§17.5 lists the checks).

| Line | Meaning, next step |
|---|---|
| no `PianoTouch: start` | KC without PianoTouch, or no `piano-touch` argument |
| `calibration: none built in: linear map until ...` and no `numbers taken` after it | nothing delivered: `piano-update` in the system log says why (no file on the EFI partition, or refused). Positions are linear, the edges fall short, no pen |
| `WARNING: lcd-id gpio100 says X but the calibration's project_vendor_id N is Y` | the pin and the file disagree on the panel: orientation follows the file, the firmware image the pin; one of them is wrong (check the panel, re-extract the file) |
| `smmu: no bypass ...` / `... did not take` | SE DMA impossible this boot; GENI falls back to SPI by hand |
| `geni: ... branches NOT all on` | the 0x52008 bits do not start the SE2 clocks (inferred bit/branch wrong): fallback |
| `geni: the SE2 clock rate is unknown` | RCG source not decoded (raw values in the line before): fallback |
| `geni: the engine holds no SPI firmware` / `a command is running` | SE2 not usable as SPI here: fallback |
| `geni: loopback FAILED (rc -110 ...) ... moved 0/0` | the DMA never completed: SE DMA does not run on SE2 this way (try `piano-touch-seirq=0`/`1` once; else GPI DMA is the next step); fallback |
| `geni: loopback FAILED (rc 0 ...): k/64 bytes back` | bytes move but wrong: packing or cache maintenance |
| `bus: GENI not usable: SPI by hand ...` | the fallback ran: steps 4-6 still answer the controller questions; frames then ~10/s, checksums break while touching |
| `identify (GENI): NO NT36532 ... id ff ff ...` (or `00 ...`) then `identify (by hand)` | the engine does not reach the controller (pins, rate, CS) |
| `FAILED at step 4: identify ...` | no answer by hand either: controller unpowered or not on these pins |
| `firmware: lcd-id gpio100 = 0: CSOT` | unexpected for this unit: check the pin before trusting the image choice |
| `firmware: download N FAILED: attempt 3, stage S (rc R)` | stage 1/2/4 with rc -5: transfers fail; 5: auto copy never ends; 8: reset state never 0xa0..0xaf (CRC mismatch, data corrupted). At 19200 kHz the next line is the one below |
| `geni: the controller does not get through at 19200 kHz: 9600 kHz from here on` | the first start only: no trim ID came back, or the controller's CRC refused the image. Touch works, a pen will not (§3.1): send the lines from `PianoTouch: start` on |
| `stylus off NOT taken` / `baseline command (1) NOT taken` / `mode 2 NOT taken (continuing)` | the firmware did not clear the command byte; frames may still come (SunUEFI sends no baseline command): look at the frame lines |
| `geni: transfer N: the engine is still busy` | a command still running 2 ms after the previous DMA completed: the engine hangs |
| no `first gpio162 edge`, `0 on an edge`, no frames read at all, also under a finger | GPIO162 does not latch: nothing announces a frame, so nothing is read (§13). Every run so far latched its edges; `piano-touch-noedge=50` reads without them (the rules that ended in the watchdog loop) |
| `frames: no frame for N ms with a contact or a gesture on (K times): taken as the lift` | an active controller stopped announcing under a finger (an edge lost?): the contact ended as a lift, the touch comes back with the next edge |
| many `checksum BAD` | reads not synced to the edge, or slower than a frame (`GENI divider 2` in the `geni: SE2 clock` line: §3.1); reads without an announced frame (B > 0) catch half-written frames |
| `frames: 11 watchdog frames in a row (state S); the first read X, T ms after the read before it (...); N frames since the last start, M ms ago`, then `watchdog (state S, N frames in a row): the download again (K for the watchdog...)` | the controller's watchdog state (0xfd; 0xfe: idled first, swrst <- 0xaa): downloaded again at once, then every 10 s while it comes back, never given up. The first line says what preceded it (X: on an edge, on the line still high, or without either): `without either` means a read the controller had not announced (§13, B > 0: `piano-touch-noedge` set?); `on an edge` with B = 0 would refute §13's inference (record the line, the `frames: reads` line and what was going on) |
| `geni: a QUP1/SE2 clock branch is off ...` | someone cleared PianoTouch's 0x52008 votes or the branch stopped: voted again, that transfer skipped (an SE2 access then would have stalled the bus) |
| `FAILED at step 7: frames: 50 frame reads in a row failed` | the transport died mid-run |
| level 2 without `event service ... published` | IOHIDEventDriver did not attach (personality/IDs) |
| `contact N down` lines but no touch in macOS | the reports go nowhere: `native: handleReport` failures, no `native: event service IOHIDEventDriver published on the touch screen`, or `displayUUID none` (§18.6) |
| every tap a `contact N is a palm` | the finger's blob is larger than `piano-touch-palm` (the `area A nodes` of its down line): raise it |

### 9. Fallback

`piano-touch=0` removes the driver from the boot (the default is 2, §6); `piano-touch=1` keeps it running with nothing published to macOS; `piano-touch-bus=2` keeps the controller questions answerable
without SE DMA. Input meanwhile: the keyboard cover, or the Mac's keyboard and mouse over USB.

### 10. Open questions

1. Does SE DMA run on SE2 with the FIFO disabled, and do its status bits latch with the interrupt outputs off? (step 3's loopback)
2. Are the inferred clock facts right (vote bit 24, branch 0x1827c, the rate)? (step 3 lines)
3. The orientation and the edge mapping natively (the verification step): Ubuntu's BOE no-flip and edge stretch, not yet seen here.
4. The checksum rate at 19.2 MHz on a BOE panel, and the CPU cost of the polled thread (§3.1).
5. Multi-touch: answered by the native touch screen (§17, §18). macOS's own direct-touch path takes every finger, and the
   multitouch trackpad detour of 2026-12-02 was deleted on 2026-12-24.
6. Charger noise (USB cable always in): the stock driver and Ubuntu send the external-power state after every start (host
   command 0x53 online / 0x51 offline, `{0x53, 0x00}` at event + 0x50, no command-byte handshake); not done (PianoPower knows the
   USB input's state). The first suspect if §15.2's run still shows a watchdog after announced reads only.
7. Finger peaks and blob sizes on the real panel (the defaults: fast confirmation at 400, palm at 48 nodes) are guesses until
   §15's `contact N down ... peak P, area A nodes` lines show them; nobody touched the panel in the level-1 run.
8. Does the controller idle its scanning at rest and return to edges on every frame under a finger? The counts say it idles
   (one announced frame every ~1.5 s, §13); its wake latency under a finger (the model's 30 ms) and the scan modes (4 active, 2
   idling: `piano-touch-trace=1`'s frame headers) are for §15.2's run and the attended one. Whether the stylus command and the
   baseline value 1 change the idle behaviour: open (they came with the announced-frame rule, as the stock driver sends them).
9. Does the TDDI keep its firmware across a display-off and a suspend (§16's probe says which, per event)?

### 11. Keyboard cover

Its own page: [keyboard.md](keyboard.md) (`package/PianoKeyboard`, WN8030 over software I2C, `piano-keyboard=N`).

### 12. Licence note

New code under BSD-2-Clause-Patent; reused pieces under their own licences as listed in `package/PianoTouch/UPSTREAM` (one
Apache-2.0 source, NOTICE kept). Linux `spi-geni-qcom` (GPL-2.0) was not read for this work; K90's code is facts only. piano's
stock `nt36xxx` driver and Ubuntu's `nt36532e-thp` transport (GPL-2.0) were read on 2026-11-12 for their behaviour only (§13: the
read pace, the recovery, the start sequence); no code was taken (`package/PianoTouch/UPSTREAM`).
The panel images and the unit's calibration stay out of every repository: the calibration is read from the tablet itself (§7), or for a private build from the path in
`PIANO_TOUCH_CALIBRATION` and only its panel and an 8-digit hash prefix are logged.

### 13. The frame pace: a frame read only when announced (`piano-touch-idle`, `piano-touch-irq`, `piano-touch-noedge`)

**The rule** (2026-11-12, after desk1 and desk-diag; `TouchPace.h` `readOn`, host-tested, not run): a frame is read only when the
controller announced it, by a rising edge of gpio162 latched in TLMM (raw status, configured from step 5 on) or by the line still
high 25 ms after the last read started (an edge missed). Never by a timer:
- busy (a contact, a gesture, watchdog frames, the decoder still learning while the controller is active) and 1.5 s after: the
  latch looked at every 1 ms, every announced frame read at once (~79 a second under a finger);
- at rest: the latch looked at once per idle period (`piano-touch-idle`, 50 ms; with `piano-touch-irq=1` the TLMM interrupt is
  waited for, one idle period at a time): an announced frame waits at most that long; an idling controller is not read at all;
- the display off: the latch looked at once per 200 ms;
- a latched edge is never dropped: it is cleared when taken, and once after each download (the edges before it were the old
  firmware's or its watchdog state's; the display's return and a resume no longer clear it, which desk-diag's display-on restart did:
  `no edge within 2000 ms of start 1`);
- the controller **quiet** (no edge for 400 ms; active again after 3 edges each within 400 ms of the one before): `frames: the
  controller quiet (no edge for 400 ms) N: M frames since the last start T ms ago; read only when it announces a frame`. A reference
  still being learned is then formed from the frames so far, at least 4 for the type and 4 samples (`TouchMatrix.h` `matrixSettle`;
  piano-thp takes the first idle frame as its reference): `matrix: reference of N frames of type 3 (40 x 60), formed once the
  controller went quiet`. Without it the 48 frames of the type probe and the reference would take ~70 s at one per 1.5 s;
- a contact or a gesture without a frame for 250 ms (an active controller announces one every ~12.6 ms): taken as the lift (an
  empty frame through the tracker and the gestures, so a short touch still clicks), anything still going on released (`frames: no
  frame for N ms with a contact or a gesture on (K times): taken as the lift`; piano-thp releases a stalled stream after 100 ms);
- `piano-touch-noedge=MS` (25..200; default 0): also the reads without an announced frame of before (busy MS after the last read,
  at rest the idle period + 50 ms, the display off every 200 ms, none in a start's first 2 s before its first edge), for an A/B
  only; gpio162 not mapped (no latch): one read per 200 ms, the level-1 loop. SPI by hand: at most one announced frame per 100 ms.

**Why** (the runs; evidence is a count or a quoted line, inference says so):

| Observation | Source | Kind |
|---|---|---|
| Active (a finger, a start), the controller announces every frame and scans the next one after the read: edges = reads. attend1's touch session read every frame on its edge (`79 reads/s, 79 edges/s`, `39/39`, `24/24` at 209-329 s, the counter gaps unchanged at 1113): no watchdog in those 300 s | attend1 `20261111-232732` | evidence |
| Idling (op mode 2, nobody touching) it announces one frame every ~1.5 s: desk-diag at rest 39 edges and ~574 reads without either a minute at the 100 ms rest pace (206-266 s); desk1 16 edges in 30 s at the 200 ms display-off pace; level 1 0.6 edges/s. Its event buffer still changes in between: the packet counter advances ~0.9 per read without an edge | desk-diag `20261112-093853`, desk1 `20261112-081349`, `20261111-203446` | evidence |
| After a download it announces about 12 frames, then idles: +51 edges in the minute with download 3 (+39 without); the reference (48 frames) took 2.3-2.4 s, i.e. the busy pace's 50 ms reads without an edge supplied it | desk-diag 86-266 s, `matrix: reference ... after N good frames` 2.4 s after each start | evidence (counts); which reads: inference |
| Every watchdog onset followed reads the controller had not announced. desk-diag: 1.8-2.2 s after a start (start 4 at 289.3 s, `11 watchdog frames in a row` at 291.1; 6 at 309.3, 311.1; 8 at 338.8, 340.6; download 17 at 446.4, 448.5), while the busy pace read every 50 ms without edges; at the 100 ms rest pace after 51-107 s (129.8, 181.7, 288.9 s); with the display off (200 ms reads) after 34 s at boot and 39 s after the display went off (647.4 → 686.5 s); desk1 the same at ~35 s; attend2 and the 01:32 run at once under 12 ms reads without edges | the runs above, `20261111-234057`, `20261112-013224` | evidence (the coincidence, every onset) |
| Reads of an idling controller catch half-written frames: 42 bad checksums among 6429 data frames; transport blocks `ff fd fd fd fd fd ff fd` with an advancing packet counter (159, 443, 501, 672, 858: not a watchdog run) | desk-diag frames 352-1130 | evidence |
| In the watchdog state the line rises all the time: every 200 ms display-off read on an edge (`4 reads/s, 4 edges/s` from 746 s), 1209 blocks in 7.8 s at the busy pace | desk-diag | evidence |
| piano's stock driver (MiCode `vendor_xiaomi_proprietary_touch-driver` `p81/nt36532/nt36xxx.c`) and its Ubuntu (`nt36532e-thp` `core.c`) read a frame only in their gpio162 interrupt thread. Stock downloads again after more than ten 0xfd/0xfe blocks in a row (0xfe: idled first); its ESD check (the 0x77 handshake and a 1.5 s IRQ timer) is compiled out (`NVT_TOUCH_ESD_PROTECT 0`): no periodic host command or heartbeat. Ubuntu has no recovery at all, and it is the touch path of its daily-use releases | the drivers' sources, read for behaviour only | evidence (their code's behaviour) |
| Their start sequence: stylus scanning off (BF04 = 0), the idle baseline updated (BF19 = 1), op mode 2, which the stock driver's THP mode 53 calls idle (0 active: op mode 1; 1 idle: op mode 2). PianoTouch sent BF19 = 0 (sheng's) and no BF04 | stock `nt36xxx.c` 4114-4152, `nt36xxx_ext_proc.c`; Ubuntu `README.rst` | evidence; whether they mattered here: open |
| The level-1 run read without edges every 200 ms for 300 s with no watchdog and no bad checksum | `20261111-203446` | the counterexample: that boot ran without PianoPower, PianoBacklight and the cover; why its controller tolerated the reads is open |

Inference: a read the controller did not announce, while it idles, collides with its own work on the event buffer and sometimes ends
in its watchdog reset (the touch firmware lost: the ROM's 0xfd/0xfe blocks and edges until a download), right after a start's idle
entry almost always. The 2026-11-11 explanations (a frame starved for ~0.5 s; reads inside the scan cycle) are kept in the model,
but every case they explained read without an announced frame too. Neither the idle pace (reading too rarely: the stock driver
does not read an idling controller at all), a missing heartbeat (none in the stock driver), the SPI clock (9.6 MHz in every run,
good checksums on announced frames) nor a misread idle state (the 0xfd runs are the stock driver's watchdog pattern, recovered only
by a download) fits as well.

Host model (`tests/touch_host.cpp` `FeedModel`, `simulateFeed`, stepped every millisecond, the loop's passes at its own times; the
loop's decision is `TouchPace.h` `readOn` itself): active as before (a frame ready 6.5-11 ms after the previous read, waiting; a read
before it or a frame unread for 450 ms: 0xfd); idling from 300 ms after a start or the last finger (one frame announced every
1.5 s; a read it did not announce: 0xfd with odds of 1 in 6 in the first second of idling, 1 in 700 later, desk-diag's); the watchdog
state raises the line every scan. Results: 20 minutes at rest, desk-diag's rules: 117 downloads, 1175 reads without an edge; the
default rules: 0 watchdogs, 0 reads without an announced frame, 798 reads (every announced frame), the reference after 0.7 s
(settled), ~22 wake-ups a second; a touch on the idling controller read at most 85 ms after it landed (30 ms its wake, one idle
period, the read), 471 frames in 5 s under a finger, the lift seen in the frames; the attend1/attend2 cases (the attend rules:
1 starvation; 4 collisions, 3 downloads) and desk1's (without the grace: 4 downloads, never back) still reproduced, the default
rules in all of them never at 0xfd; edges always, every third lost, none at all (then the line's level, which the tablet's line
never showed: a pulse), cycles of 11.6 and 16 ms, the display off: an announced frame waits at most 193 ms.

History. 2026-11-11: one frame per idle period with the latched edge dropped after each sleep, 12 ms reads without an edge while
busy (attend1/attend2). 2026-11-12 morning ("keeping the controller fed"): edges never dropped, reads without an edge after 50 ms
busy, the idle period + 50 ms at rest, every 200 ms with the display off, never more than 250 ms unread, and `StartGrace` (no read
before a start's first edge, desk1): desk-diag ran them and looped all the same.

With `piano-touch-irq=1` the wait for the edge (when it is not latched at the idle period's end) is the TLMM interrupt: gpio162 on the summary line SPI 208
(`package/common/PianoIrq.h` `tlmm::Pin`, the table shared with PianoKeyboard), enabled only for that wait (the handler masks
it), with INTR_CFG's PDC bit cleared. Ubuntu measured touch reads 43-51 % slow while the system idle state (4.4 ms exit) was
entered and held a 2000 µs CPU latency limit per transfer (`../ubuntu-history/kernel.md` top finding 8): the busy state therefore
stays on 1 ms polls, and a bad checksum on a read after an interrupt (a late wake) makes the next idle edge polled. Three
timed-out waits in a row with the latch set turn the interrupt off (`no interrupt in 3 waits in a row`); a storm on the line
(its guard) too. Lines: `frames: gpio162 interrupt on the TLMM summary (SPI 208, INTID 240): slot N, INTR_CFG armed ... masked
...` or `... NOT used (why)`. Test images and the A/B: `../power-irq.md` §5.

**The watchdog** (`WatchdogRecovery`): eleven watchdog transport blocks in a row (0xfd, or 0xfe: idled first, swrst <- 0xaa) and the
download again at once; while it comes back sooner than 10 s after a download, the next one 10 s after it, and so on, never given
up (2026-11-11: three downloads in a row, then `FAILED at step 7` and no touch for the boot). With the display off it is only
counted (the blocks are read as the controller announces them); at the display's return the probe reads the firmware info and the
reset state (§16), which survive the watchdog state, and the frame loop downloads after eleven blocks. Lines: `frames: 11 watchdog
frames in a row (state 0xfd); the first read on an edge|on the line still high|without either, T ms after the read before it
(...); N frames since the last start, M ms ago` (what preceded it, §8), `frames: watchdog (state 0xfd, 11 frames in a row): the
download again (N for the watchdog[; it came back: every 10 s from now on, never given up])`, `frames: watchdog (state 0xfd) again
T ms after its download: the next download in T ms`, `frames: the download for the watchdog failed: again in 10 s`. With every
stats line: `frames: reads N: E on an edge, L on the line still high, B without either; gpio162 now 0|1; watchdog frames W,
downloads for it D`: B is 0 unless `piano-touch-noedge` is set.

**Back to the idle mode after a touch** (2027-01-01, W-490; `TouchPace.h` `IdleDoze`, `TouchWorker.inc` `idleDozeStep`; host-tested,
not run). Measured on tablet 1 (BOE, v1.3.6 rc1): 40 frames a minute from a start to the first finger, 7200 a minute from then on with
nothing on the glass, until the display goes off and on. The idle mode (BF01 = 2) is the host's to ask for, every time: a touch ends it
and the controller does not go back by itself. Stock does it from its THP daemon through the driver's `THP_LOCK_SCAN_MODE` (mode 1000,
value 1 = operating mode 2; `nt36532_touch.ko` `nvt_set_cur_value`). Android's log of a piano (80 touches): BF19 = 1 a median of
245 ms after the last finger is up, BF01 = 2 250 ms after that (`thp_set_doze_mode_func: enable doze mode`), the second one dropped
when a finger lands in between, neither with a finger down. UniXNU-sheng (00ba909) found the same stream after a touch and sends BF01
alone after 3 s; it has not measured it.

- With no contact and no point in the frames, no pen near, no recovery and frames still coming, 3 s after the last use: BF19 = 1,
  250 ms later BF01 = 2, on the frame thread; the answer is looked for every 10 ms for 110 ms, never waited for.
- A point in a frame drops what is left of it, the answer too: nothing of it is on the bus under a finger. A finger that lands after
  BF01 finds an idling controller, as before the first touch.
- One command at a time in the register (event + 0x50): the pen's scan (BF04) waits until the idle command is answered or its 110 ms
  are over. The stale-frame path sends only when none waits; a download starts after `quiesce()` has dropped it.
- Still active afterwards: asked again after 6, 12, 24, 48 s, then once a minute. Quiet, a touch or the display off start it anew.
- `machdep.piano_touch_native`: `idle_asks` (BF01 sent), `idle_acks` (taken), `idle_errors` (either command not sent or not taken),
  `idle_quiet` (1: the controller announces no stream now). `piano-touch-mode` other than 2 sends nothing.

**What a frame costs** (2027-01-01, W-490; `TouchPace.h` `wireSleepUs`, `PianoTouch.cpp` `seWaiting`; host-tested, not run). Measured
on tablet 1: 2.8 ms of CPU a frame at 19.2 MHz with a read of 2452 µs (5447 bytes, 2269 µs on the wire); on a user's at 9.6 MHz 4.5 ms.
On the host, with the kext's flags, the buffer's fill, the copy and the evaluation of a frame are 0.03 ms on a P core and under 0.1 ms
on an E core, so what is left is the wait (inferred). "300 polls of 1 µs, then 1 ms sleeps" was meant to sleep, but a poll is three
register reads besides its 1 µs: 300 of them outlast the whole transfer at 19.2 MHz (inferred from the two rates; `wait_polls` tells).

- Now one sleep, to the microsecond and without timer coalescing, until 130 µs before the last bit (the longest exit latency of
  `ret`, docs/power.md §2.1), then the polls as before. A transfer of less than 260 µs is only polled. Limits and errors are unchanged.
- `machdep.piano_touch_native`, sums since the start (two readings, divided by the difference of `cost_frames`): `cost_read_us` (a
  read's duration), the thread's own CPU time `cpu_wait_us` (the wait for the engine), `cpu_copy_us` (the rest of the read),
  `cpu_decode_us` (checksum, matrix, contacts, reports); `wait_sleeps`, `wait_polls`, and `wait_late` (the transfer was already done at
  the first poll after the sleep: the wake came too late, the read may have been longer for it).

**SE2's clocks before each transfer.** Every GENI register access needs the QUP1 SE2 clock branches; an access with one off stalls
the bus, which can hang a CPU until the watchdog resets the tablet (two desktop sessions with touch reset, cause unknown). Before
each transfer the five branches are read in GCC (always safe); one found off: PianoTouch's votes in 0x52008 again (bits only set,
under PianoA830's lock word) and the transfer skipped (`geni: a QUP1/SE2 clock branch is off (CBCR ...; vote ... -> ...; N
times): voted again, the transfer skipped`). Audit of the touch paths for the resets: nothing masks interrupts; the waits are bounded
(the GENI polls: one sleep for the time on the wire, 300 spinning polls, then 1 ms sleeps, ~110 ms at most a frame; the engine-idle wait 2 ms; the lock word 50 ms, at
bring-up only; the SMMU's TLB sync 100 ms, at step 2 only; `setPowerState(off)` 600 ms of 1 ms sleeps); no other driver clears the
0x52008 bits (PianoA830 votes in 0x52000, PianoWifi only sets bits under the lock); the latency hold is not in the 0059 images. The
decoder's and the tracker's scratch (~4.5 KiB) moved from the 16 KiB kernel stack into their structures.

**The CPU latency hold** (`piano-touch-cpu-hold`, default 2000 µs; `TouchPace.h` `BurstHold`). Ubuntu held a 2000 µs CPU latency
limit around each GPI SPI transfer (reads 43-51 % slow without it). Here the hold covers the read burst: taken when the panel turns
busy, released 1.5 s after it was last busy (so the idle frames never hold it), and always at a mute, a suspend or the loop's end.
`piano_cpuidle_latency_hold` is k27 0061's: compiled in only for a kernel that exports it (§7); with `piano-cpuidle` below 3 its
2000 µs keeps nothing out (cl5 leaves in 1983 µs), with 3 it keeps the CPU subsystem state (4400 µs) out during touches.

### 14. Level 2 before the native screen: the pointer gestures (2026-11-11 to 2026-12-24, deleted)

From 2026-11-11 to 2026-11-23, level 2 published a HID pointer (`PianoTouchHID`, `TouchHid.h`), and `TouchGesture.h` turned
touches into what a pointer can say: tap = click, hold = right click, drag, two-finger wheel scroll, two-finger tap = right
click, and pinch as Command + wheel. From 2026-11-23 the native touch screen (§18) took every finger instead, and the
pointer stayed only as a fallback and A/B mode (`piano-touch-native=0|2`). It was deleted on 2026-12-24 with the multitouch
trackpad (§17.7): the owner sees no pointer where a touch screen should show none. The text of §14.1 and the old §14.3-14.5 is in
the history before that change (`ee980b6e0`). The contact tracking below is unchanged and feeds the native screen.

#### 14.2 Contacts

- **Peaks** (`TouchMatrix.h`): every local maximum down to 60 % of the threshold (120); one at the threshold (200) may start a
  contact, a weaker one only continues one (the hysteresis). Two peaks two nodes apart with no dip between them (the node between
  at 80 % of the weaker or more) are one contact; three nodes apart (fingertips side by side) stay two.
- **Size**: each peak's blob, the 8-connected nodes at half the threshold, gives its area (nodes), its peak count and its bounding
  box. A fingertip in the synthetic frames is 6-8 nodes, a palm 90 or more; the real values come with §15's lines.
- **Position** (`contactNodes`, `axisPosition`; W-551): the centroid of all the contact's nodes, weighted by max(delta - 25, 0) as
  piano-thp's domainContact does, with this unit's electrode positions when there is a calibration. The nodes are taken from the
  peak outward; one that rises by more than a quarter, or that another peak is as near to, is another finger's. A node comes and
  goes with no weight, so the position has no steps. At the glass's edge only the nodes up to the edge's mirror image about the
  position count, at least two. §14.3 has the numbers, and what the 3 x 3 window of v1.3.7 did.
- **Tracking** (`TouchTrack.h`): up to 8 contacts, IDs 1..255; each frame the pairs of a contact and a point within 400 px of where
  the contact was heading (107 px for a point below the threshold, §14.5; its last motion carried on: two fingers passing each other keep
  their IDs), nearest first. A new contact
  counts after 2 frames (or at once from a peak of 400); it ends after 3 frames without a point, or at the first one once it was
  last seen 40 ms ago (slow frames). A shorter dropout keeps it, its ID and its place. Its position trails the finger's
  by 2 px on each axis (a resting finger sends nothing), and a still finger is held (§14.3).
- **Palms**: a blob of 48 nodes or more, or with 3 peaks or more, never starts a contact, and marks a palm zone (its box and 2
  nodes around) for 500 ms; a contact whose point turns into a palm, or that starts in a zone, is a palm until it lifts. So a palm
  that lands (small, then large) or lifts (large, then a fingertip-sized remnant) never clicks.

#### 14.3 A resting finger that presses harder (W-551)

Two users of v1.3.7 held a window by its title bar: it shook, more so the harder they pressed. One contact of 8.7 s in their log went
from peak 402 to 745 and from 9 to 21 nodes, with no cancel, no palm and no error.

**Cause.** Up to v1.3.7 the centroid took the 3 x 3 nodes around the peak, and one more on the stronger side when the node past it was
at most half of that side. That is a light finger. A finger that presses gets wider, the condition ends, the window snaps back to
3 x 3, and the contact jumps toward its peak's node. piano-thp has no such window: it takes the finger's whole domain.

`tests/touch_press_host.cpp` puts a model finger with the log's two ends at 40 places between the nodes, through the whole decoder
(mm; the worst place, in brackets the mean). No raw frame of a real finger has been recorded, so the finger is a model:

| Press | Noise (sd) | v1.3.7 moves | longest step | now moves | longest step |
|---|---|---|---|---|---|
| the log's ends, round | 0 | 1.73 (0.93) | 1.19 | 0.17 (0.09) | 0.10 |
| the same | 4 | 3.04 (1.48) | 3.04 | 0.33 (0.22) | 0.23 |
| oval, 1.5 to 1 | 4 | 3.43 (1.18) | 3.39 | 0.31 (0.22) | 0.23 |
| flat-topped | 4 | 5.19 (4.20) | 4.96 | 0.27 (0.19) | 0.17 |
| a light touch to the log's end | 4 | 2.98 (1.55) | 2.93 | 0.47 (0.32) | 0.31 |
| a thumb, 21 to 40 nodes | 4 | 3.74 (1.85) | 3.35 | 0.21 (0.16) | 0.17 |
| the log's ends, 6 mm from the glass's edge | 0 | 1.26 (0.41) | 1.18 | 0.15 (0.06) | 0.07 |

One pixel is 0.074 mm, a node 3.95 mm. macOS forgives about 3 points (0.44 mm at 2x) before a drag begins, and nothing after that.
A frame takes about 13 us to decode instead of 7 on a Mac. The other cost: a second finger that lands within about 12 mm of a resting one can pull it by up to 2.4 mm for the frames in which it is
too weak to be a finger of its own (0.8 mm before); from 14 mm on 0.6 mm (0.8 before).

**The still finger** (`TouchTrack.h` `steady`). What is left is noise, and the fingertip itself: one that flattens rolls toward the palm,
and its centre goes with it. Nothing in a frame tells that from a movement except the pressure. So a contact that stayed within 3 px
for 250 ms is held until the finger has moved 4 px (0.30 mm), or up to 20 px more (1.5 mm) by the share its load (the sum of its nodes'
weights) changed: a press that triples the load gets 1.0 mm. When it lets go, the touch moves at once by what is past that; the rest is
made up over twice its distance, so nothing jumps. Both paths take the same position: the touch screen, and the virtual trackpad,
which used the unfiltered one before.

A finger that has not rested is never held: at 2 to 500 mm/s every one of 240 frames is the same with and without the hold. After a
rest a movement shows later than without the hold: in frame 1 instead of 1 at 200 mm/s, 2 instead of 1 at 50, 7 instead of 3 at 10, 31
instead of 13 at 2 mm/s (the 0.30 mm). The pen has its own path and no hold.

Others: piano-thp holds every new contact until it leaves a radius, a wide one at first and half of it once the contact is a few frames old; libinput has a hysteresis of the
device's fuzz, or about a quarter of a millimetre, and leaves it off until a touchpad wobbles.

**A finger that only holds its place** (W-598; a user of v1.3.9 saw the window tremble). Recorded fingers, W-551's tablet row, replayed
through the tracker on a Mac: the decoded position goes 1 to 2 px either way, and one frame past the hold's reach ends the hold. From
there the 2 px filter passed on every 3 px change whole, so 0.2 to 0.3 mm to and fro. Now the position moves only by what is past the
2 px, on each axis, which is how piano-thp's jitter and axis locks follow a finger (`nvt_finger_filter.cpp` `moveTowardByExcess`, and the
4 px of the hold). `tests/RestingFinger.h` is one of those fingers:

| | v1.3.8 | now |
|---|---|---|
| held for 2.7 s: steps given to macOS | 23 | 36 |
| of them back against the one before | 10 | 0 |
| of 3 px or more where the finger did not move as far | 18 | 0 |
| longest step | 0.31 mm | 0.22 mm |
| it sets off: the touch is at 0.25 mm after the finger, at 5 / 10 / 20 mm/s | 77 / 41 / 22 ms | 77 / 42 / 25 ms |
| at 50 / 100 / 200 mm/s | 12 / 6 / 7 ms | 12 / 7 / 7 ms |
| behind a finger that moves, at any speed | 0 to 0.08 mm | 0.18 mm |

The last row is the cost: 1.8 ms at 100 mm/s. piano-thp's own first lock, 24 px on landing and 12 px after 18 frames, is not taken: 0.9 mm
of a slow movement would not show.

**On the tablet**: `tooling/native/piano-touch-press` records a contact while a person presses (`machdep.piano_touch_trace`: the last 32
frames of the first finger with the 9 x 9 nodes around its peak; only root may read it) and says in mm how far it moved, and how far
v1.3.7 would have moved it on the same frames. The injector gives positions, so it shows the hold and not the centroid.

#### 14.4 The touch beside the finger for a while (W-646)

A user of v1.3.11: on some days a tap on A or S gives Caps Lock, the pointer trembles while a finger slides in trackpad mode, and jumps as
it lets go; later it is right again. Their report has no positions and no signal, so the cause below is shown by computation, and the
counters at the end say whether it was theirs.

**Cause**, two steps of `TouchMatrix.h`, each without a counterpart in piano-thp:

1. The reference follows drift by 1/8 a frame only while every node is within 100 of it. One node past that held it for good. A patch of the
   glass that warms or cools while the controller idles (a frame every 1.5 s), or a reference learned under a resting hand, stayed
   until the glass came back within 100 by itself, or until the next start. piano-thp (`updateReference`) takes a whole frame as the reference after 8 frames in a row without a finger.
2. Since v1.3.8 (§14.3) a contact's nodes ran from the peak over every neighbour above 25, however far. A flat rise of 30 to 99 beside the
   finger belonged to the contact as a whole. piano-thp's contact is the nodes from 100 on, with at most one ring above 25
   (`coordinateFringeGroups`).

**Now** the nodes below 100 lead no further (one ring), and `renewReference` takes the ninth frame without a finger as the reference. A
contact here goes on below the threshold, where piano-thp drops it, so up to 30 nodes that could be a faint finger have 120 frames. The
controller announces 120 frames a second after a touch until the host asks for its idle mode, which it does on a clear glass only.

`tests/touch_baseline_host.cpp`, model finger and model patches (mm from the finger, the worst; no whole frame of a real finger has been
recorded):

| The glass | before | one frame's jump | now | one frame's jump |
|---|---|---|---|---|
| first touch after a pause, a patch of +50, 39 mm wide, to its left | 7.4 left | 0.5 | 0.8 | 0.1 |
| the same, +95, 63 mm wide | 26.1 left | 0.3 | 2.4 | 0.1 |
| a patch of +130, 20 frames without a finger before each touch | 13.4 | 11.4 | 0.2 | 0.2 |
| a patch of +70 and one node of 110 anywhere else, the same | 21.6 left | 0.6 | 0.2 | 0.2 |
| the reference learned under a hand over half the rows | 82.6 | 148 | 0.2 | 0.2 |
| a finger that fades beside a patch of +60 | 7.8 | | 1.7 | |

An offset of the whole glass, of lines, a slope and noise moved nothing before either: the line medians take them. The numbers of §14.3 are
the same. Not covered: something on the glass that reads as strong as a finger, and the first touch beside a patch of 130 or more, which
is up to 6 mm off until the glass has been free for 9 frames. Dark and lit again (the power key) learns the reference anew when something has
blocked the glass for 120 frames.

The host commands are not the gap. After every touch the baseline command and the idle mode are sent as the stock daemon does (§13). The
stock kernel module also has a charger state (not sent here, §10 item 6; that report was on battery) and passes its user space
`THP_BASE_TRACK_EN` and the temperature; that library is not among the references.

For a report, in `machdep.piano_touch_state`: `off=HIGH/LOW` how far the glass is from its reference now, `renewed= renewed_for=
renewed_frames_ago=` references taken anew, `signal=A/B/C` frames by the strongest contact's peak (below 300, below 600, more), `raised=` those
of them with the glass raised past the contact's ring. `raised` well above 0 is step 2, `renewed` with `renewed_for` above 100 is step 1.

#### 14.5 No touch at all: the glass off its reference for minutes (W-656)

Tablet 1 (BOE, v1.3.12-rc8, 2027-01-03). Measured, out of the driver's log, `piano_touch_state` and `piano_touch_trace`:

| Time | What |
|---|---|
| 00:14:19 to 00:14:21 | a hand on the glass (313 nodes), then the panel sleeps |
| 00:14:26.3 | the panel is on again, the controller's firmware loaded and calibrated; our reference stays the one from before |
| 00:14:29.9 | contacts 34 and 35 begin in one frame, in one place of up to 17 nodes, as palms. They end 269.9 s later, at the next panel sleep |
| 00:14:35.8 | the keyboard cover says it is off: 6 s after the two began |
| 00:14:42.5 | contact 40, a finger, turns palm: every touch is cancelled, "nothing until every contact is up". No report goes out after that |
| until 00:14:58 | 25 more contacts (41 to 65), none of them sent; leaps of 500 to 924 px in one frame |
| until 00:18:59 | the glass 228 to 277 above its reference after the line medians, 147 to 196 below it before them; `renewed=0`. On and off the cover, with the charger and without |
| 00:25:12 | after a sleep, 32 new reference frames: `off=9/-17`, touch works |

So not one contact that lived for ever but three palms, and the cover did not change the picture either way. What the trace shows of it is no
hand: neighbouring nodes differ by 50 to 250 at random, and nothing of it moves (`tests/StoodOffGlass.h`).

**Why the reference stayed** (§14.4): places at 200 or more count as a finger unless the reference holds a touch that is gone, and that asked
for a node 200 below it. The deepest was 196.

**Why the picture changed is open.** The pattern fits another calibration or another scan frequency of the controller. A frame without a
contact came between the firmware and the two palms (else the reference had been learned anew after 120 frames), so the calibration at the wake
alone does not explain it. `freq=NOW/REFERENCE` in the state line tells whether the scan frequency is another one than the reference's.

What the references do:

| | piano-thp | stock (`nt36532_touch.ko`, Android's log) | here |
|---|---|---|---|
| a touch begins / ends at | 300 / 220 | `THP_FIRST_THD`, `THP_UP_THD`; values not known | 200 / 120 |
| reference after a controller start | always new: the first idle frame, else the median of 72 | always new, from the first frame (`TDDI fail detection reset base update`) | kept; new after 120 frames with something on the glass |
| reference later | the ninth frame in a row with no node above 220 | `THP_BASE_TRACK_EN`, `THP_BASE_REFRESH_EN`; how is not known | the ninth, or after a second |
| a contact's next point | the nearest, without a limit, from 220 on | not known | at most 400 px from where it was heading |
| a palm | a peak of 500, or 44 nodes and more; no finger at all while it is there and 50 frames after | not known | 48 nodes or 3 peaks; no finger until every contact is up |
| the keyboard cover | nothing | no command; its panel notifier only has a name for the keyboard | the panel dark while the cover is closed |

Keeping the reference over a start was left as it is: it would not have helped here (see above), and a start gives about 12 frames (§13), so a
finger that lands right after the wake would be learned, or its first tap lost.

**Now**

1. `renewReference`: an offset ends after a second, too. Every one of 120 frames must have a strongest place below 300 (piano-thp begins no touch below that),
   a node 100 or more below the reference with an eighth of the glass near it (a finger raises nodes, it lowers none), and no node that changed by more than 50 (a
   resting glass: 21 at most, recorded). A light finger has no low nodes, a firmer one is above 300: neither is ever taken, however long it rests. A light
   one that draws changes its nodes. Only a light finger that rests on a glass that is already off ends after a second; it is a new touch as it moves or presses.
2. The tracker: a point below the threshold continues a contact only within 107 px (two electrodes) of where it was heading, and a missed
   frame no longer widens the 400 px. The recorded end of contact 65, a step of 592 px onto a place 121 high, now is its end.
3. A palm below 300 no longer keeps other fingers away, in both modes. A hand that is there still does.

Not covered: an offset of 300 and more without a node 200 below. Dark and lit again (the power key) learns the reference anew then.

`tests/touch_baseline_host.cpp` has the recorded glass. Before: not over after 4000 frames, 0 of 4 taps are touches. Now: over after 120, 4 of 4. Fingers of 250, 600
and 1100 that rest for a minute stay.

For a report, in `machdep.piano_touch_state`: this fault is `off=` above 200 (or below -100) in two readings with nobody at the glass, with `live=N/P` (contacts
now / the palms among them) not `0/0` or `blocked=1`; the first number of `signal=` and `frames=` grow together. "It jumps by itself" (W-646) can be the same glass:
then `longest_step_px` is above 400 as well. `contacts=` counts all there ever were.

### 15. Attended test list (2026-11-11, the pointer gestures; historical)

The steps below checked the pointer gestures of §14, which are deleted. For the native screen, the RAM checks are the
touch-native runs (§18.6-18.7) and the rows of §17.5.


#### 15.1 Results of 2026-11-11

- **attend1** (`piano-touch=2`, `piano-touch-flip` auto: BOE, no flip): the display read off at boot (NativeGopDisplay's
  `piano-display-power` before WindowServer), touch muted at ~2 reads a second, and the controller went to its watchdog state
  (0xfd) while muted; at the display's return the probe said "kept its state" (the firmware info survives 0xfd), two downloads for
  the watchdog, then edges at 24-79 a second and touch worked: contacts, taps, drags, two-finger scrolling (12238 frames, 1 bad
  checksum). **The Y axis was reversed** (as on Ubuntu, which needed a per-device invert_y).
- **attend2** (the same with `piano-touch-flip=2`): muted at boot without 0xfd, then at rest without a single edge counted (the
  latch dropped after each idle sleep), at the first touch (183 s) 0xfd at once, three downloads each into 0xfd at once (the 12 ms
  edge-less reads inside the cycle), `FAILED at step 7`.
- Two desktop sessions with touch enabled reset the tablet (no panic in the log; the RAM images' Gunyah watchdog bites after
  32 s of a hang); cause unknown, a run without touch is the comparison. §13 has the touch paths' audit and the clock guard.

Fixed 2026-11-12 (§13, §7): the frame pace, the watchdog's back-off, the probe's frame read, SE2's clock guard, this unit's Y.

#### 15.2 The next run: 20 minutes at rest, unattended (the watchdog loop gone)

One unattended boot of the desk image ([../attended-desktop.md](../attended-desktop.md) §3: the desktop profile, its seed, no
`-v`) with this change, nobody touching, reset after 1500 s (the login window from T ~110-150 s, then more than 20 minutes at rest,
the display going to sleep by itself at ~650 s as in desk-diag). Built from this tree (the KC with the k27 0064 kernel; this unit's
Y and calibration from `~/.config/piano/env`, never committed); `out/` is never committed:

```sh
K=$(sed -n 's/^PIANO_K27_TREE=//p' ~/.config/piano/env)
K27_KERNEL=$K/out/k27/kernel-k27-0064-native.macho PIANO_GPU=2 PIANO_VMM_PRESENT=0 tooling/k27/build-native-image.sh
DESK_RTC_OFFSET=1794397906 DESK_RESET_AFTER=1500 DESK_EXTRA="piano-touch-trace=1" tooling/k27/build-desktop-images.sh desk
tooling/native/native-loop.sh out/ram-desk/boot-piano-macos-ram-A-bundled.img out/ram-desk-dump/boot-piano-macos-ram-A-bundled.img
python3 tooling/native/usb-console.py --capture 1540     # in parallel
```

Its arguments: desk's of [../attended-desktop.md](../attended-desktop.md) §3 with `piano-reset-after=1500` and `piano-touch-trace=1`
added (the first 40 frame headers: the scan mode of the start's frames, 4 while active, 2 once idling; no finger, so no position is
logged); 945 bytes. `build-desktop-images.sh` refuses a KC without the line `a frame read only when the controller announces it`.
Checked in an agent worktree (2026-11-12, on 49b69bd with this change): KC `b8c3d658927d09e3` (the k27 0064 kernel, 25 native
kexts, the native kext rule passed, `PianoTouchHID` 0 problem slots), main's Turnip stage as the seed; `ram-desk`
`c25b01f028fdfaa3`, its dump image `cbd51b750e9eca64`, `verify-ram-images.py` PASS for both.

What to count, in the capture and in the dump's `xnu-console.txt` (`grep -a 'PianoTouch:'`):

| Line | Pass | desk-diag (before) |
|---|---|---|
| `firmware: download N done` | only `download 1` | 25 downloads in its first 10 minutes |
| `watchdog frames in a row`, `frames: watchdog (state` | none | every 10-100 s |
| the last `frames: reads N: E on an edge, L on the line still high, B without either; ...; watchdog frames W, downloads for it D` | B = 0, W = 0, D = 0; E = N (L = 0) | B 5653 of 17936, W 11903, D 23 by 626 s |
| `start: scanning ...; stylus off taken, baseline command (1) taken, mode 2 taken` | once | (no stylus command, baseline 0) |
| `frames: the controller quiet (no edge for 400 ms) 1: N frames since the last start ...` | one line (N about 12), at most a few more | (none: the line is new) |
| `matrix: reference of N frames ... (formed once the controller went quiet ...)` or `of 32 frames` | once, within seconds of the start | |
| `frames at N s: R reads/s, E edges/s` at rest | R ≈ E ≈ 1 (the idling controller's one frame per ~1.5 s) | 10 reads/s, 0 edges/s |
| `idle: N wakeups in 60 s` at rest | ~1200-1400 (a look at the latch per 50 ms) | 21000-25700 |
| `display off: touch muted ...` (~650 s), then the stats lines | W stays 0 (desk-diag: 0xfd 39 s later) | `11 watchdog frames in a row` at 686 s |
| `no frame for N ms with a contact or a gesture on` | none (nobody touches) | |

Fails and what they mean: a download beyond the first with `the first read on an edge ...` in its `11 watchdog frames in a row`
line and B = 0: the announced-frame inference of §13 is wrong (the controller resets by itself: the next suspects are the
environment, the charger state command the stock driver sends, and the A/B `DESK_EXTRA="piano-touch-trace=1
piano-touch-baseline=0"`); B > 0: a read path still reads without an edge (a bug); no edges at all (`0 on an edge`): the latch.
Optional A/B partner (the same image with `DESK_EXTRA="piano-touch-trace=1 piano-touch-noedge=50"`): the old reads with the new
start sequence, which should loop again if §13 is right.

Then, attended (§15.3 and [../attended-desktop.md](../attended-desktop.md) §4): the corners and Y (`orientation: flip X 0, Y 1 (this
unit: Y reversed ...)`), the first touch after minutes at rest (the idling controller's wake: the pointer within ~0.1 s), taps that
click after a pause, 20 minutes of use with no `watchdog` line, no reset before `piano-reset-after`.

#### 15.3 The steps (the list of 2026-11-11, still to be done in full)

**At boot** (no finger yet): `gestures: tap = click, held 500 ms = right click, moved past 32 px = drag, two-finger tap = right
click, two-finger scroll 4 px a count (declared 45/inch, the content follows the fingers under natural scrolling), pinch
recognised, nothing sent`; `contacts: up to 8 followed; one counts after 2 frames, at once from a peak of 400, ...`; `latency: no
CPU latency hold (built for a kernel without piano_cpuidle_latency_hold)`; `power: joined the power tree: ...`; `HID device:
touch screen pointer (absolute X/Y, 3 buttons, wheel and AC Pan at 45 counts/inch), ... 89-byte descriptor`; `event service
IOHIDEventDriver published on the touch screen`; after step 7 the `frames: every frame on its gpio162 edge while busy ...` line of §15.2
and `matrix: reference of 32 frames ...`.

Then, in this order (each step: what to do, the lines that prove it, what to watch on the screen):

1. **First touch, hold** (login window, an empty area): rest one fingertip still for 2 s, lift. `contact 1 down at (x, y) px, peak
   P, area A nodes, frame F`: **write down P and A** (they decide `piano-touch-fast` and `-palm`); the pointer appears under the
   fingertip at once; `gesture: held 50x ms at (x, y) -> right click`; `contact 1 up ...`. The `frames at` line after it: reads/s
   while touching (~120 with edges, ~80 without) and edges/s (open question 8).
2. **Tap** the user icon (or the password field) once. `gesture: tap at (x, y) -> click (T ms)`, T well under 500; the target
   reacts. The pointer within ~10 px of the fingertip. Log in (the cover's keyboard or the Mac's over USB).
3. **Double tap** a folder on the desktop or in a Finder window: two `gesture: tap` lines with the **same** (x, y); the folder
   opens.
4. **Hold** on the desktop 1 s: `gesture: held ... -> right click`; the desktop's context menu opens and stays after the lift; tap
   an empty area to close it (a `gesture: tap` line).
5. **Drag** a Finder window by its title bar about 5 cm, then a desktop icon: `gesture: drag at (x, y), left button down (T ms after
   the touch)` with T well under 500, then `gesture: drag ends at (x, y) after T ms, D px from its start`; the window follows the
   finger without lag or shimmer. Select text in a TextEdit document by dragging across it.
6. **Two-finger tap** on the desktop: `gesture: two-finger tap at (x, y) -> right click (T ms)`; the context menu between the fingers.
7. **Two-finger scroll** in a long Finder list or a TextEdit document: fingers up 5 cm slowly, then down, then left and right in a
   wide document. `gesture: two-finger scroll at (x, y), vertical` ... `gesture: scroll ends after T ms: wheel +N, AC Pan 0 counts`
   (5 cm is ~680 px: N about 170); the content moves **with** the fingers (up = up) if natural scrolling is on (System Settings,
   Mouse or Trackpad). Note whether it scrolls about as far as the fingers travel: if not, the next image takes
   `piano-touch-scroll-res=` lower (further) or higher (less far).
8. **Pinch** apart and together on the desktop: `gesture: pinch at (x, y): recognised, nothing sent`, `gesture: pinch ends ...
   (not sent)`; nothing scrolls or zooms.
9. **Three fingers** on the panel, moved: `gesture: three or more fingers: nothing until every finger is up`; nothing moves.
10. **Palm**: rest the heel of the hand on the lower half for 2 s, lift; then rest it again and tap a desktop icon with a finger of
    the other hand. Lines: no `gesture: tap` for the palm (`contact N is a palm ...` or `contact N down ... (a palm's)`, or no
    contact at all), one `gesture: tap` for the finger; nothing clicks under the palm.
11. **Corners**: tap each corner as far as it goes: the tap lines' (x, y) within ~10 px of (0, 0), (3199, 0), (0, 2135),
    (3199, 2135) (the desktop at rotation 0 is the panel).
12. **At rest** 2 minutes without touching: `frames at 60 s: ~20 reads/s`, `idle: N wakeups in 60 s` (~1800 blind, ~3600 polled on
    edges), and a `gestures at N s: ...` line with the counts of steps 1-10.

Rotation is not in these images (`piano-touch-rotate=1` needs the rotation agent, [sensors.md](sensors.md) §5a); its mapping into
the gestures is host-tested (§14.5) and checked with that agent's own test.

Fallbacks for the next image: no pointer movement although `contact` lines come → `piano-touch-gestures=0` (the plain tip) tells
whether the descriptor or the gestures are at fault; every tap a palm → `piano-touch-palm=` above the `area` of step 1; taps
read as drags → `piano-touch-slop=96` (64 since 2026-11-12, with an 80 ms drag delay); holds too eager → `piano-touch-hold=700`.

**With `piano-touch-idle=20 piano-touch-irq=1` added** (the lowest latency at rest): steps 1-2 again; the `contact 1 down` line comes at most ~20 ms after the touch (one idle period of
20 ms); `frames: gpio162 interrupt on the TLMM summary ...` or `... NOT used (why)`; `frames at 60 s: ~50 reads/s` at rest.

**Suspend** (`K27_KERNEL=<the 0062 kernel>`, the suspend test's arguments `piano-power=1 piano-power-period=10 piano-input=1 piano-sleep=1 piano-sleep-state=1 piano-sleep-test=150 piano-sleep-test-count=3 piano-sleep-max=30` added: a sleep 150 s after the boot completed and 150 s after each wake, three times, each woken after
30 s; log in before the first with the Mac's keyboard over USB, keep the cable in): at start `latency: while the panel is busy no
CPU idle state slower than 2000 us to leave (piano_cpuidle_latency_hold)`; at each suspend `power:
system off (suspend N): frames stopped, contacts released, CPU latency hold released, gpio162 interrupt masked` and `power:
system off taken, frames stopped after M ms` (M under 600); at each wake `power: the controller kept its state | lost its state:
firmware info ...`, (if lost) `firmware: download N done ...`, `power: system on: touch back after T ms`, then `matrix: reference
of 32 frames ...` again. After each wake: a tap and a two-finger scroll work as in A (steps 2 and 7). A touch while the
tablet is suspended wakes nothing (touch is no wake source).

**The display off** (optional, `piano-backlight=2` added, after backlight.md's own first run: it needs `piano-backlight=2`, with which NativeGopDisplay publishes
`piano-display-power`): at start `display: following NativeGopDisplay's piano-display-power (on now)`. Let the display sleep
(System Settings, Lock Screen: turn the display off on power adapter when inactive, for 1 minute): `display off: touch muted
(nothing reported), the latch looked at once per 200 ms ...`; touch and tap the dark panel: no `gesture:` lines, the display stays off; wake it
with a key: `display: the controller kept its state ...`, `display on: touch back after T ms`; a tap works at once.

### 16. Power states: suspend and the display off (2026-11-11, host-tested, not run)

The touch part of the driver contract (`package/include/PianoPowerContract.h`, `../power.md` §4), in `TouchPower.h` and
`PianoTouch::setPowerState` / `powerStep`:

- **Joined** at start (`pianopower::join`; `piano-touch-pm=0` leaves it out): IOPMrootDomain sends `setPowerState(off)` before a
  system sleep (k27 0062, `piano-sleep=1`), a restart or a shutdown, and `on` after a wake.
- **Off**: recorded and the frame thread kicked (an idle wait ends at once); the thread ends every contact and cancels every live touch,
  releases the CPU latency hold, masks gpio162 at the pin (INTR_CFG enable off; touch is no wake source, as in Ubuntu, and its PDC
  bit stays clear) and parks; `setPowerState` waits for that at most 600 ms and acknowledges (`kIOPMAckImplied`, within the
  contract's 1 s). The facts give the NT36532E no sleep command of its own (the host commands known are 0x19 and 0x01), so off is
  "stop reading frames": no SPI traffic, no DMA, nothing of the driver runs; Ubuntu stopped the touch transfers before the SPI bus
  suspended (`../ubuntu-history/kernel.md`, K:e98efd360100). PianoTouch holds no RPMh or bandwidth vote and no GDSC. Its GCC branch
  votes for QUP1 SE2 (0x52008 bits 18-21 and 24) go off once the thread has parked and come back before its first access
  (2027-01-01, `tests/bus_clocks_host.cpp`; not run). The wrapper's bits 18-21 serve the USB-C switch too: each bit has one count,
  kept under PianoA830's lock word (`package/include/PianoGccBranches.h`), and goes off with its last user.
- **On**: returns at once; the thread restarts asynchronously (Ubuntu: touch restarting asynchronously made the screen wake ~0.3 s
  faster). It probes the controller by reads only (`Nt36532.h` `probeState`: the firmware info valid with the version and counts
  `start()` saw, the reset state in 0xa0..0xaf; a probe whose read fails sets the GENI engine up again once, clocks and loopback
  included). The 2026-11-28 path keeps a compatible reference, restores the GPIO162 configuration, and waits for clear glass.
  If firmware state was lost, the worker tries up to two downloads per recovery pass, with a ten-second retry after a failed pass.
  A system resume into a dark display defers the probe until the display comes on.
- **The display off** (`piano-touch-display`, default 1): NativeGopDisplay's `piano-display-power` (published with
  `piano-backlight=2`; without it the display counts as on), read every 250 ms. Off: every contact ended and every live touch cancelled, nothing
  reported, the latch looked at once per 200 ms and an announced frame read (§13; decoded only so that the reference keeps following the drift), never busy (no
  latency hold), read errors and watchdog frames only counted (a TDDI stops scanning with its panel: Ubuntu started the THP stream
  after panel enable and stopped it at disable, `../ubuntu-history/device.md` §2.10). A panel sleep handshake parks SPI completely
  until release. The display's return uses the wake probe and clear-glass gate.
- The probe (both returns) reads the firmware info and the reset state only, no frame (§13: a frame is read when the controller
  announces it; 2026-11-11 to 12 it read one frame too). Both survive the watchdog state (attend1's "kept its state" followed by 0xfd
  frames): a controller in it announces its blocks all the time, and the frame loop downloads after eleven of them (§13).
- Lines: `power: joined the power tree: ...`, `power: system off (suspend N): ...`, `power: system off taken, frames stopped after
  M ms` (or `NOT taken yet`), `recovery: controller kept|lost its state`, `panel sleep: touch SPI parked`,
  `power: system on: touch back after T ms` or `display on: touch back after T ms`. If firmware recovery is pending, the wake
  log records `controller unavailable, retry scheduled`.
- Host tests: the state machine (mute, suspend from either, resume into a dark display, an unknown display as on,
  `piano-touch-display=0`), the restart plan (kept, two downloads per pass, retry), the probe on the chip model (kept after the
  start, a lost SRAM detected, the download bringing it back, another image's version refused). Live touches are cancelled
  at a system sleep, a display off and a closed cover's panel park (`touch_native_host` testPowerCancels: `powerEndsTouches`,
  the one predicate powerStep runs lost() for), and at a mute with a drag on (`touch_host` testPower).
- Risks: the power tree's `off` also comes at a restart (harmless: the frames stop); a controller that loses its firmware with the
  panel is re-downloaded at each display return (~1 s without touch); NativeGopDisplay publishes the display's state only with
  `piano-backlight=2` (a one-line change in its owner's package would publish it always).

### 17. The native touch screen carries every finger (final design, 2026-12-24; host-tested, RAM run pending)

At `piano-touch=2` (the default level), PianoTouch publishes one HID device to macOS: `PianoTouchScreen`, a Digitizer / Touch Screen
with ten finger slots (§18.1). Every finger the tracker follows is a touch of it, from its first frame until it lifts. The count of
fingers does not matter. Nothing else is published for the panel: no pointer, no trackpad, no switch. macOS's own direct-touch path
(WindowServer and BackBoard, §18) turns those touches into what an app gets.

#### 17.1 What a touch does (`TouchNative.h`, `PianoTouch::touches`)
- A finger down: a free slot. Contact Identifier = slot + 1. Tip, In Range and Touch Valid are set at its panel position (the
  panel's axes by default, §18.7).
- A second, third or tenth finger: its own slot, in the same report. The touches already down are not cancelled and stay in their
  slots.
- A lift: that slot is sent once with no tip. A slot is reused only after its lift has gone out.
- An eleventh contact: the tracker follows at most ten (`TouchTrack.h` `kMaxTracks` = `kScreenSlots` = 10). It is counted and never
  sent.
- A palm (`TouchTrack.h`), lost frames, a system sleep, a display off and a closed cover's panel park (`powerEndsTouches`, §16):
  every live touch is cancelled (tip with Untouch, then released). After a palm, nothing more is sent until every contact is up, palms below
  300 not counted (§14.5).
- A frame that arrives while touch is not accepted (the system off, the display off, the panel parked) opens nothing
  (`nativeFrame`). An injected script's end lifts whatever it left down (`nativeSourceEnd`). The stale-interrupt re-doze is never
  sent under a touch.
- Every touch that went down ends exactly once, lifting or cancelled (W-181).
- Reports go out only while a finger is down, one per frame, plus the lift. Nothing is sent at rest.
- User activity (`IOHIDSystemActivityTickle`: `HIDIdleTime`, the display-sleep timer; W-186, 2026-12-24) is a finger that lands,
  lifts, or has gone 64 px (4.7 mm, `kActivityMovePx`) on either axis since it last counted, at most once per 100 ms. A finger that
  rests counts once, when it lands, so the display sleeps by its timer under it. A cancel or a release of the driver's own never
  counts. Until then every frame did, and a finger on the glass kept the power button from putting the tablet to sleep.

#### 17.2 What macOS makes of it (touch-native2 and touch-native3, 2026-11-23, measured)
The 2026-11-23 runs published this same router and device. The descriptor then had eight slots and no multitouch device
(touch-native3: `mt=0 published=0`). A probe app counted AppKit events and NSScrollView clip-view moves. Measured:

| Done on the panel | What the app got |
| --- | --- |
| tap | a click (down 1, up 1) |
| long press | a right click |
| one-finger pan, plain view | a left-mouse drag |
| two-finger pan, plain view | a left-mouse drag (touch-native2: a drag or nothing; no scrolling) |
| one- or two-finger pan, scroll view | the view scrolls (NSScrollView's touch scrolling; scrolled 148 and 84) |
| pinch | magnify events (36, +2.203) |
| rotate | rotate events (34, -94.3 degrees) |
| two-finger double tap | smart magnify (1) |
| two-finger single tap | nothing |
| any of them | no scrollWheel event, no momentum |
| one or two fingers sideways, for "back" | nothing, unless the application has a recognizer of its own (WebKit: one finger). Since W-524 PianoTouchKeyboard sends a trackpad's swipe for two fingers ([on-screen-keyboard.md](../on-screen-keyboard.md)) |
| direct touches in a view that takes them | a recognizer began and moved; a palm cancels |

That is AppKit's direct-touch design, not a gap of the driver. It is inferred from those rows, not read from AppKit. A touch screen
scrolls the view under it by touch scrolling, not by wheel events. A secondary click is the long press. These are the gestures that
were "missing" before the trackpad detour of §17.7.

#### 17.3 The log and the status
Lines: `native: touch screen published: ... every finger is a touch of it; axes ...; displayUUID ...`, `native: event service
IOHIDEventDriver published on the touch screen: DisplayIntegrated 1, Built-In 1, collection dispatch 1, ...`, `native: contact N down
as touch S`, `native: touch S (contact N) up`, `native: touch S (contact N) cancelled`, `native: contact N turned palm: ...`. A
`touches at N s: ...` line comes with the periodic stats.

`sysctl machdep.piano_touch_native` reads `published=1 driver=IOHIDEventDriver slots=10 axes=panel displayintegrated=1 builtin=1
collection=1 primary=0xd/0x4`. Then come the counters `reports errors downs ups cancels palms full maxfingers rotation open
unbalanced`, the UUID fields (`uuid uuidsrc uuidservice republishes dropped deferred`), the injection fields and the GPIO162 fields.
Root's words are `axes=panel|desktop` and `uuid=U` (§18.3).
- `downs`, `ups` and `cancels` count touches, not reports or events: two fingers cancelled together are `cancels` +2. Before
  2026-12-24 (W-181) a cancel counted once per event, so two fingers cancelled by one display-off read as `cancels` +1 with one
  touch apparently open. The HID stream was balanced; the counter was wrong.
- `open` is the number of touches down now. Always `downs = ups + cancels + open`, and `open` is 0 at rest.
- `unbalanced` counts frames or cancels after which that did not hold. It must stay 0; each of the first five also logs
  `native: INVARIANT broken after a ...`.
- `palms` counts palm events.
- Two fingers used normally leave `cancels` at 0 and `maxfingers` at 2 or more.

**For a problem report** (W-646): `sysctl machdep.piano_touch_state` (every user may read it) gives `panel=BOE|CSOT mode=touch|trackpad by="..."
mode_s=` (who set the mode, how long ago) `switches= locked=`, the contacts (`contacts palms no_slot most_fingers cancels longest_step_px`) and the
controller's frames (`frames bad inconsistent watchdog read_errors gaps stale`) and whether the glass rests at its reference (§14.4, §14.5). Piano Monitor takes it, the lines `PianoTouch: mode: ...`, and the
line of each contact that lifts: `contact N up after T ms (F frames, peak up to P, area up to A nodes), D px from where it came down, S px at
most in one frame` (13.5 px are a millimetre). Positions are in none of them: on the on-screen keyboard they would be what was typed.

#### 17.4 Injection for tests (`TouchInject.h`)
The sysctl is always there at `piano-touch=2` (until 2026-12-31 only with `piano-touch-inject=1`); only root can write it. Root writes a keyframe script to `machdep.piano_touch_inject`: segments `MS:x,y[,area];x,y ...` in panel pixels. The area is in sensor
nodes; 48 or more is a palm. A segment with as many contacts as the one before moves them in a straight line over MS, and `MS:` alone
means no contact. The word `report` instead of a script plays nothing: PianoThermal and PianoDpu get the notice that goes with every HID
report (the input boost, the end of the still picture's 30 Hz), for tests that post their own events. The frame thread plays it as decoded panel frames (one every `piano-touch-inject-ms`) through the tracker and the
native screen. It is refused while touch is muted, a finger is on the panel or a touch is going on. Reading the sysctl gives the
touch screen's status; `last="played N: ... touches down D, up U, cancels C, palms P, native reports R, move_abs=T"` describes the last script.
T is `mach_absolute_time()` when a contact or the pen first left the place it went down (0: none did); `piano-bench touchlat` measures from it.
For example, a pinch out about the middle:
`sudo sysctl -w machdep.piano_touch_inject="80:1400,1068;1800,1068 600:900,1068;2300,1068 80:"`.

#### 17.5 RAM checks (the rows for the next run)
- Injected:
  - a pinch: magnify events;
  - a rotation: rotate events;
  - a two-finger double tap: smart magnify 1;
  - a two-finger pan in a scroll view: it scrolls;
  - a two-finger single tap: nothing (by design, §17.2);
  - each with `cancels` unchanged and every down matched by an up;
  - a transition with N fingers held (the display off, `pmset sleepnow`, the cover closed): `cancels` +N, then `open=0` and
    `unbalanced=0`.
- Real fingers: read the `machdep.piano_touch_native` counters only, before and after.
- `ioreg`: PianoTouchScreen with IOHIDEventDriver, and no other HID device of the panel.
- Regressions: tap, long press, the keyboard, the cover's trackpad, sleep, display off and cover close.

#### 17.6 Host tests (`tests/touch_native_host.cpp`, `tests/touch_host.cpp`, `tests/touch_stress_host.cpp`)
- The model of IOHIDEventDriver's digitizer rules (§18.4) with the router's reports.
- The lock flow of `touches()`: the screen, or waiting while it is published again.
- Routing counters for a mixed session: 26 firm, 17 light and 2 simultaneous two-finger gestures and 67 single touches
  give downs = ups = 157, cancels 0, maxfingers 2, no cancel in any report; a loss after that cancels the live touches.
- Ten contacts in slots 1 to 10; an eleventh unslotted; a lift before reuse.
- `powerEndsTouches`: suspend, display off and panel park cancel; resume and unmute do not.
- W-181: 2, 3, 5 and 10 touches at a system sleep, a display off and a panel park, through the router rig and the real matrix
  path. Also: a transition in the middle of a multi-contact change; frames after it (nothing opens); two transitions in a row; an
  injected hold interrupted by the display off; a script ending with its contacts held. Each is asserted on the HID side (no
  transducer left touching or in range) and on `downs = ups + cancels + open`.
- The pipeline from synthetic frames through the matrix, the tracker and the router: power, corrupt frames during a contact, a
  silent contact stall, the rotation latch.
- Script parsing.

#### 17.7 History: the trackpad and the pointer (deleted 2026-12-24)
- From 2026-12-02 (6a248173f), `piano-touch-mt` (default on) published a second device for the panel: a trackpad of Apple's
  multitouch family (`MtHid.h`, AppleMultitouchHIDEventDriverV2 through PianoTouch.json's `PianoTouchMultitouch`). Two counted
  fingers were taken from the screen: its touches were cancelled and the pointer was warped to the fingers' middle.
- From 2026-11-11, `PianoTouchHID`, a HID mouse with the gestures of §14, was the fallback for `piano-touch-native=0|2` and the
  multitouch path's warp and two-finger right click.

The owner saw a pointer and cancelled screen touches where a touch screen should show neither. Both devices, their personalities,
`TouchMt.h`, `TouchHid.h`, `TouchGesture.h`, the `piano-touch-mt` / `-native` / gesture boot arguments and `machdep.piano_touch_mt` were
deleted. `MtHid.h` stays, with its host test `tests/mt_hid_host.cpp`, for the keyboard cover's trackpad (W-176). That device binds
AppleMultitouchDriver through PianoKeyboard.json's `PianoCoverMultitouch` and is not part of the panel's path.

### 18. The native touch screen's bring-up (2026-11-23, RAM-measured in touch-native1 to touch-native3)

macOS 27.3 has a direct-touch stack: the seed's own model, Mac17,11, is the touch-screen MacBook Pro (board K114cAP, "MacBook Pro (14-inch
PROLED XDR Display)"), whose panel's controller is an MTP function matched by AppleMultitouchDriver's generic touch-screen personality.
Its display side is generic: IOHIDFamily marks any service with a Digitizer Touch Screen usage DisplayIntegrated, IOKit's user-space HID
service marks every digitizer event of such a service display-integrated, WindowServer turns the digitizer events of any service that
conforms to Digitizer / Touch Screen into direct-touch events, and BackBoard's direct-touch processor (in WindowServer) takes a built-in
touch-screen service as the main display's digitizer. So PianoTouch can present the panel as a plain HID multi-touch touch screen,
with our own identity and descriptor; no Apple file, no device-tree node, no display UUID.

#### 18.1 The device (`TouchScreenHid.h`) and its driver
`PianoTouchScreen` (vendor 0x1af4, product 0x5453, location 0x50545300, transport SPI, manufacturer UniXNU, built-in, DisplayIntegrated,
primary usage Digitizer / Touch Screen): a Touch Screen application collection, report 1 of 61 bytes, ten Finger collections of Tip
Switch, In Range, Touch Valid, Untouch, Contact Identifier and X / Y (0..32767, physical 236.8 x 158.1 mm). PianoTouch.json's
`PianoTouchScreenEventDriver` gives it IOHIDFamily's IOHIDEventDriver (score 3000, DigitizerCollectionDispatch). Never Apple's vendor or
manufacturer (AppleMultitouchDriver's touch-screen personality would take it for its own parser).

#### 18.2 The router (`TouchNative.h`)
Every followed finger keeps a slot from its first frame to its lift (Contact Identifier = slot + 1: the path index); a report per frame
while a finger is down, the lift as one report, nothing at rest; palms never; a finger that turns palm cancels every touch (tip + Untouch,
then released) and nothing follows until every contact is up; frames lost cancel the same way. Positions in the panel's
axes (`piano-touch-native-axes=1`, the default since touch-native2) or the rotated desktop (pat_rotate). Since 2026-12-24 this
router is the panel's only path to macOS (§17).

#### 18.3 Boot arguments and the status
At 2026-11-23, `piano-touch-native=1|2` and root's `on` / `off` words were an A/B switch between the native screen and the pointer.
Both were deleted on 2026-12-24. Now `piano-touch=2` publishes the screen. Root's words on `machdep.piano_touch_native` are
`axes=panel|desktop` and `uuid=U`, taken when no contact is active. Reading the sysctl gives the screen's state, §17.3.

#### 18.4 Host tests (`tests/touch_native_host.cpp`)
The usage constants against the SDK; the descriptor through an independent item parser (one Touch Screen application collection, ten
Finger collections with every field at its bit offset, nothing global leaking between items); the packer through the parsed offsets; a
model of IOHIDEventDriver's digitizer rules (finger transducers, collection dispatch, Touch Valid, the transducer index, dropped empty
slots, touch / range / position / cancel masks) fed with the router's reports for a tap, a drag, two fingers, ten-finger rollover, palms (resting,
grown), frames lost, 90 degrees in both axes and an injected two-finger spread; since 2026-12-24 also §17.6's cases.

#### 18.5 Open at 2026-11-23 (answered by touch-native1 to touch-native3, §18.6-18.7 and the status at the top)
The run (`touch-native1`): does WindowServer acquire it as the main display's digitizer, do touches reach AppKit (direct touches in a view
that takes them; clicks, scrolling, magnify and rotation in one that does not), which axes BackBoard expects under rotation, system edge
gestures. Without a display UUID WindowServer does not mark the display touch-capable ("DisplaySupportsTouch"); nothing found reads it.

#### 18.6 The display binding (touch-native1, 2026-11-23)
touch-native1: WindowServer made a direct-touch event of every report and BackBoard took the touch screen as the main display's
digitizer, but no touch reached an app: BackBoard files a digitizer without `displayUUID` under "<main>", and WindowServer's render
space (BackBoard's hit test) resolves a display only from a UUID string. The event service now carries `displayUUID`:
`piano-touch-native-uuid=U` at boot, or root writes `uuid=U` to `machdep.piano_touch_native` (the touch screen is published again; a
service's displayUUID is read only when it appears). U is the panel's CGDisplayCreateUUIDFromDisplayID (TouchProbe prints it).

#### 18.7 The binding by itself and the axes (touch-native2, 2026-11-23)
touch-native2 delivered taps (clicks), long presses (right clicks), one-finger drags, pinches (magnify) and rotations to AppKit once the
event service carried the display UUID. Two findings: the UUID is NativeGopDisplay's own constant IOMFBUUID for the panel, so PianoTouch
now reads it from the panel's NativeGopDisplay (the instance without D6's `piano-dp-fake` role) at start, or from the frame thread until
it is there (published at most 60 s late; `piano-touch-native-uuid=U` still overrides); and BackBoard applies the display's rotation to a
digitizer's positions itself (a tap at panel (400, 1800) under 90 degrees landed at the panel's spot only in the panel's axes), so the
native positions now default to the panel's axes (`piano-touch-native-axes=0`: the rotated desktop's). What AppKit makes of touches in a
view without its own touch handling, by design: a pan is a left-mouse drag (scrolling comes from NSScrollView's touch scrolling), a
two-finger single tap is nothing (a two-finger double tap is smart magnify; the secondary click is the long press).

### 19. The installer's touch screen (W-529, 2027-01-01, host-tested, not run on a tablet)

The maintenance system does not use `PianoTouch`. The Linux port's `nt36532e-thp` hands raw frames to `piano-thp-live`, which makes the
input device "Piano THP Touchscreen"; `tooling/installer/touch.py` keeps that program running, `ui/main.c` reads the device.

**What made it dead** (read in the sources; which of them a user's tablet had is not known):

| Cause | Before | Now |
|---|---|---|
| `piano-thp-live` ends on any stream error (two SPI errors in a row, a failed start, a failed write of the charger's state) and comes back with another event node | the page looked for a touch device once: dead until the next start, without a word | the page looks for one twice a second whenever it has none |
| The controller is silent, or in its watchdog's state (§13) | nobody noticed | `touch.py` counts the controller's interrupts and starts the program again, at most twice until a finger is seen. Every open of the driver's node resets the controller and loads its firmware, so that start is the reload |
| The slot's `odm` has no firmware for the panel | the driver's open failed for ever | the other slot's file is used |
| The cover's touchpad has the same axes as the screen | could be taken for the screen | the screen is the one with `INPUT_PROP_DIRECT` |
| A palm, one lost frame or a redraw during "hold 2 s to start" | the two seconds began again | any finger that came down on the button counts until it lifts; a contact of 300 ms or more that is back within 150 ms and 120 units is the same finger |

**One press came out as several letters** (GitHub issue #55, host-tested, not run on a tablet). The reporter's recording has one press as 4
or 5 contacts with 14 to 139 ms between them. The port's tracker starts a contact at a peak of 300 and ended it at the first frame without
one of 220; nothing bridged that frame, and the interface takes each contact for a tap. The image now has `piano-thp-live` built from the
source of the pinned package with `patches/piano-thp-hold.patch`, in the tracker's own numbers:

| | Before | Now |
|---|---|---|
| A contact starts at | 300 | 300 |
| It goes on, at its place, while there is a peak of | 220 | 160 in its nodes: below that the port's frame filter counts a node as low. At most 8 frames, after which the port takes what is there for the glass without a finger |
| With less than that it ends | in that frame | in the third one, as in `PianoTouch` (`hold`): 17 ms later at 120 frames a second |
| A real lift is late by | - | 17 ms; 25 ms with one weak frame on the way up; 67 ms at most, if 160 to 220 stays behind that long |
| What comes back is the same finger | - | within 2 nodes (107 pixels) of where it was heading; farther away it is another one, and a tap of its own |

Two taps with three frames or more without a finger between them stay two. Of the 14 recorded gaps 7 had one or two frames without a contact
and are bridged whatever was in them, 5 more (35 to 56 ms) only if 160 was left there, and two (76 and 139 ms) are not or hardly. The recording
has no peaks; a raw one (`piano-thp-live ... --record`) tells, and it shows what was typed: in private only.

**When the controller is loaded again** (`Signs`): no interrupt for 20 s; 135 a second or more for 5 s without a finger; or, after it had
been at rest, 50 a second or more for 10 s without a finger. The rates are those of §13, measured under macOS. In case they differ under
Linux, two of them check themselves: a controller whose frames turn out to be valid, and one that goes quiet again after the frames of its
start, are left alone from then on.

**What the page says**: one line on every page, with the keys as the way on and a number. T1 no controller; T2 no firmware in `odm`; T3
the program ended three times in a row; T4 silent after two reloads; T5 frames but no finger after two reloads (T1 to T5 come from
`touch.py` through `/run/piano/touch-state`); T6 no touch device for 15 s; T7 no finger since the start, with two presses of the tablet's
keys or a page that has waited for 60 s (T6 and T7 are the page's own, `touch_watch` in `ui/input_map.h`).

**The log**: `installer-log` in the maintenance system prints the state, `touch.log`, the firmware list, the controller's interrupts and the
kernel's touch lines, sanitized. `install.sh` and `install.cmd` fetch it over the USB serial port (after a start, or with `--log`) with an
`L` token of `tooling/installer/server`, which leaves the page alone; the same lines are in the installer's own log.

**Tests**: `tooling/installer/ui/test-touch OUTDIR` builds the page for the host with AddressSanitizer and replays made-up fingers at 60 to
240 Hz through its own input path (55 cases); `tooling/installer/tests/test_touch.py` runs the supervisor against a made-up controller;
`tooling/release/test-host-install-scripts.py` fetches the log with both scripts from a made-up tablet.
