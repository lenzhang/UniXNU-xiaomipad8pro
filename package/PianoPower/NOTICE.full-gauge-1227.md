<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# full-gauge-1227: gauge field ownership and the non-stale power source

From yzddmr6/onepluspad-2pro-macos `8ba1bacd308cd8c9f370867ffa0f331450a854c4`, BSD-2-Clause-Patent
(`LICENSES/BSD-2-Clause-Patent.txt`). Copyright (c) 2026 yzddMr6 and contributors; Copyright (c) 2026, UniXNU contributors
(`protocol/BatteryBattmgr.{h,c}`); Copyright (c) 2026 Leo Zhang (`PowerSource.cpp`).

| Upstream path (`drivers/soc/power/`) | Revision | Piano destination | Adaptation |
|---|---|---|---|
| `protocol/BatteryBattmgr.{h,c}` (external field mask, `battery_battmgr_external`), `protocol/Test/battmgr.c` (`test_external`) | `5b19a90718a46729270ebc2ec9b92824737d71ae` | `PianoMca.{h,c}` (`owned`, `piano_mca_own`, `piano_mca_owned_value`), `tests/gauge_owner_host.cpp` (`codecOwner`) | one mask on Piano's one field table instead of one per property page |
| `ErhaiGauge.h` (`gaugeStore`: a field that does not read is unknown), `ErhaiPower.cpp` (the sweep's caller), `tests/erhai_gauge.cpp` | `6a54c5e7bd811de79a84e3c77da35f79b83ba870` | `GaugeOwner.h`, `PianoPower.cpp` (`givePacks`, `publishBattery`), `tests/gauge_owner_host.cpp` | Piano's own two gauges and `Gauge.h` reader; two packs in parallel; a 10 s hold |
| `PowerSource.cpp` (`TelemetryValid`, `stale()`: the last level stays, marked) | `8ba1bacd308cd8c9f370867ffa0f331450a854c4` | `PianoBattery.cpp` | the charger's half goes on; unknown gauge values are taken out |
| `tests/power-source/IOKit/IOService.h` and its forwarding headers | `8ba1bacd308cd8c9f370867ffa0f331450a854c4` | `tests/power-source/` | the setters keep values; `updateStatus()` as xnu's `IOPMPowerSource.cpp` |

Not taken: battery authentication, SMEM item 418, the device tree gauge discovery, cell and charge tables, and any OnePlus board
value.
