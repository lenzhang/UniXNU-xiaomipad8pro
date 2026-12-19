简体中文 | [English](draft-step-3.6.79-20261220.en.md)

# 发布说明草案 — Step 3.6.79 候选版，2026-12-20

> **草案：尚未指定公开版本号或标签。** 本文描述源码候选 `aabb30405` 加只含打包工具的 `6b999047d`，不是已经发布的版本。
> 两台参考设备均已安装并验证。设备一 runner **21/0**；设备二 runner 仅因 NPU RAM 辅助脚本锁名问题 HOLD。
> Step 3.6.80 也可能取代本候选。本文不授权发布。
>
> **开发者预览，只发布源码。** 不分发苹果软件、根卷、可直接写盘的镜像、厂商固件或逐机校准数据。写盘安装仍只支持参考设备的
> 布局。请先读[安装说明](../INSTALL.md)，在构建前生成本机身份，并始终先 RAM 启动再考虑写盘。

**基线：** 12 月 7 日当前公开 `main` 顶端（本地对应提交 `480f1678`，比 `v0.2.2` 标签更新） · **macOS：** 27.3
（26C5035r） · **候选：** Step 3.6.79 · **测试硬件：** 两台小米平板 8 Pro 参考设备 · **构建主机：** Apple 芯片 Mac，
准确要求见安装指南。

每项说法都标明**已安装验证**、**平板定向实测**、**仅 RAM**或**仅主机**。单个功能的定向实测不等于双机 Step 79 安装验收通过。
详细证据见 [12 月 20 日结果](../results-20261220.md)。

## 自上次公开源码以来的亮点

- **QuickTime 重新显示视频。** 黑画面回归已修复并在平板上看到图像。AVC/HEVC 硬解仍是核心能力；Safari VP9/AV1 在运行一段时间后的
  失败是另一个已知问题，见下文。
- **更多应用能找到内置摄像头。** 12 月 19/20 日的检查中，Magnifier、Photo Booth 和 FaceTime 都能找到摄像头。这是发现设备与预览的
  证据，不是完整的画质或通话资格验证。
- **桌面与 Apps 网格可用。** 连开多款应用后桌面保持干净，Apps 网格与图标工作。本范围还包含 12 月 7 日以来新的 Core Image、
  IOSurface、计算、WindowServer 与恢复路径。
- **窗口化 OpenGL 可用。** Chess 显示棋盘与全部 32 枚棋子；glwin 在设备一上 14 秒渲染 412 帧，Step 79 安装后 Chess
  复测通过。renderer 名称仍读作 `(null)`。
- **Blender 能启动。** 着色器编译改经 Apple 的 `MTLCompilerService`，避免旧的进程内 LLVM 冲突；3D 视口仍是黑色。
- **Maps 修复真实的溢出问题。** GMEM 溢出后，Vulkan 可见性流会增长，不再让后续帧缺少所需可见性数据。快速缩放相机漂移是另一个
  未决问题。
- **启动画面不再是调试控制台。** 设备一 RAM 与安装冷启动视频显示居中的本机生成 Apple 标志与进度条，无调试文字。
  设备二的 loader 也已通过 RAM 与冷启动 GUI 检查。
- **降低图形提交开销。** 符合条件的 pipelined SYSMEM 渲染通道在引擎与 ABI 限制内共享一个内核 job。设备一实测网格
  render-server jobs/s 从 1,038 降至 168、Weather 从 3,682 降至 529，但温度没有改善。
- **Hexagon NPU 低层调用前进了一步。** 设备二 RAM 与安装后测试通过 rpcmem 分配、FastRPC 映射、dspqueue 操作、
  2.5 MB inline、probe B/校验和及被杀客户端退出。这不是 Core ML 后端；更大的 inline、杀掉客户端后重建队列与 HTP 模型
  运行仍未解决或未证明。
- **逐机身份的构件已经存在。** 私有生成器创建 serial、MLB、ROM、UUID 而不打印；ADT 与 NVRAM 路径传递 serial/MLB/ROM。但强制
  检查不完整，这是**发布阻断项**，不是已完成特性，见下文。

## 本范围还包含的 12 月早期改进

本候选也包含 12 月 17 日 RC1 草案记录的工作：更广的 Direct A830 渲染与恢复、IOSurface pitch/copy-out 兼容、更多 render-native
清屏格式、GPU 故障隔离、计算恢复以及 GPU/CPU 性能工作。它们并不全都是 Step 79 新增且经平板验证的修复。

该草案最后一次基准快照为设备二 Geekbench 7.1 Metal GPU **16443 / 16453**（12 月 17 日），对比 12 月 16 日的 14971；CPU 为
**单核 2604 / 多核 9112**。之后的显示、合批、loader 和 NPU 变化未在该记录中重新跑分。本仓库及发布不含任何 Geekbench 二进制。

## Step 79 验证快照

| 证据 | 结果 |
| --- | --- |
| Step 79 安装验收 | **双机已安装并验证**——设备一 runner 21/0；设备二仅 NPU RAM 辅助脚本锁名问题 HOLD；巡回 34 ok / 2 例外 |
| 启动画面 | **双机通过**——设备一 lead 判定视频；设备二 loader RAM + 安装冷启动 GUI |
| 设备二 NPU | **列出的低层调用 RAM + 安装后通过**——不是 Core ML；剩余失败见下文 |
| QuickTime、摄像头、干净桌面/Apps 网格、Chess、Blender 启动 | **设备一安装通过**——应用巡回 36/36；Blender 存活 40 秒 |
| Step 79 land chain | **主机通过**——engine 166/0/4、bundle-host 240 例、lazy engine、CA 12 场景、render 套件 |
| FastRPC / dspqueue | **主机通过**——内核 3,351,479/0、port 5,527/0、dspqueue 337/0 |
| Blender 编译服务测试 | **记录主机计时抖动**——一次通过；另外两次请求先于 SIGKILL 完成，仅 kill/replacement 计时检查失败 |

