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
