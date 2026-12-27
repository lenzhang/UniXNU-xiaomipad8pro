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

### Stock jobs and H4

Protocol reference for PianoBluetooth/StockH4.h, HciH4.h, PianoBluetooth.cpp
and tests/stock_h4_host.cpp, independently implemented for Piano

* yzddmr6/onepluspad-2pro-macos, 8ba1bacd308cd8c9f370867ffa0f331450a854c4,
  drivers/soc/bluetooth/ErhaiBtHciShim.h and Sm8750Bluetooth.cpp
  (BSD-2-Clause-Patent). ErhaiBtHciShim.h credits Copyright (c) 2026
  breezeczz and yzddmr6. Origin: breezeczz/UniXNU-caihong
  53670d214535f8a69907c4aef3f140197b7024f6, package/PadBluetoothHciShim.inc.
  Piano uses its own tty, cold shutdown, scan credit tracking, codec evidence
  and host tests. No donor source or test body is included. Taken from the
  reference are protocol values and behavior: the return parameters of 0xfc79,
  0xfc5a and 0xfdd0 01 17, the commands answered as already done, the answers
  for erroneous data reporting, LE event mask bits 12 and 40, the limits of the
  scan parameters and the replay of an advertising set's address.
