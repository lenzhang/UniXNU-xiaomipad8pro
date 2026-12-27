### System cache slices (patch 0204)

Repository: [yzddmr6/onepluspad-2pro-macos](https://github.com/yzddmr6/onepluspad-2pro-macos), read at
`8ba1bacd308cd8c9f370867ffa0f331450a854c4`. Imported revisions: `13545f410eb7035822f2293e47d4bcba614d79aa` (the CPUs' slices),
`e85bb83839f373b80b831a8229f9edf766ffb91d` (the GPU's), `10d369a6541d133ee72262ae66ddccda498ff5d8` (ISLAND1's views). Licence of the files below: APSL-2.0, SPDX-FileCopyrightText: 2026 yzddmr6.

| Upstream path | Piano destination | Adaptation |
|---|---|---|
| `kernel/patches/xnu-12377.121.6/local/arm64-activate-the-CPU-slices-of-the-system-cache.patch`, `.../arm64-activate-the-GPU-s-slices-of-the-system-cache.patch` | `patches/k27/0204-k27-piano-system-cache-slices.patch` (`osfmk/arm64/piano_llcc_slices.h`, `osfmk/arm64/piano_pm.c`), `tooling/k27/piano-pm/piano_llcc_slices.h` | The end of an activation is judged on the broadcast-OR window, since Piano's hypervisor does not grant the broadcast-AND one. The CPUs' slice does not allocate on writes (measured on Piano). Each slice's replacement-policy bits are cleared. |
| `kernel/patches/xnu-12377.121.6/local/arm64-align-LLCC-ISLAND1-views-with-llcc-qcom.patch` | the same | ISLAND1 is a row of the same table; its status is read through the broadcast-OR window; all four attributes are written, as Piano's ADSP starter did. |

### DRAM bandwidth by need

Same repository, read at the same commit. Imported revisions: `e3ed9db8fea59b617fc43c6990c09a34c02b0f54` (vote by need),
`92644636f7497f02c83d02201d65a0cdf4061ede` (a rise counts after 8 ms), `35d51dd30197f43b59984008fab60426bc7a08e1` (the top step asks for
the most), `a8333dca1b3bb719d91a2f5e7fa668bd59bf4ac5` (storage's need).

| Upstream path (licence) | Piano destination | Adaptation |
|---|---|---|
| `drivers/soc/gpu/Sm8750Gpu/adreno830/platform/sm8750/Sm8750BandwidthVotes.{h,cpp}` (MIT), `drivers/common/include/Sm8750Bandwidth.h` (BSD-2-Clause-Patent) | `package/PianoA830/adreno830/platform/sm8750/Sm8750BandwidthVotes.h` | The sum of the users is a function that PianoA830's host word uses; the timed part is a class over its owner's locks, clock and thread calls, for PianoThermal's part of the same RPMh words. A withdrawal has a reason (sleep, heat). |
| `drivers/soc/thermal/Governor.h` `kMemorySteps`, `memoryKbps` (BSD-2-Clause-Patent) | the same | none |
| `drivers/soc/gpu/tests/bandwidth-votes.cpp` (MIT) | `package/PianoThermal/tests/cluster_votes_host.cpp` | The clusters' cases, on the class's port. |
| `drivers/soc/thermal/SchedulerCallbacks.inc` `setFrequency` (BSD-2-Clause-Patent) | `package/PianoThermal/PianoCpuIcc.{h,cpp}`, the `cpuBus::need()` calls in `package/PianoThermal/{SchedulerCallbacks,StorageVote,StallWatch}.inc` and `PianoThermal.cpp` | A clock is reported after the domain's lock is released. Two thread calls send the vote through Piano's CPU part of the shared RPMh words. PianoThermal's hard conditions withdraw it. |
| `drivers/soc/gpu/Sm8750Gpu/adreno830/Adreno830Start.cpp` as of `293672d1beefe2087a6bbac174f82c5649597704` (MIT): the GPU driver tags its traffic and never programs the LLCC; `board/Sm8750Gpu.cpp`: ISLAND1 read only | `package/PianoA830/adreno830/{Adreno830Start,A830Cp,A830PowerState}.*`, `package/PianoA830/board/PianoA830.cpp` | The needs of display, storage, PCIe and video are an array under Piano's host votes' lock, since Piano's transport composes them with the CPU and ADSP parts. |