准确范围与限制见 [12 月 20 日结果](../results-20261220.md)。[STATUS.zh-CN.md](../STATUS.zh-CN.md) 的旧功能行是历史基线，
除非当前表给出更新结果。

## 已知问题

完整当前清单见 [known-issues.md](../known-issues.md)（英文）。尤其：

- **发布阻断项：逐机身份未强制。** 生成需要手动；构建器接受缺文件并可能保留旧的共享 serial。没有单独的逐机 chip-ID 迁移，
  `IOPlatformUUID` 也仍然共享。
- **Apps 网格与 Weather 仍然发热。** 设备一 Step 79 实测网格 168 render-server jobs/s、Weather 181.1 % CPU；提交率下降，
  但 CPU/GPU 温度没有改善。流畅度与温度是后续版本重点。
- **Weather 粒子未绘制。** 修复在 Step 79 之后。
- **Safari VP9/AV1 硬解在运行一段时间后失败。** 分块解码 arena 修复只有主机测试，计划进入下一内核集合。
- **屏幕软键盘在空桌面上拖动只有 17-22 fps。** 原因未定位。
- **Maps 快速缩放时相机漂移。** Step 79 安装后记录可见性溢出 0、direct-failure 0。
- **Music（FairPlay）不工作。**
- **Blender 的 3D 视口是黑色。** 启动修复不等于视口修复。
- **NPU 尚未接入 Core ML；约 10 MB inline 与杀掉客户端后重建队列失败。** 首次 HTP 库 staging 回读不一致，模型运行也未证明。
- **窗口化 OpenGL 的 renderer 名称读作 `(null)`**，尽管 Chess/glwin 已成功渲染。
- RC1 旧发现若未在 Step 79 重跑，在已知问题清单中明确标为 **NOT-RECHECKED**，不会静默关闭。

[v0.2.0-dp2 已知问题表](v0.2.0-dp2.md#已知问题)只作为旧版历史证据。没有更新平板证据的旧问题不会被称为已修复。

## 逐机身份：安装规则与当前缺口

必须在第一次构建前对选定的硬件设备运行 `tooling/identity/gen-unit-identity.py`。它使用密码学随机源，以 0600 权限独占创建文件，
不覆盖已有身份，也不打印具体值。请把私有备份保存在该设备自己的记录旁。ADT 构建放入 serial、MLB、ROM；平台 stand-in 在启动时把
MLB/ROM 镜像到 NVRAM，日志只给结论。

**仍缺什么：** 安装时并不无条件生成；`build-native-image.sh` 与 release composer 允许缺文件，静态 ADT 回退含共享 serial。生成的
`platform-uuid` 没有被使用：XNU 从 `unique-chip-id` 与 `chip-id` 推导 `IOPlatformUUID`，而默认值共享。修改该输入还会影响钥匙串
包装、NativeAES、蓝牙回退地址与 ECID。发布路径必须拒绝缺失或不匹配的身份，机主也必须决定迁移方案，才能宣称满足逐机要求。
绝不要编造或复制另一台设备的值。

## 构建与安装

1. 阅读[安装说明](../INSTALL.md)与[构建说明](../building.md)。只发布源码的版本仍需要其中列出的四项非公开输入；非参考设备不能
   使用写盘工具，也不能用 Linux 做构建主机。
2. 检出最终指定的发布标签（本草案没有标签），获取固定版本依赖并运行主机检查。
3. 只读识别唯一连接的设备，在构建前生成并保留它的私有身份。确认 ADT 构建确实收到 `--unit-identity`；目前缺文件不会硬失败。
4. 使用自己下载的苹果 IPSW 与本机数据在本地构建。项目不提供苹果或厂商镜像。
5. 先 RAM 启动。写盘仅限支持的参考设备布局，并必须遵循文档中的 dry-run、已验证备份与全区回读。

没有可下载的二进制升级包。参考设备维护包保留各自的回滚材料，但这些私有 kit 与哈希不是发布附件。

## 回滚

- **写盘前：** 保留 Ubuntu 侧完整分区/GPT 备份和本项目逐次写入备份。中断后不要盲目重试同一写入。
- **新系统无法启动：** 等启动守护返回 ABL fastboot，或按文档做硬件恢复。RAM 镜像仍可使用，其载荷优先于磁盘 ESP。
- **参考设备 Step 79 包：** 趁 Step 79 ESP 仍信任新旧两代，先恢复 Data 侧旧用户态；核对旧 staging 校验和及摄像头注册。再运行
  该设备 kit 记录的回滚链，恢复 Step 78 ESP 与匹配的 selector，并做全区回读。先 ESP，后 selector。这套包的回滚只做过 dry-check，
  没有在平板上完整执行。
- **回到 Android：** 按[安装说明「恢复」](../INSTALL.md#恢复)，用配套 Ubuntu 工具只恢复自己的 Android 启动组。绝不使用另一台
  设备的备份或身份。

## 法律

源码采用 GPL-2.0-or-later，例外见 [NOTICE.md](../../NOTICE.md)。不分发 Apple、Qualcomm、小米的软件、固件、密钥与逐机校准。
本项目与这些公司无关联，也未获其认可或赞助。
