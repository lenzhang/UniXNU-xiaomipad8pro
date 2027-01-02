# PianoBluetooth

The Qualcomm WCN7860's Bluetooth side for native macOS 27 on piano: a 4-wire UART on QUP2 SE6 (`serial@898000`, "UART14", SPI 461)
to the chip, BT_EN on GPIO 3 of the pm8550ve "f" PMIC (SPMI SID 5, PPID 0x58a), the PMU's six rails shared with PianoWifi through
`package/include/PianoWcnRails.h`. Levels 1–3 passed a tablet boot; level 4 remains host-tested. Level 5 adds the POSIX H4 endpoint for the installed macOS 27.3 system jobs; its tablet result is pending.

With dark-idle bit 3 enabled, an idle level-5 worker with zero links waits for activity.
The UART's receive watermark and last-byte interrupt wake the worker for peer-initiated
reconnects. Host writes, tty opens and the pre-lit callback wake it directly. The first
real RX interrupt in each power cycle proves delivery. Until then the wait has a 50 ms
timeout. A refused interrupt attachment keeps the existing timed poll. A live BR/EDR,
SCO or LE link uses the 1 ms cadence while it carries something; after 500 ms without a byte either way
the worker waits for the same interrupt, with a look every 50 ms (host tests only; not run on a tablet). In `machdep.piano_bt_poll_state`, `idle=uart`
and `idle=host` indicate a wait without a timer, except one wake at most 5 s after the last
traffic, which publishes its counters, a look every 50 ms while several advertising instances take turns, and one every 500 ms
while a change of the channel-6 coexistence word could need the scan parameters again. Compare `turns` across samples to
measure idle wakeups, since `wakeups/s` reflects the last completed counting window.

- `piano-bt=1`: a read-only survey: the QUP2 vote word and the five branch clocks of the wrapper and SE6, the SE6 clock source
  (RCG, DFS levels), the UART's four pins and the PMU's WLAN_EN / SW_CTRL, the wrapper's version and SE6's registers (only when
  all five branches run; never the FIFO windows, whose RX side pops on a read), the SMMU entries of stream 0x423, BT_EN's PMIC
  registers and its SPMI owner (observer reads); a summary (`piano-bt-survey` property) and a verdict. Every MMIO access is a load;
  the only store is the SPMI observer's read command.
- `piano-bt=2`: power: the PMU lock, the shared rails (voted over RPMh by whichever radio comes first, reference-counted), BT_EN to
  the DT's state and high over the SPMI owner channel (only when its APID belongs to EE 0), 50 ms, SW_CTRL.
- `piano-bt=3`: the UART: the QUP2 votes under PianoA830's GCC vote lock, SE6's protocol and FIFOs, the clock source (a DFS level or
  the RCG programmed), 115200 8N1 RTS/CTS, polled FIFO, the internal loopback self test, then the pins.
- `piano-bt=4`: the controller: HCI_Reset, the QCA version, 3.2 Mbit/s, the rampatch and NVM read at run time from the tablet's own
  `bluetooth_a`, logging off, HCI_Reset, the build label, the unit's address from the locally built ADT (private, never logged),
  HCI_Reset again, Read Local Version. The controller then idles (no host stack yet).
  The NVM is the board's (`gngbtnv20.bXX` by the reported board id); this unit reports 0x0000, so `piano-bt-nvm-bid` (default
  0x2e) picks `gngbtnv20.b2e` instead of the generic `.bin` (`=0` restores it; docs/drivers/bluetooth.md §8.8).
- `piano-bt=5`: the level-4 controller at fixed 3.2 Mbit/s with the in-band sleep (HCI_IBS) on, followed by a persistent byte-stream worker and
  `/dev/cu.BLTH` (root:wheel 0600, one open). The daemon's termios/IOSSIOSPEED calls record line settings; the worker owns the
  actual hardware configuration. RX backpressure retains bytes and leaves the hardware FIFO untouched when full. The controller worker registers
  the radio and releases the stack resource when the initial climb has ended, also after a failure: the daemon's open then starts
  the next climb. It owns firmware and cold restart.
  The daemon's POSIX H4 close retires the session and completes after the radio is parked. A later open
  runs the full bring-up, including the baud change, rampatch and board NVM. Publishes `bluetooth` with OSData transport
  properties (encoding 3) and the same valid address written to HCI,
  and releases the `PianoBluetoothStack` resource for the separately gated Apple consumer. Only level 5 derives a stable locally
  administered address from the chosen chip identifier when no private ADT address was supplied. Addresses are never logged.
- From level 2 the driver joins the power tree. At level 5 a system sleep leaves the controller its power, links and accept list, and the
  held file goes on (W-639, `BtSleep.h`). In its in-band sleep a keyboard or mouse wakes the tablet through gpio27 (kernel patch 0238). A
  controller that stays awake, as on a tablet on 2027-01-02, is held by flow control instead and wakes nothing.
  At the wake the receiver starts only after the pads are the UART's again; before, it lost the framing at every real wake (§6h).
  `machdep.piano_bt_park_test` has the last park's line; root writes 1 there for one without a system sleep. For a controller that is not running or does not
  answer after the sleep, and at the daemon's POSIX H4 close, the teardown is BT_EN low,
  UART stopped, Bluetooth's clock and rail ownership dropped; Wi-Fi keeps its own. A sleep that cut the power, or a fault, retires the daemon's
  file; bluetoothd does not leave by itself, so after 2 s `QbtTty.c` ends it and launchd starts it anew. `machdep.piano_bt_poll_state` counts
  them (`holds=`, `retired=`, `ended=`); the property
  `piano-bt-sleep` has the wakes and the last reason. A user-disabled controller stays off until the next startup request.

