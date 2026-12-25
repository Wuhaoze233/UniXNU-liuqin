<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# Xiaomi Pad 6 Pro (`liuqin`) TurnipMetal Direct-Dispatch & Out-of-Process Shader Compiler

Phase 3 native Metal acceleration architecture for Qualcomm SM8475 / **Adreno 730.1** (`gpu_id = 0x07030001`), replacing `metal2vulkan` with a direct-dispatch kernel ring contract and an isolated out-of-process Metal AIR → NIR → Adreno 730 IR3 shader compiler (matching the `yzddmr6/onepluspad-2pro-macos` TurnipMetal architecture).

## Hardware Baseline (`liuqin` / SM8475 `cape`)

| Parameter | Value | Source |
| --- | --- | --- |
| GPU / Chip ID | Qualcomm Adreno 730.1 (`0x07030001`, GMU FW `0x07030100`) | `LiuqinGmuVotes.c`, `LiuqinGpuBringup.cpp` |
| GPU MMIO / GMU | `0x03D00000` (256 KiB) / `0x03D6A000` (212 KiB) | `boards/liuqin/sm8475.dtsi` |
| On-Chip GMEM | `0x03C00000` / **2 MiB** (`2097152` B), 16 KiB attachment alignment, 128 KiB CCU reserve | `LiuqinGpuBringup.cpp` |
| Compression | **UBWC 4.0** (`highest_bank_bit = 16`, `ubwc_swizzle = 6`, 8-channel macrotile mode) | `LiuqinGpuBringup.cpp` |
| GPU SMMU | `0x03DA0000`, **4 KiB** pages, SMR mask `0x400`, GPU SIDs `0`/`1`, GMU SID `5` | `LiuqinSmmu4KStreams.c` |
| Display Surfaces | `2880×1800` landscape & `1800×2880` portrait (`60`/`120`/`144` Hz) | `boards/liuqin/board.toml` |
| Memory Ordering | Write-Combining `pmap_sync_wimg` required on SM8475 high DRAM | `docs/HARDWARE.md` |

## Architecture Overview

1. **Kernel Direct-Dispatch Ring & Tiling Contract (`drivers/soc/gpu/turnip_metal/`)**:
   - `LiuqinTurnipAbi.h` + `LiuqinTurnipRing.c` (pure ISO C11, zero dynamic allocation, zero float):
     - **A7xx PM4 Type-7 Encoder**: exact odd-parity bits on count `[15:0]` and opcode `[23:16]` for `CP_NOP` (`0x10`), `CP_WAIT_FOR_IDLE` (`0x26`), `CP_MEM_WRITE` (`0x3d`), `CP_INDIRECT_BUFFER` (`0x3f`), `CP_EVENT_WRITE` (`0x46`), and `CP_REG_WRITE` (`0x6d`).
     - **4 KiB GPU SMMU Validation**: rejects zero, unaligned, out-of-aperture, overflowing, or overlapping IB1/IB2/ring/fence IOVAs before hardware submission.
     - **UBWC 4.0 Surface Layout**: computes exact 256 B blocks & 4 KiB macrotiles (`64×16` for 32 bpp RGBA8/BGRA8/D24S8, `32×16` for 64 bpp RGBA16F, `64×32` for 16 bpp), 256 B data pitch alignment, and 4 KiB-aligned meta/data planes.
     - **2 MiB GMEM Tile-Binning Optimizer**: selects optimal 32×16-aligned tiles for 1–4 MRT + depth/stencil passes so render passes remain 100% inside on-chip GMEM with zero bandwidth spill (e.g., `2880×1800` BGRA8 + D24S8 fits in 24 `480×464` bins at `1933312 B <= 2 MiB`).
     - **Priority Queue & Hang Recovery**: `HIGH` (WindowServer) > `NORMAL` (apps) > `LOW` (background) timeline-fence scheduler with RPTR-progress watchdog, guilty-context attribution/banning, and clean `READY -> HUNG -> RESETTING -> READY` recovery.
   - `LiuqinTurnipMetalBridge.cpp`: XNU IOKit `IOService` (`LiuqinTurnipMetal`, property `liuqin-turnip-metal`) with minimal static `__DATA` (`IOMallocData` in `#ifdef KERNEL`) and a host-testable C++17 shell.

2. **Out-of-Process Shader Compiler IPC (`userland/turnip_metal/liuqin_shader_compiler_ipc.h`)**:
   - Running LLVM bitcode ingestion (`Metal AIR -> NIR`) and Mesa Freedreno `ir3` compilation in a separate helper process isolates apps and WindowServer from LLVM symbol conflicts, memory spikes, and compiler crashes (recoverable via helper respawn).
   - **Wire Framing**: 32-byte little-endian header (`magic = 'LQSC'`, `version = 1.0`, `msg_type`, `flags`, `request_id`, `payload_bytes`, IEEE CRC-32 across header + payload) with strict hard bounds (`4 MiB` max AIR, `2 MiB` max IR3, `128 B` max entry point, `64` max specialization constants, `6 MiB` max frame, 8-byte IR3 instruction alignment).
   - **Deterministic Pipeline Cache Key**: domain-separated FIPS 180-4 SHA-256 over:
     1. SHA-256 of the Metal AIR bitcode
     2. Shader entry-point name
     3. Target GPU ID (`0x07030001`), NIR/IR3 ABI revision, and compiler flags
     4. Stage (`VERTEX`/`FRAGMENT`/`COMPUTE`/`TILE`), UBWC 4.0 state, MSAA sample count (`1`/`2`/`4`), sample shading, GMEM tile mode, MRT mask, and fast-math bit
     5. Specialization constants canonicalized by ascending `index` (order-independent, duplicate indices rejected)

## Host Verification (Linux)

```sh
python3 tests/gpu/test_turnip_metal_adreno730.py
python3 tests/test_pins_and_hygiene.py
```
