<!-- SPDX-License-Identifier: GPL-2.0-or-later -->
# Attribution: DP DSC, 5K two-pixel clock and minimum link rate

For the table in the repository's `NOTICE.md`. The files' own headers and the packages' `UPSTREAM` records say the same in detail.

| Files | Licence of the origin | Origin and adaptation |
|---|---|---|
| `package/PianoDpu/DpuDpDsc.h`, `package/PianoDpu/DpuExternal.h`, `package/PianoDpu/tests/dpu_external_host.cpp`; `package/include/PianoDpuOutput.h` | BSD-2-Clause-Patent, Copyright (c) 2026, Leo Zhang. All rights reserved. See `LICENSE.dp-dsc-5k-minrate-1228`. | yzddmr6/onepluspad-2pro-macos `eb17a7c0`, `94d3ce3d` (external DSC encoders 4/5 of dce_2, compressed interface timing), `8c5a3517` (INTF0 counts pairs of pixels, wide bus, default policy). `drivers/soc/display/Sm8750Dpu/{DpuDsc.h,DpuOutput.h}`, `drivers/common/include/Sm8750DpuOutput.h`, `drivers/soc/display/Sm8750Dpu/tests/external_host.cpp`. See `UPSTREAM.dp-dsc-5k-minrate-1228`. |
