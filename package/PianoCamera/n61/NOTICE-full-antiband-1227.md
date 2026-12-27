- Camera clock ownership, live anti-banding and standby reopen are adapted from
  `yzddmr6/onepluspad-2pro-macos` at `8ba1bacd308cd8c9f370867ffa0f331450a854c4`,
  BSD-2-Clause-Patent, Copyright (c) 2026 yzddMr6 and contributors, and
  Copyright (c) 2026 Leo Zhang. All rights reserved. Original notices, terms,
  patent grant and disclaimer are in `package/PianoCamera/n61/LICENSE.upstream`
  and `package/PianoCamera/n61/LICENSE.camera`. Origin for the adapted driver
  files is `https://github.com/lenzhang/UniXNU-xiaomipad8pro` commit
  `751a0a12a6169c1af1d1d9f3e2b7ae2a8bd004cb`, `package/PianoCamera`.
  - `drivers/soc/camera/CameraPower.h`, `CameraStream.h` and `tests/camera_host.cpp`
    in that directory, from `9f2b65fd4af2b87ea3f78d80f199f1c71b745284` and
    `9e54739ab59cd0cd19e690d40131850adadfab10`, map to the same filenames under
    `package/PianoCamera/`. Reuse matching Rivian and Taycan standby configurations,
    including both Piano TFE routes. Retain Piano sensor clocks and test both routes.
  - `drivers/soc/camera/CameraLease.h`, `CameraStream.h`, `Sm8750Camera.cpp` and
    `tests/camera_host.cpp` from `685abc0774e7cd144c3a64b97666d9e85fac847c`,
    `80c08064956e6487cccdd42259d096cb46a66d66`,
    `a8ea7803487eafc005c06620c6f59050c737eb84` and
    `6ab5b173ead44024344311e0f08a49e6237adf36` map to
    `package/PianoCamera/CameraAntiBanding.h`, `CameraStream.h`, `PianoCamera.cpp`
    and `tests/camera_host.cpp`. Adapted to Piano's S5KJN1/OV32D40 timing, RAW
    and NV12 live metering, existing receiver interrupt, lease handover and sleep.
  - `userland/camera-extension/ErhaiCameraExtension.m` from
    `0f170c4a59f52a4ba78203c4b9b8f229ec399751` and
    `e90211e4680e0080334387d7ce6921540edc3aec` maps to
    `tooling/camera/extension/CameraAntiBanding.h`, `PianoCameraApp.m` and
    `PianoCameraExtension.m`. Piano uses its extension preferences domain,
    app controls, capture timestamps, generation cancellation and single-pipeline handover.
    `3449813c67532ff875cd097e7cb79b736eda7c7f` unified the donor ISP.
    Piano retains its existing shared preview and system capture pipeline.
