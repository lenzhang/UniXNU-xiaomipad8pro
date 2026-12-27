### Piano preboot touch input

Origin is yzddmr6/onepluspad-2pro-macos at
`8ba1bacd308cd8c9f370867ffa0f331450a854c4` for every upstream file below.
Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
BSD-2-Clause-Patent, reproduced in `firmware/bootmenu/touch/LICENSE`.

* `drivers/common/touch/TouchSpiTiming.h` and `TouchSpiTlmm.h` in that directory
  and `drivers/common/touch/tests/spi-timing.cpp` supply the mode 0 transport,
  counter pacing and tests in `firmware/bootmenu/touch/` and
  `firmware/bootmenu/test/picker_spi_timing.cpp`.
* `firmware/boot-manager/ErhaiTouch.c`, `drivers/board/erhai/touch/Nt36536Protocol.h`
  and `firmware/boot-manager/tests/test_touch.c` supply the pin lifecycle,
  separate SPI write/read phases, EFI absolute pointer and controller test design
  in `firmware/bootmenu/touch/` and `firmware/bootmenu/test/picker_touch.cpp`.
  Piano uses GPIO40–43, GPIO100, rising GPIO162, cooperative NT36532E SRAM
  download and PianoTouch THP frame processing with release selection.
* `tools/boot-stage-darwin.py` supplies the checked private image staging
  pattern for `firmware/bootmenu/touch/stage.py`. The Piano images are external
  inputs and are not covered by this licence or included here.

PianoTouch protocol, orientation and contact tracking retain the provenance
in `package/PianoTouch/UPSTREAM`, `NOTICE` and `LICENSE` in that directory.

The confirmation thirds, key mapping and inactivity limit follow
`firmware/boot-manager/PickerLogic.h` and
`firmware/boot-manager/unixnu-boot-manager.patch` in the same donor at
`8ba1bacd308cd8c9f370867ffa0f331450a854c4` (BSD-2-Clause-Patent).
Piano destinations are `firmware/bootmenu/touch/confirm.h`,
`firmware/bootmenu/uefi_picker_glue.c` and
`firmware/patches/unixnu/0014-UniXNULib-piano-panel-touch.patch`.
They use release selection and the existing ConIn and Pogo polling loop.