Design, hardware facts, the shared-power helper and the change PianoWifi makes to use it, the macOS-side verdict, the ladder, the
batched tablet test list with its expected lines: `docs/drivers/bluetooth.md`.

| File | What |
|---|---|
| `PianoBluetooth.cpp` | the IOService on IOPlatformExpertDevice: the survey, the ladder's thread, the windows and their logged writes, the lock words, the rails helper's kernel side, BT_EN's owner channel, the firmware cache, the address, the power-state hooks |
| `BtHw.h` | the facts, each with its source |
| `GeniUart.h` | portable: the GENI/UART registers and decoders; level 1's survey and its gates (no store); the pure plans: the serial clock for a baud rate, the UART set-up writes, the SE6 RCG entry, FIFO word packing, the RX status |
| `BtBringup.h` | portable: levels 2..4 over callbacks (powerOn, uartUp, controllerUp, bringUp), the polled GENI UART, safeOff |
| `BtSleep.h` | portable: the system sleep with the controller's power on, the way back, and the limit on wakes |
| `BtRpmh.h` | portable: one VRM transaction on apps DRV-2 (the rails when Bluetooth comes first) |
| `QbtTty.c`, `qbt_transport.h` | BSD POSIX H4 frontend from UniXNU QcaBluetooth; see `NOTICE.md` |
| `Address.h` | private-address validation and the domain-separated stable local fallback for level 5 |
| `BtFirmware.c`, `BtFirmware.h` | `bluetooth_a`/`_b` through NativeUfs's partition reader and PianoPower's FatVolume.c, read only |
| `StockH4.h` | the endpoint the installed bluetoothd and BlueTool talk to: whole host frames, the replies a Mac's controller gives (version, settings, erroneous data reporting), Apple's scan and wide-band commands as standard ones with the controller's status, random addresses set before they are used, the LE event mask without what the chip does not have and with the link events bluetoothd waits for, the data length change and PHY update of a link whose peer starts neither, and the counters of all that (`piano-bt-h4-le-*`); other vendor commands get Unknown HCI Command |
| `BtAudioWatch.h` | portable: counters for a headset's sound, between the daemon's words for a stream's start and end: late packets from macOS, waits behind our own commands, slow UART writes, silence of the controller, and the last eight events of lost packets with what else was on the radio. `machdep.piano_bt_audio_link` (W-638, docs/drivers/bluetooth.md) |
| `BtLinkWatch.h` | portable: each LE link's interval, latency and timeout, the last changes with who asked, a headset's voice link, the priority the daemon gives a link, and its vendor commands this chip does not have. `machdep.piano_bt_links` (W-660, docs/drivers/bluetooth.md) |
| `HciH4.h` | portable: H4 encoding and the incremental decoder (IBS bytes between packets, resynchronisation, bounded packets), and the check of the raw stream for a failed controller |
| `QcaCodec.h` | portable: the QCA vendor commands and replies, file names, the NVM tag patcher, the download plan, the controller set-up sequence (steps 400..412) over callbacks |
| `tests/bt_host.cpp` | host tests: the survey against register models, the plans, the RCG table, H4, the codec, the set-up against a simulated controller with faults |
| `tests/bt_bringup_host.cpp` | host tests: levels 2..4 whole against a board model (GCC, TLMM, SE6 as a GENI UART, BT_EN over SPMI, the rails through the real shared helper) wired to the simulated controller, with faults at every level, sleep and wake, Wi-Fi first; the RSC transaction |
| `tests/bt_nvm_uart_unit_host.cpp` | host tests: Bluetooth power toggles and H4 lifecycle with the controller and board models, including an active connection, sleep while off and Wi-Fi rail ownership |
| `tests/bt_sleep_host.cpp` | host tests: the in-band sleep and the system sleep with power on against the board model, a controller that does not answer, sends late or wakes again and again |
| `tests/stock_h4_host.cpp`, `tests/tty_host.c` | host tests: the stock endpoint with invented packets split at every byte; the serial device's own read and ioctl code against a sleep, a fault and a flush |
| `tests/QcaSim.h` | the simulated controller both host tests use |

Build: `tooling/k27/build-native-piano-bluetooth.sh` (the shared helper's tests, the host tests, a store check of the survey headers,
a check that nothing writes WLAN_EN, the objects, the import check). PianoBluetooth is in `configs/k27-native-kexts.txt` after
PianoA830 and NativeUfs (its libraries) and inert without `piano-bt`. It includes `package/PianoPower/SpmiObserver.h` and
`package/PianoKeyboard/CmdDb.h` and compiles `package/PianoPower/FatVolume.c` (none copied). No firmware is in the build or the
repository. Sources and licences: `UPSTREAM`, `LICENSE` (BSD-2-Clause-Patent).
