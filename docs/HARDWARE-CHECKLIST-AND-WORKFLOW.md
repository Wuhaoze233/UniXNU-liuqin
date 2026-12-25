<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# 云端-本地协同硬件联调与安全作业手册（小米平板 6 Pro `liuqin` / 12+512 GB）

本手册面向 **小米平板 6 Pro（`liuqin` / `23046RP50C`，Qualcomm SM8475，12+512 GB，HyperOS 3，磁吸键盘盖 WN8030，灵感触控笔 2）** 的完整软硬件协同开发流程，打通 **云端开发环境（Cloud Devbox + GitHub Actions）** 与 **本地 Linux / Windows 主机 + 真机平板** 的零泄漏、零破坏、可复现联调闭环。

> **三条铁律（贯穿全流程）**
> 1. **纯内存试启优先**：Phase 0–3 全部实机联调仅使用 `fastboot boot boot.img` 在内存中启动，**严禁**在稳定前执行 `fastboot flash` 或改写 UFS 分区表；长按电源键 10–15 秒即可无损回到原厂 HyperOS 3。
> 2. **合规与隐私强隔离**：Apple IPSW / `kernelcache.release.mac17j`、高通/小米私有固件及本机 `persist` / `fsg` / `fsc` / `modemst1` / `modemst2` / `wlan_mac.bin` / `bt_mac.bin` / CS35L41 功放校准 **100% 留存本地主机**，严禁提交 Git 或上传至任何云端会话。
> 3. **脱敏后再回传云端**：任何硬件档案、固件元数据清单与串口/`ramoops` 日志在反馈给云端智能体之前，必须经由 [`tools/handoff_pack.py`](../tools/handoff_pack.py) 执行二次校验与自动脱敏。

---

## 1. 云端与本地双环境协同架构

### 1.1 双环境闭环工作流

```mermaid
flowchart LR
    subgraph CLOUD["云端环境：Cloud Devbox + GitHub Actions"]
        C1["开源源码与补丁迭代\nXNU 12377.121.6 (99 补丁)\n20 个 arm64e 驱动归档"]
        C2["离线与补丁门禁 (pr-check)\n25 项 ASAN/UBSAN 主机测试\nDTS / 内存表 / 符号契约校验"]
        C3["云端交叉编译产出\nliuqin-uefi-12gb (SILICIUM_UEFI.fd + LiuqinBootGuardDxe)\nliuqin-kernel-and-drivers-arm64e (20 个 .a + XNU)\n附带 SHA256SUMS.txt"]
        C1 --> C2 --> C3
    end

    subgraph LOCAL["本地环境：Linux / Windows 主机 + 小米平板 6 Pro (12+512 GB)"]
        L1["本地只读采集\ntools/device-info.py\n(pre-unlock / fastboot-probe)"]
        L2["制品校验与本地组装\ntools/handoff_pack.py verify-artifacts\n本地持有 Apple 26C5035r IPSW\n+ ~/liuqin-local-blobs/ 私有固件与校准\ntools/build-support/prelink.py prelink"]
        L3["真机纯内存联调\nfastboot boot boot.img\nUSB-CDC 串口 + ramoops 日志采集\n(失败长按电源 10-15s 秒回 HyperOS 3)"]
        L4["本地脱敏打包\ntools/handoff_pack.py check-blobs\ntools/handoff_pack.py pack-report\n(拦截二进制/persist，抹除 MAC/IMEI/SN/PSK)"]
        L1 --> L2 --> L3 --> L4
    end

    C3 -- "下载公开开源 CI 制品\n(零 Apple / 小米私有二进制)" --> L2
    L4 -- "仅回传脱敏 Markdown / JSON\n(硬件参数 + 元数据清单 + LQ103 日志)" --> C1
```

**分工说明：**
- **云端（Cloud Devbox + GitHub Actions）负责所有重编译与静态/动态门禁**：
  - 维护 `xnu-12377.121.6`（99 个补丁）与全部 **20 个 `arm64e` 静态归档**（12 个板级/SoC 归档含输入/GPU/无线/IPC/音频/电源/显示桥接/USB-DP/SLPI-AuthStore/TurnipMetal/Iris2 视频/双摄 CAMSS + 8 个上游核心内核驱动归档）。
  - 编译 **12 GB / 8 GB `SILICIUM_UEFI.fd`**（产物文件 `SILICIUM_UEFI-liuqin-12gb.fd` / `SILICIUM_UEFI-liuqin-8gb.fd`，已内置 `UniXNUPkg` 与 Stage 0 触控菜单 `LiuqinBootGuardDxe.efi`）及 `liuqin.dtb`。
  - 自动运行全部 **25 项离线 ASAN/UBSAN 主机测试与补丁门禁**，并根据本地回传的脱敏 `LQ103` 日志快速定位与修复 C/C++ 驱动缺陷。
- **本地（Linux / Windows 主机 + 真机平板）负责实机采集、私密组装与安全验证**：
  - 运行 `tools/device-info.py` 探测设备型号、内存 SKU、槽位与面板供应商。
  - 下载并校验 CI 制品 `SHA256SUMS.txt`，在本地结合 Apple `26C5035r` IPSW 与本机提取的小米固件/校准完成最终组装。
  - 执行非破坏性 `fastboot boot`，通过 USB-CDC 串口 / `ramoops` 采集启动日志，并使用 `tools/handoff_pack.py pack-report` 生成可安全贴入云端对话或 GitHub Issue 的脱敏报告。

### 1.2 数据边界、隐私与合规隔离表

