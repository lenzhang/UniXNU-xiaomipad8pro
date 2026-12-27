### Piano pen refresh demand (N03)

Adapted from **yzddmr6/onepluspad-2pro-macos** at
`8ba1bacd308cd8c9f370867ffa0f331450a854c4`, BSD-2-Clause-Patent.
Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
Copyright (c) 2026, Leo Zhang. All rights reserved.
See `package/PianoDpu/penrate/LICENSE`, `LICENSE.Dpu`, `LICENSE.Touch` and
`tooling/native/piano-pen/LICENSE.penrate`.

- `drivers/common/include/Sm8750DpuSteady.h`, `drivers/board/erhai/touch/Nt36536.cpp`,
  and `drivers/soc/display/Sm8750Dpu/{Sm8750Dpu.cpp,DpuFlip.cpp,DpuFlip.h,DpuFlipKernel.h,tests/dpu_flip_host.cpp}`
  → `package/PianoDpu/penrate/{PenClient.h,PenDemand.h,tests/}` and the
  `PianoDpu.cpp`, `DpuIdle.h`, `DpuRefresh.h`, `DpuSlices.cpp` integration. The request lasts
  for the connection. Piano uses its bonded timing latch at frame start.
- `userland/stylus/{ErhaiPen.m,PenSession.h,tests/pen_session.cpp}` and
  `userland/panel-rate/{erhai-panel-rate.c,org.erhai.panel-rate.plist}`
  → `tooling/native/piano-pen/{piano-pen-rate.c,tests/}`,
  `configs/userland.toml` and `tooling/userland/startup-jobs/tasks.h`.
  Subscribe to the built-in pen's HID range, use app-only mode changes for
  measured conflicts and run as a PianoHelper Aqua task. No OnePlus rate
  restriction or Bluetooth commands.
- Source revisions (selected hunks only) are
  `00e7d4614fbc5d455597e74ea7f40854e27b6fac` (session),
  `00d408a6f5abbe0b86a834854471387dba3e5d9d` (rate agent),
  `a6c403d9fc76edc97e998ac7d87583ee7dcaedf7` (receive-only status),
  `460974573f0a562a165a059e622b5a2c3cccced3` (still frames),
  `b72876d1bfd75c59c6f1eef31f7c83d7c3530713` (pen demand and restoration)
  and `efaf434b7120c3cc3df8fb6880653db12fa617b7` (complete the long frame).
