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
