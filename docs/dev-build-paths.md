# Build paths at s97

Rows for the retired userland trees are omitted. Totals describe the original snapshot.
This index uses line numbers from `s97` before bootstrap. Each row is relative to `tooling/`.
Read a range as inclusive. A line counts once per column even when it contains multiple paths.
The inventory covers 274 production and support files in k27, k273, kc, kernel, Metal, repro, bootimg, firmware,
the persistent build, the release kit, userland staging and its manifest build commands. It excludes device sessions
outside the install path, unrelated experiments, unit tests and separately maintained historical release recipes.
The Step 84 collection templates are included for comparison with the trunk builder.

* **Local** flags 134 lines with a machine location, sibling checkout, home cache, toolchain selection, offline assumption,
  or historical host helper. 105 of those source lines changed in 50 files. Several were comments or help text.
  Nine installer template lines remain edit anchors. The generator now substitutes the configured helper directory at emission.
  The three superseded KC scripts are deleted by the trunk job. Cargo defaults still honor `CARGO_HOME`, sibling
  firmware discovery remains available when no directory is set, and the userland installer addresses the target user's home.
* **Paths** flags 670 source lines with absolute filesystem roots or home directory expressions, including macOS tools,
  device paths, template strings and help. A target such as a LaunchDaemon destination, the mounted Cryptex or a device node
  has to stay at its OS-defined location. A checkout-relative `out/` or a variable-expanded fakeroot is not an absolute host path.
* **Dependencies** flags 937 lines naming external compiler, linker, packaging, disk, privilege, transport or macOS tools,
  runtime platform and parallelism queries, environment or private input locations and legacy tree lookups.
  Ordinary shell utilities are assumed available via PATH. These are lexical references, including error messages, not invocations.
* **Interpreter** lists 255 shebang lines separately. Except for those, shell and Python comment-only lines are excluded.
  The columns overlap. Together they cover 1697 distinct file and line pairs.

For current input discovery and setup, see [Development on a second Mac or tablet](dev-on-tablet.md).

