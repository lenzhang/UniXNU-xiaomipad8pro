# AWDL on PianoWifi: milestone M0, the `awdl0` control plane

Status: M0 is host-built and host-tested; no tablet run yet (the RAM boot with `piano-wifi-awdl=1` is the next gate).
Design authority: the AWDL port design analysis of 2026-12-15 (kept with the maintainer's host-check notes; sections 1, 2.1, 2.3, 3, 4 and the M0 definition in 4c).
M1 (on-air discovery: P2P_DEVICE vdev, ROC, PSF/MIF, MO RX) and M2 (unicast data, 5 GHz escalation, BT channel-6 clamp) are not here.

## Why

Stock `wifip2pd`/`sharingd`/`mDNSResponder` on macOS 27.3 need a BSD interface `awdl0` that is an Apple80211 *virtual interface*
(`IO80211VirtualInterfaceRole = "AirLink"`, not `"AWDL"`: `IO80211SkywalkInterface::setInterfaceRole`, role 6) with the IOUC event pipe.
Without it `sharingd` logs `Failed to initialize nw_interface, defaulting to loopback` (the pad1 AirDrop capture of 2026-12-13).
M0 brings that control plane up with a loopback RF stub: it answers the daemons, posts the sync-state and channel-sequence events, and sends nothing on the air.

## Switch

| boot-arg | default | meaning |
| --- | --- | --- |
| `piano-wifi-awdl=1` | `0` | `PianoWifi80211::start` spawns the `awdl0` controller (a child of en0's controller); en0 advertises `CARD_CAPABILITIES` bit 32 and answers IOC 94/95/450. With `0` nothing below exists and en0 is byte for byte as before. |
| `piano-wifi-awdl-name=0` | `1` | diagnostic: leave `awdl0`'s BSD name to InterfaceNamer instead of preassigning `awdl0` (unit 0, prefix `awdl`) before registration. |

Both are `B` rows (kept on the line) in `tooling/k27/args-governed-defaults.txt`. No new kext: the code is compiled into `PianoWifiEthernet` (`configs/k27-native-kexts.txt`).

## Files

| File | Role |
| --- | --- |
| `package/PianoWifi/PianoWifiAwdl.h` | `PianoWifiAwdl` (IOEthernetController, 400-slot vtable), `PianoWifiAwdlInterface : IOEthernetInterface` (346 slots), `PianoWifiAwdlUc` (IOUserClient); included once by `PianoWifiEthernet.cpp` |
| `package/PianoWifi/WifiAwdlCore.h` | the ~55 AWDL/P2P IOCTL dispatcher, EV 46/48/195 formatters, D2D-v1 -> AWDL TLV re-compressor, node-presence tracker (adapted copy, UniXNU-sheng `25d8b33`) |
| `package/PianoWifi/WifiAwdlIoucRing.h` | the 48-byte IO80211 event-pipe record writer, 64 KiB ring + 16 KiB state (verbatim copy, UniXNU-sheng `25d8b33`) |
| `package/PianoWifi/PianoWifiAwdlAbi.h` | our own small ABI the core needs (channel helpers, status structs); replaces `nw_abi.h`, which has no licence header and is not used |
| `package/PianoWifi/awdl/nw_awdl_proto.{h,c}`, `nw_p2p_awdl.{h,c}` | the protocol and P2P/ROC engines (verbatim copies, Ath12kWifi `9f32a5e`); compiled and linked into the kext (`-fapple-kext`, `signed-integer-overflow` sanitizer off for `nw_*` so no new ubsan import) and host-compiled with `-Wall -Wextra -Werror` + ASan/UBSan, but no entry point is called in M0 (they are M1's); `tooling/k27/kext-shim/errno.h` maps the verbatim `<errno.h>` onto xnu's `<sys/errno.h>` |
| `tooling/k27/sync-ionetworkinterface-188.py` | derives the IONetworkingFamily-188 form of `IONetworkInterface.h` into `out/native-kexts/PianoWifiEthernet/inc-net-188` (ahead of the SDK in `-I`) |
| `tooling/k27/check-kext-vtable-slots.py` | host-side vtable slot count of the new classes (346 / 400) |
| `package/PianoWifi/tests/awdl_core_host.cpp`, `awdl_ring_host.cpp`, `apple80211_host.cpp` (`testAwdlParentHooks`) | host tests (ASan/UBSan) |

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

## The loopback RF stub

`PianoWifiAwdl::request` runs `sheng_awdl_handle_ioctl` under one lock with the stub's ops (`stubConfigure`, `stubSetChanseq`, `stubStatus`, ...). `AWDL_SYNC_ENABLED` (IOC 117, 12 B, enabled at +8) sets the flag, brings the link up, posts **EV 46** (sync state 2/0) and then **EV 195** (channel sequence). IOC 129 stores the 16-slot sequence and posts EV 195. IOC 120/119/151 (service TLVs) are stored and re-compressed; `tx_action` is a no-op. `IOC 415 POST_PRESENCE_DONE` feeds the node tracker whose events become `ifnet_notice_node_presence/absence` (AF_LINK `sockaddr_dl`); with no peers (M0) nothing is announced. No WMI, HTT, DP or vdev call, no P2P_DEVICE vdev, no ROC. The country is `XX` (all three social channels) until M1 wires the regulatory snapshot.

## Header sync (IONetworkingFamily-188)

27.3's `IONetworkInterface` uses reserved slots 5..10 for `configureOutputPullModel`, `configureInputPacketPolling`, `reportDataTransferRates`, `dequeueOutputPackets`, `dequeueOutputPacketsWithServiceClass`, `enqueueInputPacket` (vtable slots 319..324 of `IOEthernetInterface`; read from `kc273-mac17j.bin`: its exports are `_RESERVEDIONetworkInterface11..15` only). The SDK's public header leaves them reserved-unused, so a subclass's vtable named five-to-ten stubs the collection does not define. `sync-ionetworkinterface-188.py` rewrites exactly those six declarations into an out-of-tree copy; the SDK is untouched. After the build, the object must name only `_RESERVEDIONetworkInterface11..15` and its vtables must have 346 / 400 slots (`build-native-piano-wifi-ethernet.sh` checks both). `tooling/k27/kext/PianoWifiEthernet.json` carries the two `extra_vtables` for the KC link's slot-by-slot check (`ignore_slots` `[16]` on the controller as for `PianoWifiEthernet`; the interface's slot 16 is the same `OSMetaClassBase::Dispatch` and may need the same entry if the link reports it).

## Host gates (all in `tooling/k27/build-native-piano-wifi-ethernet.sh`)

`apple80211_host`, `awdl_core_host`, `awdl_ring_host` (ASan/UBSan, `-Wall -Wextra -Werror`); the kext with `-fapple-kext` (`build-native-kext.py`); `check-kext-stack.py` <= 4096 B for the new entries (largest 1744 B); vtable slots; the reserved-slot check; and `check-kext-imports.py` against the 27.3 collection (`K27_KERNEL=kc273-mac17j.bin`): the new imports (`_ifnet_set_eflags`, `_ifnet_eflags`, `_ifnet_notice_node_presence`, `_ifnet_notice_node_absence`, `IOUserClient::sendAsyncResult64`/`releaseAsyncReference64`, `IOBufferMemoryDescriptor`, `_clock_get_calendar_microtime`) all resolve; the four unresolved names (`_IOMalloc_internal`, `_KHEAP_*`, `___ubsan_handle_add_overflow_minimal`) are the same as before M0.

## M0 pass criteria on a tablet (REA section 4c), single RAM boot with `piano-wifi-awdl=1`

1. en0 associates, DHCP, traffic as before (and a control boot with the default `0`: no regression).
2. `ifconfig awdl0`: UP, RUNNING, `fe80::`, IEEE 802.11 media, eflags `0x003e0000` (`LOCALNET_PRIVATE|IPV6_ND6ALT|RESTRICTED_RECV|AWDL|NOACKPRI`).
3. `ioreg`: `awdl0` with `IO80211VirtualInterfaceRole = "AirLink"`, `IOClassNameOverride = "IO80211P2PInterface"`, a `PianoWifiAwdlUc` client of `wifip2pd`.
4. `wifip2pd` maps the pipe (selectors 2, 3, 5=1), sends IOC 117, 129, 120 without error (the kernel log line `awdl0 user client: selector ...` shows each first selector and every failure).
5. `sharingd` creates its `nw_interface` on `awdl0` (no `NetworkError Code=1` / loopback fallback).

Not verified on hardware yet (to read from that boot): the exact `ifnet_set_eflags` verdict (logged), whether InterfaceNamer keeps the preassigned `awdl0`, the payload shape of EV 46/195 beyond the core's (a state word / empty), the AF_LINK form of `ifnet_notice_node_presence`, and the KC link's vtable check for the interface.
