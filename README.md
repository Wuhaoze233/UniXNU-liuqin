<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# UniXNU-liuqin

**在小米平板 6 Pro（代号 `liuqin`，骁龙 8+ Gen 1 / SM8475，Adreno 730.1）上原生运行 macOS 27.3（`26C5035r`，arm64e）。**

本项目采用独立、锁版本、模块化的主仓架构（路线 A，参照 `yzddmr6/onepluspad-2pro-macos` 的工程规范），面向 **12+512 GB**（同时兼容 `12+256` / `8+256` / `8+128` 与华星/天马双面板）、**HyperOS 3** 底层固件与**云端编译 + 本地 Linux/Windows 实机验证**工作流长期演进。

> 原始 `r103` 历史快照已完整保留于 Git 标签 `legacy/r103-snapshot` 与 `main` 分支。

## 硬件与子系统状态

| 子系统 | 状态 | 说明 |
| --- | :---: | --- |
| **仓库骨架 / 依赖锁定 / CI 门禁** | ✅ 云端验证 | 路线 A 独立主仓，`pins/*.lock.toml` 全锁定，21 项离线主机测试（含 13 组 C/C++ ASAN/UBSAN）与 99 个 XNU 补丁全绿 |
| **板级设备树与 UEFI（12 GB / 8 GB）** | ✅ 云端构建 | `boards/liuqin/liuqin.dts` + `liuqinPkg`（对齐 HyperOS 3）+ `LiuqinBootGuardDxe` Stage 0 菜单插件已编入 12/8 GB `SILICIUM_UEFI.fd` |
| **XNU 内核、全栈驱动与 Prelink 流水线** | ✅ 云端构建 | 零 Xcode 开源 GHCR 容器产出 `kernel.development.arm64e`（23.8 MB）+ **18 个 `arm64e` 驱动归档**（10 本地 + 8 上游核心，49 `.o` / 1,158 符号）+ `prelink.py` 全量校验 |
| **显示与背光（2880×1800 / KTZ8866）** | 🟢 编入 CI | `libLiuqinDisplay.a`（`NativeLegacyDisplay`）+ `libLiuqinDisplayBridge.a`（双 LM `900+900` 零拷贝三缓冲、64×64 硬件光标、HiDPI、60/120/144 Hz、CIE-1931 原生亮度滑块） |
| **GPU（Adreno 730.1 / TurnipMetal）** | 🟢 底座编过 | `libLiuqinGpu.a`（GMU/DCVS/SMMU 4K）+ `libLiuqinTurnipMetal.a`（PM4 Type-7 命令环、2 MiB GMEM 分块、UBWC 4.0、优先级队列与独立进程着色器编译器 IPC）均过 `arm64e` 编译 |
| **触控屏与触控笔（NT36532 SPI4）** | 🟢 代码就绪 | 华星/天马双面板（`touch-fw=0\|1`）、10 点横屏、小米灵感触控笔 2（4096 压感/±60° 倾角/HID `0x1c`/防误触）已编入 `libLiuqinInput.a`（待上机实测） |
| **磁吸键盘盖与软键盘（WN8030 I2C13）** | 🟢 代码就绪 | 已修复 GENI I2C13 初始化/总线恢复，接入 5 指触控板手势（轻点/防误触/双指滚动/三四指手势）与 `userland/osk/` 自动软键盘（待上机实测） |
| **Wi-Fi / 蓝牙（WCN6855 / QCA6490）** | 🟢 代码就绪 | 已升级原生 macOS 27.3 `IO80211Controller`/`airportd`、`bpf_tap_in()`、4 MiB 缓冲池与永久 `BD_ADDR` 并编入 `libLiuqinWirelessBoard.a`（待上机实测） |
| **音频与 IPC 总线（4× CS35L41 + WCD9380）** | 🟢 总线编过 | `libLiuqinIpc.a`（SM8475 IPCC/SMEM v12/GLINK SMEM）+ `libLiuqinAudio.a`（`i2c15`/`i2c17` 4 功放寄存器驱动、0 dB 写总线互锁、GPR/SPF、19.2 MHz 节拍）（待上机联调） |
| **电池 / 67W 快充 / DVFS / 休眠** | 🟢 底座编过 | `libLiuqinPower.a`（ADSP PAS1 `0x9fd00000`、SM8475 PMIC GLINK `BATTMGR`、`IOPMPowerSource`、3 集群 DVFS、`platform-sleep=1`）（待上机联调） |
| **独立分区 / 多系统 / 无损更新** | 🟢 编入 UEFI | `LiuqinBootGuardDxe.efi` Stage 0 触控菜单与 3 次失败回退守卫已编入 UEFI FD；`tools/partition_plan.py` 覆盖 512/256/128 GB 只读 4 KiB GPT 规划 |
| **USB 3.0 / DP 外显 / SLPI / AuthStore** | 🟢 底座编过 | `libLiuqinUsbDp.a`（DWC3+QMP+eUSB2+`FSA4480` DP 1.4 外显）+ `libLiuqinSensorsAuth.a`（SLPI 自动旋转/ALS + `Mac17,11` `AppleAuthStore`）；Iris2/相机待后续 Phase 5 补齐 |

