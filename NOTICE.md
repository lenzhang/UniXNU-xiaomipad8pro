# NOTICE

UniXNU-piano — native macOS 27 for the Xiaomi Pad 8 Pro (SM8750).

The code in this repository is GPL-2.0-or-later, Copyright (c) 2026 Leo
Zhang, unless a package's `LICENSE`, a file's SPDX header or an `UPSTREAM`
file says otherwise (see `LICENSE`). This notice lists every vendored or
derived part with its upstream repository, pinned commit and licence, and
every exception that keeps a permissive licence. Per-directory details
(what was taken, what was changed) live in each directory's `UPSTREAM`
file; upstream licence texts are carried beside the code they cover. The
standard texts for the licences named here are kept in `LICENSES/`
(`GPL-2.0-or-later.txt`, `GPL-2.0-only.txt`, `APSL-2.0.txt`, `MIT.txt`,
`BSD-2-Clause-Patent.txt`, `BSD-2-Clause.txt`, `BSD-3-Clause.txt`,
`CC0-1.0.txt`).

The GPU enhancement sources are maintained in [DirectMetal](https://github.com/lenzhang/DirectMetal), and the standalone inference engine and `llama.cpp` Hexagon integration live in [DirectInfer](https://github.com/lenzhang/DirectInfer). OS-level NPU (`tooling/native/npu/`) and FastRPC (`tooling/native/fastrpc/`) userland drivers live in this repository; paths prefixed by `DirectMetal/` below record original GPU userland attribution.

Owner decisions (2026-12-01): Droid-VM/macOS-DroidVM is the owner's own
project (Copyright (c) 2026 Leo Zhang), so every part derived from it —
including the files whose upstream commit did not declare licence terms
(`tooling/k27/` glue, `tooling/k273/systemos-shims/`,
`DirectMetal/turnip-a830/plugin/`) — is the owner's code; and the
repository's own code is relicensed to GPL-2.0-or-later for
v0.1.0-dp1 (strong copyleft: whoever distributes a modified version must
publish its source; the owner may dual-license). The macOS-DroidVM-derived
files keep their UniXNU-droidvm contributors attribution and follow the
same GPL-2.0-or-later terms.

## Exceptions that keep a permissive licence

- Piano session reporter, from `yzddmr6/onepluspad-2pro-macos` at
  `8ba1bacd308cd8c9f370867ffa0f331450a854c4`, copyright (c) 2026 yzddMr6 and
  contributors, BSD-2-Clause-Patent (`tooling/userland/state-reporter/LICENSE`).
  `image/bringup/erhai-state.sh` and `tests/image/test_state_reporter.py` became
  `tooling/userland/state-reporter/piano-state.pl` and
  `tooling/userland/state-reporter/test_state_reporter.py`. Revisions
  `57251ca69ae894fa94869aa5df09fa1905360bf7`,
  `dde337cc14a29c88355392b3c8c810784d0c9813`,
  `1d3ecf083a96f963ee833a0ec8e0ebc63daf996c`,
  `139cc09e576d7f177c87c20d1f088b9378cd30d9` and
  `b3cc783050adddcb01551703459627564d32957f`. The foreground watcher uses
  PianoHelper's startup and completion records and Piano's read-only reset
  evidence. The host fixtures exercise that task with synthetic reports.

- **Battery usage history on Piano (N22)**. Adapted from
  `yzddmr6/onepluspad-2pro-macos`, final tree
  `8ba1bacd308cd8c9f370867ffa0f331450a854c4`, BSD-2-Clause-Patent.
  Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
  See `tooling/userland/battery_history/LICENSE` and `UPSTREAM`.
  - `image/disabled-jobs` (two former entries from
    `fc83b45e7eafa1c785d87881a8370ae8b4d68cbd`, removed in
    `a5214df97c30a3f8647263793d6be8e6ced1a8a6`, with
    `image/disabled-jobs.license` from `eafb14c8c472b68987cfedef5d3aa38cdf8a05de`),
    `image/seed_settings.py` (`e41017e3236349c7870912f3503ccbf500838148`)
    and `image/project-links.sh` (`a5214df97c30a3f8647263793d6be8e6ced1a8a6`,
    `46288ee7ea4c0cc7259c56dc7d84f4b97cf900fb`,
    `7e91e2a7e05e0a7e426c2cd835a522e1a3b653d9`) map to
    `tooling/userland/battery_history/{retired-jobs,seed.py,piano-battery-history.sh}`,
    `tooling/k27/build-desktop-images.sh`, `tooling/userland/stage.py` and
    `tooling/userland/startup-jobs/tasks.h`. Restore the power log jobs in copied seeds and retire
    inherited system overrides once through launchd on retained Data.
  - `drivers/soc/power/AppleSMCBridge.cpp`, `drivers/soc/power/AppleSMCBridge.h`,
    `drivers/soc/power/SmcChargeLimit.h` and `drivers/soc/power/tests/smc.cpp`
    (`7f7a2c92dd990a89c26da10727a86767869d284c`,
    `721bf5596bfd1a11ff98d55ec6244d4c886cf708`,
    `7c40bbe96f74dff9dc4e0356670258a181b3ed81`) map to
    `package/PianoPolicy/AppleSmc.cpp`, `package/PianoPolicy/Smc.h`,
    `package/PianoPolicy/tests/` and `tooling/userland/battery_history/history_host.cpp.in`. Reuse Piano's class, client types,
    permissions and charge interface. Adapt the empty enumeration response
    and wire tests to its inline buffers and battery publisher.

- `patches/` and `firmware/patches/` (our patch series for the UniXNU
  kernel trees, EDK2/Mu-Silicium and DarwinBoot) stay BSD-2-Clause-Patent:
  they are meant to stay upstreamable to those BSD-licensed trees and are
  compiled into the firmware image and kernel the user builds from them
  (`patches/LICENSE`, `firmware/LICENSE`).
- `firmware/selector/` and `firmware/bootmenu/` stay BSD-2-Clause-Patent:
  they are compiled into the UniXNU/EDK2 firmware image (a BSD-only build)
  (`firmware/LICENSE`).
- `prebuilt/mac/` holds binaries made from this repository's own sources and nothing of Apple's: shader
  libraries from `DirectMetal/direct-a830/` (MIT) and the camera extension from
  `tooling/camera/extension/` (its `NOTICE` and `LICENSE.antibanding` apply to the binary too).
- `dts/piano.dts` keeps its BSD-3-Clause header: it is written for
  UniXNU's `devicetree.generate`.
- The turnip-a830 Mesa patch series (`DirectMetal/turnip-a830/mesa/`) is
  meant for upstream Mesa and stays MIT like Mesa; the vendored frontend
  (`turnip-a830/frontend/`) and the NativeAdreno ABI glue
  (`NativeAdrenoABICompat.h`) are MIT.
  The Piano presentation and transient attachment patches retain the
  frontend's MIT licence (Copyright (c) 2026 NativeMetal contributors,
  Copyright (c) 2026, Leo Zhang). The host fixtures under
  `turnip-a830/frontend/tests/` are GPL-2.0-or-later and use
  `package/NativeGopDisplay/GopCompose.h`.
- `package/PianoCdsp/` and `package/PianoFastrpc/` retain their
  BSD-2-Clause-Patent headers. The inline payload transfers and their
  transport tests are original UniXNU-piano work under that licence.
  The FastRPC userland port retains
  BSD-3-Clause for the Qualcomm headers and BSD-2-Clause-Patent for
  the Darwin implementation and build glue.
- Mixed-provenance packages whose licences carry third-party copyright
  claims stay BSD-2-Clause-Patent entirely: `PianoA830` (board glue
  derived from UniXNU-Pagani and macOS-DroidVM), `PianoVideo` (with the
  UniXNU-sheng FatVolume/QcomMdt files taken through PianoPower), and
  `PianoVideo/vt/` (the UniXNU-droidvm-piano DEC1745 carve-out).
