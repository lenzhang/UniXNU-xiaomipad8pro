# Bluetooth diagnostics attribution

Repository: https://github.com/yzddmr6/onepluspad-2pro-macos
Licence: BSD-2-Clause-Patent. The repository's `drivers/soc/bluetooth/LICENSE`
is reproduced in `LICENSES/BSD-2-Clause-Patent.txt`.

## Probe

`userland/bt-probe/erhai-bt-probe.m` and `userland/bt-probe/build.py`, as of
8ba1bacd308cd8c9f370867ffa0f331450a854c4, Copyright (c) 2026 Leo Zhang and
yzddmr6. Origin of the discovery skeleton:
https://github.com/lenzhang/UniXNU-xiaomipad8pro
2438556c77c90c22c7b76e57eb8b40c44b35f1af,
`tooling/native/sm8750-bluetooth/probe.m`.

Commits: 05415ef9e720be11f3ce1334d21d571a9a6ec05e (`--le-connect`) and
950f608d26ec868e84143d4bd3e8a0fb987be38e (`--power`, `--unpair`); the
remaining commands are as they stand at 8ba1bacd.

To `probe.m`: `--power`, `--connect`, `--le-connect`, `--tone`, the link
closed before `--unpair` removes a bond, and the connection and audio profile
request after `--pair`. Piano keeps its line format, its `--pair ADDR SECONDS`
window and its rule that no whole address, name or identifier is printed.
To `build.sh` and `piano-bt-probe.entitlements`: the build and entitlements.

## Kernel

`drivers/soc/bluetooth/ErhaiBtHciShim.h`, `Sm8750Bluetooth.cpp` and
`tests/hci_shim.cpp`, commits 05415ef9e720be11f3ce1334d21d571a9a6ec05e,
6728e8517ee2aefb9539c86693694a2f4010d29f,
65cf834ee6a53cd6855150b0930e7ed05d0a133a and
387deed02338a5425585a3dd02f35ab925545500, Copyright (c) 2026 breezeczz and
yzddmr6, Origin: breezeczz/UniXNU-caihong
53670d214535f8a69907c4aef3f140197b7024f6 `package/PadBluetoothHciShim.inc`.
To `package/PianoBluetooth/{HciH4.h,StockH4.h,PianoBluetooth.cpp}` and
`tests/stock_h4_host.cpp`: the LE event mask, the link-ready events and their
counters.
