### N34 · Standard charge telemetry, bank and limit

yzddmr6/onepluspad-2pro-macos, final sources at
`8ba1bacd308cd8c9f370867ffa0f331450a854c4` under `drivers/soc/power/`.
BSD-2-Clause-Patent, Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
PowerSource.cpp also credits Leo Zhang (2026), adapted from UniXNU-xiaomipad8pro
Sm8750Battery.cpp at 3365412e. BatteryBattmgr.c credits UniXNU contributors (2026)
and UniXNU-sheng package/ShengBattmgr.c at 08cde20e. See
`package/PianoPower/LICENSE.full-stats-1227` for the full upstream terms.

* `SmcChargeLimit.h`, `ChargeModel.h` (limit bounds), `AppleSMCBridge.{cpp,h}`
  and the charge-state parts of `ErhaiPower.cpp` feed `package/PianoPower/SmcChargeLimit.h`,
  `package/PianoPolicy/{Smc.h,AppleSmc.cpp}` and `package/PianoPower/PianoPower.cpp`.
  CHLS shares Piano's AppleSMC client and applied charge transaction. The PianoPolicy
  integration remains GPL-2.0-or-later with BSD-2-Clause-Patent portions.
* `PowerValues.h`, `PowerSourceMap.h`, `PowerSource.{h,cpp}`, the sample and
  notification paths in `ErhaiPower.cpp` and `protocol/BatteryBattmgr.{c,h}`
  map to `package/PianoPower/{BatteryTelemetry.h,BatteryMap.h,BatteryHealthData.h,ChargerData.h,PianoBattery.h,PianoBattery.cpp,PianoPower.cpp,PianoMca.c}`.
  Piano supplies the parallel bq27z561 readings, MCA, pump and UCSI snapshots.
* `tests/smc.cpp`, `tests/telemetry.cpp`, `tests/power-source/power_source.cpp`,
  the IOKit, kern, libkern and pexpert headers under `tests/power-source/`
  and notification cases from `protocol/Test/battmgr.c` map to
  `package/PianoPower/tests/full-stats/`, with Piano host service and caller fixtures.

Feature history for these final blobs, in order

- `1b47b35b78d94c1631eb02b5663097209abb6301` power: publish the charging protocol and measured power telemetry
- `da10b2d9873394e1acb0983b6d5a05763fdd6c21` power: publish ADSP PbmTimeToEmpty and PbmTimeToFull directly
- `b000ba78bae8b5237c602ec6c85a51dd477d94fb` power: fix AppleRawAdapterDetails array and report adapter capabilities
- `bc56bc2857e9764f5d738b53dcf98a69c391e741` power: publish AppleSmartBatteryPack and BatteryData health fields
- `e25e82276d8d9c68cd70ca7e096686d4eb88baef` power: name the battery pack with a constant serial, not the chip ID
- `a231f8ba97e2bbd704836861566e3a14cf46fe7e` power: publish the battery bank under the pack
- `7f7a2c92dd990a89c26da10727a86767869d284c` power: add AppleSMC CHLS charge-limit endpoint
- `8e61262d6edceceb79617b34c62b374e0511d54a` power: report charge-limit hold in battery state
- `08e82e6add1f168e890b804a059f159801807104` power: document CHLS flag evidence
- `721bf5596bfd1a11ff98d55ec6244d4c886cf708` power: correct the AppleSMC endpoint notes and report the charge limit
- `7c40bbe96f74dff9dc4e0356670258a181b3ed81` power: accept type-0 AppleSMCClient and 0xa8 enumeration calls
- `27e021950d2e066743880f23cdff806384104973` power: retain the last completed charge across USB reconnects
- `8e6a69cfe3eafa2b886deb2fc21282c79df5cd08` power: read and announce the battery at a bounded rate
- `e8425f351821e27c5734483256298096780b9637` tests: cover remaining power-source announce rate edges (#618)
