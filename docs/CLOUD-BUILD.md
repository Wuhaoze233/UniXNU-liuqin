<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# 云端编译与本地协同指南

本项目面向“**云端完成重编译与门禁校验，本地 Linux/Windows 电脑负责刷机与日志采集**”的协同模式设计。

## 1. GitHub Actions 云端工作流

| 工作流 | 文件 | 功能与产物 |
| --- | --- | --- |
| **离线门禁** | `.github/workflows/pr-check.yml` | 每次 Push/PR 自动运行全部 25 项主机测试（含存储、输入/手势/OSK、Wi-Fi、蓝牙、音频、电源、IPCC/GLINK/CS35L41 总线、显示/Stage 0 DXE、USB3/DP、SLPI/AuthStore、TurnipMetal 内核与编译器守护进程、Iris2 视频、CAMSS 双摄、云端/本地交接与 Prelink 流水线）与 99 个 XNU 补丁实测应用 |
| **构建容器** | `.github/workflows/build-image.yml` | 当 `tools/build-support/Dockerfile` 或 `tools/linux/setup-toolchain.py` 变更时自动构建并推送零 Xcode 开源 XNU `arm64e` 交叉编译容器 `ghcr.io/wuhaoze233/liuqin-macos-build:<sha16>` |
| **UEFI 云编译** | `.github/workflows/build-uefi.yml` | 编译 12 GB 与 8 GB 两个 SKU 的 `SILICIUM_UEFI.fd`（已内置 `UniXNUPkg` 与 `LiuqinBootGuardDxe.efi` Stage 0 菜单插件）及 `liuqin.dtb`，附带 `SHA256SUMS.txt` |
| **内核、驱动与 Prelink 云编译** | `.github/workflows/build-kernel.yml` | 在 GHCR 容器内零 Xcode 交叉编译 `arm64e` XNU `12377.121.6` 独立内核（启用 255 MB 预构建内核缓存，增量编译约 3 分钟）、全部 **20 个 `arm64e` 驱动归档**（12 个本地板级/SoC 归档 + 8 个上游核心驱动归档）并执行 `prelink.py inventory --strict` 与 `verify-macho` 全量校验 |

> 完整的“云端编译 → 本地验证/组装 → 实机 `fastboot boot` → 脱敏回传”双环境协同手册请参阅 [HARDWARE-CHECKLIST-AND-WORKFLOW.md](HARDWARE-CHECKLIST-AND-WORKFLOW.md)；运行时传入 Apple `26C5035r` IPSW 完成最终 prelink 的细节见 [PRELINK.md](PRELINK.md)。

## 2. 本地常用命令（Linux / WSL / Windows Python 3.12+）

```sh
# 1. 检查主机工具
./tools/build preflight

# 2. 重新生成或校验 12 GB / 8 GB UEFI 内存表
./tools/build memory-map --ram-gb 12 --check

# 3. 编译设备树
./tools/build dtb --output out/dtb/liuqin.dtb

# 4. 运行全部 25 项离线门禁（含 17 组 C11/C++17 ASAN/UBSAN 单元测试）
./tools/build test

# 5. 连网校验 XNU 12377.121.6 全部 99 个补丁
./tools/build test --verify-xnu

# 6. 云端/本地协同：校验制品 SHA-256、检查本地固件、生成脱敏回传报告、干跑分区规划
./tools/build handoff verify-artifacts --dir ./downloaded-artifacts
./tools/build handoff check-blobs --blobs-dir ~/liuqin-local-blobs --out blobs-manifest.json
./tools/build handoff pack-report --pre-unlock liuqin-pre-unlock.json --out handoff-report.md
./tools/build prelink inventory --strict
./tools/build partition-plan --sku 512 --macos-gib 192

# 7. 在 GHCR 容器内本地交叉编译 arm64e XNU 与全部 20 个驱动归档
./tools/build kernel
./tools/build drivers
./tools/build prelink compile-core --work-dir /tmp/liuqin-xnu-build --out-dir out/kernel
```
