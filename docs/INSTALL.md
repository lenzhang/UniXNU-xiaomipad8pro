<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
<!-- Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
Origin: yzddmr6/onepluspad-2pro-macos docs/INSTALL.md at 8ba1bacd308cd8c9f370867ffa0f331450a854c4
Piano adaptation. See upstream/NOTICE-full-guide-1227.md and ../LICENSES/BSD-2-Clause-Patent.txt. -->
# Piano 安装、升级与恢复

[English](INSTALL.en.md) · [给助手的操作流程](AGENT-INSTALL.md) · [电脑端步骤](BUILD.md) · [恢复](#恢复)

> [!CAUTION]
> **免责声明与风险提示：刷机有风险，非专业人士谨慎操作！**
> 本项目为实验性开源项目（按“原样”提供，不含任何担保）。解锁引导程序、调整 GPT 分区与刷写引导存在**全盘数据丢失、设备无法启动或丧失保修**等风险，仅供具备 Fastboot 线刷救砖能力的开发者与资深用户操作，因刷机导致的任何损失由操作者自行承担。

**小米平板 8 Pro，`piano`，SM8750，原生 macOS 27.3。** 解锁会清空平板，改分区可能丢失所有系统的数据。**解锁前**先把文件备份到另一台设备。写入中断时直接看[恢复](#恢复)，保留原运行目录。

## 选择操作

| 目的 | 从哪里开始 | 会改变什么 |
| --- | --- | --- |
| 在自己的设备上试机 | [准备](#准备)，然后[在 Mac 上准备 RAM 试启动](BUILD.md#ram-试启动) | 临时载荷使用易失 Data，不会把桌面装进磁盘。 |
| 首次写盘 | 用已验证的逐机套件[现场安装](BUILD.md#首次安装) | 分区缩小 Android 空间，首次启动会重新格式化 `userdata`。新建存储和写入可选文件系统会破坏原内容。 |
| 升级已装系统 | [升级](#升级) | 保留布局、身份和用户 Data。系统组件和受管用户态文件可能改变。 |
| 修复或清空 macOS | [恢复](#恢复) | 先恢复配套的桌面和启动文件。重新初始化会丢失 macOS 账户和文件。当前源码没有通用的保留 Android 和 Linux 的重装命令。 |
| 使用澎湃 OS 或 Ubuntu | [切换系统](#切换系统) | 选择启动目标保留布局。恢复出厂分区是另一项破坏性操作。 |

## 准备

- 对照 [board.toml](../board.toml) 和 ABL 产品名核实机型。[参考配置](../README.md)为澎湃 OS OS3.0.303.0 上的 16 GB / 512 GB 和 24 GB / 1 TB。[检测器](../tooling/repro/detect-unit.py)也识别 OS4.0.5，能识别不代表已实机装通。保留匹配本机地区的固件和 Wi-Fi 数据。
- 以本机 LUN 0 的 4 KiB 块数为准。[布局工具](../tooling/persist/layout_pad2.py)按 128、256、512 GB、1 TB 和 2 TB 分档，小容量布局省去 Linux 和共享区。见[容量选择](BUILD.md#布局)。引导器实测内存。[16 GB](../tooling/adt/fixtures/16g-measured.json) 和 [24 GB](../tooling/adt/fixtures/24g-pad2-measured.json) 有实测记录，[8 GB](../tooling/adt/fixtures/8g-inferred.json) 和 [12 GB](../tooling/adt/fixtures/12g-inferred.json) 为推算。
- 先充好电，使用直连 USB-C 数据线、稳定供电和前台 Mac 终端。电脑控制期间保持连接。机主亲自办理小米解锁并私下输入凭据。准备[逐机资料](install-per-unit.md)、[备份](FAQ.md#备份)和 [Mac 输入](BUILD.md#主机)。即使不启动 Ubuntu，也需要配套 Ubuntu 项目的维护工具。

### 尚不具备（对新用户）

这是源码预览。公开仓库缺少完整的新机打包流程，也不附带[构建说明](BUILD.md#主机)中的私有种子、信任材料、签名材料和本机硬件数据。只有参考机已验证写盘。其他设备公开流程到离线检查为止，输入齐全时可做 RAM 试启动。不能借用其他机器的套件继续。

### 进入引导程序 fastboot

确认没有写入进行时，同时按住电源和音量减，直到出现 fastboot 画面（[Piano 操作说明](../skills/install-piano-macos/SKILL.md)约 15–20 秒）。在 Mac 上读取第一列，每条命令都把 `SERIAL` 换成同一个硬件序列号，注意标准错误输出。

```sh
fastboot devices
fastboot -s SERIAL getvar product
fastboot -s SERIAL getvar is-userspace
fastboot -s SERIAL getvar unlocked
fastboot -s SERIAL getvar current-slot
fastboot -s SERIAL getvar slot-unbootable:a
fastboot -s SERIAL getvar slot-successful:a
fastboot -s SERIAL getvar slot-retry-count:a
fastboot -s SERIAL getvar battery-soc-ok
```

应看到 `piano`、`is-userspace: no`（ABL）、`unlocked: yes`、`current-slot: a`、`slot-unbootable:a: no` 和 `battery-soc-ok: yes`。无设备或身份不明时检查线缆、端口和目标。若处在 fastbootd（`yes`），回到引导程序重新检查。设备锁定时停止写盘准备。另查 [A 槽成功标记和剩余次数](FAQ.md#a-槽)。不要用擦除、强刷、强切槽位或重新上锁消除报错。

## 安装

1. **电脑。** 依次做[主机检查、逐机配置和 RAM 试启动](BUILD.md)。保留旧套件和全部原始备份。RAM 启动等不到尚未安装的根卷只能作为诊断结果。
2. **电脑和机主。** 有合格的首次安装套件时，核对计划中的系统、容量和写入范围，向机主说明将清除的内容并取得明确同意。[逐阶段操作](BUILD.md#首次安装)，包括机主在场的 Android 首次启动。已有 Ubuntu 布局必须使用自己的记录，不能套用原厂分区方案。
3. **平板。** 维护系统在电脑控制下写盘，保持供电直到回读结束。选择器和 ESP 验证后，从磁盘启动 macOS 并[检查结果](#首次启动)。仅预留 Linux 分区不会装好 Ubuntu。

## 首次启动

在**平板**的终端中对照所选构建记录检查系统。[默认输入](../tooling/repro/pins.json)为 27.3 / 26C5035r，另存项目提交号和 ESP 摘要。

```sh
sw_vers
sysctl machdep.piano_boot_guard
```

[日用 ESP](../tooling/persist/build-esp.py) 通常让[启动保护](boot-guard.md)在**清醒时间**满 180 秒时判断。`armed` 表示尚未判断，`healthy` 通常表示 `launchd` 已执行且 CPU 检查通过。失败可能重置回 ABL。定时 RAM 测试可能显示 `deferred`。倒计时结束或保护通过都不能证明桌面可用或升级已提交。

第一次进入桌面时会打开欢迎引导，第二页设置锁屏：画一个解锁手势，再画一次确认；也可以改用 4 到 8 位数字 PIN，或点“以后再说”。设好后自动登录随之关闭，锁屏和重启后都先显示这个页面，Mac 密码仍然可用。选“以后再说”什么都不改变，之后可在 `Piano Monitor` 的“触控锁屏”里设置。之后若在系统设置里更改 Mac 密码，锁屏会提示密码已变更并要求输入一次新密码；再到“触控锁屏”里重新设置手势或 PIN 即可。

核对内存计划、存储池、持久 Data（恢复后为状态 2）、原账户、登录窗口和桌面响应。冷启动后再打开已保存文件，检查触摸、[键盘盖快捷键](FAQ.md#键盘盖)、Wi-Fi、声音、充电及其他已装系统。使用私有种子对应的账户，在本机更改共用的初始密码，删除旧账户前先验证另一个管理员能登录。

## 升级

先核对当前和目标版本、可用空间、电量（不插电需 ≥ 30%）、网络和备份。`v1.2.1`（及 `v1.2.0+` 系列）正式版提供以下升级路径：

1. **`v1.2.0+` 平板端单流程无线一键升级（推荐，如 `v1.2.0 → v1.2.1`）。** 菜单栏 `Piano Monitor` 检测到 GitHub Release 新版后（右上角蓝点 / `有新版本…`），直接点击 **`Piano Monitor → 所有设置 → 更新 → 安装与更新`**（或执行 `sudo piano-update stage-system --restart`）：系统会在当前已联网的 macOS 后台自动自检隐藏 `ESP` 分区（`fsck_msdos -y`）、将升级包预下载并校验进隐藏 `ESP`、原地更新驻留维护环境并写入单次续跑意图，仅重启一次即可离线自动完成内核、驱动与用户态更新并删除暂存包，保留全部用户数据与账号。**注意：** 初版 `v1.0.0` 用户因旧版驻留维护环境存在 UEFI 直启缺 `androidboot.serialno` 的已知缺陷，升级 `v1.2.1` 时请将平板按 **电源键 + 音量下** 进 Fastboot，在电脑运行 `UniXNU-piano-1.2.1-{windows,macos,linux}.zip` 内的 `install.cmd` / `./install.sh`，在触屏点 **「更新到 1.2.1」** 即可一步无损升完并永久修复后续无线 OTA；`v0.2.x` 早期双卷预览版用户首次迁移请选择 **「重装 macOS」**。
2. **图形驱动包（`DirectMetal`）。** 新版驱动随上面的整套升级提供。`sudo piano-update install --pack directmetal --from <目录>` 只装平板启动时已信任的包，其他包会被拒绝且不改动文件；装好后请重启。`v1.3.1` 及更早版本没有这项检查，请勿执行；重启后没有桌面时见[修复方法](directmetal-directinfer.md#no-desktop-after-a-pack)。
3. **局域网发布端一键「重启并更新」（`Restart and Update`）。** 若配合电脑端 `tooling/pipeline/serve` 完成一次 `sudo /usr/local/bin/piano-update setup <UNIT> <URL>` 配对，`Piano Monitor` 面板内会直接出现 **「重启并更新 / Restart and Update」** 按钮；点击确认即自动重启进维护系统下载验签并回桌面（含 180 秒桌面启动保护自动回退，详见[平板自更新](tablet-update.md)）。

| 平板阶段 | 操作 |
| --- | --- |
| 重启前 | 核对显示版本与预期目标。Wi-Fi 未取得地址、发布端不可达或空间不足时先解决问题。异机保留备份。 |
| 重启进入维护系统 | 观察本版本显示的进度。出错时记录最后完成的阶段。写入时不能关机，也不要让电脑更新覆盖当前事务。 |
| 回到桌面 | 检查[首次启动](#首次启动)及更新器结论。待确认版本仍需由已安装的健康检查确认。回到旧版时保留回退集和失败记录。两版均无法启动时按[恢复](#恢复)处理。 |

**从电脑更新（维护者流水线）。** 维护者仍可用配套封装 ESP 与桌面走[已登记设备更新](BUILD.md#日常更新)，仅更新现有池上的 ESP 和受管用户态。跨系统大版本请使用明确支持相应迁移且保留 Data 的发布包；保留数据的升级也要先备份，回退后旧应用可能打不开新版资料库。

改过布局后不要使用 Apple 软件更新或澎湃 OS OTA。Android 更新可能切换活动槽或覆盖启动链。升级、保留数据修复和全新安装要分别决定。

## 切换系统

在[启动菜单](switch-apple-ui.md)里用音量键、键盘套的方向键或直接点按来选已检测到的系统：按键选好后按电源键或回车键确认，点按图标立即启动。「选项」里有安装与修复、重启和关机：「安装与修复」打开平板上的安装器，可以更新或修复并保留数据、只重装 macOS，或回到启动菜单，不需要电脑；它本身不改动任何数据，清空之前会再确认一次。只装了 macOS 的平板平时不显示启动菜单，直接启动 macOS；这时从 `Piano Monitor → 所有设置 → 更新 → 安装与更新` 打开安装器，macOS 连续两次启动失败时菜单会自己出现。键盘套要在 `v1.3.3` 之后的版本安装或更新一次才能用。选择器先于菜单运行。[启动磁盘与启动标记](boot-flag.md)区分仅下一次和永久默认，都不会选择 Android B 槽。从 `v1.3.3` 起，默认设为 HyperOS 时仍先显示启动菜单并预选 HyperOS，3 秒内可改选 macOS；更早版本会直接进 HyperOS，回到 macOS 的办法见[常见问题](FAQ.md#a-槽)。缺少条目时，先核查分区、文件和配置。恢复时不要依赖触摸或键盘：按住「音量减 + 电源」进入 Fastboot 始终可用。

## 恢复

| 情况 | 下一步 |
| --- | --- |
| 卡死、崩溃或没有菜单 | 写入停止后[进入 ABL](#进入引导程序-fastboot)。即使直接进了 Android 也要查 [A 槽](FAQ.md#a-槽)。配套且已知正常的 RAM 载荷优先于磁盘 ESP。 |
| 状态不明、掉电或断线 | 保存最后阶段和日志，先[只读检查](BUILD.md#检查现场)。GPT 不完整、启动组合未知或回读失败时保留匹配备份，交维护者判断。 |
| 新桌面启动失败 | 平板升级先看是否已回到旧版。电脑升级用原目录[续做或回退](BUILD.md#中断处理)。不要用全新安装完成失败的升级。 |
| 需要重装 macOS | 先恢复旧 ESP 和兼容用户态。确需重建 Data 时先导出文件、确认清除，并只用已验证适合本布局的方案。系统正常后再迁回文件。 |
| 回 Android | 优先一次性进入澎湃 OS。需要替换启动链时见[回 Android 与恢复出厂](FAQ.md#回-android)。 |

安装器停在某一页或触摸没有反应时，让平板留在那一页，连着电脑再运行一次 `install.cmd` 或 `./install.sh`，就能取到不含序列号的日志（[做法](FAQ.md#安装器里触摸没有反应)）。取不到日志时，拍一张屏幕的照片就够了：版本和当前步骤写在最下面。

求助时提供源码提交、系统版本、操作路线、最后成功阶段、脱敏报错、保护和槽位状态及回读结果。原日志留在本地。去掉序列号、地址、账户、密钥、校准、私有路径和网络名。不要上传镜像、分区转储或套件。[来源与许可](upstream/NOTICE-full-guide-1227.md)
