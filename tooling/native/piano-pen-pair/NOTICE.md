# Source attribution

`piano-pen-pair.m` and the headers: UniXNU-piano code, BSD-2-Clause-Patent (`../../../package/PianoTouch/LICENSE`).

The calls to CoreBluetooth's pairing agent (`sharedPairingAgent`, `pairPeer:`, `respondToPairingRequest:type:accept:data:`, its delegate's
selectors, `retrieveAddressForPeripheral:`) and their order follow `src/sheng-pen-dock.m` of
[AloneAtWar/ShengPenDock](https://github.com/AloneAtWar/ShengPenDock), BSD-2-Clause-Patent, Copyright (c) 2026 AloneAtWar / ShengPenDock
contributors (here in `PenRun.h`). Changed: the user is asked first, only the pen with the charger's own address is connected to and
answered for, and there is no daemon.

Facts only, no code: UniXNU-sheng pull request 163 (its pen application is GPL-2.0-only) measured on the sister tablet that the address
the charger reads is the pen's public Bluetooth address, that `retrieveAddressForPeripheral:` returns six octets on macOS 27.3, and that
this agent paired an M80p there. The two `com.apple.bluetooth` keys of `image.entitlements` are the ones that build was signed with.