| 数据类别 | 具体文件 / 字段示例 | 允许进入 Git / 云端对话？ | 存储位置与处理规则 |
| --- | --- | --- | --- |
| **开源代码与构建配方** | `drivers/`、`kernel/patches/`、`boot/`、`pins/*.lock.toml`、`docs/` | **允许（Git 主仓）** | 仅提交开源代码、补丁与上游 SHA-256 摘要 |
| **脱敏硬件画像 JSON** | `pack-report` 清洗后的 `liuqin-pre-unlock.json`、`liuqin-fastboot.json` | **允许（云端对话 / Issue）** | 保留 `liuqin`、`socid=531`、12 GB / 512 GB、CSOT/Tianma 面板信息；自动剔除序列号与本机路径 |
| **固件完整性元数据清单** | `tools/handoff_pack.py check-blobs --out manifest.json` | **允许（云端对话 / Issue）** | 仅含相对文件名、字节数与 SHA-256，**不含任何二进制字节或绝对路径** |
| **脱敏串口 / `ramoops` 日志** | `tools/handoff_pack.py pack-report` 生成的 `REPORT.md` / `REPORT.json` | **允许（云端对话 / Issue）** | 保留 `LQ103 ...`、Panic 堆栈、寄存器诊断；自动抹除 MAC、IMEI、SN、Wi-Fi 密码与标记 IP |
| **每机唯一射频/加密/校准分区** | `persist`、`persistbak`、`fsg`、`fsc`、`modemst1`、`modemst2` | **严禁上传 / 严禁入库** | 100% 本地双份离线冷备份（本机硬盘 + 加密移动存储），切勿跨机复制 |
| **每机唯一 MAC 与功放校准** | `wlan_mac.bin`、`bt_mac.bin`、`bd_addr.bin`、`/mnt/vendor/persist/audio/`（CS35L41 `cs35l41_cal*`/`crus_cal*`） | **严禁上传 / 严禁入库** | 仅存放在仓库外的本地专用目录（如 `~/liuqin-local-blobs/`） |
| **小米 / 高通私有固件** | `bd_m81gf.elf`、`amss.bin`、`m3.bin`、`hpbtfw*.tlv`、`hpnv*`、`novatek_nt36532_*.bin`、`adsp.mdt`/`adsp.b*`/`adsp.mbn`、`slpi.mbn`、`vpu20_4v.mbn` | **严禁上传 / 严禁入库** | 仅存放在本地专用目录，仓库 `.gitignore` 已拦截 `.bin`/`.mbn`/`.img`/`.fw` 等后缀 |
| **Apple 专有镜像** | `UniversalMac_27.3_26C5035r_Restore.ipsw`、`kernelcache.release.mac17j`、APFS OS / Cryptex 镜像 | **严禁上传 / 严禁入库** | 仅在用户本地下载并校验 `pins/apple.lock.toml` SHA-256，本地运行 `prelink.py prelink` |
| **个人隐私与账号凭据** | 15 位 IMEI、设备序列号（`ro.serialno` / `unique-chip-id`）、Wi-Fi PSK/密码、小米账号、家庭公私网 IP | **严禁上传 / 严禁入库** | `handoff_pack.py pack-report` 默认强制脱敏；提交前仍建议人工复核一次 |

---

## 2. 硬件与本地电脑环境准备清单（12+512 GB / HyperOS 3 / 磁吸键盘 / 灵感触控笔 2）

### 2.1 硬件与配件检查表

- [ ] **目标平板**：小米平板 6 Pro（`liuqin` / `23046RP50C`，12 GB RAM + 512 GB UFS 3.1，HyperOS 3 国行 `VMYCNXM`），**联调前电量保持 ≥ 60%**。
- [ ] **USB-C 3.0 5 Gbps（或更高）高速数据线**：务必使用明确支持数据传输的 USB 3.0/3.2 线缆，直连电脑主板后置 USB 口；**禁止**使用仅充电线或不稳定前置延长 HUB，避免 `fastboot boot` 传输中断或 USB-CDC 串口丢包。
- [ ] **USB-C 扩展坞（PD 供电 + USB-A + DisplayPort 1.4 Alt Mode）**：用于 Phase 5 USB 3.0 5 Gbps Host/OTG 与 `FSA4480` 外接显示器验证，同时支持边调试边供电。
- [ ] **备用有线 USB 键盘 / 鼠标（可选但强烈推荐）**：若首次启动阶段 WN8030 磁吸键盘或 NT36532 触控参数需要微调，可通过 USB-C 扩展坞接有线键鼠作为保底输入通道。
- [ ] **小米平板 6 Pro 官方磁吸键盘盖（Nanosic WN8030，`i2c13@0xa94000`）**：保持金属触点清洁，联调 Phase 1 键盘输入、多指触控板手势与霍尔合盖（Hall Lid / Tablet Mode）。
- [ ] **小米灵感触控笔 2（已充满电）**：用于 Phase 1 验证 NT36532 SPI4 79 字节触控笔帧（4096 级压感、±60° 倾角、悬停、双侧键与防误触）。
- [ ] **离线备份介质**：本地电脑预留至少 **40 GB** 可用空间（用于原厂 Fastboot 线刷包、Apple 27.3 IPSW、CI 制品与本机关键分区双备份），另备 U 盘/移动硬盘一份冷存 `persist` 等保命备份。

### 2.2 Linux 本地主机配置（Ubuntu / Arch / Fedora）

1. **安装基础工具（`platform-tools`、`python3` ≥ 3.12、`git`、`minicom`/`screen`）**：
   ```bash
   # Ubuntu / Debian (推荐 24.04+)
   sudo apt-get update
   sudo apt-get install -y android-sdk-platform-tools python3 git unzip minicom screen curl

   # Arch Linux
   sudo pacman -S --needed android-tools python git unzip minicom screen curl

   # Fedora
   sudo dnf install -y android-tools python3 git unzip minicom screen curl
   ```
   > 可选：安装 GitHub CLI（`gh`）便于命令行直接下载 GitHub Actions 制品；如使用仓库内预编译/检查脚本，可运行 `./tools/build preflight` 确认主机环境。

