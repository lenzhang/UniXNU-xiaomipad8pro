<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
<!-- Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
Origin: yzddmr6/onepluspad-2pro-macos docs/BUILD.md at 8ba1bacd308cd8c9f370867ffa0f331450a854c4
Piano adaptation. See upstream/NOTICE-full-guide-1227.md and ../LICENSES/BSD-2-Clause-Patent.txt. -->
# 在电脑上准备、安装和恢复 Piano

[English](BUILD.en.md) · [选择操作](INSTALL.md) · [首次安装](#首次安装) · [日常更新](#日常更新) · [中断处理](#中断处理)

以下示例供获授权的操作者在源码根目录**逐条执行，不能整段粘贴**。每次都要替换大写占位符，路径含空格时加引号。`SERIAL` 为 ABL 硬件序列号（身份目录使用小写），`PROFILE` 为本机私有配置的绝对路径。每台机器单独使用一个工作目录。前台终端保持连接，日志私存。每步等待退出状态，计算摘要、下载、组装 APFS、回读及重启期间可能暂时没有输出。

## 主机

使用发布记录中精确提交对应的干净源码，连同提交号、[依赖锁](../unixnu.lock)、[输入清单](../tooling/repro/pins.json)和资源校验值一起保存。每个构建终端都把 `UNIXNU_RESEARCH` 指向同一私有依赖目录。[主机检查](../tooling/repro/check-host.sh)针对 Apple 芯片 Mac、含 macOS 和 iOS SDK 的完整 Xcode、Python 3.11 以上和 Homebrew 工具。构建约需 90 GiB，备份另计。测试过的组合包括 macOS 27.2.1 和 Xcode 27.2。Linux 主机构建尚未贯通。

```sh
bash tooling/repro/check-host.sh
python3 scripts/fetch-pins.py --dry-run
python3 scripts/fetch-pins.py
```

构建前解决 `FAIL`，检查 `WARN`。即使 `0 FAIL` 也要补齐所选阶段需要的 `GAP`。机主处理工具安装和提权提示。准备 platform-tools，确保前台终端能访问 USB 网络。上述检查无需更改安全设置。

| 所需输入 | 来源和核对方式 |
| --- | --- |
| Apple 系统、内核和 SDK | [构建配方](building.md)、[独立内核输入](ci.md#phase-3-standalone-kernel-build)。从 Apple 获取 IPSW 成员和 AEA 密钥。为 `K27_KDK_HEADERS`、`K27_KEXT_HEADERS`、`LD_CLASSIC` 配上可信 SHA-256。每份 `K273_PINS` 使用独立的 `K273_INPUTS`。 |
| RAM 维护系统和 DTB | [配套 Ubuntu 项目](https://github.com/yzddmr6/xiaomipad-8pro-mainline)的 `piano-ubuntu-v1.1.0-boot.zip`，用 `SHA256SUMS.assets` 校验。将 `PIANO_V110` 指向解压目录。[boot-dtb.py](../tooling/repro/boot-dtb.py) 检查维护镜像和 DTB。 |
| 桌面和 Data | [Metal 输入](directmetal-directinfer.md)、匹配的 `K273_BASE_TRUST` 和干净的 `K273_SEED`，核实摘要。更新时逐字节保留原种子及其绑定、信任和 UUID。换种子可能只能看到易失 Data。 |
| 硬件和身份 | 按[逐机资料](install-per-unit.md)准备原厂记录、本机 AVB 密钥和启动配置、Wi-Fi 和蓝牙地址、触摸、传感器、扬声器保护和厂商输入。确认种子所用地区、语言、时区、管理员和登录策略。不可借用其他设备的种子或签名密钥。 |

## 布局

**改分区前**用配套项目的备份流程保存原始 GPT 和系统记录。`CAPTURES` 和 `STOCK` 分别换成私有采集和原厂备份目录。[离线检测](../tooling/repro/detect-unit.py)使用不同模式下的记录。ABL 提供启动变量，Android 提供系统属性和内存，原始 GPT 提供实际扇区数。

```sh
python3 tooling/repro/detect-unit.py --no-device --getvar CAPTURES/getvar-all.txt --getprop CAPTURES/getprop.txt --meminfo CAPTURES/meminfo.txt --gpt-head STOCK/sda-gpt-head.bin --out PROFILE
```

应看到 `verdict: OK`。退出码 2 也可能留下 `REFUSED` 文件。按报错从源头检查序列号、指纹、布局、电量或采集内容。另查活动槽。按逐机资料，用完整头部计算 `stock_gpt.head_sha256`，用六块尾部的最后五个 4 KiB 块计算 `stock_gpt.tail_sha256`。不要用写盘后的读数替换原始值。

[自动分配](../tooling/persist/layout_pad2.py)在可用空间低于 160 GiB 时采用 `full-disk-macos`（Android 加 macOS），其余采用 `triple-os`。默认 ESP 为 2 GiB，尾部至少保留 2 GiB。Android 约占八分之一，按 2 的幂取整，范围为 16–128 GiB。核对计划中的 `macos_data` 池、种子、可选的 `linux_rootfs`、`shared_data` 和 Windows 预留空间。要改容量，使用[显式规格](../tooling/persist/pad2-triple-os.template.json)和规划工具的 `--triple-os`、`--json` 重新生成配置，重新校对全部范围。已有[实录分区表](../tooling/persist/unit_profile.py)保持原样。旧 `size-rule` 的分区名不适用于首次安装。

## RAM 试启动

仅为**还没有身份文件**的机器生成一次身份并备份。将 `PIANO_HW_SERIAL` 设为硬件序列号，确认[构建器](../tooling/k27/build-native-image.sh)传入 `--unit-identity`。缺少文件时可能悄悄沿用旧共用值。

```sh
python3 tooling/identity/gen-unit-identity.py "$HOME/.config/piano/SERIAL/mac-identity.toml"
```

先审阅[构建阶段](../tooling/repro/fetch-and-build.sh)，预演仍会检查主机。确认输入后在本地构建并验证产物。标准 RAM 流程使用 `PIANO_DATA_PERSIST=0`。对照布局确认根分区，旧的分离根卷配方不适用于已装 APFS 池。

验证器需要在 `out/inputs/ubuntu-boot-ram-maintenance.img` 放置同一已校验维护镜像的副本，DTB 提取器只写出 DTB。示例使用标准捆绑 FD 和 ADT。带传感器包时，内存窗口检查改用实际生成的 `piano-k27-addon.adt`。每条路径都应与构建记录相符。

```sh
bash tooling/repro/fetch-and-build.sh --dry-run
bash tooling/repro/fetch-and-build.sh host inputs systemos root
bash tooling/repro/fetch-and-build.sh kernel fd image
bash tooling/repro/fetch-and-build.sh --check
python3 tooling/k27/check-piano-bootargs-kc.py --kc out/k27/kc-k27-native.bin
python3 tooling/adt/check-ram-window.py --adt out/adt/piano-k27.adt --kc out/k27/kc-k27-native.bin --fd out/fd/piano-uefi-A-bundled.fd
python3 tooling/bootimg/verify-ram-images.py out/ram/build-A-bundled.json
```

每条命令应成功退出。核对固定输入、根卷清单、FD、ADT、KC 之间的兼容性和[镜像记录](../tooling/bootimg/verify-ram-images.py)中实际生效的 RAM 参数。下载或摘要失败时检查网络、剩余空间和输入版本，保留失败阶段日志，纠正后重做该阶段再使用产物。

在 [ABL](INSTALL.md#进入引导程序-fastboot) 复核设备，准备获授权的控制台记录。仅对已验证使用易失 Data 的镜像，取得重启同意后分开执行。

```sh
python3 tooling/persist/maint-session.py --serial SERIAL --profile PROFILE abl-check
fastboot -s SERIAL boot out/ram/boot-piano-macos-ram-A-bundled.img
```

观察 DarwinBoot → XNU → `NativeRamBlock` 和选中的根卷。缺匹配根卷时预期会等待，随后按 RAM 测试配置重置。有根卷时检查[桌面](INSTALL.md#首次启动)。交接失败、内存计划异常或意外请求持久写入都应停止并保留控制台记录。新机公开流程到此为止。

## 首次安装

**仅适用于已验证的原厂配置和完整私有套件。** [install-pad2.sh](../tooling/persist/install-pad2.sh) 是维护者分阶段使用的入口，没有全流程预演或自动续装。默认状态目录为 `out/persistent/SERIAL`。把 `PIANO_BACKUP_DIR` 指向独立受保护的存储。全程使用相同配置和输出目录，保留各次 `runs/<time>-<stage>/run.log` 和 `session/`。逐步核对 `DONE` 及实际证据。

1. 在 ABL 运行 `detect`。做 `backup` 时机主需回到具有授权特权 ADB 访问的 Android。[备份工具](../tooling/persist/backup-partitions.sh)读取分区和 GPT。核对 `manifest.json`、`SHA256SUMS.txt`、GPT 摘要及[未备份内容](FAQ.md#备份)。再次运行也要保留最初那份。

```sh
bash tooling/persist/install-pad2.sh -s SERIAL --profile PROFILE detect
bash tooling/persist/install-pad2.sh -s SERIAL --profile PROFILE backup
```

2. 离线 `build` 会取该序列号最新备份，确认实际选中哪一份。准备本机池用 ESP 和 JSON、`boot.json` 和已签选择器、所需池页、区段表和位图。仅按计划放入可选的 `shared-data.img` 和 `root.ext4`。阅读 `pad2-write-plan.txt`，将 `PLAN` 换成生成的 `pad2-write-plan.json` 路径再检查。

```sh
bash tooling/persist/install-pad2.sh -s SERIAL --profile PROFILE build
python3 tooling/persist/write-plan-pad2.py --profile PROFILE --check PLAN
```

[计划检查](../tooling/persist/write-plan-pad2.py)检查布局、ESP 参数和写入边界。即使 `build: PASS` 也可能有 `MISSING`。计划写入项须为 `READY`。对照[现场映射](#检查现场)，确认本机签名、引导器窗口、备份摘要和回退集。**写盘前**展示具体范围、会清空和保留的文件系统，征得机主明确同意。固件、校准、B 槽和 Android 系统分区均应在写入范围外。

3. 从 ABL 执行 `gpt`，它进入 RAM 维护系统，映射、备份、先写 LUN 0 备份 GPT 再写主 GPT，检查后退出。核实回读。`android` 阶段在 ABL 检查缩小后的分区。即使结束消息说已启动，操作者仍须亲自启动一次 Android，看到 `userdata` 重新格式化后的初始设置，再回到 ABL。

```sh
bash tooling/persist/install-pad2.sh -s SERIAL --profile PROFILE gpt
bash tooling/persist/install-pad2.sh -s SERIAL --profile PROFILE android
```

4. 重查 ABL 和已批准的计划。`system` 依次写可选 Linux 根分区、新池（最后写头和位图）、可选共享卷、`boot_a` 和 ESP。选择器先于 ESP 写入以匹配引导器。脚本检查结果并通过维护系统处理成功位缺失。另查实际槽位状态。现场[首次启动](INSTALL.md#首次启动)后回到 ABL 做 `verify`。它执行 `map check` 并打印提示，实际挂载结果仍需核实。维护检查成功后用 `maint-exit` 结束并核对 ABL。

```sh
bash tooling/persist/install-pad2.sh -s SERIAL --profile PROFILE system
bash tooling/persist/install-pad2.sh -s SERIAL --profile PROFILE verify
python3 tooling/persist/maint-session.py --serial SERIAL --profile PROFILE maint-exit
```

## 日常更新

已登记且装好系统的设备按封装发布包说明操作。私下核对现有台账、新 ESP、桌面 ABI、用户态清单、种子、信任和回退版本。使用[主机配对日志](../tooling/persist/pair_journal.py)时，两项产物必须来自同一已验证的 `current` 版本。主机选择版本不会更新平板。

[pad-install.sh](../tooling/w49-ultimate-installer/pad-install.sh) 调用 [pad_install.py](../tooling/w49-ultimate-installer/pad_install.py)。`UNIT` 为与序列号核实过的登记标签，`KIT` 含 `esp.img`、校验值和记录，`LAYER` 含 `deployment.tsv`，`INSTALLED` 为已装构建记录。准备[私有配置](../tooling/w49-ultimate-installer/README.md)。ABL 预检要求 A 槽已成功且可启动，剩余次数至少 3，电压至少 3700 mV。**启动前**展示计划并征得同意，此调用会直接执行，没有预演。只有用户态层未变且匹配时才省去用户态选项。

```sh
bash tooling/w49-ultimate-installer/pad-install.sh --pad UNIT --esp KIT --userland LAYER --expect-record INSTALLED
```

将 `Run folder` 记为 `RUN`。更新器经 macOS 或维护系统比较实机清单，记录 `install-intent.json`，备份并验证 ESP 差量，再验证启动和用户态。出现 `DEPLOYED` 后还需下一次启动。核对 `boot-*/outcome`、`PASS`、`install-complete.json` 中的摘要和[冷启动](INSTALL.md#首次启动)。`PASS-PENDING-LOGIN` 表示会话检查尚未完成，请机主登录后完成所列检查。不要在对话记录中提供密码。

## 检查现场

在 ABL 使用配套状态和 [maint-session.py](../tooling/persist/maint-session.py)。第一条命令即使打印了映射命令也不会发送任何内容，注意 `done (dry run: nothing was sent)` 上方的主机检查失败。第二条会实际启动维护系统，检查存储未挂载，按配置校验两份 GPT，成功后返回 ABL。它会更新本地记录，先征得重启同意。

```sh
python3 tooling/persist/maint-session.py --serial SERIAL --profile PROFILE --dry-run maint-boot map maint-exit
python3 tooling/persist/maint-session.py --serial SERIAL --profile PROFILE maint-boot map maint-exit
```

若已在维护系统，确认会话后用 `maint-attach` 代替 `maint-boot`。`STOPPED`（退出码 3）可能把平板留在维护系统。保留 `HOLD`、日志和备份，确认现场后再决定能否退出或重启。禁止并发写入。

### 看懂停止信息

| 信息或现象 | 如何处理 |
| --- | --- |
| `no base trust bundle` 或 `no Data seed` | 补齐当前构建对应的私有输入，不能拿空文件代替。 |
| `no manifest.json` 或 `the stock sda bins differ` | 备份不完整或配置不符。保留备份，核对序列号和原始 GPT 摘要。备份工具可复核同目录已完成文件，分阶段入口会新建带时间戳的目录。 |
| `install writes are on HOLD` 或 `another maintenance session is active` | 保留现场，与当前会话负责人确认。状态文件为 `session/state.json`。 |
| `Slot A must be current, successful and bootable` | 查看 [A 槽](FAQ.md#a-槽)。充电可以解决低电量拒绝，无法修复槽位。 |
| `Pre-write return could not be verified` | 更新器写入前曾尝试从维护系统返回。看实际启动情况和 `prewrite-return-ssh.log`，断线不能证明已经重启。 |
| `Missing verified ESP write` 或 `Install intent differs from the verified write` | 保留 `esp-install.log`、`esp-install.stdout`、原套件和意图。核对序列号、新旧摘要和实际回读。不要改收据。 |
| `Resume requires the original installer launcher` | 使用原发布包、原绑定和部署目录，不能用通用入口代替发布包命令。 |

维护系统写入前检查恢复来源，写入后刷盘、清理页缓存并比较介质回读。比对失败就停止。主机退出时会关闭传输服务并释放会话锁。平板仍可能需要明确退出维护系统才能回 ABL。

## 中断处理

| 最后证据 | 决策 |
| --- | --- |
| 尚未开始写入 | 解决电源、线缆、权限、配置、空间或输入问题，重新核对计划和目标。 |
| 开始写 GPT 或首次写系统 | 没有通用续装。对照原记录检查两份 GPT、启动分区和 ESP。分区表不完整或写入未经验证时，保持原会话，在重启前请维护者判断。 |
| 日常 ESP 写入开始 | 单有 `ESP_WRITE_STARTED` 不能证明成功。找 `ESP_WRITE_OK` 或已验证的回读及[收据](../tooling/w49-ultimate-installer/pad_resume.py)。版本不明就停止。 |
| 新 ESP 已验证但仍是旧用户态，或延迟启动 | 查原意图、部署和启动身份。批准后按该次运行打印的续做指令操作。GUI 超时本身不能证明系统崩溃。 |
| 候选失败且前版已验证 | 用原 `rollback.json` 或写入器已验证的备份收据。按输出的回退操作执行。缺备份、序列号不符或上次回退未完成就停止。 |

两项操作**二选一**，都会实际执行。使用原 `RUN` 和对应的 `UNIT`，不要附加新套件或用户态层。

```sh
bash tooling/w49-ultimate-installer/pad-install.sh --pad UNIT --resume RUN
```

```sh
bash tooling/w49-ultimate-installer/pad-install.sh --pad UNIT --rollback RUN
```

日常回退记录 `rollback-started.json`，先还原已验证的 ESP，再通过两次启动部署和验证对应用户态。此后不能再续做失败的候选版本。若显示 `Rollback incomplete. ESP restored and tablet parked in ABL fastboot`，请保持停留。找回与备份 ESP 摘要绑定的部署，按原运行目录中记录的提示操作，验证用户态层后才可使用。只有 ESP 回读成功时不要进入日常使用。

核实回退回读、用户态兼容性和 GUI。`ROLLBACK OK, PENDING-LOGIN` 仍需机主登录。如手动[过渡信任](install-esp-v3.md#daily-update-and-rollback)，要在两版均受信任时先恢复旧用户态，再还原 ESP。

首次安装受损时，`rollback` 阶段列出选项。只恢复受影响区域，使用已验证备份。遵守引导器配对检查，旧选择器无法加载新 ESP 时先恢复 ESP。`rollback-store` 清空新池头和位图，`rollback-shared` 清零文件系统元数据，都会使数据无法访问。完整撤销需另行授权，`rollback-gpt` 放在最后，无法找回文件。[回 Android 和恢复出厂](FAQ.md#回-android) · [报告中断](INSTALL.md#恢复)
