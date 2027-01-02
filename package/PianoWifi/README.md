# PianoWifi

The Qualcomm WCN7860 Wi-Fi (PCI 17cb:110e on PCIe0, `pcie@1c00000`) for native macOS 27 on piano. **Levels 1 to 6**: the survey,
the power sequence, the PCIe0 link, the firmware over MHI, the WLAN firmware's QMI service over the chip's IPC router channels,
and then the copy engine, the host transport, the firmware's message interface and a passive scan. Each level includes the ones
below it, each stops the ladder where it fails (leaving WLAN_EN low and PERST# asserted), and nothing runs without `piano-wifi`.
Nothing above level 1 has run on hardware yet: read one boot's log before raising the level.

- `piano-wifi=1`: GCC (the PCIe0 and PHY power domains, resets, branch clocks and votes), TCSR, TLMM (WLAN_EN, SW_CTRL, PERST#,
  CLKREQ#, WAKE#), the controller (PARF, DBI, iATU) and the PHY (PCS) only when powered and clocked, the SMMU entries of streams
  0x1400/0x1401, the supplies' RPMh resources in the AOP command database. Every MMIO access is a load.
  `piano-wifi-spmi=1` adds the supplies' PMIC regulators and the BT_EN / sleep clock pins over the SPMI observer channel (the only
  stores: that channel's read commands).
- `piano-wifi=2`: the six PMU rails by RPMh on apps DRV-2 (mode NPM, the voltage piano's own DT asks for, enable — one transaction
  per rail under PianoA830's DRV-2 lock), with the PMIC read back before and after; PERST# low, CLKREQ# to its PCIe function,
  WLAN_EN low 150 ms then high, the PMU's 50 ms, SW_CTRL read. The PCIe PHY's two LDOs — one of them the UFS PHY's PLL supply — get
  no command at all and are only checked for not having moved.
- `piano-wifi=3`: the PCIe NoC's bus clock manager `SN4` voted first (the chip's DMA path, as pcie-qcom votes it before the
  controller's clocks; withdrawn wherever the chip is given up; `piano-wifi-noc=0` skips it), the GDSCs out of collapse, the
  aux/rchng RCG sources, the branch votes (under PianoA830's GCC vote lock), the
  TCSR reference gate, the two block resets, the PARF set-up, the 128-write QMP v7 PHY sequence, the endpoint's BDF-to-SID entry,
  the root port, PERST# released at least 100 ms after it went low, the LTSSM, L0, the configuration window and `17cb:110e`, the
  memory window, BAR0's size and address, and stream 0x1401 through an SMMU bypass context bank.
- `piano-wifi=4`: a DMA window sized from firmware staging and enabled rings (`WifiDmaLayout.h`), BAR0's MHI block,
  `image/peach/amss20.bin` read at run time from the tablet's own `modem_a`
  (never from this repository) and checked in the window against the stock file's SHA-256, then what the chip's own host does
  before the doorbell (`WifiPbl.h`): ath12k's whole power-on reset of the chip (`piano-wifi-socreset=0` skips it), the BHIe
  receive vector block cleared, MSI on, its address the controller's MSI receiver (`WifiMsix.h`); BHI for the boot
  loader (its status cleared first), the MHI contexts once the device reports READY (`piano-wifi-ctxearly=1` also writes them
  before the doorbell, as the boots before 2026-11-12's fourth round did), BHIe for the second ELF, mission mode. Polled. The
  MHI/BHI/BHIe block is logged before the doorbell, every change of its status words while waiting, the TLP counters of both
  ends of the link (`piano-wifi-ras=0`), and after a failure where the chip's DMA went (PCI status, AER, the SMMU's faults, the
  sink, whether the image is still the stock one) (docs/drivers/wifi.md sections 10.21 and 10.23). Since the fifth round (§10.24):
  the crash dump's segments and vector table are given to the chip right after the receive block's clear (`piano-wifi-rddm=0`
  skips it), and read back and decoded whenever the firmware later reports its crash dump environment or a system error; the
  ladder's lines from the doorbell on are held (`piano-wifi-defer=0`), since a console line held this thread for 2 s right
  after mission mode in wifi-4a, and since the sixth round printed by a helper thread at every phase change and within a second,
  which also watches each level's hard deadline (`piano-wifi-deadline`, §10.25); mission mode asserts the device wake doorbell
  (`piano-wifi-wake=0`); the MHI rings sit at multiples of their own length and the context arrays on pages of their own, as the
  MHI host allocates them.
- `piano-wifi=5`: the chip's two IPC router channels (20 out, 21 in) over MHI with their rings and 8 KiB buffers in the same
  window, the IPC router itself (hello, the firmware's service announcement), and the WLAN
  firmware's QMI service: the radio's capability, the indication registration, the host capability, the firmware's memory regions
  answered out of the window, the chip's capability, the regulatory database and the China-region board file in 6 KiB segments,
  the PHY and auxiliary microcodes by address, the trace configuration, and the firmware's ready indication — the level's gate.
  Every file is read at run time from the tablet's own `modem_a`. `piano-wifi-mode=1` also sends the firmware's options, the host's
  copy-engine configuration (with the shadow register list under `piano-wifi-shadow=1`) and the mode, which is level 6's doorway;
  `piano-wifi-iova=1` gives the endpoint a translating context bank so its data rings get 32-bit addresses from any managed bank.
  Hard radio off returns the window after both reset pins, PCIe link-down and any SMMU detach are confirmed. Diagnostic soft off
  keeps the firmware transport live and retains the backing it can still reach.
- `piano-wifi=6`: the copy engine's four pipes in the same window (a source, a destination and a destination-status ring each,
  programmed through BAR0's window register, polled through the chip's own pointers in host memory), the host transport's
  handshake (its ready message, the firmware's message interface connected, set-up complete, the credit accounting), that
  interface's service-ready and ready events, the host's initialisation with this chip's 72-word resource configuration, a
  station virtual device, and a **passive scan**: the networks it finds are logged (the address masked unless
  `piano-wifi-bssid=1`) and published as the property `piano-wifi-scan`. Then the teardown: the scan stopped, the device
  deleted, the rings disabled. `piano-wifi-band=0` scans only the 2.4 GHz band; `piano-wifi-wmitimeout` and
  `piano-wifi-scanwait` are the deadlines. `piano-wifi=6` implies `piano-wifi-mode=1`. No association, no keys, no data path.
- `piano-wifi=7`: level 6 keeps its virtual device and the transport after the scan, and **the join** runs on them
  (`WifiSta.h`, docs/drivers/wifi.md §13.3): the network of the join profile (`machdep.piano_wifi_join`, written by root;
  waited for up to `piano-wifi-l7wait` ms) chosen from the scan list — the strongest access point of the name the profile can join,
  5 GHz (its permitted radar channels too) before 2.4 GHz
  — then the station's parameters (802.3 both ways, power save off), the peer and its HTT peer map, its default routing and 17
  reorder queues, the start on the network's channel, Open System authentication and the association request as management
  frames, the peer's association (WPA2: the four-way handshake still to come), the station up; watched for
  `piano-wifi-l7hold` ms or until the access point ends it, then taken down. The log has states, status codes, the AID and
  lengths, never a name, an address or a key. `piano-wifi-l7=N` switches its pieces (WifiSta.h `kStaFlag*`).
- `piano-wifi=8` enables the data path. TX bounce buffers and native RX pages use cacheable CPU mappings with explicit
  cache maintenance. Control memory and ring descriptors use the write-combined mapping. The worker reaps up to eight
  consecutive nonempty passes before checking control work, then sleeps when the rings and TX queue allow it.
- The macOS side (`PianoWifiEthernet.cpp`, its own kext): an `IOEthernetController` on PianoWifi publishing the built-in
  primary `en0`, **link down** until the station's port opens. PianoWifi carries what a Mac's device tree carries on its Wi-Fi
  function (`built-in`, `network-interface-unit-en` = 0, `local-mac-address`) and registers at its start, at every level, so
  `en0` is there from the boot on whatever the firmware and the radio do. The kernel names it (`PianoIfSelfName.h`), whatever
  configd's database holds. The scan list stays PianoWifi's property; on the tablet `tooling/native/piano-wifi` prints it
  (addresses masked, `--full` for all of it, `status` for the ladder's result).
- Power: the radio is off below `piano-wifi=2`; from there the driver joins the power tree and a suspend stops the radio (the
  scan, the device, the rings, then WLAN_EN low and PERST# asserted), with nothing brought back on the wake.

Design, hardware facts, the bring-up ladder, the macOS side, the per-level test procedure with its expected lines and failure
meanings: `docs/drivers/wifi.md`.

| File | What |
|---|---|
| `PianoWifi.cpp` | the IOService on IOPlatformExpertDevice: the survey thread, the mapped windows, the logged writes, the RPMh transactions, the SPMI reads, the SMMU stream, the DMA window, BAR0, the levels' reports and the `piano-wifi-survey` / `piano-wifi-link` properties |
| `WifiSurvey.h` | portable: what level 1 reads and the gates that keep it off unpowered blocks (no store in the file), decoders, the SMMU scan, the cmd-db lookup, the PMIC survey |
| `WifiBringup.h` | portable: levels 2 and 3 — the writes, their order, read-backs, bounded polls, what each failure leaves behind |
| `WifiPhySeq.h` | the PHY sequence table and its provenance note (PaganiWifi, from the 13T's vendor device tree) |
| `WifiMhi.h` | portable: the firmware file's layout, the DMA arena, the BHIe vector table, the BHI/BHIe boot machine, the MHI contexts |
| `WifiPbl.h` | portable: level 4 before the doorbell — the chip's power-on reset, the endpoint's MSI into a sink, the RAS DES TLP counters, the image hashed as the chip reads it |
| `WifiSha256.h` | portable SHA-256 (FIPS 180-4) for that check, after PianoAudio's (`UPSTREAM`) |
| `WifiChannels.h` | portable: level 5's transport — the two IPC router channels' contexts and rings, their preparation and start commands, the receive buffers (only on a running channel 21), a send, the event walk (a completion names the ring element: per-element buffer records and the host's read pointer, §10.25), and the M0 answer |
| `WifiRddm.h` | portable: the firmware's crash dump (RDDM) over BHIe — the segments and vector table given before the boot, the receive status, and the bounded decode (the header's files, the failure reason, error-like strings only when there is no reason; the serial masked) |
| `WifiQmi.h` | portable: the QMI message writer and the typed readers over the copied codec's parse |
| `WifiWlfw.h` | portable: the WLAN firmware's message set and the step machine, the memory answer, the downloads, the copy-engine configuration and the shadow list, every answer and indication to the owner with its result and error codes, the board file for a board identifier |
| `WifiRestart.h` | portable: how long a silent firmware is waited for, the back-off between two passes, the wait for the firmware partition, and which join request a late supplicant opens again |
| `WifiSmmuWindow.h` | portable: the 32-bit window for stream 0x1401 (a translating context bank and its table: 4 KiB leaves over a scattered, wired lease), copies of PianoDpu's and PianoUsbHost's SMMU pieces (`UPSTREAM`) |
| `WifiQrtr.c/.h` | the IPC router and QMI codec, a copy of PianoPower's with its additions and one change, the flow-control answer naming our port (P21; `UPSTREAM`; PianoPower is not modified) |
| `WifiFirmware.c/.h` | the firmware ranges read in place from `modem_a` through NativeUfs (no file is held whole) |
| `WifiCe.h` | portable: level 6's copy engine — the three rings of a pipe, their registers, a send, the receive buffers, the event walk, the teardown |
| `WifiHtc.h` | portable: the host transport — the header, the ready message, a service connected, set-up complete, the credit records |
| `WifiWmi.h` | portable: the firmware's message interface — the codec, the initialisation, the capability and ready events, a virtual device, the scan, the management-frame parse and the scan list |
| `WifiLink.h` | portable: level 6's ladder over those three, as one step machine with a clock and one outstanding command; with level 7 it keeps the device after the scan and hands its transport over (an event hook, `linkSendWmi`) |
| `WifiScanLog.h` | portable: the last eight scans, with length and time on 2.4 GHz, in the uptime's ms: `machdep.piano_wifi_scans`, to lay beside Bluetooth's lost sound (W-638) |
| `WifiSta.h` | portable: level 7, the join — the profile's network chosen from the scan list, the station's parameters, the peer and its HTT peer map, its default routing and 17 reorder queues, the start, Open System authentication, the association, the peer's association, the station up, the watch, the teardown |
| `WifiNameScan.h` | portable: the menu's scan for names (`PianoWifiNamedScanV1`) — a live SCAN_REQ / SCAN_REQ_MULTIPLE naming networks the published list does not name (a network that hides its name) pools its names; the radio's next scan is active, a 5 GHz leg then a 2.4 GHz leg whose probes carry them, and its published list ends the front end's ticket (CARD_CAPABILITIES bits 22 and 46) |
| `WifiScanPart.h` | portable: the scan macOS asks for, in parts (W-645): only the channels of its request, 2.4 GHz first, then 5 GHz, each with a probe request, then the radar channels, listening only; the list is published after each part. The queue of asks and the rest of each channel are `WifiScanRefresh.h` |
| `WifiDp.h` | portable: level 8, the data path — the transmit, completion, reorder, exception, release and idle link rings the host programs itself, the reorder unit's set-up, the receive ring selection, the receive turn (frames out of their buffers, EAPOL told apart, every buffer posted again) and a frame sent |
| `WifiDmaCache.h` | cache-line range and point-of-coherency maintenance for isolated DP payloads |
| `WifiNet.h`, `PianoWifiNet.h` | the network boundary (docs §13.7): `PianoWifiNet.h` is the C contract en0 and user space include (the in-kernel frame interface, the 802.1X port's messages); `WifiNet.h` its portable side (the messages read and built, EAPOL frames wrapped, the handshake's messages named, the frame queue, the keys' order) |
| `WifiDot11.h` | portable: the 802.11 frames of the join (authentication, association request with the RSN element, the answers, deauthentication), from IEEE 802.11 |
| `WifiProfile.h` | the join profile's structure and rules, shared with `tooling/native/piano-wifi-join` |
| `WifiReg11d.h` | portable: the 802.11d country offload (`piano-wifi-reg-11d`, default 0) — the firmware's 11d scan started with the association and stopped at its end, the new-country event parsed, and the decision that hands a code to the SET51 transaction: no unknown code, no repeat of the carried one, one change per association, the board default stands until one applies |
| `PianoWifiEthernet.cpp` | the macOS side: the built-in primary `en0`, and with level 8 the station's 802.3 frames and link through PianoWifi's boundary; its own kext, matched on PianoWifi from the boot on, linked against PianoWifi |
| `WifiTxPull.h` | en0's TX pull model (docs §5.2 B). `outputStart` reserves up to 64 credits before asking the family's classq for a packet list. No room answers `kIOReturnNoResources`. A transmit turn that freed slots signals the output thread once. `machdep.piano_wifi_tx_pull_state` reports the counts. |
| `WifiHw.h` | the register facts, each with its source |
| `SpmiObserver.h`, `SmmuStream.h`, `FatVolume.c/.h` | copies of PianoPower's and PianoDwc3's (`UPSTREAM`; those packages are not modified) |
| `tests/wifi_host.cpp` | host tests of level 1 against register models (gates, decoders, SMMU, cmd-db, PMIC) |
| `tests/bringup_host.cpp` | host tests of levels 2–4: the rail votes and their rules, the pin and PHY order, the link polls and timeouts, configuration space and BAR sizing, the MHI boot, each with injected faults |
| `tests/qmi_host.cpp` | host tests of level 5: the QMI codec, the copied router, the two MHI channels, the firmware's service and the 32-bit window, each with injected faults |
| `tests/wmi_host.cpp` | host tests of level 6: the copy engine's registers and rings against a model of the chip, the transport's handshake and credits, the initialisation's TLVs, the scan and its list, the hand-off to level 7, the table of what the chip sent (`WifiTally.h`), the diagnostics log switched off once for each start of the firmware, each with injected faults |
| `tests/assoc_host.cpp`, `tests/sta_host.cpp` | host tests of level 7: its messages read back as the firmware reads them; the frames, the choice, the reorder queues, the peer map and the whole join against a firmware and access-point model (refusals, silence, a late profile, a disconnect, a stop) |
| `tests/dp_host.cpp`, `tests/net_host.cpp` | host tests of level 8: the rings' registers, the received frames and their buffers, a frame sent and its completion against a ring model; the 802.1X port's messages, the EAPOL frames, the frame queue and the keys' order |
| `tests/dp_cache_host.cpp`, `tests/dma_layout_host.cpp` | separate CPU and device views for cache maintenance and WC fallback, 256-buffer TX ring wrap, bounded multi-pass polling and DMA window budget |
| `tests/deaf_join_host.cpp` | `WifiDeafJoin.h`: the firmware-restart decision after a deaf association or a beacon miss (`piano-wifi-deaf-restart`), its 120 s gap, and the end history behind `machdep.piano_wifi_ends` |
| `tests/tx_pull_host.cpp` | TX pull against the 256-slot queue, with 32-packet batches, concurrent EAPOL, stale and partial reservations, backpressure and the diagnostic room probe and push paths |
| `tests/reg11d_host.cpp` | `WifiReg11d.h`: the 11d scan-start/stop commands and the new-country event read back from their bytes, the decision sequence (service bit, mode 0, one change per association, no invalid or carried code), and the apply through the SET51 transaction (send once, the regulatory answer applies, the snapshot and its channel list follow, rejection and timeout refuse) |
| `tests/rejoin_regdb_model_host.cpp` | standalone ASan/UBSan coverage of scan-first recovery and RX buffer accounting after involuntary loss, menu and wake join intent, firmware country and channel filtering, and scan/GET103 security fields |
| `tests/irq_sleep_host.cpp`, `tests/msix_host.cpp` | `WifiIrq.h`: the masked receiver and the thread's sleep against a register model (an idle minute, a message during a turn, a lost interrupt against a late one, 1000 minutes of a settled association, a line that is off, power taken away, a time that falls due during the turn); `WifiMsix.h`: the route, the ring words, the counters and a storm of a vector nobody owns |
| `tests/latewifi_host.cpp` | the restart, power, wait and sleep paths of `PianoWifi.cpp` itself (`latewifi_sources.py`) on a virtual clock with a model of the MSI receiver: late firmware, power-downs that are not confirmed, a radio off for hours, a request while it is parked, an event between the look and the sleep, a lost and a late interrupt |
| `tests/scan_leave_host.cpp` | the scan slot of `PianoWifi.cpp` and the front end's completions (`scan_leave_sources.py`) on a virtual clock with a model of the firmware's scan: a leave, a join, a lost access point and Wi-Fi off in the middle of a scan, and what the menu is given afterwards; and the first opening of the menu after quiet minutes, joined and not: what is on the air, and when each part is handed out (W-645) |
| `tests/log_worker_host.cpp` | the held log and its helper out of `PianoWifi.cpp` (`log_worker_sources.py`): hours without a line, a console that holds the helper, more lines than the ring holds, the flush, a level past its deadline |
| `tests/awdl_bridge_host.cpp`, `tests/awdl_radio_host.cpp` | `WifiAwdlBridge.h`, `WifiAwdlFrame.h` and the receive path's AWDL half: bring-up, templates, data and its retry, A-MSDU, peers coming and going, en0 beside it, teardown |
| `tests/awdl_transfer_host.cpp`, `tests/awdl_transfer_sources.py` | files in both directions with two devices beside a station transfer, across a sleep, through `PianoWifi.cpp`'s own receive turn |

The offline rejoin suite uses synthetic firmware rules and an AP that changes channel across station generations. It models
SET22 disassociate followed by SET19 OFF/ON and a fresh SET20 from the client's saved network after ON or wake. Multi-AP
roaming, actual airportd auto-join and menu-row click verification remain **HOLD** for the device gate.

Build: `tooling/k27/build-native-piano-wifi.sh` (the four host test programs, the `FatVolume.c` drift check, the objects, the
import check) and `tooling/k27/build-native-piano-wifi-ethernet.sh` for the macOS side. Both are in
`configs/k27-native-kexts.txt`, PianoWifi after PianoA830 and NativeUfs (whose symbols it links against) and PianoWifiEthernet
after PianoWifi; both are inert without `piano-wifi` (the Ethernet one without `piano-wifi=6`). No firmware is in the build.
Sources and licences: `UPSTREAM`, `LICENSE` (BSD-2-Clause-Patent).
