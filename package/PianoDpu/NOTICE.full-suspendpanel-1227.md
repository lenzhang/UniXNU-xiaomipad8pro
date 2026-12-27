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
