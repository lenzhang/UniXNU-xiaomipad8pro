- Last completed charge in `package/PianoPower/ChargeHistory.h`,
  `package/PianoPower/PianoPower.cpp` (composition patch `package/PianoPower/full-history-1227.patch`)
  and `package/PianoPower/tests/{full_history_host.cpp,full_history_replay.py}` adapts
  `yzddmr6/onepluspad-2pro-macos` at `8ba1bacd308cd8c9f370867ffa0f331450a854c4`,
  `drivers/soc/power/ChargeFacts.h`, `drivers/soc/power/ChargeSupply.h`,
  `drivers/soc/power/ChargeModel.h`, `drivers/soc/power/ErhaiPower.cpp`
  and `drivers/soc/power/tests/charge.cpp` (BSD-2-Clause-Patent,
  Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.).
  The source-list rules come from `631852a84be95ea6c56735ab7eef3d8b253e1ea4`,
  and the path order, reasons and APDO decoding from `1bf65a13c1d49c070ebbafea030b0f18e9a38321`.
  History and reconnect tests derive from `27e021950d2e066743880f23cdff806384104973`,
  atomic PPS acknowledgement from `3245083349f2e2b47325f4296ed5400b614dc1ff`,
  and physical attachment handling from `d7942b3dab43def2982e37d3d2540e7adc58f991`.
  The telemetry and capability prerequisites in `drivers/soc/power/ErhaiPower.cpp`,
  `drivers/soc/power/PowerSource.cpp`, `drivers/soc/power/PowerSourceMap.h`,
  `drivers/soc/power/PowerValues.h` and `drivers/soc/power/tests/reserve.cpp`
  (`1b47b35b78d94c1631eb02b5663097209abb6301`,
  `b000ba78bae8b5237c602ec6c85a51dd477d94fb`) inform the distinction between
  measured input, net pack power and advertised ratings. Piano uses UCSI and MCA
  source objects, one packed MCA reply, SC8541 readings, the PMIC and committed
  connector edges, continuous time and the existing PianoLastCharge property.
  See `package/PianoPower/LICENSE.full-history-1227` for the upstream terms.
