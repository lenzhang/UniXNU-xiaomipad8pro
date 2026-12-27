# Attribution: idle resident memory (N38)

Adapted from https://github.com/yzddmr6/onepluspad-2pro-macos, Copyright (c) 2026 yzddmr6 and contributors. The record of what was
taken and changed is in each package's `UPSTREAM`.

| Upstream commit | Upstream path | Licence | Here | Adaptation |
|---|---|---|---|---|
| `7e93a92cffc99a3d87b4ca94a67f4aef2ca9ae13` (snwct) | `drivers/soc/camera/` | BSD-2-Clause-Patent | `package/PianoCamera/CameraSmmu.h`, `CameraSmmuWindow.h`, `CameraStream.h`, `PianoCamera.cpp` | table pages found one by one, the bank's own TLB fence, frame memory for one stream |
| `048037bee69758f7178901d96080e6ee67d3c6a7` (snwct) | `drivers/soc/video/Sm8750Video.cpp` | BSD-2-Clause-Patent | `package/PianoVideo/PianoVideo.cpp` | no unique-page hash; the arena stays a page list |
| `bcad1b02565f74cd5fadb0d6820e4971c113016a` (yzddmr6) | `drivers/soc/gpu/Sm8750Gpu/adreno830/` | MIT | `package/PianoA830/adreno830/NativeAdrenoGpuContext.*`, `NativeAdrenoVm.*` | alias scratch for the flat table alone |
| `980a235be2d7aead2b41c31e1ddccb0ecab1e97c` (wuyi-levard) | `drivers/soc/gpu/paged-alias-index.patch` | MIT | `package/PianoA830/adreno830/NativeAdrenoPagedAliases.h` | already here; now the only alias check of a paged space |
| `d8d0ec452de7340a68c874816431e26f5aea784d` (snwct) | `drivers/common/ramblock/NativeRamBlock.cpp` | BSD-2-Clause-Patent | `package/NativeRamBlock/StagePool.h`, `SplitDirect.h`, `NativeRamBlock.cpp` | five stages lent in 128 KiB units |
| `d9b4897ea4decca2a1da4f12183deb075480272f`, `55d9cce58cab441aa483c59af2f2514717d66b1f` (yzddmr6) | `drivers/common/ramblock/NativeRamBlock.cpp` | BSD-2-Clause-Patent | `package/NativeRamBlock/VolatilePool.h`, `NativeRamBlock.cpp` | the budget is the disk, up to XNU's wire limit |
