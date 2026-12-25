<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# 开发路线图（面向小米平板 6 Pro 日用可用水准）

本项目以 `yzddmr6/onepluspad-2pro-macos` 为日用体验标杆，分 6 个阶段推进：

- **Phase 0（当前阶段 — 底座重构与云端可复现构建）**：
  - [x] 迁移至路线 A 独立主仓，保留 `legacy/r103-snapshot`
  - [x] 建立 `pins/*.lock.toml`、`boards/liuqin/`（默认 12+512 GB，兼容 8 GB）、HyperOS 3 `liuqinPkg` UEFI 叠加包
  - [x] 99 个 `xnu-12377.121.6` 补丁实测干净应用
  - [x] 搭建离线主机门禁（`tools/check-repo.py`）与 GitHub Actions 云端 CI（`pr-check`、`build-image`、`build-uefi`、`build-kernel`）
  - [x] 发布包含零 Xcode 开源 XNU `arm64e` 交叉工具链的 GHCR 镜像（`ghcr.io/wuhaoze233/liuqin-macos-build:be01207dc1a6620b`）并跑通 12 GB / 8 GB Mu-Silicium UEFI FD 云端全自动编译
  - [x] 在 GHCR 镜像内验证 XNU `12377.121.6` 独立内核（`23.8 MB` `arm64e`）+ `liuqin` 全量 5 个 C/C++ 驱动归档（23 目标文件）云端零 Xcode 交叉编译并通过缓存加速（`build-kernel` run `51774300217` 100% 变绿）
  - [ ] 待平板解锁 BL 后完成首次纯内存 `fastboot boot` 基线复现
- **Phase 1（核心联网与交互可用 — 源码与云端 `arm64e` 编译全部完成，待解锁 BL 后上机验证）**：
  - [x] **磁吸键盘盖 WN8030（I2C13）驱动根因修复 + C11 ASAN/UBSAN 测试**：补齐 Linux `geni_se_init` 完整初始化、DFS 关闭回退 19.2 MHz XO、`I2C_BUS_CLEAR`/`I2C_STOP_ON_BUS` 总线释放、25 ms 唤醒重试与 100 ms/500 ms 复位恢复，以及 68 字节多报告流解析器（待解锁后上机实测）
  - [x] **NT36532 华星/天马双面板 + 小米灵感触控笔 2 支持 + C++17 ASAN/UBSAN 测试**：`touch-fw=0|1` 双固件选择、弱符号回退、10 点横屏坐标解码，以及 79 字节 SPI4 触控笔帧（4096 级压感、±60° 横屏倾角旋转、悬停、双侧键、硬件防误触与 Report ID `0x1c` USB HID Pen 描述符；待解锁后上机实测）
  - [x] **原生 macOS 27.3 (`26C5035r`) Apple80211 / `airportd` WCN6855 Wi-Fi + C11 ASAN/UBSAN 测试**：`IOClassNameOverride="IO80211Controller"`、`IFNET_SUBFAMILY_WIFI`、完整 `SIOCGA80211`/`SIOCSA80211` 与 `kev_post_msg` 事件、`bpf_tap_in()` 解决 60 s DHCP/ARP 卡死、硬件 RX/TX 校验和卸载、15 s 建链静默防掉线扫描策略与 4 MiB RX/DMA 缓冲池（待解锁后上机实测 `ath11k` 吞吐）
  - [x] **WCN6855 蓝牙配对重启持久化根因修复 + C11 ASAN/UBSAN 测试**：移除会随每次重启漂移的 `/chosen/random-seed` 哈希，改为按出厂 `bt_mac.bin`/`bd_addr.bin` → `wlan_mac.bin+1` → `/chosen/unique-chip-id` → `/chosen/machine-signature` → 固定板级回退顺序解析永久 `BD_ADDR`（待解锁后上机实测键鼠/耳机配对重连）
  - [x] **磁吸键盘盖原生多指触控板手势 + 自动屏幕软键盘（OSK）+ C11/C++17 ASAN/UBSAN 测试**：`Wn8030Trackpad.h` 已接入 `KeyboardCover.cpp`（5 指混合 PTP 重组、250 ms 打字防误触、轻点点击、双指自然滚动/右键、三指调度中心/App Exposé/桌面空间切换、四指启动台/显示桌面），配套 `userland/osk/` 自动软键盘守护进程与 LaunchAgent（待解锁后上机实测）
- **Phase 2（音频、电源、温控与深度休眠 — 协议底座与云端 `arm64e` 驱动归档已完成，待上机联调 ADSP/GLINK 实机总线）**：
  - [x] **4× CS35L41 四扬声器 + WCD9380 麦克风 + ADSP AudioReach 驱动底座（`libLiuqinAudio.a`）**：按实机 DTS 精确建模 `i2c15`/`i2c17` 双总线 4 功放拓扑、`TERTIARY_TDM_RX_0` 与 `TX_CODEC_DMA_TX_3`、未校准 `-6.0 dB` / 校准后硬顶 `0.0 dB` 安全增益保护、GPR v2/SPF 编解码与 19.2 MHz QTimer 零漂移实时缓冲节拍（待解锁后对接实机 GLINK/I2C 与 `/mnt/vendor/persist` 校准文件）
  - [x] **ADSP PAS1 (`0x9fd00000`) + PMIC GLINK 电池/67W 快充 + 3 集群 DVFS + `platform-sleep=1` 驱动底座（`libLiuqinPower.a`）**：实现 SM8475 `BATTMGR` v1/v2 编解码与 `IOPMPowerSource` 发布、PAS1 Hexagon ELF32 边界校验、Silver/Gold/Prime 温控/低电量/开机首分钟降频策略，以及 PSCI 休眠抑制锁与五路唤醒源仲裁（待解锁后对接实机 IPCC/GLINK 与 PSCI 实测）
  - [ ] 实机联调：ADSP GLINK 传输接线、4 扬声器出厂校准与声道极性实测、PMIC GLINK 实机充放电曲线与 `platform-sleep=1` 休眠唤醒稳定性验证
- **Phase 3（图形栈升级与显示打磨）**：
  - 参照 `TurnipMetal` 淘汰 `metal2vulkan`，直接继承 Metal 基类 + 静态链接 Mesa Turnip (Adreno 730 GMEM/UBWC) + 独立进程编译器插件
  - 零拷贝多通道 DPU、硬件光标平面、多档 HiDPI 缩放与原生系统亮度滑块（KTZ8866）
- **Phase 4（独立存储、多系统共存与无损升级）**：
  - 独立 GPT 分区（`macos_esp` + `macos_nvram` + `macos` 稀疏 APFS）与双容器系统盘
  - `BOOT.BIN` 只读项目映像叠加（无损更新）+ Stage 0 触控多系统菜单 + 失败自动回退守卫
  - 评估升级至 macOS 27.3 正式版 `26C62`
- **Phase 5（完整生态补齐）**：
  - `AppleAuthStore`（Apple ID / App Store / iCloud / 推送）
  - USB 3.0 5 Gbps Host/OTG + `FSA4480` DisplayPort Alt Mode 外接显示器
  - SM8475 Iris2 VideoToolbox 硬件视频编解码、前后摄像头（IMX596 / S5KJN1）与 SLPI 自动旋转
