#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compile and run C11/C++17 ASAN/UBSAN & XNU 12377 -DKERNEL=1 tests for SM8475 CAMSS/CCI Dual Camera.

Verifies:
  1. Direct cross-check of verified SM8475 CAMSS/CCI0/CCI1/CSIPHY/CSID/VFE/CAMCC MMIO bases
     and Rear S5KJN1 (0x38E1 @ 0x0000) / Front IMX596 (0x0596 @ 0x0016) definitions in
     drivers/soc/camera/sm8475/LiuqinCameraCamss.h.
  2. LiuqinCameraCamss.c/.h (pure ISO C11 + ASAN/UBSAN under both cc and clang):
     - Full simulated Qualcomm SM8475 CCI v2 MMIO controller (CCI0 & CCI1, Masters 0 & 1):
       FIFO command framing (SET_PARAM, WRITE, READ, REPORT), dummy leading RX byte handling,
       IRQ status/clear polling, NACK & bus-error halt/reset recovery, and timeout reset recovery.
     - Rear Samsung S5KJN1 (0x38E1 @ 0x0000, DT-verified liuqin wiring) & Front Sony IMX596
       (0x0596 @ 0x0016, DT-gated placeholder -> verified override):
       probe, wrong-ID rejection (including 0x3801, 0x0000, 0xFFFF), fail-closed DT gating,
       mode switching (4080x3072 / 4080x3060 / 3840x2160 / 1920x1080 & 2592x1944 / 1920x1080 / 1280x720),
       exposure & analog gain clamping + Sony GROUPED_PARAMETER_HOLD (0x0104), integer AE,
       and VFLIP/HMIRROR orientation + Bayer order updates.
     - CAMSS CSIPHY v2.1.3 / CSID 680 / VFE 680 RDI pipeline:
       link-frequency & lane-count bandwidth validation, settle-count calculation, RAW10 packed
       & NV12 dual-plane layouts, 4 KiB IOVA alignment & bounds validation, 20+ frame ring
       wrap-around with monotonic frame_seq + 19.2 MHz QTimer timestamps, and overflow accounting.
     - Strict fail-closed hardware privacy interlock:
       stream_stop, closing last client, and hung-sensor CCI NACK during stop ALL write 0x0100=0,
       cut MCLK/rails, assert RESET_N, clear VFE DMA + CSID + CSIPHY enable bits, and zero all
       active ring pointers.
  3. LiuqinCameraDriver.cpp:
     - C++17 ASAN/UBSAN end-to-end host integration test linking LiuqinCameraCamss.c (c++ & clang++).
     - -DKERNEL=1 compilation check against XNU 12377.121.6 Kernel.framework stubs under
       -Wall -Wextra -Werror -Woverloaded-virtual -fno-exceptions -fno-rtti (c++ & clang++).
  4. Binary hygiene audit:
     - Zero dynamic allocation (malloc/calloc/realloc/free) & zero float symbols in
       LiuqinCameraCamss.o via nm -u (compiled with -Os -mgeneral-regs-only).
     - Zero static mutable .data and .bss (0 B) in LiuqinCameraCamss.o.
     - Minimal static .data+.bss (<= 256 B) in LiuqinCameraDriver.kernel.o (IOMallocData state).
