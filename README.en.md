<div align="center">

# UniXNU-piano

**Native macOS 27.3.1 on Xiaomi Pad 8 Pro · Snapdragon 8 Elite (SM8750)**<br>
[Project repository](https://github.com/lenzhang/UniXNU-xiaomipad8pro) · [Latest release](https://github.com/lenzhang/UniXNU-xiaomipad8pro/releases/tag/v1.3.12) · [UniXNU](https://github.com/UniXNU/UniXNU) · [简体中文](README.md) · English

[![v1.3.12](https://img.shields.io/badge/UniXNU--piano-v1.3.12-0071e3)](docs/release-notes/v1.3.12.en.md)
![macOS 27.3.1](https://img.shields.io/badge/macOS-27.3.1%20(26C91)-24292f)
![SM8750](https://img.shields.io/badge/Snapdragon-SM8750-b91c1c)
[![GPL-2.0-or-later / BSD-2-Clause-Patent](https://img.shields.io/badge/license-GPL--2.0--or--later%20%2F%20BSD--2--Clause--Patent-16734c)](NOTICE.md)

[Install & upgrade](#install-and-upgrade) · [Hardware](#hardware-and-feature-support) · [Gallery](#screenshots) · [Build](#build-from-source) · [FAQ](#faq) · [Acknowledgements](#acknowledgements)

</div>

XNU runs natively at EL1 on the Xiaomi Pad 8 Pro (`piano`, Snapdragon 8 Elite / SM8750), with Gunyah at EL2 and all eight Oryon CPU cores online. Paired with the native [DirectMetal](https://github.com/lenzhang/DirectMetal) Adreno 830 Metal 3/4 graphics driver and built-in Hexagon V79 NPU / FastRPC runtime, the system cold-boots from internal UFS 4.0 storage with 3200×2136 120 Hz touch, quad speakers, front and rear cameras, Wi-Fi 7 / AirDrop / Bluetooth, and USB-C DisplayPort Alt Mode external video.

<p align="center">
  <img src="docs/media/r5u6-02-about.jpg" width="49%" alt="About This Mac">
  <img src="docs/media/r5u6-07-stk-race.jpg" width="49%" alt="SuperTuxKart race">
</p>
<p align="center"><sub>SuperTuxKart (GPL-3.0, supertuxkart.net)</sub></p>

> [!CAUTION]
> **Disclaimer & Risk Warning: Flashing carries real risk — non-professionals should proceed with extreme caution!**
> This is an experimental, exploratory open-source project provided strictly **"AS IS" without warranty of any kind**, intended for developers and experienced enthusiasts comfortable with Fastboot unbricking, GPT partition tables, and command-line troubleshooting. Unlocking the bootloader, repartitioning storage, and modifying boot images carry risks of **complete data loss, unbootable systems, unexpected hardware behavior, or voided warranty** — **do not attempt this on a primary device unless you know how to recover via Fastboot**. Back up all data off the tablet and keep an official stock Fastboot ROM ready beforehand (never use `flash_all_lock`). You assume full responsibility for any data loss or device damage.

---

> [!IMPORTANT]
> **v1.3.12 (2027-01-03 · macOS 27.3.1 / 26C91). Every user should update:**
> - **Touch and on-screen keyboard**: touch no longer stops answering all of a sudden or lands beside your finger; the keyboard can come up only when you tap its icon in the menu bar.
> - **Bluetooth and the night**: Bluetooth connections last while the tablet sleeps; on battery, another program can no longer keep it awake all night (how much that saves is not measured yet).
> - **Charging and display**: the original Xiaomi charger no longer stays at about 14 W; the screen no longer stays black until a restart when a change of the refresh rate fails; on a 4K monitor the pointer is visible everywhere. After the update the screen's colours look **a little calmer**; that is as it should be.
> - **Apps**: remote desktops get the hardware video encoder, games made with Unreal Engine no longer quit as soon as they open, and very loud music no longer crackles at full volume.
> - Updating from `v1.3.10` or older, you may see "Pre-Download Did Not Complete … python3 is not available": choose "Restart into Wizard Anyway", tap "Check for update", join the Wi-Fi and follow the steps. It happens only once.
> - The black screen is verified on a tablet; everything else is checked mainly on a computer. Please tell us how it goes. See the [v1.3.12](docs/release-notes/v1.3.12.en.md) release notes; earlier versions: [v1.3.11](docs/release-notes/v1.3.11.en.md), [v1.3.10](docs/release-notes/v1.3.10.en.md), [v1.3.9](docs/release-notes/v1.3.9.en.md), [v1.3.8](docs/release-notes/v1.3.8.en.md), [v1.3.7](docs/release-notes/v1.3.7.en.md), [v1.3.6](docs/release-notes/v1.3.6.en.md), [v1.3.5](docs/release-notes/v1.3.5.en.md), [v1.3.4](docs/release-notes/v1.3.4.en.md), [v1.3.3](docs/release-notes/v1.3.3.en.md), [v1.3.2](docs/release-notes/v1.3.2.en.md), [v1.3.1](docs/release-notes/v1.3.1.en.md), [v1.3.0](docs/release-notes/v1.3.0.en.md).

## Install and upgrade

> [!WARNING]
> **Back up all important files off the tablet before unlocking or partitioning.** Unlocking the bootloader wipes the tablet, and **Clean install** repartitions storage and **erases all user data, including Android**, even when keeping HyperOS dual-boot. The maintenance installer keeps **no previous macOS for rollback**. [What to back up](docs/FAQ.en.md#backups) · [Recovery](docs/INSTALL.en.md#recover)

### 1. Download the all-in-one bundle for your computer

Use an unlocked Xiaomi Pad 8 Pro (`piano`, SM8750) with a working stock HyperOS slot A. Download the `v1.3.12` bundle for your host OS:

| Host OS | Direct Download (includes pre-packaged `cache/`) | Size |
| --- | --- | --- |
| **Windows (x64 / ARM64)** | [**UniXNU-piano-1.3.12-windows.zip**](https://github.com/lenzhang/UniXNU-xiaomipad8pro/releases/download/v1.3.12/UniXNU-piano-1.3.12-windows.zip) | 212.1 MiB |
| **macOS (Apple Silicon / Intel)** | [**UniXNU-piano-1.3.12-macos.zip**](https://github.com/lenzhang/UniXNU-xiaomipad8pro/releases/download/v1.3.12/UniXNU-piano-1.3.12-macos.zip) | 212.1 MiB |
| **Linux (x86_64 / arm64)** | [**UniXNU-piano-1.3.12-linux.zip**](https://github.com/lenzhang/UniXNU-xiaomipad8pro/releases/download/v1.3.12/UniXNU-piano-1.3.12-linux.zip) | 212.1 MiB |

Release bundles contain zero Apple payloads, vendor firmware blobs or unit-specific calibration data (the small UEFI boot modules, about 8 MB, are fetched by the install script on the computer before the tablet starts, through mirrors when GitHub cannot be reached, the script also fetches the 31 MiB of Apple's kernel files an update needs, from Apple's own server, so that an update with a computer needs no network on the tablet; for a clean install or a reinstall the tablet pulls macOS directly from Apple's official CDN; you can also run `./install.sh --prefetch-apple` beforehand to cache Apple's OS payload onto a USB drive for a 100% offline install).

### 2. Clean install in 4 steps

1. **Enter Fastboot**: Hold **Power + Volume Down** while powering on or restarting to enter bootloader `fastboot`, then connect the tablet to your computer over USB.
2. **Run the host launcher**: Extract the `.zip` and run from the extracted folder:

   ```sh
   ./install.sh          # On Windows, double-click or run install.cmd
   ```

   The launcher verifies `installer.img`'s SHA-256, board model, unlock state and active slot A, boots Maintenance Linux in RAM, and imports `./cache/` into tablet RAM over USB ("Cache imported · Safe to unplug").
3. **Configure on the touchscreen**: Select **Clean install**, pick your OS layout (**Android + macOS** for dual-boot; Ubuntu layouts reserve space for a separate Linux install), storage split, region, administrator account and Wi-Fi, verify **Will be erased** and **Kept**, then **hold the confirm button for 2 seconds** (fresh installs allocate 100% of storage to your OS layout without creating an extra `Shared` partition).
4. **Assemble and boot**: Keep power connected while the tablet verifies the prebuilt archives, downloads macOS from Apple, extracts device firmware from its stock Android partitions, generates [its own identity](docs/identity.md), verifies written blocks and reboots into macOS (during the 3-second start menu, choose another system with the volume keys, the arrow keys of the keyboard cover or a tap). On the first desktop, the second page of the welcome guide asks you to draw an unlock pattern (or choose a PIN, or **Later**): from then on the lock screen and every restart show it first, and the tablet no longer logs in by itself. If you kept the default account, change its public password, then set the pattern again in `Piano Monitor` › **Touch Lock**.

### 3. Upgrade, reinstall and recovery at a glance

All **Update** flows preserve your macOS user accounts, apps and device identity, and **upgrades never create new partitions**:

| Scenario | How to run | Flow & effect on data |
| --- | --- | --- |
| **Daily 1-click wireless OTA (`v1.2.1+`, e.g. `v1.2.1 → v1.3.12`, recommended)** | Click **`Piano Monitor → All Settings → Updates → Install & Update`** in the menu bar (or `sudo piano-update stage-system --restart`) | **Single-flow offline continuation**: no Fastboot or PC needed—built-in `piano-esp-fat` self-checks the hidden `ESP` partition, pre-downloads and SHA-256-verifies packages, updates ESP's installer in place, reboots once to upgrade offline, and syncs the status-bar release automatically. 100% of user data is preserved (if a `v1.2.0 → v1.2.1` wireless upgrade still shows `1.2.0` in the status bar, run the 1-line sync command in the [v1.2.1 notes](https://github.com/lenzhang/UniXNU-xiaomipad8pro/releases/tag/v1.2.1) once first).<br>"python3 is not available" while updating from `v1.3.8` to `v1.3.10`: choose **Restart into Wizard Anyway**, then **Check for update**, join the Wi-Fi and follow the steps. |
| **Lossless USB upgrade `v1.0.0` / `v1.2.0` → `v1.3.12`** | Boot tablet to **Fastboot (Power + Volume Down)**, run the `v1.3.12` `.zip` launcher on your PC, and tap **Update to 1.3.12** on the tablet | Your PC imports all dependencies over USB so the upgrade finishes in **1 single pass** and permanently enables computer-free wireless OTA. Empty `<= 8 GB` `v1.0.0` `Shared` partitions merge back into OS storage by default; custom `> 8 GB` or user-populated `Shared` volumes stay untouched (toggleable on Confirm). |
| **Reinstall macOS** | Boot the [maintenance installer](docs/maintenance-release.md) and choose **Reinstall macOS** | Erases macOS accounts and files for a fresh macOS volume while leaving Android, Ubuntu and existing partitions intact. |
| **Boot or restore stock Android** | Pick **HyperOS** in the 3-second boot menu, or choose **Restore Android** in the maintenance installer | Booting HyperOS from the menu touches no data; **Restore Android** removes macOS, restores the stock single-OS partition table and **erases all user data**. |

### 4. Change DirectMetal on its own

The base system ships a verified prebuilt GPU pack from [DirectMetal](https://github.com/lenzhang/DirectMetal) pinned in [feeds.toml](feeds.toml), while OS-level Hexagon NPU and FastRPC drivers build natively from this repository (exposing `/usr/local/lib/libcdsprpc.so`, `/usr/local/include/piano-fastrpc/` and `/usr/local/lib/piano-dsp` for [DirectInfer](https://github.com/lenzhang/DirectInfer) and unmodified `llama.cpp`). A newer `DirectMetal` comes with a full system update. At its start the tablet trusts only its system's driver, and this command puts it back: place `directmetal-<version>-arm64e.tar.gz` and `directmetal.manifest.json` in `./packs`, take `METAL_SHA256` from `feeds.toml` or `SHA256SUMS`, and run (append `--dry-run` to verify only):

```sh
sudo piano-update install --pack directmetal --from ./packs --manifest-sha256 "$METAL_SHA256"
```

Any other pack is refused, with nothing changed. Restart afterwards. `v1.3.1` and older lack this check: do not run it there. Desktop gone: see [DirectMetal pack and DirectInfer OS contract](docs/directmetal-directinfer.md).

## Hardware and feature support

✅ Verified on hardware · 🟡 Partial or optimization in progress · ❌ Unsupported

See the [v1.3.12 release notes](docs/release-notes/v1.3.12.en.md), [changelog](CHANGELOG.en.md) and [support status](docs/STATUS.md) for per-build scope and measurements.

### System and storage

| State | Feature | Evidence and notes |
| :---: | --- | --- |
| ✅ | CPU and RAM | All eight Oryon cores online on 16 GB and 24 GB reference units. |
| ✅ | [UFS 4.0](docs/drivers/ufs.md) and APFS | Cold-boots macOS from internal UFS storage; virtual-GPT hidden `ESP` block device backs Desktop-invisible update staging. |
| ✅ | Boot memory and multi-OS picker | Reclaims **+344 MiB** after PIL idle checks (16.23 GB usable on 16 GB units, 24.7 GB on 24 GB units); 3-second 5-logo [multi-OS menu](tooling/installer/menu_config.py) supports up to 4 OSes. |
| ✅ | 64-bit 16 KiB user pages | 16 KiB pages for 64-bit userland processes (4 KiB kernel); verified on `macOS 27.3.1` with Safari, Chrome, VS Code, Discord, Bun and WPS Office. |
| ✅ | [PianoGunyah and piano-vm](docs/drivers/gunyah.md) | Native arm64 Linux VMs (1 GiB default RAM with virtio console, disk and networking); verified 5/5 guest boots on hardware. |

### Graphics, display and input

| State | Feature | Evidence and notes |
| :---: | --- | --- |
| ✅ | [Internal display](docs/drivers/display.md) and UBWC5 | 3200×2136 up to 120 Hz (120 fps in Chrome TestUFO) with manual brightness, auto-rotation and zero-error UBWC5 lossless compressed scanout. |
| ✅ | Colour, scaling and instant wake | True Tone, Night Shift and five exact-eighth HiDPI scales (5/8–9/8) verified; touch, magnetic keyboard, trackpad and power button wake idle/off displays immediately, with static high-res wallpaper by default. |
| ✅ | Adreno 830 and [DirectMetal v1.3.6](docs/directmetal-directinfer.md) | Native 4-ring PM4 submission, out-of-process multi-core shader compilation, `256×8` surface fence table and SMMU mappings (`smmu_faults=0`); supports Metal 3 / Metal 4 core paths (Argument Buffers Tier 2, Read-Write Textures Tier 2 with VS/FS/CS 32-bit storage-image atomics, ICB, Mesh/Object shaders, 64 KiB Sparse Textures & Placement Sparse, `CompactResidentTable` + `EARLY_Z`/LRZ) and compute raytracing, with full Photos, Preview, Photo Booth, WPS and CapCut compatibility. |
| ✅ | [Touch](docs/drivers/touch.md), virtual trackpad and [iPad-style OSK](docs/on-screen-keyboard.md) | Automatic BOE and CSOT Y-axis calibration, 120 Hz touch (8.33 ms interval), 4-finger double-tap full-screen virtual trackpad, teardrop selection handles & copy/paste bar, 3-finger fullscreen pull, opt-in Liquid Glass PIN/pattern Lock Screen, and frosted `TouchBoard` with pinch-to-float mini mode, split-thumb mode, key flicks and quick wake pill. |
| ✅ | [Pogo keyboard and trackpad](docs/drivers/keyboard.md) | Typing, brightness keys, 6 ms paced trackpad input, display wake and closed-cover built-in touch sleep on external monitors verified. |
| 🟡 | [Xiaomi Focus Pen](docs/drivers/stylus.md) | Since `v1.3.7` the panel's numbers are read from the tablet's own HyperOS; earlier releases cannot write; hover, pressure, tilt and both side buttons are implemented, pending tablet verification. |

### Media, connectivity and power

| State | Feature | Evidence and notes |
| :---: | --- | --- |
| ✅ | [4K60 hardware decode](docs/drivers/video.md) | H.264 and HEVC Main10 (including zero-copy Level 6.1) reach 59.99 fps with zero late frames across both HyperOS `OS3.0.303` and `OS4.0.5` firmware. |
| ✅ | AV1 and VP9 hardware decode | Native hardware decode for AV1 (8-bit and Main 10-bit 4:2:0 P010) and VP9 verified across browser playback and codec test streams. |
| ✅ | H.264 / HEVC hardware encode | VideoToolbox H.264 and HEVC (including Main10) hardware encoding verified across 480p and 1080p self-test and playback runs. |
| ✅ | [Four speakers and built-in mic](docs/drivers/audio.md) | 400 kHz hardware I²C quad-speaker amplifiers, volume keys, built-in mic recording and 10/10 cold-boot external acoustic capture tests passed. |
| ✅ | [Front and rear cameras](docs/drivers/camera.md) | Camera system extension pre-trusted out of the box; Photo Booth preview works immediately, FaceTime and Magnifier detect both cameras, with tuned front AE/AWB under overhead indoor lighting. |
| ✅ | [Wi-Fi](docs/drivers/wifi.md) and [AirDrop](docs/drivers/wifi-awdl.md) | WCN7860 association, rejoin and background-scan power saving verified; BLE discovery and native `awdl0` run by default with 2.4 GHz idle listening to keep 5 GHz Wi-Fi uninterrupted. |
| ✅ | [Bluetooth](docs/drivers/bluetooth.md) | Keyboard, mouse and peripheral pairing verified, with UART RX interrupt sleep while awaiting controller replies. |
| ✅ | [USB-C host](docs/drivers/usb-host.md) and [DisplayPort](docs/drivers/displayport.md) | USB-C docks, USB peripherals/storage, DisplayPort Alt Mode (with DSC 1.2a high-refresh 4K / 5K negotiation) and extended-desktop touch alignment verified on hardware. |
| 🟡 | [System sleep and wake](docs/power.md) | Display-off wake, clamshell sleep and Wi-Fi/Bluetooth coordination work reliably; deeper PSCI CPU power collapse towards Android standby draw remains in progress. |
| ✅ | [USB-PD fast charging](docs/drivers/charging.md), battery and [sensors](package/PianoSensors/README.md) | Accurate battery telemetry, signed `±W` power readout, direct/dock 9 V PD fast charging, 80% ChargeLimit 9 V VSYS bypass, 5 V reset teardown protection and 6 Mac HID thermal/power sensors verified on hardware. |
| 🟡 | [Fingerprint (Touch ID)](docs/drivers/fingerprint-touchid.md) | Enrol in System Settings, unlock the screen. New, pending tablet verification. App Store purchases and Apple Pay still ask for the password. |
| ❌ | FairPlay DRM | FairPlay DRM-protected streaming playback is unsupported. |

### Local AI and heterogeneous inference

| State | Feature | Evidence and notes |
| :---: | --- | --- |
| ✅ | [Hexagon V79 NPU · FastRPC](docs/drivers/ane.md#8-tests) | Built-in Core ML / NPU bridge and `libcdsprpc` runtime; `PianoFastrpc` mounts on-device `ext4`/`EROFS` DSP partitions read-only out of the box with `{SH0, MC0, ACV}` RPMh peak bandwidth voting during active sessions, powering Apple Live Text, Subject Lift and saliency detection on the DSP (4/4 self-tests in 0.12 s), with 41 GB/s zero-copy HVX read bandwidth measured in unsigned PD. |
| ✅ | On-device LLMs · Adreno 830 GPU | **`40 GiB` per-connection GPU VA window** (19,456 MiB default shared memory budget on 24 GB units, adjustable via `machdep.piano_gpu_memory_limit_mib`), per-connection **GPU compute hold leases** (`NativeAdrenoMethodComputeHold`, lifting burst compute throughput after idle from `2.8–9.5` to **`33.7–34.6 GB/s`**), unprivileged **DRAM/LLCC peak hold leases** (`machdep.piano_dram_hold_ms`) and `simdgroup_matrix` 8×8 lowering; verified on 24 GB hardware running 14.5 GiB `Qwen4-35B-A3B` (`-ngl 99` full GPU offload) with zero refusals, alongside CPU + GPU + NPU hybrid inference in [DirectInfer](https://github.com/lenzhang/DirectInfer). |

**Graphics and thermal notes:** Explicit `imageblock` / general tile shaders and render-stage raytracing remain disabled to avoid unsupported hardware paths (compute raytracing is active). Sustained heavy 3D or LLM workloads warm the tablet chassis noticeably. [Known issues](docs/known-issues.md)

## Screenshots

Taken on unit 2 with `w49-r5u6`, 2026-12-06, unless noted. GIFs are captured at ~10–12 fps, slower than the 120 Hz panel. Sources and privacy edits: [docs/media/SOURCES.md](docs/media/SOURCES.md).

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

The boot path is ABL → BootShim → UEFI → UniXNU picker → DarwinBoot → XNU with native drivers. Start with the [architecture](docs/architecture.md), [repository map](docs/PROJECT-MAP.md) and [driver index](docs/drivers/README.md).

1. For the [Mac build](docs/BUILD.en.md#host), prepare an Apple silicon Mac, full Xcode, Python 3.11+, ~90 GiB of build space and separate backup storage. Check out the release commit, set `UNIXNU_RESEARCH` to your dependency directory, check the host and fetch pinned dependencies:

   ```sh
   bash tooling/repro/check-host.sh
   python3 scripts/fetch-pins.py --dry-run
   python3 scripts/fetch-pins.py
   ```

2. Follow the [kernel and driver recipe](docs/building.md) with your own KDK, headers, `ld-classic` and IPSW inputs (preview stages with `bash tooling/repro/fetch-and-build.sh --dry-run`; [Linux builds](docs/linux-build.md) also compile the kernel and drivers).
3. To package `installer.img` and per-OS host bundles, pair the kernel and kexts from one build with the UEFI recipe, signed userland and `DirectMetal` pack; see [maintenance packaging and checks](docs/maintenance-release.md), the [CI workflow](.github/workflows/build.yml) and [DirectMetal pack integration](docs/directmetal-directinfer.md).

## FAQ

<details>
<summary>Which Xiaomi Pad configurations and HyperOS versions are supported?</summary>

All Snapdragon 8 Elite (SM8750) Xiaomi Pad 8 Pro (`piano`) configurations are supported; the two long-running reference units are 16 GB / 512 GB (BOE panel) and 24 GB / 1 TB (CSOT panel). The installer supports HyperOS `OS3.0.303.0` and `OS4.0.5` (including minor OTA updates), Slot-A/B OTA firmware extraction, 256 GB / 512 GB / 1 TB 64-entry factory GPT layouts, and 5-tier automatic `boot_a` recovery. The SM8950 model is unsupported.

</details>

<details>
<summary>Why is the release bundle (~153 MB) much smaller than macOS?</summary>

Public `.zip` bundles and `installer.img` contain only the open-source Maintenance Linux installer, native drivers and project userland archives—zero copyrighted Apple OS payloads or proprietary vendor firmware blobs. During installation, the tablet downloads macOS directly from Apple's official CDN and extracts required device firmware read-only from its own stock Android partitions.

</details>

<details>
<summary>How do I boot back into HyperOS or recover an interrupted install?</summary>

If you chose a dual-boot or multi-OS layout containing Android, tap **HyperOS** in the 3-second start menu, or select it with the volume keys (or the arrow keys of the keyboard cover) and press power (or Enter). Choosing **Restore Android** inside the maintenance installer removes macOS and erases user data. If a disk write was interrupted, preserve your original backups and follow [recovery](docs/INSTALL.en.md#recover) and the [installation FAQ](docs/FAQ.en.md) before modifying slots or partitions.

</details>

## Report a problem

- **On the tablet (recommended)**: in the menu bar choose **`Piano Monitor → Report a Problem`**, pick a kind, write one sentence and press Send Feedback. The logs that help are added and you can look at them first. Serial number, network names, addresses and user name are taken out. Nothing is sent until you press the button, and a report is deleted after 30 days. If the problem can be repeated, record it with the button in the same window.
- **When an installation or update fails**: press the feedback button on the tablet's error page.
- **When the system does not start, or to discuss it in public**: open a [GitHub issue](https://github.com/lenzhang/UniXNU-xiaomipad8pro/issues) with the version, the steps and a photo.
- **QQ group (mostly in Chinese)**: group number **1137270852**, or scan the code below with QQ. When the group is full, a new one is shown here. For a problem that needs logs, please still use the report button above, so that it is not missed.

<p align="center"><img src="docs/media/qq-group.png" width="260" alt="QR code of the QQ group MacOSonArm, number 1137270852"></p>

## Acknowledgements

Special thanks to **UniXNU** for the boot framework, **yzddmr6** / **onepluspad-2pro-macos** for shared driver and installer work, **sqlsec** / **Snapdragon-Hackintosh** for work on Snapdragon macOS, **xiaomipad-8pro-mainline** for the tablet’s Linux groundwork, and **Mesa Freedreno / Turnip** for Adreno graphics.

Thank you to Mu-Silicium, piano-uefi, DarwinBoot, macOS-DroidVM, metal2vulkan, AdrenoMetal, SorasakiHinaHusband for the original pin-fetching script, and **all upstream and community contributors**, including testers and documentation authors.

[Contribute](CONTRIBUTING.md) · [Report security issues](SECURITY.md) · [Changelog](CHANGELOG.en.md)<br>
Remove device serials, network details, calibration and keys from reports before posting.

## Disclaimer and licences

Experimental software, provided without warranty. Use at your own risk. This independent project has no affiliation with or endorsement from Apple, Qualcomm or Xiaomi. Their trademarks belong to their respective owners. Use of macOS is subject to Apple’s software licence. Do not redistribute assembled images containing Apple software, vendor firmware or device-specific data.

Copyright © 2026 Leo Zhang. The default licence is [GPL-2.0-or-later](LICENSE). Patches for the BSD-licensed UniXNU/EDK2 trees retain [BSD-2-Clause-Patent](LICENSES/BSD-2-Clause-Patent.txt). File-level SPDX headers, package licences and upstream notices take precedence. [Third-party notices and exceptions](NOTICE.md)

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