| File | Local | Paths | Dependencies | Interpreter |
| --- | --- | --- | --- | --- |
| `bootimg/build-ram-images.py` | 76,89 | 24,48,76,89,149,175 | 2,24,39,76,89,447,734 | 1 |
| `bootimg/darwinboot/packed_ramdisk.py` | — | — | — | 1 |
| `bootimg/live-readers-from-stage.py` | — | — | — | 1 |
| `bootimg/sign-on-remote.sh` | 35,62 | 17,35,49,58,62,68,75,89 | 17,35,49,58–60,62,75 | 1 |
| `bootimg/verify-ram-images.py` | — | — | 101,109,122 | 1 |
| `bootmenu/picker_assets.py` | — | — | 34 | — |
| `ci/k27-kernel.sh` | 48 | 43,48,59,68,107,132 | 43,48–49,107,144–145 | 1 |
| `firmware/bake-splash-logo.py` | — | — | — | 1 |
| `firmware/build-fd.sh` | 18 | 18,53,99 | 18 | 1 |
| `firmware/check-darwinboot-efi-map.py` | — | — | 193 | 1 |
| `firmware/check-kext-fwsets.py` | — | — | — | 1 |
| `firmware/check-patch-debug-parens.py` | — | — | — | 1 |
| `firmware/fwsets.py` | — | — | — | 1 |
| `firmware/lpunpack-min.py` | — | — | — | 1 |
| `firmware/make-fwset-header.py` | — | 35 | — | 1 |
| `firmware/make-own-binaries.sh` | 11 | 11,29–30 | 11,28 | 1 |
| `firmware/setup-mu.sh` | 12 | 12,57,64,70–71,76,80,82,84 | 12,36 | 1 |
| `ir/build-irlib.py` | — | — | — | 1 |
| `k27/build-desktop-images.sh` | — | 132,134,155,178,192,204 | 131,186 | 1 |
| `k27/build-native-apple-keystore-state.sh` | — | — | — | 1 |
| `k27/build-native-gop-display.sh` | 15 | 41 | — | 1 |
| `k27/build-native-image.sh` | — | 154–155,162,190,225 | 74,154–155 | 1 |
| `k27/build-native-kext.py` | — | 51 | 49–51,55,57,75–76,96,99,144–145,149,155,158,161,163,165 | 1 |
| `k27/build-native-null-ethernet.sh` | — | — | — | 1 |
| `k27/build-native-piano-a830.sh` | — | 39 | — | 1 |
| `k27/build-native-piano-ane.sh` | — | — | — | 1 |
| `k27/build-native-piano-audio.sh` | 67–68 | 68,134 | 67,83–84,89,118 | 1 |
| `k27/build-native-piano-backlight.sh` | — | — | — | 1 |
| `k27/build-native-piano-bluetooth.sh` | — | — | 26 | 1 |
| `k27/build-native-piano-camera.sh` | — | — | — | 1 |
| `k27/build-native-piano-cdsp.sh` | — | — | — | 1 |
| `k27/build-native-piano-dp.sh` | — | — | — | 1 |
| `k27/build-native-piano-dpu.sh` | — | — | — | 1 |
| `k27/build-native-piano-dwc3.sh` | — | — | — | 1 |
| `k27/build-native-piano-fastrpc.sh` | — | — | — | 1 |
| `k27/build-native-piano-input.sh` | — | — | — | 1 |
| `k27/build-native-piano-ir.sh` | — | — | 67 | 1 |
| `k27/build-native-piano-keyboard.sh` | 24–25 | 25 | — | 1 |
| `k27/build-native-piano-policy.sh` | — | — | — | 1 |
| `k27/build-native-piano-power.sh` | — | 161 | 155,161 | 1 |
| `k27/build-native-piano-sensors.sh` | — | — | — | 1 |
| `k27/build-native-piano-thermal.sh` | — | 55 | 55 | 1 |
| `k27/build-native-piano-torch.sh` | — | — | 29 | 1 |
| `k27/build-native-piano-touch.sh` | 36–37 | 37,92 | — | 1 |
| `k27/build-native-piano-usbhost.sh` | — | — | — | 1 |
| `k27/build-native-piano-video.sh` | 74–75 | 75,89 | 67,88–90 | 1 |
| `k27/build-native-piano-wifi-ethernet.sh` | — | — | — | 1 |
| `k27/build-native-piano-wifi.sh` | — | — | — | 1 |
| `k27/build-native-piano-xhcihost.sh` | — | — | 41 | 1 |
| `k27/build-native-ram-block.sh` | — | — | — | 1 |
| `k27/build-native-soft-gpu.sh` | — | — | — | 1 |
| `k27/build-native-software-aes.sh` | — | — | — | 1 |
| `k27/build-native-standin.sh` | — | — | — | 1 |
| `k27/build-native-ufs.sh` | 10 | 10 | 10 | 1 |
| `k27/build-native-usbhost-standin.sh` | — | — | — | 1 |
| `k27/build-piano-micns.sh` | — | 47 | 21,46–47,50–51,59,63 | 1 |
| `k27/build-piano-rotated.sh` | — | — | 12,17–18 | 1 |
| `k27/build-soft-metal-plugin.sh` | 8 | — | 9,15,17,27–29 | 1 |
| `k27/check-a830-abi-host.py` | — | — | 63,70,73,75,79,88,98 | 1 |
| `k27/check-adc-map.py` | — | — | 11,61 | 1 |
| `k27/check-args-defaults.py` | — | — | — | 1 |
| `k27/check-audio2-family.py` | — | — | — | 1 |
| `k27/check-backlight-class.py` | — | — | — | 1 |
| `k27/check-bluetooth-stack.py` | — | — | — | 1 |
| `k27/check-cover-trackpad-class.py` | — | — | — | 1 |
| `k27/check-cpuidle-ceiling-patch.py` | — | — | 11 | 1 |
| `k27/check-cpuidle-gate-patch.py` | — | — | 37,42,47 | 1 |
| `k27/check-cpuidle-wake-patch.py` | — | — | 18,62,126–127,130–131 | 1 |
| `k27/check-driver-memory.py` | — | — | — | 1 |
| `k27/check-gpu-abi-match.py` | — | — | — | 1 |
| `k27/check-kext-header-linkage.py` | — | — | 17,252,258 | 1 |
| `k27/check-kext-imports.py` | 352,354–355,374–375 | 103,149,157–159,164–165,173–175,189,204,283,355,374–375 | 138,165,184,290,372–373 | 1 |
| `k27/check-kext-stack.py` | — | — | 87 | 1 |
| `k27/check-kext-sysctls.py` | — | — | 56,66–67 | 1 |
| `k27/check-kext-vtable-slots.py` | — | — | — | 1 |
| `k27/check-mipps-packaging.sh` | — | 14 | 14 | 1 |
| `k27/check-native-kexts.py` | — | — | — | 1 |
| `k27/check-ntc-curve.py` | — | — | — | 1 |
| `k27/check-piano-bootargs-kc.py` | — | — | 7,79–80 | 1 |
| `k27/check-pianoir-setpower.py` | 409–410 | 409–410 | 19,26,48,409–410,433,442 | 1 |
| `k27/check-policy-header.py` | — | — | — | 1 |
| `k27/check-thermal-map.py` | — | — | 9,71 | 1 |
| `k27/check-tsens-irq.py` | — | — | 11,55 | 1 |
| `k27/check-usbhost-stack.py` | — | — | — | 1 |
| `k27/check-uva47-kc.py` | — | — | — | 1 |
| `k27/coalesce-weak.py` | — | — | — | 1 |
| `k27/compact-seed.py` | — | 119 | 7,17–18,47–48,80,88,108,114,120,123 | 1 |
| `k27/gen-piano-gpu-inputs.py` | 41 | 17,41,395 | 8,191,193 | 1 |
| `k27/gen-touch-calibration.py` | — | 7,14,31,34 | 7,14,31,34 | 1 |
| `k27/k27-sdk-env.sh` | — | — | 13,28,36–37,46 | — |
| `k27/k27-tree.sh` | — | — | 4–5,8 | — |
| `k27/k27_tree.py` | — | — | 20,23 | — |
| `k27/k27_xnu_input.py` | 39,51 | 21,92 | 35,111 | — |
| `k27/kc-space.py` | — | — | — | 1 |
| `k27/kext-inputs.sh` | — | — | 7 | — |
| `k27/kext_object.py` | — | — | — | — |
| `k27/normalize-bluetooth-codeless.py` | — | — | — | 1 |
| `k27/plugin-name.py` | — | — | 5,54,59,64,67 | 1 |
| `k27/prepare-kext-sdk.py` | — | — | 72,154,161,164 | 1 |
| `k27/probe-symbols.py` | — | — | — | 1 |
| `k27/probe.sh` | — | — | — | — |
| `k27/prove-args-defaults.py` | — | 40 | 5,63,90,96–97,281 | 1 |
| `k27/render-native-kexts.py` | — | — | — | 1 |
| `k27/run-a830-host-tests.py` | 216 | 216 | 158,215,227 | 1 |
| `k27/stage-boot-run.py` | — | 60,67,140,143,171 | 18–21,72,93,137,145,151,171 | 1 |
| `k27/stage-piano-gpu-firmware.py` | 55,57 | 57 | — | 1 |
| `k27/stage-soft-metal.py` | — | 3–4,15,68,73,76,80,136,144,148,214,247 | 18–19,150,156,211,219,228–229,239,245,247 | 1 |
| `k27/still-wallpaper.py` | — | 10–11,13,17,31 | — | 1 |
| `k27/sync-ionetworkinterface-188.py` | — | — | — | 1 |
| `k27/warm-seed.py` | — | 54–55,70,73,78,82,84,209–210,212,218,230,242,260 | 9,12–13,17,20,49,77,182,186–189,204,210,212–213,218,226,259–261,263,267–268,304,318–321,355–356 | 1 |
| `k27/xhci-abi.py` | — | — | 22,152 | 1 |
| `k273/apfs-file-flags.py` | — | — | 3,13,57 | 1 |
| `k273/build-k273-esp.py` | — | 372,848 | 15,230,372,795,804,813,840,844–845,848,865–866,931 | 1 |
| `k273/build-k273-image.sh` | — | — | 37,76 | 1 |
| `k273/build-pool-esp.py` | — | 278,296 | 278,288,292–293,296,313–314 | 1 |
| `k273/cat-b-wave2-args.py` | — | — | — | 1 |
| `k273/check-family-abi.py` | — | — | — | 1 |
| `k273/compact-kc-linkedit.py` | — | — | — | 1 |
| `k273/daily-cat-a-args.py` | — | — | — | 1 |
| `k273/decompress-kernelcache.py` | — | 54 | 7,54 | 1 |
| `k273/decrypt-aea.py` | — | 3,47 | 2–3,6,8,31–32,42,47,51 | 1 |
| `k273/diff-field-offsets.py` | — | — | — | 1 |
| `k273/disk-of.py` | — | 4–6,28,36,42 | 4,24,37,47 | 1 |
| `k273/ipsw-members.py` | — | — | 11–13,33,194,235,267 | 1 |
| `k273/m2-sleep-args.py` | — | 6,146 | — | 1 |
| `k273/make-root-image.sh` | — | 54,63 | 35,42,62,88 | 1 |
| `k273/make-systemos-variant.sh` | 54 | 54,58–59,65,71,79,95,129 | 31,58–59,65,71,73–74,79,91,95,102,129 | 1 |
| `k273/make-systemos.sh` | — | 27–28,30,34,38,46–47,61,64–65,99–100 | 28,30,37–38,46–47,56,59–61,64–65,68–71,75–76,81–82,86,88–96,99–100 | 1 |
| `k273/make-trust.py` | — | — | 8,59–60 | 1 |
| `k273/prepare-k27-tree.sh` | — | 69,72,82,104,116–118,129,132,135,152,155,158 | 22,34,96,201–202 | 1 |
| `k273/root-inputs.sh` | — | — | 18 | — |
| `kc/build-kc-k27.sh` | 38 | — | 38,43,45,50 | 1 |
| `kc/check-fileset-features.py` | — | — | — | 1 |
| `kc/check-gop-handoff.py` | — | — | — | 1 |
| `kc/check-kc-output.py` | — | — | 194 | 1 |
| `kc/fileset_kc.py` | — | — | — | — |
| `kc/gen-iomfb-abi.py` | — | — | 64 | 1 |
| `kc/kc-build.py` | — | — | — | 1 |
| `kc/kc-disasm.py` | — | — | 4,22 | 1 |
| `kc/kc-inputs.sh` | — | — | 27,31,36 | — |
| `kc/kc_emit.py` | — | — | — | — |
| `kc/kc_layout.py` | — | — | — | 1 |
| `kc/kc_native.py` | — | — | — | — |
| `kc/kc_prelink.py` | — | 63 | — | — |
| `kc/kc_vtable.py` | — | — | — | 1 |
| `kc/ptrauth_disc.py` | — | — | — | 1 |
| `kernel/build-kernel.py` | 78,81 | 78,81 | 75–76,82,84–87,152 | 1 |
| `kernel/compare-kernel.py` | — | — | 4,9–10,13,104 | 1 |
| `kernel/daily-kernel.sh` | — | — | — | 1 |
| `kernel/fakeroot.sh` | — | 33–34,37–38 | 13–14,41,48 | — |
| `kernel/k27-source.py` | — | 27 | — | 1 |
| `kernel/native-make.sh` | — | — | — | 1 |
| `kernel/vma2-segaddrs.sh` | — | — | — | 1 |
| `native/piano-mic-probe/build.sh` | — | 18,20 | 14,16,22,25 | 1 |
| `native/piano-monitor-app/build-app.sh` | — | 39 | 25,39–40,42 | 1 |
| `native/piano-osk/build.sh` | — | 19,21 | 15,17,23,26 | 1 |
| `native/piano-power-settings/pane/build-pane.sh` | — | 21,28 | 17,19,21,23,26,28,30 | 1 |
| `native/piano-remote/build-piano-remote.sh` | — | — | 39–40,46,51,59–61 | 1 |
| `persist/base-seed.py` | — | 17 | 17 | 1 |
| `persist/build-all.sh` | 12 | 12,30 | 12 | 1 |
| `persist/build-boot.py` | 47 | 47 | 47,222 | 1 |
| `persist/build-esp.py` | — | 46,51,238,662,847 | 8,11,16,18,55–56,58,128,389,472,474–475,519,525,528,838,842,844,847,864–865 | 1 |
| `persist/build-gpt.py` | — | 195,197 | — | 1 |
| `persist/build-maint-fast-io.sh` | — | 34–35 | — | 1 |
| `persist/c179/mk-esp-c179.py` | — | — | 304 | 1 |
| `persist/common.py` | 20 | 20,91,662,665,667,683,686,693,710,727 | 662,665,667,683,686,693,710,727,914–915,950–951 | — |
| `persist/firmware.py` | — | — | — | 1 |
| `persist/maint-session.py` | 95,112,304 | 53,95,102,106,112,214,304,544,984,1050,1120,1194,1287,1308,1330,1381,1394,1566,1569,1611,1739,1754,2144,2151–2152,2156,2160,2162–2163,2421,2425,2430,2432,2506,2611,2767,2798,2867,2960,3040,3090,3139,3147,3191,3591,3603,3695,3749,3865,3867,3869,3902,3906,3923,3946,3950,3967,3969,3971,3974–3975,3977,3999,4012,4048,4050,4054,4084,4278,4284,4309,4322,4433,4461,4491,4573 | 20,23,34,46,53,95,102–103,106,109,112,362,364,371,544–545,1050,1308,1388,1390,1394–1396,1400,1408–1409,1413,1446,1451,1969,2082,2084,2089,2104,2106,2118,2125,2127,2129–2130,3245,3247–3248,3250,3252,3256–3257,3264,3266,3268,3272,3275,3277,3280–3281,3302,3308–3310,3338,3347,3350,3356,3368,3374,3390,3395,3399,3405,4015,4020,4023,4026,4028–4029,4572–4573,4663 | 1 |
| `persist/payload_update.py` | — | — | — | 1 |
| `persist/qualify_nvram_pathb.py` | — | 47–51,105,400,403,413,428–429,445–446,449–452,454–458,465,467,469–470,762 | 47,375 | 1 |
| `persist/sign.sh` | — | — | — | 1 |
| `release/compose-step36p16.py` | — | 42,45,52,218–219,278,408,1157,1161,1216,1252 | 42,45,52,1092,1150,1155,1160 | 1 |
| `release/derive-step36p16-installers.py` | 30,126–127,142,162,164–165,245,254 | 30,46,126–127,142,162,164–165,245,248,254,271,288,402 | 245 | 1 |
| `release/stage-step36p16.py` | — | 565–566,571,596,598,670,876,881–882,976,1230,1267,1306,1341,1354 | 876,881–882,894,1267,1341 | 1 |
| `release/step84/audit-kc.py` | 16–17 | 16–17 | — | 1 |
| `release/step84/build-kc84.sh` | 7–8,14 | 7–8,37 | — | 1 |
| `release/step84/build-ram84.sh` | 22–23,28,68 | 22–23,32–33,55,68–69,111 | 30,32–33,36,69,111 | 1 |
| `release/step84/clone-kc84.py` | 26,220,223,268,271,315 | 26,220,223,268,271,315 | — | 1 |
| `repro/boot-dtb.py` | — | — | — | 1 |
| `repro/check-host.sh` | 42,47,58–66,98 | 17,19,26,30,36,39,41–43,47,51,54,58–66,75,98 | 22,24–26,30,36,39,41–43,47,51,60–61,63–66,68,71,73,75–78,98–100 | 1 |
| `repro/detect-unit.py` | — | 5,11,16,152,193,195,198–199,288,300 | 5,10–12,16,56,115–116,121,152,189,191,193,195,198–199,206,288,296,298–300 | 1 |
| `repro/fetch-and-build.sh` | — | 70 | 38,48,65,67–69,71 | 1 |
| `repro/fetch-ipsw.py` | — | 12,76–77 | 8,11–12,16–18,21,74–77,82,85,87–90,108,110,154–157,159,174,176,184,186,207,217 | 1 |
| `repro/k27-inputs.py` | — | — | 81,83–85,88,91,93 | 1 |
| `repro/unit-profile.py` | — | — | — | 1 |
| `repro/verify-root.py` | — | — | 9,114 | 1 |
| `repro/volume-manifest.py` | — | — | 3,7,17,20,101,107,110–111,133–134 | 1 |
| `switch/pack-selector.py` | — | — | — | 1 |
| `unixnu.sh` | 9 | 9,37,43,45,52–53 | 9 | 1 |
| `userland/full-userland.py` | — | 23 | — | 1 |
| `userland/install.sh` | 1559 | 69,73–74,76,81–83,85–87,95,123,145,151,156–157,168–169,182,190–191,204,209,214,223,242,245,263,315,326,361,409,420,463,575,580,624–625,635–636,768–769,783,796,819,890,907,1061,1151,1168,1414,1507,1553–1555,1559,1561,1568,1591,1640,1676,1684,1692,1699 | 157,169,463,768,796,846,907,1561,1591,1640 | 1 |
| `userland/seed-gpu-addon.py` | — | 5–6 | 10 | 1 |
| `userland/stage.py` | 592–593,616–617,2401 | 15,18,20,48,116–117,120–121,125–126,129,136,145–146,149,151,172,175,268,270,320,376–377,422,474,479,514,565–567,569,592–593,616,687,805,865,959,986,1004,1314,1376,1381–1382,1446,1645,1662,1667,1748,1754,1762,1766,2018,2046,2050,2056,2064,2110,2155,2241,2261,2379,2381,2392,2399,2401 | 5,61–62,65,763,1017,1033,1040–1044,1049,1067,1109,1112,1278,1362,1479,1524,1584,1596–1597,1610–1612,1620,1649,1669,1721–1722,1744,1756,1762,1766,1884–1885,2009,2013 | 1 |
