# AWDL on PianoWifi: `awdl0` for AirDrop

`awdl0` is Apple's own AWDL interface class on PianoWifi's radio, the structure of onepluspad-2pro-macos `8ba1bacd`
(`Sm8750AirLink`, `WifiAwdlBridge.h`). It replaces the interface of our own that took visits on a P2P device with single-channel
scans and read peers from the monitor destination ring; that one was never shown to work on a tablet.

Evidence here is source and host tests. Radio behaviour, transfers and sleep are the tablet's to show (last section).

## Parts

| File | Role |
| --- | --- |
| `package/PianoWifi/PianoAwdl/` | the kext: `PianoAwdlController` (`IO80211Controller`), `PianoAwdlInterface` (`IO80211AWDLProtocol`, the BSD interface `awdl0`), `PianoAwdlInfra` (a shadow `IO80211InfraProtocol` with en0's association and channel, no BSD interface), `PianoAwdlQueues` (Skywalk packet pools and queues), `PianoAwdlState.h` (requests, channel tables, peers, frames; no kernel header) |
| `package/PianoWifi/PianoAwdl/awdl-abi.py`, `abi/` | the gate: the Apple collection by SHA-256, the classes' vtable slots, pointer diversities and instance sizes |
| `package/PianoWifi/PianoAwdl/PianoAwdlRadio.h` | the only interface between the two kexts, plain C functions of PianoWifi |
| `package/PianoWifi/PianoWifiAwdlGlue.h` | PianoWifi's side: a mailbox any thread may write and the one thread that owns the radio reads |
| `package/PianoWifi/WifiAwdlBridge.h`, `WifiAwdlFrame.h` | the radio's state machine and the 802.11 framing |
| `package/PianoWifi/WifiDp.h` | the receive path while AWDL has a peer (`dpAwdlRx`, `dpPollEx`, `dpAllowEn0Frame`) |

## From AirDrop to the air

1. PianoWifi at level 8 registers `piano-awdl` and its MAC address; PianoAwdl matches it and registers its controller. Nothing is
   allocated on the radio.
2. `sharingd` asks `wifip2pd`, which sends en0 `VIRTUAL_IF_CREATE` (IOC 94, 32 bytes: version 0 or 1, address, role 6).
   macOS ends `wifip2pd` when it is idle. One that was started again takes the `awdl0` it finds only when its parent
   (`VIRTUAL_IF_PARENT`) is en0, so the shadow interface takes the name of the interface the request came in on
   (`PianoAwdlInfra::adoptBSDName`, W-654); with an empty name every request ended after 30 s and AirDrop stayed away.
   `PianoWifi80211` hands it to PianoAwdl's handler; `awdl0` appears. `CARD_CAPABILITIES` bit 32 is set while the handler is
   registered. NAN stays off.
3. Enabling `awdl0` wakes the radio thread. The bridge creates virtual device 1, a second *station* device, starts it on AWDL's
   channel and keeps en0's as it is: the firmware shares the radio between the two. No scan, no off-channel visit.
   When macOS moves AWDL to another channel (usually 6 first, then the access point's or 149), the peer and the device are taken
   down and made anew there. The peer's association belongs to one band (mode, rates, width). Up to v1.3.7 the device was restarted
   on the new channel under its old association; on the reference tablet with the same chip the firmware then asserted about 2 s
   after the start (`cmnos_assert_patched.c:604`), and en0 was gone for 7 to 8 s while the radio restarted.
4. The PSF and MIF templates `wifip2pd` gives go out by WMI management transmit with a fresh TSF. Received Action frames go up.
5. Only when a peer is heard does the receive DMA also pass on monitor-direct and monitor-other *data* (on both radios, retried until
   the firmware took it). It is taken back when `awdl0` goes down or the tablet sleeps.
6. Data to a peer goes out by WMI data transmit, six at a time, and is retried up to three times at 35 ms for a transient status.

## en0 while AWDL receives

The opened selection lets frames of other stations into the receive rings. en0 then gets a frame only if it came from our access
point (from DS, not to DS, address 2 is the BSSID), is addressed to us or a group, and is encrypted on a protected network unless it is
EAPOL. All subframes of an A-MSDU are judged by the MPDU's own header, which only its first buffer carries. The non-monitor
destination ring belongs to the data path during that time; its links and buffers go back once each, and a full return ring holds the
entry rather than losing it. en0's block-ack sessions, reorder queues and power save are untouched but that power save pauses
while AWDL runs.

With AWDL off, `dpPoll` is compiled without any of this.

Bluetooth's scan on 2.4 GHz is narrowed while AWDL is on channel 6 (`piano_wcn_wifi_ch6_coex`, [wifi-bt-coex.md](wifi-bt-coex.md)).

## When nobody is near

macOS keeps `awdl0` up while AirDrop, Handoff or Sidecar listens. Until 2027-01-02 the radio thread then ran every 2 ms, 500 times a
second, heard or not. Now it takes 2 ms steps only while it has something to do that no interrupt announces (`needsFastWake`): the
device going up or down, a frame or a command waiting, a full queue, a configuration or block-ack change, or a peer heard, whose data
comes over a ring without an interrupt. Otherwise it sleeps until the next retry, slot timeout or sync frame (`nextWakeMs`, one of
`turnSleep`'s dues), or until the copy engine's interrupt or a call from the family wakes it. In the host model ten seconds with nobody near
take 304 turns for 304 sync frames, none late, instead of 5000. From onepluspad-2pro-macos `750cc699`. Once a peer was heard the
2 ms steps stay until AWDL stops, as there.

## Ending

Disable, the radio off, the end of level 7 and sleep take the device down in order: selection back, peers, stop, delete, each step
bounded. A step the firmware does not answer is latched, and its DMA is not used again before the radio restarts. Within a stop all of it stays inside
`stopRadio`'s 2500 ms.

Action frames are still on their way when Apple's family switches AWDL off (`AWDL_SYNC_ENABLED` 0, which also stops the radio).
`takeActionRx` drops and counts them (`late=` in the property `PianoAwdlDatapath`) on the work loop, before they reach the family or name a peer.

The family's AWDL manager turns down an Action frame when AWDL is off, when its queue is full or when the frame is malformed, and hands it to
`sendToBpfTap`. That copies it into the one packet `allocBpfResources` took from the interface's `getTxPacketPool`, and never
prepares this packet. An `IOSkywalkPacketBufferPool` packet has no buffer before `prepareWithQueue`, so the first such frame was a kernel
data abort in `IOSkywalkPacket::getDataVirtualAddress` while the interface gave the family a pool (until v1.3.7, W-579). `PianoAwdlInterface`
therefore keeps Apple's `getTxPacketPool` and `getRxPacketPool`, which answer null, and the tap returns; `awdl-abi.py` refuses an override.
The data queues are not part of this: a disabled one takes no packets, and `PianoAwdlQueues` gives back what it holds.

## The Apple Account

Two devices of one Apple Account recognize each other by the account's certificate over `awdl0`. macOS 27's pairing codes
(`PINPairingAirDrop`) replace that way with Apple's device registration, which this tablet cannot have, so
`tooling/userland/airdrop` turns the codes off once unless the user set them. Who may see the tablet and what it accepts stay with the
AirDrop setting and `sharingd`'s question. bluetoothd's scan enhancements stay on; without them inquiry and pairing fail.

## `IO80211Controller`

Apple's IO80211Family is in the collection now, so `PianoWifi80211` no longer carries a class of ours by that name; the donor
removed its own for the same reason. `airportd`'s launch match is satisfied by PianoAwdl's controller. CoreWiFi reads en0's
`IOClassNameOverride`, as before. SystemConfiguration's test (`IOObjectConformsTo` on en0's controller) no longer holds: see the
tablet check below.

## Not a second "Wi-Fi" port

configd lists every `IONetworkInterface` node, and calls it Wi-Fi when its parent is an `IO80211Controller`. `IOSkywalkFamily` puts
such a node (`IOSkywalkLegacyEthernetInterface`, for software older than Skywalk) below an Ethernet interface of Skywalk that has no
`IOInterfaceUnit` yet, so ours got one. `awdl0` and `llw0` of a Mac (27.2.1, Apple silicon) have none and are not listed.

`PianoAwdlInterface` has `HiddenInterface` = true from before it is attached. SystemConfiguration looks for the key from the node up
through its parents (`createInterface`, `SCNetworkInterface.c`, configd-1405.120.5), leaves the interface out of
`SCNetworkInterfaceCopyAll`, and configd makes no network service for it. The Mac's own `anpi0` has the same key. In 27.3's shared
cache only SystemConfiguration contains it; `sharingd`, `wifip2pd`, `airportd` and `rapportd` (27.2.1) do not, so AirDrop cannot
choose by it. `HiddenConfiguration` is a different key and wrong here: on a built-in interface configd then runs a DHCP service of
its own. There is no `llw0` here.

A tablet that ran an earlier version can keep a saved service for `awdl0` in `preferences.plist`. configd does not remove it; it
does what it did before, and Settings may go on showing it. `networksetup -removenetworkservice <name>` removes it for good, as no
new one is made. The entry in `NetworkInterfaces.plist` only holds the name and is harmless.

## Building

`tooling/k27/build-native-piano-awdl.sh` runs the gate's self-test, `awdl_state_host`, `awdl_teardown_host` (every order of frames, packets and the steps of a
teardown against a model of Apple's families), checks the collection against the pinned manifest and refuses another one, builds, and checks vtables and imports of the objects. `build-native-piano-wifi.sh` runs `awdl_bridge_host`,
`awdl_radio_host` and `awdl_transfer_host` (files both ways with two devices beside a station transfer, across a sleep). A new macOS collection needs its own manifest (`package/PianoWifi/PianoAwdl/abi/README.md`).

## For the tablet

| Check | Pass | Stop |
| --- | --- | --- |
| Boot, AirDrop off | en0 joins; `networksetup -listallhardwareports` still says Wi-Fi for en0; no AWDL line in the log | en0 is listed as Ethernet, or does not join |
| AirDrop on | `awdl0` up; log: vdev 1 started; en0 stays joined | firmware assert, en0 leaves |
| `networksetup -listallhardwareports \| grep -A1 'Port: Wi-Fi$'`, `awdl0` up | one port, `Device: en0` (or `en1`); before this change `Device: awdl0` came first | `awdl0` is listed, or en0 is not |
| en0 on 5 GHz, AirDrop receiving on, then open Music | the log's `AWDL` line goes from `freq=2437` to a 5 GHz channel with no `crash:` line; `piano-wifi-restarts` and the `radio` count of `machdep.piano_wifi_ends` stay as they were | Wi-Fi gone for about 8 s: the first `crash:` line of the boot names the assert |
| Another account's device, both ways | listed, asks, the file's SHA-256 is the same | en0 ends, or the hash differs |
| The same account's device, both ways | listed as one's own | not listed: read `defaults read /Library/Preferences/com.apple.Sharing PINPairingAirDrop` |
| en0 transfer during an AirDrop | goes on; exception links returned equals consumed | the counters part |
| AWDL off and on 50 times beside a device with AirDrop open | no panic; in `PianoAwdlDatapath` `late=` has grown, and `inj=` grows again after each on | a panic, or `inj=` stays after an on |
| Sleep during a transfer, then wake | sleep within its usual time; en0 rejoins; AirDrop works again | `awdl` teardown timeout, or a watchdog |
