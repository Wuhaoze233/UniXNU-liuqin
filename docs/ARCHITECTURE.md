<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# 架构设计（路线 A：独立模块化主仓）

本项目参照 `yzddmr6/onepluspad-2pro-macos` 的工程分层设计，使小米平板 6 Pro（`liuqin`，SM8475）的 macOS 27.3 移植具备**可复现云端编译、多 SKU 参数化、强离线门禁与长期可演进性**。

## 1. 关键设计原则

1. **单一事实源**：
   - 硬件内存表全部来自 `boards/liuqin/memory-map.json`，`MemoryMapLib.c` 由 `tools/build-support/memory_map.py` 自动生成并由 CI 校验零漂移。
   - 外部源码与构建容器全部锁定在 `pins/*.lock.toml`，容器标签严格绑定 `tools/build-support/Dockerfile` 的 SHA-256 前 16 位。
   - 严禁任何本机硬编码路径（`/home/...`、`/media/...`），由 `tests/test_pins_and_hygiene.py` 强制拦截。
2. **合规分离**：
   - 仓库仅包含开源源码、补丁、设备树、配置与 SHA-256 摘要，不提交 Apple 二进制、小米/高通私有固件或编译产物。
   - 云端 CI（GitHub Actions）编译可分发的开源底座（容器、UEFI、DTB、驱动/内核目标文件、离线门禁）；涉及 Apple IPSW 或本机原厂校准的步骤在用户本地组装。
3. **分层驱动组织**：
   - `drivers/common/`：跨子系统公共基础（Apps-SMMU 映射、GENI I2C 传输、WCN6855 供电管理、上游补丁）。
   - `drivers/soc/`：SM8475 芯片级驱动（Adreno 730、DPU 显示、WCN6855 Wi-Fi/BT、UFS 存储、后续 AudioReach/ADSP/DWC3/Iris2）。
   - `drivers/board/liuqin/`：小米平板 6 Pro 板级外设（NT36532 触控、WN8030 磁吸键盘、KTZ8866 背光、实体按键/霍尔、后续触控笔）。

## 2. 启动链演进

- **Phase 0–3（开发调试期，纯内存零破坏）**：
  `fastboot boot boot.img` → Android v4 boot（Mu-Silicium `SILICIUM_UEFI.fd` + `liuqin.dtb` + FAT ramdisk）→ `UniXNUPkg` 菜单 → `DarwinBoot` → `XNU 12377.121.6`（EL1 4 KiB 页表，Gunyah 留在 EL2）→ macOS 27.3（`26C5035r`）桌面。
- **Phase 4（正式产品期，独立分区 + 多系统共存）**：
  原厂 XBL/ABL → `boot_a`（Stage 0 选择器）→ 板级 UEFI → `macos_esp` 触控启动菜单（HyperOS / Linux / macOS）→ `macos` 独立稀疏 APFS 存储 + `macos_nvram` 失败自动回退守卫 + `BOOT.BIN` 内置只读项目映像（无损更新）。
