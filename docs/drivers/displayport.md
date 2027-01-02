# USB-C DisplayPort Alt Mode (B8): design

## The external display as an output of its own (2026-12-27; host-tested, not run on the tablet)

The display on the USB-C port is a second output beside the panel, with its own timing, frames, cursor and sleep. The implementation is
the sister port's (yzddmr6/onepluspad-2pro-macos `8ba1bacd308cd8c9f370867ffa0f331450a854c4`, BSD-2-Clause-Patent; files and commits in
the UPSTREAM records of PianoDpu, PianoDp, NativeGopDisplay, PianoAudio and PianoPolicy), on this tablet's port owner, combo PHY and SMMU root.

| Part | What it does |
|---|---|
| [`DpuExternal.h`](../../package/PianoDpu/DpuExternal.h) | the output: CTL1, LM4/LM5 with MERGE_3D_2, INTF0; pipe DMA0 (and DMA1 above one mixer's width) for the picture, DMA2 for the cursor; bandwidth, latch and underrun accounts. It has its own lock and interrupt users. With the panel it shares the SMMU tables and the TOP interrupt enable |
| [`DpuExternalDma.h`](../../package/PianoDpu/DpuExternalDma.h) | the surface windows. WindowServer's surfaces are scanned out as they are: no copy, no RAM buffer |
| [`DpuDpSession.h`](../../package/PianoDpu/DpuDpSession.h) | which sink is announced, in which mode, and whether its link is lit |
| [`GopDpHead.h`](../../package/NativeGopDisplay/GopDpHead.h), NativeGopDisplay | the IOMobileFramebuffer of the display: modes of the EDID, vsync from INTF0, frames, cursor layer, sRGB with BT.709 colour |
| [`DpSound.h`](../../package/PianoDp/DpSound.h), PianoAudio | the sound port. The device stays, silent, for as long as the display is announced |

- **Modes.** Every EDID timing the trained link carries is offered, from 24 Hz up, at most 1350 MHz of pixel clock (675 MHz, two pixels a clock).
  The link is at most HBR2 (this board's limit): 4K60 in RGB8 needs four lanes (pins C/E).
- **Order.** On: clock and bandwidth vote, output, video, engine. Off: sound, idle pattern, engine stop, pixel clock, shared votes, link.
  The sound's DMA has ended before its clock goes.
- **Sleep and retraining.** While the display sleeps or its link trains again, the display stays announced, dark. The same display with the
  same mode comes back without an unplug for macOS. Taking the plug out withdraws it.
- **Frames.** A frame that the output refuses or that comes late is shown at the next vsync. A resting picture costs no timer.
- **Closed cover.** On the charger, macOS decides ([policy.md](../policy.md)): with an external display in use it goes on alone.
- **AUX.** An access is tried 32 times, 500 us apart, whatever went wrong (Linux `drm_dp_dpcd_access`): the controller has one bit for a
  sink's no and its not yet. An EDID block starts over at its segment and offset.

- **What a fault costs (`W-654`, host-tested).** An AUX answer lost while a rate is trained fails that rate, and the next one is tried
  when the sink still acknowledges the end of the training pattern (Linux does the same). An EDID timing or data block that cannot be
  read is left out alone. A block that arrives damaged while the link runs is not another display. 4K120 that a display reports only
  with a long blanking (1360.8 MHz) goes out with CTA-861's 1188 MHz. A frame whose size or format the output can never take is offered
  once (`pianoDpuFlipFinal`). From onepluspad-2pro-macos `da957aee`, `71ff7eb6`, `5b9d61b3`, `527347ec`.

### Mirroring (`W-580`, 2027-01-01; host-tested, not yet run on the tablet)

With "Mirror for" on, the external display keeps its own mode. WindowServer draws the desktop once more for it, scaled by the GPU, into
two pictures ("CA Clone Surface"). Our output neither scales, places nor turns anything, so it has to be told to send them at the size
of the mode: the display publishes `FullFrameRequired` = 1 in `IOMFBNumLayers` (`W-593`; the panel does not). A 3:2 desktop on a 16:9
display then has bars at its sides, drawn by WindowServer.

Without the key (v1.3.9 and older) the pictures have only the size that fits, 1618 x 1080 on a 1920 x 1080 display, with a place on the
screen for the display hardware to put them. The driver takes a desktop only at the size of the mode, so the external display is black
while it mirrors. An extended desktop has the size of the mode anyway.

Since `W-663` these copies go through the graphics driver's `AppleM2ScalerCSCDriver` service first ([gpu.md](gpu.md#mirroring-w-663)). That does
not change what this section says: the black display came from the size of the picture, not from who draws it. Should the service
refuse a copy, WindowServer draws that one itself, as before.

The key does not change how an extended desktop is drawn. Besides mirroring, Core Animation (QuartzCore 27.3, 26C60) reads it for display
rotation and overscanned modes, which we do not publish; for the HDR metadata of a display in a Dolby Vision or PQ mode, and ours are
8-bit RGB; and for the gain map of an HDR photo, where a layer with one no longer counts as covering what is below it: more drawing, the
same picture.

In a user's recording (v1.3.7, 1920 x 1080) mirroring ran for about 35 s, and in that time a picture ended 19 times in the GPU wait
limit, each 1.8 to 1.9 s after the one before; the external display got one to sixteen pictures in 10 s. No display, link or memory error
was counted. The cause is a promise nobody keeps: WindowServer gives each picture a shared event and asks the display, with the swap, to
signal it after the last read (`IOMobileFramebufferSwapSetEventSignal`). Our display is an `IOMobileFramebufferLegacy`, a family without
shared events. Only the clone surfaces are written again while such a signal is outstanding, so only mirroring waited for it.

Core Animation has a setting for displays without events, which is off by itself on virtual machines with this same family:
`disable_ca_shared_event=1` in NVRAM's `boot-args`. The built-in display's start adds that word
([PianoDisplayEvents.h](../../package/include/PianoDisplayEvents.h)); `ioreg -rc NativeGopDisplay` shows `PianoSharedEventsOff` = `set`.
A surface is then reused when its swap is done, as on those machines, and programs' own events go on working.

The sections below this one that describe a pipe lease shared with the panel, a VBIF halt, bars or `native-gop-display-cursor-plane=0`
for 4K60 are the record of the earlier design; that path is gone.

### From the plug to the picture, and where it stops (`W-652`, 2027-01-02; host-tested, not yet run on the tablet)

A monitor on one cable feeds the tablet and shows its picture. To the port it is two partners in one: the source of the power (the tablet is the sink) and a
data device (the tablet is the host). Discovery and DisplayPort mode need the tablet as data host; who feeds whom does not matter for them.

| Step | Who does it | What stops it |
|---|---|---|
| `plug` | the charger firmware on the ADSP (PD, UCSI) | |
| `mode` | the same firmware: identity, SVIDs, modes, enter, status, configure. It sends the result as the port notification (owner 0x800c). We only ask for the notifications and acknowledge them | the partner is the data host; a cable without the DisplayPort wires; a vendor message in between (below) |
| `hpd` | the monitor, by the same notification | the monitor is off, on another input, or not ready |
| `route` | PianoUsbHost (SBU switch, PHY, lanes), then PianoDp | pin assignment A or B, a pin that does not fit the lanes, no plug side |
| `aux`, `edid`, `link` | PianoDp | no answer on AUX, a bad EDID, a dock with no display, no clock recovery or equalization |
| `stream`, `frames` | PianoDp and PianoDpu | the display engine is busy, no mode fits the link, the display or the system sleeps |

`sysctl machdep.piano_dp_state` needs no administrator and reads no register ([DpWay.h](../../package/PianoDp/DpWay.h)):

```text
display: at=edid waits=link training: no clock recovery plug=1 plugged_ms=30125
partner: UFP usb=0 alt_mode=1 power=to us (PD)
pins: svid=0xff01 mode=DP 4 lanes pin=C lanes=4 side=normal hpd=1 irqs=0 told=3 unread=0
steps_ms: plug=0 mode=712 hpd=934 route=981 aux=990 edid=1022
sink: tries=1 dpcd=1.2 aux=Ack aux_retries=0 lanes=4 rate_khz=540000 edid_bytes=256 modes=9 native=2560x1440
link: trained=0 lanes=1 rate_khz=162000 attempts=8
stops=1 last: after=edid why=link training: no clock recovery ago_ms=29010 plug=1
```

- `at` is the last step reached, `waits` what the next one needs; `steps_ms` counts from the plug. `last` keeps why it stopped after an unplug too.
- `partner` is UCSI's connector status. Its `alt_mode` is a fact of the firmware (`pe_state_update_connector_status`, read in its code): set only
  with a power contract **and** a DisplayPort pin assignment configured. `alt_mode=1` without a picture means that the mode was entered and it was lost later.
- `frames` says that the display engine sends frames, not what they show: a black picture while mirroring (`W-593`) looks the same here.
- The log has one line per step and per reason, `PianoDp: display: ...`, and none while nothing changes. Both are in a problem report, with
  PianoUsbHost's `port:` lines. Nothing in them names the display: no EDID bytes, no name, no serial number.
- After a stream that stopped by itself (no frame for 250 ms) the link closes and is tried again only at the next change on the port. This is as before; now it is said.

**Our charger messages went to the monitor.** PianoPower's MiPPS handshake began at every PD source with a fixed 5 V range, a monitor among them. Its
messages are vendor messages with Xiaomi's number, and the firmware puts each one in front of whatever it is doing, a DisplayPort negotiation too
(`pe_set_request_vdm_cmd` sets the policy engine's next state without a look at the present one; OS 3.0.303 and 4.0.5). The handshake now asks for the partner's
vendor number first and sends nothing to a partner that is not Xiaomi's ([charging-policy.md](charging-policy.md), section 34.1). In the one report that
we have, the monitor had entered DisplayPort mode all the same, so **this is a fault of ours and not shown to be the cause of its missing picture**.

### The pointer above 1920 x 1080 (`W-658`, 2027-01-03; host-tested, not yet run on the tablet)

On a 4K output the pointer's picture was right in the upper left quarter only. Read from macOS 27.3:

- WindowServer moves the pointer on a thread of its own (`IOMFBServer::cursor_thread_body`), which opens its own IOMobileFramebuffer client.
- `kern_SwapSetLayer` cuts the rectangle of every layer to the display's size and writes an all-zero one for a layer outside it. Our output
  shows a desktop surface whole whatever its rectangle says, so only the pointer suffers.
- `kern_GetDisplaySize` keeps the size per client once it was read. `SetDigitalOutMode` and `SetDisplayDevice` clear it, but WindowServer calls
  them on its other client. The pointer's client is cleared by a power notification, which the pointer thread asks for with a callback that
  does nothing else.

So after 1080p the pointer ended at 1920 x 1080 in every larger mode. `publishInitialMode` now sends the family's power notification
(`powerstate_notify`, the state unchanged) whenever it publishes another size. The sister project has the same report open (its issue #1066).

### A mode the display did not take (`W-658`, 2027-01-03; host-tested, not yet run on the tablet)

A user changed the resolution, the monitor lost its signal and macOS went on as if it were there, also without the cable. Read from macOS 27.3:
when `IOMobileFramebufferSetDigitalOutMode` answers an error, QuartzCore's `IOMFBDisplay::update_framebuffer_locked` empties the display's mode
list, and only a plug fills it again. `PianoDp` had put the previous mode back by then, but WindowServer no longer used the display, and we sent no
plug. That this is what the user met is likely, not proven: the report of that version has no lines about it.

The sister project's rule is that a display that refused a mode is another display, without that mode (`DpOutput.h`). So is ours now:

- After any error `refuseDpMode` takes the display away, and `pollDpHead` plugs it in again in the mode it runs in. `gopdp::RefusedModes` keeps the
  refused mode out of the list, or macOS would choose it again. Another display, or the cable pulled, forgets that.
- If the link went down during the change (`kIOReturnOffline`), the mode is not to blame and stays in the list.
- If the previous mode did not come back either, the display stays away until there is a picture to show.

One cause of such an error was ours alone: `PianoDp` answered busy when its worker had the stream lock at that moment, which it has during a port
pass and while it reads the monitor's state one second after every start. A mode change now waits for the lock. The worker never waits for the
display's work loop, where the change stands.

`machdep.piano_dp_state` and the log say the last change and how it ended (`DpWay::chose`), so that the next report decides what this one left
open: `changes=2 last: 3840x2160@60 failed: the new mode did not start ago_ms=5120`. `failed: the display engine still holds the old picture` is
the one case in which the display also cannot be taken away when its cable goes.

## Who owns the port (2026-12-27; host-tested, not yet run on the tablet)

`PianoUsbHost` owns the USB-C port on one thread, and `PianoDp` gets its turn there: a pass function it registers with
`piano_port_display()` ([PianoUsbcPort.h](../../package/include/PianoUsbcPort.h)). Each pass brings the lanes, the orientation, HPD, the
plug count and the IRQ_HPD count of the last port notification, after the DIO4485 is set for them. `PianoDp` powers the shared PHY through
`piano_port_phy()`, so USB 3 and a two-lane display share one lane map, and a display that needs all four lanes gets them after the USB 3
session has ended. This replaces what the sections below say about the connector arbiter's combo lease, the PAN gate with its age limit,
the sleep gate and the USB return of the display driver. [Pass order and observations](usb-host.md#the-ports-owner-2026-12-27-host-tested-not-yet-run-on-the-tablet)

## Status as of 2026-12-07

**B8 ships on. The hold is lifted (owner 2026-12-07). No DP register has been written on the tablet yet: the wire side is one attended session.**
The native kext carries the whole chain. `PianoDp` starts at its default level (`piano-dp=2`): the D1 survey, the D2 port events, the D3
SM8750 board provider (GENI I2C to the DIO4485, the QMP DP half, DISPCC's AUX/LINK/PIXEL0 clocks, the MMCX vote), the D4 AUX/EDID/training
engine and the stream; `PianoDpu` owns the D5 scanout (the DP arena: INTF_0, CTL1, LM4/LM5, MERGE_3D_2, two guarded SMMU slots on the panel's
stream 0x800); `NativeGopDisplay` publishes the D6 physical head (the `piano-dp-physical` IOMFB, hot-plug, generation-checked swaps).
The structural terms (`piano-dp-train`, `piano-dp-live`, `piano-dp-stream=2`, `piano-dpu-dp`, `piano-dpu-smmu=3`) are the defaults since
`188512301` (2026-12-06). Without a DP partner nothing is admitted and no DP register is touched; `piano-dp=0` (or the level switch below)
keeps the port USB.
[Fix-image gate](#fix-image-gate) · [PHY tables](../../data/dp/README.md) · [Hardware backlog, B8](../BACKLOG-hardware.md#2-backlog-b1b15)

The daily baseline uses PianoDpu flips, fixed 120 Hz dual-link panel scanout and Night Shift routing. Use those same panel
and USB settings in the control and candidates. [Installed baseline](../results-2026-11-27.md#installed-v131y12u-esp-only-update-and-reboot-check) · [Support status](../STATUS.md)

## The first real dock (2026-12-13): the port notifications carry pmic_glink type 2

A dock with a monitor (DP alt mode, pin D: two DP lanes beside USB 3, mux 3) produced three notifications per plug: attach with
HPD low, HPD high 1.8 s later, and a detach with mux 0. Every one has the pmic_glink header type 2 (`PMIC_GLINK_NOTIFY`). Four
consumers accepted type 1 only, so nothing was admitted: the arbiter and `DpConnector` (fixed first), then the USB host's own PAN
witness and PianoPower's PAN gate. The host matters for DP: once the arbiter records the PAN, the host's no-PAN admission closes,
and without a PAN witness of its own the host loan was refused, which leaves pin D without the USB 3 route it shares.

| Step | Linux | Ours before | Ours now |
|---|---|---|---|
| Dispatch a PAN | by owner and opcode only (`pmic_glink_altmode.c:631-649`) | header type 1 required in four places | types 1 and 2 everywhere |
| Fields | orientation, mux, pin and HPD from the payload (`:580-617`) | same | same |
| Mux 0 (no connection) | safe state, no route (`:471`, `:499`) | recorded as a PAN of the epoch | clears the plan's PAN: the next plain device is admitted |
| Host role for a UFP partner | partner type alone (`ucsi.c:1346-1349`) | PAN path also wanted the USB flag | the flag, else the partner type |
| QMP mode for pin D | `USB3DP`, with a USB PHY re-init when the mode changes (`phy-qcom-qmp-combo.c:4591`, `:5354`) | USB 3 first, DP joins live (mode 1 to 3, DP reset only) | unchanged: the end state is the same; the live step is unproven on the wire |
| Acknowledge | `ALTMODE_PAN_ACK` per notification (`:508`) | same | same |

Host tests replay the captured frames through the arbiter, the host gate, the PAN gate and the connector
([fixture](../../package/include/tests/PianoUsbcDockCapture.h)). The wire stages after admission (the DIO4485 route, the DP PHY, AUX,
training, the stream) are still unproven on hardware.

## Dock concurrency (stage C0, 2026-11-29; host-tested only)

The DP live and stream profiles keep only their structural terms (`piano-dp=2 piano-dp-train=1 piano-dp-live=1`, no fake display; the
stream's DPU display profile). USB, host-loan and UOR exclusions are run-time admissions: 4-lane DP claims the PHY beside a
running controller when QSCRATCH already selects UTMI as PIPE (no USB register is written; under the USB2 host lease a PIPE switch is
refused), the level comes from `machdep.piano_usbc.dp` (0 off, 1 DPCD+EDID only, 2 training, 3 stream), `machdep.piano_usbc.lanes`
filters pins, `machdep.piano_usbc.dio_usb` (default 1) keeps the DIO4485 USB pair on in pin C/E (ENABLE 0xf8, SELECT 0x18 / 0x78).
A switch change re-admits the last route of the same ticket without a new PAN. Sleep: before a sleep the port owner's pass
closes the route, and the first one after the wake trains it (`package/PianoDp/README.md`). See `docs/drivers/usb-host.md` (dock concurrency)
for the arbiter and the switch table.

## End-to-end check status

`ours-OK` means the named code or model passed on the host. `needs-live-check` means the gate needs live evidence (nothing DP has
run on the tablet). Wire facts re-checked on 2026-12-07 against the pinned Ubuntu kernel are named in the rows.

| Gate | Status | Evidence or dependency |
|---|---|---|
| D1 default-on service and clock-gated survey | `ours-OK` (host), `needs-live-check` | The service starts at `piano-dp=2`; the survey issues zero DP stores and skips AUX FIFO, HPD ACK and unclocked blocks. Since 2026-12-07 it reads DISPCC behind GCC's enabled and hardware-gated display AHB under PianoDpu's `piano-dpu-ahb-vote=1` rule (the 12-06 consoles read nothing there: `gcc disp ahb 88000003`). The stage line names the rule in force. |
| D1 matched RAM control and survey | `needs-live-check` | On the daily image: `survey done: N MMIO loads, 0 stores`, DISPCC's DP branches off, INTF0's timing engine off, the panel's path and the USB console as the control. |
| D2 PianoPower PAN codec, ACK and routing | `ours-OK` | PianoPower queues the per-port ACK before fan-out. Port 0 requires DP SVID, HPD, known orientation, and a matching mux. C/E route four lanes and USB2. D/F route two lanes and USB3. A/B and mismatches are rejected. The latest hardware event survives diagnostic ring overflow, route changes cancel stale work, and duplicate highs preserve a pending IRQ. The enable is answered on the daily line (`mca: USB-C port notifications enabled: owner 0x800c answered the enable`, 2026-12-06). |
| D2 PAN/PPM on the connector | `needs-live-check` | No DP plug has happened on the tablet: identify the firmware's actual DP Alt Mode entry and exit, port, orientation, pin, mux and HPD in both plug orientations. Confirm registration precedes the plug because the PAN fan-out has no replay. |
| D2 UCSI witness handoff | `ours-OK` (host), `needs-live-check` (wire) | The live worker binds a strictly framed PAN to the PianoPower owner's epoch, then requires a later committed attached sample and matching GPIO61 and UCSI orientation when available. Detach, role changes, link loss and expiry revoke discovery and sink I/O. |
| D3 shared combo-PHY contract and SM8750 tables | `ours-OK` | The lease excludes a second DP client. The fixture covers both orientations and all four supported pins, a safe SBU switch, per-orientation lane power, USB3+DP, C/E UTMI-as-PIPE, and exact restoration of inherited switch and PIPE state. Compile-time offset checks tie the active engine to the manifest-generated layout, common/rate/TX tables, AUX bytes and drive matrices. The board caps the PHY at HBR2. |
| D3 board resource provider | `ours-OK` (host), `needs-live-check` (wire) | Phase 2A connects the SM8750 provider to the service. It checks shared rails and parent gates, owns the DIO4485 GENI FIFO transaction, QMP and DP0 clocks, MMCX vote and DP0 resets, and leaves the parent MDSS interrupt to the panel. D/F requires a verified preinitialized USB3 PHY. The isolated profile disarms USB role switching and sleep. |
| D3 native AUX and EDID | `ours-OK` (fixture), `needs-live-check` (wire) | Up to 16 bytes per transfer, 250 ms completion bound, 32 tries 500 us apart whatever went wrong. DDC replays a block with STOP recovery, segment and offset, also at most 32 times. Base and extended DPCD, single-sink branch topology, and up to four checksummed EDID blocks are checked. Confirm NACK/DEFER FIFO encoding, DDC framing and clock/reset sequencing on the monitor and dock. |
| D3 sink-caps retry window | `ours-OK` (host), `needs-live-check` | After an alt-mode entry a hub may re-attach its upstream link and leave AUX silent for a few hundred milliseconds with HPD high (the reverse orientation): the caps read (also one answered with revision zero) is retried up to 15 times, 150 ms apart, while the route's witness holds (the reference driver's window). A lost route ends it before anything more reaches the wire; caps the sink answered but that do not parse are not retried. The D3 line prints `receiver caps after N retries`. |
| D4 CR/EQ, link budget and HPD IRQ | `ours-OK` (fixture), `needs-live-check` (wire) | TPS1–TPS4, shared drive requests from all active lanes, five CR polls per swing at most, five EQ polls at most, rate and lane fallback, and HPD loss in CR, EQ and PHY setup are covered. A healthy high IRQ reads DPCD 0x200–0x207 without disturbing the link. Lost lock or a branch topology change reprobes, and zero downstream sinks park the link; with several the branch shows the one stream on all of them. Mode admission uses the trained payload and RGB8 timing limits. The link configuration words match the reference (`dp_reg.h`, `dp_ctrl.c`: lanes 5:4, the 8 bpc code at 9:8, ASSR bit 10, LSCLK/4 at 13:14, flush mode 23:24). Live lock and fallback remain unverified. |
| D4 unplug and USB restore | `ours-OK` (fixture), `needs-live-check` (wire) | A stale route cannot retire a newer link. The engine stops mainlink and AUX before releasing PHY/clocks, preserves the shared claim on restore failure, and the worker schedules bounded retries. Verify real USB2 during C/E, USB3 during D/F, and USB and gadget recovery after exit. |
| D5 the output beside the panel | `ours-OK` (host, `dpu_external_host.cpp`), `needs-live-check` | CTL1, LM4/LM5, MERGE_3D_2, DMA0-DMA2 and INTF0 are the output's own; the panel's path, pipes and cursor are never taken. The panel and the display have separate bandwidth votes. A stop that the engine does not confirm is logged and holds nothing. A window whose TLB invalidation is not acknowledged keeps its surface wired and stays out of use, as on the panel: the picture stays, the frame is refused and offered again at the next vsync, and the next request that needs a window, or the unplug, tries the invalidation again. |
| D5 timing up to 4K60 | `ours-OK` (host), `needs-live-check` | DISPCC PIXEL0 M/N/D, MSA, MVID/NVID and TU words, INTF0's timing (`gpl-2.0-only/DpStreamMath.h`, `DpuExternal.h`). A mode above 532 MHz of mixer clock raises the MDP clock to its 575 MHz point; detach gives back the lower clock and the panel's latest vote. |
| D5 refused connects | `ours-OK` (host) | `D5: WxH@Hz refused: ...` names the output's answer; a failure tries the next mode the link carries, at most four times per trained link. A busy output is asked again every 500 ms. |
| D6 macOS publication | `ours-OK` (adoption proven with the RAM display; the physical head host-tested), `needs-live-check` (on DP) | The fake second IOMFB extended the desktop on hardware (dp-fake1, 2026-11-21: 5/5 plugs). The physical head starts disconnected, publishes the sink's EDID attributes and every mode the link carries, `hotPlug_notify(1)`, and hands WindowServer's surfaces to the output; unplug completes the waiting swaps. The swap-wait failures seen on the fake path (20 in dp-fake1) remain open. |
| D6 WindowServer and physical hot-plug | `needs-live-check` | Prove real extended scanout, disconnect/replug, stale-swap rejection, panel continuity and suspend with a live route. |
| Reachable on the daily line | `ours-OK` (host), `needs-live-check` | The 2026-11-28 sleep refusal pinned the live level at 0 on every `piano-sleep=1` boot. Since 2026-12-07 the refusal applies only without the power-tree join or without `piano-sleep-cancel=1`; the boot line says which rule is in force. |
| Sleep with a live route (X6) | `ours-OK` (host), `needs-live-check` | `setPowerState(kOff)` blocks admissions atomically with the worker's activity claim. An idle route acknowledges immediately. In-flight training stops at the next ticket check, and the worker drains the route before sleep. A route still held at the deadline requests suspend cancellation. After wake the worker can re-admit a still-current connector ticket. |

[PianoPower PAN fan-out](../../package/PianoPower/PortEvents.c) · [B7 connector path](usb-host.md) · [DPU and SMMU](dpu.md) · [D6 RAM backend](../../package/NativeGopDisplay/NativeGopDisplay.cpp) · [D6 head state](../../package/NativeGopDisplay/GopDpHead.h) · [D2/D6 handoff fixture](../../package/PianoDp/tests/dp_d6_handoff_host.cpp) · [Register fixture](../../package/PianoDp/tests/dp_aux_combo_phy_host.cpp) · [Output model](../../package/PianoDpu/tests/dpu_external_host.cpp)

The register reference supplies the address of `AUX_STATUS` without a field layout. The engine records that word and polls AHB status.
The fixture interprets the leading RX FIFO byte on the combined NACK/DEFER interrupt as a wire reply. Confirm this interpretation
and the DDC framing on SM8750. [Linux MSM AUX implementation](https://github.com/torvalds/linux/blob/master/drivers/gpu/drm/msm/dp/dp_aux.c) · [DP wire reply codes](https://github.com/torvalds/linux/blob/master/include/drm/display/drm_dp.h)

## Fix-image gate

**Status: the hold is lifted (owner 2026-12-07). The host side is closed; the wire side is the attended session below.** No image was built
for the 2026-12-07 change-set (`feat/dp-altmode`): build the daily image from a tree that carries it and keep the installed ESP as the
rollback. Host checks on that branch (2026-12-07): the six PianoDp suites under ASan/UBSan with warnings as errors (dp_host, dp_d0,
dp_edid_aux_stress, the Phase 2D end-to-end model 1,132,304 checks, aux/combo/connector 1,207,264, dp_sm8750 56,698, dp_d6_handoff; 0
failures), PianoDpu's suites (the DP scanout model 3,634 checks, the shared MDSS SMMU model 469,178, the flip suite with the cursor
refusal), the arm64e objects of both kexts and their import checks against the pinned 27.3 kernel (0 unresolved).

1. **Control (unattended, the daily image, nothing plugged).** `PianoDp: start: piano-dp=2: D3 discovery requested ...`, `stage 1: D1
   survey (... an enabled and hardware-gated GCC display AHB counts as on ...)`, `gate: MDSS powered, AHB and MDP clocks on`, the DISPCC
   DP branches off, `dpu verdict: ...`, `survey done: N MMIO loads, 0 stores`, `D3: SM8750 combo-PHY provider armed`,
   `D3: power tree joined with suspend cancel`, and `NativeGopDisplay: AppleParavirtGPU nub on gop-display, 2 display ports (USB-C
   DisplayPort)`. The panel at 120 Hz, the USB console and charging as without it. One display port means the stream profile refused
   a structural term: read the `PianoDpu: start` and `B1b` lines.
2. **First live pass (attended; the control channel is Wi-Fi ssh or the pstore dump: with a monitor on the port there is no USB
   console).** Boot on the Mac cable with `machdep.piano_usbc.dp=0`, wait for `PianoPower: mca: USB-C port notifications enabled: owner
   0x800c answered the enable` and `PianoDp: port events: registered with PianoPower (slot N)`, then swap the cable for a USB-C monitor
   or a USB-C-to-DP adapter (pins C/E). Per plug: `PianoDp: event #n: 32 bytes: ...`, `port 0: SVID 0xff01 DisplayPort, mux ..., orientation
   normal, pin C, HPD high`, `port 0: attach`, `port 0: DisplayPort alt mode entered: pin C (4 lanes, USB 2 only)`, `port 0: HPD high`. This
   is D2; a missing `PianoDp: event` while PianoPower logs notifications is the fan-out.
3. **Staged with the level switch (same boot, no replug needed: a switch change re-admits the last route).**
   `machdep.piano_usbc.dp=1`: `D3: probed at machdep.piano_usbc.dp=1: DPCD 0x12, EDID N blocks (no link training); route restored` proves the
   DIO4485, the QMP DP half and AUX (D3). `=2`: `D3: CR/EQ and alignment, 4 lanes at 540000 kHz after n attempts; DPCD ..., EDID ..., N RGB8
   timings` proves the link (D4); `receiver caps after n retries` marks the hub case. `=3`: `D5: generation 1, INTF_0 started 1920x1080 at
   148500 kHz`, `NativeGopDisplay-ext: DP generation 1 connected, EDID 0x....:0x...., 1920x1080, INTF_0 frame n`,
   `NativeGopDisplay-ext: display on`, `first swap submitted`: the monitor shows an extended desktop (D5, D6). A refused mode names its
   reason (`D5: 3840x2160@60 refused: ...`). Then the plug turned over (`orientation reverse`, the same ladder), a powered USB3 dock
   (pin D, two lanes; refused until the USB3 PHY is up), unplug (`port 0: HPD low: unplug 1`, `DP stream: generation 1 retired before link
   release`, `D3: mainlink and AUX stopped, shared route restored`), the USB console or the gadget back, 20 plug cycles.
4. **Release criteria.** D5 panel-safe scanout and USB coexistence, D6 WindowServer evidence for an extended desktop, 4K60 on a negotiated four-lane C/E route, and a suspend with a live route (the route closes: `DP stream:
   generation n retired`, `D3: mainlink and AUX stopped`; else `DP suspend cancelled`). Stop on a panic, a panel stall or a new underrun,
   an unreleased DPU/SMMU resource (`D3: shared route restore retry limit reached, lease retained`), or a failed USB recovery. Rollback at
   once with `machdep.piano_usbc.dp=0` (the ladder closes the route), by a boot with `piano-dp=0`, or the previous ESP. Keep the control
   and candidate hashes, merged arguments and boot identities with locally retained evidence. Share only sanitized diagnostics.

[DP native build](../../tooling/k27/build-native-piano-dp.sh)

## Original DisplayPort design and bring-up plan (2026-11-11 to 2026-11-12)

Status, 2026-11-11: **design, and the first slices built offline** (host-tested and linked, not run): `package/PianoDp` level 1
(D1 the read-only survey, D2 the DSP's port notifications through PianoPower's new read-only fan-out) and D6 (a fake second display
in NativeGopDisplay, no hardware), all inert without `piano-dp=N` (§8.1); the batched tablet test list is §8.2. No DP register is
written. Backlog item B8 (`../BACKLOG-hardware.md`); it builds on B1 (the DPU, `dpu.md`) and B7 (the Type-C port, `usb-host.md`).
Template: `README.md`.

### 1. Purpose and gate

Ubuntu v0.6.0 drives an external display over the USB-C port: both plug orientations, hot-plug, a 4K 60 Hz extended desktop;
v1.1.0 recovers USB after a DisplayPort-only unplug. Natively nothing drives DP: the boot stages never light it, so every register is
programmed from scratch. Gate: daily use with a monitor or a dock. Not on any login milestone, after B1b (zero-copy flips and the
display SMMU window) and B7's Type-C half (the DSP's port notifications decoded).

### 2. Hardware facts

Sources: the piano boot DT ("DT"); the Ubuntu piano kernel piano/dev 7f8d6bed (GPL, facts only): `drm/msm/dp/*`, the DPU 12.0
catalog `dpu_12_0_sm8750.h`, `phy-qcom-qmp-combo.c`, `dispcc-sm8750.c`, `pmic_glink_altmode.c`, `fsa4480.c`, `dwc3-qcom.c` ("msm",
"qmp", "glink"); `dpu.md` and `usb-host.md` for what is already established.

| Item | Value | Source | State |
|---|---|---|---|
| Controller | `displayport-controller@af54000`, `qcom,sm8750-dp` (driver data = sm8650's: controller 0, wide bus): ahb `af54000` (0x104), aux `af54200` (0xc0: HPD + AUX), link `af55000` (0x770), p0 `af56000` (0x9c), p1 `af57000` (MST, unused); MDSS hwirq 12 (MDSS = SPI 83); power domain MMCX; OPPs 270/540/810 MHz link = low_svs/svs_l1/nom; no SMMU stream of its own (it masters nothing) | DT, msm | verified (source); `status = okay` in the boot DT, nothing programmed: needs-boot |
| Endpoint | `data-lanes = <0 1 2 3>`, **`link-frequencies` 1.62/2.7/5.4 GHz: piano's stock limit is HBR2** ("stock limits the DP link clock to 540000 kHz") → at most 4 × 5.4 Gbit/s (17.28 Gbit/s of payload) | DT, Ubuntu dts K:b364e5a90e68 | verified |
| Graph | DPU INTF0 → DP → QMP DP input → connector SS port; DIO4485 on the connector's SBU port | DT | verified |
| DISPCC | AHB (6), DPTX0 AUX (16, TCXO 19.2 MHz, rcg 0x8234), LINK (19, src rcg 0x81e8 ← QMP `link_clk`), LINK_INTF (22, divider 0x8200), PIXEL0 (23, MND rcg 0x8204 ← QMP `vco_div_clk`), PIXEL1 (25, MST); branches 0x804c/0x8054/0x805c/0x8060/0x8064 | DT, dispcc-sm8750.c | verified (source) |
| Registers | aux: HPD_CTRL 0x00, HPD_INT_STATUS 0x04 (state b31:29), ACK 0x08, MASK 0x0c, REFTIMER 0x18, AUX_CTRL 0x30, AUX_DATA 0x34, AUX_TRANS_CTRL 0x38 (I2C 0x100, GO 0x200), AUX_STATUS 0x44; ahb: HW_VERSION 0x00 (major 31:28, minor 27:16, step 15:0; read once after a controller reset), SW_RESET 0x10, PHY_CTRL 0x14, INTR_STATUS 0x20/0x24/0x2c; link: MAINLINK_CTRL 0x00, STATE_CTRL 0x04 (TPS1..4 = b0..3, SEND_VIDEO b7, PUSH_IDLE b8), CONFIGURATION_CTRL 0x08 (lanes − 1 in 5:4), lane map 0x38, MAINLINK_READY 0x40; p0: TIMING_ENGINE_EN 0x10, INTF_CONFIG 0x14 | msm `dp_reg.h`, `dp_ctrl.c` | verified (source) |
| Clocked access | msm enables the core clocks (MDSS AHB + DPTX0 AUX) before any ahb/aux access, the link clocks (LINK + LINK_INTF) before the link block, PIXEL0 before p0; `msm_dp_snapshot` reads nothing while DP is off "to avoid crash due to unclocked access". The DPU's own snapshot (`dpu_kms_mdp_snapshot`) reads every CTL, LM and INTF (INTF0/3 included) with only the MDSS clocks on. AUX_DATA is the transaction FIFO (a read has an effect) | msm `dp_ctrl.c`, `dp_display.c`, `dpu_kms.c` | verified (source) |
| QMP DP part | v8 offsets: DP serdes +0x3000, TX A/B +0x3400/+0x3800, DP_PHY +0x3c00 (PD_CTL +0x18, MODE +0x1c, AUX_CFG0..9 +0x20..0x44); DP_COM (shared with USB3): PHY_MODE_CTRL +0 (b1 DP, b0 USB3), TYPEC_CTRL +0x10 (b1 software select, b0 reverse); AUX init PD_CTL 0x67, AUX_CFG = 00 13 a4 00 0a 26 0a 03 b7 03; rates 1.62/2.7/5.4/8.1 by serdes tables, VCO_DIV 1/1/2/0, vco_div_clk 810 MHz (RBR) / 1350 MHz; swing/pre-emphasis tables per rate band; supplies L2D 0.88 V, L3G 1.2 V; GDSC USB3_PHY. Read-only words (D1): DP_PHY REVISION_ID0..3 +0x00..0x0c, CFG +0x10, CFG_1 +0x14; sm8750's layout takes the v6 DP_PHY words VCO_DIV +0x70, AUX_INTERRUPT_STATUS +0xe0, STATUS +0xe4 (b0 tsync done, b1 PHY ready); DP serdes CMN_STATUS +0x2c8 (b0 freq done, b1 PLL locked), C_READY_STATUS +0x2f0 (b0); PD_CTL bits (1 = powered) PWRDN 0, PSR 1, AUX 2, LANE_0_1 3, LANE_2_3 4, PLL 5, CLAMP 6 (msm's power-off value 0x02) | qmp | verified (source) |
| Orientation | DP_COM TYPEC_CTRL reverse bit; DP_PHY MODE 0x4c reversed / 0x5c normal; with 2 DP lanes (pin D) the unused pair is powered down by orientation | qmp | verified (source) |
| DIO4485 | I2C3 (`i2c@a8c000`) 0x42: DP only (pins C/E) ENABLE 0xe0, SELECT 0x00 / 0x60 reversed; DP + USB (D/F) 0xf8, 0x18 / 0x78; USB 0x98, 0x18; SBU off + 35 µs before a change, 15 µs after | fsa4480.c | verified (source) |
| HPD | **from the DSP**, not a pin: PAN owner 0x800c, notification opcode 0x16 (SVID in opcode b31:16), payload @12 port, @13 orientation (0 normal, 1 reverse, else none), @14 mux (0 no connection, 1 USB3, 2 DP 4 lanes, 3 USB3 + DP, 4 tunnel), @15 reserved, @16 VID, @18 SVID (le16 each), @20 b5:0 pin assignment (0 none, 1 = A .. 6 = F), b6 HPD state, b7 IRQ_HPD (tunnelling: speed/cable bits), @28 reserved: exactly 32 bytes (Linux drops any other length); SVID DP with mux 0 = the safe state (an HPD-low report); enable = write request 0x15 cmd 0x10, ack = 0x15 cmd 0x11 arg port after every notification; `pan_ack` acks piano's two ports without a connector node (3 ports, 1 connector: `connector@0`, so port 0) | glink, DT, `usb-host.md` §2.3 | verified (source); PianoPower enables/acks PAN and, since 2026-11-11, hands each notification read-only to its port-event clients (PianoDp decodes) |
| Pin assignments | C, E: DP on four lanes, no USB 3 (USB 2 only): QMP "DP only", DIO4485 C/E words; D, F: two DP lanes + USB 3: QMP "USB3 + DP"; A, B (legacy): fsa4480 refuses them, msm's QMP mux takes any non-C/E DP state as USB3 + DP. At piano's HBR2 cap only four lanes carry 4K60 (12.8 of 17.28 Gbit/s; two lanes: 8.64, i.e. 1440p60 or 4K30): **4K60 needs pins C/E, and then USB 2 only** | qmp `qmp_combo_typec_mux_set`, fsa `fsa4480_set`, DT | verified (source) |
| USB in DP-only modes | pins C/E take all four lanes: USB3 is gone, USB2 continues with the UTMI clock as PIPE clock (QSCRATCH GENERAL_CFG +0x08), else the next xHCI reset times out (K:68d28640e1d1) | dwc3-qcom.c | verified (source) |
| DPU path | INTF0 `+0x34000` = DP (INTF3 `+0x37000` its MST pair); 6 CTLs, 8 LMs (pairs; **DSPP only on LM0–3**), PP0–7 (PP2/3 → MERGE_3D_1 `+0x4f000`), max mixer width 2560 (4K needs two LMs + MERGE_3D); the panel holds CTL0, LM0/1, PP0/1, MERGE_3D_0, DSC; INTF0 underrun/vsync = TOP0 bits 24/25 | catalog, `dpu.md` §2 | verified (source); the panel's allocation: needs-boot (B1a) |
| SMMU | all MDSS fetch uses stream 0x800 (`iommus = <0x800 0x2>`): an external display's pipes use **the same bank as the panel**, i.e. B1b's windows | DT, `dpu.md` §4.2 | verified |
| Bandwidth | MDSS interconnects `mdp0-mem` (MDP → EBI1) and `cpu-cfg`; no `mdp1-mem` on piano; 4K60 ARGB fetch ≈ 2.0 GB/s on top of the panel's 3.28 | DT | verified (DT); the vote path natively: open |

### 3. Ubuntu as the specification

- **Bring-up** (`dp_display.c` plug, `dp_ctrl.c`, `dp_aux.c`, `dp_panel.c`, `dp_link.c`): plug → runtime PM on → AUX on → PHY init (DP
  mode, orientation) → DPCD receiver caps (0x000–0x00f, LTTPR) → EDID over I2C-over-AUX (address 0x50, 128-byte blocks) → link
  training → stream. Training: CONFIGURATION_CTRL, DPCD 0x107/0x108 (downspread, 8b/10b), per LTTPR then sink; TPS1 with scrambling
  off (≤ 4 tries at a swing level, the counter reset when the swing changes, fail at swing 3), then TPS4/3/2 by sink capability
  (≤ 6 tries), swing ≤ 3 and pre-emphasis ≤ 3 − swing, using the largest requests across active lanes. CR failure lowers the rate
  (8.1 → 5.4 → 2.7 → 1.62) and halves the lanes at RBR. EQ failure halves the lanes, or lowers the rate if CR was lost. The
  reference driver makes at most four attempts.
  Stream: MSA and TU parameters, STATE_CTRL = SEND_VIDEO, READY_FOR_VIDEO within 500 ms.
- **Ubuntu's own fixes** (behaviour to keep): HPD state updates serialised (K:e48b1df708c6); no "trained" after a reinit
  (K:ed4c4df5093c); PHY powered off before it is torn down, only taken link resources released (K:6ccaa73e98d1, K:bb5b7685c75c); one
  runtime PM reference per plugged state, link caps reset on every DPCD read, PHY power-on and DPCD status returns checked
  (K:e0809dab97a5, K:6d3ee7df5868, K:095e64bebff3); DIO4485 and altmode route failures honoured (K:93dcfedee755).
- **Open in Ubuntu**: DP (and the hub) after resume: the DP link clock fails to enable (device.md issue #21). Natively: unplug the
  stream before s2idle and re-train on wake; never carry DP across a sleep at first.

### 4. Design

**4.1 Owners.** A new kext **PianoDp** owns the DP controller, the DP half of the QMP PHY and the DIO4485's DP states. **PianoDpu**
owns every DPU register (dpu.md §4.1) and grows an "external path" API. **PianoPower** owns the DSP and hands PianoDp each port
event through the DSP client contract (`package/include/PianoAdspContract.h` "USB-C port events": `piano_port_events` /
`piano_port_seen`, next to its channels and QRTR ports; **built 2026-11-11** as a read-only fan-out in a new file,
`package/PianoPower/PortEvents.c`, with one hook where PianoMca.c's codec takes a notification). Under the contract's rules: called on
PianoPower's thread (`piano-power`, which runs the charger), after the acknowledgement is queued, the bytes as received; the client
copies the event and wakes its own thread; PianoDp is listed after PianoPower. The decoding is the client's (`package/PianoDp/DpPort.h`),
PianoPower stays the only one that sends anything to the port owner. The combo PHY's shared
DP_COM block (mode, orientation, reset, power-down) gets **one** owner shared by PianoUsbHost's USB3 mode (B7 H7) and PianoDp: a small
header-level "combo PHY" state machine in PianoUsbHost that PianoDp calls (mode USB3 / USB3+DP / DP, orientation), so a mode change
never races. NativeGopDisplay grows the second IOMFB instance (4.5).

**4.2 HPD and the port.** On a DP SVID notification: orientation → DIO4485 SELECT (SBU → AUX lanes) → DP_COM mode by the pin
assignment (C/E: DP only, and PianoDwc3/PianoUsbHost's UTMI-as-PIPE; D/F: USB3 + DP 2 lanes) → PianoDp's plug. HPD state 1 → plug
(4.3), 0 → unplug, IRQ_HPD → read DPCD 0x200–0x205 (sink count, IRQ vector, lane status) and re-train if CR/EQ/symbol lock was lost.
Every notification is acked (PianoPower already does). Serialised on one work thread (Ubuntu's K:e48b1df708c6 race).

**4.3 Link.** PHY: GDSC + aux/com_aux/ref clocks (GCC, PianoUsbHost's checks), DP_COM mode, AUX init (§2 values), DISPCC AUX clock;
AUX transactions through AUX_DATA/AUX_TRANS_CTRL (16-byte native AUX, I2C-over-AUX for EDID, DDC segment pointer 0x30 for blocks
above 1); training as §3 with the serdes table of the chosen rate, VCO_DIV, DISPCC LINK rcg parent = QMP link clock (its frequency
is the rate / 10), swing tables. The rate is capped at HBR2 (DT). **Lanes**: pin C/E → 4 (4K60 8 bpc RGB: 533.25 MHz × 24 = 12.8
Gbit/s < 17.28); pin D → 2 (8.64 Gbit/s: 4K30 or 1440p60 at most); mode choice from EDID against that budget.

**4.4 Stream and the DPU's second path.** From EDID the preferred mode that fits the link: DISPCC PIXEL0 MND from `vco_div_clk`
(1350 MHz at HBR2) to the pixel clock (wide bus: INTF0 runs at pixel / 2); INTF0 timing from scratch (dpu.md's INTF fields); MSA +
TU programming; CTL1 (video mode, INTF0 active), LM2 (+ LM3 and MERGE_3D_1 above 2560 wide), PP2/PP3, one DMA pipe (multirect for
the two halves) or VIG2/VIG3 (QSEED for a scaled mirror), DSPP2/3 only for Night Light on the external display (optional). Fetch
addresses from B1b's SMMU window allocator on stream 0x800 (a 4K ARGB surface is 33.2 MB: one 32 MiB-window slot of 8100 pages just
fits; a 5K surface would need two slots). Vblank: TOP0 bit 25 (INTF0 vsync), the same SPI 83 dispatcher B1b adds. MDP clock and
MMCX corner: the panel's 120 Hz path plus a 4K60 path may need a higher MDP clock than ABL left (B1a measures the current one);
DDR: +2 GB/s needs a bus vote (open: RPMh BCM path natively).

**4.5 The macOS side.** Facts from `native-gop-display.md` §2: WindowServer's IOMobileFramebuffer.framework finds the
`paravirtualizedgraphics,gpu` arm-io node, sums the `DisplayPortCount` of its `AppleParavirtGPU` services and waits for that many
IOMobileFramebuffer services; NativeGopDisplay is one `IOMobileFramebufferLegacy` subclass (27.0.1 ABI generated at build time)
that reports one timing and `hotPlug_notify(1)`. Design: `DisplayPortCount = 2` on the nub; **a second NativeGopDisplay instance**
(the same class, a second matching category, a "DPU flip" backend instead of the GOP copy: there is no GOP framebuffer for DP, and
even a CPU copy needs the SMMU window because XNU's RAM is above 4 GiB; for D7 a leaf class of its own, so the drivers that look the
panel's display up by class name keep finding the panel) that starts **disconnected** (`hotPlug_notify(0)`) and on
PianoDp's "link up" publishes the EDID modes as its timings and the EDID (manufacturer, product, physical size) as display
attributes, then `hotPlug_notify(1)`; unplug → `hotPlug_notify(0)`, pipes parked. Swaps of that instance go to PianoDpu's external
flip. Whether WindowServer turns a paravirt-type IOMFB's hot-plug into an extended desktop is **unknown** (the VM's displays are
fixed at boot): D6 below tests it before any DP code exists (built 2026-11-11, §8.1: the second instance with a RAM surface where the
"DPU flip" backend will be, its own match category and UUID, `hotPlug_notify` on a timer). Fallback if it does not: a **hardware mirror** (D5b): the external path
scans the panel's current surface through a VIG pipe's scaler, no macOS change at all; or, last, two displays fixed from boot (the
external one dark until plugged).

**4.6 Power.** DP lit ≈ the QMP PHY + DP controller + a second DPU path + its DDR traffic: *inferred* 0.4–0.8 W at 4K60; nothing when
unplugged (PHY powered down, DISPCC DP clocks off, CTL1 idle). Unplug before s2idle (§3 open issue).

### 5. Dependencies

- **B1b** (hard): the SMMU bank of stream 0x800 reprogrammed in place with IOVA windows, the flip path and vblank IRQ; B1a's
  allocation of CTL/LM/PP/MERGE_3D on the panel.
- **B7** (hard): H2 (PAN payload decoded in PianoPower), the combo PHY owner, the UTMI-as-PIPE switch for pins C/E, the role lock
  (K:9834284b801f: Type-C clock updates share the dwc3 role lock); the DSP up (PianoPower level 2 healthy).
- I2C to the DIO4485 (QUP1 SE3 pins gpio44/45: bit-banged as PianoBacklight's `BitI2c.h`, or a GENI I2C helper).
- An RPMh/ICC path for the MMCX corner and the DDR bandwidth vote (shared need with B10 video, B11 camera).

### 6. Boot args

Built (2026-11-11). The table shows the arguments; the installed defaults since 2026-12-06 are `piano-dp=2`, `piano-dp-train=1`,
`piano-dp-live=1` and `piano-dp-stream=2` (desktop), with `piano-dpu-dp=1` and `piano-dpu-smmu=3` on PianoDpu; `piano-dp=0` turns the
service away in probe(). The run-time switches are the arbiter's (`machdep.piano_usbc.*`, the dock concurrency section):

| Arg | Default | Effect |
|---|---|---|
| `piano-dp=1` | 0 | Read-only D1 survey and D2 port events, which require `piano-power=2`. |
| `piano-dp-train=1` | 0 | D3 DPCD and EDID discovery and SST link training. Requires `piano-dp>1` and `piano-dp-live=1`. |
| `piano-dp-live=1` | 0 | Arm the Phase 2A board provider in the isolated profile. Requires fake display and system sleep off, `piano-usb<2`, `piano-usbhost<5`, and zero USB host handoff and UOR. |
| `piano-dp-survey=0` | 1 | Skip the survey. At level 1 this leaves D2/D6 without DP MMIO. |
| `piano-dp-raw=N` | 16 | the bytes of the first N port notifications logged (0..1000) |
| `piano-dp-delay=S` | 0 | wait S s before the survey |
| `piano-dp-fake=S` | 0 | **D6** (NativeGopDisplay, with `piano-dp>=1`): the nub reports 2 display ports, a second display backed by RAM starts disconnected and is hot-plugged S s after its start (1..3600) |
| `piano-dp-fake-boot=1` | 0 | D6: the second display connected from its start instead (the "fixed from boot" fallback) |
| `piano-dp-fake-unplug=U` | 0 | D6: then unplug and plug again every U s (5..3600) |
| `piano-dp-fake-cycles=N` | 1 | D6 with U: N plugs in all (1..50), ending plugged |
| `piano-dp-fake-mode=WxH@Hz` | 1920x1080@60 | D6: its one timing (640..3840 × 480..2160, 24..120 Hz, W even) |
| `piano-dp-fake-mm=WxH` | 527x296 | D6: its physical size in mm (a 24-inch 16:9 monitor) |
| `piano-dp-fake-primary=N` | 0 | D6: its `primary` property (the panel's is 0; 1 is the variant to try if D6a fails) |

Planned beyond D3: test pattern, mirror, extended; `piano-dp-rate=1620|2700|5400`
(cap below HBR2), `piano-dp-lanes=1|2|4`, `piano-dp-mode=WxH@Hz` (override EDID).

### 7. Kernel collection

Built: `package/PianoDp` (`PianoDp.cpp`; portable `DpHw.h`, `DpSurvey.h`, `DpPort.h`, `DpFake.h`; `tests/dp_host.cpp`),
`tooling/k27/build-native-piano-dp.sh` (host tests, a store check of the portable headers and of the kext source, the objects, the
import check: PianoPower's `piano_port_*` / `piano_adsp_health` come from PianoPower), `tooling/k27/kext/PianoDp.json` (library
`com.unixnu.driver.PianoPower`), in `configs/k27-native-kexts.txt` after PianoPower. PianoPower gains `PortEvents.c` (+ its host test
`tests/port_events_host.cpp` in `build-native-piano-power.sh`); NativeGopDisplay gains D6 (the personality `NativeGopDisplayExternal` in
`NativeGopDisplay.json`, the vtable check unchanged). Linked 2026-11-11: PianoDp ≈ 30 KB of code and strings, 2.7 KB `__DATA,__const`
(its vtable), 1.2 KB `__bss` (the page table).

The kext object build generates the PHY headers and compiles `DpComboPhy.cpp` and `DpAuxEngine.cpp` with the survey. The
arbiter owns the route from acquisition to restore. It restores the saved DIO4485 configuration. In C/E it also restores the saved PIPE selection before releasing the USB owner.
In D/F it leaves QSCRATCH alone. The provider supplies shared-resource votes, clock readiness and the DIO4485 bus lease. The
engine stops mainlink and AUX before powering off the DP PHY and dropping its votes. If a shared restore fails, the lease stays
held for a retry. P0 timing (`DpSm8750::startStream`: DISPCC PIXEL0, the P0 and link stream words) and the DPU scanout
(`PianoDpu/DpuDpKernel.cpp` and `DpuExternal.h`: INTF_0, CTL1, LM4/LM5, MERGE_3D_2, DMA0-DMA2, the surface windows) are built.
[Combo-PHY contract](../../package/PianoDp/DpComboPhy.h) · [Native object build](../../tooling/k27/build-native-piano-dp.sh)

For D3/D4 the boot-lifetime SM8750 provider uses the latest admitted port 0 PAN independently of the diagnostic ring. Pending
IRQs survive repeated HPD highs on that route. PianoPower revokes the witness on receipt of a route edge, and admission requires
a committed UCSI status requested after the PAN was delivered. The ticket checks the PAN generation, PianoPower's connector epoch,
committed UCSI status and GPIO61 during AUX and training-ready polls. Teardown parks mainlink, stops AUX and restores the shared
route. DP clock branches must halt before the provider restores their sources. The provider borrows the enabled MDSS AHB clock
and keeps the MMCX vote at or above the panel's NOM_L1 floor. The worker retries restoration up to three times at 100 ms intervals.
The service logs the trained link and first admitted RGB8 timing when one fits.
[D3 service](../../package/PianoDp/PianoDp.cpp) · [AUX engine](../../package/PianoDp/DpAuxEngine.cpp)

The trainer reads the base and advertised extended DPCD receiver caps. It starts at the highest rate and lane count allowed by the
source, sink and pin assignment. On CR or EQ failure it tries lower rates down to RBR before halving the lane count and restarting
at the highest permitted rate. Each attempt starts at zero swing and pre-emphasis. CR polls up to five times at each voltage swing,
including when pre-emphasis changes or the sink returns to a previous swing. A failed poll at maximum swing ends CR. EQ polls up
to five times and requires CR, channel EQ and symbol lock on every active lane, plus interlane alignment. Both phases take the
largest swing and pre-emphasis requests across the active lanes and clamp the pair to `swing + pre-emphasis <= 3`. HPD loss
aborts training and parks the source pattern without further sink transactions. [Training and stream model](../../package/PianoDp/DpLinkTrain.h) · [Upstream facts and source pins](../../package/PianoDp/UPSTREAM)

The QMP lookup uses the manifest-generated v6 drive matrices at RBR/HBR and the v5 matrices at HBR2/HBR3. The host runner tests
every legal drive pair, the per-rate serdes selection and fallback across 1, 2 and 4 lanes. HBR3 is exercised by explicitly
raising the source cap in synthetic tests. Native training, PHY lookup and timing admission default to Piano's DT cap of HBR2.
[PHY lookup](../../package/PianoDp/DpQmpPhy.h) · [QMP data provenance](../../data/dp/README.md) · [Host runner](../../package/PianoDp/tests/run-dp-host.sh)

The hotplug model consumes serialized HPD events for one SST sink. A branch must report one downstream sink before the model
reads EDID. An active IRQ records the service vector and checks the sink count, downstream-change flag and trained lanes. A lost lock gets 200 ms
and an absent sink 1500 ms to come back, sampled every 100 ms on the worker; a locked stream stays up while the downstream EDID is
unreadable. An EDID is used up to its last verified block.
Loss of lane lock or alignment triggers a fresh probe and training. A change behind an occupied branch refreshes EDID, and an
empty or multi-sink branch parks the stream. The model retries each 16-byte EDID read up to four attempts total on DEFER or
timeout. The adapter owns stream, PHY and AUX cleanup. [Hotplug model](../../package/PianoDp/DpHotplug.h)

The EDID parser checks the declared block count and every 128-byte checksum, including CTA-861 extensions. It decodes CTA SVDs
and audio flags, HDMI VSDB video codes, and DisplayID Type I and VII timings and tile topology. As in Linux `drm_displayid.c`,
a DisplayID section may declare its whole payload and zero-fill it (a zero remainder shorter than a block header ends it), carry
any product type, and follow another section that announced no continuation. The timing builder returns up to
16 distinct progressive RGB 8 bpc timings in detailed-timing order followed by video-code order. It filters out 4:2:0-only
entries and multi-tile displays, and applies the 3840×2160 raster and 594 MHz pixel-clock limits. CTA UHD60 (VIC 97/107) uses
594 MHz × 24 bits = 14.256 Gbit/s. Four HBR2 lanes supply 17.28 Gbit/s before the two-symbol reserve per 64-symbol TU. Two HBR3
lanes supply only 12.96 Gbit/s even before that reserve. The host suite verifies CTA UHD60 on four HBR2 and HBR3 lanes,
1080p60 on two HBR lanes, and rejection of corrupt blocks, 8K60 and over-budget timings. All six DP binaries build with
`-Wall -Wextra -Werror` and ASan/UBSan. The read-only level 1 survey defaults off and issues zero MMIO stores.
[EDID model](../../package/PianoDp/DpEdid.h) · [External timing builder](../../package/PianoDp/DpExternalModes.h) · [Mode and training fixture](../../package/PianoDp/tests/dp_d0_host.cpp)

### 8. Ladder and effort (RAM boots, owner present with a monitor and a USB-C/DP cable or dock)

Status 2026-12-07: D0–D8 are built and host-tested (the rows below are the 2026-11-11 plan with its effort estimates); none of the
hardware rows has run. D6's macOS adoption was proven on the tablet with the RAM display (dp-fake1). The next step is the attended
session in the [Fix-image gate](#fix-image-gate).

| Step | What | Pass | Effort |
|---|---|---|---|
| D0 | offline register map, decoders, EDID/CTA, link budget, AUX/DPCD training model, MSA/TU | DP host suite passes under ASan/UBSan | completed offline |
| D1 | survey (`piano-dp=1`, read only, **unattended**): the DP gates, the controller and PHY when clocked, the DPU's DP side | the survey lines through `survey done`, no stall or reset; the gates and the DPU verdict as found | built; 1 boot |
| D2 | port events (`piano-dp=1`, PianoPower level 2, read only, **attended**): plug a monitor both ways, with a dock | orientation/mux/pin/HPD per plug match Ubuntu's | built; 1 session |
| D3 | DIO4485, DP_COM and AUX in both plug orientations | DPCD caps and checksummed EDID on 2- and 4-lane routes | Native provider built, needs live qualification |
| D4 | SST link training up to HBR2 | CR/EQ and alignment at the reported rate and lane count | Register engine built, needs live qualification |
| D5 | 1080p60 test pattern from a kernel buffer, then mirror through a VIG pipe | visible advancing frames and panel continuity | 1–2 weeks |
| D6 | macOS: a second NativeGopDisplay instance with a fake connected 1080p display (no DP) | Settings shows two displays, windows move across (unattended: the second display's swaps and thumbnails) | built; 1–4 boots (independent of D1–D5) |
| D7 | extended desktop on DP: EDID modes, hot-plug → `hotPlug_notify` | arrange, plug/unplug 20× without a hang | 1–2 weeks |
| D8 | 4K60 (two LMs + MERGE_3D_1, pins C/E, USB2 continues), clocks and DDR vote | 3840×2160@60 stable 30 min, USB keyboard still works | 1 week |
| D9 | robustness: teardown order, unplug while streaming, USB back after unplug (v1.1.0), s2idle with/without DP | no reset, USB3 back after a DP-only unplug | 1 week |

**Verdict:** feasible on the hardware side (Ubuntu proved every piece; nothing needs firmware or a vendor blob); the macOS-side
extended desktop is the real unknown (D6 settles it early and cheaply). Total ≈ **9–13 weeks** of work after B1b and B7 H2, about
half of it attended. A mirror (D0–D5) is ≈ 5–7 weeks and needs no macOS change.

#### 8.1 The first slices as built (2026-11-11, offline: host-tested and linked, not run)

**D1, the survey** (`piano-dp=1`; `package/PianoDp/DpSurvey.h`, every access a load, no store in the file or in the kext). Order and
gates: PianoDpu's display gate (GCC display AHB → DISPCC; MDSS GDSC, AHB, MDP); DISPCC's DP branches and RCGs (only DISPCC's own
gate: GCC display AHB); the controller as msm clocks it: ahb + aux only with the MDSS gate open **and** DPTX0 AUX on, link only with
LINK + LINK_INTF on too, p0 only with PIXEL0 on too, AUX_DATA and HPD_INT_ACK never, p1 (MST) never; the QMP PHY by PianoUsbHost's
rule (USB3_PHY_GDSC on, aux and com_aux on): DP_COM, the USB3 PCS words, the DP half's revision/CFG/PD_CTL/MODE/AUX_CFG0..9 (as
found, logged, not used)/VCO_DIV/STATUS and the DP serdes status; with the MDSS gate open the DPU's DP side: every CTL (the panel's
path from INTF1/INTF2), every LM, MERGE_3D 0..3, INTF0 and INTF3, TOP's interface and interrupt words, then the verdict (a free CTL
from CTL1, the LM pair from LM2/LM3, MERGE_3D_1, INTF0: "the 4K path is available" or what is taken); the TLMM words of gpio61
(orientation) and gpio44/45 (the DIO4485's bus; the DIO4485 itself is not read: an I2C read takes the pins). Expected on a native
boot (needs-boot where marked):

```
PianoDp: start: piano-dp=1: read only: the D1 survey (...), then the port events (D2: needs piano-power=2, whose DSP sends them); nothing is written
PianoDp: stage 1: D1 survey (read only; every block behind its clock gate)
PianoDp: gate: MDSS powered, AHB and MDP clocks on (gcc disp ahb ..., dispcc mdss gdsc 8....... ahb ... mdp ...)
PianoDp: dispcc dp branches: aux 8....... (off) link 8....... (off) link_intf ... (off) pixel0 ... (off) ...      <- expected: ABL never lit DP
PianoDp: dispcc dp rcgs: aux .../... (root on|off, source N, half-divider N) link ... pixel0 ... (M N D) pixel1 ... link divider ...
PianoDp: dp controller: DPTX0 AUX clock off (the controller's core clocks): not read (nothing natively lights DP)
PianoDp: qmp: not read (the PHY's power domain or its aux/com_aux clock is off: ...)    | or: qmp dp_com: mode ... (USB3 only) ...  (needs-boot, §10.4)
PianoDp: dpu top: ...; dpu ctl0: ... intf 0x6, lm 0x3 ...; dpu ctl1: ... (free); dpu lmN: ...; dpu merge_3d: ...
PianoDp: dpu intf0 (DP): en 00000000 (timing engine off), ...; dpu intf3 (DP MST): ...
PianoDp: dpu: the panel's path is ctlN (intf 0x6, lm ..., merge_3d ...); busy: ...                                      (needs-boot, B1a)
PianoDp: dpu verdict: ctl1, lm2/lm3, merge_3d 1 and intf0 appear idle in the snapshot
PianoDp: pins: gpio61 (Type-C orientation) cfg ... io ...: in N (...), pull ...; gpio44/gpio45 (DIO4485 I2C) function N/N, in N/N; ...
PianoDp: summary: dp not clocked; qmp ...; panel ctlN lm ...; dp ctl1 lm pair 1 merge_3d1 free intf0 free
PianoDp: survey done: N MMIO loads, 0 stores; N pages mapped, 0 map failures
```

**D2, the port events** (`piano-dp=1` with `piano-power=2`; `DpPort.h`). PianoPower's new fan-out (`PortEvents.c`, one hook after its
codec took a notification and queued the acknowledgement) hands each notification's bytes to PianoDp on PianoPower's thread; PianoDp
copies it into a 16-entry ring and wakes its own thread, which sleeps otherwise (no polling; one status line 3 minutes in when nothing
came). Decoded as Linux does (through the route byte @20 at least, the reserved tail is optional; port < 3, SVID from the opcode word) and run through a per-port state machine; each
change is one line, plus the raw bytes of the first `piano-dp-raw` (16) notifications. A plug's would-be writes are logged as a plan
(the DIO4485 words, the QMP mode, the lanes and the standard modes they carry at HBR2), nothing is written. The first HPD high
re-reads the survey's gates (still read only) to show that nothing lit the path. Expected per event:

```
PianoPower: mca: USB-C port notification (port 0): acknowledged
PianoDp: event #N: 32 bytes: 0c800000 02000000 1600 01ff 00010300 0000 01ff ...                       (the bytes as received)
PianoDp: port 0: SVID 0xff01 DisplayPort, mux 3 (USB3 + DP), orientation reverse, pin D, HPD high, IRQ_HPD 0 (vid ..., payload svid 0xff01, ext 44)
PianoDp: port 0: attach (USB3 + DP, reverse)
PianoDp: port 0: DisplayPort alt mode entered: pin D (2 lanes + USB 3)
PianoDp: port 0: plan (nothing written at level 1): DIO4485 enable 0xf8 select 0x78, QMP USB3 + DP (2 lanes), DP 2 lanes; at HBR2 8 bpc: 2560x1440@60, 3840x2160@30, 1920x1080@60
PianoDp: port 0: HPD high: a sink is there (plug 1); level 2 (not built) would read DPCD and EDID, level 3 train
PianoDp: after the first HPD high, read again: dispcc dp aux off link off pixel0 off; dp controller not clocked; qmp ...; intf0 off
PianoDp: port 0: IRQ_HPD: the sink asks for attention (...)  |  HPD low: unplug 1 (...)  |  DisplayPort alt mode left (...)  |  detach
PianoDp: port 0: orientation normal -> reverse  |  pin assignment C -> D (...)  |  mux ... -> ...  |  no change (a repeat)
PianoDp: port 0: pin A is not driven (...)  |  pin C (4 lanes) does not match mux USB3 + DP      (flags worth a note in the run's record)
```

The registry gets `piano-dp-port0` (attached/DisplayPort/detached, mux, orientation, pin, HPD, counts) and `piano-dp-survey`.

**D6, the fake second display** (NativeGopDisplay with `piano-dp=1` and `piano-dp-fake=S` or `piano-dp-fake-boot=1`; `DpFake.h`). The
nub reports `DisplayPortCount = 2`; the personality `NativeGopDisplayExternal` (own match category, `NativeGopDisplayRole`
"piano-dp-fake") makes a second instance of the same class on the same nub; its probe refuses silently without the arguments. It maps
no framebuffer: a RAM surface (1920x1080x4 by default, 8.3 MB) takes its copies, from which its statistics and thumbnails come. Its
own timing (the same CVT-RB-style blanking), size (527x296 mm), `IOMFBUUID` (`4E474F50-4449-5350-0001-0000000000D6`) and product
(`PianoDp test display`, product 0xd6); none of the panel's callouts (backlight, PianoDpu), no refresh copies, the boot console left
alone. `hotPlug_notify(0)` at its start (1 with `-boot`), then a work-loop timer walks the schedule (plug at S, then with `-unplug=U`
alternately every U s, `-cycles` plugs, ending plugged); its VBL timer stops while it is unplugged. If its start fails, the nub's count
goes back to 1. No register, no DMA, no hardware. It publishes no `piano-display-power` (that property and its messages are the
panel's). Caveat: PianoBacklight, PianoKeyboard, PianoPolicy, PianoSensors and PianoTouch find the panel's display by the class
name `NativeGopDisplay`, which the second instance shares, so with D6 armed such a lookup may return it; the D6 images run none of
them (and D7's real external display gets a class of its own, §4.5). Its lines say `NativeGopDisplay-ext:` (the panel's are
unchanged), so `boot-timeline.py`'s login-frame match stays the panel's:

```
NativeGopDisplay: AppleParavirtGPU nub on gop-display, 2 display ports (piano-dp-fake: the second is D6's RAM-backed test display)
NativeGopDisplay-ext: probe on AppleParavirtGPU (ADT gop-display): taking it
NativeGopDisplay-ext: D6 (piano-dp-fake): a second display 1920x1080@60, 527x296 mm, primary 0, disconnected until its plug timer; RAM-backed, no hardware touched
NativeGopDisplay-ext: D6: drivers that look NativeGopDisplay up by class may find this instance: test it without them
NativeGopDisplay-ext: RAM surface 1920x1080 row 7680 (8294400 bytes): frames are copied there and never scanned out
NativeGopDisplay-ext: display attributes published (one 1920x1080@60 timing, 8-bit SDR sRGB)
NativeGopDisplay-ext: hardware started (VBL timer 60 Hz while connected, power states registered, hot plug 0; plugged in 180 s)
NativeGopDisplay-ext: started, display 1920x1080 at 60 Hz, 527x296 mm, no refresh copies, thumbnail every 30 s (at most 8, 0: no limit)
NativeGopDisplay-ext: hot plug 1, 180 s after the start (piano-dp-fake: connection 1 of 1); the schedule is done
NativeGopDisplay-ext: display on                                     <- WindowServer powered the second display
NativeGopDisplay-ext: first swap submitted / first frame (swap N): WindowServer draws on the second display
NativeGopDisplay-ext: thumb frame N: 1920x1080 'BGRA', P% non-black, ...  + 27 thumbnail rows      <- the screenshot check
NativeGopDisplay-ext: N swaps submitted, N shown, ...                                                (every ~10 s while swaps arrive)
```

What answers §10.1: **extended** = after the plug, `display on` and swaps on the `-ext` instance with a non-black thumbnail (the
desktop picture or a window; the panel's thumbnails of the same run for comparison); **ignored** = `hot plug 1` and no `display on`/swap on `-ext`
while the panel's swaps go on; **broken** = WindowServer restarts (a second `display on` of the panel, `first swap submitted` again) or
a panic. `PianoDp: D6 fake display (...)` repeats the configuration in PianoDp's log.

#### 8.2 The batched tablet test list

The release proof checks the installed DisplayPort path and USB return during an attended dock and sink session.

### 9. Fallback

Without `piano-dp` nothing is touched; the port stays USB (PianoDwc3 / PianoUsbHost). Any failure parks the external path (CTL1 off,
PHY down, DIO4485 back to USB) and leaves the panel untouched; the panel path never depends on DP. As built: PianoDp declines in
probe() without `piano-dp` (no thread, no mapping, no client registration); PianoPower's fan-out costs one atomic load per port
notification without a client; NativeGopDisplay's second personality refuses silently without D6's arguments, the nub reports one
display port and the panel's lines are what they were; a D6 display that cannot start puts the nub back to one port.

### 10. Open questions

1. Does WindowServer accept a hot-plugged second paravirt-type IOMFB as an extended display? → **yes on hardware** (dp-fake1,
   2026-11-21: five hot-plugs, every plug extended the desktop, same WindowServer). Open: the same through the physical DP head.
2. The panel's DPU allocation (which CTL/LM/PP/MERGE_3D/DSC are free) → B1a.
3. MDP clock and MMCX corner with both paths lit; who votes them natively (DISPCC RCG + RPMh) → D8.
4. The QMP PHY's state after the boot stages (USB3 mode? powered?) → B7 H1 survey.
5. Does the DSP send PAN notifications without UCSI being set up (Ubuntu runs both)? → D2 (§8.2 boot 6; PianoPower only reads the
   UCSI buffer once).
6. DP audio: built and host-tested, not run on a tablet. PianoDp offers a stream's sound (`DpSoundClient.h`) when the EDID says the
   sink plays stereo PCM at 48 kHz; PianoAudio publishes a HAL device for it and runs a DSP graph into module `0x07001069`
   (`AudioDisplay.h`). A stream, its link and its clocks stop only after the DSP confirmed that this graph is closed.
7. Is the DSP's notification exactly Linux's 32-byte `usbc_notify`, and does the header's SVID match the copy at @18? → D2 (the raw
   bytes of the first 16 notifications are logged; a different length is logged as "not decoded").
8. In pins C/E fsa4480 turns the DIO4485's USB switch off, yet USB 2 continued under Ubuntu in DP-only mode (K:68d28640e1d1): do
   piano's D+/D- pass through the DIO4485 at all? → the USB-only words come first at level 2, and D8's "USB keyboard still works".
9. What does WindowServer take `primary` to mean on a second paravirt-type display (an index, or a flag)? → D6 boots 2 and 4.

### 11. Licence note

The msm DP/DPU drivers, the QMP combo PHY, DISPCC, pmic_glink_altmode, fsa4480 and dwc3-qcom (GPL-2.0) supply the register
and sequencing facts used in the design. Under the owner's **2026-11-12** decision, `data/dp/` holds the extracted QMP
DP tuning data in the project's own format with the pinned kernel commit and source file hashes. It contains the common serdes table,
four rate tables, shared TX writes, ten AUX init values and four swing and pre-emphasis matrices. HBR3 is present in the
SM8750 data and piano's DT caps the link at HBR2. The host test checks the manifest and compiles a consumer of the generated header.
The extraction carries no Linux functions, comments or C structures. [Owner decision](../BACKLOG-hardware.md#4-owner-decisions) · [Data and provenance](../../data/dp/README.md)

D1 reads and logs the existing AUX_CFG0..9 as part of its read-only survey. D6 uses the IOMFB ABI NativeGopDisplay already
generates from the framework behaviour observed in the VM. The provenance of these slices is recorded in
[`package/PianoDp/UPSTREAM`](../../package/PianoDp/UPSTREAM).
