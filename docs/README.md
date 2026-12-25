<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# UniXNU-liuqin 文档索引

本目录记录小米平板 6 Pro（`liuqin`，SM8475）原生 macOS 27.3 项目的架构设计、硬件参数、开发规划与操作指南：

- [ARCHITECTURE.md](ARCHITECTURE.md) — 路线 A 独立主仓架构、启动链、分层驱动与依赖锁定规范
- [HARDWARE.md](HARDWARE.md) — 小米平板 6 Pro（12+512 / 12+256 / 8+256 / 8+128，华星/天马屏，外设配件）权威硬件表
- [ROADMAP.md](ROADMAP.md) — 从 Phase 0 重构到 Phase 5 旗舰级日用可用的分阶段规划
- [CLOUD-BUILD.md](CLOUD-BUILD.md) — GitHub Actions 云端编译容器、UEFI/内核自动化构建与本地门禁说明
- [PRELINK.md](PRELINK.md) — 云端 XnuPrelink 全栈编译、符号契约校验与运行时 macOS 27.3 (`26C5035r`) kernelcache 打包指南
- [HARDWARE-CHECKLIST-AND-WORKFLOW.md](HARDWARE-CHECKLIST-AND-WORKFLOW.md) — 小米平板 6 Pro（12+512 GB / HyperOS 3）详细硬件实机准备清单与云端/本地双向协同手册
- [UNLOCK-AND-BACKUP.md](UNLOCK-AND-BACKUP.md) — HyperOS 3 解锁 Bootloader 前后准备、Linux/Windows 检测备份与纯内存安全试启速查
