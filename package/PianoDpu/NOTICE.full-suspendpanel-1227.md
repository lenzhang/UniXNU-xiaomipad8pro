### PianoDpu bonded display sleep and wake

Adapted from yzddmr6/onepluspad-2pro-macos at `8ba1bacd308cd8c9f370867ffa0f331450a854c4`.
BSD-2-Clause-Patent. Copyright (c) 2026 yzddMr6 and contributors. Copyright (c) 2026, Leo Zhang.
See `package/PianoDpu/LICENSE.full-suspendpanel-1227` for both notices and licence terms.
The existing Piano sources retain their own licences.

* `drivers/soc/display/Sm8750Dpu/DpuColdLink.h` and `drivers/soc/display/tests/cold-link.cpp` to
  `package/PianoDpu/DpuColdLink.h` and `package/PianoDpu/tests/cold-link.cpp`.
  P81 timing, DSC 1.1 and fixed link clock. Revisions
  `7cda3e5c0cc4481fca95cd392782d702c0960f6f`,
  `b4647b4fe8276b653768492ebfbc1f0ad7893bfc`,
  `1005031379c1f384fd4d13e76e45047933ab3ddc`,
  `8a4a07df2f114987bf843ecb01e7941ddf3e36b3`.
* `drivers/soc/display/dpu/SleepScanout.h` and `drivers/soc/display/tests/sleep-scanout.cpp` to
  `package/PianoDpu/SleepScanout.h` and `package/PianoDpu/tests/sleep-scanout.cpp`.
  Piano INTF1/2 stop and motion confirmation. Revisions
  `91a7d6bc0cb22bc42c71e98abb29658dd4ebbde9`,
  `09baf452eb1e6b5a4f91a4dc2ccea9925e500795`,
  `1005031379c1f384fd4d13e76e45047933ab3ddc`.
* `drivers/soc/display/Sm8750Dpu/{DpuCold.h,DpuSurvey.h,DpuHw.h,DpuPanel.h}` and
  `drivers/soc/display/tests/cold-path.cpp` to `package/PianoDpu/{DpuCold.h,DpuPanel.h,tests/cold-path.cpp}`.
  The former `drivers/soc/display/PianoDpu/` sources supply SM8750 power ordering, PHY register
  lists, selected DISPCC parents, FIFO cleanup, full host replay, slave programming and the register model.
  Piano uses GPIO98/117/118, L12B, the existing NT36532 table and PPS, both P81 rate orders,
  DMA as well as VIG sources and synthetic test words. Revisions
  `157d0b0b1f03af2009a52589bf05e6162042b501`,
  `b4647b4fe8276b653768492ebfbc1f0ad7893bfc`,
  `133453ff7d9a7a4b29ee75c71effa65cbccf78c1`,
  `a77b17dda5b40addfdd8f48d804d3cee4eeeeed3`,
  `1fea93b315079ae7458441e1282df2f24dbfc954`,
  `b7e429b798cc377f6ea12c61c8b7da6e5e59f69d`,
  `52f92401cd15c12045fc8069248e4835e611e67b`,
  `1005031379c1f384fd4d13e76e45047933ab3ddc`,
  `de536ad5426f6c4abce04eb0b3dcf024d15e798e`,
  `b3565354a03c48b915dce9fc6b4e486de4445f5e`,
  `460974573f0a562a165a059e622b5a2c3cccced3`.
* `drivers/soc/display/Sm8750Dpu/DpuSlices.cpp` (earlier
  `drivers/soc/display/PianoDpu/DpuSlices.cpp`) to
  `package/PianoDpu/{DpuSuspend.h,DpuColdKernel.inc,DpuSlices.cpp,tests/cold-model.h,tests/cold-suspend.cpp.in,tests/test_cold_suspend.py}`.
  System sleep actions, selected PLL and host recovery, shared MMCX sleep and wake votes,
  scanout ordering and verified colour replay. Piano uses the paused flip path, its
  per-attempt k27 sleep set and its own DDR and Night Shift workers. The model in
  `tests/cold-model.h` is split from the cold-path test above. Revisions
  `6d8ace2c1179a14febdf80153844ad3e39e3db91`,
  `91a7d6bc0cb22bc42c71e98abb29658dd4ebbde9`,
  `114611525c3dab9bff4d9c29f8cca4fa0e7de0d7`,
  `133453ff7d9a7a4b29ee75c71effa65cbccf78c1`,
  `a77b17dda5b40addfdd8f48d804d3cee4eeeeed3`,
  `8f022a6d59d496744cc7b7cc4c028e93f03dd621`,
  `b7e429b798cc377f6ea12c61c8b7da6e5e59f69d`,
  `2a29c53109af2750de98f9eeaf2e0eb3716d8901`,
  `52f92401cd15c12045fc8069248e4835e611e67b`,
  `f16db3751a2ec35637ee72e19282e0fe8b84c863`,
  `58672e490747a3ea2b39a358ebef879c54c54336`,
  `1005031379c1f384fd4d13e76e45047933ab3ddc`,
  `e3ed9db8fea59b617fc43c6990c09a34c02b0f54`,
  `3f00ed5f62d8b6eec98f1c7ca7974f389bcbe0ec`,
  `f86b27f8ade88c58b5b5153cf5a9620025fb60f1`,
  `b3565354a03c48b915dce9fc6b4e486de4445f5e`,
  `460974573f0a562a165a059e622b5a2c3cccced3`.
* `drivers/board/erhai/backlight/Backlight.cpp`, `drivers/board/erhai/backlight/BacklightLogic.h`
  and `drivers/board/erhai/backlight/tests/backlight.cpp` to the sleep and unblank
  sequence in `package/PianoBacklight/Ktz8866.h`, `package/NativeGopDisplay/NativeGopDisplay.cpp`
  and `package/PianoDpu/tests/cold-suspend.cpp.in`. Synchronous dual-lamp shutdown and
  dark wake tests adapted to Piano's existing KTZ8866 bus and display power gate.
  Revisions `9537d329dace36ccdd69d6aa5f039fc631e6b9d3`,
  `c8878114fe7d28ac53229d14e18b0d32918d475c`,
  `1005031379c1f384fd4d13e76e45047933ab3ddc`.
  Backlight.cpp credits Leo Zhang's ErhaiBacklight, lenzhang/UniXNU-xiaomipad8pro
  `3365412ecd7bfe63fd7a7c83e309a25c8bec6119`. No Erhai board data is used.
