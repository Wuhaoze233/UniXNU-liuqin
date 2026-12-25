<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# 开发路线图（面向小米平板 6 Pro 日用可用水准）

本项目以 `yzddmr6/onepluspad-2pro-macos` 为日用体验标杆，分 6 个阶段推进：

- **Phase 0（当前阶段 — 底座重构与云端可复现构建）**：
  - [x] 迁移至路线 A 独立主仓，保留 `legacy/r103-snapshot`
  - [x] 建立 `pins/*.lock.toml`、`boards/liuqin/`（默认 12+512 GB，兼容 8 GB）、HyperOS 3 `liuqinPkg` UEFI 叠加包
  - [x] 99 个 `xnu-12377.121.6` 补丁实测干净应用
  - [x] 搭建离线主机门禁（`tools/check-repo.py`）与 GitHub Actions 云端 CI（`pr-check`、`build-image`、`build-uefi`、`build-kernel`）
  - [x] 发布包含零 Xcode 开源 XNU `arm64e` 交叉工具链的 GHCR 镜像（`ghcr.io/wuhaoze233/liuqin-macos-build:be01207dc1a6620b`）并跑通 12 GB / 8 GB Mu-Silicium UEFI FD 云端全自动编译
  - [x] 在 GHCR 镜像内验证 XNU `12377.121.6` 独立内核（`23.8 MB` `arm64e`）+ **20 个全栈 `arm64e` 驱动归档**（12 个板级/SoC 归档 + 8 个上游核心内核驱动归档，53 目标文件 / 1,322 导出符号）+ 含 Stage 0 DXE 的 12/8 GB UEFI FD + 云端/本地脱敏协同工具（`build-kernel` `51824022229`、`build-uefi` `51796962248`、`pr-check` 25/25 全绿）
  - [ ] 待平板解锁 BL 后完成首次纯内存 `fastboot boot` 基线复现（详见 `docs/HARDWARE-CHECKLIST-AND-WORKFLOW.md`）
- **Phase 1（核心联网与交互可用 — 源码与云端 `arm64e` 编译全部完成，待解锁 BL 后上机验证）**：
  - [x] **磁吸键盘盖 WN8030（I2C13）驱动根因修复 + C11 ASAN/UBSAN 测试**：补齐 Linux `geni_se_init` 完整初始化、DFS 关闭回退 19.2 MHz XO、`I2C_BUS_CLEAR`/`I2C_STOP_ON_BUS` 总线释放、25 ms 唤醒重试与 100 ms/500 ms 复位恢复，以及 68 字节多报告流解析器（待解锁后上机实测）
  - [x] **NT36532 华星/天马双面板 + 小米灵感触控笔 2 支持 + C++17 ASAN/UBSAN 测试**：`touch-fw=0|1` 双固件选择、弱符号回退、10 点横屏坐标解码，以及 79 字节 SPI4 触控笔帧（4096 级压感、±60° 横屏倾角旋转、悬停、双侧键、硬件防误触与 Report ID `0x1c` USB HID Pen 描述符；待解锁后上机实测）
  - [x] **原生 macOS 27.3 (`26C5035r`) Apple80211 / `airportd` WCN6855 Wi-Fi + C11 ASAN/UBSAN 测试**：`IOClassNameOverride="IO80211Controller"`、`IFNET_SUBFAMILY_WIFI`、完整 `SIOCGA80211`/`SIOCSA80211` 与 `kev_post_msg` 事件、`bpf_tap_in()` 解决 60 s DHCP/ARP 卡死、硬件 RX/TX 校验和卸载、15 s 建链静默防掉线扫描策略与 4 MiB RX/DMA 缓冲池（待解锁后上机实测 `ath11k` 吞吐）
  - [x] **WCN6855 蓝牙配对重启持久化根因修复 + C11 ASAN/UBSAN 测试**：移除会随每次重启漂移的 `/chosen/random-seed` 哈希，改为按出厂 `bt_mac.bin`/`bd_addr.bin` → `wlan_mac.bin+1` → `/chosen/unique-chip-id` → `/chosen/machine-signature` → 固定板级回退顺序解析永久 `BD_ADDR`（待解锁后上机实测键鼠/耳机配对重连）
  - [x] **磁吸键盘盖原生多指触控板手势 + 自动屏幕软键盘（OSK）+ C11/C++17 ASAN/UBSAN 测试**：`Wn8030Trackpad.h` 已接入 `KeyboardCover.cpp`（5 指混合 PTP 重组、250 ms 打字防误触、轻点点击、双指自然滚动/右键、三指调度中心/App Exposé/桌面空间切换、四指启动台/显示桌面），配套 `userland/osk/` 自动软键盘守护进程与 LaunchAgent（待解锁后上机实测）
- **Phase 2（音频、电源、温控与深度休眠 — 协议底座 + 寄存器级硬件总线层均已编入 `arm64e`，待上机实测）**：
  - [x] **SM8475 寄存器级 IPCC + SMEM v12 + GLINK SMEM 共享内存 IPC 总线（`libLiuqinIpc.a`）**：对齐 `sm8450.dtsi` 实现 `0x0ED18000` IPCC 门铃、`0x80900000+0x200000` SMEM v12 分区表与 `478/479/480` 环形 FIFO 传输，C11 ASAN/UBSAN 端到端回环验证双通道 `PMIC_RTR_ADSP_APPS` 与 `adsp_apps`
  - [x] **4× CS35L41 双总线寄存器驱动 + WCD9380 麦克风 + ADSP AudioReach（`libLiuqinAudio.a`）**：实现 `i2c15`/`i2c17` GENI I2C 32 位大端寄存器读写（按真机芯片手册修正 `AMP_GAIN_CTRL=0x6C04`、`IRQ1_STATUS1..4=0x10010..1C`）、未校准 `-6.0 dB` / 校准后硬顶 `0.0 dB` 写总线级互锁、故障中断零斜坡紧急静音与 19.2 MHz QTimer 零漂移节拍（待解锁后对接 `/mnt/vendor/persist` 实机校准）
  - [x] **ADSP PAS1 (`0x9fd00000`) + PMIC GLINK 电池/67W 快充 + 3 集群 DVFS + `platform-sleep=1`（`libLiuqinPower.a`）**：实现 SM8475 `BATTMGR` v1/v2 编解码与 `IOPMPowerSource` 发布、PAS1 Hexagon ELF32 边界校验、Silver/Gold/Prime 温控/低电量/开机首分钟降频策略，以及 PSCI 休眠抑制锁与五路唤醒源仲裁
  - [ ] 实机联调：ADSP 实机加载与 4 扬声器出厂校准极性实测、PMIC GLINK 实机充放电曲线与 `platform-sleep=1` 休眠唤醒稳定性验证