"""
from __future__ import annotations

from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
CAM_DIR = ROOT / 'drivers/soc/camera/sm8475'
CAM_H = CAM_DIR / 'LiuqinCameraCamss.h'
CAM_C = CAM_DIR / 'LiuqinCameraCamss.c'
CAM_CPP = CAM_DIR / 'LiuqinCameraDriver.cpp'


def verify_header_hardware_constants() -> None:
    """Cross-check verified SM8475 DTS addresses & silicon IDs in LiuqinCameraCamss.h."""
    text = CAM_H.read_text(encoding='utf-8')
    expected_defs = {
        'LIUQIN_CAM_CCI0_BASE': '0x0AC15000ULL',
        'LIUQIN_CAM_CCI1_BASE': '0x0AC16000ULL',
        'LIUQIN_CAM_VFE0_BASE': '0x0AC62000ULL',
        'LIUQIN_CAM_CSID_WRAPPER_BASE': '0x0ACB6000ULL',
        'LIUQIN_CAM_CSID0_BASE': '0x0ACB7000ULL',
        'LIUQIN_CAM_CSIPHY0_BASE': '0x0ACE4000ULL',
        'LIUQIN_CAM_CSIPHY3_BASE': '0x0ACEA000ULL',
        'LIUQIN_CAM_CAMCC_BASE': '0x0ADE0000ULL',
        'LIUQIN_CAM_QTIMER_FREQ_HZ': '19200000ULL',
        'LIUQIN_S5KJN1_CHIP_ID': '0x38E1u',
        'LIUQIN_IMX596_CHIP_ID': '0x0596u',
    }
    for macro, val in expected_defs.items():
        pat = re.compile(rf'^#define\s+{re.escape(macro)}\s+{re.escape(val)}\b', re.M)
        assert pat.search(text), f'Missing or mismatched constant in {CAM_H.name}: {macro} != {val}'
    print('  [PASS] Verified SM8475 CAMSS/CCI0/CCI1/CSIPHY/CSID/VFE/CAMCC & S5KJN1/IMX596 constants')


C11_TEST_SRC = r'''
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "LiuqinCameraCamss.h"

/* =========================================================================
 * Simulated SM8475 CCI v2 MMIO + Fake S5KJN1 (0x38E1) & IMX596 (0x0596)
 * ========================================================================= */

typedef struct {
    uint8_t  addr7;
    bool     present;
    bool     force_nack;
    bool     force_bus_err;
    uint16_t reg_ptr;
    uint32_t write_count;
    uint32_t stream_on_writes;
    uint32_t stream_off_writes;
    uint32_t group_hold_on_writes;
    uint32_t group_hold_off_writes;
    uint8_t  regs[65536];
} FakeSensor;

typedef struct {
    uint32_t    mmio[0x1000u / 4u];
    uint32_t    fifo[2][2][64];
    uint32_t    fifo_cnt[2][2];
    uint32_t    rd_words[2][8];
    uint32_t    rd_level[2];
    uint32_t    rd_idx[2];
    uint32_t    irq_status;
    uint32_t    delay_us_total;
    bool        force_queue_timeout;
    uint32_t    reset_cmds;
    uint32_t    halt_cmds;
    FakeSensor *sensors[2]; /* One sensor per CCI master (M0, M1) */
} FakeCci;

static void fake_sensor_init_s5kjn1(FakeSensor *s, uint8_t addr7)
{
    memset(s, 0, sizeof(*s));
    s->addr7   = addr7;
    s->present = true;
    /* 0x0000 = 0x38E1 big-endian */
    s->regs[0x0000u] = 0x38u;
    s->regs[0x0001u] = 0xE1u;
}

static void fake_sensor_init_imx596(FakeSensor *s, uint8_t addr7)
{
    memset(s, 0, sizeof(*s));
    s->addr7   = addr7;
    s->present = true;
    /* 0x0016 = 0x0596 big-endian */
    s->regs[0x0016u] = 0x05u;
    s->regs[0x0017u] = 0x96u;
}

static uint16_t fake_sensor_read16(const FakeSensor *s, uint16_t reg)
{
    return (uint16_t)(((uint16_t)s->regs[reg] << 8) | (uint16_t)s->regs[(uint16_t)(reg + 1u)]);
}

static void fake_cci_init(FakeCci *c, uint32_t hw_ver)
{
    memset(c, 0, sizeof(*c));
    c->mmio[LIUQIN_CCI_HW_VERSION / 4u] = hw_ver;
}

static void fake_cci_delay(void *ctx, uint32_t us)
{
    FakeCci *c = (FakeCci *)ctx;
    c->delay_us_total += us;
}

static void fake_cci_exec_queue(FakeCci *c, uint8_t m, uint8_t q)
{
    uint32_t nwords = c->mmio[LIUQIN_CCI_I2C_Mm_Qn_EXEC_WORD_CNT(m, q) / 4u];
    uint32_t idx = 0u;
    uint8_t addr7 = 0u;
    bool had_error = false;
    bool did_read = false;

    if (c->force_queue_timeout) {
        c->fifo_cnt[m][q] = 0u;
        return; /* Leave irq_status = 0 so driver hits timeout + reset recovery */
    }

    if (nwords > c->fifo_cnt[m][q]) {
        nwords = c->fifo_cnt[m][q];
    }

    while (idx < nwords && !had_error) {
        uint32_t w = c->fifo[m][q][idx++];
        uint32_t op = w & 0x0Fu;

        if (op == LIUQIN_CCI_OP_SET_PARAM) {
            addr7 = (uint8_t)((w >> 4) & 0x7Fu);
        } else if (op == LIUQIN_CCI_OP_WRITE) {
            uint32_t len = (w >> 4) & 0x0Fu;
            uint8_t raw[16];
            uint32_t total_bytes = 1u + len;
            uint32_t extra_words = (total_bytes > 4u) ? ((total_bytes - 1u) / 4u) : 0u;
            uint32_t b = 0u;
            uint32_t wi;
            FakeSensor *s = c->sensors[m];

            memset(raw, 0, sizeof(raw));
            raw[b++] = (uint8_t)(w & 0xFFu);
            raw[b++] = (uint8_t)((w >> 8) & 0xFFu);
            raw[b++] = (uint8_t)((w >> 16) & 0xFFu);
            raw[b++] = (uint8_t)((w >> 24) & 0xFFu);
            for (wi = 0u; wi < extra_words && idx < nwords; wi++) {
                uint32_t nw = c->fifo[m][q][idx++];
                raw[b++] = (uint8_t)(nw & 0xFFu);
                raw[b++] = (uint8_t)((nw >> 8) & 0xFFu);
                raw[b++] = (uint8_t)((nw >> 16) & 0xFFu);
                raw[b++] = (uint8_t)((nw >> 24) & 0xFFu);
            }

            if (!s || !s->present || s->addr7 != addr7 || s->force_nack) {
                c->irq_status |= (m == 0u) ? LIUQIN_CCI_IRQ_M0_Q0_NACK_ERR
                                           : LIUQIN_CCI_IRQ_M1_Q0_NACK_ERR;
                had_error = true;
            } else if (s->force_bus_err) {
                /* Non-NACK error bit inside M0_ERROR (0x18000EE6) / M1_ERROR (0x60EE6000) */
                c->irq_status |= (m == 0u) ? (1u << 1) : (1u << 13);
                had_error = true;
            } else if (len >= 2u) {
                uint16_t reg = (uint16_t)(((uint16_t)raw[1] << 8) | (uint16_t)raw[2]);
                s->reg_ptr = reg;
                if (len > 2u) {
                    uint32_t k;
                    for (k = 0u; k < (len - 2u); k++) {
                        s->regs[(uint16_t)(reg + k)] = raw[3u + k];
                    }
                    s->write_count++;
                    if (reg == 0x0100u && len == 3u) {
                        if (raw[3] == 0x01u) s->stream_on_writes++;
                        if (raw[3] == 0x00u) s->stream_off_writes++;
                    }
                    if (reg == 0x0104u && len == 3u) {
                        if (raw[3] == 0x01u) s->group_hold_on_writes++;
                        if (raw[3] == 0x00u) s->group_hold_off_writes++;
                    }
                }
            }
        } else if (op == LIUQIN_CCI_OP_READ) {
            uint32_t len = (w >> 4) & 0xFFu;
            FakeSensor *s = c->sensors[m];
            if (!s || !s->present || s->addr7 != addr7 || s->force_nack) {
                c->irq_status |= (m == 0u) ? LIUQIN_CCI_IRQ_M0_Q1_NACK_ERR
                                           : LIUQIN_CCI_IRQ_M1_Q1_NACK_ERR;
                had_error = true;
            } else if (s->force_bus_err) {
                c->irq_status |= (m == 0u) ? (1u << 2) : (1u << 14);
                had_error = true;
            } else {
                /* Byte 0 of word 0 is Qualcomm CCI dummy leading byte (0xA5) */
                uint8_t packed[16];
                uint32_t k;
                uint32_t nrd = (len / 4u) + 1u;
                memset(packed, 0, sizeof(packed));
                packed[0] = 0xA5u;
                for (k = 0u; k < len; k++) {
                    packed[1u + k] = s->regs[(uint16_t)(s->reg_ptr + k)];
                }
                for (k = 0u; k < nrd; k++) {
                    c->rd_words[m][k] = (uint32_t)packed[k * 4u] |
                                        ((uint32_t)packed[k * 4u + 1u] << 8) |
                                        ((uint32_t)packed[k * 4u + 2u] << 16) |
                                        ((uint32_t)packed[k * 4u + 3u] << 24);
                }
                c->rd_level[m] = nrd;
                c->rd_idx[m]   = 0u;
                did_read       = true;
            }
        } else if (op == LIUQIN_CCI_OP_REPORT) {
            if (!had_error) {
                if (m == 0u) {
                    c->irq_status |= (q == 0u) ? LIUQIN_CCI_IRQ_M0_Q0_REPORT
                                               : LIUQIN_CCI_IRQ_M0_Q1_REPORT;
                } else {
                    c->irq_status |= (q == 0u) ? LIUQIN_CCI_IRQ_M1_Q0_REPORT
                                               : LIUQIN_CCI_IRQ_M1_Q1_REPORT;
                }
            }
        }
    }

    if (!had_error && did_read) {
        c->irq_status |= (m == 0u) ? LIUQIN_CCI_IRQ_M0_RD_DONE : LIUQIN_CCI_IRQ_M1_RD_DONE;
    }

    c->fifo_cnt[m][q] = 0u;
    c->mmio[LIUQIN_CCI_I2C_Mm_Qn_CUR_WORD_CNT(m, q) / 4u] = 0u;
}

static uint32_t fake_cci_read32(void *ctx, uint32_t off)
{
    FakeCci *c = (FakeCci *)ctx;
    uint8_t m;

    if (off == LIUQIN_CCI_IRQ_STATUS_0) {
        return c->irq_status;
    }
    for (m = 0u; m < 2u; m++) {
        if (off == LIUQIN_CCI_I2C_Mm_READ_BUF_LEVEL(m)) {
            return c->rd_level[m];
        }
        if (off == LIUQIN_CCI_I2C_Mm_READ_DATA(m)) {
            uint32_t val = (c->rd_idx[m] < 8u) ? c->rd_words[m][c->rd_idx[m]++] : 0u;
            return val;
        }
        if (off == LIUQIN_CCI_I2C_Mm_Qn_CUR_WORD_CNT(m, 0u)) {
            return c->fifo_cnt[m][0];
        }
        if (off == LIUQIN_CCI_I2C_Mm_Qn_CUR_WORD_CNT(m, 1u)) {
            return c->fifo_cnt[m][1];
        }
    }
    assert(off < sizeof(c->mmio));
    return c->mmio[off / 4u];
}

static void fake_cci_write32(void *ctx, uint32_t off, uint32_t val)
{
    FakeCci *c = (FakeCci *)ctx;
    uint8_t m;
    uint8_t q;

    if (off == LIUQIN_CCI_RESET_CMD) {
        c->reset_cmds++;
        memset(c->fifo_cnt, 0, sizeof(c->fifo_cnt));
        memset(c->rd_level, 0, sizeof(c->rd_level));
        c->irq_status |= LIUQIN_CCI_IRQ_RST_DONE_ACK;
        return;
    }
    if (off == LIUQIN_CCI_HALT_REQ) {
        c->halt_cmds++;
        if (val & LIUQIN_CCI_HALT_REQ_I2C_M0_Q0Q1) {
            c->irq_status |= LIUQIN_CCI_IRQ_M0_Q0Q1_HALT_ACK;
        }
        if (val & LIUQIN_CCI_HALT_REQ_I2C_M1_Q0Q1) {
            c->irq_status |= LIUQIN_CCI_IRQ_M1_Q0Q1_HALT_ACK;
        }
        return;
    }
    if (off == LIUQIN_CCI_IRQ_CLEAR_0) {
        c->irq_status &= ~val;
        return;
    }
    if (off == LIUQIN_CCI_IRQ_GLOBAL_CLEAR_CMD) {
        return;
    }
    if (off == LIUQIN_CCI_QUEUE_START) {
        for (m = 0u; m < 2u; m++) {
            for (q = 0u; q < 2u; q++) {
                if (val & (1u << (m * 2u + q))) {
                    fake_cci_exec_queue(c, m, q);
                }
            }
        }
        return;
    }

    for (m = 0u; m < 2u; m++) {
        for (q = 0u; q < 2u; q++) {
            if (off == LIUQIN_CCI_I2C_Mm_Qn_LOAD_DATA(m, q)) {
                assert(c->fifo_cnt[m][q] < 64u);
                c->fifo[m][q][c->fifo_cnt[m][q]++] = val;
                c->mmio[LIUQIN_CCI_I2C_Mm_Qn_CUR_WORD_CNT(m, q) / 4u] = c->fifo_cnt[m][q];
                return;
            }
        }
    }

    assert(off < sizeof(c->mmio));
    c->mmio[off / 4u] = val;
}

/* =========================================================================
 * Simulated CAMSS MMIO Banks & Platform Power/MCLK/Reset/QTimer Tracker
 * ========================================================================= */

typedef struct {
    uint32_t regs[0x4000u / 4u];
    uint32_t writes;
} FakeMmioBank;

static uint32_t bank_read32(void *ctx, uint32_t off)
{
    FakeMmioBank *b = (FakeMmioBank *)ctx;
    assert(off < sizeof(b->regs));
    return b->regs[off / 4u];
}

static void bank_write32(void *ctx, uint32_t off, uint32_t val)
{
    FakeMmioBank *b = (FakeMmioBank *)ctx;
    assert(off < sizeof(b->regs));
    b->regs[off / 4u] = val;
    b->writes++;
}

typedef struct {
    bool     rails[LIUQIN_CAM_SLOT_COUNT];
    bool     mclk[LIUQIN_CAM_SLOT_COUNT];
    uint32_t mclk_hz[LIUQIN_CAM_SLOT_COUNT];
    bool     reset_asserted[LIUQIN_CAM_SLOT_COUNT];
    uint32_t rail_toggles[LIUQIN_CAM_SLOT_COUNT];
    uint32_t mclk_toggles[LIUQIN_CAM_SLOT_COUNT];
    uint64_t qtimer_now;
} FakePlatform;

static int fake_set_rails(void *ctx, LiuqinCamSensorSlot slot, bool enable)
{
    FakePlatform *p = (FakePlatform *)ctx;
    p->rails[slot] = enable;
    p->rail_toggles[slot]++;
    return LIUQIN_CAM_OK;
}

static int fake_set_mclk(void *ctx, LiuqinCamSensorSlot slot, bool enable, uint32_t rate_hz)
{
    FakePlatform *p = (FakePlatform *)ctx;
    p->mclk[slot]    = enable;
    p->mclk_hz[slot] = enable ? rate_hz : 0u;
    p->mclk_toggles[slot]++;
    return LIUQIN_CAM_OK;
}

static int fake_set_reset(void *ctx, LiuqinCamSensorSlot slot, bool assert_reset)
{
    FakePlatform *p = (FakePlatform *)ctx;
    p->reset_asserted[slot] = assert_reset;
    return LIUQIN_CAM_OK;
}

static uint64_t fake_read_qtimer(void *ctx)
{
    FakePlatform *p = (FakePlatform *)ctx;
    return p->qtimer_now;
}

/* =========================================================================
 * Test Cases
 * ========================================================================= */

static void test_cci_engine_and_error_recovery(void)
{
    FakeCci hw0, hw1;
    FakeSensor dev_m0, dev_m1, dev_cci1_m1;
    LiuqinCciController cci0, cci1;
    LiuqinCamMmioOps ops0 = { fake_cci_read32, fake_cci_write32, fake_cci_delay, &hw0 };
    LiuqinCamMmioOps ops1 = { fake_cci_read32, fake_cci_write32, fake_cci_delay, &hw1 };
    uint16_t v16 = 0u;
    uint8_t  v8  = 0u;

    fake_cci_init(&hw0, 0x10080000u);
    fake_cci_init(&hw1, 0x10080000u);
    fake_sensor_init_s5kjn1(&dev_m0, 0x20u);
    fake_sensor_init_s5kjn1(&dev_m1, LIUQIN_REAR_S5KJN1_I2C_ADDR);
    fake_sensor_init_imx596(&dev_cci1_m1, 0x10u);
    hw0.sensors[0] = &dev_m0;
    hw0.sensors[1] = &dev_m1;
    hw1.sensors[1] = &dev_cci1_m1;

    /* Invalid parameter rejections */
    assert(liuqin_cci_init(NULL, 0u, LIUQIN_CCI_SPEED_FAST_PLUS_1M, LIUQIN_CCI_SPEED_FAST_PLUS_1M, &ops0) == LIUQIN_CAM_ERR_NULL);
    assert(liuqin_cci_init(&cci0, 2u, LIUQIN_CCI_SPEED_FAST_PLUS_1M, LIUQIN_CCI_SPEED_FAST_PLUS_1M, &ops0) == LIUQIN_CAM_ERR_INVAL);

    /* Init CCI0 (M0=400k, M1=1M) and CCI1 (M0=100k, M1=1M) */
    assert(liuqin_cci_init(&cci0, 0u, LIUQIN_CCI_SPEED_FAST_400K, LIUQIN_CCI_SPEED_FAST_PLUS_1M, &ops0) == LIUQIN_CAM_OK);
    assert(liuqin_cci_init(&cci1, 1u, LIUQIN_CCI_SPEED_STANDARD_100K, LIUQIN_CCI_SPEED_FAST_PLUS_1M, &ops1) == LIUQIN_CAM_OK);
    assert(cci0.hw_version == 0x10080000u);

    /* Verify exact cci_v2_data timing registers programmed */
    assert(hw0.mmio[LIUQIN_CCI_I2C_Mm_SCL_CTL(0) / 4u] == ((38u << 16) | 56u));
    assert(hw0.mmio[LIUQIN_CCI_I2C_Mm_SCL_CTL(1) / 4u] == ((16u << 16) | 22u));
    assert(hw1.mmio[LIUQIN_CCI_I2C_Mm_SCL_CTL(0) / 4u] == ((201u << 16) | 174u));

    /* Master 0 & Master 1 16-bit & 8-bit big-endian read/write round-trips */
    assert(liuqin_cci_read_reg16(&cci0, 0u, 0x20u, 0x0000u, &v16) == LIUQIN_CAM_OK);
    assert(v16 == LIUQIN_S5KJN1_CHIP_ID);
    assert(liuqin_cci_read_reg16(&cci0, 1u, 0x10u, 0x0000u, &v16) == LIUQIN_CAM_OK);
    assert(v16 == LIUQIN_S5KJN1_CHIP_ID);
    assert(liuqin_cci_read_reg16(&cci1, 1u, 0x10u, 0x0016u, &v16) == LIUQIN_CAM_OK);
    assert(v16 == LIUQIN_IMX596_CHIP_ID);

    assert(liuqin_cci_write_reg16(&cci0, 1u, 0x10u, 0x0202u, 0x0ABCu) == LIUQIN_CAM_OK);
    assert(liuqin_cci_read_reg16(&cci0, 1u, 0x10u, 0x0202u, &v16) == LIUQIN_CAM_OK);
    assert(v16 == 0x0ABCu);

    assert(liuqin_cci_write_reg8(&cci1, 1u, 0x10u, 0x0101u, 0x03u) == LIUQIN_CAM_OK);
    assert(liuqin_cci_read_reg8(&cci1, 1u, 0x10u, 0x0101u, &v8) == LIUQIN_CAM_OK);
    assert(v8 == 0x03u);

    /* NACK error detection + halt/reset recovery + healthy follow-up read */
    dev_m1.force_nack = true;
    uint32_t resets_before = cci0.reset_count;
    assert(liuqin_cci_read_reg16(&cci0, 1u, 0x10u, 0x0000u, &v16) == LIUQIN_CAM_ERR_NACK);
    assert(cci0.nack_count == 1u);
    assert(cci0.reset_count > resets_before);
    assert(hw0.halt_cmds >= 1u);

    dev_m1.force_nack = false;
    assert(liuqin_cci_read_reg16(&cci0, 1u, 0x10u, 0x0000u, &v16) == LIUQIN_CAM_OK);
    assert(v16 == LIUQIN_S5KJN1_CHIP_ID);

    /* Bus error detection + recovery */
    dev_m1.force_bus_err = true;
    assert(liuqin_cci_write_reg8(&cci0, 1u, 0x10u, 0x0100u, 0x01u) == LIUQIN_CAM_ERR_BUS);
    assert(cci0.bus_error_count == 1u);
    dev_m1.force_bus_err = false;

    /* Timeout detection + full controller reset recovery */
    cci0.poll_limit = 8u;
    hw0.force_queue_timeout = true;
    assert(liuqin_cci_write_reg8(&cci0, 1u, 0x10u, 0x0100u, 0x00u) == LIUQIN_CAM_ERR_TIMEOUT);
    hw0.force_queue_timeout = false;
    cci0.poll_limit = 5000u;
    assert(liuqin_cci_read_reg16(&cci0, 1u, 0x10u, 0x0000u, &v16) == LIUQIN_CAM_OK);
    assert(v16 == LIUQIN_S5KJN1_CHIP_ID);

    printf("  [PASS] CCI v2 CCI0+CCI1 Masters 0/1 BE reg I/O, NACK/bus-error/timeout reset recovery\n");
}

static void test_math_validation_and_layouts(void)
{
    LiuqinCamFrameLayout lay;

    /* QTimer 19.2 MHz -> ns exact integer conversion */
    assert(liuqin_cam_qtimer_to_ns(0ULL) == 0ULL);
    assert(liuqin_cam_qtimer_to_ns(19200000ULL) == 1000000000ULL);
    assert(liuqin_cam_qtimer_to_ns(19200ULL) == 1000000ULL);
    assert(liuqin_cam_qtimer_to_ns(19200000ULL * 3600ULL + 192000ULL) == 3600010000000ULL);

    /* CSIPHY settle_cnt for S5KJN1 700 MHz @ 400 MHz timer: ui=714ps, t_hs=89284ps, /2500=35, -6=29 */
    uint8_t sc = liuqin_cam_calc_csiphy_settle_cnt(700000000ULL, 400000000u);
    assert(sc >= 28u && sc <= 31u);

    /* Link validation: valid 4-lane 700 MHz 4080x3072@30fps RAW10 */
    assert(liuqin_cam_validate_csi_link(4u, 700000000ULL, 4080u, 3072u, 30u, 10u) == LIUQIN_CAM_OK);
    /* Invalid lane count (3 lanes) */
    assert(liuqin_cam_validate_csi_link(3u, 700000000ULL, 1920u, 1080u, 30u, 10u) == LIUQIN_CAM_ERR_INVAL);
    /* Out-of-range link freq */
    assert(liuqin_cam_validate_csi_link(4u, 20000000ULL, 1920u, 1080u, 30u, 10u) == LIUQIN_CAM_ERR_INVAL);
    /* Bandwidth exceeded: 1 lane @ 100 MHz (200 Mbps) cannot carry 4080x3072@30 RAW10 (~3.76 Gbps) */
    assert(liuqin_cam_validate_csi_link(1u, 100000000ULL, 4080u, 3072u, 30u, 10u) == LIUQIN_CAM_ERR_BANDWIDTH);

    /* RAW10 packed layout for 4080x3072: 4080*10/8 = 5100 -> 16B aligned 5104 */
    assert(liuqin_cam_calc_frame_layout(4080u, 3072u, LIUQIN_CAM_PIXFMT_RAW10_PACKED, &lay) == LIUQIN_CAM_OK);
    assert(lay.stride0 == 5104u);
    assert(lay.plane0_bytes == 5104u * 3072u);
    assert(lay.total_bytes == 5104u * 3072u);

    /* NV12 layout for 1920x1080: Y stride=1920 (16B aligned), UV offset 4 KiB aligned */
    assert(liuqin_cam_calc_frame_layout(1920u, 1080u, LIUQIN_CAM_PIXFMT_NV12, &lay) == LIUQIN_CAM_OK);
    assert(lay.stride0 == 1920u);
    assert(lay.plane0_bytes == 1920u * 1080u);
    assert((lay.uv_offset & 4095u) == 0u);
    assert(lay.plane1_bytes == 1920u * 540u);
    assert(lay.total_bytes == lay.uv_offset + lay.plane1_bytes);

    printf("  [PASS] QTimer 19.2 MHz math, CSIPHY settle_cnt, MIPI CSI-2 link & RAW10/NV12 layouts\n");
}

static void test_rear_s5kjn1_and_front_imx596_pipelines(void)
{
    FakeCci cci0_hw, cci1_hw;
    FakeSensor s5k, imx;
    FakeMmioBank csiphy_r, csiphy_f, csid_wrap, csid0, vfe0;
    FakePlatform plat;
    LiuqinCciController cci0, cci1;
    LiuqinCamPipeline rear, front;

    LiuqinCamMmioOps cci0_ops = { fake_cci_read32, fake_cci_write32, fake_cci_delay, &cci0_hw };
    LiuqinCamMmioOps cci1_ops = { fake_cci_read32, fake_cci_write32, fake_cci_delay, &cci1_hw };
    LiuqinCamMmioOps phy_r_ops = { bank_read32, bank_write32, NULL, &csiphy_r };
    LiuqinCamMmioOps phy_f_ops = { bank_read32, bank_write32, NULL, &csiphy_f };
    LiuqinCamMmioOps wrap_ops  = { bank_read32, bank_write32, NULL, &csid_wrap };
    LiuqinCamMmioOps csid_ops  = { bank_read32, bank_write32, NULL, &csid0 };
    LiuqinCamMmioOps vfe_ops   = { bank_read32, bank_write32, NULL, &vfe0 };
    LiuqinCamPlatformOps plat_ops = { fake_set_rails, fake_set_mclk, fake_set_reset, fake_read_qtimer, &plat };

    fake_cci_init(&cci0_hw, 0x10080000u);
    fake_cci_init(&cci1_hw, 0x10080000u);
    fake_sensor_init_s5kjn1(&s5k, LIUQIN_REAR_S5KJN1_I2C_ADDR);
    fake_sensor_init_imx596(&imx, 0x10u);
    cci0_hw.sensors[1] = &s5k;
    cci1_hw.sensors[1] = &imx;
    memset(&csiphy_r, 0, sizeof(csiphy_r));
    memset(&csiphy_f, 0, sizeof(csiphy_f));
    memset(&csid_wrap, 0, sizeof(csid_wrap));
    memset(&csid0, 0, sizeof(csid0));
    memset(&vfe0, 0, sizeof(vfe0));
    memset(&plat, 0, sizeof(plat));
    plat.reset_asserted[0] = true;
    plat.reset_asserted[1] = true;
    plat.qtimer_now = 19200000ULL;

    assert(liuqin_cci_init(&cci0, 0u, LIUQIN_CCI_SPEED_FAST_PLUS_1M, LIUQIN_CCI_SPEED_FAST_PLUS_1M, &cci0_ops) == LIUQIN_CAM_OK);
    assert(liuqin_cci_init(&cci1, 1u, LIUQIN_CCI_SPEED_FAST_PLUS_1M, LIUQIN_CCI_SPEED_FAST_PLUS_1M, &cci1_ops) == LIUQIN_CAM_OK);

    assert(liuqin_cam_pipeline_init(&rear, LIUQIN_CAM_SLOT_REAR_S5KJN1, &cci0,
                                    &phy_r_ops, &wrap_ops, &csid_ops, &vfe_ops, &plat_ops) == LIUQIN_CAM_OK);
    assert(liuqin_cam_pipeline_init(&front, LIUQIN_CAM_SLOT_FRONT_IMX596, &cci1,
                                    &phy_f_ops, &wrap_ops, &csid_ops, &vfe_ops, &plat_ops) == LIUQIN_CAM_OK);

    /* 1. Rear S5KJN1 wrong-ID rejection (0x3801, 0xFFFF, 0x0000) + privacy quiesce */
    uint16_t cid = 0u;
    s5k.regs[0x0000u] = 0x38u; s5k.regs[0x0001u] = 0x01u; /* Wrong ID 0x3801 vs real 0x38E1 */
    assert(liuqin_cam_probe_sensor(&rear, &cid) == LIUQIN_CAM_ERR_CHIP_ID);
    assert(cid == 0x3801u);
    assert(!rear.probed && liuqin_cam_is_privacy_quiesced(&rear));
    assert(!plat.rails[0] && !plat.mclk[0] && plat.reset_asserted[0]);

    s5k.regs[0x0000u] = 0xFFu; s5k.regs[0x0001u] = 0xFFu;
    assert(liuqin_cam_probe_sensor(&rear, &cid) == LIUQIN_CAM_ERR_CHIP_ID);
    assert(liuqin_cam_is_privacy_quiesced(&rear));

    /* Restore real S5KJN1 silicon chip_id 0x38E1 -> probe succeeds & powers back off */
    s5k.regs[0x0000u] = 0x38u; s5k.regs[0x0001u] = 0xE1u;
    assert(liuqin_cam_probe_sensor(&rear, &cid) == LIUQIN_CAM_OK);
    assert(cid == 0x38E1u && rear.probed);
    assert(liuqin_cam_is_privacy_quiesced(&rear));
    assert(!plat.rails[0] && !plat.mclk[0] && plat.reset_asserted[0]);

    /* 2. Front IMX596 MUST fail-closed while AWAITING_DT_DUMP without touching any GPIO/rail! */
    assert(liuqin_cam_probe_sensor(&front, &cid) == LIUQIN_CAM_ERR_DT_UNVERIFIED);
    assert(liuqin_cam_client_open(&front) == LIUQIN_CAM_ERR_DT_UNVERIFIED);
    assert(plat.rail_toggles[1] == 0u && plat.mclk_toggles[1] == 0u);

    /* Reject bogus DT override claiming DT_VERIFIED with UNVERIFIED GPIOs */
    LiuqinCamBoardConfig front_cfg;
    assert(liuqin_cam_default_board_config(LIUQIN_CAM_SLOT_FRONT_IMX596, &front_cfg) == LIUQIN_CAM_OK);
    front_cfg.board_flags = LIUQIN_CAM_BOARD_FLAG_DT_VERIFIED | LIUQIN_CAM_BOARD_FLAG_FRONT_LANDSCAPE;
    assert(liuqin_cam_apply_board_override(&front, &front_cfg) == LIUQIN_CAM_ERR_DT_UNVERIFIED);

    /* Apply valid on-device DT override with verified GPIOs -> probe IMX596 (0x0596) */
    front_cfg.mclk_gpio  = 103u;
    front_cfg.reset_gpio = 127u;
    front_cfg.avdd_gpio  = 53u;
    front_cfg.dvdd_gpio  = 86u;
    assert(liuqin_cam_apply_board_override(&front, &front_cfg) == LIUQIN_CAM_OK);

    imx.regs[0x0016u] = 0x05u; imx.regs[0x0017u] = 0x86u; /* Wrong IMX ID */
    assert(liuqin_cam_probe_sensor(&front, &cid) == LIUQIN_CAM_ERR_CHIP_ID);
    assert(liuqin_cam_is_privacy_quiesced(&front));

    imx.regs[0x0016u] = 0x05u; imx.regs[0x0017u] = 0x96u; /* Real IMX596 0x0596 */
    assert(liuqin_cam_probe_sensor(&front, &cid) == LIUQIN_CAM_OK);
    assert(cid == 0x0596u && front.probed && liuqin_cam_is_privacy_quiesced(&front));

    /* 3. Rear S5KJN1 mode switching, exposure/gain clamping, orientation, RAW10 ring wrap-around */
    assert(liuqin_cam_client_open(&rear) == LIUQIN_CAM_OK);
    assert(liuqin_cam_set_mode(&rear, 0u, LIUQIN_CAM_PIXFMT_RAW10_PACKED) == LIUQIN_CAM_OK); /* 4080x3072 */
    assert(liuqin_cam_set_mode(&rear, 2u, LIUQIN_CAM_PIXFMT_RAW10_PACKED) == LIUQIN_CAM_OK); /* 3840x2160 */
    assert(liuqin_cam_set_mode(&rear, 3u, LIUQIN_CAM_PIXFMT_RAW10_PACKED) == LIUQIN_CAM_OK); /* 1920x1080 */
    assert(liuqin_cam_set_mode(&rear, 0u, LIUQIN_CAM_PIXFMT_RAW10_PACKED) == LIUQIN_CAM_OK); /* Back to 4080x3072 */
    assert(liuqin_cam_set_mode(&rear, 9u, LIUQIN_CAM_PIXFMT_RAW10_PACKED) == LIUQIN_CAM_ERR_INVAL);

    /* Exposure & gain clamping (below min & above max) */
    assert(liuqin_cam_set_exposure_gain(&rear, LIUQIN_CAM_AE_MANUAL, 1u, 0u) == LIUQIN_CAM_OK);
    assert(rear.exposure_lines == LIUQIN_S5KJN1_EXPOSURE_MIN);
    assert(rear.analog_gain == LIUQIN_S5KJN1_AGAIN_MIN);

    assert(liuqin_cam_set_exposure_gain(&rear, LIUQIN_CAM_AE_MANUAL, 99999u, 500u) == LIUQIN_CAM_OK);
    assert(rear.exposure_lines == (4288u - 22u));
    assert(rear.analog_gain == LIUQIN_S5KJN1_AGAIN_MAX);

    /* VFLIP + HMIRROR updates Bayer order */
    assert(liuqin_cam_set_orientation(&rear, true, true) == LIUQIN_CAM_OK);
    assert(rear.bayer_order == LIUQIN_CAM_BAYER_GBRG);

    /* 4 KiB IOVA alignment & size bounds rejection */
    uint32_t raw_sz = rear.layout.total_bytes;
    assert(liuqin_cam_ring_queue_buffer(&rear, 0ULL, 0ULL, raw_sz) == LIUQIN_CAM_ERR_ALIGN);
    assert(liuqin_cam_ring_queue_buffer(&rear, 0x10000004ULL, 0ULL, raw_sz) == LIUQIN_CAM_ERR_ALIGN);
    assert(liuqin_cam_ring_queue_buffer(&rear, 0x10000000ULL, 0ULL, raw_sz - 16u) == LIUQIN_CAM_ERR_BOUNDS);
    assert(liuqin_cam_ring_queue_buffer(&rear, 0xFFFFF000ULL, 0ULL, raw_sz) == LIUQIN_CAM_ERR_BOUNDS);
    assert(liuqin_cam_ring_queue_buffer(&rear, 0x10000000ULL, 0x20000000ULL, raw_sz) == LIUQIN_CAM_ERR_INVAL);

    /* Cannot start stream with 0 queued buffers */
    assert(liuqin_cam_stream_start(&rear) == LIUQIN_CAM_ERR_NO_BUFFERS);

    /* Queue 4 valid 4 KiB-aligned buffers and start streaming */
    uint32_t i;
    for (i = 0u; i < 4u; i++) {
        uint64_t addr = 0x20000000ULL + (uint64_t)i * 0x01000000ULL;
        assert(liuqin_cam_ring_queue_buffer(&rear, addr, 0ULL, raw_sz) == LIUQIN_CAM_OK);
    }
    assert(liuqin_cam_stream_start(&rear) == LIUQIN_CAM_OK);

    /* Verify hardware registers written on STREAM_ON */
    assert(s5k.regs[0x0100u] == 0x01u);
    assert(s5k.regs[0x0101u] == 0x03u);
    assert(fake_sensor_read16(&s5k, 0x0202u) == (4288u - 22u));
    assert(fake_sensor_read16(&s5k, 0x0204u) == (LIUQIN_S5KJN1_AGAIN_MAX << 5));
    assert(fake_sensor_read16(&s5k, 0x034Cu) == 4080u);
    assert(fake_sensor_read16(&s5k, 0x034Eu) == 3072u);
    assert(plat.rails[0] && plat.mclk[0] && plat.mclk_hz[0] == 19200000u && !plat.reset_asserted[0]);
    assert((vfe0.regs[LIUQIN_VFE_BUS_WRITE_CLIENT_CFG(24u) / 4u] & 1u) == 1u);
    assert(vfe0.regs[LIUQIN_VFE_BUS_IMAGE_ADDR(24u) / 4u] == 0x20000000u);
    assert((csid0.regs[LIUQIN_CSID_RDI_CFG0(0u) / 4u] & LIUQIN_CSID_RDI_CFG0_ENABLE) != 0u);
    assert(csiphy_r.regs[LIUQIN_CSIPHY_CMN_CTRL(6u) / 4u] == LIUQIN_CSIPHY_CTRL6_COMMON_PWRDN_B);

    /* Integer Auto-Exposure live update while streaming */
    assert(liuqin_cam_set_exposure_gain(&rear, LIUQIN_CAM_AE_AUTO, 1000u, 8u) == LIUQIN_CAM_OK);
    assert(liuqin_cam_ae_step(&rear, 60u, 128u) == LIUQIN_CAM_OK); /* Underexposed -> increases exp */
    assert(rear.exposure_lines == 1250u);
    assert(fake_sensor_read16(&s5k, 0x0202u) == 1250u);
    assert(liuqin_cam_ae_step(&rear, 200u, 128u) == LIUQIN_CAM_OK); /* Overexposed -> lowers gain first */
    assert(rear.analog_gain < 8u);

    /* Capture ring wrap-around over 24 frames (> 3x 8-slot capacity) + monotonic seq & QTimer */
    uint64_t prev_seq = 0ULL;
    uint64_t prev_ns  = 0ULL;
    for (i = 0u; i < 24u; i++) {
        uint64_t ticks = 19200000ULL + (uint64_t)i * 640000ULL; /* 30 fps = 640,000 ticks/frame */
        LiuqinCamFrameMeta meta;
        assert(liuqin_cam_handle_buf_done_irq(&rear, ticks) == LIUQIN_CAM_OK);
        assert(liuqin_cam_ring_dequeue_frame(&rear, &meta) == LIUQIN_CAM_OK);
        assert(meta.frame_seq == prev_seq + 1ULL);
        assert(meta.qtimer_ticks == ticks);
        assert(meta.timestamp_ns > prev_ns);
        assert(meta.width == 4080u && meta.height == 3072u && meta.pixfmt == LIUQIN_CAM_PIXFMT_RAW10_PACKED);
        prev_seq = meta.frame_seq;
        prev_ns  = meta.timestamp_ns;
        /* Re-queue recycled buffer back into ring */
        assert(liuqin_cam_ring_queue_buffer(&rear, meta.iova, 0ULL, meta.size_bytes) == LIUQIN_CAM_OK);
    }
    assert(rear.ring.frames_captured == 24ULL);

    /* Drain remaining 4 queued buffers -> next IRQ triggers overflow/drop accounting */
    for (i = 0u; i < 4u; i++) {
        assert(liuqin_cam_handle_buf_done_irq(&rear, 40000000ULL + (uint64_t)i * 640000ULL) == LIUQIN_CAM_OK);
    }
    assert(liuqin_cam_handle_buf_done_irq(&rear, 50000000ULL) == LIUQIN_CAM_ERR_RING_FULL);
    assert(rear.ring.frames_dropped == 1ULL && rear.ring.ring_overflows == 1ULL);

    /* 4. Strict Privacy Interlock on stream_stop */
    assert(liuqin_cam_stream_stop(&rear) == LIUQIN_CAM_OK);
    assert(s5k.regs[0x0100u] == 0x00u);
    assert(!plat.rails[0] && !plat.mclk[0] && plat.mclk_hz[0] == 0u && plat.reset_asserted[0]);
    assert(vfe0.regs[LIUQIN_VFE_BUS_WRITE_CLIENT_CFG(24u) / 4u] == 0u);
    assert(vfe0.regs[LIUQIN_VFE_BUS_IMAGE_ADDR(24u) / 4u] == 0u);
    assert((csid0.regs[LIUQIN_CSID_RDI_CFG0(0u) / 4u] & LIUQIN_CSID_RDI_CFG0_ENABLE) == 0u);
    assert(csid0.regs[LIUQIN_CSID_RDI_CTRL(0u) / 4u] == LIUQIN_CSID_RDI_CTRL_HALT);
    assert(csiphy_r.regs[LIUQIN_CSIPHY_CMN_CTRL(5u) / 4u] == 0u);
    assert(csiphy_r.regs[LIUQIN_CSIPHY_CMN_CTRL(6u) / 4u] == 0u);
    assert(liuqin_cam_is_privacy_quiesced(&rear));

    /* 5. Multi-client refcount + fail-closed privacy shutdown EVEN IF CCI NACKs on stop! */
    assert(liuqin_cam_client_open(&rear) == LIUQIN_CAM_OK); /* Now 2 clients */
    assert(rear.active_clients == 2u);
    assert(liuqin_cam_ring_queue_buffer(&rear, 0x20000000ULL, 0ULL, raw_sz) == LIUQIN_CAM_OK);
    assert(liuqin_cam_stream_start(&rear) == LIUQIN_CAM_OK);
    assert(liuqin_cam_client_close(&rear) == LIUQIN_CAM_OK); /* 1 client remains -> still streaming */
    assert(rear.streaming && rear.active_clients == 1u);

    /* Simulate wedged sensor (CCI NACK on STREAM_OFF) when last client closes */
    s5k.force_nack = true;
    assert(liuqin_cam_client_close(&rear) == LIUQIN_CAM_OK); /* Last client closed -> forced power cut! */
    s5k.force_nack = false;
    assert(rear.active_clients == 0u);
    assert(liuqin_cam_is_privacy_quiesced(&rear));
    assert(!plat.rails[0] && !plat.mclk[0] && plat.reset_asserted[0]);
    assert(vfe0.regs[LIUQIN_VFE_BUS_WRITE_CLIENT_CFG(24u) / 4u] == 0u);

    /* 6. Front Sony IMX596 NV12 FaceTime 1080p30 + 720p30 + Sony GROUPED_PARAMETER_HOLD */
    assert(liuqin_cam_client_open(&front) == LIUQIN_CAM_OK);
    assert(liuqin_cam_set_mode(&front, 0u, LIUQIN_CAM_PIXFMT_NV12) == LIUQIN_CAM_OK); /* 2592x1944 */
    assert(liuqin_cam_set_mode(&front, 2u, LIUQIN_CAM_PIXFMT_NV12) == LIUQIN_CAM_OK); /* 1280x720 */
    assert(liuqin_cam_set_mode(&front, 1u, LIUQIN_CAM_PIXFMT_NV12) == LIUQIN_CAM_OK); /* 1920x1080 */
    assert(liuqin_cam_set_exposure_gain(&front, LIUQIN_CAM_AE_MANUAL, 2000u, 1500u) == LIUQIN_CAM_OK);
    assert(front.exposure_lines == (1200u - 10u));
    assert(front.analog_gain == LIUQIN_IMX596_AGAIN_CODE_MAX);

    uint32_t nv12_sz = front.layout.total_bytes;
    assert(liuqin_cam_ring_queue_buffer(&front, 0x30000000ULL, 0ULL, nv12_sz) == LIUQIN_CAM_OK);
    assert(liuqin_cam_ring_queue_buffer(&front, 0x31000000ULL, 0x31800000ULL, front.layout.plane0_bytes) == LIUQIN_CAM_OK);
    assert(liuqin_cam_stream_start(&front) == LIUQIN_CAM_OK);

    /* Verify Sony GROUPED_PARAMETER_HOLD (0x0104) wrapped 0x0202/0x0204 writes */
    assert(imx.group_hold_on_writes >= 1u && imx.group_hold_off_writes == imx.group_hold_on_writes);
    assert(imx.regs[0x0100u] == 0x01u);
    assert(fake_sensor_read16(&imx, 0x0202u) == 1190u);
    assert(fake_sensor_read16(&imx, 0x0204u) == 960u);
    /* Verify VFE NV12 dual write masters WM0 (Y) & WM1 (UV) */
    assert((vfe0.regs[LIUQIN_VFE_BUS_WRITE_CLIENT_CFG(0u) / 4u] & 1u) == 1u);
    assert((vfe0.regs[LIUQIN_VFE_BUS_WRITE_CLIENT_CFG(1u) / 4u] & 1u) == 1u);
    assert(vfe0.regs[LIUQIN_VFE_BUS_IMAGE_ADDR(0u) / 4u] == 0x30000000u);
    assert(vfe0.regs[LIUQIN_VFE_BUS_IMAGE_ADDR(1u) / 4u] == (0x30000000u + front.layout.uv_offset));

    LiuqinCamFrameMeta fm;
    assert(liuqin_cam_handle_buf_done_irq(&front, 0ULL) == LIUQIN_CAM_OK); /* Auto-reads QTimer from plat */
    assert(liuqin_cam_ring_dequeue_frame(&front, &fm) == LIUQIN_CAM_OK);
    assert(fm.pixfmt == LIUQIN_CAM_PIXFMT_NV12 && fm.uv_iova == 0x30000000ULL + front.layout.uv_offset);
    assert(fm.qtimer_ticks == 19200000ULL && fm.timestamp_ns == 1000000000ULL);
    /* Second buffer's explicit UV IOVA armed into WM1 */
    assert(vfe0.regs[LIUQIN_VFE_BUS_IMAGE_ADDR(0u) / 4u] == 0x31000000u);
    assert(vfe0.regs[LIUQIN_VFE_BUS_IMAGE_ADDR(1u) / 4u] == 0x31800000u);

    /* Close front client -> strict privacy shutdown clears WM0/WM1, IMX596 0x0100=0, rails OFF */
    assert(liuqin_cam_client_close(&front) == LIUQIN_CAM_OK);
    assert(imx.regs[0x0100u] == 0x00u);
    assert(vfe0.regs[LIUQIN_VFE_BUS_WRITE_CLIENT_CFG(0u) / 4u] == 0u);
    assert(vfe0.regs[LIUQIN_VFE_BUS_WRITE_CLIENT_CFG(1u) / 4u] == 0u);
    assert(liuqin_cam_is_privacy_quiesced(&front));

    printf("  [PASS] Rear S5KJN1 (0x38E1) + Front IMX596 (0x0596, DT-gated) + RAW10/NV12 ring + strict privacy\n");
}

int main(void)
{
    test_cci_engine_and_error_recovery();
    test_math_validation_and_layouts();
    test_rear_s5kjn1_and_front_imx596_pipelines();
    printf("PASS [C11 ASAN/UBSAN]: SM8475 CAMSS + CCI v2 + S5KJN1 + IMX596 core verified\n");
    return 0;
}
'''


CPP17_TEST_SRC = r'''
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

extern "C" {
#include "LiuqinCameraCamss.h"

int liuqin_camera_host_init(const LiuqinCamMmioOps *cci0_mmio,
                            const LiuqinCamMmioOps *cci1_mmio,
                            const LiuqinCamMmioOps *csiphy_rear_mmio,
                            const LiuqinCamMmioOps *csiphy_front_mmio,
                            const LiuqinCamMmioOps *csid_wrapper_mmio,
                            const LiuqinCamMmioOps *csid_mmio,
                            const LiuqinCamMmioOps *vfe_mmio,
                            const LiuqinCamPlatformOps *plat);
int liuqin_camera_shutdown(void);
int liuqin_camera_apply_board_override(LiuqinCamSensorSlot slot,
                                       const LiuqinCamBoardConfig *cfg);
int liuqin_camera_get_capabilities(LiuqinCamSensorSlot slot,
                                   LiuqinCamCapabilities *out);
int liuqin_camera_probe_sensor(LiuqinCamSensorSlot slot, uint16_t *out_chip_id);
int liuqin_camera_open(LiuqinCamSensorSlot slot);
int liuqin_camera_close(LiuqinCamSensorSlot slot);
int liuqin_camera_set_mode(LiuqinCamSensorSlot slot,
                           uint8_t mode_index,
                           LiuqinCamPixelFormat pixfmt);
int liuqin_camera_set_orientation(LiuqinCamSensorSlot slot,
                                  bool hmirror,
                                  bool vflip);
int liuqin_camera_set_exposure_gain(LiuqinCamSensorSlot slot,
                                    LiuqinCamExposureMode ae_mode,
                                    uint32_t exposure_lines,
                                    uint32_t analog_gain);
int liuqin_camera_queue_buffer(LiuqinCamSensorSlot slot,
                               uint64_t iova,
                               uint64_t uv_iova,
                               uint32_t size_bytes);
int liuqin_camera_stream_start(LiuqinCamSensorSlot slot);
int liuqin_camera_stream_stop(LiuqinCamSensorSlot slot);
int liuqin_camera_handle_frame_irq(LiuqinCamSensorSlot slot,
                                   uint64_t qtimer_ticks);
int liuqin_camera_dequeue_frame(LiuqinCamSensorSlot slot,
                                LiuqinCamFrameMeta *out);
int liuqin_camera_privacy_shutdown_all(void);
int liuqin_camera_snapshot(LiuqinCamSensorSlot slot, LiuqinCamSnapshot *out);
}

namespace {

struct MiniSensor {
    uint8_t  addr7 = 0u;
    uint16_t ptr   = 0u;
    uint8_t  regs[65536]{};
};

struct MiniCci {
    uint32_t    regs[0x1000u / 4u]{};
    uint32_t    fifo[2][2][64]{};
    uint32_t    cnt[2][2]{};
    uint32_t    rd_words[2][8]{};
    uint32_t    rd_lvl[2]{};
    uint32_t    rd_pos[2]{};
    uint32_t    irq = 0u;
    MiniSensor *dev[2]{};
};

uint32_t cciRd(void *ctx, uint32_t off)
{
    auto *c = static_cast<MiniCci *>(ctx);
    if (off == LIUQIN_CCI_IRQ_STATUS_0) return c->irq;
    for (uint8_t m = 0u; m < 2u; m++) {
        if (off == LIUQIN_CCI_I2C_Mm_READ_BUF_LEVEL(m)) return c->rd_lvl[m];
        if (off == LIUQIN_CCI_I2C_Mm_READ_DATA(m)) return c->rd_words[m][c->rd_pos[m]++];
        if (off == LIUQIN_CCI_I2C_Mm_Qn_CUR_WORD_CNT(m, 0u)) return c->cnt[m][0];
        if (off == LIUQIN_CCI_I2C_Mm_Qn_CUR_WORD_CNT(m, 1u)) return c->cnt[m][1];
    }
    return c->regs[off / 4u];
}

void cciWr(void *ctx, uint32_t off, uint32_t val)
{
    auto *c = static_cast<MiniCci *>(ctx);
    if (off == LIUQIN_CCI_RESET_CMD) {
        memset(c->cnt, 0, sizeof(c->cnt));
        c->irq |= LIUQIN_CCI_IRQ_RST_DONE_ACK;
        return;
    }
    if (off == LIUQIN_CCI_IRQ_CLEAR_0) {
        c->irq &= ~val;
        return;
    }
    if (off == LIUQIN_CCI_IRQ_GLOBAL_CLEAR_CMD) return;
    if (off == LIUQIN_CCI_QUEUE_START) {
        for (uint8_t m = 0u; m < 2u; m++) {
            for (uint8_t q = 0u; q < 2u; q++) {
                if (!(val & (1u << (m * 2u + q)))) continue;
                uint32_t n = c->cnt[m][q];
                uint8_t addr = 0u;
                for (uint32_t i = 0u; i < n; ) {
                    uint32_t w = c->fifo[m][q][i++];
                    uint32_t op = w & 0x0Fu;
                    if (op == LIUQIN_CCI_OP_SET_PARAM) {
                        addr = static_cast<uint8_t>((w >> 4) & 0x7Fu);
                    } else if (op == LIUQIN_CCI_OP_WRITE) {
                        uint32_t len = (w >> 4) & 0x0Fu;
                        uint8_t raw[16]{};
                        raw[0] = static_cast<uint8_t>(w);
                        raw[1] = static_cast<uint8_t>(w >> 8);
                        raw[2] = static_cast<uint8_t>(w >> 16);
                        raw[3] = static_cast<uint8_t>(w >> 24);
                        uint32_t extra = (1u + len > 4u) ? (len / 4u) : 0u;
                        for (uint32_t k = 0u; k < extra && i < n; k++) {
                            uint32_t nw = c->fifo[m][q][i++];
                            raw[4u + k * 4u + 0u] = static_cast<uint8_t>(nw);
                            raw[4u + k * 4u + 1u] = static_cast<uint8_t>(nw >> 8);
                            raw[4u + k * 4u + 2u] = static_cast<uint8_t>(nw >> 16);
                            raw[4u + k * 4u + 3u] = static_cast<uint8_t>(nw >> 24);
                        }
                        MiniSensor *s = c->dev[m];
                        if (!s || s->addr7 != addr) {
                            c->irq |= (m == 0u) ? LIUQIN_CCI_IRQ_M0_Q0_NACK_ERR : LIUQIN_CCI_IRQ_M1_Q0_NACK_ERR;
                            break;
                        }
                        s->ptr = static_cast<uint16_t>((static_cast<uint16_t>(raw[1]) << 8) | raw[2]);
                        for (uint32_t k = 0u; k + 2u < len; k++) {
                            s->regs[static_cast<uint16_t>(s->ptr + k)] = raw[3u + k];
                        }
                    } else if (op == LIUQIN_CCI_OP_READ) {
                        uint32_t len = (w >> 4) & 0xFFu;
                        MiniSensor *s = c->dev[m];
                        uint8_t pk[16]{};
                        pk[0] = 0x5Au;
                        for (uint32_t k = 0u; k < len; k++) {
                            pk[1u + k] = s->regs[static_cast<uint16_t>(s->ptr + k)];
                        }
                        uint32_t nrd = (len / 4u) + 1u;
                        for (uint32_t k = 0u; k < nrd; k++) {
                            c->rd_words[m][k] = static_cast<uint32_t>(pk[k * 4u]) |
                                                (static_cast<uint32_t>(pk[k * 4u + 1u]) << 8) |
                                                (static_cast<uint32_t>(pk[k * 4u + 2u]) << 16) |
                                                (static_cast<uint32_t>(pk[k * 4u + 3u]) << 24);
                        }
                        c->rd_lvl[m] = nrd;
                        c->rd_pos[m] = 0u;
                        c->irq |= (m == 0u) ? LIUQIN_CCI_IRQ_M0_RD_DONE : LIUQIN_CCI_IRQ_M1_RD_DONE;
                    } else if (op == LIUQIN_CCI_OP_REPORT) {
                        c->irq |= (m == 0u)
                                  ? ((q == 0u) ? LIUQIN_CCI_IRQ_M0_Q0_REPORT : LIUQIN_CCI_IRQ_M0_Q1_REPORT)
                                  : ((q == 0u) ? LIUQIN_CCI_IRQ_M1_Q0_REPORT : LIUQIN_CCI_IRQ_M1_Q1_REPORT);
                    }
                }
                c->cnt[m][q] = 0u;
            }
        }
        return;
    }
    for (uint8_t m = 0u; m < 2u; m++) {
        for (uint8_t q = 0u; q < 2u; q++) {
            if (off == LIUQIN_CCI_I2C_Mm_Qn_LOAD_DATA(m, q)) {
                c->fifo[m][q][c->cnt[m][q]++] = val;
                return;
            }
        }
    }
    c->regs[off / 4u] = val;
}

struct MiniBank {
    uint32_t regs[0x4000u / 4u]{};
};

uint32_t bankRd(void *ctx, uint32_t off) { return static_cast<MiniBank *>(ctx)->regs[off / 4u]; }
void     bankWr(void *ctx, uint32_t off, uint32_t val) { static_cast<MiniBank *>(ctx)->regs[off / 4u] = val; }

struct MiniPlat {
    bool rails[2]{};
    bool mclk[2]{};
    bool rst[2]{ true, true };
};

int setRails(void *ctx, LiuqinCamSensorSlot s, bool en) { static_cast<MiniPlat *>(ctx)->rails[s] = en; return 0; }
int setMclk(void *ctx, LiuqinCamSensorSlot s, bool en, uint32_t) { static_cast<MiniPlat *>(ctx)->mclk[s] = en; return 0; }
int setRst(void *ctx, LiuqinCamSensorSlot s, bool a) { static_cast<MiniPlat *>(ctx)->rst[s] = a; return 0; }
uint64_t readQt(void *) { return 38400000ULL; }

} // namespace

int main()
{
    MiniSensor rearDev{}, frontDev{};
    rearDev.addr7 = LIUQIN_REAR_S5KJN1_I2C_ADDR;
    rearDev.regs[0x0000u] = 0x38u; rearDev.regs[0x0001u] = 0xE1u;
    frontDev.addr7 = 0x10u;
    frontDev.regs[0x0016u] = 0x05u; frontDev.regs[0x0017u] = 0x96u;

    MiniCci cci0{}, cci1{};
    cci0.dev[1] = &rearDev;
    cci1.dev[1] = &frontDev;
    MiniBank phyR{}, phyF{}, wrap{}, csid{}, vfe{};
    MiniPlat plat{};

    const LiuqinCamMmioOps cci0Ops{ cciRd, cciWr, nullptr, &cci0 };
    const LiuqinCamMmioOps cci1Ops{ cciRd, cciWr, nullptr, &cci1 };
    const LiuqinCamMmioOps phyROps{ bankRd, bankWr, nullptr, &phyR };
    const LiuqinCamMmioOps phyFOps{ bankRd, bankWr, nullptr, &phyF };
    const LiuqinCamMmioOps wrapOps{ bankRd, bankWr, nullptr, &wrap };
    const LiuqinCamMmioOps csidOps{ bankRd, bankWr, nullptr, &csid };
    const LiuqinCamMmioOps vfeOps{ bankRd, bankWr, nullptr, &vfe };
    const LiuqinCamPlatformOps platOps{ setRails, setMclk, setRst, readQt, &plat };

    assert(liuqin_camera_host_init(&cci0Ops, &cci1Ops, &phyROps, &phyFOps,
                                   &wrapOps, &csidOps, &vfeOps, &platOps) == LIUQIN_CAM_OK);

    /* CoreMediaIO capabilities reflect DT-verified rear & DT-gated front */
    LiuqinCamCapabilities capR{}, capF{};
    assert(liuqin_camera_get_capabilities(LIUQIN_CAM_SLOT_REAR_S5KJN1, &capR) == LIUQIN_CAM_OK);
    assert(capR.dt_verified && capR.expected_chip_id == 0x38E1u && capR.mode_count == 4u);
    assert(liuqin_camera_get_capabilities(LIUQIN_CAM_SLOT_FRONT_IMX596, &capF) == LIUQIN_CAM_OK);
    assert(!capF.dt_verified && capF.landscape_native && capF.expected_chip_id == 0x0596u && capF.mode_count == 3u);

    /* Probe rear S5KJN1, stream 1080p30 RAW10, capture frame, verify privacy kill-switch */
    uint16_t chip = 0u;
    assert(liuqin_camera_probe_sensor(LIUQIN_CAM_SLOT_REAR_S5KJN1, &chip) == LIUQIN_CAM_OK);
    assert(chip == 0x38E1u);
    assert(liuqin_camera_open(LIUQIN_CAM_SLOT_REAR_S5KJN1) == LIUQIN_CAM_OK);
    assert(liuqin_camera_set_mode(LIUQIN_CAM_SLOT_REAR_S5KJN1, 3u, LIUQIN_CAM_PIXFMT_RAW10_PACKED) == LIUQIN_CAM_OK);
    assert(liuqin_camera_set_orientation(LIUQIN_CAM_SLOT_REAR_S5KJN1, true, false) == LIUQIN_CAM_OK);
    assert(liuqin_camera_set_exposure_gain(LIUQIN_CAM_SLOT_REAR_S5KJN1, LIUQIN_CAM_AE_MANUAL, 500u, 12u) == LIUQIN_CAM_OK);
    assert(liuqin_camera_queue_buffer(LIUQIN_CAM_SLOT_REAR_S5KJN1, 0x40000000ULL, 0ULL, 0x01000000u) == LIUQIN_CAM_OK);
    assert(liuqin_camera_stream_start(LIUQIN_CAM_SLOT_REAR_S5KJN1) == LIUQIN_CAM_OK);
    assert(liuqin_camera_handle_frame_irq(LIUQIN_CAM_SLOT_REAR_S5KJN1, 0ULL) == LIUQIN_CAM_OK);

    LiuqinCamFrameMeta meta{};
    assert(liuqin_camera_dequeue_frame(LIUQIN_CAM_SLOT_REAR_S5KJN1, &meta) == LIUQIN_CAM_OK);
    assert(meta.frame_seq == 1ULL && meta.qtimer_ticks == 38400000ULL && meta.timestamp_ns == 2000000000ULL);

    /* Unlock front IMX596 via DT override and probe */
    LiuqinCamBoardConfig fcfg{};
    assert(liuqin_cam_default_board_config(LIUQIN_CAM_SLOT_FRONT_IMX596, &fcfg) == LIUQIN_CAM_OK);
    fcfg.board_flags = LIUQIN_CAM_BOARD_FLAG_DT_VERIFIED | LIUQIN_CAM_BOARD_FLAG_FRONT_LANDSCAPE;
    fcfg.mclk_gpio = 103u; fcfg.reset_gpio = 127u; fcfg.avdd_gpio = 53u; fcfg.dvdd_gpio = 86u;
    assert(liuqin_camera_apply_board_override(LIUQIN_CAM_SLOT_FRONT_IMX596, &fcfg) == LIUQIN_CAM_OK);
    assert(liuqin_camera_probe_sensor(LIUQIN_CAM_SLOT_FRONT_IMX596, &chip) == LIUQIN_CAM_OK);
    assert(chip == 0x0596u);

    /* Global hardware privacy kill-switch shuts down active rear stream immediately */
    assert(liuqin_camera_privacy_shutdown_all() == LIUQIN_CAM_OK);
    LiuqinCamSnapshot snapR{}, snapF{};
    assert(liuqin_camera_snapshot(LIUQIN_CAM_SLOT_REAR_S5KJN1, &snapR) == LIUQIN_CAM_OK);
    assert(liuqin_camera_snapshot(LIUQIN_CAM_SLOT_FRONT_IMX596, &snapF) == LIUQIN_CAM_OK);
    assert(snapR.privacy_quiesced && snapF.privacy_quiesced);
    assert(rearDev.regs[0x0100u] == 0x00u && !plat.rails[0] && !plat.mclk[0] && plat.rst[0]);

    assert(liuqin_camera_shutdown() == LIUQIN_CAM_OK);
    printf("PASS [C++17 ASAN/UBSAN]: LiuqinCameraDriver end-to-end C ABI + CoreMediaIO + privacy verified\n");
    return 0;
}
'''


# Faithful minimal XNU 12377.121.6 Kernel.framework stubs for -DKERNEL=1 verification.
XNU_KERNEL_STUBS: dict[str, str] = {
    'IOKit/IOReturn.h': (
        '#pragma once\n'
        '#include <stdint.h>\n'
        'typedef int32_t IOReturn;\n'
        '#define kIOReturnSuccess     0\n'
        '#define kIOReturnBadArgument (-536870206)\n'
        '#define kIOReturnUnsupported (-536870201)\n'
        '#define kIOReturnNotReady    (-536870184)\n'
    ),
    'IOKit/IOLib.h': (
        '#pragma once\n'
        '#include <stddef.h>\n'
        '#include <stdint.h>\n'
        'extern "C" void IOLog(const char *, ...);\n'
        'extern "C" void IODelay(unsigned int microseconds);\n'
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
        '#define OSSafeReleaseNULL(p) do { if (p) { (p)->release(); (p) = nullptr; } } while (0)\n'
        '#define OSDynamicCast(cls, obj) (static_cast<cls *>(obj))\n'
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
        '    bool getValue() const;\n'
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
        '    uint32_t unsigned32BitValue() const;\n'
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
        '    OSObject *getObject(const char *) const;\n'
        '    bool setObject(const char *, const OSObject *);\n'
        '};\n'
    ),
    'IOKit/IODeviceMemory.h': (
        '#pragma once\n'
        '#include <stddef.h>\n'
        '#include <stdint.h>\n'
        '#include <libkern/c++/OSObject.h>\n'
        '#define kIOMapAnywhere     0x00000001u\n'
        '#define kIOMapInhibitCache 0x00000400u\n'
        'class IOMemoryMap : public OSObject {\n'
        'public:\n'
        '    uint64_t getVirtualAddress();\n'
        '};\n'
        'class IODeviceMemory : public OSObject {\n'
        'public:\n'
        '    static IODeviceMemory *withRange(uint64_t address, uint64_t length);\n'
        '    IOMemoryMap *map(uint32_t options = 0);\n'
        '};\n'
    ),
    'IOKit/IOService.h': (
        '#pragma once\n'
        '#include <IOKit/IOReturn.h>\n'
        '#include <libkern/c++/OSDictionary.h>\n'
        'class IOService : public OSObject {\n'
        'public:\n'
        '    using OSObject::init;\n'
        '    virtual bool init(OSDictionary *dictionary) { (void)dictionary; return true; }\n'
        '    virtual bool attach(IOService *provider) { (void)provider; return true; }\n'
        '    virtual void stop(IOService *provider) { (void)provider; }\n'
        '    virtual void registerService(uint32_t options = 0) { (void)options; }\n'
        '    virtual IOReturn setProperties(OSObject *properties) { (void)properties; return kIOReturnUnsupported; }\n'
        '    void setName(const char *name);\n'
        '    bool setProperty(const char *key, OSObject *anObject);\n'
        '    bool setProperty(const char *key, const char *cString);\n'
        '    bool setProperty(const char *key, unsigned long long value, unsigned int numberOfBits);\n'
        '    static IOService *getPlatform();\n'
        '};\n'
    ),
    'IOKit/IOPlatformExpert.h': '#pragma once\n#include <IOKit/IOService.h>\n',
    'pexpert/pexpert.h': (
        '#pragma once\n'
        '#include <stdbool.h>\n'
        'extern "C" bool PE_parse_boot_argn(const char *, void *, int);\n'
    ),
    'sys/errno.h': '#pragma once\n#include <errno.h>\n',
}


def pick_compilers(candidates: tuple[str, ...]) -> list[str]:
    found: list[str] = []
    seen_real: set[Path] = set()
    for name in candidates:
        path = shutil.which(name)
        if path:
            real = Path(path).resolve()
            if real not in seen_real:
                seen_real.add(real)
                found.append(path)
    if not found:
        raise RuntimeError(f'No compiler found among {candidates}')
    return found


def supports_asan(compiler: str, is_cxx: bool, tmp_dir: Path) -> bool:
    ext = '.cpp' if is_cxx else '.c'
    probe_src = tmp_dir / f'asan_probe_{Path(compiler).name}{ext}'
    probe_bin = tmp_dir / f'asan_probe_{Path(compiler).name}'
    probe_src.write_text('int main(void) { return 0; }\n', encoding='utf-8')
    res = subprocess.run(
        [compiler, '-fsanitize=address,undefined', str(probe_src), '-o', str(probe_bin)],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    return res.returncode == 0


def run_checked(cmd: list[str], label: str) -> str:
    res = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    if res.returncode != 0:
        print(f'FAIL ({label}): {" ".join(cmd)}', file=sys.stderr)
        print(res.stdout, file=sys.stderr)
        raise SystemExit(res.returncode)
    if res.stdout.strip():
        print(res.stdout.rstrip())
    return res.stdout


def main() -> int:
    verify_header_hardware_constants()

    c_compilers = pick_compilers(('cc', 'clang'))
    cxx_compilers = pick_compilers(('c++', 'clang++'))
    inc_flags = [f'-I{CAM_DIR}']
    warn_flags = ['-Wall', '-Wextra', '-Werror', '-g']

    with tempfile.TemporaryDirectory(prefix='liuqin-camera-camss-test-') as tmp:
        td = Path(tmp)

        # 1. Pure ISO C11 tests under both cc and clang (with ASAN/UBSAN where runtime is installed)
        c11_src = td / 'test_camera_c11.c'
        c11_src.write_text(C11_TEST_SRC, encoding='utf-8')
        c11_asan_ran = False
        for cc in c_compilers:
            tag = Path(cc).name
            has_san = supports_asan(cc, False, td)
            san_flags = ['-fsanitize=address,undefined'] if has_san else []
            if has_san:
                c11_asan_ran = True
            c11_bin = td / f'test_camera_c11_{tag}'
            run_checked(
                [cc, '-std=c11', *warn_flags, *san_flags, *inc_flags, str(CAM_C), str(c11_src), '-o', str(c11_bin)],
                f'compile-c11-{tag}',
            )
            run_checked([str(c11_bin)], f'run-c11-{tag}')
        assert c11_asan_ran, 'At least one C compiler must support -fsanitize=address,undefined'

        # 2. C++17 integrated host tests under both c++ and clang++
        cpp_src = td / 'test_camera_cpp17.cpp'
        cpp_src.write_text(CPP17_TEST_SRC, encoding='utf-8')
        cpp_asan_ran = False
        for cxx in cxx_compilers:
            tag = Path(cxx).name
            matching_cc = shutil.which('clang') if 'clang' in tag else c_compilers[0]
            assert matching_cc is not None
            has_san = supports_asan(cxx, True, td)
            san_flags = ['-fsanitize=address,undefined'] if has_san else []
            if has_san:
                cpp_asan_ran = True
            cam_obj = td / f'LiuqinCameraCamss_{tag}.o'
            drv_obj = td / f'LiuqinCameraDriver_{tag}.o'
            cpp_bin = td / f'test_camera_cpp17_{tag}'

            run_checked(
                [matching_cc, '-std=c11', *warn_flags, *san_flags, *inc_flags, '-c', str(CAM_C), '-o', str(cam_obj)],
                f'compile-camss-obj-{tag}',
            )
            run_checked(
                [
                    cxx, '-std=c++17', '-fno-exceptions', '-fno-rtti', '-Woverloaded-virtual',
                    *warn_flags, *san_flags, *inc_flags, '-c', str(CAM_CPP), '-o', str(drv_obj),
                ],
                f'compile-driver-obj-{tag}',
            )
            run_checked(
                [
                    cxx, '-std=c++17', '-fno-exceptions', '-fno-rtti',
                    *warn_flags, *san_flags, *inc_flags, str(cam_obj), str(drv_obj), str(cpp_src), '-o', str(cpp_bin),
                ],
                f'link-cpp17-{tag}',
            )
            run_checked([str(cpp_bin)], f'run-cpp17-{tag}')
        assert cpp_asan_ran, 'At least one C++ compiler must support -fsanitize=address,undefined'

        # 3. XNU 12377.121.6 -DKERNEL=1 compilation check (c++ and clang++)
        stub_dir = td / 'xnu-stubs'
        for rel, content in XNU_KERNEL_STUBS.items():
            dst = stub_dir / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            dst.write_text(content, encoding='utf-8')

        kernel_obj_for_size: Path | None = None
        for k_cxx in cxx_compilers:
            tag = Path(k_cxx).name
            k_obj = td / f'LiuqinCameraDriver.kernel.{tag}.o'
            run_checked(
                [
                    k_cxx, '-std=c++17', '-DKERNEL=1', '-fno-exceptions', '-fno-rtti',
                    '-Wall', '-Wextra', '-Werror', '-Woverloaded-virtual',
                    '-isystem', str(stub_dir), *inc_flags,
                    '-c', str(CAM_CPP), '-o', str(k_obj),
                ],
                f'kernel-stubs-{tag}',
            )
            kernel_obj_for_size = k_obj
            print(f'PASS [-DKERNEL=1 {tag}]: LiuqinCameraDriver.cpp compiled cleanly against XNU 12377 stubs')

        # 4. Zero dynamic allocation, zero float symbols, and 0 B static mutable .data/.bss audit
        nm = shutil.which('nm')
        assert nm is not None, 'nm binary required for symbol audit'
        size_bin = shutil.which('size')
        assert size_bin is not None, 'size binary required for section audit'

        forbidden = {
            'malloc', 'calloc', 'realloc', 'free',
            '__adddf3', '__subdf3', '__muldf3', '__divdf3',
            '__addsf3', '__subsf3', '__mulsf3', '__divsf3',
            '__floatsidf', '__floatunsidf', '__fixdfsi', '__fixunsdfsi',
        }
        for cc in c_compilers:
            tag = Path(cc).name
            plain_obj = td / f'LiuqinCameraCamss.plain.{tag}.o'
            run_checked(
                [
                    cc, '-std=c11', '-Os', '-mgeneral-regs-only',
                    '-Wall', '-Wextra', '-Werror', *inc_flags,
                    '-c', str(CAM_C), '-o', str(plain_obj),
                ],
                f'plain-camss-obj-{tag}',
            )
            undef_out = subprocess.check_output([nm, '-u', str(plain_obj)], text=True)
            for line in undef_out.splitlines():
                parts = line.strip().split()
                if not parts:
                    continue
                sym = parts[-1].lstrip('_')
                if sym in forbidden or parts[-1] in forbidden:
                    print(f'FAIL: LiuqinCameraCamss.o ({tag}) references forbidden symbol {parts[-1]}', file=sys.stderr)
                    return 1
            sz_cam = subprocess.check_output([size_bin, str(plain_obj)], text=True).splitlines()
            assert len(sz_cam) >= 2
            cols = sz_cam[1].split()
            cam_data, cam_bss = int(cols[1]), int(cols[2])
            assert cam_data == 0 and cam_bss == 0, (
                f'LiuqinCameraCamss.o ({tag}) must have 0 B static mutable .data/.bss, got data={cam_data} bss={cam_bss}'
            )
            print(f'  [PASS] [{tag}] Zero alloc/float symbols & 0 B static .data/.bss in LiuqinCameraCamss.o')

        if kernel_obj_for_size is not None:
            sz_drv = subprocess.check_output([size_bin, str(kernel_obj_for_size)], text=True).splitlines()
            assert len(sz_drv) >= 2
            dcols = sz_drv[1].split()
            drv_data, drv_bss = int(dcols[1]), int(dcols[2])
            assert (drv_data + drv_bss) <= 256, (
                f'LiuqinCameraDriver.kernel.o static data+bss too large: {drv_data}+{drv_bss}'
            )
            print(f'  [PASS] Minimal static __DATA in LiuqinCameraDriver.kernel.o (data={drv_data}, bss={drv_bss})')

    print('PASS: SM8475 Phase 5 Dual Camera (S5KJN1 + IMX596) CAMSS/CCI/Privacy 100% verified')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