- The UniXNU-family vendored packages stay BSD-2-Clause-Patent:
  `PianoBluetooth` (QcaBluetooth's `QbtTty.c`), `PianoKeyboard`
  (UniXNU-sheng `Wn8030`), `PianoPower` (SM8550 `Qcom*` copies),
  `PianoSensors` (UniXNU-Pagani drivers), `PianoTouch` (NativeGeniSpi),
  `PianoWifi` (the SM8550/WCN7850 path), `NativeRamBlock`, `NativeUfs`,
  `AppleKeyStoreState`, `SoftwareAES` and `tooling/bootimg/darwinboot/`
  (DarwinBoot's `packed_ramdisk.py` verbatim).
- `PianoMicNS` own code is GPL-2.0-or-later, but `PianoMicNS.c` keeps its
  BSD-2-Clause-Patent header (the UniXNU-sheng AudioServerPlugIn
  skeleton, UniXNU contributors) and `third_party/rnnoise/` keeps
  BSD-3-Clause.
- `data/*/`, `data/usb-xhci/`: the register tables (`*.tbl`) derived from
  the pinned Linux GPL-2.0 reference keep their GPL-2.0-only terms
  (`data/LICENSE`); the metadata files are the repository's own.
- `third_party/irext/` stays MIT; the Flipper-IRDB artifacts stay
  CC0-1.0 (`tooling/ir/licences/ATTRIBUTION.md`).
- `third_party/piano-goodix/` stays BSD-3-Clause / BSD-3-Clause-Clear
  (`third_party/piano-goodix/LICENSE`, `BSD-3-Clause-Clear.txt`);
  `third_party/qcbor/` stays BSD-3-Clause (`third_party/qcbor/LICENSE`).

## Vendored and derived directories

Every directory with an `UPSTREAM` provenance file:

| Directory | Licence | Upstream (pinned commit) |
|---|---|---|
| `package/ARMPlatformStandIn/` | GPL-2.0-or-later | Droid-VM/macOS-DroidVM `11ac316b789d81fc9f734e15645456f536c05141` (`ARMPlatformStandIn.cpp` but for its comment; the stand-in keys files are our own) |
| `package/ARMPlatformStandIn/ScalerStandIn.cpp`, `package/ARMPlatformStandIn/ScalerFixedPoint.h` | BSD-2-Clause-Patent | yzddmr6/onepluspad-2pro-macos `4f80465c44b2d36bcfda9453594b95dfd8abae17` |
| `package/AppleKeyStoreState/` | BSD-2-Clause-Patent | UniXNU/AppleKeyStoreState `58e5461ed3b751e4c91426b72d8686419abe9550`; bag, lock, password and configuration calls and host doubles adapted from yzddmr6/onepluspad-2pro-macos `8ba1bacd308cd8c9f370867ffa0f331450a854c4` `drivers/common/platform/KeyStoreStandIn.cpp` and `KeyStoreHostFixture.h`, Copyright (c) 2026 yzddMr6 and contributors; software SecureToken, reference keys and their access rules (`KeyStoreFileVault.h`, `KeyStoreAcm.h`, `KeyStoreRefKey.h`, `KeyStoreSecret.h`) adapted from the same file, one row per imported commit in `package/AppleKeyStoreState/NOTICE.full-keys-1227.md` |
| package/PianoDp/DpAuxEngine.cpp and DpEdid.h | BSD-2-Clause-Patent portions | yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4 drivers/soc/dp/{DpHotplug,DpEdid,DpOutput}.h adapted. |
| `firmware/bootmenu/touch/` | BSD-2-Clause-Patent | yzddmr6/onepluspad-2pro-macos `8ba1bacd308cd8c9f370867ffa0f331450a854c4`, touch SPI timing, NT36536 protocol and boot manager touch, adapted to Piano; files in its `UPSTREAM` |
| `package/NativeGopDisplay/GopScale.h` | BSD-2-Clause-Patent | yzddmr6/onepluspad-2pro-macos `8ba1bacd308cd8c9f370867ffa0f331450a854c4`, `drivers/soc/display/NativeGopDisplay/GopScale.h`, Copyright (c) 2026 yzddMr6 and contributors, adapted; `LICENSE.GopScale` |
| `DirectMetal/direct-a830/service/DirectTargetPlugin.cpp` and the compiler flags and feature profile in `DirectMetal/c179/direct/DirectCompilerService.inc` | BSD-2-Clause-Patent portions | yzddmr6/onepluspad-2pro-macos `8ba1bacd308cd8c9f370867ffa0f331450a854c4`, `userland/metal/compiler/plugin.cpp`, `userland/metal/shader_abi.h` and `userland/metal/driver/Capabilities.mm`, Copyright (c) 2026 yzddMr6 and contributors, adapted; `DirectMetal/direct-a830/service/UPSTREAM` and `LICENSE.DirectTargetPlugin` |
| `DirectMetal/direct-a830/{tex/VideoFormats.hpp,tex/DirectTextureDescriptors.cpp,tests/slim-service/metal-host.mm}`, `DirectMetal/c179/direct/{DirectCompanion.inc,DirectMetal.inc,DirectCompilerService.inc,cases/244-texture-buffer-views.inc}` | BSD-2-Clause-Patent portions, Copyright (c) 2026 yzddMr6 and contributors. All rights reserved. See `DirectMetal/direct-a830/LICENSE.op-metal-1228` and `DirectMetal/direct-a830/UPSTREAM.op-metal-1228`. | yzddmr6/onepluspad-2pro-macos `b3a3e7f574ee5a0e200c50de2fc00ad4a592e0e9` (RenderBox surfaces), `8deeb7b07586352d0614b7366157b4e4a3360a8d` (views of texture buffers), `e5a391e738eb73117f4282daf35fcb89b33dca5e` (compiler processes), adapted to Direct's own engine. |
| `DirectMetal/direct-a830/mesa-ir3/0040-ir3-Keep-liveness-and-next-uses-only-for-what-is-liv.patch` | MIT | yzddmr6/onepluspad-2pro-macos `da8ffdfff1355c124cb06be4386c889e25e6299f`, `userland/metal/mesa/0056`, unchanged; author in its header |
| `DirectMetal/direct-a830/render/DirectLrzPlan.hpp`, `render/DirectRenderEngine.cpp` (LRZ writes stop at a blended draw) | MIT, rule only | Mesa `src/freedreno/vulkan/tu_lrz.cc` (`tu_lrz_disable_write_for_rp`) and yzddmr6/onepluspad-2pro-macos `98cfb0562754f595298dd245e1140a726c332296`; own implementation |
| `package/PianoDpu/DpuScaleFilter.h` | BSD-2-Clause-Patent | yzddmr6/onepluspad-2pro-macos `f54fbf6c57a8`, `drivers/soc/display/Sm8750Dpu/DpuScale.h`, Copyright (c) 2026 yzddMr6 and contributors, sampling adapted; filter coefficients computed from a published formula, not the vendor's; `package/PianoDpu/LICENSE.full-suspendpanel-1227` |
| `package/PianoDpu/DpuSmmu.h` and `DpuFlip.h`, SMMU fault accounting | GPL-2.0-or-later, mechanism from BSD-2-Clause-Patent | yzddmr6/onepluspad-2pro-macos `1169f7094c068780922c86bd37dfdd2f60ec0ecf` and `c7efd7cf8c7ebcf799753479950b35c6cbeeb72d`, Copyright (c) 2026 yzddMr6 and contributors |
| `package/PianoDpu/DpuSmmu.h` (`invalidateLeaves`: one `TLBIALL` for a panel window, stage 2 by IPA) | GPL-2.0-or-later | pull request #33 of lenzhang/UniXNU-xiaomipad8pro by opufaperuxu06-a11y (`e614f257de`, `80584cbced`), adapted: no switch, both outputs |
| `package/PianoA830/adreno830/NativeAdrenoPublish.cpp` (a display lease's order of locks) and `tests/test_leaserace.cpp`, `tests/A830FakeCp.h` (fence store) | MIT; `test_leaserace.cpp` GPL-2.0-or-later | pull request #33 of lenzhang/UniXNU-xiaomipad8pro by opufaperuxu06-a11y (`6546e33aa5`, `d9b80dc865`), adapted: no switch, the lease first and one question after it |
| `package/NativeGopDisplay/NativeGopDisplay.cpp` and `GopCompose.h` (the pointer's plane moves while the CPU composes a frame), `tests/full_cursor_gate.inc`, `tests/test_gop_cursor_path.py`, `tests/scaled_desktop_cases.h` and `tests/scaled_desktop_fixture.h` (their cases for it) | GPL-2.0-or-later; `test_gop_cursor_path.py` BSD-2-Clause-Patent | pull request #36 of lenzhang/UniXNU-xiaomipad8pro by opufaperuxu06-a11y (`abf113d527`), adapted: no switch, the plane stays at the handoff instead of a second composition |
| `package/PianoDpu/DpuModeSwitch.h`, `DpuModes.h`, `DpuRefresh.h` (the timing shadow's place, `INTF_CONFIG2` bits 24 and 28, the line of `INTF_PROG_DR_START`, the shadow cleared after the latch) | GPL-2.0-or-later, mechanism from BSD-2-Clause-Patent | yzddmr6/onepluspad-2pro-macos `8ed68e31`, `drivers/soc/display/Sm8750Dpu/DpuTiming.h` (`b3565354a03c48b915dce9fc6b4e486de4445f5e`), Copyright (c) 2026 yzddMr6 and contributors; own implementation, details in `package/PianoDpu/UPSTREAM.display-1228` |
| `package/NativeGopDisplay/` | GPL-2.0-or-later | Droid-VM/macOS-DroidVM `11ac316b789d81fc9f734e15645456f536c05141` (`DroidVMDisplay.cpp`) |
| `package/NativeGopDisplay/GopSwapAccounting.h`, `tests/swap_accounting*` and display accounting hooks | GPL-2.0-or-later | UniXNU-piano original work (W-214, W-208) |
| `package/NativeGopDisplay/GopRefresh.h` (`fenceDeadlineAbs`, `setsGpuClock`) and the frame election and report of `NativeGopDisplay.cpp` (`litHz`, `beginFrame`, `endFrame`), `package/include/PianoGpuFrame.h` | BSD-2-Clause-Patent portions, Copyright (c) 2026 yzddMr6 and contributors | yzddmr6/onepluspad-2pro-macos `8ba1bacd308cd8c9f370867ffa0f331450a854c4` `drivers/soc/display/NativeGopDisplay/{GopRefresh.h,NativeGopDisplay.cpp}` and `drivers/soc/gpu/GpuFrame.h` (`83c80ab8e9744316909870f40e8de4b69eb6038a`, `f0f342799395c917209fce866401364d3ed64c01`, `bbe979e29e6739e7618220b397d519290103bc3f`), adapted: the display's own fence wait stays, the frame is reported after it |
| `package/NativeGopDisplay/NativeGopDisplay.cpp` (`IOMFBSupportsICC` published as false) | BSD-2-Clause-Patent, Copyright (c) 2026 yzddMr6 and contributors | yzddmr6/onepluspad-2pro-macos `01f0001a6caec8b804509ea27a3387f663498226` `drivers/soc/display/NativeGopDisplay/NativeGopDisplay.cpp`, by wuyi-levard: the key and its default in QuartzCore |
| `package/NativeGopDisplay/GopFrameTrace.h` | BSD-2-Clause-Patent, Copyright (c) 2026 yzddMr6 and contributors | yzddmr6/onepluspad-2pro-macos `8ba1bacd308cd8c9f370867ffa0f331450a854c4` `drivers/soc/display/NativeGopDisplay/NativeGopDisplay.cpp` (which presentations are new frames, the pointer apart, the outputs apart); revisions `c10c805b390476d67ac9c52683b7edcd138527bd`, `3be4fafee65f7db8028a54941e79cd1db28661ae`, `3fe39c5969a990f0136e6fe93811991ce4d9c4d2`, `9616126463657b1fa1755f73fc35f831f38789ee`, `e0bc42e5d4f822e2d81f49966401d737a5ec0e44`, `f56aed548fee299276106b0d89a51f53265ce8a3`. Adapted to Piano's jobs and pointer plane. |
| `package/include/PianoFrameTrace.h` and the frame timeline's trace points in `package/PianoA830/` and `package/NativeGopDisplay/` | BSD-2-Clause-Patent, Copyright (c) 2026 yzddMr6 and contributors | yzddmr6/onepluspad-2pro-macos `8ba1bacd308cd8c9f370867ffa0f331450a854c4` `drivers/soc/frametrace/FrameTrace.h`, `drivers/soc/gpu/Sm8750Gpu/`, `drivers/soc/display/NativeGopDisplay/`; revisions `c10c805b390476d67ac9c52683b7edcd138527bd`, `54e74a1701c963985996d5c29b119a047954f756`, `3be4fafee65f7db8028a54941e79cd1db28661ae`, `0af6ae3fe31cc3fbcfb8051e944fed0ece369783`, `f4a63e25a1f74c6737e35157927f9704c860f547`. Names, the time of a late event, and the display holds of `GopDisplayHold.h` (kinds 26 and 27) adapted. See `tooling/benchmarks/FRAME-TRACE.UPSTREAM`. |
| `package/NativeRamBlock/` | BSD-2-Clause-Patent | Droid-VM/UniXNU `2e61915` (`drivers/NativeRamBlock`) |
| `package/NativeRamBlock/StagePool.h`, `SplitDirect.h` (stage lending) and `VolatilePool.h` (budget); idle memory in `package/PianoCamera`, `package/PianoVideo` and `package/PianoA830/adreno830` | BSD-2-Clause-Patent portions; MIT for the GPU's | yzddmr6/onepluspad-2pro-macos, Copyright (c) 2026 yzddmr6 and contributors: `d8d0ec452de7340a68c874816431e26f5aea784d`, `d9b4897ea4decca2a1da4f12183deb075480272f`, `55d9cce58cab441aa483c59af2f2514717d66b1f` (`drivers/common/ramblock/NativeRamBlock.cpp`), `7e93a92cffc99a3d87b4ca94a67f4aef2ca9ae13` (`drivers/soc/camera`), `048037bee69758f7178901d96080e6ee67d3c6a7` (`drivers/soc/video/Sm8750Video.cpp`), `bcad1b02565f74cd5fadb0d6820e4971c113016a` and `980a235be2d7aead2b41c31e1ddccb0ecab1e97c` (`drivers/soc/gpu`), adapted. Per file in `package/NOTICE-idle-resident.md` and each package's `UPSTREAM` |
| `package/NativeUfsWrite/` | BSD-2-Clause-Patent | UniXNU-piano `d19df5865` (`NativeUfsSharedBlock`), private write snapshot and host tests, Copyright (c) 2026 Leo Zhang. Uses the NativeUfs transport and model. |
| `package/NativeSoftGpu/` | GPL-2.0-or-later | Droid-VM/macOS-DroidVM `11ac316b789d81fc9f734e15645456f536c05141` (`DroidVMGpuKext.cpp`) |
| `package/NativeSoftMetal/` | GPL-2.0-or-later | Droid-VM/macOS-DroidVM `11ac316b789d81fc9f734e15645456f536c05141` (`NativeAdrenoMetalPlugin.mm`) |
| `package/NativeUfs/` | BSD-2-Clause-Patent | UniXNU-Odin3 `6d58c09` (`modules/Pagani/drivers/NativeUfs`) + UniXNU/ShengUfs `b11de87c234cf4b8f80a8160fb15e6f37a8e5d0c` |
| `package/NativeUfs/RootRpmb.h` (W-434) | BSD-2-Clause, Copyright (c) 2026, blu-sharky | UniXNU/ShengUfs `d9cdb02c` `RootCommands.h` (`hostRpmbInfo`, `hostRpmbTransfer`), adapted: read only |
| `package/NativeUfs/RootRecover.h` (`kAhitDefaultMs`, `hostAhitBringUp`, the stop rule; W-650) | BSD-2-Clause-Patent, Copyright (c) 2026 OPPO Pad Mini (OPD2515) Native macOS Port contributors | GuangYiDing/OPPO-Pad-Mini-macOS-Release PR #554, design reference (the 100 ms, the stop after the first failure); no source taken |
| `package/NativeUfs/UfsCoreReset.h` and the host reset of `RootRecover.h` (W-671) | BSD-2-Clause-Patent, our own code | Linux `d9d5ae101a165f681bc870ee54938ac351a16634` (`ufshcd.c`, `ufs-qcom.c`, `phy-qcom-qmp-ufs.c`, `gcc-sm8750.c`, `pinctrl-sm8750.c`; GPL-2.0), as the specification only: order of steps, register offsets, delays; no source taken |
| `package/NativeUfs/` (`SmmuAsid.h`, `SmmuTakeover.h`, `configureStorageStream`, `ufsDmaWmb`, `ufsDmaRmb` and the barriers of `RootCommands.h`; `tests/SmmuTakeover.cpp`, `tests/CoherentDma.cpp`) | BSD-2-Clause-Patent, Copyright (c) 2026 yzddMr6 and contributors | yzddmr6/onepluspad-2pro-macos `a1ee0762eba612e5efb32af146b3ac67b8b68ba9` (`drivers/common/smmu/SmmuAsid.h`, `drivers/soc/ufs/SmmuTakeover.h`, `drivers/soc/ufs/tests/smmu_takeover.cpp`) and `21140f70a4fe0f8a0c559c88b2d87a7b43c229b1` (`drivers/soc/ufs/{NativeUfs.cpp,RootCommands.h,SmmuTakeover.h}`, `drivers/soc/ufs/tests/coherent_dma.cpp`), adapted: not-global leaves and bank ASIDs from `package/include/PianoSmmuLeaf.h`, the register sequence as a template the host tests run, Piano's recovery and power paths; the bank's sequence originally xuqian-git/UniXNU-erhai `c18858bb442308cd6ed5dcf8539fb82e8ecb8fb1` `drivers/NativeUfs/{SmmuTakeover.h,NativeUfs.cpp}`. Per file in `package/NativeUfs/UPSTREAM.n37-coherent-dma` |
| `package/PianoA830/` (board glue) | BSD-2-Clause-Patent | our own glue around the vendored parts below (mixed provenance: board files derived from UniXNU-Pagani and macOS-DroidVM) |
| `package/PianoA830/adreno830/{A830Dcvs.cpp,A830Dcvs.h}` and `tests/test_a830dcvs.cpp` | MIT, Copyright (c) 2026 NativeAdreno contributors and Snapdragon8Elite-Hackintosh contributors. | [Snapdragon8Elite-Hackintosh](https://github.com/mccding/Snapdragon8Elite-Hackintosh) tree `7e83fa0`, `drivers/PianoA830/adreno830/{A830Dcvs.cpp,A830Dcvs.h}` (commit `ab5a122`, 2026-12-21): event-driven input boost/pre-wake (`noteInput`, `piano-gpu-boost` param1 = 0 counted as input, no 16 ms touch poll on the native path). See `package/PianoA830/NOTICE`. |
| `package/PianoA830/adreno830/` | MIT | Shad0w23333/Adreno830 `1a1321056ffc5428ae925f4680093718b46ca7c2` (137 files byte-equal; GPL drivers read as the specification only, nothing copied) |
| `package/PianoA830/adreno830/` (four-ring GPU preemption: `A830Rings`, `GpuPlatform.h`, and parts of `NativeAdrenoRing`, `NativeAdrenoSubmit`, `NativeAdrenoFenceLine.h`, `NativeAdrenoGpuContext`, `A830Cp`, `A830Regs.h`, `A830Irq`, `A830Fence`, `A830Recovery`, `A830PowerState`, `A830Smmu`, `Adreno830Start` and their tests) | MIT | yzddmr6/onepluspad-2pro-macos `8ba1bacd308cd8c9f370867ffa0f331450a854c4`, `drivers/soc/gpu/Sm8750Gpu/{adreno830,core}/` and `drivers/soc/gpu/tests/`; adapted to Piano's locks, address window, job slots and ABI 6. Each file's donor path, all 27 imported revisions with full commits and the sha256 before and after: `package/PianoA830/ATTRIBUTION-full-rings-1227.md` |
| `package/PianoA830/adreno830/` (queue-local recovery: `A830Recovery.*`, `A830Fence.*`, `NativeAdrenoSubmit.*`, `NativeAdrenoFenceLine.h`, `NativeAdrenoPublish.*`, `NativeAdrenoUserClient.*`, `A830PowerState.cpp`, `A830Irq.cpp`, tests) | MIT | yzddmr6/onepluspad-2pro-macos `8ba1bacd308cd8c9f370867ffa0f331450a854c4` (`drivers/soc/gpu/Sm8750Gpu/adreno830`, `drivers/soc/gpu/Sm8750Gpu/core`, `drivers/soc/gpu/tests`; adapted to Piano's ABI 6, job slots and publish shell; every file, revision and change in `package/PianoA830/ATTRIBUTION-full-isolate-1227.md`) |
| `DirectMetal/direct-a830/pm4.cpp`, `GpuTiming.cpp` (the `CP_WAIT_FOR_ME` behind a dispatch barrier) | MIT, rule and measurement only | yzddmr6/onepluspad-2pro-macos `8ba1bacd308cd8c9f370867ffa0f331450a854c4`, Copyright (c) 2026 yzddmr6 and contributors, Mesa patch 0024 (commit `827b3bfd2414ef8d0d15516428094ef0024d497c`); no line copied |
| `DirectMetal/turnip-a830/mesa/0039-turnip-darwin-command-buffer-marks.patch` | MIT AND BSD-2-Clause-Patent | yzddmr6/onepluspad-2pro-macos `8ba1bacd308cd8c9f370867ffa0f331450a854c4`, `submit_add_entries` and `end_of_job` of `userland/metal/backend/tu_knl_darwin.cc` (BSD-2-Clause-Patent; revisions `5da7f91fac9ae70af74ccc9bdc9b4e1389a817fc` and `a0d964f39b6f92831e8b160e5161e81ffeb3bf82`), Copyright (c) 2026 yzddmr6 and contributors |
| `DirectMetal/turnip-a830/mesa/0040-turnip-leave-a-dispatch-behind-a-barrier.patch` | MIT | yzddmr6/onepluspad-2pro-macos `827b3bfd2414ef8d0d15516428094ef0024d497c`, `userland/metal/mesa/0024-tu-Let-the-CP-leave-a-dispatch-that-follows-a-barrie.patch`; its two hunks moved to this Mesa |
| `package/PianoA830/adreno830/` GPU memory under many windows (`NativeAdrenoGpuBudget.h`, `NativeAdrenoPlaces.h`, and parts of `NativeAdrenoABI.h`, `NativeAdrenoVm.*`, `NativeAdrenoGpuContext.*`, `NativeAdrenoSubmit.cpp`, `NativeAdrenoUserClient.*`, `NativeAdrenoSurfaceSync.*`, `NativeAdrenoPublish.*`, `A830Fence.*`, `A830Irq.*`) | MIT, Copyright (c) 2026 NativeAdreno contributors; the share of the RAM BSD-2-Clause-Patent, Copyright (c) 2026, Leo Zhang | https://github.com/yzddmr6/onepluspad-2pro-macos `bf8be2257466d5e4fda7397f15ea78685550da9c` (`drivers/soc/gpu/retired-fence-memstore.patch`), `ded55b411fd74a49da267d9e32a6c55a30edd60b` and `e29bd26207edeee5f6185617bcd4f153448b451a` (`drivers/soc/gpu/Sm8750Gpu/core/GpuSpace.cpp`), `6e4915ec4e0c0e0dc88a7cf2ade0569239f567ca` (`drivers/soc/gpu/Sm8750Gpu/adreno830/NativeAdrenoPublish.h`), `f083cd2cfe4e0a75209c05adbf08956273c47187` (`drivers/soc/gpu/PianoA830/board/PianoA830.cpp`), `cac8446c607b0e59d481254f277ac02660cfe1a3` and `6b597dda59d1e8caa67d33fba2a33ab60e009820` (`drivers/soc/gpu/Sm8750Gpu/core/GpuDevice.h`), `7fd66320b63c6c791483ddff833c9c91682cc322` (`drivers/soc/gpu/Sm8750Gpu/adreno830/NativeAdrenoABI.h`), `db69c362e384bb86f4601ae1a2bf1684be668bc6` (`drivers/soc/gpu/fault-report.patch`); adaptations in `package/PianoA830/NOTICE.gpu-memory-1227.md` |
| `package/PianoA830/`: the files listed in `ATTRIBUTION-full-mailbox-1227.md` | MIT (`adreno830/`), BSD-2-Clause-Patent (`board/`, `tests/test_a830coldwake.cpp`, `tests/test_a830cxirq.cpp`) | yzddmr6/onepluspad-2pro-macos `8ba1bacd308cd8c9f370867ffa0f331450a854c4`, `drivers/soc/gpu/Sm8750Gpu/` and `drivers/soc/gpu/tests/`, Copyright (c) 2026 yzddmr6 and contributors: mailbox order (`565b4f7bb1aa75affbc79dda39decf2fd03fded3`), slumber vote (`4173cfa21b9114736ec9a2d055258f3e99e136fd`), interrupt mask (`4bbec15cd05a6f990b9fc8fb7e82ceb931f47204`), CX power-up and clocks (`a896d18d7c00aa472fc61e39a65484d957c4c803`, `2b03ccd0cae1c17b0cd06f4f0f82900470f50dae`, `3dba7a42c32bbfd1247532c78b1dbb07a1804fa5`), cold wake (`81748de2d4bf82c560c1c42c1ead8b338f10c5d5`, `68e69da0f31233e8859206240b70e5f79d25b114`, `1b0d25265032d7ef4efed37219e5b4d34e984176`, `7f8420f756b4c44e3824163ce033c9640d49eb0b`, `d3bc7d88e6290648454c4522cffa1d5cb6b7393d`), event waits (`7a63b708e42d24e905c008a49a8495352573633a`), CX timer (`fa2b5beb1f75eabf63c1abec5a3fb873ebf906de`), full slumber (`eb1b431e32c25447433865afee4c18c893d9a5a3`). Adapted to Piano's RPMh engine, interrupt gates and suspend limit; per-file sources and hashes in the attribution file |
| `package/PianoA830/adreno830/A830Clock.h` | MIT, Copyright (c) 2026 yzddMr6 and contributors | yzddmr6/onepluspad-2pro-macos `8ba1bacd308cd8c9f370867ffa0f331450a854c4` `drivers/soc/gpu/Sm8750Gpu/adreno830/A830Clock.h`; revisions `df90230892db03ea80a399a65ea51ae228a9e2ca`, `2fadf2172ed4e25fd434c6df49229d4e129ddb00`. One ring, no yield. `A830FrameTrace.h` beside it is our own. |
| `package/PianoA830/kits/AdrenoPM4/` | MIT | UniXNU/AdrenoPM4 `282606b528b2595bc4274ea7490b62b323f35a5f` |
| `package/PianoA830/kits/ArmSmmu4K/` | MIT | UniXNU/ArmSmmu4K `3ba92451bd44bb742d11758fbfcd3a446ecad685` |
| `package/PianoA830/adreno830/A830Governor.h`, `tests/GpuDesk.h`; `A830Dcvs.{h,cpp}`, `A830Fence.{h,cpp}` (`ran`), `tests/test_gpudesk.cpp` in part; `board/PianoGpuCeiling.h` (`kLowCapDefaultMhz`) | MIT (driver) and BSD-2-Clause-Patent (board/tests), Copyright (c) 2026 yzddMr6 and contributors | yzddmr6/onepluspad-2pro-macos `8ed68e31` (`v1.1.0`) `drivers/soc/gpu/Sm8750Gpu/adreno830/{A830Governor.h,A830Dcvs.h,A830Dcvs.cpp}`, `drivers/soc/gpu/Sm8750Gpu/core/GpuScheduler.cpp` (the run of a completion), `drivers/soc/gpu/Sm8750Gpu/adreno830/A830PowerState.cpp` (the zero slumber vote, `4173cfa21b9114736ec9a2d055258f3e99e136fd`) and `drivers/soc/gpu/tests/{GpuDesk.h,opp-policy.cpp}` (`bbe979e29e6739e7618220b397d519290103bc3f`, `f0f342799395c917209fce866401364d3ed64c01`, `e549584470a97a0d7100e9b2779cfc7a92cb9da8`, `83c80ab8e9744316909870f40e8de4b69eb6038a`, `fb8b4f713b2330165fc28669b2daf6ff75fc7105`, `0af88f3fde76d6f56577e65a18ea61378c9b9cf6`, `3b47a26e7951103e2ed6e8d33bb5f15270974c6d`, `c457af4a146a926ff89837d91d87a1f9b753f421`, `67ddc545f1500a0e416f9f02e0585a38b0fc5bba`): `A830Governor.h` keeps Piano's `pause()` decay and non-doubling `khz()`, `GpuDesk.h` verbatim, the rest adapted to Piano's bin 2 table, ceilings and fence accountant; per file in `package/PianoA830/adreno830/A830Governor.UPSTREAM` |
| `package/PianoAne/` | BSD-2-Clause-Patent | our own code; the service layout follows this repository's own prototype `0ccaedef30eee3c5f6422ed00c1cdf5082e9457b`; interoperability constants are our own measurements |
| `tooling/native/npu/anehelper/` (the neural-engine helper and its children) | BSD-2-Clause-Patent | UniXNU-piano, from `b21cde413`, `4b702cda6` and `a46ad6e5e` |
| `tooling/native/npu/dsp-skel/{npu_skel.c,npu_hmx.h,npu_hmx_ops.h,npu_graph.h,hexagon_skel.lds}` and parts of `npu_skel_abi.h` (the DSP side, built from source into `libpiano_npu_skel.so`) | BSD-2-Clause-Patent, Copyright (c) 2026 mccding and the Snapdragon8Elite-Hackintosh contributors; tile layout and matrix-unit assembly after ggml-hexagon and htp-ops-lib, MIT | mccding/Snapdragon8Elite-Hackintosh `7e83fa091e64c07256a39d2b0253f63f8efab82b` `tooling/cdsp-npu/`; the changes are in [UPSTREAM](tooling/native/npu/dsp-skel/UPSTREAM), the texts in `tooling/native/npu/dsp-skel/LICENSE`. The rest of the folder is our own code, BSD-2-Clause-Patent |
| `package/PianoAudio/` | GPL-2.0-or-later | our own code (takes from this repository's `package/PianoWifi` only), late calibration and microphone routing included, except the adaptations listed below. See [UPSTREAM](package/PianoAudio/UPSTREAM) for existing sources and credits |
| `package/PianoAudio/AudioDisplay.c`, `AudioDisplay.h` and the external display's part of `PianoAudioDevice.cpp` | GPL-2.0-or-later AND BSD-2-Clause-Patent, Copyright (c) 2026, Leo Zhang. All rights reserved. | yzddmr6/onepluspad-2pro-macos `8ba1bacd308cd8c9f370867ffa0f331450a854c4` `drivers/soc/audio/Sm8750Audio/{Sm8750AudioReach.c,AudioSequence.c,Sm8750AudioDevice.cpp}` and `drivers/soc/audio/Playback.h` adapted (commits `8005fdf1`, `0e573eb4`, `9d0a0b31`; per file in `package/PianoAudio/UPSTREAM`) |
| `package/PianoAudio/AudioDataSource.h`, `PianoAudioDevice.cpp`, `tests/n49_source.cpp` | BSD-2-Clause-Patent, Copyright (c) 2026 yzddMr6 and contributors. All rights reserved. See `package/PianoAudio/LICENSE.full-audio-1227`. Existing Piano portions GPL-2.0-or-later. | yzddmr6/onepluspad-2pro-macos `drivers/soc/audio/Sm8750Audio/{AudioDataSource.h,Sm8750AudioDevice.cpp}`, `drivers/soc/audio/tests/data_source.cpp` at `8ba1bacd308cd8c9f370867ffa0f331450a854c4` (source controls `59ae6a5892e3f68e14b7be0ca645ef988dac5514`, rename `1005031379c1f384fd4d13e76e45047933ab3ddc`), scoped to Piano built-ins with the Piano control helpers and a host test of the actual publisher. |
| `package/PianoAudio/{AudioSequence.c,AudioSequence.h,AudioLive.c,AudioLive.h,tests/n49_reopen.c}` | BSD-2-Clause-Patent, Copyright (c) 2026 yzddMr6 and contributors. All rights reserved. See `package/PianoAudio/LICENSE.full-audio-1227`. Existing Piano portions GPL-2.0-or-later. | yzddmr6/onepluspad-2pro-macos `drivers/soc/audio/{AudioRecovery.h,Playback.h,CapturePipeline.cpp,Sm8750Audio/AudioSequence.c,Sm8750Audio/AudioSequence.h,tests/recovery.cpp}` at `8ba1bacd308cd8c9f370867ffa0f331450a854c4` (in-tree transport `2f310a80f526a0527bb1f7c60414b7aeab107aa3`, board tests `7d39bb29d71c68502657d71df6b3d2c2deed9b1a`, recovery `89df2fcc2ff1de9ddfe9c1e43dbfe18ec32fb8ee`, rename `1005031379c1f384fd4d13e76e45047933ab3ddc`, playback extraction `9d0a0b31b1a3be8f8967d9ff19e56e6649be945f`), reverse DSP plan replay and reopen tests adapted to the C owner, four FS19xx slots, VA clock votes and retained DMA handles. |
| `package/PianoAudio/{AudioDsp.cpp,AudioDspLink.c,AudioDspLink.h,AudioLive.c,AudioLive.h,PianoGpr.c,PianoGpr.h,tests/n49_link.c,tests/n49_rebind.c}` | BSD-2-Clause-Patent, Copyright (c) 2026 yzddMr6 and contributors. All rights reserved. See `package/PianoAudio/LICENSE.full-audio-1227`. Existing Piano portions GPL-2.0-or-later. | yzddmr6/onepluspad-2pro-macos `drivers/soc/audio/{AudioRecovery.h,ErhaiAudio.cpp,CapturePipeline.cpp,Sm8750Audio/Sm8750Gpr.c,Sm8750Audio/Sm8750Gpr.h,tests/recovery.cpp}` at `8ba1bacd308cd8c9f370867ffa0f331450a854c4` (recovery `89df2fcc2ff1de9ddfe9c1e43dbfe18ec32fb8ee`, rename `1005031379c1f384fd4d13e76e45047933ab3ddc`), generation tracking, timestamped inbox, unlimited SPF and rebind replay adapted to PianoPower's callbacks and charger quiet window. |
| `package/PianoAudio/{AudioPcm.h,AudioPeriod.h,AudioLive.c,AudioLive.h,AudioDsp.cpp,PianoAudioDevice.cpp,tests/n49_paced.c,tests/n49_device.cpp}` | BSD-2-Clause-Patent, Copyright (c) 2026 yzddMr6 and contributors. All rights reserved. The Sm8750Audio files also carry Copyright (c) 2026, Leo Zhang. All rights reserved. See `package/PianoAudio/LICENSE.full-audio-1227` and `LICENSE.sm8750-full-audio-1227` for all four N49 entries. Existing Piano portions GPL-2.0-or-later. | yzddmr6/onepluspad-2pro-macos `drivers/soc/audio/{ErhaiAudio.cpp,Playback.h,Sm8750Audio/AudioPcm.h,Sm8750Audio/Sm8750AudioDevice.cpp,tests/playback.cpp}` at `8ba1bacd308cd8c9f370867ffa0f331450a854c4` (statistics `6fceef2f0fa5b775754fbf9936fc2cf8d78a827a`, paced playback `ad9beb723181b6b4e63842091d818e1c06962c64`, IRQ delivery `31fa7aaa48e588011413ce549407fa56fa94000c`, in-tree frontend `821a644b2e47f6238feaaca9ad42b92ad37e1c00` and `5ce3ff7312b8e8772147ca41eace933f0415df7a`, recovery `89df2fcc2ff1de9ddfe9c1e43dbfe18ec32fb8ee`, rename `1005031379c1f384fd4d13e76e45047933ab3ddc`, display split `0e573eb40f69a605c0ad3d8e591ec6848b34bf4c`, `9d0a0b31b1a3be8f8967d9ff19e56e6649be945f`), adapted to Piano's S16 ring, generations, owner callbacks and local gain chain. |
| `package/PianoAudio/UPSTREAM.sm8750-full-audio-1227`, matching `.license`, `LICENSE.sm8750-full-audio-1227`, `LICENSE.full-audio-1227` | BSD-2-Clause-Patent, Copyright (c) 2026, Leo Zhang and Copyright (c) 2026 yzddMr6 and contributors. All rights reserved. | yzddmr6/onepluspad-2pro-macos `drivers/soc/audio/Sm8750Audio/{UPSTREAM,UPSTREAM.license,LICENSE}` and root `LICENSE` at `8ba1bacd308cd8c9f370867ffa0f331450a854c4`, preserved under unique names. Sm8750Audio origin recorded by the sidecar is lenzhang/UniXNU-xiaomipad8pro `3365412ecd7bfe63fd7a7c83e309a25c8bec6119`. Piano's existing UPSTREAM remains in place. |
| `package/PianoAuto/` | GPL-2.0-or-later | our own code; nothing copied from elsewhere |
| `package/PianoAuto/` | GPL-2.0-or-later, portions BSD-2-Clause-Patent | See Piano sensor recovery and rotation below |
| `package/PianoBacklight/` | GPL-2.0-or-later | our own code; design follows UniXNU-sheng `00ba90984e831e4c6ce30ec3d8a56e6434e9f1af` |
| `package/PianoBluetooth/` | BSD-2-Clause-Patent | UniXNU/QcaBluetooth `effe4ec5c57cd400a5f818b21c9903fef237edbc` (`QbtTty.c`, `qbt_transport.h`) + UniXNU-sheng `0eea3a200aa426ab282b61a956c8013deb74b68a` |
| `package/PianoBluetooth/HciH4.h`, `tests/bt_host.cpp` | BSD-2-Clause-Patent | yzddmr6/onepluspad-2pro-macos `6ee14162c52529c7a809acfc7e4b7bab78a07875`, `drivers/soc/bluetooth/HciH4.h` and `drivers/soc/bluetooth/tests/bt_host.cpp` (failure predicate and test vectors, decoder loss adapted to allow large packets, local raw event buffering) |
| `package/PianoBluetooth/PianoBluetooth.cpp`, `BtBringup.h` | BSD-2-Clause-Patent | yzddmr6/onepluspad-2pro-macos `6ee14162c52529c7a809acfc7e4b7bab78a07875`, `drivers/soc/bluetooth/Sm8750Bluetooth.cpp` (pump design only, locally implemented callback unwind and cold teardown) |
| `package/PianoBluetooth/StockH4.h`, `tests/stock_h4_host.cpp` | BSD-2-Clause-Patent | own implementation; protocol values and behavior after yzddmr6/onepluspad-2pro-macos `8ba1bacd308cd8c9f370867ffa0f331450a854c4`, `drivers/soc/bluetooth/ErhaiBtHciShim.h`, Copyright (c) 2026 breezeczz and yzddmr6, Origin breezeczz/UniXNU-caihong `53670d214535f8a69907c4aef3f140197b7024f6` `package/PadBluetoothHciShim.inc` |
| `package/PianoBluetooth/HciH4.h` (`leEventMask`, `H4LeScanClamp::scanCommand`), `StockH4.h` (link-ready events, LE links, counters, `wireWork` controller-reply sleep), `PianoBluetooth.cpp` (their registry properties, scan refusal diagnostics, idle RX-interrupt sleep), `tests/stock_h4_host.cpp` (`eventMask`, `linkReady`, `counters`, `workerSleep`) | BSD-2-Clause-Patent | yzddmr6/onepluspad-2pro-macos `05415ef9e720be11f3ce1334d21d571a9a6ec05e`, `6728e8517ee2aefb9539c86693694a2f4010d29f`, `65cf834ee6a53cd6855150b0930e7ed05d0a133a`, `387deed02338a5425585a3dd02f35ab925545500`, `848ba02e97fd22514b42e72eacf7fe3f992c52a5`, `drivers/soc/bluetooth/{ErhaiBtHciShim.h,Sm8750Bluetooth.cpp,tests/hci_shim.cpp}`, Copyright (c) 2026 breezeczz and yzddmr6, Origin breezeczz/UniXNU-caihong `53670d214535f8a69907c4aef3f140197b7024f6` `package/PadBluetoothHciShim.inc`, adapted to Piano's endpoint, handle bitmaps and property names |
| `tooling/native/piano-bluetooth/` (`probe.m` commands `--power`, `--connect`, `--le-connect`, `--tone`, the connection steps of `--pair` and `--unpair`; `build.sh`, `piano-bt-probe.entitlements`) | BSD-2-Clause-Patent | yzddmr6/onepluspad-2pro-macos `05415ef9e720be11f3ce1334d21d571a9a6ec05e`, `950f608d26ec868e84143d4bd3e8a0fb987be38e`, as of `8ba1bacd308cd8c9f370867ffa0f331450a854c4`, `userland/bt-probe/{erhai-bt-probe.m,build.py}`, Copyright (c) 2026 Leo Zhang and yzddmr6, Origin lenzhang/UniXNU-xiaomipad8pro `2438556c77c90c22c7b76e57eb8b40c44b35f1af` `tooling/native/sm8750-bluetooth/probe.m`, adapted to Piano's output format, privacy rule and staging (`NOTICE-btdiag.md` there) |
| `package/PianoCamera/` | GPL-2.0-or-later | our own code |
| `package/PianoCamera/CameraPower.h` (pin, branch, RCG and MCLK PLL write verification) | MIT, Copyright (c) 2026 mccding and the Snapdragon8Elite-Hackintosh contributors | Snapdragon8Elite-Hackintosh `7e83fa091e64c07256a39d2b0253f63f8efab82b`, `drivers/PianoCamera/CameraPower.h`: read-back checks after writes and the off warnings, adapted to Piano's standby reopen and register model. |
| `tooling/camera/extension/CameraOutput.h`, `PianoCameraExtension.m`, `camera-default.m` (NV12 bounds, destination plane checks, receipt schema) | MIT, Copyright (c) 2026 mccding and the Snapdragon8Elite-Hackintosh contributors | Snapdragon8Elite-Hackintosh `7e83fa091e64c07256a39d2b0253f63f8efab82b`, `tooling/camera/extension/` (hardening `d3a610f`): overflow-free NV12 sizing, plane/stride validation before the copy and re-apply of an earlier target list; Piano's 30 fps cadence and target list retained. |
| `package/PianoDp/{DpEdid.h,DpLinkTrain.h,DpExternalModes.h,DpHotplug.h,UPSTREAM.dp-dsc-5k-minrate-1228}`, `package/PianoDp/gpl-2.0-only/DpDsc.h`, `package/PianoDpu/{DpuDpDsc.h,DpuExternal.h}`, `package/include/PianoDpuOutput.h` (DP DSC, 5K two-pixel clock, minimum link rate, cached EDID) | BSD-2-Clause-Patent portions, Copyright (c) 2026, Leo Zhang. All rights reserved.; GPL-2.0-only for `gpl-2.0-only/DpDsc.h` | yzddmr6/onepluspad-2pro-macos `eb17a7c0`, `94d3ce3d`, `8c5a3517`, `b564a441`, `db5285e3`, `c23b2ad1`: `drivers/soc/dp/` and `drivers/soc/display/Sm8750Dpu/`. See `package/PianoDp/NOTICE.dp-dsc-5k-minrate-1228.md` and `package/PianoDpu/NOTICE.dp-dsc-5k-minrate-1228.md`. |
| `package/PianoDp/` | GPL-2.0-or-later | our own code |
| `package/PianoDp/gpl-2.0-only/` (`DpStreamMath.h`, `DpTransport.h`, `DpSoundLink.h`) | GPL-2.0-only | `DpStreamMath.h`: yzddmr6/onepluspad-2pro-macos `8ba1bacd308cd8c9f370867ffa0f331450a854c4` `drivers/soc/dp/DpStreamMath.h`, verbatim, from Linux `dp_ctrl.c`, `drm_fixed.h` (MIT) and `rational.c`, credits retained; `DpTransport.h`: our own glue around it. `DpSoundLink.h`: the audio registers of the same tree's `drivers/soc/dp/DpSource.h`, from Linux `dp_audio.c` and `dp_reg.h`, Copyright (c) 2016-2020, The Linux Foundation, and (c) 2026 hvp4cjj6yj, credits retained. Owner decision 2026-12-22 |
| `package/PianoDp/{DpEdid.h,tests/dp_d0_host.cpp}` (CTA-861 SVDs 118/120, 4K120 1188 MHz) | BSD-2-Clause-Patent, Copyright (c) 2026, Leo Zhang. All rights reserved. | yzddmr6/onepluspad-2pro-macos PR #939 `84264bf217bbc8a334934c104c40ac61879ac72a` (base `9bf2fb5f2614145f7f07bc8c56ad92dfb0860225`), `drivers/soc/dp/DpEdid.h` and `drivers/soc/dp/tests/dp_d0_host.cpp`: short video descriptors 118 and 120, the mode-table capacity for ten VIC timings, and the 4K120 test. Adapted to Piano's EDID model, mode capacity and external timing builder. See `package/PianoDp/UPSTREAM`. |
| `package/PianoDp/gpl-2.0-only/{DpStreamMath.h,DpTransport.h}`, `package/PianoDp/tests/{dp_d0_host.cpp,dp_sm8750_host.cpp,dp_connect_retry_fixture.cpp}` (PHY downspread compensation) | MIT, Copyright (c) 2026 sqlsec and the Snapdragon Hackintosh contributors; the `gpl-2.0-only` files keep GPL-2.0-only | sqlsec/Snapdragon-Hackintosh `d26a3e95fbffde242ab4c4a8cc973cf81fafeb09` ("display: deliver the advertised external refresh rate; metal: port ca-free-wakeup"), `tools/stage1-kc/native-display/X1ETypecDp.h`: 0.2235 % pixel-clock, MSA M/N and TU make-up for the PHY's 0.223 % downspread. Adapted to Piano's stream plan and host tests. See `package/PianoDp/UPSTREAM`. |
| `package/PianoDpu/` | GPL-2.0-or-later | our own code, including Piano panel timing and colour replay. See `package/PianoDpu/UPSTREAM` for reference comparisons. |
| `package/PianoDpu/{DpuModeSwitch.h,tests/dpu_mode_switch_host.cpp,tests/dpu_dp_kernel_fixture.cpp}` (a prepared fast mode restores the MDP clock) | MIT, Copyright (c) 2026 sqlsec and the Snapdragon Hackintosh contributors | sqlsec/Snapdragon-Hackintosh `7b21c71240905030d3a953f035db7cb9b46f3c2a` ("display: restore the MDP clock when a prepared fast mode never starts"): the 575 MHz clock and vote go back when the 144 Hz timing never commits. Adapted to Piano's mode transaction and bounded lease. See `package/PianoDpu/UPSTREAM`. |
| `package/PianoDwc3/` | GPL-2.0-or-later | our own code; re-implemented from Project-SunUEFI `4ef87402e9d58465af871e4c4f4a5de87599d81c` (facts only) |
| `package/PianoGunyah/{GunyahAbi.h,GunyahRm.h,GunyahRm.cpp,GunyahMachine.h,GunyahMachine.cpp,PianoGunyah.cpp,PianoGunyahClient.h,CpuQos.h,tests/abi_host.cpp,tests/cpu_qos_host.cpp}` | BSD-2-Clause-Patent, Copyright (c) 2026 yzddMr6 and contributors. All rights reserved. See `package/PianoGunyah/LICENSE` and `package/PianoGunyah/UPSTREAM`. | yzddmr6/onepluspad-2pro-macos pull request 858 at `490580ff615646c17072fccf57d9bae7520f336d`, `drivers/soc/virt/{GunyahAbi.h,GunyahRm.h,GunyahRm.cpp,GunyahMachine.h,GunyahMachine.cpp,Sm8750Gunyah.cpp,Sm8750GunyahClient.h,tests/abi_host.cpp}` (`44485a37`), `drivers/common/include/Sm8750CpuQos.h` and its part of `drivers/soc/ufs/tests/async_queue.cpp` (`cd56768a`, `33c17db6`). Adapted to Piano's interrupt, power and idle interfaces, with a start that does not wait for the resource manager. |
| `tooling/native/piano-vm/{piano-vm.c,Devices.h,Virtio.h,guest/*,tests/devices_host.c,tests/virtio_host.c,tests/device.sh,tests/benchmark.cmd}` | BSD-2-Clause-Patent, Copyright (c) 2026 yzddMr6 and contributors. All rights reserved. See `tooling/native/piano-vm/LICENSE` and `tooling/native/piano-vm/UPSTREAM`. | yzddmr6/onepluspad-2pro-macos pull request 858 at `490580ff615646c17072fccf57d9bae7520f336d`, `userland/virt/`. Renamed. |
| `tooling/native/piano-vm/GuestTree.h` | BSD-2-Clause-Patent, Copyright (c) 2026, UniXNU-Gunyah contributors; Copyright (c) 2026 yzddMr6 and contributors. All rights reserved. | TongHuaQWQ/UniXNU-Gunyah `2ee68bdc`, `vmm/uke_fdt.h`, through the same pull request. |
| `firmware/memory/PianoMemoryFdt.{c,h}` (`em_find_gunyah_rm`), `firmware/memory/PianoMemoryAdt.inc` (`PianoGunyahAdt`), `firmware/patches/darwinboot/0016-DarwinBoot-gunyah-resource-manager-queues.patch`, `tests/bootram/test_dynamic_memory.py` (its cases), `tooling/kc/kc-keep.txt` (`IOUserEthernet`) | BSD-2-Clause-Patent, Copyright (c) 2026 yzddMr6 and contributors. All rights reserved. | the same pull request, `boot/darwin/{ErhaiMemoryFdt.c,ErhaiMemoryFdt.h,DarwinLoader.c}`, `tests/boot/test_dynamic_memory.py` (`729ccbda319fbddf989855b0bc0ec8533c8e9923`) and `kernel/config/desktop-kc-keep.txt`. |
| `package/PianoFingerprint/` | GPL-2.0-or-later; `FingerEvidence.h` BSD-2-Clause-Patent, Copyright (c) 2026, Leo Zhang | pull request 50 of this repository, by Bi8boo; no RPMB writes, the match read from QTEE's answer, no cost before use, and the tests are ours. See `package/PianoFingerprint/UPSTREAM`. |
| `package/PianoIR/` | GPL-2.0-or-later | our own code (compiles this repository's `GeniSpi.c/.h` unchanged) |
| `package/PianoInput/` | GPL-2.0-or-later | Droid-VM/macOS-DroidVM `11ac316b789d81fc9f734e15645456f536c05141` (`DroidVMInput.cpp` as `PianoHIDDevice`) |
| `package/PianoInput/KeyCombo.h`, screenshot chord in `PianoInput.cpp` and `tests/buttons_host.cpp` | BSD-2-Clause-Patent portions, Copyright (c) 2026 yzddmr6 and contributors | yzddmr6/onepluspad-2pro-macos `99d2b9a1c38a434be5ad628b9edae93be050b299`, `drivers/soc/input/ErhaiButtons/{KeyCombo.h,ErhaiButtons.cpp,tests/buttons_host.cpp}`, adapted to Xiaomi Pad 8 Pro's near volume key (Volume Down, PMK8550 PON RESIN bit 6) and `"piano-input-screenshots"`. See `package/PianoInput/NOTICE-full-buttons-1227.md`. |
| `package/PianoKeyboard/` (except as listed below) | BSD-2-Clause-Patent | UniXNU-sheng `00ba90984e831e4c6ce30ec3d8a56e6434e9f1af` (`Wn8030.c/.h`) + our own |
| `package/PianoKeyboard/{QcomTeeMsg,DevauthSession,DevauthRpmb}.{h,c}`, `PianoDevauth.cpp`, `CoverAuth.h`, `tests/{devauth,qcomtee}_host.c` (W-434) | BSD-2-Clause-Patent, Copyright (c) 2026, UniXNU contributors | UniXNU/UniXNU-sheng `d08f67e108e3a123ad42b42c308fbc417da20951`, `package/{QcomTeeMsg,ShengDevauth,ShengRpmb}.{h,c}`, `package/ShengDevauthProbe.cpp`, `package/Wn8030.c`, `package/tests/{devauth,qcomtee}_host.c`: the codec unchanged, the rest adapted (read-only RPMB, this repository's secure-call layer). Per file in `package/PianoKeyboard/UPSTREAM`. No vendor file is included. |
| `package/PianoKeyboard/KeyState.h`, wiring in `Wn8030Piano.h` and `PianoKeyboard.cpp` | GPL-2.0-only for the imported key state, BSD-2-Clause-Patent for the Piano interfaces | yzddmr6/onepluspad-2pro-macos `8ba1bacd308cd8c9f370867ffa0f331450a854c4`, `drivers/board/erhai/keyboard/KeyState.h`, `ErhaiKeyboard.cpp` and `boards/erhai/board.toml` keyboard layout. Adapted press-time mappings and changed-report delivery to WN8030, one consumer usage and Piano modifier positions. Copyright (c) 2026 yzddmr6 and contributors. Origin yzddmr6/linux-sm8750 `658c139dd9f3f51acd019545febb65f7a7956be2`, `drivers/input/keyboard/oneplus-pogo-keyboard.c`. |
| `tooling/native/fp-probe/` | GPL-2.0-or-later | our own code, nothing copied. The RPMh register offsets are those of Linux `drivers/regulator/qcom-rpmh-regulator.c` (GPL-2.0-only). The listeners' message layouts and answers (`listeners.h`) follow qualcomm/minkipc `ff9eaf9` `listeners/{libfsservice,libgpfsservice,librpmbservice}` (BSD-3-Clause-Clear, Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries), written anew. The programs, which are not committed or shipped, are linked with `libminkadaptor`, `libqcomtee` and `libqcbor` and compiled with the headers, and `fp-gfpia` with the listener and RPMB sources, of xiaomipad-8pro-mainline `device/keyboard/auth` (qualcomm/minkipc, quic/quic-teec, laurencelundblade/QCBOR through ianchb/sheng_devauth `bac03b5bcfefa1467ebad490edd910a6cef8a207`; BSD-3-Clause-Clear and BSD-3-Clause). No vendor file is included. |
| `package/PianoKeyboard/CoverHid.h`, `LICENSE.HID` | BSD-2-Clause-Patent | yzddmr6/onepluspad-2pro-macos `8ba1bacd308cd8c9f370867ffa0f331450a854c4`, `drivers/board/erhai/keyboard/HidReports.h` and `drivers/board/erhai/keyboard/LICENSE.HID`, adapted Globe field for the wired keyboard only. Origin UniXNU-xiaomipad8pro `3365412ecd7bfe63fd7a7c83e309a25c8bec6119`. Copyright (c) 2026 macOS-DroidVM contributors, UniXNU contributors and Leo Zhang. |
| `package/PianoKeyboard/CoverAttach.h`, setup and wake in `PianoKeyboard.cpp` | BSD-2-Clause-Patent | yzddmr6/onepluspad-2pro-macos `8ba1bacd308cd8c9f370867ffa0f331450a854c4`, `drivers/board/erhai/keyboard/CoverAttach.h`. TouchpadPolicy and fresh attach evidence adapted to WN8030 state 0x21, a2 and GPIO80. Copyright (c) 2026 yzddmr6 and contributors. |
| `package/PianoKeyboard/TrackpadDelivery.h`, contact and clock integration in `Wn8030Piano.h` and `PianoKeyboard.cpp` | GPL-2.0-only for the adapted Trackpad state, BSD-2-Clause-Patent for the Piano interfaces | yzddmr6/onepluspad-2pro-macos `8ba1bacd308cd8c9f370867ffa0f331450a854c4`, `drivers/board/erhai/keyboard/TrackpadFeatures.h`, `PogoContacts.h`, `TrackpadMT.h` and `ErhaiKeyboard.cpp`. Adapted delivered contacts, palm cancellation and frame ordering to three WN8030 records and Piano MT. Copyright (c) 2026 yzddmr6 and contributors. Origin acidanthera/VoodooInput `d897813718c2ef9ad143b6a86240fe52dcb1693e`, Copyright 2018 Alexandre Daoud and Kishor Prins. No feature tables imported. |
| `package/PianoKeyboard/tests/continuity_host.cpp` | GPL-2.0-only with BSD-2-Clause-Patent portions | yzddmr6/onepluspad-2pro-macos `8ba1bacd308cd8c9f370867ffa0f331450a854c4`, under `drivers/board/erhai/keyboard/tests/` the field walker and cases in `key-layout.cpp`, `native-trackpad.cpp` (BSD-2-Clause-Patent), `cover-state.cpp`, `gestures.cpp` and `touchpad-wire.cpp` (GPL-2.0-only). Adapted to synthetic Piano frames and the wired driver methods. Copyright (c) 2026 yzddmr6 and contributors. |
| N71 source history for these PianoKeyboard rows | Same per-file terms as above | yzddmr6/onepluspad-2pro-macos, final source `8ba1bacd308cd8c9f370867ffa0f331450a854c4` plus `f5622223824700cae9069e023ca75560da193cf3` (paced coalesced trackpad frames and mid-touch pause counts; startup UART key gate omitted because WN8030 has no UART heartbeat and buffers real wake keys). Wired reports `ffb761d98878eb3d061b56d162e1cdf970c321df`, gestures `fd5842a3cc66b68d40f31c4592bc8190e256c9d0`, slots `79a0e8f3acb8e42f5f2ee8376a80c2ed3f8e5ad8`, switch `4c9a6ba7cf66d3b3061d0fd2c31950b8e04e9042`, native MT `ab57be5f50f8e5c31aa8d5227cd2dfe15c5031dd`, layout `c2a4c807897498f6c7c2bcf84cdb32054909296a`, lid `419d27c8eb74afd8f95cdc9238496b1a285cf671`, switch retention, clock and media `f0b8bd9ecaf1dd26916c744b618443592e6b94b3`, palms `0d12e018a30fcf234fa8dfe885e98c21af32a006`, restart `a4ff128a811954ea66b8d630d6c43de2187acec9`, later attach sensing `cd6e206f735c52312e5e3a6fbc28895902f51dcb` and `d162c78927869868d6ac1da671914107fcbd515c`, Globe `58083b473988dd9a46ca8b6da8415ed3db8ec75c`. |
| `package/PianoMicNS/` | GPL-2.0-or-later (own code) | UniXNU-sheng `00ba90984e831e4c6ce30ec3d8a56e6434e9f1af` (`hal/ShengAudioPlugIn.c` skeleton) + our own; `PianoMicNS.c` keeps BSD-2-Clause-Patent |
| `package/PianoMicNS/third_party/rnnoise/` | BSD-3-Clause | xiph/rnnoise `6cbfd53eb348a8d394e0757b4025c6ded34eb2b6` (v0.1.1; `COPYING`, `AUTHORS` included) |
| `package/PianoPolicy/` | GPL-2.0-or-later | Piano code with BSD-2-Clause-Patent CHLS portions (see N34 below) |
| `package/PianoPower/` | BSD-2-Clause-Patent | UniXNU-sheng `00ba90984e831e4c6ce30ec3d8a56e6434e9f1af` (SM8550 `Qcom*` files, unchanged copies) + Adreno830 SCM client |
| `package/PianoPower/BatteryReserve.h`, `package/PianoPower/PianoBattery.cpp`, `package/PianoPower/BatteryEmergency.h` and `package/PianoPower/tests/sleep/reserve/` | BSD-2-Clause-Patent, Copyright (c) 2026 yzddmr6 and contributors, Copyright (c) 2026 Leo Zhang | `yzddmr6/onepluspad-2pro-macos` at `8ba1bacd308cd8c9f370867ffa0f331450a854c4`, `drivers/soc/power/ErhaiPower.cpp`, `drivers/soc/power/PowerSource.cpp`, `drivers/soc/power/PowerSourceMap.h`, `drivers/soc/power/PowerValues.h`, `drivers/soc/power/tests/reserve.cpp`, `drivers/soc/power/tests/power-source/power_source.cpp` and `drivers/soc/power/tests/power-source/IOKit/IOService.h`. Revisions `983d5091d2fce84f7e2b4e17ad13f7612e5ffda6`, `4bf785e47d7a6cb864586989e7c6835b614229fc`, `bc56bc2857e9764f5d738b53dcf98a69c391e741`, `8e61262d6edceceb79617b34c62b374e0511d54a`, `8e6a69cfe3eafa2b886deb2fc21282c79df5cd08`, `e8425f351821e27c5734483256298096780b9637`. Reserve, power source announcements, emergency notification and tests adapted to Piano’s parallel gauges, debounced supply, scheduled wake and orderly shutdown. PowerSource.cpp credits UniXNU-xiaomipad8pro Sm8750Battery.cpp, commit 3365412e. See `package/PianoPower/NOTICE-full-critical-1227.md`. |
| `package/PianoPower/ChargePolicy.c` (QC rows) and `package/PianoPower/tests/qc_*.cpp` | BSD-2-Clause-Patent | Original Piano code. Board parameters and linux-sm8750-piano `d9d5ae101a16` behavior only (see PianoPower/UPSTREAM). |
| `package/PianoPower/ChargePumpSession.c` (full event handling), `package/PianoPower/tests/session-stock*.cpp` | BSD-2-Clause-Patent | Original Piano code and synthetic charge traces, copyright 2026 Leo Zhang. |
| `package/PianoPower/ChargePumpRoute.h`, `package/PianoPower/tests/pump_route_host.cpp` (scenarios), and their use in `ChargePumpSession.c`, `ChargePolicy.c/.h`, `ChargeLink.h` and `PianoPower.cpp` | BSD-2-Clause-Patent | [yzddmr6/onepluspad-2pro-macos](https://github.com/yzddmr6/onepluspad-2pro-macos) `8ba1bacd308cd8c9f370867ffa0f331450a854c4`, `drivers/soc/power/ChargeSupply.h` (`RetrySlots`, `PumpRoute`), `drivers/soc/power/ChargeModel.h`, `drivers/soc/power/tests/charge.cpp` and `drivers/board/erhai/pump/tests/session.cpp`; revisions `ee5b804988f05e6addbe9989657c08994b6986c5`, `1bf65a13c1d49c070ebbafea030b0f18e9a38321`, `d7942b3dab43def2982e37d3d2540e7adc58f991`, `71237b91ddf7e630baa902fada5ceece5ebeabea`. Rewritten in C for PPS on one SC8541, without SUPERVOOC, cell tables or board values. See `package/PianoPower/UPSTREAM-full-pump-1227`. |
| `package/PianoPower/gpl-2.0-only/PumpWalk.h` | GPL-2.0-only | [yzddmr6/onepluspad-2pro-macos](https://github.com/yzddmr6/onepluspad-2pro-macos) `8ba1bacd308cd8c9f370867ffa0f331450a854c4`, `drivers/board/erhai/pump/PumpSession.h` (`ppsWalk` and its constants; revisions `5a042266050e84f965be49668c45553b70addf6a`, `dbbc15a6ab127feb09e3e7fd8594f7adf3212bd7`), after OnePlusOSS/android_kernel_modules_and_devicetree_oneplus_sm8750 `cc463675855afb8702a263f415330a240f5cd919` `vendor/oplus/kernel/charger/v2/oplus_chg_pps.c`, Copyright (C) 2018-2024 Oplus. In C, with Piano's window and ceiling. `ChargePumpSession.c` includes it, so the built PianoPower carries a GPL-2.0-only part. |
| `package/PianoSensors/` | BSD-2-Clause-Patent | Shad0w23333/UniXNU-Pagani-Drivers `3d570b7653bf9831def8fe49b339b42990508d83` (portable protocol code) |
| `package/PianoPower/tests/sleep/critical*` | GPL-2.0-or-later | Original host fixtures for PianoPower and k27 0088. No donor code. |
| `package/PianoSensors/SensorsExtra.c` | BSD-2-Clause-Patent | yzddmr6/onepluspad-2pro-macos `8ba1bacd308cd8c9f370867ffa0f331450a854c4`, `drivers/soc/sensors/Sm8750Sensors/SensorsColour.h` (Krystek fit adapted to fixed-point inverse CCT estimation). Copyright (c) 2026, Leo Zhang. All rights reserved. |
| `package/PianoThermal/` | GPL-2.0-or-later | our own code over Adreno830 `1a1321056ffc5428ae925f4680093718b46ca7c2` tsens facts/files |
| `package/PianoThermal/{Schedutil.h,SchedulerCallbacks.inc,PianoThermal.cpp,tests/schedutil_host.cpp,tests/full_idle_host.cpp,tests/thermal_events.cpp}` | BSD-2-Clause-Patent for the adapted portions; repository LICENSE MIT for the donor. | [Snapdragon8Elite-Hackintosh](https://github.com/mccding/Snapdragon8Elite-Hackintosh) tree `7e83fa0`, `drivers/PianoThermal/{Schedutil.h,SchedulerCallbacks.inc}` (commit `cc1ef8e`, 2026-12-21): asymmetric up/down rate limits (500 us / 5 ms), OPP-13 input-boost floors and immediate fastchannel `boostInputNow`. See `package/PianoThermal/NOTICE`. |
| `package/PianoThermal/Schedutil.h` and `SchedulerCallbacks.inc` | BSD-2-Clause-Patent, Copyright (c) 2026, Leo Zhang. All rights reserved. | `yzddmr6/onepluspad-2pro-macos` `e96b233` and `6b11008088c7ef3ebfcfccbc6d2d0ddc6e90c95d`, `drivers/soc/thermal/Governor.h` and `SchedulerCallbacks.inc` (incoming runnable wait and UTIL_EST). See `package/PianoThermal/NOTICE` and `UPSTREAM`. |
| `patches/k27/0189-k27-full-idle-1227.patch` | APSL-2.0, Copyright (c) 2026 yzddMr6 and contributors. All rights reserved. | `yzddmr6/onepluspad-2pro-macos` at `8ba1bacd308cd8c9f370867ffa0f331450a854c4`, `kernel/patches/xnu-12377.121.6/local/arm64-keep-a-cpuidle-level-through-pending-wakeups-drop-it-o.patch` and `tests/kernel/test_cpuidle_level.c` (`8727b9f83790c17efee6e24e270600c3bd9c0354`, rename `1005031379c1f384fd4d13e76e45047933ab3ddc`), `kernel/patches/xnu-12377.121.6/local/arm64-suspend-CPUs-only-once-every-CPU-is-up.patch` (final launchd replacement `afa79040fdaec9a2fbef19bb718f8410ef0c78a8`). Adapted to Piano affinity, shared sleep mode, pre-start level writes, wake guards, phase records and applied entry replay. |
| `package/PianoThermal/Schedutil.h`, `SchedulerCallbacks.inc`, `StorageVote.inc`, `tests/schedutil_host.cpp` and `tests/full_idle_host.cpp` | BSD-2-Clause-Patent, Copyright (c) 2026, Leo Zhang. All rights reserved. | `yzddmr6/onepluspad-2pro-macos` at `8ba1bacd308cd8c9f370867ffa0f331450a854c4`, `drivers/soc/thermal/Governor.h`, `drivers/soc/thermal/SchedulerCallbacks.inc`, `drivers/soc/thermal/tests/registered_callbacks.inc` and `drivers/soc/thermal/tests/envelope_governor.cpp`. Quantum and completion accounting `a9fc5a5ade0575225e076cb41ed5648226beae5e`, burst expiry `44818cddc2ca906cfc2d058b53c088708714512f`, class exclusion and outgoing load `f49481a21cc63120550788cf693087de665a4d1b`, hardware pacing `d459bdff0bba828d685f9b32aeb142df3f1bd6c7`, migration `6b11008088c7ef3ebfcfccbc6d2d0ddc6e90c95d`, storage `475653fff3f05d32dcf4785e2523919161131dea`. Adapted to Piano's domain locks, Q20 snapshots, firmware OPPs, residency, switch-driven storage release and registered callback harness. |
| `package/PianoThermal/{SchedulerCallbacks.inc,StorageVote.h,PianoThermal.cpp,tests/full_idle_service.cpp,tests/full_idle_service.py}` | BSD-2-Clause-Patent for the scheduler, Copyright (c) 2026, Leo Zhang. All rights reserved. Piano service replay under GPL-2.0-or-later. | `yzddmr6/onepluspad-2pro-macos` at `8ba1bacd308cd8c9f370867ffa0f331450a854c4`, `drivers/soc/thermal/{Governor.h,SchedulerCallbacks.inc,Sm8750Thermal.cpp,ThermalServiceStart.inc,tests/registered_callbacks.inc,tests/envelope_governor.cpp}`. Input events `0fedc4a9244a27d447448510bc14f245fc616b62`, window `613ffad7dee2a08f7fd848b87bbac38260ba89b7`, class default `e87ecbcbfbfac6f7a23e79f7f0bcc91c34e1b76a`, OPPs `d9b5bc03294b1e1455e90909275a9c127f428253`. Use Piano's platform function, power and thermal permission, storage floor and service harness. |
| `package/PianoThermal/{Schedutil.h,SchedulerCallbacks.inc,StallWatch.inc,PianoThermal.cpp,StorageVoteTest.cpp,tests/junction_host.cpp,tests/scene_host.cpp}` | BSD-2-Clause-Patent for the adapted portions, Copyright (c) 2026, Leo Zhang. All rights reserved. Existing Piano licences remain in force. | `yzddmr6/onepluspad-2pro-macos` at `8ba1bacd308cd8c9f370867ffa0f331450a854c4`, `drivers/soc/thermal/{Governor.h,Scmi.h,SchedulerCallbacks.inc,Sm8750Thermal.cpp,governor-model.cpp,tests/envelope_governor.cpp,tests/registered_callbacks.inc}`, formerly `drivers/soc/thermal/PianoThermal.cpp`. Existing load and class groundwork `5ebdf759dbfc8fb799012523b9f1f3c76e13b790`, `3922c66c7df211793a9b48e24da8196e58496971`, travelling load `79e81ff2f865843da1b9e7452d91aef379d2e682`, switch governor `01c9e003af1e3a3963e0ae73ee0761bb3ebe2817`, FastChannel `6911d48f22d1610c78d811d5c4fb40cb5367f642`, interactive demand `4f8f99044d13eb04d7ca2b79d0d9fd9bf8581a2d`, rename `b029257b4515ee4cd3b08d1bc3c2b27b2723c406`, earlier Piano source pin `e96b233b5e32c370fadf4803f7e317919998f14a`. Applied the final projection and successful-write rules to Piano's clock owners, coupled ceilings and host fixtures. |
| `package/PianoThermal/{ThermalPressure.h,PowerMode.h,tests/pressure_host.cpp}` and `full-pressure-1227.patch` for `PianoThermal.cpp`, `Governor.h`, `package/PianoPolicy/{Policy.h,PianoPolicy.cpp,tests/policy_host.cpp}` | BSD-2-Clause-Patent portions, Copyright (c) 2026, Leo Zhang. All rights reserved. | `yzddmr6/onepluspad-2pro-macos` at `8ba1bacd308cd8c9f370867ffa0f331450a854c4` (and `67ddc545f1500a0e416f9f02e0585a38b0fc5bba` for the 607 MHz Low Power Mode GPU ceiling), `drivers/soc/thermal/{Sm8750Thermal.cpp,ThermalEnvelope.h,Governor.h,tests/envelope_governor.cpp}` (original `PianoThermal.cpp` pressure `4f8f99044d13eb04d7ca2b79d0d9fd9bf8581a2d`, rename `b029257b4515ee4cd3b08d1bc3c2b27b2723c406`, GPU `5e4d9e2888a7a786f4b406490dc5d3e8ca0a7f16`, trips `9a301261d9d12a24de4ee5a4345da1e8029684f8`, skin `d30821a1735c789e9487523a13656bf1cade8b63`, Low Power `0f63f3e188579c543eade00543fa7e4a820d1a3b`) and `drivers/common/policy/Sm8750Policy/{Policy.h,Sm8750Policy.cpp,tests/policy_host.cpp}` (formerly PianoPolicy, `854d9a194ed334679f2e06fbdc9a396706642525`, `27898e002c400cb0c93f61234fe8f53032b96033`, `67ddc545f1500a0e416f9f02e0585a38b0fc5bba`). Origin `lenzhang/UniXNU-xiaomipad8pro@2438556c77c90c22c7b76e57eb8b40c44b35f1af`. Root-domain events and mode votes adapted to Piano trips, ADC, SCMI, High Power and GPU slots. Licence in `package/PianoThermal/LICENSE-full-pressure-1227`. |
| `package/PianoTorch/` | GPL-2.0-or-later | our own code. Foreground tests compare behaviour with yzddmr6/onepluspad-2pro-macos `8ba1bacd308cd8c9f370867ffa0f331450a854c4` (`drivers/soc/torch`, BSD-2-Clause-Patent, Copyright (c) 2026, Leo Zhang). No donor code copied. |
| `package/PianoTouch/` | BSD-2-Clause-Patent | Droid-VM/UniXNU `b5399b5646c4d7415deec6d887fd51715a97a024` (NativeGeniSpi copied) + macOS-DroidVM DroidVMInput + Project-SunUEFI; `TouchMatrix.h` follows piano-thp `nvt_touch_core.cpp` (Apache-2.0, facts only) |
| `package/PianoTouch/PenEvents.h`, `PenFrame.h`, `IOKit/hid/IOHIDEvent.h`, the pen's parts of `PianoTouch.cpp`, `TouchInject.h` and `tests/stylus_hid_host.cpp`; `tooling/native/piano-pen/` | BSD-2-Clause-Patent, Copyright (c) 2026 yzddMr6 and contributors; the headers and `tooling/native/piano-pen/` also Copyright (c) 2026 Leo Zhang | yzddmr6/onepluspad-2pro-macos `8ba1bacd308cd8c9f370867ffa0f331450a854c4` `drivers/board/erhai/touch/{PenEvents.h,PenFrame.h,Nt36536.cpp,TouchInject.h,tests/pen-events.cpp}`, `drivers/common/hid/IOKit/hid/IOHIDEvent.h` and `userland/stylus/{ErhaiPen.m,PenSession.h,erhai-pen.c}` (revisions `7cd482ef032460735e7fc1d25d95571fbd0348ad`, `26b350e77ded4583e616ab75061a25171e1a9fa9`, `3308201e33f849fd0f952d32792931f5bc9c2592`, `3bf6357a575cf9656ad0d4abe6d3044fdd18f042`, `00e7d4614fbc5d455597e74ea7f40854e27b6fac`, `422db854c037da00d09441661b6168cc59662d66`, `d1281e476bf7f7822bf24cc655520141b8c87b19`, `b72876d1bfd75c59c6f1eef31f7c83d7c3530713`), adapted to the NT36532E's raw planes, the M80p's Bluetooth reports and Piano's touch path. See `package/PianoTouch/UPSTREAM` |
| `tooling/native/piano-pen-pair/` | BSD-2-Clause-Patent, Copyright (c) 2026 Leo Zhang; the use of CoreBluetooth's pairing agent after AloneAtWar/ShengPenDock, Copyright (c) 2026 AloneAtWar / ShengPenDock contributors | lenzhang/UniXNU-xiaomipad8pro pull request 32 by opufaperuxu06-a11y, `ca0ddb4302` and `86086fecd0`; AloneAtWar/ShengPenDock `7a76430551655a3dd1697298cdb325e6cf23e79c` `src/sheng-pen-dock.m`; see `NOTICE.md` there |
| `tooling/native/piano-pen-pair/PenRadioProtocol.h`, the flow of `PenKeep.h` there; `package/PianoTouch/tests/PenMaps.h` | BSD-2-Clause-Patent, Copyright (c) 2026, NativeGeniSpi contributors; also Copyright (c) 2027 Leo Zhang | Allenwdk/NativeFocusPenPro `30cd94fb43578dc0f741b6e048b37c74c66763ff` `UkePenRadioProtocol.c`, `UkePenRadioProtocol.h`, `UkePenRadio.m`, `UkePenBleBridge.cpp`: the Focus Pen Pro's radio setup and HID report map; see `tooling/native/piano-pen-pair/NOTICE.md` |
| `package/PianoTouch/PenSolver.h`, `PenFloat.h`, `tests/PenSolverReference.inc` | Apache-2.0 (`package/PianoTouch/LICENSES/Apache-2.0.txt`) | yzddmr6/xiaomipad-8pro-mainline `a43f79c27444faff59576b1309e125f037448abc` `device/piano-thp/src/{nvt_stylus.cpp,nvt_stylus.hpp,nvt_stylus_core.cpp,nvt_stylus_core.hpp}`, derived from ianchb/xiaomi-sheng-thp `34046210932d654a4c0df0121ecc31c008f8148c`. The solver in integers for the kernel. `StylusFrame.h` and `PenFrame.h` `PenForce` take protocol facts from the same tree |
| `package/PianoTouch/InjectMove.h` | BSD-2-Clause-Patent, Copyright (c) 2026 yzddMr6 and contributors | yzddmr6/onepluspad-2pro-macos `8ba1bacd308cd8c9f370867ffa0f331450a854c4` `drivers/board/erhai/touch/Nt36536.cpp` (the time an injected touch or pen first moved); revisions `c10c805b390476d67ac9c52683b7edcd138527bd`, `5e4138b1a50a897345a591d7745ae6aef55839c7`. Adapted to Piano's script contacts. |
| package/PianoPower/PianoMca.c and package/PianoUsbHost/PortRole.h | BSD-2-Clause-Patent portions | yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4 drivers/soc/power/UsbcPan.h and drivers/soc/usb/host/Sm8750UsbHost/PortRole.h adapted for Piano. |
| `package/PianoPower/ChargeSource.h`, its calls in `ChargeLink.h` and `PianoPower.cpp` (keepAwake, the published adapter), `tests/charge_source_host.cpp`; see `package/PianoPower/UPSTREAM-full-chargepc-1227` | BSD-2-Clause-Patent portions | https://github.com/yzddmr6/onepluspad-2pro-macos `8ba1bacd308cd8c9f370867ffa0f331450a854c4`, `drivers/soc/power/ChargeFacts.h`, `ChargeSupply.h`, `PowerSourceMap.h`, `ErhaiPower.cpp` and `tests/charge.cpp`, from revisions `bf587a795bea7fddea0913980cc49eb57ce881d2`, `631852a84be95ea6c56735ab7eef3d8b253e1ea4`, `1b47b35b78d94c1631eb02b5663097209abb6301`, `b000ba78bae8b5237c602ec6c85a51dd477d94fb`, `80a6c6f8b36d453f4765455aa36a05b443164c34`, `bd3bb736c66d36b762778b0e094ea8671dd58d09`, `ed6635a0fcc485d1387d453623e7bc2c740db95f`, `e0e7631983377c90e70867ac62e3b29bb1d68ae6`; adapted to Piano's charger firmware types, UCSI snapshot, input rows and worker. |
| `package/PianoPower/PenCharger/` (pen charger: driver, state machine, supply link, pin and I2C helpers, tests; per file in its `UPSTREAM`) | BSD-2-Clause-Patent, Copyright (c) 2026 yzddMr6 and contributors; `Sm8750TimedI2c.h` also Copyright (c) 2026 Leo Zhang | yzddmr6/onepluspad-2pro-macos `8ba1bacd308cd8c9f370867ffa0f331450a854c4` `drivers/board/erhai/pen-charger/{Cps8601Regs.h,PenChargerSession.h,ErhaiPenCharger.cpp,ErhaiPenCharger.json,tests/pen_charger.cpp}`, `drivers/soc/power/{PenLink.h,ErhaiPower.cpp,tests/pen_link.cpp}` and `drivers/common/tlmm/{Sm8750TlmmPins.h,Sm8750TimedI2c.h}` (revisions `909f326cc6403118d0278a2ff86de9442153b734`, `f3fa8dd116a6bbb885dce0ded1075d01ff39c6f5`, `44c2c638a2024078e6f67de9d3bd4ec5389ce1f1`, `e2f541d6508c1921ffe643dae909ff1e95c0798e`, `75c58d9770615326a0de45acbba6cd16186d0c9e`, `51411779c1c485095aa3a2279b3a0cef6e00b57d`, `6a54c5e7bd811de79a84e3c77da35f79b83ba870`), adapted to the SC96231, Piano's Hall dock and its MCA pen boost; `PenSupply.h` and `PenBoard.h` are our own. Hardware facts only from linux-sm8750-piano `7f8d6bedde479a01f4a05d6d0581b43c7fd20a01` |
| `package/PianoUsbHost/` | GPL-2.0-or-later | our own code |
| `package/PianoUsbHost/` | GPL-2.0-or-later, with the parts below | our own code and the parts below |
| `package/PianoUsbHost/NubPower.h`, the QMP SuperSpeed host quirks in `XhciHost.h`/`UsbHostHw.h`, and the 5 s Apple start window in `PianoUsbHost.cpp` | MIT, Copyright (c) 2026 Snapdragon8Elite-Hackintosh contributors | Snapdragon8Elite-Hackintosh v0.7.5 (MIT): `drivers/PianoUsbHost/{XhciPeripheralPower.h,UsbHostPinDPolicy.h,XhciHost.h,PianoUsbHost.cpp}`. Adapted to Piano's connector status, nub and USB 3 switch. |
| `package/PianoUsbHost/UsbPoll.h`, `package/PianoUsbHost/tests/usb_poll_host.cpp` | BSD-2-Clause-Patent, Copyright (c) 2026 Snapdragon-X-Elite-Hackintosh Contributors; test Copyright (c) 2026 Leo Zhang | sqlsec/Snapdragon-Hackintosh PR #126 (`Tinnci/Snapdragon-Hackintosh` `fb55148c2f0e4cbe99edad3d971c94dd4906cd7b`), `tools/stage1-kc/native-usb/X1EUsbPoll.h`: the poll fallback's empty-port (25 ms) and connected-idle (4 ms) backoff; `rest()` returns the sleep in ms. USB4 parts not used. See `package/PianoUsbHost/NOTICE-full-usb-1227.md`. |
| `firmware/patches/0011-pianoPkg-keypad-v6.patch`, `firmware/patches/mu-silicium/0006-pianoPkg-keypad-conin-v6.patch`, and the third hunk of `firmware/patches/0003-pianoPkg-silent-fastboot-banner.patch` | MIT, Copyright (c) 2026 Snapdragon8Elite-Hackintosh contributors | Snapdragon8Elite-Hackintosh v0.7.5 (MIT): `firmware/patches/{0005-pianoPkg-keypad-v6.patch,0006-pianoPkg-quiet-fastboot-banner.patch,mu-silicium/0002-pianoPkg-keypad-conin-v6.patch}`. |
| `package/PianoUsbHost/{PianoUsbHost.cpp,PortRole.h,PortNotification.h,HostTrace.h,NubInterrupt.h,Ucsi.h,XhciHost.h}`, `package/include/PianoUsbcPort.h` and `package/PianoUsbHost/tests/{host_session,port_notification,host_trace,nub_interrupt}_host.cpp` | BSD-2-Clause-Patent upstream portions, Copyright (c) 2026, Leo Zhang. All rights reserved.; Copyright (c) 2026 OnePlus Pad 2 Pro macOS Port Contributors | `yzddmr6/onepluspad-2pro-macos` `38a09264299efaf20e30a490cf6a54df4b4b00dc`, `b5efadc50bc6ba9222f5f2d95e72ce25d63a319e`, `9e71fc6e5680342de78ae8a8626b14fbd5fb3352`, `c5ba54acf81378cf53f3443e47d19df3fde8a40a`, `0aacd487efcf986000b79cef3c199807f30853a5`, `da02c87dd5d2f6e75dbdc932b9545e97f0d58128`, `eacee02193d63722a968182c4755f2f71ac0def7`, `e173eb2bedf88f48fb4c43db21fcde1a5a59e062`, `f6e9cf7e7517afabab57434740c3f44cd9fb5a1e`, `6414644eb4ce5da5d4c10eb304be59956fadea0b`, `8e85e37b2c78d3baa8a2b2b3c723700cefb04351`, `31a81698eb08bd51e6c1e14c9e1d0e71314f69b9`, `b75aa3d7aa7c0c4e107aec5092bbd64e5fe51c1f`, `335dc45b8ff756543f96838e341ab5e4b1dd535c`, `d7b245c2afa000cd04b77f16fe15f2c652eb08b1`, `9ea54d6613a21ff669bedfc4d0d4cf89efffe2f5`, `85505357a899834d96e0d67b8fab71c2ac33dfdf`, `8cdb78d149921a277c3ca50c7acedbe1477f9eec`, `387a5fbac7e0f191c4e71a40f6877f4610c178c8`, `68230b426827bb5e1ddd56886a3aa0ad1e582726`, `f9c02ec8e46b01d1980df33f423c7383f698836c`, `cd82b82cb04b290281646b20506ba24da9bfec9e`, as they stand at `8ba1bacd308cd8c9f370867ffa0f331450a854c4`: `drivers/soc/usb/host/Sm8750UsbHost/`, `drivers/soc/usb/host/tests/`, `drivers/common/include/Sm8750UsbcPort.h`. Adapted to Piano's DIO4485, eUSB2 repeater, notification layout, completion line and connector snapshot. Per revision: `package/PianoUsbHost/UPSTREAM`. |
| `package/PianoUsbHost/gpl-2.0-only/ComboPhy.h` and `package/PianoUsbHost/tests/combo_phy_host.cpp` | GPL-2.0-only, Copyright (c) 2017, The Linux Foundation. All rights reserved. | `yzddmr6/onepluspad-2pro-macos` `387a5fbac7e0f191c4e71a40f6877f4610c178c8`, as it stands at `8ba1bacd308cd8c9f370867ffa0f331450a854c4`, `drivers/soc/usb/host/Sm8750UsbHost/ComboPhy.h`; its origin is Linux `drivers/phy/qualcomm/phy-qcom-qmp-combo.c` through `yzddmr6/linux-sm8750@erhai-v1.0.2`. Piano's word lists and supplies. Licence text beside the file. |
| `package/PianoDwc3/{PianoDwc3.cpp,PianoUsbNet.cpp,Dwc3Gadget.h,UsbSleep.h,UsbIdle.h,LogCursor.h,UsbcPresence.h,UsbCold.h,UsbDomain.h,UsbHandoff.h}` and `package/PianoDwc3/tests/{usb_idle,log_cursor,usb_sleep,sleep_clocks_gdsc,acm_rx}_host.cpp` | BSD-2-Clause-Patent upstream portions, Copyright (c) 2026, Leo Zhang. All rights reserved.; Copyright (c) 2026 OnePlus Pad 2 Pro macOS Port Contributors | `yzddmr6/onepluspad-2pro-macos` `a3b8bade0bfabdf7c6854c331078b5e32c223690`, `9e71fc6e5680342de78ae8a8626b14fbd5fb3352`, `4a4b331af23104d4bddb3bf66a098994cd0b45b6`, `da02c87dd5d2f6e75dbdc932b9545e97f0d58128`, `37f99a3314f08ba3d7ce7ef2c07ca84002b9e44a`, `8b58e9fd1ecd7fef23634f985c307390b0a357de`, `3b83e1361c3a232754fbfdc14a7fe7964be3ff1c`, `3a7ddf2408b37ff7f88eb4326f3cd632ec3bdf7a`, `9a47cd20c90591b19da4df22c8ba0de5a607df83`, `4a3d40fb64a20c787805637f96000017b3855684`, `239f0fe48dd1a8e0e4a97b1ad2af68800ab1c7cd`, `a5be2fe9ae5f8631f6e310b462d865e67bbb52b4`, `81fc5da26dd3089a9db018cf7c1f8deea506126c`, `335dc45b8ff756543f96838e341ab5e4b1dd535c`, `8cdb78d149921a277c3ca50c7acedbe1477f9eec`, as they stand at `8ba1bacd308cd8c9f370867ffa0f331450a854c4`: `drivers/soc/usb/Sm8750Dwc3/`, `drivers/soc/usb/tests/`, `drivers/soc/usb/patches/usb-acm-rx.patch`. Adapted to Piano's PHY, clocks and completion line. Per revision: `package/PianoDwc3/UPSTREAM`. |
| `package/PianoDwc3/DramStage1.h`, `package/PianoDwc3/tests/dram_stage1_host.cpp` | BSD-2-Clause-Patent, Copyright (c) 2026, Leo Zhang. All rights reserved.; Copyright (c) 2026 OnePlus Pad 2 Pro macOS Port Contributors | `yzddmr6/onepluspad-2pro-macos` `1af9ccaad6c0d9207e2683b1752f5393ebee966e`, as it stands at `8ba1bacd308cd8c9f370867ffa0f331450a854c4`, `drivers/common/smmu/DramStage1.h` and `drivers/common/smmu/tests/dram_stage1.cpp`. Leaves are not global, as Piano's shared context needs. |
| `package/PianoDwc3/PianoUsbNet.cpp` (the interface statistics under Skywalk: `sendFrame`, `deliver`) | BSD-2-Clause-Patent portions, Copyright (c) 2026 yzddMr6 and contributors | yzddmr6/onepluspad-2pro-macos `8ba1bacd308cd8c9f370867ffa0f331450a854c4` `drivers/soc/usb/Sm8750Dwc3/Sm8750UsbNet.cpp` (commits `813422ac803f4103bba567cef733316e7fb7825b`, `f3a6ef1ff4eaa5c0bf92c8c6051410f3c1a5dd34`, `1005031379c1f384fd4d13e76e45047933ab3ddc`), copied into this driver's own transmit and session-epoch receive paths; see `package/PianoDwc3/UPSTREAM` |
| `package/common/LogLine.h`, `package/common/tests/log_line_host.cpp` | BSD-2-Clause-Patent, Copyright (c) 2026, Leo Zhang. All rights reserved.; Copyright (c) 2026 OnePlus Pad 2 Pro macOS Port Contributors | `yzddmr6/onepluspad-2pro-macos` `51393eeb3ad14939e3e0c4823488e025b998e46d` and `81fc5da26dd3089a9db018cf7c1f8deea506126c`, as they stand at `8ba1bacd308cd8c9f370867ffa0f331450a854c4`, `drivers/common/log/LogLine.h` and `drivers/common/log/tests/log_line.cpp`. Namespace renamed; used by PianoDwc3 and PianoUsbHost. |
| `package/PianoXhciHost/PianoXhciHost.cpp` (slot 260, `interruptsOn()`), `tooling/k27/xhci-abi.py` (`SERVICE_SLOTS_OURS`, `our_slots()`) | BSD-2-Clause-Patent upstream portions, Copyright (c) 2026, Leo Zhang. All rights reserved.; Copyright (c) 2026 OnePlus Pad 2 Pro macOS Port Contributors | `yzddmr6/onepluspad-2pro-macos` `4a07c1b1899f38cb93f9311ac9164a3a344c4fc9`, as it stands at `8ba1bacd308cd8c9f370867ffa0f331450a854c4`, `drivers/soc/usb/host/Sm8750XhciHost/Sm8750XhciHost.cpp` and `drivers/soc/usb/host/tooling/k27/xhci-abi.py`. Piano's generated declarations and names. |
| `package/PianoPower/PianoPower.cpp`, `UsbcObservation.h`, `UsbcRelay.h`, `ChargeLink.h`, `ChargePolicy.c` (the answer to a port notification, the partner that is a device, fast-charge teardown before shutdown or restart) | BSD-2-Clause-Patent upstream portions, Copyright (c) 2026, Leo Zhang. All rights reserved.; Copyright (c) 2026 OnePlus Pad 2 Pro macOS Port Contributors | `yzddmr6/onepluspad-2pro-macos` `85505357a899834d96e0d67b8fab71c2ac33dfdf`, `bd3bb736c66d36b762778b0e094ea8671dd58d09`, `34fcef158ed23570b7c8761306ffc762e99ab07e`: `drivers/soc/power/{UsbcPan.h,ChargeFacts.h,ErhaiPower.cpp,PumpLink.h}` and `drivers/board/erhai/pump/ErhaiPump.cpp`. Adapted to Piano's port-event claims, QC through property 0x2011, and SC8541 + MCA 5 V shutdown teardown. See `package/PianoPower/UPSTREAM`. |
| `package/PianoDp/{PianoDp.cpp,DpConnector.h,DpPort.h,DpComboPhy.cpp,DpSm8750.cpp,DpSm8750Kernel.cpp}` (the display's pass on the USB-C port's thread, the shared PHY) | BSD-2-Clause-Patent upstream portions, Copyright (c) 2026, Leo Zhang. All rights reserved.; Copyright (c) 2026 OnePlus Pad 2 Pro macOS Port Contributors | `yzddmr6/onepluspad-2pro-macos` `b75aa3d7aa7c0c4e107aec5092bbd64e5fe51c1f`, `9ea54d6613a21ff669bedfc4d0d4cf89efffe2f5`, `387a5fbac7e0f191c4e71a40f6877f4610c178c8`, as they stand at `8ba1bacd308cd8c9f370867ffa0f331450a854c4`: `drivers/soc/dp/Sm8750Dp.cpp`, `drivers/common/include/Sm8750UsbcPort.h`. Adapted to Piano's DP worker and route tickets. See `package/PianoDp/UPSTREAM`. |
| `package/PianoUsbHostStandIn/` | GPL-2.0-or-later | our own code |
| `package/PianoVideo/` | BSD-2-Clause-Patent | our own code (QcomIris / Sm8550VideoCc used as read-only comparisons only, not vendored; mixed provenance — see the exceptions above) |
| `patches/k27/0205` to `0208` (system sleep: RPMh owner, PDC wake sources, RTC) | APSL-2.0, with the new `piano_rpmh.h` and `piano_pdc.h`; `piano_ipcc.h` BSD-2-Clause-Patent; Copyright (c) 2026 yzddmr6 and contributors | `yzddmr6/onepluspad-2pro-macos` `8ba1bacd308cd8c9f370867ffa0f331450a854c4`, `kernel/patches/xnu-12377.121.6/local/` adapted to Piano's routing. Every source commit: `patches/k27/NOTICE-full-suspend-1227.md` |
| `patches/k27/0239-k27-a-sleep-soon-after-a-wake-keeps-its-watchdog-fed.patch` | APSL-2.0, Copyright (c) 2026 yzddmr6 and contributors | `yzddmr6/onepluspad-2pro-macos` `294ca6c09c57392d4fc59c5fa42a5a144adf0a59`, `kernel/patches/xnu-12377.121.6/local/arm64-feed-the-s2idle-watchdog-from-the-PMIC-RTC-alarm.patch`, adapted to `piano_pm.c` |
| `patches/k27/0241` to `0248` (faults of the base that the sister projects repaired) | APSL-2.0, Copyright (c) 2026 yzddmr6 and contributors; 0243 and 0245 Copyright (c) 2026-2027 GuangYiDing and contributors | `yzddmr6/onepluspad-2pro-macos` and `GuangYiDing/OPPO-Pad-Mini-macOS-Release`. Every source commit: `patches/k27/NOTICE.md` |
| `patches/k27/0215` to `0221` and `0223` (16 KiB pages for 64-bit processes), `tooling/k27/user-pages/test_fault_range.c` and `test_page_ends.c` | patches APSL-2.0, tests BSD-2-Clause-Patent; Copyright (c) 2026 yzddmr6 and contributors | `yzddmr6/onepluspad-2pro-macos` `6b9e2943e3e7c56597d4931ef2dc99e86286291d` to `8b97e7445787fa50753fddcfe4c07615040c7dd6`, `kernel/patches/xnu-12377.121.6/local/` and `tests/kernel/`. Every source commit: `patches/k27/NOTICE-16k-pages-1228.md` |
| `package/include/PianoRpmhVote.h`, `package/NativeUfs/UfsSleepClocks.h`, and the system sleep of PianoDwc3, NativeUfs, PianoWifi, PianoVideo, PianoPower and PianoA830 (per file in each `UPSTREAM`) | BSD-2-Clause-Patent, Copyright (c) 2026 yzddmr6 and contributors (portions) | `yzddmr6/onepluspad-2pro-macos` `8ba1bacd308cd8c9f370867ffa0f331450a854c4`, `drivers/common/rpmh`, `drivers/soc/{usb,ufs,wifi,video,power,gpu}`. Every source commit: `patches/k27/NOTICE-full-suspend-1227.md` |
| `tooling/k27/read-sleep-forensics.py`, `tooling/k27/test-read-sleep-forensics.py`, `tooling/k27/piano-suspend/test_ipcc_s2idle.c` | BSD-2-Clause-Patent; Copyright (c) 2026 yzddmr6 and contributors | `yzddmr6/onepluspad-2pro-macos` `8ba1bacd308cd8c9f370867ffa0f331450a854c4`, `tools/read-sleep-forensics.py` and the tests of the same names. Every source commit: `patches/k27/NOTICE-full-suspend-1227.md` |
| `package/PianoVideo/vt/PianoVideoNal.h` and `PianoVideoHEVC.h` | BSD-2-Clause-Patent, Copyright (c) 2026 Leo Zhang | `yzddmr6/onepluspad-2pro-macos` `8ba1bacd308cd8c9f370867ffa0f331450a854c4`, `drivers/soc/video/vt/Sm8750VideoNal.h` and `drivers/soc/video/vt/Sm8750VideoHEVC.h`. Shared reader with Piano bounds, HEVC base-layer and VUI selection with local timing and picture checks. See `package/PianoVideo/vt/UPSTREAM`. |
| `package/PianoVideo/vt/PianoVideoVTEncodeWire.h` (colour extension entries of the encoded sample's format description) | BSD-2-Clause-Patent, Copyright (c) 2026 OnePlus Pad 2 Pro macOS Port Contributors | `yzddmr6/onepluspad-2pro-macos` `8ba1bacd308cd8c9f370867ffa0f331450a854c4`, `drivers/soc/video/vt/Sm8750VideoVTEncoder.h` (`serializeSampleBuffer`). Entry layout and keys adapted. See `package/PianoVideo/vt/UPSTREAM`. |
| `package/PianoVideo/VideoHfi.h`, `VideoEncodeSession.h`, `VideoEncode.h`, `VideoEncodeHEVC.h` and `tests/{VideoEncodePeer.h,enc_host.cpp,enc_hevc_host.cpp,full_session_queue_host.cpp,full_session_geometry_host.cpp}` | BSD-2-Clause-Patent, Copyright (c) 2026 OnePlus Pad 2 Pro macOS Port Contributors and Copyright (c) 2026 Leo Zhang | `yzddmr6/onepluspad-2pro-macos` at `8ba1bacd308cd8c9f370867ffa0f331450a854c4`, `drivers/soc/video/VideoHfi.h`, `drivers/soc/video/VideoEncSession.h`, `drivers/soc/video/VideoEncGeometry.h`, `drivers/soc/video/tests/enc_host.cpp`. Adapted queue publication, paired START, diagnostics, four-pipe scratch, stage, Main10 sizing and tests to Piano’s guarded arenas and SID dispatcher. Revisions `0ca1aba45e47e6c5ad3874afa32ff8aaae773204`, `6a9c5ee23523422a3bcc84669dac3b2a227f62e5`, `ccf606a77484399b5a5483711eadbf17411b1945`, `19da26d859772f3f2cf278840e3f463c271dd984`, `0c8bb83170b84b7c7fe4770b738cc101bd4e5886`, `ae8ab0c391981b0595fc25b262af57fe7730cb72`, `4ff219bd14aca87554156293d5f848cc35ebe2de`, `1d544c9ea8af6ac7b9c7196338d3ae45d04c124f`. VideoHfi.h Origin `lenzhang/UniXNU-xiaomipad8pro` `3365412ecd7bfe63fd7a7c83e309a25c8bec6119`. |
| `package/PianoVideo/VideoEncodeContract.h`, `vt/PianoVideoVT{EncodeWire,Encoder,Contract}.h`, `PianoVideo.cpp` and `tests/{vt_encode_host.cpp,full_session_vt_host.cpp,EncoderPageFixture.h}` | BSD-2-Clause-Patent, Copyright (c) 2026 OnePlus Pad 2 Pro macOS Port Contributors and Copyright (c) 2026 Leo Zhang | `yzddmr6/onepluspad-2pro-macos` at `8ba1bacd308cd8c9f370867ffa0f331450a854c4`, `drivers/soc/video/vt/Sm8750VideoVTEncoder.h`, `drivers/soc/video/vt/Sm8750VideoVTEncHost.cpp`, `drivers/soc/video/vt/Sm8750VideoVTContract.h`, `drivers/soc/video/vt/Sm8750VideoVTHost.cpp`, `drivers/soc/video/tests/vt_enc_host.cpp`, `drivers/soc/video/tests/vt_enc_host_session.cpp`. Adapted Epba, padded and segmented copies, DCI levels and session tests to Piano’s page domain, pinned surfaces, UUID list and native leases. Revisions `0ca1aba45e47e6c5ad3874afa32ff8aaae773204`, `6a9c5ee23523422a3bcc84669dac3b2a227f62e5`, `ccf606a77484399b5a5483711eadbf17411b1945`, `19da26d859772f3f2cf278840e3f463c271dd984`, `0c8bb83170b84b7c7fe4770b738cc101bd4e5886`, `ae8ab0c391981b0595fc25b262af57fe7730cb72`, `4ff219bd14aca87554156293d5f848cc35ebe2de`, `c99d4f6e1c2477b2045036f7f126910bde5bb725`, `99d859374a0ba14bcdd493947586e5d0def44692`, `1d544c9ea8af6ac7b9c7196338d3ae45d04c124f`, `a0fef982cfc06e34dfe3259f71c6d2507975e9ae`. Contract and host Origin `lenzhang/UniXNU-xiaomipad8pro` `3365412ecd7bfe63fd7a7c83e309a25c8bec6119`. See `package/PianoVideo/UPSTREAM-full-session-1227`. |
| `package/PianoVideo/{VideoEncode,VideoEncodeSession,VideoEncodeContract,VideoEncodeHEVC}.h`, `vt/PianoVideoVT{EncodeWire,Encoder}.h` and `tests/{enc_host,vt_encode_host}.cpp` (an app's own rate control: long-term pictures, layers, quantiser of each picture, list of pictures) | BSD-2-Clause-Patent, Copyright (c) 2026 yzddmr6 and contributors | `yzddmr6/onepluspad-2pro-macos` `28042d8d086248266f7535d0fd40b459d5e4d954` and the bound of `4ab9b570`, `drivers/soc/video/{VideoEncGeometry,VideoEncSession}.h`, `vt/Sm8750VideoVTEncoder.h`, `vt/Sm8750VideoVTEncHost.cpp` and `tests/`. Adapted to Piano's bitrate ports, option parser and direct input. See `package/PianoVideo/UPSTREAM-low-latency-0102`. |
| `package/PianoVideo/vt/PianoVideoVTParavirt.cpp` (`publishGuestBus`) | BSD-2-Clause-Patent, Copyright (c) 2026 OPPO Pad Mini (OPD2515) Native macOS Port contributors | OPPO Pad Mini (OPD2515) Native macOS Port `f4ff6db3dac7e27a785eedad8ee604d88bdfd981`, `Opd2515VideoProbe.cpp` (`ensureArmIoVmappleCompatible`). See `package/PianoVideo/UPSTREAM-low-latency-0102`. |
| `package/PianoVideo/vt/PianoVideoVTEncodeWire.h` (`MaxFrameDelayCount` property) | MIT, Copyright (c) 2026 mccding and the Snapdragon8Elite-Hackintosh contributors | Snapdragon8Elite-Hackintosh `7e83fa091e64c07256a39d2b0253f63f8efab82b`, `drivers/PianoVideo/vt/PianoVideoVTEncoder.h`: signed number read-back, the -1..64 clamp and ReadWrite echo, adapted to Piano's property hints and wire dictionary. |
| `package/PianoVideo/vt/PianoVideoAV1.h` | BSD-2-Clause-Patent, Copyright (c) 2026 Leo Zhang | AV1 level 31 mapping design reference, `yzddmr6/onepluspad-2pro-macos` `8ba1bacd308cd8c9f370867ffa0f331450a854c4`, `drivers/soc/video/vt/Sm8750VideoAV1.h` and `Sm8750VideoCaps.h`. See `package/PianoVideo/vt/UPSTREAM`. |
| `package/PianoVideo/vt/` | BSD-2-Clause-Patent | UniXNU-droidvm-piano `706338e309b410a1f04d87eb3ae009612577aedf` (3-file VT frontend, the DEC1745 carve-out) |
| `package/PianoWifi/` | BSD-2-Clause-Patent | UniXNU-sheng `00ba90984e831e4c6ce30ec3d8a56e6434e9f1af` (SM8550 + WCN7850 path) + our own |
| `package/PianoWifi/PianoAwdl/`, `tooling/k27/kext/PianoAwdl.json`, `tooling/k27/build-native-piano-awdl.sh` | BSD-2-Clause-Patent, Copyright (c) 2026 yzddMr6 and contributors. All rights reserved. | yzddmr6/onepluspad-2pro-macos `8ed68e31`: `drivers/soc/wifi/Sm8750AirLink/`, `Sm8750AirLink.json`, `include/Sm8750WifiRadio.h`, `abi/`, `tooling/awdl-abi.py`, `tools/build-support/wifi-kexts.py`; revisions `7a356c88ccf62add67ec4f2251c26e66ba291772`, `396b5e27017c833ed46391c5ad0d3c1379204b6e`, `0f232afe26a6a6ed61196a10de782af0c056efb4`, `1322185f2989cad56185cef8760b2df6396057ca`, `bf8b4fa065c34978b51fe13292285b4c0e3250d9`, `6c62c82c4010312c9ceab38d8a9576af101cceef`, `4f6968eedf8d6ee41041bcd661bab069a08c27ed`. Renamed, on Piano's radio interface and collection. See `package/PianoWifi/PianoAwdl/UPSTREAM` |
| `package/PianoWifi/` (`WifiAwdlBridge.h`, `WifiAwdlFrame.h`, `PianoWifiAwdlGlue.h`, `tests/awdl_bridge_host.cpp`, `tests/awdl_radio_host.cpp`, the event builders of `tests/awdl_transfer_host.cpp`; the AWDL and scan-timer hunks of `PianoWifi.cpp`, `PianoWifi80211.h`, `WifiApple80211.h`, `WifiAssoc.h`, `WifiDmaLayout.h`, `WifiDp.h`, `WifiHtt.h`, `WifiHw.h`, `WifiNet.h`, `WifiWmi.h`) | BSD-2-Clause-Patent, Copyright (c) 2026 yzddMr6 and contributors. All rights reserved. | yzddmr6/onepluspad-2pro-macos `8ed68e31`: the same files of `drivers/soc/wifi/Sm8750Wifi/` and `Sm8750Wifi.cpp`; revisions `a6ebccb800aacd69c70c52c5ebed62ab0c173b1c`, `298ae3004f860208a0b2754fe415aaedf8803c3e`, `6483dc1e7c6fb8e290260cd675c7632a30f5e004`, `fe34b3cb8c2433d885074f3c9698c447b50a6be9`, `c9a186e1330303b9d68d12eb2984e78302478194`, `a808791dcd218b3a0160db104410a54f8755b279`, `580e64f574f4fe85e1ea1cccbba436637b4dbe0e`, `6c2cdadd5e4c68453e18261941b0a2cfa78e71db`, `d39895bbcf822c6da95a1ef360fb53e07ae9dba2`, `d86c31cb9387281d2f22fe01c85b44be523b9803`, `6c62c82c4010312c9ceab38d8a9576af101cceef`, `4f6968eedf8d6ee41041bcd661bab069a08c27ed`. Merged into this driver's receive path, key guard and thread |
| `tooling/userland/airdrop/` | BSD-2-Clause-Patent, Copyright (c) 2026 yzddMr6 and contributors. All rights reserved. | yzddmr6/onepluspad-2pro-macos `8ba1bacd308cd8c9f370867ffa0f331450a854c4`: `image/project-links.sh`, `tests/image/test_seed_settings.py`; revision `a039a53665df94f8f7595689622fef4564ed7a0e`. A task of PianoHelper runs it. See `tooling/userland/airdrop/UPSTREAM` |
| `package/PianoWifi/` (`WifiDp.h`, `WifiHw.h`, `tests/datapath_host.cpp`: A-MSDU verdict per MPDU, checksum engines; `WifiHtVht.h`, `WifiWmi.h`, `WifiDot11.h`, `WifiSta.h`: the firmware's VHT capability) | BSD-2-Clause-Patent; design reference, `ownVhtCap` adapted | yzddmr6/onepluspad-2pro-macos `8ba1bacd308cd8c9f370867ffa0f331450a854c4` `drivers/soc/wifi/Sm8750Wifi` (`ef8a7307`, `3e5b85e2`, `a808791d`, `63a87ea5`, `c9a186e1`), Copyright (c) 2026 yzddMr6 and contributors |
| `package/PianoWifi/` (`PianoWifi.cpp`: `eventSleep`, `linkSleep`, the parked radio's and the log helper's waits; `WifiMhi.h`: `mhiEventPending`, `load64`; `WifiChannels.h`: `ipcrPollRing`; `tests/qmi_host.cpp`) | BSD-2-Clause-Patent, Copyright (c) 2026 yzddMr6 and contributors | yzddmr6/onepluspad-2pro-macos `d98f342d614676700365d8fedf32eae9388cb543`, `6619c95c0471ab63c856fe42df525c47915cc22e`, `f5787f23a80ae1f2520624d6ac3680b9395ac0fb`, `eba9f391cec01274abf18d6aa03e3864b9fd3d83`, read at `8ba1bacd308cd8c9f370867ffa0f331450a854c4`, `drivers/soc/wifi/Sm8750Wifi/{Sm8750Wifi.cpp,WifiMhi.h,WifiChannels.h,tests/qmi_host.cpp}`; adapted: a wake word of its own for the parked radio, the MSI-X route before level 5's waits. See `package/PianoWifi/NOTICE-full-lowmem-1227.md` |
| `package/PianoWifi/` (`WifiDp.h`, `WifiHw.h`, `tests/datapath_host.cpp`: A-MSDU verdict per MPDU, checksum engines; `WifiHtVht.h`, `WifiWmi.h`, `WifiDot11.h`, `WifiSta.h`: the firmware's VHT capability) | BSD-2-Clause-Patent; design reference, `ownVhtCap` adapted | yzddmr6/onepluspad-2pro-macos `8ba1bacd308cd8c9f370867ffa0f331450a854c4` `drivers/soc/wifi/Sm8750Wifi` (`ef8a7307`, `3e5b85e2`, `a808791d`, `63a87ea5`, `c9a186e1`), Copyright (c) 2026 yzddMr6 and contributors |
| `package/PianoWifi/` (`PianoWifi.cpp`, `PianoWifiEthernet.cpp`, `PianoWifi80211.h`, `WifiApple80211.h`, `WifiAssoc.h`, `WifiHw.h`, `WifiNameScan.h`, `WifiRegulatory.h`, `WifiSta.h`, `WifiWlfw.h`, `WifiWmi.h` and their tests: the built-in primary en0, the channel widths per country, the scan entry of a changed name, the choice of access point, the second foundry's board file), `tooling/k27/kext/PianoWifiEthernet.json` | BSD-2-Clause-Patent; adapted | yzddmr6/onepluspad-2pro-macos `8ba1bacd308cd8c9f370867ffa0f331450a854c4`, `drivers/soc/wifi/Sm8750Wifi` (before 2026-12-13 `drivers/soc/wifi/PianoWifi`), Copyright (c) 2026 yzddMr6 and contributors. All rights reserved. Commits `c82527cdd67f2e1cb9d4c939ab56c09989a858e4`, `e06880fd84e294b12872cf320ed47048e30f5aab`, `96558ba75101cb5dd20b5ac7a0aa8fd6dc64e116`, `75c8154c82aeff43d3efc27f21cd2e33bbb4d777` (yzddmr6), `6bf436540f9901a35be2cd3ffebd869e31b9601b`, `7c5844e1c862293cc52c0c6ac13a60496ae412a4` (snwct), `8e42b0e6df9f14d24a7aebdf65077122af35608a` (FAYER-0610). See `package/PianoWifi/NOTICE-primary.md`. |
| `package/PianoWifi/` (`WifiAwdlBridge.h`: `needsFastWake`, `nextWakeMs`; `WifiDp.h`: `dpTrafficPending`; `PianoWifiAwdlGlue.h`, `PianoWifi.cpp`: `turnSleep`; `tests/awdl_bridge_host.cpp`) | BSD-2-Clause-Patent, Copyright (c) 2026 yzddmr6 and contributors | yzddmr6/onepluspad-2pro-macos `750cc6997b7e652ecc28d350f75aa6fa20f9c29f`, adapted; `package/PianoWifi/UPSTREAM` |
| `package/PianoXhciHost/` | GPL-2.0-or-later | our own code |
| `package/SoftwareAES/` | BSD-2-Clause-Patent | UniXNU/SoftwareAES `4a45326da5c2cd6fe6813d79ee43db20805628af` |
| `package/SoftwareAES/{FairPlayDiag.h,NativeAES.cpp}` (AES key selectors 0x89c, 0x89d and 0x8a4) | BSD-2-Clause-Patent | yzddmr6/onepluspad-2pro-macos `2418cbc160feb2b2a9df3b52c9016a3532eaaa5b` |
| `configs/k273-adt.toml` (`/product udid-version`), `tooling/release/compose-step36p16.py` (`BOARD_FACTS`) | BSD-2-Clause-Patent upstream portions | yzddmr6/onepluspad-2pro-macos `c3d687288f97e9f73a32fac44943769deac59976` |
| `configs/k273-adt.toml` (`/defaults no-effaceable-storage`), `tooling/release/compose-step36p16.py` (`BOARD_FACTS`) | BSD-2-Clause-Patent upstream portions | yzddmr6/onepluspad-2pro-macos `415a4f98576a34b8e16cdd1112bb4985370c48de` (`boards/erhai/board.toml`) |
| `tooling/kc/kc-keep.txt` (`com.apple.iokit.EndpointSecurity`, identifier only), `tooling/kc/check-mac-hooks.py`, `tooling/kc/tests/test-check-mac-hooks.py` | BSD-2-Clause-Patent, Copyright (c) 2026 yzddMr6 and contributors, Copyright (c) 2026-2027, Leo Zhang | yzddmr6/onepluspad-2pro-macos `6544300dadba1bdb82b40c69c8ecd38451fa62d1` (`kernel/config/desktop-kc-keep.txt`) and `fb47694a300438899c5e001203c158c0c64b5e85` (`tools/build-support/kc/kc-hooks.py`, `tests/build/test_kc_hooks.py`). See `tooling/kc/UPSTREAM` |
| `tooling/kc/kc-keep.txt` (`com.apple.driver.FairPlayIOKit`, identifier only) | BSD-2-Clause-Patent upstream portions | yzddmr6/onepluspad-2pro-macos `659ea9ea07cb460f2a73f3bb89e0bca153d982f4` (`kernel/config/desktop-kc-keep.txt`) |
| `tooling/native/fastrpc/` (FastRPC public API headers) | BSD-3-Clause | qualcomm/fastrpc `8f59273` (`LICENSE` and `UPSTREAM` included) |
| `tooling/native/fastrpc/src/dspqueue_darwin.c`, `tooling/native/fastrpc/include/dspqueue_shared.h` (the DSP packet queue's CPU side, a port of `src/dspqueue/dspqueue_cpu.c` and `inc/dspqueue_shared.h`) | BSD-3-Clause | qualcomm/fastrpc `8f5927397d1b7c87e6724cb1ddbde956a7f34cab` (Qualcomm licence headers kept; changes listed in `tooling/native/fastrpc/UPSTREAM`) |
| `tooling/native/fastrpc/llama-shim/` (HTP interface client shim for `piano-fastrpc-dspqueue`) | MIT | ggml-org/llama.cpp `e1f7593c3` (local client shim follows the HTP IDL; `llama.cpp` Hexagon host integration lives in [DirectInfer](https://github.com/lenzhang/DirectInfer)) |
| `tooling/native/piano-wifi-supplicant/` (managed joins: `ManagedJoin.h`, `piano-wifi-supplicant.c`; per file in its `NOTICE.md` and `UPSTREAM`) | GPL-2.0-or-later; design and wire reference BSD-2-Clause-Patent, Copyright (c) 2026, Leo Zhang | yzddmr6/onepluspad-2pro-macos `8ba1bacd308cd8c9f370867ffa0f331450a854c4` (`userland/wifi-services/sm8750-wifi-supplicant`; no source excerpts) |
| `tooling/installer/transport.py`, `server`, `70-unixnu-piano-installer.rules`, `tests/test_transport.py` (the installer's USB serial transport; per file and per revision in `tooling/installer/NOTICE-full-serial-1227.md`) | BSD-2-Clause-Patent, Copyright (c) 2026 yzddmr6 and contributors | yzddmr6/onepluspad-2pro-macos `8ba1bacd308cd8c9f370867ffa0f331450a854c4` (`tools/installer/`, `boot/installer/server`, `tests/installer/test_transport.py`; adapted) |
| `tooling/installer/maintenance/` (the serial port in the maintenance RAM image) | GPL-2.0-only; `reboot-bootloader` GPL-2.0-or-later, our own | yzddmr6/onepluspad-2pro-macos `8ba1bacd308cd8c9f370867ffa0f331450a854c4` (`boot/installer/init`) and yzddmr6/xiaomipad-8pro-mainline `9654edb8c` (`initramfs/usb-diag`); adapted |
| `tooling/persist/layout_plan.py`, `test_layout_plan.py` | GPL-2.0-only | yzddmr6/onepluspad-2pro-macos `8ba1bacd308cd8c9f370867ffa0f331450a854c4` (`tools/installer/layout.py`, itself from yzddmr6/onepluspad-2pro-mainline `0d1d32e870c94e5aff06f5b5b01aa5f3372ceaaf` `tools/prepare-dualboot.py`; this model's table and names, sizes policy); every revision: `tooling/persist/NOTICE-full-rollback-1227.md` |
| `tooling/persist/slot_mark.py`, `test_slot_mark.py` | BSD-2-Clause-Patent | yzddmr6/onepluspad-2pro-macos `8ba1bacd308cd8c9f370867ffa0f331450a854c4` (`tools/installer/boot_slot.py`; the disk is an object, `boot_b` is on another LUN) |
| `tooling/persist/boot_hook.py` | BSD-2-Clause-Patent | yzddmr6/onepluspad-2pro-macos `8ba1bacd308cd8c9f370867ffa0f331450a854c4` (`tools/boot-hook.py`; around `tooling/switch/pack-selector.py`) |
| `third_party/irext/` | MIT | github.com/irext/core `471f9688a6639dab16b74c7be26e02a3dbd359b2` (verbatim copy, `LICENSE.txt` included) |
| `third_party/piano-goodix/` | BSD-3-Clause; `piano-goodix-storage-protocol.h` BSD-3-Clause-Clear | github.com/FFT-infra/piano-fedora `fada1c9109d86dc38d6eeb522543ab0e2fb81dd2` (portable Goodix QTEE client library; macOS transport and cancel hooks, enrolment without a Gatekeeper credential there, original headers & licence texts kept) |
| `third_party/qcbor/` | BSD-3-Clause | github.com/laurencelundblade/QCBOR `d38b27141766c17f1a2e85747277d5c9af578452` (v1.6.0 minimal `inc/qcbor/*.h` + 5 C sources, verbatim copy, `LICENSE` included) |
| `tooling/benchmarks/piano-bench.c`, `FrameTraceAnalyze.h`, `metal/`, `tests/test_bench_host.c` | BSD-2-Clause-Patent, Copyright (c) 2026 yzddMr6 and contributors | yzddmr6/onepluspad-2pro-macos `8ba1bacd308cd8c9f370867ffa0f331450a854c4` `userland/bench/` (`erhai-bench.c`, `FrameTraceAnalyze.h`, `metal/`, `tests/test_bench_host.c`); revisions `c10c805b390476d67ac9c52683b7edcd138527bd`, `a942b19cf1a02671626d09460aac2c570fc906dc`, `54e74a1701c963985996d5c29b119a047954f756`, `3be4fafee65f7db8028a54941e79cd1db28661ae`, `0af6ae3fe31cc3fbcfb8051e944fed0ece369783`, `3fe39c5969a990f0136e6fe93811991ce4d9c4d2`, `1fefaf04197a07622a42ac3e3e955639b56b1023`, `f4a63e25a1f74c6737e35157927f9704c860f547`, `e0bc42e5d4f822e2d81f49966401d737a5ec0e44`, `f56aed548fee299276106b0d89a51f53265ce8a3`, `5e4138b1a50a897345a591d7745ae6aef55839c7`. Names, Piano's CPU, battery and touch interfaces, display holds, the external display's counts and the hovering pen adapted. See `tooling/benchmarks/FRAME-TRACE.UPSTREAM`. |
| `tooling/benchmarks/snapdragon-hackintosh/` | MIT, Copyright (c) 2026 sqlsec and the Snapdragon Hackintosh contributors | sqlsec/Snapdragon-Hackintosh `3563c007c6de461a9c6899f8e0ffe091dbd8e971`, verbatim as yzddmr6/onepluspad-2pro-macos `8ba1bacd308cd8c9f370867ffa0f331450a854c4` `userland/bench/snapdragon-hackintosh/` carries it; revisions `9e32954c97c470f9507f70a8c5d780c2af70adc0`, `fc83b45e7eafa1c785d87881a8370ae8b4d68cbd`. `LICENSE` and `ORIGIN.toml` included. |
| `tooling/benchmarks/smallwork/smallwork.c`, `smallwork_best.c`, `pages.c` | BSD-2-Clause-Patent, Copyright (c) 2026-2027 teyuu5757 and the Surface X2 Hackintosh contributors | teyuu5757/Surface-X2-Hackintosh `069e8fd2950f99d469ee5ac67f26ace2b77c15e0` `diagnostics/`; changes in `tooling/benchmarks/smallwork/UPSTREAM` |
| `tooling/bootimg/darwinboot/` | BSD-2-Clause-Patent | UniXNU/DarwinBoot `8544957e04bdc43e2aac9243764ac16979f15c42` (`packed_ramdisk.py` verbatim) |
| `patches/k27/0193-k27-n55-compositor-groups.patch`, `0194-k27-n55-clutch-interactivity.patch`, `0195-k27-n55-amp-interactivity.patch` | APSL-2.0 (see `LICENSES/APSL-2.0.txt`), including Copyright 2026 yzddmr6 | yzddmr6/onepluspad-2pro-macos at `8ba1bacd308cd8c9f370867ffa0f331450a854c4`. `kernel/patches/xnu-12377.121.6/local/priv-let-the-MAC-policies-decide-the-work-interval-privilege.patch` and its .license (`5c8098203f74c520ff78fe01370fb05b4c4a7ccb`, originally prefixed 0104, normalized in `96cd9a6ec0b4705ed70e50cd6c87dca1a51402e2`) restore macOS privilege policy in 0193. `kernel/patches/xnu-12377.121.6/local/sched-keep-the-compositor-s-thread-groups-critical-and-fix-c.patch`, its .license and `tests/kernel/test_sched_clutch_interactivity.c` (`ad43594151adce5ef4c0b2143ec8626ac384c92c`) supply compositor propagation using Piano 0104’s locked marker and saved creator flags, Clutch scoring and pending accounting, adapted to the native AMP queues, and the arithmetic test. Origin for the scheduler changes is sqlsec/Snapdragon-Hackintosh `7ad4c767de76f00c24f1a2bb7c5a42847626f017`, `patches/xnu-x1e/0024-x1e-ui-critical-tg-and-strict-timers.patch`. Existing XNU headers and `patches/k27/NOTICE-ui-critical.md` remain applicable. |
| `patches/k27/0201-k27-work-interval-instance-start-update-finish.patch`, `0202-k27-persona-pidinfo-by-audit-token.patch` | APSL-2.0 (see `LICENSES/APSL-2.0.txt`), including Copyright 2026 yzddmr6 | yzddmr6/onepluspad-2pro-macos at `8ba1bacd308cd8c9f370867ffa0f331450a854c4`, `kernel/patches/xnu-12377.121.6/local/work_interval-serve-instance-start-update-finish.patch` (`ce0e012ab5820915762f9698619f57feb693cc1e`) and `persona-serve-pidinfo-by-audit-token.patch` (`7e14606578a65e47869487f514bd60c3036eebf2`), the changed lines unchanged. `tooling/k27/work-interval-upstream/` is `tests/kernel/test_userspace_abi.c` from the same revision (BSD-2-Clause-Patent). See `patches/k27/NOTICE-full-work-1227.md` and `tooling/k27/work-interval-upstream/UPSTREAM`. |
| `firmware/memory/PianoMemoryFdt.{c,h}`, `PianoBoard.h`, `PianoMemoryMap.inc`, `PianoMemoryAdt.inc`, `MemoryPlan.h`, `stage.py` and `tests/bootram/` | BSD-2-Clause-Patent, Copyright (c) 2026 yzddMr6 and contributors. All rights reserved. See `firmware/memory/LICENSE` and `firmware/memory/UPSTREAM`. | yzddmr6/onepluspad-2pro-macos `8ba1bacd308cd8c9f370867ffa0f331450a854c4` — `boot/darwin/ErhaiMemoryFdt.c`, `boot/darwin/ErhaiMemoryFdt.h`, `boot/darwin/DarwinLoader.c`, `boot/darwin/DarwinBundle.c`, `boot/darwin/DarwinBundle.h`, `boot/darwin/MemoryHandoff.inc`, `firmware/erhai/DiagnosticMemory.c.inc`, `tools/fw-stage-profile.py`, `tools/erhai-memory.py`, `tests/boot/memory_oracle.py`, `tests/boot/test_dynamic_memory.c`, `tests/boot/test_dynamic_memory.py`, `tests/boot/test_memory_map.py`. Adapted the live FDT, SEC descriptor construction, loader handoff and host comparisons for Piano reservations, Mu entry HOB, DarwinBoot ADT slots and installer preflight. |
| `tooling/k27/` | GPL-2.0-or-later | Droid-VM/macOS-DroidVM `11ac316b789d81fc9f734e15645456f536c05141` (`build-native-kext.py`, `NativeKextGlue.cpp`); the kext build recipes and policy headers are our own |
| `tooling/kc/kc-keep.txt` (USB Ethernet, iPhone, serial, camera and Apple accessory bundle identifiers) | BSD-2-Clause-Patent upstream portions | yzddmr6/onepluspad-2pro-macos `30bb1c108702ad613ccabbdc316d0caca78ae8d4`, `9fb6032e030a69d3b559a2c3b040f2562b8d1465`, `a804b66d30425a994da83389f9c4c50c92852183`, `486d3fd8889ea39ae253990e6acf80638c929350`, `394a018ac5452c9144d7bca40e3112d413b240ca`, `e7c68effaef20b24e9d32bfd89d5e4f9a0931b43` (`kernel/config/desktop-kc-keep.txt`, identifiers only; per identifier in `tooling/kc/UPSTREAM.accessories-full-extras-1227`) |
| `tooling/kc/kc_prelink.py` (which personality-only bundles stay in the collection) | BSD-2-Clause-Patent upstream portions | yzddmr6/onepluspad-2pro-macos `112d588a637be2545642ec46a71069056cfc13a7` (`tools/build-support/kc/kc-build.py`, the rule only; adapted to the 27.3 load address of such bundles) |
| `tooling/kc/kc_move.py` and `tooling/kc/tests/row34/test-move.py` | BSD-2-Clause-Patent, Copyright (c) 2026 yzddMr6 and contributors, Copyright (c) 2026, Leo Zhang | yzddmr6/onepluspad-2pro-macos `219fb8a00085abcf02b72681a257bc5d669542b9` (`tools/build-support/collection.py`, `tests/collection/test_eviction.py`), unchanged through `8ba1bacd308cd8c9f370867ffa0f331450a854c4`. The plan is in `kc_layout.py`, code goes only below the kernel's text, and `kc-build.py`'s overlap check follows `readback` of the same file. See `tooling/kc/UPSTREAM` |
| `tooling/kc/kc-keep.txt` (game controller, CD9660, UDF, WebDAV, L2TP and PPPoE bundle identifiers) | BSD-2-Clause-Patent upstream portions | yzddmr6/onepluspad-2pro-macos `2ed0c1410cfd0c4c635e36110626c1d5dbe6bb1d` (`kernel/config/desktop-kc-keep.txt`, identifiers only) |
| `tooling/kc/kc-keep.txt` (game controller, CD9660, L2TP and PPPoE bundle identifiers) | BSD-2-Clause-Patent upstream portions | yzddmr6/onepluspad-2pro-macos `2ed0c1410cfd0c4c635e36110626c1d5dbe6bb1d` (`kernel/config/desktop-kc-keep.txt`, identifiers only) |
| `tooling/k27/piano-swap/test_vm_compressor_kva.c` | BSD-2-Clause-Patent, Copyright (c) 2026 yzddMr6 and contributors | yzddmr6/onepluspad-2pro-macos `25bd3709ea3b059f11671b68b1bc1d6c13299927` `tests/kernel/test_vm_compressor_kva.c`, verbatim. See `patches/k27/full-swap-1227.UPSTREAM`. |
| `tooling/k27/xhci-abi.py` (interrupter routing) and its collection hook | BSD-2-Clause-Patent upstream portions | yzddmr6/onepluspad-2pro-macos `18f9ec31bdb76686bdfc6f60359461b05c82440a` (routing patterns and pre-link placement adapted for Piano) |
| `package/PianoXhciHost/PianoXhciHost.cpp` (primary interrupt override), `package/PianoXhciHost/tests/isochronous_completion.py`, `tooling/k27/xhci-abi.py` (isochronous work word) | BSD-2-Clause-Patent upstream portions | yzddmr6/onepluspad-2pro-macos `8a23d1c11b95ffafcf94838780212e0745eab81f` (test header kept; changes in `package/PianoXhciHost/UPSTREAM`) |
| `patches/k273/0004-amfi-launch-constraint-data.patch` | APSL-2.0 | yzddmr6/onepluspad-2pro-macos `1fc9d07aac36b02e5de04624e9c4199b12de6b16` (`kernel/patches/xnu-12377.121.6/local/codesign-pass-exec-and-the-caller-in-launch-constraint-data.patch`; the process 1 rule and the exports, sampled at Piano's spawn and exec entries; `patches/k273/NOTICE-full-capability-1227.md`) |
| `data/usb-xhci/abi-26C91-mac17j.json`, `tooling/repro/pins-26c91.json` | BSD-2-Clause-Patent upstream portions | yzddmr6/onepluspad-2pro-macos `5b9963ced5759feaf18935c2f136b104ec93a083` (`drivers/soc/usb/host/data/usb-xhci/abi-26C91-mac17j.json`, `pins/apple.lock.toml`; Piano's interrupter routing added, Piano's pins schema) |
| `tooling/k273/decompress-kernelcache.py` (digest from the caller) | BSD-2-Clause-Patent upstream portions | yzddmr6/onepluspad-2pro-macos `90c912a6c7b5e308eb7cd4256be866a5502261fb` (`tools/build-support/decompress-kernelcache.py`) |
| `tooling/k27/kext/PianoUsbHostStackA2.json`, `tooling/k27/kext/ARMPlatformStandIn.json` (AppleUSBAudio with Apple's own AppleAudioClockLibs) | BSD-2-Clause-Patent upstream portions | yzddmr6/onepluspad-2pro-macos `9fb6032e030a69d3b559a2c3b040f2562b8d1465` (the audio part only) |
| `tooling/kc/kc-keep.txt` (SMB, NFS and autofs bundle identifiers) | BSD-2-Clause-Patent upstream portions, Copyright (c) 2026 yzddMr6 and contributors | yzddmr6/onepluspad-2pro-macos `5e80a464860e6de72fb574f6da70cfad8ecb49f1` (`kernel/config/desktop-kc-keep.txt`, identifiers only), unchanged through `8ba1bacd308cd8c9f370867ffa0f331450a854c4`. See `tooling/kc/NOTICE.full-sharefs-1227.md` |
| `tooling/native/piano-osk/` (the on-screen keyboard and desktop touch selection / fullscreen assist; per file in its `NOTICE` and `UPSTREAM`) | BSD-2-Clause-Patent | yzddmr6/onepluspad-2pro-macos `99d7077fe9ae0889d7c428395dc91a27b5b6fb83`, `5a77dded7b4e46f513cb38a2421d0766660eded7`, `292fbeccce2211fc42d32bde9c6d43f68ad249a2`, `fe3b8042a2db45cd47290db3f3e84b2ada8d09dd`, `ca2a842a7e95b34d5a38b721ca2fb94912dadadf`, `99d2b9a1c38a434be5ad628b9edae93be050b299` (`userland/osk`; its touch keyboard follows their #373 by dudu-cyan; frosted `TouchBoard.m`, `TouchFocus.h`, `TouchHands.h`, `TouchLayout.h` and hardware wake listeners are our own); floating pinch mini keyboard, downward key flicks, collapsed quick-restore pill, direct-touch text-selection teardrop handles / Liquid Glass `剪切\|复制\|粘贴\|全选` action bar and 3-finger top-quarter fullscreen pull (`TouchMini.h`, `TouchAssist.{h,m}`, `TouchAssistObjc.h` and extensions in `TouchHands.h`, `TouchLayout.h`, `TouchBoard.{h,m}`, `TouchKeyboard.m`) adapted from GuangYiDing/OPPO-Pad-Mini-macOS-Release `c35cf89582a94cb484649b448839ea98672d941d` (`tools/tablet/OPDTouchControl`, BSD-2-Clause-Patent, Copyright (c) 2026, UniXNU contributors and OPPO Pad Mini (OPD2515) Native macOS Port contributors) |
| `tooling/native/piano-osk/TouchSwipe.h` (`touch_swipe_event`: the events of a trackpad's swipe between pages) | MIT, rewritten in C | vipincr/touch-bridge `b5b82dcc761f533549ceaef85e86ce497bbadb41`, `rust/crates/touchplatform/src/event.rs`, Copyright (c) 2026 theofanisv |
| `tooling/userland/piano-screen-sharing.sh`, `tooling/userland/test-screen-sharing.py` | BSD-2-Clause-Patent, Copyright (c) 2026 yzddmr6 and contributors | yzddmr6/onepluspad-2pro-macos `46ac874ab34fbddc088c3e74c7f4db29247c1ef2`, `image/project-links.sh` (the Screen Sharing preference check and write) and `tests/image/test_project_links.py` (its test); run by PianoHelper instead of `org.erhai.project-links`; per file in `tooling/userland/NOTICE.screen-sharing.md` |
| `userland/piano-thermald/`, `configs/userland.toml`, `tooling/userland/startup-jobs/tasks.h` | BSD-2-Clause-Patent, Copyright (c) 2026 yzddMr6 and contributors. All rights reserved. | `yzddmr6/onepluspad-2pro-macos` at `8ba1bacd308cd8c9f370867ffa0f331450a854c4`, `userland/thermald/{ThermalNotifyMap.h,erhai-thermald.m,tests/thermal_notify_map.c,build.py,org.erhai.thermald.plist}` (original C daemon `4f8f99044d13eb04d7ca2b79d0d9fd9bf8581a2d`, rename `b029257b4515ee4cd3b08d1bc3c2b27b2723c406`, unknown state `95b5bfb0033a2c8cca82c1fa7e0a4c76d4b195a1`, Objective-C and Low Power `86cf7b4d9b107a2dc6ea661ca2c0458fde91dd42`). Adapted for PianoThermal, paired Energy Mode, event cleanup and PianoHelper root supervision. Licence in `userland/piano-thermald/LICENSE`. |
| `tooling/native/piano-panel-rate/piano-panel-rate.c` (the panel's rate in a new combination of displays; record in its `UPSTREAM`) | BSD-2-Clause-Patent, Copyright (c) 2026 yzddMr6 and contributors | yzddmr6/onepluspad-2pro-macos `00d408a6f5abbe0b86a834854471387dba3e5d9d` (`userland/panel-rate/erhai-panel-rate.c`); started by PianoHelper instead of a launchd job; its host test is this project's |
| `tooling/userland/piano-airplay-420.sh` and `tooling/userland/test-airplay-420.py` (sender preference and call assertion) | BSD-2-Clause-Patent upstream portions, Copyright (c) 2026 yzddMr6 and contributors. All rights reserved. | yzddmr6/onepluspad-2pro-macos `image/project-links.sh` and `tests/image/test_project_links.py` at `041e13e343ff6f7f0d35d805c07a1eae7eb6d418`, unchanged for AirPlay at `8ba1bacd308cd8c9f370867ffa0f331450a854c4`. Adapted to PianoHelper's boot and upgrade task, per-key logging and isolated plist tests. |
| `tooling/userland/piano-securetoken.sh` (takes the "no SecureToken" mark off an account) | BSD-2-Clause-Patent, Copyright (c) 2026 yzddMr6 and contributors | yzddmr6/onepluspad-2pro-macos `cec5413a0aa7d824cb3a42757ea11f93b89f2399` (`image/project-links.sh`); adapted: asks the kernel whether it makes tokens, checks the result, one task of PianoHelper |
| `tooling/userland/piano-update-notices.sh`, `tooling/userland/test-update-notices.py` (per piece in `tooling/userland/NOTICE.full-updates-1227.md`) | BSD-2-Clause-Patent, Copyright (c) 2026 yzddMr6 and contributors | yzddmr6/onepluspad-2pro-macos `image/seed_settings.py` at `d5f2616c19fa2a17c73c7f644d54fc39778e1e5f` and `15f6f524e0d85c13b97e2f4e4e39b756022689f4`, `image/disabled-jobs` at `15f6f524e0d85c13b97e2f4e4e39b756022689f4`, `image/project-links.sh` and `tests/image/test_project_links.py` at `8ba1bacd308cd8c9f370867ffa0f331450a854c4` (the software update settings and the disabled notice agent, as one PianoHelper task for new and installed Data stores) |
| `tooling/k273/systemos-shims/` | GPL-2.0-or-later | Droid-VM/macOS-DroidVM `11ac316b789d81fc9f734e15645456f536c05141` (`overlay/systemos-shims/sbin`) |
| `patches/k273/0005-bsd-complete-darwin26-clofork-and-at-syscall-semantics.patch` | APSL-2.0; the header it adds BSD-2-Clause-Patent | yzddmr6/onepluspad-2pro-macos `d46d254b727d1f60556d5a55ee6577eb9ec80753` (`kernel/patches/xnu-12377.121.6/local/bsd-complete-darwin26-clofork-and-at-syscall-semantics.patch`, unchanged); `patches/k273/NOTICE-full-abi-1227.md` |
| `tooling/k273/fd-abi/test_fd_clofork.c`, `tooling/k273/test_darwin26_abi.py` | BSD-2-Clause-Patent | yzddmr6/onepluspad-2pro-macos `d46d254b727d1f60556d5a55ee6577eb9ec80753` (`tests/kernel/test_fd_clofork.c` unchanged; `tests/kernel/test_darwin26_abi.py` with Piano's patch paths and series plan); `patches/k273/NOTICE-full-abi-1227.md` |
| `tooling/native/piano-abi-probe/piano-abi-probe.c` | BSD-2-Clause-Patent | yzddmr6/onepluspad-2pro-macos `81a2e7b6d607b127211fccbd81ded562c957e8a2` (`userland/abi-probe/erhai-abi-probe.c`, Piano's name for its type and temporary directory); `patches/k273/NOTICE-full-abi-1227.md` |
| `tooling/kc/` | GPL-2.0-or-later | our own code; Droid-VM/macOS-DroidVM `abcbc18f4791b9cd4a3b2a52c92ef8382435376d` as the behavior reference (the pinned files did not declare licence terms) |
| `tooling/kernel/` | GPL-2.0-or-later | our own build tooling over XNU `xnu-12377.121.6` (below); recipe follows Droid-VM/UniXNU and Droid-VM/macOS-DroidVM |
| `DirectMetal/` | GPL-2.0-or-later / MIT | Droid-VM/mesa `cecc0e96d7193c72356a31abb0cc589e4fc0415e` + UniXNU-turnip patch sets (digest-pinned; the Mesa tree itself is fetched at build time and never committed); `turnip-a830/frontend/` MIT (NativeMetal contributors), the Mesa patch series MIT, `turnip-a830/plugin/` GPL-2.0-or-later (macOS-DroidVM contributors, Leo Zhang) |
| `DirectMetal/c179/direct/DirectCommands.inc` CoreGraphics surface wait; `DirectDevice.inc` memoryless capability and `direct-a830/render/` transient attachment policy | MIT, Copyright (c) 2026 sqlsec and the Snapdragon Hackintosh contributors | Clean-room adaptations of sqlsec/Snapdragon-Hackintosh `2c65cff6dbbc4b9d576a35dfa07c4706f50223e1` and PR #135 (head `f777d258ab35923cb252aaba0299901c43cb4652`, merge `69a0f6b01c6fcd6b64f3864a43bcd1cc0d99d88f`). Non-drawable CPU-readable IOSurface completion waits; memoryless capability with unbacked GMEM targets, bounded SYSMEM scratch and unused transient attachment elision. Details in `DirectMetal/UPSTREAM`; MIT text in `LICENSES/MIT.txt`. |
| `DirectMetal/direct-a830/air/0081-translator-precise-scalar-math.patch` | GPL-2.0-or-later OR LGPL-3.0-or-later; BSD-2-Clause-Patent upstream portions | Piano precise float changes to steelbrain/metal2vulkan `624bab3918de5b978e1101517abca2b4fa426565` (Anees Iqbal); the angle reduction, power, arc sine and `acosh` parts adapted from yzddmr6/onepluspad-2pro-macos `8ba1bacd308cd8c9f370867ffa0f331450a854c4` (`userland/metal/compiler/{precise,builtins}.cpp`, Copyright (c) 2026 yzddMr6 and contributors; per part in `air/slim-precise/UPSTREAM.md`) |
| `DirectMetal/direct-a830/DirectRdDump.{h,c}` | MIT | Droid-VM/mesa `cecc0e96d7193c72356a31abb0cc589e4fc0415e` (`src/freedreno/common/redump.h`, `src/freedreno/common/freedreno_rd_output.{h,c}`, adapted for Direct `.rd` command-stream dumps) |
| `DirectMetal/direct-a830/air/0079-translator-runtime-matrix-transpose.patch` | GPL-2.0-or-later OR LGPL-3.0-or-later | Piano runtime transpose changes to steelbrain/metal2vulkan `624bab3918de5b978e1101517abca2b4fa426565` (Anees Iqbal, see `air/UPSTREAM.md`) |
| `DirectMetal/direct-a830/air/0080-translator-matrix-products-at-constant-distances.patch` | GPL-2.0-or-later OR LGPL-3.0-or-later; exchange order BSD-2-Clause-Patent | Piano changes to steelbrain/metal2vulkan `624bab3918de5b978e1101517abca2b4fa426565` (Anees Iqbal); the order of the exchanges follows yzddmr6/onepluspad-2pro-macos `a8dc2dbb` (`matrix.cpp`, Copyright (c) 2026 yzddmr6; see `air/slim-matrix/`) |
| `DirectMetal/direct-a830/air/0082-translator-llvm-integer-operations-of-any-width.patch` | GPL-2.0-or-later OR LGPL-3.0-or-later | Piano changes to steelbrain/metal2vulkan `624bab3918de5b978e1101517abca2b4fa426565` (Anees Iqbal, see `air/UPSTREAM.md` and `air/slim-ml/UPSTREAM.md`) |
| `DirectMetal/direct-a830/air/0085-translator-render-commands-in-hardware-terms.patch` | GPL-2.0-or-later OR LGPL-3.0-or-later | Piano changes to steelbrain/metal2vulkan `624bab3918de5b978e1101517abca2b4fa426565` (Anees Iqbal, see `air/UPSTREAM.md`): a render command record holds its draw as an Adreno command processor takes it |
| `DirectMetal/direct-a830/render/DirectRecordedDraw.hpp`, `tests/slim-bundles/` | MIT; the scenes and shaders of `tests/slim-bundles/BundleDraws.inc` MIT AND BSD-2-Clause-Patent | our own code. A draw buffer that calls the packets of an indirect command follows yzddmr6/onepluspad-2pro-macos `8ba1bacd308cd8c9f370867ffa0f331450a854c4` (`userland/metal/mesa/0026-tu-Draw-with-packets-from-memory.patch`), and the scenes its `tests/metal/conformance/cases/IndirectCommands.mm`; Copyright (c) 2026 yzddmr6 and contributors, BSD-2-Clause-Patent. See `tests/slim-bundles/UPSTREAM.md` |
| `DirectMetal/direct-a830/compiler.c`, loops that ask to be unrolled | MIT; method BSD-2-Clause-Patent | Compiling with and without the request, choosing by private memory accesses and the limit follow yzddmr6/onepluspad-2pro-macos `18df90662910bead97be1ca9920b31276260ad6a` (`compiler.cpp`), Copyright (c) 2026 yzddMr6 and contributors; see `air/slim-ml/` |
| `DirectMetal/direct-a830/air/0082-translator-lockstep-loop-turn.patch`, `0085-translator-lockstep-golden-hashes.patch` | GPL-2.0-or-later OR LGPL-3.0-or-later | Piano barrier analysis change to steelbrain/metal2vulkan `624bab3918de5b978e1101517abca2b4fa426565` (Anees Iqbal, see `air/UPSTREAM.md`) |
| `DirectMetal/direct-a830/air/0084-translator-simdgroup-barrier-of-no-memory.patch` | GPL-2.0-or-later OR LGPL-3.0-or-later | Piano barrier analysis change to steelbrain/metal2vulkan `624bab3918de5b978e1101517abca2b4fa426565` (Anees Iqbal, see `air/UPSTREAM.md`) |
| `DirectMetal/direct-a830/air/0085-translator-lockstep-turns-by-remainder.patch` | GPL-2.0-or-later OR LGPL-3.0-or-later | Piano barrier analysis change to steelbrain/metal2vulkan `624bab3918de5b978e1101517abca2b4fa426565` (Anees Iqbal, see `air/UPSTREAM.md`) |
| `DirectMetal/direct-a830/air/0083-translator-system-shader-pointers.patch`, `DirectMetal/direct-a830/tests/slim-system/` | GPL-2.0-or-later OR LGPL-3.0-or-later; tests MIT; BSD-2-Clause-Patent cases | Piano changes to steelbrain/metal2vulkan `624bab3918de5b978e1101517abca2b4fa426565` (Anees Iqbal); requirements and test cases after yzddmr6/onepluspad-2pro-macos `8ba1bacd308cd8c9f370867ffa0f331450a854c4` (`1266c4ef`, `133f2910`, `b41d53e2`, Copyright (c) 2026 yzddmr6 and contributors; per part in `air/slim-system/UPSTREAM.md`) |
| `DirectMetal/direct-a830/gfx/DirectGraphicsXR{,Nir}.h`, `render/DirectXRReference.c`, `tests/xr10*` | MIT | Piano Direct XR10 color conversion and host checks. Original project code using the existing Mesa NIR interface and project Metal measurements. |
| `DirectMetal/direct-a830/gfx/DirectFiniteVaryings.h`, `DirectMetal/direct-a830/tests/slim-draw/` | MIT | Piano clamp of infinite interpolated varyings and draw scenes; own implementation and own measurements on an M5 Pro. The mechanism and the case names follow TurnipMetal in yzddmr6/onepluspad-2pro-macos `8ba1bacd308cd8c9f370867ffa0f331450a854c4` (`userland/metal/compiler/stage_io.cpp`, `tests/metal/conformance/`), BSD-2-Clause-Patent; nothing copied. |
| `DirectMetal/c179/direct/DirectGLState.inc` | BSD-2-Clause-Patent, Copyright (c) 2026 yzddmr6 and contributors | yzddmr6/onepluspad-2pro-macos `8ba1bacd308cd8c9f370867ffa0f331450a854c4`, `userland/metal/driver/MetalSPI.h` (the pipeline descriptor's words for OpenGL) and `userland/metal/driver/Pipeline.mm` (`sampleMask`), adapted to Direct's pipeline description. The complete licence is `LICENSES/BSD-2-Clause-Patent.txt`. |
| `DirectMetal/direct-a830/tests/slim-core/viewport_arrays.inc` | BSD-2-Clause-Patent, Copyright (c) 2026 yzddmr6 and contributors | yzddmr6/onepluspad-2pro-macos `8ba1bacd308cd8c9f370867ffa0f331450a854c4`, `tests/metal/conformance/cases/Raster.mm` (`raster.viewport-array`), adapted to read the recorded packets. The complete licence is `LICENSES/BSD-2-Clause-Patent.txt`. |
| `DirectMetal/direct-a830/render/DirectPassCoverage.hpp` | MIT | Piano choice of tiles for blended passes from the samples the GPU counted in earlier passes of the same shape; own implementation. The idea of deciding from a history of sample counts follows Mesa's Turnip `tu_autotune` (MIT) in the Mesa tree this project builds; nothing copied. |
| `DirectMetal/nam-ssbo-range/` | GPL-2.0-or-later / MIT | our own NativeAdrenoMetal `nam-ssbo-range` source of v0.2.0-dp2 (bridge and frontend patches under per-file SPDX headers — MIT, BSD-2-Clause-Patent or GPL-2.0-or-later; per-part origins in its `NOTICE`); the adapter snapshot `source/work/adapter/` and `turnip-a830/frontend/` MIT (NativeMetal contributors); the bridge is built over steelbrain/metal2vulkan `624bab3918de5b978e1101517abca2b4fa426565` (GPL-2.0-or-later OR LGPL-3.0-or-later; fetched at build time, never committed) |
| `DirectMetal/nam-ssbo-range/source/build/c179-frontend-inputs/piano/DirectMetal/turnip-a830/plugin/0019-plugin-free-wakeup-minimum-frame-time.patch`, `DirectMetal/turnip-a830/test-turnip-abi-contracts.py` (free wakeup from `-minimumFrameTime`) | MIT, Copyright (c) 2026 sqlsec and the Snapdragon Hackintosh contributors; the plugin patch is GPL-2.0-or-later as the plugin | sqlsec/Snapdragon-Hackintosh `d26a3e95fbffde242ab4c4a8cc973cf81fafeb09`, `febb88559296d92bfd8e375a2564c95e39a8ca54` (`tools/stage4-native-metal/X1EFreeWakeup.hpp`): per-display free-wakeup state and refresh read from `CAWindowServerDisplay -minimumFrameTime`, with 24 MHz host-tick and nanosecond fallback. Adapted to installed-lineage plugin 0018's default-on policy, kill file and unified-log lines. See `DirectMetal/UPSTREAM`. |
| `DirectMetal/turnip-a830/mesa/0036-*.patch`, `0037-*.patch`, `0038-*.patch`, `DirectMetal/turnip-a830/va_host.cpp` | MIT | https://github.com/yzddmr6/onepluspad-2pro-macos `bf8be2257466d5e4fda7397f15ea78685550da9c` (`userland/turnip/patches/0050-turnip-darwin-retired-fence-memstore.patch`), `fbae2d542824ecd0d2bc533a4a2ece05d6efcfff` (`0055-turnip-darwin-va-segregate-small-bos.patch`), `30a2e3383ed49047d34c86ab3fd6be699324c478` (`0056-turnip-darwin-va-no-32b-rollover.patch`, `tests/turnip/test_va_segregation.cpp`), `7fd66320b63c6c791483ddff833c9c91682cc322` (`0039-turnip-darwin-bo-cache-panel-budget.patch`); adapted as each patch's header says |
| `tooling/installer/` (the installer on the tablet: its environment, touch interface, backend and transactions; per file and revision in `tooling/installer/NOTICE-full-setup-1227.md`), `tooling/build/support/deb_extract.py` | per file: BSD-2-Clause-Patent; GPL-2.0-only for `init`, `layout.py`, `sensors.py`, the steps of `tools/installer/main.py` in `tablet.py`, and `patches/linux-apfs-rw-linux-7.4.patch` | yzddmr6/onepluspad-2pro-macos `8ba1bacd308cd8c9f370867ffa0f331450a854c4` (`boot/installer/`, `boot/menu/config.py`, `image/macos_release.py`, `pins/installer.lock.toml`, `pins/installer-ui.lock.toml`, `tools/boot-hook.py`, `tools/build`, `tools/build-support/{tablet,desktop,deb_extract}.py`, `tools/installer/`, `tools/installer-build`, `tests/installer/`), Copyright (c) 2026 yzddMr6 and contributors; adapted to this tablet's table, boot chain, volumes and Android files. Parts of it from yzddmr6/onepluspad-2pro-mainline `0d1d32e870c94e5aff06f5b5b01aa5f3372ceaaf` (GPL-2.0-only) and MiCode/Xiaomi_Kernel_OpenSource `45fb9bd6ae5ba2942fc1d53e4b6b46ef76992f71` (`drivers/soc/qcom/socinfo.c`, GPL-2.0-only) |
| `tooling/build/` (`board.py`, `project_identity.py`, `support/{collection,firmware,prebuilt,product_cache}.py`, `tests/`), `boards/piano/modules.toml` (what a release holds and its gate; per file in `tooling/build/NOTICE-full-release-1227.md`) | BSD-2-Clause-Patent, Copyright (c) 2026 yzddmr6 and contributors | yzddmr6/onepluspad-2pro-macos `8ba1bacd308cd8c9f370867ffa0f331450a854c4` (`tools/build-support/`, `tools/board.py`, `tests/build/`) and `bc2eda77bd192b70119296eda79629b93d7e07ee` (`tools/project_identity.py`, `.gitattributes`); adapted |
| `tooling/persist/volumes/` (the macOS system disk made on the tablet; per file and revision in its `NOTICE-full-volume-1227.md`) | per file: BSD-2-Clause-Patent; GPL-2.0-only for `apfs_vm.py`, `installation.py` and three patches; GPL-2.0-or-later for `packed_ramdisk.py`, `apfs-tools/` | yzddmr6/onepluspad-2pro-macos `8ba1bacd308cd8c9f370867ffa0f331450a854c4` (`image/`, `tools/installer/`, `tools/build-support/`), Copyright (c) 2026 yzddMr6 and contributors; parts from yzddMr6/GunyahVM `5ba760ec9fb0e2694f452699f6941527df7d1c04` and Droid-VM/macOS-DroidVM `524d27bf57ae92375aa39e3a81e11727c08973ff`; adapted |
| `tooling/firmware/lzma/` (except `lzma-encode.c`, our own) | public domain (Igor Pavlov) | LZMA SDK 19.00 as tianocore/edk2 carries it in `BaseTools/Source/C/LzmaCompress/Sdk/C`, unchanged (`tooling/firmware/lzma/UPSTREAM`) |
| `tooling/installer/extract-thp-config.py` | MIT | yzddmr6/xiaomipad-8pro-mainline `9eb9c44709af2bf0518d8037fae3e7ae3cf96f8c` (`tools/extract-thp-calibration.py`, unchanged) |
| `tooling/installer/patches/piano-thp-hold.patch` | Apache-2.0 | changes xiaomipad-8pro-mainline `8eb77f92db53d23fa167d561a4bda751da9ff304` `device/piano-thp/src/nvt_touch_core.{cpp,hpp}` (Apache-2.0, modified there from xiaomi-sheng-thp): a contact that is down outlives a weak frame. The installer's image has `piano-thp-live` built from that source (Apache-2.0, MIT and BSD-2-Clause-Patent; its `NOTICE` is in the image under `usr/share/doc/piano-device-support`) with this patch |
| `tooling/build/support/avbtool.py` | MIT | Android `platform/external/avb` `c92ce4cb9a1b6d20a1bc11b7e5864af9f78615bb` (`avbtool.py`, unchanged) |
| `tooling/update/wifi.py`, `tooling/update/udhcpc.script` | BSD-2-Clause-Patent, Copyright (c) 2026 yzddMr6 and contributors | yzddmr6/onepluspad-2pro-macos `8ba1bacd308cd8c9f370867ffa0f331450a854c4`, `boot/installer/erhai-net` and `boot/installer/udhcpc.script`; the changes are in the files' headers |
| `tooling/update/` (the rest) | GPL-2.0-or-later | our own code; package pins from the same revision's `pins/installer.lock.toml`, and the design of a new system folder plus one menu rename, of the desktop as the mark of a healthy start (`image/org.erhai.boot-healthy.plist`) and of the battery limit (`tools/installer/tablet.py`), BSD-2-Clause-Patent |
| `tooling/userland/icloud/` (`piano-account-agents.sh`, `piano-computer-name.sh`, `tests/test_account_agents.py`; per file in its `NOTICE.md`) | BSD-2-Clause-Patent, Copyright (c) 2026 yzddMr6 and contributors, Copyright (c) 2026, Leo Zhang | yzddmr6/onepluspad-2pro-macos `46288ee7ea4c0cc7259c56dc7d84f4b97cf900fb` (`image/project-links.sh`: overrides before the first session), `d1a5973c485aaa1561314a8c45beb81eb17af7e3` (`image/erhai-persist.sh`: a name for each tablet), `8ba1bacd308cd8c9f370867ffa0f331450a854c4` (`image/disabled-jobs`, `tests/image/test_project_links.py`), adapted for Piano |
| `tooling/linux-build/` | per file: BSD-2-Clause-Patent; `apple_aea.py` and `patches/*.patch` GPL-2.0-only (headers unchanged; owner decision 2026-12-05); `sign_macho_4k.py`, `extract-macos-sdk.py`, `gpt-layout.py`, `deploy-esp-multiboot.py`, `standalone_trust.py` MIT | yzddmr6/onepluspad-2pro-macos (`tools/apple_aea.py` at `d3fd1db2a4f42b64acdaab2bb072695a539c533d`; per-file origins in `tooling/linux-build/NOTICE.md`); `apple_aea.py` derives from GunyahVM `src/gunyahvm/macos_aea.py`, format after blacktop/ipsw `pkg/aea` (MIT, reimplemented); the MIT helpers come from `mccding/Snapdragon8Elite-Hackintosh` (MIT, Copyright (c) 2026 mccding and the Snapdragon8Elite-Hackintosh contributors; per-file origins in `tooling/linux-build/NOTICE.md`) |
| `configs/profiles/piano-120hz-v2.toml` | MIT | `mccding/Snapdragon8Elite-Hackintosh` (MIT, Copyright (c) 2026 mccding and the Snapdragon8Elite-Hackintosh contributors; baseline boot-arguments profile for `deploy-esp-multiboot.py`) |
| `tooling/pipeline/linux/` | GPL-2.0-or-later (our own code); `Dockerfile` GPL-2.0-only (header unchanged) and `cc_kext.c` BSD-2-Clause-Patent | yzddmr6/onepluspad-2pro-macos `8ba1bacd308cd8c9f370867ffa0f331450a854c4` (`tools/build-support/Dockerfile`, reduced; the PGO stub of `tools/build-support/kernel.py`). The image it describes is built on the user's computer; it builds there from source, unmodified, at the commits the Dockerfile names: tpoechtrager/cctools-port and markmentovai/bootstrap_cmds (APSL-2.0), tpoechtrager/apple-libtapi (Apache-2.0 with LLVM exception / NCSA), tpoechtrager/apple-libdispatch (Apache-2.0) |
| `tooling/installer/` (`piano-net`, `piano-self-image`, `udhcpc.script`, `transfer.py`, `inputs.py`, `progress.py`, `network.py`, `environment.py`, their tests and `fetch-inputs.py`; per file and per revision in its `NOTICE-full-download-1227.md`), `tooling/linux-build/apple_aea.py` (retries) | BSD-2-Clause-Patent; `fetch-inputs.py` and `apple_aea.py` GPL-2.0-only | yzddmr6/onepluspad-2pro-macos `8ba1bacd308cd8c9f370867ffa0f331450a854c4` (`boot/installer/erhai-net`, `boot/installer/erhai-self-image`, `boot/installer/udhcpc.script`, `boot/menu/config.py`, `tools/fetch-inputs.py`, `tools/apple_aea.py`, `tools/build`, `tools/build-support/tablet.py`, `tools/installer/setup_server.py`, `tools/installer/tablet.py`, `tests/installer/`, `tests/image/test_tablet_assembly.py`, `tests/build/test_build_cache.py`), revisions `d3fd1db2a4f42b64acdaab2bb072695a539c533d`, `5fbdfa6010a9f47d71b6015b433e11c5603467f5`, `cdf557288f963c03422b0eb3cf498cf0ae332f4b`, `a57e2110e67bf8b4c53de4b1a833aa8e3d2472e0`, `483f77769444759005adb96c2324e799f62e4d69`, `38ea8c42a9431bac55d3a2cb53bb661275fa20d0`, `67192047a92818fb9e92cf5e9b5c28411f61c68b`, `75e5a49bff64bcb3347a5d20e9ecc4261d844157`, `1c7630336967666f524d000c7142a8e9d0aaf95f`, `347b0471bd0b8a490a1a788b04ca5b665fcbe2e5`, `cada3f4f9261b7021de89e4c36d1468c0ca4008f`, `e6ee3fe013cd589de1d0426833959a354fda70a4`, `c89fdbd75f8995d08df91e6697d142895dd4545b`, `724158588aa732e94cee789df65a57336d17ba16`, `9dba154c709a5b457bc83b9d90f1ff06bd835c67`, `0f22d68e039cd6d8cf6e794544c9f604114246f0`, `fd9dc1c78b5df6459632873cf357c617e7a77a74`, `358e6bc2e924bfd10bca3a23e64333b048b2ef17`, `282e91deea022337a7bb760a5c55632900edda69`, `2a72a2294a98213665f2022c0a95c946eb1ce1df`, `5530422a6818263d36a36e8be0aa9be994225691`, `41fde04d4c6bb0d15316476abf31aff46b3aaf00`, `827676b3d06555418bc06c50286b9da31532fecc`, `73d6cfa9cbcdaf5fdc07a5ee06fda7dbda638ea1`, `e3919a5c3e7d012f5cb2321f6a3a731ef5f641ec`, `e50eb889e57b2ece6c46cb3b446c2e228c6140e4`, `a0e8420cfc715f0d0b6f43e7f4b22e3a449b9034`, `65739f14ca0638ff6f057bafe6eb867806f1d7e6`, `31a078eb7fcf5f4ee80b002f2e5d0b9d43084559`, `9482002a6f48700d5a3e61f63f79c3c48984d1cf`, `8cbc202725c5405303e51d6f6a4baa6a322665d9`; adapted: this repository's pins and releases, the unit's address from persist, the menu entry `maint-linux`; `fetch-inputs.py` follows GunyahVM `src/gunyahvm/macos_inputs.py` |
| `tooling/userland/account-setup/` (the first account and Setup Assistant's pages; per file and revision in its `NOTICE.md`) | BSD-2-Clause-Patent | yzddmr6/onepluspad-2pro-macos `972bd2b8372e9a31748e6fb1c43c2ed0f07f5545` (`image/project-links.sh`: the managed page file at every start) and, at `8ba1bacd308cd8c9f370867ffa0f331450a854c4`, `image/seed_settings.py`, `image/build_volumes.py`, `image/data-template.sh`, `tests/image/test_seed_settings.py`, `tests/image/test_project_links.py` (feature revisions `cf140834de831ae59a5dcc84263727c189d6011b`, `dd6ac18dae1a5615859a3aa5cd95d3149148b836`, `a506f75f562077f19ff0cebefacbfa6a6428e4dc`, `de98a3311024cb4b75248d252adc098d6872e9b1`, `e6dc5ebf475d8a5a3a8266866724c8f0547d2272`, `26a6050f190755daaeb804dfb7fd804f93240553`, `693959b46934e3aa5a50d1bc13fae209bdc0b55b`, `f845de5d4f9c141f833f6e42b0b83f4c30945abb`); Copyright (c) 2026 yzddmr6 and contributors. Piano: a `PianoHelper` task of its own that also yields to a configuration profile and an unfinished setup, Piano's keyboards, no default account, the Data job in `tooling/linux-build/apfs_vm.py` |
| `tooling/android/PianoBoot/` | GPL-2.0-or-later (our own app); `gradle/wrapper/gradle-wrapper.jar` Apache-2.0 | our own code; the Gradle wrapper jar is the stock Gradle Wrapper (Apache-2.0), **unmodified upstream binary**, SHA-256 `76805e32c009c0cf0dd5d206bddc9fb22ea42e84db904b764f3047de095493f3`, used with the Gradle 8.10.2 distribution (`gradle-wrapper.properties`) |

### Piano boot inventory, boot guard and restart tools

The following adaptations come from yzddmr6/onepluspad-2pro-macos, commit `8ba1bacd308cd8c9f370867ffa0f331450a854c4` for every path below. Copyright (c) 2026 yzddMr6 and contributors. All rights reserved. The code uses BSD-2-Clause-Patent. The complete copyright, grant, conditions and disclaimer are in `firmware/bootmenu/guard/LICENSE`.

| Upstream paths at this revision | Piano destinations and changes |
|---|---|
| `boot/stage0/handoff.h`, `boot/guard/boot_guard.h`, `firmware/boot-manager/BootHandoff.h` | `firmware/bootmenu/guard/{stage0_handoff.h,boot_guard.h,BootHandoff.h,PianoSelector.h,PianoSession.h}` and the selector integration. The CRC handoff follows Piano's selector words. The journal carries stages and menu and fastboot requests alongside the OS counters. |
| `firmware/boot-manager/{ErhaiBootBridge.c,ErhaiGuardStore.h,ErhaiBootTerminal.h,LinuxFdtTransplant.h,unixnu-boot-manager.patch,unixnu-boot-manager.patch.license}`, `boot/darwin/{DarwinLoader.c,Handoff.h}` | `firmware/bootmenu/guard/{PianoBridge.inc,PianoEntries.h,PianoLaunch.inc,PianoGuardStore.h,PianoInventory.h,LinuxFdtTransplant.h}`, `tooling/switch/stage_guard.py` and its sidecar, UniXNULib and DarwinBoot integration. Piano uses EFI Block I/O, per-entry payloads, the entry HOB and an EFI table for the installed targets. |
| `firmware/boot-manager/UiPicker.c` | `firmware/bootmenu/guard/{PianoWait.h,PianoTick.h}`. Piano keeps its own menu, captions and artwork. |
| `drivers/common/boot-mailbox/{BootInventory.h,ErhaiBootMailbox.cpp}`, `drivers/common/privilege/CallerPrivilege.h` | `firmware/bootmenu/guard/{BootInventory.h,CallerPrivilege.h,PianoMailbox.h,PianoStore.h}` and the `package/{PianoDwc3,NativeUfs}` integration. Piano uses its existing selector byte, caller credentials and leased UFS slots. |
| `boot/menu/{__init__.py,config.py,test_config.py}`, `tools/boot-switch/{boot-switch.c,build.py}`, `image/org.erhai.boot-healthy.plist` | `tooling/switch/{menu,boot-switch.c,build.py,org.unixnu.piano.boot-healthy.plist}`. The menu emits Piano paths and both ESP builders use the same candidates. macOS acknowledges startup at login. |
| `tools/boot-switch/linux/{install,stage-uefi-linux,sync-desktop-links,erhai-boot-healthy.service,erhai-boot-inventory.service,org.erhai.boot.android.desktop,org.erhai.boot.macos.desktop,org.erhai.boot.switch.policy}` | `tooling/switch/linux/` with Piano unit and desktop names, the Piano ESP, verified system inventory, Ubuntu staging and retirement of previous launchers. |
| `tests/boot/{test_boot_guard.c,test_stage0.c,test_boot_switch.py}`, `drivers/common/boot-mailbox/tests/inventory.cpp`, `firmware/boot-manager/tests/{test_boot_manager.c,test_menu_watchdog.py}` | `firmware/bootmenu/guard/tests/` and `tooling/switch/tests/`. Tests use the Piano record, staged menu waits and offline package layout. |

### N34 · Standard charge telemetry, bank and limit

yzddmr6/onepluspad-2pro-macos, final sources at
`8ba1bacd308cd8c9f370867ffa0f331450a854c4` under `drivers/soc/power/`.
BSD-2-Clause-Patent, Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
PowerSource.cpp also credits Leo Zhang (2026), adapted from lenzhang/UniXNU-xiaomipad8pro
at `3365412ecd7bfe63fd7a7c83e309a25c8bec6119` (Sm8750Battery.cpp in its
header, PianoBattery.cpp in the donor NOTICE). The protocol and test ancestry
is IssacL04/UniXNU-Pagani-Drivers `drivers/PaganiBattery/` at
`c888efd3ce1b817d13f28783a77cf689cb2255c9`, Copyright (c) 2026, UniXNU
contributors. All rights reserved. Its headers credit UniXNU-sheng
`package/ShengBattmgr.{c,h}` and `package/tests/battmgr_host.c` at 08cde20e.
See `package/PianoPower/LICENSE.full-stats-1227` and
`package/PianoPower/LICENSE.full-stats-1227.protocol` for both BSD-2-Clause-Patent texts.

* `SmcChargeLimit.h`, `ChargeModel.h` (limit bounds), `AppleSMCBridge.{cpp,h}`
  and the charge-state parts of `ErhaiPower.cpp` feed `package/PianoPower/SmcChargeLimit.h`,
  `package/PianoPolicy/{Smc.h,AppleSmc.cpp}` and `package/PianoPower/PianoPower.cpp`.
  CHLS shares Piano's AppleSMC client and applied charge transaction. The PianoPolicy
  integration remains GPL-2.0-or-later with BSD-2-Clause-Patent portions.
* `PowerValues.h`, `PowerSourceMap.h`, `PowerSource.{h,cpp}`, the sample and
  notification paths in `ErhaiPower.cpp` and `protocol/BatteryBattmgr.{c,h}`
  map to `package/PianoPower/{BatteryTelemetry.h,BatteryMap.h,BatteryHealthData.h,ChargerData.h,PianoBattery.h,PianoBattery.cpp,PianoPower.cpp,PianoMca.c}`.
  Piano supplies the parallel bq27z561 readings, MCA, pump and UCSI snapshots.
* `tests/smc.cpp`, `tests/telemetry.cpp`, `tests/power-source/power_source.cpp`,
  `tests/power-source/IOKit/{IOLib,IOService}.h`,
  `tests/power-source/IOKit/pwr_mgt/{IOPM,IOPMPowerSource,RootDomain}.h`,
  `tests/power-source/kern/clock.h`, `tests/power-source/pexpert/pexpert.h`,
  `tests/power-source/libkern/c++/{OSArray,OSDictionary,OSNumber,OSString,OSSymbol}.h`
  and notification cases from `protocol/Test/battmgr.c` map to
  `package/PianoPower/tests/full-stats/`, with Piano host service and caller fixtures.

The monitor binding in `tooling/native/piano-monitor-app/MonitorCore.swift` and
`PianoMonitorApp.swift` uses Piano Swift code (GPL-2.0-or-later) and the fields
read by `userland/menubar/SystemMetrics.m` at
`c5bee20a9044574b9d70caa91ff9fdf89406c2a0` (BSD-2-Clause-Patent).
No ErhaiStatus binary is included.

Feature history for these final blobs, in order. Charge history remains PianoLastCharge.

- `1b47b35b78d94c1631eb02b5663097209abb6301` power: publish the charging protocol and measured power telemetry
- `da10b2d9873394e1acb0983b6d5a05763fdd6c21` power: publish ADSP PbmTimeToEmpty and PbmTimeToFull directly
- `b000ba78bae8b5237c602ec6c85a51dd477d94fb` power: fix AppleRawAdapterDetails array and report adapter capabilities
- `bc56bc2857e9764f5d738b53dcf98a69c391e741` power: publish AppleSmartBatteryPack and BatteryData health fields
- `e25e82276d8d9c68cd70ca7e096686d4eb88baef` power: name the battery pack with a constant serial, not the chip ID
- `a231f8ba97e2bbd704836861566e3a14cf46fe7e` power: publish the battery bank under the pack
- `7f7a2c92dd990a89c26da10727a86767869d284c` power: add AppleSMC CHLS charge-limit endpoint
- `8e61262d6edceceb79617b34c62b374e0511d54a` power: report charge-limit hold in battery state
- `08e82e6add1f168e890b804a059f159801807104` power: document CHLS flag evidence
- `721bf5596bfd1a11ff98d55ec6244d4c886cf708` power: correct the AppleSMC endpoint notes and report the charge limit
- `7c40bbe96f74dff9dc4e0356670258a181b3ed81` power: accept type-0 AppleSMCClient and 0xa8 enumeration calls
- `27e021950d2e066743880f23cdff806384104973` power: retain the last completed charge across USB reconnects
- `8e6a69cfe3eafa2b886deb2fc21282c79df5cd08` power: read and announce the battery at a bounded rate
- `e8425f351821e27c5734483256298096780b9637` tests: cover remaining power-source announce rate edges (#618)

## Kernel and firmware bases (our patches only, pinned by `unixnu.lock`)

No upstream source text is committed under `patches/`, `firmware/patches/`,
`dts/` or `configs/` — they carry our own patch series and board definitions
against these pinned upstreams:

- Apple XNU `xnu-12377.121.6` — apple-oss-distributions `ac9718fb1af618d5ce8678d0dc6e8a58f252216f` (APSL-2.0; the kernel is a user-side build from the user's own sources, never shipped here).
- UniXNU/UniXNU `d830d23b0d19c9322d906c21afeca1d6c54aeffe` and IssacL04/UniXNU-sm8750-common `feaa135df4763e3c19a155402e6b17b124a12e13` (BSD-2-Clause-Patent community layers).
- Project-Silicium/Mu-Silicium `e51cd877e31c8fbb322032dc4cb6715e83d25ad3` with mu_basecore `cfb93724a06ff86ff5ba971413368a7809ee42a5` (BSD-2-Patent/BSD-3-family EDK2 layers); UniXNU/ArmDTPlatform `e8bd8d5de395c6cbc00d762c1bef57dbd15a448d`.
- xiaomi-pad-8-pro-development piano-uefi `31545f9392d5f5c2acae14cec2fa3a0aa1de51d4` (BSD-2-Clause-Patent; the selector follows its contract, and its GPL-2.0 `keys.c` is deliberately not used — see `firmware/selector/NOTICE.md`).

### Piano boot framebuffer handoff

- [yzddmr6/onepluspad-2pro-macos](https://github.com/yzddmr6/onepluspad-2pro-macos),
  BSD-2-Clause-Patent ([licence](LICENSES/BSD-2-Clause-Patent.txt)).
  Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
  Its NOTICE credits UniXNU/DarwinBoot
  `8544957e04bdc43e2aac9243764ac16979f15c42`,
  Copyright (c) 2026, DarwinBoot contributors (BSD-2-Clause-Patent).
- `tools/build` at `56e984648eacfa4324c1fcfbec955e6fbd88ef0c`
  selects graphics for desktop startup. Piano retains the equivalent daily ESP
  and desktop RAM settings in `tooling/persist/build-esp.py` and
  `tooling/k27/build-desktop-images.sh`.
- `boot/darwin/DarwinBoot/Entry.S` and `boot/darwin/DarwinLoader.c`
  at `29db1858f10b20817ff7efae64761a4c938a38db`, as retained at
  `8ba1bacd308cd8c9f370867ffa0f331450a854c4`. Piano keeps the video
  descriptor in boot_args and the existing four-argument entry, with a
  separate entry for extra RAM. The deletion of diagnostic painting is
  adapted in `firmware/patches/darwinboot/0013-DarwinBoot-preserve-boot-picture.patch`
  and `firmware/patches/mu-silicium/0004-preserve-boot-picture-padding.patch`.
  The installed logo or ring replaces the picker within the visible GOP width.
  Padding and the entire frame at kernel entry are preserved.

## Data tables (GPL-2.0-derived register data, no source text)

`data/panel/`, `data/camera/` and `data/dp/` hold register sequences
extracted from the pinned Linux reference `yzddmr6/linux-sm8750-piano`
(branch `piano/dev`; panel `83f0f89bed14a0cb7d582a26e72bced0387870f4`,
camera and DP `7f8d6bedde479a01f4a05d6d0581b43c7fd20a01`, Linux GPL-2.0).
Only numeric register tables are stored, with per-file SHA-256 in each
directory's `MANIFEST` and provenance in its `README.md` (owner data
decision of 2026-11-12); they keep their GPL-2.0-only terms
(`data/LICENSE`).

## Build-time-only inputs (fetched, never committed or shipped)

- Linux `Ath12kWifi` (GPL-2.0) — fetched at build time for the Wi-Fi comparison (`docs/drivers/wifi.md`); absent from the tree.
- Qualcomm `QcomIris` / `Sm8550VideoCc` — read-only comparison references (`package/PianoVideo/UPSTREAM`); absent from the tree.
- IRext database artifacts (MIT) and the Flipper-IRDB remote database (CC0-1.0, `d126fb1b6f1e114c52b4a8c19839ea65e3a9c24d`) — build-time fetches; terms in `tooling/ir/licences/ATTRIBUTION.md`.

## Other attributions
- `patches/k27/0120-k27-host-vm-stats-newer-revision.patch` and its
  `.patch.license` sidecar come from `yzddmr6/onepluspad-2pro-macos`,
  `kernel/patches/xnu-12377.121.6/local/host-vm-stats-newer-revision.patch`
  at `79472b474e148a2a89a67cbc6a0272659746435d`, unchanged through
  `8ba1bacd308cd8c9f370867ffa0f331450a854c4` (APSL-2.0,
  Copyright (c) 2026 yzddmr6 and contributors). Piano installs the same
  XNU change at 0120. A 104-word capacity requests the latest supported
  reply. The superseded `kernel/patches/xnu-12377.121.6/local/host-vm-stats-count-ratelimit.patch`
  from `613ffad7dee2a08f7fd848b87bbac38260ba89b7` was removed upstream
  and is excluded here.

- Piano board profiles and WCN7860 resources (N60), adapted from
  `yzddmr6/onepluspad-2pro-macos` at `8ba1bacd308cd8c9f370867ffa0f331450a854c4`.
  BSD-2-Clause-Patent, Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
  The Wi-Fi driver additionally carries Copyright (c) 2026, Leo Zhang. All rights reserved.
  See `LICENSES/BSD-2-Clause-Patent.txt` and `package/PianoWifi/LICENSE`.
  - `boards/erhai/board.toml` and `tests/installer/test_install.py` at
    `114a05f0fdb85d7e46afa9a89c68aafd5bb7b1a0`,
    `287b3318d7df6a496c9eca446c1bff7151edd5dc` and
    `72a11de7a5edd37191f1b81d4ab09d8ffe6ac651` inform
    `tooling/persist/{board_profile,unit_profile,unit_probe,test_board_profile}.py`.
    Match Piano's protected prefix independently of storage policy and optional IDs.
    `tools/installer/{main,layout}.py` (GPL-2.0-only, Copyright (c) 2026 yzddmr6,
    Origin `yzddmr6/onepluspad-2pro-mainline` `0d1d32e870c94e5aff06f5b5b01aa5f3372ceaaf`,
    `tools/{install,prepare-dualboot}.py`) supplied workflow context only, no source copied.
  - `tools/build-support/wifi.py`, `drivers/soc/wifi/{board-header.py,WifiFirmware.cpp,tests/model_firmware.py}`
    at `287b3318d7df6a496c9eca446c1bff7151edd5dc` and
    `0abc9192d4300af94680d0034687f04a8b6ef63a` inform the named member substitutions
    in `tooling/persist/board_profile.py` and their host tests. Piano reads its local modem volume.
    No donor firmware, board IDs or calibration are included.
  - `boards/erhai/board.toml`, `tools/{boot-hook.py,boot-build-kc.py,installer-build}`,
    `tests/boot/test_boot_compose.py` at `45add43b1d77e21c234e519525937ba9425ae84d`
    and `boot/darwin/ErhaiMemoryFdt.c` at `0bdbf2e421405c4e066af21f1519ccc29edb7ac6`
    supply the ABL tuple edit and bounded token walk adapted in
    `tooling/persist/{board_fdt,test_board_fdt,build-boot}.py` and
    `tooling/bootimg/{build,verify}-ram-images.py`. Piano keeps its live DarwinBoot memory plan.
    `drivers/soc/gpu/erhai/ErhaiGpuInputs.h` and `drivers/soc/gpu/tests/bin-selection.c`
    at `a05111264281281c1b7beaa0c1cbf38224d9cbaf` (header moved to
    `drivers/board/erhai/gpu/ErhaiGpuInputs.h` by `1ba3a506533f10e7d4def3985d04cf5f81bb86a4`)
    informed `tooling/k27/gen-piano-gpu-inputs.py` and the SoC cases. Piano's own GPU
    input set and measured default supply the IDs.
  - `drivers/soc/wifi/Sm8750Wifi/{WifiHw.h,WifiWlfw.h,Sm8750Wifi.cpp,tests/qmi_host.cpp}`
    at `75c8154c82aeff43d3efc27f21cd2e33bbb4d777` supply the chip-bit and file
    availability selection in `package/PianoWifi/{WifiHw.h,WifiWlfw.h,PianoWifi.cpp,tests/qmi_host.cpp}`.
    The membership and digest logic above is adapted in
    `tooling/persist/{wifi_board_header,test_wifi_board_header}.py`, `WifiWlfw.h` and
    `tooling/k27/build-native-piano-wifi.sh`. One generated table drives DMA sizing,
    logging and WLFW downloads. Only the sourced Piano API-1 name is configured.
    The firmware-optional header correction in `drivers/soc/wifi/{board-header.py,tests/model_firmware.py}`
    at `1dffac8659f57de3fa0c19a119fe46060cfe6199` is retained by keeping the
    Wi-Fi table separate from shared pins and rails.


- Last completed charge in `package/PianoPower/ChargeHistory.h`,
  `package/PianoPower/PianoPower.cpp` (composition patch `package/PianoPower/full-history-1227.patch`)
  and `package/PianoPower/tests/{full_history_host.cpp,full_history_replay.py}` adapts
  `yzddmr6/onepluspad-2pro-macos` at `8ba1bacd308cd8c9f370867ffa0f331450a854c4`,
  `drivers/soc/power/ChargeFacts.h`, `drivers/soc/power/ChargeSupply.h`,
  `drivers/soc/power/ChargeModel.h`, `drivers/soc/power/ErhaiPower.cpp`
  and `drivers/soc/power/tests/charge.cpp` (BSD-2-Clause-Patent,
  Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.).
  The source-list rules come from `631852a84be95ea6c56735ab7eef3d8b253e1ea4`,
  and the path order, reasons and APDO decoding from `1bf65a13c1d49c070ebbafea030b0f18e9a38321`.
  History and reconnect tests derive from `27e021950d2e066743880f23cdff806384104973`,
  atomic PPS acknowledgement from `3245083349f2e2b47325f4296ed5400b614dc1ff`,
  and physical attachment handling from `d7942b3dab43def2982e37d3d2540e7adc58f991`.
  The telemetry and capability prerequisites in `drivers/soc/power/ErhaiPower.cpp`,
  `drivers/soc/power/PowerSource.cpp`, `drivers/soc/power/PowerSourceMap.h`,
  `drivers/soc/power/PowerValues.h` and `drivers/soc/power/tests/reserve.cpp`
  (`1b47b35b78d94c1631eb02b5663097209abb6301`,
  `b000ba78bae8b5237c602ec6c85a51dd477d94fb`) inform the distinction between
  measured input, net pack power and advertised ratings. Piano uses UCSI and MCA
  source objects, one packed MCA reply, SC8541 readings, the PMIC and committed
  connector edges, continuous time and the existing PianoLastCharge property.
  See `package/PianoPower/LICENSE.full-history-1227` for the upstream terms.

- `patches/k27/0197-k27-macos-vm-options-encrypted-swap.patch`,
  `0198-k27-macos-swap-budget-kva-compressor.patch`, `0199-k27-free-reserve-4k-parity.patch` and
  `0200-k27-footprint-suspend-debug-only.patch` (APSL-2.0) import from
  yzddmr6/onepluspad-2pro-macos, Copyright (c) 2026 yzddMr6 and contributors,
  `kernel/patches/xnu-12377.121.6/local/`:
  `config-adopt-macos-vm-options-and-encrypted-swap.patch` at
  `129356f7989673dd9fb6b5dd8068536587d4580c` (VM_BASE as it is; it retires the
  pageout-balance patch of `613ffad7dee2a08f7fd848b87bbac38260ba89b7`);
  `vm-restore-macos-swap-budget-and-kva-bounded-compressor.patch` at
  `25bd3709ea3b059f11671b68b1bc1d6c13299927` and
  `39b76e8100ca1d1ad2550c09a141299c766e3121` (Piano adds a floor, the memory
  managed); `vm-scale-compressor-free-reserved-limit-4k-parity.patch` at
  `62ecd36f740fd610535bebbc7d6dd2e15dec9c8c`;
  `vm-scale-4-KiB-macOS-free-page-reserve-limits-to-16-KiB-pari.patch` at
  `ea05de26ac7b14c9d0ed3940ce61e9c1f7581666` (its limits are in 0123);
  `vm-build-the-footprint_suspend-sysctls-only-in-DEBUG-kernels.patch` at
  `d2bca96fff687ab6875790f2ed3b8900afb0db9e`. See
  `patches/k27/full-swap-1227.UPSTREAM`.
- `patches/k27/0156-k27-shared-auth-and-desktop.patch` selects AppleDouble
  following `yzddmr6/onepluspad-2pro-macos` `bb625f3c` (APSL-2.0,
  Copyright (c) 2026 yzddmr6 and contributors).
  See `patches/k27/0156-appledouble.UPSTREAM`.

- Cross-pollinated design references: `yzddmr6/onepluspad-2pro-macos`
  (BSD-2-Clause-Patent, Copyright (c) 2026 yzddMr6 and contributors) — its
  repository hygiene (root `NOTICE`, the `LICENSES/` texts, the bilingual
  `CHANGELOG.md`/`CHANGELOG.en.md` pair) and documentation conventions
  informed ours. For these, facts were read as reference only and no source
  text was copied; code taken from that repository is listed per path (the
  table above and the entry on `package/PianoVideo/` below).
- `tooling/userland/piano-boot-quiet.sh`, the SMB RPC services in `R2_SYS`:
  behaviour after `yzddmr6/onepluspad-2pro-macos`
  `e41017e3236349c7870912f3503ccbf500838148` and
  `7e91e2a7e05e0a7e426c2cd835a522e1a3b653d9` (`image/disabled-jobs`,
  `image/project-links.sh`; BSD-2-Clause-Patent, Copyright (c) 2026 yzddMr6
  and contributors). No source text copied.
- `package/PianoVideo/` AVC/HEVC geometry and tests adapt the design from
  `yzddmr6/onepluspad-2pro-macos` `8ba1bacd308cd8c9f370867ffa0f331450a854c4`,
  `drivers/soc/video/vt/Sm8750VideoVTContract.h`,
  `drivers/soc/video/vt/Sm8750VideoCodec.h` and
  `drivers/soc/video/tests/vt_contract_host.cpp` (BSD-2-Clause-Patent,
  Copyright (c) 2026 Leo Zhang). Piano retains hev1, crops the VT output
  within the SPS picture and checks samples against the active pool.
  See `package/PianoVideo/UPSTREAM` and `package/PianoVideo/vt/UPSTREAM`.
- The cadence and recreation changes in `package/PianoVideo/vt/PianoVideoVTHost.cpp`
  and `package/PianoVideo/tests/cadence_cases.h` are local. Comparison only
  with `yzddmr6/onepluspad-2pro-macos` `8ba1bacd308cd8c9f370867ffa0f331450a854c4`,
  `drivers/soc/video/VideoLoad.h` and `drivers/soc/video/vt/Sm8750VideoVTHost.cpp`
  (BSD-2-Clause-Patent). See `package/PianoVideo/vt/UPSTREAM`.
- `package/PianoVideo/VideoDirectAttributes.h`, `pixelBufferAttributes` in
  `package/PianoVideo/vt/PianoVideoVTContract.h` and the size cases of
  `package/PianoVideo/tests/direct_host.cpp`: adapted from
  `yzddmr6/onepluspad-2pro-macos` `c5dee36f` (`d49f153e`, `a4cc9c7e`;
  `drivers/soc/video/VideoZeroCopy.h`, `vt/Sm8750VideoVTContract.h`,
  `tests/direct_host.cpp`), BSD-2-Clause-Patent, Copyright (c) 2026 yzddmr6
  and contributors; the changes are in `package/PianoVideo/UPSTREAM`.
- The controlled stop and restart of the video core in
  `package/PianoVideo/VideoBringup.h` and `PianoVideo.cpp`, and the restart
  cases of `package/PianoVideo/tests/bringup_host.cpp`: adapted from
  `yzddmr6/onepluspad-2pro-macos`
  `0d74c15ef5d8285bb44c1b482db830c3f487cbe4`
  (`drivers/soc/video/Sm8750Video.cpp`, `VideoBringup.h`,
  `tests/bringup_host.cpp`), BSD-2-Clause-Patent, Copyright (c) 2026 yzddmr6
  and contributors; the changes are in `package/PianoVideo/UPSTREAM`.
- `package/PianoThermal/StorageVote.inc` (the clock floor storage asks for)
  is adapted from `yzddmr6/onepluspad-2pro-macos`
  `8ba1bacd308cd8c9f370867ffa0f331450a854c4` (`475653ff`,
  `drivers/soc/thermal/SchedulerCallbacks.inc`), BSD-2-Clause-Patent,
  Copyright (c) 2026 yzddMr6 and contributors. When
  `package/NativeUfs/UfsVotes.h` asks for memory and clock follows the same
  repository's `a8333dca` and `475653ff`; no code of theirs is in that file.
  The changes are in `package/PianoThermal/UPSTREAM` and
  `package/NativeUfs/UPSTREAM`.
- `data/panel/nt36532-csot-on-command.tbl`, the choice of the panel's table by its ID pin in `package/PianoDpu/{DpuPanel.h,DpuCold.h}` with
  its host tests, and the reader of the Android DT table in `tooling/panel/check-stock-dtbo.py` are by opufaperuxu06-a11y
  (pull request #31); they carry this repository's licences (GPL-2.0-or-later, `package/PianoDpu` as its files say).
- `scripts/fetch-pins.py` was first written by SorasakiHinaHusband (pull request #2); it carries this repository's licence (GPL-2.0-or-later).
- `tooling/camera/extension/` is our code based on UniXNU-piano `87bc68f2` (BSD-2-Clause-Patent); it carries this repository's GPL-2.0-or-later.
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
  - `drivers/soc/camera/CameraLease.h`, `CameraStream.h`, `Sm8750Camera.cpp` and
    `tests/camera_host.cpp` from `685abc0774e7cd144c3a64b97666d9e85fac847c`,
    `80c08064956e6487cccdd42259d096cb46a66d66`,
    `a8ea7803487eafc005c06620c6f59050c737eb84` and
    `6ab5b173ead44024344311e0f08a49e6237adf36` map to
    `package/PianoCamera/CameraAntiBanding.h`, `CameraStream.h`, `PianoCamera.cpp`
    and `tests/camera_host.cpp`. Adapted to Piano's S5KJN1/OV32D40 timing, RAW
    and NV12 live metering, existing receiver interrupt, lease handover and sleep.
  - `userland/camera-extension/ErhaiCameraExtension.m` from
    `0f170c4a59f52a4ba78203c4b9b8f229ec399751` and
    `e90211e4680e0080334387d7ce6921540edc3aec` maps to
    `tooling/camera/extension/CameraAntiBanding.h`, `PianoCameraApp.m` and
    `PianoCameraExtension.m`. Piano uses its extension preferences domain,
    app controls, capture timestamps, generation cancellation and single-pipeline handover.
    `3449813c67532ff875cd097e7cb79b736eda7c7f` unified the donor ISP.
    Piano retains its existing shared preview and system capture pipeline.
- The first picture of a start, `firmware/start-picture/avatar.png`, was supplied by the project's maintainer.
- The boot picker and Startup Disk use artwork from `firmware/bootmenu/icons/`. The macOS, HyperOS, Ubuntu and Windows names and logos are trademarks of their respective owners and identify the corresponding boot targets. The picker's font masks are rasterizations of the Apple system font.
- Toolchain outputs are built with Apple's Xcode/KDK toolchain; no Apple binary payload is committed to or distributed by this repository.
### Piano pen refresh demand (N03)

Adapted from **yzddmr6/onepluspad-2pro-macos** at
`8ba1bacd308cd8c9f370867ffa0f331450a854c4`, BSD-2-Clause-Patent.
Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
Copyright (c) 2026, Leo Zhang. All rights reserved.
See `package/PianoDpu/penrate/LICENSE`, `LICENSE.Dpu` and `LICENSE.Touch`.

- `drivers/common/include/Sm8750DpuSteady.h`, `drivers/board/erhai/touch/Nt36536.cpp`,
  and `drivers/soc/display/Sm8750Dpu/{Sm8750Dpu.cpp,DpuFlip.cpp,DpuFlip.h,DpuFlipKernel.h,tests/dpu_flip_host.cpp}`
  → `package/PianoDpu/penrate/{PenClient.h,PenDemand.h,tests/}` and the
  `PianoDpu.cpp`, `DpuIdle.h`, `DpuRefresh.h`, `DpuSlices.cpp` integration. The request lasts
  for the connection. Piano uses its bonded timing latch at frame start.
- `userland/panel-rate/erhai-panel-rate.c`
  → `tooling/native/piano-panel-rate/piano-panel-rate.c`: 120 Hz in place of
  144 Hz while the pen is in use, as an app-only mode change.
- Source revisions (selected hunks only) are
  `00e7d4614fbc5d455597e74ea7f40854e27b6fac` (session),
  `00d408a6f5abbe0b86a834854471387dba3e5d9d` (rate agent),
  `a6c403d9fc76edc97e998ac7d87583ee7dcaedf7` (receive-only status),
  `460974573f0a562a165a059e622b5a2c3cccced3` (still frames),
  `b72876d1bfd75c59c6f1eef31f7c83d7c3530713` (pen demand and restoration)
  and `efaf434b7120c3cc3df8fb6880653db12fa617b7` (complete the long frame).


## Piano display scanout and capture

The DISP2 UBWC handoff, NV12 underlay and scanout reader in `package/PianoDpu`,
`package/NativeGopDisplay` and `DirectMetal/c179/direct/DirectScanout.inc`
are UniXNU-piano contributions under GPL-2.0-or-later. The display and
capture design was compared with onepluspad-2pro-macos at
`8ba1bacd308cd8c9f370867ffa0f331450a854c4` (BSD-2-Clause-Patent).
No code from that project is included in this contribution.

### Piano pen refresh demand (N03)

Adapted from **yzddmr6/onepluspad-2pro-macos** at
`8ba1bacd308cd8c9f370867ffa0f331450a854c4`, BSD-2-Clause-Patent.
Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
Copyright (c) 2026, Leo Zhang. All rights reserved.
See `package/PianoDpu/penrate/LICENSE`, `LICENSE.Dpu` and `LICENSE.Touch`.

- `drivers/common/include/Sm8750DpuSteady.h`, `drivers/board/erhai/touch/Nt36536.cpp`,
  and `drivers/soc/display/Sm8750Dpu/{Sm8750Dpu.cpp,DpuFlip.cpp,DpuFlip.h,DpuFlipKernel.h,tests/dpu_flip_host.cpp}`
  → `package/PianoDpu/penrate/{PenClient.h,PenDemand.h,tests/}` and the
  `PianoDpu.cpp`, `DpuIdle.h`, `DpuRefresh.h`, `DpuSlices.cpp` integration. The request lasts
  for the connection. Piano uses its bonded timing latch at frame start.
- `userland/panel-rate/erhai-panel-rate.c`
  → `tooling/native/piano-panel-rate/piano-panel-rate.c`: 120 Hz in place of
  144 Hz while the pen is in use, as an app-only mode change.
- Source revisions (selected hunks only) are
  `00e7d4614fbc5d455597e74ea7f40854e27b6fac` (session),
  `00d408a6f5abbe0b86a834854471387dba3e5d9d` (rate agent),
  `a6c403d9fc76edc97e998ac7d87583ee7dcaedf7` (receive-only status),
  `460974573f0a562a165a059e622b5a2c3cccced3` (still frames),
  `b72876d1bfd75c59c6f1eef31f7c83d7c3530713` (pen demand and restoration)
  and `efaf434b7120c3cc3df8fb6880653db12fa617b7` (complete the long frame).

## Data store sizing (STORAGE-001/002)

The 8 MiB Data I/O limit and the split lane sizing (up to 8 lanes of 1 MiB at
`data-store-split=8`) adapt the throughput bounds of
**Snapdragon8Elite-Hackintosh** `fef96b1` (`drivers/NativeUfs`,
`drivers/NativeRamBlock`) under the MIT license (`LICENSES/MIT.txt`),
Copyright (c) 2026 mccding and the Snapdragon8Elite-Hackintosh contributors.
Piano keeps its own 1024-entry PRDT (4 MiB per command) and stage-pool split
code; see `package/NativeRamBlock/SplitDirect.h`.

<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
### Piano camera preview (N72)

Adapted from **yzddmr6/onepluspad-2pro-macos** at `8ba1bacd308cd8c9f370867ffa0f331450a854c4`, BSD-2-Clause-Patent (see `LICENSES/BSD-2-Clause-Patent.txt`). Copyright (c) 2026 yzddMr6 and contributors. All rights reserved. The camera driver portions retain the upstream Origin https://github.com/lenzhang/UniXNU-xiaomipad8pro commit `751a0a12a6169c1af1d1d9f3e2b7ae2a8bd004cb`, Copyright (c) 2026, Leo Zhang. All rights reserved. Piano modifications to existing GPL-2.0-or-later files retain their licence.

- `userland/camera-extension/ErhaiCameraExtension.m` at `0f170c4a59f52a4ba78203c4b9b8f229ec399751`, `3449813c67532ff875cd097e7cb79b736eda7c7f` and `e90211e4680e0080334387d7ce6921540edc3aec` → `tooling/camera/extension/CameraOutput.h` and `tooling/camera/extension/PianoCameraExtension.m`. Publish each completed RAW frame at sensor cadence for either camera, with Piano's per-sensor geometry, client format negotiation and hardware NV12 path.
- `drivers/soc/camera/CameraIsp.h` at `d34d94c005a120a0f75074935027d65950d5dd5c` and `drivers/soc/camera/ErhaiCameraIsp.h` at `3449813c67532ff875cd097e7cb79b736eda7c7f`, `e90211e4680e0080334387d7ce6921540edc3aec` and `01817642b2b03aaf0114092208b8ad24dc3bf121` → `package/PianoCamera/CameraIsp.h` and `tooling/camera/CameraLiveIsp.h`. Share once-initialized sRGB conversion across scalar and live callers with Piano's 4096-step scale and existing sensor colour and shading.
- `drivers/soc/camera/tests/camera_sensor_host.cpp` at `d34d94c005a120a0f75074935027d65950d5dd5c` (GPL-2.0-only, see `LICENSES/GPL-2.0-only.txt`) → `tooling/camera/extension/tests/full_pipeline_transfer_host.c`. C ramp, monotonicity, edge values, shared table and transfer cost for Piano dimensions.
- `drivers/soc/camera/CameraStream.h` and `drivers/soc/camera/tests/camera_host.cpp` at `d27071b921efd4aedd4d386aca8ba4eb1737b938`, with the interrupt loop at `a8ea7803487eafc005c06620c6f59050c737eb84` and frame invalidation at `6ab5b173ead44024344311e0f08a49e6237adf36` → `package/PianoCamera/CameraStream.h`, `PianoCamera.cpp`, `PianoCameraABI.h` and `tests/camera_host.cpp` in that package. Alternate two guarded Piano scatter-backed targets in one translating window, share completed bytes across ring publication, exposure and focus, and exercise the IRQ drain and quarantine.
- `userland/camera/App.m`, `userland/camera/CameraClient.m` and `userland/camera/CameraFrame.h` at `3449813c67532ff875cd097e7cb79b736eda7c7f`, `e90211e4680e0080334387d7ce6921540edc3aec`, `01817642b2b03aaf0114092208b8ad24dc3bf121` and `1fba63b0a5f304f51b671335659aaa64ae8e70c5` → `tooling/camera/extension/PianoPreview.h`, `PianoPreview.m`, `PianoCameraApp.m` and `PianoCameraCapture.m`. Adapt the single-frame preview, camera switch, photo and shutdown to an AVFoundation subscriber in the existing activation app. Use Piano's CMIO sensor IDs and already converted native samples. `userland/camera-extension/build.py` and `userland/camera-extension/org.erhai.camera.extension.plist` at `0f170c4a59f52a4ba78203c4b9b8f229ec399751` and `e90211e4680e0080334387d7ce6921540edc3aec` map to `tooling/camera/extension/package-camera.py` using Piano's existing system extension installation.
- `drivers/soc/camera/Sm8750Camera.cpp` at `80c08064956e6487cccdd42259d096cb46a66d66` and `userland/camera-extension/ErhaiCameraExtension.m` at `8ba1bacd308cd8c9f370867ffa0f331450a854c4` → `package/PianoCamera/PianoCamera.cpp` and `tooling/camera/extension/PianoCameraExtension.m`. Wait for wake under the service lock, restart a clean sleep interruption, and preserve Piano handover semantics.
- `userland/camera-extension/tests/isp_host.c` at `0f170c4a59f52a4ba78203c4b9b8f229ec399751`, `3449813c67532ff875cd097e7cb79b736eda7c7f`, `e90211e4680e0080334387d7ce6921540edc3aec` and `01817642b2b03aaf0114092208b8ad24dc3bf121` → `tooling/camera/extension/tests/full_pipeline_preview_host.m`. Exercise gain changes, both mountings, BGRA equality and restart with Piano's production stream and AVFoundation delegate.

## Direct A830 image formats

The format encodings and layout and view rules in
`DirectMetal/direct-a830/tex/` are adapted from Mesa
`src/freedreno/fdl/{fd6_format_table.c,fd6_layout.c,fd6_view.cc}` at
`cecc0e96d7193c72356a31abb0cc589e4fc0415e` under the MIT license.
Copyright © 2016, 2018 Rob Clark, © 2018–2019 Google, Inc.,
© 2016 Red Hat, © 2016 Bas Nieuwenhuizen and © 2021 Valve Corporation.

Direct compute ray queries in `DirectMetal/c179/direct/DirectRay*.inc`,
`DirectBvh.inc`, `DirectAcceleration.inc` and `tests/ray*` are local
UniXNU-piano work under MIT. The host fixture executes the project's
Direct A830 BVH kernels on the CPU and uses the unit-triangle reference
vectors from `DirectMetal/direct-a830/rt/runner.cpp`.

The packed depth/stencil transfers in
`DirectMetal/direct-a830/render/DirectDepthResolve.hpp` and the
`DirectMetal/direct-a830/tests/depthplus*` host fixtures are local MIT
contributions. They use the Direct A830 layout and format rules above.

## Direct A830 degenerate primitives

Direct's `PC_DGEN_RAST_CNTL` hardware setting follows the workaround documented by
Danylo Piliaiev in Mesa commit `e9532f4a05d0dc39de45772451b53e654d2616a7` (MIT).

## Piano foreground torch

[yzddmr6/onepluspad-2pro-macos](https://github.com/yzddmr6/onepluspad-2pro-macos), final source snapshot
`8ba1bacd308cd8c9f370867ffa0f331450a854c4`. BSD-2-Clause-Patent.
Copyright (c) 2026, Leo Zhang. All rights reserved.
Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro, `751a0a12a6169c1af1d1d9f3e2b7ae2a8bd004cb`.
Retain the notices, terms, patent grant and disclaimers in
`package/PianoTorch/LICENSE.torch-upstream` and `package/PianoTorch/LICENSE.project-upstream`.
The original driver provenance is in `package/PianoTorch/UPSTREAM.torch` and its licence sidecar.
Piano modifications and existing code retain their file licences.

- `drivers/common/log/{LogLine.h,tests/log_line.cpp}` at `51393eeb3ad14939e3e0c4823488e025b998e46d`
  and its driver integration at `9c992f06f6f22175b5aa57d80136b499ead59ba6` go to
  `package/PianoTorch/{LogLine.h,tests/log_line.inc,PianoTorch.cpp}` with the PianoTorch prefix.
- `drivers/common/privilege/CallerPrivilege.h` at `c3fdbb9ff853100af1d4471143fb9e86842a22a2`
  goes to `package/PianoTorch/CallerPrivilege.h` for the root and console task checks.
- `drivers/soc/torch/Sm8750Torch.cpp`, `Sm8750TorchClient.h`, `TorchCore.h` and `tests/torch_host.cpp`
  in that directory go to `package/PianoTorch/{PianoTorch.cpp,PianoTorchClient.h,TorchCore.h,tests/pm8550.inc}`.
  The initial service and tests come from `bf587a795bea7fddea0913980cc49eb57ce881d2`,
  renamed at `b029257b4515ee4cd3b08d1bc3c2b27b2723c406`. The changes remove diagnostics
  (`1549b77d46e4b8a9c259c5693a31af85214f7101`), sample and restore the PM8550 thermal thresholds
  (`c2c8ba10d3b8145b9e80a14a407a45d228569b4a`), distinguish opens from shorts
  (`d6366a9b497a5df414f4d2ed9b250f29922cd0e8`) and publish level changes to console clients
  (`0d45a3ca0b1c706ce2630391a283fd5cd7fdd72e`). The adaptation uses Piano's paired channels,
  current, sensor readings, power contract and SPMI headers. Console ownership follows queued and active requests.
- `userland/torch/{erhai-torch.c,erhai-torch-args.h,tests/args_host.c}` goes to
  `tooling/native/piano-torch/{piano-torch.c,piano-torch-client.h,piano-torch-args.h,tests/args_host.c}`.
  The same initial, rename, duration and console revisions above include program-name support from
  `05b83742ce1ac6935336eb9eaa279bd16723111a` and comment edits from `41927073d73dd91db3998168c6c1fe659d311170`.
  The CLI and Swift panel share the Piano registry request and read back the effective current.
- The flashlight control from `boards/erhai/status-profile.json5` at
  `0d45a3ca0b1c706ce2630391a283fd5cd7fdd72e` and `9d43b5998d5703e84f4711585e1496449c71a7a7`
  maps to `tooling/native/piano-torch/{TorchCommands.swift,TorchPanel.swift}` and the flashlight
  tile and rows of `tooling/native/piano-monitor-app/Panel/` using Piano's four levels.
  The SwiftUI implementation uses the profile contract. No external application binary or source is included.

## N63 · Native driver identifiers and console records

Source [yzddmr6/onepluspad-2pro-macos](https://github.com/yzddmr6/onepluspad-2pro-macos) at `8ba1bacd308cd8c9f370867ffa0f331450a854c4`. The following changes use BSD-2-Clause-Patent except for the APSL-2.0 kernel patch.

* `fca7e164875409a0481907bffda6436acebf2af5` — `tools/build-support/kc/kc-build.py` and `tests/collection/test_native_uuid.py` → `tooling/kc/kc_prelink.py`, `tooling/kc/kc-build.py` and `tooling/kc/tests/test_native_uuid.py`. Use Piano’s native header writer, segment order, kmod layout, pointer list and synthetic object fixture. Both UUID consumers use the same linked result.
* `51393eeb3ad14939e3e0c4823488e025b998e46d` — `drivers/common/log/LogLine.h` and `drivers/common/log/tests/log_line.cpp` → `package/PianoVideo/LogLine.h` and `package/PianoVideo/tests/log_line.cpp`. Use a local include and the Piano namespace.
* `ae65696dbc5ba0dfd2616354b4b744e920e3a92c` and `641a229e67e459bf1c568de4714cedf06a32119a` — `drivers/soc/video/{VideoBringup,VideoSmmu,VideoOps}.h` → same headers in `package/PianoVideo/`. Retain Piano's two context banks, sticky first fault and sync timeout evidence. Remove the per-store trace.
* `155b6a862957a03e4f26116e13e943a7cee459ad` — `drivers/soc/video/{VideoBringup,VideoFirmware,VideoHfi,VideoOps,VideoPower,VideoRpmh,VideoSession,VideoSmmu}.h` and `drivers/soc/video/tests/{bringup_host,direct_host,session_host,stream_host}.cpp` → corresponding `package/PianoVideo/` headers and tests including `VideoArena.h`, `VideoEncodeSession.h`, `tests/arena_pages_host.cpp` and `tests/full_log_core.cpp`. Use Piano's existing playback detail control, register model, queue transcript and firmware debug buffer.
* `9c992f06f6f22175b5aa57d80136b499ead59ba6`, `155b6a862957a03e4f26116e13e943a7cee459ad` and `7e4818395d59cb03a471d2f96e65988759d3f630` — `drivers/soc/video/Sm8750Video.cpp`, `drivers/soc/video/vt/{Sm8750VideoVTHost,Sm8750VideoVTParavirt,Sm8750VideoVTEncHost}.cpp`, `drivers/soc/video/VideoBringup.h`, `drivers/soc/video/VideoSession.h` and `drivers/soc/video/tests/{stream_host,vt_enc_host_session}.cpp` → `package/PianoVideo/PianoVideo.cpp`, `vt/{PianoVideoVTHost,PianoVideoVTParavirt}.cpp`, `vt/PianoVideoVTEncoder.h`, `VideoBringup.h`, `VideoSession.h` and host fixtures under `package/PianoVideo/tests/`. Copyright (c) 2026 OnePlus Pad 2 Pro macOS Port Contributors. Split native and VT messages. Preserve per-session results, refusals and startup failures using Piano's owner, encoder and client accounting.
* `9b2322938c7506d9e78bb9fc5c4ef1160293f4bc` and `0956dd10b5876157e260d8e8125748e267a17bc2` — `kernel/patches/xnu-12377.121.6/local/arm64-keep-the-panic-string-and-the-console-before-it-across.patch` and its `.license` → `patches/k27/0192-k27-n63-panic-calls.patch` and its `.license` (APSL-2.0, Copyright 2026 yzddmr6). Keep the checked frame walk and unslid addresses in Piano's existing BEGIN slot. `tests/kernel/test_panic_record.c` → `tooling/k27/piano-panic-record/test_full_log_calls.py` (BSD-2-Clause-Patent). Exercise the caller and truncation cases at Piano's record size.

```text
Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.

SPDX-License-Identifier: BSD-2-Clause-Patent

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions are met:

1. Redistributions of source code must retain the above copyright notice,
   this list of conditions and the following disclaimer.

2. Redistributions in binary form must reproduce the above copyright notice,
   this list of conditions and the following disclaimer in the documentation
   and/or other materials provided with the distribution.

Subject to the terms and conditions of this license, each copyright holder
and contributor hereby grants to those receiving rights under this license
a perpetual, worldwide, non-exclusive, no-charge, royalty-free, irrevocable
(except for failure to satisfy the conditions of this license) patent
license to make, have made, use, offer to sell, sell, import, and otherwise
transfer this software, where such license applies only to those patent
claims, already acquired or hereafter acquired, licensable by such copyright
holder or contributor that are necessarily infringed by:

(a) their Contribution(s) (the licensed copyrights of copyright holders and
    non-copyrightable additions of contributors, in source or binary form)
    alone; or

(b) combination of their Contribution(s) with the work of authorship to
    which such Contribution(s) was added by such copyright holder or
    contributor, if, at the time the Contribution is added, such addition
    causes such combination to be necessarily infringed. The patent license
    shall not apply to any other combinations which include the
    Contribution.

Except as expressly stated above, no rights or licenses from any copyright
holder or contributor is granted under this license, whether expressly, by
implication, estoppel or otherwise.

DISCLAIMER

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDERS OR CONTRIBUTORS BE
LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
POSSIBILITY OF SUCH DAMAGE.
```

## Piano application startup and shared-cache reads

Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
The following XNU patches from `yzddmr6/onepluspad-2pro-macos` are APSL-2.0
(see `LICENSES/APSL-2.0.txt`). Source and adjacent licence files were read at
`8ba1bacd308cd8c9f370867ffa0f331450a854c4`. Existing XNU notices remain in place.

- `kernel/patches/xnu-12377.121.6/local/config-build-without-the-assertions-and-boot-self-tests.patch`
  at `f8b058b55fca630ebb07d5d94625a8f60f56cf11` → `patches/k27/0190-k27-full-launch-1227-development.patch`.
  Adapted the BCM2837 context, retained Piano's KASAN and SPTM checks and
  kept the retained console's platform include independent of POST.
  The DEVELOPMENT sanitizer and tracking work in
  `kernel/patches/xnu-12377.121.6/local/config-strip-DEVELOPMENT-sanitizer-and-debug-tracking-overhe.patch`
  at `642ba9e867f04cd0588a54a058024ed120a2762f` is already covered by
  Piano 0161 and 0167. No second copy was imported.
- `kernel/patches/xnu-12377.121.6/local/vm-preserve-transient-shared-cache-page-faults.patch`
  at `53f550569498f0d5481a3b2beb739e848ed1fb51`, corrected by
  `07cedfb8756b498515f056006e7b00a2b2ce96ef` → `patches/k27/0191-k27-full-launch-1227-shared-cache.patch`.
  Retained the final fault results, cleanup and whole-slide bounds on top of
  Piano's 0002, 0009 and 0013. Empty context lines use Piano patch formatting.
  Original work by 绫猫 in `GuangYiDing/UniXNU`,
  `patches/xnu-12377/native-4k-shared-region-slide.patch` at
  `67d811218f8a00908b60cd2ec7c14b3cbdbcc68e` (APSL-2.0).

## Piano installation and recovery guides

Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
SPDX-License-Identifier: BSD-2-Clause-Patent

Adapted from `yzddmr6/onepluspad-2pro-macos` at
`8ba1bacd308cd8c9f370867ffa0f331450a854c4` under BSD-2-Clause-Patent.
The full conditions, patent grant and disclaimer are in `LICENSES/BSD-2-Clause-Patent.txt`.
The source and Piano destination paths are identical for each pair below.

- `docs/AGENT-INSTALL.en.md` and `docs/AGENT-INSTALL.md` adapt the assistant decision sequence to Piano.
- `docs/INSTALL.en.md` and `docs/INSTALL.md` distinguish the Mac, tablet maintenance, slot A and recovery paths.
- `docs/BUILD.en.md` and `docs/BUILD.md` map preparation, previews, execution and stops to Piano profiles and receipts.
- `docs/FAQ.en.md` and `docs/FAQ.md` adapt the slot, backup, Time Machine and cover answers for the Xiaomi hardware.

The licence above covers the adapted guidance. Existing Piano material retains its original terms.
Only the final documentation was adapted. The revisions below identify its history and installer dependencies.
No upstream installer code, images or firmware are included in this adaptation.

| Revision in yzddmr6/onepluspad-2pro-macos | Guide pair or context |
| --- | --- |
| `70bcdae483225f7db491d69a90c0266c71692d58` | AGENT-INSTALL (Chinese), BUILD, FAQ, INSTALL |
| `5acefda72fe861cc811973d6df18ba9a94b396df` | INSTALL |
| `114a05f0fdb85d7e46afa9a89c68aafd5bb7b1a0` | Installer context only |
| `90c912a6c7b5e308eb7cd4256be866a5502261fb` | BUILD |
| `84e03617c2ec67098fb0bf0e23865aeab3546339` | AGENT-INSTALL, BUILD, FAQ, INSTALL |
| `287b3318d7df6a496c9eca446c1bff7151edd5dc` | AGENT-INSTALL, FAQ, INSTALL |
| `9d30d5840b5e995073f692744c58e5d59a19f433` | AGENT-INSTALL, BUILD, INSTALL |
| `1bb5278f2e6984ce555c8bb31dca056147b01fbc` | Installer context only |
| `1fe6d1b59400a2844e8c5263faec79e0566664a7` | AGENT-INSTALL, BUILD, FAQ, INSTALL |
| `743761bdac04076371a031f7dd556b916ded35cc` | Installer context only |
| `af172dbd1ddfa3d8a6ebafbe4da9a18589d1596b` | AGENT-INSTALL, BUILD, FAQ, INSTALL |
| `5b9963ced5759feaf18935c2f136b104ec93a083` | AGENT-INSTALL, BUILD, INSTALL |
| `10eff4ddb3f5e48a5337ecbe782427341ffc6fc1` | AGENT-INSTALL, FAQ, INSTALL |
| `0d680ec7d0458edcd13673a38be9d513315a68e7` | AGENT-INSTALL, FAQ, INSTALL |
| `da50d7812ab7c2209b78133e30ac06d0c5ae14b5` | AGENT-INSTALL, FAQ, INSTALL |
| `c6df3585227bc925ba484c2f1f6fb2e20adf639f` | FAQ |
| `fd414cabe69c77bf3fddca271e17355b94fef25e` | BUILD, INSTALL |
| `3c8e844f0ae65928797ee80cf35bd670e55b8714` | FAQ, INSTALL |
| `65e9150eeab07c93a6c334876e0a27bf30f2fbfc` | BUILD, FAQ, INSTALL |
| `53c1fb53bb6eae7610c484926596b168c1b784bd` | FAQ |
| `269efd92965dd43cd1b31861ceb132586889f9b9` | FAQ |
| `35521fde78729d9ec963f20fec58de8ac007f484` | INSTALL |
| `8cbc202725c5405303e51d6f6a4baa6a322665d9` | BUILD, INSTALL |

## Awake key and cover interrupts (PianoInput and PianoKeyboard)

From yzddmr6/onepluspad-2pro-macos, final tree
`8ba1bacd308cd8c9f370867ffa0f331450a854c4`. BSD-2-Clause-Patent unless specified.
Copyright (c) 2026, Leo Zhang and the macOS-DroidVM contributors for the
PianoInput ancestry. See `package/PianoInput/LICENSE.ErhaiButtons`,
`UPSTREAM.ErhaiButtons` and its Origin sidecar. Piano's existing notices stay in force.

- `41082ca9c8f799b64539c3b7eed0cb145a91db90` introduced
  `drivers/common/irq/Sm8750PmicIrq.h` and `drivers/common/irq/tests/pmic_irq.cpp`.
  Imported into `package/PianoInput/Sm8750PmicIrq.h` and
  `package/PianoInput/tests/pmic_irq_host.cpp` with acknowledgement restricted
  to the owned PON and GPIO6 bits.
- The same revision `41082ca9c8f799b64539c3b7eed0cb145a91db90`, moved by
  `1ba3a506533f10e7d4def3985d04cf5f81bb86a4`, supplies the key wait, proof,
  bus adapter, route and timing tests from `drivers/soc/input/ErhaiButtons/Buttons.h`,
  `drivers/soc/input/ErhaiButtons/ErhaiButtons.cpp` and
  `drivers/soc/input/ErhaiButtons/tests/buttons_host.cpp` in
  `package/PianoInput/Buttons.h`, `PianoInput.cpp` and `tests/buttons_host.cpp`.
  Piano keeps its mapping, mask before EOI, storm bound and per-key debounce,
  restores routing on park and uses its untimed wait at idle.
- `cd6e206f735c52312e5e3a6fbc28895902f51dcb` supplied shared wake slots
  in `drivers/common/irq/Sm8750Irq.h` and
  `drivers/board/erhai/keyboard/KeyboardUart.cpp`. The deadline selection in
  `Sm8750Irq.h` came from `a5be2fe9ae5f8631f6e310b462d865e67bbb52b4`.
  Adapted at `package/common/PianoIrq.h` and
  `package/PianoKeyboard/CoverIrq.h` for three TLMM pins, preexisting
  latches, software kicks and untimed waits. The keyboard source licence
  is retained in `package/PianoKeyboard/LICENSE.GENI`. The host cases from
  `drivers/soc/usb/host/common/tests/irq_host.cpp` at the slot revision
  and `41082ca9c8f799b64539c3b7eed0cb145a91db90` are adapted in
  `package/PianoKeyboard/tests/cover_worker.cpp.in`.
- `drivers/board/erhai/keyboard/ErhaiKeyboard.cpp` (GPL-2.0-only),
  `cd6e206f735c52312e5e3a6fbc28895902f51dcb`,
  `d162c78927869868d6ac1da671914107fcbd515c` and
  `835bd8ab5e776abe33957c3b1a38f6dc2a231ee7` informed the event order,
  deadlines and Hall settling in `package/PianoKeyboard/PianoKeyboard.cpp`.
  Behaviour only. Piano retains its own BSD-2-Clause-Patent WN8030 I²C
  implementation, GPIO95 sleep policy and 5/20 ms confirmation.
- `c92c5e5068831ea5205654bd64b7b371e25d7403`,
  `kernel/patches/xnu-12377.121.6/local/arm64-let-a-driver-hold-a-wake-interrupt-line-while-awake.patch`
  (APSL-2.0), supplies the ownership rule for `package/PianoInput/PianoInput.cpp`.
  Piano keeps the one permanent handler, masks and restores the route for
  its polling suspend loop, then proves the line again. Behaviour only.
- `ac71efbb86863bf91b3e5029f6abc9d68899e126`,
  `kernel/patches/xnu-12377.121.6/local/arm64-share-one-SPMI-lock-with-the-drivers.patch`
  (APSL-2.0, original licence sidecar retained), adapted to
  `patches/k27/0187-k27-full-buttons-rtc-spmi.patch` (topic and sidecar
  staged in `package/PianoInput/`). Piano already defines the driver lock
  word in the kernel. The RTC observer uses the same acquire and release
  as the existing SDAM path. No donor PMIC writes or RTC offset policy.
## Piano sensor recovery and rotation

The following adaptations come from yzddmr6/onepluspad-2pro-macos at
`8ba1bacd308cd8c9f370867ffa0f331450a854c4`. Copyright (c) 2026, Leo Zhang.
All rights reserved. Copyright (c) 2026, UniXNU contributors. All rights reserved.
The imported portions retain BSD-2-Clause-Patent (full terms in
`package/PianoSensors/LICENSE`). Existing Piano GPL-2.0-or-later files retain
their local headers and the upstream notices for imported portions.

- `drivers/common/include/Sm8750DisplayFollow.h` and
  `drivers/common/include/tests/display_follow_fixture.h` supply publication
  callbacks, cleanup and the host fixture for `package/include/PianoDisplayFollow.h`
  and `package/PianoSensors/tests/display_follow_fixture.h`. Piano retains its
  panel selection and serialized power reads.
- `drivers/soc/sensors/Sm8750Sensors/{SensorsWatch.h,Sm8750Sensors.cpp,SensorsClient.h,SensorsGuard.c,SensorsGuard.h,SensorsHealth.h,SensorsRpc.c,SensorsRpc.h,SensorsStream.c,SensorsStream.h}`,
  the associated `tests/{bringup.c,erhai_board.c,rpc.c,streams.c}` and
  `drivers/soc/sensors/tests/{condition_watch.cpp,lifecycle.c}` supply
  notification, wait, session recovery and replay logic for `package/PianoSensors`
  and its tests. The driver is split across `PianoSensors.cpp`, `SensorsConditions.h`,
  `SensorsWorker.h` and `SensorsService.h`. The board tests map to `tests/piano.c`.
  Piano uses its own keyboard, backlight, DSP, audio and QRTR contracts.
- `drivers/soc/sensors/Sm8750Rotate/{AutoRotate.c,AutoRotate.h,AutoStream.c,AutoStream.h,daemon/sm8750-rotated.m,tests/auto_host.c,tests/stream_tests.h}`
  supplies retry and service notification changes for `package/PianoAuto`,
  including `daemon/piano-rotated.m`. Piano keeps its display, touch, speaker
  and login session integration.

### Piano Monitor panel (N05)

Copyright (c) 2026 yzddMr6 and contributors. AppIcon © 2026 yzddmr6.
BSD-2-Clause-Patent. The full terms and disclaimer are in
`tooling/native/piano-monitor-app/Panel/LICENSE`.

From `yzddmr6/onepluspad-2pro-macos`, `userland/menubar/` at
`c5bee20a9044574b9d70caa91ff9fdf89406c2a0` into
`tooling/native/piano-monitor-app/Panel/` with the same names.
This covers BootSwitch, Controls, MenuBarRenderer, Prefs, Profile, Registry,
SystemMetrics and UpdateChecker (.h and .m), main.m,
ErhaiVersion.h, StatusFormat.h, {en,zh-Hans}.lproj/Localizable.strings,
AppIcon.icns and its .license, make-icon.py and tests/{format_test.c,
localization_test.py,version_test.c}. The source and framework
list from `userland/menubar/build.py` is adapted in `compile-panel.sh` for
Piano Monitor's Swift entry and build.
StatusPopoverView (.h and .m) and tests/popover_test.m were part of it until
W-445 replaced the panel with Piano's own PianoPanelView, PianoSettingsWindow
and PianoSettingsPages (.swift). The status item uses Piano's samples, login
choices, installed ESP targets and power service.

The source history, including intermediate names, is pinned below.

- `ad597581982a379983191fd3abf602203399a425` menubar: a status menu bar app for load, power, switching and updates
- `a3cd71034f7cf50831d2955c81df278d36890c4c` menubar: draw the bar symbols at the menu bar's size; give the app an icon
- `7371c30ce2d3bb2a61e19df690f52d0e44e093a3` menubar: ship the app icon in the bundle; label CPU and memory in text
- `b5e62bedef43d71c2caba17511878b13979093e7` boot, drivers: compute installed-os inventory once in UEFI for menu and macOS
- `07ebd764e763fee4ee63ea4478ebec3eaa6b4d62` menubar: redesign ErhaiStatus with Bento popover and live network rate
- `4212f9a1ec05ed26cb2f1c05616e232e101a9f7b` menubar: redesign ErhaiStatus 2.1 icons, clean bar, and expandable details
- `b029257b4515ee4cd3b08d1bc3c2b27b2723c406` drivers, userland, firmware: rename in-tree Piano* modules to Sm8750*/Erhai*
- `d80e4a4606983220328ca603e699dd406b965530` menubar: show a reset during a USB host session
- `c4d7317a35c2e586d09bc3782ecf16ef8ac2390a` menubar: dispatch thermal state notification updates to the main queue
- `1005031379c1f384fd4d13e76e45047933ab3ddc` drivers, kernel, userland: rename Piano* to Sm8750*/Erhai*, drop ORIGIN.toml
- `d0202f645ea3c8b671b63d7e8e038c5d10fe5e09` menubar: update status bar via CALayer.contents to stop WindowServer errors
- `273d302a147cf9fb5ff03432c00668562177b80d` menubar: check that every string the menu looks up has both translations
- `f8f87096c490754ac1aa1a065577d2d86e7a4ed6` menubar: Lock Rotation in the status menu
- `733e0abca3ed85a3d0033c95dbb9619822dd8787` menubar: preserve the popover content origin during relayout
- `fe4434fc94520ea2dc8d40f8a01900b5266ebb59` menubar: adapt switch card layout to installed systems
- `974a9410d6cc4a40cbe5ef3bc75e8d84665b90ad` menubar: let NSPopover resize content view when expanding details
- `619ba8ccf93c165034b3cedad4f423091b193f53` boot, menubar: add one-shot fastboot target via Stage 0 mailbox and UEFI
- `47a86a1e9adce2f128f09d24399ba7d8707e6d5c` menubar: read device specifics from a profile and run on any Mac
- `e05d7a806fa3997f78a30ee549a6fcd938228482` menubar: keep the panel's 0.14.0 layout; quick controls in one card
- `01507ca51cfbcf970495cdd874804d6e3e89208c` menubar: one More menu, link type as the network title, battery health
- `70ef6ee1fb6c1eb752b5b0d480868f2049c7c21a` menubar: one source for each fact; panel rows by component

The file `status-profile.json5` in the same destination adapts `boards/erhai/status-profile.json5`
from `8ba1bacd308cd8c9f370867ffa0f331450a854c4` to Piano hardware,
rotation preferences, release metadata and boot routing. The external pin
in UPSTREAM records `pins/erhaistatus.lock.toml` at that object.
Profile and pin revisions follow.

- `47a86a1e9adce2f128f09d24399ba7d8707e6d5c` menubar: read device specifics from a profile and run on any Mac
- `e05d7a806fa3997f78a30ee549a6fcd938228482` menubar: keep the panel's 0.14.0 layout; quick controls in one card
- `01507ca51cfbcf970495cdd874804d6e3e89208c` menubar: one More menu, link type as the network title, battery health
- `70ef6ee1fb6c1eb752b5b0d480868f2049c7c21a` menubar: one source for each fact; panel rows by component
- `1f2bcba1ecd4e55041f7b170ed42707c621158e7` userland: take ErhaiStatus from its pinned release
- `0d45a3ca0b1c706ce2630391a283fd5cd7fdd72e` torch: the console user controls it, from the status panel
- `9d43b5998d5703e84f4711585e1496449c71a7a7` userland: ErhaiStatus 1.1.0, with the flashlight's levels in the panel
- `5ade1dbaa01ff59a81bbd96c7b8fc0c0a49e35f8` userland: ErhaiStatus 1.2.0, which restarts into an update
## System cache slices and DRAM bandwidth votes (row 18)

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

## One surface layout for Metal and the display

`package/NativeGopDisplay/SurfacePixels.h` adapts `drivers/common/include/SurfacePixels.h` of
yzddmr6/onepluspad-2pro-macos at `8ba1bacd308cd8c9f370867ffa0f331450a854c4` (commits `e6e7ef40`, `dd442b98`, `215528b8`), and
`package/PianoDpu/DpuUbwc.h` its MDSS decoder setup of `dd442b98`. BSD-2-Clause-Patent. Copyright (c) 2026 yzddMr6 and
contributors. All rights reserved. Piano compresses only the panel's own one-plane `&BGA` frame, behind a switch. The full terms
are in those packages' NOTICE.

## Rail votes, charging, GPU wake, boot menu and crash reporting

These changes adapt `onepluspad-2pro-macos`. Each directory's UPSTREAM record identifies the donor files and local changes.

| Piano paths | Licence and notice | Source revisions |
|---|---|---|
| `patches/k27/0224-k27-rpmh-proxy-votes.patch` | APSL-2.0, `LICENSES/APSL-2.0.txt` and `patches/k27/NOTICE.rail-1228.md` | `8a3f9a214cbf8dd4692e874f22470cc2706f5090`. Piano's direct GPU writer uses the same kernel helper under the DRV-2 lock. |
| `package/PianoPower/{ChargeContract.h,ChargePolicy.c,ChargePolicy.h}` and tests | BSD-2-Clause-Patent, `package/PianoPower/{NOTICE,LICENSE,LICENSE.full-history-1227}` | `068bb634e6dd96c073d7a3e8a1442e99b5c65325`, `5150f9230da7d88c1fbe3c16493464e6e401a131` |
| `package/PianoA830/adreno830/A830PowerState.cpp` and power and IRQ tests | MIT, `package/PianoA830/NOTICE` and `package/PianoA830/adreno830/LICENSE` | `5ad7e1b41a0d78fcc410b42c42944013ffe27a87`, `1817a656d78408d0497d74798214687c52a1c305` (IRQ test only) |
| `tooling/switch/menu/{config,test_config}.py` | BSD-2-Clause-Patent, `tooling/switch/NOTICE.menu-1228.md` and `firmware/bootmenu/guard/LICENSE` | `1d7ad184c50abc5d65300968b88b08cfedb10c61` |
| `tooling/userland/state-reporter/{piano-state.pl,test_state_reporter.py}` | BSD-2-Clause-Patent, `tooling/userland/state-reporter/{NOTICE-full-reporter-1227.md,LICENSE}` | `469beef79fdf819c4d27d479ba54c1f25a0948cd` |
| `tooling/installer/{build-environment,init}` (`xiaomi_mca` + charging policy sysfs parameters + `pan_ack`) | MIT (policy values), GPL-2.0-only (`init`) / BSD-2-Clause-Patent (`build-environment`) | `xiaomipad-8pro-mainline`, `packaging/piano-device-support/usr/lib/systemd/system/piano-charging.service` |
| `tooling/installer/{slots.py,device,init,tablet.py,setup_server.py,assembly.py,ui/ui.c,ui/samples.jsonl,ui/test-protocol}` and `tooling/installer/tests/{test_slots.py,tablet_files.py,test_tablet.py,test_setup_server.py}` | BSD-2-Clause-Patent (GPL-2.0-only in `init` and `tablet.py` portions), `tooling/installer/NOTICE.v110-1229.md` | `yzddmr6/onepluspad-2pro-macos` `33dc48b079b14cae0fbaed21758069d8c376000a`, `883164175b92cae38b45f6962a2d31e7678ce837`, `0f8744683ff6abf8ad5e0dd0bcca82a70bd9d769`, `b3096760479fd9305dc744a40495b645475274ef`, `c895f5c457fc502561156e0d6fe14ea903c39bc9`, `d4a523b67c2371f464c3cb678e4c4930c904ecc2`: Android slot / Virtual A/B detection, Slot-B dual-boot protection and restore, tmpfs work cleanup, same-macOS update download reuse, saved reinstall menu and release-check network switch, adapted to Piano |
| `tooling/native/piano-sleepd/` and `tooling/native/piano-monitor-app/{Panel/PianoControlCenterCore.swift,Panel/PianoControlCenterStore.swift,Onboarding/*,Panel/tests/onboarding_cc_tests.swift}` | BSD-2-Clause-Patent, Copyright (c) 2026 OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved. See `tooling/native/piano-sleepd/{LICENSE,NOTICE}`, `tooling/native/piano-monitor-app/Panel/NOTICE.full-panelui-1227.md`, and `LICENSES/BSD-2-Clause-Patent.txt`. | `GuangYiDing/OPPO-Pad-Mini-macOS-Release` `c35cf89582a94cb484649b448839ea98672d941d` (`tools/tablet/opd-sleepd/opd-sleepd.c`; `sleep-holders.h` and its host test from pull request 520 at `ded8fdcedb42da4f08984f01e6fee4c8c8ad7c85`; `tools/tablet/OPDTouchControl/{OPDLiquidGlassUI.swift,OPDPopoverView.swift}`, `tools/tablet/OPDTouchControl/Onboarding/*`), adapted to Piano's IOKit `NativeGopDisplay`/`PianoDpu` display-power events, `piano-power-settings` XPC plist toggle, ProMotion 60/120/144Hz panel presets, Touch/OSK/Unlock bridges, and 6-screen `hello / 你好` first-login onboarding. |
| `tooling/native/piano-monitor-app/Feedback/{PianoLogRecorder,PianoDiagCore,PianoLogSanitizer}.swift`, `tooling/native/piano-monitor-app/Feedback/tests/feedback_tests.swift` (its crash fixtures) and the redaction rules in `tooling/installer/feedback.py` | BSD-2-Clause-Patent, Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved. See `tooling/native/piano-monitor-app/Panel/NOTICE.full-panelui-1227.md` and `LICENSES/BSD-2-Clause-Patent.txt`. | `GuangYiDing/OPPO-Pad-Mini-macOS-Release` `c35cf89582a94cb484649b448839ea98672d941d` (`tools/tablet/OPDTouchControl/{OPDLogRecorder,OPDDiagCore,OPDLogSanitizer}.swift`, `tests/diag_core_swift_test.swift`): the local flight recorder, crash grouping and redaction of a problem report, adapted to Piano's sysctls, previous-boot console, names and feedback inbox |
| `tooling/installer/gpt_write.py` and the other fixes of W-654; per file and revision in `tooling/installer/NOTICE.w654-0102.md` | BSD-2-Clause-Patent (GPL-2.0-only where a file says so), Copyright (c) 2026 yzddMr6 and contributors, `tooling/installer/LICENSE.maintenance-1228` | `yzddmr6/onepluspad-2pro-macos`, revisions in that file |
| `package/PianoDpu/DpuUcsc.h` and its use in the Night Shift code (W-664) | BSD-2-Clause-Patent, Copyright (c) 2026 yzddMr6 and contributors, `package/PianoDpu/{NOTICE,UPSTREAM,LICENSE.full-suspendpanel-1227}` | `yzddmr6/onepluspad-2pro-macos` `ab1b60ab0a56e40fef42873757a31089b62958e5` |

## The Python of the online update

`tooling/update/python/build` fetches CPython 3.14.11 (PSF licence) for arm64 macOS as
[python-build-standalone](https://github.com/astral-sh/python-build-standalone) 20261215 publishes it, by SHA-256. The tablet gets its
program, 15 of its modules and its standard library, unchanged but for what is left out. Inside are OpenSSL 3.5.10 (Apache-2.0), expat,
mimalloc and HACL* (MIT), liblzma (0BSD) and Zstandard (BSD-3-Clause). The texts are in `tooling/update/python/NOTICE`, which is installed
beside it.

## Face unlock

`tooling/native/piano-unlock/Face/` and `Plugin/PianoFaceHud.swift` (W-441). The networks in `face.model` are YuNet (MIT, Copyright (c)
2020 Shiqi Yu) and SFace (Apache-2.0) from [opencv_zoo](https://github.com/opencv/opencv_zoo) at
`48b10fa505aeb51fbd127fc60a5c660040e823b7`, fetched at build time by SHA-256. Limits and the pill's look are from
[erhai-face](https://github.com/Cui-Tianfu/erhai-face) at `86195a043e74ecc4d962d93300de14e6519e820b` (MIT, Copyright (c) 2026 erhai-face
contributors) and, through it, [glance](https://github.com/jonnyoo/glance) (MIT, Copyright (c) 2026 Jonathan Zhou). `piano-facecam`
contains the camera extension's renderer and is GPL-2.0-or-later. Texts and hashes: `tooling/native/piano-unlock/Face/NOTICE`.