2. **配置 Google (`18d1`) 与小米 (`2717`) USB `udev` 规则与串口权限**：
   ```bash
   sudo tee /etc/udev/rules.d/51-liuqin-android.rules >/dev/null <<'EOF'
   # Google Fastboot / ADB / USB-CDC
   SUBSYSTEM=="usb", ATTR{idVendor}=="18d1", MODE="0666", GROUP="plugdev", TAG+="uaccess"
   # Xiaomi ADB / Fastboot / Diag
   SUBSYSTEM=="usb", ATTR{idVendor}=="2717", MODE="0666", GROUP="plugdev", TAG+="uaccess"
   # Qualcomm EDL / Serial (只读识别用)
   SUBSYSTEM=="usb", ATTR{idVendor}=="05c6", MODE="0666", GROUP="plugdev", TAG+="uaccess"
   EOF

   sudo udevadm control --reload-rules
   sudo udevadm trigger

   # 将当前用户加入串口访问组（Ubuntu/Debian/Fedora 用 dialout，Arch 用 uucp）
   sudo usermod -aG dialout "$USER" 2>/dev/null || sudo usermod -aG uucp "$USER"
   # 重新登录终端或执行 newgrp dialout / newgrp uucp 后生效
   ```

3. **验证环境**：
   ```bash
   python3 --version   # 需 >= 3.12
   adb version
   fastboot --version
   ```

### 2.3 Windows 10 / 11 本地主机配置

1. **安装 Google `platform-tools` 并加入 `PATH`**：
   - 从 Android 官网下载最新 Windows 版 `platform-tools`，解压至无空格路径（例如 `C:\tools\platform-tools`）。
   - 将 `C:\tools\platform-tools` 添加到系统环境变量 `PATH`，重启 PowerShell 验证 `adb version` 与 `fastboot --version`。
2. **安装小米 / Google Fastboot USB 驱动**：
   - 正常解锁与 Fastboot 通信建议安装官方 **Mi Unlock（内置 Xiaomi USB Driver）** 或 **Google USB Driver**。
   - 平板进入 Fastboot（长按「电源键 + 音量减」）连电脑后，打开 **设备管理器（Device Manager）**：
     - 正常应显示 `Android Device -> Android Bootloader Interface`；
     - 若出现黄色感叹号 `Android` 设备，右键 →「更新驱动程序」→「浏览我的电脑」→「让我从计算机上的可用驱动程序列表中选取」→ 选择 `Android Bootloader Interface`。
   - 终端验证：`fastboot devices` 必须稳定显示设备序列号与 `fastboot` 状态。
3. **安装 Python 3.12+、Git 与串口终端**：
   - 安装 Python 3.12+（勾选 `Add python.exe to PATH`）与 Git for Windows。
   - 哈希校验可直接使用 PowerShell 内置 `Get-FileHash -Algorithm SHA256 <文件路径>`（或本项目 `python tools\handoff_pack.py verify-artifacts`）。
   - 串口日志采集推荐安装 **PuTTY** 或 **Tera Term**，平板启动进入 USB-CDC 后在「设备管理器 → 端口 (COM 和 LPT)」查看对应 `COMx` 端口号。

---

## 3. 阶段 1：解锁 BL 前只读准备（零风险，立即可做）

本阶段**不写入平板任何数据、无需解锁 Bootloader**，可在等待小米解锁冷却期之前立即完成。

### 3.1 备份个人数据与记录精确 HyperOS 3 版本

1. **完整备份个人数据**：小米解锁 Bootloader 会**强制清空 `userdata`**，请提前备份照片、笔记、微信/应用数据及文档到电脑或云端。
2. **记录精确系统版本号**：在平板「设置 → 关于平板」完整抄录 HyperOS 3 版本号（例如 `OS3.0.7.0.VMYCNXM` 或更高 `OS3.0.x.0.VMYCNXM`）。
3. **下载完全同版本的官方 Fastboot 线刷包（`.tgz`）**：
   - 必须匹配代号 `liuqin` 与当前精确版本号 `OS3.0.x.0.VMYCNXM`，保存到本地备份目录并计算 SHA-256。
   - 该 `.tgz` 既是日后误操作时的**官方救砖底包**，也是提取原厂 `boot.img`、`init_boot.img`、`vendor_boot.img`、`dtbo.img`、`vbmeta.img` 与部分公开固件的基础来源。

### 3.2 预下载 Apple macOS 27.3（`26C5035r`）Restore IPSW（100% 留存本地）

依据仓库锁定清单 [`pins/apple.lock.toml`](../pins/apple.lock.toml)，当前目标镜像为 **macOS 27.3 (`26C5035r`, `Mac17,11` / `k114cap`)**：

- **官方 Apple CDN 下载链接**：
  `https://updates.cdn-apple.com/2026FallSeed/53df7654-4865-4259-8dae-30177b76f104/UniversalMac_27.3_26C5035r_Restore.ipsw`
- **IPSW 内目标成员**：`kernelcache.release.mac17j`
- **解压后必须严格匹配的 SHA-256**（由 `tools/build-support/prelink.py` 强校验，失配即拒绝产出）：
  `d1003b5143ffd88439b4d45b6017f587171cfe6855660bed05370a2ea5db9fe9`
- **配套卷哈希参考（来自 `pins/apple.lock.toml`）**：
  - OS 卷（`84581E99-85BE-4957-AC53-2947E887B3E4`）：`40d8282eb8650da9b4d7437a981764c48d47ee4bdc5b8b362248f25ecbce0e70`
  - SystemOS 卷（`6678E466-2F88-4C56-9408-DC7361BAA0BA`）：`14330ed990fe7022114b10718f4defe3049d49b6e5d52fd3ac71a487541cd1f3`
  - App 卷（`F2AEA010-C8EB-4AF8-92A9-4B90781CD668`）：`797bb1e07e354e80e75d3be2658d8f586b343dbdc05cb93cb880e772ab0d23d1`

