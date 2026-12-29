<!-- SPDX-License-Identifier: GPL-2.0-or-later -->
# Attribution: DP DSC, 5K two-pixel clock and minimum link rate

For the table in the repository's `NOTICE.md`. The files' own headers and `UPSTREAM.dp-dsc-5k-minrate-1228` say the same in detail.

| Files | Licence of the origin | Origin and adaptation |
|---|---|---|
| `package/PianoDp/{DpEdid.h,DpLinkTrain.h,DpExternalModes.h,DpHotplug.h}`, `tests/{dp_d0_host.cpp,dp_edid_aux_stress_host.cpp,dp_d6_handoff_host.cpp,dp_aux_combo_phy_host.cpp}`; `package/PianoDpu/{DpuDpDsc.h,DpuExternal.h}`, `tests/dpu_external_host.cpp`; `package/include/PianoDpuOutput.h` | BSD-2-Clause-Patent, Copyright (c) 2026, Leo Zhang. All rights reserved. | yzddmr6/onepluspad-2pro-macos `eb17a7c0`, `94d3ce3d`, `8c5a3517`, `b564a441`, `db5285e3`: DSC sink caps and PPS/slices, compressed modes after uncompressed, two pixels per clock and default policy, slowest carrying rate first, cached EDID on a same-plug mode change. See `UPSTREAM.dp-dsc-5k-minrate-1228`. |
| `package/PianoDp/gpl-2.0-only/DpDsc.h`, `DpStreamMath.h`, `DpTransport.h`; `DpSm8750.cpp`, `DpSm8750.h`, `DpSm8750Kernel.cpp`, `DpComboPhy.{h,cpp}`, `DpAuxEngine.{h,cpp}`, `PianoDp.cpp`, `DpHw.h`; `tests/dp_sm8750_host.cpp` | GPL-2.0-only (the `gpl-2.0-only` files; local GPL-2.0-or-later headers elsewhere), Copyright (c) 2012-2020, The Linux Foundation. All rights reserved.; Copyright (c) 2026 hvp4cjj6yj | Same commits, `drivers/soc/dp/{DpDsc.h,DpSource.h,DpStreamMath.h,Sm8750Dp.cpp}`: compressed slice/rate-control/PPS, compressed TU, two-pixel pixel clock in DpSm8750 (journaled stream registers), DSC FEC/DSC enable, retrain on mode change; c23b2ad1 PLL_IVCO 0x07 and MX TURBO rail. See `UPSTREAM.dp-dsc-5k-minrate-1228`. |
