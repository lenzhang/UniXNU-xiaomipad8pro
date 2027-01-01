# The machine identity (2026-11-12)

What macOS on piano calls itself: the root's `model`, `target-type`, `target-sub-type` and `compatible`, and `/product`'s
`fdr-product-type`, `sub-product-type`, `unique-model` (and the display strings `product-name`, `product-description`,
`product-soc-name`, kept in `configs/k27-adt.toml`). Since the VM era it is Apple's vma2 identity (`VirtualMac2,1`, `VMA2MACOS`,
`VMA2MACOSAP`). This page is the inventory of what depends on it (the kernel, the kernel collections, macOS 27.0.1's userland,
this repository), the candidates for another one, the build switch, and what a boot with another identity must show.

Sources: the native kernel collection (`out/k27/kc-k27-native.bin`) and Apple's kernelcaches (the vma2 27.0.1 base `kc27.bin`, the
27.3 `kernelcache.release.mac17j`): their `__PRELINK_INFO` (Info.plists, matching dictionaries) and strings; the k27 XNU source;
the installed macOS 27.0.1 (26A434) on the tablet, read only: its dyld shared cache's strings mapped to images with the cache's
`.map`, the system volume's files, `sysctl`, `ioreg`, `system_profiler`; the Data seed (mounted read-only). Behaviour, strings and
symbols only, no disassembly. "verified" = read in those sources or on the tablet; "inferred" = not yet seen on a boot.

## 1. The result in short

