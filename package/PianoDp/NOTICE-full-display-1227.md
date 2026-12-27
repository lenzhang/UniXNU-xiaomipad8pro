<!-- SPDX-License-Identifier: GPL-2.0-or-later -->
# Attribution: the external display (full-display-1227)

For the table in the repository's `NOTICE.md`. The files' own headers and the packages' `UPSTREAM` records say the same in detail.

| Files | Licence of the origin | Origin and adaptation |
|---|---|---|
| `package/PianoDpu/DpuExternal.h`, `package/include/PianoDpuOutput.h`, `package/PianoDpu/tests/dpu_external_host.cpp`; portions of `package/PianoDpu/DpuExternalDma.h` and `PianoDpuFlipClient.h` (selector 9) | BSD-2-Clause-Patent, Copyright (c) 2026, Leo Zhang. All rights reserved. | `yzddmr6/onepluspad-2pro-macos` `8ba1bacd308cd8c9f370867ffa0f331450a854c4`, `drivers/soc/display/Sm8750Dpu/{DpuOutput.h,DpuCursor.h,DpuUbwc.h,DpuFlip.h,DpuSmmu.h,Sm8750DpuFlipClient.h}`, `drivers/common/include/Sm8750DpuOutput.h`, `drivers/soc/display/Sm8750Dpu/tests/external_host.cpp`. Piano's translation, clean epochs, shared clock and free display blocks. See `package/PianoDpu/UPSTREAM`. |
| Portions of `package/PianoDp/DpExternalModes.h`, `DpEdid.h`; `package/PianoDp/tests/dp_d0_host.cpp`, `dp_edid_aux_stress_host.cpp` | BSD-2-Clause-Patent, Copyright (c) 2026, Leo Zhang. All rights reserved. | Same commit, `drivers/soc/dp/{DpExternalModes.h,DpEdid.h}` and `drivers/soc/dp/tests/`; `DpOutput.h` and `Sm8750Dp.cpp` as design references. Piano's link limit, tickets and USB-C arbiter. See `package/PianoDp/UPSTREAM`. |
| Portions of `package/PianoDp/gpl-2.0-only/DpTransport.h` | GPL-2.0-only, Copyright (c) 2012-2020, The Linux Foundation; Copyright (c) 2026 hvp4cjj6yj | Same commit, `drivers/soc/dp/DpSource.h` (one pixel a clock). See `package/PianoDp/UPSTREAM`. |
| Portions of `package/NativeGopDisplay/NativeGopDisplay.cpp`, `GopDpHead.h` (the USB-C display) | BSD-2-Clause-Patent, Copyright (c) 2026, Leo Zhang. All rights reserved. | Same commit, `drivers/soc/display/NativeGopDisplay/{NativeGopDisplay.cpp,GopExternal.h}`. Piano's head query, generations and work loop. See `package/NativeGopDisplay/UPSTREAM`. |
| Portions of `package/PianoPolicy/{Policy.h,PianoPolicy.cpp,tests/policy_host.cpp}` (the cover on external power) | BSD-2-Clause-Patent, Copyright (c) 2026, Leo Zhang. All rights reserved. | Same project `e137b8fe7d42d0c9f86b0fc032254a768ea124b3`, `drivers/common/policy/Sm8750Policy/`. See `package/PianoPolicy/UPSTREAM`. |
