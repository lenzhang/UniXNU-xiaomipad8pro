<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# GPU memory under many windows: what came from yzddmr6/onepluspad-2pro-macos

Repository: https://github.com/yzddmr6/onepluspad-2pro-macos. The GPU driver there is MIT ("Copyright (c) 2026 NativeAdreno contributors",
`drivers/soc/gpu/Sm8750Gpu/adreno830/LICENSE`, the text of `adreno830/LICENSE` here; `core/` carries the same SPDX line); the board file is BSD-2-Clause-Patent, Copyright (c) 2026 Leo Zhang. The
code went into MIT files here.

| Commit | Path there | Path here (`package/PianoA830/`) | Adaptation |
|---|---|---|---|
| `bf8be2257466d5e4fda7397f15ea78685550da9c` | `drivers/soc/gpu/retired-fence-memstore.patch` (MIT) | `adreno830/{NativeAdrenoABI.h,A830Fence.*,A830Irq.*,NativeAdrenoPublish.cpp}` | page version 3: a connection outlives a reset, so the page names the newest fence from before it instead of an epoch |
| `ded55b411fd74a49da267d9e32a6c55a30edd60b` | `drivers/soc/gpu/Sm8750Gpu/core/GpuSpace.{h,cpp}` (MIT) | `adreno830/{NativeAdrenoVm.*,NativeAdrenoSubmit.cpp,NativeAdrenoUserClient.*,NativeAdrenoPublish.cpp}` | one address space, so one pending invalidation, done by the next job; a reset still refuses |
| `e29bd26207edeee5f6185617bcd4f153448b451a` | `drivers/soc/gpu/Sm8750Gpu/core/GpuSpace.cpp` (MIT) | `adreno830/{NativeAdrenoVm.*,NativeAdrenoGpuContext.cpp}` | the shared space has one null page |
| `6e4915ec4e0c0e0dc88a7cf2ade0569239f567ca` | `drivers/soc/gpu/Sm8750Gpu/adreno830/NativeAdrenoPublish.{h,cpp}` (MIT) | `adreno830/NativeAdrenoPlaces.h` | the render server's 63.5 GiB window at 448 GiB, among Piano's places of 10 GiB |
| `f083cd2cfe4e0a75209c05adbf08956273c47187` | `drivers/soc/gpu/PianoA830/board/PianoA830.cpp` (BSD-2-Clause-Patent; the share of the RAM) | `adreno830/NativeAdrenoGpuBudget.h` | the figures only |
| `cac8446c607b0e59d481254f277ac02660cfe1a3` | `drivers/soc/gpu/Sm8750Gpu/core/{GpuDevice,GpuSpace,GpuResidency}.*` (MIT) | `adreno830/{NativeAdrenoGpuBudget.h,NativeAdrenoUserClient.*,NativeAdrenoSurfaceSync.*,NativeAdrenoPublish.cpp}` | charged in Piano's user client; a surface is charged by its shared record |
| `6b597dda59d1e8caa67d33fba2a33ab60e009820` | `drivers/soc/gpu/Sm8750Gpu/core/GpuDevice.h` (MIT; the reserve) | `adreno830/NativeAdrenoGpuBudget.h` | the reserve only |
| `7fd66320b63c6c791483ddff833c9c91682cc322` | `drivers/soc/gpu/Sm8750Gpu/adreno830/NativeAdrenoABI.h` (MIT) | `adreno830/{NativeAdrenoABI.h,NativeAdrenoUserClient.cpp}` | the flag is 8: 4 is ray tracing here |
| `db69c362e384bb86f4601ae1a2bf1684be668bc6` | `drivers/soc/gpu/fault-report.patch` (MIT) | `adreno830/NativeAdrenoPublish.cpp` | the line about a mapping a multiple of 4 GiB away |
| `4df2e7c06655c3395c4740fcb4d63a0afdc14453` | `drivers/soc/gpu/Sm8750Gpu/{core/GpuResidency.cpp,core/GpuDevice.cpp,core/GpuSpace.cpp,adreno830/A830Smmu.*,adreno830/A830Regs.h,gpu_abi.h}` (MIT) | `adreno830/{NativeAdrenoVmSparse.inc,A830Smmu.*,A830Regs.h,NativeAdrenoABI.h,NativeAdrenoVm.*,NativeAdrenoMemory.*,NativeAdrenoUserClient.*,NativeAdrenoPublish.cpp,Adreno830Start.cpp}` | sparse objects written again for this VM, whose mappings are described by their spans; a call of its own (method 25, outside the ABI version) and not a job of a queue, so user space orders it; the page is the null page; an SMMU without the region refuses the object |

`adreno830/tests/test_gpuvm.cpp`, `adreno830/tests/test_sparse.cpp` and `board/PianoA830.cpp`'s memory figures are this repository's own.
