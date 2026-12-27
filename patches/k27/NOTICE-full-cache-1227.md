### System cache slices (patch 0188)

Repository: [yzddmr6/onepluspad-2pro-macos](https://github.com/yzddmr6/onepluspad-2pro-macos), read at
`8ba1bacd308cd8c9f370867ffa0f331450a854c4`. Licence of the files below: APSL-2.0, SPDX-FileCopyrightText: 2026 yzddmr6.

| Upstream path | Piano destination | Adaptation |
|---|---|---|
| `kernel/patches/xnu-12377.121.6/local/arm64-activate-the-CPU-slices-of-the-system-cache.patch`, `.../arm64-activate-the-GPU-s-slices-of-the-system-cache.patch` | `patches/k27/0188-k27-piano-system-cache-slices.patch` (`osfmk/arm64/piano_llcc_slices.h`, `osfmk/arm64/piano_pm.c`), `tooling/k27/piano-pm/piano_llcc_slices.h` | The end of an activation is judged on the broadcast-OR window, since Piano's hypervisor does not grant the broadcast-AND one. The CPUs' slice does not allocate on writes (measured on Piano). Each slice's replacement-policy bits are cleared. |
| `kernel/patches/xnu-12377.121.6/local/arm64-align-LLCC-ISLAND1-views-with-llcc-qcom.patch` | the same | ISLAND1 is a row of the same table; its status is read through the broadcast-OR window; all four attributes are written, as Piano's ADSP starter did. |

### DRAM bandwidth by need

Same repository and commit.

| Upstream path (licence) | Piano destination | Adaptation |
|---|---|---|
| `drivers/soc/gpu/Sm8750Gpu/adreno830/platform/sm8750/Sm8750BandwidthVotes.{h,cpp}` (MIT), `drivers/common/include/Sm8750Bandwidth.h` (BSD-2-Clause-Patent) | `package/PianoA830/adreno830/platform/sm8750/Sm8750BandwidthVotes.h` | The sum of the users is a function that PianoA830's host word uses; the timed part is a class over its owner's locks, clock and thread calls, for PianoThermal's part of the same RPMh words. A withdrawal has a reason (sleep, heat). |
| `drivers/soc/thermal/Governor.h` `kMemorySteps`, `memoryKbps` (BSD-2-Clause-Patent) | the same | none |
| `drivers/soc/gpu/tests/bandwidth-votes.cpp` (MIT) | `package/PianoThermal/tests/cluster_votes_host.cpp` | The clusters' cases, on the class's port. |
