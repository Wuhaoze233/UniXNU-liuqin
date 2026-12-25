<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# 小米平板 6 Pro（`liuqin`）硬件参考规格

硬件参数交叉验证自 `yzddmr6/linux-sm8450-liuqin`、`psych2090707/liuqin-fedora`、HyperOS 3 `uefiplat.cfg`（`OS3.0.7.0.VMYCNXM`）与本仓已验证驱动代码。

## 核心平台与多 SKU 参数

| 项目 | 参数 | 备注 |
| --- | --- | --- |
| SoC | Qualcomm SM8475（骁龙 8+ Gen 1，`cape`） | `socid=531 (0x213)`，8 核：4×A510 (E) + 3×A710 (P) + 1×X2 (P)，MPIDR Aff1 `0x000..0x700` |
| 内存 SKU | **12 GB**（默认目标） / 8 GB | 12 GB 高位 DRAM `0x800000000..0xA80000000`（6.0 GiB 主窗 + ~3.37 GiB outside）；8 GB 结束于 `0x980000000` |
| 存储 SKU | **512 GB**（默认目标） / 256 GB / 128 GB UFS 3.1 | `ufshc@1d84000` + QMP PHY `0x1d80000`；分区表动态读取 |
| 保留内存 | `splash@0xB8000000` (45 MiB)、`ramoops@0xA7000000` (4 MiB)、`UEFI FD@0xA7100000` (3 MiB)、`adsp@0x9FD00000` (49 MiB) | `HYP Reserved` 位于 `0x830000000` (256 MiB) |

## 外设器件清单

| 子系统 | 芯片 / 总线 | 关键地址与注意事项 |
| --- | --- | --- |
| **屏幕与背光** | 11" 1800×2880（横屏 2880×1800）双 DSI DSC LCD + Kinetic **KTZ8866** (`i2c1@0x984000`, `0x11`) | 60/120/144 Hz；两家面板：**华星 CSOT (`0x5973` / `m81_42_02_0b`)** 与 **天马 Tianma (`0x5974` / `m81_36_02_0a`)** |
| **GPU** | **Adreno 730.1** (`0x3d00000`), GMU (`0x3d6a000`, PDC `0xb290000`), GPU SMMU (`0x3da0000`) | 需 `pmap_sync_wimg` 补丁修复高位内存 Write-Combining |
| **触控与触控笔** | **Novatek NT36532** 双级联 SPI4 (`0x990000`, QUP `0x9c0000`, IRQ `gpio21`, SMMU `0x5a3`) | 华星/天马固件混用会左右反转，支持 `touch-fw=0`（华星）/ `touch-fw=1`（天马）、10 点横屏坐标解码，以及小米灵感触控笔 2（79 B 帧、4096 级压感、±60° 倾角、双侧键、硬件防误触、HID Pen `0x1c`） |
| **磁吸键盘盖** | **Nanosic WN8030** (`i2c13@0xa94000`, `0x4c`, `pm8350c_l12`/`l13`, GPIOs 42/46/48/49/50/62/83) | 固定 68 字节多报告流（`0x02`/`0x05`/`0x06`/`0x19`），已补齐 GENI SE 初始化、DFS 回退、总线清除与 `hid-nanosic` 重试/复位恢复 |
| **Wi-Fi / 蓝牙** | **WCN6855 / QCA6490**（PCIe0 `ath11k` + UART20 `0x894000` 3.2 Mbps） | 小米校准 `bd_m81gf.elf`；Wi-Fi SMMU `cb73` SID `0x1c01`；BT SMMU bypass `0x483`；已接入原生 macOS 27.3 Apple80211/`IO80211Controller`、`bpf_tap_in()`、4 MiB RX 缓冲池与永久 `BD_ADDR`（移除 `random-seed` 漂移） |
| **音频** | **4× Cirrus Logic CS35L41** (`0x40..0x43`) + **WCD9380** 麦克风 | 经 SoundWire / LPASS / ADSP AudioReach；需本机 `persist` 扬声器校准与 `0 dB` 增益保护 |
| **USB-C / 外显** | Synopsys **DWC3** + QMP USB 3.0 + NXP eUSB2 (`0x4f`) + UCSI + **FSA4480** (`0x42`) | 硬件支持 USB-C DisplayPort Alt Mode 外接显示器 |
| **影音与传感器** | **Iris2** VPU、后摄 **S5KJN1** + 前摄 **IMX596**、SLPI 加速度计、PMIC GLINK 电池/快充 | ADSP PAS1 固件位于 `0x9fd00000` |
