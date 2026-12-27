# GPU mailbox, slumber and CX wake (full-mailbox-1227): attribution

Source: https://github.com/yzddmr6/onepluspad-2pro-macos, final tree `8ba1bacd308cd8c9f370867ffa0f331450a854c4`.
Licence: MIT for the files below `drivers/soc/gpu/Sm8750Gpu/adreno830/`, BSD-2-Clause-Patent for `drivers/soc/gpu/Sm8750Gpu/board/` and `drivers/soc/gpu/tests/` (each file's `SPDX-License-Identifier` line). Copyright (c) 2026 yzddmr6 and contributors; the Adreno driver beneath it is NativeAdreno's (MIT). The headers of both are kept.

## Files

| Piano file (`package/PianoA830/`) | donor path | licence | what was taken and adapted | sha256 at `56486f53c` | sha256 now |
|---|---|---|---|---|---|
| `adreno830/NativeAdrenoPublish.cpp` | `drivers/soc/gpu/Sm8750Gpu/adreno830/NativeAdrenoPublish.cpp` | MIT | the doorbell server looks at the mailbox once more under the lock before it waits; the look without a ring is every 1000 ms | `fe32d4bcc4122dc57b55653454ff6339041238d2febe0084028059030cf9f4dd` | `c5bfb8ebf79126bce957d08d9a15e43883bc7f666cbb2b4466ab5d381537fe11` |
| `adreno830/A830PowerState.cpp` | `drivers/soc/gpu/Sm8750Gpu/adreno830/A830PowerState.cpp` | MIT | the zero vote of PREPARE_SLUMBER, CX_MISC_INT_0_MASK = 0 in S9, the gfx/gmxc votes around CX, the cold wake, the waits on events, the full slumber at run time; Piano keeps its suspend limit (`waitUs`), its interrupt gates at the controller and its qualification lease | `fdc83c104aa07b7ba0962085d1d02c04e91829bb3d6fe41a6d0305853c1240d8` | `64e6d042761a584025ec39ead725ef68db8a395f4f8eaf946fda7adb0840dc6b` |
| `adreno830/A830PowerState.h` | `drivers/soc/gpu/Sm8750Gpu/adreno830/A830PowerState.h` | MIT | as above | `68a6dec0c1f4fb574adea5185c694bba73757d2977314e979999b1614e3bac66` | `05c2546eb5f82347e1415d4bb6b572ef56a5ee079f57e14e39b88ea8c22ee9ec` |
| `adreno830/A830Irq.cpp` | `drivers/soc/gpu/Sm8750Gpu/adreno830/A830Irq.cpp` | MIT | the restored CX_MISC mask is read back | `61df4a6723e343854a23fd92ff4076036cc861e058547972ab4b05e318f6e2d6` | `984b65da4221f507c38485502acacce0a7644d837fa7f4c7610bbcd0c652236c` |
| `adreno830/A830Suspend.h` | `drivers/soc/gpu/Sm8750Gpu/adreno830/A830Suspend.h` | MIT | the reading of a CX wake (GDSC words, clocks, kept words) and its comparison with the last good one | `658e445cb95ea13d42f7dfde65a95318118cc7eaf7d7592e6349a11da81e1fce` | `7abec29ea3572bb3d0da585aa668b5940d093639c63be7227342a8019f5d3ee6` |
| `adreno830/A830Idle.h` | `drivers/soc/gpu/Sm8750Gpu/adreno830/A830Idle.h` | MIT | what the run-time slumber is | `d08050e6ef421225ac12e53d3f4dcebf203181f5b6c26bfb55f1fd990c423639` | `a48509dc1f90bae5f0d694c45bccb6ccc7ce293cd3f900c54e1df64e465b2433` |
| `adreno830/A830Regs.h` | `drivers/soc/gpu/Sm8750Gpu/adreno830/A830Regs.h` | MIT | the meaning of the CX_MISC mask bits | `e75204654357b7a532d399b046a3e4910016508b48b2c188d98c4d72fff87cf6` | `f5c78a2f9d2f368da79cfe4025adcd78f8c279c4a9580b00ed3616978e83b8fe` |
| `adreno830/A830Fence.cpp` | `drivers/soc/gpu/Sm8750Gpu/adreno830/A830Fence.cpp` | MIT | every fence interrupt tells the power state | `4f9d445e111d1d2e182f2086c8da18bdecc790fe1bb42907ddb67850f97ab443` | `d8fbe1e05a55dd0fa34b82dfa7cabe2714e45a6e032625b52394ae1fefb6316c` |
| `adreno830/A830Fence.h` | `drivers/soc/gpu/Sm8750Gpu/adreno830/A830Fence.h` | MIT | as above | `f0207a30979078f41e8d3c630c3ddcd9fe2c346ea2b0e5c8bd707d818925d0c9` | `40d6dd9b933681bd0c2a8b815792f42bd89fa398f29969b8f717efcfe3cdda68` |
| `adreno830/A830Gmu.cpp` | `drivers/soc/gpu/Sm8750Gpu/adreno830/A830Gmu.cpp` | MIT | the CX timer is seeded on every board | `8dc146ae4ab1a2c8c373c754661710ce02e8dded3772efa5b1161fe13aab1159` | `98f87a03ba63a9cb7993e9ce8a31399d168d3acc541b054a87a3a64a2b8e694f` |
| `adreno830/A830Gmu.h` | `drivers/soc/gpu/Sm8750Gpu/adreno830/A830Gmu.h` | MIT | as above | `f047d2fe47a72b319657d05d949049beedb842abf2d61dfdc95d14d0a1b9a812` | `847d249561ef2ac77ceaffd0d0974db00e5434d982a9263de88b2a526a2fa167` |
| `adreno830/NativeAdrenoKernelTime.cpp` | `drivers/soc/gpu/Sm8750Gpu/adreno830/NativeAdrenoKernelTime.cpp` | MIT | the counter behind the CX timer is CNTVCT_EL0 | `72337bda9fc6ee11ff3c93176ba555158ccae5cf1fd5742538bdd397e74fb318` | `38bdff12885a017707ea1716155588fb1fb975b40f44c65eb1a2d60501ecf17a` |
| `adreno830/NativeAdrenoKernelTime.h` | `drivers/soc/gpu/Sm8750Gpu/adreno830/NativeAdrenoKernelTime.h` | MIT | as above | `3d61449b0aeadd98eb7ba1f51c92e5dd7510dee92dd1859879c90bb9f6be300f` | `d6569d9c715504428c955ea59a702c4fa5819bc76128f57019632a81e1cb01de` |
| `adreno830/Adreno830Device.h` | `drivers/soc/gpu/Sm8750Gpu/adreno830/Adreno830Device.h` | MIT | `wait_until` | `23ca64e8830e698aae5bdaf4715f0e466018dff0eaffd3337cc3fb0dabe9ae4c` | `0a4699ad94b6ab7551748471677ea5114ee7ed812078c5dfa8616f3fb392620a` |
| `adreno830/Adreno830Start.cpp` | `drivers/soc/gpu/Sm8750Gpu/adreno830/Adreno830Start.cpp` | MIT | CX power-up and power-off with the supplies and clocks, the look whether CX kept its state, the QMP owner and the power state waiting on events | `b656b40149bcca21a6af8274691b07262c77879989196d6bab77080f936a4cb8` | `f2a3fb371f8ee3db0a8484d92ccf526a8b4dffc8d891cc75d48401234b878d99` |
| `adreno830/Adreno830Start.h` | `drivers/soc/gpu/Sm8750Gpu/adreno830/Adreno830Start.h` | MIT | the board hook for a CX wake | `1300d10228fa9ce9b63820d7233d5db338384c377a7de0ad61d4aed695cd959c` | `efdd36cee14e30c3873d64adf22fd51cfe5091112e071e33670430589a826791` |
| `adreno830/platform/sm8750/Sm8750GpuPower.c` | `drivers/soc/gpu/Sm8750Gpu/adreno830/platform/sm8750/Sm8750GpuPower.c` | MIT | CX up is CFG_GDSCR POWER_UP_COMPLETE, the RCGs park on XO, the readers of the wake; Piano keeps its test of both GX bits | `4d5f983f87f61b83015ebfa68c6349b46b085c8bb949cc2a636017dd9719b911` | `85c4a81fdd424da1d172e29cf24575209252fd56ef21343408fd85a54b40757e` |
| `adreno830/platform/sm8750/Sm8750GpuPower.h` | `drivers/soc/gpu/Sm8750Gpu/adreno830/platform/sm8750/Sm8750GpuPower.h` | MIT | as above | `f6388f22f981a1dec78a7a61e56d0312e419103ccf77d98d6019d50019db8467` | `347f09cce97deff415b01ee81c0a01411d5ee9085c95281084e95064cb29f693` |
| `adreno830/platform/sm8750/Sm8750Rpmh.c` | `drivers/soc/gpu/Sm8750Gpu/adreno830/platform/sm8750/Sm8750Rpmh.c` | MIT | the APPS votes for gfx.lvl and gmxc.lvl; sent through Piano's own TCS engine, which other drivers use too | `13979fb23cec11b00ab42c9ef3bffb080fc71c4178d7c7beb2d6e4509920397b` | `678c48cc2b54477364904b8673211dd28a75ac6df259846f677319ffb60f7317` |
| `adreno830/platform/sm8750/Sm8750Rpmh.h` | `drivers/soc/gpu/Sm8750Gpu/adreno830/platform/sm8750/Sm8750Rpmh.h` | MIT | as above | `153a701fc2c3d7d99bc05b50fa08326ec0b534862eb8c9bba29d7fcff400d20d` | `bbbe6d95c46bddc0bb59c2e6e0467cd623e4fd329b1130a5110fff685401df57` |
| `board/PianoA830.cpp` | `drivers/soc/gpu/Sm8750Gpu/board/Sm8750Gpu.cpp` | BSD-2-Clause-Patent | the wake's log line, the suspend's wait for the power state, the doorbell server's notes | `466e0c64dfdca278f45232297579f23330fe523aceef95389a7fe8174d0a1bec` | `952fc3f1d9362f587c3c0752e6437078abb6686b9a0f72bcdaff287ff4c5adf3` |
| `board/PianoGpuIdle.h` | `drivers/soc/gpu/Sm8750Gpu/board/Sm8750GpuIdle.h` | BSD-2-Clause-Patent | the doorbell server's look before its wait | `f07ddcd8cebda5d8f9cb26fcf2a4e3adda372814a65aa323fa4fd90ac25922ec` | `d9e2197fc4501f9da0e4efb2650391222c3ee52d43e6629a806ea88cd67bb78e` |
| `adreno830/tests/test_a830coldwake.cpp` | `drivers/soc/gpu/tests/gmu-cold-recovery.cpp` | BSD-2-Clause-Patent | the donor's test over Piano's power state, GMU and board interface | (new) | `a952856ab75e765f75873faacf910f9397fb05343e3770e022becad958c21985` |
| `adreno830/tests/test_a830cxirq.cpp` | `drivers/soc/gpu/tests/cx-interrupt.cpp` | BSD-2-Clause-Patent | as above | (new) | `0f37eee69c3df3c15e185b725c9ac566e86b4762264c864c11ab4060a261a33e` |
| `adreno830/tests/A830PowerFakes.h` | `drivers/soc/gpu/Sm8750Gpu/adreno830/tests/A830PowerFakes.h` | MIT | the event waits of the simulated clock | `782fbe6b2f247567245b520f82bd2726bd2859df1dd6aaba69d086bd174343be` | `d06007224608f1075485f23201c84d3ffb4711fa0c903d7d61706776dd91194a` |
| `adreno830/tests/test_a830powerstate.cpp` | `drivers/soc/gpu/Sm8750Gpu/adreno830/tests/test_a830powerstate.cpp` | MIT | the new order and votes | `e86b81b2f3656ae4d337489f4e81fec13a6591137148011730f301d8222166df` | `9bdacecbc1ac688dc53c657fbb08ddee3220d368f42eec44a025eaffca2eb243` |
| `adreno830/tests/test_a830gmu.cpp` | `drivers/soc/gpu/Sm8750Gpu/adreno830/tests/test_a830gmu.cpp` | MIT | the timer seed on every board | `25a5a3d6de10210e5b198b054bab35ade2cb2d9667e3839141b6f13803ebc231` | `0894d650884f04d68cd5974bf7bdd63c6fcdc83d739350bbd3ab13335049c595` |
| `adreno830/tests/test_sm8750_power.c` | `drivers/soc/gpu/Sm8750Gpu/adreno830/tests/test_sm8750_power.c` | MIT | CFG_GDSCR and the parked clocks | `f0ba8175b6f4a9a3af667b91818d4e371ec41ab2be067ffef75a36a902ab3cca` | `ff47986b61081e625b8f4279cd4b7adb2cfcb4666059171b5d6c7b57c4aab522` |
| `adreno830/tests/test_sm8750_rpmh.c` | `drivers/soc/gpu/Sm8750Gpu/adreno830/tests/test_sm8750_rpmh.c` | MIT | the gfx/gmxc votes | `84ec9344da61dc574c51f5ab4cc131426dd2b23795a6db0b14eb652d9271da8b` | `05a115d1cca0344a71aabb88b58289ee6bb76af0efbafa9f07492f61328db07c` |

Piano's own tests of the same behaviour: `board/tests/test-mailbox-poller.py` with `mailbox_poller_fixture.cpp.in`, and the new cases in `test_a830suspend.cpp`, `test_a830idle.cpp` and `test_start.cpp`.

## Revisions

| commit | subject | in Piano |
|---|---|---|
| `565b4f7bb1aa75affbc79dda39decf2fd03fded3` | gpu: cut Sm8750Gpu idle mailbox wakeups and fix doorbell race | taken |
| `4173cfa21b9114736ec9a2d055258f3e99e136fd` | drivers/gpu: send zero bw/freq vote in HFI PREPARE_SLUMBER | taken |
| `4bbec15cd05a6f990b9fc8fb7e82ceb931f47204` | gpu: mask CX_MISC_INT_0_MASK with 0 on slumber and restore bit31 on wake | taken |
| `a896d18d7c00aa472fc61e39a65484d957c4c803` | gpu: take the CX GDSC as on from CFG_GDSCR, as the stock driver does | taken |
| `2b03ccd0cae1c17b0cd06f4f0f82900470f50dae` | gpu: park the GPU clock sources on XO at power-off, as Linux does | taken |
| `81748de2d4bf82c560c1c42c1ead8b338f10c5d5` | gpu: read on wake whether CX kept its state, and rebuild cold if not | taken |
| `68e69da0f31233e8859206240b70e5f79d25b114` | gpu: name the CX GDSC's words in the wake's reading | taken |
| `1b0d25265032d7ef4efed37219e5b4d34e984176` | gpu: compare a wake's CX GDSC words with the last wake that powered up | taken |
| `7f8420f756b4c44e3824163ce033c9640d49eb0b` | gpu: name the CX GDSC's supplies and clocks in the wake's reading | taken |
| `d3bc7d88e6290648454c4522cffa1d5cb6b7393d` | gpu: read the CX GDSC's clocks before the power-up as well | taken |
| `3dba7a42c32bbfd1247532c78b1dbb07a1804fa5` | gpu: vote gfx and gmxc from APPS around the CX GDSC's power-up | taken, over Piano's TCS engine |
| `7a63b708e42d24e905c008a49a8495352573633a` | gpu: wait on events, not 1 ms polls | taken, without `waitStill` (the donor's VM alone uses it) |
| `fa2b5beb1f75eabf63c1abec5a3fb873ebf906de` | gpu: seed the CX timer with the counter the GMU's always-on one shows | taken |
| `eb1b431e32c25447433865afee4c18c893d9a5a3` | gpu, erhai: enable idle mode 2 with DDR floor 8 by default | the full slumber at run time; Piano's DDR floor stays the display's |
| `702324a55e0b52dd2762257e888a44a260e7fc30` | gpu: attach the fence interrupt through the platform interrupt controller | nothing copied: Piano's interrupts already go through the platform controller |
| `9a5218794c37aa86a9930fa99633ae0b53458cb2` | gpu: align wake boost with msm_devfreq and keep touchBoost deadlines | not taken: the donor's final governor (`bbe979e2`) has no wake boost; the governor is full-clock-1227's |
| `753e85895e8d831c025c6f7fc2563620f804012c` | gpu: keep the 660 MHz, 80 ms wake boost | not taken: as above |
| `c3391190f09efdf1c446eba3ae40856078dafc43` | gpu: this processor's CX, MX and DDR votes fall to the panel's at start | nothing copied: S10 already lowers the CX, MX and DDR votes |
| `ce14afb663b786d6b18aa0535eadba9586bfbf94` | gpu: drop the driver's own RPMh transaction engine | not taken: Piano's TCS engine serves the ADSP, the CPU and the CDSP too |
| `2fadf2172ed4e25fd434c6df49229d4e129ddb00` | gpu: let the CP leave its ring after the clocks are paired | in full-rings-1227 |
