#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline host test suite for Phase 5 SM8475 Iris2 / VPU2 VideoToolbox driver.

Verifies:
  1. Hardware cross-check against boards/liuqin/board.toml, boards/liuqin/memory-map.json,
     drivers/soc/gpu/turnip_metal/LiuqinTurnipAbi.h (UBWC 4.0 & SMMU alignment), and
     drivers/soc/video/sm8475/LiuqinIris2.h.
  2. C11 ASAN/UBSAN (cc + clang):
     - SM8475 Iris2 hardware/firmware/carveout/ELF/SMMU bounds validation
     - Register-level IFACEQ setup, firmware boot, UC_REGION error, timeout, doorbell,
       IRQ servicing, watchdog bit, power-collapse LPI handshake, and soft reset
     - HFI v6 IFACEQ circular queue wrap-around stress across CMDQ/MSGQ/DBGQ, full-queue
       atomic rejection, and corrupt index / malformed packet-length rejection
     - Full HFI v6 packet encode/decode round-trips & malformed packet rejection for
       SYS_INIT, SYS_IMAGE_VERSION, SYS_PC_PREP, SESSION_INIT, SESSION_SET_PROPERTY,
       SESSION_LOAD_RESOURCES, SESSION_START, SESSION_EMPTY_BUFFER, SESSION_FILL_BUFFER,
       SESSION_FLUSH, SESSION_STOP, SESSION_END, MSG_EVENT_NOTIFY (SYS_ERROR,
       SESSION_ERROR, SEQ_CHANGED), and MSG_SYS_DEBUG
     - Video surface & UBWC 4.0 plane math (NV12, NV12-UBWC, P010, TP10-UBWC) across
       720p, 1080p, 2880x1800, and 4K (3840x2160)
     - SM8475 Iris2 capability & throughput limits (H.264/HEVC/HEVC-10bit/VP9 4K@60 dec,
       4K@30 enc, VP9 enc rejection, 4K@60 enc rejection, 8K@60 dec rejection, OPP scaling)
     - 8-session VideoToolbox lifecycle FSM, 4 KiB IOVA validation, SEQ_CHANGED drain &
       reconfiguration, and SYS_ERROR / watchdog recovery
  3. C++17 ASAN/UBSAN (c++ + clang++): LiuqinVideoDriver.cpp C ABI integrated loopback.
  4. Zero dynamic-allocation symbols, zero floating-point symbols, and 0 B static mutable
     .data/.bss in LiuqinIris2.o (verified via nm -u and nm --defined-only on cc & clang).
  5. -DKERNEL=1 compilation audit against XNU 12377 Kernel.framework stubs.