将 IPSW 保存到**仓库外**的本地目录（例如 Linux `~/liuqin-apple-26C5035r/` 或 Windows `C:\liuqin-apple-26C5035r\`），提取 `kernelcache.release.mac17j` 备查：

```bash
# Linux
mkdir -p ~/liuqin-apple-26C5035r
unzip -j ~/liuqin-apple-26C5035r/UniversalMac_27.3_26C5035r_Restore.ipsw \
  kernelcache.release.mac17j -d ~/liuqin-apple-26C5035r
```

```powershell
# Windows PowerShell（IPSW 本质是 ZIP，可直接用 tar 提取单文件）
New-Item -ItemType Directory -Force C:\liuqin-apple-26C5035r | Out-Null
tar -xf C:\liuqin-apple-26C5035r\UniversalMac_27.3_26C5035r_Restore.ipsw -C C:\liuqin-apple-26C5035r kernelcache.release.mac17j
# 验证 IPSW 文件自身哈希留档
Get-FileHash -Algorithm SHA256 C:\liuqin-apple-26C5035r\UniversalMac_27.3_26C5035r_Restore.ipsw
```

> 注：压缩态 `kernelcache.release.mac17j` 为 IM4P + LZFSE 封装，`tools/build-support/prelink.py prelink` 会在本地自动解包并核对解压后 SHA-256 是否精确等于 `d1003b5143ffd88439b4d45b6017f587171cfe6855660bed05370a2ea5db9fe9`。

### 3.3 运行只读硬件画像与面板批次预判

1. 在平板打开「设置 → 我的设备 → 全部参数与信息」，连续点击 **OS 版本** 开启开发者选项；进入「更多设置 → 开发者选项」打开 **USB 调试**，连接电脑并在平板弹窗点击「允许」。
2. 在仓库根目录执行只读采集脚本 [`tools/device-info.py`](../tools/device-info.py)：

```bash
# Linux
python3 tools/device-info.py pre-unlock --save liuqin-pre-unlock.json
```

```powershell
# Windows PowerShell
python tools\device-info.py pre-unlock --save liuqin-pre-unlock.json
```

3. **解读屏幕与触控面板批次（极其重要，混用会左右反转）**：

| 面板厂商 | 面板 ID / 设备树标识 | 所需 NT36532 固件文件 | 启动参数 |
| --- | --- | --- | --- |
| **华星光电（CSOT）** | `0x5973` / `m81_42_02_0b` | `novatek_nt36532_m81_fw_csot.bin` | `touch-fw=0` |
| **天马（Tianma）** | `0x5974` / `m81_36_02_0a` | `novatek_nt36532_m81_fw_tm.bin` | `touch-fw=1` |

> 若解锁前受限于 SELinux 权限显示 `Unknown`，属于正常现象；解锁后进入临时 Linux / Recovery 读取 `/proc/cmdline` 即可 100% 确认。

### 3.4 生成阶段 1 脱敏报告回传云端

```bash
# Linux（Windows 将 python3 替换为 python）
python3 tools/handoff_pack.py pack-report \
  --pre-unlock liuqin-pre-unlock.json \
  --out handoff-stage1.md \
  --json-out handoff-stage1.json
