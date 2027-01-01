<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
<!-- Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
Origin: yzddmr6/onepluspad-2pro-macos docs/FAQ.md at 8ba1bacd308cd8c9f370867ffa0f331450a854c4
Piano adaptation. See upstream/NOTICE-full-guide-1227.md and ../LICENSES/BSD-2-Clause-Patent.txt. -->
# Piano 安装常见问题

[English](FAQ.en.md) · [安装与恢复](INSTALL.md) · [电脑端步骤](BUILD.md) · [早期桌面记录（英文）](#things-you-will-notice)

## A 槽

**为什么跳过菜单直接进入 Android？** ABL 先选 Android 启动槽，之后 Piano 才能选择系统。组合选择器在 `boot_a`，从 B 启动会绕过它。即使 A 是活动槽，一次性请求、默认澎湃 OS、充电或恢复模式也可能进入 Android。先查[启动标记](boot-flag.md)和 [ABL 变量](INSTALL.md#进入引导程序-fastboot)，再判断是否损坏。

**设了默认 HyperOS 以后回不到 macOS？** `v1.3.2` 及更早版本选「设为默认并重启」后，开机不显示启动菜单，每次都直接进 HyperOS，而 HyperOS 自己改不了这个设置。任选一种办法，都不改动个人数据：

- **更新到 `v1.3.3` 或更新版本（推荐）**：平板关机后按住「音量减 + 电源」进入 Fastboot，连上电脑，运行新版整包里的 `install.cmd` 或 `./install.sh`，在平板上选「更新」。以后开机会先显示启动菜单：预选 HyperOS，3 秒内点按 macOS 图标，或按音量键改选 macOS 再按电源键确认；什么都不做就进 HyperOS。`v1.3.3` 之后的版本还可以用键盘套的方向键和回车键。
- **只回到 macOS**：下载 [`back-to-macos.img`](https://github.com/lenzhang/UniXNU-xiaomipad8pro/releases/download/v1.3.2/back-to-macos.img)，同样进入 Fastboot 并连上电脑，运行 `fastboot boot back-to-macos.img`。平板会自动重启回 macOS，默认系统也改回 macOS。

**安装器说澎湃 OS 在 B 槽？** 官方更新总是装到没在用的那个槽，所以收过更新的平板常在 B 槽，而双系统要求它在 A 槽。安装器此时没有写入任何数据，按下面做：

1. 回到澎湃 OS：错误页有「重启到澎湃 OS」就点它。没有这个按钮时，用电脑在 Fastboot 里运行 `fastboot --set-active=b && fastboot reboot`；若是电脑脚本拦下的，运行 `fastboot reboot` 即可。
2. 在「系统更新」装一次官方更新。任何一次更新都会换到 A 槽；没有新版本时才需要本地刷入完整包。
3. 重启后在桌面亮屏等 5 分钟，再重新运行安装脚本。

只装 macOS 不用换槽：运行 `install.cmd --fix-slot-a` 或 `./install.sh --fix-slot-a`，之后澎湃 OS 无法启动。脚本若说 A 槽里有没完成的更新，先按上面第 1、2 步把更新装完，不要自己切换槽位：那时 A 槽的启动固件可能只写了一半。

| 现象 | 原因与下一步 |
| --- | --- |
| 安装前为 B 槽 | A 槽启动文件可能属于其他 Android 版本，手动切槽不能让内核、厂商启动文件和 Android 系统匹配。请机主按匹配的小米恢复流程取得可启动且受支持的原厂 A 槽，启动一次再核查变量。没有对应流程就停止。 |
| 安装后变为 B、`slot-unbootable:a: yes` 或加载错误 | 保留两槽和最后的收据。不要 OTA、切槽、擦除 `boot_a` 或反复尝试遭拒的 RAM 镜像。与维护者核查启动组合和 GPT。若无法启动 RAM 维护系统，停止写盘操作。 |
| A 可启动但 `slot-successful:a: no` | ABL 可能扣减次数，记录 `slot-retry-count:a`。[abl-check](../tooling/persist/maint-session.py) 会提示缺少成功标记，日常更新要求成功。已验证的维护修复中，`slot-success-crc` 使用保存的 ABL 状态、已映射并备份的启动镜像及已验证的 GPT，为 LUN 4 的 `boot_a` 项设置第 54 位，重算主备校验并回读。回 ABL 复核。此步骤不能修复坏镜像或激活 A 槽。 |

**黑屏怎么办？** [XNU 前的保护](../firmware/selector/bootguard_sdam.h)可在主项失败后选择有效回退项，随后停在 fastboot 或关机以中止循环。[已装 XNU 的保护](boot-guard.md)也可能在早期健康判断失败后重试。崩溃或看门狗复位可能直接回 ABL。两者都不能恢复个人数据。记下最后阶段，按[恢复](INSTALL.md#恢复)操作，不要假定等固定时间就能自愈。

## 安装器里触摸没有反应

不用触摸也能装完：

- **音量键**移动到要选的按钮，**电源键**确认；“开始安装”要按住电源键 2 秒。短按电源键不会关机，也不要按住更久。
- 或者插一个 USB 鼠标（需要转接头时，先拔掉连电脑的线；安装文件已经传完才能拔）。

安装器发现触摸不工作时，每一页右上方都会出现一行提示，末尾的编号说明原因：

| 编号 | 原因 |
| --- | --- |
| T1 | 没有找到触控芯片 |
| T2 | 澎湃 OS 的 `odm` 分区里没有这块屏幕的触控固件，两个槽都没有 |
| T3 | 触控程序一启动就退出，连续三次 |
| T4 | 触控芯片没有任何数据，重新载入固件两次也一样 |
| T5 | 有数据，但认不出手指；屏幕上有水、贴膜或异物时也会这样，先擦干再试 |
| T6 | 系统里没有触摸设备，已有 15 秒 |
| T7 | 开机以来没有收到过一次触摸，而你已经在用按键，或页面已等了一分钟 |

**把日志交给我们**：平板停在安装器页面，连着电脑，再运行一次 `install.cmd`（或 `./install.sh`；只取日志用 `install.cmd --log`）。脚本不会改动平板，只把日志存成旁边的 `installer-log-日期-时间.txt`。日志里没有序列号、网络名、地址、账户和密码。`v1.3.6` 和 `v1.3.7` 的安装器也能取到，内容少一些。正常启动安装器时，脚本在传完文件后也会自动存一份。

## 备份

| 异机保存的内容 | 用途和限制 |
| --- | --- |
| **各系统**个人文件及共享空间 | 解锁、缩小 Android、新建池和恢复出厂都可能丢文件。先从副本打开几个样本。 |
| 不可覆盖的原始 GPT、分区镜像、清单、校验和及已知原厂启动集 | [backup-partitions.sh](../tooling/persist/backup-partitions.sh) 跳过 `userdata` 和整 LUN 节点。它生成的 `android-set` 来自 `boot_b`、`init_boot_b` 和 `vendor_boot_b`。核实来源和本机原厂系统的兼容性。另存原始 A 槽文件。已装选择器的备份不能充当原厂 Android。 |
| 私有身份、AVB 密钥、校准、配置、新旧封装套件、种子、信任、部署和运行目录 | 在这台机器上重现或撤销特定版本。原件另存受保护副本，禁止公开。 |
| 已验证且配套的 Data 和 ESP 备份 | 恢复存储会回到备份时刻，之后的文件要另存。单有 ESP 不能恢复 Data。 |

### 时间机器能备份什么

把**时间机器（Time Machine）**作为额外的 macOS 文件备份。Piano 尚未验证完整备份和恢复。可在可信局域网内尝试 Mac 或 NAS 提供的兼容 SMB 时间机器目标。保存一个不重要的文件，备份后修改，再恢复旧版并比对。另存独立副本。[参考版本](../README.md)的 USB 主机存储不适合作为唯一恢复途径。

macOS 丢失后先恢复能启动的 Piano 系统及匹配的启动链，再尝试用迁移助理迁回账户、应用、设置和文件，或单独恢复文件。时间机器不能重建本系统、ESP、GPT、Android、Linux、固件或逐机签名材料。即使计划保留 Data 也要先备份。

## 回 Android

只启动一次时，可在已配置的[启动磁盘或菜单](switch-apple-ui.md)中选择澎湃 OS。选择器损坏时，[配套切换流程](persistent-boot.md#7-roll-back-least-invasive-first)在 ABL 使用 Ubuntu 发布包的 `tools/piano-switch.py` 替换 A 槽启动集。只用本机已验证匹配的原厂三件套，将当前 macOS 三件套保存为反向回退集。先确认设备、两个集合及机主授权。返回 Piano 要用配套启动集，核查槽位成功标记并冷启动。

恢复出厂是另一项操作，需要原始完整备份和匹配的维护流程。仅恢复分区表不能撤销 Android 的格式化。如无法确定原厂启动集、原始布局或设备身份，保留现场并停止。修改过的机器不能重新上锁。

## 键盘盖

桌面复制用 **Command+C**，粘贴用 **Command+V**。打开并接好小米键盘盖，用键盘显示程序确认哪颗键会点亮 ⌘。标准 HID 映射中它是 GUI（常标 Win），Alt 对应 Option（⌥），Ctrl 对应 Control。先在文本编辑里复制一个词。不要按空格键旁的位置猜测键帽。

如需交换 Command 和 Option，进入系统设置 → 键盘 → 键盘快捷键 → 修饰键。选中已接的键盘盖，记下原分配，更改这两项并测试。撤销时在同一键盘上恢复原设置。若列表中没有键盘盖，打开后重新接好，排查期间用[屏幕键盘](on-screen-keyboard.md)。避免更改所有键盘。

[PianoKeyboard](../package/PianoKeyboard/PianoKeyboard.cpp) 通过触点提供 I2C 键盘（[HID 标识](../package/PianoKeyboard/HidDescriptors.h) `0x1af4:0x504b`，页 1，用途 6）。[Wn8030Piano.h](../package/PianoKeyboard/Wn8030Piano.h) 透传修饰位，可选右 Control 功能键行。此盖拆下后通过蓝牙工作的能力尚未验证。独立蓝牙键盘有自己的映射。固件阶段操作见[切换系统](INSTALL.md#切换系统)。

## 没有键盘怎么打字、怎么截图

手指或手写笔点进文本框，屏幕键盘 `PianoTouchKeyboard` 就升起；锁屏和登录页上它一直在屏幕顶部（触控锁的 PIN 和手势页除外，那里点“使用系统密码”后才有）。用鼠标点文本框不会升起，菜单栏的键盘图标随时可以打开或收起它。横屏时长按右下角的收起键，键盘分成左右两半（方形按键，适合双手拇指），再长按一次合回整条。

同时短按电源键和旁边的音量减键，截取全屏，等于按 ⇧⌘3。

系统自带的辅助功能键盘由你自己决定：桌面在系统设置 → 辅助功能 → 键盘，登录页在它的辅助功能菜单里。

---

<!-- Original Piano FAQ excerpts below retain GPL-2.0-or-later. -->
以下为 2026 年 12 月初的英文桌面与发布记录。安装、支持范围和恢复以[上面的流程](INSTALL.md)为准。

## Things you will notice

**Why does the clock show a date ~12 days in the past after boot?**
The tablet's hardware RTC counter restarted at zero during a full battery drain on November 23, and the boot
dated itself from that stale count plus a fixed offset. Nothing stored the corrected offset when the clock was
set, so every boot since then starts about 12 days early until the network time daemon corrects it roughly a
minute after boot — which is why file timestamps made in that first minute can look wrong. A fix is in the line
(the driver keeps the true offset in a writable PMIC cell and the boot dates from it); it is built but not yet
proven on the tablet.

**Why are `akd`/Apple account services pinning a CPU core?**
Known bug (diagnosed 2026-11-30). When the Wi-Fi transmit ring fills up (128 slots), the driver's refusals reach
Apple's network stack as bare "buffer full" errors with no flow-control advisory, so the stack and its QUIC
retries spin in a tight loop instead of waiting. A clock-step-triggered burst of overdue account work is the
known trigger — which is why it tends to appear right after the wrong-date boot above. Rebooting clears it; the
real fix (making a full ring backpressure the sender) is not implemented yet.

**Why is my Wi-Fi slow?**
Connecting works, but the link currently caps at 20 MHz width on modern routers regardless of the configured
mode (verified 2026-12-01). Also, reaching other machines on your LAN requires granting the app access under
Settings ▸ Privacy & Security ▸ Local Network — that is a normal macOS prompt behaving normally on this port.

**Why does the GPU feel slow after sleep or heavy load?**
Two known issues (both verified 2026-12-01): after the GPU runs hot it can latch at a low 342 MHz until reboot,
and after a long sleep it can stay capped near 342 MHz until reboot. Guards for both are installed but their
on-tablet checks have not run yet. Rebooting clears either state.

**Sleep seems broken?**
Partially. Use `pmset -b relative wake N` for battery sleep; closing the lid does not sleep yet, and after the
display sleeps the panel can wake grey until reboot (2026-11-30). Idle drain is higher than it should be (~1,100
wake-ups/s, 2026-12-01).

**Why won't VLC / Blender / Telegram / Zoom / IINA run?**
Each has a known, separate cause on this port — the missing OpenGL/CGL surface for VLC, a Metal crash for
Blender, refused Metal libraries for Telegram/Zoom, and a stall for IINA (all verified 2026-11-30). Built-in
apps, Safari, Chrome and Edge largely work; Chromium-family helpers can crash because they assume 16 KiB memory
pages and this kernel uses 4 KiB.

**Charging behaves oddly sometimes?**
Plug-in and charging work, with three known edge cases (all verified 2026-12-01): the battery can sit at
"AC attached; not charging" after unplugging, the 67 W fast charger can fail under load, and some chargers never
negotiate USB-PD at all. The old 80 % charge cap was retired — the battery charges to full now.

**The IR blaster doesn't send anything?**
Correct as of 2026-12-01. The receive driver comes up clean and reports ready, but an actual reception has not
been captured on hardware yet; transmit does nothing — its fix is in the release-candidate build, which is not
yet installed on the reference unit.

## Release mechanics

**What exactly is in the release?**
Sources and recipes for everything, CI-built kernel and kext binaries (our own code only), SHA-256 manifests,
and the agent install guide. The 20.9 GB macOS root image, the kernel collection and the firmware (FD) are
always built on your side from your own IPSW. Release assets come only from the clean CI build
([ci.md](ci.md)).

**What do the developers run daily?**
Both tablets run `w49-r5u6` (2026-12-06), the v0.2.0-dp2 reference build. It is the round-5 kernel with the GPU
temperature-sensor fix, the microphone fix and a new userland. What was checked on it is at the top of [STATUS.md](STATUS.md)
and in the [release notes](release-notes/v0.2.0-dp2.en.md).

**How do I report or check a problem?**
Start with [known-issues.md](known-issues.md) and the [release notes](release-notes/v0.2.0-dp2.en.md) — if it is listed,
it is known. Otherwise open an issue with the issue form (release tag, build host, the step of
[INSTALL.en.md](INSTALL.en.md), the exact command and the console capture). Remove your serial number, MAC
addresses, calibration files and keys before posting.

**What licence?**
Our code is GPL-2.0-or-later (a root `LICENSE` and `NOTICE.md` ship with the release) — a strong copyleft: distributing
a modified version means publishing its corresponding source. Third-party parts keep their own licences, and the
exceptions listed in `NOTICE.md` (our patch series for the BSD-licensed UniXNU/EDK2 trees, the vendored parts) keep
theirs; Apple's payloads and vendor firmware are never distributed — you fetch those yourself.
