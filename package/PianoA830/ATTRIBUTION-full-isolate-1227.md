# Queue-local fault isolation (full-isolate-1227): attribution

Source: https://github.com/yzddmr6/onepluspad-2pro-macos, final tree `8ba1bacd308cd8c9f370867ffa0f331450a854c4`.
Licence of every donor file listed here: MIT (its `SPDX-License-Identifier` line), Copyright (c) 2026 yzddmr6 and contributors; the Adreno driver beneath it is NativeAdreno's (MIT, `adreno830/LICENSE`). The headers of both are kept.
The rings, the context records and the switch are row 21's: `ATTRIBUTION-full-rings-1227.md`.

## Files

| Piano file (`package/PianoA830/adreno830/`) | donor path | what was taken and adapted | sha256 at `56486f53c` | sha256 now |
|---|---|---|---|---|
| `A830Recovery.cpp` | `drivers/soc/gpu/Sm8750Gpu/adreno830/A830Recovery.cpp` | what a hang is (a CP that stands still, an overdue switch), the blame by the shader's busy bit, no budget, guarded snapshot reads, CX off when the GMU does not stop; Piano's status words, daily limits and event line kept | `69b3adb508bf1f13fc55ecf75c1b0dc759b622276323ee31cd9b0352a3f959d8` | `3ab456f3dcad715d5891aff1a913b1c682ffaaf35008c7d54e94a3d4a4a9ac0e` |
| `A830Recovery.h` | `drivers/soc/gpu/Sm8750Gpu/adreno830/A830Recovery.h` | as above | `baad39121c61cee9760378d4190e2a785be94c22ec7c8089ecbca18103bb27e6` | `68f51ecedfba47d8babddc2c1ecf940f94d53aba3f611b914644ac694e0e24a8` |
| `A830Fence.cpp` | `drivers/soc/gpu/Sm8750Gpu/adreno830/A830Fence.cpp` | the waits and the watchdog over every ring; the ABI's one sequence (NativeAdrenoFenceLine.h) in place of the donor's timelines | `4f9d445e111d1d2e182f2086c8da18bdecc790fe1bb42907ddb67850f97ab443` | `f89ff2c349762dfac9f8a76643d0443087fb33e13101532aaca19b869cdf47e1` |
| `A830Fence.h` | `drivers/soc/gpu/Sm8750Gpu/adreno830/A830Fence.h` | as above | `f0207a30979078f41e8d3c630c3ddcd9fe2c346ea2b0e5c8bd707d818925d0c9` | `f3bcc0198765e6466c1b4940f5904c8123a5f3fe0affd12f56a246744e2d3043` |
| `A830Irq.cpp` | `drivers/soc/gpu/Sm8750Gpu/adreno830/A830Irq.cpp` | the CX_MISC mask read back at every restore | `61df4a6723e343854a23fd92ff4076036cc861e058547972ab4b05e318f6e2d6` | `991332fc0370e6ca56868f543252fc05c12fb1ff45102a7aa82246e8e653afa8` |
| `A830PowerState.cpp` | `drivers/soc/gpu/Sm8750Gpu/adreno830/A830PowerState.cpp` | CX_MISC_INT_0_MASK is 0 while the GPU sleeps | `fdc83c104aa07b7ba0962085d1d02c04e91829bb3d6fe41a6d0305853c1240d8` | `6e10c6221f155011a98c20a9464c2b7e3ca19e8d55dcef0452944b1c49a1f128` |
| `A830Dcvs.h` | `drivers/soc/gpu/Sm8750Gpu/adreno830/A830Dcvs.h` | the governor hears of a job when the GPU gets it (two comments; the code was the same) | `d18852ed9a73ea476e83e821e22c69f4d54e368450e862d2d5e591e234bdb7cc` | `32bccb063a6a5989482b02921cc791f373ff02e04ae60f56f0874ef100764f24` |
| `NativeAdrenoFenceLine.h` | `drivers/soc/gpu/Sm8750Gpu/core/GpuTimeline.h` | own table; the donor's rule that a job's number on its ring is not the value its client waits for | `(new)` | `9f5538c7cde99ee55cbab50bec5bbe876796df72b086897681471e9ea670e33f` |
| `NativeAdrenoSubmit.h` | `drivers/soc/gpu/Sm8750Gpu/core/GpuScheduler.h`, `drivers/soc/gpu/Sm8750Gpu/core/GpuDevice.h` | halt, rewind, lose, a closed program and the placed hook under Piano's job slots, locks and ABI 6 (with row 21) | `8edfba23d7482dfdc4e1b943f405434ac9e984b3106569d92d7177c299b419c8` | `213bbf993193436faf25748decb4ea4fc6b5f002a238dd64d94a436a3e8e9932` |
| `NativeAdrenoSubmit.cpp` | `drivers/soc/gpu/Sm8750Gpu/core/GpuScheduler.cpp`, `drivers/soc/gpu/Sm8750Gpu/core/GpuDevice.cpp` | as above | `be70e565e00b03e117c1aac9a4d6bbc56d5b8345e68080b8aa3014aa31e3bd27` | `f9a8ea1e8797ae1bde15927ae8725fabde46f4c6f7a028644b3cacae141c708c` |
| `NativeAdrenoPublish.h` | `drivers/soc/gpu/Sm8750Gpu/core/GpuDevice.h` | the count of a program's hangs (three within 60 s of each other) in Piano's client record | `9b9d9a8f234a22e68c4d4eaaa393ac8f5c01a4328a91c58a817a859277896eed` | `5aa283e32160b2959c7237f2fbd85a17c124c638596458109bd96595c69afc0a` |
| `NativeAdrenoPublish.cpp` | `drivers/soc/gpu/Sm8750Gpu/core/GpuDevice.cpp`, `drivers/soc/gpu/Sm8750Gpu/adreno830/Adreno830Start.cpp` | the recovery's gate, plan and end, the tick and the close over Piano's publish shell | `fe32d4bcc4122dc57b55653454ff6339041238d2febe0084028059030cf9f4dd` | `05c7849d2eb8e97599f3a948f91e4ef7b04ba54b70e3c1baac21d820997f52bc` |
| `NativeAdrenoABI.h` | `drivers/soc/gpu/Sm8750Gpu/core/GpuDevice.h` | NativeAdrenoAbiMaxQueues: 1020, two of a connection's 2040 value slots each | `a0e46c1885e7621183c59fa4a967700f98f81eb626e57d9a53419e8dbadea251` | `28fdb91cd5ca50541ba9581b2ca9f20fa35e9d9b491d9c64d9a00335a8972cd4` |
| `NativeAdrenoUserClient.h` | `drivers/soc/gpu/Sm8750Gpu/core/GpuDevice.h` | as above | `3dd750611570ab2dbaac33b6dde7db59ed82a4052e1da27a081c4f54355d9a06` | `b17a4c38b1e54a2feb6eddbaf7933422c9f88b47c2049d8a7dd4c22d9b9fc5eb` |
| `NativeAdrenoUserClient.cpp` | `drivers/soc/gpu/Sm8750Gpu/core/GpuDevice.cpp` | a queue closes at any time and its jobs end like any other; Piano's queue numbers instead of handles | `e1c546862851eb08b6d931e06af1b157057880b628363f2ac77b29b3575e697f` | `3b3751ee352554abb969577bb288012519fdba61c8eac452d80d8bd3166548ec` |
| `Adreno830Start.cpp` | `drivers/soc/gpu/Sm8750Gpu/adreno830/Adreno830Start.cpp` | the recovery's operations over four rings | `b656b40149bcca21a6af8274691b07262c77879989196d6bab77080f936a4cb8` | `def6ceeca0be6c3f3ef12da6ade3755c0d592b848bc2a994d04d4e514145a8ab` |
| `tests/recovery_fixture.cpp.in` | `drivers/soc/gpu/tests/hang-recovery.cpp`, `drivers/soc/gpu/tests/gmu-cold-recovery.cpp`, `drivers/soc/gpu/tests/gpu-device.cpp` | the cases of recovery, recoveryOfQueues, recoveryLimits, recoveryOfBoth, endless, governor and testManyHangs over Piano's shell | `(new)` | `6570262be00cff9a2e6f6ea955066d61c281a1742ee6136e5b821a2afdf73425` |
| `tests/test_isolation.cpp` | `drivers/soc/gpu/tests/gpu-device.cpp` | recoveryOfQueues, recoveryOfBoth, endless, dying and skippedWriter; the random runs are own | `(new)` | `e1f9583112036be68300aa8f873ba84169bbc9545193882d975120bea1c86666` |
| `tests/test_fenceline.cpp` | - | own | `(new)` | `6fbf12126526c38467df514b0dca893d5e3a521740df780b2f895857846e3c37` |
| `tests/test_a830powerstate.cpp` | `drivers/soc/gpu/Sm8750Gpu/adreno830/tests/test_a830powerstate.cpp` | the mask of the slumber | `e86b81b2f3656ae4d337489f4e81fec13a6591137148011730f301d8222166df` | `2d3b863f8b2e0fa143eef5d7bfcf0923347d1c43abd9ce95b905548720242b8a` |