- **No kext matches on the identity.** Not one personality in the native collection (Apple's 55 bundles or our 25 kexts) matches on the
  root's model, target-type or compatible; ours match `IOPlatformExpertDevice` by class, the platform expert is ArmDTPlatform
  (`IONameMatch` `device-tree`, the root node's name). The vma2 base's own platform expert (AppleVirtualPlatformARMPE, compatible
  `AppleVirtualPlatformARM`) and the 27.3 kernelcache's (AppleARMPE, compatible `AppleARM`) are not linked or do not match. The
  note in `configs/k27-adt.toml` and `bringup-debugging.md` §5.3 that "the vma2 kernel collection's kexts match on it" holds for
  the VM-era collection only (verified).
- **"Is this a virtual machine" is not the model.** About 65 frameworks and daemons ask `kern.hv_vmm_present` (ADT `/defaults
  vmm-present`), which the desktop images already set to 0 (the tablet reads `kern.hv_vmm_present: 0`). The model string
  `VirtualMac2,1` itself appears in a handful of places (ProductKit's product tables, MobileDevice's device map, CoreTypes' icons,
  warmd, configd's databases).
- **So the identity is a userland choice**, with a few kernel constraints (section 3). The kernel-side values (chip-id,
  `/chosen` security values, `vmm-present`, `serial-number`) stay as they are in every candidate.

## 2. Inventory

### 2.1 The kernel (k27, xnu-12377)

| Value | Read by | Effect | State |
|---|---|---|---|
| root `model` | `IODTPlatformExpert::getMachineName` | `hw.model` and `hw.product` (arm64: both the root model) | verified (source, tablet) |
| root `compatible[0]` | `getModelName` ("AAPL," stripped) | `hw.target` (today `xiaomi,piano`, the DTS's first entry) | verified |
| root `target-type` | `gTargetTypeBuffer[16]` (pe_init.c), `hw.targettype`, `hw.jetsam_properties_product_type` (fallback) | `PE_device_is_simulated()` is true when it contains `sim`; `J236c` enables a CPU tunable; panic info | verified (source); tablet: `hw.targettype: VMA2MACOS` |
| `/product unique-model`, `sub-product-type` | `gUniqueDeviceTargetTypeBuffer[16]`, `gUniqueDeviceModelTypeBuffer[32]` | panic log / panic info only | verified (source) |
| `/product product-soc-name` | `machdep.cpu.brand_string` | System Information's Chip | the display-names change (`configs/k27-adt.toml`) |
| `/defaults vmm-present` | `kern.hv_vmm_present` | the userland's VM test (2.3) | verified |
| `/chosen chip-id` (0x8011), `board-id` (absent), `security-domain`, `certificate-*`, `effective-*` | AppleImage4 / Image4 (chip environments incl. `CHIP_VMA2*`), AMFI | trust caches, cryptexes, image4 checks | verified (strings): **not touched by any candidate** |

### 2.2 The kernel collections

| Collection | Identity matching | Identity read in code | State |
|---|---|---|---|
| native (`kc-k27-native.bin`: kc-keep.txt + DiskImages + their closure, 55 Apple bundles, 7 of them KPI pseudo-kexts, + this repository's) | none: Apple's personalities match IOResources, IOMedia, IOHIDInterface, `defaults`, child-node names (`scaler,s5l8960x`, `iommu-mapper`, `audio-data,hdmi`); ours `IOPlatformExpertDevice` by class, `paravirtualizedgraphics,gpu`, IOResources | IOgPTPPlugin: `target-type` must exist (`targetTypeStr != nullptr`), then its `TemperatureSensor` table (J274 ... J493, "PMU tdevN") names a HID temperature sensor for clock drift; no entry for VMA2MACOS, K114c or Piano. AppleM2ScalerCSCDriver reads `target-type` (inert: no scaler node). Image4/AppleImage4/AMFI/sandbox/IOCryptoAccelerator: chip-id, board-id, `kern.hv_vmm_present` | verified |
| vma2 base `kc27.bin` (VM era) | AppleVirtualPlatformARMPE on root compatible `AppleVirtualPlatformARM`; the paravirtual kexts on virtio IDs | - | verified; not in native boots (`check-native-kexts.py`) |
| 27.3 `kernelcache.release.mac17j` | AppleARMPE on root compatible `AppleARM` (the 27.3 profile's compatible `K114cAP` leaves it out, ArmDTPlatform stays the platform expert) | AppleTopCaseDriverV2: per-model personalities `Mac MTP Actuator/MT/Keyboard - <model>` with `ModelNumber` (Mac14,2 ... Mac18,1, Mac17,11 among them) on `IOHIDInterface` with `Transport` FIFO: only an Apple internal keyboard/trackpad (MTP) would meet them; IOgPTPPlugin's same table (no K114c) | verified (Info.plists) |
| this repository's kexts | `IOPlatformExpertDevice` by class | none reads model, target-type or compatible (grep) | verified |

### 2.3 macOS 27.0.1's userland (the retired VM-era system volume; historical inventory)

This inventory describes the 27.0.1 binaries analysed before the 27.3 migration, not the tablet's current userland. The tablet's
system volume is macOS 27.3 since 2026-11-14; the old 27.0.1 volume was cleared ([persistent-boot.md](persistent-boot.md) §13).

| What | Who (images whose strings name it) | Effect / note |
|---|---|---|
| `kern.hv_vmm_present` | ~65: SkyLight, QuartzCore, CoreVideo, MediaToolbox, libMobileGestalt, ApplePushService, IDSFoundation, AuthKit, AppleAccount, DeviceIdentity, FindMyBase, MobileActivationMacOS, SoftwareUpdateCoreSupport, OSInstaller, ControlCenter, Sharing, AirPlaySupport, CoreML/Espresso/ANE, Hypervisor, Virtualization, WebGPU, ... (sharingd, akd, identityservicesd, tccd, storekitagent: `isVirtualMachine`) | the VM test: the identity's VM-ness. 0 natively already |
| the literal `VirtualMac2,1` | ProductKit, ProductKitCore (model → product tables), MobileDevice (device map: VirtualMac2,1-2,3, Mac14,2, MacFamily20,1), CoreTypes Info.plist (`com.apple.virtual-machine` icon for model codes `VirtualMac`, `VMWare`), warmd (`VirtualMac`) | names, pictures and icons; nothing else found |
| ProductKit's model table | knows Mac14,2, MacBookAir10,1, Mac15,3-15,14, Mac16,1-16,13, Mac17,2-17,9, Mac17,14-17,16, Mac18,5, iPad8,6, VirtualMac2,1 | **Mac17,10-17,13 (so Mac17,11, K114c) are unknown to 27.0.1**; an unknown model takes the fallback (System Information shows `product-name`) |
| `/product` values | libMobileGestalt: `target-sub-type`, `unique-model`, `sub-product-type`, `compatible-app-variant`, `compatible-device-fallback`, `product-description`, `thin-bezel`, `artwork-device-subtype`, `graphics-featureset-class`, `oled-display`, `board-id`; AppleDeviceQuerySupport: `fdr-product-type`, `hw.product` | MobileGestalt's answers (device class, idiom, App Store variant `MacFamily20,1`, the iPad an iOS app sees: the kernel answers `hw.machine` `iPad8,6` to iOS processes, `compatible-device-fallback` agrees) |
| `/product artwork-device-subtype`, `partially-occluded-display` (27.3 line, since 2027-01-01) | libMobileGestalt, for the whole machine | 1986 and 1, the real Mac17,11's: macOS draws its Dynamic Island. `piano-island=0` puts the values from before back at the start ([island.md](island.md)) |
| `hw.target` (root compatible[0]) | libramrod, Bootability, OSPersonalization, MSUDataAccessor, SoftwareUpdateCoreSupport, SUDocAssetsUI, AssistantServices, CoreUtils, dyld | restore/update/personalisation paths mostly |
| `hw.targettype` (target-type) | BrightnessControl, perfdata, ProactiveSupport, coreroutine, DistributedEvaluation, libramrod | BrightnessControl per target (inferred: tables for Apple panels; none for VMA2MACOS today) |
| `hw.product` / `hw.model` | SoftwareUpdateCoreSupport, libauthinstall, libamsupport, BiomeFoundation, AppleDeviceQuerySupport, Bootability; System Information, ProductKit (IORegistry `model`) | Software Update's catalog query and TSS (2.5) |
| per-target / per-model tables | AboutSettings, MonitorPanel, Portrait (J413 ...); BiometricKitUI, MicroLocationDaemon (Mac15,4, Mac16,2, ...) | a real model's entry brings its UI assumptions (About picture, built-in display options, Touch ID UI) |
| `board-id` (`/chosen`, absent here) | LoginUIKit ("No board-id entry was available"), CoreDisplay/IOKit (`board-ids`), libpmenergy, PowerlogCore, GPUInfo, MobileAssetDaemon, SoftwareUpdateCoreSupport, OSPersonalization, libAudioDSPCore, VoiceProcessor, libImage4 | unchanged by every candidate (an absent board-id is today's state) |

> **27.3 line (2026-11-24, confirmed on the tablet):** `configs/k273-adt.toml` sets `/chosen board-id = 4` and `chip-id = 0x6050`, the 27.3 BuildManifest's K114cAP values (ApBoardID 0x04, ApChipID 0x6050, ApSecurityDomain 0x01). `ioreg` on the tablet reads `board-id = <04000000>`, `chip-id = <50600000>`, `hw.target` K114cAP, and no "No board-id entry" log line. The rows above describe the retired 27.0.1 (vma2) identity.

| system-volume files by model | CoreTypes icons, `/System/Library/Displays/.../Overrides/Models` pictures, jetsam (`com.apple.jetsamproperties.Mac.plist`: one file for every Mac, no per-target keys), IOPlatformPluginFamily (Intel only) | pictures; jetsam unaffected |
| Data volume, written at runtime | configd `preferences.plist` and InterfaceNamer `NetworkInterfaces.plist` carry `Model` = hw.model; a file made on another model is moved aside (`preferences-<model>.plist`, `NetworkInterfaces.plist-<model>`) and a new one started; ComputerName / LocalHostName / SMB `NetBIOSName` default from the model and product name | **verified on the installed store**: the seed's files (made on iPad7,1) were moved aside at its first VirtualMac2,1 boot (2026-11-11 20:31). A new identity does the same once: network services new, and the interface database empty, so en0/en1 wait for InterfaceNamer's IOKit-quiet timeout (240 s) unless a model-less database is staged (desk-dev does: `tooling/k27/desk-dev-NetworkInterfaces.plist`) |
| the Data seed | no MobileGestalt cache, no eligibility cache, no `Model` other than the seed era's iPad7,1 | RAM images with any identity start clean; the installed store may hold a MobileGestalt cache made under VirtualMac2,1 (root-only, not read: inferred risk, delete it at the first boot of a new identity) |

### 2.4 What the tablet shows today (installed system, 2026-11-14: 27.3)

`hw.model` Mac17,11, `hw.target` K114cAP, `kern.hv_vmm_present` 0; System Information: Model Name "Xiaomi Pad 8 Pro", Chip
"Snapdragon 8 Elite", 13 GB. `pmset -g batt` lists InternalBattery-0, the desktop has the battery icon, and Wi-Fi passed DHCP,
gateway/Internet ping, DNS and HTTPS (boot 10i). The retired 27.0.1 system showed VirtualMac2,1 / VMA2MACOS and, on its old
profile, no InternalBattery ([results-2026-11-14.md](results-2026-11-14.md)).

### 2.5 This repository

- `configs/k27-adt.toml` (the values), `board.toml` (comments), `tooling/adt/make-piano-adt.py` (merges them);
  `logs/adt/piano-k27-adt.txt` (a dump).
- `tooling/k27/desk-dev-NetworkInterfaces.plist` has no `Model` on purpose (InterfaceNamer keeps a model-less database).
- Comments only: `package/PianoPower/PianoBattery.cpp`, `package/NativeGopDisplay/NativeGopDisplay.cpp`, the UPSTREAM files of
  ARMPlatformStandIn / PianoUsbHostStandIn, `tooling/kc/build-kc-k27.sh` ("vma2" = the KC base, not the ADT identity).
- `docs/policy.md` (Low Power Mode "not offered on VirtualMac2,1": inferred, unverified), `el1-native-plan.md` (plan R8).
- No code reads the model. No J-number or Mac model in code.

## 3. Constraints on any identity (the kernel-relevant part)

- Keep chip-id 0x8011, `/chosen` `certificate-*` / `effective-*` / `amfi-only-platform-code`, `/defaults vmm-present`, the root
  `serial-number` (the Data seed was made with it), `compatible-app-variant` MacFamily20,1.
- `target-type`: present (IOgPTPPlugin), at most 15 characters (`gTargetTypeBuffer[16]`), never containing `sim`
  (`PE_device_is_simulated`), not `J236c`. `unique-model` at most 15, `sub-product-type` at most 31 characters.
- Root `compatible`: the identity's entry first (hw.target), never `AppleARM` or `AppleVirtualPlatformARM` (Apple's platform
  experts would match), the DTS's entries after it.
- No `iPad` anywhere in the model string: the VM era's `iPad7,1` identity made apsd abort (vma2 fixed it); a name such as
  `XiaomiPad8Pro,1` contains `iPad`.

## 4. Candidates

The tablet installed candidate C on 2026-11-14: 27.3 userland, Mac17,11 shown as "Xiaomi Pad 8 Pro". The option table below
retains the 2026-11-12 comparison; "vma2" is now the retired line, and its 27.0.1-specific rows describe that option, not today.

| | vma2 (retired 2026-11-14) | A `piano` | B a real portable (e.g. Mac14,2 / J413) | C the 27.3 line (Mac17,11 / K114c) | C-light `k114c` |
|---|---|---|---|---|---|
| model / target-type / sub-type / compatible[0] | VirtualMac2,1 / VMA2MACOS / VMA2MACOSAP / xiaomi,piano | Piano1,1 / Piano / PianoAP / PianoAP | Mac14,2 / J413 / J413AP / J413AP | Mac17,11 / K114c / K114cAP / K114cAP | as C, on 27.0.1 |
| kernel side (section 3) | - | unchanged | unchanged | new KC base, new kernel line | unchanged |
| KC | vma2 base | same | same | mac17j base, the profile's roots | same as today |
| userland | 27.0.1 | 27.0.1 | 27.0.1 | 27.3 (26C5035r) | 27.0.1 |
| System Information | the product-name; Model Identifier VirtualMac2,1 | product-name; Piano1,1 | "MacBook Air (M2, 2022)" and its picture from ProductKit (a false product) | 27.3's table: MacBook Pro (14-inch ...) if it knows Mac17,11 (inferred), not the product-name | product-name; Mac17,11 (unknown to 27.0.1) |
| Software Update | VM assets | none for an unknown model (inferred) | real Mac14,2 updates offered; preparing fails at personalisation (no SEP, no nonce), after a multi-GB download (inferred) | real Mac17,11 updates | real Mac17,11 updates (27.x) offered (inferred) |
| risks | the name | apsd and other daemons on an unknown model (the iPad7,1 lesson; must be seen on a boot); generic icons | per-model UI (About, MonitorPanel's built-in display, Touch ID UI tables), IOgPTPPlugin looks for "PMU tdev5" (absent), Apple ID/iCloud sees a real Mac model without SEP attestation | all of B's for Mac17,11 on 27.3, plus the cost below | B's Software Update and Apple ID risks; ProductKit fallback |
| cost | none | ADT only (this switch) | ADT only | a new line (below) | ADT only (this switch) |

**C's cost** (UniXNU `profiles/os/macos-27.3-26C5035r`, run by UniXNU-sheng on SM8550): the Mac17,11 kernelcache as the KC base
with its roots list (AppleARMPlatform, ApplePMGR, AppleARMWatchdogTimer, IOGPUFamily, IOMobileGraphicsFamily, the USB device and
host stacks, IO80211Family, IOBluetoothFamily, AppleTopCase, EndpointSecurity, ...: the 27.0.1 native collection keeps 16 roots (kc-keep.txt)
+ DiskImages), xnu-12377 rebuilt as `target = "macosx"` with the macOS series (Darwin 26 KPIs, shared-region size, ...); every
native kext rebuilt and its Apple ABIs re-derived against the 27.3 collection (IOMobileFramebuffer for NativeGopDisplay, IOGPU /
IOAccelerator for PianoA830, IOHID, IONetworking/Skywalk, IOAudio2); the Metal plugin's frontend against 27.3's Metal; the OS,
SystemOS and App cryptex images of 26C5035r on linux_rootfs; a new Data seed (the 27.3 template with the accounts), so the
installed store (seeded from the 27.0.1 image) is not resumed: a new store, the owner's files moved over by hand. The
native-kext rule and `check-native-kexts.py` hold unchanged. The identity part of C is the small part; it can be tried first on
27.0.1 as C-light.

**C-light** (the 27.0.1 vma2 KC base with the Mac17,11/K114c ADT identity) is plausible: nothing in the native collection matches
on the identity (2.2), so kext matching does not change; what changes is userland, as for B, except that 27.0.1 does not know
Mac17,11 (2.3), so its names fall back to product-name.

## 5. The switch

`configs/k27-identity/NAME.toml` holds an identity's model values (`["root"."string"]`, `["product"."string"]`); vma2 is
`configs/k27-adt.toml` itself. `tooling/adt/set-identity.py IN OUT --identity NAME` applies one to a built ADT (everything else byte
for byte; the round trip of the input is checked) and marks the root with `unixnu-identity = NAME`; `--show` prints an ADT's
identity.

- `PIANO_IDENTITY=piano|k114c tooling/k27/build-native-image.sh`: out/ram and out/ram-dump take `out/adt/piano-k27-id-NAME.adt`;
  `out/adt/piano-k27.adt` (the ESP's) keeps vma2.
- `DESK_IDENTITY=piano|k114c tooling/k27/build-desktop-images.sh NAME...`: the images go to `out/ram-NAME-IDENTITY/` (the dump
  image keeps the input ADT).
- `tooling/persist/build-esp.py` refuses an ADT with the mark unless `PIANO_IDENTITY_INSTALL=1`.

Default: vma2, nothing changes.

## 6. What a boot with another identity must show

Images (2026-11-12 23:05, built with this switch from one snapshot of the main checkout's KC, ADT and Turnip seed as
`DESK_RTC_OFFSET=1794397906 DESK_IDENTITY=<id> tooling/k27/build-desktop-images.sh desk-dev`; desk-dev's profile and ssh key, Data
volatile (`data-persist=0`), `piano-reset-after=3600`, command line 954/959 bytes, `verify-ram-images.py` PASS; out/ is not
committed):

| Image (out/) | Identity | boot image sha256 |
|---|---|---|
| `ram-desk-dev-id-vma2` | vma2, the control (same inputs) | `0b3aeff179860b3e...` |
| `ram-desk-dev-id-piano` | A | `f5a3e6d1bef484c4...` |
| `ram-desk-dev-id-k114c` | C-light | `1b31e069e43606e6...` |
| `ram-desk-dev-id-dump` | the loop's dump image | `ac55eaf9165ffb5a...` |

On the boot, from the Mac (`tooling/native/desk-ssh.sh`), after the owner's login (`desk-login.sh`):

| # | Check | Command / where | Pass |
|---|---|---|---|
| 1 | boots, login window, desktop after login | console; webcam | as vma2 desk-dev |
| 2 | the identity | `sysctl hw.model hw.target hw.targettype hw.product kern.hv_vmm_present`; `ioreg -c IOPlatformExpertDevice -d 1 -r \| grep -E 'model\|target\|compatible\|unixnu-identity'` | the overlay's values, vmm 0 |
| 3 | names | `system_profiler SPHardwareDataType`; `scutil --get ComputerName; scutil --get LocalHostName` | Model Name = product-name, Model Identifier = the model, Chip = product-soc-name |
| 4 | WindowServer, loginwindow, Dock, Finder stable 10 min | `pgrep -l -x WindowServer loginwindow Dock Finder` at login and 10 min later | same PIDs |
| 5 | no new crash loops | `ls -t /Library/Logs/DiagnosticReports \| head -30` (and `~/Library/Logs/DiagnosticReports`) after 10 min; `launchctl list \| awk '$2 != 0 && $2 != "-"'` | nothing vma2 desk-dev lacks; in particular no apsd, akd, identityservicesd, sharingd, softwareupdated, MobileGestalt-helper report |
| 6 | apsd | `launchctl print system/com.apple.apsd \| grep -E 'state\|pid\|last exit'` | running (or as on vma2) |
| 7 | configd's databases | `defaults read /Library/Preferences/SystemConfiguration/preferences Model`; `ls /Library/Preferences/SystemConfiguration`; the console's `desk-dev: usb net` line time | the new model; en1 up as fast as on vma2 (the staged model-less database) |
| 8 | battery | `pmset -g batt`, `pmset -g cap`, `ioreg -rc AppleSmartBattery \| grep -E 'CurrentCapacity\|IsCharging\|ExternalConnected'`; the menu bar (webcam) | as vma2; note whether `lowpowermode` appears (docs/policy.md's open question) |
| 9 | brightness, keyboard | the brightness keys (PianoBacklight's log lines), typing in Terminal, no Keyboard Setup Assistant | as vma2 |
| 10 | Software Update (only with the Mac's Internet Sharing up) | `softwareupdate --list 2>&1 \| head` | piano: nothing; k114c: note what is offered, install nothing |

## 7. Recommendation

1. Keep vma2 on the installed system until an identity's RAM boot passes section 6.
2. On the 27.0.1 line, boot A (`piano`) and C-light (`k114c`) once each (no other change in the images). A is the honest one
   (nothing claims to be an Apple product, Software Update finds nothing); its open risk is a daemon that refuses an unknown model
   (check 5/6). C-light previews the 27.3 line's identity on the hardware and finds its userland effects early, but is a real
   Apple model on 27.0.1 (Software Update offers real updates: keep it off).
3. For the 27.3 line (C): the identity costs nothing kernel-side either; what remains to decide there is whether Mac17,11's
   Apple names should show (27.3 likely knows Mac17,11, so System Information would say MacBook Pro rather than the product-name:
   check 27.3's ProductKit), or whether that line too takes an own identity (A's values work unchanged: nothing in the mac17j
   collection's matching depends on the model either).
4. Moving the installed system to a new identity, when it is chosen: on its first boot configd starts new network
   preferences and interface database (2.3: stage a model-less NetworkInterfaces.plist as desk-dev does, or accept one 240 s
   wait), delete the store's MobileGestalt cache once, and turn automatic Software Update checks off for an Apple model.

## 8. The 240 s network wait under k114c (2026-11-13) and its cause, AppleImage4

**Seen (the coordinator, installed ESP v3.3d with k114c, 01:33-01:45):** configd's InterfaceNamer logs `waiting for quiet`, then
4 minutes later `timed out waiting for IOKit to quiesce`, and only then names the interfaces (the USB network among them).
`ioreg`: `/defaults` (IOPlatformDevice) `busy 1` for the whole uptime, its parents ArmDTPlatform and K114cAP too; its child
AppleImage4 `!registered, !matched, active, busy 0`.

**Not the identity (verified, logs).** The registry was never quiet on vma2 either: every vma2 desk-dev boot of 2026-11-12
(19:40-20:27, `logs/usb-console/20261112-*`) has `desk-dev: iokit busy (configd 260+ s): defaults (IOPlatformDevice) busy 1`, and
the k114c RAM desk-dev boots of 01:02 and 01:24 the same. What hid it: InterfaceNamer names an interface that is in its database at
once and waits for the quiet only for a new one. desk-dev stages a model-less database (`named after 0s` on both identities); the
installed store had one with `Model` VirtualMac2,1. Under Mac17,11 that database is moved aside (section 2.3), en0/en1 are new, and
they wait for a quiet that never comes: the 240 s timeout.

**The cause (verified: the call sequence in 27.0.1's AppleImage4, strings and the resolved stubs; no code copied).**
`AppleImage4::start` finalizes its expert (`kmod_expert_finalize`, once), which calls `IOService::serviceMatching("IOAESAccelerator")`
and `IOService::waitForMatchingService(that, UINT64_MAX)`: it waits without a timeout for a registered IOAESAccelerator, then
finalizes the supervisor and registers. Natively there has been none since 2026-11-11, when NativeAES (UniXNU's SoftwareAES, the VM
era's AES accelerator) was dropped as unused. So AppleImage4's start never returns, its provider `/defaults` stays busy, and IOKit
never goes quiet, on every identity. The same sequence is in 27.3's AppleImage4 (`kernelcache.release.mac17j`), so the 27.3 line
(`configs/k273-adt.toml`, the same native kext list) has it too. No ADT property changes it (the wait is unconditional), and the
root `compatible` plays no part.

**The fix:** `package/SoftwareAES` back in `configs/k27-native-kexts.txt` (UniXNU's SoftwareAES 4a45326, UPSTREAM): NativeAES, an
IOAESAccelerator doing AES-CBC in software, matched on IOResources/IOBSD, registered after its known-answer tests. It also serves
the device key, selector 2212, with a fixed software key: once finalized, AppleImage4 entangles the nonce slots it resets with that
key and panics if the accelerator refuses it (the VM era's finding; the NativeAES-era native boot of 2026-11-11 01:33 got through
this step: `Image4: resetting: pdmg ...`, no panic). Its instance size (0x120) is the one both collections' IOCryptoAcceleratorFamily
gives IOAESAccelerator (their metaclass constructors).

**The boot's check (desk-dev, any identity):**

| Question | Command / line | Pass |
|---|---|---|
| the accelerator is there | console `SoftwareAES: NativeAES registered as the IOAESAccelerator ...`; `ioreg -r -c NativeAES -d 1` | the line; one NativeAES, registered |
| AppleImage4 finished | `ioreg -w0 -r -n defaults -d 2 \| grep -E 'defaults\|AppleImage4'` | `defaults` `busy 0`; AppleImage4 `registered, matched` |
| nonce entanglement | console `SoftwareAES: device key 2212 asked for ...`; no `panic: encryption failed` | (the line may be absent: only when AppleImage4 resets slots) |
| the registry goes quiet | console `desk-dev: iokit busy (configd 260+ s): none` | `none` |
| the interfaces without the staged database (`DESK_DEV_NETDB=0` image) | console `desk-dev: usb net: en1 is ours (named after Ns)`; on the tablet `ifconfig -l` | N well under 240 (seconds after configd starts), en0 and en1 listed |

Images (2026-11-13 02:10, this branch on main 9db4334: the KC rebuilt with SoftwareAES, kernel 0065, `PIANO_GPU=2
PIANO_VMM_PRESENT=0`, `NativeAES vs IOAESAccelerator: 0 problem slots`, 26 native kexts; main's Turnip seed; desk-dev,
`DESK_RTC_OFFSET=1794397906`, Data volatile, command line 959 bytes, `verify-ram-images.py` PASS; out/ is not committed):

| Image (out/) | Identity | Interface database | boot image sha256 |
|---|---|---|---|
| `ram-desk-dev-aes-k114c` | k114c | none (`DESK_DEV_NETDB=0`): the quiet test | `cf369a40ef1a2a61...` |
| `ram-desk-dev-aes-k114c-netdb` | k114c | staged, as desk-dev before | `0e61978a0bb61cc2...` |
| `ram-desk-dev-aes-vma2` | vma2 | staged | `f2eb4c849585fcfc...` |
| `ram-desk-dev-aes-dump` | the loop's dump image | - | `b37c9c421a2a34d1...` |

## 9. The 5 s wait before every app's first window (2026-11-22) and its cause, MobileGestalt's syscfg source

**Seen (the installed v13.1x, a Calculator launch under a whole-system spindump with its unified log):** every app needs 5.3-5.9 s
to its first window. The main thread spends 5.0 s in `-[NSApplication init]` → `+[NSAppearance _aquaAppearance]` →
`NSColorGetUserAccentColor` → `NSUserAccentColorGetHardwareAccentColorName` → `MGCopyAnswer("DeviceEnclosureColor")`, parked in
`dispatch_semaphore_wait`; libMobileGestalt logs `Unable to read diagnostic data from service`, then exactly 5.00 s later
`giving up waiting for match - runloop result is 3` (kCFRunLoopRunTimedOut) and `copySyscfgDictionary(void) enumeration of
<private> failed`.

**The path (27.3's libMobileGestalt: symbols, strings and the functions on this path; no code copied).** The enclosure color is
a syscfg key, so MobileGestalt builds its per-process sysconfig dictionary (`copySyscfgDictionary`, cached per process after the
first call, also when it stays empty). Its source list ("MGSysConfigPolicy") is the EAN one only with `/defaults
ean-storage-present` (an Apple-silicon Mac's NVMe EAN); otherwise, or when the EAN one fails, the default policy has a single source,
`DAAD` (diagnostic data access), plus `vmpv` (`/chosen syscfg-vmpv-data`) when `kern.hv_vmm_present` is 1. `DAAD` reads, in order:

1. `IODeviceTree:/chosen` `syscfg-v2-data` (data);
2. the property `AppleDiagnosticDataSysCfg` of an `AppleDiagnosticDataAccess` or `AppleDiagnosticDataAccessReadOnly` service;
3. unless `kern.hv_vmm_present` is 1: `IOServiceAddMatchingNotification(kIOMatchedNotification,
   IOServiceMatching("AppleDiagnosticDataAccessReadOnly"))` on a private run loop mode, `CFRunLoopRunInMode(5.0 s)`, the caller
   blocked on a semaphore, then step 2 again.

It then wants the magic `SCfg` and entries that fit, else `syscfg is not initialized!` and an empty dictionary. On a Mac, 27.3's
`AppleDiagnosticDataAccessReadOnly` kext drives the NOR flash's syscfg partition (an `AppleARMNORFlashDevice` named
`diagnostic-data,format1`, or an `AppleNANDConfigAccess`), so step 2 answers at once; on the Apple-silicon Mac read for this its
`AppleDiagnosticDataSysCfg` is 128 KiB of 0xFF (an erased partition), and its MobileGestalt logs `syscfg is not initialized!`,
`enumeration of <private> failed` and keeps an empty dictionary, without waiting. Piano has no such provider, so step 3 always times
out: once in every process that asks for a syscfg-backed key, and AppKit asks in every app's `NSApplication` init. By the code the
VM-era images never paid it (`vmm-present` 1 skips step 3; not measured on a VM-era boot): it came with the truthful
`vmm-present` 0.

**The fix: `configs/k273-adt.toml` `/chosen syscfg-v2-data`**, 24 bytes of 0xFF: the Mac's erased region, in the length
MobileGestalt reads before the magic. Step 1 then answers at once and everything after it is what that Mac does: the same
`syscfg is not initialized!`, the same empty dictionary as after piano's timeout, `DeviceEnclosureColor` absent (the default accent
color), the raw-syscfg answer nothing. A valid empty `SCfg` table would also end the wait, but would make the raw-syscfg answer a
24-byte table where a Mac has none. Not changed here (they cost no time: their log lines carry the same millisecond):
`/product product-id` (`invalid product id '(null)'`: MobileGestalt's device map wants 20 bytes), `/arm-io soc-generation` (read
also by DeviceIdentity, MobileActivation and the ISP media-capture plug-ins: a value there is its own change), and
`/usr/lib/libMobileGestaltExtensions.dylib` (`couldn't load support library`: not in 27.3's shared cache; the Mac logs it too).

**The Wi-Fi address (2026-11-22, the first boot with the fix above):** apps no longer waited (35 launches, median 1.8 s to the first
window), but 97 waits remained over the whole boot, 92 of them the Wi-Fi address: background agents compute the UDID (`missing
value for property udid-version`), which needs it, and akd asks about every 5 s (82 waits). MobileGestalt's Wi-Fi address answer
reads, in order: `/chosen mac-address-wifi0`; the `local-mac-address` of a service named `sdio`, `wlan` or `marconi-wifi`; outside a
VM, 5 s of `IOServiceMatching("IONetworkController")`, looking among each controller's parents for one of those names; the syscfg
key `WMac`; then `Could not get wifi address`. A Mac answers at the first step (iBoot fills `/chosen mac-address-wifi0`, as it fills
`mac-address-ethernet0` and `mac-address-bluetooth0`); its Wi-Fi has none of those names either. **The fix:** `configs/k273-adt.toml`
`/chosen mac-address-wifi0` = a placeholder (`02:50:49:41:4e:01`) that a unit's ADT replaces with the unit's own address since 2026-12-05 (docs/drivers/wifi.md "The station's address is the unit's"); it was piano's shared locally administered address that the Wi-Fi interface en0 took by
default (a join profile's `mac=` can give en0 another, and MobileGestalt then still answers this one: only
MobileGestalt and libZhuGeArmory read the property, and the identity keys only need it stable).

**The UDID's form (2026-12-27):** `configs/k273-adt.toml` `/product udid-version` = 2 answers the property that line misses. An
Apple-silicon Mac's UDID is version 2, `chip-id` in 8 hex digits, a dash and `unique-chip-id` in 16, so it no longer needs the serial
or the Wi-Fi address (the donor, `c3d687288f97e9f73a32fac44943769deac59976`). A release that carries an installed
ADT forward gets the same property.

**The sandboxed daemons (2026-11-22, the second boot):** 6 waits were left, in two kinds of process. studentd and symptomsd-diag run
under sandboxes that deny IOKit property reads except a short list, so they can read neither `/chosen` property; on a Mac their syscfg
wait still ends at once, because MobileGestalt's match for `AppleDiagnosticDataAccessReadOnly` finds the existing service (the matched
notification's first pass over the existing services sets it done; the refused property read only leaves the dictionary empty).
**The fix:** ARMPlatformStandIn carries that service, `AppleDiagnosticDataAccess` and its subclass `AppleDiagnosticDataAccessReadOnly`
(the Mac's class tree), one object matched on IOResources with an erased 24-byte `AppleDiagnosticDataSysCfg` and nothing else (no
hardware, no user client; `package/ARMPlatformStandIn/DiagnosticDataStandIn.cpp`). In 27.3's shared cache only libMobileGestalt names
these classes, no executable of the Mac read for this does, and the kernel collection has no user of them.

Left, with reasons: symptomsd-diag's Wi-Fi address wait. Its sandbox refuses every property MobileGestalt reads for it
(`mac-address-wifi0`, `local-mac-address`), so the IONetworkController match can never finish early; a Mac waits there too. And the Wi-Fi
vendor (5 s, three times, for an `AppleOLYHAL` after a `centauri` service with `ModuleVendor`, a string the Mac's Wi-Fi driver puts on
its `centauri` node): only Apple's BlueTool asks it, and since it prepares the controller itself (2026-12-27) that wait is part of every Bluetooth
start and stop. ARMPlatformStandIn therefore has an `AppleOLYHAL` with `vendor-id` "Qualcomm" and nothing else
(`package/ARMPlatformStandIn/WifiVendorStandIn.cpp`), not a `centauri` node, which the Mac's Centauri booter, updater and
personalization code act on.

**The boot's check:** `ioreg -p IODeviceTree -n chosen -r -d 1 | grep -E 'syscfg-v2-data|mac-address-wifi0'` shows both; in `log
show` of a launch window no `giving up waiting for match` and no `Unable to read diagnostic data from service`, but `syscfg is not
initialized!` (the erased region read; `No persisted cache on this platform.`, logged by every process's first MobileGestalt call,
is the known-positive); the time to the first window drops by about 5 s; over the whole boot, `giving up waiting for match` only in
symptomsd-diag (one, the Wi-Fi address) and Apple's BlueTool (three, the Wi-Fi vendor), no `Could not get wifi address` outside
symptomsd-diag; console `ARMPlatformStandIn: AppleDiagnosticDataAccessReadOnly registered`. `tooling/adt/check-syscfg.py ADT` checks
an ADT file's two values on the host.

## 10. The per-unit Mac identity file (2026-12-13)

Owner decision 2026-12-13: each tablet carries its own generated Mac identity, never another device's values. Until now every
unit reported the identity table's one shared 11-character `serial-number` (section 3 kept it because the Data seed was made
with it) and had no MLB: an incomplete device identity for Apple ID's SRP init.

**The file** is `~/.config/piano/<hw-serial>/mac-identity.toml`, one per unit. `<hw-serial>` is the unit's 8-hex ABL serial, the
`PIANO_SERIAL` of `~/.config/piano/env` (or `PIANO_HW_SERIAL`, when a build sets it). It lives outside the repository and is never
committed, never printed and never overwritten (mode 0600): a unit keeps the identity it signed in with. Keep a copy with the
unit's records; the build paths below create it once on the first build for a unit, and without a unit serial (host fixtures)
the image is built without it.

    tooling/identity/gen-unit-identity.py ~/.config/piano/<hw-serial>/mac-identity.toml

writes it once from the system's random source and prints only `wrote OUT`. Two options change it: `--align-rom-to-wifi`
takes the ROM from the unit's Wi-Fi address (`--wifi-address-file FILE`, default `private/wifi-address`), because
`/chosen piano-unit-rom` may equal `/chosen mac-address-wifi0` verbatim; `--upgrade-ecid-and-rom --i-understand-new-keychain`
updates an existing file's `rom` (Wi-Fi aligned) and `unique-chip-id` in place, keeping `serial-number`,
`mlb-serial-number` and `platform-uuid`, and warns that a new chip identity starts a fresh AppleKeyStore wrapping key on
the next clean login. `make-piano-adt.py --unit-identity FILE --align-rom-to-wifi` makes `/chosen piano-unit-rom` equal
`/chosen mac-address-wifi0` at build time.

**Automatic creation and enforcement (2026-12-28).** Every build path now creates the unit's file once and the release path
refuses an identity-free kit:

- `tooling/k27/build-native-image.sh` (`unit_identity_file`): a valid 8-hex `PIANO_HW_SERIAL` (else `PIANO_SERIAL`) with no file
  runs `gen-unit-identity.py` once (mode 0600; `--align-rom-to-wifi` when `private/wifi-address` exists, else a fresh locally
  administered unicast ROM) and reuses that file on every later build for the unit. Calls without a unit serial (host fixtures)
  pass no `--unit-identity` and build the ADT as before.
- `tooling/linux-build/build_linux.py`: a non-empty `--hw-serial` creates and persists a mode-0600 per-unit identity on the first
  build at `$PIANO_DEV_HOME/units/<hw-serial>/mac-identity.toml` (default `$HOME/.config/piano/units/<hw-serial>/mac-identity.toml`;
  `--unit-identity FILE` overrides the path) with fresh random values and a `unique-chip-id` other than the shared default. The
  `adt` stage passes it to `make-piano-adt.py` as `--unit-identity`, and the file's SHA-256 is part of the `adt` freshness stamp.
- The installer's `identity.generate()` excludes `int(unit_identity.DEFAULT_ECID, 16)` as well as zero when generating the tablet's
  chip identity. `device_tree.installed_identity()` migrates an installed ADT still on the old shared `unique-chip-id`
  (`47554e5941480001`) to a fresh unique chip ID (not the default, not zero) and aligns its `rom` to its `wifi-address`.
- `tooling/pipeline/kits.py` creates the pad's configured `identity` file once when it does not exist yet with
  `gen-unit-identity.py` (mode 0600): it passes `--align-rom-to-wifi` when a Wi-Fi address source is configured (`wifi_address_file`
  or `wifi_address` under `[pads.<pad>]` or `[kit]`, `PIANO_WIFI_ADDRESS_FILE`, or a `private/wifi-address` file present in the
  repository), else a fresh locally administered unicast ROM. `tooling/pipeline/kit-gate.py` runs `check-unit-identity.py` on the
  composed forward `kernel.macho.adt` and refuses the kit unless `udid_version_2`, `has_unique_ecid_not_default`, `has_serial_10`,
  `has_mlb_17`, `rom_unicast_ok` and `rom_matches_wifi0` all report `PASS`; a shared-identity kit is not sealed.

| Key | Value | In the ADT (`make-piano-adt.py --unit-identity`) |
|---|---|---|
| `serial-number` | 10 characters: digits and uppercase consonants, Apple's randomized-serial alphabet | root string `serial-number` |
| `mlb-serial-number` | 17 uppercase letters and digits | root string `mlb-serial-number`: the device-tree root property a static read of 27.3's libMobileGestalt names for `MLBSerialNumber` (inferred: not yet seen on a boot) |
| `platform-uuid` | a version 4 UUID | not placed (below) |
| `rom` | 6 bytes as 12 hex digits: a non-zero unicast address (first byte even; locally administered, bit 1 set, is allowed as a Wi-Fi MAC is) | `/chosen` string `piano-unit-rom`; ARMPlatformStandIn copies it into NVRAM as `4D1EDE05-38C7-4A6A-9CC6-4BCCA8B38C14:ROM` at every boot (section 11) |
| `unique-chip-id` | the ECID: 8 bytes as 16 hex digits, not zero; absent from a file made with `--installed` or before 2026-12-27 | `/chosen unique-chip-id` (below) |

The formats are in `tooling/identity/unit_identity.py`, shared by the generator, the ADT tool and the host test
`tooling/adt/test-adt-unit-identity.py`. A malformed value is refused without being echoed.

**The build:** `tooling/k27/build-native-image.sh` (through `tooling/k273/build-k273-image.sh`) creates the file once for a
unit with a valid 8-hex hardware serial, then hands it to `tooling/adt/make-piano-adt.py` when it exists for the unit being
built. A unit-less call has no `--unit-identity` argument and the ADT is byte for byte what it was. The per-unit
`--serial-number` (`PIANO_MACOS_SERIAL`) takes 10 or 11 characters too, and two serials are refused: a unit whose env
still carries `PIANO_MACOS_SERIAL` drops it when it adopts the file.

**`unique-chip-id` decides IOPlatformUUID** (verified in the k27 XNU source) **and, in its version 2 form, the UDID** (section 9).
`IOStartIOKit.cpp` creates the root nub and calls
`IOPlatformExpertDevice::configureDefaults()`, which publishes the serial string and calls `generatePlatformUUID()`
(`iokit/Kernel/IOPlatformExpert.cpp`): on arm64 it hashes a fixed namespace with `/chosen unique-chip-id` (8 bytes) and `chip-id`
(4 bytes) and forces the version and variant bits (the x86_64 branch takes `/efi/platform system-id`). No ADT property carries a
platform UUID, so the file's `platform-uuid` is checked and left aside. The only input is `unique-chip-id`:
the file's, else the build's default (`make-piano-adt.py --unique-chip-id`, `UNIQUE_CHIP_ID`). The value also keys the
AppleKeyStoreState wrapping (`package/AppleKeyStoreState`: another one makes every keychain item wrapped before it unreadable), the
NativeAES device keys, PianoBluetooth's fallback address and the ECID `pexpert/arm/pe_init.c` reports. So it is set once, before the
unit's first macOS boot: a new unit's file has its own. For a unit that runs macOS already and has no file, make it with
`gen-unit-identity.py --installed`, which leaves the line out. The two reference tablets were installed before this and still share
the default, so they still have one IOPlatformUUID and one UDID between them; giving one of them its own means a new keychain there.

**Check on a unit built with the file** (the values stay unprinted): `ioreg -p IODeviceTree -r -d 1 | grep -c mlb-serial-number`
and `ioreg -p IODeviceTree -n chosen -r -d 1 | grep -c piano-unit-rom` (expect 1 each; 0 today). Whether MobileGestalt and AuthKit
then answer `MLBSerialNumber`, and whether Apple ID's SRP init returns a protocol, are the live checks that follow. The NVRAM side
of the pair has its own checks (section 11). `tooling/identity/check-unit-identity.py INPUT [--kc KC] [--env ENV]
[--default-ecid HEX]` is the non-PII pre-release verifier: INPUT is an ADT or a unit TOML, and it prints only the verdict lines
`udid_version_2`, `has_unique_ecid_not_default`, `has_serial_10`, `has_mlb_17`, `rom_unicast_ok`, `rom_matches_wifi0` and
`fairplay_in_kc`, each `PASS`, `FAIL` or `ABSENT`, never a value.

## 11. MLB and ROM in NVRAM (2026-12-13)

Section 10 put the pair in the device tree. Apple's identity services read the board serial and the ROM from two NVRAM variables as
well, `4D1EDE05-38C7-4A6A-9CC6-4BCCA8B38C14:MLB` and `:ROM`, which a Mac's boot firmware fills; the upstream review of 2026-12-13
lists them first among the pieces of its Apple ID fix. Until today nothing consumed `/chosen piano-unit-rom`.

**Where NVRAM is on this platform** (read in the k27 XNU source, xnu-12377, `iokit/Kernel`; the line numbers are that source's):

- One object owns it. `IOPlatformExpertDevice::createNVRAM()` (`IOPlatformExpert.cpp:2247-2269`) makes the only `IODTNVRAM`, on the
  device tree's `/options`, before any matching starts; XNU's own kernel-side writers reach it by that path (`IOHibernateIO.cpp:945-954`).
  With ArmDTPlatform's `excludeList` fix (`patches/armdtplatform`, `PIANO_K27_ARMDT_OPTIONS=1`: the daily kernels and the Step
  3.6.25 ones) `IODeviceTree:/options` is that object; without it a plain nub shadows it
  ([the receiver](drivers/power-bh2-powerd-analysis.md#verified-platform-publication-site-armdtplatformexcludelist)).
- **RAM, unless Path B is provisioned.** `IODTNVRAM::initImageFormat()` (`IONVRAM.cpp:1562-1621`) imports
  `/chosen nvram-proxy-data` once: ours is one 8 KiB CHRP bank with a 2 KiB common partition and no system partition
  (`logs/adt/piano-k27-adt.txt`), and a release kernel drops the property afterwards (`:1613-1617`). Every variable of the boot then
  lives in the CHRP handler's dictionary. Only an `IONVRAMController` makes a write durable, and piano has one only on a Path B unit
  (`package/NativeUfs/NvramController.h:318-372`, [Path B](nvram-path-b.md)); every other boot is volatile: a restart loses every
  NVRAM change.
- **A record has no GUID.** CHRP stores `name=value`. The import keys each common record with Apple's own GUID
  (`IONVRAMCHRPHandler.cpp:560-564`) and the write-back emits the bare name (`:699`), so a variable under another GUID exists only
  after a run-time set (`IONVRAM.cpp:1949-2119`), in that dictionary, for that boot. Neither can the proxy carry these two in, nor can
  Path B keep them: its disk projection keeps reviewed names only (`package/include/PianoNvram.h:177-183`).
- **Who may set one.** The kernel and root (`IONVRAM.cpp:645`, `:684`): a kext through `IODTNVRAM::setProperty`, root userland
  through `IORegistryEntrySetCFProperty` on `IODeviceTree:/options` or `nvram(8)`. Both names are at XNU's default permission, full
  access (`:354`): any process may read them and root may replace or delete them, as on a Mac. The kernel records a data write's name
  and size in the system event log, never its bytes (`:2069`; a string's value would be recorded, `:2044`, and these two are data,
  `:282`).

So NVRAM can hold these two for a boot and cannot keep them. That is nothing to work around: the identity lives in the device tree
(section 10) and NVRAM follows it at every boot.

**The change.** `package/include/PianoUnitIdentity.h` holds the decision and `package/ARMPlatformStandIn/NvramIdentityStandIn.cpp`
one more stand-in of the platform kext: `PianoNvramIdentityStandIn`, matched on `IOResources`/`IOKit`, no hardware. At its start it
reads the root's `mlb-serial-number` and `/chosen piano-unit-rom` and, finding `IODTNVRAM`, sets the two variables as data (17 and 6
bytes) through `IODTNVRAM::setProperty`, before any daemon asks. The rules are `tooling/identity/unit_identity.py`'s, repeated
because the kernel cannot load it: 17 letters and digits; 12 hex digits, a non-zero unicast address (locally administered is allowed: a
Wi-Fi MAC used as ROM is, and `/chosen piano-unit-rom` may equal `/chosen mac-address-wifi0`).

- The identity is the pair. A missing or malformed value sets nothing: the other one is held back, and a malformed one is refused
  without being echoed.
- A value NVRAM already holds byte for byte is not written again; another value is replaced. Every write is read back; one that was
  not taken, or does not read back equal, is `refused`.
- Nothing but verdicts leaves the component. One console line: `ARMPlatformStandIn: PianoNvramIdentityV1 MLB set (17 bytes), ROM set
  (6 bytes)` on a boot that set them, `MLB already present (17 bytes), ROM already present (6 bytes)` for a second call in the same
  boot, and on every image built without the identity file `nothing set: the device tree carries neither mlb-serial-number nor
  piano-unit-rom`. The same words are on the service as `PianoNvramIdentityMLB` and `PianoNvramIdentityROM`, one of `set`, `present`,
  `absent`, `malformed`, `held-back`, `no-nvram`, `refused`.
- The host test is `package/include/tests/unit_identity_host.cpp` (in `package/include/tests/run.sh`; the stand-in's build wrapper
  runs it before it compiles the kext): absent, present, already present, replaced, malformed, half a pair, no NVRAM, refused, and
  that no line carries a value. 37 mutants of the header are killed, plain and under ASan/UBSan.

**Path B.** On a provisioned unit the controller answers every sync of a boot with `kIOReturnUnsupported` once the pair is in the
dictionary: a record outside the reviewed set that has a value makes the bank's fingerprint differ from the boot bank's
(`PianoNvram.h:241-265`, `NvramController.h:203`). The reviewed values in the same snapshot are still queued and committed
(`NvramController.h:200-202`, `:211-292`; [Path B](nvram-path-b.md): "Changes outside the reviewed set get Unsupported even when the
same call also queues reviewed values"), and the two identity values never reach the disk: checked on the host with the codec itself,
a bank that adds `MLB` and `ROM` to a reviewed `SystemAudioVolume` projects to one with the volume and neither of them. XNU takes the
image as current whatever the write answered (`IONVRAMCHRPHandler.cpp:733-744`), so the battery history, the volume and the brightness
keep persisting as before, and the qualification kit is not misled: it accepts a command error from its `nvram -s` and judges by the
controller's receipt (`tooling/persist/qualify_nvram_pathb.py:738-754`). Making that answer `Success` would mean putting the two
names on the reviewed set: a Path B policy decision, not taken here.

**What it does not do.** An NVRAM reset by root (`nvram -c`, which sets `ResetNVRam`) removes both until the next boot: XNU's reset
flushes the common partition (`IONVRAM.cpp:1814-1826`) and the stand-in runs once. On a kernel without the options routing it sets
nothing, because `IODeviceTree:/options` is not `IODTNVRAM` there (both words `no-nvram`); userland reaches NVRAM through that
path. Never boot a unit with its identity with `nvram-log=4`: XNU then prints every data write (`IONVRAM.cpp:202`, `:816-839`,
`:2070`).

**Check on a unit built with the file** (the values stay unprinted):

| Check | Command | Pass |
|---|---|---|
| the console | the `PianoNvramIdentityV1` line | `MLB set (17 bytes), ROM set (6 bytes)`; never `malformed`, `held back`, `refused` or `no NVRAM` |
| the verdicts | `ioreg -r -c PianoNvramIdentityStandIn -d 1 \| grep -E 'PianoNvramIdentity(MLB\|ROM)'` | both `set` on the first publish of the boot |
| the variables are there | `nvram -p \| grep -c -E '^4D1EDE05-38C7-4A6A-9CC6-4BCCA8B38C14:(MLB\|ROM)'` | 2 (0 on an image built without the file); the count only, since `nvram -p` prints values |

Whether akd and AuthKit read the two from there, and whether Apple ID's SRP init then returns a protocol, are the live checks that
follow.
