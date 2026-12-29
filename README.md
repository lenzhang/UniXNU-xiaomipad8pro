<div align="center">

# UniXNU-piano

**在小米平板 8 Pro 上原生运行 macOS 27.3 · 骁龙 8 至尊版（SM8750）**<br>
[项目仓库](https://github.com/lenzhang/UniXNU-xiaomipad8pro) · [UniXNU](https://github.com/UniXNU/UniXNU) · 简体中文 · [English](README.en.md)

[![v1.0.0](https://img.shields.io/badge/UniXNU--piano-v1.0.0-0071e3)](docs/release-notes/v1.0.0.md)
![macOS 27.3](https://img.shields.io/badge/macOS-27.3-24292f)
![SM8750](https://img.shields.io/badge/Snapdragon-SM8750-b91c1c)
[![GPL-2.0-or-later / BSD-2-Clause-Patent](https://img.shields.io/badge/license-GPL--2.0--or--later%20%2F%20BSD--2--Clause--Patent-16734c)](NOTICE.md)

[快速安装](#快速安装) · [平板端更新](#平板端更新) · [支持状态](#硬件与功能支持) · [实机画面](#截图与动图) · [源码构建](#从源码构建) · [常见问题](#常见问题) · [致谢](#致谢)

</div>

XNU 内核直接在平板的 EL1 运行，Gunyah 保留在 EL2。12 月 25 日，两台参考机均能[从内置存储冷启动](docs/results-20261225.md)，
八个 CPU 核心全部启用。两台设备共测六次，地图平移达到 **42.5–43.9 fps**，其中一台的动态模糊达到 **119.6–119.8 fps**。

<p align="center">
  <img src="docs/media/r5u6-02-about.jpg" width="49%" alt="关于本机">
  <img src="docs/media/r5u6-07-stk-race.jpg" width="49%" alt="SuperTuxKart 比赛">
</p>
<p align="center"><sub>SuperTuxKart (GPL-3.0, supertuxkart.net)</sub></p>

> [!IMPORTANT]
> **v1.0.0 · 2026 年 12 月 29 日 · 正式版**<br>
> 基于 **macOS 27.3.1 (26C91)**。电脑只需运行 `./install.sh`（或 `fastboot boot installer.img`）启动一次维护环境，平板即可通过 Wi-Fi 自行组装、安装与无线升级 macOS，自动生成并跨版本保留本机独立身份；已安装 `v1.0.0-rc` 的平板可直接点菜单栏 **`Piano Monitor → 安装与更新`** 免电脑无线升级（`v0.2.x` 用户请先备份并选「重装 macOS」）。支持最多四系统（macOS / HyperOS / Ubuntu / Windows）保留与五枚原版启动图标、USB-C DisplayPort DSC 1.2a（4K120 / 5K60）、磁吸键盘/触控板/电源键息屏即时唤醒，以及 `--pack` 免重启切换 DirectMetal 与 DirectInfer。[v1.0.0 正式版发布说明](docs/release-notes/v1.0.0.md)

## 快速安装

> [!WARNING]
> **解锁前，先把所有系统和共享卷的文件备份到另一台设备。** 解锁引导程序会清空平板。全新安装会重新分区，
> **即使保留 HyperOS 启动项，也会清除包括 Android 在内的全部用户数据**。此前仅在两种参考配置上做过写盘安装测试。
> 实验版本可能导致平板无法启动。[备份清单](docs/FAQ.md#备份) · [恢复步骤](docs/INSTALL.md#恢复)

1. **核对机型和文件。** 确认平板为已解锁的 `piano`，原厂系统能从 A 槽正常启动。准备 USB-C 数据线、稳定电源、可上网的 Wi-Fi
   和装有 Android Platform-Tools 的电脑。这条安装路线无需 Mac 或 Xcode。选择带有[完整维护包](docs/maintenance-release.md)的
   [项目发布版](https://github.com/lenzhang/UniXNU-xiaomipad8pro/releases)，用该版本可信的 `SHA256SUMS` 核对 `installer.img`。
2. **从内存启动安装器。** 同时按住电源键和音量下键进入引导程序的 fastboot 模式。电脑只连接目标平板，在镜像所在目录运行以下命令。

   ```sh
   fastboot boot installer.img
   ```

3. **在触屏上继续。** 选择「全新安装」，设置系统布局、空间分配、地区、管理员账户和 Wi-Fi。
   想保留双启动，请选 **Android + macOS**。含 Ubuntu 的布局只为 Linux 预留分区，需另行安装。
   核对「将清空」和「保留」两栏，确认无误后按住按钮 2 秒开始。
4. **保持供电。** 平板会校验四个预编译包，从 Apple 下载 macOS 组件，从本机 Android 分区读取固件，并生成[独立身份](docs/identity.md)。
   写入并回读校验后重启进入 macOS。多系统布局可在倒计时内用音量键选择系统、电源键确认。若使用默认账户，首次登录后请立即更改公开的默认密码。

## 平板端更新

### 更新整个系统

先备份。开机选择「安装与更新」（部分菜单在「工具」下显示为 Maintenance Linux），从 EFI 系统分区（ESP）启动维护环境。
连接 Wi-Fi，点「检查新版本」，核对版本后选「更新到…」。如果安装环境先更新了自身，重启后再次进入「安装与更新」继续。

| 操作 | 对数据的影响 |
| --- | --- |
| 更新 | 按设计保留用户数据和本机身份，更换内核、启动文件和项目管理的程序。 |
| 重装 macOS | 清除 macOS 账户和文件，保留其他系统及共享卷。 |
| 恢复 Android | 移除 macOS，恢复原厂分区布局，清除用户数据。 |

[维护环境安装器](docs/maintenance-release.md)**不保留可供回退的旧版 macOS**。
仍在用 Mac 提供更新包的旧开发套件，请按[该套件的更新流程](docs/tablet-update.md)操作。

### 单独热更新 DirectMetal 或 DirectInfer

本仓库使用 [DirectMetal](https://github.com/lenzhang/DirectMetal) 和 [DirectInfer](https://github.com/lenzhang/DirectInfer) 发布的预编译增强包，版本和摘要由 [feeds.toml](feeds.toml) 固定。
把所选的 `<name>-<version>-arm64e.tar.gz` 和 `<name>.manifest.json` 放在同一个 `./packs` 目录中。
平板上支持增强包的 `piano-update` 使用 macOS 自带的 tar。**清单未签名。** 从可信的 `feeds.toml` 取出对应的
`manifest_sha256`，赋给 `METAL_SHA256` 或 `INFER_SHA256`。按需选一条命令执行。追加 `--dry-run` 可只校验、不写入。

```sh
sudo piano-update install --pack directmetal --from ./packs --manifest-sha256 "$METAL_SHA256"
sudo piano-update install --pack directinfer --from ./packs --manifest-sha256 "$INFER_SHA256"
```

更新器核对文件摘要和当前驱动接口（ABI），兼容时只替换对应的用户空间文件，内核、信任缓存和 ESP 均保持不变。
重新打开应用或重启相关服务即可加载新代码，无需重启平板。系统进程仍要求使用受信任的代码。
完整系统更新后，可按需重新应用兼容的增强包。[增强包内容、构建与兼容性](docs/directmetal-directinfer.md)

## 硬件与功能支持

✅ 在所列场景通过真机测试 · 🟡 部分可用、仅主机测试或待真机验收 · ❌ 测试失败或不支持

各项数据来自不同构建。测试范围见 [12 月 6 日基线](docs/release-notes/v0.2.0-dp2.md)、[12 月 20 日应用测试](docs/results-20261220.md)、
[12 月 25 日实测](docs/results-20261225.md)、[12 月 27–28 日专项测试](docs/release-notes/draft-20261228.md)及 [v1.0.0 发布说明](docs/release-notes/v1.0.0.md)。

### 系统与存储

| 状态 | 功能 | 实测结果与限制 |
| :---: | --- | --- |
| ✅ | CPU 与内存 | 16 GB 和 24 GB 两台参考机均启用全部八个核心。 |
| ✅ | [UFS 4.0](docs/drivers/ufs.md) 与 APFS | 两台设备均能从内置存储冷启动 macOS。 |
| 🟡 | 内存回收与启动菜单 | 引导程序仅在 PIL 检查确认内存空闲后回收 **+344 MiB**。新版[多系统菜单](tooling/installer/menu_config.py)默认倒计时 3 秒。 |
| 🟡 | 64 位用户页 | 应用使用 16 KiB 页面，内核仍用 4 KiB。构建和主机测试已通过，真机启动及 Bun、Chromium 运行待验。 |
| 🟡 | [PianoGunyah 与 piano-vm](docs/drivers/gunyah.md) | 可配置一台 arm64 Linux 虚拟机，带 virtio 控制台、磁盘和网络。主机测试已通过，尚未在平板上启动客户机。 |

### 图形、显示与输入

| 状态 | 功能 | 实测结果与限制 |
| :---: | --- | --- |
| ✅ | [内置屏幕](docs/drivers/display.md) | 3200×2136，最高 120 Hz。Chrome 的 TestUFO 达到 120 fps。手动亮度和自动旋转可用。 |
| ✅ | UBWC5 桌面输出 | 一台设备直接输出 305 帧压缩画面，解码错误为零。符合条件的画面默认启用无损压缩。 |
| 🟡 | 色彩、缩放与静态刷新 | 原彩显示（True Tone）和夜览（Night Shift）可调白点。提供五档缩放（5/8–9/8）。触摸或按键立即请求退出 30 Hz 静态模式，实际唤醒延迟待测。 |
| ✅ | Adreno 830 | Metal 桌面、浏览器 GPU 加速和窗口化 OpenGL 可用。三个应用同时绘图，四环提交只在任务间切换，42/42 张离屏图像正确，SMMU 故障为零。 |
| 🟡 | [DirectMetal](docs/directmetal-directinfer.md) | Metal 3/4 功能覆盖因应用而异。满足对齐条件时，新的 SMMU 映射可用 2 MiB 块及 64 KiB 连续范围（`2M/64K`）。 |
| 🟡 | [触控](docs/drivers/touch.md)与 [iPad 风格软键盘](docs/on-screen-keyboard.md) | 点按和登录窗口软键盘已实测。桌面软键盘随文本焦点弹出或收起。120 Hz 下采样间隔为 8.33 ms，拖动的端到端延迟待测。 |
| ✅ | [Pogo 键盘与触控板](docs/drivers/keyboard.md) | 打字、亮度键和触控板输入已验证。新版重连重试机制及多指手势待复测。 |
| 🟡 | [小米 Focus Pen](docs/drivers/stylus.md) | 已实现悬停、压感、倾斜和两个侧键，尚未在平板上实测。 |

### 影音、连接与电源

| 状态 | 功能 | 实测结果与限制 |
| :---: | --- | --- |
| ✅ | [4K60 硬件解码](docs/drivers/video.md) | 设备二的 H.264 和 HEVC Main10 均达到 59.99 fps，迟到帧为零。 |
| 🟡 | AV1 与 VP9 解码 | AV1 Main 10 位 4:2:0 已接入 P010 路径。10 位实际播放和 Safari 长时间播放 VP9/AV1 仍待验证。 |
| 🟡 | 硬件编码 | H.264 通过 480p 和 1080p [RAM 自检](docs/results-2026-11-27.md)。VideoToolbox 已接入 H.264 和 HEVC（含 Main10），持续 4K60 编码能力待验。 |
| ❌ | AV1 编码 | 当前驱动不提供 AV1 硬件编码。 |
| 🟡 | [四扬声器与内置麦克风](docs/drivers/audio.md) | 两台设备均实测过播放、音量键和录音。新的 400 kHz 硬件 I²C 功放控制及麦克风恢复流程待复测。 |
| 🟡 | [摄像头](docs/drivers/camera.md) | Photo Booth 实时预览可用，FaceTime 和放大器能识别摄像头。后摄对焦、画质和完整通话待验。 |
| ✅ | [Wi-Fi](docs/drivers/wifi.md) | 已验证联网和重连。WCN7860 属于 Wi-Fi 7 硬件，尚无 Wi-Fi 7 满速实测。 |
| 🟡 | [隔空投送（AirDrop）](docs/drivers/wifi-awdl.md) | 已实现 BLE 发现与 AWDL 传输，设备间文件实传待验。 |
| 🟡 | [蓝牙](docs/drivers/bluetooth.md) | 键鼠配对已验证，mSBC 通话音频和唤醒后配对待测。 |
| 🟡 | [USB-C 主机](docs/drivers/usb-host.md)与 [DisplayPort](docs/drivers/displayport.md) | 扩展坞和通道共享通过主机测试。独立外接桌面、音频、4K120 模式识别、5K 和 DSC 压缩仍需兼容的显示器和链路实测。 |
| 🟡 | [整机睡眠与唤醒](docs/power.md) | 驱动协调 Wi-Fi 的 PCIe L2 状态、RPMh 和中断。早期版本出现过 CPU 恢复失败和画面冻结，仍需多轮唤醒复测。 |
| ✅ | 电池与 5 V 充电 | 已在写盘安装的 macOS 上验证电量显示和充电。 |
| 🟡 | [USB-PD](docs/drivers/charging.md) 与[传感器](package/PianoSensors/README.md) | 直连充电器曾协商到 9 V。持续快充、自动亮度及应用通过 HID 读取温度、电流和电压均待复测。 |
| ❌ | 指纹与 FairPlay | 不支持指纹解锁。受保护的音乐此前未能播放。 |

### 本地推理

| 状态 | 功能 | 实测结果与限制 |
| :---: | --- | --- |
| 🟡 | [DirectInfer · Hexagon V79 NPU](docs/drivers/ane.md#8-tests) | DSP 自检 4/4 通过，耗时 0.12 秒。文字识别、主体提取和显著性检测用到了 DSP。36 个 Vision 请求中，27 个返回结果，1 个报错，8 个不可用。部分 Core ML 网络仍由 CPU 执行。 |
| 🟡 | MLX 大语言模型 · Adreno GPU | 主机分析一个 4 位预填充内核（`df4bef3b8`）时，每块的线程间交换从 160 次降至 0 次，静态周期数从 1,397 降至 763。Qwen3 0.6B 4 位量化的 **75 tokens/s** 是解码目标，平板端预填充与生成速度待实测。 |

**应用限制。** 12 月 20 日测试时，Blender 视口仍是黑屏，地图快速缩放会漂移。
12 月 25 日天气应用的厚云场景只有 22–27 fps。持续负载下的发热仍值得注意。
[早期已知问题](docs/known-issues.md) · [历次测试记录](docs/STATUS.zh-CN.md)

## 截图与动图

设备二、`w49-r5u6`、2026-12-06 截取（另注明的除外）。动图采集帧率约 10-12 fps，比屏幕实际刷新慢。来源与隐私处理见 [docs/media/SOURCES.md](docs/media/SOURCES.md)。

<table>
  <tr>
    <td align="center" width="50%"><img src="docs/media/r5u6-01-desktop.jpg" alt="桌面"><br>桌面、程序坞与小组件</td>
    <td align="center" width="50%"><img src="docs/media/r5u6-03-vscode.jpg" alt="VS Code"><br>VS Code（Electron，GPU 进程开启）</td>
  </tr>
  <tr>
    <td align="center" width="50%"><img src="docs/media/r5u6-04-ghostty.jpg" alt="Ghostty"><br>Ghostty 终端</td>
    <td align="center" width="50%"><img src="docs/media/r5u6-05-chrome-webgl.jpg" alt="Chrome WebGL2"><br>Chrome WebGL2 测试页，约 60 fps</td>
  </tr>
  <tr>
    <td align="center" width="50%"><img src="docs/media/r5u6-06-safari.jpg" alt="Safari"><br>Safari 浏览维基百科</td>
    <td align="center" width="50%"><img src="docs/media/r5u6-08-video-4k.jpg" alt="4K 视频"><br>QuickTime 硬件解码 4K60 视频<br><sub>Big Buck Bunny © 2008 Blender Foundation, CC BY 3.0, blender.org</sub></td>
  </tr>
  <tr>
    <td align="center" width="50%"><img src="docs/media/r5u6-09a-osk-lockscreen.jpg" alt="锁屏软键盘"><br>不接键盘时锁屏上的软键盘（设备一）</td>
    <td align="center" width="50%"><img src="docs/media/r5u6-09b-osk-textedit.jpg" alt="文本编辑软键盘"><br>文本编辑中的软键盘（设备一）</td>
  </tr>
  <tr>
    <td align="center" width="50%"><img src="docs/media/r5u6-10-settings.jpg" alt="系统设置"><br>系统设置 › 通用</td>
    <td align="center" width="50%"><img src="docs/media/r5u6-t1-testufo-chrome.jpg" alt="TestUFO"><br>Chrome 中 TestUFO：120 fps、120 Hz（Safari 默认限制 60 fps）</td>
  </tr>
</table>

**动图 / GIFs**

<table>
  <tr>
    <td align="center" width="50%"><img src="docs/media/r5u6-g2-mission-control.gif" alt="调度中心"><br>调度中心</td>
    <td align="center" width="50%"><img src="docs/media/r5u6-g3-safari-scroll.gif" alt="Safari 滚动"><br>Safari 滚动</td>
  </tr>
  <tr>
    <td align="center" width="50%"><img src="docs/media/r5u6-g4-stk-race.gif" alt="SuperTuxKart"><br>SuperTuxKart 比赛<br><sub>SuperTuxKart (GPL-3.0, supertuxkart.net)</sub></td>
    <td align="center" width="50%"><img src="docs/media/r5u6-g5-video-4k.gif" alt="4K 视频"><br>4K60 视频播放<br><sub>Big Buck Bunny © 2008 Blender Foundation, CC BY 3.0, blender.org</sub></td>
  </tr>
</table>

## 从源码构建

启动链为 ABL → BootShim → UEFI → UniXNU 启动菜单 → DarwinBoot → XNU 与原生驱动。
可先读[系统架构](docs/architecture.md)、[仓库地图](docs/PROJECT-MAP.md)和[驱动索引](docs/drivers/README.md)。

1. 按 [Mac 构建要求](docs/BUILD.md#主机)准备 Apple 芯片 Mac、完整版 Xcode、Python 3.11 或更高版本、约 90 GiB 构建空间和独立的备份空间。
   检出发布记录指定的提交，将 `UNIXNU_RESEARCH` 指向依赖存放目录。在仓库根目录检查主机，预览并获取锁定版本的依赖。

   ```sh
   bash tooling/repro/check-host.sh
   python3 scripts/fetch-pins.py --dry-run
   python3 scripts/fetch-pins.py
   ```

2. 按[内核与驱动构建说明](docs/building.md)准备自己的 KDK、头文件、`ld-classic` 和 IPSW 输入。
   Mac 试启动还需要私有信任包、Data 种子和设备资料。可用 `bash tooling/repro/fetch-and-build.sh --dry-run` 预览步骤。
   [Linux 构建流程](docs/linux-build.md)可编译内核和驱动，修正后的内核集合仍待平板启动验证。
3. 构建 `installer.img` 时，内核与 kext 须来自同一次构建，另需 UEFI 组装清单、已签名的用户空间程序和 Metal 驱动包。
   详见[维护包构建与检查](docs/maintenance-release.md)或 [CI 工作流](.github/workflows/build.yml)。
   安装器打包阶段需要 Docker、网络和约 14 GB 内存。[单独构建可选增强包](docs/directmetal-directinfer.md)

## 常见问题

<details>
<summary>哪些机型做过真机测试？</summary>

两台 SM8750 参考机分别为 16 GB / 512 GB 和 24 GB / 1 TB，均使用 HyperOS OS3.0.303.0、A 槽。
其他容量、地区和固件版本尚未验收。SM8950 机型不受支持。

</details>

<details>
<summary>为什么 installer.img 比 macOS 小得多？</summary>

镜像用于启动 Maintenance Linux。平板从 Apple 获取系统组件，结合项目预编译包和本机固件完成组装。
请妥善保管组装后的镜像、校准文件和本机身份。DirectInfer 也不附带模型权重或设备专用的 DSP 运行库。

</details>

<details>
<summary>怎样回到 HyperOS？安装中断怎么办？</summary>

如果布局中含 Android，开机在菜单里选择 HyperOS 即可。「恢复 Android」会清除用户数据。
写入中断后，请保留原始备份，在改动启动槽或分区前先看[恢复步骤](docs/INSTALL.md#恢复)。[更多安装问答](docs/FAQ.md)

</details>

## 致谢

特别感谢 **UniXNU** 提供启动框架，感谢 **yzddmr6** / **onepluspad-2pro-macos** 分享驱动和安装器工作，
感谢 **sqlsec** / **Snapdragon-Hackintosh** 对骁龙平台运行 macOS 的探索，
感谢 **xiaomipad-8pro-mainline** 为本机型的 Linux 移植打下基础，感谢 **Mesa Freedreno / Turnip** 对 Adreno 图形栈的贡献。

感谢 Mu-Silicium、piano-uefi、DarwinBoot、macOS-DroidVM、metal2vulkan、AdrenoMetal，
感谢最初编写依赖获取脚本的 SorasakiHinaHusband，以及参与开发、测试和文档工作的**所有上游与社区贡献者**。

[参与贡献](CONTRIBUTING.md) · [报告安全问题](SECURITY.md) · [更新记录](CHANGELOG.md)<br>
提交问题前，请删除设备标识、网络信息、校准数据和密钥。

## 免责声明与许可

本项目为实验软件，不提供担保，使用风险自负。项目独立开发，与 Apple、Qualcomm、小米均无关联，也未获其认可。
各商标归相应权利人所有。使用 macOS 须遵守 Apple 的软件许可协议。请勿再分发含 Apple 软件、厂商固件或单机数据的组装镜像。

版权所有 © 2026 Leo Zhang。项目默认采用 [GPL-2.0-or-later](LICENSE)，面向 BSD 许可的 UniXNU/EDK2 代码树的补丁沿用
[BSD-2-Clause-Patent](LICENSES/BSD-2-Clause-Patent.txt)。以文件 SPDX 标识、包内许可和上游声明为准。[第三方声明与许可例外](NOTICE.md)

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