```

确认输出 `Sanitization complete`，将 `handoff-stage1.md` 内容贴给云端智能体，即可在解锁前锁定 12+512 GB SKU、HyperOS 3 版本与面板预设。

---

## 4. 阶段 2：HyperOS 3 解锁 Bootloader 要点

HyperOS 3（国行 `VMYCNXM`）执行官方解锁政策，请按以下顺序操作，避免触发冷却重置：

1. **小米社区解锁资格**：登录绑定该平板的小米账号，在小米社区完成解锁答题与实名/成长等级要求，申请并获得 Bootloader 解锁资格（注意资格有效期）。
2. **平板端绑定账号与设备**：
   - 在「开发者选项」中开启 **OEM 解锁**、**USB 调试**。
   - 进入「设备解锁状态」，关闭 Wi-Fi 代理/VPN，按界面提示点击 **绑定账号和设备**，确认提示「绑定成功」。
   - **等待期禁忌**：冷却期间（通常为 72 小时或 168 小时，以 Mi Unlock 实际提示为准）**切勿**退出小米账号、恢复出厂设置、反复点击重新绑定或清除系统安全组件数据，否则冷却计时会重置。
3. **执行官方 Mi Unlock（建议 Windows 主机）**：
   - 再次确认个人数据已全量备份、平板电量 ≥ 60%。
   - 平板关机后长按「电源键 + 音量减」进入 **FASTBOOT**，直连电脑后置 USB 接口（部分 AMD 主板 USB 3.x 口偶发握手异常，可尝试切换后置 USB 2.0/3.0 口）。
   - 打开最新官方 **Mi Unlock** 登录同一小米账号，核对倒计时归零后点击解锁，等待设备自动清除数据并重启（首次开机需数分钟）。
   - 重启后屏幕上端出现「打开的小锁」图标即表示 Bootloader 已解锁。

---

## 5. 阶段 3：解锁后保命备份与本机私有固件/校准提取（零分区改写）

> 本阶段仍然**不向平板刷写任何 macOS 分区**，目标是完成硬件参数复核、保命级离线备份与本机专属固件清单建档。

### 5.1 Fastboot 硬件参数核验

平板进入 Fastboot（长按「电源键 + 音量减」），连接电脑执行：

```bash
# Linux（Windows 将 python3 替换为 python）
python3 tools/device-info.py fastboot-probe --save liuqin-fastboot.json
```

**必须逐项满足以下验收标准：**

| 字段 | 期望值 | 说明 |
| --- | --- | --- |
| `product` | `liuqin` | 确认目标为小米平板 6 Pro，非 `pipa` 或其他机型 |
| `socid` | `531`（即 `0x213`） | 确认 Qualcomm SM8475（骁龙 8+ Gen 1） |
| `unlocked` | `yes` | 确认 Bootloader 已成功解锁，支持 `fastboot boot` |
| `current-slot` | `a` 或 `b` | 记录原厂当前活动槽位，便于异常排查与恢复 |
| `partition-size:userdata` / `userdata_gib` | 512 GB SKU 约 `440+ GiB` | 核实 UFS 3.1 512 GB 存储容量，为后续 Phase 4 分区规划提供实测依据 |

### 5.2 强制离线保命备份（双份冷存，严禁上传云端）

1. **原厂启动链镜像（从同版本 HyperOS 3 Fastboot `.tgz` 的 `images/` 提取并计算 SHA-256 存档）**：
   - `boot.img`
   - `init_boot.img`
   - `vendor_boot.img`
   - `dtbo.img`
   - `vbmeta.img`
2. **每机唯一、不可再生关键分区（进入临时内存启动的 Linux / Recovery shell 后只读 `dd` 备份到电脑）**：
   - **`persist`**（及若存在的 `persistbak`）：存放本机 Wi-Fi/蓝牙射频校准、`wlan_mac.bin`/`bt_mac.bin` 与 **Phase 2 必需的 4× CS35L41 扬声器出厂 R0/温补校准**——丢失或误写将导致射频异常及扬声器永久受限于未校准安全限幅！
   - **`fsg`、`fsc`、`modemst1`、`modemst2`**：高通基带/射频 EFS 校准与安全存储分区，绝不可跨机复制或擦除。

### 5.3 推荐的本地私有固件目录布局（位于仓库外，`.gitignore` 安全隔离）

请在**代码仓库目录之外**建立本机专用目录（Linux 推荐 `~/liuqin-local-blobs/`，Windows 推荐 `C:\liuqin-local-blobs\`），严禁直接拷贝到仓库根目录内以免误操作：

```text
~/liuqin-local-blobs/
├── wifi/
│   ├── bd_m81gf.elf                     # WCN6855 小米平板 6 Pro 板级校准（必需）
│   ├── wlan_mac.bin                     # 本机 persist 提取的永久 Wi-Fi MAC（必需）
│   ├── amss.bin                         # WCN6855 / QCA6490 WLAN AMSS 固件（必需）
│   ├── m3.bin                           # WCN6855 / QCA6490 WLAN M3 固件（必需）
│   └── regdb.bin                        # 无线监管数据库（推荐）
├── bt/
│   ├── bt_mac.bin                       # 本机蓝牙永久 MAC（推荐；缺失时自动回退 wlan_mac.bin + 1）
│   ├── hpbtfw21.tlv                     # WCN6855 / QCA6490 蓝牙 rampatch（匹配 hpbtfw*.tlv，必需）
│   └── hpnv21.bin                       # WCN6855 / QCA6490 蓝牙 NVM（匹配 hpnv*.bin / hpnv*.b*，必需）
├── touch/
│   ├── novatek_nt36532_m81_fw_csot.bin  # 华星 CSOT 0x5973 触控+触控笔固件（CSOT 屏必需）
│   └── novatek_nt36532_m81_fw_tm.bin    # 天马 Tianma 0x5974 触控+触控笔固件（Tianma 屏必需）
├── adsp/
│   ├── adsp.mdt                         # SM8475 ADSP PIL 元数据（或单一 adsp.mbn，必需）
│   └── adsp.b00 ... adsp.bNN            # ADSP PIL 分段文件（使用 adsp.mdt 时必需全套）
├── audio_cal/
│   ├── cs35l41_cal.bin                  # 从 /mnt/vendor/persist/audio/ 提取的本机 4× CS35L41 校准（必需）
│   └── cs35l41-dsp1-spk-prot*.wmfw      # CS35L41 HALO 扬声器保护 DSP 固件（推荐）
├── slpi/
│   └── slpi.mbn                         # SM8475 SLPI 传感器中枢固件（自动旋转/ALS，必需）
└── video/
    └── vpu20_4v.mbn                     # SM8475 Iris2 / VPU2 硬件视频编解码固件（必需）
```

> **CS35L41 扬声器安全警告**：本仓 `LiuqinCs35l41` 驱动在未加载本机有效 `/mnt/vendor/persist/audio/` 校准数据时，会在寄存器写总线层**强制限幅 `-6.0 dB` 数字增益与 `+14.5 dB` 模拟上限**以防烧毁微型扬声器；即使加载本机校准后也硬顶 `0.0 dB`。**切勿从网络或其他平板复制 CS35L41 校准文件！**

### 5.4 本地校验固件完整性并打包阶段 3 脱敏报告

```bash
# 1. 本地扫描 ~/liuqin-local-blobs/（仅输出纯元数据 manifest，绝不嵌入任何二进制内容）
python3 tools/handoff_pack.py check-blobs \
  --blobs-dir ~/liuqin-local-blobs \
  --panel auto \
  --out liuqin-blobs-manifest.json

# 2. 合并 pre-unlock + fastboot + 纯元数据清单，生成阶段 3 脱敏云端协同报告
python3 tools/handoff_pack.py pack-report \
  --pre-unlock liuqin-pre-unlock.json \
  --fastboot liuqin-fastboot.json \
  --blob-manifest liuqin-blobs-manifest.json \
  --out handoff-stage3.md \
  --json-out handoff-stage3.json
