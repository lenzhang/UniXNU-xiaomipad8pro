# PianoUsbHost

The one owner of piano's USB-C port under native macOS, and the port's USB host mode: a drive, a hub, a dock, a keyboard or a network
adapter on the port works, at USB 3 speed where the partner has it, with a display on the same connector, and the tablet's debug
gadget (`package/PianoDwc3`) comes back on the same cable when the partner is a computer again.

One thread follows the DSP's port notifications and the connector status PianoPower commits. Each pass takes the facts and then, in this
order: sets the DIO4485 (what the SBU pair carries) and answers the firmware, runs the display's pass (`package/include/PianoUsbcPort.h`),
starts or ends the USB session.

- **Host while the partner is a peripheral or a hub, or powers us as a dock.** The controller is borrowed from PianoDwc3
  (`UsbHandoff.h`), switched to host mode, and Apple's own xHCI driver runs it through `package/PianoXhciHost`. A session has no lifetime.
  It ends at an unplug UCSI confirms (counted at its commit, `UsbcPresence.h`), at a data-role change, or for the display's lanes.
- **USB 3 beside DisplayPort.** The QMP combo PHY has two halves with one lane map (`gpl-2.0-only/ComboPhy.h`): a two-lane display and
  USB 3 share it; a four-lane display has all lanes, and USB runs at high speed.
- **Sleep.** The display's pass goes down first, then the port answers the power tree; PianoDwc3 is its power parent and stops the
  PHY's clocks after that. The session stays, and its controller starts afresh at the wake (PianoXhciHost slot 260).
- **What a session leaves** for a report: `piano-usbhost-port` (partner, pins, who has the controller) and `piano-usbhost-last-loan`.

| File | What |
|---|---|
| `PianoUsbHost.cpp` | the service, the port's thread, the hand-off with PianoDwc3, the host session, the nub and its interrupt 0 |
| `PortNotification.h` | the DSP's port notification, what the pins carry by it, and the display's counters |
| `PortRole.h` | who has the controller: the session's rules, and the presence word |
| `Ucsi.h` | GET_CONNECTOR_STATUS as PianoPower hands it over |
| `Dio4485.h` | the SBU switch on its I2C bus (QUP1 SE3): the route, and the USB 2 pair left alone |
| `gpl-2.0-only/ComboPhy.h` | the QMP combo PHY: common power-up, lane map, the USB 3 half (GPL-2.0-only, Linux's order and bounds) |
| `Eusb2Repeater.h` | the board's host tuning of the eUSB2 repeater, and what it changes given back |
| `XhciHost.h` | the DWC3's two roles and the confirmed xHCI stop |
| `NubInterrupt.h` | interrupt source 0 across Apple's registrations and two sessions |
| `UsbPoll.h` | the poll fallback's cadence: 1 ms active, 25 ms with an empty port, 4 ms with a connected idle port |
| `PortPowerHold.h` | Apple's ports stay up under their devices while a session lives |
| `HostTrace.h` | the steps of the session, for the registry |
| `SmmuIdentity.h` | stream 0x40's identity map (PianoDwc3 owns it) |
| `UsbHostHw.h`, `UsbHostSurvey.h` | registers, tables and decoders with their sources |
| `Mmio.h` | the driver's register accesses; the replay's stand-in of the same name takes its place |
| `tests/` | host tests of each part, and `tests/run-port-replay-host.sh`: the real driver and thread on a stand-in port, hub and Apple stack |

`piano-usbhost` is the only boot argument (`PianoDriverDefaults.h` holds its default; 0 leaves the driver out).

Build: `tooling/k27/build-native-piano-usbhost.sh`. The driver links PianoPower (`piano_usbc_*`, `piano_port_*`, the SPMI words) and
PianoA830 (the GCC vote owner). Design, hardware facts and the device observations: `docs/drivers/usb-host.md`. Sources and licences:
`UPSTREAM`, `LICENSE`, `gpl-2.0-only/LICENSE`.
