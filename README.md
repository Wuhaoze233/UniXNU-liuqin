<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# UniXNU-liuqin

**在小米平板 6 Pro（代号 `liuqin`，骁龙 8+ Gen 1 / SM8475，Adreno 730.1）上原生运行 macOS 27.3（`26C5035r`，arm64e）。**

本项目采用独立、锁版本、模块化的主仓架构（路线 A，参照 `yzddmr6/onepluspad-2pro-macos` 的工程规范），面向 **12+512 GB**（同时兼容 `12+256` / `8+256` / `8+128` 与华星/天马双面板）、**HyperOS 3** 底层固件与**云端编译 + 本地 Linux/Windows 实机验证**工作流长期演进。

> 原始 `r103` 历史快照已完整保留于 Git 标签 `legacy/r103-snapshot` 与 `main` 分支。

## 硬件与子系统状态

| 子系统 | 状态 | 说明 |
| --- | :---: | --- |
| **仓库骨架 / 依赖锁定 / CI 门禁** | ✅ 云端验证 | 路线 A 独立主仓，`pins/*.lock.toml` 全锁定，14 项离线主机测试（含 7 组 C/C++ ASAN/UBSAN）与 99 个 XNU 补丁全绿 |
| **板级设备树与 UEFI（12 GB / 8 GB）** | ✅ 云端构建 | `boards/liuqin/liuqin.dts` + `boot/uefi/.../liuqinPkg`（对齐 HyperOS 3 `OS3.0.7.0.VMYCNXM`），云端产出 12/8 GB `SILICIUM_UEFI.fd` |
| **XNU `12377.121.6` 内核与驱动云编译** | ✅ 云端构建 | 零 Xcode 开源 GHCR 容器产出 `kernel.development.arm64e`（23.8 MB）与 5 个 `arm64e` 驱动归档（23 目标文件，255 MB 缓存加速） |
| **显示 2880×1800 横屏** | ✅ 源码已迁移 | 120 Hz 默认，144/60 Hz 切换，DPU 双缓冲，KTZ8866 背光（Phase 3 升级零拷贝多通道与原生亮度滑块） |
| **GPU（Adreno 730.1 / Metal）** | 🟡 云端编过 | `libLiuqinGpu.a`（GMU / HFI / ZAP / DCVS / SMMU 4K）已通过 `arm64e` 编译；Phase 3 规划升级为 `TurnipMetal` |
| **触控屏与触控笔（NT36532 SPI4）** | 🟢 代码就绪 | 华星/天马双面板（`touch-fw=0\|1`）、10 点横屏、小米灵感触控笔 2（4096 压感/±60° 倾角/HID `0x1c`/防误触）已编入 `libLiuqinInput.a`（待上机实测） |
| **磁吸键盘盖与软键盘（WN8030 I2C13）** | 🟢 代码就绪 | 已修复 GENI I2C13 初始化/总线恢复，接入 5 指触控板手势（轻点/防误触/双指滚动/三四指手势）与 `userland/osk/` 自动软键盘（待上机实测） |
| **Wi-Fi / 蓝牙（WCN6855 / QCA6490）** | 🟢 代码就绪 | 已升级原生 macOS 27.3 `IO80211Controller`/`airportd`、`bpf_tap_in()`、4 MiB 缓冲池与永久 `BD_ADDR` 并编入 `libLiuqinWirelessBoard.a`（待上机实测） |
| **音频（4× CS35L41 + WCD9380）** | 🟡 底座编过 | `libLiuqinAudio.a`（`i2c15`/`i2c17` 双总线拓扑、0 dB 安全保护、GPR/SPF、19.2 MHz RT 节拍）已通过 `arm64e` 编译与 ASAN 测试（待上机联调 GLINK/校准） |
| **电池 / 67W 快充 / DVFS / 休眠** | 🟡 底座编过 | `libLiuqinPower.a`（ADSP PAS1 `0x9fd00000`、SM8475 PMIC GLINK `BATTMGR`、`IOPMPowerSource`、3 集群 DVFS、`platform-sleep=1`）已通过 `arm64e` 编译与 ASAN 测试（待上机联调） |
| **独立分区 / 多系统 / 无损更新** | 📋 Phase 4 | 独立 `macos` + `macos_esp` + `macos_nvram` 分区、Stage 0 引导菜单与只读项目映像 |
| **Apple ID / USB 3.0 OTG / Iris2 / 相机** | 📋 Phase 5 | `AppleAuthStore`、`QcomDwc3` + `FSA4480` DP 外显、Iris2 硬解/硬编、前后摄 |

## 仓库目录

| 目录 | 职责 |
| --- | --- |
| `pins/` | 外部源码、macOS 27.3 IPSW、UEFI 树、驱动仓库与构建容器的版本及 SHA-256 锁定 |
| `boards/liuqin/` | 多 SKU 板级定义（`board.toml`）、SM8475 DTSI、`liuqin.dts`、`gop.toml` 与 12/8 GB 内存表源数据 |
| `boot/` | Mu-Silicium `liuqinPkg` UEFI 叠加包、`UniXNUPkg` 启动菜单与 `unixnu.toml` 模板 |
| `kernel/` | `xnu-12377.121.6` 配置碎片、prelink 锚点与 99 个有序补丁（`base/` + `sm8475/` + `macos/`） |
| `drivers/` | 分层驱动源码：`common/`（SMMU、GENI、WCN 供电、上游补丁）、`soc/`（Adreno 730、DPU、WCN6855、UFS）、`board/liuqin/`（触控、键盘、背光、按键） |
| `userland/` | 启动 shim 与用户态组件（后续容纳 TurnipMetal、OSK、Wi-Fi/BT 服务、状态栏工具） |
| `tools/` | 统一 CLI（`tools/build`）、仓内门禁（`tools/check-repo.py`）、跨平台设备检测脚本（`tools/device-info.py`）及云端 Docker 构建配方 |
| `tests/` | 离线主机单元测试与静态校验门禁（`tests/host-tests.toml`） |
| `docs/` | 架构设计、硬件规格、开发路线图、云端构建与 HyperOS 3 解锁备份指南 |

## 快速开始

### 1. 运行离线门禁测试

```sh
./tools/build preflight
./tools/build test
./tools/build test --verify-xnu   # 同时拉取锁定版本 XNU 并校验全部 99 个补丁
```

### 2. 本地平板准备（Linux / Windows，解锁前即可执行只读检查）

```sh
python3 tools/device-info.py backup-guide
python3 tools/device-info.py pre-unlock --save liuqin-pre-unlock.json
```

更多细节请参阅 [docs/README.md](docs/README.md)：
- [架构设计](docs/ARCHITECTURE.md)
- [小米平板 6 Pro 硬件参考](docs/HARDWARE.md)
- [6 阶段开发路线图](docs/ROADMAP.md)
- [云端编译与本地协同工作流](docs/CLOUD-BUILD.md)
- [HyperOS 3 解锁 BL 与安全备份指南](docs/UNLOCK-AND-BACKUP.md)

## 致谢与许可

本项目参考或使用了以下开源社区项目的成果与设计：`UniXNU`、`yzddmr6/onepluspad-2pro-macos`、`yzddmr6/xiaomipad-6pro-mainline`、`verssionhack/UniXNU-liuqin`、`jcs66/UniXNU-liuqin-ipados27`、`document97/UniXNU-liuqin`、`psych2090707/liuqin-fedora`、`Mu-Silicium` 与 Apple 开源 XNU。详见 [NOTICE](NOTICE) 与 [LICENSE](LICENSE)。
