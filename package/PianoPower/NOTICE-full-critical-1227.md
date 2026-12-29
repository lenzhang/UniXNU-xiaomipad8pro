<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
| `package/PianoPower/BatteryReserve.h`, `package/PianoPower/PianoBattery.cpp`, `package/PianoPower/BatteryEmergency.h` and `package/PianoPower/tests/sleep/reserve/` | BSD-2-Clause-Patent, Copyright (c) 2026 yzddmr6 and contributors, Copyright (c) 2026 Leo Zhang | `yzddmr6/onepluspad-2pro-macos` at `8ba1bacd308cd8c9f370867ffa0f331450a854c4`, `drivers/soc/power/ErhaiPower.cpp`, `drivers/soc/power/PowerSource.cpp`, `drivers/soc/power/PowerSourceMap.h`, `drivers/soc/power/PowerValues.h`, `drivers/soc/power/tests/reserve.cpp`, `drivers/soc/power/tests/power-source/power_source.cpp` and `drivers/soc/power/tests/power-source/IOKit/IOService.h`. Revisions `983d5091d2fce84f7e2b4e17ad13f7612e5ffda6`, `4bf785e47d7a6cb864586989e7c6835b614229fc`, `bc56bc2857e9764f5d738b53dcf98a69c391e741`, `8e61262d6edceceb79617b34c62b374e0511d54a`, `8e6a69cfe3eafa2b886deb2fc21282c79df5cd08`, `e8425f351821e27c5734483256298096780b9637`. Reserve, power source announcements, emergency notification and tests adapted to Piano’s parallel gauges, debounced supply, scheduled wake and orderly shutdown. PowerSource.cpp credits UniXNU-xiaomipad8pro Sm8750Battery.cpp, commit 3365412e. See `package/PianoPower/NOTICE-full-critical-1227.md`. |

## Upstream record

The host runner generates stub include paths inside its temporary directory. There are no separate per-file licence sidecars on the imported C++ files or headers.
The source licence and disclaimer are in `LICENSES/BSD-2-Clause-Patent.txt`.
The original PowerSource.cpp attribution follows.

    // Adapted from UniXNU-xiaomipad8pro Sm8750Battery.cpp, commit 3365412e.
    // Copyright (c) 2026 Leo Zhang. The OPLUS fields report the complete pack.

PowerValues.h and PowerSourceMap.h supply the reserve state and the mapping of current, online, charge and time into BatteryReserve.h.
ErhaiPower.cpp and PowerSource.cpp supply the decision before publication, the reserve properties, the announcement cadence and the root notification in PianoBattery.cpp and BatteryEmergency.h.
The telemetry and health prerequisites use Piano’s existing logical pack and gauge fields. Only reserve-related changes from mixed revisions apply.
The host tests adapt tests/reserve.cpp and tests/power-source/power_source.cpp and its IOKit/IOService.h fixture to the two Piano gauges, caller, AC mirror and root domain.
