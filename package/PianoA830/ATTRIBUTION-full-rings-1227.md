# Four-ring GPU preemption (full-rings-1227): attribution

Source: https://github.com/yzddmr6/onepluspad-2pro-macos, final tree `8ba1bacd308cd8c9f370867ffa0f331450a854c4`.
Licence of every donor file listed here: MIT (its `SPDX-License-Identifier` line), Copyright (c) 2026 yzddmr6 and contributors; the Adreno driver beneath it is NativeAdreno's (MIT, `LICENSE` in this directory). The headers of both are kept.

## Files

| Piano file (`package/PianoA830/adreno830/`) | donor path | what was taken and adapted | sha256 at `56486f53c` | sha256 now |
|---|---|---|---|---|
| `A830Rings.h` | `drivers/soc/gpu/Sm8750Gpu/adreno830/A830Rings.h` | the four rings, the election and the switch, taken whole; Piano's lock classes and wall-clock helpers (GpuPlatform.h, A830Sched.h), the ring counters per program returned to the submit object | `(new)` | `44ecd0536605fc2f0db6ab9802b854196f7fa4fddf724dc8d977bf045ea8415c` |
| `A830Rings.cpp` | `drivers/soc/gpu/Sm8750Gpu/adreno830/A830Rings.cpp` | as above; the switch's writes go through Piano's fenced register path | `(new)` | `e6f5cac81ecb6ab41ae5e0bf9d9e53f07cdd3cc36f06e5304c8afbd30be9c19d` |
| `GpuPlatform.h` | `drivers/soc/gpu/Sm8750Gpu/core/GpuPlatform.h` | only the two locks and the time helpers | `(new)` | `e52f26e0b841b724bffc70c30e0e679965b3b5b5f7cd5f4a6d7989003578e486` |
| `NativeAdrenoGpuContext.h` | `drivers/soc/gpu/Sm8750Gpu/adreno830/NativeAdrenoGpuContext.h` | one ring, memptrs page and context record per ring, the SMMU info page and the postamble in Piano's kernel address window | `cb0de650d65f36b3c7bc53dbb416b52b3589a182146ebbb766d00c76166161dc` | `2f65ebb04db437eac57dd8d825587d134cf61871bba5354f81da4abac72d525f` |
| `NativeAdrenoGpuContext.cpp` | `drivers/soc/gpu/Sm8750Gpu/adreno830/NativeAdrenoGpuContext.cpp` | as above | `9bfbffbfe43fbc5452f15a1816d219829b4ec0eb1887cd038bdd7a4ec041f112` | `b084ee75baaf0474f8d797de00a1d00078e0d1506f04abd96c7fd2365a8179b7` |
| `NativeAdrenoRing.h` | `drivers/soc/gpu/Sm8750Gpu/adreno830/NativeAdrenoRing.h` | the context, yield and marker packets, begin(), rest(), between(), the parked write pointer; Piano's stamps, timing slots and display epoch kept | `39d8c4221f5d034bde16162eee138a4e717cbd18618491db91fc11fc2812b91c` | `b63cc037bb7cfe0a4edd4133002e30728704280a43dfdd04b9a614da28ac4f4a` |
| `NativeAdrenoRing.cpp` | `drivers/soc/gpu/Sm8750Gpu/adreno830/NativeAdrenoRing.cpp` | as above | `2522dd4f3a1ba189316f6c87fc7051da5322936555b9d07132694446776f92ae` | `1d931d08bbc524979a6de80b475890183d07d4dd04e3c21aba22cd6c3fad7de3` |
| `NativeAdrenoSubmit.h` | `drivers/soc/gpu/Sm8750Gpu/core/GpuScheduler.h`, `drivers/soc/gpu/Sm8750Gpu/core/GpuDevice.h`, `drivers/soc/gpu/Sm8750Gpu/core/GpuTimeline.h` | jobs in line, their dependencies, one ring per program and the turns, under Piano's job slots, locks and ABI 6; rewind after a hang | `8edfba23d7482dfdc4e1b943f405434ac9e984b3106569d92d7177c299b419c8` | `213bbf993193436faf25748decb4ea4fc6b5f002a238dd64d94a436a3e8e9932` |
| `NativeAdrenoSubmit.cpp` | `drivers/soc/gpu/Sm8750Gpu/core/GpuScheduler.cpp`, `drivers/soc/gpu/Sm8750Gpu/core/GpuDevice.cpp` | as above | `be70e565e00b03e117c1aac9a4d6bbc56d5b8345e68080b8aa3014aa31e3bd27` | `f9a8ea1e8797ae1bde15927ae8725fabde46f4c6f7a028644b3cacae141c708c` |
| `NativeAdrenoFenceLine.h` | `drivers/soc/gpu/Sm8750Gpu/core/GpuTimeline.h` | row 22's: own table for the ABI's one 32-bit sequence; the donor's rule that a job's number on its ring is not the value its client waits for | `(new)` | `9f5538c7cde99ee55cbab50bec5bbe876796df72b086897681471e9ea670e33f` |
| `A830Cp.cpp` | `drivers/soc/gpu/Sm8750Gpu/adreno830/A830Cp.cpp` | the GMEM save of a switch in the hardware init, the first yield of the desktop's ring at the end of the CP start | `03d602d1e7371d49dc78af1151a639626b66f5e5397039ecdf569a6411326058` | `178222a84c69a669e7280426e987f1cb524363aad00603f754a9c5d85d09bf00` |
| `A830Cp.h` | `drivers/soc/gpu/Sm8750Gpu/adreno830/A830Cp.h` | the step's name | `07cb343a5716868a485f2955276ff053c06a2237f1af68d58eb36c44118317a3` | `3db12f8656714bb0bd72dc311c056f4715943f0f5601054e9d51b9dace100b12` |
| `A830Regs.h` | `drivers/soc/gpu/Sm8750Gpu/adreno830/A830Regs.h` | registers and packets of the switch (facts of Mesa's a8xx XML and Linux) | `e75204654357b7a532d399b046a3e4910016508b48b2c188d98c4d72fff87cf6` | `4e6165079c21fb4683594d30b72c1c45e613797be3b2d2742cff5bb19232b3bb` |
| `A830Smmu.cpp` | `drivers/soc/gpu/Sm8750Gpu/adreno830/A830Smmu.cpp`, `drivers/soc/gpu/Sm8750Gpu/adreno830/NativeAdrenoSmmuContext.cpp` | the translation root the CP puts back at a switch | `049c0005fd35e0e30b0cb975b1ab0942c50e749d2d5157177b92bf9249ccee1f` | `91af535e315a4e229fad9444746347b6a98d5869f55193489d92ea4332fc695c` |
| `A830Smmu.h` | `drivers/soc/gpu/Sm8750Gpu/adreno830/A830Smmu.h`, `drivers/soc/gpu/Sm8750Gpu/adreno830/NativeAdrenoSmmuContext.h` | as above | `8e885b963ae47fd1d860f865983543572365c32f9dc6dc8eaa63c78954686883` | `cb2b19b467c6724545ee21633b0b1f4c76b8ca0b06d8da1ec2af99b9a5950dc1` |
| `A830Fence.cpp` | `drivers/soc/gpu/Sm8750Gpu/adreno830/A830Fence.cpp` | every ring's number; a waiter looks at the rings itself when an interrupt was lost (with row 22) | `4f9d445e111d1d2e182f2086c8da18bdecc790fe1bb42907ddb67850f97ab443` | `f89ff2c349762dfac9f8a76643d0443087fb33e13101532aaca19b869cdf47e1` |
| `A830Fence.h` | `drivers/soc/gpu/Sm8750Gpu/adreno830/A830Fence.h` | as above | `f0207a30979078f41e8d3c630c3ddcd9fe2c346ea2b0e5c8bd707d818925d0c9` | `f3bcc0198765e6466c1b4940f5904c8123a5f3fe0affd12f56a246744e2d3043` |
| `A830Irq.cpp` | `drivers/soc/gpu/Sm8750Gpu/adreno830/A830Irq.cpp` | the interrupt of a finished switch | `61df4a6723e343854a23fd92ff4076036cc861e058547972ab4b05e318f6e2d6` | `991332fc0370e6ca56868f543252fc05c12fb1ff45102a7aa82246e8e653afa8` |
| `A830Irq.h` | `drivers/soc/gpu/Sm8750Gpu/adreno830/A830Irq.h` | as above | `830e2a95eb60e149ed5d0d83adefcfbcff6369469363a4f853e250f050dadb56` | `5a62c86293eed2a1fe9e4332424771242e3930e1f538471adaa677a0b8fd28da` |
| `A830PowerState.cpp` | `drivers/soc/gpu/Sm8750Gpu/adreno830/A830PowerState.cpp` | the CP starts empty rings, not one ring at a fence | `fdc83c104aa07b7ba0962085d1d02c04e91829bb3d6fe41a6d0305853c1240d8` | `6e10c6221f155011a98c20a9464c2b7e3ca19e8d55dcef0452944b1c49a1f128` |
| `A830PowerState.h` | `drivers/soc/gpu/Sm8750Gpu/adreno830/A830PowerState.h` | as above | `68a6dec0c1f4fb574adea5185c694bba73757d2977314e979999b1614e3bac66` | `25041d910df6eae1bc7f267c23f9ef108cd26b6e5436fc36f81d393dec3d104e` |
| `A830Recovery.cpp` | `drivers/soc/gpu/Sm8750Gpu/adreno830/A830Recovery.cpp` | row 22's: a hang is a CP that stands still, or a switch that is overdue | `69b3adb508bf1f13fc55ecf75c1b0dc759b622276323ee31cd9b0352a3f959d8` | `3ab456f3dcad715d5891aff1a913b1c682ffaaf35008c7d54e94a3d4a4a9ac0e` |
| `A830Recovery.h` | `drivers/soc/gpu/Sm8750Gpu/adreno830/A830Recovery.h` | as above | `baad39121c61cee9760378d4190e2a785be94c22ec7c8089ecbca18103bb27e6` | `68f51ecedfba47d8babddc2c1ecf940f94d53aba3f611b914644ac694e0e24a8` |
| `Adreno830Start.cpp` | `drivers/soc/gpu/Sm8750Gpu/adreno830/Adreno830Start.cpp`, `drivers/soc/gpu/Sm8750Gpu/adreno830/Adreno830Device.h` | the rings' buffers mapped and given to the CP, its interrupt, the rings' stop and start around a sleep, rest() after the self-test | `b656b40149bcca21a6af8274691b07262c77879989196d6bab77080f936a4cb8` | `def6ceeca0be6c3f3ef12da6ade3755c0d592b848bc2a994d04d4e514145a8ab` |
| `Adreno830Start.h` | `drivers/soc/gpu/Sm8750Gpu/adreno830/Adreno830Start.h` | as above | `1300d10228fa9ce9b63820d7233d5db338384c377a7de0ad61d4aed695cd959c` | `b1d7163e7ba52e18459cba2056c0ed97301f44f323b42c451489e36731e8edc3` |
| `tests/A830FakeCp.h` | `drivers/soc/gpu/tests/GpuRig.h` | the machine with four rings; an IB is its address, its tag stands for the commands | `(new)` | `6cbaac824dc9c863ca62ee3862d506b9a56ebc6fddc4c4896f4115175795b081` |
| `tests/SubmitRig.h` | `drivers/soc/gpu/tests/GpuRig.h` | the device around it, over Piano's submit object | `(new)` | `e92c7c7fb6c8ca9924c5fedde9d5ffd0552e8678deff4e56e47de830e0c6eabf` |
| `tests/test_a830rings.cpp` | `drivers/soc/gpu/tests/gpu-device.cpp` | the cases of switching() | `(new)` | `7e1bab7b10f25a980f57b42d4a7a84b31a11f257e33d09d9324c5f3f49d09d23` |
| `tests/test_preempt.cpp` | `drivers/soc/gpu/tests/gpu-device.cpp` | fairness, shares, desktop, awaited, across, asleep; own: the short job before the long dispatch's end, a lost interrupt, the cache barrier | `(new)` | `88e43989fbebcc932be41226d0d39ba83dd68df3aa3c4c8ad765fb8027abc11f` |
| `tests/test_isolation.cpp` | `drivers/soc/gpu/tests/gpu-device.cpp` | row 22's | `(new)` | `e1f9583112036be68300aa8f873ba84169bbc9545193882d975120bea1c86666` |
| `tests/test_a830cp.cpp` | `drivers/soc/gpu/Sm8750Gpu/adreno830/tests/test_a830cp.cpp` | the first yield and the model of when the CP may leave | `9ab304b21bcae973580f37616cd8aa30957eac269be3f9559034c48bd7382ac3` | `fc5e11b143878c7ab3fe28bed1c9fae8c7c53c6d77515fadeff97086c050c3b0` |
| `tests/test_a830irq.cpp` | `drivers/soc/gpu/Sm8750Gpu/adreno830/tests/test_a830irq.cpp` | the switch's interrupt | `188274cbbb47d5e2052d55cec7ec62c0efd0dc4c97918b684dc187f04f2961bc` | `f982721b04ec94aac0a9a9c237e55aad0ffdf5af8366f8b26517b4760fc6c066` |
| `tests/test_a830powerstate.cpp` | `drivers/soc/gpu/Sm8750Gpu/adreno830/tests/test_a830powerstate.cpp` | the CP start without a fence | `e86b81b2f3656ae4d337489f4e81fec13a6591137148011730f301d8222166df` | `2d3b863f8b2e0fa143eef5d7bfcf0923347d1c43abd9ce95b905548720242b8a` |

## Revisions

The final tree was taken; these are the commits that made it, in the donor's order.

| commit | subject |
|---|---|
| `702324a55e0b52dd2762257e888a44a260e7fc30` | gpu: attach the fence interrupt through the platform interrupt controller |
| `54e74a1701c963985996d5c29b119a047954f756` | gpu: add display-hold ticket tracker and per-process fence binding |
| `975b65bf466d407b3d8233e0dfe54dbbd5eec1b6` | gpu: harden fence rollover, wire cancellation and GBIF scache readback |
| `bf8be2257466d5e4fda7397f15ea78685550da9c` | gpu: expose read-only retired-fence memstore page to Turnip |
| `a14cd9971ed7f29378dc92b37cae6c3f57beeaf2` | gpu: import the Adreno 830 kernel driver from upstream |
| `f0a04ce2be68352b358e936efb2530e4da1f13dc` | gpu: build the Adreno 830 driver from the in-tree source |
| `de7fae77815a171e788e7d86ef7e1676caec7465` | gpu, metal: the interfaces of the native Metal driver |
| `0af88f3fde76d6f56577e65a18ea61378c9b9cf6` | gpu: serve gpu_abi.h from one small core and order work by surface |
| `fb8b4f713b2330165fc28669b2daf6ff75fc7105` | gpu: remove the interface of the old driver |
| `df90230892db03ea80a399a65ea51ae228a9e2ca` | gpu: pair the clocks by the counter that jobs write |
| `a646106e963671cc7af4bb0dc81e9158d43c51c9` | gpu: submit without waiting for pages, the sweeper or a wake |
| `673f7aa5f67ea0596e97e59ce2321a4772587b26` | gpu: one view of a timeline per connection |
| `047a639278d5e9b2b7f8b56f3220bd0fafaf38f2` | gpu: tell the governor of jobs when the GPU gets them |
| `ae82917abca79c7db9166788617493c37a12f90f` | gpu: only jobs that are sure to run hold others up |
| `98b313985cb0a48eece29cef7a4e98c3c22866d2` | gpu: a program that hangs the GPU loses its other jobs too |
| `73bc7f8e54421dad989219dae704a376ed019956` | gpu: the desktop's work goes first, other work one job at a time |
| `36ccd54cbf95214201bcbf854df371bafff8b50b` | gpu: two hardware rings and the switch between them |
| `19c12ee3e2acbd3283c2b4ced7d79657b587a40f` | gpu: put the desktop's jobs on a ring of their own |
| `5da7f91fac9ae70af74ccc9bdc9b4e1389a817fc` | gpu: let the desktop in between the command buffers of one job |
| `36f58d442ab08ef309bca43b0f0159d3625ff56c` | gpu: recover and sleep with two rings |
| `4ed267bfc65514c384e6f02a1fe332a98132e163` | gpu: do not hold other programs back for the desktop |
| `f49004e5106ee24789314ef8077bbf34009f5e54` | tests: calibrate the long dispatches at full clock |
| `bcaafbf08dd0f2b084041f6eb39f2107753de257` | gpu: the desktop is at work until its last job is done |
| `2fadf2172ed4e25fd434c6df49229d4e129ddb00` | gpu: let the CP leave its ring after the clocks are paired |
| `a0d964f39b6f92831e8b160e5161e81ffeb3bf82` | gpu: every program gets its share of the GPU, whatever another one runs |
| `827b3bfd2414ef8d0d15516428094ef0024d497c` | metal: the CP can leave a dispatch behind a barrier |
| `5ca2df502bffcb0a1819a04634dde0d76adffa60` | gpu: a workgroup may take five seconds |

Not taken: the donor's own user interface (`gpu_abi.h`, `core/GpuDevice` as a user client) and its Metal backend (`userland/metal/backend/adreno.h`): Piano keeps ABI 6. The command-buffer marks (`NativeAdrenoParamsBufferBegins`) carry what `gpu_abi.h` says about where a job begins a command buffer.
`827b3bfd24` (a dispatch behind a barrier) is a patch of Mesa on the desktop side: `tooling/metal/turnip-a830/mesa/0037-turnip-leave-a-dispatch-behind-a-barrier.patch` in the desktop tree.
Behaviour reference only, nothing copied: Linux drm/msm `a6xx_preempt.c`, `a8xx_preempt.c`, KGSL `adreno_gen8_preempt.c` (GPL-2.0).
