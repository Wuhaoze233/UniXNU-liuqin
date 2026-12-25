<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# HyperOS 3 解锁 Bootloader 前后准备与安全备份指南（12+512 GB）

> **核心安全原则**：前期开发阶段所有测试镜像均通过 `fastboot boot boot.img` **仅在内存中启动**，重启即可回到原厂 HyperOS 3，不改写任何分区。

## 1. 解锁 Bootloader 之前（现在就能做）

1. **备份个人数据**：小米解锁 Bootloader 会强制清除全部用户数据。
2. **记录精确系统版本并下载同版本原厂线刷包**：
   - 在平板「设置 → 关于平板」记录完整 HyperOS 3 版本号（例如 `OS3.0.x.0.VMYCNXM`），提前下载对应版本的官方 Fastboot 线刷包（`.tgz`），留作救砖与原厂固件提取源。
3. **运行只读硬件采集脚本（Linux 与 Windows 均支持）**：
   - 在平板开启「开发者选项 → USB 调试」，连接电脑并安装 Google `platform-tools`（`adb`、`fastboot`）。
   - 执行：
     ```sh
     python3 tools/device-info.py pre-unlock --save liuqin-pre-unlock.json
     ```
   - 该命令**只读不写**，会自动确认设备代号（`liuqin`）、内存容量、HyperOS 版本，并尝试提前判断屏幕面板批次（华星 CSOT vs 天马 Tianma）。

## 2. 解锁 Bootloader 之后（刷入任何镜像之前）

1. **验证 Fastboot 参数与 512 GB 分区容量**：
   - 平板长按「电源键 + 音量减」进入 Fastboot，连接电脑执行：
     ```sh
     python3 tools/device-info.py fastboot-probe --save liuqin-fastboot.json
     ```
   - 核对输出满足：`product = liuqin`、`socid = 531`、`unlocked = yes`，并记录 `current-slot` 与 `partition-size:userdata`。
2. **妥善备份原厂关键分区**：
   - 保留原厂线刷包中的 `boot.img`、`init_boot.img`、`vendor_boot.img`、`dtbo.img`、`vbmeta.img` 并记录 SHA-256。
   - 后续进入临时 Linux / Recovery 环境后，务必额外备份本机独有的 **`persist` 分区**（包含 Wi-Fi/蓝牙校准和 Phase 2 必需的四扬声器 CS35L41 出厂校准数据，切勿跨机复制或覆盖）。

## 3. 首次测试原则

- 永远先运行纯内存启动：
  ```sh
  fastboot boot boot.img
  ```
- 若启动失败，长按电源键约 10–15 秒强制重启即可恢复原厂 HyperOS 3；如需采集日志，通过 USB-CDC 串口保存日志并传回云端分析。
