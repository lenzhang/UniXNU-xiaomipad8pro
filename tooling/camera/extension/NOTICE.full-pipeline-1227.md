<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
### Piano camera preview (N72)

Adapted from **yzddmr6/onepluspad-2pro-macos** at `8ba1bacd308cd8c9f370867ffa0f331450a854c4`, BSD-2-Clause-Patent (see `LICENSES/BSD-2-Clause-Patent.txt`). The camera driver portions retain the upstream Origin https://github.com/lenzhang/UniXNU-xiaomipad8pro commit `751a0a12a6169c1af1d1d9f3e2b7ae2a8bd004cb`, Copyright (c) 2026, Leo Zhang. All rights reserved. Piano modifications to existing GPL-2.0-or-later files retain their licence.

- `userland/camera-extension/ErhaiCameraExtension.m` at `0f170c4a59f52a4ba78203c4b9b8f229ec399751`, `3449813c67532ff875cd097e7cb79b736eda7c7f` and `e90211e4680e0080334387d7ce6921540edc3aec` → `tooling/camera/extension/CameraOutput.h` and `tooling/camera/extension/PianoCameraExtension.m`. Publish each completed RAW frame at sensor cadence for either camera, with Piano's per-sensor geometry, client format negotiation and hardware NV12 path.
