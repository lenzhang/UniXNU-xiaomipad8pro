# full-primary-1227: the built-in primary Wi-Fi interface and the choice of access point

Adapted from https://github.com/yzddmr6/onepluspad-2pro-macos, final revision `8ba1bacd308cd8c9f370867ffa0f331450a854c4`,
BSD-2-Clause-Patent, Copyright (c) 2026 yzddMr6 and contributors. All rights reserved. The directory is
`drivers/soc/wifi/PianoWifi` up to 2026-12-13 and `drivers/soc/wifi/Sm8750Wifi` after it; its driver is itself derived from this
package. The terms are those of [LICENSE](LICENSE).

| Revision, author | Upstream files | Here | Adapted |
| --- | --- | --- | --- |
| `c82527cdd67f2e1cb9d4c939ab56c09989a858e4`, yzddmr6 | `PianoWifi.cpp`, `PianoWifiEthernet.cpp`, `PianoWifi80211.h`, `WifiApple80211.h`, `WifiHw.h`, `README.md`, `../PianoWifiEthernet.json` | the same names, `tooling/k27/kext/PianoWifiEthernet.json` | the address comes from `PianoUnitMac.h`; the kernel still names the interface (`PianoIfSelfName.h`), because configd's database outranks a reserved unit; the attach call runs one at a time |
| `e06880fd84e294b12872cf320ed47048e30f5aab`, yzddmr6 | `PianoWifi80211.h` | `PianoWifi80211.h` | the reference is given back in `free`, not in `stop` |
| `96558ba75101cb5dd20b5ac7a0aa8fd6dc64e116`, yzddmr6 | `PianoWifi.cpp`, `WifiWmi.h` | `PianoWifi.cpp`, `WifiNameScan.h` (`BeaconSignal`) | on this package's device counters, which N45 already read |
| `6bf436540f9901a35be2cd3ffebd869e31b9601b`, snwct | `WifiWmi.h`, `tests/wmi_host.cpp` | the same names | one more case: a move to another band |
| `7c5844e1c862293cc52c0c6ac13a60496ae412a4`, snwct | `WifiAssoc.h`, `WifiApple80211.h`, `tests/assoc_host.cpp`, `tests/apple80211_host.cpp` | the same names, `WifiRegulatory.h`, `WifiHw.h` | the width goes into this package's `RegulatorySnapshot` |
| `8e42b0e6df9f14d24a7aebdf65077122af35608a`, FAYER-0610 | `WifiSta.h`, `WifiNameScan.h`, `WifiHw.h`, `Sm8750Wifi.cpp`, `tests/sta_host.cpp` | the same names, `PianoWifi.cpp` | with the SAE and enterprise lanes; the scan-round part was here already |
| `75c8154c82aeff43d3efc27f21cd2e33bbb4d777`, yzddmr6 | `WifiWlfw.h`, `WifiHw.h`, `tests/qmi_host.cpp` | the same names | the stock file is this tablet's |

`tests/primary_host.cpp` and `tests/primary_sources.py` are original. Their model of the network stack and of the interface namer
follows the behaviour of IONetworkingFamily-188, xnu-12377 and configd-1405.100.8; no Apple source is copied.
