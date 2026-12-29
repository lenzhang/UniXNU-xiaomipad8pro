<div align="center">

# UniXNU-piano

**Native macOS 27.3 on Xiaomi Pad 8 Pro · Snapdragon 8 Elite (SM8750)**<br>
[Project repository](https://github.com/lenzhang/UniXNU-xiaomipad8pro) · [UniXNU](https://github.com/UniXNU/UniXNU) · [简体中文](README.md) · English

[![v1.2.0](https://img.shields.io/badge/UniXNU--piano-v1.2.0-0071e3)](docs/release-notes/v1.2.0.en.md)
![macOS 27.3](https://img.shields.io/badge/macOS-27.3-24292f)
![SM8750](https://img.shields.io/badge/Snapdragon-SM8750-b91c1c)
[![GPL-2.0-or-later / BSD-2-Clause-Patent](https://img.shields.io/badge/license-GPL--2.0--or--later%20%2F%20BSD--2--Clause--Patent-16734c)](NOTICE.md)

[Quick install](#quick-install) · [Updates](#updates) · [Hardware](#hardware-and-feature-support) · [Gallery](#screenshots) · [Build](#build-from-source) · [FAQ](#faq) · [Acknowledgements](#acknowledgements)

</div>

XNU runs directly on the tablet at EL1, with Gunyah at EL2. On December 25, both reference tablets
[cold-booted from internal storage](docs/results-20261225.md) with all eight CPU cores online.
Maps panning reached **42.5–43.9 fps** across six runs. Animated blur reached **119.6–119.8 fps** on one tablet.

<p align="center">
  <img src="docs/media/r5u6-02-about.jpg" width="49%" alt="About This Mac">
  <img src="docs/media/r5u6-07-stk-race.jpg" width="49%" alt="SuperTuxKart race">
</p>
<p align="center"><sub>SuperTuxKart (GPL-3.0, supertuxkart.net)</sub></p>

> [!IMPORTANT]
> **v1.2.0 · December 30, 2026 · Official release**<br>
> Targeting **macOS 27.3.1 (26C91)**. Introduces **per-OS all-in-one `.zip` bundles for Windows, macOS and Linux** (pre-packaging all GitHub prebuilt archives and UEFI modules and pushing them over USB so the tablet never needs GitHub access and only pulls macOS from Apple's official CDN), **1-click single-flow offline OTA from `v1.2.0` onwards** (pre-downloading verified packages into the hidden `ESP` partition inside running macOS, updating the resident installer in place, upgrading offline in one reboot, and deleting temporary archives immediately afterwards), and **smart `Shared` partition reclamation** (fresh installs no longer allocate an unwanted `Shared` partition; upgrades automatically delete and merge empty `<= 8 GB` `v1.0.0` `Shared` partitions back into OS storage while preserving custom `> 8 GB` or user-populated `Shared` volumes intact, with an explicit toggle on the confirmation screen). [v1.2.0 release notes](docs/release-notes/v1.2.0.en.md)

## Quick install

> [!WARNING]
> **Back up every OS and Shared off the tablet before unlocking.** Unlocking wipes the tablet. A clean install
> repartitions storage and **erases all user data, including Android data**, even when you keep HyperOS bootable.
> Earlier disk installs were tested only on the two reference configurations. This experimental build can leave the tablet unbootable.
> [What to back up](docs/FAQ.en.md#backups) · [Recovery](docs/INSTALL.en.md#recover)

1. **Download the OS-specific bundle.** Use an unlocked `piano` with a working stock slot A. From [GitHub Releases](https://github.com/lenzhang/UniXNU-xiaomipad8pro/releases), download the all-in-one bundle for your computer:
   - Windows: `UniXNU-piano-<version>-windows.zip` (`install.cmd`, `installer.img` and pre-packaged `cache/`)
   - macOS: `UniXNU-piano-<version>-macos.zip` (`install.sh`, `installer.img` and pre-packaged `cache/`)
   - Linux: `UniXNU-piano-<version>-linux.zip` (`install.sh`, udev rules, `installer.img` and pre-packaged `cache/`)
   Each `.zip` pre-packages every GitHub release archive and pinned UEFI module so the tablet only pulls Apple's OS payload directly from Apple's official CDN (or run `./install.sh --prefetch-apple` beforehand to cache Apple's payload onto a USB drive as well).
2. **Run preflight and start the installer in RAM.** Hold power and volume down to enter bootloader fastboot, connect the tablet over USB and run from the extracted folder:

   ```sh
   ./install.sh          # On Windows, run install.cmd
   ```

   The launcher verifies `installer.img`'s SHA-256, board model, unlock state and active slot A, boots Maintenance Linux in RAM, and automatically imports `./cache/` into tablet RAM over USB ("Cache imported · Safe to unplug").

3. **Continue on the touchscreen.** Choose **Clean install**, the layout and sizes, region, administrator account and Wi-Fi.
   Select **Android + macOS** for dual boot. An Ubuntu layout reserves space for a separate Linux installation.
   Review **Will be erased** and **Kept** before holding the confirmation button for two seconds.
4. **Keep power connected.** The tablet checks four prebuilt archives, fetches macOS components from Apple,
   reads firmware from its Android partitions and creates [its own identity](docs/identity.md). After write verification,
   restart into macOS. On a multi-OS layout use the volume keys and power to select a system before the countdown ends.
   Change the public default password immediately if you chose the default account.

## Updates

### Full system update on the tablet

### Installation and upgrade modes at a glance

Back up important files first. Updates preserve your macOS user accounts, apps and device identity, and **upgrades never create any new partition**:

| Scenario | Recommended method | Flow & experience | `Shared` partition handling |
| --- | --- | --- | --- |
| **Clean install / Reinstall macOS** | Download `UniXNU-piano-1.2.0-{windows,macos,linux}.zip` for your PC and run `install.cmd` / `./install.sh` | All GitHub archives & UEFI modules are pre-packaged in the `.zip` and imported over USB; the tablet only pulls macOS from Apple's CDN with zero proxy needed | Fresh installs **do not create** `Shared` by default (100% of storage goes to your OS layout) |
| **Upgrade `v1.0.0` / `v1.1.0` → `v1.2.0` (Route A: Tablet Wireless OTA)** | Click **`Piano Monitor → 安装与更新`** → join Wi-Fi → **Check for update** (zero-proxy mirror discovery built in) | Because `1.0/1.1` still runs the older resident updater, wireless OTA takes **2 enters**: Pass 1 updates ESP's installer to `1.2.0` (rebooting back to your old desktop after Pass 1 is expected); enter a 2nd time and tap **Update to 1.2.0** | Empty `<= 8 GB` `v1.0.0` `Shared` defaults to **non-destructive delete & merge into OS storage**; custom `> 8 GB` `Shared` or any `Shared` containing user files **defaults to Kept** (toggleable on Confirm) |
| **Upgrade `v1.0.0` / `v1.1.0` → `v1.2.0` (Route B: PC USB `.zip`)** | Boot tablet to Fastboot, run `v1.2.0` `.zip` launcher on PC, then tap **Update to 1.2.0** on tablet | PC pushes all GitHub dependencies over USB in seconds; **completes in 1 single pass** | Same smart default as above, with an explicit Keep / Merge toggle on the Confirm screen |
| **Future Wireless OTA from `v1.2.0` onwards** | Click **`Piano Monitor → 安装与更新`** (or `sudo piano-update stage-system --restart`) | **True 1-click single flow**: macOS pre-downloads verified packages into hidden `ESP` and updates ESP's installer in place, reboots once to upgrade 100% offline without Wi-Fi prompt, and deletes temporary packages automatically | No unwanted Desktop drive icons; any intentionally kept `Shared` volume stays untouched |

| Operation | Effect on your files |
| --- | --- |
| Update | Designed to keep user data and identity while replacing the kernel, boot files and managed programs (temporary packages are deleted automatically after completion). |
| Reinstall macOS | Erases macOS accounts and files. Other systems and existing partitions stay in place. |
| Restore Android | Removes macOS, restores the stock layout and erases user data. |

The [maintenance installer](docs/maintenance-release.md) keeps **no previous macOS for rollback**.
For an older Mac-served development kit, follow [its own update procedure](docs/tablet-update.md).

### Hot-switch DirectMetal

This repo uses a verified prebuilt GPU pack from [DirectMetal](https://github.com/lenzhang/DirectMetal), pinned in [feeds.toml](feeds.toml). OS-level Hexagon NPU and FastRPC drivers build natively from this repo and ship in base userland, exposing `/usr/local/lib/libcdsprpc.so`, `/usr/local/include/piano-fastrpc/` and `/usr/local/lib/piano-dsp` for [DirectInfer](https://github.com/lenzhang/DirectInfer) and unmodified `llama.cpp`.
Put `directmetal-<version>-arm64e.tar.gz` and `directmetal.manifest.json` together in `./packs`.
On macOS, a pack-aware `piano-update` uses the built-in tar. **Manifests are unsigned.** Set `METAL_SHA256` to
`manifest_sha256` in the trusted feed. Add `--dry-run` to verify only.

```sh
sudo piano-update install --pack directmetal --from ./packs --manifest-sha256 "$METAL_SHA256"
```

The updater checks file hashes and the running driver ABI. A compatible pack replaces only its userland files,
leaving the kernel, trust cache and ESP untouched. Reopen apps or restart affected services to load the change
without rebooting. System processes still need trusted code. Reapply compatible packs after a full update if needed.
[DirectMetal pack and DirectInfer OS contract](docs/directmetal-directinfer.md)

## Hardware and feature support

✅ Verified on a tablet in the stated test · 🟡 Partial, host-tested or awaiting hardware checks · ❌ Failed or unsupported

Results below come from different builds. The [December 6 baseline](docs/release-notes/v0.2.0-dp2.en.md),
[December 20 app tests](docs/results-20261220.md), [December 25 measurements](docs/results-20261225.md), [December 27–28 tests](docs/release-notes/draft-20261228.en.md),
[v1.0.0 release notes](docs/release-notes/v1.0.0.en.md) and [v1.1.0 release notes](docs/release-notes/v1.1.0.en.md) document the scope of each run.

### System and storage

| State | Feature | Evidence and limits |
| :---: | --- | --- |
| ✅ | CPU and RAM | Eight cores online on the 16 GB and 24 GB reference units. |
| ✅ | [UFS 4.0](docs/drivers/ufs.md) and APFS | Both tablets cold-booted macOS from internal storage. |
| ✅ | Boot memory and picker | The loader reclaims **+344 MiB** after PIL idle checks (16.23 GB usable on 16 GB units, 24.7 GB on 24 GB units). The 3-second 5-logo [multi-OS menu](tooling/installer/menu_config.py) supports up to 4 OSes. |
| ✅ | 64-bit user pages | 16 KiB pages for 64-bit userland processes, 4 KiB for the kernel. Verified on installed `macOS 27.3.1` with Safari, Chrome, VS Code, Discord, Bun and WPS Office. |
| ✅ | [PianoGunyah and piano-vm](docs/drivers/gunyah.md) | Native arm64 Linux VMs (1 GiB default RAM with virtio console, disk and networking); verified 5/5 guest boots on hardware. |

### Graphics, display and input

| State | Feature | Evidence and limits |
| :---: | --- | --- |
| ✅ | [Internal display](docs/drivers/display.md) | 3200×2136 at up to 120 Hz. Chrome TestUFO reached 120 fps. Manual brightness and auto-rotation work. |
| ✅ | UBWC5 desktop | One tablet scanned out 305 compressed frames with zero decode errors. Eligible surfaces use lossless compression by default. |
| ✅ | Colour, scaling and idle refresh | True Tone, Night Shift and five exact-eighth HiDPI scales (5/8–9/8) verified on hardware; touch, magnetic keyboard, trackpad and power button wake idle/off displays immediately. |
| ✅ | Adreno 830 | Metal desktop, browser GPU acceleration and windowed OpenGL. With three apps drawing, switching among four rings between jobs produced 42/42 correct offscreen images and zero SMMU faults. |
| 🟡 | [DirectMetal](docs/directmetal-directinfer.md) | Stable daily desktop and mainstream app GPU acceleration with `2 MiB / 64 KiB` SMMU mappings; full Metal 3/4 feature coverage and app-specific 3D optimisations are scheduled for `v1.2.0`. |
| ✅ | [Touch](docs/drivers/touch.md) and [iPad-style OSK](docs/on-screen-keyboard.md) | Fully working. BOE and CSOT panels are Y-axis calibrated by default; 120 Hz touch (8.33 ms interval) and the frosted Apple-style `TouchBoard` work across `loginwindow`, Lock Screen and desktop, including focus tracking, landscape split-thumb mode and multi-display touch binding. |
| ✅ | [Pogo keyboard and trackpad](docs/drivers/keyboard.md) | Typing, brightness keys, 6 ms paced trackpad input, display wake and closed-cover touch sleep verified. |
| 🟡 | [Xiaomi Focus Pen](docs/drivers/stylus.md) | Hover, pressure, tilt, two side buttons and BOE/CSOT Y-axis inversion implemented; awaiting hardware pen retest. |

### Media, connectivity and power

| State | Feature | Evidence and limits |
| :---: | --- | --- |
| ✅ | [4K60 hardware decode](docs/drivers/video.md) | H.264 and HEVC Main10 (including zero-copy Level 6.1) reached 59.99 fps with zero late frames; `v1.1.0` supports both HyperOS `os3.0.303` and `os4.0.5` firmware. |
| ✅ | AV1 and VP9 decode | Native hardware decode for AV1 (8-bit and Main 10-bit 4:2:0 P010) and VP9 enabled and verified across browser playback and codec test streams. |
| ✅ | Hardware encode | VideoToolbox H.264 and HEVC (including Main10) native hardware encoding enabled and verified across 480p and 1080p self-test and playback runs. |
| ✅ | [Four speakers and built-in mic](docs/drivers/audio.md) | 400 kHz hardware I²C quad-speaker amplifiers, volume keys, built-in mic recording and 10/10 cold-boot external acoustic capture tests passed. |
| ✅ | [Cameras](docs/drivers/camera.md) | Camera system extension pre-staged and activated out of the box; Photo Booth preview works immediately, FaceTime and Magnifier detect both cameras, and `v1.1.0` tunes front AE/AWB under overhead lighting. |
| ✅ | [Wi-Fi](docs/drivers/wifi.md) | Connection, rejoin and associated background-scan suppression verified (WCN7860 hardware). |
| ✅ | [AirDrop](docs/drivers/wifi-awdl.md) | BLE discovery and native `awdl0` AWDL transport active by default; `v1.1.0` keeps idle listening on 2.4 GHz so 5 GHz Wi-Fi stays uninterrupted. |
| ✅ | [Bluetooth](docs/drivers/bluetooth.md) | Keyboard, mouse and peripheral pairing verified; `v1.1.0` adds UART RX interrupt sleep while awaiting controller replies. |
| ✅ | [USB-C host](docs/drivers/usb-host.md) and [DisplayPort](docs/drivers/displayport.md) | USB-C docks, USB peripherals/storage, DisplayPort Alt Mode (with DSC 1.2a negotiation) and extended-desktop built-in touch alignment verified on hardware. |
| 🟡 | [System sleep and wake](docs/power.md) | Display-off wake, clamshell touch sleep and Wi-Fi/Bluetooth coordination work reliably; deeper PSCI CPU power collapse towards Android standby draw remains in progress. |
| ✅ | Battery and 5 V charging | Accurate battery telemetry, signed `±W` power readout and clean 5 V fast-charge teardown before restart/shutdown verified on installed macOS and Maintenance Linux. |
| ✅ | [USB-PD](docs/drivers/charging.md) and [sensors](package/PianoSensors/README.md) | Direct-charger and dock 9 V PD fast charging, 80% ChargeLimit 9 V VSYS bypass and 6 Mac HID temperature/current/voltage sensors verified on hardware. |
| ❌ | Fingerprint and FairPlay | Fingerprint unlock and FairPlay DRM-protected media playback are unsupported. |

### Local inference

| State | Feature | Evidence and limits |
| :---: | --- | --- |
| ✅ | [Hexagon V79 NPU · FastRPC](docs/drivers/ane.md#8-tests) | Built-in NPU bridge and `libcdsprpc` runtime; `PianoFastrpc` mounts on-device `ext4`/`EROFS` DSP partitions read-only out of the box, powering Apple Live Text, Subject Lift and saliency detection on the DSP (4/4 self-tests in 0.12 s; unsupported Core ML ops fall back to CPU) and exposing the public FastRPC contract for [DirectInfer](https://github.com/lenzhang/DirectInfer) and `llama.cpp`. |
| 🟡 | MLX LLM · Adreno GPU | Host analysis of one 4-bit prefill kernel (`df4bef3b8`) measured 160 → 0 lane exchanges per block and 1,397 → 763 static cycles. **75 tokens/s** for Qwen3 0.6B 4-bit is a decode target. Tablet prefill and generation rates remain unverified. |

**App limits.** Blender’s viewport was black and Maps drifted on fast zoom in the December 20 tests.
Heavy clouds in Weather ran at 22–27 fps on December 25. Heat under sustained load remains a concern.
[Earlier issues](docs/known-issues.md) · [Test history](docs/STATUS.md)

## Screenshots

Taken on unit 2 with `w49-r5u6`, 2026-12-06, unless noted. The GIFs are captured at about 10-12 fps, slower than the panel. Sources and privacy edits: [docs/media/SOURCES.md](docs/media/SOURCES.md).

<table>
  <tr>
    <td align="center" width="50%"><img src="docs/media/r5u6-01-desktop.jpg" alt="Desktop"><br>Desktop, Dock and widgets</td>
    <td align="center" width="50%"><img src="docs/media/r5u6-03-vscode.jpg" alt="VS Code"><br>VS Code (Electron, GPU process on)</td>
  </tr>
  <tr>
    <td align="center" width="50%"><img src="docs/media/r5u6-04-ghostty.jpg" alt="Ghostty"><br>Ghostty terminal</td>
    <td align="center" width="50%"><img src="docs/media/r5u6-05-chrome-webgl.jpg" alt="Chrome WebGL2"><br>Chrome WebGL2 test page, ~60 fps</td>
  </tr>
  <tr>
    <td align="center" width="50%"><img src="docs/media/r5u6-06-safari.jpg" alt="Safari"><br>Safari on Wikipedia</td>
    <td align="center" width="50%"><img src="docs/media/r5u6-08-video-4k.jpg" alt="4K video"><br>QuickTime decoding 4K60 video in hardware<br><sub>Big Buck Bunny © 2008 Blender Foundation, CC BY 3.0, blender.org</sub></td>
  </tr>
  <tr>
    <td align="center" width="50%"><img src="docs/media/r5u6-09a-osk-lockscreen.jpg" alt="On-screen keyboard at the lock screen"><br>On-screen keyboard at the lock screen, no keyboard cover (unit 1)</td>
    <td align="center" width="50%"><img src="docs/media/r5u6-09b-osk-textedit.jpg" alt="On-screen keyboard in TextEdit"><br>On-screen keyboard in TextEdit (unit 1)</td>
  </tr>
  <tr>
    <td align="center" width="50%"><img src="docs/media/r5u6-10-settings.jpg" alt="System Settings"><br>System Settings › General</td>
    <td align="center" width="50%"><img src="docs/media/r5u6-t1-testufo-chrome.jpg" alt="TestUFO"><br>TestUFO in Chrome: 120 fps at 120 Hz (Safari caps pages at 60 fps by default)</td>
  </tr>
</table>

**GIFs**

<table>
  <tr>
    <td align="center" width="50%"><img src="docs/media/r5u6-g2-mission-control.gif" alt="Mission Control"><br>Mission Control</td>
    <td align="center" width="50%"><img src="docs/media/r5u6-g3-safari-scroll.gif" alt="Safari scroll"><br>Scrolling in Safari</td>
  </tr>
  <tr>
    <td align="center" width="50%"><img src="docs/media/r5u6-g4-stk-race.gif" alt="SuperTuxKart"><br>SuperTuxKart race<br><sub>SuperTuxKart (GPL-3.0, supertuxkart.net)</sub></td>
    <td align="center" width="50%"><img src="docs/media/r5u6-g5-video-4k.gif" alt="4K video"><br>4K60 video playback<br><sub>Big Buck Bunny © 2008 Blender Foundation, CC BY 3.0, blender.org</sub></td>
  </tr>
</table>

## Build from source

The boot path is ABL → BootShim → UEFI → UniXNU picker → DarwinBoot → XNU with native drivers.
Start with the [architecture](docs/architecture.md), [repository map](docs/PROJECT-MAP.md) and [driver index](docs/drivers/README.md).

1. For the [Mac build](docs/BUILD.en.md#host), prepare Apple silicon, full Xcode, Python 3.11+, about 90 GiB of build space
   and separate backup storage. Check out the release’s recorded commit and set `UNIXNU_RESEARCH` to your dependency directory.
   From the repository root, check the host and preview the pinned dependencies before fetching them.

   ```sh
   bash tooling/repro/check-host.sh
   python3 scripts/fetch-pins.py --dry-run
   python3 scripts/fetch-pins.py
   ```

2. Follow the [kernel and driver recipe](docs/building.md) with your own KDK, headers, `ld-classic` and IPSW inputs.
   The Mac preview also needs private trust, seed and device inputs. Review the stages with
   `bash tooling/repro/fetch-and-build.sh --dry-run`. [Linux builds](docs/linux-build.md) can compile the kernel and drivers.
   Booting the corrected Linux-built collection on a tablet still needs verification.
3. To build `installer.img`, pair the kernel and kexts from one build with the UEFI recipe, signed userland and Metal bundle.
   Follow the [maintenance packaging and checks](docs/maintenance-release.md) or [CI workflow](.github/workflows/build.yml).
   The installer stage needs Docker, networking and about 14 GB of memory. [Build the optional packs separately](docs/directmetal-directinfer.md).

## FAQ

<details>
<summary>Which tablets have been tested?</summary>

The two SM8750 reference units are 16 GB / 512 GB (BOE panel) and 24 GB / 1 TB (CSOT panel). `v1.1.0` supports HyperOS `OS3.0.303.0` and `OS4.0.5`, Slot-A/B OTA firmware extraction, 256 GB / 512 GB / 1 TB 64-entry factory GPT layouts, and 5-tier automatic `boot_a` recovery. The SM8950 model is unsupported.

</details>

<details>
<summary>Why is installer.img smaller than macOS?</summary>

It boots Maintenance Linux. The tablet assembles the OS using Apple downloads, project archives and firmware
from the device. Keep the assembled images, calibration and identity private. DirectInfer also excludes model
weights and the device’s DSP runtime.

</details>

<details>
<summary>How do I return to HyperOS or recover a failed install?</summary>

Choose HyperOS in the picker if the layout includes Android. **Restore Android** erases user data.
If a write was interrupted, keep the original backups and follow [recovery](docs/INSTALL.en.md#recover) before
changing slots or partitions. [More installation questions](docs/FAQ.en.md)

</details>

## Acknowledgements

Special thanks to **UniXNU** for the boot framework, **yzddmr6** / **onepluspad-2pro-macos** for shared driver and
installer work, **sqlsec** / **Snapdragon-Hackintosh** for work on Snapdragon macOS, **xiaomipad-8pro-mainline** for
the tablet’s Linux groundwork, and **Mesa Freedreno / Turnip** for Adreno graphics.

Thank you to Mu-Silicium, piano-uefi, DarwinBoot, macOS-DroidVM, metal2vulkan, AdrenoMetal, SorasakiHinaHusband
for the original pin-fetching script, and **all upstream and community contributors**, including testers and documentation authors.

[Contribute](CONTRIBUTING.md) · [Report security issues](SECURITY.md) · [Changelog](CHANGELOG.en.md)<br>
Remove device identifiers, network details, calibration and keys from reports before posting.

## Disclaimer and licences

Experimental software, provided without warranty. Use at your own risk. This independent project has no affiliation
with or endorsement from Apple, Qualcomm or Xiaomi. Their trademarks belong to their respective owners.
Use of macOS is subject to Apple’s software licence. Do not redistribute assembled images containing Apple software,
vendor firmware or device-specific data.

Copyright © 2026 Leo Zhang. The default licence is [GPL-2.0-or-later](LICENSE). Patches for the BSD-licensed
UniXNU/EDK2 trees retain [BSD-2-Clause-Patent](LICENSES/BSD-2-Clause-Patent.txt). File-level SPDX headers,
package licences and upstream notices take precedence. [Third-party notices and exceptions](NOTICE.md)

## 关注与支持 / Follow & Support

欢迎在小红书关注作者：**爸爸的魔法工坊**（小红书号：947800577），分享项目进展和折腾日常。

Follow the author on Xiaohongshu (RED): 爸爸的魔法工坊 (ID 947800577) for project updates.

如果这个项目对你有帮助，欢迎扫码请作者喝杯咖啡，完全自愿，感谢支持！

If this project helps you, you can support the author with a small tip via WeChat Pay or Alipay. Entirely optional — thank you!

<table align="center">
  <tr>
    <td align="center"><img src="docs/media/follow-xiaohongshu.png" width="200" alt="Xiaohongshu"><br>小红书 Xiaohongshu</td>
    <td align="center"><img src="docs/media/support-wechat.png" width="200" alt="WeChat Pay"><br>微信支付 WeChat Pay</td>
    <td align="center"><img src="docs/media/support-alipay.png" width="200" alt="Alipay"><br>支付宝 Alipay</td>
  </tr>
</table>

感谢赞助：Accelerator、内陆卡卡

Thanks to our sponsors: Accelerator, 内陆卡卡
