# Source attribution

`QbtTty.c` and `qbt_transport.h` are copied from UniXNU's QcaBluetooth,
commit `effe4ec5c57cd400a5f818b21c9903fef237edbc`, files
`src/qbt_tty.c` and `include/qbt_transport.h`:
<https://github.com/UniXNU/QcaBluetooth>.
They retain their BSD-2-Clause-Patent SPDX notices. Their original copyright,
conditions and disclaimer are reproduced in
`LICENSES/QcaBluetooth-BSD-2-Clause-Patent.txt`. Piano's changes adapt
power coordination and observability to its existing controller driver.

The address publication and domain-separated stable local address follow
UniXNU-sheng, commit `0eea3a200aa426ab282b61a956c8013deb74b68a`,
`package/BluetoothProbe.cpp` (<https://github.com/UniXNU/UniXNU-sheng>). The controller,
firmware reader and hardware programming remain Piano's existing code.

Shared firmware parser refresh: UniXNU-piano commit 8f4ce8914c0b,
package/PianoPower/FatVolume.{c,h} (BSD-2-Clause-Patent), with synchronized
integrity-checked copies in PianoWifi, PianoAudio, PianoSensors and PianoVideo.
The bounded-prefix extension is new code by Leo Zhang.

Controller failure detection from yzddmr6/onepluspad-2pro-macos,
`6ee14162c52529c7a809acfc7e4b7bab78a07875`, BSD-2-Clause-Patent.
Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro commit 3365412ecd7bfe63fd7a7c83e309a25c8bec6119
Copyright (c) 2026, Leo Zhang. All rights reserved. The original
`drivers/soc/bluetooth/LICENSE` is identical to this directory's `LICENSE`.

- `drivers/soc/bluetooth/HciH4.h` to `HciH4.h` preserves the controllerFailed
  predicate and adapts decoder loss to ignore local scratch overflow. Piano
  checks the raw stream and retains unfinished events before filtering.
- `drivers/soc/bluetooth/tests/bt_host.cpp` to `tests/bt_host.cpp` preserves
  predicate checks and vectors, adapts the oversized ACL expectation and
  adds fragmented, backpressured and dump-tail cases.
- `drivers/soc/bluetooth/Sm8750Bluetooth.cpp` informs the pump design only.
  `PianoBluetooth.cpp` and `BtBringup.h` use Piano's worker, interrupt,
  cold power-off and tty session. Both sends return before teardown.
  No retained-power behavior or board data is imported.
