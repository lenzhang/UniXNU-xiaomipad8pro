# PianoUsbHost

USB host mode and the Type-C port of piano for native macOS 27: the DWC3 at `usb@a600000` as an xHCI (its first 32 KiB), the
QMP USB3/DP combo PHY's Type-C mux, the DIO4485 SBU switch, the PMIH010x Type-C block, and PianoPower's UCSI snapshots and port
notifications (levels 3 and 4, over PianoPower's USB-C relay). Separate from PianoDwc3 (the device-mode debug console keeps the
controller unless a host level is asked for, or both sides' hand-off switches are on).

- `piano-usbhost=1`: the Type-C state (PMIC Type-C block and the eUSB2 repeater, over the SPMI observer channel), the orientation
  line gpio61 and the DIO4485's bus pins, the USB power domains and clocks, the DWC3 role (GCTL.PRTCAPDIR) and glue words, the
  xHCI capability words (only when the core is powered and clocked), the xHCI operational/port/extended-capability words (only in
  host or OTG mode), the QMP PHY's DP_COM/PCS words (only when the PHY is powered and clocked), the orientation witnesses and the
  role the policy would choose. Every MMIO access is a load; the only store is the SPMI observer's read command.
- `piano-usbhost=2`: the same, then a watch of the port (a line for each plug, unplug or orientation change).
- `piano-usbhost=3` / `=4`: the survey, then PianoPower's port notifications (3) and connector snapshots (4). The driver
  publishes role, VBUS direction and orientation. At level 4, `piano-usbhost-handoff=6` borrows the controller and DMA
  route from PianoDwc3 for Apple's xHCI. The loan needs a fresh role and power witness, a nonzero `-back` and the shared S1
  domain. The port worker rechecks the snapshot after PianoDwc3 releases the controller.
- `piano-usbhost=6`: standalone host mode with Apple's xHCI on `PianoUsbHostNub`. It uses the host stack personality and
  an identity-mapped write-back SMMU domain by default. PianoDwc3 must leave the controller free.

Design, hardware facts, the macOS-side verdict, the bring-up ladder, the test images and their expected lines:
`docs/drivers/usb-host.md`.

| File | What |
|---|---|
| `PianoUsbHost.cpp` | the IOService on IOPlatformExpertDevice; the survey thread, its log lines, the watch, the `piano-usbhost-survey` property; levels 3 and 4 (the port worker, properties and PianoDwc3's live hand-off); level 6 (KernelHal, SMMU route, `PianoUsbHostNub` and its interrupt, the Apple-stack watch, `piano-usbhost-host`) |
| `Ucsi.h` | portable: UCSI's framing on GLINK, the mailbox, CCI, the commands, GET_CAPABILITY / CONNECTOR_CAPABILITY / CONNECTOR_STATUS / ERROR_STATUS, the supported-notifications rule, the port notification |
| `PortRole.h` | portable: the port's witnesses together (role, power direction, orientation) and the role switch (debounce, device at once, no retry after a failure) |
| `UsbHostSurvey.h` | portable: what level 1 loads and under which gate (no store in the file), the decoders (DWC3, xHCI, QMP, PMIC Type-C), the orientation witnesses, the role policy |
| `XhciHost.h` | portable: the host switch and device return, and confirmed xHCI retirement, every store through a Hal |
| `SmmuIdentity.h` | portable: stream 0x40 through an identity-mapped write-back stage 1 context bank (after QcomDwc3) |
| `UsbHostHw.h` | the facts, each block with its source |
| `tests/usbhost_host.cpp` | host tests of the survey against register models (what is and is never loaded, the gates, the decoders, the walk's bounds, the policy) |
| `tests/xhcihost_host.cpp` | host tests of the role switch, xHCI stop and Apple DMA readback against a register model |
| `tests/smmu_identity_host.cpp` | host tests of the identity map against a model of piano's apps SMMU |
| `tests/ucsi_host.cpp` | host tests of the UCSI codec, shared connector snapshots, role witnesses and the switch |

Build: `tooling/k27/build-native-piano-usbhost.sh` (the sanitized host tests, a store check of the survey headers, the objects, the import
check). PianoUsbHost is in `configs/k27-native-kexts.txt` after PianoPower (it links the relay's `piano_usbc_*` and the port events'
`piano_port_*` functions by name;
its descriptor names `com.unixnu.driver.PianoPower`) and inert without `piano-usbhost`. It includes
`package/PianoDwc3/{PianoUsbHw.h,SmmuStream.h,UsbHandoff.h}`, `package/PianoPower/{SpmiObserver.h,ChargerPmic.h}`,
`package/include/PianoUsbcContract.h` and `package/common/PianoIrq.h` (not copied). Apple's host stack for level 6: `PIANO_USBHOST_STACK=1 tooling/k27/build-native-image.sh`
(`package/PianoUsbHostStandIn`, `tooling/k27/kext/PianoUsbHostStack.json`, `tooling/k27/check-usbhost-stack.py`). Sources and
licences: `UPSTREAM`, `LICENSE` (BSD-2-Clause-Patent).

A2b uses `piano-usbhost=4 piano-usbhost-handoff=6 piano-usb-handoff=1
piano-usbhost-smmu=2 piano-usb-smmu=2 piano-usbhost-back=60` with the A2 stack
linked. PianoDwc3 is the only SID 0x40 initializer, before gadget DMA; it keeps
the 36-bit WB identity table pinned across both roles. The borrower checks the
route, ASID, bank and valid faults before lending. Required SCTLR bits are 0x27;
ASIDPNE and observed TCR2 TBI readback are reported without false rejection.

The loan budget starts before the host switch. Unplug, role loss, relay loss or
deadline ends it; the same connection cannot re-enter after expiry. Device halt,
Apple stop, xHCI reset, device role and gadget reclaim must each be confirmed.
An unconfirmed stop pins DMA/controller ownership for the image's boot guard.
The gadget then enumerates CDC and its network function afresh and replays its
console. Their recovery is a tablet acceptance condition, not implied by host
model tests.

With the additional diagnostic-only `piano-usbhost-test-loan=1`, root writes
`kern.piano_usbhost_loan=1` once after confirming console and ssh. This bypasses
the partner/VBUS entry policy to test an empty root port; it does not assert VBUS
negotiation or source power. The deadline still applies even with no partner,
no port event, or no further control-channel traffic. Normal role entry is
suppressed in this diagnostic mode. Host uses SPI 133 through the shared completion route. Tests: `tests/smmu_identity_host.cpp` covers hardware-shaped
readback, ownership changes, rollback and bounded loan decisions.

PianoPower drives the UCSI mailbox and wakes the host worker when it publishes a connector change.
PianoUsbHost reads the locked connector snapshot through the USB-C relay.
The snapshot preserves the accepted status layout (including UCSI 2.x
orientation) and expires independently of publisher progress. Pending
notifications, link loss and observer failure revoke the role witness.
The diagnostic loan waits for a fresh snapshot, but does not claim a VBUS
source or request a role swap. The A2 class is checked before releasing CDC.

The Apple DMA readback gate checks DCBAAP, ERSTBA and ERDP against the identity
window. CRCR is status evidence only: xHCI 5.4.5, Table 5-24 specifies that its
command-ring pointer always reads zero. Checking that value as a DMA address
rejected usb-a2c after the DWC3 host switch had already succeeded.
`AppleDmaReadback.h` keeps the readable-pointer checks and reports which one
failed; loan-start failures log their step before cleanup. This gate does not
prove Apple's command DMA or peripheral enumeration. The existing deadline,
Apple stop, callback drain and gadget reclaim requirements still apply.

### Active-device loan retirement

The standalone return gives Apple's subtree up to two seconds to terminate. In either return path the nub can still deliver
command completions during termination. Once the subtree retires, the host drains its callbacks before xHCI reset and device
return. An unconfirmed stop holds the controller and DMA.

- `piano-usbhost-strict-gate=1` requires a USB-data-capable partner, a 32-byte
  PAN with a USB-capable mux received in the current generation within 30 seconds,
  and an independent orientation witness that agrees with PAN. The gate is
  checked before release, after release, and during the loan, including for
  diagnostic requests. During the loan, PORTSC.OCA/OCC and valid faults in the
  pinned SMMU bank end the session. PianoDwc3 acknowledges latched SMMU faults
  after confirmed xHCI stop and device-mode return, then verifies the bank before
  restarting the gadget.
- `piano-usbhost-repeater=1` uses the repeater's SPMI owner channel to force the
  19.2 MHz clock after gadget release, then applies the board's host tuning
  (Linux's writes for piano: 0x57 06, 0x53 07, 0x51 0e, 0x52 01, 0x54 03; 0x56
  untouched). The host verifies the force bits, and the return restores every
  register the pass changed to its pre-loan value before gadget reclaim. An
  unconfirmed restore holds the loan for the boot guard.
