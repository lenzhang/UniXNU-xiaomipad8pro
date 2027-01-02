# Bluetooth: the WCN7860's Bluetooth over QUP2 SE6 ("UART14"): PianoBluetooth

## Daily status (2026-11-27)

The recorded **v13.1y12q** preflight reported **`BT_PREFLIGHT READY` with 32/32 checks passing** after 48 seconds. `piano-bt=5` was
active, `bluetoothd` was running, all four runtime hashes verified, and `IOBluetoothHCIController` published with
`power=1` and System Profiler reporting Bluetooth On. The LE event-mask fix has been armed on the daily line since
v13.1y12m on November 26. The November 27 check confirmed a positive patch counter and LE event-mask bits 6 and 11 set.
[November 27 Bluetooth preflight](../results-2026-11-27.md#bluetooth-preflight)

The November 20 session on installed v13.1 verified discovery and hit HCI timeout `0x08` on the LE connection. Keyboard
and mouse pairing and reconnect await the owner's 20-minute HID session. Wi-Fi coexistence is under analysis, and
Bluetooth audio remains open. [Owner session checklist](../tools/bt-session.md) · [Support status](../STATUS.md) · [Hardware backlog](../BACKLOG-hardware.md)

## B9 clean-room host analysis

The installed **v13.1y12u** ESP update carried forward the v13.1y12q Bluetooth runtime and radio settings. The daily baseline
is `piano-bt=5`, 3.2 Mbit/s with IBS off, and `piano-wifi-ps=0` with a 200 ms
inactivity default. The audit used the tracked driver and runtime sources, published protocol specifications, synthetic
fixtures, and the prior captures cited here. Pairing, RF behavior with PS enabled, and audio still need hardware evidence.
[Installed ESP update](../results-2026-11-27.md#installed-v131y12u-esp-only-update-and-reboot-check) · [Coexistence analysis](wifi-bt-coex.md)

### Shared rails, station PS, and H4

| Boundary | Host evidence and diagnostic limit |
| --- | --- |
| PMU ownership | Both radios serialize rail bring-up and enable-pin sequencing through `PianoWcnRails.h`. Each owns one bit and controls its own enable. A timed-out put clears only the caller's bit and issues no rail writes. The added regression drops the Bluetooth vote during Wi-Fi's read-back, verifies the get leaves only the Wi-Fi owner, and checks that final release preserves preexisting power. [Shared helper](../../package/include/PianoWcnRails.h) · [Rail regression](../../package/include/tests/wcn_rails_host.cpp) |
| `piano-wifi-ps=1` | A new station starts with PS off. After authorization, level 8 submits WMI `0x09002` inactivity parameter 3 (200 ms by default), then `0x09001` mode 1 on the same vdev. It retries a busy send next turn. A negative send logs failure and suppresses another attempt until the request or association generation changes. The sysctl reports the request and the success line confirms submission. Actual doze, RF arbitration, and impact on LE scan/connect are unknown. This path issues no rail, enable-pin, or BT command. The host regression checks both WMI encodings at exact and one-byte-short capacities. [Station setup](../../package/PianoWifi/WifiSta.h) · [PS worker](../../package/PianoWifi/PianoWifi.cpp) · [PS encoding regression](../../package/PianoWifi/tests/assoc_host.cpp) |
| LE scan and event mask | Type0 selects standard extended scan and initiation from the advertised commands. The H4 TX patch adds bits 6 and 11 to opcode `0x2001` when bit 0 is set, even across writes. The daemon trace is upstream of the rewrite. The kernel's before/after mask and `0x2001` Command Complete status `0x00` establish the mask sent and its acceptance when both records are available. Actual length and PHY procedures still depend on the link. Type0 · [H4 mask patch](../../package/PianoBluetooth/HciH4.h) |
| UART backpressure and framing | The worker retains bytes the 8 KiB tty ring cannot take. GENI leaves a FIFO snapshot intact if the staging buffer cannot fit it, relying on hardware RTS/CTS. The decoder skips oversized packets by their declared lengths and counts stray bytes at frame boundaries. Only the latter are included in the resync count. H4 specifies a reset after loss of synchronization: the raw stream is checked before any rewrite or filter, and the first stray byte, Hardware Error or controller crash event ends the session (next section). [BT worker](../../package/PianoBluetooth/PianoBluetooth.cpp) · [H4 error recovery](https://www.bluetooth.com/wp-content/uploads/Files/Specification/HTML/Core-54/out/en/host-controller-interface/uart-transport-layer.html) |
| NVM tag bounds | Setup reads the ROM/board-selected NVM into bounded scratch, checks the enclosing length, then bounds each tag header and payload to the declared Bluetooth list. It interprets address tag 2 and patches transport and sleep tags 17 and 27. The regression proves an adjacent wrapped TLV cannot complete a truncated tag header or payload. Setup fails at step 406 before sending NVM on a parsing error. The opaque contents of other tags and the firmware's RF priorities remain unknown. [NVM parser and setup](../../package/PianoBluetooth/QcaCodec.h) · [Bounds regression](../../package/PianoBluetooth/tests/bt_nvm_uart_unit_host.cpp) |

### HID transport and wake hardening (2026-11-28)

- During a CTS stall the old TX loop copied incoming bytes from GENI into staging and waited for TX to finish before offering them to the tty. A full staging buffer could keep RFR deasserted even after userspace freed space. TX now services RX while waiting and retains its one-second deadline. A TX timeout ends the session and clears pending bytes, since part of a frame may already be on the wire. The loopback self-test also left a 48-byte count behind after releasing its buffer, which could prepend stale staging bytes to the first H4 read. Setup now clears the count before handing over to runtime. The tty serializes TX writers, accepts available space in short writes, and checks the session again after copying from userspace. The host regression moves 1,900 synthetic mouse notifications, 100 keyboard notifications, LE advertisements and two-handle completed-packet events through a stalled CTS and wrapped tty ring. It also checks split outbound H4 and a hard CTS timeout. The GENI model assumes committed partial FIFO words and working hardware RTS/CTS. [UART and ring regression](../../package/PianoBluetooth/tests/bt_nvm_uart_unit_host.cpp)
- Sleep and fatal transport faults fence the tty, clear its queues, and wake blocked writers and selectors. The retired descriptor's read reports `ESTALE` when wake setup completes or when the teardown after a runtime TX failure or GENI RX FIFO overrun has ended. `bluetoothd` does not leave by itself; the driver ends it (§6h, "A retired file"), at every fault, and launchd starts it again. The UART owner discards staging and drains GENI. A new open waits for controller setup and receives the new stream from its first byte. GENI RX FIFO overruns increment `piano-bt-h4-rx-overruns` and can be distinguished from ordinary backpressure. An overrun during a TX wait cancels the command and withholds the affected RX snapshot. A failed controller ends the session the same way (`H4ControllerRx`, 2026-12-27): Hardware Error, the vendor event `01 09` that precedes the crash dump, or a byte that starts no packet. An event reaches the host only when it is complete, so no byte of the failure or of the dump escapes, and a failure seen during a send stops the send before the radio goes down. The next open runs the whole bring-up again. The counters are `piano-bt-h4-hardware-errors`, `piano-bt-h4-vendor-crashes` and `piano-bt-h4-framing-losses`. Host evidence only: no natural failure has been seen on the tablet. The actual daemon relaunch and HID reconnect require the owner session. [TTY implementation](../../package/PianoBluetooth/QbtTty.c) · [Bluetooth worker](../../package/PianoBluetooth/PianoBluetooth.cpp)
- What a system sleep does to connected devices: since W-639 (2027-01-02, host tests only) the controller keeps its power, its links and its accept list (§6h). In its in-band sleep a Bluetooth keyboard or mouse wakes the tablet; a controller that stays awake is held by flow control and wakes nothing. Only where neither is possible (§6h names the cases) is BT_EN cut, and the links are gone. bluetoothd (27.2.1, disassembled) keeps its links over a sleep and adds nothing to the accept list again at the wake, so after such a cut its file is always retired: the driver ends the process that keeps it, launchd starts a new one, and it sets up everything as after a restart (W-630 retired it only when a device was linked or waited for). [Session](../../package/PianoBluetooth/BtTtySession.h) · [Sleep](../../package/PianoBluetooth/BtSleep.h)
- On a quick restart BT_EN gets its configured 100 ms low interval before rising. A GCC vote lock timeout skips the write. Teardown retains any clock bits it still owns so a later teardown can release them under the lock. A pending suspend takes over the rail release from the fault path. With opt-in WCN sleep release, either path can complete a verified WLAN park if Bluetooth holds the final vote. The Wi-Fi/BT interleaving fixture checks rail ownership in both orders, keeps a live WLAN vote powered, and covers a connected suspend with a partially delivered H4 frame. [Board sequencing](../../package/PianoBluetooth/BtBringup.h) · [Shared-rail regression](../../package/PianoBluetooth/tests/bt_nvm_uart_unit_host.cpp)
- Firmware setup gives each expected reply one monotonic deadline across unrelated events. It matches the opcode and checks the reply shape before consuming status or return parameters. Firmware partition resources are released after an early power or UART failure as well as after setup. At runtime the H4 stream carries command and ACL credit events to `bluetoothd`, which owns HCI command timing, credit accounting, and recovery on a synchronized line. A successful HCI Reset clears any pending diagnostic LE-ready assist state. The observer's 1,024-byte ACL/ISO payload limit affects diagnostics, while the byte stream continues to the daemon. The offline link model exercises command timeout, credit recovery and synthetic bonded HID reconnect. [Setup codec](../../package/PianoBluetooth/QcaCodec.h) · [HCI link model](../../package/PianoBluetooth/tests/hci_link_model_host.cpp) · [Bluetooth HCI specification](https://www.bluetooth.com/wp-content/uploads/Files/Specification/HTML/Core-61/out/en/host-controller-interface/host-controller-interface-functional-specification.html)

The nine host suites passed, including the ASan/UBSan C++ suites built with `-Wall -Wextra -Werror`, the firmware
adapter, shared rails, runtime launcher, audio capture and preflight tests. The arm64e kext built with zero unresolved
imports against the 27.3 kernel. A host-only mac17j collection linked the Bluetooth stack and its native dependencies.
The linked `PianoBluetooth` vtable matched the 272 `IOService` slots with eight expected overrides and matching PAC fields.

### Owner HID session on v13.1y12u

Before the owner arrives, use the Mac capture harness over USB debug networking. Run from the checkout root. The full
checklist covers the harness environment, optional trace preparation and restoration, and the saved same-boot console
fallback for checking the mask. Keep the capture under the ignored `private/` directory. [Owner session checklist](../tools/bt-session.md)

```bash
CAP=tooling/native/bt-session-capture.sh
BT_RESULTS="$PWD/private/bt-results"
mkdir -p "$BT_RESULTS"
PREFLIGHT=$(mktemp -d "$BT_RESULTS/preflight.XXXXXXXX")
"$CAP" preflight "$PREFLIGHT"
```

Use the checklist’s readiness table on the intended boot UUID. Check `piano-bt=5` in `kern.piano_bootargs`,
`machdep.piano_bt_boot=0`, a nonempty firmware build, `piano-bt-host-ready=Yes`, `/dev/cu.BLTH`, the `bluetooth` ADT
service settings (encoding 1, baud 3200000), and `IOBluetoothHCIController`. Verify the four runtime hashes and read-only
mounts, running `bluetoothd` PID, controller `power=1` and Bluetooth On in System Profiler. Require
a positive patch counter and mask bits 6/11 set in `piano-bt-h4-le-mask-to` (normally `0x101f → 0x185f`). Check for a growing HCI trace. If it is missing, label trace-dependent findings unknown and
use UI and registry evidence. A failed readiness check defers pairing.

```bash
RUN=$("$CAP" start "$BT_RESULTS")
cp "$PREFLIGHT/preflight.txt" "$RUN/preflight.txt"
m() { "$CAP" mark "$RUN" "$@"; }
s() { "$CAP" sample "$RUN" "$1"; }
s session-baseline
```

Record the initial Wi-Fi state and the PS request from the counters file. If Wi-Fi starts off, turn it on for the baseline
and mark `m wifi-on 'initially off'`. Note the association band/channel if known.
Use a charged known LE keyboard and the owner's Bluetooth mouse, each 20–30 cm away at a fixed position, on its Bluetooth
pairing channel, with other hosts disconnected. Keep the installed PS request and LE controls fixed. Use one Connect click
per attempt. Take each after sample at least six seconds after the outcome marker for the five-second registry refresh.

| Time | Owner action and exact capture |
| --- | --- |
| 0–5 min | With Wi-Fi on and Bluetooth Settings open, run `s keyboard-on-before`, mark `m keyboard-on-pairing` at the LED and `m keyboard-on-connect` at the click if the row appears. Allow up to 60 s each for discovery and connect. If prompted, enter the code on the BT keyboard. Require Connected and `bt keyboard ok` typed in TextEdit. Run `m keyboard-on-outcome 'connected and typed'` or record the actual result, then `s keyboard-on-after`. |
| 5–9 min | Repeat with `s mouse-on-before`, `m mouse-on-pairing`, `m mouse-on-connect` when visible, `m mouse-on-outcome` with the result, and `s mouse-on-after`. Require Connected, movement, click, and scroll. Record LE or Classic if the capture establishes the transport. |
| 9–14 min | If either fails, use the owner's Wi-Fi Off control and keep Bluetooth on. Wait 15 s, mark `m wifi-off` after checking the UI, then run the same attempt with the `keyboard-off-*` or `mouse-off-*` labels, keyboard first. Keep distance and pairing channel fixed. Mark a reconnect separately if a bond already exists. Wi-Fi UI Off alone gives no physical rail evidence. |
| 14–19 min | Restore initial Wi-Fi state and mark `m wifi-restored` if changed. With both paired peripherals connected and powered on, run `s reconnect-before` and `m sleep-start`, then have the owner put the system to sleep and wake it with the tablet's power button. Mark `m wake` when the capture connection is usable again. Allow 60 s for reconnect and repeat the typing, pointer, click and scroll checks. Mark `m keyboard-reconnect` and `m mouse-reconnect` with the respective outcomes, then `s reconnect-after`. Record any manual reconnect or daemon restart separately. |
| 19–20 min | Run `m owner-end` with each device's discovery, pairing, input and wake reconnect result, then `"$CAP" finish "$RUN"`. Keep successful pairs for the owner. |

Use `markers.tsv` to align `*.counters.txt`, `bluetoothd.log` and `hci.txt`. Check `status.tsv` for incomplete captures.
Compare same-boot deltas and watch for PID changes, readiness loss or counter resets. Record LE report and RSSI buckets,
Classic results/inquiries, H4 backpressure, resync, oversized packets, `piano-bt-h4-rx-overruns`, and console `TX-timeouts` or `H4 TX failed`.
A backpressure delta warrants checking retained bytes and eventual progress. It can occur during normal flow control.
Keep only aggregate counts, timings and anonymous device roles in shared results. [Capture interpretation](../tools/bt-session.md#read-the-capture)

- If the device never appears, check pairing LED, inquiry/advertising reports and RSSI deltas. If the trace permits, read
  scan interval/window and scan enable per PHY from `0x200b/0x200c` or `0x2041/0x2042`. The capture summary does not decode
  scan parameters. A visible row with no create command after Connect directs attention to the UI or daemon.
- For LE initiation, follow `0x200d` or extended `0x2043/0x2085` to Command Status and LE Connection Complete. Record
  requested and negotiated interval, latency, supervision timeout, and available PHY. Separate a rejected command, absent
  completion, nonzero completion (e.g. `0x3e`), and reason `0x08` after a successful link. On its handle follow remote
  features, length `0x07`, PHY `0x0c`, first ATT/SMP, encryption and HID. Check the daemon's link-ready state and
  `piano-bt-h4-le-ready-synth` delta. For Classic use inquiry, connection, authentication/encryption and HID.
  [HCI events and parameters](https://www.bluetooth.com/wp-content/uploads/Files/Specification/HTML/Core-61/out/en/host-controller-interface/host-controller-interface-functional-specification.html)

The on/off retry is a matched observation for a failed device. If the same-boot Wi-Fi console is available, align the
`background scan` start/end, `level 8: power save` success or failure, and WLAN down/rejoin lines with the attempt
markers. Compare RSSI with and between background scans. The PS=1 comparison belongs in the separate RAM matrix with
verified band, live association and WMI submission. [Wi-Fi band, PS and load matrix](wifi-bt-coex.md#2-paired-band--ps--load-matrix)

### Bluetooth audio on macOS 27.3

The [B9 Bluetooth audio analysis](bluetooth-audio-analysis.md) traces the build-locked stock HAL/daemon path,
our transport and patch boundaries, and the A2DP/HFP implementation gates. Its fix-image verdict is **HOLD**.

**A2DP playback.** The expected route is application PCM → CoreAudio HAL output → Apple Bluetooth audio/profile stack
with `bluetoothd` → AVDTP signaling and encoded media over L2CAP/BR/EDR ACL → HCI ACL (H4 `0x02`) through the level-5
`/dev/cu.BLTH` transport → WCN7860 → headset. SBC is the required interoperability codec. Record the negotiated codec
for the actual stream. The `BTAudioHALPlugin` ↔ `bluetoothd` XPC handoff is statically established; profile admission
and actual media on Type0 in build `26C5035r` need live evidence.
[CoreAudio HAL](https://developer.apple.com/documentation/coreaudio/) · [A2DP specification](https://www.bluetooth.com/wp-content/uploads/Files/Specification/HTML/a2dp_v1-4-1_1752513648/A2DP_v1.4.1/out/en/index-en.html)

**HFP duplex.** The expected route is CoreAudio input/output ↔ Apple HFP Audio Gateway with `bluetoothd` ↔ WCN7860 ↔
hands-free headset. The service-level control and codec negotiation use RFCOMM over the BR/EDR ACL link. Voice uses a
separate SCO/eSCO link. Enhanced synchronous setup or accept specifies input/output data paths. Values `0x00/0x00`
select HCI, which would carry voice in both directions as H4 `0x03` through the same UART. A vendor-selected non-HCI PCM
route would require board-level routing and an audio integration path. Which route the 27.3 stack and this firmware
select is open. [HFP specification](https://www.bluetooth.com/specifications/specs/hands-free-profile-1-10/) ·
[HCI synchronous connection and data packets](https://www.bluetooth.com/wp-content/uploads/Files/Specification/HTML/Core-61/out/en/host-controller-interface/host-controller-interface-functional-specification.html)

**AirPods microphone (2027-01-02, host tests only).** bluetoothd picks the link by the generation of the chip it is told. For BCM4388C2
(`0xb8`, generation 0x18), which this driver reported, it asks for stereo AAC-ELD in 2-EV5 packets only; WCN7860 has no three-slot EDR
eSCO, refuses with status 0x11, and the recording is silent. `StockH4.h` reports BCM4377 (`0x92`, generation 0x13) now, for which it asks
for mono AAC-ELD in 2-EV3. The 48 kHz game route, which needs generation 0x17, is not offered any more. Cause and value are
[yzddmr6/onepluspad-2pro-macos](https://github.com/yzddmr6/onepluspad-2pro-macos)'s, tried there on a tablet with the same controller. Row:
record 10 s with AirPods in QuickTime Player or Voice Memos; the recording has sound, and playback is stereo again after it.

| Check | Verdict | Evidence to close |
| --- | --- | --- |
| H4 ACL/SCO byte carriage | **ours-OK** | The tty and GENI worker carry the byte stream and the passive decoder understands ACL and SCO framing. The host tests cover split frames, wraps and backpressure, including SCO payloads up to the one-byte HCI length limit. Live timing and media load are still unknown. [H4 decoder](../../package/PianoBluetooth/HciH4.h) · [UART stress test](../../package/PianoBluetooth/tests/bt_nvm_uart_unit_host.cpp) |
| Passive audio capture and conditional board PCM routing | **ours-OK** host capture, **ours-missing** board PCM route | The capture helper reports AVDTP, A2DP media and SCO cadence from timestamped HCI records. PianoBluetooth exposes aggregate H4 stats and uses FIFO-order queues. [Host capture decoder](bluetooth-audio-analysis.md#host-capture-decoder) · [BT worker](../../package/PianoBluetooth/PianoBluetooth.cpp) |
| A2DP admission and playback on Type0 | **unknown** | After HID clears, verify the stereo output in Sound or `system_profiler SPAudioDataType`. Correlate successful SDP/AVDTP configuration and Start with ACL media and completed-packet credits, then confirm audible playback and check for gaps under matched Wi-Fi conditions. |
| HFP setup, data path and duplex | **unknown** | Correlate the RFCOMM service-level connection and negotiated codec with synchronous setup/accept status, Synchronous Connection Complete (`0x2c`), the synchronous buffer-size/count report, and bidirectional H4 `0x03` timing/status when HCI is selected. Confirm a CoreAudio input and output, real capture and playback, and return to stereo playback when the mic closes. [Apple's Bluetooth audio mode behavior](https://support.apple.com/en-ie/102217) |

#### HFP voice path (bt-hfp1, 2026-11-30, host-tested; tablet result pending)

What the tablet showed on 2026-11-29 (four calls with a BlueZ hands-free test peer):

- bluetoothd as Audio Gateway brings up the service-level connection, negotiates CVSD (`localCodec 1`: the 27.3 daemon
  offers wide-band speech only through a Broadcom vendor capability read, so a type-zero controller gets narrow-band CVSD),
  publishes the `-tsco` CoreAudio input (8 kHz, one channel), selects "Sco data source ... for HCI", and starts a send
  thread of 60-byte HCI SCO packets every 3.75 ms.
- It then sends the **legacy** Setup Synchronous Connection (`0x0428`: voice `0x0060`, packet types `0x02be`). It never
  sends the enhanced variant, so the command names no data path. bt-audio1 counted `setup legacy=1..3 enhanced=0`.
- Every call ended with Synchronous Connection Complete status `0x08` and then the ACL link's supervision timeout. The
  peer's own trace stops after its Accept Synchronous Connection Request. Its controller (a Cypress 43438-class combo chip)
  stops answering, which is a test-peer fault.

The WCN7860 has an HCI voice path and a vendor (non-HCI) path to the SoC's audio. Linux never relies on the controller's
default on this chip: it always sends Enhanced Setup with data paths `0x00/0x00`, and Android sends data path 1 to its audio
DSP. Which path the controller uses for a legacy set-up has never been observed.

`piano-bt-esco-hci=1` (live: `machdep.piano_bt_esco_hci`, next call) removes that unknown:

- The kext sends bluetoothd's legacy set-up or accept as Enhanced Setup or Accept Synchronous Connection
  (`0x043d`/`0x043e`). The fields are filled as follows:
  - Same handle or address, bandwidths, latency, packet types and retransmission effort as the host's command.
  - Air coding: CVSD, or transparent for voice settings with air mode 3.
  - Host side: 16-bit linear PCM.
  - Both data paths: `0x00`.
- The controller's answer goes back to bluetoothd with the legacy opcode. Any other voice setting passes unchanged.
- With the switch at 0 (the default) the stream is byte-for-byte unchanged.
- Code: `HciH4.h` `H4SyncEnhancer`. Host tests: `tests/bt_host.cpp` `testEscoHci`, covering identity when off, the
  conversion and answer mapping split at every offset, and one byte per read.
- Observation:
  - `piano-bt-h4-esco-hci`: converted, skipped, mapped, waiting, last status.
  - `piano-bt-audio-sync` now also shows the set-up's latency, retransmission effort and vendor-command count. It shows
    `paths=00/00` after a converted call.
  - Console lines start with `bt-escohci1:`.

Reading a call:

| Sync complete | SCO tx | SCO rx | Meaning |
| --- | --- | --- | --- |
| `status=00` | > 0 | > 0, about 266/s | Voice over HCI both ways. |
| `status=00` | > 0 | 0 | The controller routes voice off HCI. Repeat with `machdep.piano_bt_esco_hci=1`. |
| Not `00` | any | any | Link-level failure, so look at the headset. Try `machdep.piano_bt_scotypes=0x03c8` (EV3) or `0x03c4` (HV3). |

#### Coalesced rx SCO and the splitter (`piano-bt-esco-hci=1` on the Wave-2 line)

With the switch on, a controller rx SCO packet whose payload is exactly twice the negotiated rx packet length is
re-framed as two rx-len packets before anything else sees it (`HciH4.h` `H4ScoSplitter`, gated in
`flushRx` on `qbt_bt_esco_hci == 1`): the same handle and packet-status flags, the header rebuilt per half, the
first half first, every payload byte where it was. On 2026-11-30 the controller coalesced the negotiated 60-byte
packets into 120 B at ~133/s while bluetoothd expects 60 B at ~266/s, and the uplink take was 96 % exact zeros
with the splitter off. The switch is a compiled default 0 (`piano-bt-esco-hci`), so the daily line must carry it:
it is now part of the Wave-2 qualification boot-args profile (`tooling/k273/cat-b-wave2-args.py`,
`piano-bt-esco-hci=1`, budgets re-checked: loader line ≤ 999 B, merged < 4095 B). Whether the silent uplink is
actually fixed stays a live check: one call on the Wave-2 image, `max-rx` 120 → 60 and ~266/s in
`piano-bt-audio-sco`.

#### Wideband speech (mSBC, `piano-bt-wbs=1` + `native_macos27.py --wbs`, opt-in; defaults are byte-identical)

HFP wideband is 16 kHz mSBC over an eSCO link in the **transparent** air mode: the enhanced set-up/accept names
air coding format transparent `0x03` (CVSD narrowband is `0x02`), input/output coding transparent, codec frame
60 bytes, an eSCO wire rate of 8000 B/s (one 60-byte packet per 7.5 ms T2 interval), and each eSCO packet is one
H2 frame starting with the sync byte `0x01` and one of the four sequence words `0x08/0x38/0xc8/0xf8`
(`HciH4.h` `H4Wbs`).

`piano-bt-wbs=1` (live: `machdep.piano_bt_wbs`) arms the kext's wideband lane **detection and pass-through**:

- The synchronous set-up conversion is unchanged wire-wise: a legacy command whose voice setting has air mode 3
  already converts with the transparent parameters above and carries the host's eSCO T2/T1 latency, packet types
  and retransmission effort over; with the switch armed, the conversion is counted (`Stats::msbc`) and names its
  air coding in the console line (`air=02` CVSD, `air=03` mSBC).
- On the rx side the kext counts, for `piano-bt-h4-wbs`: the links the controller confirmed as mSBC or CVSD
  (Synchronous Connection Complete `0x2c` air mode), the H2-framed 60-byte SCO rx packets, and the transparent
  conversions. `bt-wbs1:` lines mark the first H2 frame and the runtime switch.
- A CVSD call is untouched, byte for byte, in every filter; with the switch at 0 (the default) no counter runs
  and the stream is exactly what it was. The `piano-bt-wbs` boot argument stays **off** the daily and Wave-2
  lines until the live check below closes; host tests: `tests/bt_host.cpp` `testWbs`.

What the kext cannot do is make the daemon *offer* wideband. bluetoothd only enables WBS through Broadcom reads:
its model capability read ranges over the product IDs of Broadcom parts ("UWBS supported, Chipset >=
BCM_4355C0"), and its HFP codec-mask getter requires a WBS-enable dword that only the Broadcom USB/BCSP open
path ever stores (it lives in `__common`, so it cannot be seeded statically). The runtime patch deliberately
makes this controller a type-zero/third-party one, so both gates would stay shut. The daemon-side arm is
therefore a second opt-in on the image builder: `native_macos27.py --wbs` patches exactly two words of the
locked 27.3 arm64e slice, each guarded by instruction equality before the write (and both guards checked
before the first byte, so a mismatch refuses with the image untouched):

- **host gate**, `0x1003ddb24`: `and w0, w8, #1` → `mov w0, #1`. Every path of the capability read (the two
  Broadcom ranges, the feature-disabled branch, the out-of-range tail) merges at this word, so the read reports
  UWBS supported whatever model the patcher installs — the HFP SLC then carries BRSF bit 7 (codec negotiation).
- **firmware gate**, `0x1000f7ed0`: `cbz w8` → `nop`. The codec-mask getter returns the session mask
  (negotiation bit 9 set) instead of 0 when the Broadcom-only flag is clear — `AT+BCS=2` follows and air mode
  becomes `0x03` (mSBC).

Without `--wbs` the patched daemon is byte-identical to the default build. The mSBC selection logic behind the
two gates needs no patch: the session already advertises BRSF `0x1ff` and a codec list with the mSBC bit, and
the HAL follows the negotiated codec over XPC on its own. The controller side itself supports the transparent
air mode (its eSCO features list CVSD + transparent), so once the daemon offers mSBC and a call negotiates it,
the kext lane above is already complete — `piano-bt-audio-sync` will show `air=03`, the HAL is expected to
publish a 16 kHz `-tsco` route, and that live call closes the lane.

### AirPods crackle while a video plays (W-638, GitHub #64, 2027-01-02)

**State: where the sound is lost is known for one crackle, what took the air is not. Nothing is repaired. The driver now counts, so
that the next report can name it. Host tests only.**

What the report shows, and how each point is known:

- **Lost in the air (log).** bluetoothd wrote "A2DP packet flushed: L2CAP (chip) flush occured" three times within 115 ms, 32 seconds
  into a stream: three of five packets in a row, about 30 ms of sound each. It was the only such event in the 65 seconds of sound the
  log covers. The controller says this (HCI event `0x11`) when its flush timeout ends, and that clock runs from the packet's first
  transmission over the air (Core Specification Vol 4 Part E 6.19). A wait in the host or on the UART cannot cause it.
- **The headphones' buffer cannot hide it (inferred).** The latency was 161 to 216 ms, more than the gap, but dropped packets never come.
- **What it did not line up with (log and counters).** No LE scan command of the host, no CPU clock or heat limit, no sleep, no Wi-Fi
  disconnect, no UART overflow, backpressure or timeout. Wi-Fi was on 5 GHz and had scanned twice in 22 minutes.
- **What else was on 2.4 GHz (counters).** An LE scan (30 of each 300 ms), the pen's LE link, advertising, perhaps AirDrop's Wi-Fi
  (its state is not in the report). Interference in the room or a body between the two are just as possible.

What the references tell the chip (disassembly of HyperOS 3.0.303, sources of Linux and Android):

- **The daemon's failed command** ("status 701" is 700 + HCI status 1, Unknown HCI Command) is Write High Priority Connection, which it
  sends when a stream starts and ends, in the dialect of the Broadcom chip it believes in: SRS `0xfdd0 02 01 handle priority`, or
  `0xfc57` in the older form. Android's stack has such a command for Broadcom, Synaptics and Unisoc chips and sends a Qualcomm chip **nothing** in its place. So
  there is nothing to translate it to, and our answer stays. We take the word as the mark of a stream's start and end.
- **Coexistence.** HyperOS's Wi-Fi driver is told by its firmware when A2DP runs, and only shortens its passive scan on 2.4 GHz, when it
  is connected on 2.4 GHz and the chip cannot use both bands at once; neither holds here. ath12k sends no coexistence command
  ([wifi-bt-coex.md](wifi-bt-coex.md)). Linux also switches asynchronous SBS off; this is about two radios on 5 and 6 GHz, not Bluetooth's
  band. We have it as `piano-wifi-sbs=0`, off by default, and no reason here to change it.
- **HyperOS sends sound past the HCI** (A2DP offload), so its timing says nothing about ours.

**How to read the two lines** in the next report. Both use the uptime in ms; `now-ms=` is the time of reading. No name, no address.

```
machdep.piano_bt_audio_link: now-ms=N stream=1 streams=1 on-ms=64000 packets=2100 lost=3 bursts=1
  feed=41@N/0 hold=12@N/0 wire=4@N/0 air=161@N/2 | 1932761:3 in 115 air 161 [scan adv le1]
machdep.piano_wifi_scans: now-ms=N scans=2 running=0 | 1932000+3100 2g 1932010+630
```

| Word | Meaning | If it is large |
| --- | --- | --- |
| `feed=` | longest time between two sound packets from macOS, when, how many over 60 ms | bluetoothd or the CPU was late |
| `hold=` | longest wait of host bytes for the answer to a command of our own; counts over 20 ms | our advertising rotation or a scan start is in the way |
| `wire=` | longest single UART write; counts over 20 ms | our transport |
| `air=` | longest time in which the controller, with sound in its hands, reported nothing done; counts over 60 ms | the radio |
| after a bar | one event: when, how many packets were lost, within how many ms, the silence before it, what else was on: LE `scan`, `adv`ertising, AirDrop on channel 6 (`ch6`), LE links (`le`) | compare its time with the Wi-Fi scans |

A `2g` window over an event's time means a Wi-Fi scan on Bluetooth's band. `lost=0` with an audible crackle means the sound was not lost
here: look at `feed=`, `hold=` and `wire=` first, then above the HCI. The same flags at each event, and few events with that
part switched off, is the proof that would justify a change.

**Not verified:** the lines on a tablet, and any effect one of these radios has on the sound.

### The pen's reports come slower during a voice call (W-660, GitHub #60, 2027-01-03)

**State: the cause is open. Nothing about the link is changed. The driver now tells each LE link's timing and what changed it, so that one
report decides between the two explanations. Host tests only.**

What a user measured on v1.3.11, in a lesson of two hours with a Bluetooth headset and a Focus Pen M80p:

- In good times two reports came every 15 ms, about 130 a second. In slow ones 4 to 7 came together and the next 110 to 180 ms later: 28 to 55
  a second. So most reports did not come late but not at all (inferred: the pen keeps only a few).
- All three long slow times lay within a headset's voice link, and those three were set up while the pen was idle. Two links set up while the
  pen reported were good. Five cases prove nothing, and one slow moment after the lesson had no voice link.
- Once it became good again when the voice stopped, without a new connection of the pen.

| Explanation | For it | Against it |
| --- | --- | --- |
| The pen's timing became slower and stayed so: a longer interval, or events the pen may leave out | once slow without voice | macOS's own rule for LE input devices chooses 7.5, 11.25 or 15 ms and never more (`switchLEHIDsConnectionInterval` in 27.2's `bluetoothd`); the pen itself may still ask for more |
| The voice link takes the pen's turns | slow only with voice, in all three long cases; good as soon as it ended. Both repeat at a fixed rhythm (voice each 7.5 ms, the pen each 15 ms), so whether they meet would be settled once, at the set-up, which fits "all slow or all good" (inferred) | the moment without voice |

What the references do, as a guide to a repair:

- **Apple's low latency command is for sound, not for the pen** (disassembly). `bluetoothd` sends `LOW_LATENCY_PRIO_CONN` in the same branch as the
  priority of an audio link. LE links have commands of their own, by their names (`WRITE_HI_PRIO_LE_CONN`, `SET_UNIFIED_PRIORITY`). Whether it sends one for
  the pen is not known; the list of refused commands says so.
- **There is nothing to translate them to.** Neither HyperOS's Bluetooth library nor Linux's `btqca.c` and `hci_qca.c` send this chip a priority for an
  LE link. HyperOS asks for the fast interval only while it updates the pen's firmware. So the answer stays Unknown HCI Command.
- **The voice link is asked for as Linux does**: packet types `0380` and retransmission effort `02` are T2 of `esco_param_msbc`
  (`net/bluetooth/hci_conn.c`).
- NativeFocusPenPro (another tablet, a Focus Pen Pro) counts a link as slow above 30 ms or with a latency above 0, and asks macOS for a low latency then, through a private
  interface. That is the repair to try if the timing turns out to be the cause.

`machdep.piano_bt_links`, in each problem report; no address, no name:

```
now-ms=7450123 le=1 voice=1 changes=5 | 040 15.00/0/3000@7100345 rx=48211 | refused: fdd0.02.01 fc57
  | 7100340 040 new 30.00/4/5000 | 7100345 040 now 15.00/0/3000 | 7320111 042 voice 12+4 | 7320500 040 mac asks 11.25-15.00/0/3000
```

| Part | Meaning |
| --- | --- |
| `040 15.00/0/3000@7100345 rx=48211` | an open LE link: its number (`040`), the interval in ms, how many events the peer may leave out, the timeout in ms, since when (uptime in ms), and the packets that came. The pen's is the one whose `rx=` grows while it writes |
| `refused:` | the daemon's vendor commands this chip does not have, each once: the opcode, for `fdd0` with its two sub-opcodes. Never a parameter |
| `new`, `now` | the timing at the connection, and after a change |
| `mac asks`, `peer asks` | who wanted another one: shortest and longest interval, latency, timeout. `kept, status NN`: the change failed |
| `voice 12+4`, `voice off NN` | a headset's voice link: one turn every 12 slots of 0.625 ms, and 4 more for repeats; its end and the reason |
| `priority up`, `priority down` | the daemon's word for that link's priority: with the pen's number, macOS protects the pen |
| `gone NN` | the link ended, and why |

The last 16 changes are kept, oldest first. **How to decide** with a report from a slow time:

- Interval times (latency + 1) near the pause between two batches: the timing is the cause, and the line names who asked for it.
- 15 ms or less with latency 0, and `voice=1`: the voice link takes the turns.
- 15 ms or less with a latency above 0: the pen may be leaving out events. Compare with a good time; if both have the same latency, it is not that.

The kernel log has the same timing with each connection and change (`bt-lemask1: LE connection update …`). Each kind of event has its own
32 lines since this version; before, the data length changes used up all of them.

**Not verified:** the line on a tablet.

### A keyboard does not come back after the lock page (W-672, 2027-01-03)

A user of v1.3.11 reported it. Every 21 s the log had five failures with status 701, `Failed to add rule` and `addScanFilterByUUID failed
0x1812` (the HID service). **They are not the cause.** The cause is the sleep that v1.3.11 makes soon after the lock page; v1.3.12 has the
repair (§6h). No driver code changed for W-672.

**What the five commands are** (27.3.1's `bluetoothd`, arm64e, disassembled). All are Broadcom's LE_META, `0xfce9`; the first byte says which:

| Name in the log | First bytes |
|---|---|
| `ENA_FEATURES` | `01`, then four bytes of feature bits |
| `ADV_PCF_FEATURE_SEL` | `05 02 02` |
| `RESET_ADV_MATCHING_RULES` | `1e` |
| `ADD_ADV_MATCHING_RULE`, `…_ENHANCED` | `32` or `33`; `37` or `38` |
| `CONFIG_ADV_MATCHING_ADDRESS_LIST` | `35`, then `02` to clear |

- **701 is our answer, not the controller's.** The daemon's status is 700 plus the HCI error (measured: a link that ended with HCI reason 19
  is `STATUS 719` in its log). `StockH4.h` answers every vendor command it does not know with error 1, Unknown HCI Command, and sends nothing
  on. Measured on tablet 1: `bt-vendor1: macOS sent the vendor command fce9 … refused`. v1.3.11 has the same rule (read); its log does not
  name the opcode.
- **After the failure the daemon scans without a filter** (measured on tablet 1, the same macOS build, with service `0xfeaa`). 1 ms after
  the last failure: `Starting passive scan (300.00ms/30.00ms)`, 2 ms later `Scanning started successfully`, then devices of every kind are
  found. This goes on every 21 s on a tablet where nothing is wrong: it is the rescan timer of the search for nearby devices.
- **So the refusal stays.** It is the least of the three ways, and it works. Success would promise a filter that is not there. Android's
  form (`0xfd57`) was not tried on this controller: a tablet could only be read, and nothing needs it. It would save some work for the
  processor, no more. `stock_h4_host` holds the answer fast.

**How a paired LE keyboard really comes back** (measured on tablet 1 with another LE device): the daemon puts it in the controller's filter
accept list with the standard command (`Added to Filter Accept List with status:0`) and leaves a connection to that list pending. No scan
filter takes part. A classic keyboard calls the tablet by itself (page scan).

**What v1.3.11 did.** In the report `suspends` is 7 and `holds` is 7: each of the seven sleeps cut the controller's power and kept the
daemon's file. After the wake the driver sent 19 settings again (`BtHostConfig.h`), not the accept list and not the pending connection, and
the daemon, which heard of no loss, set up neither. So an LE keyboard waits for nothing. That a classic one fails too, because the daemon
still counts its old link, is inferred. The report does not say which kind this keyboard is.

**Since v1.3.12** the controller keeps its power, links, accept list and pending connection. Measured on tablet 1 (2027-01-03, 01:35, a
build with the last W-639 change): a sleep of 110 s with headphones linked. The link went on, sound-control data passed on it after the wake, no
`H4 fault`; 50 s later the headphones ended it themselves. **Not seen yet with a keyboard.**

| What is left | With v1.3.12 |
|---|---|
| The keyboard went to sleep by itself, or was switched off and on, tablet awake | the accept list or page scan brings it back; no change was needed (read; not tried with a keyboard) |
| The same while the tablet sleeps | it cannot wake the tablet (§6h). It connects after the wake; it may need another key by then |
| A restart, or the controller's power was cut after a fault | a new bluetoothd sets everything up again. Measured after a fault: 10 s later the accept list was filled, status 0 |
| **An LE keyboard with a changing private address** | **may not come back by itself, in any version** (below) |

**Open: private addresses.** Such a device changes its address every few minutes, and only its key (IRK) tells who it is. The daemon gives the
key to the controller with `0xfce9 02`, IRK (16 bytes), address type, address (6), and we refuse that as well (measured: `ADD_IRK_TO_LIST
completed with status 701`, one paired device). No use of the standard command for it (`0x2027`) was found in the daemon. So the controller cannot
know the keyboard behind a new address, and the accept list does not match (inferred; no such keyboard was there to try). Most keyboards
have a fixed address. It was not changed blind, because the translation is more than one command: the resolving list may not change during a scan,
advertising or a pending connection (Core Specification Vol 4 Part E 7.8.38), address resolution must be on (`0x202d`), and without
Device Privacy Mode (`0x204e`) the controller would begin to ignore devices that gave a key but use their fixed address, which
connect today. The order of the key's bytes is not proven either. It needs a tablet and such a keyboard.

**Tablet rows**, v1.3.12 or later, a paired Bluetooth keyboard:

| Step | Good |
|---|---|
| Lock, leave it 5 min on battery, power key, type | typing works at once or within seconds; log `the controller is back after the sleep`, no `H4 fault` |
| Keyboard off for 1 min and on again, tablet awake | connects within 10 s; `Added to Filter Accept List with status:0` for an LE one |
| Restart the tablet, press a key at the login page | connects within 10 s |
| The keyboard idle for 30 min, so that it sleeps, then a key | connects. If only this fails, suspect a private address |

## Fix-image gate

**HOLD under OWNER-1037.** The transport changes are host-only evidence. On the installed `v13.1y12u` Bluetooth stack,
the owner session still needs to establish pairing, typing and pointer input with Wi-Fi associated, then sleep/wake
reconnect with input from both devices and no manual daemon restart. Record a Wi-Fi-off recovery separately and identify
the first failing boundary in the capture. Use the result to decide whether the transport changes warrant a reversible
RAM comparison once the hold is lifted. Audio and PS=1 qualification each need their own evidence.

## Historical Bluetooth bring-up

These notes record the early UART, firmware, and macOS transport work, including the gates and assumptions at each stage.

Status update, 2026-11-17 (B9): the original BT1 run confirmed levels 1–3, shared rails/Wi-Fi coexistence, EE0 BT_EN,
SE6 UART protocol 2, 48/48 loopback and CTS low. A later same-name short run ended before the driver delay; its missing
lines are a harness failure, not a hardware regression. Level 4 firmware initialization and the new level 5 host transport
remain unconfirmed on the tablet.

`piano-bt=5` now prepares one complete **macOS 27.3 POSIX** path: stable private identity, registered `bluetooth` service
and ADT properties, `/dev/cu.BLTH`, a continuous H4 worker with backpressure, and the real IOBluetoothFamily singleton/user
client. The collection retains the consumer dependencies but gates their hardware personalities; without level 5 the
singleton resource is never published. This is not the iPadOS UART.SK transport. The daemon itself needs the Family user
client and its memory mappings during startup, even though public ObjC power/discovery APIs use CoreBluetooth XPC.

The installed bluetoothd and BlueTool use this path as they are (since 2026-12-27). `StockH4.h` answers what they ask of the
controller of a Mac and turns Apple's scan and wide-band commands into standard ones. Nothing of ours is mounted over a system
file, and the kernel and the desktop change together
([`tooling/native/piano-bluetooth`](../../tooling/native/piano-bluetooth/README.md)). Text below that names the patched daemon,
its runtime or `piano-bt-esco-hci` is history: voice always goes over HCI and the splitter is always on.

The original level 1–4 design predates the level 5 transport and the BSD imports documented in the per-file NOTICE entries.

Original design (2026-11-11): `package/PianoBluetooth` is a native kext with level 1 (a read-only survey), level
2 (power: the PMU rails through the helper shared with PianoWifi, BT_EN over SPMI), level 3 (the GENI UART at 115200 with RTS/CTS)
and level 4 (the controller set-up: rampatch and NVM from the tablet's own `bluetooth_a`, 3.2 Mbit/s, the unit's address), all
**host-tested, linked into the native KC, not run**: inert without `piano-bt`, the radio powered only from `piano-bt=2`.
**Owner decision 2026-11-15: path A approved** (patch Apple's bluetoothd; binary analysis of the daemon for our 26C5035r build for
interoperability; Apple binaries and patched copies never in the repo, our offsets/notes may). The plan was A0 first, then
the levels on the tablet, then the patch. The first `bt1` image used the production Wi-Fi arguments of the time and was
queued by ready line for the levels 1–3 boot. The shared rails helper is `package/include/PianoWcnRails.h` (§7.1, its words
in PianoA830). The change PianoWifi makes to use it is §7.2. The
macOS side is the hard half: §5 is its verdict. The batched tablet test list is §8.4. Template: `README.md`.

### 1. Purpose and gate

Keyboards, mice and headphones without a cable (Ubuntu: "pairing, file transfer and audio work"). Gates nothing in M1–M5; daily use,
after B7/B10 in the backlog order (`../BACKLOG-hardware.md` §3). The chip half (power, UART, firmware, HCI) is well specified by
Ubuntu and has a hardware-verified UniXNU precedent on SM8550 (§4); the macOS half has no kernel transport to plug into (§5).

### 2. Hardware facts

Sources: DT = `out/inputs/piano-boot.dtb` (Ubuntu's running DT); KDTS = the Ubuntu kernel's `sm8750.dtsi` / `sm8750-xiaomi-piano.dts`
(piano/dev 7f8d6bed); GCC/RCG/PINS/PGPIO = its `gcc-sm8750.c`, `clk-rcg2.c`, `pinctrl-sm8750.c`, `pinctrl-spmi-gpio.c`; FW =
`xiaomipad-8pro-mainline/firmware/piano-bluetooth-rom20.json`; SHENG = UniXNU-sheng `porting.toml` / reports (SM8550, measured).
Every value is in `package/PianoBluetooth/BtHw.h`.

| Item | Value | Source | State |
|---|---|---|---|
| Serial engine | QUP2 (`geniqup@8c0000`, wrapper version at +4) SE6 = `serial@898000` (`qcom,geni-uart`, 0x4000), "UART14", GIC SPI 461 level-high (INTID 493); no `dmas` (Linux runs it in SE DMA mode on the wrapper's stream) | DT | verified |
| Child | `bluetooth` (`qcom,wcn7860-bt`): six supplies, all PMU outputs (aon, btcx, btcmx, rfa 0.9/1.3/1.9 V); `max-speed` 3200000; no `enable-gpios`, so Linux powers it through the PMU's sequencer | DT | verified |
| Pins | gpio24 CTS, gpio25 RTS (`qup-uart14-cts-rts`, pull-down), gpio26 TX, gpio27 RX (`qup-uart14-default`, pull-up), all function 1 = `qup2_se6`, 2 mA; at hand-over: needs-boot | DT, KDTS comments, PINS | verified (DT) |
| Flow control | 4-wire, hardware RTS/CTS both ways (KDTS: "TX/RX plus CTS/RTS for hardware flow control"); the engine reports RX (`SE_GENI_IOS` bit 0) and CTS (bit 1, low = asserted) and drives RFR itself or by hand (`SE_UART_MANUAL_RFR`) | KDTS, `qcom_geni_serial.c` | verified (source) |
| Baud rates | 115200 at power-up; 3.2 Mbit/s operating (DT `max-speed`; "Baud index 0x11 (3.2 Mbaud) in every stock gngbtnv20 NVM") | DT, KDTS | verified |
| Serial clock | GCC vote word `0x52010`: bit 0 core, 1 s-ahb, 2 m-ahb, 3 core2x, 10 s6; CBCRs m-ahb `0x23298`, s-ahb `0x2329c` (both hardware-gated), core `0x232a0`, core2x `0x232b4`, s6 `0x1e76c`; source RCG `0x1e77c` (DFS-capable), parents TCXO / GPLL0 / GPLL7 / GPLL0-even. 115200 × 16 = 7.3728 MHz ÷ 4; 3.2 Mbit/s × 16 = the 51.2 MHz table entry ÷ 1 (SHENG: "51.2 MHz serial source and 16x oversampling") | GCC, RCG, SHENG | verified (source); state at hand-over: needs-boot (level 1) |
| QUP core clock | interconnect `qup-core` = BCM "QUP2", which Linux keeps alive (`keepalive`) | the kernel's `interconnect/qcom/sm8750.c` | inferred: on at hand-over (level 1's core/core2x lines) |
| SE protocol | the wrapper has no `firmware-name`, so the boot chain loads the UART protocol into SE6 (Linux would refuse otherwise); SHENG read revision 0x204 (protocol 2) on SM8550 | DT, `qcom-geni-se.c` | inferred; level 1/2 reads `GENI_FW_REVISION_RO` |
| SMMU | the wrapper's stream `0x423` (SE DMA); FIFO mode needs none | DT, SHENG (same on SM8550) | verified (DT); entry at hand-over: needs-boot |
| BT_EN | pm8550ve "f" (`pmic@5`) GPIO 3 = PPID `0x58a` (`gpio@8800`, page 0x88 + n − 1); stock state ("bt_uwb_en"): function normal, VIN1, no bias, output low. A PMIC GPIO: driving it is an **SPMI write** (MODE_CTL 0x40 output, DIG_OUT_SOURCE_CTL 0x44 bit 7 = level, EN_CTL 0x46 bit 7), possible only if its APID's owner is the apps EE (0) | DT, KDTS, PGPIO, k27 0057 (the SPMI write channel) | verified (DT); owner: needs-boot (level 1) |
| PMU | `wcn7860-pmu`, shared with Wi-Fi: six SoC rails in (vddio `l3f` 1.8, vddio1p2 `l2f` 1.2, vddaon `s5f`, vdddig `s4d`, vddrfa1p2 `s7i`, vddrfa1p8 `s3g`), WLAN_EN tlmm 16, BT_EN as above, SW_CTRL tlmm 18 | DT; `wifi.md` §2 | verified |
| Firmware | the stock **`bluetooth_a`** FAT image, directory `image/`: `gngbtfw20.mbn` (232436 B, the ROM 0x20 rampatch, an ELF), `gngbtnv20.bin` and 25 `gngbtnv20.bXX` (13399 B; b2e/b3e 13291), picked by board id. Not `modem_a` (that holds Wi-Fi's `image/peach/`); "bdwlan" is a Wi-Fi board-file name | FW | verified on saved partition: 8 MiB GPT prefix of declared 64 MiB FAT16; all 27 file sizes/hashes match the third-party upstream pins. Live mount pending. |
| Address | the controller reports its NVM's default address: Ubuntu sees it "unconfigured" and sets the unit's own (from the stock system, written by the installer) with MGMT Set Public Address = vendor `0xfc14`. The unit's address is private: never committed, never logged | `device/bluetooth/README.md`, btqca | verified (behaviour) |

#### 2.1 One PMU, two radios

The PMU is one power unit with two enables. Linux (`pwrseq-qcom-wcn.c`, the wcn7860 entry) models it as one shared unit (the six rails,
reference-counted) under two targets: "bluetooth" = rails, then BT_EN high, then 50 ms; "wlan" = rails, then WLAN_EN high, then 50 ms;
no gap is required between the two enables on this part, and since K:f46f8386ed88 no RF clock is voted (Bluetooth works without it on
Ubuntu). So: **the rails are shared and must stay up while either radio runs; the enables are independent.** PianoWifi's level 2 votes
the six rails (only ever adding, never lowering, the UFS PHY's LDOs untouched) and drives WLAN_EN; it never touches BT_EN and, by
default, never withdraws a rail (`piano-wifi-release=1` aside). The contract between the two drivers is the shared helper of §7.1
(built; PianoBluetooth uses it, PianoWifi after the change of §7.2).

### 3. Ubuntu as the specification

Kernel `piano/dev` 7f8d6bed (`unixnu-research/ubuntu-ref/kernel`; v1.1.0 = d2710cd1), behaviour only (GPL-2.0, §11):
`drivers/bluetooth/hci_qca.c` (`qca_setup`, `qca_power_on`, `qca_set_speed`, `qca_set_baudrate`, the WCN7860-only `peri_set_baudrate`
from commit 490bebf5dd8f, IBS `send_hci_ibs_cmd`), `btqca.c` (`qca_read_soc_version`, `qca_uart_setup`, `qca_download_firmware`,
`qca_tlv_check_data`, `qca_read_fw_board_id`, `qca_get_nvm_name_by_board`, `qca_disable_soc_logging`, `qca_read_fw_build_info`,
`qca_check_bdaddr`, `qca_set_bdaddr`), `drivers/tty/serial/qcom_geni_serial.c` (`port_setup`, `set_termios`, `geni_serial_set_rate`,
`get_mctrl`/`set_mctrl`), `drivers/soc/qcom/qcom-geni-se.c` (`geni_se_init`, `geni_se_config_packing`, `geni_se_clk_freq_match`),
`drivers/power/sequencing/pwrseq-qcom-wcn.c`. The sequence, as `QcaCodec.h` re-expresses it:

1. Power: rails, BT_EN, 50 ms. Host UART 115200, 8N1, RTS/CTS.
2. EDL version (`0xfc00` [0x19]) → Command Complete `00 19 ..` with product, patch, ROM, SoC ids; ROM code = 0x20 for piano's part.
3. WCN7860 only: IBS WAKE_IND (0xfd), 10 ms, the raw 7-byte frame `31 00 f1 ff 02 02 <code>`, 100 ms.
4. Flow control off (RTS deasserted), vendor baud `0xfc48` [0x11], line drained, 1–10 ms, host to 3.2 Mbit/s, flow control on.
5. Rampatch `gngbtfw20.mbn` in 243-byte EDL segments (`0xfc00` [0x1e][len][data]); as an ELF only the last segment is acknowledged.
6. 10 ms; board id (`0xfc00` [0x23]); NVM `gngbtnv20.b<id>` (else `.bin`), its tags patched (Linux: 17 in-band sleep bit and baud byte,
   27 deep sleep; ours: §6h), every segment acknowledged.
7. SoC logging off (`0xfc17` [0x14 00]); HCI_Reset; build info (`0xfc00` [0x20]); Read BD_ADDR vs the NVM's default → the address.
8. The HCI core afterwards (`net/bluetooth/hci_sync.c`, `hci_dev_open_sync`/`hci_init1_sync`): the configured public address
   (`set_bdaddr` = `0xfc14` [6 bytes, most significant first], answered by a Command Complete), then HCI_Reset, then Read Local
   Features / Read Local Version / Read BD_ADDR.

Around sleep (`ubuntu-history/kernel.md` §2.4, K:7291c862688c, K:a2b4feb14264, K:386c1f901aa0): the UART is force-suspended in system
sleep (else its clocks and bandwidth stay on), and quiesced in this order: stop RX/TX, clear sequencer and DMA status, mask the SE IRQ,
wait for handlers; a level IRQ answered "not mine" once disabled the Bluetooth UART for good.

### 4. UniXNU templates, and what can be borrowed

| Piece | Where | Licence | Use |
|---|---|---|---|
| The whole path on SM8550 + WCN7850, same SE6 at 0x898000, INTID 493, stream 0x423: clocks, pins, BT_EN, SE DMA through a bypass bank, RX wake, WcnPower's shared rails; on iPadOS 27 pairing, AirPods, A2DP, Wi-Fi coexistence measured | UniXNU-sheng `package/BluetoothProbe.cpp`, `WcnPower.h`, `porting.toml` | BSD-2-Clause-Patent | design and facts (UPSTREAM); its pins and TLMM BT_EN are not piano's |
| Linux btqca/GENI/H4/IBS compiled byte-identical into XNU; the UART.SK (iPadOS) and `/dev/cu.BLTH` (macOS) front ends; version-locked bluetoothd patches | `unixnu-research/QcaBluetooth` | GPL-2.0-only core, APSL transport, BSD front end and patchers | **not used**: GPL core = specification only here; the patchers are binary analysis of Apple's daemon (§5.3 A) |
| Kext shape, register-model tests, SPMI observer, read-only SMMU scan | PianoUsbHost, PianoPower `SpmiObserver.h`, PianoWifi `WifiSurvey.h` | BSD (this repo) | level 1 |
| Firmware read in place from a FAT partition through NativeUfs | PianoWifi `WifiFirmware.c`, PianoPower `FatVolume.c` (compiled in, not copied) | BSD (this repo) | level 4 (`BtFirmware.c`): `bluetooth_a`, directory `image/` |
| SPMI write channel (owner EE 0 checked, read back) | k27 0057 (`patches/k27/0057-…`), PianoTorch `TorchCore.h` | this repo | level 2's BT_EN |
| cmd-db lookup, RSC layout, the VRM transaction | PianoKeyboard `CmdDb.h` (included), PianoWifi `vrmLocked` / PianoKeyboard `voteLocked` (re-expressed: `BtRpmh.h`) | BSD (this repo) | level 2's rails when Bluetooth comes first |
| IOHIDDevice publication | PianoKeyboard, PianoTouch | BSD (this repo) | §5.3 C |

### 5. IOKit family / ABI: the macOS side

#### 5.1 What the macOS 27 KC has (vma2 26A434: Info.plists and class-name strings only)

- `com.apple.iokit.IOBluetoothFamily` 9.0.0: personalities `IOBluetoothHCIController` (IOClass on `IOResources`, a singleton) and two
  `AppleUSBHostMergeProperties` ones that put `UsbUserClientEntitlementRequired = com.apple.bluetooth.control` on Apple's own USB
  Bluetooth devices (idVendor 0x05ac, a product list) and a Mac Pro 6,1 Broadcom hub. Its classes: `IOBluetoothHCIController`,
  `IOBluetoothHCIUserClient`, `IOBluetoothDevice`, `IOBluetoothL2CAPChannel`, `IOBluetoothHIDChannel`, `IOBluetoothServiceNub`, memory,
  timer and work-loop helpers. **There is no host-controller transport class**: no `IOBluetoothHostControllerTransport`,
  `…UARTTransport`, `…USBTransport`, no `AppleBluetoothHostControllerUART` (neither a personality nor a class-name string). The kernel
  transport layer of older macOS is gone; the HCI transport lives in `bluetoothd`.
- What feeds bluetoothd on Apple's own hardware: `AppleConvergedPCI` (IOPCIMatch Broadcom 14e4:5fa0/5f69/5f31/5f71/5f72/5f83) +
  `AppleConvergedIPCOLYBTControl` (Skywalk) for Apple-silicon Macs; `AppleBluetoothModule` (IONameMatch `bluetooth` on
  `AppleARMIODevice`, and on `AppleOnboardSerialSync` for UART parts) + `AppleOnboardSerial` (`…SkywalkInterface`, `…BSDClient`), whose
  `AppleOnboardSerialSync` comes from `AppleSamsungSerial` (IONameMatch `uart-1,samsung`: Apple's UART hardware); IOUSBHost user
  clients for USB controllers. HID devices: `IOBluetoothHIDDriver`, `AppleBluetoothHIDKeyboard/Mouse/Multitouch` on
  `IOBluetoothL2CAPChannel`, i.e. fed by bluetoothd too.

#### 5.2 What bluetoothd does natively today (measured: its stderr in the console of the 2026-11-11 native runs)

It starts (`MobileBluetooth-2700.51`), finds no `BT_DEVICE_ADDRESS`, reports `marconi-bt: Unable to match bluetooth service in device
tree` and `bluetooth: Unable to match bluetooth service in device tree`, `Not a valid MAC address (all 00s)` for both, and
`FindLocalMacAddress did not find bootargs for random address generation`; then nothing more. So its entry point is a device-tree
service named `bluetooth` with a MAC: the contract UniXNU-sheng's board meets (ADT `bluetooth` node, `device_type` bluetooth,
`transport-encoding` 1, `transport-speed` 3200000, a matching IOService with `local-mac-address`).

#### 5.3 Options

| | Option | Private ABI | Effort | Main risks |
|---|---|---|---|---|
| A0 | **Probe Apple's stack, no patching**: the ADT `bluetooth` node + IOService (transport properties, `local-mac-address` from the private address) and a BSD serial device carrying H4 to the controller that PianoBluetooth has set up (the `/dev/cu.BLTH` model, written fresh); boot the stock daemon with `vmm-present` 1 and 0 and read what it opens and sends (its log and the bytes on our device; observation, no binary analysis) | none | ~1 week after level 4 | the daemon assumes a Broadcom chip (sheng's macOS 27.3 run stopped at a Broadcom vendor command) and has a virtual-machine check (QcaBluetooth patches one; our identity is VirtualMac2,1) |
| A1 | A0 + our serial device answering the vendor commands the daemon was **observed** to send (Broadcom-style), passing standard HCI through | none, but a moving target per macOS release | 2–4 weeks, only if A0 shows a short, fixed list | firmware-load and chipset paths may go beyond a few commands; Settings/pairing unproven anywhere on macOS |
| A | QcaBluetooth's route: a version-locked patch of bluetoothd (controller type 0, VM check, chipset default 0) for our 26C5035r build (the same build their macOS adapter targets; their pin 24A446 is iPadOS) | Apple daemon internals | 3–6 weeks | **approved by the owner 2026-11-15** (Apple binaries and patched copies never in the repo, our offsets/notes may); their macOS 27.3 run died on the daemon's Broadcom-default chipset (a vendor command the controller never answers, restart loop) — the chipset-0 default is the fix, unrun there; pairing keys need the keychain (AppleKeyStore, which native boots do not have; their fallback keeps root keys in memory) |
| B | A USB-HCI shim: present the controller as a USB Bluetooth device | AppleUSBHostController (virtual host controller) or AppleUSBUserHCI's user-client protocol, plus IOUSBHostFamily natively (`usb-host.md` §5.2: links only with ten stand-ins) | 4–8 weeks | more private ABI than A and the same daemon gate (public reports: macOS 12+ needs bluetoothd patched for third-party USB controllers, e.g. BlueToolFixup): **not easier** — rejected |
| C | **Our own HID host, no bluetoothd**: HCI host + L2CAP + SMP (LE Secure Connections) + ATT/GATT + HID-over-GATT, then BR/EDR (SSP, HID on L2CAP PSM 0x11/0x13), publishing `IOHIDDevice`s (PianoKeyboard's proven shape); pairing by a control socket + `pianobt` CLI; link keys under `/private/var` (mode 600) | none | keyboards/mice 6–10 weeks (LE first); A2DP source (AVDTP + SBC + an IOAudio2 output) +6–8 weeks | no Bluetooth menu, AirPods features, Continuity or Bluetooth File Exchange; interoperability and pairing-security work is ours; fresh code (BTstack's licence and BlueZ's GPL rule them out; Apache-2.0 stacks like Zephyr's host are candidates) |

#### 5.4 Verdict

The chip side is a two-to-three-week job on known ground (levels 1–5, §8). The macOS side has no supported kernel transport in macOS 27:
**do A0 first** (cheap, licence-clean, and the only way to learn what the stock daemon accepts without analysing it); if it stops at
chipset/VM gates, as is likely, choose between **C** (licence-clean, keyboards and mice in about two months, headphones later, no Apple
UI) and **A** (the full Apple experience, by owner decision only, like `wifi.md`'s IO80211 option). B is not a shortcut. My
recommendation: C for input devices, A kept open for audio if the owner accepts binary patching of bluetoothd.

### 6. Boot args

| Boot arg | Default | Effect |
|---|---|---|
| `piano-bt=N` | 0 (probe() declines, nothing mapped) | 1 the read-only survey; 2 + power (rails, BT_EN); 3 + the UART; 4 + the controller set-up (5 and up run 4). Below 2 the radio is never powered |
| `piano-bt-delay=S` | 0 | Optional diagnostic wait, capped at 600 seconds. Wi-Fi and Bluetooth serialize PMU and SPMI accesses (§7.2). |
| `piano-bt-se=0` / `piano-bt-smmu=0` / `piano-bt-hwcg=1` | 1 / 1 / 0 | level 1 only: skip SE6 even when clocked / skip the SMMU / count a hardware-gated AHB branch with its vote bit as running (level 3 always does) |
| `piano-bt-spmi=0\|1` | 1; 0 at level 1 when `piano-wifi-spmi=1` or `piano-wifi≥2` | level 1's BT_EN reads (levels ≥2 read BT_EN regardless, under the PMU lock) |
| `piano-bt-baud=B` | 3200000 | the operating speed (a QCA baud code: 115200 stays at the initial speed; 921600, 1000000, 2000000, 3000000 are fallbacks) |
| `piano-bt-peri=0` | 1 | no WCN7860 peripheral baud frame (`31 00 f1 ff 02 02 code`, Ubuntu-only) before the vendor baud command |
| `piano-bt-reset0=0` | 1 | no HCI_Reset at 115200 before the version request (its answer is only noted) |
| `piano-bt-loop=0` | 1 | no internal loopback self test at level 3 |
| `piano-bt-release=0` | 1 | never withdraw a rail enable (on a failure, at sleep): the rails stay voted like PianoWifi's default. Even with 1 nothing is withdrawn while another owner runs, or while an unpatched PianoWifi (`piano-wifi≥2`, not an owner in the helper's word) does |
| `piano-bt-blind=1` | 0 | vote a rail whose PMIC state could not be read (PianoWifi's `piano-wifi-blind`) |
| `piano-bt-addr=0` | 1 | keep the NVM's default address even when the ADT has the unit's own |
| `piano-bt-stop=N` | 0 | return after step N (201..205, 301..306, 400..412); the state of that step stays (a sleep still takes it down) |
| `piano-bt-nvm-bid=B` | 0x2e | level 4+: the board NVM `gngbtnv20.bB` when the controller reports board id 0x0000/0xffff (or the read fails); 0 loads the generic `gngbtnv20.bin` (btqca's rule, the behaviour before bt-nvm1); a missing board file falls back to `.bin` and says so. A real nonzero board id is never overridden (§8.8); `machdep.piano_bt_nvm_bid` at run time (level 5, the next climb) |

### 6h. System sleep with the controller's power on; a keyboard or mouse wakes the tablet (W-639, 2027-01-02)

Host tests only; the tablet rows are below. Needs the kernel with patch 0238.

**What was wrong.** The sleep cut BT_EN. A controller without power hears no keyboard, and gpio27 was no wake source, so only the
tablet's own keys ended a sleep.

**Two ways to sleep with the power on.** Either way BT_EN and the rails stay, the daemon's file is held, and links, accept list and
configuration go on after the wake without a reset.

| | In band | Parked (held by flow control) |
|---|---|---|
| When | the controller answers our `fe` with its own | it does not, or it cannot be asked (see below) |
| RTS during the sleep | low: it may send | high: it may not; it keeps what it has until the wake |
| A keyboard or mouse | wakes the tablet | does not; the tablet's own keys and cover do |
| From | Linux, the stock system | [yzddmr6/onepluspad-2pro-macos](https://github.com/yzddmr6/onepluspad-2pro-macos) `uartSuspend` / `uartResume`, the same controller, in use on that tablet |

**What the reference does.** The stock device tree gives the Bluetooth UART a wake interrupt on gpio27, falling edge, with the wakeup
byte `0xfd` (`hs_uart_wakeup`). Linux's `hci_qca.c` uses the controller's in-band sleep (HCI_IBS: `fe` I sleep, `fd` wake up, `fc` I am
awake): `qca_suspend` sends `fe`, waits up to 200 ms for the controller's own and leaves it powered; `hci_suspend_sync` pauses the
scans. A bonded keyboard reconnects to the controller (page scan, or the LE accept list), which then sends `fd`.

**What ours does now** (`BtSleep.h`, `BtBringup.h`, always on; the boot argument `piano-bt-ibs` is gone):

- The NVM asks for the in-band sleep (below). After the last HCI_Reset of the set-up one `fd` must be answered with `fc`; otherwise
  the line runs as before and the system sleep parks it. The answer does not prove that the controller sleeps: its ROM answers
  too. The controller is to sleep by itself between packets; every `fd` is
  answered between two packets of ours. Our side stays awake while the tablet is, so nothing we send waits for a wake.
- At the sleep: the stream at rest between two packets, an unfiltered LE scan off (a stranger's advertisement must not wake the tablet; the
  accept-list scan stays), `fe`, the controller's `fe` within 200 ms, the UART and its clocks off, its pads GPIO inputs with TX high
  and RTS low. BT_EN and the rails stay. The kernel arms PDC pin 84 (gpio27).
- No `fe` from the controller: RTS not ready, what the receiver still has goes to the daemon's buffer (which keeps 2040 bytes free for
  it), then the same UART stop with RTS high. It works inside a packet of either direction: both streams go on at the next byte.
- At the wake: the UART anew with RTS not ready, then ready; after an `fe` of ours `fd` every 100 ms up to ten times; the scan on again.
  File, links and accept list go on. A controller that got no `fe` is asked with `fd` too: awake it answers as well (the set-up's two
  are). The exceptions are a controller that did not answer in the set-up, a sleep inside a packet of ours, and a stream buffer more than
  half full. There a dead controller shows only at the daemon's next command: a send that it does not take ends in a fault after 1 s;
  one that it takes without an answer is left to bluetoothd's own time-out, whose end is not known.
- The wake is a dark one. The key or movement that follows lights the display ([policy.md](../policy.md) §15).

**When it is parked instead of asleep**: the handshake was not answered; the kernel has no 0238; the stream is not at rest in 500 ms; the
controller does not sleep in 200 ms; the limit below.

**When the power is cut**: the controller is not running; a fault of the line; the daemon closed its file; no answer after the wake (about
1 s); shutdown. The next climb starts from BT_EN low, and the daemon's file is always retired, so bluetoothd starts anew.
`BtHostConfig.h`, which sent a kept file's configuration again, is gone.

**A retired file (2027-01-03).** Measured on a tablet (27.3): a sleep cut the power, and 55 minutes later the same bluetoothd still ran, at 115 %
CPU, with a failed write after the other; SIGTERM did not end it in 8 s. Its UART code (27.2.1, disassembled: `RxLoop` and the write of
`bm3_uart.c`) explains it. Any read that fails or is empty ends the receive thread and nothing else, whatever the error number. A
write that fails returns an error, and the caller tries again. So no answer of ours makes it leave; only a write that takes longer than 1 s
aborts it. What each call gets: while the power is off a write fails with `EIO` at once and a read waits; from the end of the climb or
teardown on every read fails with `ESTALE`, every write with `EIO`, and `select` says ready.

So `QbtTty.c` ends the owner: 2 s after the climb or the teardown, if the file is still open and the pid that opened it is still the same
process (`proc_uniqueid`), it gets SIGKILL, once for each retirement. The 2 s are twice bluetoothd's own limit for a write, for
one that is about to abort; nothing else of it is waited for. launchd starts it again at once, or 10 s after its last start
(`ThrottleInterval`). Log: `[bluetooth tty] pid=N kept the retired file for 2000 ms: ended, launchd starts it again`; `ended=` in
`machdep.piano_bt_poll_state`. This holds for a sleep that cut the power, every fault, and a parked controller that does not answer.
The sister projects end no process. yzddmr6/onepluspad-2pro-macos (6ee14162) lets the same file go on once it is opened again. The OPPO port
(#261, #424) keeps the file, starts the controller again and then hands bluetoothd an invented HCI Hardware Error event, which it says makes
it connect its devices again. That would be gentler, but it depends on a receive thread that still runs, and is not tried here.

**Lost framing at the wake (2027-01-03).** Measured on a tablet (v1.3.12-rc8, parked way): after each of four real sleeps of 71 s and more, with
and without a link, the controller was "back after the sleep" in 3 to 6 ms, and the first read after it ended in `H4 fault`.
`piano-bt-h4-framing-losses` counted all four; hardware errors, vendor crashes and overruns stayed 0. `piano_bt_park_test=1` (100 ms down, no system
sleep) never failed.

- Not the cause (read in the code): a resume drains nothing at step 306; RTS stays not ready until the whole UART is up; the speed is the
  3.2 Mbit/s from before the sleep (the step's text said 115200, now corrected); the decoder keeps its place over the sleep.
- What differed from the references: our receiver was started at step 304, and the pads became the UART's only at step 306. In yzddmr6's `uartResume` and in
  Linux (`geni_se_resources_on` selects the pins, `start_rx` comes later) the pads come first. Now ours does so too: pads, 200 µs, receiver, RTS ready.
- Inferred, not proven: in a longer sleep the controller lets go of its TX. Our parked gpio27 has no pull, so the line is low, and the
  receiver took the pad's return for a break, one `00`. That fits that 100 ms is not enough. The simulator models it this way.
- No byte is discarded and nothing is tried again. Linux logs such a byte (`Frame reassembly failed`), drops that buffer and goes on; here
  it stays a fault, because what was lost with it is not known.

The fault line now says which it was: `bt-path1: H4 fault (lost framing, 1 x 00 where a packet starts, 0 bytes after the start or the last
sleep, UART status 08000800), endpoint unavailable` (an example), or `Hardware Error, code NN`, or `the controller's crash event`. The byte is the one
that should have been a packet type; no other byte of the stream is logged. In the status, bits 9 to 12 are parity, framing and break.

| The line says | It means |
|---|---|
| `N x 00`, 0 bytes, bit 11 or 12 set | a break on the line: the receiver still sees the line low after the pads are back |
| another value, 0 bytes | a piece of a packet: bytes were lost at the stop before the sleep or at the start after it |
| more than 0 bytes | the stream was good after the wake and broke later |

The shared PMU lock that Wi-Fi held in that log is harmless. The 1 ms is ours and only for the optional release at a teardown; Linux waits on a mutex
without a limit. "Nothing changed" means that the rails stay on and only Bluetooth's ownership is dropped. The next open checks every rail again
with the usual limit, and the last owner's release turns them off.

**Why nothing wakes the tablet while it is parked.** With RTS high the controller sends nothing, so gpio27 does not move. Its own RTS
(gpio24) says only that it can receive; H4 has no line for "I have something". With RTS low its first byte would move gpio27, but all it
sends until the UART runs again is lost, and the resume takes far longer than an event, which is some tens of microseconds. The framing could be found
again (send a command, search for its Command Complete). The lost events could not: a connection, a disconnection or returned credits that the
host never hears of leave it with a wrong picture of the links. No reference does it either: Linux wakes by the in-band `fd` only, and
`hci_suspend_sync` even disconnects every device before the sleep; and no Bluetooth device is in the other port's list of what wakes its tablet. So a wake
by keyboard needs the in-band sleep.

**First row on a tablet (2027-01-02): the controller did not sleep.** One 20 s sleep, no device, a scan of bluetoothd's running: no
`fe` in the 200 ms after ours, the power cut (this was before the parked way), the rest of the sleep fine. In the 7 minutes before, it had sent no in-band byte
of its own: the two counted are its `fc` to the set-up's two `fd`, and LE reports came without an `fd` before them.

What the stock system shows (a log of the same tablet model, and its Bluetooth HAL, disassembled):

- There the controller sends `fe` by itself, 40 to 176 ms after its `fd` (295 times, median 48 ms; 276 of them with the host asleep, 19
  with the host awake). So it needs no `fe` of the host, and 200 ms is long enough. A scan only wakes it between two sleeps.
- For this chip (product ids above 0x0a) the HAL writes the baud code to tag 17 `data[1]` and the in-band sleep to **tag 27 `data[1]`
  bit 0**. Tag 17 `data[0]` bit 7 and tag 27 `data[0]` bit 0, which Linux sets for every part and we did too, belong to the older chips.
  `patchNvm` now does as the HAL. All 26 board files of this chip have the bit set already, so this alone may not be the cause.
- Before the rampatch the HAL gives the chip's peripheral core, which owns the UART, a firmware and an NVM of its own
  (`gngperifw20`, `gngperinv20.bin`, both in `bluetooth_a`). That NVM has the same two tags, with an in-band sleep bit of its own. Neither
  Linux nor this driver loads them. This is the **next candidate**, not proven: packet type `0x31`, then `00`, opcode `0xfff0` (5 version,
  6 segment of up to 243 bytes, 8 arbitration) or `0xfff1` (0 activate, 2 baud, 3 reset), length, sub-opcode, `00`; answers are type
  `0x34`. Order: `fd`, version, baud, arbitration, download, reset, `fd`, (a step for the security core), activate.

**Each park says what happened**: a line `bt-park1:` in the kernel log and `machdep.piano_bt_park_test`. `way=` is `in-band`, `parked` or
`cut`; `slept-at-ms` after our `fe`, or
`never`; `rx` bytes and the first four (packet headers, no address); `after-w/s/a` and `setup-w/s/a` its `fd`/`fe`/`fc` since our `fe` and
since the set-up; `host` the daemon's last four commands, newest first, and their age; the scan, advertising and links; `back-ms` until it
answered again. As root, `machdep.piano_bt_park_test=1` parks and resumes it once without a system sleep. That test listens for 2 s
instead of 200 ms, goes the same ways (a controller that stays awake is parked for 100 ms), and does not count for the limit below. `=2` cuts the
power, as a sleep without an answer after it does: the way to try a retired file.

| The line says | It means |
|---|---|
| `way=in-band`, `slept-at-ms` below 200 | it works: go on with the rows below |
| `slept-at-ms` 200 to 2000 | too short a wait |
| `way=parked` | links and file go on, no wake by keyboard; the rows below say why it stays awake |
| `way=cut` | `result` has the fault; Bluetooth starts anew |
| `never`, `setup-w/s/a=0/0/…` | the in-band sleep is not on in the controller: the peripheral core's firmware and NVM next |
| `never`, but `s` in `setup` counts up | it can sleep and something keeps it awake: `rx`, `host`, `scan`, `adv`, `links` |
| `result="the controller did not answer WAKE_IND"` | our `fe` put it to sleep without a word, and it did not wake |

**Limit on wakes.** Five wakes by Bluetooth in a row without the display being lit, one more for each half hour; then the next sleep parks
the controller. Neither Linux nor the stock system has such a limit: this is ours. A lit display clears the count.

**Cost (not measured).** The controller asleep with its page scan is taken as 1 to 2 mA, +0.01 to 0.03 % an hour of a 9200 mAh battery, over
the 0.32 % an hour measured for W-611. A dark wake is about 10 s of a running system. A parked controller stays awake; what that alone costs is
not measured. The only figure is the other tablet's: "a night asleep: about 2 % of the battery" for the whole tablet, its controller
parked this way (its `docs/CAPABILITIES.en.md`).

**What to read.** `ioreg -rc PianoBluetooth | grep piano-bt-sleep` (`in-band= parked= cut= bluetooth-wakes= last=`), `machdep.piano_bt_poll_state`
(`holds=` sleeps that kept the file, `retired=` sleeps that cut it off, `ended=` owners ended), and the lines `bt-sleep1:` in the kernel log.

**Tablet rows**, on battery, nothing on USB, a bonded Bluetooth keyboard (then a mouse), new kernel collection:

| Row | Do | Pass |
|---|---|---|
| The controller's sleep (first; no system sleep) | `sudo sysctl machdep.piano_bt_park_test=1; sleep 3; sysctl -n machdep.piano_bt_park_test`, ten times without a device and ten times with one | `way=in-band` or `way=parked` each time, never `cut`; `n=` up by 1, the device goes on |
| A retired file (no system sleep) | `pgrep -x bluetoothd; sudo sysctl machdep.piano_bt_park_test=2; sleep 20; pgrep -x bluetoothd; sysctl -n machdep.piano_bt_poll_state`, twice, at least 30 s apart | another pid each time, `ended=` up by 1, the log line above; a linked mouse comes back by itself; bluetoothd below 5 % CPU a minute later |
| Links over a sleep | a mouse or headphones linked, sleep 5 min, wake by the power key, then the same after 60 min | log: `the controller keeps its power`, `the controller is back after the sleep`; the device goes on or reconnects by itself within seconds; `holds=` up by 1, `retired=` and `cut=` unchanged |
| AirPods over a sleep | AirPods linked, music on, sleep 20 s, wake by the power key, music goes on; the same after 5 min | `the controller is back after the sleep` without an `H4 fault` after it; `piano-bt-h4-framing-losses` absent or unchanged, `ended=` unchanged; music goes on without connecting by hand |
| A short sleep (this and the rows below but Drain: only if `way=in-band`) | display off, wait 60 s, press a key | the display lights; log: `the controller keeps its power`, `piano-sleep: … by bluetooth`, `the controller is back after the sleep`; the next key types; `holds=` up by 1, `retired=` unchanged |
| A long sleep | the same after 60 minutes, the keyboard asleep itself by then | the same; the keyboard may need a second key while it reconnects |
| Drain | one hour asleep with the keyboard off, and one with Bluetooth off | the two differ by less than 0.1 % of the battery; the first is no worse than about 0.35 %/h |
| Strangers | asleep 30 min in a place with many Bluetooth devices, nothing touched | `bluetooth-wakes=` stays 0 |
| The limit | five times: with the tablet asleep switch the mouse off and on without moving it, then wait until it sleeps again (it connects, which wakes the tablet, but is no input) | `last=` names the limit, and the power key wakes; after that Bluetooth connects again |
| Awake | music and a mouse for 5 minutes | no gap and no hesitation that v1.3.12 does not have |

### 7. Build, kernel collection

`tooling/k27/build-native-piano-bluetooth.sh`: the host tests (`package/include/tests/run.sh`: the shared helper; `tests/bt_host.cpp`;
`tests/bt_bringup_host.cpp`), a store check of the survey headers (`GeniUart.h`, `BtHw.h`), a check that nothing writes WLAN_EN, the
objects (`PianoBluetooth.cpp`, `BtFirmware.c`, PianoPower's `FatVolume.c` compiled in, the glue), the import check (0 unresolved;
six imports from the libraries: `sm8750_rpmh_drv2_owner`, `sm8750_gcc_vote_owner`, `piano_wcn_rails_state`, `piano_wcn_pmu_owner`,
`native_ufs_part_find`/`_read`). Descriptor `tooling/k27/kext/PianoBluetooth.json` (`com.unixnu.driver.PianoBluetooth`) names
`com.unixnu.driver.PianoA830` (the lock words, the helper's words) and `com.unixnu.driver.NativeUfs` (the partition reader) as
libraries; both are listed before PianoBluetooth in `configs/k27-native-kexts.txt`, so `tooling/k27/build-native-image.sh` links it
(inert). Link check: §8.4's "build" row.

| File | What |
|---|---|
| `BtHw.h` | the facts, each with its source (now also the SE6 RCG table, BT_EN's write values, the owner channel, cmd-db / DRV-2, the ADT node of the address) |
| `GeniUart.h` | level 1's survey (loads only) and the pure plans: the serial clock, the UART set-up writes, the RCG entry, FIFO packing |
| `BtBringup.h` | levels 2..4 over callbacks: `powerOn`, `uartUp`, the polled GENI UART (`portSend`/`portEvent`/`portSetBaud`/`portSetFlow`), `controllerUp`, `bringUp`, `safeOff` |
| `BtRpmh.h` | one VRM transaction on apps DRV-2 (the caller holds the DRV-2 lock) |
| `BtFirmware.c` | `bluetooth_a`/`bluetooth_b` through NativeUfs, FAT, `image/<name>`, read only |
| `HciH4.h`, `QcaCodec.h` | H4 framing; the QCA vendor codec and `qcaSetup` (steps 400..412) |
| `PianoBluetooth.cpp` | the IOService: the survey, the ladder's thread, the windows and their logged writes, the locks, the rails helper's kernel side, BT_EN's owner channel, the firmware cache, the address, the power-state hooks |
| `tests/QcaSim.h` | the simulated controller both host tests use |

#### 7.1 The shared rails helper (`package/include/PianoWcnRails.h`, built)

One helper both radios **run** (header-only, C and C++), over two 32-bit words that **PianoA830 owns** (`board/PianoA830.cpp`, next to
`sm8750_scm_owner`), because the KC linker merges weak definitions only inside one kext (`tooling/k27/coalesce-weak.py`): a word every
user defined for itself would split, so the words live in the kext that links before both (as the DRV-2, GCC-vote and secure-call
words do), and each radio names PianoA830 as a library. Whichever radio asks first does the rail work; the second only reads back.

| Word | Bits |
|---|---|
| `piano_wcn_rails_state` | 7:0 owners (`PIANO_WCN_WLAN` 1, `PIANO_WCN_BT` 2); 15:8 the rails whose enable the helper added (they read disabled before its vote; bit 8 + index in DT order); 31 the rails are up (voted and read back). Changed only with the lock held; read anywhere |
| `piano_wcn_pmu_owner` | 0 free, else the holder's tag: `WIFI` 0x57494649, `BTH1` 0x42544831 |

```c
int piano_wcn_pmu_lock(PianoWcnRails *r, int take);   /* 1 take (nested holds of one kext count), 0 give; 0 or PianoWcnBusy */
int piano_wcn_rails_get(PianoWcnRails *r, unsigned client);   /* 0, or PianoWcnRailRead -4 / RailVote -5 / RailDropped -6 / Busy -16 */
unsigned piano_wcn_rails_put(PianoWcnRails *r, unsigned client_flags);   /* | PIANO_WCN_RELEASE; returns the owners left */
uint32_t piano_wcn_rails_owners(const PianoWcnRails *r);   /* owners | bit 31, any context */
```

A `PianoWcnRails` carries the words, the kext's tag and its ops: `vrm` (one VRM transaction of 1..3 commands under the DRV-2 lock, the
resource by its cmd-db name), `pmic` (one regulator's STATUS / set point / MODE / EN_CTL over the observer channel: exactly PianoWifi's
`Hw::pmic`), optional `pmic_type` (to find a rail's PPID by the page rule when the caller has no survey), sleep, the kext's hold mutex,
a report hook. The kernel glue (`PIANO_WCN_RAILS_KERNEL`, `PIANO_WCN_KERNEL_RAILS(name, tag, "Label", vrm, pmic, pmic_type)`) adds an
IOLock and one IOLog line per event (`<Label>: wcn rails (ours 0x...): ...`).

- **lock**: compare-exchange 0 → tag, 1 ms sleeps, a line at the first wait and every 5 s, bounded at 30 s (six rail transactions
  behind a DRV-2 lock held by others take at most ~13 s); past the bound `PianoWcnBusy` and nothing done (no take-over: a radio that
  stays off is the safe outcome).
- **get**: rails up → each voted rail read back enabled → the client's bit, nothing sent. Else PianoWifi's level 2 rules (steps
  201..203): every rail and the two PHY LDOs read (a voted rail that cannot be read refuses, unless `blind`); the six in DT order, one
  transaction each, mode NPM + a voltage (the DT minimum, or the PMIC's own value when higher within the DT maximum; none above it) +
  enable; 5 ms; every rail read again (no voltage lower and every voted rail enabled, except unreadable rails in blind mode);
  bit 31, the added-enable bits, the client's bit. A failure adds no owner bit, clears bit 31, and withdraws the enables this
  attempt added when nobody owns the rails. With an owner present, it records them for the last owner's release.
- **put**: the client's bit dropped; when no owner is left **and** the caller passes `PIANO_WCN_RELEASE`, only the enables the helper
  added are withdrawn (enable 0; mode and voltage stay), bit 31 cleared. Both drivers verify BT_EN low under the PMU lock before
  withdrawing enables. Failed withdrawals keep their bits for a later retry, and the next get votes again. Without
  `PIANO_WCN_RELEASE` the rails stay voted.
- **rules for both drivers**: rails before any enable pin; raising an enable pin and every rail change with the lock held (lowering
  one's own pin needs none); a radio never touches the other's pin (PianoBluetooth's build checks it never writes WLAN_EN); SW_CTRL is
  read by both. 50 ms after an enable before talking to that radio.

PianoBluetooth: `piano_wcn_rails_get(PIANO_WCN_BT)` inside its PMU-lock section of level 2 (rails, then BT_EN high), with its own
`vrm` (cmd-db + `BtRpmh.h` under the DRV-2 lock) and `pmic`/`pmic_type` (observer reads); `put(PIANO_WCN_BT | RELEASE)` on every
failure, at system sleep and at shutdown (`piano-bt-release=0`: without RELEASE). Host test: `package/include/tests/wcn_rails_host.cpp`
(§8.4 "host").

#### 7.2 The change PianoWifi makes to use it (for PianoWifi's owner; not applied here)

Against PianoWifi as on main at 2026-11-11 (level 5, `PianoWifi.cpp` sha256 `6ac47f0a…dad600`); only `PianoWifi.cpp` and its build
script change, the descriptor already names PianoA830. Checked on a scratch copy: the kext object compiles with the native flags (no
warning) and its import check reads "6 from the libraries (… `_piano_wcn_pmu_owner`, `_piano_wcn_rails_state` …), 0 unresolved";
PianoWifi's host tests do not change (`WifiBringup.h` is untouched).

What it does: level 2 takes the PMU lock, gets the rails through the helper (a read-back when Bluetooth holds them, else the vote),
then runs its own `powerUp` unchanged inside the same lock section (its steps 201..203 then find the rails up and send the same votes
again: apps DRV-2 holds one vote per resource, and none of them counts as enabled by PianoWifi), so BT_EN can never rise between
Wi-Fi's rails and WLAN_EN; level 1's PMIC survey runs under the PMU lock (no SPMI reads of PianoBluetooth's on the same peripherals
meanwhile); every path where Wi-Fi gives the chip up (level 2..5 failures, all ending in `safeOff`: WLAN_EN low) puts its owner bit
back, with `PIANO_WCN_RELEASE` when `piano-wifi-release=1`. After it, PianoBluetooth's default 30 s delay with `piano-wifi` in the same
boot is no longer needed (the lock orders them); it stays until this change has run once on the tablet.

```diff
--- a/package/PianoWifi/PianoWifi.cpp
+++ b/package/PianoWifi/PianoWifi.cpp
@@ -55,6 +55,8 @@
 #include "WifiSmmuWindow.h"
 #include "WifiSurvey.h"
 #include "WifiWlfw.h"
+#define PIANO_WCN_RAILS_KERNEL
+#include <PianoWcnRails.h>   // the PMU's six rails, shared with PianoBluetooth (docs/drivers/bluetooth.md section 7)
 
 using namespace pianowifi;
 
@@ -708,6 +710,20 @@
 }
 
 const Hw gHw = {nullptr, hwRead, hwWrite, hwUdelay, hwMsleep, hwNow, hwVoteLock, hwVrm, hwPmic, hwStep};
+
+// The rails helper both radios run (PianoWcnRails.h; its words are PianoA830's): this driver's own VRM transaction (hwVrm, under the
+// DRV-2 lock) and regulator read (hwPmic, the observer channel); the PPIDs from level 1's survey. The PMU lock also keeps
+// PianoBluetooth's SPMI reads of the same peripherals out of ours.
+int wcnVrm(void *, const char *resource, const PianoWcnVrmCmd *cmds, unsigned count)
+{
+  VrmCmd c[3];
+  if (!cmds || !count || count > 3) return -22;
+  for (unsigned i = 0; i < count; ++i) c[i] = {cmds[i].reg, cmds[i].value};
+  return hwVrm(nullptr, resource, c, count, nullptr);
+}
+PIANO_WCN_KERNEL_RAILS(gWcn, PianoWcnTagWifi, "PianoWifi", wcnVrm, hwPmic, nullptr);
+// Wi-Fi no longer runs on the rails: its owner bit back (with piano-wifi-release=1 the last owner withdraws the helper's enables).
+void wcnPut() { piano_wcn_rails_put(&gWcn.rails, PIANO_WCN_WLAN | (gArgs.release ? unsigned(PIANO_WCN_RELEASE) : 0u)); }
 
 Options options()
 {
@@ -1457,7 +1473,9 @@
   }
   if (gArgs.spmi || gArgs.level >= 2) {
     stage(6, "the supplies' PMIC regulators and the BT_EN / sleep clock pins over SPMI (observer reads)");
+    const bool held = !piano_wcn_pmu_lock(&gWcn.rails, 1);
     reportPmic();
+    if (held) piano_wcn_pmu_lock(&gWcn.rails, 0);
   }
   char line[200];
   summary(s, line, sizeof line);
@@ -1497,7 +1515,27 @@
     return;
   }
   note("level 2: the six PMU rails, PERST# low, WLAN_EN; the PHY's two LDOs are read only (one is the UFS PHY's PLL)");
-  int rc = powerUp(power, gHw, opt);
+  // The rails through the shared helper first (PianoBluetooth may hold them already: then only a read-back), then level 2's own
+  // steps, the PMU lock across both: BT_EN never rises between our rails and WLAN_EN. powerUp's steps 201..203 then find the rails
+  // up and send the same votes again (apps DRV-2 holds one vote per resource), and enable nothing of their own.
+  for (unsigned i = 0; i < kRailCount && i < PIANO_WCN_RAIL_COUNT; ++i) gWcn.rails.ppid[i] = gRailPpid[i];
+  gWcn.rails.blind = int(gArgs.blind);
+  int rc = piano_wcn_pmu_lock(&gWcn.rails, 1);
+  if (!rc) {
+    rc = piano_wcn_rails_get(&gWcn.rails, PIANO_WCN_WLAN);
+    if (rc) {
+      power.step = gWcn.rails.step ? gWcn.rails.step : -kStepRailsRead;
+      power.error = rc == PianoWcnBusy ? kErrRailVote : rc;
+    } else {
+      rc = powerUp(power, gHw, opt);
+      if (rc) wcnPut();
+    }
+    piano_wcn_pmu_lock(&gWcn.rails, 0);
+  } else {
+    power.step = -kStepRailsRead;
+    power.error = kErrRailVote;
+    note("level 2: the PMU lock stayed held by %#x (PianoBluetooth): nothing written", piano_wcn_load(&piano_wcn_pmu_owner));
+  }
   reportPower(power);
   writeSummary("level 2");
   if (rc) {
@@ -1528,6 +1566,7 @@
   if (rc) {
     stage(link.step, "level 3 stopped here");
     note("level 3: FAILED at step %d (%s): WLAN_EN is low and PERST# asserted", link.step, errorName(link.error));
+    wcnPut();
     unmapWindows();
     unmapAll();
     return;
@@ -1556,6 +1595,7 @@
   if (!dmaWindow()) {
     stage(-400, "level 4: no DMA window; nothing was given to the endpoint");
     safeOff(gHw, power, opt);
+    wcnPut();
     unmapWindows();
     unmapAll();
     return;
@@ -1563,6 +1603,7 @@
   if (gArgs.iova && !iovaWindow()) {
     stage(-400, "level 4: the window's 32-bit addresses were not set up; nothing was given to the endpoint");
     safeOff(gHw, power, opt);
+    wcnPut();
     unmapWindows();
     unmapAll();
     return;
@@ -1572,6 +1613,7 @@
   stage(rc ? -401 : 401, rc ? "level 4 stopped before mission mode" : "level 4: the firmware runs (mission mode)");
   note("level 4: %s%s", rc ? "the chip did not reach mission mode" : "the chip is in mission mode",
        rc ? "" : gArgs.level < 5 ? "; the ladder ends here (QMI is level 5, WMI and the station levels 6 and up)" : "");
+  if (rc) wcnPut();   // level 4's failures end in safeOff: WLAN_EN low
   if (rc || gArgs.level < 5) {
     unmapAll();
     return;
@@ -1580,6 +1622,7 @@
   // ---- level 5 ---------------------------------------------------------------------------------------------------------
   rc = level5(power, opt);
   piano_wifi_firmware_close();
+  if (rc) wcnPut();   // level 5's failures end in safeOff too
   writeSummary("level 5");
   stage(rc ? -504 : 504, rc ? "level 5 stopped before the firmware was ready" : "level 5: the firmware is ready");
   note("level 5: %s; %s", rc ? "the firmware did not become ready" : "the firmware is ready",
--- a/tooling/k27/build-native-piano-wifi.sh
+++ b/tooling/k27/build-native-piano-wifi.sh
@@ -13,6 +13,7 @@
 . "$D/tooling/k27/k27-tree.sh"; K=$PIANO_K27_TREE
 P=$D/package/PianoWifi; O=$D/out/native-kexts/PianoWifi
 mkdir -p "$O/host-tests"
+"$D/package/include/tests/run.sh"   # PianoWcnRails.h: the rails shared with PianoBluetooth (docs/drivers/bluetooth.md section 7)
 # WifiQrtr.c (the copy of PianoPower's QRTR codec) is a C source: the level 5 test links its object.
 "${CC:-cc}" -std=c11 -Wall -Wextra -Werror -c "$P/WifiQrtr.c" -o "$O/host-tests/WifiQrtr.o"
 for t in wifi_host bringup_host qmi_host; do
@@ -31,4 +32,4 @@
 # PianoA830's lock words and NativeUfs's partition reader come from those kexts (libraries in PianoWifi.json, both linked before
 # PianoWifi in configs/k27-native-kexts.txt), resolved by the KC link.
 [ ! -f "$KERNEL" ] || python3 "$D/tooling/k27/check-kext-imports.py" "$O/objects.json" "$KERNEL" --library-prefix _sm8750_rpmh_drv2_owner \
-  --library-prefix _sm8750_gcc_vote_owner --library-prefix _native_ufs_part_ | cut -c1-160 >&2
+  --library-prefix _sm8750_gcc_vote_owner --library-prefix _piano_wcn_ --library-prefix _native_ufs_part_ | cut -c1-160 >&2
```

Its tablet check (one boot, with this driver): `piano-wifi=2 piano-bt=2 piano-bt-delay=0` shows either PianoWifi's level 2 first
(`PianoWifi: wcn rails (ours 0x57494649): the six rails voted and read back …`, then PianoBluetooth's `… were up and read back
enabled: owners now 0x80003f03`) or the reverse; one `PMU lock held by 0x…: waiting` / `free again` pair at most, and no `given up`.
`wifi.md` §8 then gains one line: level 2's rails come from the helper.

### 8. Bring-up ladder, test plan and effort

RAM boots only, cable to the Mac, owner present, `piano-reset-after` as the backstop; each level only after the previous one's log.

| Level | What | Writes | Pass | Effort |
|---|---|---|---|---|
| 1 (built) | the survey (§8.1) | none (observer read commands) | the log; nothing written | done; 1 boot |
| 2 (built) power | the PMU lock; `piano_wcn_rails_get(BT)` (cmd-db, six VRM transactions under the DRV-2 lock, read back); BT_EN's APID owner (EE 0, else **stop**: `level 2: FAILED at step 202 (BT_EN's SPMI peripheral is not owned by the apps processor (EE 0))`), its kind (LV/MV GPIO), its registers; the DT's configuration when not already there; low 100 ms when found high; high, read back; the lock given back; 60 ms; SW_CTRL | ≤ 6 rail transactions; 1 (stock state) to 6 PMIC writes, BT_EN's five registers only | rails up, BT_EN out_src 80, SW_CTRL read | 1 boot |
| 3 (built) UART | the five QUP2 votes (0x52010 bits 0–3, 10) under the GCC vote lock; the branches; SE6 protocol 2, FIFO interface on, FIFO depths; the source: a DFS level, else the RCG (0x1e77c) at 7.3728 MHz; the engine at 115200 8N1 RTS/CTS (planUart, 31 writes), polled; the receiver; the **internal loopback** (48 bytes) with the pins not yet the engine's; loopback off; gpio24/25 pull-down, 26/27 pull-up, 2 mA, `qup2_se6`; IOS; drain | 1 vote word, ≤ 5 RCG words, ~35 SE words, 4 TLMM words | `loopback: 48 of 48 bytes echoed`; `cts low: the controller is ready` | 1 boot |
| 4 (built) controller | `qcaSetup` steps 400..412: HCI_Reset (noted), version (ROM 0x20), the WCN7860 frame, flow off, `0xfc48` [0x11], the host to 51.2 MHz ÷ 1, flow on, the version again; the rampatch (957 segments, ELF: acknowledged at its end) and the NVM by board id (56 segments, each acknowledged; in-band sleep cleared, baud 0x11) read whole from `bluetooth_a` at run time; logging off; HCI_Reset; build label; the address (§8.3); HCI_Reset again; Read Local Version (manufacturer 0x001d), the address again | H4 traffic only (plus the RCG's second entry) | `level 4: done: the controller is set up at 3200000 bit/s` | 1–3 boots (`piano-bt-baud=115200` if the speed change fails) |
| 5 HCI smoke | LE extended scan / inquiry for a few seconds | H4 | a count of advertisers (no addresses logged) | 2 days; 1 boot |
| 6 interrupts, sleep | SPI 461 via `armcpu_spi_attach` (the handler always clears M/S status: Ubuntu's lesson), the in-band sleep and the system sleep with power on (built, §6h) | – | no storm; idle power | 1 week |
| 7 macOS | §5.4: A0, then C (or A by decision) | – | a keyboard types | §5.3 |

Every failure from level 2 up ends in `safeOff` (`BtBringup.h`): the engine's commands cancelled/aborted, loopback and interrupt
outputs off, the four pins back to GPIO inputs with pull-downs (no pad drives an unpowered chip), BT_EN low (only if this driver
touched it), the vote bits this driver added withdrawn (not the others'), the rails put (with RELEASE by default). Success keeps the
state of the level asked for (2: powered; 3: + the UART; 4: + the controller idle at 3.2 Mbit/s).

**Battery and the power contract** (`package/include/PianoPowerContract.h`, `docs/power.md` §4): the radio is never powered below
`piano-bt=2`. From level 2 the driver joins the power tree; `setPowerState(kOff)` (system sleep) and `systemWillShutdown` set an abort
flag that ends any running poll (each TX command and every wait checks it), take the bring-up lock and run `safeOff`, synchronously
(the engine's cancels, one SPMI write, the vote word, at most six rail transactions); `kOn` wakes the driver's thread, which climbs the
ladder again from level 2 (the controller lost its RAM patch with BT_EN low: the firmware goes down again, ~1 s at 3.2 Mbit/s). No
interrupt is attached (polled), so there is none to mask. While up and idle the controller holds RFR deasserted once the RX FIFO is
full; nothing polls it between levels.

#### 8.1 Level 1 test image

```sh
tooling/k27/build-native-image.sh            # the native KC (PianoBluetooth linked, inert) and the regular images
PIANO_EXTRA_ARGS="piano-usb=2 piano-bt=1" PIANO_RESET_AFTER=300 python3 tooling/bootimg/build-ram-images.py \
  --fd out/fd/piano-uefi-A-bundled.fd --fd-name A-bundled --kc out/k27/kc-k27-native.bin \
  --trust out/inputs/kernel.macho.trustcache --seed out/inputs/scratch-data.img --adt out/adt/piano-k27.adt --utc "$(date +%s)" \
  --out out/ram-bt-l1
python3 tooling/bootimg/verify-ram-images.py out/ram-bt-l1/build-A-bundled.json   # PASS; the image: out/ram-bt-l1/boot-piano-macos-ram-A-bundled.img
```

Read the lines live (`tooling/native/usb-console.py`) or `grep PianoBluetooth` in the run's `xnu-console.txt`. Adding
`piano-wifi=1 piano-wifi-spmi=1` in the same boot also reports the six rails (PianoWifi), and PianoBluetooth then skips BT_EN unless
`piano-bt-spmi=1 piano-bt-delay=30`. Expected (the likely hand-over: nothing has used UART14 since reset):

```
PianoBluetooth: start: piano-bt=1 delay=0 se=1 smmu=1 hwcg=0 spmi=1 (WCN7860 Bluetooth on QUP2 SE6 0x898000 "UART14", SPI 461, BT_EN PPID 0x58a)
PianoBluetooth: level 1: loads only, nothing written (the SPMI observer's read command is the only store)
PianoBluetooth: codec self check: version request 01 00 fc 01 19, a canned reply decoded (rom 0x20, gngbtfw20.mbn, gngbtnv20.b2e): ok
PianoBluetooth: stage 1: GCC: the QUP2 wrapper's and SE6's clocks, the SE6 clock source (read only)
PianoBluetooth: GCC QUP2 vote 0x52010 ........: core . s-ahb . m-ahb . core2x . s6 .
PianoBluetooth: GCC branches: m-ahb ........ (..) s-ahb ........ (..) core ........ (..) core2x ........ (..) s6 8....... (off): SE6 NOT clocked (its registers are not read)
PianoBluetooth: GCC s6 rcg cmd ........ (root ..) cfg ........ m ........ n ........ d ........: source N, N Hz
PianoBluetooth: GCC s6 DFS off (cmd_dfsr ........): the clock select chooses from the RCG table (7.3728 .. 128 MHz)      (or: DFS on, level L: 8 rates)
PianoBluetooth: stage 2: TLMM: the UART's pins, the PMU's WLAN_EN and SW_CTRL (read only)
PianoBluetooth: pin gpio24 CTS: cfg ........ io ........: function F pull P N mA output ..., in I out O (as the DT's state | not the DT's state)   (6 lines: 24 25 26 27 16 18)
PianoBluetooth: stage 3: QUP2 wrapper and SE6 (read only, only when clocked; never the FIFO windows)
PianoBluetooth: SE6: not read (its clocks are off: level 3 votes them first)      (clocked: "QUP2 version 3....... (3.N); SE6 firmware revision 0000020N: protocol 2 (UART) ..." and four SE6 lines)
PianoBluetooth: stage 4: SMMU: the entries of the wrapper's stream 0x423 (read only)
PianoBluetooth: SMMU idr0 ........ idr1 60000053: N stream-match groups, 83 banks, 128 pages
PianoBluetooth: SMMU stream 0x423: no stream-match entry (SE DMA needs one; FIFO mode does not)      (or: group G smr ........ s2cr ........: bypass | translate ... | fault)
PianoBluetooth: stage 5: BT_EN over the SPMI observer channel (observer reads)
PianoBluetooth: BT_EN (pm8550ve-f gpio3, PPID 0x58a): APID A owner EE 0 (the apps processor: level 2 can drive it); type 10 subtype .. (LV/MV) status1 .. rt_sts ..
PianoBluetooth: BT_EN mode 01 (output) vin 01 pull 05 (none) dig_in .. out_src 00 (level 0, function 0) dig_out .. en 80 (enabled)
PianoBluetooth: summary: bt_en low owner apps | wlan_en 0 sw_ctrl 0 | se6 unclocked | uart pins not as dt | smmu 0x423 none | codec ok
PianoBluetooth: verdict: level 3 votes SE6's clocks first; level 2 raises BT_EN after the shared rails
PianoBluetooth: stage 6: the survey is done
PianoBluetooth: level 1: N MMIO loads, 0 MMIO stores; M SPMI observer reads; P pages mapped, 0 map failures
```

What to read from it: whether SE6 and the wrapper are clocked, the RCG's DFS table (level 3 then only selects a level), the pins'
function at hand-over, BT_EN's subtype (LV/MV: the level is bit 7 of 0x44), its level and **its SPMI owner** (EE 0 or level 2 stops at
step 202), the SMMU entry for 0x423 (only SE DMA needs one). A hang after "stage 3" would mean a gate let a load through to an
unclocked block: rerun with `piano-bt-se=0`. `FAILED`/`not read` lines name their cause.

#### 8.2 What levels 2..4 write, and their lines

Every MMIO write goes through the kext's `hwWrite` (one line per kind, `write <window>+<offset> = <value>: <what>`, then counted; the
TX FIFO's words are never logged), every PMIC write through `hwPmicWrite` (BT_EN's five registers only, owner EE 0 only: `pmic write
BT_EN 0x44 = 80: status 00000001 (done)`), every rail transaction through the helper (`rsc: ldof3 (0x...): 3 commands through TCS 2
completed ...`). Each level ends with `level N: W writes (K kinds, 0 refused accesses in all); repeated: ...`. The lines in order
are §8.4's expected blocks; `..` are values to record.

#### 8.3 The unit's address (private)

The address is a private installation input, as on Ubuntu. Its file holds one line of six colon-separated hex pairs,
most significant first, and stays out of Git and logs. `tooling/adt/make-piano-adt.py` (run by `build-native-image.sh`)
puts it, when that file exists, into the locally built ADT as
`/arm-io/piano-bt` property `bt-address` (six bytes; `--bt-address-file FILE` another file, `--no-bt-address` none; the builder prints
only "with /arm-io/piano-bt (a private Bluetooth address)"). No driver matches that node. Level 4 reads it at run time (refusing all
zeros, all ones and a group address), writes it with `0xfc14`, reads it back with Read BD_ADDR, checks it again after the second
HCI_Reset (written once more if the reset dropped it), and only ever logs "the unit's own set and read back". Without it the
controller keeps its NVM's default (`level 4: address: the controller started with its NVM's default; no private address in this
ADT ...`). `tooling/adt/adt-dump.py` shows the property: do not paste such a dump into a log or a document. Option A0 (§5.3) will
copy it into a `bluetooth` node's `local-mac-address` for bluetoothd.

#### 8.4 Results so far and the batched tablet test list

| Check | Result (2026-11-11, offline) |
|---|---|
| host: `package/include/tests/run.sh` | `wcn_rails_host: all tests passed`: the first get votes six rails in DT order (mode, voltage, enable), the second reads back only; a put that is not the last changes nothing; the last put keeps the rails unless RELEASE, which withdraws only the helper's enables (a rail kept on by another master stays; the PHY LDOs are never voted); the voltage rules; an unreadable rail (refused; blind votes); a refused transaction (the attempt's own enables withdrawn, or recorded when an owner runs); a sagging read-back; a rail dropped while up (voted again); the PPID page rule; the lock's nesting, wait, reports, bound, lost and unbalanced gives; two radios on real threads (never two rail transactions or two pin sections at once, the words free and ownerless at the end); the header also compiles as C |
| host: `tests/bt_host.cpp` | all passed: level 1's gates, decoders, plans, H4, the codec, `qcaSetup` against the simulator (now with the first reset unanswered, without it, an address the reset drops, stops after 400 and 410), the SE6 RCG table (every entry's rate through `rcgRate`, `planRcg`'s M/N/D/CFG) |
| host: `tests/bt_bringup_host.cpp` | all passed: levels 2..4 whole against the board model wired to the simulated controller, at 3.2 Mbit/s with DFS off (the RCG programmed 19.2 → 7.3728 → 51.2 MHz, CLK_SEL 6) and on (CLK_SEL 3, the RCG never written), steps 201..205, 301..306, 400..412 in order; then a sleep (everything off, the rails' own enables withdrawn) and a wake (the whole ladder again); levels 2 and 3 alone (level 3 sends not a byte to the controller); no loopback; 115200 only; stops at 204 and 403; BT_EN found high (low 100 ms first); BT_EN an input (the five registers in PGPIO's order); Wi-Fi owning the rails first (no vote, nothing withdrawn at Bluetooth's sleep) and Wi-Fi holding the PMU lock (level 2 stops before anything); faults: BT_EN owned by EE 2 / not found / an older GPIO, a denied PMIC write, a refused rail vote, a branch that never runs, SE6 without UART firmware, the FIFO interface off, an RCG that never updates, a corrupting loopback, the controller's RTS never asserted (step 400, one TX timeout), deaf at the new speed (403), no rampatch (404), a sleep pending mid-download (out at once): each ends safe; invariants held throughout: no SE6/QUP2 access while unclocked, no byte to the controller before the pins are the engine's or before 50 ms of power, only BT_EN's five registers written, only this driver's vote bits withdrawn; the RSC transaction (TCS 2 first, commands, trigger, reclaim; a stuck TCS skipped; no idle TCS) |
| build | `build-native-piano-bluetooth.sh`: 4 objects, "330 imports from the kernel, 6 from the libraries, 0 unresolved"; `build-native-image.sh` (kernel 0059): "native kext rule: 21 native kexts linked, none from outside this repository", PianoBluetooth 472 pointers, every vtable check 0 problem slots; `check-native-kexts.py --self-test` passes |
| tablet | not run |

The batch (one RAM boot each, in this order; stop at the first that fails and send its log). Images:

```sh
for n in 2 3 4; do
  PIANO_RESET_AFTER=300 PIANO_EXTRA_ARGS="panic_on_crash_disabled=1 piano-usb=2 piano-bt=$n" tooling/k27/build-native-image.sh \
    && rm -rf out/ram-bt$n && cp -R out/ram out/ram-bt$n
done
PIANO_RESET_AFTER=300 PIANO_EXTRA_ARGS="panic_on_crash_disabled=1 piano-usb=2 piano-bt=4 piano-bt-baud=115200" \
  tooling/k27/build-native-image.sh && rm -rf out/ram-bt4s && cp -R out/ram out/ram-bt4s
PIANO_RESET_AFTER=600 PIANO_EXTRA_ARGS="panic_on_crash_disabled=1 piano-usb=2 piano-bt=4 piano-sleep=1 piano-sleep-test=60 piano-sleep-max=30" \
  tooling/k27/build-native-image.sh && rm -rf out/ram-bt4z && cp -R out/ram out/ram-bt4z
PIANO_RESET_AFTER=300 PIANO_EXTRA_ARGS="panic_on_crash_disabled=1 piano-usb=2 piano-wifi=2 piano-bt=4" \
  tooling/k27/build-native-image.sh && rm -rf out/ram-bt4w && cp -R out/ram out/ram-bt4w
python3 tooling/native/usb-console.py --capture 1000 &   # then: tooling/native/native-loop.sh out/ram-bt2/boot-piano-macos-ram-A-bundled.img
grep -a "PianoBluetooth\|wcn rails" logs/usb-console/<newest>-port0.txt
```

| Boot | Arguments | Pass | If not |
|---|---|---|---|
| B2 | `piano-bt=2` | the B2 block below | step 202 owner ≠ 0: stop the ladder (§10.1); a rail refused: its `rail ...` line and `rsc:` line |
| B3 | `piano-bt=3` | the B3 block | step 302 `protocol 255`: no UART firmware in SE6 (§10.2); 305: the loopback count; 306 `cts high`: the controller is not ready (BT_EN, rails, 50 ms) |
| B4 | `piano-bt=4` | the B4 block | step 400 `the UART failed` with one TX timeout: CTS never asserted; 403 `the controller does not answer at the new speed`: B4s; 404/406: the partition's file names (`firmware: ... not on the partition`) |
| B4s | `piano-bt=4 piano-bt-baud=115200` | B4 at 115200 (`level 4: 115200 bit/s`; the rampatch takes ~20 s) | as B4 |
| B4z | B4 + `piano-sleep=1 piano-sleep-test=60 piano-sleep-max=30` | B4, then `system sleep: the radio is off (it was up; ...; rails state 0)`, the 0062 suspend lines, `wake: the ladder climbs again to level 4`, `levels 2..4: climb 2 (after a wake)` and the B4 block again | a sleep line missing: the power-tree join (`docs/power.md` §3) |
| B4w | `piano-wifi=2 piano-bt=4` | PianoWifi's level 2 first (it is no helper owner until §7.2), `waiting 30 s`, then B4 with `rails: up already (state 0x8000....)` or six votes again; with §7.2 applied also `owners now 0x80003f03` | rails dropped: the two drivers' `rail` lines side by side |

**B2 expected** (after the level 1 block of §8.1, with `levels: 1 survey, 2 power (...)` after `start:`):
```
PianoBluetooth: levels 2..2: climb 1
PianoBluetooth: stage 200: level 2: the shared rails and BT_EN
PianoBluetooth: step 201: the PMU lock and the shared rails (PianoWcnRails.h)
PianoBluetooth: cmd-db: ldof3 0x....., ldof2 0x....., smpf5 0x....., smpd4 0x....., smpi7 0x....., smpg3 0x.....
PianoBluetooth: rsc: apps DRV-2 id 0x...... (version 3.N), TCS block +0xd00
PianoBluetooth: rsc: ldof3 (0x.....): 3 commands through TCS 2 completed after N us (status 0x10100 0x10100 0x10100)      (six lines: ldof3 ldof2 smpf5 smpd4 smpi7 smpg3; a busy poll under the DRV-2 lock, docs/drivers/wifi.md §10.22)
PianoBluetooth: wcn rails (ours 0x42544831): the six rails voted and read back (N with a voltage): state 0x8000..02
PianoBluetooth: step 202: BT_EN (pm8550ve-f gpio3): its APID's owner, its kind, its registers
PianoBluetooth: step 203: BT_EN to the DT's state (output, VIN1, no bias, normal), low first
PianoBluetooth: step 204: BT_EN high (rails up, the PMU lock held), read back
PianoBluetooth: pmic write BT_EN 0x44 = 80: status 00000001 (done)
PianoBluetooth: step 205: the PMU's power-up time; SW_CTRL read
PianoBluetooth: rail pmu vddio vreg_l3f_1p8 (ldof3) ppid 5c3: before read N mV mode .. en .. -> sent mode 7, voltage, enable -> after read N mV en 80 (rc 0)      (six lines, then two "never voted" PHY lines)
PianoBluetooth: rails: step 203 error 0 (ok); state 0x8000..02, PMU lock 0; 0 lock waits, max 0 ms
PianoBluetooth: BT_EN APID A owner EE 0 type 10 subtype 1.: before mode 01 vin 01 pull 05 out_src 00 en 80 (the DT's state) -> out_src 80 en 80; 1 PMIC writes
PianoBluetooth: level 2: done: rails up (state 0x8000..02), BT_EN high, SW_CTRL in ., WLAN_EN out 0 (not ours)
PianoBluetooth: level 2: 0 writes (0 kinds, 0 refused accesses in all)
PianoBluetooth: state: level 2 up step 205; rails 0x8000..02
PianoBluetooth: stage 299: the ladder reached its level
```
Record: the six rails' before/after (which ones the helper enabled: bits 13:8 of the state), SW_CTRL after BT_EN (the chip's answer).

**B3 expected** (B2's block, then):
```
PianoBluetooth: stage 300: level 3: the UART (clocks, source, engine, loopback, pins)
PianoBluetooth: step 301: GCC: the QUP2 wrapper's and SE6's votes (0x52010), the five branches running
PianoBluetooth: write gcc+0x52010 = ........: GCC QUP2 votes: core, s-ahb, m-ahb, core2x, s6
PianoBluetooth: step 302: SE6: the UART protocol, the FIFO interface, the FIFO depths; the QUP2 version
PianoBluetooth: step 303: the SE6 clock source for 115200 x 16 (a DFS level, else the RCG's table entry)
PianoBluetooth: write gcc+0x1e784 = 00000180: SE6 clock source: M      (and N, D, CFG 00002601, update; none with DFS on)
PianoBluetooth: step 304: SE6: FIFO mode, packing, 115200 8N1, hardware flow control, polled; the receiver started
PianoBluetooth: write se6+0x294 = 000000a0: RX stale count: 16 characters of 10 bits      (one line per register of planUart)
PianoBluetooth: step 305: the internal loopback: TX to RX, RFR to CTS (the pins are not the engine's yet)
PianoBluetooth: write se6+0x700: TX FIFO word (values not logged)
PianoBluetooth: step 306: gpio24..27 to qup2_se6 (the DT's pulls, 2 mA); the line state; what the controller sent drained
PianoBluetooth: write tlmm+0x18000 = 00000005: UART pin to qup2_se6
PianoBluetooth: level 3: GCC QUP2 votes ........ -> ........ (added ........); branches m-ahb ........ s-ahb ........ core ........ core2x ........ s6 ........ after N polls
PianoBluetooth: level 3: QUP2 version 3.......; SE6 firmware 0000020. (protocol 2: UART); FIFO interface on; FIFOs tx N rx N words of 32 bits
PianoBluetooth: level 3: SE6 source: RCG N Hz -> 7372800 Hz (cfg ........ -> 00002601, update after N polls)      (or: DFS on (cmd_dfsr ........), level L (7372800 Hz))
PianoBluetooth: level 3: serial clock 7372800 Hz / 4 / 16 = 115200 baud (0 ppm); 31 set-up writes
PianoBluetooth: level 3: loopback: 48 of 48 bytes echoed, 0 wrong
PianoBluetooth: level 3: pins gpio24 00000005 gpio25 00000005 gpio26 00000007 gpio27 00000007; IOS 0000000. (rx line 1, cts low: the controller is ready); N bytes drained
PianoBluetooth: level 3: done: UART at 115200 baud 8N1, RTS/CTS, polled FIFO (tx N, rx N words)
PianoBluetooth: level 3: N writes (N kinds, 0 refused accesses in all); repeated: TX FIFO word x12, ...
PianoBluetooth: state: level 3 up step 306; rails 0x8000..02
```
Record: the QUP version and FIFO depths, DFS or not, IOS (rx line high and CTS low mean a powered controller on the pads), the bytes
drained (anything the ROM said at power-up).

**B4 expected** (B3's block without its `state:` line, then):
```
PianoBluetooth: firmware partition bluetooth_a (LUN N, N blocks of 4 KiB)
PianoBluetooth: level 4: a private address is in this ADT: it will be set (never logged)      (or: no usable private address in this ADT: the NVM's default stays)
PianoBluetooth: stage 400: level 4: the controller (HCI over the UART)
PianoBluetooth: step 400: HCI_Reset at 115200 (does the ROM answer?)
PianoBluetooth: step 401: the controller's version at 115200
PianoBluetooth: step 402: WCN7860: in-band wake, then the peripheral baud frame
PianoBluetooth: step 403: flow control off, the vendor baud command, the host to the new speed, flow control on
PianoBluetooth: step 404: the rampatch, read from the firmware partition
PianoBluetooth: firmware: gngbtfw20.mbn found
PianoBluetooth: firmware: image/gngbtfw20.mbn, 232436 bytes, read in N ms (held in memory while it is sent)
PianoBluetooth: step 405: the board id
PianoBluetooth: step 406: the NVM, read from the firmware partition and patched
PianoBluetooth: firmware: gngbtnv20.b.. found      (or: not on the partition, then gngbtnv20.bin found; this unit reports board 0000: b2e with the default piano-bt-nvm-bid, §8.8)
PianoBluetooth: step 407: SoC logging off
PianoBluetooth: step 408: HCI_Reset
PianoBluetooth: step 409: the firmware's build information
PianoBluetooth: step 410: the address: the NVM's default or not, and the unit's own when one was given (never logged)
PianoBluetooth: step 411: HCI_Reset again (the host's initialisation)
PianoBluetooth: step 412: Read Local Version Information; the address after the reset
PianoBluetooth: level 4: version product ........ patch .... rom .... soc ........ (rom code 0x20); first reset answered
PianoBluetooth: level 4: 3200000 bit/s (the version read again there); rampatch gngbtfw20.mbn (232436 bytes, 957 segments, ELF mode 3); board id ....; NVM gngbtnv20.b.. (13399 bytes, 56 segments, N tags, hci .. -> .., baud .. -> 11, sleep .. -> ..); 57 acknowledgements, N other events
PianoBluetooth: level 4: build "...."
PianoBluetooth: level 4: address: the controller started with its NVM's default; the unit's own set and read back, kept over the reset
PianoBluetooth: level 4: HCI .. revision ...., LMP .. subversion ...., manufacturer 001d (Qualcomm)
PianoBluetooth: uart: N bytes sent, N received, 0 TX timeouts, N cancels, N aborts, N IBS bytes, 0 packets dropped
PianoBluetooth: level 4: done: the controller is set up at 3200000 bit/s and idle (no host stack yet: docs/drivers/bluetooth.md levels 5..7)
PianoBluetooth: level 4: N writes (N kinds, 0 refused accesses in all); repeated: TX FIFO word xN, ...
PianoBluetooth: state: level 4 up step 412; rails 0x8000..02
PianoBluetooth: stage 499: the ladder reached its level
```
Record: the version words, the board id (selects the NVM file), the build label, the HCI/LMP versions, `first reset` (answered or not),
the read time of the rampatch, the counts. A `FAILED at step N (...; last opcode .... status .. hardware error ..)` line names the
step, the command and the controller's answer.

#### 8.5 LE link ready (2026-11-21, host-tested; tablet result pending)

The owner's LE connects of 2026-11-20 completed (LE Connection Complete, the remote version and features read) and then sat in
bluetoothd's `ready-state: LE_READY_WAIT_FOR_LENGTH` until a supervision timeout or a local cancel; GATT, SMP and HID never started.
The 27.3 bluetoothd (26C5035r) picks its LE event mask by chipset: a type-zero (third-party) controller gets `0x1f`, which the
path-A runtime extends to `0x101f` (Extended Advertising Report); every other chipset gets a mask with bits 5, 6, 9 and 11. Its
LE link-ready state machine is the same for all: after the remote features it waits for `LE Data Length Change` when both sides
support data length extension (and for `LE PHY Update Complete` when both support 2M), and it sends neither LE Set Data Length nor
LE Set PHY itself during link set-up: it relies on the controller's own procedures (it wrote the suggested default 251/2120 and the
default PHY 2M). Both events are masked for type zero, so the wait never ends. Linux sets both bits for this chip's features
(`hci_le_set_event_mask_sync`), which is why LE devices work under Ubuntu.

The kext completes the readiness itself (`StockH4.h`, after yzddmr6/onepluspad-2pro-macos, which measured both on the same
WCN7860). There is no switch.

- The mask. Every LE Set Event Mask of the host that enables LE Connection Complete gets bits 6 and 11 for what the controller can
  do (Data Packet Length Extension; LE 2M or Coded PHY), and both while its features are not known yet. Bit 12 follows extended
  advertising, and bit 40 is cleared for a controller without PAwR. Nothing else in the command changes. The kext logs the first
  masks (`bt-lemask1: LE event mask 000000000000101f -> 000000000000185f`). bluetoothd's own HCI trace shows the mask before it.
- The link. The controller sends the two events only when a procedure changes something, so a peer that starts neither would still
  leave bluetoothd waiting. Directly behind the LE Read Remote Features Complete of a link whose two sides can do them, the host
  gets a Data Length Change with 27 octets / 328 us both ways and a PHY Update Complete with LE 1M both ways: the values such a link
  really has. Each is given once for a link and not when the controller has already reported it. A later real event passes as it is.
  bluetoothd's HCI trace records them as if the controller had sent them.

| Property | Meaning |
|---|---|
| `piano-bt-h4-le-masks`, `-le-masks-patched` | LE Set Event Mask commands seen, and those that changed |
| `piano-bt-h4-le-mask-from`, `-le-mask-to` | the last one as the host sent it and as the controller got it |
| `piano-bt-h4-le-ready-synth` | link-ready events the controller did not send (two for a passive link) |
| `piano-bt-h4-le-connections`, `-le-updates`, `-le-length-changes`, `-le-phy-updates`, `-disconnections` | events of the controller itself; the first 32 of each are logged with status, handle and reason or the timing, never an address |
| `piano-bt-h4-le-pb-fixed` | LE data whose start flag was the BR/EDR one |
| `piano-bt-h4-vendor-commands`, `-adv-rand-replayed` | vendor commands of the host answered or translated, and advertising addresses set again |

The counters run from the driver's start and survive a reset of the controller. They are published every 5 s while there is
traffic, and once more after the last of it.

The hands-free test peer: `le-test/le-peripheral SECONDS NONCE [plain|secure|hid]` on a Mac next to the tablet (from a Terminal
window or a session started from one; over ssh CoreBluetooth reports unauthorized). `secure` adds an encryption-required
characteristic, so `piano-bt-probe --le-pair` on the tablet makes bluetoothd pair (LE Secure Connections, Just Works) and the Mac
logs `secure-read`. `hid` shows that CoreBluetooth refuses a third-party HID service (`hid_service_added=0 error=8`, measured on
macOS 27.2): HID over GATT itself needs a real keyboard or mouse. `piano-bt-probe --le-rssi SECONDS` reports the RSSI distribution
of the test peripheral's advertisements (the RF check at a known distance).

#### 8.6 Radio health (bt-radio1, 2026-11-26, host-tested; tablet result pending)

The 11-22 owner session's HCI trace (1739 LE extended advertising reports in 27 minutes) had 1570 of them (90 %) at -101 dBm or
below, the best at -41 dBm; the strong reports came only in about 1.5 s windows every 120 s that line up with PianoWifi's background
scans. The same boot's 121 classic inquiries (GIAC, 12.8 s each, status 0) returned no Inquiry Result of any kind, so a BR/EDR
keyboard in pairing mode cannot be found either. The analysis (private notes, 2026-11-24 and 2026-11-26) ranks Wi-Fi's hold on the
shared 2.4 GHz front end first: station power save off (`piano-wifi-ps=0`, while Linux and Android doze between beacons), and the
firmware's default dual-MAC configuration with asynchronous SBS left on (Android sends `WMI_PDEV_SET_MAC_CONFIG` with it cleared).

To read this on any boot without a bluetoothd trace, the kext buckets the RSSI of every report it relays (`HciH4.h` `RadioRssi`):
LE Advertising Report, LE Extended Advertising Report, Inquiry Result with RSSI, Extended Inquiry Result; the plain Inquiry Result
(no RSSI) and Inquiry Complete are counted. Buckets: >= -60, -61..-75, -76..-90, -91..-100, <= -101 dBm. Properties
`piano-bt-radio-le-rssi` and `piano-bt-radio-classic-rssi` (five counts, `a/b/c/d/e`), `piano-bt-radio-le-reports`,
`piano-bt-radio-classic-results`, `piano-bt-radio-inquiries`; a console line at most every 30 s when the count changed:
`bt-radio1: LE reports=N rssi>=-60/-75/-90/-100/below=a/b/c/d/e best=B; classic results=N (no rssi N) rssi=... inquiries=N`.

Classic procedures (bt-classic2, 2026-11-29, host-tested; tablet result pending): the same counter set records what the controller
answered to the two classic procedures the host starts. `piano-bt-radio-inquiry-starts`, `-inquiry-rejects` and `-inquiry-status`
come from the Command Status of Inquiry (`0x0401`); `piano-bt-radio-pages`, `-page-rejects`, `-page-status` from the Command Status
of Create Connection (`0x0405`); `piano-bt-radio-connected`, `-connect-fails`, `-connect-status` from ACL Connection Complete
(status `4` is a page timeout: the peer's answer was not heard); `piano-bt-radio-connect-requests` counts incoming ACL Connection
Requests (none while bluetoothd leaves page scan off). A status of 255 means none yet. Console line when one changed:
`bt-classic2: inquiry commands=N rejected=N last-status=SS; pages=N rejected=N last-status=SS; ACL connected=N failed=N
last-status=SS; connection requests=N`.

`piano-bt-probe` prints the deltas of these counters over its own window: after `--scan`, `hci_inquiry_cmds`,
`hci_inquiry_rejects`, `hci_inquiry_status`, `hci_inquiry_completes`, `hci_classic_results`; after `--classic-sdp`, `hci_pages`,
`hci_page_status`, `hci_connected`, `hci_connect_fails`, `hci_connect_status`, `hci_connect_requests` (`hci_counters=0` on a kext
without them). They replace two fields that carry no information on macOS 27.3: IOBluetooth never sends `deviceInquiryStarted:`
(so `classic_started` is always 0) and reports every search the daemon ends with the constant error 1 (`classic_error=0x1`); a
page that fails comes back as the single status `0x0a`. `classic_api_start` (the framework accepted the search) and
`classic_daemon_stops` (the daemon ended a search) are the framework-side facts.
No address is kept. A healthy receiver with Apple devices in the room puts most LE reports above -90 dBm; the 11-22 boot would
have read `55/10/81/23/1570 best=-41`.

#### 8.7 Goal 11 offline HCI link model

The [host model](../../package/PianoBluetooth/BtHciLinkModel.h) exercises one LE central link to an explicitly addressed
peer. The WCN7860 board reference is the pinned Ubuntu `piano/dev` tree in §3, with H4 on QUP2 SE6 at 3.2 Mbit/s for the
level 5 path. H4 indicators, HCI opcodes and event layouts, feature bits, and errors `0x08` and `0x3e` use Bluetooth Core
5.4. [UART framing](https://www.bluetooth.com/wp-content/uploads/Files/Specification/HTML/Core-54/out/en/host-controller-interface/uart-transport-layer.html) ·
[HCI and flow control](https://www.bluetooth.com/wp-content/uploads/Files/Specification/HTML/Core-54/out/en/host-controller-interface/host-controller-interface-functional-specification.html) ·
[Controller errors](https://www.bluetooth.com/wp-content/uploads/Files/Specification/HTML/Core-54/out/en/architecture%2C-mixing%2C-and-conventions/controller-error-codes.html)

- The model accepts exactly one CMD, ACL, SCO, or EVT frame at a time, using the existing decoder's 1024-byte payload
  limit for ACL. It matches command replies by event kind, exact length, and little-endian opcode. Its event-mask patch
  uses the same `leEventMask` as level 5. It adds bits 6 and 11 to an eligible `0x2001` command and preserves local
  and remote feature masks byte for byte. The test supplies controller events explicitly.
- The fixture permits three create attempts per request. `0x08` and `0x3e` allow retries after 20 ms and 40 ms of
  simulated time. A successful Disconnection Complete releases the handle and credits for its unacknowledged ACL
  packets. A lost response or stuck command credit requires a power cycle. The attempt count, timings, three ACL
  buffers, peer addresses, handles, and bond keys are synthetic fixture values.
- Suspend closes admission to HCI TX and ACL TX immediately. The normal sequence drains outstanding work, waits for
  Reset Command Complete, then permits power-off. If a deadline expires, the model discards outstanding host work
  and requires power-off before reinitialization. Wake waits for fresh Reset and LE Set Event Mask completions.
  A mutex serializes transitions and a transport epoch rejects queued work from before wake.
- The fixture represents SMP outcomes and HOGP setup as host callbacks. It keeps one peer's successful bond in
  memory across power cycles. Each new link requires encryption and HOGP setup before it can accept HID input.
  The test covers failed pairing, wrong peers and keys, and stale callbacks even when the controller reuses a handle.

Run the [ASan/UBSan host test](../../package/PianoBluetooth/tests/hci_link_model_host.cpp) with
`python3 scripts/ci/self-tests.py --only package/PianoBluetooth/tests/`.
**Fix-image gate: HOLD.** Real keyboard and mouse pairing, HID input, and reconnect after wake still require the
owner's hands-on session. [Owner session checklist](../tools/bt-session.md)

#### 8.8 Board NVM (bt-nvm1, 2026-11-29, confirmed on the installed system)

This unit's WCN7860 answers the board-id request (EDL 0x23) with 0x0000. btqca's naming rule, which PianoBluetooth followed, then
loads the generic `gngbtnv20.bin`. That file carries Qualcomm's default RF front-end and power tables; the board's own file on the
same `bluetooth_a` partition is `gngbtnv20.b2e` (it differs in the RF tags 36, 85 and 86, and lacks tag 267). Another port of this
tablet reported, verified on the device, that the generic NVM leaves Bluetooth with a range of about 20 cm and that forcing board
0x2e restores normal range. It also fits §8.6: most LE reports at or below -101 dBm, which a correctly calibrated receiver cannot
decode. The live A/B at the end of this section confirmed it. No firmware is in this repository: the file is read from `bluetooth_a` as before.

`piano-bt-nvm-bid` (default 0x2e) names the board whose NVM is loaded when the controller reports 0x0000 or 0xffff; `=0` restores
the generic `.bin`. What the climb loaded is in the console, the registry and (level 5) a sysctl:

```
PianoBluetooth: bt-nvm1: piano-bt-nvm-bid=0x2e (board NVM when the controller reports board id 0; ...)
PianoBluetooth: level 4: ...; board id 0000 (override 002e); NVM gngbtnv20.b2e (13291 bytes, 55 segments, 102 tags, ...)
PianoBluetooth: bt-nvm1: NVM gngbtnv20.b2e 13291 bytes fnv1a XXXXXXXX; board 0000, override 002e (used)
```

`ioreg -l | grep piano-bt-nvm` and `sysctl machdep.piano_bt_nvm` give the last line's text: the file name, its size, an FNV-1a 32 of
the file as read (before the transport and sleep tags are patched), the reported board id and the override with `(used)`,
`(not used)` or `(its file is missing: the generic .bin)`. Root may write `machdep.piano_bt_nvm_bid` (0, or 1..0xfffe): the running
controller keeps its NVM, the value is used at the ladder's next climb. Two existing paths climb again (BT_EN low, then the whole
rampatch and NVM download): a wake from system sleep, and bluetoothd closing the serial device while attached (the worker resets
the controller before the next open; `bt-path1: client closed; resetting the H4 controller before reopen`, then
`levels 2..4: climb N`). So a live A/B needs no reboot: change the sysctl, then restart bluetoothd or sleep and wake.

**Tablet result (2026-11-29, installed `combined4`, one boot).** The A/B used the sysctl plus a bluetoothd restart, with a Linux test
peer advertising a GATT service, 60 s per round and `piano-wifi-ps=1`.
- `b2e` gave 193 / 180 / 183 / 189 peer LE reports per 60 s, against 0 / 1 / 1 / 0 with `.bin`.
- GATT read and write passed 4/4 on `b2e` and 0/4 on `.bin`.
- The last pair ran with Wi-Fi off and gave 189 against 0, so Wi-Fi soft-off no longer deafens the receiver.
- On `b2e` the median RSSI was -76 dBm, with every report above -100 dBm.
- On the same boot, Classic paging connected in 5.3 s, with 18 SDP services and an SSP bond, and macOS accepted the peer's HID mouse
  input.

On installed `combined5`, the climb line read `bt-nvm1: NVM gngbtnv20.b2e ... override 002e (used)`. The peer's HID key presses (F13
×5) and two mouse moves each reset `HIDIdleTime` (7/7).
[November 29 results](../results-2026-11-29.md#bluetooth-board-nvm-fix-installed)

#### 8.9 Unattended pairing and HID test modes (bt-probe-pair, 2026-11-29, host-tested; tablet result pending)

Only `/usr/local/libexec/piano-bt-probe` holds the scoped Bluetooth grant (its `com.apple.private.tcc.allow` entitlement, honoured
because its CDHash is in the ESP trust cache); an ad hoc client sees `authorization=0 power=0`, and the same client with the
entitlement but no trust-cache entry is killed. So the pairing and HID steps a test peer needs are probe modes. Each acts only on the
address given on the command line (the test peer), prints one `piano-bt-path1 MODE: key=value ...` line per stage and names any
other device by its last two octets at most; the older modes print what they printed before, `--scan` also the tail and class of
each classic device it finds.

| Mode | What it does | Exit 0 when |
|---|---|---|
| `--paired [ADDR]` | `IOBluetoothDevice pairedDevices`: class, connected, HID profile, LE/BR paired per device | listed (or ADDR is paired) |
| `--pair ADDR [SECONDS]` | `IOBluetoothDevicePair`, 25 s unless given; numeric comparison / Just Works confirmed and a legacy PIN request answered `0000`, both only for ADDR; every delegate callback (and every delegate selector the framework asks for but the probe lacks) is a line with `t_ms`. Then the connection and the audio profile, as `--connect` | paired and connected |
| `--unpair ADDR` | closes the link, `-[IOBluetoothDevice remove]` (private) for ADDR alone, then the paired list | no longer paired |
| `--hid-connect ADDR SECONDS [page\|wait\|l2cap]` | `page` (default): `openConnection` with authentication and a page timeout of up to 40.96 s, then waits for the IOHIDDevice macOS's HID host creates for ADDR (IOKit matching notification; the address in any property of the device or of three ancestors); `wait`: no page, for a peer that connects itself; `l2cap`: opens PSM 0x11 and 0x13 itself and decodes the interrupt reports (keyboard report 1, mouse report 2) | an IOHIDDevice for ADDR (l2cap: the interrupt channel opened) |
| `--hid-watch ADDR\|entry=0xID SECONDS [product=NAME]` | IOKit: opens (never seizes) the IOHIDDevices of ADDR, or the registry entry a `bt_hid_other` line named, and counts key downs (decoded, `%XX`-escaped `text=`), mouse X/Y/wheel and buttons; polls `IOHIDSystem` `HIDIdleTime` (`idle_resets`) as the known-positive. ADDR matches the forms 27.3 bluetoothd gives its `IOHIDUserDevice` (`SerialNumber` `XX:XX:XX:XX:XX:XX`, `LocationID` = the last four octets with the third's top bit cleared; `DeviceAddress`; raw bytes; one or two levels into arrays and dictionaries), in the address's order or byte-reversed (`match_key=...reversed`). When none does: the one Bluetooth IOHIDDevice whose `Product` is the device's name (IOBluetooth's cached name for ADDR, only with the Bluetooth grant; or `product=NAME`), `match_key=fallback.product`, never with two candidates (a `fallback=0 ... candidates=N` line). Every Bluetooth HID line ends with `name= serial_form= serial_tail=` (the `SerialNumber`'s shape and last two octets, never the address); the summary with `fallback= bt_hid_seen=` | any input value |
| `--le-pair ADDR SECONDS` | `--le-pair` with CoreBluetooth's private `BDAddress` checked when it is reported (another test-service peer is skipped) | as `--le-pair` |

A Bluetooth HID device without the address in the registry (already there, or appearing during the window) is printed as
`bt_hid_other=1 ... entry=0x...`, so `--hid-watch entry=0x...` can still read it. `--hid-watch` reports `not_permitted=1` if IOHIDFamily refuses the
keyboard to a process without Input Monitoring; since combined13 the probe carries it (the private `com.apple.private.tcc.allow` array
with `kTCCServiceListenEvent` next to `kTCCServiceBluetoothAlways`, the pattern of the microphone and camera probes: this tool only, its
CDHash in the ESP trust cache, no TCC database or policy change), so a paired keyboard's reports are read unattended (`HIDIdleTime` and the
mouse answered without it).
`tooling/native/piano-bluetooth/tests/test-probe-util.py` checks the pure helpers (`probe-util.h`: addresses, bluetoothd's HID forms,
the Product fallback, the usage table against the test peer's keymap, the report decoder), probe.m's registry matcher on
`IOHIDUserDevice`-shaped property sets. `tests/test-probe-commands.py` runs the commands against simulated frameworks. The userland
unit `piano-bt-probe` stages the probe, and the boot's trust cache gets its CDHash with it.

First tablet run (installed `combined5`, 2026-11-29): `--hid-watch ADDR` matched 0 devices by address, even though the peer's key
presses and mouse moves reached macOS (`HIDIdleTime` reset 7/7). The address match is a probe bug and still needs a fix.

#### 8.10 Power, bonds and LE links of your own devices (2026-12-27, host-tested; tablet result pending)

The other commands of the sister project's probe, in the same tool (`tooling/native/piano-bluetooth/NOTICE-btdiag.md`). Exit status
2 is a wrong argument, 3 a controller without power, 5 no Bluetooth grant, 4 anything that did not work.

| Command | What it does | Exit 0 when |
|---|---|---|
| `--power 0\|1` | sets what the Bluetooth switch of System Settings sets, and waits up to 9 s for the controller. Off ends the links and keeps the bonds | the controller has that state |
| `--connect ADDR` | connects a paired device with its stored key and asks for its audio profile. A device without a bond is refused, not paired | connected |
| `--le-connect TEXT` | the first LE peripheral whose name, advertised name or CoreBluetooth identifier contains TEXT: connects within 15 s, reads every readable characteristic (UUID and length are printed, never the value) and holds the link 35 s, longer than ATT's 30 s | the link lasted and something was read |
| `--tone HZ SECONDS [ADDR]` | plays a sine through the Bluetooth output (of ADDR), which is the default output for that time | the player ended well |

`--le-connect` ends with the driver's side of the link (8.5): `le_connections`, `le_length_changes` and `le_phy_updates` are the
controller's own events in this window, `le_ready_synth` those the driver added, `le_mask_from` and `le_mask_to` the last event mask
as the host sent it and as the controller got it. `0 0 2` for the middle three is a passive peer whose link the driver completed;
a timeout with `0 0 0` means that its features never came. `le_counters=0` is a kext without these counters.

### 9. Fallback

`piano-bt=0` (the default): nothing runs, the controller stays off (BT_EN low), the shared rails as PianoWifi leaves them. A level that
fails leaves the radio off (§8, safeOff); `piano-bt-baud=115200`, `piano-bt-peri=0`, `piano-bt-reset0=0`, `piano-bt-loop=0`,
`piano-bt-stop=N` narrow a failure down. USB keyboards and mice (B7) or the keyboard cover meanwhile.

### 10. Open questions and risks

1. BT_EN's SPMI owner (level 1). If it is not EE 0, the apps processor cannot drive it: level 2 stops at step 202 with that line and
   writes nothing; Linux's working BT_EN would then mean a different arbiter path (a question for the SPMI docs, then the owner).
   (needs-boot)
2. SE6's protocol at hand-over and the RCG's DFS state (level 1/3). Protocol 0xff means no UART firmware in SE6: the SE protocol
   loader (Linux's `geni_load_se_firmware`, with a firmware file) becomes a level of its own. (needs-boot)
3. The QUP2 core and config paths: Linux raises the interconnect votes (`qup-core` 2x 50 MHz above 115200, `qup-config`, the CPU
   path) where this driver votes none and relies on QUP2's BCM keepalive. If 3.2 Mbit/s loses bytes or stalls (TX timeouts, events
   dropped), run B4s and add the BCM vote (RPMh, like PianoA830's host votes) before level 5. (needs-boot)
4. The `bluetooth_a` GPT entry and FAT layout as NativeUfs sees them (level 4 opens it, retrying 30 s while NativeUfs comes up); the
   board id this unit's controller reports (selects `gngbtnv20.bXX`). (needs-boot)
5. The WCN7860 peripheral baud frame (`31 00 f1 ff 02 02 code`) is Ubuntu-only (not mainline); `piano-bt-peri=0` tests without it.
   The first HCI_Reset (ours) to a ROM without its patch: an answer is noted, none is not fatal (`piano-bt-reset0=0` skips it).
6. The address: whether the controller keeps a `0xfc14` address over HCI_Reset (written once more if not). The image build
   needs the private installation input. At this stage, the stock partition holding the unit's address was unknown.
7. Polled FIFO at 3.2 Mbit/s: lossless with RTS/CTS, but the thread spins in 5–20 µs steps during the download (~1 s); SE DMA (stream
   0x423 through a bypass bank, sheng's 32 KiB) or the IRQ path (level 6) before audio.
8. Two radios: until §7.2 is applied, PianoWifi neither takes the PMU lock nor owns a bit, so a boot with both waits 30 s on
   Bluetooth's side and Bluetooth never withdraws a rail while `piano-wifi≥2`; the words are PianoA830's, so a list without PianoA830
   cannot link either radio.
9. Sleep: the controller keeps its power and wakes the tablet (§6h, host tests only). Open until a tablet has shown it: whether
   bluetoothd itself ends its links before a sleep, and whether the controller repeats its WAKE_IND until it is answered.
10. Pairing-key storage: Apple's stack wants the keychain (AppleKeyStore, absent natively); option C keeps keys in its own file.
11. Coexistence: both radios' firmware runs on the one chip; Ubuntu runs them together. Heat and power: sessions stay attended.

### 11. Licence note

This repository's packages are BSD-2-Clause-Patent. Linux (`hci_qca`, `btqca`, `hci_sync`, `qcom_geni_serial`, `qcom-geni-se`,
`pwrseq-qcom-wcn`, `clk-rcg2`, `gcc-sm8750`, `pinctrl-spmi-gpio`) and QcaBluetooth's GPL core are the specification only: opcodes,
reply layouts, file names, tag numbers, register offsets, table values and the order of steps are facts; no code, comment or table is
copied (`package/PianoBluetooth/UPSTREAM`). UniXNU-sheng (BSD) is used for facts and design with attribution. The original survey
used KC kext/class names, Info.plist matching dictionaries and bluetoothd logs. The later native runtime patches and
[B9 audio audit](bluetooth-audio-analysis.md) additionally inspect owner-authorized external Apple images on the host;
only source patches and analysis belong in the repository. No Qualcomm binary is reverse engineered: the rampatch and NVM
(`LicenseRef-Proprietary-Firmware`) are data, read at run time from the tablet's own `bluetooth_a` (or a staged copy under the ignored
`out/`), never committed; only their names and sizes are logged. The Bluetooth address is a private installation input
read at run time from the locally built ADT. It stays out of logs and commits.
