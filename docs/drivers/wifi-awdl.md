# AWDL on PianoWifi, milestones M0–M2

M0 supplied the `awdl0` control plane. M1 connected it to on-air discovery on the level 8 radio.
M2 adds the off-channel data plane (`WMI_SERVICE_AVAILABLE` extended service bitmap + `WMI_OFFCHAN_DATA_TX_SEND_CMDID`),
RXDMA Monitor-Other (MO) Data decap to `awdl0` with optional `en0` reinjection and 64-slot 250 ms dedup,
real-peer `ifnet_notice_node_presence/absence`, 5 GHz channel escalation, and the Bluetooth channel-6 LE scan clamp.
The evidence so far is from host tests (ASan/UBSan, `-Wall -Wextra -Werror`) and native kext builds/gates.
RF behavior, real AirDrop/AirPlay transfers, WCN7860 live service bits, coexistence, and sleep/wake timing still require a RAM boot.

## Why

Stock `wifip2pd`/`sharingd`/`mDNSResponder` on macOS 27.3 need a BSD interface `awdl0` that is an Apple80211 *virtual interface*
(`IO80211VirtualInterfaceRole = "AirLink"`, not `"AWDL"`: `IO80211SkywalkInterface::setInterfaceRole`, role 6) with the IOUC event pipe.
Without it `sharingd` logs `Failed to initialize nw_interface, defaulting to loopback` (the pad1 AirDrop capture of 2026-12-13).
The control plane answers the daemons and posts sync-state and channel-sequence events. M1 also posts received Action frames through the same pipe.

## Switch

