### N41 · WindowServer cursor and presentation order

Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
Copyright (c) 2026, the macOS-DroidVM contributors and Leo Zhang.
Source [yzddmr6/onepluspad-2pro-macos](https://github.com/yzddmr6/onepluspad-2pro-macos)
at **8ba1bacd308cd8c9f370867ffa0f331450a854c4** (all imported blobs).
BSD-2-Clause-Patent. See `package/NativeGopDisplay/full-cursor-1227/` for
the original LICENSE, both display packages' LICENSE and UPSTREAM records
and their sidecars. Piano's existing headers and package records still apply
to the surrounding code.

Under `drivers/soc/display/`, the following parts are adapted for Piano.

* `Sm8750Dpu/{DpuCursor.h,DpuHw.h,DpuFlip.h,DpuFlip.cpp,DpuSmmu.h,Sm8750DpuFlipClient.h,tests/dpu_flip_host.cpp}`
  → `package/PianoDpu/{DpuCursorPlan.h,DpuFlip.h,DpuFlip.cpp,DpuSmmu.h,PianoDpuFlipClient.h,DpuOverlayPlan.h,tests/}`.
  Single-link DMA4 on LM0/1, linear pipe initialization, coverage, guarded
  cursor windows and the accepting INTF1 IRQ stamp in Piano’s kernel flip interface.
* `NativeGopDisplay/{GopCompose.h,GopFrameInfo.h,NativeGopDisplay.cpp,tests/gop_host.cpp}`
  → `package/NativeGopDisplay/{GopCompose.h,GopCursorPixels.h,GopInFlight.h,GopFrameInfo.h,GopLayerRoles.h,GopVideoPixels.h,NativeGopDisplay.cpp,tests/}`.
  Straight-alpha pixels, merge and retire ready requests in program order,
  retain screenshot readers and five classic frame keys, use Piano's work loop and producer fences.
* `SwapChainTimeline.h` and `tests/swap-timeline.cpp` →
  `package/NativeGopDisplay/SwapChainTimeline.h` and its tests.
  Wait for the submitted ID through wrap, including family drops and aborts.
