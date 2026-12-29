### N52 · Touch wake and controller recovery

Adapted from yzddmr6/onepluspad-2pro-macos at `8ba1bacd308cd8c9f370867ffa0f331450a854c4`.
Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
BSD-2-Clause-Patent, reproduced in `package/PianoTouch/LICENSE.onepluspad-N52`.
The existing `package/PianoTouch/LICENSE`, NOTICE and UPSTREAM also apply.
Paths below are relative to the donor root and destinations are under `package/PianoTouch/` unless qualified.

* `drivers/common/touch/TouchSpiTiming.h`, `drivers/common/touch/TouchSpiTlmm.h`, `drivers/common/touch/TouchSpi.h`,
  `drivers/common/touch/tests/spi-timing.cpp` and the transfer sequence in
  `drivers/board/erhai/touch/Nt36536Protocol.h` and `drivers/board/erhai/touch/Nt36536.cpp`
  become TouchSpiTiming.h, TouchSpiTlmm.h, tests/n52_spi_timing.cpp and the PianoTouch.cpp bus path.
  Separate offset/dummy TX from payload RX on Piano SE2, with queued GPIO writes and MISO-paced reads on GPIO40–43.
  Revisions `305c16b362dc3e0a4c4d8c2dc470de39650054b7`,
  `4e38a3d1a825e202001b01dd5d2d2fb48882cd7e`,
  `41e71b2fc68bf8139aacbae5b092a8859d279e5a`,
  `6e349ce1d25dc27604eb2e43131aec78fae0f49e`,
  `71ffd357b955826235af99b3efd872da6089ab27` and
  `405010e6382f5e698d8f049a437a74af6921644f`.
  GeniSpi.c, GeniSpi.h and tests/n52_transfer.c apply this scheduling to Piano's existing GENI FIFO and SE DMA engine.
* `drivers/common/include/Sm8750DisplayFollow.h`, `drivers/common/include/tests/display_follow_fixture.h`,
  `drivers/common/touch/TouchDisplaySync.h`, `drivers/common/touch/tests/display-sync.cpp`,
  `drivers/common/touch/TouchScreen.cpp`, `drivers/common/touch/TouchScreen.h` and
  `drivers/board/erhai/touch/Nt36536.cpp` become the publication and stop additions in
  `package/include/PianoDisplayFollow.h` (existing GPL-2.0-or-later header), TouchDisplaySync.h,
  PianoTouch.cpp, tests/n52_display_fixture.h and tests/n52_display.cpp.
  Retain Piano power keys, D6 distinction, HID identity and first-publish binding.
  Reserve and reuse the report buffer under the screen lock, covered by
  `package/include/tests/hid_delivery_host.cpp` at the Piano delivery point.
  Revisions `abbf51fcaf3ffa3361fc7c7a5537657e974f3f04`,
  `4220337596d18cdbdbff9b15fbd3aa30c0d637eb`,
  `5dbf2bae8e27441912a5d2ce00cc9386fad90b79`,
  `41e71b2fc68bf8139aacbae5b092a8859d279e5a`,
  `8f97cc8b3b9c6da303fae35f3aa6edf01cfe1bfb` and
  `5d7229a54befafdd4f37c872b8ac83462125d6b6` (closed keyboard cover hall-sensor follow in
  `PianoDisplayFollow.h`, `TouchDisplay.inc`, `TouchWorker.inc`, `TouchRelease.inc` and `PianoTouch.cpp`).
  HID integration derived from ErhaiTouch, copyright 2026 Leo Zhang and macOS-DroidVM contributors.
  Origin: lenzhang/UniXNU-xiaomipad8pro@ba3f4c833e93e47a319d8a6668f6b2baf06d4311 (package/PianoTouch/PianoTouch.cpp).
* `drivers/common/touch/TouchWake.h`, `drivers/board/erhai/touch/Nt36536.cpp`,
  `drivers/board/erhai/touch/Nt36536Protocol.h`,
  `drivers/board/erhai/touch/tests/irq.cpp`, `drivers/board/erhai/touch/tests/wake.cpp`
  and watchdog cases from `drivers/board/erhai/touch/tests/protocol.c` become
  TouchWake.h, TouchPace.h, TouchPower.h, TouchWorker.inc, TouchDisplay.inc, TouchRelease.inc,
  the PianoTouch.cpp caller and tests/n52_wake.cpp and tests/n52_replay.cpp.
  Adapted for latched rising GPIO162, Piano panel parking, SE2, retained BOE/CSOT images,
  THP transport and contact cancellation. No Erhai firmware, pin table or calibration.
  Revisions `18e2942934df76442f6fd22ffbd19acdff52daba`,
  `98005ca1dc94e381dcb0234ad8859465f4ebed3b`,
  `aefa69b9af05ea166fed659c9256b16c5ca5ad5c`,
  `5dbf2bae8e27441912a5d2ce00cc9386fad90b79`,
  `6985477dfc03d0dac5a3156eaa3ed6c343ea5886`,
  `41e71b2fc68bf8139aacbae5b092a8859d279e5a`,
  `6e349ce1d25dc27604eb2e43131aec78fae0f49e` and
  `9ba6be7d159a7f8611ff5d8bcb624494ca789f85`.