```

> Windows PowerShell 下仅需将 `python3` 换为 `python`、将 `~/liuqin-local-blobs` 换为 `C:\liuqin-local-blobs`。
> 若 `check-blobs` 提示 CS35L41 校准缺失并输出 `-6.0 dB` 警告，属于预期安全提示：先保持 `liuqin-audio=0` 推进 Phase 0/1，待提取 `/mnt/vendor/persist/audio/` 后再复测 Phase 2 音频。

---

## 6. 阶段 4：云端制品下载、本地组装与纯内存 `fastboot boot` 分级联调

### 6.1 下载 GitHub Actions 云端制品并校验 `SHA256SUMS.txt`

在 GitHub 仓库的 **Actions** 页面找到最新全绿运行记录（`build-uefi` 与 `build-kernel`），下载以下两个公开开源制品包（也可使用 `gh run download` 命令行下载）：
- `liuqin-uefi-12gb`（包含 `SILICIUM_UEFI-liuqin-12gb.fd`、`liuqin.dtb`、`SHA256SUMS.txt`）
- `liuqin-kernel-and-drivers-arm64e`（包含 `kernel.development.arm64e`、全部 20 个 `lib*.a` `arm64e` 驱动归档、`prelink-plan.json`、`SHA256SUMS.txt`）

**Linux 命令行下载与校验：**
```bash
mkdir -p ~/liuqin-ci-artifacts/uefi ~/liuqin-ci-artifacts/kernel

# 方式 A：若已安装并登录 gh CLI（将 <UEFI_RUN_ID> / <KERNEL_RUN_ID> 替换为实际 Run ID）
gh run download <UEFI_RUN_ID>   -n liuqin-uefi-12gb                -D ~/liuqin-ci-artifacts/uefi
gh run download <KERNEL_RUN_ID> -n liuqin-kernel-and-drivers-arm64e -D ~/liuqin-ci-artifacts/kernel

# 方式 B：从 GitHub Web 下载 zip 后手动解压到上述目录

# 使用 handoff_pack.py 自动兼容 /workspace/out/kernel/ 与 out/uefi/ 路径前缀校验全部 SHA-256
python3 tools/handoff_pack.py verify-artifacts --dir ~/liuqin-ci-artifacts/uefi
python3 tools/handoff_pack.py verify-artifacts --dir ~/liuqin-ci-artifacts/kernel
```

**Windows PowerShell 校验：**
```powershell
# 假设已将 GitHub Actions 下载的压缩包解压至 C:\liuqin-ci-artifacts\uefi 与 C:\liuqin-ci-artifacts\kernel
python tools\handoff_pack.py verify-artifacts --dir C:\liuqin-ci-artifacts\uefi
python tools\handoff_pack.py verify-artifacts --dir C:\liuqin-ci-artifacts\kernel
```

> **强校验门禁**：两条 `verify-artifacts` 命令必须全部输出 `PASS` 且退出码为 `0`；若任一文件出现 `MISMATCH` 或 `MISSING`，必须重新下载，严禁继续组装！

### 6.2 本地运行时 `prelink.py prelink` 组装（零上传 Apple 二进制）

在本地主机（Linux 或 WSL2）将云端开源 `kernel.development.arm64e` + 20 个 `arm64e` 驱动归档与本地 Apple `26C5035r` `kernelcache.release.mac17j` 完成最终 `MH_FILESET` 链接（完整细节见 [`docs/PRELINK.md`](PRELINK.md)）：

```bash
# 1. 本地运行 XnuPrelink（自动校验 Apple 26C5035r 解压 SHA-256 = d1003b5143ffd884...）
python3 tools/build-support/prelink.py prelink \
  --kernel ~/liuqin-ci-artifacts/kernel/kernel.development.arm64e \
  --apple-kernelcache ~/liuqin-apple-26C5035r/kernelcache.release.mac17j \
  --archives-dir ~/liuqin-ci-artifacts/kernel \
  --work-dir /tmp/liuqin-prelink-work \
  --out out/prelink/kernel.macho \
  --compress-lzfse \
  --package-im4p

