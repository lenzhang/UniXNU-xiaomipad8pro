<div align="center">

# UniXNU-piano

**在小米平板 8 Pro 上原生运行 macOS 27.3 · 骁龙 8 至尊版（SM8750）**<br>
[项目仓库](https://github.com/lenzhang/UniXNU-xiaomipad8pro) · [UniXNU](https://github.com/UniXNU/UniXNU) · 简体中文 · [English](README.en.md)

[![v1.2.0](https://img.shields.io/badge/UniXNU--piano-v1.2.0-0071e3)](docs/release-notes/v1.2.0.md)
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
> **v1.2.0 · 2026 年 12 月 30 日 · 正式版**<br>
> 基于 **macOS 27.3.1 (26C91)**。推出 **Windows / macOS / Linux 全平台开箱即用离线依赖一键包 `.zip`**（内置全部 GitHub 预编译包与 UEFI 固件组件并通过 USB 秒级直传平板，彻底告别 GitHub 网络卡顿，平板仅需直连国内 Apple 官方 CDN）、**`v1.2.0+` 单流程免连 Wi-Fi 一键无线升级**（在当前 macOS 后台将升级包预下载进隐藏 `ESP` 分区并原地更新维护环境，一次重启离线完成，用完即删暂存包），以及**智能清理/合并桌面多余 `Shared` 分区**（全新安装默认不再创建多余 `Shared` 分区；旧版升级时对默认的 4 GB 空 `Shared` 分区自动无损删除并合并回系统盘，对大于 8 GB 的自定义大容量 `Shared` 或存有个人文件的分区默认完整保留，也可在确认界面手动切换）。[v1.2.0 正式版发布说明](docs/release-notes/v1.2.0.md)

## 快速安装

> [!WARNING]
> **解锁前，先把所有系统和共享卷的文件备份到另一台设备。** 解锁引导程序会清空平板。全新安装会重新分区，
> **即使保留 HyperOS 启动项，也会清除包括 Android 在内的全部用户数据**。此前仅在两种参考配置上做过写盘安装测试。
> 实验版本可能导致平板无法启动。[备份清单](docs/FAQ.md#备份) · [恢复步骤](docs/INSTALL.md#恢复)

1. **下载对应系统的完整安装包。** 确认平板为已解锁的 `piano`，原厂系统能从 A 槽正常启动。在 [项目发布页](https://github.com/lenzhang/UniXNU-xiaomipad8pro/releases)（或国内网盘镜像）下载对应电脑系统的整包：
   - Windows：`UniXNU-piano-<版本>-windows.zip`（含 `install.cmd`、`installer.img` 与预打包 `cache/` 依赖目录）
   - macOS：`UniXNU-piano-<版本>-macos.zip`（含 `install.sh`、`installer.img` 与预打包 `cache/` 依赖目录）
   - Linux：`UniXNU-piano-<版本>-linux.zip`（含 `install.sh`、udev 规则、`installer.img` 与预打包 `cache/` 依赖目录）
   整包内置全部 GitHub 预编译包与 UEFI 固件组件，平板端仅需免代理直连 Apple 官方国内 CDN 拉取 macOS 镜像（也可提前执行 `./install.sh --prefetch-apple` 在电脑上把 Apple 镜像一并预下好拷入 U 盘）。
2. **一键自检并从内存启动安装器。** 同时按住电源键和音量下键进入引导程序的 fastboot 模式，USB 数据线连接电脑后在解压目录运行：

   ```sh
   ./install.sh          # Windows 双击或命令行运行 install.cmd
   ```

   脚本会自动校验 `installer.img` SHA-256、机型、解锁状态与 A 槽，内存启动维护环境并通过 USB 自动将本地 `cache/` 依赖包导入平板内存（提示「依赖已导入 · 数据线已可拔下」后即可拔线）。

3. **在触屏上继续。** 选择「全新安装」，设置系统布局、空间分配、地区、管理员账户和 Wi-Fi。
   想保留双启动，请选 **Android + macOS**。含 Ubuntu 的布局只为 Linux 预留分区，需另行安装。
   核对「将清空」和「保留」两栏，确认无误后按住按钮 2 秒开始。
4. **保持供电。** 平板会校验四个预编译包，从 Apple 下载 macOS 组件，从本机 Android 分区读取固件，并生成[独立身份](docs/identity.md)。
   写入并回读校验后重启进入 macOS。多系统布局可在倒计时内用音量键选择系统、电源键确认。若使用默认账户，首次登录后请立即更改公开的默认密码。

## 平板端更新

### 更新整个系统

### 安装与升级方式速查

先备份重要数据。所有「更新」操作均保留 macOS 用户账户、应用数据与本机身份，且**升级绝不会新建任何多余分区**：

| 你的当前场景 | 推荐方式 | 体验与步骤 | `Shared` 共享分区处理 |
| --- | --- | --- | --- |
| **全新安装 / 重装 macOS** | 电脑下载对应系统的 `UniXNU-piano-1.2.0-{windows,macos,linux}.zip` 解压运行 `install.cmd` / `./install.sh` | GitHub 依赖包已内置在 `.zip` 中并经 USB 直传平板，免配代理；平板仅直连国内 Apple 官方 CDN 拉取系统镜像，一步完成 | 全新安装默认**不再创建** `Shared` 分区，100% 空间归系统盘 |
| **从 `v1.0.0` / `v1.1.0` 升级到 `v1.2.0`（方式 A：平板无线 OTA）** | 菜单栏点 **`Piano Monitor → 安装与更新`** → 连 Wi-Fi 点「检查新版本」（内置国内镜像免代理直连） | 因旧版驻留安装器尚未带前置预下载，需**进入两次**：第 1 次先把 ESP 维护环境升至 `1.2.0`（重启回旧版桌面属正常现象），再点第 2 次选择「更新到 1.2.0」完成系统升级 | 旧版自动创建的 4 GB 空 `Shared` 默认**无损删除并合并回系统盘**；大容量自定义 `Shared`（`> 8 GB`）或存有个人文件的 `Shared` **默认完整保留**（确认页可自由切换） |
| **从 `v1.0.0` / `v1.1.0` 升级到 `v1.2.0`（方式 B：电脑插线 `.zip`）** | 平板进 Fastboot，电脑解压运行 `v1.2.0` `.zip` 脚本，在平板触屏点 **「更新到 1.2.0」** | 电脑经 USB 秒传全部 GitHub 依赖包，**一次进入一步直达 `v1.2.0`** | 同上（确认页可随时一键切换「保留」或「删除并合并回系统盘」） |
| **升上 `v1.2.0` 之后的后续无线 OTA** | 菜单栏点 **`Piano Monitor → 安装与更新`**（或 `sudo piano-update stage-system --restart`） | **真正的一键单流程**：在已联网的 macOS 后台先预下载进隐藏 `ESP` 并原地更新维护环境，仅重启一次免连 Wi-Fi 离线极速完成，用完即删暂存包 | 无多余桌面磁盘图标；若保留了自定义 `Shared` 则原样保留 |

| 操作 | 对数据的影响 |
| --- | --- |
| 更新 | 按设计保留用户数据和本机身份，更换内核、启动文件和项目管理的程序（更新后临时包自动清理）。 |
| 重装 macOS | 清除 macOS 账户和文件，保留其他系统与已有分区。 |
| 恢复 Android | 移除 macOS，恢复原厂分区布局，清除用户数据。 |

[维护环境安装器](docs/maintenance-release.md)**不保留可供回退的旧版 macOS**。
仍在用 Mac 提供更新包的旧开发套件，请按[该套件的更新流程](docs/tablet-update.md)操作。

### 单独热更新 DirectMetal

本仓库使用 [DirectMetal](https://github.com/lenzhang/DirectMetal) 发布的预编译 GPU 增强包，版本和摘要由 [feeds.toml](feeds.toml) 固定；系统级 Hexagon NPU 与 FastRPC 用户态驱动已回归本仓库原生编译并随基础系统内置分发，同时导出 `/usr/local/lib/libcdsprpc.so`、`/usr/local/include/piano-fastrpc/` 与 `/usr/local/lib/piano-dsp` 供 [DirectInfer](https://github.com/lenzhang/DirectInfer) 及原版 `llama.cpp` 直接调用。
把 `directmetal-<version>-arm64e.tar.gz` 和 `directmetal.manifest.json` 放在同一个 `./packs` 目录中。
平板上支持增强包的 `piano-update` 使用 macOS 自带的 tar。**清单未签名。** 从可信的 `feeds.toml` 取出对应的
`manifest_sha256`，赋给 `METAL_SHA256`。追加 `--dry-run` 可只校验、不写入。

```sh
sudo piano-update install --pack directmetal --from ./packs --manifest-sha256 "$METAL_SHA256"
```

更新器核对文件摘要和当前驱动接口（ABI），兼容时只替换对应的用户空间文件，内核、信任缓存和 ESP 均保持不变。
重新打开应用或重启相关服务即可加载新代码，无需重启平板。系统进程仍要求使用受信任的代码。
完整系统更新后，可按需重新应用兼容的增强包。[增强包内容、构建与 DirectInfer 接口约定](docs/directmetal-directinfer.md)

## 硬件与功能支持

✅ 在所列场景通过真机测试 · 🟡 部分可用、仅主机测试或待真机验收 · ❌ 测试失败或不支持

各项数据来自不同构建。测试范围见 [12 月 6 日基线](docs/release-notes/v0.2.0-dp2.md)、[12 月 20 日应用测试](docs/results-20261220.md)、
[12 月 25 日实测](docs/results-20261225.md)、[12 月 27–28 日专项测试](docs/release-notes/draft-20261228.md)、[v1.0.0 发布说明](docs/release-notes/v1.0.0.md)及 [v1.1.0 发布说明](docs/release-notes/v1.1.0.md)。

### 系统与存储

| 状态 | 功能 | 实测结果与限制 |
| :---: | --- | --- |
| ✅ | CPU 与内存 | 16 GB 和 24 GB 两台参考机均启用全部八个核心。 |
| ✅ | [UFS 4.0](docs/drivers/ufs.md) 与 APFS | 两台设备均能从内置存储冷启动 macOS。 |
| ✅ | 内存回收与启动菜单 | 引导程序在 PIL 检查确认内存空闲后回收 **+344 MiB**（16 GB 机型实测可用 16.23 GB，24 GB 机型实测 24.7 GB）。默认 3 秒五图标[多系统菜单](tooling/installer/menu_config.py)支持最多四系统并存。 |
| ✅ | 64 位用户页 | 64 位应用使用 16 KiB 页面，内核保持 4 KiB。已在真机 `macOS 27.3.1` 验证 Safari、Chrome、VS Code、Discord、Bun 与 WPS Office 稳定运行。 |
| ✅ | [PianoGunyah 与 piano-vm](docs/drivers/gunyah.md) | 原生启动 arm64 Linux 虚拟机（默认 1 GiB 内存，带 virtio 控制台、磁盘和网络），真机连续 5/5 次启动客户机通过。 |

### 图形、显示与输入

| 状态 | 功能 | 实测结果与限制 |
| :---: | --- | --- |
| ✅ | [内置屏幕](docs/drivers/display.md) | 3200×2136，最高 120 Hz。Chrome 的 TestUFO 达到 120 fps。手动亮度和自动旋转可用。 |
| ✅ | UBWC5 桌面输出 | 一台设备直接输出 305 帧压缩画面，解码错误为零。符合条件的画面默认启用无损压缩。 |
| ✅ | 色彩、缩放与静态刷新 | 原彩显示（True Tone）、夜览（Night Shift）与五档精确八分之一缩放（5/8–9/8）均已实测生效；触屏、磁吸键盘、触控板与电源键可即时唤醒低刷/息屏状态。 |
| ✅ | Adreno 830 | Metal 桌面、浏览器 GPU 加速和窗口化 OpenGL 可用。三个应用同时绘图，四环提交只在任务间切换，42/42 张离屏图像正确，SMMU 故障为零。 |
| 🟡 | [DirectMetal](docs/directmetal-directinfer.md) | 日常桌面与主流应用 GPU 加速稳定，SMMU 映射支持 `2 MiB / 64 KiB` 连续块；完整 Metal 3/4 覆盖与个别重度 3D 应用渲染专项优化列入 `v1.2.0`。 |
| ✅ | [触控](docs/drivers/touch.md)与 [iPad 风格软键盘](docs/on-screen-keyboard.md) | 完整可用。京东方（BOE）与华星（CSOT）面板统一完成 Y 轴校准，120 Hz 触控（8.33 ms 采样）与苹果毛玻璃软键盘 `TouchBoard` 在登录窗口、锁屏与桌面全场景可用，支持随焦点自动弹收、横屏双拇指分体模式与多屏防错位。 |
| ✅ | [Pogo 键盘与触控板](docs/drivers/keyboard.md) | 打字、亮度键、触控板 6 ms 平滑帧率、息屏唤醒与外接屏合盖防误触均已验证。 |
| 🟡 | [小米 Focus Pen](docs/drivers/stylus.md) | 已实现悬停、压感、倾斜、两个侧键及 BOE/CSOT 坐标同步翻转，待手写笔真机复测。 |

### 影音、连接与电源

| 状态 | 功能 | 实测结果与限制 |
| :---: | --- | --- |
| ✅ | [4K60 硬件解码](docs/drivers/video.md) | H.264 和 HEVC Main10（含 Level 6.1 零拷贝直出）均达到 59.99 fps，迟到帧为零；`v1.1.0` 同步兼容澎湃 `os3.0.303` 与 `os4.0.5` 视频固件。 |
| ✅ | AV1 与 VP9 解码 | AV1（8 位与 Main 10 位 4:2:0 P010 路径）及 VP9 原生硬件解码均已打通并在真机浏览器与多编码测试流中验证可用。 |
| ✅ | 硬件编码 | VideoToolbox 已接入 H.264 和 HEVC（含 Main10）原生硬件编码，480p 与 1080p 编码及回放自检已通过。 |
| ✅ | [四扬声器与内置麦克风](docs/drivers/audio.md) | 400 kHz 硬件 I²C 四扬声器功放、音量键、内置麦克风录音及连续 10 次冷启动外采收音测试全部通过。 |
| ✅ | [摄像头](docs/drivers/camera.md) | 相机系统扩展开箱自动预置激活，Photo Booth 实时预览即开即用，FaceTime 和放大器正常识别前后摄，`v1.1.0` 已优化室内顶灯场景前置曝光与白平衡。 |
| ✅ | [Wi-Fi](docs/drivers/wifi.md) | 联网、自动重连与关联后后台扫描省电已验证（WCN7860 硬件）。 |
| ✅ | [隔空投送（AirDrop）](docs/drivers/wifi-awdl.md) | BLE 发现与原生 `awdl0` AWDL 接口默认启用并在线运行，`v1.1.0` 优化空闲监听驻留 2.4 GHz 避免打断 5 GHz Wi-Fi。 |
| ✅ | [蓝牙](docs/drivers/bluetooth.md) | 蓝牙键鼠与外设配对已验证，`v1.1.0` 新增等待控制器应答期间 UART 中断休眠。 |
| ✅ | [USB-C 主机](docs/drivers/usb-host.md)与 [DisplayPort](docs/drivers/displayport.md) | USB-C 扩展坞、键鼠/存储外设、DisplayPort Alt Mode（含 DSC 1.2a 高分高刷协商）与扩展模式内屏触控防错位均已真机验证。 |
| 🟡 | [整机睡眠与唤醒](docs/power.md) | 息屏低刷唤醒、合盖休眠触控及 Wi-Fi/蓝牙协同已稳定工作；更深度的 PSCI CPU 电源折叠（对标 Android 待机功耗）持续优化中。 |
| ✅ | 电池与 5 V 充电 | 已在写盘安装的 macOS 与维护环境中验证精准电量、带符号充放电功率显示与关机退快充保护。 |
| ✅ | [USB-PD](docs/drivers/charging.md) 与[传感器](package/PianoSensors/README.md) | 直连充电器与扩展坞 9 V PD 快充、80% 电池保护 9 V VSYS 直供旁路及 6 项 Mac HID 温度/电流/电压传感器均已真机实测通过。 |
| ❌ | 指纹与 FairPlay | 不支持指纹解锁与受 FairPlay DRM 保护的流媒体播放。 |

### 本地推理

| 状态 | 功能 | 实测结果与限制 |
| :---: | --- | --- |
| ✅ | [Hexagon V79 NPU · FastRPC](docs/drivers/ane.md#8-tests) | 系统内置 NPU 桥接与 `libcdsprpc` 运行时；`PianoFastrpc` 原生只读挂载本机 `ext4`/`EROFS` DSP 分区，开箱支持实况文本（Live Text）、照片主体抠图与显著性检测（DSP 自检 4/4 通过，0.12 秒；未覆盖 Core ML 算子自动回退 CPU），并为 [DirectInfer](https://github.com/lenzhang/DirectInfer) / `llama.cpp` 提供标准 FastRPC 接口。 |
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

两台 SM8750 参考机分别为 16 GB / 512 GB（京东方 BOE 面板）和 24 GB / 1 TB（华星 CSOT 面板）。`v1.1.0` 已支持澎湃 HyperOS `OS3.0.303.0` 与 `OS4.0.5`、A/B OTA 双槽固件提取、256 GB / 512 GB / 1 TB 原厂 64 项 GPT 分区表以及五层 `boot_a` 自动恢复。SM8950 机型不受支持。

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