## 仓库目录

| 目录 | 职责 |
| --- | --- |
| `pins/` | 外部源码、macOS 27.3 IPSW、UEFI 树、驱动仓库与构建容器的版本及 SHA-256 锁定 |
| `boards/liuqin/` | 多 SKU 板级定义（`board.toml`）、SM8475 DTSI、`liuqin.dts`、`gop.toml` 与 12/8 GB 内存表源数据 |
| `boot/` | Mu-Silicium `liuqinPkg` UEFI 叠加包、`UniXNUPkg` 启动菜单、Stage 0 `LiuqinBootGuardDxe` DXE 插件与多系统配置模板 |
| `kernel/` | `xnu-12377.121.6` 配置碎片、prelink 锚点与 99 个有序补丁（`base/` + `sm8475/` + `macos/`） |
| `drivers/` | 分层驱动源码：`common/`（SMMU、GENI、IPCC/SMEM/GLINK、WCN 供电、上游补丁）、`soc/`（Adreno 730/TurnipMetal、DPU、AudioReach/CS35L41、PMIC GLINK/DVFS、USB3/DP、SLPI/AuthStore、WCN6855、UFS）、`board/liuqin/`（触控、键盘、背光、按键） |
| `userland/` | 启动 shim 与用户态组件（`osk/` 自动软键盘守护进程、`turnip_metal/` 独立进程着色器编译器 IPC） |
| `tools/` | 统一 CLI（`tools/build`）、Prelink 流水线（`tools/build-support/prelink.py`）、只读分区规划（`tools/partition_plan.py`）、仓内门禁（`tools/check-repo.py`）、跨平台设备检测（`tools/device-info.py`）与 Docker 配方 |
| `tests/` | 21 项离线主机单元测试与静态校验门禁（`tests/host-tests.toml`） |
| `docs/` | 架构设计、硬件规格、开发路线图、云端构建、Prelink 指南与 HyperOS 3 解锁备份指南 |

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
./tools/build partition-plan --sku 512 --macos-gib 192
```

更多细节请参阅 [docs/README.md](docs/README.md)：
- [架构设计](docs/ARCHITECTURE.md)
- [小米平板 6 Pro 硬件参考](docs/HARDWARE.md)
- [6 阶段开发路线图](docs/ROADMAP.md)
- [云端编译与本地协同工作流](docs/CLOUD-BUILD.md)
- [Kernelcache Prelink 与全栈构建指南](docs/PRELINK.md)
- [HyperOS 3 解锁 BL 与安全备份指南](docs/UNLOCK-AND-BACKUP.md)

## 致谢与许可

本项目参考或使用了以下开源社区项目的成果与设计：`UniXNU`、`yzddmr6/onepluspad-2pro-macos`、`yzddmr6/xiaomipad-6pro-mainline`、`verssionhack/UniXNU-liuqin`、`jcs66/UniXNU-liuqin-ipados27`、`document97/UniXNU-liuqin`、`psych2090707/liuqin-fedora`、`Mu-Silicium` 与 Apple 开源 XNU。详见 [NOTICE](NOTICE) 与 [LICENSE](LICENSE)。