# 2. 对生成的 prelink 产物执行 Mach-O / Fileset / IM4P 结构校验与 SHA-256 校验
python3 tools/build-support/prelink.py verify-macho --file out/prelink/kernel.macho --json
python3 tools/handoff_pack.py verify-artifacts --dir out/prelink
```

将组装好的 `kernel.macho`、`SILICIUM_UEFI-liuqin-12gb.fd`、`liuqin.dtb` 与本地 `unixnu.toml` 打包进用于纯内存启动的 Android v4 `boot.img`（含 FAT ramdisk）。

### 6.3 分级安全启动参数预设（`boot-args`，严格 < 1022 字节）

基准参数定义在 [`boards/liuqin/board.toml`](../boards/liuqin/board.toml) 并由 `tests/test_boot_args.py` 校验总长低于 UEFI `1022` 字节上限。**严禁在日常配置中加入破坏性参数 `data-reset=1`**。按阶段叠加以下安全开关：

| 联调阶段 | 关键叠加参数 | 目的与安全机制 |
| --- | --- | --- |
| **Phase 0 / 1 首次试启（推荐起点）** | `touch-fw=0`（CSOT）或 `touch-fw=1`（Tianma）<br>`liuqin-audio=0`<br>`platform-sleep=0` | 锁定正确屏幕触控固件；禁用音频防止未校准误发声；关闭深度休眠便于 USB-CDC 持续采集日志 |
| **Phase 2 电源与电池联调** | 保持 `liuqin-audio=0`，先 `platform-sleep=0` 验收 `BATTMGR`/67W 充放电曲线，稳定后切 `platform-sleep=1` | 先确认 PMIC GLINK 与 ADSP 稳定，再开启 PSCI 深度休眠与五路唤醒源 |
| **Phase 2 音频联调（校准后）** | 核实本机 `/mnt/vendor/persist/audio/` 校准已落位后切换 `liuqin-audio=1` | 未校准时硬件总线强制限幅 `-6.0 dB`；校准通过后解封至安全硬顶 `0.0 dB` |
| **Phase 3–5 全功能验证** | `vsync=120`（或 `144`）、`touch-fw=0\|1`、`liuqin-audio=1`、`platform-sleep=1` | 按需追加 `liuqin-charge-limit=80`、`liuqin-usb-default-host=1` 等测试开关 |

### 6.4 纯内存 `fastboot boot`、日志采集与安全秒回

1. **纯内存试启（绝不改写分区）**：
   ```bash
   fastboot boot boot.img
   ```
   > **安全紧急回退**：若出现黑屏、卡死、Kernel Panic 或花屏，**长按电源键 10–15 秒**强制重启即可直接回到原厂 HyperOS 3，原系统与用户分区完好无损。

2. **USB-CDC 串口日志采集**：
   - **Linux**：
     ```bash
     # 查找新出现的 USB-CDC 串口设备（通常为 /dev/ttyACM0 或 /dev/ttyUSB0）
     ls -l /dev/ttyACM* /dev/ttyUSB*

     # 方式 A：使用 screen 自动落盘日志（退出按 Ctrl-A 再按 K）
     screen -L -Logfile liuqin-serial-$(date +%Y%m%d-%H%M%S).log /dev/ttyACM0 115200

     # 方式 B：使用 minicom 保存日志（退出按 Ctrl-A 再按 X）
     minicom -D /dev/ttyACM0 -b 115200 -C liuqin-serial.log
     ```
   - **Windows**：
     - 在「设备管理器 → 端口 (COM 和 LPT)」查看对应 `COMx` 编号。
     - 打开 **PuTTY** → Connection type 选 `Serial` → Serial line 填 `COMx`、Speed 填 `115200` → 左侧 `Session -> Logging` 勾选 `All session output` 并指定保存文件 `liuqin-serial.log` → 点击 `Open`。

3. **`ramoops`（`0xA7000000`，4 MiB 保留内存）崩溃现场抢救**：
   - 若内核在 USB-CDC 就绪前即发生早期 Panic，强制重启进入临时 Linux（同样使用 `fastboot boot` 内存启动，切勿断电耗尽电池）后抓取持久化内存环日志：
     ```bash
     # 在临时 Linux shell 中导出 ramoops 并拉回本地主机
     cat /sys/fs/pstore/console-ramoops-0 > /tmp/liuqin-ramoops.log 2>/dev/null || true
     cat /sys/fs/pstore/dmesg-ramoops-0  >> /tmp/liuqin-ramoops.log 2>/dev/null || true
     ```

4. **一键脱敏打包日志回传云端**：
   ```bash
   python3 tools/handoff_pack.py pack-report \
     --pre-unlock liuqin-pre-unlock.json \
     --fastboot liuqin-fastboot.json \
     --blob-manifest liuqin-blobs-manifest.json \
     --boot-log liuqin-serial.log liuqin-ramoops.log \
     --out handoff-boot-debug.md \
     --json-out handoff-boot-debug.json
   ```

### 6.5 Phase 0 → Phase 5 分阶段真机验收矩阵

| 阶段 | 验收模块 | 实机通过标准（Pass Criteria） | 期望日志标志（`LQ103` / 关键输出） | 异常时回传给云端的最小诊断包 |
| --- | --- | --- | --- | --- |
| **Phase 0** | 纯内存启动、UEFI、XNU 27.3、UFS 数据卷、基础显示与按键 | `fastboot boot` 进入 UniXNU 菜单并引导 macOS 27.3 桌面；12 GB 内存识别正确；KTZ8866 背光点亮；实体音量/电源键与霍尔正常；重启秒回 HyperOS 3 | `LQ103 DATA OPEN ...`<br>`LQ103 BACKLIGHT ready i2c=0x984000 addr=0x11 ...`<br>`LQ103 BUTTONS ready spmi=... hall_lid=...` | `handoff_pack.py pack-report`（含 `pre-unlock` + `fastboot` + 串口/`ramoops` 日志 + 手机拍屏最后一行） |
| **Phase 1** | 磁吸键盘 WN8030、多指触控板 + OSK、NT36532 触控 + 灵感触控笔 2 | 键盘打字无漏键/卡顿；2/3/4 指原生手势流畅；拆键盘自动弹出 OSK；10 点触控方向不反转；触控笔压感/倾角/悬停/双侧键生效 | `LQ103 KEYBOARD ready i2c=0xa94000 irq=50 rate=100000`<br>`LQ103 TOUCH firmware select=...`<br>`LQ103 TOUCH ready spi=0x990000 irq=21 pen=1` | 脱敏串口日志（含 `LQ103 KEYBOARD STAT` / `TIMEOUT` / `LQ103 TOUCH STAT`）+ 当前 `touch-fw` 值 |
| **Phase 1** | WCN6855 原生 Apple80211 Wi-Fi 与永久 `BD_ADDR` 蓝牙 | 系统设置原生扫描并连接 2.4/5 GHz Wi-Fi，DHCP 瞬时获址无 60 s 卡死；蓝牙键鼠/耳机配对并在**重启后自动重连** | `LQ103 WIFI_PCIE link up=1 ...`<br>`LQ103 WIFI_READY mac=XX:XX:XX:XX:XX:XX chans=...`<br>`LQ103 BT addr=XX:XX:XX:XX:XX:XX src=...` | 脱敏串口日志（含 `LQ103 WIFI_DIAG` / `WIFI_STAT` / `BT BOOT`）+ `check-blobs` 元数据清单 |
| **Phase 2** | IPCC / SMEM / GLINK IPC、4× CS35L41 + WCD9380 音频、ADSP + PMIC GLINK 电池/67W + 休眠 | 四扬声器加载本机校准后无破音/直流底噪，四向旋转自动重映射声道，热保护正常；系统状态栏准确显示 8600 mAh 电量与 67W 快充；`platform-sleep=1` 休眠唤醒稳定 | `LQ103 AUDIO_BUS ready ipcc=1 glink=1 cs35l41=1 ...`<br>`LQ103 AUDIO ready ... cal=1 ceil_mdb=0`<br>`LQ103 POWER ready adsp=0x9fd00000+0x3100000 platform-sleep=1 ...` | 脱敏串口日志 + `check-blobs` 清单（核对 `cs35l41_calibrated` 与 ADSP 分段，**严禁附带校准原文件**） |
| **Phase 3** | 双 LM DPU 120/144 Hz + 硬件光标 + 亮度滑块、Adreno 730.1 TurnipMetal + 独立着色器编译守护进程 | 60/120/144 Hz 无撕裂无中缝错位；64×64 硬件光标 4 旋转角正确；系统亮度滑块平滑控制 KTZ8866；Metal 渲染与离进程着色器缓存无崩溃 | `LQ103 DISPLAY_BRIDGE ready ktz=1 hz=120`<br>`LQ103 TURNIP_METAL ready chip=0x07030001 gmem=... ubwc=1` | 脱敏串口日志 + `liuqin-shader-compiler` 标准错误日志（经 `pack-report` 脱敏） |
| **Phase 4** | Stage 0 `LiuqinBootGuardDxe` 触控多系统菜单与 3 次失败自动回退 | 开机进入触控/音量键多系统选择菜单；故意制造连续 3 次未完成启动后，第 4 次自动回退上次健康 HyperOS 3；`LQBG` NVRAM 双副本自愈 | UEFI 屏幕显示 `LiuqinBootGuard` 状态栏与 `3-strike` 计数，NVRAM 双副本 `LiuqinBootGuardA`/`B` 校验通过 | 脱敏 UEFI 串口日志 + `partition-plan` 输出 JSON |
| **Phase 5** | USB 3.0 5 Gbps / DP 1.4 外显、SLPI 自动旋转/ALS、`Mac17,11` `AppleAuthStore`、Iris2 VPU 视频硬解、前后双摄（S5KJN1 / IMX596） | USB 3.0 U 盘达高速档且 DP 外接显示器正常输出；四向旋转与自动亮度灵敏；序列号/MLB/ROM 跨重启持久；H.264/HEVC 4K 硬解低 CPU 占用；前后摄开关流严格断电隐私安全 | `LQ103 USB_DP ready dwc3=0xa600000 ...`<br>`LQ103 SLPI_SENSORS ready slpi_mem=0x88000000 orient=0`<br>`LQ103 AUTH_STORE ready model=Mac17,11 serial=<REDACTED_SERIAL> ...` | 脱敏串口日志 + 对应子系统状态快照 + `check-blobs` 清单（核对 `slpi.mbn` / `vpu20_4v.mbn`） |

---

## 7. 阶段 5：独立双系统分区（Phase 4，待稳定后再做）

> **准入硬门槛**：仅在 **Phase 0–3 纯内存 `fastboot boot` 联调长期稳定**、且阶段 3 的全部离线备份（含 `persist`、`fsg`、`fsc`、`modemst1`、`modemst2` 及原厂线刷包）已双份冷存校验后，才可进入独立双系统分区阶段！

### 7.1 只读干跑分区规划（绝不写入块设备）

本仓内置的 [`tools/partition_plan.py`](../tools/partition_plan.py) 为**严格只读干跑规划器**，支持 4 KiB UFS 3.1 逻辑扇区与 1 MiB 边界对齐，拒绝触碰全部高通/小米关键分区（`xbl`、`abl`、`tz`、`hyp`、`persist`、`fsg`/`fsc`/`modemst1`/`modemst2`、`super`、`boot` 等），并自动导出带 `DRY_RUN=1` 锁定的 `sgdisk` 脚本文档与回滚清单：

```bash
# 1. 先按 512 GB SKU 模拟干跑规划（默认划分 512 MiB macos_esp + 16 MiB macos_nvram + 192 GiB macos）
./tools/build partition-plan --sku 512 --macos-gib 192

