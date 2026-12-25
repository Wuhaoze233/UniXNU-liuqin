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
| **音频** | **4× Cirrus Logic CS35L41**（`i2c15@0x880000`: `TL=0x43`/`TR=0x40`；`i2c17@0x888000`: `BR=0x40`/`BL=0x41`）+ **WCD9380** 麦克风（`swr1@0x3210000`/`swr2@0x33b0000`） | 经 `TERTIARY_TDM_RX_0`（48 kHz 4×32-bit，`gpio121..124`）与 `TX_CODEC_DMA_TX_3` 接入 ADSP AudioReach（SMMU `0x1801`）；未加载 `/mnt/vendor/persist` 出厂校准时强制限幅 `-6.0 dB`，校准后硬顶 `0.0 dB` 安全保护 |
| **USB-C / 外显** | Synopsys **DWC3** (`0xa600000`) + QMP 4nm Combo PHY (`0x88e8000`) + `mdss_dp0` (`0xae90000`) + `i2c5@0x994000`（NXP **eUSB2** `0x4f` + **FSA4480** `0x42`） | 经 PMIC GLINK `OWNER_USBC=32779`/`PAN=32780` 支持 USB 3.0 5 Gbps + DisplayPort 1.4 Alt Mode（Pin D 2+2 并发 / Pin C 4-lane 外显），已编入 `libLiuqinUsbDp.a` |
| **电源 / 休眠 / 传感器** | **PMIC GLINK** `BATTMGR`（8600 mAh / 67W）、3 集群 EPSS DVFS（`0x17d91000..3000`）、**SLPI**（`0x88000000+0x1900000`，IPCC client 4） | ADSP PAS1 位于 `0x9fd00000+0x3100000`（49 MiB）；SLPI 自动旋转/ALS 与 `Mac17,11` `AppleAuthStore` 已编入 `libLiuqinSensorsAuth.a`；支持 PSCI `platform-sleep=1` 与五路唤醒源 |
| **视频硬解 / 前后摄像头** | **Iris2 / VPU2**（`0x0aa00000`，`video_mem 0x85700000+0x700000`，PAS9 `vpu20_4v.mbn`）+ **CAMSS/CCI**（`cci0@0xac15000` 后置 **S5KJN1** `0x38E1` @ `0x10`/`csiphy3`；前置 **IMX596** `0x0596` 待实机 DT 补全） | Iris2 支持 HFI v6 与 4K@60 H.264/HEVC-10bit/VP9 + UBWC 4.0（`libLiuqinVideo.a`）；双摄驱动含强制断流下电隐私互锁（`libLiuqinCamera.a`） |