| boot-arg | default | meaning |
| --- | --- | --- |
| `piano-wifi-awdl=1` | `0` | `PianoWifi80211::start` spawns the `awdl0` controller (a child of en0's controller). With discovery enabled, en0 advertises `CARD_CAPABILITIES` bit 32 and answers IOC 94/95/450. The default preserves en0’s existing command bytes. |
| `piano-wifi-awdl-name=0` | `1` | diagnostic: leave `awdl0`'s BSD name to InterfaceNamer instead of preassigning `awdl0` (unit 0, prefix `awdl`) before registration. |

Both are `B` rows (kept on the line) in `tooling/k27/args-governed-defaults.txt`. `PianoWifiEthernet` owns the interface and the user client. `PianoWifi` owns the radio, including the two C engines. The default path skips the AWDL controller, DMA pool, worker scheduling and extra firmware commands.

## Files

| File | Role |
| --- | --- |
| `package/PianoWifi/PianoWifiAwdl.h` | `PianoWifiAwdl` (IOEthernetController, 400-slot vtable), `PianoWifiAwdlInterface : IOEthernetInterface` (346 slots), `PianoWifiAwdlUc` (IOUserClient); included once by `PianoWifiEthernet.cpp` |
| `package/PianoWifi/WifiAwdlCore.h` | the ~55 AWDL/P2P IOCTL dispatcher, EV 46/48/195 formatters, D2D-v1 -> AWDL TLV re-compressor, node-presence tracker (adapted copy, UniXNU-sheng `25d8b33`) |
| `package/PianoWifi/WifiAwdlIoucRing.h` | the 48-byte IO80211 event-pipe record writer, 64 KiB ring + 16 KiB state (verbatim copy, UniXNU-sheng `25d8b33`) |
| `package/PianoWifi/PianoWifiAwdlAbi.h` | our own small ABI the core needs (channel helpers, status structs); replaces `nw_abi.h`, which has no licence header and is not used |
| `package/PianoWifi/awdl/nw_awdl_proto.{h,c}`, `nw_p2p_awdl.{h,c}` | Protocol and P2P/ROC engines from M0, unchanged copies of Ath12kWifi `9f32a5e` |
| `package/PianoWifi/WifiAwdlEngine.h` | Channel selection (social + 5 GHz escalation), vdev and ROC lifecycle, PSF/MIF scheduling, Action + off-channel Data TX/RX, peer state, 3-mode HTT filter updates, and ch-6 coex state |
| `package/PianoWifi/PianoWifiAwdlRadio.h`, `PianoWifi.cpp` | Settings, data TX queue, callback lifetime, radio worker, `en0` reinjection/dedup wiring, power changes, and `en0` arbitration |
| `package/PianoWifi/WifiWmi.h`, `WifiAssoc.h`, `WifiLink.h`, `WifiHw.h`, `WifiDmaLayout.h`, `WifiHtt.h`, `WifiDp.h` | Extended WMI service bitmap (`WMI_SERVICE_READY` + `WMI_SERVICE_AVAILABLE`), `WMI_OFFCHAN_DATA_TX_SEND_CMDID` + completion, 16x2 KiB data TX DMA pool, 3-mode HTT RX selection, RXDMA MO Data decap + 64-slot 250 ms `DpRxDedup` |
| `package/PianoA830/board/PianoA830.cpp`, `package/include/PianoWcnRails.h` | Shared atomic word `piano_wcn_wifi_ch6_coex` linking `PianoWifi` and `PianoBluetooth` without a cross-radio kext dependency |
| `package/PianoBluetooth/HciH4.h`, `PianoBluetooth.cpp` | Clean-room `H4LeScanClamp` (`0x200B`/`0x2041` window/duty clamp, transition replay, single Command Complete suppression) and `piano_bt_set_wifi_ch6_coex` |
| `tooling/k27/sync-ionetworkinterface-188.py` | derives the IONetworkingFamily-188 form of `IONetworkInterface.h` into `out/native-kexts/PianoWifiEthernet/inc-net-188` (ahead of the SDK in `-I`) |
| `tooling/k27/check-kext-vtable-slots.py` | host-side vtable slot count of the new classes (346 / 400) |
| `package/PianoWifi/tests/{awdl_core_host,awdl_ring_host,awdl_engine_host,dp_host,dma_layout_host,wmi_host,assoc_host,apple80211_host}.cpp`, `package/PianoBluetooth/tests/bt_host.cpp` | host tests (ASan/UBSan) |

NOTICE entries (repo + commit) are in `package/PianoWifi/NOTICE` and the root `NOTICE.md`.

## `awdl0`

* `getNamePrefix() = "awdl"`; `ifnet_set_eflags(IFEF_AWDL_MASK = 0x003e0000)` in `attachToDataLinkLayer` (the four mask bits together + `IFEF_NOACKPRI`; the result and the resulting eflags are logged); Wi-Fi subfamily 3; `IFF_UP`.
* Properties on the interface: `IO80211VirtualInterfaceRole = "AirLink"`, `IOClassNameOverride = "IO80211P2PInterface"`, `IOBuiltin`, `NativeSandboxGrantProcess = "airportd,wifip2pd,sharingd,wifivelocityd,rapportd"` (the same list on en0, `patches/k27/0090`); on the controller `IOClassNameOverride = "IO80211Controller"`. Medium: `kIOMediumIEEE80211Auto`, selected (`IOSelectedMedium`), so `SIOCGIFMEDIA` answers `IFM_IEEE80211` with the link inactive; the link goes active on `AWDL_SYNC_ENABLED`.
* MAC: `((en0[0] ^ 0x04) & 0xfc) | 0x02` over the en0 address (the reference engine's derivation, `sheng_awdl_derive_mac`).
* `performCommand` answers `SIOCSA80211`/`SIOCGA80211` (the legacy ioctl half; SET needs root) with the same dispatcher.
* en0 (the parent): `CARD_CAPABILITIES` bit 32 set and NAN bit 72 clear while `piano-wifi-awdl=1`; `IOC 94 VIRTUAL_IF_CREATE` (role 6 -> 0, else `EOPNOTSUPP`; the role is at +12 of the 16-byte record, else `req_val`), `IOC 95 VIRTUAL_IF_DELETE` -> 0, `IOC 450 GATEWAY_ADDRESS` SET -> 0 (`WifiApple80211.h`, host-tested). With the switch off all three stay `EOPNOTSUPP`.

## The IOUC pipe (`PianoWifiAwdlUc`)

| Selector | Answer |
| --- | --- |
| 0 / 6 | an apple80211 request (`0x3c30` / `0x3c030` byte structure), dispatched to `WifiAwdlCore.h`; a SET's payload is inline at +8, a GET's answer goes to the output, a SET returns `{length, value}` |
| 1 | `useIOUC` = 1 |
| 2 | register the async notification (`OSAsyncReference64`); the owner wakes it with `sendAsyncResult64` after each ring record |
| 3 / 4 | start (rewind both ring offsets, sequence 0) / halt the event pipe |
| 5 | `useEventPipe` = **1** (en0's client, `PianoWifi80211Uc.h`, still answers 0 and is unchanged) |
| 7 | DriverKit support = 0 |

`clientMemoryForType(1)` is the 64 KiB ring (mapped read-only), `(2)` the 16 KiB state page (read-write) whose first words are `{read_offset, write_offset}` (`sheng_awdl_iouc_ring_state`; the writer refuses a corrupted reader offset). Records are the 48-byte `IOUCMetadata` + payload (`WifiAwdlIoucRing.h`). A record is written only while a client is open.

## Discovery on the Wi-Fi worker

IOC 117 enables sync. IOC 129 supplies the 16-slot channel sequence, 155 the election counter and metric, and 119/120 the discovery TLVs.
The controller submits bounded copies and wakes the worker. Only the worker touches WMI, HTT, the protocol state and the DMA rings.
It snapshots status under the settings lock and releases that lock before calling the controller.
Stop disables the pipe, releases the async reference under the writer lock, then waits for outstanding callbacks with the writer lock released.

The worker creates vdev 1 as STA / P2P_DEVICE. A 64 TU slot can request one passive visit of 16–56 ms on social channel 6, 44 or 149 when allowed by the current channel list.
A connection with recent traffic gets shorter visits. Bulk traffic, connection probes, authentication, joins, background scans and power transitions take priority.
Active scheduling uses monotonic microseconds with waits capped at 4 ms. A power transition wakes the worker and waits up to 45 ms for quiescence.
If the transport stalls, the worker keeps the shutdown request pending and logs a timeout.

Every FOREIGN_CHAN notification reinstalls the HTT RXDMA filter on both radios and both monitor status rings (mode 1 = MO Action + Action No-Ack during discovery, mode 2 = mode 1 + MD/MO MCAST/UCAST Data whenever a peer or queued data frame is present).
A cancel, exit, terminal event or timeout restores mode 0 (`en0` FP data and BAR filters with RXMON disabled) and clears the status filters.
A busy transport resumes at the unsent command. A new visit waits for the restore to finish.

The protocol builders write PSF and MIF frames into four dedicated 2 KiB DMA buffers. Each WMI management command supplies the ROC frequency and up to 64 inline bytes.
Only the matching completion frees a slot while the radio is live. WMI management RX and RXDMA Monitor Other (MO) feed the same Action classifier and duplicate filter.
The worker checks the RXDMA address, cookie, descriptor, padding and length before reading a payload. It returns buffers and WBM links even outside a visit.
Accepted frames update election, sync and peer state. The IOUC receives EV 48 with the Action body and peer metadata. EV 46 and 195 report sync and sequence changes.

## M2 data plane, presence, escalation and BT coexistence

* **Extended service bitmap & off-channel Data TX**: `WifiWmi.h` decodes both `WMI_SERVICE_READY_EVENTID` (bits 0..127, supporting firmware's 32-word nibble-packed array and compact 4-word arrays) and `WMI_SERVICE_AVAILABLE_EVENTID` (`0x00003`, tag `0x22f` bits 128..255 + `0x010` array bits 256..511). Against pinned `linux-sm8750-piano` `ath12k/wmi.h`, `WMI_TLV_SERVICE_OFFCHAN_TX_WMI` is bit **123** (base bitmap) and `WMI_TLV_SERVICE_OFFCHAN_DATA_TID_SUPPORT` is bit **144** (`extBitmap[0]` bit 16) — correcting the design note's draft numbers 140/233; all raw words and bits 123/144 are logged at pass start for RAM-boot verification on WCN7860. Unicast `awdl0` Ethernet frames are encapsulated via `nw_awdl_data_encap` into a 16x2 KiB DMA pool (`WifiDmaLayout.h`, allocated only when `piano-wifi-awdl=1`) and sent via `WMI_OFFCHAN_DATA_TX_SEND_CMDID` (`0x07009`, tag `0x283`) when firmware advertises either off-channel service bit (with a counted `WMI_MGMT_TX_SEND_CMDID` fallback otherwise) and completed on `WMI_OFFCHAN_DATA_TX_COMPLETION_EVENTID` (`0x07009`, tag `0x282`). Multicast/broadcast data frames use `WMI_MGMT_TX_SEND_CMDID`. ROC scans include `WMI_SCAN_OFFCHAN_DATA_TX` (`0x4000`).
* **MO Data decap, `en0` reinjection and 64-slot 250 ms dedup**: In HTT mode 2, `dpPollAwdlMo` routes RAW/Native-WiFi 802.11 Data frames through `nw_awdl_data_decap` (AWDL LLC/SNAP `aa:aa:03 00:17:f2 08:00` + RFC 1042 fallback, filtering self-SA, foreign unicast DA, and 16-slot 802.11 retry duplicates) into `PianoWifiAwdl::dataRx` (`inputPacket` + Skywalk RX counters). Only while the monitor path is active (plus a 250 ms exit tail), diverted `en0` Ethernet/EAPOL frames in `kHttErrDst` are reinjected through `level8Deliver`, deduplicated against REO `dpPoll` via a 64-slot `(peer_id, tid, seq_ctrl)` 250 ms table (`DpRxDedup`, A-MSDU first/last subframe aware). When `piano-wifi-awdl=0` or idle outside monitor mode, `en0Dedup` is `nullptr`.
* **5 GHz escalation & peer presence**: `WifiAwdlEngine::permitted` allows any supported AWDL channel (`nw_awdl_is_supported_channel`) that is active and non-passive/non-DFS in the current regulatory channel list so `nw_awdl_proto` can escalate onto non-social 5 GHz channels (e.g. 149/44/36/40/48/153/157/161) when active data traffic is flowing, reporting the active escalated channel sequence in `status()`. `PianoWifiAwdl::stateChanged` drives `sheng_awdl_nodes_update` / `drainNodeEvents` to invoke `ifnet_notice_node_presence` (LQM/NPM 100) and `ifnet_notice_node_absence` with `AF_LINK` `sockaddr_dl` for real peers and clears all nodes on disable/quiesce/stop.
* **BT 2.4 GHz channel-6 coexistence clamp**: `WifiAwdlEngine` updates `piano_wcn_wifi_ch6_coex` (defined in `PianoA830`, declared in `PianoWcnRails.h`, cleared unconditionally on disable/sleep/shutdown). `PianoBluetooth` exports `piano_bt_set_wifi_ch6_coex(bool)` and runs `H4LeScanClamp` (`package/PianoBluetooth/HciH4.h`): while active, outgoing HCI `LE_Set_Scan_Parameters` (`0x200B`) and `LE_Set_Extended_Scan_Parameters` (`0x2041`) are clamped to scan window `[4, 16]` (`2.5..10 ms`), passive duty `<= 10 %` (`interval >= 10 * window`), and active duty `<= 20 %` (`interval >= 5 * window`). Unclamped commands are saved and replayed on `0 -> 1` (clamped) and `1 -> 0` (exact original restored), suppressing only the single matching controller `Command Complete`/`Status` event for each synthetic replay. When `piano-wifi-awdl=0`, `piano_wcn_wifi_ch6_coex` stays `0` and the H4 stream is untouched.

## Header sync (IONetworkingFamily-188)

The 27.3 version of `IONetworkInterface` uses reserved slots 5–10 for `configureOutputPullModel`, `configureInputPacketPolling`, `reportDataTransferRates`, `dequeueOutputPackets`, `dequeueOutputPacketsWithServiceClass` and `enqueueInputPacket`.
These occupy slots 319–324 in `IOEthernetInterface`. The collection exports reserved methods 11–15 only.
`sync-ionetworkinterface-188.py` updates those six declarations in a generated header, leaving the SDK untouched.
The Ethernet build checks that the object refers only to reserved methods 11–15 and has the expected 346 and 400 slots.
`tooling/k27/kext/PianoWifiEthernet.json` requests both extra vtable comparisons.
The 27.3 link identified slot 16 as `OSMetaClassBase::_RESERVEDOSMetaClassBase3` in the source kernel and `OSMetaClassBase::Dispatch(IORPC)` in the stock base.
The interface uses the controllers’ existing slot 16 exception. All other slots remain in the comparison.

## Host gates

Run `tooling/k27/build-native-piano-wifi.sh` and `tooling/k27/build-native-piano-wifi-ethernet.sh` with the matching kernel and SDK.
These run the host fixtures, compile the native objects, check stack and imports, and check the interface and controller vtable lengths.
The discovery fixtures use ASan, UBSan and `-Wall -Wextra -Werror`.
For each prospective RAM boot, check the actual image’s `build-kc.log` for both lines. A successful link alone does not enforce them.

```text
vtable check PianoWifiAwdlInterface vs IOEthernetInterface: 0 problem slots
vtable check PianoWifiAwdl vs IOEthernetController: 0 problem slots
```

## M0 pass criteria on a tablet (REA section 4c), single RAM boot with `piano-wifi-awdl=1`

1. en0 associates, DHCP, traffic as before (and a control boot with the default `0`: no regression).
2. `ifconfig awdl0`: UP, RUNNING, `fe80::`, IEEE 802.11 media, eflags `0x003e0000` (`LOCALNET_PRIVATE|IPV6_ND6ALT|RESTRICTED_RECV|AWDL|NOACKPRI`).
3. `ioreg`: `awdl0` with `IO80211VirtualInterfaceRole = "AirLink"`, `IOClassNameOverride = "IO80211P2PInterface"`, a `PianoWifiAwdlUc` client of `wifip2pd`.
4. `wifip2pd` maps the pipe (selectors 2, 3, 5=1), sends IOC 117, 129, 120 without error (the kernel log line `awdl0 user client: selector ...` shows each first selector and every failure).
5. `sharingd` creates its `nw_interface` on `awdl0` (no `NetworkError Code=1` / loopback fallback).

The RAM boot still needs to establish the exact `ifnet_set_eflags` verdict (logged), whether InterfaceNamer keeps the preassigned `awdl0`, the payload shape of EV 46/195 beyond the core's (a state word / empty), and the AF_LINK form of `ifnet_notice_node_presence`.

## M1 & M2 checks for the RAM boot (NOT verified on hardware yet)

1. Verify RF visits and actual PSF/MIF transmission and reception, including the EV 48 payload seen by the daemon, and nearby peer appearance in the AirDrop sheet.
2. Verify WCN7860 live `WMI_SERVICE_READY` / `WMI_SERVICE_AVAILABLE` bitmaps (bits 123/144), `WMI_OFFCHAN_DATA_TX_SEND_CMDID` completion status, and whether WCN7860 requires a `WMI_VDEV_TYPE_MONITOR` vdev for MO payload delivery (`mo.statusPpdus` vs `errActionCandidates` / `errDataCandidates`).
3. Verify real end-to-end AirDrop file transfer and AirPlay over `awdl0`, including 5 GHz channel escalation and `ifnet_notice_node_presence/absence` (`AF_LINK` `sockaddr_dl`) IPv6 ND6ALT neighbor behavior.
4. Compare `en0` throughput and association with `piano-wifi-awdl=0` and `piano-wifi-awdl=1`, and exercise Wi-Fi/BT 2.4 GHz channel-6 coexistence (`piano-bt-wifi-ch6-coex`).
5. Exercise scan, rejoin, radio toggle, and system sleep/wake during an active ROC visit and verify mode-0 filter restore and synchronous sleep quiesce ack `< 50 ms`.