# 2. 也可直接调用 tools/partition_plan.py，导出 JSON 方案与带 DRY_RUN=1 保护的脚本供复核
python3 tools/partition_plan.py \
  --sku 512 \
  --macos-gib 192 \
  --out-json out/liuqin-512gb-partition-plan.json \
  --out-script out/liuqin-512gb-sgdisk-dryrun.sh
```

实际在平板操作前，**必须**先在临时 Linux 下导出真机 UFS LUN0 真实分区表文本（`sgdisk -p /dev/block/sda > liuqin-lun0-gpt.txt`），再以 `--sgdisk-dump liuqin-lun0-gpt.txt` 作为输入运行 `tools/partition_plan.py` 核对真实起始/结束 LBA 与剩余 Android `userdata` 空间（默认保留至少 32 GiB 余量）。

### 7.2 确认 `LiuqinBootGuardDxe` 3 次失败自动回退机制

在部署独立 `macos_esp`（`EF00`）、`macos_nvram`（`LQBG` 专用 GUID `4C514247-4E56-5241-4D00-554E49584E55`）与 `macos`（`AF0A` APFS）并启用 Stage 0 启动菜单前，请确认 `SILICIUM_UEFI-liuqin-12gb.fd` 内置的 **`LiuqinBootGuardDxe`**（GUID `7A4E9C12-5D3B-48F1-A62E-8C19B40D73E5`）工作正常：
1. **双副本 NVRAM 自愈**：使用 UEFI Runtime Variables `LiuqinBootGuardA` / `LiuqinBootGuardB` 存储带 CRC 校验的 `LQBG` 状态记录，单副本异常断电损坏时自动从健康副本修复。
2. **3 次失败自动回退（3-Strike Fallback）**：每次引导 macOS 前递增未确认启动计数；若连续 3 次未能正常完成启动握手，第 4 次开机自动切回上次已确认健康的 HyperOS 3 目标，确保平板绝不会因一次实验性内核更新而“变砖”。
3. **无损系统更新**：后续升级内核或 macOS 27.3 正式版（如 `26C62`）时，仅需更新 `macos_esp` 内的项目映像并先用 Stage 0 安全开关试启，不影响 HyperOS 3 原厂系统与数据。