"""
from __future__ import annotations

import json
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import tomllib

ROOT = Path(__file__).resolve().parents[2]
VIDEO_DIR = ROOT / 'drivers/soc/video/sm8475'
TURNIP_H = ROOT / 'drivers/soc/gpu/turnip_metal/LiuqinTurnipAbi.h'
BOARD_TOML = ROOT / 'boards/liuqin/board.toml'
MEMMAP_JSON = ROOT / 'boards/liuqin/memory-map.json'


def verify_hardware_alignment() -> None:
    board = tomllib.loads(BOARD_TOML.read_text(encoding='utf-8'))
    memmap = json.loads(MEMMAP_JSON.read_text(encoding='utf-8'))
    turnip_txt = TURNIP_H.read_text(encoding='utf-8')
    iris_h = (VIDEO_DIR / 'LiuqinIris2.h').read_text(encoding='utf-8')
    iris_c = (VIDEO_DIR / 'LiuqinIris2.c').read_text(encoding='utf-8')

    assert board['board']['soc'] == 'SM8475'
    assert board['display']['landscape_width'] == 2880
    assert board['display']['landscape_height'] == 1800

    # Confirm video_mem (0x85700000 + 0x700000) lies strictly within HyperOS 3 PIL Reserved
    pil_regions = [r for r in memmap['low_ddr_regions'] if r['name'] == 'PIL Reserved']
    assert len(pil_regions) == 1
    pil_base = int(pil_regions[0]['address'], 16)
    pil_size = int(pil_regions[0]['length'], 16)
    assert pil_base == 0x85200000 and pil_size == 0x1C200000
    assert pil_base <= 0x85700000 and (0x85700000 + 0x700000) <= (pil_base + pil_size)

    # Confirm exact SM8475 Iris2 DTS constants
    assert '0x0AA00000ULL' in iris_h
    assert '0x000F0000ULL' in iris_h
    assert '0x0AAF0000ULL' in iris_h
    assert '174u' in iris_h
    assert 'LIUQIN_IRIS2_PAS_ID                 9u' in iris_h
    assert '"qcom/vpu/vpu20_4v.mbn"' in iris_h
    assert '0x85700000ULL' in iris_h
    assert '0x00700000ULL' in iris_h
    assert '0x2180u' in iris_h and '0x2187u' in iris_h

    # Confirm UBWC 4.0 & SMR mask alignment with LiuqinTurnipAbi.h
    assert 'LIUQIN_GPU_UBWC_VERSION         4u' in turnip_txt
    assert 'LIUQIN_GPU_HIGHEST_BANK_BIT     16u' in turnip_txt
    assert 'LIUQIN_GPU_UBWC_SWIZZLE         6u' in turnip_txt
    assert 'LIUQIN_GPU_MACROTILE_MODE       1u' in turnip_txt
    assert 'LIUQIN_GPU_SMMU_SMR_MASK        0x0400u' in turnip_txt

    assert 'LIUQIN_IRIS2_UBWC_VERSION           4u' in iris_h
    assert 'LIUQIN_IRIS2_UBWC_HIGHEST_BANK_BIT  16u' in iris_h
    assert 'LIUQIN_IRIS2_UBWC_SWIZZLE           6u' in iris_h
    assert 'LIUQIN_IRIS2_UBWC_MACROTILE_MODE    1u' in iris_h
    assert 'LIUQIN_IRIS2_SMMU_SMR_MASK          0x0400u' in iris_h
    assert 'LIUQIN_IRIS2_PANEL_LANDSCAPE_W      2880u' in iris_h
    assert 'LIUQIN_IRIS2_PANEL_LANDSCAPE_H      1800u' in iris_h

    # Source-level zero-float check on pure C11 core
    for label, text in (('LiuqinIris2.h', iris_h), ('LiuqinIris2.c', iris_c)):
        stripped = re.sub(r'/\*.*?\*/', '', text, flags=re.S)
        stripped = re.sub(r'//.*', '', stripped)
        assert not re.search(r'\b(float|double)\b', stripped), f'{label} must not use float/double'

    print('PASS [HW Alignment]: SM8475 Iris2 DTS, PIL carveout, SMMU, and Turnip UBWC 4.0 constants matched')


C11_TEST_SRC = r'''
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "LiuqinIris2.h"

/* ---------------- Fake SM8475 Iris2 MMIO Register Bank ---------------- */

typedef struct FakeIrisMmio {
    uint32_t hw_version;
    uint32_t wrapper_intr_mask;
    uint32_t wrapper_intr_status;
    uint32_t wrapper_preset;
    uint32_t wrapper_dbg_lpi_ctrl;
    uint32_t wrapper_dbg_lpi_status;
    uint32_t wrapper_cpu_noc_lpi_ctrl;
    uint32_t wrapper_cpu_noc_lpi_status;
    uint32_t aon_mvp_noc_lpi_ctrl;
    uint32_t aon_mvp_noc_lpi_status;
    uint32_t tz_cpu_status;
    uint32_t tz_ctl_axi_clk;
    uint32_t tz_qns4pdx_reset;
    uint32_t ahb_bridge_reset;
    uint32_t uc_region_addr;
    uint32_t uc_region_size;
    uint32_t qtbl_addr;
    uint32_t qtbl_info;
    uint32_t sfr_addr;
    uint32_t ctrl_init;
    uint32_t sciacmdarg3;
    uint32_t ctrl_status;
    uint32_t ctrl_status_after_polls;
    uint32_t ctrl_polls_remaining;
    uint32_t h2x_softinten;
    uint32_t x2rpmh;
    uint32_t doorbell_count;
    uint32_t irq_clear_count;
    uint32_t delay_total_us;
    uint32_t soft_reset_pulses;
} FakeIrisMmio;

static int fake_mmio_rd(void *ctx, uint32_t off, uint32_t *out_val)
{
    FakeIrisMmio *m = (FakeIrisMmio *)ctx;
    switch (off) {
    case LIUQIN_IRIS2_REG_WRAPPER_HW_VERSION:         *out_val = m->hw_version; return 0;
    case LIUQIN_IRIS2_REG_WRAPPER_INTR_MASK:          *out_val = m->wrapper_intr_mask; return 0;
    case LIUQIN_IRIS2_REG_WRAPPER_INTR_STATUS:        *out_val = m->wrapper_intr_status; return 0;
    case LIUQIN_IRIS2_REG_WRAPPER_DBG_LPI_STATUS:     *out_val = m->wrapper_dbg_lpi_status; return 0;
    case LIUQIN_IRIS2_REG_WRAPPER_CPU_NOC_LPI_STATUS: *out_val = m->wrapper_cpu_noc_lpi_status; return 0;
    case LIUQIN_IRIS2_REG_AON_MVP_NOC_LPI_STATUS:     *out_val = m->aon_mvp_noc_lpi_status; return 0;
    case LIUQIN_IRIS2_REG_WRAPPER_TZ_CPU_STATUS:      *out_val = m->tz_cpu_status; return 0;
    case LIUQIN_IRIS2_REG_CTRL_STATUS:
        if (m->ctrl_polls_remaining > 0u) {
            m->ctrl_polls_remaining--;
            if (m->ctrl_polls_remaining == 0u) {
                m->ctrl_status = m->ctrl_status_after_polls;
            }
        }
        *out_val = m->ctrl_status;
        return 0;
    default:
        *out_val = 0u;
        return 0;
    }
}

static int fake_mmio_wr(void *ctx, uint32_t off, uint32_t val)
{
    FakeIrisMmio *m = (FakeIrisMmio *)ctx;
    switch (off) {
    case LIUQIN_IRIS2_REG_WRAPPER_PRESET_SM8450:      m->wrapper_preset = val; return 0;
    case LIUQIN_IRIS2_REG_WRAPPER_INTR_MASK:          m->wrapper_intr_mask = val; return 0;
    case LIUQIN_IRIS2_REG_UC_REGION_ADDR:             m->uc_region_addr = val; return 0;
    case LIUQIN_IRIS2_REG_UC_REGION_SIZE:             m->uc_region_size = val; return 0;
    case LIUQIN_IRIS2_REG_QTBL_ADDR:                  m->qtbl_addr = val; return 0;
    case LIUQIN_IRIS2_REG_QTBL_INFO:                  m->qtbl_info = val; return 0;
    case LIUQIN_IRIS2_REG_SFR_ADDR:                   m->sfr_addr = val; return 0;
    case LIUQIN_IRIS2_REG_CTRL_INIT:                  m->ctrl_init = val; return 0;
    case LIUQIN_IRIS2_REG_CPU_CS_SCIACMDARG3:         m->sciacmdarg3 = val; return 0;
    case LIUQIN_IRIS2_REG_CPU_CS_H2XSOFTINTEN:        m->h2x_softinten = val; return 0;
    case LIUQIN_IRIS2_REG_CPU_CS_X2RPMH:              m->x2rpmh = val; return 0;
    case LIUQIN_IRIS2_REG_CPU_IC_SOFTINT:
        if (val == LIUQIN_IRIS2_CPU_IC_SOFTINT_H2A_BIT) {
            m->doorbell_count++;
        }
        return 0;
    case LIUQIN_IRIS2_REG_CPU_CS_A2HSOFTINTCLR:
        if (val == LIUQIN_IRIS2_CLEAR_XTENSA2HOST_INTR) {
            m->irq_clear_count++;
            m->wrapper_intr_status = 0u;
        }
        return 0;
    case LIUQIN_IRIS2_REG_AON_MVP_NOC_LPI_CTRL:
        m->aon_mvp_noc_lpi_ctrl = val;
        if (val & LIUQIN_IRIS2_LPI_REQ_POWER_DOWN) {
            m->aon_mvp_noc_lpi_status = LIUQIN_IRIS2_LPI_STATUS_DONE;
        }
        return 0;
    case LIUQIN_IRIS2_REG_WRAPPER_CPU_NOC_LPI_CTRL:
        m->wrapper_cpu_noc_lpi_ctrl = val;
        if (val & LIUQIN_IRIS2_LPI_REQ_POWER_DOWN) {
            m->wrapper_cpu_noc_lpi_status = LIUQIN_IRIS2_LPI_STATUS_DONE;
        }
        return 0;
    case LIUQIN_IRIS2_REG_WRAPPER_DBG_LPI_CTRL:
        m->wrapper_dbg_lpi_ctrl = val;
        if (val == 0u) {
            m->wrapper_dbg_lpi_status = 0u;
        }
        return 0;
    case LIUQIN_IRIS2_REG_WRAPPER_TZ_CTL_AXI_CLK:     m->tz_ctl_axi_clk = val; return 0;
    case LIUQIN_IRIS2_REG_WRAPPER_TZ_QNS4PDX_RESET:
        m->tz_qns4pdx_reset = val;
        if (val & LIUQIN_IRIS2_TZ_RESET_HIGH) {
            m->soft_reset_pulses++;
        }
        return 0;
    case LIUQIN_IRIS2_REG_CPU_CS_AHB_BRIDGE_RESET:    m->ahb_bridge_reset = val; return 0;
    default:
        return 0;
    }
}

static void fake_mmio_delay(void *ctx, uint32_t us)
{
    FakeIrisMmio *m = (FakeIrisMmio *)ctx;
    m->delay_total_us += us;
}

static void test_hw_config_firmware_and_mmio_boot(void)
{
    LiuqinIris2HwConfig cfg;
    liuqin_iris2_default_hw_config(&cfg);
    assert(liuqin_iris2_validate_hw_config(&cfg) == LIUQIN_IRIS2_OK);

    /* Reject bad MMIO base, wrong PAS_ID, out-of-PIL carveout, bad SMR mask, overlap */
    LiuqinIris2HwConfig bad = cfg;
    bad.mmio_base = 0x0AA10000ULL;
    assert(liuqin_iris2_validate_hw_config(&bad) == LIUQIN_IRIS2_ERR_BOUNDS);

    bad = cfg; bad.pas_id = 1u;
    assert(liuqin_iris2_validate_hw_config(&bad) == LIUQIN_IRIS2_ERR_INVALID_ARG);

    bad = cfg; bad.carveout_base = 0x80000000ULL; /* Outside PIL Reserved */
    assert(liuqin_iris2_validate_hw_config(&bad) == LIUQIN_IRIS2_ERR_BOUNDS);

    bad = cfg; bad.carveout_size = 0x00400000ULL; /* < 6 MiB */
    assert(liuqin_iris2_validate_hw_config(&bad) == LIUQIN_IRIS2_ERR_BOUNDS);

    bad = cfg; bad.fw_image_size = (uint32_t)cfg.carveout_size + 4096u;
    assert(liuqin_iris2_validate_hw_config(&bad) == LIUQIN_IRIS2_ERR_BAD_FIRMWARE);

    bad = cfg; bad.smmu_smr_mask = 0x0000u;
    assert(liuqin_iris2_validate_hw_config(&bad) == LIUQIN_IRIS2_ERR_INVALID_ARG);

    bad = cfg; bad.sfr_iova = cfg.qtbl_iova;
    assert(liuqin_iris2_validate_hw_config(&bad) == LIUQIN_IRIS2_ERR_OVERLAP);

    bad = cfg; bad.qtbl_iova = 0x01000100ULL; /* Non-4KiB aligned */
    assert(liuqin_iris2_validate_hw_config(&bad) == LIUQIN_IRIS2_ERR_UNALIGNED);

    /* ELF32 / ELF64 vpu20_4v.mbn image validation */
    uint8_t elf32[128];
    memset(elf32, 0, sizeof(elf32));
    elf32[0] = 0x7Fu; elf32[1] = 'E'; elf32[2] = 'L'; elf32[3] = 'F';
    elf32[4] = 1u; /* ELF32 */
    elf32[5] = 1u; /* LE */
    elf32[6] = 1u; /* EV_CURRENT */
    elf32[28] = 52u; /* e_phoff */
    elf32[42] = 32u; /* e_phentsize */
    elf32[44] = 2u;  /* e_phnum -> 52 + 64 = 116 <= 128 */
    assert(liuqin_iris2_validate_firmware_image(elf32, sizeof(elf32), cfg.carveout_size)
           == LIUQIN_IRIS2_OK);
    /* Oversized pht rejected */
    elf32[44] = 10u;
    assert(liuqin_iris2_validate_firmware_image(elf32, sizeof(elf32), cfg.carveout_size)
           == LIUQIN_IRIS2_ERR_BAD_FIRMWARE);
    elf32[44] = 2u;
    /* Bad magic rejected */
    elf32[0] = 0x00u;
    assert(liuqin_iris2_validate_firmware_image(elf32, sizeof(elf32), cfg.carveout_size)
           == LIUQIN_IRIS2_ERR_BAD_FIRMWARE);

    /* MMIO register boot sequence */
    FakeIrisMmio mm;
    memset(&mm, 0, sizeof(mm));
    mm.hw_version              = 0x20000001u; /* Iris2 / VPU2 */
    mm.wrapper_intr_mask       = 0xFFFFFFFFu;
    mm.wrapper_preset          = 0xDEADu;
    mm.ctrl_polls_remaining    = 3u;
    mm.ctrl_status_after_polls = LIUQIN_IRIS2_CTRL_STATUS_INIT_DONE;

    LiuqinIris2MmioIo io = { fake_mmio_rd, fake_mmio_wr, fake_mmio_delay, &mm };
    const uint32_t q_bytes = (uint32_t)liuqin_iris2_ifaceq_required_bytes(1024u);
    uint32_t hw_ver = 0u, ctrl_st = 0u;
    assert(liuqin_iris2_hw_setup_ifaceq_and_boot(&io, &cfg, q_bytes, 10u, &hw_ver, &ctrl_st)
           == LIUQIN_IRIS2_OK);
    assert(hw_ver == 0x20000001u && ctrl_st == LIUQIN_IRIS2_CTRL_STATUS_INIT_DONE);
    assert(mm.wrapper_preset == 0x0u);
    assert((mm.wrapper_intr_mask & (LIUQIN_IRIS2_INTR_A2H_BIT | LIUQIN_IRIS2_INTR_A2HWD_BIT)) == 0u);
    assert(mm.uc_region_addr == (uint32_t)cfg.qtbl_iova);
    assert((mm.uc_region_size % LIUQIN_IRIS2_UC_REGION_ALIGN) == 0u && mm.uc_region_size >= 1048576u);
    assert(mm.qtbl_addr == (uint32_t)cfg.qtbl_iova && mm.qtbl_info == LIUQIN_IRIS2_QTBL_ENABLE);
    assert(mm.sfr_addr == (uint32_t)cfg.sfr_iova + LIUQIN_IRIS2_VIDEO_ARCH_LX);
    assert(mm.ctrl_init == LIUQIN_IRIS2_CTRL_INIT_START && mm.sciacmdarg3 == 1u);
    assert(mm.h2x_softinten == LIUQIN_IRIS2_HOST2XTENSA_INTR_ENABLE && mm.x2rpmh == 0u);
    assert(mm.delay_total_us == 100u); /* 2 retries * 50 us */

    /* UC_REGION error & timeout detection */
    mm.ctrl_status = LIUQIN_IRIS2_CTRL_STATUS_ERR_UC_REGION;
    mm.ctrl_polls_remaining = 0u;
    assert(liuqin_iris2_hw_setup_ifaceq_and_boot(&io, &cfg, q_bytes, 5u, &hw_ver, &ctrl_st)
           == LIUQIN_IRIS2_ERR_UC_REGION);
    mm.ctrl_status = 0u;
    assert(liuqin_iris2_hw_setup_ifaceq_and_boot(&io, &cfg, q_bytes, 3u, &hw_ver, &ctrl_st)
           == LIUQIN_IRIS2_ERR_TIMEOUT);

    /* Doorbell, IRQ service (normal + watchdog), power-collapse LPI, and soft reset */
    assert(liuqin_iris2_hw_ring_doorbell(&io) == LIUQIN_IRIS2_OK && mm.doorbell_count == 1u);
    mm.wrapper_intr_status = LIUQIN_IRIS2_INTR_A2H_BIT;
    uint32_t ist = 0u; bool wd = false;
    assert(liuqin_iris2_hw_service_irq(&io, &ist, &wd) == LIUQIN_IRIS2_OK);
    assert(ist == LIUQIN_IRIS2_INTR_A2H_BIT && !wd && mm.irq_clear_count == 1u);

    mm.wrapper_intr_status = LIUQIN_IRIS2_INTR_A2HWD_BIT;
    assert(liuqin_iris2_hw_service_irq(&io, &ist, &wd) == LIUQIN_IRIS2_OK && wd);

    mm.ctrl_status = LIUQIN_IRIS2_CTRL_STATUS_PC_READY;
    mm.tz_cpu_status = LIUQIN_IRIS2_TZ_CPU_WFI_BIT;
    mm.wrapper_dbg_lpi_status = 1u;
    assert(liuqin_iris2_hw_power_collapse_prep(&io, 5u) == LIUQIN_IRIS2_OK);
    assert(mm.x2rpmh == (LIUQIN_IRIS2_X2RPMH_MSK_TENSILICA | LIUQIN_IRIS2_X2RPMH_MSK_CORE_PWR_ON));
    assert(mm.aon_mvp_noc_lpi_ctrl == LIUQIN_IRIS2_LPI_REQ_POWER_DOWN);
    assert(mm.wrapper_cpu_noc_lpi_ctrl == LIUQIN_IRIS2_LPI_REQ_POWER_DOWN);
    assert(mm.wrapper_dbg_lpi_status == 0u && mm.soft_reset_pulses == 1u);

    assert(liuqin_iris2_hw_soft_reset(&io, 5u) == LIUQIN_IRIS2_OK && mm.soft_reset_pulses == 2u);
}

static void test_ifaceq_wrap_and_malformed_rejection(void)
{
    static uint64_t backing_aligned[1024]; /* 8 KiB, 8-byte aligned */
    const uint32_t qsz = 512u;
    const size_t req = liuqin_iris2_ifaceq_required_bytes(qsz);
    assert(req == 4096u);

    LiuqinIris2IfaceQueues ifq;
    /* Reject non-power-of-two, too-small backing, unaligned IOVA */
    assert(liuqin_iris2_ifaceq_init(&ifq, backing_aligned, req, 0x01000000ULL, 300u)
           == LIUQIN_IRIS2_ERR_BOUNDS);
    assert(liuqin_iris2_ifaceq_init(&ifq, backing_aligned, req - 1u, 0x01000000ULL, qsz)
           == LIUQIN_IRIS2_ERR_BOUNDS);
    assert(liuqin_iris2_ifaceq_init(&ifq, backing_aligned, req, 0x01000100ULL, qsz)
           == LIUQIN_IRIS2_ERR_UNALIGNED);

    assert(liuqin_iris2_ifaceq_init(&ifq, backing_aligned, sizeof(backing_aligned),
                                    0x01000000ULL, qsz) == LIUQIN_IRIS2_OK);
    assert(ifq.qtbl->size == 456u && ifq.qtbl->qhdr0_offset == 288u &&
           ifq.qtbl->qhdr_size == 56u && ifq.qtbl->num_q == 3u);
    assert(ifq.q[LIUQIN_IRIS2_Q_CMD].qhdr->rx_req == 1u);
    assert(ifq.q[LIUQIN_IRIS2_Q_DBG].qhdr->rx_req == 0u);

    /* Stress wrap-around on CMDQ, MSGQ, DBGQ with varying packet sizes */
    uint8_t tx[256], rx[256];
    for (uint32_t qid = 0u; qid < LIUQIN_IRIS2_Q_COUNT; ++qid) {
        for (uint32_t iter = 0u; iter < 60u; ++iter) {
            uint32_t plen = 0u;
            if ((iter % 3u) == 0u) {
                assert(liuqin_iris2_hfi_encode_session_init(
                           iter + 1u, LIUQIN_IRIS2_DOMAIN_DECODE, LIUQIN_IRIS2_CODEC_HEVC_10BIT,
                           tx, sizeof(tx), &plen) == LIUQIN_IRIS2_OK);
            } else if ((iter % 3u) == 1u) {
                LiuqinIris2BufferCmd bc;
                memset(&bc, 0, sizeof(bc));
                bc.session_id   = iter + 1u;
                bc.iova         = 0x02000000ULL;
                bc.alloc_len    = 65536u;
                bc.filled_len   = 4096u;
                bc.tag          = iter;
                bc.timestamp_ns = 1000000ULL * (uint64_t)(iter + 1u);
                assert(liuqin_iris2_hfi_encode_empty_buffer(&bc, tx, sizeof(tx), &plen)
                       == LIUQIN_IRIS2_OK);
            } else {
                assert(liuqin_iris2_hfi_encode_msg_image_version(
                           "VIDEO.VPU.2.0-00142-SM8475", tx, sizeof(tx), &plen)
                       == LIUQIN_IRIS2_OK);
            }

            assert(liuqin_iris2_ifaceq_write(&ifq, (LiuqinIris2QueueId)qid, tx, plen)
                   == LIUQIN_IRIS2_OK);
            uint32_t got = 0u;
            assert(liuqin_iris2_ifaceq_read(&ifq, (LiuqinIris2QueueId)qid, rx, sizeof(rx), &got)
                   == LIUQIN_IRIS2_OK);
            assert(got == plen && memcmp(tx, rx, plen) == 0);
        }
        assert(ifq.q[qid].wrap_count >= 10ULL);
    }

    /* Fill CMDQ until FULL -> atomic rejection preserves write_idx & sets tx_req */
    uint32_t slen = 0u;
    assert(liuqin_iris2_hfi_encode_sys_init(1u, tx, sizeof(tx), &slen) == LIUQIN_IRIS2_OK);
    uint32_t pushed = 0u;
    while (liuqin_iris2_ifaceq_write(&ifq, LIUQIN_IRIS2_Q_CMD, tx, slen) == LIUQIN_IRIS2_OK) {
        pushed++;
    }
    assert(pushed == (512u - 4u) / 12u);
    const uint32_t saved_w = ifq.q[LIUQIN_IRIS2_Q_CMD].qhdr->write_idx;
    assert(liuqin_iris2_ifaceq_write(&ifq, LIUQIN_IRIS2_Q_CMD, tx, slen)
           == LIUQIN_IRIS2_ERR_QUEUE_FULL);
    assert(ifq.q[LIUQIN_IRIS2_Q_CMD].qhdr->write_idx == saved_w &&
           ifq.q[LIUQIN_IRIS2_Q_CMD].qhdr->tx_req == 1u);

    /* Reject malformed header size != pkt_bytes and unaligned / oversized sizes */
    tx[0] = 99u;
    assert(liuqin_iris2_ifaceq_write(&ifq, LIUQIN_IRIS2_Q_MSG, tx, slen)
           == LIUQIN_IRIS2_ERR_BAD_PACKET);
    assert(liuqin_iris2_ifaceq_write(&ifq, LIUQIN_IRIS2_Q_MSG, tx, 10u)
           == LIUQIN_IRIS2_ERR_BAD_PACKET);
    assert(liuqin_iris2_ifaceq_write(&ifq, LIUQIN_IRIS2_Q_MSG, tx, LIUQIN_IRIS2_MAX_PKT_SIZE + 4u)
           == LIUQIN_IRIS2_ERR_BAD_PACKET);

    /* Corrupt read_idx out of bounds rejected cleanly */
    liuqin_iris2_ifaceq_reset(&ifq);
    ifq.q[LIUQIN_IRIS2_Q_MSG].qhdr->write_idx = 9999u;
    uint32_t got = 0u;
    assert(liuqin_iris2_ifaceq_read(&ifq, LIUQIN_IRIS2_Q_MSG, rx, sizeof(rx), &got)
           == LIUQIN_IRIS2_ERR_QUEUE_CORRUPT);

    /* Corrupt firmware packet whose header length exceeds used bytes in ring */
    liuqin_iris2_ifaceq_reset(&ifq);
    uint32_t bad_sz = 128u;
    memcpy(ifq.q[LIUQIN_IRIS2_Q_MSG].ring_cpu, &bad_sz, 4u);
    ifq.q[LIUQIN_IRIS2_Q_MSG].qhdr->write_idx = 4u; /* Only 16 bytes available */
    assert(liuqin_iris2_ifaceq_read(&ifq, LIUQIN_IRIS2_Q_MSG, rx, sizeof(rx), &got)
           == LIUQIN_IRIS2_ERR_BAD_PACKET);
}

static void test_hfi_packet_codec_and_malformed(void)
{
    uint8_t buf[256];
    uint32_t len = 0u;
    LiuqinIris2HfiDecodedPacket dec;

    /* SYS_INIT, IMAGE_VERSION, PC_PREP */
    assert(liuqin_iris2_hfi_encode_sys_init(LIUQIN_IRIS2_VIDEO_ARCH_OX, buf, sizeof(buf), &len)
           == LIUQIN_IRIS2_OK && len == 12u);
    assert(liuqin_iris2_hfi_decode_packet(buf, len, &dec) == LIUQIN_IRIS2_OK &&
           dec.pkt_type == LIUQIN_HFI_CMD_SYS_INIT && dec.u.sys_init.arch_type == 1u);

    assert(liuqin_iris2_hfi_encode_sys_image_version_req(buf, sizeof(buf), &len) == LIUQIN_IRIS2_OK);
    assert(liuqin_iris2_hfi_decode_packet(buf, len, &dec) == LIUQIN_IRIS2_OK &&
           dec.u.sys_prop.property_id == LIUQIN_HFI_PROP_SYS_IMAGE_VERSION);

    assert(liuqin_iris2_hfi_encode_msg_image_version("VIDEO.VPU.2.0-LIUQIN", buf, sizeof(buf), &len)
           == LIUQIN_IRIS2_OK);
    assert(liuqin_iris2_hfi_decode_packet(buf, len, &dec) == LIUQIN_IRIS2_OK &&
           strcmp(dec.u.sys_prop.fw_version, "VIDEO.VPU.2.0-LIUQIN") == 0);

    assert(liuqin_iris2_hfi_encode_sys_pc_prep(buf, sizeof(buf), &len) == LIUQIN_IRIS2_OK && len == 8u);
    assert(liuqin_iris2_hfi_decode_packet(buf, len, &dec) == LIUQIN_IRIS2_OK &&
           dec.pkt_type == LIUQIN_HFI_CMD_SYS_PC_PREP);

    /* SESSION_INIT across Decode/Encode x H.264/HEVC/HEVC-10bit/VP9 */
    assert(liuqin_iris2_hfi_encode_session_init(7u, LIUQIN_IRIS2_DOMAIN_DECODE, LIUQIN_IRIS2_CODEC_VP9,
                                                buf, sizeof(buf), &len) == LIUQIN_IRIS2_OK);
    assert(liuqin_iris2_hfi_decode_packet(buf, len, &dec) == LIUQIN_IRIS2_OK &&
           dec.session_id == 7u && dec.u.session_init.session_codec == LIUQIN_HFI_VIDEO_CODEC_VP9);
    assert(liuqin_iris2_hfi_encode_session_init(7u, LIUQIN_IRIS2_DOMAIN_ENCODE, LIUQIN_IRIS2_CODEC_VP9,
                                                buf, sizeof(buf), &len) == LIUQIN_IRIS2_ERR_UNSUPPORTED);

    /* EMPTY_BUFFER compressed & uncompressed + FILL_BUFFER_DONE compressed & uncompressed */
    LiuqinIris2BufferCmd bc;
    memset(&bc, 0, sizeof(bc));
    bc.session_id = 3u; bc.iova = 0x04000000ULL; bc.alloc_len = 1048576u;
    bc.filled_len = 8192u; bc.tag = 42u; bc.timestamp_ns = 0x1122334455667788ULL;
    bc.uncompressed = true;
    assert(liuqin_iris2_hfi_encode_empty_buffer(&bc, buf, sizeof(buf), &len) == LIUQIN_IRIS2_OK &&
           len == 64u);
    assert(liuqin_iris2_hfi_decode_packet(buf, len, &dec) == LIUQIN_IRIS2_OK &&
           dec.u.buf_cmd.uncompressed && dec.u.buf_cmd.timestamp_ns == 0x1122334455667788ULL &&
           dec.u.buf_cmd.iova == 0x04000000ULL && dec.u.buf_cmd.tag == 42u);

    LiuqinIris2BufferDone bd;
    memset(&bd, 0, sizeof(bd));
    bd.session_id = 3u; bd.iova = 0x05000000ULL; bd.alloc_len = 16777216u;
    bd.filled_len = 12441600u; bd.frame_width = 3840u; bd.frame_height = 2160u;
    bd.tag = 99u; bd.timestamp_ns = 33333333ULL; bd.compressed = false;
    assert(liuqin_iris2_hfi_encode_msg_fill_buf_done(&bd, buf, sizeof(buf), &len) == LIUQIN_IRIS2_OK &&
           len == 100u);
    assert(liuqin_iris2_hfi_decode_packet(buf, len, &dec) == LIUQIN_IRIS2_OK &&
           !dec.u.buf_done.compressed && dec.u.buf_done.frame_width == 3840u &&
           dec.u.buf_done.frame_height == 2160u && dec.u.buf_done.tag == 99u);

    bd.compressed = true;
    assert(liuqin_iris2_hfi_encode_msg_fill_buf_done(&bd, buf, sizeof(buf), &len) == LIUQIN_IRIS2_OK &&
           len == 72u);
    assert(liuqin_iris2_hfi_decode_packet(buf, len, &dec) == LIUQIN_IRIS2_OK &&
           dec.u.buf_done.compressed && dec.u.buf_done.tag == 99u);

    /* EVENT_NOTIFY: SEQ_CHANGED with full property list + SYS_ERROR + DEBUG */
    LiuqinIris2EventNotify evt;
    memset(&evt, 0, sizeof(evt));
    evt.session_id            = 5u;
    evt.event_id              = LIUQIN_HFI_EVENT_SESSION_SEQ_CHANGED;
    evt.seq.sufficient_buffers = false;
    evt.seq.has_frame_size    = true;  evt.seq.width = 3840u; evt.seq.height = 2160u;
    evt.seq.has_bit_depth     = true;  evt.seq.bit_depth = 10u;
    evt.seq.has_dpb_count     = true;  evt.seq.dpb_min_count = 8u;
    evt.seq.has_crop          = true;  evt.seq.crop_width = 3840u; evt.seq.crop_height = 2160u;
    assert(liuqin_iris2_hfi_encode_msg_event_notify(&evt, buf, sizeof(buf), &len) == LIUQIN_IRIS2_OK);
    assert(liuqin_iris2_hfi_decode_packet(buf, len, &dec) == LIUQIN_IRIS2_OK);
    assert(dec.u.event.event_id == LIUQIN_HFI_EVENT_SESSION_SEQ_CHANGED &&
           !dec.u.event.seq.sufficient_buffers &&
           dec.u.event.seq.width == 3840u && dec.u.event.seq.height == 2160u &&
           dec.u.event.seq.bit_depth == 10u && dec.u.event.seq.dpb_min_count == 8u &&
           dec.u.event.seq.crop_width == 3840u);

    /* Truncated SEQ_CHANGED packet & unknown property ID rejected */
    assert(liuqin_iris2_hfi_decode_packet(buf, len - 4u, &dec) == LIUQIN_IRIS2_ERR_BAD_PACKET);
    /* Corrupt hdr size to match truncated length -> still fails property parser! */
    uint32_t trunc_len = len - 4u;
    buf[0] = (uint8_t)(trunc_len & 0xFFu);
    buf[1] = (uint8_t)((trunc_len >> 8u) & 0xFFu);
    assert(liuqin_iris2_hfi_decode_packet(buf, trunc_len, &dec) == LIUQIN_IRIS2_ERR_BAD_PACKET);

    /* Unknown packet type & unaligned length rejected */
    uint8_t bogus[12] = { 12, 0, 0, 0, 0xFF, 0xEE, 0xDD, 0xCC, 1, 0, 0, 0 };
    assert(liuqin_iris2_hfi_decode_packet(bogus, 12u, &dec) == LIUQIN_IRIS2_ERR_BAD_PACKET);
    assert(liuqin_iris2_hfi_decode_packet(bogus, 10u, &dec) == LIUQIN_IRIS2_ERR_BAD_PACKET);

    /* SYS_DEBUG round-trip */
    assert(liuqin_iris2_hfi_encode_msg_sys_debug(1u, 123456ULL, "iris2: vpp4 ok",
                                                 buf, sizeof(buf), &len) == LIUQIN_IRIS2_OK);
    assert(liuqin_iris2_hfi_decode_packet(buf, len, &dec) == LIUQIN_IRIS2_OK &&
           strcmp(dec.u.dbg.text, "iris2: vpp4 ok") == 0);
}

static void test_surface_ubwc4_and_caps(void)
{
    static const struct {
        uint32_t w;
        uint32_t h;
    } resolutions[] = {
        { 1280u,  720u }, /* 720p */
        { 1920u, 1080u }, /* 1080p */
        { 2880u, 1800u }, /* Xiaomi Pad 6 Pro native landscape */
        { 3840u, 2160u }, /* 4K UHD */
    };
    static const LiuqinIris2PixelFormat fmts[] = {
        LIUQIN_IRIS2_PIXFMT_NV12,
        LIUQIN_IRIS2_PIXFMT_NV12_UBWC,
        LIUQIN_IRIS2_PIXFMT_P010,
        LIUQIN_IRIS2_PIXFMT_TP10_UBWC,
    };

    for (size_t ri = 0u; ri < sizeof(resolutions) / sizeof(resolutions[0]); ++ri) {
        const uint32_t w = resolutions[ri].w;
        const uint32_t h = resolutions[ri].h;
        for (size_t fi = 0u; fi < sizeof(fmts) / sizeof(fmts[0]); ++fi) {
            LiuqinIris2SurfaceLayout lay;
            assert(liuqin_iris2_calc_surface_layout(w, h, fmts[fi], &lay) == LIUQIN_IRIS2_OK);
            assert((lay.y_plane_offset % 4096ULL) == 0ULL && (lay.y_plane_size % 4096ULL) == 0ULL);
            assert((lay.uv_plane_offset % 4096ULL) == 0ULL && (lay.uv_plane_size % 4096ULL) == 0ULL);
            assert((lay.total_size % 4096ULL) == 0ULL);
            if (lay.is_ubwc) {
                assert((lay.y_meta_offset % 4096ULL) == 0ULL && (lay.y_meta_size % 4096ULL) == 0ULL);
                assert((lay.uv_meta_offset % 4096ULL) == 0ULL && (lay.uv_meta_size % 4096ULL) == 0ULL);
                assert(lay.y_plane_offset == lay.y_meta_size);
                assert(lay.uv_meta_offset == lay.y_plane_offset + lay.y_plane_size);
                assert(lay.uv_plane_offset == lay.uv_meta_offset + lay.uv_meta_size);
                assert(lay.total_size == lay.uv_plane_offset + lay.uv_plane_size);
                assert(lay.ubwc_version == 4u && lay.highest_bank_bit == 16u &&
                       lay.ubwc_swizzle == 6u && lay.macrotile_mode == 1u);
                assert((lay.y_meta_stride % 64u) == 0u && (lay.y_meta_scanlines % 16u) == 0u);
                assert((lay.uv_meta_stride % 64u) == 0u && (lay.uv_meta_scanlines % 16u) == 0u);
            } else {
                assert(lay.y_meta_size == 0ULL && lay.uv_meta_size == 0ULL);
                assert(lay.y_plane_offset == 0ULL && lay.uv_plane_offset == lay.y_plane_size);
                assert(lay.total_size == lay.y_plane_size + lay.uv_plane_size);
            }
        }
    }

    /* Hand-verified exact numbers for 4K (3840x2160) across all 4 formats */
    LiuqinIris2SurfaceLayout l;
    /* 1. 4K NV12: y_stride=3840, y_scan=2176 -> Y=8,355,840; uv_stride=3840, uv_scan=1088 -> UV=4,177,920 */
    assert(liuqin_iris2_calc_surface_layout(3840u, 2160u, LIUQIN_IRIS2_PIXFMT_NV12, &l) == LIUQIN_IRIS2_OK);
    assert(l.y_stride_bytes == 3840u && l.y_scanlines == 2176u && l.y_plane_size == 8355840ULL);
    assert(l.uv_stride_bytes == 3840u && l.uv_scanlines == 1088u && l.uv_plane_size == 4177920ULL);
    assert(l.total_size == 12533760ULL);

    /* 2. 4K NV12-UBWC (32x8 Y / 16x8 UV tiles):
     *    y_meta: ceil(3840/32)=120 -> align64=128; ceil(2160/8)=270 -> align16=272; 128*272=34816 -> align4K=36864
     *    y_data: 3840 * 2176 = 8355840
     *    uv_meta: ceil(1920/16)=120 -> align64=128; ceil(1080/8)=135 -> align16=144; 128*144=18432 -> align4K=20480
     *    uv_data: 3840 * align32(1080)=1088 -> 4177920
     */
    assert(liuqin_iris2_calc_surface_layout(3840u, 2160u, LIUQIN_IRIS2_PIXFMT_NV12_UBWC, &l) == LIUQIN_IRIS2_OK);
    assert(l.y_tile_w == 32u && l.y_tile_h == 8u && l.uv_tile_w == 16u && l.uv_tile_h == 8u);
    assert(l.y_meta_stride == 128u && l.y_meta_scanlines == 272u && l.y_meta_size == 36864ULL);
    assert(l.y_plane_size == 8355840ULL);
    assert(l.uv_meta_stride == 128u && l.uv_meta_scanlines == 144u && l.uv_meta_size == 20480ULL);
    assert(l.uv_plane_size == 4177920ULL);
    assert(l.total_size == 36864ULL + 8355840ULL + 20480ULL + 4177920ULL);

    /* 3. 4K P010: y_stride=align256(7680)=7680, y_scan=2176 -> 16711680; uv=8355840; total=25067520 */
    assert(liuqin_iris2_calc_surface_layout(3840u, 2160u, LIUQIN_IRIS2_PIXFMT_P010, &l) == LIUQIN_IRIS2_OK);
    assert(l.bit_depth == 10u && l.y_stride_bytes == 7680u && l.y_plane_size == 16711680ULL);
    assert(l.uv_stride_bytes == 7680u && l.uv_plane_size == 8355840ULL && l.total_size == 25067520ULL);

    /* 4. 4K TP10-UBWC (48x4 Y / 24x4 UV tiles, 192-px LAL -> 5120 B stride):
     *    aligned_pels = align192(3840) = 3840 -> 3840*4/3 = 5120 (divisible by 256!)
     *    y_meta: ceil(3840/48)=80 -> align64=128; ceil(2160/4)=540 -> align16=544 -> 128*544=69632 (17*4096)
     *    y_data: 5120 * 2176 = 11141120
     *    uv_meta: ceil(1920/24)=80 -> 128; ceil(1080/4)=270 -> 272 -> 128*272=34816 -> align4K=36864
     *    uv_data: 5120 * 1088 = 5570560
     */
    assert(liuqin_iris2_calc_surface_layout(3840u, 2160u, LIUQIN_IRIS2_PIXFMT_TP10_UBWC, &l) == LIUQIN_IRIS2_OK);
    assert(l.y_tile_w == 48u && l.y_tile_h == 4u && l.uv_tile_w == 24u && l.uv_tile_h == 4u);
    assert(l.y_stride_bytes == 5120u && (l.y_stride_bytes % 256u) == 0u);
    assert(l.y_meta_stride == 128u && l.y_meta_scanlines == 544u && l.y_meta_size == 69632ULL);
    assert(l.y_plane_size == 11141120ULL && l.uv_meta_size == 36864ULL && l.uv_plane_size == 5570560ULL);
    assert(l.total_size == 69632ULL + 11141120ULL + 36864ULL + 5570560ULL);

    /* Odd dimensions & out-of-range rejected */
    assert(liuqin_iris2_calc_surface_layout(1921u, 1080u, LIUQIN_IRIS2_PIXFMT_NV12, &l)
           == LIUQIN_IRIS2_ERR_UNALIGNED);
    assert(liuqin_iris2_calc_surface_layout(64u, 64u, LIUQIN_IRIS2_PIXFMT_NV12, &l)
           == LIUQIN_IRIS2_ERR_BOUNDS);

    /* SM8475 Iris2 capability & throughput limits */
    LiuqinIris2StreamConfig sc;
    LiuqinIris2CapCheckResult cap;

    /* 4K@60 H.264 / HEVC / HEVC-10bit / VP9 decode -> PASS */
    memset(&sc, 0, sizeof(sc));
    sc.domain = LIUQIN_IRIS2_DOMAIN_DECODE; sc.width = 3840u; sc.height = 2160u; sc.fps = 60u;
    sc.codec = LIUQIN_IRIS2_CODEC_H264; sc.pixel_format = LIUQIN_IRIS2_PIXFMT_NV12_UBWC;
    assert(liuqin_iris2_validate_stream_caps(&sc, &cap) == LIUQIN_IRIS2_OK);
    assert(cap.mbpf == 32400u && cap.mbps == 1944000u && cap.required_opp_hz == LIUQIN_IRIS2_OPP_HZ_SVS);

    sc.codec = LIUQIN_IRIS2_CODEC_HEVC_10BIT; sc.pixel_format = LIUQIN_IRIS2_PIXFMT_TP10_UBWC;
    assert(liuqin_iris2_validate_stream_caps(&sc, &cap) == LIUQIN_IRIS2_OK);

    sc.codec = LIUQIN_IRIS2_CODEC_VP9; sc.pixel_format = LIUQIN_IRIS2_PIXFMT_P010;
    assert(liuqin_iris2_validate_stream_caps(&sc, &cap) == LIUQIN_IRIS2_OK);

    /* 4K@30 H.264 / HEVC / HEVC-10bit encode -> PASS */
    sc.domain = LIUQIN_IRIS2_DOMAIN_ENCODE; sc.fps = 30u;
    sc.codec = LIUQIN_IRIS2_CODEC_HEVC_10BIT; sc.pixel_format = LIUQIN_IRIS2_PIXFMT_P010;
    assert(liuqin_iris2_validate_stream_caps(&sc, &cap) == LIUQIN_IRIS2_OK);
    assert(cap.mbps == 972000u && cap.required_opp_hz == LIUQIN_IRIS2_OPP_HZ_SVS);

    /* Over-cap rejections: 4K@60 encode, VP9 encode, 8K@60 decode, bit-depth mismatch */
    sc.fps = 60u;
    assert(liuqin_iris2_validate_stream_caps(&sc, &cap) == LIUQIN_IRIS2_ERR_CAPS_EXCEEDED);
    sc.fps = 30u; sc.codec = LIUQIN_IRIS2_CODEC_VP9;
    assert(liuqin_iris2_validate_stream_caps(&sc, &cap) == LIUQIN_IRIS2_ERR_UNSUPPORTED);
    sc.domain = LIUQIN_IRIS2_DOMAIN_DECODE; sc.codec = LIUQIN_IRIS2_CODEC_HEVC;
    sc.pixel_format = LIUQIN_IRIS2_PIXFMT_NV12_UBWC; sc.width = 7680u; sc.height = 4320u; sc.fps = 60u;
    assert(liuqin_iris2_validate_stream_caps(&sc, &cap) == LIUQIN_IRIS2_ERR_CAPS_EXCEEDED);
    sc.fps = 30u; /* 8K@30 decode fits hardware cap (3,888,000 MB/s <= 4,147,200) */
    assert(liuqin_iris2_validate_stream_caps(&sc, &cap) == LIUQIN_IRIS2_OK);
    sc.codec = LIUQIN_IRIS2_CODEC_H264; sc.pixel_format = LIUQIN_IRIS2_PIXFMT_P010;
    assert(liuqin_iris2_validate_stream_caps(&sc, &cap) == LIUQIN_IRIS2_ERR_UNSUPPORTED);
}

/* Simulated VPU firmware responder draining CMDQ into MSGQ */
static uint32_t sim_vpu_step(LiuqinIris2IfaceQueues *ifq)
{
    uint8_t cmd_raw[LIUQIN_IRIS2_MAX_PKT_SIZE];
    uint8_t rsp_raw[LIUQIN_IRIS2_MAX_PKT_SIZE];
    uint32_t processed = 0u;
    uint32_t cmd_len = 0u;

    while (liuqin_iris2_ifaceq_read(ifq, LIUQIN_IRIS2_Q_CMD, cmd_raw,
                                    sizeof(cmd_raw), &cmd_len) == LIUQIN_IRIS2_OK) {
        LiuqinIris2HfiDecodedPacket dec;
        assert(liuqin_iris2_hfi_decode_packet(cmd_raw, cmd_len, &dec) == LIUQIN_IRIS2_OK);
        uint32_t rlen = 0u;
        bool send = true;

        switch (dec.pkt_type) {
        case LIUQIN_HFI_CMD_SYS_INIT:
            assert(liuqin_iris2_hfi_encode_msg_sys_init_done(LIUQIN_HFI_ERR_NONE, rsp_raw, sizeof(rsp_raw), &rlen)
                   == LIUQIN_IRIS2_OK);
            break;
        case LIUQIN_HFI_CMD_SYS_GET_PROPERTY:
            assert(liuqin_iris2_hfi_encode_msg_image_version("VIDEO.VPU.2.0-00142-SM8475", rsp_raw, sizeof(rsp_raw), &rlen)
                   == LIUQIN_IRIS2_OK);
            break;
        case LIUQIN_HFI_CMD_SYS_PC_PREP:
            assert(liuqin_iris2_hfi_encode_msg_sys_pc_prep_done(LIUQIN_HFI_ERR_NONE, rsp_raw, sizeof(rsp_raw), &rlen)
                   == LIUQIN_IRIS2_OK);
            break;
        case LIUQIN_HFI_CMD_SYS_SESSION_INIT:
            assert(liuqin_iris2_hfi_encode_msg_session_done(LIUQIN_HFI_MSG_SYS_SESSION_INIT, dec.session_id,
                                                            LIUQIN_HFI_ERR_NONE, 0u, true, rsp_raw, sizeof(rsp_raw), &rlen)
                   == LIUQIN_IRIS2_OK);
            break;
        case LIUQIN_HFI_CMD_SESSION_LOAD_RESOURCES:
            assert(liuqin_iris2_hfi_encode_msg_session_done(LIUQIN_HFI_MSG_SESSION_LOAD_RESOURCES, dec.session_id,
                                                            LIUQIN_HFI_ERR_NONE, 0u, false, rsp_raw, sizeof(rsp_raw), &rlen)
                   == LIUQIN_IRIS2_OK);
            break;
        case LIUQIN_HFI_CMD_SESSION_START:
            assert(liuqin_iris2_hfi_encode_msg_session_done(LIUQIN_HFI_MSG_SESSION_START, dec.session_id,
                                                            LIUQIN_HFI_ERR_NONE, 0u, false, rsp_raw, sizeof(rsp_raw), &rlen)
                   == LIUQIN_IRIS2_OK);
            break;
        case LIUQIN_HFI_CMD_SESSION_STOP:
            assert(liuqin_iris2_hfi_encode_msg_session_done(LIUQIN_HFI_MSG_SESSION_STOP, dec.session_id,
                                                            LIUQIN_HFI_ERR_NONE, 0u, false, rsp_raw, sizeof(rsp_raw), &rlen)
                   == LIUQIN_IRIS2_OK);
            break;
        case LIUQIN_HFI_CMD_SYS_SESSION_END:
            assert(liuqin_iris2_hfi_encode_msg_session_done(LIUQIN_HFI_MSG_SYS_SESSION_END, dec.session_id,
                                                            LIUQIN_HFI_ERR_NONE, 0u, false, rsp_raw, sizeof(rsp_raw), &rlen)
                   == LIUQIN_IRIS2_OK);
            break;
        case LIUQIN_HFI_CMD_SESSION_FLUSH:
            assert(liuqin_iris2_hfi_encode_msg_session_done(LIUQIN_HFI_MSG_SESSION_FLUSH, dec.session_id,
                                                            LIUQIN_HFI_ERR_NONE, dec.u.flush.flush_type, true,
                                                            rsp_raw, sizeof(rsp_raw), &rlen)
                   == LIUQIN_IRIS2_OK);
            break;
        case LIUQIN_HFI_CMD_SESSION_EMPTY_BUFFER: {
            LiuqinIris2BufferDone d;
            memset(&d, 0, sizeof(d));
            d.session_id = dec.session_id; d.iova = dec.u.buf_cmd.iova;
            d.filled_len = dec.u.buf_cmd.filled_len; d.tag = dec.u.buf_cmd.tag;
            assert(liuqin_iris2_hfi_encode_msg_empty_buf_done(&d, rsp_raw, sizeof(rsp_raw), &rlen)
                   == LIUQIN_IRIS2_OK);
            break;
        }
        case LIUQIN_HFI_CMD_SESSION_FILL_BUFFER: {
            LiuqinIris2BufferDone d;
            memset(&d, 0, sizeof(d));
            d.session_id = dec.session_id; d.iova = dec.u.buf_cmd.iova;
            d.alloc_len = dec.u.buf_cmd.alloc_len; d.filled_len = dec.u.buf_cmd.alloc_len;
            d.tag = dec.u.buf_cmd.tag; d.compressed = false;
            d.frame_width = 1920u; d.frame_height = 1080u;
            assert(liuqin_iris2_hfi_encode_msg_fill_buf_done(&d, rsp_raw, sizeof(rsp_raw), &rlen)
                   == LIUQIN_IRIS2_OK);
            break;
        }
        default:
            send = false;
            break;
        }
        if (send) {
            assert(liuqin_iris2_ifaceq_write(ifq, LIUQIN_IRIS2_Q_MSG, rsp_raw, rlen) == LIUQIN_IRIS2_OK);
        }
        processed++;
    }
    return processed;
}

static void test_multisession_seq_changed_and_recovery(void)
{
    static uint64_t ifq_mem[4096]; /* 32 KiB */
    FakeIrisMmio mm;
    memset(&mm, 0, sizeof(mm));
    mm.hw_version              = 0x20000001u;
    mm.wrapper_intr_mask       = 0xFFFFFFFFu;
    mm.ctrl_status             = LIUQIN_IRIS2_CTRL_STATUS_INIT_DONE;
    LiuqinIris2MmioIo io = { fake_mmio_rd, fake_mmio_wr, fake_mmio_delay, &mm };

    LiuqinIris2HwConfig hcfg;
    liuqin_iris2_default_hw_config(&hcfg);

    LiuqinIris2Core core;
    assert(liuqin_iris2_core_init(&core, &hcfg, &io, ifq_mem, sizeof(ifq_mem),
                                  4096u, 500000000ULL) == LIUQIN_IRIS2_OK);
    assert(liuqin_iris2_core_boot_hw(&core, 10u, 1000ULL) == LIUQIN_IRIS2_OK);
    assert(core.state == LIUQIN_IRIS2_CORE_BOOTED);

    assert(sim_vpu_step(&core.ifq) == 2u);
    uint32_t msgs = 0u;
    assert(liuqin_iris2_core_process_all_msgs(&core, 2000ULL, &msgs) == LIUQIN_IRIS2_OK && msgs == 2u);
    assert(core.state == LIUQIN_IRIS2_CORE_READY);
    assert(strcmp(core.fw_version, "VIDEO.VPU.2.0-00142-SM8475") == 0);

    /* Open 8 concurrent sessions (decode + encode mix); 9th must fail MAX_SESSIONS */
    uint32_t sids[LIUQIN_IRIS2_MAX_SESSIONS];
    for (uint32_t i = 0u; i < LIUQIN_IRIS2_MAX_SESSIONS; ++i) {
        LiuqinIris2StreamConfig sc;
        memset(&sc, 0, sizeof(sc));
        if (i < 6u) {
            sc.domain = LIUQIN_IRIS2_DOMAIN_DECODE;
            sc.codec  = (i == 0u) ? LIUQIN_IRIS2_CODEC_HEVC
                      : (i == 1u) ? LIUQIN_IRIS2_CODEC_HEVC_10BIT
                      : (i == 2u) ? LIUQIN_IRIS2_CODEC_VP9
                                  : LIUQIN_IRIS2_CODEC_H264;
            sc.pixel_format = (sc.codec == LIUQIN_IRIS2_CODEC_HEVC_10BIT)
                                  ? LIUQIN_IRIS2_PIXFMT_TP10_UBWC
                                  : LIUQIN_IRIS2_PIXFMT_NV12_UBWC;
            sc.width = 1920u; sc.height = 1080u; sc.fps = 30u;
        } else {
            sc.domain       = LIUQIN_IRIS2_DOMAIN_ENCODE;
            sc.codec        = (i == 6u) ? LIUQIN_IRIS2_CODEC_H264 : LIUQIN_IRIS2_CODEC_HEVC;
            sc.pixel_format = LIUQIN_IRIS2_PIXFMT_NV12;
            sc.width = 1280u; sc.height = 720u; sc.fps = 30u;
        }
        assert(liuqin_iris2_session_open(&core, &sc, 3000ULL + i, &sids[i]) == LIUQIN_IRIS2_OK);
        sim_vpu_step(&core.ifq);
        assert(liuqin_iris2_core_process_all_msgs(&core, 3500ULL + i, &msgs) == LIUQIN_IRIS2_OK);
    }
    assert(core.active_sessions == 8u);

    LiuqinIris2StreamConfig extra = {
        LIUQIN_IRIS2_DOMAIN_DECODE, LIUQIN_IRIS2_CODEC_H264, LIUQIN_IRIS2_PIXFMT_NV12,
        1280u, 720u, 30u, 4u
    };
    uint32_t ninth = 0u;
    assert(liuqin_iris2_session_open(&core, &extra, 4000ULL, &ninth) == LIUQIN_IRIS2_ERR_MAX_SESSIONS);

    /* Drive session 0 (HEVC 1080p NV12-UBWC): OPEN -> LOADED -> RUNNING */
    const uint32_t s0 = sids[0];
    assert(liuqin_iris2_session_load_resources(&core, s0, 5000ULL) == LIUQIN_IRIS2_OK);
    assert(liuqin_iris2_session_start(&core, s0, 5010ULL) == LIUQIN_IRIS2_OK);
    sim_vpu_step(&core.ifq);
    assert(liuqin_iris2_core_process_all_msgs(&core, 5020ULL, &msgs) == LIUQIN_IRIS2_OK);
    assert(liuqin_iris2_session_find(&core, s0)->state == LIUQIN_IRIS2_SESS_RUNNING);

    /* Strict IOVA alignment, bounds, overlap, and surface-size enforcement */
    LiuqinIris2BufferCmd in_b, out_b;
    memset(&in_b, 0, sizeof(in_b));
    in_b.session_id = s0; in_b.alloc_len = 65536u; in_b.filled_len = 4096u; in_b.tag = 1u;

    in_b.iova = 0x03000010ULL; /* Unaligned */
    assert(liuqin_iris2_session_queue_input(&core, &in_b, 6000ULL) == LIUQIN_IRIS2_ERR_UNALIGNED);
    in_b.iova = hcfg.qtbl_iova; /* Overlaps IFACEQ */
    assert(liuqin_iris2_session_queue_input(&core, &in_b, 6000ULL) == LIUQIN_IRIS2_ERR_OVERLAP);
    in_b.iova = LIUQIN_IRIS2_IOVA_LIMIT; /* Out of aperture */
    assert(liuqin_iris2_session_queue_input(&core, &in_b, 6000ULL) == LIUQIN_IRIS2_ERR_IOVA);

    in_b.iova = 0x03000000ULL;
    assert(liuqin_iris2_session_queue_input(&core, &in_b, 6000ULL) == LIUQIN_IRIS2_OK);

    memset(&out_b, 0, sizeof(out_b));
    out_b.session_id = s0; out_b.iova = 0x04000000ULL; out_b.alloc_len = 4096u; /* Too small! */
    assert(liuqin_iris2_session_queue_output(&core, &out_b, 6010ULL) == LIUQIN_IRIS2_ERR_BOUNDS);
    out_b.alloc_len = (uint32_t)liuqin_iris2_session_find(&core, s0)->layout.total_size;
    assert(liuqin_iris2_session_queue_output(&core, &out_b, 6010ULL) == LIUQIN_IRIS2_OK);

    sim_vpu_step(&core.ifq);
    assert(liuqin_iris2_core_process_all_msgs(&core, 6020ULL, &msgs) == LIUQIN_IRIS2_OK && msgs == 2u);
    assert(core.total_frames_decoded == 1ULL);
    assert(liuqin_iris2_session_find(&core, s0)->inflight_inputs == 0u &&
           liuqin_iris2_session_find(&core, s0)->inflight_outputs == 0u);

    /* Dynamic Resolution Change (SEQ_CHANGED): 1080p 8-bit -> 4K 10-bit TP10-UBWC */
    LiuqinIris2EventNotify seq_evt;
    memset(&seq_evt, 0, sizeof(seq_evt));
    seq_evt.session_id            = s0;
    seq_evt.event_id              = LIUQIN_HFI_EVENT_SESSION_SEQ_CHANGED;
    seq_evt.seq.sufficient_buffers = false;
    seq_evt.seq.has_frame_size    = true;  seq_evt.seq.width = 3840u; seq_evt.seq.height = 2160u;
    seq_evt.seq.has_bit_depth     = true;  seq_evt.seq.bit_depth = 10u;
    seq_evt.seq.has_dpb_count     = true;  seq_evt.seq.dpb_min_count = 6u;
    uint8_t ev_raw[256]; uint32_t ev_len = 0u;
    assert(liuqin_iris2_hfi_encode_msg_event_notify(&seq_evt, ev_raw, sizeof(ev_raw), &ev_len)
           == LIUQIN_IRIS2_OK);
    assert(liuqin_iris2_ifaceq_write(&core.ifq, LIUQIN_IRIS2_Q_MSG, ev_raw, ev_len)
           == LIUQIN_IRIS2_OK);

    assert(liuqin_iris2_core_process_all_msgs(&core, 7000ULL, &msgs) == LIUQIN_IRIS2_OK);
    const LiuqinIris2Session *s0p = liuqin_iris2_session_find(&core, s0);
    assert(s0p->state == LIUQIN_IRIS2_SESS_DRAINING && s0p->reconfig_pending &&
           s0p->pending_flush_count == 1u);
    assert(s0p->pending_layout.format == LIUQIN_IRIS2_PIXFMT_TP10_UBWC &&
           s0p->pending_layout.width == 3840u && s0p->pending_layout.height == 2160u);

    /* Reconfigure before flush completes must be rejected */
    assert(liuqin_iris2_session_reconfigure(&core, s0, 7010ULL) == LIUQIN_IRIS2_ERR_STATE);

    /* Firmware processes auto-issued FLUSH(OUTPUT) and replies MSG_SESSION_FLUSH */
    assert(sim_vpu_step(&core.ifq) == 1u);
    assert(liuqin_iris2_core_process_all_msgs(&core, 7020ULL, &msgs) == LIUQIN_IRIS2_OK);
    assert(s0p->pending_flush_count == 0u && s0p->reconfig_pending);

    /* Commit reconfiguration -> RUNNING at 4K 10-bit TP10-UBWC */
    assert(liuqin_iris2_session_reconfigure(&core, s0, 7030ULL) == LIUQIN_IRIS2_OK);
    assert(s0p->state == LIUQIN_IRIS2_SESS_RUNNING && !s0p->reconfig_pending &&
           s0p->cfg.width == 3840u && s0p->cfg.height == 2160u &&
           s0p->cfg.pixel_format == LIUQIN_IRIS2_PIXFMT_TP10_UBWC &&
           s0p->min_output_buffers == 6u);
    sim_vpu_step(&core.ifq);

    /* Queue 4K TP10-UBWC output frame and decode cleanly */
    out_b.alloc_len = (uint32_t)s0p->layout.total_size;
    assert(liuqin_iris2_session_queue_output(&core, &out_b, 7100ULL) == LIUQIN_IRIS2_OK);
    sim_vpu_step(&core.ifq);
    assert(liuqin_iris2_core_process_all_msgs(&core, 7110ULL, &msgs) == LIUQIN_IRIS2_OK);
    assert(core.total_frames_decoded == 2ULL);

    /* Trigger watchdog timeout while an input buffer is stuck in flight */
    assert(liuqin_iris2_session_queue_input(&core, &in_b, 10000000ULL) == LIUQIN_IRIS2_OK);
    bool tripped = false;
    assert(liuqin_iris2_core_poll_watchdog(&core, 10000000ULL + 100000000ULL, &tripped)
           == LIUQIN_IRIS2_OK && !tripped);
    assert(liuqin_iris2_core_poll_watchdog(&core, 10000000ULL + 600000000ULL, &tripped)
           == LIUQIN_IRIS2_ERR_WATCHDOG && tripped);
    assert(core.state == LIUQIN_IRIS2_CORE_SYS_ERROR && core.watchdog_count == 1u &&
           core.sys_error_count == 1u);
    for (uint32_t i = 0u; i < LIUQIN_IRIS2_MAX_SESSIONS; ++i) {
        assert(core.sessions[i].state == LIUQIN_IRIS2_SESS_ERROR);
    }

    /* New opens rejected while in SYS_ERROR */
    assert(liuqin_iris2_session_open(&core, &extra, 620000000ULL, &ninth)
           == LIUQIN_IRIS2_ERR_SYS_ERROR);

    /* Clean watchdog recovery -> resets hardware & IFACEQ, increments epoch, boots back to READY */
    assert(liuqin_iris2_core_recover(&core, 10u, 700000000ULL) == LIUQIN_IRIS2_OK);
    assert(core.recovery_epoch == 1u && core.active_sessions == 0u &&
           core.total_mbpf == 0u && core.state == LIUQIN_IRIS2_CORE_BOOTED);
    assert(sim_vpu_step(&core.ifq) == 2u);
    assert(liuqin_iris2_core_process_all_msgs(&core, 700001000ULL, &msgs) == LIUQIN_IRIS2_OK);
    assert(core.state == LIUQIN_IRIS2_CORE_READY);

    /* Also test firmware-reported MSG_EVENT_NOTIFY(SYS_ERROR) + second recovery */
    LiuqinIris2EventNotify syserr;
    memset(&syserr, 0, sizeof(syserr));
    syserr.event_id = LIUQIN_HFI_EVENT_SYS_ERROR;
    assert(liuqin_iris2_hfi_encode_msg_event_notify(&syserr, ev_raw, sizeof(ev_raw), &ev_len)
           == LIUQIN_IRIS2_OK);
    assert(liuqin_iris2_ifaceq_write(&core.ifq, LIUQIN_IRIS2_Q_MSG, ev_raw, ev_len)
           == LIUQIN_IRIS2_OK);
    assert(liuqin_iris2_core_process_all_msgs(&core, 700002000ULL, &msgs) == LIUQIN_IRIS2_OK);
    assert(core.state == LIUQIN_IRIS2_CORE_SYS_ERROR && core.sys_error_count == 2u);

    assert(liuqin_iris2_core_recover(&core, 10u, 800000000ULL) == LIUQIN_IRIS2_OK);
    assert(sim_vpu_step(&core.ifq) == 2u);
    assert(liuqin_iris2_core_process_all_msgs(&core, 800001000ULL, &msgs) == LIUQIN_IRIS2_OK);
    assert(core.state == LIUQIN_IRIS2_CORE_READY && core.recovery_epoch == 2u);

    /* Fresh 4K@60 HEVC-10bit decode session runs cleanly post-recovery -> STOP -> CLOSE */
    LiuqinIris2StreamConfig post_sc = {
        LIUQIN_IRIS2_DOMAIN_DECODE, LIUQIN_IRIS2_CODEC_HEVC_10BIT,
        LIUQIN_IRIS2_PIXFMT_TP10_UBWC, 3840u, 2160u, 60u, 6u
    };
    uint32_t post_sid = 0u;
    assert(liuqin_iris2_session_open(&core, &post_sc, 800010000ULL, &post_sid) == LIUQIN_IRIS2_OK);
    assert(liuqin_iris2_session_load_resources(&core, post_sid, 800010100ULL) == LIUQIN_IRIS2_OK);
    assert(liuqin_iris2_session_start(&core, post_sid, 800010200ULL) == LIUQIN_IRIS2_OK);
    assert(liuqin_iris2_session_flush(&core, post_sid, LIUQIN_HFI_FLUSH_ALL, 800010300ULL)
           == LIUQIN_IRIS2_OK);
    assert(liuqin_iris2_session_stop(&core, post_sid, 800010400ULL) == LIUQIN_IRIS2_OK);
    assert(liuqin_iris2_session_close(&core, post_sid, 800010500ULL) == LIUQIN_IRIS2_OK);
    assert(core.active_sessions == 0u && core.total_mbpf == 0u && core.active_opp_hz == 0u);
}

int main(void)
{
    test_hw_config_firmware_and_mmio_boot();
    test_ifaceq_wrap_and_malformed_rejection();
    test_hfi_packet_codec_and_malformed();
    test_surface_ubwc4_and_caps();
    test_multisession_seq_changed_and_recovery();
    puts("PASS [C11 ASAN/UBSAN]: SM8475 Iris2 MMIO, IFACEQ, HFI v6, UBWC 4.0/TP10, FSM, SEQ_CHANGED, recovery");
    return 0;
}
'''


CPP17_TEST_SRC = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "LiuqinIris2.h"

struct HostFakeHw {
    uint32_t hwVer     = 0x20000002u;
    uint32_t intrMask  = 0xFFFFFFFFu;
    uint32_t intrStat  = 0u;
    uint32_t ctrlStat  = LIUQIN_IRIS2_CTRL_STATUS_INIT_DONE;
    uint32_t doorbells = 0u;
    uint32_t resets    = 0u;
};

static int host_rd(void *ctx, uint32_t off, uint32_t *out)
{
    auto *h = static_cast<HostFakeHw *>(ctx);
    switch (off) {
    case LIUQIN_IRIS2_REG_WRAPPER_HW_VERSION:  *out = h->hwVer; return 0;
    case LIUQIN_IRIS2_REG_WRAPPER_INTR_MASK:   *out = h->intrMask; return 0;
    case LIUQIN_IRIS2_REG_WRAPPER_INTR_STATUS: *out = h->intrStat; return 0;
    case LIUQIN_IRIS2_REG_CTRL_STATUS:         *out = h->ctrlStat; return 0;
    default: *out = 0u; return 0;
    }
}

static int host_wr(void *ctx, uint32_t off, uint32_t val)
{
    auto *h = static_cast<HostFakeHw *>(ctx);
    if (off == LIUQIN_IRIS2_REG_WRAPPER_INTR_MASK) {
        h->intrMask = val;
    } else if (off == LIUQIN_IRIS2_REG_CPU_IC_SOFTINT && val == 1u) {
        h->doorbells++;
    } else if (off == LIUQIN_IRIS2_REG_CPU_CS_A2HSOFTINTCLR && val == 1u) {
        h->intrStat = 0u;
    } else if (off == LIUQIN_IRIS2_REG_WRAPPER_TZ_QNS4PDX_RESET && val == 1u) {
        h->resets++;
    }
    return 0;
}

static void host_delay(void *, uint32_t) {}

static void pump_fw(HostFakeHw &hw)
{
    LiuqinIris2IfaceQueues *ifq = liuqin_video_get_ifaceq_for_test();
    assert(ifq != nullptr);
    uint8_t cmd[LIUQIN_IRIS2_MAX_PKT_SIZE];
    uint8_t rsp[LIUQIN_IRIS2_MAX_PKT_SIZE];
    uint32_t clen = 0u;

    while (liuqin_iris2_ifaceq_read(ifq, LIUQIN_IRIS2_Q_CMD, cmd, sizeof(cmd), &clen) == LIUQIN_IRIS2_OK) {
        LiuqinIris2HfiDecodedPacket dec{};
        assert(liuqin_iris2_hfi_decode_packet(cmd, clen, &dec) == LIUQIN_IRIS2_OK);
        uint32_t rlen = 0u;
        bool reply = true;
        if (dec.pkt_type == LIUQIN_HFI_CMD_SYS_INIT) {
            assert(liuqin_iris2_hfi_encode_msg_sys_init_done(0u, rsp, sizeof(rsp), &rlen) == LIUQIN_IRIS2_OK);
        } else if (dec.pkt_type == LIUQIN_HFI_CMD_SYS_GET_PROPERTY) {
            assert(liuqin_iris2_hfi_encode_msg_image_version("VIDEO.VPU.2.0-CAPE-VT", rsp, sizeof(rsp), &rlen)
                   == LIUQIN_IRIS2_OK);
        } else if (dec.pkt_type == LIUQIN_HFI_CMD_SESSION_EMPTY_BUFFER) {
            LiuqinIris2BufferDone d{};
            d.session_id = dec.session_id; d.iova = dec.u.buf_cmd.iova;
            d.filled_len = dec.u.buf_cmd.filled_len; d.tag = dec.u.buf_cmd.tag;
            assert(liuqin_iris2_hfi_encode_msg_empty_buf_done(&d, rsp, sizeof(rsp), &rlen) == LIUQIN_IRIS2_OK);
        } else if (dec.pkt_type == LIUQIN_HFI_CMD_SESSION_FILL_BUFFER) {
            LiuqinIris2BufferDone d{};
            d.session_id = dec.session_id; d.iova = dec.u.buf_cmd.iova;
            d.alloc_len = dec.u.buf_cmd.alloc_len; d.filled_len = dec.u.buf_cmd.alloc_len;
            d.tag = dec.u.buf_cmd.tag; d.compressed = (dec.u.buf_cmd.alloc_len < 1000000u);
            d.frame_width = 2880u; d.frame_height = 1800u;
            assert(liuqin_iris2_hfi_encode_msg_fill_buf_done(&d, rsp, sizeof(rsp), &rlen) == LIUQIN_IRIS2_OK);
        } else {
            reply = false;
        }
        if (reply) {
            assert(liuqin_iris2_ifaceq_write(ifq, LIUQIN_IRIS2_Q_MSG, rsp, rlen) == LIUQIN_IRIS2_OK);
            hw.intrStat |= LIUQIN_IRIS2_INTR_A2H_BIT;
        }
    }
}

int main()
{
    static uint64_t ifqMem[4096] = {};
    HostFakeHw hw{};

    LiuqinVideoDriverConfig cfg{};
    liuqin_iris2_default_hw_config(&cfg.hw_cfg);
    cfg.mmio                = { host_rd, host_wr, host_delay, &hw };
    cfg.has_mmio            = true;
    cfg.ifq_mem             = ifqMem;
    cfg.ifq_mem_bytes       = sizeof(ifqMem);
    cfg.per_queue_bytes     = 4096u;
    cfg.watchdog_timeout_ns = 1000000000ULL;

    assert(liuqin_video_init(&cfg) == LIUQIN_IRIS2_OK);
    assert(liuqin_video_boot_hardware(10u, 1000ULL) == LIUQIN_IRIS2_OK);
    pump_fw(hw);

    uint32_t msgs = 0u;
    bool wd = false;
    assert(liuqin_video_handle_irq(2000ULL, &msgs, &wd) == LIUQIN_IRIS2_OK);
    assert(msgs == 2u && !wd);

    LiuqinVideoStatus st{};
    assert(liuqin_video_get_status(&st) == LIUQIN_IRIS2_OK);
    assert(st.initialized && st.pas_id == 9u && st.mmio_base == 0x0AA00000ULL &&
           st.video_mem_base == 0x85700000ULL && st.smmu_sid_nonsec == 0x2180u &&
           st.core_state == LIUQIN_IRIS2_CORE_READY &&
           strcmp(st.fw_version, "VIDEO.VPU.2.0-CAPE-VT") == 0);

    /* Open 2880x1800@60 HEVC-10bit decode + 1080p@30 H.264 encode simultaneously */
    LiuqinIris2StreamConfig decCfg{
        LIUQIN_IRIS2_DOMAIN_DECODE, LIUQIN_IRIS2_CODEC_HEVC_10BIT,
        LIUQIN_IRIS2_PIXFMT_TP10_UBWC, 2880u, 1800u, 60u, 4u
    };
    LiuqinIris2StreamConfig encCfg{
        LIUQIN_IRIS2_DOMAIN_ENCODE, LIUQIN_IRIS2_CODEC_H264,
        LIUQIN_IRIS2_PIXFMT_NV12_UBWC, 1920u, 1080u, 30u, 4u
    };
    uint32_t decSid = 0u, encSid = 0u;
    assert(liuqin_video_session_open(&decCfg, 3000ULL, &decSid) == LIUQIN_IRIS2_OK);
    assert(liuqin_video_session_open(&encCfg, 3100ULL, &encSid) == LIUQIN_IRIS2_OK);
    assert(liuqin_video_session_load(decSid, 3200ULL) == LIUQIN_IRIS2_OK);
    assert(liuqin_video_session_start(decSid, 3300ULL) == LIUQIN_IRIS2_OK);
    assert(liuqin_video_session_load(encSid, 3400ULL) == LIUQIN_IRIS2_OK);
    assert(liuqin_video_session_start(encSid, 3500ULL) == LIUQIN_IRIS2_OK);

    LiuqinIris2SurfaceLayout decLay{}, encLay{};
    assert(liuqin_video_calc_surface(2880u, 1800u, LIUQIN_IRIS2_PIXFMT_TP10_UBWC, &decLay) == LIUQIN_IRIS2_OK);
    assert(liuqin_video_calc_surface(1920u, 1080u, LIUQIN_IRIS2_PIXFMT_NV12_UBWC, &encLay) == LIUQIN_IRIS2_OK);

    LiuqinIris2BufferCmd c{};
    c.session_id = decSid; c.iova = 0x05000000ULL; c.alloc_len = 262144u; c.filled_len = 16384u; c.tag = 1u;
    assert(liuqin_video_session_queue_input(&c, 4000ULL) == LIUQIN_IRIS2_OK);
    c.iova = 0x06000000ULL; c.alloc_len = static_cast<uint32_t>(decLay.total_size); c.filled_len = 0u; c.tag = 2u;
    assert(liuqin_video_session_queue_output(&c, 4010ULL) == LIUQIN_IRIS2_OK);

    c.session_id = encSid; c.iova = 0x08000000ULL; c.alloc_len = static_cast<uint32_t>(encLay.total_size);
    c.filled_len = c.alloc_len; c.tag = 3u;
    assert(liuqin_video_session_queue_input(&c, 4020ULL) == LIUQIN_IRIS2_OK);
    c.iova = 0x09000000ULL; c.alloc_len = 524288u; c.filled_len = 0u; c.tag = 4u;
    assert(liuqin_video_session_queue_output(&c, 4030ULL) == LIUQIN_IRIS2_OK);

    pump_fw(hw);
    assert(liuqin_video_handle_irq(5000ULL, &msgs, &wd) == LIUQIN_IRIS2_OK && msgs == 4u && !wd);

    assert(liuqin_video_get_status(&st) == LIUQIN_IRIS2_OK);
    assert(st.total_frames_decoded == 1ULL && st.total_frames_encoded == 1ULL &&
           st.active_sessions == 2u);

    /* Hardware watchdog IRQ -> SYS_ERROR -> clean recover */
    hw.intrStat = LIUQIN_IRIS2_INTR_A2HWD_BIT;
    assert(liuqin_video_handle_irq(6000ULL, &msgs, &wd) == LIUQIN_IRIS2_ERR_WATCHDOG && wd);
    assert(liuqin_video_recover(10u, 7000ULL) == LIUQIN_IRIS2_OK);
    pump_fw(hw);
    assert(liuqin_video_process_messages(8000ULL, &msgs) == LIUQIN_IRIS2_OK);
    assert(liuqin_video_get_status(&st) == LIUQIN_IRIS2_OK &&
           st.core_state == LIUQIN_IRIS2_CORE_READY && st.recovery_epoch == 1u &&
           hw.resets == 1u);

    liuqin_video_shutdown();
    puts("PASS [C++17 ASAN/UBSAN]: LiuqinVideoDriver C ABI loopback & watchdog recovery");
    return 0;
}
'''


# Faithful XNU 12377.121.6 Kernel.framework header stubs for -DKERNEL=1 compile audit.
XNU_KERNEL_STUBS: dict[str, str] = {
    'IOKit/IOLib.h': (
        '#pragma once\n'
        '#include <stddef.h>\n'
        '#include <stdint.h>\n'
        'typedef int IOReturn;\n'
        '#define kIOReturnSuccess 0\n'
        '#define kIOReturnBadArgument (-536870206)\n'
        '#define kIOReturnUnsupported (-536870201)\n'
        'extern "C" void IOLog(const char *, ...);\n'
        'extern "C" void *IOMallocData(size_t size);\n'
        'extern "C" void IOFreeData(void *address, size_t size);\n'
    ),
    'IOKit/IOLocks.h': (
        '#pragma once\n'
        'struct IOLock;\n'
        'extern "C" IOLock *IOLockAlloc(void);\n'
        'extern "C" void IOLockFree(IOLock *);\n'
        'extern "C" void IOLockLock(IOLock *);\n'
        'extern "C" void IOLockUnlock(IOLock *);\n'
    ),
    'libkern/libkern.h': '#pragma once\n',
    'libkern/c++/OSObject.h': (
        '#pragma once\n'
        '#include <stdint.h>\n'
        '#define OSDeclareDefaultStructors(cls) public: virtual ~cls(); static cls *withAlloc();\n'
        '#define OSDefineMetaClassAndStructors(cls, sup) cls::~cls() {}\n'
        '#define OSTypeAlloc(cls) (static_cast<cls *>(nullptr))\n'
        '#define OSDynamicCast(cls, obj) (static_cast<cls *>(obj))\n'
        '#define OSSafeReleaseNULL(p) do { if (p) { (p)->release(); (p) = nullptr; } } while (0)\n'
        'class OSObject {\n'
        'public:\n'
        '    virtual ~OSObject() {}\n'
        '    virtual bool init(void) { return true; }\n'
        '    virtual void free() {}\n'
        '    virtual void release() const {}\n'
        '};\n'
    ),
    'libkern/c++/OSBoolean.h': (
        '#pragma once\n'
        '#include <libkern/c++/OSObject.h>\n'
        'class OSBoolean : public OSObject {\n'
        'public:\n'
        '    bool getValue() const { return false; }\n'
        '};\n'
        'extern OSBoolean * const kOSBooleanTrue;\n'
        'extern OSBoolean * const kOSBooleanFalse;\n'
    ),
    'libkern/c++/OSNumber.h': (
        '#pragma once\n'
        '#include <libkern/c++/OSObject.h>\n'
        'class OSNumber : public OSObject {\n'
        'public:\n'
        '    static OSNumber *withNumber(unsigned long long, unsigned int);\n'
        '    uint32_t unsigned32BitValue() const { return 0u; }\n'
        '};\n'
    ),
    'libkern/c++/OSString.h': (
        '#pragma once\n'
        '#include <libkern/c++/OSObject.h>\n'
        'class OSString : public OSObject {\n'
        'public:\n'
        '    static OSString *withCString(const char *);\n'
        '};\n'
    ),
    'libkern/c++/OSDictionary.h': (
        '#pragma once\n'
        '#include <libkern/c++/OSObject.h>\n'
        'class OSDictionary : public OSObject {\n'
        'public:\n'
        '    static OSDictionary *withCapacity(unsigned int);\n'
        '    bool setObject(const char *, const OSObject *);\n'
        '    OSObject *getObject(const char *) const { return nullptr; }\n'
        '};\n'
    ),
    'IOKit/IOService.h': (
        '#pragma once\n'
        '#include <IOKit/IOLib.h>\n'
        '#include <libkern/c++/OSDictionary.h>\n'
        'class IOService : public OSObject {\n'
        'public:\n'
        '    using OSObject::init;\n'
        '    virtual bool init(OSDictionary *dictionary) { (void)dictionary; return true; }\n'
        '    virtual void setName(const char *) {}\n'
        '    virtual bool setProperty(const char *, OSObject *) { return true; }\n'
        '    virtual bool setProperty(const char *, const char *) { return true; }\n'
        '    virtual bool setProperty(const char *, unsigned long long, unsigned int) { return true; }\n'
        '    virtual IOReturn setProperties(OSObject *) { return kIOReturnUnsupported; }\n'
        '    virtual void registerService(uint32_t = 0) {}\n'
        '};\n'
    ),
    'pexpert/pexpert.h': (
        '#pragma once\n'
        '#include <stdbool.h>\n'
        'extern "C" bool PE_parse_boot_argn(const char *, void *, int);\n'
    ),
    'sys/errno.h': '#pragma once\n#include <errno.h>\n',
}


FORBIDDEN_CORE_SYMBOLS = re.compile(
    r'(^|_)(malloc|calloc|realloc|free|aligned_alloc|posix_memalign|strdup|strndup|'
    r'IOMalloc|IOFree|kalloc|kfree|_Znwm|_Znam|_ZdlPv|'
    r'adddf3|subdf3|muldf3|divdf3|addsf3|subsf3|mulsf3|divsf3|'
    r'floatsidf|floatunsidf|fixdfsi|fixunsdfsi|extendsfdf2|truncdfsf2)$'
)


def verify_core_object_hygiene(obj_path: Path, compiler_label: str) -> None:
    # 1. Zero dynamic-allocation & zero floating-point undefined symbols
    res = subprocess.run(['nm', '-u', str(obj_path)], check=True, capture_output=True, text=True)
    undefs = [line.strip().split()[-1] for line in res.stdout.splitlines() if line.strip()]
    bad = [sym for sym in undefs if FORBIDDEN_CORE_SYMBOLS.search(sym)]
    assert not bad, f'{obj_path.name} ({compiler_label}) imported forbidden alloc/float symbols: {bad}'

    # 2. Zero static mutable .data / .bss symbols
    def_res = subprocess.run(['nm', '--defined-only', str(obj_path)], check=True, capture_output=True, text=True)
    mutable = []
    for line in def_res.stdout.splitlines():
        parts = line.strip().split()
        if len(parts) >= 3 and parts[1] in ('D', 'd', 'B', 'b', 'C', 'S', 's'):
            mutable.append((parts[1], parts[2]))
    assert not mutable, f'{obj_path.name} ({compiler_label}) has static mutable .data/.bss symbols: {mutable}'

    print(f'PASS [Zero-Alloc/Float/Mutable-Data {compiler_label}]: {obj_path.name} undefs={undefs}')


def main() -> int:
    verify_hardware_alignment()

    iris_c = VIDEO_DIR / 'LiuqinIris2.c'
    driver_cpp = VIDEO_DIR / 'LiuqinVideoDriver.cpp'

    with tempfile.TemporaryDirectory(prefix='liuqin-iris2-vpu-test-') as tmp:
        root = Path(tmp)

        # 1. C11 ASAN/UBSAN test (cc) + strict C11 -O2 audit (clang)
        c11_src = root / 'test_iris2_c11.c'
        c11_src.write_text(C11_TEST_SRC, encoding='utf-8')
        c11_exe = root / 'test_iris2_c11'
        subprocess.run(
            [
                'cc', '-std=c11', '-Wall', '-Wextra', '-Werror',
                '-fsanitize=address,undefined', '-g',
                f'-I{VIDEO_DIR}',
                str(iris_c), str(c11_src),
                '-o', str(c11_exe),
            ],
            check=True,
        )
        subprocess.run([str(c11_exe)], check=True)

        if shutil.which('clang'):
            c11_clang_exe = root / 'test_iris2_c11_clang'
            subprocess.run(
                [
                    'clang', '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror',
                    f'-I{VIDEO_DIR}',
                    str(iris_c), str(c11_src),
                    '-o', str(c11_clang_exe),
                ],
                check=True,
            )
            subprocess.run([str(c11_clang_exe)], check=True)

        # 2. C++17 ASAN/UBSAN integrated driver test (c++ & clang++)
        cpp_src = root / 'test_iris2_cpp17.cpp'
        cpp_src.write_text(CPP17_TEST_SRC, encoding='utf-8')
        iris_o = root / 'iris_asan.o'
        drv_o = root / 'drv_asan.o'
        cpp_exe = root / 'test_iris2_cpp17'
        subprocess.run(
            [
                'cc', '-std=c11', '-Wall', '-Wextra', '-Werror',
                '-fsanitize=address,undefined', '-g',
                f'-I{VIDEO_DIR}',
                '-c', str(iris_c), '-o', str(iris_o),
            ],
            check=True,
        )
        subprocess.run(
            [
                'c++', '-std=c++17', '-fno-exceptions', '-fno-rtti',
                '-Wall', '-Wextra', '-Werror', '-Woverloaded-virtual',
                '-fsanitize=address,undefined', '-g',
                f'-I{VIDEO_DIR}',
                '-c', str(driver_cpp), '-o', str(drv_o),
            ],
            check=True,
        )
        subprocess.run(
            [
                'c++', '-std=c++17', '-fno-exceptions', '-fno-rtti',
                '-Wall', '-Wextra', '-Werror',
                '-fsanitize=address,undefined', '-g',
                f'-I{VIDEO_DIR}',
                str(iris_o), str(drv_o), str(cpp_src),
                '-o', str(cpp_exe),
            ],
            check=True,
        )
        subprocess.run([str(cpp_exe)], check=True)

        if shutil.which('clang') and shutil.which('clang++'):
            iris_cl_o = root / 'iris_cl.o'
            drv_cl_o = root / 'drv_cl.o'
            cpp_cl_exe = root / 'test_iris2_cpp17_clang'
            subprocess.run(
                [
                    'clang', '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror',
                    f'-I{VIDEO_DIR}', '-c', str(iris_c), '-o', str(iris_cl_o),
                ],
                check=True,
            )
            subprocess.run(
                [
                    'clang++', '-std=c++17', '-O2', '-fno-exceptions', '-fno-rtti',
                    '-Wall', '-Wextra', '-Werror', '-Woverloaded-virtual',
                    f'-I{VIDEO_DIR}', '-c', str(driver_cpp), '-o', str(drv_cl_o),
                ],
                check=True,
            )
            subprocess.run(
                [
                    'clang++', '-std=c++17', '-O2', '-fno-exceptions', '-fno-rtti',
                    '-Wall', '-Wextra', '-Werror',
                    f'-I{VIDEO_DIR}',
                    str(iris_cl_o), str(drv_cl_o), str(cpp_src),
                    '-o', str(cpp_cl_exe),
                ],
                check=True,
            )
            subprocess.run([str(cpp_cl_exe)], check=True)

        # 3. Zero dynamic-alloc, zero-float, zero mutable .data/.bss audit on LiuqinIris2.o
        for c_bin in (['cc'] + (['clang'] if shutil.which('clang') else [])):
            opt_o = root / f'LiuqinIris2.{c_bin}.o'
            subprocess.run(
                [
                    c_bin, '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror',
                    f'-I{VIDEO_DIR}',
                    '-c', str(iris_c), '-o', str(opt_o),
                ],
                check=True,
            )
            verify_core_object_hygiene(opt_o, c_bin)

        # 4. -DKERNEL=1 compile audit against XNU 12377 Kernel.framework stubs
        stub_dir = root / 'xnu-stubs'
        for rel, content in XNU_KERNEL_STUBS.items():
            dst = stub_dir / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            dst.write_text(content, encoding='utf-8')

        for k_cc in (['cc'] + (['clang'] if shutil.which('clang') else [])):
            k_iris_o = root / f'LiuqinIris2.kernel.{k_cc}.o'
            subprocess.run(
                [
                    k_cc, '-std=c11', '-O2', '-DKERNEL=1', '-Wall', '-Wextra', '-Werror',
                    f'-I{VIDEO_DIR}',
                    '-c', str(iris_c), '-o', str(k_iris_o),
                ],
                check=True,
            )
            verify_core_object_hygiene(k_iris_o, f'{k_cc} -DKERNEL=1')

        for k_cxx in (['c++'] + (['clang++'] if shutil.which('clang++') else [])):
            subprocess.run(
                [
                    k_cxx, '-std=c++17', '-DKERNEL=1', '-fno-exceptions', '-fno-rtti',
                    '-Wall', '-Wextra', '-Werror', '-Woverloaded-virtual',
                    '-isystem', str(stub_dir), f'-I{VIDEO_DIR}',
                    '-c', str(driver_cpp),
                    '-o', str(root / f'LiuqinVideoDriver.kernel.{k_cxx}.o'),
                ],
                check=True,
            )
            print(f'PASS [-DKERNEL=1 {k_cxx}]: LiuqinVideoDriver.cpp compiled cleanly against XNU 12377 stubs')

    print('PASS: Phase 5 SM8475 Iris2 / VPU2 VideoToolbox driver verified')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