## Revisions

The final tree was taken; these are the commits of this subject that made it, in the donor's order.

| commit | subject | here |
|---|---|---|
| `db69c362e384bb86f4601ae1a2bf1684be668bc6` | gpu: report what a page fault hit, and a probe that forces a recovery | Piano reports the connection and the buffer already (rangesInFlight); no recovery for a page fault is what changed |
| `31ca94709fded14ff8d2bdd6ac6153e038cf415f` | gpu: contain hang loss to stalled context and reclaim orphan slots | taken |
| `5a3ad4309b8bc1cfac2391035bd1552397cf0c18` | gpu: power-cycle CX when GMU cannot stop during recovery | here already at 56486f53c |
| `975b65bf466d407b3d8233e0dfe54dbbd5eec1b6` | gpu: harden fence rollover, wire cancellation and GBIF scache readback | made from this repository's own e6b679160c2b; its three changes are here since then |
| `37f56ffd1d265638c18c86033bef32e457f9b0aa` | gpu: keep the culprit's connection after a hang | taken |
| `4bbec15cd05a6f990b9fc8fb7e82ceb931f47204` | gpu: mask CX_MISC_INT_0_MASK with 0 on slumber and restore bit31 on wake | taken |
| `0af88f3fde76d6f56577e65a18ea61378c9b9cf6` | gpu: serve gpu_abi.h from one small core and order work by surface | the core's rules, not gpu_abi.h: Piano keeps ABI 6 |
| `ded55b411fd74a49da267d9e32a6c55a30edd60b` | gpu: keep unmapped pages until the GPU no longer reaches them | behaviour only: here an unmap is refused, and the pages stay, whenever the GPU is not up (vmAccessBegin), so nothing had to be waited out |
| `cac8446c607b0e59d481254f277ac02660cfe1a3` | gpu: account for memory before it is handed out | row N39's (accounting) |
| `673f7aa5f67ea0596e97e59ce2321a4772587b26` | gpu: one view of a timeline per connection | not needed: Piano's clients share one fence sequence, not timelines of their own |
| `047a639278d5e9b2b7f8b56f3220bd0fafaf38f2` | gpu: tell the governor of jobs when the GPU gets them | taken |
| `ae82917abca79c7db9166788617493c37a12f90f` | gpu: only jobs that are sure to run hold others up | taken |
| `98b313985cb0a48eece29cef7a4e98c3c22866d2` | gpu: a program that hangs the GPU loses its other jobs too | superseded by 4cd6dacbcc50, not taken |
| `36f58d442ab08ef309bca43b0f0159d3625ff56c` | gpu: recover and sleep with two rings | taken |
| `2fadf2172ed4e25fd434c6df49229d4e129ddb00` | gpu: let the CP leave its ring after the clocks are paired | taken |
| `a0d964f39b6f92831e8b160e5161e81ffeb3bf82` | gpu: every program gets its share of the GPU, whatever another one runs | taken |
| `5ca2df502bffcb0a1819a04634dde0d76adffa60` | gpu: a workgroup may take five seconds | row 21's (A830Rings.h) |
| `12d6a760514a02b61c578e32b2fedfd3046a4dc9` | gpu: guard hang snapshot CP pipe and SMMU reads by power state | here already at 56486f53c |
| `757a6e4c649299b687058f41986e65d0aba957fa` | gpu: a program that quits costs no other program its work | taken |
| `2ae812f9f3a8dda68d0eb09ce31c2d97a6aeb5cb` | gpu: a hang takes the queue it was on, not the whole program | taken |
| `4cd6dacbcc50d372d4d5e208cdf5b3ada6054697` | gpu: keep sibling queues running after a hang | taken |

Not taken: the donor's user interface (`gpu_abi.h`, handles, value pages) and its Metal backend. Piano's clients name a queue by number and compare fences of one 32-bit sequence.
Behaviour reference only, nothing copied: Linux drm/msm `msm_gpu.c`, KGSL `adreno_hwsched.c` (GPL-2.0).
