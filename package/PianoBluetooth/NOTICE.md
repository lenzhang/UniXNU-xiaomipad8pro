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
and tests/stock_h4_host.cpp, implemented for Piano except the LE link
diagnostics below

* yzddmr6/onepluspad-2pro-macos, 8ba1bacd308cd8c9f370867ffa0f331450a854c4,
  drivers/soc/bluetooth/ErhaiBtHciShim.h and Sm8750Bluetooth.cpp
  (BSD-2-Clause-Patent). ErhaiBtHciShim.h credits Copyright (c) 2026
  breezeczz and yzddmr6. Origin: breezeczz/UniXNU-caihong
  53670d214535f8a69907c4aef3f140197b7024f6, package/PadBluetoothHciShim.inc.
  Piano uses its own tty, cold shutdown, scan credit tracking, codec evidence
  and host tests. Taken from the reference are protocol values and behavior: the return parameters of 0xfc79,
  0xfc5a and 0xfdd0 01 17, the commands answered as already done, the answers
  for erroneous data reporting, LE event mask bits 12 and 40, the limits of the
  scan parameters and the replay of an advertising set's address.

### LE event mask, link-ready events and their counters

Adapted from yzddmr6/onepluspad-2pro-macos (BSD-2-Clause-Patent, text identical
to this directory's `LICENSE`), Copyright (c) 2026 breezeczz and yzddmr6,
Origin: breezeczz/UniXNU-caihong 53670d214535f8a69907c4aef3f140197b7024f6
package/PadBluetoothHciShim.inc, as of 8ba1bacd308cd8c9f370867ffa0f331450a854c4.

- `drivers/soc/bluetooth/ErhaiBtHciShim.h` (05415ef9e720be11f3ce1334d21d571a9a6ec05e,
  6728e8517ee2aefb9539c86693694a2f4010d29f, 65cf834ee6a53cd6855150b0930e7ed05d0a133a,
  387deed02338a5425585a3dd02f35ab925545500) to `HciH4.h` (`leEventMask`) and
  `StockH4.h` (`leEvent`, `synthesize`, `Stats`). Piano keeps one bit per
  connection handle instead of a table of 32 links, keeps the controller's
  features over a reset and writes the events into its own event buffer.
- `drivers/soc/bluetooth/Sm8750Bluetooth.cpp` (same commits) to
  `PianoBluetooth.cpp`: the registry counters, under Piano's property names.
- `drivers/soc/bluetooth/tests/hci_shim.cpp` (same commits) to
  `tests/stock_h4_host.cpp` (`linkReady`, `eventMask`, `counters`): packets and
  expectations, in Piano's split and backpressure harness.

### LE multi-advertising (0xFD48..0xFD4E)

Adapted from sqlsec/Snapdragon-Hackintosh PR #120, commit
`bca6ed3e57199f2fadc501d8ddc7499b9270a628`, MIT License, Copyright (c) 2026
sqlsec and the Snapdragon Hackintosh contributors (text in
`LICENSES/Snapdragon-Hackintosh-MIT.txt`).

- `tools/stage1-kc/native-bt/X1EBtH4.{c,h}` to `StockH4.h`: the Broadcom
  multi-advertising opcodes (`0xFD48` create, `0xFD49` remove, `0xFD4A`
  parameters, `0xFD4B` advertising data, `0xFD4C` scan response data, `0xFD4D`
  enable, `0xFD4E` address), the eight-instance table and the rotation of the
  controller's single legacy advertiser (200 ms dwell, interval clamps,
  500 ms step timeout, 1 s retry). Re-expressed in Piano's own-command step
  machine; the create/address fallback, statistics and property line are
  Piano's.
- `tools/stage1-kc/native-bt/test_bt_h4_madv.c` to `tests/stock_h4_host.cpp`
  (`madv`): the controller model with one legacy advertiser adapted to Piano's
  `Port` harness.

### System sleep with the controller awake

`BtSleep.h` btHold and btResume and the `resume` path of `BtBringup.h` uartUp are
adapted from yzddmr6/onepluspad-2pro-macos, `88ff1231931420be9f250294fbb4124277960fe9`,
`drivers/soc/bluetooth/BtBringup.h` uartSuspend and uartResume
(BSD-2-Clause-Patent, text identical to this directory's `LICENSE`),
Copyright (c) 2026 yzddmr6 and contributors. `UPSTREAM` lists what differs.