- **Phase 3（图形栈升级与显示打磨 — DPU 显示流水线 + Adreno 730.1 TurnipMetal 内核与独立编译守护进程已全部落地）**：
  - [x] **零拷贝双 LM 多通道 DPU 流水线 + 64×64 硬件光标 + HiDPI + 原生 KTZ8866 亮度滑块桥接（`libLiuqinDisplayBridge.a` + `libLiuqinDisplay.a`）**：实现 `900+900` 双 LM 跨缝切分、0/90/180/270° 硬件光标、60/120/144 Hz 零拷贝三缓冲换链、5 档 HiDPI 与 257 点 CIE-1931 感知亮度曲线桥接 `IODisplayParameters`
  - [x] **Adreno 730.1 (`0x07030001`) `TurnipMetal` 直连架构与独立进程着色器编译器（`libLiuqinTurnipMetal.a` + `userland/turnip_metal/`）**：实现 A7xx PM4 Type-7 奇偶校验命令环、2 MiB GMEM 分块与 UBWC 4.0 布局计算、优先级直连提交队列与挂起恢复，以及崩溃/超时隔离的 POSIX `AF_UNIX` 编译器守护进程 + 原子落盘 SHA-256 管线缓存（LRU 淘汰与损坏自愈）
  - [ ] 实机联调：对接 Mesa Turnip `libtu_ir3_compiler.dylib` 与真机 WindowServer/Metal 压测
- **Phase 4（独立存储、多系统共存与无损升级 — Stage 0 DXE 已编入 UEFI FD，只读分区规划工具已落地）**：
  - [x] **Stage 0 触控多系统菜单 DXE 插件（`LiuqinBootGuardDxe.efi`）与 `BOOT.BIN` 只读映像校验**：已编入 12 GB / 8 GB `SILICIUM_UEFI.fd`（GUID `7A4E9C12-5D3B-48F1-A62E-8C19B40D73E5`），实现 `UniXNUMenuPlugin` 协议、双副本 UEFI NVRAM `LQBG` 自愈持久化、3 次失败自动回退与 GOP 触控/音量键界面
  - [x] **独立 `macos_esp` + `macos_nvram` + `macos` 4 KiB UFS 干跑分区规划器（`tools/partition_plan.py`）**：严格只读干跑，覆盖 512/256/128 GB SKU，1 MiB 对齐、拒绝触碰全部高通/小米关键分区、自动导出回滚清单与 `DRY_RUN=1` 保护的 `sgdisk` 脚本
  - [ ] 实机验收 Stage 0 触控多系统菜单并评估升级至 macOS 27.3 正式版 `26C62`
- **Phase 5（完整生态补齐 — 全部核心硬件驱动已编入 `arm64e`，等待解锁后逐项实机联调）**：
  - [x] **USB 3.0 5 Gbps Host/OTG + `FSA4480` DisplayPort 1.4 Alt Mode 外接显示器（`libLiuqinUsbDp.a`）**：实现 `DWC3` + QMP 4nm Combo PHY + `i2c5` (`FSA4480@0x42` / NXP `eUSB2@0x4f`) + PMIC GLINK UCSI/ALTMODE（Pin D 2+2 并发与 Pin C 4-lane 外显）
  - [x] **SLPI 自动旋转/ALS 光感 + `Mac17,11` `AppleAuthStore` 持久化身份桥接（`libLiuqinSensorsAuth.a`）**：实现零浮点 QMI/SSC 4 方向滞回旋转（含磁吸键盘强制横屏与平放死区）、ALS 自动亮度曲线，以及基于硬件 `unique-chip-id` 的确定性 Serial/MLB/ROM/UUID 与双副本 `LQAS` 存储
  - [x] **SM8475 Iris2 / VPU2 VideoToolbox 4K 硬件视频编解码（`libLiuqinVideo.a`）**：实现 `iris@0x0AA00000` (PAS9 `vpu20_4v.mbn`) HFI v6 共享队列、NV12/NV12-UBWC/P010/TP10-UBWC 布局与 8 路并发 4K@60 解码 / 4K@30 编码会话 FSM
  - [x] **前后双摄 CAMSS / CCI v2 驱动（`libLiuqinCamera.a`）**：实现 SM8475 CCI v2 16 位主控、实机 DTS 核对的后置 S5KJN1（`0x38E1` @ `cci0_i2c1 0x10` / `csiphy3`）与前置 IMX596（`0x0596`，待实机 DT 补全板级 GPIO 前安全门禁）、RAW10/NV12 帧环及断流强制下电隐私互锁
  - [ ] 实机全链路验收：待平板解锁 BL 并传回实机采集报告后，按 `docs/HARDWARE-CHECKLIST-AND-WORKFLOW.md` 阶段 4 逐项真机闭环联调
