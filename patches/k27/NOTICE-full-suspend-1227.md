# Notices of full-suspend-1227 (system sleep: k27 0205-0208 and the drivers that go with them)

<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->

Source: [yzddmr6/onepluspad-2pro-macos](https://github.com/yzddmr6/onepluspad-2pro-macos), final state read at `8ba1bacd308cd8c9f370867ffa0f331450a854c4`. Kernel patches: APSL-2.0, as this series and
the XNU they change, with the new headers `piano_rpmh.h` and `piano_pdc.h`; `piano_ipcc.h` BSD-2-Clause-Patent. Drivers and tools: BSD-2-Clause-Patent. Copyright (c) 2026 yzddmr6 and
contributors. Each file keeps the notice it came with; what is adapted is named in the file, in the patch's text and in the package's
`UPSTREAM`. The authors are those of the source commits below. No firmware, calibration, electrical table or Apple
file was taken.

## Kernel

Piano: `patches/k27/0205-*.patch` to `0208-*.patch`; `tooling/k27/piano-suspend/test_ipcc_s2idle.c` (the source's test of
`piano_ipcc.h`; the tests of the other two headers are this repository's own, MIT, and no text of the source's was used for them). Adapted: the names, Piano's PMIC and GPIO routing (keyboard gpio95 on PDC pin 128, USBIN at
0x2900, the SoCCP's carveout), its scheduled wakes, cover and keyboard rules (0088, 0186) and its RTC reader (0060) kept.

| Source commit | Subject | Source path |
|---|---|---|
| `c6e0fb7fd21e14bb8b6bd5d9586a9afe7d5ddbce` | kernel: add unified SM8750 RPMh cache, ARC withdrawal, and TCS flush (yzddmr6) | `kernel/patches/xnu-12377.121.6/local/0115-arm64-unified-rpmh-sleep-tcs.patch` |
| `d7d70c0c578bbda2f391bdf14822257cd88298d8` | kernel: add unified PDC wakeup for Hall GPIO, PMK8550 RTC, and PON (yzddmr6) | `kernel/patches/xnu-12377.121.6/local/0116-arm64-pdc-hall-rtc-pon-wakeup.patch` |
| `607da8912bad36fb06a81e18be34c50b72218a86` | arm64: log SMEM sleep blockers and allow ss3 by default (yzddmr6) | `kernel/patches/xnu-12377.121.6/local/0113-arm64-s2idle-blocker-stats-and-early-llcc-island.patch` |
| `cf2a39e16e2428c4c25455760346a0e1ed473d88` | kernel: wait for fresh IRQ and order cleanup in RPMh active TCS (yzddmr6) | `kernel/patches/xnu-12377.121.6/local/arm64-wait-for-fresh-IRQ-and-order-cleanup-in-RPMh-active-TC.patch` |
| `ce73f9e4c914e66a519956b73a27d91a2c2386e7` | kernel: withdraw non-keepalive BCMs on sleep and dump RPMh TCSes (yzddmr6) | `kernel/patches/xnu-12377.121.6/local/arm64-withdraw-non-keepalive-BCMs-on-sleep-and-dump-RPMh-TCS.patch` |
| `1f86ec97e378b993ce4dab41ddc5ab19432d6f80` | kernel: dump DISP RSC status and TCSes on sleep entry (yzddmr6) | `kernel/patches/xnu-12377.121.6/local/arm64-dump-DISP-RSC-status-and-TCSes-on-sleep-entry.patch` |
| `4586f157cf269d80877cd8a681ea7f299dd8629e` | kernel, adsp: drain IPCC doorbell in s2idle and GLINK on resume (yzddmr6) | `kernel/patches/xnu-12377.121.6/local/arm64-drain-IPCC-doorbell-in-s2idle-without-waking-and-count.patch` |
| `3ca97bbb55710eb93325440d0696040277b20e60` | kernel: preserve mmcx.lvl across sleep and log DDR_STATS deltas (yzddmr6) | `kernel/patches/xnu-12377.121.6/local/arm64-preserve-mmcx-sleep-vote-and-log-ddr-stats.patch` |
| `c2715c7117adbf4a1f9fd50b3d87d2cae10e2663` | kernel, policy: cancel lid sleep on reopen and clear stale keyboard wake latch (yzddmr6) | `kernel/patches/xnu-12377.121.6/local/arm64-harden-s2idle-pon-kbd-wake-and-lid-reopen-cancel.patch` |
| `b9c1d5dcf554ca55fd44f61d47894452b9d18cc8` | kernel: validate PMIC RTC carry across bounded read retries (yzddmr6) | `kernel/patches/xnu-12377.121.6/local/arm64-validate-PMIC-RTC-count-across-carry-retries.patch` |
| `77e8098171756c883db52482aff0075c6acc8269` | kernel: withdraw boot-chain and unused HLOS BCMs in the sleep set (yzddmr6) | `kernel/patches/xnu-12377.121.6/local/arm64-withdraw-boot-chain-and-unused-HLOS-BCMs-in-the-sleep-.patch` |
| `986fe2f6d68dfe96a63e06688f6c3a82731ad4b8` | kernel: feed the s2idle watchdog from the PMIC RTC alarm (yzddmr6) | `kernel/patches/xnu-12377.121.6/local/arm64-feed-the-s2idle-watchdog-from-the-PMIC-RTC-alarm.patch` |
| `409014f4c89a7fdf4e7963332659649250e679e5` | kernel: hold the SoCCP's bus path asleep until it parks in D3 (yzddmr6) | `kernel/patches/xnu-12377.121.6/local/arm64-hold-the-SoCCP-s-bus-path-asleep-until-it-parks-in-D3.patch` |
| `f3f24baef6e416875b1ad2e71fc2bcb9fcbcd733` | kernel: keep the SoCCP gate open once its image has parked (yzddmr6) | `kernel/patches/xnu-12377.121.6/local/arm64-keep-the-SoCCP-gate-open-once-its-image-has-parked.patch` |
| `bfbe208866bbcf35c50db729ac832a469cd63932` | kernel: vote xo.lvl on at every wake, as Linux's clk-rpmh does (yzddmr6) | `kernel/patches/xnu-12377.121.6/local/arm64-vote-xo.lvl-on-at-every-wake-as-Linux-s-clk-rpmh-does.patch` |
| `9b3671fa4c8988d105f3bdc7de08f74f02f48b00` | kernel: honour a driver's sleep cancel without a boot argument (yzddmr6) | `kernel/patches/xnu-12377.121.6/local/arm64-honour-a-driver-s-sleep-cancel-without-a-boot-argument.patch` |
| `8727b9f83790c17efee6e24e270600c3bd9c0354` | kernel: keep a cpuidle level through pending wakeups (yzddmr6) | `kernel/patches/xnu-12377.121.6/local/arm64-keep-a-cpuidle-level-through-pending-wakeups-drop-it-o.patch` |
| `c92c5e5068831ea5205654bd64b7b371e25d7403` | kernel: let a driver hold a wake interrupt line while awake (yzddmr6) | `kernel/patches/xnu-12377.121.6/local/arm64-let-a-driver-hold-a-wake-interrupt-line-while-awake.patch` |
| `ed6635a0fcc485d1387d453623e7bc2c740db95f` | power: a charger plugged in while asleep wakes and charges (yzddmr6) | `kernel/patches/xnu-12377.121.6/local/arm64-wake-from-sleep-when-the-USB-C-port-s-power-changes.patch` |
| `fde0d6e4c4d823eb2d64a14861ae45dbe18c915d` | kernel: wake when a cover that closed during sleep opens (yzddmr6) | `kernel/patches/xnu-12377.121.6/local/arm64-wake-when-a-cover-that-closed-during-sleep-opens.patch` |
| `6472a90d61d27090a2d3b02f7e163618ea2403a8` | policy, kernel: wake at the time the user scheduled (yzddmr6) | `kernel/patches/xnu-12377.121.6/local/arm64-end-a-sleep-at-a-wake-the-user-scheduled.patch` |
| `ac71efbb86863bf91b3e5029f6abc9d68899e126` | kernel, drivers: one lock for every command on the PMIC bus (yzddmr6) | `kernel/patches/xnu-12377.121.6/local/arm64-share-one-SPMI-lock-with-the-drivers.patch` |
| `b3fa876b0395771d5953b3cad162f342fba8dcb4` | sleep: pack wake IRQ and collapse flags into SDAM2 0x68..0x6f (yzddmr6) | `kernel/patches/xnu-12377.121.6/local/arm64-pack-wake-IRQ-and-collapse-flags-into-SDAM2-0x68.0x6f.patch` |
| `59697c2a34e97d7860676a16da01d8dbeddd3bc6` | sleep: add SDAM2 poll forensics and Ubuntu readout tool (yzddmr6) | `kernel/patches/xnu-12377.121.6/local/0117-arm64-s2idle-sdam2-poll-forensics.patch` |
| `f9977f490995158fe18344649535bc6616edca80` | kernel: keep a time set in the PMIC RTC's offset cell (yzddmr6) | `kernel/patches/xnu-12377.121.6/local/0101-arm64-keep-a-time-set-in-the-PMIC-RTC-s-offset-cell.patch` |

## Drivers and tools

| Source commit | Subject | Source path | Piano |
|---|---|---|---|
| `ff2fd8cce231cce2f9a68321705289f26a0d97cf` | drivers: route all seven DRV-2 kexts through piano_rpmh_write_batch (yzddmr6) | `drivers/soc/adsp/erhai-adsp.patch`, `drivers/soc/bluetooth/erhai-bluetooth.patch`, `drivers/soc/camera/CameraRpmh.h`, `drivers/soc/camera/PianoCamera.cpp` and others | PianoRpmhVote.h and the voters (PianoBluetooth, PianoCamera, PianoDwc3, PianoKeyboard, PianoVideo, PianoWifi, PianoPower/PianoAdsp.cpp) |
| `3f00ed5f62d8b6eec98f1c7ca7974f389bcbe0ec` | rpmh: declare the kernel's vote call in one header (yzddmr6) | `drivers/common/rpmh/Sm8750RpmhVote.h`, `drivers/soc/bluetooth/Sm8750Bluetooth.cpp`, `drivers/soc/camera/CameraRpmh.h`, `drivers/soc/display/Sm8750Dpu/DpuSlices.cpp` and others | package/PianoPower/PianoAdsp.cpp |
| `6ac2852dc15dce83abf14ab2b4f0ff7f34603329` | power: start the SoCCP's image so that it parks in D3 (yzddmr6) | `drivers/soc/power/PianoPower/PianoAdsp.cpp`, `drivers/soc/power/PianoPower/PianoAdspFirmware.c` | package/PianoPower/PianoAdsp.cpp |
| `ebb28e85adf32b3b162b1f52355ea0cc9848431c` | power: report the SoCCP's SMP2P bits when they change after its start (yzddmr6) | `drivers/soc/power/PianoPower/PianoAdsp.cpp` | package/PianoPower/PianoAdsp.cpp, PianoAdspFirmware.c |
| `5067bf7cb992cb8f991e6a70ecb191d85d756c3d` | adsp: build the DSP's service apart from the audio drivers (yzddmr6) | `drivers/soc/adsp/compile.py`, `drivers/soc/audio/board-header.py`, `drivers/soc/audio/compile.py`, `drivers/soc/power/Sm8750Power/Sm8750Adsp.cpp` | package/PianoPower/PianoAdsp.cpp, PianoPower.cpp |
| `0b18a992819c5a9125e9a16d58bb3d38ee3966bd` | gpu: run the whole fused table and give up the GPU only when a recovery fails (yzddmr6) | `drivers/soc/gpu/Adreno830OppMax.h`, `drivers/soc/gpu/PianoA830/adreno830/A830Dcvs.cpp`, `drivers/soc/gpu/PianoA830/adreno830/A830Dcvs.h`, `drivers/soc/gpu/PianoA830/adreno830/A830Hfi.cpp` and others | package/PianoA830/adreno830/A830Suspend.h, board/PianoA830.cpp (the sleep part only) |
| `91a7d6bc0cb22bc42c71e98abb29658dd4ebbde9` | display, gpu: stop DPU scanout during s2idle and drop GPU display floor (bigshezhang) | `drivers/soc/display/dpu-sleep-scanout.patch`, `drivers/soc/display/dpu/SleepScanout.h`, `drivers/soc/display/tests/run-host.sh`, `drivers/soc/display/tests/sleep-scanout.cpp` and others | package/PianoA830/board/PianoA830.cpp (the suspend rails' default only) |
| `ce14afb663b786d6b18aa0535eadba9586bfbf94` | gpu: drop the driver's own RPMh transaction engine (yzddmr6) | `drivers/common/include/Sm8750ScmLock.h`, `drivers/soc/gpu/Sm8750Gpu/adreno830/platform/sm8750/Sm8750Rpmh.c`, `drivers/soc/gpu/Sm8750Gpu/adreno830/platform/sm8750/Sm8750Rpmh.h`, `drivers/soc/gpu/Sm8750Gpu/adreno830/tests/test_sm8750_rpmh.c` and others | package/PianoA830 (the driver-side sleep set removed; the transaction engine stays and records its votes with the kernel) |
| `c5e9b6b8dea1a015a8047a973ad92c75defa98a9` | wifi: collapse PCIe0 GDSCs and clocks on suspend (bigshezhang) | `drivers/soc/wifi/tests/pcie_sleep_host.cpp`, `drivers/soc/wifi/wifi-sleep-pcie-gdsc.patch` | package/PianoWifi/WifiBringup.h, WifiHw.h, PianoWifi.cpp, tests/pcie_sleep_host.cpp |
| `46a19dd5c4670613c332287d71671f96c2401c51` | wifi: suspend PCIe0 in Linux's order before the radio parks (yzddmr6) | `drivers/soc/wifi/PianoWifi/PianoWifi.cpp`, `drivers/soc/wifi/PianoWifi/WifiBringup.h`, `drivers/soc/wifi/PianoWifi/WifiHw.h`, `drivers/soc/wifi/PianoWifi/WifiPbl.h` and others | the same |
| `bcd8c38c111635e1de8b797c643b2a3cbf01a1e3` | ufs: gate SM8750 UFS clocks and optional GDSCs on suspend (bigshezhang) | `drivers/soc/ufs/Erhai.h`, `drivers/soc/ufs/NativeUfs.cpp`, `drivers/soc/ufs/RootPower.h`, `drivers/soc/ufs/UfsSleepClocks.h` and others | package/NativeUfs/UfsSleepClocks.h, RootPower.h, NativeUfs.cpp, tests/SleepClocks.cpp |
| `37f99a3314f08ba3d7ce7ef2c07ca84002b9e44a` | usb: gate USB30 clocks and collapse GDSCs on suspend (bigshezhang) | `drivers/soc/usb/patches/usb-sleep-clocks-gdsc.patch`, `drivers/soc/usb/tests/sleep_clocks_gdsc.cpp` | the USB30 clock gate of package/PianoDwc3 and its test (its UPSTREAM names the files) |
| `8b58e9fd1ecd7fef23634f985c307390b0a357de` | usb: preserve PWRSTS_RET_ON USB30/PHY GDSCs without SW_COLLAPSE (yzddmr6) | `drivers/soc/usb/patches/usb-sleep-clocks-gdsc.patch`, `drivers/soc/usb/tests/sleep_clocks_gdsc.cpp` | the same |
| `0be515d501eb3c94006e5aa5edcbb0c35c138a8a` | video: collapse resident Iris VPU core on system sleep (yzddmr6) | `drivers/soc/video/erhai-video.patch` | package/PianoVideo/VideoBringup.h, VideoOps.h, VideoHw.h, PianoVideo.cpp, tests/bringup_host.cpp |
| `8ba1bacd308cd8c9f370867ffa0f331450a854c4` | (the final state; introduced in 59697c2a and b3fa876b above) | `tools/read-sleep-forensics.py`, `tests/tools/test_read_sleep_forensics.py` | `tooling/k27/read-sleep-forensics.py`, `tooling/k27/test-read-sleep-forensics.py`: the kernel's constants in place of the board file, k27 0088's reason added, the reset-cause half left out |
