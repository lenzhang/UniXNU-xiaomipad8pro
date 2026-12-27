# GPU mailbox, slumber and CX wake (full-mailbox-1227): attribution

Source: https://github.com/yzddmr6/onepluspad-2pro-macos, final tree `8ba1bacd308cd8c9f370867ffa0f331450a854c4`.
Licence: MIT for the files below `drivers/soc/gpu/Sm8750Gpu/adreno830/`, BSD-2-Clause-Patent for `drivers/soc/gpu/Sm8750Gpu/board/` and `drivers/soc/gpu/tests/` (each file's `SPDX-License-Identifier` line). Copyright (c) 2026 yzddmr6 and contributors; the Adreno driver beneath it is NativeAdreno's (MIT). The headers of both are kept.

## Files

| Piano file (`package/PianoA830/`) | donor path | licence | what was taken and adapted | sha256 at `56486f53c` | sha256 now |
|---|---|---|---|---|---|
| `adreno830/NativeAdrenoPublish.cpp` | `drivers/soc/gpu/Sm8750Gpu/adreno830/NativeAdrenoPublish.cpp` | MIT | the doorbell server looks at the mailbox once more under the lock before it waits; the look without a ring is every 1000 ms | `fe32d4bcc4122dc57b55653454ff6339041238d2febe0084028059030cf9f4dd` | `5452f8906c4b2970d7abad4521e582a337e7f42516c51e7cb7933ed548dc887d` |
| `adreno830/A830PowerState.cpp` | `drivers/soc/gpu/Sm8750Gpu/adreno830/A830PowerState.cpp` | MIT | the zero vote of PREPARE_SLUMBER, CX_MISC_INT_0_MASK = 0 in S9, the gfx/gmxc votes around CX, the cold wake, the waits on events, the full slumber at run time; Piano keeps its suspend limit (`waitUs`), its interrupt gates at the controller and its qualification lease | `fdc83c104aa07b7ba0962085d1d02c04e91829bb3d6fe41a6d0305853c1240d8` | `b389e0b69bad6e0a79d36669b13fbbe4fb43ea1a2f95a836db96b99cfc2e17f8` |
| `adreno830/A830PowerState.h` | `drivers/soc/gpu/Sm8750Gpu/adreno830/A830PowerState.h` | MIT | as above | `68a6dec0c1f4fb574adea5185c694bba73757d2977314e979999b1614e3bac66` | `d6077f3f3cfc714985ac3ad936bf8b934ca234d34ba5bcafae1b15409f55f73d` |
| `adreno830/A830Irq.cpp` | `drivers/soc/gpu/Sm8750Gpu/adreno830/A830Irq.cpp` | MIT | the restored CX_MISC mask is read back | `61df4a6723e343854a23fd92ff4076036cc861e058547972ab4b05e318f6e2d6` | `b7ec7b67acbd9f1165cdb9e7bc574df23a73f8f2b8fb1965360120c47d057177` |
| `adreno830/A830Suspend.h` | `drivers/soc/gpu/Sm8750Gpu/adreno830/A830Suspend.h` | MIT | the reading of a CX wake (GDSC words, clocks, kept words) and its comparison with the last good one | `658e445cb95ea13d42f7dfde65a95318118cc7eaf7d7592e6349a11da81e1fce` | `049f85c4d92f93cf063d4441fbc64c7ca34cdb7169ae66de351f99b5030d3430` |
| `adreno830/A830Idle.h` | `drivers/soc/gpu/Sm8750Gpu/adreno830/A830Idle.h` | MIT | what the run-time slumber is | `d08050e6ef421225ac12e53d3f4dcebf203181f5b6c26bfb55f1fd990c423639` | `912f4c2681694e29b1510fb2ca765c3b6a915afebecd30f77b28544d4404ece5` |
| `adreno830/A830Regs.h` | `drivers/soc/gpu/Sm8750Gpu/adreno830/A830Regs.h` | MIT | the meaning of the CX_MISC mask bits | `e75204654357b7a532d399b046a3e4910016508b48b2c188d98c4d72fff87cf6` | `b1cfd8a6e268b290b73bff3521949f8f0d730b8ae15b66c827191d58ab425912` |
| `adreno830/A830Fence.cpp` | `drivers/soc/gpu/Sm8750Gpu/adreno830/A830Fence.cpp` | MIT | every fence interrupt tells the power state | `4f9d445e111d1d2e182f2086c8da18bdecc790fe1bb42907ddb67850f97ab443` | `7f1662b2447bc332c211883abfcd21bbba502f8ca7ba581baa13e3ce0ce58fd2` |
| `adreno830/A830Fence.h` | `drivers/soc/gpu/Sm8750Gpu/adreno830/A830Fence.h` | MIT | as above | `f0207a30979078f41e8d3c630c3ddcd9fe2c346ea2b0e5c8bd707d818925d0c9` | `c919be6e18df167578279a21088bdc257609051dd8f08f7e723fff8ebff7dbdc` |
| `adreno830/A830Gmu.cpp` | `drivers/soc/gpu/Sm8750Gpu/adreno830/A830Gmu.cpp` | MIT | the CX timer is seeded on every board | `8dc146ae4ab1a2c8c373c754661710ce02e8dded3772efa5b1161fe13aab1159` | `98f87a03ba63a9cb7993e9ce8a31399d168d3acc541b054a87a3a64a2b8e694f` |
| `adreno830/A830Gmu.h` | `drivers/soc/gpu/Sm8750Gpu/adreno830/A830Gmu.h` | MIT | as above | `f047d2fe47a72b319657d05d949049beedb842abf2d61dfdc95d14d0a1b9a812` | `847d249561ef2ac77ceaffd0d0974db00e5434d982a9263de88b2a526a2fa167` |
| `adreno830/NativeAdrenoKernelTime.cpp` | `drivers/soc/gpu/Sm8750Gpu/adreno830/NativeAdrenoKernelTime.cpp` | MIT | the counter behind the CX timer is CNTVCT_EL0 | `72337bda9fc6ee11ff3c93176ba555158ccae5cf1fd5742538bdd397e74fb318` | `38bdff12885a017707ea1716155588fb1fb975b40f44c65eb1a2d60501ecf17a` |
| `adreno830/NativeAdrenoKernelTime.h` | `drivers/soc/gpu/Sm8750Gpu/adreno830/NativeAdrenoKernelTime.h` | MIT | as above | `3d61449b0aeadd98eb7ba1f51c92e5dd7510dee92dd1859879c90bb9f6be300f` | `d6569d9c715504428c955ea59a702c4fa5819bc76128f57019632a81e1cb01de` |
| `adreno830/Adreno830Device.h` | `drivers/soc/gpu/Sm8750Gpu/adreno830/Adreno830Device.h` | MIT | `wait_until` | `23ca64e8830e698aae5bdaf4715f0e466018dff0eaffd3337cc3fb0dabe9ae4c` | `0a4699ad94b6ab7551748471677ea5114ee7ed812078c5dfa8616f3fb392620a` |
| `adreno830/Adreno830Start.cpp` | `drivers/soc/gpu/Sm8750Gpu/adreno830/Adreno830Start.cpp` | MIT | CX power-up and power-off with the supplies and clocks, the look whether CX kept its state, the QMP owner and the power state waiting on events | `b656b40149bcca21a6af8274691b07262c77879989196d6bab77080f936a4cb8` | `53b83da53bcd1317897d7079cccb9c11e7afa63e34b44d45e34e697f353740ea` |
| `adreno830/Adreno830Start.h` | `drivers/soc/gpu/Sm8750Gpu/adreno830/Adreno830Start.h` | MIT | the board hook for a CX wake | `1300d10228fa9ce9b63820d7233d5db338384c377a7de0ad61d4aed695cd959c` | `52f526697540cd461d4f4c3f4747b091f3700527fe6ebb60467eb9ea1299254f` |
| `adreno830/platform/sm8750/Sm8750GpuPower.c` | `drivers/soc/gpu/Sm8750Gpu/adreno830/platform/sm8750/Sm8750GpuPower.c` | MIT | CX up is CFG_GDSCR POWER_UP_COMPLETE, the RCGs park on XO, the readers of the wake; Piano keeps its test of both GX bits | `4d5f983f87f61b83015ebfa68c6349b46b085c8bb949cc2a636017dd9719b911` | `85c4a81fdd424da1d172e29cf24575209252fd56ef21343408fd85a54b40757e` |
| `adreno830/platform/sm8750/Sm8750GpuPower.h` | `drivers/soc/gpu/Sm8750Gpu/adreno830/platform/sm8750/Sm8750GpuPower.h` | MIT | as above | `f6388f22f981a1dec78a7a61e56d0312e419103ccf77d98d6019d50019db8467` | `347f09cce97deff415b01ee81c0a01411d5ee9085c95281084e95064cb29f693` |
| `adreno830/platform/sm8750/Sm8750Rpmh.c` | `drivers/soc/gpu/Sm8750Gpu/adreno830/platform/sm8750/Sm8750Rpmh.c` | MIT | the APPS votes for gfx.lvl and gmxc.lvl; sent through Piano's own TCS engine, which other drivers use too | `13979fb23cec11b00ab42c9ef3bffb080fc71c4178d7c7beb2d6e4509920397b` | `9f0e94054447c1a905ea78c5734d9dc457871b7f6eb5707cfaa100cb75bbd65b` |
| `adreno830/platform/sm8750/Sm8750Rpmh.h` | `drivers/soc/gpu/Sm8750Gpu/adreno830/platform/sm8750/Sm8750Rpmh.h` | MIT | as above | `153a701fc2c3d7d99bc05b50fa08326ec0b534862eb8c9bba29d7fcff400d20d` | `1c4b35b61080da204086c20322abc9aa47a6b6debe48a239f64119c3c999ad95` |
| `board/PianoA830.cpp` | `drivers/soc/gpu/Sm8750Gpu/board/Sm8750Gpu.cpp` | BSD-2-Clause-Patent | the wake's log line, the suspend's wait for the power state, the doorbell server's notes | `466e0c64dfdca278f45232297579f23330fe523aceef95389a7fe8174d0a1bec` | `2b9e87b0b5291caf4e1e4e975b35d68fa04834631fd77c905f0da1d9320acaab` |
| `board/PianoGpuIdle.h` | `drivers/soc/gpu/Sm8750Gpu/board/Sm8750GpuIdle.h` | BSD-2-Clause-Patent | the doorbell server's look before its wait | `f07ddcd8cebda5d8f9cb26fcf2a4e3adda372814a65aa323fa4fd90ac25922ec` | `d9e2197fc4501f9da0e4efb2650391222c3ee52d43e6629a806ea88cd67bb78e` |
| `adreno830/tests/test_a830coldwake.cpp` | `drivers/soc/gpu/tests/gmu-cold-recovery.cpp` | BSD-2-Clause-Patent | the donor's test over Piano's power state, GMU and board interface | (new) | `c9f859a7eee9b969d06b2432a33cb5de678f29f8147047af9b74ad7e3f504196` |
| `adreno830/tests/test_a830cxirq.cpp` | `drivers/soc/gpu/tests/cx-interrupt.cpp` | BSD-2-Clause-Patent | as above | (new) | `0f37eee69c3df3c15e185b725c9ac566e86b4762264c864c11ab4060a261a33e` |
| `adreno830/tests/A830PowerFakes.h` | `drivers/soc/gpu/Sm8750Gpu/adreno830/tests/A830PowerFakes.h` | MIT | the event waits of the simulated clock | `782fbe6b2f247567245b520f82bd2726bd2859df1dd6aaba69d086bd174343be` | `8b23720da2133fc4b2c86f347c5d62a4d7ee87fc90a5bdbeed5eb40fb09d674f` |
| `adreno830/tests/test_a830powerstate.cpp` | `drivers/soc/gpu/Sm8750Gpu/adreno830/tests/test_a830powerstate.cpp` | MIT | the new order and votes | `e86b81b2f3656ae4d337489f4e81fec13a6591137148011730f301d8222166df` | `efc817483ef92d19449e83e0fc96ac80e9c75966404d775ad98141ca39e1ba17` |
| `adreno830/tests/test_a830gmu.cpp` | `drivers/soc/gpu/Sm8750Gpu/adreno830/tests/test_a830gmu.cpp` | MIT | the timer seed on every board | `25a5a3d6de10210e5b198b054bab35ade2cb2d9667e3839141b6f13803ebc231` | `0894d650884f04d68cd5974bf7bdd63c6fcdc83d739350bbd3ab13335049c595` |
| `adreno830/tests/test_sm8750_power.c` | `drivers/soc/gpu/Sm8750Gpu/adreno830/tests/test_sm8750_power.c` | MIT | CFG_GDSCR and the parked clocks | `f0ba8175b6f4a9a3af667b91818d4e371ec41ab2be067ffef75a36a902ab3cca` | `ff47986b61081e625b8f4279cd4b7adb2cfcb4666059171b5d6c7b57c4aab522` |
| `adreno830/tests/test_sm8750_rpmh.c` | `drivers/soc/gpu/Sm8750Gpu/adreno830/tests/test_sm8750_rpmh.c` | MIT | the gfx/gmxc votes | `84ec9344da61dc574c51f5ab4cc131426dd2b23795a6db0b14eb652d9271da8b` | `31a805dadeb8c9ba5a58e54248caea53a9d77d6a297ed975c7042bce4ede350f` |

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
