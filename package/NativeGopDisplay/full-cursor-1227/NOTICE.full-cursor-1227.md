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
  DMA4 on LM0/1 of Piano's bonded display, linear pipe initialization, coverage, guarded
  cursor windows and the accepting INTF1 IRQ stamp in Piano’s kernel flip interface.
* `NativeGopDisplay/{GopCompose.h,GopFrameInfo.h,NativeGopDisplay.cpp,tests/gop_host.cpp}`
  → `package/NativeGopDisplay/{GopCompose.h,GopCursorPixels.h,GopInFlight.h,GopFrameInfo.h,GopLayerRoles.h,GopVideoPixels.h,NativeGopDisplay.cpp,tests/}`.
  Straight-alpha pixels, merge and retire ready requests in program order,
  retain screenshot readers and five classic frame keys, use Piano's work loop and producer fences.
  The corresponding accounting harness changes are in `tests/swap_accounting_{delivery,wiring}.cpp`.
* `SwapChainTimeline.h` and `tests/swap-timeline.cpp` →
  `package/NativeGopDisplay/SwapChainTimeline.h` and its tests.
  Wait for the submitted ID through wrap, including family drops and aborts.


The following feature history and prerequisites identify the revisions behind
these paths, including the former `drivers/soc/display/PianoDpu/` name.
The imports above use the final tree, with superseded paths omitted.

    0da7b6b8872de8f28e446981fa99420019d2a685
    da6611f5aa41b907b1ae753273d187f5abdbf3b8
    469bc1d3419ddf2589cdd63681d7dae587367fa6
    06b8671f154efacf69b561c787ab229b79a097c7
    a339bb22964bbe85f2018ebc4a8a0ad0fe2ea71a
    33004c3e536956bf08e37874a7efe558f2e99425
    24748dad3d862460bec078b75c49041af22b3465
    339b839e99b26bdfb2ababd21341ab3c7efbd763
    54e74a1701c963985996d5c29b119a047954f756
    22a6a5c189c270492a4373b5ef723b3db451a1e8
    a372044f0926879f65db05c20c0cc718fcd70e1a
    7790343ed6c72e30ffe09964d0dd1252eafcaa82
    98c9642822767c1ec4b415bd3336a2126e61218e
    ea4760be5d928723cd291a62680229b91ead7d82
    c2562cbbbe9b5f9f4b3f08eae2616cb18d9af4c5
    35c9531f462d304f14d72f68ab1f75c39e72ad03
    04e241eeb6e84ea3aad505a1fe2d94dce4e71afd
    de536ad5426f6c4abce04eb0b3dcf024d15e798e
    9616126463657b1fa1755f73fc35f831f38789ee
    8521b563aa33d362efc59ccde81c0909f18d4573
    0af6ae3fe31cc3fbcfb8051e944fed0ece369783
    836e7606c1d16229ea8c35882e8847cd5feec4ad
    f083c8bf6cd21d9a7a19f59d942cc86942feaf90
    e7b78fe822d32b069b23d2f7369ae3d19438502f
    6879f84399b6da62634b25766e5ac1e340a87bbc
