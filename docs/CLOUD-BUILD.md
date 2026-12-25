<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# 云端编译与本地协同指南

本项目面向“**云端完成重编译与门禁校验，本地 Linux/Windows 电脑负责刷机与日志采集**”的协同模式设计。

## 1. GitHub Actions 云端工作流

| 工作流 | 文件 | 功能与产物 |
| --- | --- | --- |
| **离线门禁** | `.github/workflows/pr-check.yml` | 每次 Push/PR 自动运行全部 21 项主机测试（含存储、输入/手势/OSK、Wi-Fi、蓝牙、音频、电源、IPCC/GLINK/CS35L41 总线、显示/Stage 0 DXE、USB3/DP、SLPI/AuthStore、TurnipMetal 与 Prelink 流水线）、锁文件/硬编码路径检查、DTS 编译、内存表校验与 99 个 XNU 补丁实测应用 |
| **构建容器** | `.github/workflows/build-image.yml` | 当 `tools/build-support/Dockerfile` 或 `tools/linux/setup-toolchain.py` 变更时自动构建并推送零 Xcode 开源 XNU `arm64e` 交叉编译容器 `ghcr.io/wuhaoze233/liuqin-macos-build:<sha16>` |
| **UEFI 云编译** | `.github/workflows/build-uefi.yml` | 编译 12 GB 与 8 GB 两个 SKU 的 `SILICIUM_UEFI.fd`（已内置 `UniXNUPkg` 与 `LiuqinBootGuardDxe.efi` Stage 0 菜单插件）及 `liuqin.dtb`，附带 `SHA256SUMS.txt` |
| **内核、驱动与 Prelink 云编译** | `.github/workflows/build-kernel.yml` | 在 GHCR 容器内零 Xcode 交叉编译 `arm64e` XNU `12377.121.6` 独立内核（启用 255 MB 预构建内核缓存，增量编译约 2 分钟）、全部 18 个 `arm64e` 驱动归档（10 个本地板级/SoC 归档 + 8 个上游核心驱动归档）并执行 `prelink.py inventory --strict` 与 `verify-macho` 全量校验 |

> 在 GitHub 仓库的 **Actions** 页面可随时通过 `workflow_dispatch` 手动触发 `build-image`、`build-uefi`（选择 `ram_gb = 12`）或 `build-kernel`。关于运行时传入 Apple `26C5035r` IPSW kernelcache 完成最终 prelink 打包的细节，请参阅 [PRELINK.md](PRELINK.md)。

## 2. 本地常用命令（Linux / WSL / Windows Python 3.12+）

```sh
# 1. 检查主机工具
./tools/build preflight

# 2. 重新生成或校验 12 GB / 8 GB UEFI 内存表
./tools/build memory-map --ram-gb 12 --check

# 3. 编译设备树
./tools/build dtb --output out/dtb/liuqin.dtb

# 4. 运行全部 21 项离线门禁（含 C11/C++17 ASAN/UBSAN 单元测试）
./tools/build test

# 5. 连网校验 XNU 12377.121.6 全部 99 个补丁
./tools/build test --verify-xnu

# 6. Prelink 依赖与跨归档符号契约审计 / 只读 4 KiB UFS 独立分区干跑规划
./tools/build prelink inventory --strict
./tools/build partition-plan --sku 512 --macos-gib 192

# 7. 在 GHCR 容器内本地交叉编译 arm64e XNU 与全部 18 个驱动归档
./tools/build kernel
./tools/build drivers
./tools/build prelink compile-core --work-dir /tmp/liuqin-xnu-build --out-dir out/kernel
```
