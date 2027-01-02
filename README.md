<div align="center">

# UniXNU-piano

**在小米平板 8 Pro 上原生运行 macOS 27.3.1 · 骁龙 8 至尊版（SM8750）**<br>
[项目仓库](https://github.com/lenzhang/UniXNU-xiaomipad8pro) · [最新版本下载](https://github.com/lenzhang/UniXNU-xiaomipad8pro/releases/tag/v1.3.12) · [UniXNU](https://github.com/UniXNU/UniXNU) · 简体中文 · [English](README.en.md)

[![v1.3.12](https://img.shields.io/badge/UniXNU--piano-v1.3.12-0071e3)](docs/release-notes/v1.3.12.md)
![macOS 27.3.1](https://img.shields.io/badge/macOS-27.3.1%20(26C91)-24292f)
![SM8750](https://img.shields.io/badge/Snapdragon-SM8750-b91c1c)
[![GPL-2.0-or-later / BSD-2-Clause-Patent](https://img.shields.io/badge/license-GPL--2.0--or--later%20%2F%20BSD--2--Clause--Patent-16734c)](NOTICE.md)

[安装与升级](#安装与升级) · [支持状态](#硬件与功能支持) · [实机画面](#截图与动图) · [源码构建](#从源码构建) · [常见问题](#常见问题) · [致谢](#致谢)

</div>

XNU 内核直接在小米平板 8 Pro（`piano`，骁龙 8 至尊版 SM8750）的 EL1 原生运行（Gunyah 保留在 EL2），八颗 Oryon CPU 核心全开。系统搭载自研 [DirectMetal](https://github.com/lenzhang/DirectMetal) 原生 Adreno 830 Metal 3/4 图形驱动与内置 Hexagon V79 NPU / FastRPC 运行时，完整支持 UFS 4.0 内置存储冷启动、3200×2136 120 Hz 高刷触控、四扬声器与麦克风、前后摄像头、Wi-Fi 7 / AirDrop / 蓝牙及 USB-C DisplayPort 一线通外接显示。

<p align="center">
  <img src="docs/media/r5u6-02-about.jpg" width="49%" alt="关于本机">
  <img src="docs/media/r5u6-07-stk-race.jpg" width="49%" alt="SuperTuxKart 比赛">
</p>
<p align="center"><sub>SuperTuxKart (GPL-3.0, supertuxkart.net)</sub></p>

> [!CAUTION]
> **免责声明与风险提示：刷机有风险，非专业人士谨慎操作！**
> 本项目为个人探索性质的实验性开源项目（按“原样”提供，不含任何明示或暗示担保），仅供具备 Fastboot 线刷救砖、分区结构与终端排障基础的开发者与资深玩家研究学习。解锁 Bootloader、修改分区表与刷写引导存在**数据全部丢失、系统无法启动、硬件异常或丧失官方保修**等风险，**非专业人士或主力设备请勿盲目尝试**。操作前请务必异地备份重要数据并备好澎湃 OS 官方线刷救砖包（恢复时严禁选择 `lock` 上锁），因刷机或使用本项目产生的任何数据损失或设备故障均由操作者自行承担。

---

> [!IMPORTANT]
> **v1.3.12 正式版（2027-01-03 · macOS 27.3.1 / 26C91），建议所有用户升级：**
> - **触摸和屏幕键盘**：触屏不再突然没有反应，触点不再偏到旁边；屏幕键盘可以改成只在点顶栏图标时才弹出。
> - **蓝牙和过夜**：平板睡一觉，蓝牙连接不再断；用电池时，别的程序不能再让平板整夜醒着（能省多少电还没有测过）。
> - **充电和显示**：小米原装充电器不再停在约 14 W；切换刷新率失败后，屏幕不再一直黑到重启；4K 显示器上指针处处可见。更新后屏幕颜色会**淡一点**，这是正常的。
> - **应用**：远程桌面能用上硬件编码，用虚幻引擎做的游戏不再一打开就退出，很响的音乐在最大音量时不再破音。
> - 从 `v1.3.10` 或更早的版本更新时，如果看到「升级包预下载未完成 … python3 is not available」，请点「直接重启进入升级向导」，再点「检查新版本」，连上 Wi-Fi 后按提示更新；只会遇到这一次。
> - 黑屏这一条已在平板上确认；其余的主要在电脑上检查过，欢迎反馈。详见 [v1.3.12](docs/release-notes/v1.3.12.md) 发布说明；之前的版本见 [v1.3.11](docs/release-notes/v1.3.11.md)、[v1.3.10](docs/release-notes/v1.3.10.md)、[v1.3.9](docs/release-notes/v1.3.9.md)、[v1.3.8](docs/release-notes/v1.3.8.md)、[v1.3.7](docs/release-notes/v1.3.7.md)、[v1.3.6](docs/release-notes/v1.3.6.md)、[v1.3.5](docs/release-notes/v1.3.5.md)、[v1.3.4](docs/release-notes/v1.3.4.md)、[v1.3.3](docs/release-notes/v1.3.3.md)、[v1.3.2](docs/release-notes/v1.3.2.md)、[v1.3.1](docs/release-notes/v1.3.1.md)、[v1.3.0](docs/release-notes/v1.3.0.md) 发布说明。

## 安装与升级

> [!WARNING]
> **操作前请务必将重要文件备份到另一台设备。** 解锁引导程序会清空平板；「全新安装」会重新分区并**清除包括 Android 在内的全部用户数据**（即使选择保留 HyperOS 双系统）。维护环境安装器**不保留可供回退的旧版 macOS**。[备份清单](docs/FAQ.md#备份) · [恢复步骤](docs/INSTALL.md#恢复)

### 1. 下载对应电脑系统的一键离线整包

确认平板为已解锁 Bootloader 的小米平板 8 Pro（`piano`，SM8750），且原厂澎湃系统可从 A 槽正常启动。按你的电脑系统下载 `v1.3.12` 离线整包：

| 电脑系统 | 一键离线整包直链（内置 `cache/` 离线依赖） | 体积 |
| --- | --- | --- |
| **Windows (x64 / ARM64)** | [**UniXNU-piano-1.3.12-windows.zip**](https://github.com/lenzhang/UniXNU-xiaomipad8pro/releases/download/v1.3.12/UniXNU-piano-1.3.12-windows.zip) | 212.3 MiB |
| **macOS (Apple Silicon / Intel)** | [**UniXNU-piano-1.3.12-macos.zip**](https://github.com/lenzhang/UniXNU-xiaomipad8pro/releases/download/v1.3.12/UniXNU-piano-1.3.12-macos.zip) | 212.3 MiB |
| **Linux (x86_64 / arm64)** | [**UniXNU-piano-1.3.12-linux.zip**](https://github.com/lenzhang/UniXNU-xiaomipad8pro/releases/download/v1.3.12/UniXNU-piano-1.3.12-linux.zip) | 212.3 MiB |

全部发布包均不含任何 Apple 系统镜像、厂商私有固件或单机校准数据（小体积 UEFI 引导模块约 8 MB，由安装脚本在启动平板之前先在电脑上取好，GitHub 连不上时自动改用镜像，更新要用的 Apple 内核文件约 31 MiB 也由脚本先从 Apple 官方服务器取好，所以用电脑更新时平板不用联网；全新安装和重装的 macOS 镜像由平板从国内 Apple 官方 CDN 满速直连下载；也可执行 `./install.sh --prefetch-apple` 提前在电脑预下好 Apple 镜像拷入 U 盘全离线安装）。

### 2. 全新安装步骤

1. **进入 Fastboot 并连接电脑**：平板关机或重启时同时按住 **电源键 + 音量下键** 进入 Fastboot 模式，用 USB 数据线连接电脑。
2. **运行启动脚本导入离线包**：解压下载好的 `.zip`，在目录中运行：

   ```sh
   ./install.sh          # Windows 直接双击或命令行运行 install.cmd
   ```

   脚本会自动校验 `installer.img` SHA-256、机型、解锁状态与活动槽位，从内存启动维护系统，并经 USB 将本地 `cache/` 离线依赖包导入平板内存（屏幕提示「依赖已导入 · 数据线已可拔下」后即可拔线）。
3. **在平板触屏配置并确认**：选择 **「全新安装」**，按需选择系统布局（保留双系统请选 **Android + macOS**；含 Ubuntu 的布局仅预留 Linux 分区）、容量分配、地区、管理员账户和 Wi-Fi，核对「将清空」与「保留」列表后**长按确认按钮 2 秒**开始安装（全新安装默认不再创建多余的 `Shared` 共享盘，100% 空间归系统使用）。
4. **自动组装与冷启动**：平板保持供电，自动完成预编译包校验、Apple 官方镜像下载、本机 Android 分区固件提取与[独立身份生成](docs/identity.md)，写盘回读校验通过后自动重启进入 macOS（多系统布局开机倒计时 3 秒内可用音量键、键盘套的方向键或直接点按来选系统）。第一次进入桌面时，欢迎引导的第二页让你画一个解锁手势（也可以改用数字 PIN，或选“以后再说”）：设好后，锁屏和重启后都先显示这个手势锁屏，不再自动登录。若使用默认账户，请及时修改公开的默认密码，改完后到 `Piano Monitor` 的“触控锁屏”里重新设置一次手势。

### 3. 系统升级、重装与恢复速查

所有「更新」操作均保留 macOS 用户账户、应用数据与本机身份，且**升级绝不会新建任何多余分区**：

| 当前场景 | 操作方式 | 流程说明与数据影响 |
| --- | --- | --- |
| **`v1.2.1+` 日常无线一键升级（推荐，如 `v1.2.1 → v1.3.12`）** | 菜单栏点击 **`Piano Monitor → 所有设置 → 更新 → 安装与更新`**（或终端 `sudo piano-update stage-system --restart`） | **单流程免连 Wi-Fi**：无需连电脑或进 Fastboot，内置 `piano-esp-fat` 裸写自检隐藏 `ESP` 分区、预下载并 SHA-256 校验升级包、原地更新驻留维护环境，仅重启一次离线自动装完并同步状态栏版本；100% 保留个人数据（注：若此前从 `v1.2.0` 无线升级后状态栏仍显示 `1.2.0`，先执行 [v1.2.1 说明](https://github.com/lenzhang/UniXNU-xiaomipad8pro/releases/tag/v1.2.1) 中的一行终端同步命令即可直接无线升级）。<br>从 `v1.3.8` 到 `v1.3.10` 更新时看到「python3 is not available」：点「直接重启进入升级向导」，再点「检查新版本」，连上 Wi-Fi 后按提示更新。 |
| **从旧版 `v1.0.0` / `v1.2.0` 连线无损升级到 `v1.3.12`** | 平板按 **电源键 + 音量下** 进 Fastboot，电脑运行上方 `v1.3.12` `.zip` 脚本，平板触屏选 **「更新到 1.3.12」** | 电脑经 USB 秒传离线依赖，**一步无损升上 `v1.3.12` 并永久打通后续免电脑无线 OTA**。旧版默认的 `≤ 8 GB` 空 `Shared` 自动无损删除并合并回系统盘；`> 8 GB` 自定义或含个人文件的 `Shared` 默认完整保留（确认页可手动切换）。 |
| **重装 macOS** | 进入[维护环境安装器](docs/maintenance-release.md)选择 **「重装 macOS」** | 清除 macOS 账户与文件重装干净系统，原样保留 Android / Ubuntu 等其他系统与既有分区表。 |
| **切回或恢复原厂 Android** | 双系统开机菜单选 **HyperOS**；完全移除 macOS 则在维护环境选 **「恢复 Android」** | 开机菜单切换不影响任何数据；「恢复 Android」会移除 macOS、恢复原厂单系统分区表并**清空全部用户数据**。 |

### 4. 单独更换 DirectMetal

系统内置的 GPU 驱动包来自 [DirectMetal](https://github.com/lenzhang/DirectMetal)，默认锁定版本记录在 [feeds.toml](feeds.toml) 中；系统级 Hexagon NPU 与 FastRPC 驱动已随基础系统内置编译分发（导出 `/usr/local/lib/libcdsprpc.so`、`/usr/local/include/piano-fastrpc/` 与 `/usr/local/lib/piano-dsp` 供 [DirectInfer](https://github.com/lenzhang/DirectInfer) 及原版 `llama.cpp` 直接调用）。新版 `DirectMetal` 随整套系统升级提供；平板启动时只信任自带的驱动，下面的命令只能装回它：将 `directmetal-<version>-arm64e.tar.gz` 与 `directmetal.manifest.json` 放入同一 `./packs` 目录，从可信 `feeds.toml` 或 `SHA256SUMS` 取得清单摘要 `METAL_SHA256` 后执行（加 `--dry-run` 可仅预检不写入）：

```sh
sudo piano-update install --pack directmetal --from ./packs --manifest-sha256 "$METAL_SHA256"
```

其他包会被拒绝，不改动文件；装好后请重启。`v1.3.1` 及更早版本没有这项检查，请勿执行；重启后没有桌面见 [DirectMetal 增强包与 DirectInfer 接口约定](docs/directmetal-directinfer.md)。

## 硬件与功能支持

✅ 已通过真机实测 · 🟡 部分可用或持续优化中 · ❌ 不支持

版本改动与测试详情见 [v1.3.12 发布说明](docs/release-notes/v1.3.12.md)、[完整更新记录](CHANGELOG.md) 及 [支持状态](docs/STATUS.zh-CN.md)。

### 系统与存储

| 状态 | 功能 | 实测结果与说明 |
| :---: | --- | --- |
| ✅ | CPU 与内存 | 16 GB 与 24 GB 参考机八颗 Oryon 核心全部在线。 |
| ✅ | [UFS 4.0](docs/drivers/ufs.md) 与 APFS | 内置存储冷启动 macOS，隐藏 `ESP` 虚拟 GPT 块设备支持后台无痕更新暂存。 |
| ✅ | 内存回收与多系统启动菜单 | 引导程序在 PIL 空闲检查后回收 **+344 MiB**（16 GB 机型可用 16.23 GB，24 GB 机型可用 24.7 GB）；默认 3 秒五图标[多系统菜单](tooling/installer/menu_config.py)支持最多四系统并存。 |
| ✅ | 64 位 16 KiB 用户页 | 64 位应用使用 16 KiB 页面（内核保持 4 KiB），Safari、Chrome、VS Code、Discord、Bun 与 WPS Office 真机稳定运行。 |
| ✅ | [PianoGunyah 与 piano-vm](docs/drivers/gunyah.md) | 原生启动 arm64 Linux 虚拟机（默认 1 GiB 内存，带 virtio 控制台、磁盘与网络），真机连续 5/5 次启动客户机通过。 |

### 图形、显示与输入

| 状态 | 功能 | 实测结果与说明 |
| :---: | --- | --- |
| ✅ | [内置屏幕](docs/drivers/display.md) 与 UBWC5 | 3200×2136 最高 120 Hz（Chrome TestUFO 满 120 fps），支持手动亮度、自动旋转与 UBWC5 无损压缩帧直出（零解码错误）。 |
| ✅ | 色彩、缩放与即时唤醒 | 原彩显示（True Tone）、夜览（Night Shift）与五档精确八分之一 HiDPI 缩放（5/8–9/8）实测生效；触屏、磁吸键盘、触控板与电源键可即时唤醒低刷/息屏状态，锁屏与桌面默认保持静态高清壁纸。 |
| ✅ | Adreno 830 与 [DirectMetal v1.3.8](docs/directmetal-directinfer.md) | 原生四环 PM4 直提、独立进程并行着色器编译、`256×8` 表面栅栏表与 SMMU 映射（SMMU 故障为零）；支持 Metal 3 / Metal 4 核心路径（Argument Buffers Tier 2、含 VS/FS/CS 32 位纹理原子的 Read-Write Textures Tier 2、ICB、Mesh/Object 着色器、64 KiB 稀疏纹理与 Placement Sparse、`CompactResidentTable` + `EARLY_Z`/LRZ）及计算阶段光线追踪，全面兼容照片、预览、Photo Booth、WPS 与剪映。 |
| ✅ | [触控](docs/drivers/touch.md)、虚拟触控板与 [iPad 风格软键盘](docs/on-screen-keyboard.md) | 京东方（BOE）与华星（CSOT）面板自动匹配 Y 轴校准，120 Hz 触控（8.33 ms 采样）、四指双击秒切全屏原生虚拟触控板、选字水滴拉杆/复制粘贴条、全屏三指下滑退出、可选液态玻璃大按钮 PIN/九宫格手势锁屏；毛玻璃软键盘 `TouchBoard` 支持双指捏合迷你悬浮、横屏双拇指分体、字母下滑快输数字/符号与边缘唤醒胶囊。 |
| ✅ | [Pogo 键盘与触控板](docs/drivers/keyboard.md) | 磁吸打字、亮度快捷键、触控板 6 ms 平滑帧率、息屏唤醒与外接显示器合盖休眠内屏触控防误触均已验证。 |
| 🟡 | [小米 Focus Pen](docs/drivers/stylus.md) | `v1.3.7` 起从平板自己的澎湃 OS 读取屏幕参数，更早的发布版不能书写；悬停、压感、倾斜和双侧键已实现，待真机验证。 |

### 影音、连接与电源

| 状态 | 功能 | 实测结果与说明 |
| :---: | --- | --- |
| ✅ | [4K60 硬件解码](docs/drivers/video.md) | H.264 与 HEVC Main10（含 Level 6.1 零拷贝直出）达 59.99 fps 且零迟到帧；同时兼容澎湃 `OS3.0.303` 与 `OS4.0.5` 视频固件。 |
| ✅ | AV1 与 VP9 硬件解码 | AV1（8 位与 Main 10 位 4:2:0 P010）及 VP9 原生硬件解码已打通并在浏览器与多编码测试流中验证通过。 |
| ✅ | H.264 / HEVC 硬件编码 | VideoToolbox 已接入 H.264 与 HEVC（含 Main10）原生硬件编码，480p 与 1080p 编码及回放自检通过。 |
| ✅ | [四扬声器与内置麦克风](docs/drivers/audio.md) | 400 kHz 硬件 I²C 四扬声器功放、音量键、内置麦克风录音及连续 10 次冷启动外采收音测试全部通过。 |
| ✅ | [前后摄像头](docs/drivers/camera.md) | 相机系统扩展开箱自动信任激活，Photo Booth 实时预览即开即用，FaceTime 与放大器正常识别前后摄，并已针对室内顶灯场景优化前置曝光与白平衡。 |
| ✅ | [Wi-Fi](docs/drivers/wifi.md) 与 [隔空投送（AirDrop）](docs/drivers/wifi-awdl.md) | WCN7860 联网、自动重连与关联后后台扫描省电已验证；BLE 发现与原生 `awdl0` 默认在线，空闲监听驻留 2.4 GHz 避免打断 5 GHz Wi-Fi。 |
| ✅ | [蓝牙](docs/drivers/bluetooth.md) | 蓝牙键鼠与外设配对稳定工作，支持等待控制器应答期间 UART 中断休眠省电。 |
| ✅ | [USB-C 主机](docs/drivers/usb-host.md)与 [DisplayPort](docs/drivers/displayport.md) | USB-C 扩展坞、键鼠/存储外设、DisplayPort Alt Mode（含 DSC 1.2a 4K 高刷 / 5K 协商）与多屏扩展模式内屏触控绑定均已真机验证。 |
| 🟡 | [整机睡眠与唤醒](docs/power.md) | 息屏低刷唤醒、合盖休眠与 Wi-Fi/蓝牙协同稳定工作；更深度的 PSCI CPU 电源折叠（对标 Android 待机功耗）持续优化中。 |
| ✅ | [USB-PD 快充](docs/drivers/charging.md)、电量与[传感器](package/PianoSensors/README.md) | 精准电量与带符号充放电功率显示、直连/扩展坞 9 V PD 快充、80% 电池保护 9 V VSYS 旁路直供、重启/关机前退回 5 V 保护及 6 项 Mac HID 温控/电流/电压传感器均已实测通过。 |
| 🟡 | [指纹（触控 ID）](docs/drivers/fingerprint-touchid.md) | 在系统设置里录入，可解锁屏幕；刚加入，等待平板验证。App Store 购买和 Apple Pay 仍要密码。 |
| ❌ | FairPlay DRM | 不支持受 FairPlay DRM 保护的流媒体播放。 |

### 本地 AI 与异构推理

| 状态 | 功能 | 实测结果与说明 |
| :---: | --- | --- |
| ✅ | [Hexagon V79 NPU · FastRPC](docs/drivers/ane.md#8-tests) | 系统内置 Core ML / NPU 桥接与 `libcdsprpc` 运行时；`PianoFastrpc` 原生只读挂载本机 `ext4`/`EROFS` DSP 分区，会话期间自动锁定 `{SH0, MC0, ACV}` 峰值带宽投票，开箱支持苹果实况文本（Live Text）、照片主体抠图与显著性检测（DSP 自检 4/4 通过，0.12 秒），unsigned PD 零拷贝 HVX 实测读带宽达 41 GB/s。 |
| ✅ | 端侧大模型 · Adreno 830 GPU | 单连接 **`40 GiB` GPU 地址窗口**（24 GB 机型默认共享内存预算 `19,456 MiB`，支持 `machdep.piano_gpu_memory_limit_mib` 动态调节）、按连接**GPU 计算保持租约**（`NativeAdrenoMethodComputeHold`，空闲突发唤醒吞吐从 `2.8–9.5` 提升至 **`33.7–34.6 GB/s`**）、免特权 **DRAM/LLCC 峰值带宽保持租约**（`machdep.piano_dram_hold_ms`）与 `simdgroup_matrix` 8×8 硬件指令；24 GB 真机已实测 14.5 GiB `Qwen4-35B-A3B` `-ngl 99` 全量 GPU 卸载生成零拒绝通过，配合 [DirectInfer](https://github.com/lenzhang/DirectInfer) 支持 CPU + GPU + NPU 混合推理。 |

**当前图形与散热边界：** 驱动为规避硬件不兼容路径，仍关闭显式 `imageblock` / 通用 tile shader 与渲染阶段光线追踪（计算阶段光线追踪可用）；长时间满载运行大型 3D 场景或本地大模型时请注意机身散热。[已知问题（英文）](docs/known-issues.md)

## 截图与动图

设备二、`w49-r5u6`、2026-12-06 截取（另注明的除外）。动图采集帧率约 10–12 fps，比屏幕实际 120 Hz 刷新慢。来源与隐私处理见 [docs/media/SOURCES.md](docs/media/SOURCES.md)。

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

启动链为 ABL → BootShim → UEFI → UniXNU 启动菜单 → DarwinBoot → XNU 与原生驱动。可先读[系统架构](docs/architecture.md)、[仓库地图](docs/PROJECT-MAP.md)和[驱动索引](docs/drivers/README.md)。

1. 按 [Mac 构建要求](docs/BUILD.md#主机)准备 Apple 芯片 Mac、完整版 Xcode、Python 3.11+、约 90 GiB 构建空间和独立的备份空间。检出对应标签提交并将 `UNIXNU_RESEARCH` 指向依赖存放目录，在仓库根目录检查主机并拉取锁定依赖：

   ```sh
   bash tooling/repro/check-host.sh
   python3 scripts/fetch-pins.py --dry-run
   python3 scripts/fetch-pins.py
   ```

2. 按[内核与驱动构建说明](docs/building.md)准备自己的 KDK、头文件、`ld-classic` 和 IPSW 输入（可用 `bash tooling/repro/fetch-and-build.sh --dry-run` 预览构建阶段；[Linux 构建流程](docs/linux-build.md)同样支持编译内核和驱动）。
3. 构建 `installer.img` 与离线整包时，内核与 kext 须来自同一次构建，并配合 UEFI 组装清单、已签名的用户空间程序及 `DirectMetal` 驱动包，详见[维护包构建与检查](docs/maintenance-release.md)、[CI 工作流](.github/workflows/build.yml)及[增强包集成说明](docs/directmetal-directinfer.md)。

## 常见问题

<details>
<summary>支持哪些小米平板配置与澎湃系统版本？</summary>

支持全系骁龙 8 至尊版（SM8750）小米平板 8 Pro（`piano`），两台长期实测参考机分别为 16 GB / 512 GB（京东方 BOE 面板）和 24 GB / 1 TB（华星 CSOT 面板）。已完整兼容澎湃 HyperOS `OS3.0.303.0` 与 `OS4.0.5`（含小版本 OTA）、A/B 双槽固件自动提取、256 GB / 512 GB / 1 TB 原厂 64 项 GPT 分区表以及五层 `boot_a` 自动恢复。SM8950 机型不受支持。

</details>

<details>
<summary>为什么发布包只有约 153 MB，比完整 macOS 小得多？</summary>

公开 `.zip` 整包与 `installer.img` 仅包含开源的 Maintenance Linux 安装环境、项目自研驱动与用户态预编译包，不含任何受版权保护的 Apple 系统软件或厂商私有固件。安装时平板会直接从 Apple 官方 CDN 获取 macOS 系统组件，并从本机自带的 Android 分区只读提取所需固件，在本地完成安全组装。

</details>

<details>
<summary>怎样切回澎湃 HyperOS？安装意外中断怎么办？</summary>

如果安装时选择了保留 Android 的双系统/多系统布局，开机在 3 秒启动菜单中点按 **HyperOS**，或用音量键（或键盘套方向键）选中后按电源键（或回车键），即可原生启动安卓；若在维护环境执行「恢复 Android」则会移除 macOS 并清空用户数据。若写盘中途意外断电，请保留原始备份并在改动槽位或分区前先查阅[恢复步骤](docs/INSTALL.md#恢复)与[更多安装问答](docs/FAQ.md)。

</details>

## 问题反馈

- **在平板上（推荐）**：菜单栏点 **`Piano Monitor → 反馈问题`**，选一类、写一句话，再点「提交反馈」。会附上有用的日志，发送前可以先看；序列号、网络名称、地址和用户名会先去掉，不点提交就不会上传，诊断包 30 天后删除。能重现的问题，先点「开始复现录制」，更容易找到原因。
- **安装或更新出错时**：在平板的报错页点「提交反馈」。
- **进不了系统，或想公开讨论**：到 [GitHub Issues](https://github.com/lenzhang/UniXNU-xiaomipad8pro/issues) 写明版本号和操作步骤，附上照片。
- **QQ 交流群**：群号 **1137270852**，用手机 QQ 扫下面的二维码加入。群满后，这里会换成新群。要附日志的问题，请仍用上面的「反馈问题」，不容易漏掉。

<p align="center"><img src="docs/media/qq-group.png" width="260" alt="QQ 群 MacOSonArm 的二维码，群号 1137270852"></p>

## 致谢

特别感谢 **UniXNU** 提供启动框架，感谢 **yzddmr6** / **onepluspad-2pro-macos** 分享驱动和安装器工作，感谢 **sqlsec** / **Snapdragon-Hackintosh** 对骁龙平台运行 macOS 的探索，感谢 **xiaomipad-8pro-mainline** 为本机型的 Linux 移植打下基础，感谢 **Mesa Freedreno / Turnip** 对 Adreno 图形栈的贡献。

感谢 Mu-Silicium、piano-uefi、DarwinBoot、macOS-DroidVM、metal2vulkan、AdrenoMetal，感谢最初编写依赖获取脚本的 SorasakiHinaHusband，以及参与开发、测试和文档工作的**所有上游与社区贡献者**。

[参与贡献](CONTRIBUTING.md) · [报告安全问题](SECURITY.md) · [更新记录](CHANGELOG.md)<br>
提交问题前，请删除设备序列号、网络地址、校准数据和密钥等个人隐私信息。

## 免责声明与许可

本项目为实验软件，不提供担保，使用风险自负。项目独立开发，与 Apple、Qualcomm、小米均无关联，也未获其认可。各商标归相应权利人所有。使用 macOS 须遵守 Apple 的软件许可协议。请勿再分发含 Apple 软件、厂商固件或单机数据的组装镜像。

版权所有 © 2026 Leo Zhang。项目默认采用 [GPL-2.0-or-later](LICENSE)，面向 BSD 许可的 UniXNU/EDK2 代码树的补丁沿用 [BSD-2-Clause-Patent](LICENSES/BSD-2-Clause-Patent.txt)。以文件 SPDX 标识、包内许可和上游声明为准。[第三方声明与许可例外](NOTICE.md)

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
