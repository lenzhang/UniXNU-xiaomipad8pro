# PianoDwc3

A USB device-mode debug channel for native macOS 27 on piano: the DWC3 controller behind the USB-C port, taken over from
the UEFI in device mode, enumerates on the Mac as CDC-ACM serial ports.

- port 0, the kernel console: the console log streamed live (replayed from boot when the Mac opens the port) and a kernel
  monitor (`help`, `usb`, `ioreg`, `args`, `reset`, ...; with `piano-usb-shell=1` also `peek` and `panic`);
- port 1, the user pipe `/dev/pianousb` (`piano-usb-shell=1`), for `tooling/native/pianousb-shell` (a shell) or `log stream`;
- port 2, only with `piano-usb-hid=1`: input from the Mac (`tooling/native/piano-input.py`) into a keyboard and a pointer HID
  device (`PianoUsbHID`, PianoKeyboard's report descriptors);
- only with `piano-usb-net=1`: a CDC-NCM network function after the ports, an Ethernet link to the Mac (the Mac's own NCM
  driver; on the tablet `PianoUsbNet`, an IOEthernetController, not built-in: en0 is the built-in Wi-Fi's).

Device enumeration uses High Speed by default, including the CDC console and NCM debug network. The NCM bulk endpoints
queue up to four 64 KiB NTB slots in each direction on linked TRBs. With `piano-usb-smmu=2`, the CPU uses a cacheable DMA
mapping by default and synchronizes the lines it publishes or consumes. `piano-usb-cached-dma=0` selects the write-combine
mapping and retains the same NTB pipeline. The bypass SMMU path also uses write-combine.

Design, hardware facts, boot arguments, test plan and the Mac-side commands: `docs/drivers/usb-device-debug.md`.

| File | What |
|---|---|
| `PianoDwc3.cpp` | the IOService on IOPlatformExpertDevice; read-only probe, takeover, log tail, monitor, `/dev/pianousb`, the HID devices and their command thread |
| `PianoUsbNet.cpp`, `UsbNet.h` | the network function's macOS side: the IOEthernetController, its frame queues and receive thread (`piano-usb-net=1`) |
| `DmaCache.h` | cacheable mapping policy, line isolation and DMA synchronization ranges |
| `Dwc3Gadget.h` | portable DWC3 gadget core: event buffer, EP0 (chapter 9, CDC-ACM and CDC-NCM requests), bulk transfers, NTBs, EP0 trace and watchdog, EP0 left with SET STALL and the controller recovery (soft reset) of a wedged core (`docs/drivers/usb-device-debug.md` §16.1) |
| `UsbDescriptors.h` | composite device, two or three ACM functions (IAD) and optionally the NCM function, USB 2.0 high/full speed |
| `Ncm.h` | NTB16 writer and parser, NTB parameters, NCM request codes, the frame queue, portable |
| `TxFifoPlan.h` | the TX FIFO layout of the IN endpoints in use (with the network function), portable |
| `HidInput.h` | the input port's line protocol (K/C/P/R/?) and line framing, portable |
| `DramStage1.h` | stream 0x40's stage-1 tables: the memory XNU manages, one to one, and nothing else (a stray DMA address faults instead of landing in firmware memory) |
| `SmmuStream.h` | SID 0x40 through a VA64 bypass context bank of the apps SMMU |
| `UsbIdle.h` | the USB thread's waits (interrupt, kick, its own deadlines) and the core interrupt handler's decision, portable (`docs/drivers/usb-device-debug.md` §15) |
| `UsbSleep.h` | system sleep: the ask between the power tree and the USB thread, the USB clocks and power domains off and on, QSCRATCH writes kept for the wake (§16) |
| `UsbcPresence.h` | the port's presence word (PianoUsbHost publishes it) and the VBUS/session override that follows it: on for a computer or a charger, off for an empty port and for a device of ours |
| `UsbHandoff.h` | the controller hand-off to PianoUsbHost's host mode: the platform function's asks and states, the USB thread's decision, portable (`docs/drivers/usb-host.md` §6.6) |
| `UsbCold.h` | the cold start (`piano-usb-cold`, default auto): the inherited state read and judged, then GDSC/clocks, stop, the rails (RPMh through the kernel), the eUSB2 repeater and the M31 PHY from this driver's own tables; the test hook (`piano-usb-cold-sim`) and the link watch, portable (`docs/drivers/usb-device-debug.md` §17) |
| `Dwc3Regs.h`, `PianoUsbHw.h` | register facts, with their sources |
| `tests/` | host tests: the gadget core (2 and 3 ports, with and without NCM), ACM descriptor bytes, EP0 recovery, sleep and re-enumeration, NTB16 framing, TX flow control, HID reports and rings, SMMU setup, the log cursor, idle tiers, hand-off and cold start. `tests/run.sh` and the standalone C++ build lines use ASan, UBSan and warnings as errors. |

`tests/dma_pipeline_host.cpp` models separate CPU and DMA views. It checks cache maintenance and ownership ordering, SMMU
coverage for the full arena, 64 KiB NTB negotiation and turnover, and write-combine fallback.
`tests/usbnet_txflow_model_host.cpp` exercises the daily `piano-usb-net-txflow=1` contract by moving 69 MiB through the portable
frame rings and gadget with delayed host completions. It also checks NTB bounds and reassembly, stale completions, and reconnect
after reset, unplug, sleep, and a controller loan. The offline receiver enforces disjoint datagrams and table ranges.
`tests/dwc3_composite_churn_stress_host.cpp` checks NCM, console and shell bytes, HID reports, EP0 recovery, and transfer ownership
across repeated resets and controller loans. Live throughput and hardware handoff remain tablet qualification items.

Build: `tooling/k27/build-native-piano-dwc3.sh` (host tests, the objects, the import check, the PianoUsbNet vtable check). PianoDwc3 is in
`configs/k27-native-kexts.txt` and inert without `piano-usb`. Sources and licences: `UPSTREAM`, `LICENSE` (BSD-2-Clause-Patent).
SPI 133 wakes the USB thread for controller completions; between them it sleeps until a producer's kick or a deadline of its own (the
driver guide, section 15).
Host mode: PianoUsbHost, the USB-C port's owner, asks this driver to release the controller (the device controller stopped, its
event interrupt masked, the USB thread parked) and to take it back (the clocks re-read, the whole takeover again). The VBUS/session
override store re-reads the core's clocks right before it.
System sleep: the USB thread disconnects, stops the core and closes the USB clocks and power domains; the wake restores all of it.
PianoUsbHost is a power child of this driver, so its session ends before the clocks stop and starts after they run.
Normal boot path: the takeover no longer relies on what ABL fastboot leaves. `piano-usb-cold=auto` (default) reads the inherited state
and runs a cold start when it is not a running device controller, plus a link watch (a computer or a charger on the port and no
bus reset within 15 s: a cold start; at most 3 a boot). It takes PianoA830's GCC vote lock word, so PianoA830 is a library of `PianoDwc3.json`. `piano-usb-cold=0` is the
takeover of before.
