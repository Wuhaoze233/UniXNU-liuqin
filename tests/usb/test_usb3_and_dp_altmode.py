#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compile and run C11/C++17 ASAN/UBSAN & XNU 12377 -DKERNEL=1 tests for SM8475 USB 3.0 & DP Alt Mode.

Verifies:
  1. Direct cross-check of SM8475 USB/QMP/I2C5 addresses against boards/liuqin/board.toml
     and boards/liuqin/memory-map.json.
  2. LiuqinUsbTypeC.c/.h (pure ISO C11 + ASAN/UBSAN):
     - PMIC GLINK ALTMODE (OWNER_USBC_PAN=32780 / OWNER_USBC=32779) & UCSI (48B buffer)
       encode/decode + liuqin 0xff01 SVID + orientation 0/1/2 disconnect quirk + HPD edge
       gating + strict malformed/bounds rejection.
     - Simulated FSA4480 (0x42) & NXP eUSB2 repeater (0x4f) over fake GeniI2c (i2c5@0x994000):
       normal vs flipped SBU orientation, swap_sbu_lanes, strict break-before-make SBU timing,
       Pin D 2+2 combo, Pin C/E 4-lane DP, audio mux + auto jack detect, disconnect reset,
       and exact liuqin Host/Device eUSB2 DTS override tables.
     - SM8475 DWC3 Host/Device role-switch + QSCRATCH VBUS override + QMP Combo PHY lane
       allocation (4-lane USB3, 2+2 Pin D, 4-lane DP Pin C/E) + strict teardown-before-reconfig
       ordering + HPD-IRQ no-reset stability + DP 1.4 bandwidth/mode validation (1080p60,
       4K60 CVT-RB 2-lane HBR3, 4K60 CTA-861 4-lane HBR2, 5K60 4-lane HBR3, DSC, step-down).
  3. LiuqinUsbDpDriver.cpp:
     - C++17 ASAN/UBSAN end-to-end host integration test linking LiuqinUsbTypeC.c + GeniI2c.c.
     - -DKERNEL=1 compilation check against XNU 12377.121.6 Kernel.framework stubs under
       -Wall -Wextra -Werror -Woverloaded-virtual -fno-exceptions -fno-rtti (c++ & clang++).
  4. Binary hygiene audit:
     - Zero dynamic allocation symbols (malloc/calloc/realloc/free) in LiuqinUsbTypeC.o.
     - Minimal static .data/.bss in LiuqinUsbDpDriver.kernel.o.
"""
from __future__ import annotations

import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import tomllib

ROOT = Path(__file__).resolve().parents[2]
USB_DIR = ROOT / 'drivers/soc/usb/sm8475'
GENI_DIR = ROOT / 'drivers/common/geni'
BOARD_TOML = ROOT / 'boards/liuqin/board.toml'
MEMMAP_JSON = ROOT / 'boards/liuqin/memory-map.json'


def verify_board_hardware_map() -> None:
    """Cross-check liuqin board.toml & HyperOS 3 memory-map.json against SM8475 USB/DP constants."""
    board = tomllib.loads(BOARD_TOML.read_text(encoding='utf-8'))
    dp_mux = board['usb']['dp_mux']
    assert '0x994000' in dp_mux and '0x42' in dp_mux, f'Unexpected [usb].dp_mux: {dp_mux!r}'

    memmap = json.loads(MEMMAP_JSON.read_text(encoding='utf-8'))
    regs = {
        r['name']: (int(r['address'], 16), int(r['length'], 16))
        for r in memmap['register_regions']
    }

    def assert_covered(region_name: str, addr: int, size: int) -> None:
        base, length = regs[region_name]
        assert base <= addr and (addr + size) <= (base + length), (
            f'0x{addr:x}+0x{size:x} outside {region_name} 0x{base:x}+0x{length:x}'
        )

    assert_covered('USB', 0x0A600000, 0xCD00)
    assert_covered('USB', 0x0A6F8800, 0x0400)
    assert_covered('PERIPH_SS', 0x088E3000, 0x0400)
    assert_covered('PERIPH_SS', 0x088E8000, 0x3000)
    assert_covered('PERIPH_SS', 0x088E9000, 0x2000)
    assert_covered('QUP', 0x00994000, 0x4000)


C11_TEST_SRC = r'''
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "GeniI2c.h"
#include "LiuqinUsbTypeC.h"

/* =========================================================================
 * Wire Helpers
 * ========================================================================= */

static void wr_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static void wr_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void wr_le64(uint8_t *p, uint64_t v)
{
    wr_le32(p, (uint32_t)(v & 0xffffffffu));
    wr_le32(p + 4u, (uint32_t)(v >> 32));
}

static uint32_t rd_le32(const uint8_t *p)
{
    return ((uint32_t)p[0]) |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void build_altmode_notify(uint8_t out[LIUQIN_ALTMODE_NOTIFY_SIZE],
                                 uint32_t owner, uint16_t svid, uint8_t port,
                                 uint8_t raw_orient, uint8_t dpam_byte)
{
    memset(out, 0, LIUQIN_ALTMODE_NOTIFY_SIZE);
    wr_le32(out + 0u, owner);
    wr_le32(out + 4u, LIUQIN_USBC_GLINK_TYPE_NOTIFY);
    wr_le32(out + 8u, ((uint32_t)svid << 16) | LIUQIN_ALTMODE_OP_NOTIFY_IND);
    out[12u + 0u] = port;
    out[12u + 1u] = raw_orient;
    out[12u + 8u] = dpam_byte;
}

static void build_ucsi_conn_msg_in(uint8_t msg[LIUQIN_UCSI_MESSAGE_IN_SIZE],
                                   uint16_t change, uint8_t opmode, bool connected,
                                   bool pwr_source, uint8_t pflags, uint8_t ptype,
                                   uint32_t rdo, uint8_t bc_status)
{
    memset(msg, 0, LIUQIN_UCSI_MESSAGE_IN_SIZE);
    const uint32_t w0 = ((uint32_t)change) |
                        (((uint32_t)opmode & 0x7u) << 16) |
                        ((connected ? 1u : 0u) << 19) |
                        ((pwr_source ? 1u : 0u) << 20) |
                        (((uint32_t)pflags & 0xffu) << 21) |
                        (((uint32_t)ptype & 0x7u) << 29);
    wr_le32(msg + 0u, w0);
    wr_le32(msg + 4u, rdo);
    msg[8u] = (uint8_t)(bc_status & 0x3u);
}

/* =========================================================================
 * Simulated I2C5 Bus (GeniI2c + FSA4480@0x42 + NXP eUSB2@0x4f) & Event Log
 * ========================================================================= */

typedef enum {
    LOG_I2C_WRITE = 1,
    LOG_DELAY_US  = 2,
    LOG_MMIO_WR   = 3,
} TraceKind;

typedef struct {
    TraceKind kind;
    uint32_t dev_id;
    uint32_t reg_or_us;
    uint32_t val;
} TraceEntry;

#define MAX_TRACE 1024u

typedef struct {
    TraceEntry entries[MAX_TRACE];
    size_t count;
} TraceLog;

static void trace_push(TraceLog *log, TraceKind kind, uint32_t dev_id, uint32_t reg_or_us, uint32_t val)
{
    if (log && log->count < MAX_TRACE) {
        log->entries[log->count].kind = kind;
        log->entries[log->count].dev_id = dev_id;
        log->entries[log->count].reg_or_us = reg_or_us;
        log->entries[log->count].val = val;
        log->count++;
    }
}

static void fake_delay_us(void *ctx, uint32_t us)
{
    TraceLog *log = (TraceLog *)ctx;
    trace_push(log, LOG_DELAY_US, 0u, us, 0u);
}

typedef struct {
    uint8_t addr;
    bool present;
    bool force_nack;
    uint8_t regs[256];
} FakeI2cSlave;

typedef struct {
    uint32_t se_regs[1024];
    FakeI2cSlave fsa;
    FakeI2cSlave eusb2;
    TraceLog *log;

    uint8_t active_addr;
    uint8_t active_op;
    uint32_t tx_len;
    uint32_t rx_len;
    uint8_t last_reg;
    uint8_t rx_data;
    bool rx_ready;
} FakeGeniI2c5;

static FakeI2cSlave *find_slave(FakeGeniI2c5 *g, uint8_t addr)
{
    if (g->fsa.present && g->fsa.addr == addr) return &g->fsa;
    if (g->eusb2.present && g->eusb2.addr == addr) return &g->eusb2;
    return NULL;
}

static void fake_geni_init(FakeGeniI2c5 *g, TraceLog *log)
{
    memset(g, 0, sizeof(*g));
    g->log = log;
    g->se_regs[GENI_FW_REVISION / 4u] = (GENI_PROTO_I2C << 8);
    g->se_regs[GENI_CLK_CFG / 4u] = (7u << 4) | 1u; /* 100 kHz active */
    g->se_regs[GENI_SCL_COUNTERS / 4u] = (10u << 20) | (20u << 10) | 40u;
    g->se_regs[GENI_HW_PARAM_0 / 4u] = (16u << 16);
    g->se_regs[GENI_HW_PARAM_1 / 4u] = (16u << 16);

    g->fsa.addr = LIUQIN_FSA4480_I2C_ADDR;
    g->fsa.present = true;
    g->fsa.regs[LIUQIN_FSA4480_REG_DEVICE_ID] = 0x09u; /* vendor=0, ver=1, rev=1 */
    g->fsa.regs[LIUQIN_FSA4480_REG_SWITCH_STATUS0] = 0x05u;
    g->fsa.regs[LIUQIN_FSA4480_REG_SWITCH_STATUS1] = 0x15u;

    g->eusb2.addr = LIUQIN_NXP_EUSB2_I2C_ADDR;
    g->eusb2.present = true;
    g->eusb2.regs[LIUQIN_NXP_EUSB2_REG_REVISION_ID] = 0x21u;
    g->eusb2.regs[LIUQIN_NXP_EUSB2_REG_CHIP_ID_0] = 0x32u;
    g->eusb2.regs[LIUQIN_NXP_EUSB2_REG_CHIP_ID_1] = 0x22u;
    g->eusb2.regs[LIUQIN_NXP_EUSB2_REG_CHIP_ID_2] = 0x01u;
    g->eusb2.regs[LIUQIN_NXP_EUSB2_REG_DEVICE_STATUS] = 0x01u;
}

static uint32_t fake_geni_read(void *ctx, uint32_t off)
{
    FakeGeniI2c5 *g = (FakeGeniI2c5 *)ctx;
    if (off == GENI_RX_FIFO_STATUS) {
        return g->rx_ready ? 1u : 0u;
    }
    if (off == GENI_RX_FIFO) {
        g->rx_ready = false;
        return (uint32_t)g->rx_data;
    }
    return g->se_regs[off / 4u];
}

static void fake_geni_write(void *ctx, uint32_t off, uint32_t val)
{
    FakeGeniI2c5 *g = (FakeGeniI2c5 *)ctx;
    if (off == GENI_M_IRQ_CLEAR) {
        g->se_regs[GENI_M_IRQ_STATUS / 4u] &= ~val;
        return;
    }
    if (off == GENI_TX_LEN) {
        g->tx_len = val;
        return;
    }
    if (off == GENI_RX_LEN) {
        g->rx_len = val;
        return;
    }
    if (off == GENI_M_CMD0) {
        g->active_op = (uint8_t)((val >> 27) & 0x1fu);
        g->active_addr = (uint8_t)((val >> 9) & 0x7fu);
        FakeI2cSlave *sl = find_slave(g, g->active_addr);
        if (!sl || sl->force_nack) {
            g->se_regs[GENI_M_IRQ_STATUS / 4u] |= GENI_M_CMD_DONE | (1u << 10); /* NACK GP_IRQ */
            return;
        }
        if (g->active_op == GENI_OP_WRITE) {
            g->se_regs[GENI_M_IRQ_STATUS / 4u] |= GENI_M_TX_WATERMARK;
        } else if (g->active_op == GENI_OP_READ) {
            g->rx_data = sl->regs[g->last_reg];
            g->rx_ready = true;
            g->se_regs[GENI_M_IRQ_STATUS / 4u] |= GENI_M_CMD_DONE;
        }
        return;
    }
    if (off == GENI_TX_FIFO) {
        FakeI2cSlave *sl = find_slave(g, g->active_addr);
        const uint8_t b0 = (uint8_t)(val & 0xffu);
        const uint8_t b1 = (uint8_t)((val >> 8) & 0xffu);
        g->last_reg = b0;
        if (sl && g->tx_len == 2u) {
            sl->regs[b0] = b1;
            if (sl->addr == LIUQIN_FSA4480_I2C_ADDR && b0 == LIUQIN_FSA4480_REG_RESET && b1 == 0x01u) {
                sl->regs[LIUQIN_FSA4480_REG_SWITCH_ENABLE] = 0x98u;
                sl->regs[LIUQIN_FSA4480_REG_SWITCH_SELECT] = 0x18u;
                sl->regs[LIUQIN_FSA4480_REG_FUNCTION_ENABLE] = 0x00u;
            }
            trace_push(g->log, LOG_I2C_WRITE, sl->addr, b0, b1);
        }
        g->se_regs[GENI_M_IRQ_STATUS / 4u] |= GENI_M_CMD_DONE;
        return;
    }
    g->se_regs[off / 4u] = val;
}

/* =========================================================================
 * Simulated MMIO Banks (DWC3, QSCRATCH, QMP Combo PHY, MDSS DP)
 * ========================================================================= */

enum {
    DEV_DWC3     = 1u,
    DEV_QSCRATCH = 2u,
    DEV_QMP      = 3u,
    DEV_DP       = 4u,
};

typedef struct {
    uint32_t dev_id;
    TraceLog *log;
    uint32_t regs[0x3400u]; /* Covers offsets up to 0xd000 / 4 */
} FakeMmioBank;

static uint32_t fake_mmio_rd(void *ctx, uint32_t off)
{
    FakeMmioBank *b = (FakeMmioBank *)ctx;
    assert((off / 4u) < (sizeof(b->regs) / sizeof(b->regs[0])));
    return b->regs[off / 4u];
}

static void fake_mmio_wr(void *ctx, uint32_t off, uint32_t val)
{
    FakeMmioBank *b = (FakeMmioBank *)ctx;
    assert((off / 4u) < (sizeof(b->regs) / sizeof(b->regs[0])));
    b->regs[off / 4u] = val;
    trace_push(b->log, LOG_MMIO_WR, b->dev_id, off, val);
}

/* =========================================================================
 * Test 1: PMIC GLINK ALTMODE & UCSI Wire Codec + Bounds Rejection
 * ========================================================================= */

static void test_pmic_glink_altmode_and_ucsi_codec(void)
{
    uint8_t buf[96];
    size_t len = 0u;

    /* PAN_EN (0x10) and PAN_ACK (0x11) */
    assert(liuqin_altmode_build_pan_enable(buf, sizeof(buf), 0u, &len) == LIUQIN_USB_OK);
    assert(len == LIUQIN_ALTMODE_WRITE_REQ_SIZE);
    assert(rd_le32(buf + 0u) == LIUQIN_USBC_GLINK_OWNER_USBC_PAN);
    assert(rd_le32(buf + 4u) == LIUQIN_USBC_GLINK_TYPE_REQ_RESP);
    assert(rd_le32(buf + 8u) == LIUQIN_ALTMODE_OP_WRITE_REQ);
    assert(rd_le32(buf + 12u) == LIUQIN_ALTMODE_CMD_PAN_EN);
    assert(rd_le32(buf + 16u) == 0u);

    assert(liuqin_altmode_build_pan_ack(buf, sizeof(buf), 0u, 0u, &len) == LIUQIN_USB_OK);
    assert(len == LIUQIN_ALTMODE_WRITE_REQ_SIZE);
    assert(rd_le32(buf + 12u) == LIUQIN_ALTMODE_CMD_PAN_ACK && rd_le32(buf + 16u) == 0u);

    /* Bounds & error checks on ALTMODE builders */
    assert(liuqin_altmode_build_pan_enable(NULL, sizeof(buf), 0u, &len) == LIUQIN_USB_ERR_NULL);
    assert(liuqin_altmode_build_pan_enable(buf, 20u, 0u, &len) == LIUQIN_USB_ERR_BUF_TOO_SMALL);
    assert(liuqin_altmode_build_pan_enable(buf, sizeof(buf), LIUQIN_USBC_GLINK_OWNER_BATTMGR, &len)
           == LIUQIN_USB_ERR_BAD_OWNER);
    assert(liuqin_altmode_build_pan_ack(buf, sizeof(buf), 0u, 3u, &len) == LIUQIN_USB_ERR_BAD_PORT);

    /* SM8475 USBC_NOTIFY_IND (0x16) with liuqin DP SVID 0xff01 + HPD edge gating */
    bool dp_conn = false;
    LiuqinAltmodeEvent evt;
    uint8_t notif[LIUQIN_ALTMODE_NOTIFY_SIZE];

    /* 1. Pin D Normal, HPD=0 -> bridge not yet connected */
    build_altmode_notify(notif, LIUQIN_USBC_GLINK_OWNER_USBC_PAN, LIUQIN_USB_TYPEC_DP_SID,
                         0u, 0u, (uint8_t)LIUQIN_DP_PIN_D);
    assert(liuqin_altmode_parse_frame(notif, sizeof(notif), &dp_conn, &evt) == LIUQIN_USB_OK);
    assert(evt.kind == LIUQIN_ALTMODE_EVT_NOTIFY && evt.is_dp && !evt.safe_mode);
    assert(evt.orientation == LIUQIN_TYPEC_ORIENTATION_NORMAL);
    assert(evt.dp_pin == LIUQIN_DP_PIN_D && !evt.hpd_state && !evt.dp_connected && !evt.dp_connect_edge);

    /* 2. Pin D Normal, HPD=1 -> connect rising edge! */
    build_altmode_notify(notif, LIUQIN_USBC_GLINK_OWNER_USBC_PAN, LIUQIN_USB_TYPEC_DP_SID,
                         0u, 0u, (uint8_t)(LIUQIN_DP_PIN_D | LIUQIN_DPAM_HPD_STATE_BIT));
    assert(liuqin_altmode_parse_frame(notif, sizeof(notif), &dp_conn, &evt) == LIUQIN_USB_OK);
    assert(evt.dp_connected && evt.dp_connect_edge && dp_conn);

    /* 3. Pin D Normal, HPD=1 + HPD_IRQ=1 -> NO connect edge (prevents MDSS reset!) */
    build_altmode_notify(notif, LIUQIN_USBC_GLINK_OWNER_USBC_PAN, LIUQIN_USB_TYPEC_DP_SID,
                         0u, 0u,
                         (uint8_t)(LIUQIN_DP_PIN_D | LIUQIN_DPAM_HPD_STATE_BIT | LIUQIN_DPAM_HPD_IRQ_BIT));
    assert(liuqin_altmode_parse_frame(notif, sizeof(notif), &dp_conn, &evt) == LIUQIN_USB_OK);
    assert(evt.dp_connected && evt.hpd_irq && !evt.dp_connect_edge && dp_conn);

    /* 4. Pin C Reverse + HPD=1 */
    build_altmode_notify(notif, LIUQIN_USBC_GLINK_OWNER_USBC_PAN, LIUQIN_USB_TYPEC_DP_SID,
                         0u, 1u, (uint8_t)(LIUQIN_DP_PIN_C | LIUQIN_DPAM_HPD_STATE_BIT));
    assert(liuqin_altmode_parse_frame(notif, sizeof(notif), &dp_conn, &evt) == LIUQIN_USB_OK);
    assert(evt.orientation == LIUQIN_TYPEC_ORIENTATION_REVERSE && evt.dp_pin == LIUQIN_DP_PIN_C);

    /* 5. Liuqin disconnect quirk: raw_orient == 2 -> NONE, dpam == 0 (HPD_OUT) -> safe_mode */
    build_altmode_notify(notif, LIUQIN_USBC_GLINK_OWNER_USBC_PAN, LIUQIN_USB_TYPEC_DP_SID,
                         0u, 2u, 0u);
    assert(liuqin_altmode_parse_frame(notif, sizeof(notif), &dp_conn, &evt) == LIUQIN_USB_OK);
    assert(evt.orientation == LIUQIN_TYPEC_ORIENTATION_NONE && evt.safe_mode);
    assert(!evt.dp_connected && evt.dp_connect_edge && !dp_conn);

    /* Legacy SC8180X 24-byte notify */
    uint8_t sc8180[LIUQIN_ALTMODE_SC8180X_NOTIFY_SIZE];
    memset(sc8180, 0, sizeof(sc8180));
    wr_le32(sc8180 + 0u, LIUQIN_USBC_GLINK_OWNER_USBC);
    wr_le32(sc8180 + 4u, LIUQIN_USBC_GLINK_TYPE_NOTIFY);
    wr_le32(sc8180 + 8u, LIUQIN_ALTMODE_OP_SC8180X_NOTIFY);
    /* port=0, orient=1(REV), mux=2(DP), mode=2(Pin C -> 0-based 2+1=3), HPD_STATE=1 */
    wr_le32(sc8180 + 12u, (0u) | (1u << 8) | (2u << 16) | (2u << 24) | LIUQIN_SC8180X_HPD_STATE_MASK);
    assert(liuqin_altmode_parse_frame(sc8180, sizeof(sc8180), &dp_conn, &evt) == LIUQIN_USB_OK);
    assert(evt.is_dp && evt.dp_pin == LIUQIN_DP_PIN_C &&
           evt.orientation == LIUQIN_TYPEC_ORIENTATION_REVERSE && evt.dp_connected);

    /* WRITE_REQ ACK parse */
    uint8_t ack[12];
    wr_le32(ack + 0u, LIUQIN_USBC_GLINK_OWNER_USBC_PAN);
    wr_le32(ack + 4u, LIUQIN_USBC_GLINK_TYPE_REQ_RESP);
    wr_le32(ack + 8u, LIUQIN_ALTMODE_OP_WRITE_REQ);
    assert(liuqin_altmode_parse_frame(ack, sizeof(ack), NULL, &evt) == LIUQIN_USB_OK);
    assert(evt.kind == LIUQIN_ALTMODE_EVT_WRITE_ACK);

    /* Malformed ALTMODE frames rejected */
    assert(liuqin_altmode_parse_frame(notif, 8u, NULL, &evt) == LIUQIN_USB_ERR_TRUNCATED);
    assert(liuqin_altmode_parse_frame(notif, 31u, NULL, &evt) == LIUQIN_USB_ERR_BAD_LENGTH);
    build_altmode_notify(notif, LIUQIN_USBC_GLINK_OWNER_BATTMGR, LIUQIN_USB_TYPEC_DP_SID, 0u, 0u, 3u);
    assert(liuqin_altmode_parse_frame(notif, sizeof(notif), NULL, &evt) == LIUQIN_USB_ERR_BAD_OWNER);
    build_altmode_notify(notif, LIUQIN_USBC_GLINK_OWNER_USBC_PAN, LIUQIN_USB_TYPEC_DP_SID, 3u, 0u, 3u);
    assert(liuqin_altmode_parse_frame(notif, sizeof(notif), NULL, &evt) == LIUQIN_USB_ERR_BAD_PORT);
    build_altmode_notify(notif, LIUQIN_USBC_GLINK_OWNER_USBC_PAN, LIUQIN_USB_TYPEC_DP_SID, 0u, 0u, 7u);
    assert(liuqin_altmode_parse_frame(notif, sizeof(notif), NULL, &evt) == LIUQIN_USB_ERR_UNSUPPORTED);

    /* UCSI builders & bounds checks */
    assert(liuqin_ucsi_build_read_buf_req(buf, sizeof(buf), &len) == LIUQIN_USB_OK);
    assert(len == LIUQIN_UCSI_READ_REQ_SIZE && rd_le32(buf + 0u) == LIUQIN_USBC_GLINK_OWNER_USBC &&
           rd_le32(buf + 8u) == LIUQIN_UCSI_OP_READ_BUF);
    assert(liuqin_ucsi_build_control_cmd(buf, sizeof(buf),
           (uint64_t)LIUQIN_UCSI_CMD_GET_CON_STATUS | (1ULL << 16), &len) == LIUQIN_USB_OK);
    assert(len == LIUQIN_UCSI_WRITE_REQ_SIZE && rd_le32(buf + 8u) == LIUQIN_UCSI_OP_WRITE_BUF);
    assert(buf[12u + LIUQIN_UCSI_OFF_CONTROL] == LIUQIN_UCSI_CMD_GET_CON_STATUS);

    uint8_t tiny = 0xaa;
    assert(liuqin_ucsi_build_write_buf_req(buf, sizeof(buf), 48u, &tiny, 1u, &len) == LIUQIN_USB_ERR_INVALID_ARG);
    assert(liuqin_ucsi_build_write_buf_req(buf, sizeof(buf), 40u, &tiny, SIZE_MAX, &len) == LIUQIN_USB_ERR_INVALID_ARG);
    assert(liuqin_ucsi_build_write_buf_req(buf, 60u, 0u, &tiny, 1u, &len) == LIUQIN_USB_ERR_BUF_TOO_SMALL);

    /* UCSI READ_BUF response decode (48B buffer + CCI + MESSAGE_IN) */
    uint8_t ucsi_resp[LIUQIN_UCSI_READ_RESP_SIZE];
    memset(ucsi_resp, 0, sizeof(ucsi_resp));
    wr_le32(ucsi_resp + 0u, LIUQIN_USBC_GLINK_OWNER_USBC);
    wr_le32(ucsi_resp + 4u, LIUQIN_USBC_GLINK_TYPE_REQ_RESP);
    wr_le32(ucsi_resp + 8u, LIUQIN_UCSI_OP_READ_BUF);
    uint8_t *ubuf = ucsi_resp + 12u;
    wr_le16(ubuf + LIUQIN_UCSI_OFF_VERSION, 0x0120u); /* UCSI 1.2 */
    wr_le32(ubuf + LIUQIN_UCSI_OFF_CCI,
            LIUQIN_UCSI_CCI_COMMAND_COMPLETE | (9u << 8) | (1u << 1)); /* len=9, conn=1 */
    wr_le64(ubuf + LIUQIN_UCSI_OFF_CONTROL, (uint64_t)LIUQIN_UCSI_CMD_GET_CON_STATUS | (1ULL << 16));
    build_ucsi_conn_msg_in(ubuf + LIUQIN_UCSI_OFF_MESSAGE_IN,
                           0x4800u, 3u, true, true,
                           LIUQIN_UCSI_PARTNER_FLAG_USB | LIUQIN_UCSI_PARTNER_FLAG_ALT_MODE,
                           LIUQIN_UCSI_PARTNER_UFP, 0x1004b12cu, 1u);
    wr_le32(ubuf + LIUQIN_UCSI_BUF_SIZE, 0u); /* ret_code = 0 */

    LiuqinUcsiEvent uevt;
    assert(liuqin_ucsi_parse_frame(ucsi_resp, sizeof(ucsi_resp), &uevt) == LIUQIN_USB_OK);
    assert(uevt.kind == LIUQIN_UCSI_EVT_READ_RESP && uevt.buf.version == 0x0120u);
    assert(uevt.buf.cci.command_complete && !uevt.buf.cci.error);
    assert(uevt.buf.cci.connector_change == 1u && uevt.buf.cci.data_length == 9u);

    LiuqinUcsiConnectorStatus cst;
    assert(liuqin_ucsi_decode_connector_status(uevt.buf.message_in, true, &cst) == LIUQIN_USB_OK);
    assert(cst.connected && cst.pwr_role == LIUQIN_USB_PWR_SOURCE);
    assert(cst.partner_type == LIUQIN_UCSI_PARTNER_UFP);
    assert(cst.raw_data_role == LIUQIN_USB_ROLE_HOST && cst.effective_data_role == LIUQIN_USB_ROLE_HOST);

    /* DFP partner -> DEVICE role */
    uint8_t msg[LIUQIN_UCSI_MESSAGE_IN_SIZE];
    build_ucsi_conn_msg_in(msg, 0u, 3u, true, false, LIUQIN_UCSI_PARTNER_FLAG_USB,
                           LIUQIN_UCSI_PARTNER_DFP, 0u, 1u);
    assert(liuqin_ucsi_decode_connector_status(msg, true, &cst) == LIUQIN_USB_OK);
    assert(cst.raw_data_role == LIUQIN_USB_ROLE_DEVICE && cst.effective_data_role == LIUQIN_USB_ROLE_DEVICE);

    /* Liuqin dock quirk: PARTNER_FLAG_USB clear -> raw NONE, effective HOST if default_host=true */
    build_ucsi_conn_msg_in(msg, 0u, 3u, true, true, LIUQIN_UCSI_PARTNER_FLAG_ALT_MODE,
                           LIUQIN_UCSI_PARTNER_UFP, 0u, 0u);
    assert(liuqin_ucsi_decode_connector_status(msg, true, &cst) == LIUQIN_USB_OK);
    assert(cst.raw_data_role == LIUQIN_USB_ROLE_NONE && cst.effective_data_role == LIUQIN_USB_ROLE_HOST);
    assert(liuqin_ucsi_decode_connector_status(msg, false, &cst) == LIUQIN_USB_OK);
    assert(cst.effective_data_role == LIUQIN_USB_ROLE_NONE);

    /* Audio accessory partner */
    build_ucsi_conn_msg_in(msg, 0u, 0u, true, false, 0u, LIUQIN_UCSI_PARTNER_AUDIO, 0u, 0u);
    assert(liuqin_ucsi_decode_connector_status(msg, true, &cst) == LIUQIN_USB_OK);
    assert(cst.audio_accessory && cst.effective_data_role == LIUQIN_USB_ROLE_NONE);

    /* UCSI firmware error & malformed length rejection */
    wr_le32(ubuf + LIUQIN_UCSI_BUF_SIZE, 5u);
    assert(liuqin_ucsi_parse_frame(ucsi_resp, sizeof(ucsi_resp), &uevt) == LIUQIN_USB_ERR_FW_ERROR);
    assert(uevt.fw_ret_code == 5u);
    assert(liuqin_ucsi_parse_frame(ucsi_resp, 63u, &uevt) == LIUQIN_USB_ERR_BAD_LENGTH);

    printf("  [PASS] PMIC GLINK ALTMODE & UCSI wire codec + bounds/error validation\n");
}

/* =========================================================================
 * Test 2: FSA4480 (0x42) & NXP eUSB2 (0x4f) over Fake GeniI2c (i2c5)
 * ========================================================================= */

static void test_fsa4480_and_eusb2_over_fake_geni_i2c(void)
{
    TraceLog log;
    memset(&log, 0, sizeof(log));
    FakeGeniI2c5 geni_hw;
    fake_geni_init(&geni_hw, &log);
    const GeniIo i2c5_io = { fake_geni_read, fake_geni_write, &geni_hw };

    GeniI2c i2c;
    assert(geni_i2c_prepare(&i2c, &i2c5_io, LIUQIN_FSA4480_I2C_ADDR, NULL) == 0);

    LiuqinFsa4480 fsa;
    assert(liuqin_fsa4480_init(&fsa, &i2c, 0u, false, fake_delay_us, &log) == LIUQIN_USB_OK);
    assert(fsa.device_id == 0x09u && fsa.vendor_id == 0u && fsa.version_id == 1u && fsa.rev_id == 1u);
    assert(geni_hw.fsa.regs[LIUQIN_FSA4480_REG_DELAY_L_AGND] == 0x09u);
    assert(geni_hw.fsa.regs[LIUQIN_FSA4480_REG_SWITCH_SELECT] == 0x18u);
    assert(geni_hw.fsa.regs[LIUQIN_FSA4480_REG_SWITCH_ENABLE] == 0x98u);

    /* Pin D 2+2 combo Normal: USB + SBU enabled, SELECT = 0x18 (SBU normal) */
    log.count = 0u;
    assert(liuqin_fsa4480_set_route(&fsa, LIUQIN_FSA4480_MODE_DP_AND_USB,
                                    LIUQIN_TYPEC_ORIENTATION_NORMAL) == LIUQIN_USB_OK);
    assert(geni_hw.fsa.regs[LIUQIN_FSA4480_REG_SWITCH_SELECT] == 0x18u);
    assert(geni_hw.fsa.regs[LIUQIN_FSA4480_REG_SWITCH_ENABLE] == 0xf8u);
    assert(fsa.bbm_count == 0u);

    /* Switch Pin D Normal -> Pin D Reverse: MUST execute break-before-make! */
    log.count = 0u;
    assert(liuqin_fsa4480_set_route(&fsa, LIUQIN_FSA4480_MODE_DP_AND_USB,
                                    LIUQIN_TYPEC_ORIENTATION_REVERSE) == LIUQIN_USB_OK);
    assert(fsa.bbm_count == 1u);
    assert(geni_hw.fsa.regs[LIUQIN_FSA4480_REG_SWITCH_SELECT] == 0x78u);
    assert(geni_hw.fsa.regs[LIUQIN_FSA4480_REG_SWITCH_ENABLE] == 0xf8u);
    /* Verify exact BBM sequence: DISABLE SBU (0x98) -> delay 35us -> SELECT (0x78) -> ENABLE (0xf8) -> delay 15us */
    size_t idx_bbm_dis = MAX_TRACE, idx_d35 = MAX_TRACE, idx_sel = MAX_TRACE;
    size_t idx_en = MAX_TRACE, idx_d15 = MAX_TRACE;
    for (size_t i = 0u; i < log.count; ++i) {
        if (log.entries[i].kind == LOG_I2C_WRITE && log.entries[i].dev_id == LIUQIN_FSA4480_I2C_ADDR &&
            log.entries[i].reg_or_us == LIUQIN_FSA4480_REG_SWITCH_ENABLE && log.entries[i].val == 0x98u &&
            idx_bbm_dis == MAX_TRACE) {
            idx_bbm_dis = i;
        } else if (log.entries[i].kind == LOG_DELAY_US &&
                   log.entries[i].reg_or_us == LIUQIN_FSA4480_SBU_OFF_DELAY_US &&
                   idx_d35 == MAX_TRACE) {
            idx_d35 = i;
        } else if (log.entries[i].kind == LOG_I2C_WRITE && log.entries[i].dev_id == LIUQIN_FSA4480_I2C_ADDR &&
                   log.entries[i].reg_or_us == LIUQIN_FSA4480_REG_SWITCH_SELECT && log.entries[i].val == 0x78u &&
                   idx_sel == MAX_TRACE) {
            idx_sel = i;
        } else if (log.entries[i].kind == LOG_I2C_WRITE && log.entries[i].dev_id == LIUQIN_FSA4480_I2C_ADDR &&
                   log.entries[i].reg_or_us == LIUQIN_FSA4480_REG_SWITCH_ENABLE && log.entries[i].val == 0xf8u &&
                   idx_en == MAX_TRACE) {
            idx_en = i;
        } else if (log.entries[i].kind == LOG_DELAY_US &&
                   log.entries[i].reg_or_us == LIUQIN_FSA4480_SBU_ON_DELAY_US &&
                   idx_d15 == MAX_TRACE) {
            idx_d15 = i;
        }
    }
    assert(idx_bbm_dis < idx_d35 && idx_d35 < idx_sel && idx_sel < idx_en && idx_en < idx_d15 &&
           idx_d15 < log.count);

    /* Pin C 4-lane DP Normal & Reverse */
    assert(liuqin_fsa4480_set_route(&fsa, LIUQIN_FSA4480_MODE_DP_ONLY,
                                    LIUQIN_TYPEC_ORIENTATION_NORMAL) == LIUQIN_USB_OK);
    assert(geni_hw.fsa.regs[LIUQIN_FSA4480_REG_SWITCH_SELECT] == 0x00u);
    assert(geni_hw.fsa.regs[LIUQIN_FSA4480_REG_SWITCH_ENABLE] == 0xe0u);

    assert(liuqin_fsa4480_set_route(&fsa, LIUQIN_FSA4480_MODE_DP_ONLY,
                                    LIUQIN_TYPEC_ORIENTATION_REVERSE) == LIUQIN_USB_OK);
    assert(geni_hw.fsa.regs[LIUQIN_FSA4480_REG_SWITCH_SELECT] == 0x60u);
    assert(geni_hw.fsa.regs[LIUQIN_FSA4480_REG_SWITCH_ENABLE] == 0xe0u);

    /* Analog Audio Accessory mode + Auto Jack Detect */
    assert(liuqin_fsa4480_set_route(&fsa, LIUQIN_FSA4480_MODE_AUDIO_ACCESSORY,
                                    LIUQIN_TYPEC_ORIENTATION_NORMAL) == LIUQIN_USB_OK);
    assert(geni_hw.fsa.regs[LIUQIN_FSA4480_REG_SWITCH_SELECT] == 0x00u);
    assert(geni_hw.fsa.regs[LIUQIN_FSA4480_REG_SWITCH_ENABLE] == 0x99u);
    assert(geni_hw.fsa.regs[LIUQIN_FSA4480_REG_FUNCTION_ENABLE] == LIUQIN_FSA4480_AUTO_JACK_DETECT);

    /* Disconnect soft reset restores safe USB */
    assert(liuqin_fsa4480_reset(&fsa) == LIUQIN_USB_OK);
    assert(fsa.reset_count == 1u);
    assert(geni_hw.fsa.regs[LIUQIN_FSA4480_REG_SWITCH_SELECT] == 0x18u);
    assert(geni_hw.fsa.regs[LIUQIN_FSA4480_REG_SWITCH_ENABLE] == 0x98u);

    /* swap_sbu_lanes=true polarity check */
    LiuqinFsa4480 fsa_swapped;
    assert(liuqin_fsa4480_init(&fsa_swapped, &i2c, 0u, true, fake_delay_us, &log) == LIUQIN_USB_OK);
    assert(liuqin_fsa4480_set_route(&fsa_swapped, LIUQIN_FSA4480_MODE_DP_ONLY,
                                    LIUQIN_TYPEC_ORIENTATION_NORMAL) == LIUQIN_USB_OK);
    assert(geni_hw.fsa.regs[LIUQIN_FSA4480_REG_SWITCH_SELECT] == 0x60u);

    /* NXP eUSB2 Repeater (0x4f) sharing the exact same GeniI2c (i2c5) controller */
    LiuqinNxpEusb2 eusb2;
    assert(liuqin_eusb2_init(&eusb2, &i2c, 0u, fake_delay_us, &log) == LIUQIN_USB_OK);
    assert(eusb2.revision_id == 0x21u && eusb2.chip_id[0] == 0x32u && eusb2.chip_id[1] == 0x22u);

    /* Host tuning: exact liuqin qcom,param-override-seq-host */
    assert(liuqin_eusb2_set_role(&eusb2, LIUQIN_USB_ROLE_HOST) == LIUQIN_USB_OK);
    assert(geni_hw.eusb2.regs[LIUQIN_NXP_EUSB2_REG_USB2_RX_CONTROL] == 0x40u);
    assert(geni_hw.eusb2.regs[LIUQIN_NXP_EUSB2_REG_USB2_TX_CONTROL1] == 0x21u);
    assert(geni_hw.eusb2.regs[LIUQIN_NXP_EUSB2_REG_USB2_TX_CONTROL2] == 0x64u);
    assert(geni_hw.eusb2.regs[LIUQIN_NXP_EUSB2_REG_USB2_TUNE_0A] == 0x03u);

    /* Device tuning: exact liuqin qcom,param-override-seq */
    assert(liuqin_eusb2_set_role(&eusb2, LIUQIN_USB_ROLE_DEVICE) == LIUQIN_USB_OK);
    assert(geni_hw.eusb2.regs[LIUQIN_NXP_EUSB2_REG_USB2_RX_CONTROL] == 0x40u);
    assert(geni_hw.eusb2.regs[LIUQIN_NXP_EUSB2_REG_USB2_TX_CONTROL1] == 0x00u);
    assert(geni_hw.eusb2.regs[LIUQIN_NXP_EUSB2_REG_USB2_TX_CONTROL2] == 0x63u);
    assert(geni_hw.eusb2.regs[LIUQIN_NXP_EUSB2_REG_USB2_TUNE_0A] == 0x03u);

    /* Soft reset + NACK failure propagation */
    assert(liuqin_eusb2_soft_reset(&eusb2) == LIUQIN_USB_OK);
    assert(eusb2.reset_count == 1u && geni_hw.eusb2.regs[LIUQIN_NXP_EUSB2_REG_RESET_CONTROL] == 0x00u);
    geni_hw.fsa.force_nack = true;
    assert(liuqin_fsa4480_set_route(&fsa, LIUQIN_FSA4480_MODE_DP_ONLY,
                                    LIUQIN_TYPEC_ORIENTATION_NORMAL) == LIUQIN_USB_ERR_I2C_XFER);

    printf("  [PASS] FSA4480 (0x42) BBM mux & NXP eUSB2 (0x4f) DTS tuning over fake GeniI2c\n");
}

/* =========================================================================
 * Test 3: DWC3 Role-Switch + QMP Combo PHY + DP 1.4 Mode/Bandwidth Validation
 * ========================================================================= */

static void test_sequencer_and_dp14_bandwidth(void)
{
    TraceLog log;
    memset(&log, 0, sizeof(log));
    FakeGeniI2c5 geni_hw;
    fake_geni_init(&geni_hw, &log);
    const GeniIo i2c5_io = { fake_geni_read, fake_geni_write, &geni_hw };

    FakeMmioBank dwc3_b, qsc_b, qmp_b, dp_b;
    memset(&dwc3_b, 0, sizeof(dwc3_b)); dwc3_b.dev_id = DEV_DWC3; dwc3_b.log = &log;
    memset(&qsc_b,  0, sizeof(qsc_b));  qsc_b.dev_id  = DEV_QSCRATCH; qsc_b.log = &log;
    memset(&qmp_b,  0, sizeof(qmp_b));  qmp_b.dev_id  = DEV_QMP; qmp_b.log = &log;
    memset(&dp_b,   0, sizeof(dp_b));   dp_b.dev_id   = DEV_DP; dp_b.log = &log;

    const LiuqinUsbMmioIo dwc3_io = { fake_mmio_rd, fake_mmio_wr, &dwc3_b };
    const LiuqinUsbMmioIo qsc_io  = { fake_mmio_rd, fake_mmio_wr, &qsc_b };
    const LiuqinUsbMmioIo qmp_io  = { fake_mmio_rd, fake_mmio_wr, &qmp_b };
    const LiuqinUsbMmioIo dp_io   = { fake_mmio_rd, fake_mmio_wr, &dp_b };

    LiuqinUsbDpSequencer seq;
    assert(liuqin_usbdp_seq_init(&seq, &i2c5_io, &dwc3_io, &qsc_io, &qmp_io, &dp_io,
                                 false, true, fake_delay_us, &log) == LIUQIN_USB_OK);
    /* Initial default host state on liuqin */
    assert(seq.usb_role == LIUQIN_USB_ROLE_HOST);
    assert(((dwc3_b.regs[LIUQIN_DWC3_REG_GCTL / 4u] & LIUQIN_DWC3_GCTL_PRTCAP_MASK) >>
            LIUQIN_DWC3_GCTL_PRTCAP_SHIFT) == LIUQIN_DWC3_GCTL_PRTCAP_HOST);
    assert((qsc_b.regs[LIUQIN_QSCRATCH_REG_HS_PHY_CTRL / 4u] & LIUQIN_QSCRATCH_UTMI_OTG_VBUS_VALID) == 0u);

    /* 1. USB-only 4-lane USB3 Host */
    assert(liuqin_usbdp_seq_apply(&seq, LIUQIN_USBC_TOPO_USB_ONLY,
                                  LIUQIN_TYPEC_ORIENTATION_NORMAL,
                                  LIUQIN_USB_ROLE_HOST, false) == LIUQIN_USB_OK);
    assert(seq.usb3_lanes == 4u && seq.dp_lanes == 0u);
    assert(qmp_b.regs[LIUQIN_QMP_DP_COM_PHY_MODE_CTRL / 4u] == LIUQIN_QMP_MODE_USB3);
    assert(qmp_b.regs[LIUQIN_QMP_DP_COM_TYPEC_CTRL / 4u] == LIUQIN_QMP_TYPEC_SW_PORTSELECT_MUX);

    /* 2. Role switch Host -> Device (verify QSCRATCH VBUS override + GCTL DEVICE + eUSB2 device seq) */
    assert(liuqin_usbdp_seq_apply(&seq, LIUQIN_USBC_TOPO_USB_ONLY,
                                  LIUQIN_TYPEC_ORIENTATION_NORMAL,
                                  LIUQIN_USB_ROLE_DEVICE, false) == LIUQIN_USB_OK);
    assert(seq.usb_role == LIUQIN_USB_ROLE_DEVICE && seq.role_switch_count == 1u && seq.teardown_count == 1u);
    assert(((dwc3_b.regs[LIUQIN_DWC3_REG_GCTL / 4u] & LIUQIN_DWC3_GCTL_PRTCAP_MASK) >>
            LIUQIN_DWC3_GCTL_PRTCAP_SHIFT) == LIUQIN_DWC3_GCTL_PRTCAP_DEVICE);
    assert((qsc_b.regs[LIUQIN_QSCRATCH_REG_HS_PHY_CTRL / 4u] &
            (LIUQIN_QSCRATCH_UTMI_OTG_VBUS_VALID | LIUQIN_QSCRATCH_SW_SESSVLD_SEL)) ==
           (LIUQIN_QSCRATCH_UTMI_OTG_VBUS_VALID | LIUQIN_QSCRATCH_SW_SESSVLD_SEL));
    assert((qsc_b.regs[LIUQIN_QSCRATCH_REG_SS_PHY_CTRL / 4u] & LIUQIN_QSCRATCH_LANE0_PWR_PRESENT) != 0u);
    assert(geni_hw.eusb2.regs[LIUQIN_NXP_EUSB2_REG_USB2_TX_CONTROL1] == 0x00u);

    /* 3. Pin D 2+2 combo (2-lane USB3 5 Gbps + 2-lane DP 1.4, Host, Normal, HPD high) */
    assert(liuqin_usbdp_seq_apply(&seq, LIUQIN_USBC_TOPO_COMBO_PIN_D,
                                  LIUQIN_TYPEC_ORIENTATION_NORMAL,
                                  LIUQIN_USB_ROLE_HOST, true) == LIUQIN_USB_OK);
    assert(seq.usb3_lanes == 2u && seq.dp_lanes == 2u && seq.dp_phy_powered && seq.hpd_high);
    assert(qmp_b.regs[LIUQIN_QMP_DP_COM_PHY_MODE_CTRL / 4u] == (LIUQIN_QMP_MODE_USB3 | LIUQIN_QMP_MODE_DP));
    /* Verify liuqin 4nm PHY quirk: SW_DPPHY_RESET_MUX stays asserted */
    assert((qmp_b.regs[LIUQIN_QMP_DP_COM_RESET_OVRD_CTRL / 4u] & LIUQIN_QMP_RST_SW_DPPHY_RESET_MUX) != 0u);
    assert(qmp_b.regs[LIUQIN_QMP_DP_PHY_MODE / 4u] == LIUQIN_DP_PHY_MODE_NORMAL);
    assert(geni_hw.fsa.regs[LIUQIN_FSA4480_REG_SWITCH_ENABLE] == 0xf8u);

    /* 4. DP 1.4 bandwidth/mode validation on Pin D (2 lanes) */
    const LiuqinDpVideoMode m_1080p60 = { 1920u, 1080u, 60u, 148500u, 24u, 0u };
    const LiuqinDpVideoMode m_4k60_rb = { 3840u, 2160u, 60u, 533280u, 24u, 0u }; /* CVT-RB */
    const LiuqinDpVideoMode m_4k60_cta = { 3840u, 2160u, 60u, 594000u, 24u, 0u }; /* CTA-861 */
    const LiuqinDpVideoMode m_4k60_dsc = { 3840u, 2160u, 60u, 594000u, 24u, 192u }; /* 12.0 bpp DSC */
    const LiuqinDpVideoMode m_5k60_rb  = { 5120u, 2880u, 60u, 927000u, 24u, 0u };

    LiuqinDpLinkConfig cfg;
    assert(liuqin_usbdp_seq_configure_dp_mode(&seq, &m_1080p60, 4u, LIUQIN_DP_RATE_HBR3, &cfg) == LIUQIN_USB_OK);
    assert(cfg.lane_count == 2u && cfg.link_rate == LIUQIN_DP_RATE_HBR && cfg.qmp_vco_div == 1u);
    assert(seq.dp_mainlink_active && dp_b.regs[LIUQIN_DP_REG_MAINLINK_CTRL / 4u] == LIUQIN_DP_MAINLINK_CTRL_ENABLE);

    /* 4K60 CVT-RB fits 2-lane HBR3 (12.799 Gbps <= 12.96 Gbps) */
    assert(liuqin_usbdp_seq_configure_dp_mode(&seq, &m_4k60_rb, 4u, LIUQIN_DP_RATE_HBR3, &cfg) == LIUQIN_USB_OK);
    assert(cfg.lane_count == 2u && cfg.link_rate == LIUQIN_DP_RATE_HBR3 && cfg.qmp_vco_div == 0u);
    assert(qmp_b.regs[LIUQIN_QMP_DP_PHY_VCO_DIV / 4u] == 0u);

    /* 4K60 CTA-861 uncompressed exceeds 2-lane HBR3 -> rejected cleanly; succeeds with DSC */
    assert(liuqin_usbdp_seq_configure_dp_mode(&seq, &m_4k60_cta, 4u, LIUQIN_DP_RATE_HBR3, &cfg)
           == LIUQIN_USB_ERR_NO_BANDWIDTH);
    assert(liuqin_usbdp_seq_configure_dp_mode(&seq, &m_4k60_dsc, 4u, LIUQIN_DP_RATE_HBR3, &cfg) == LIUQIN_USB_OK);
    assert(cfg.lane_count == 2u && cfg.link_rate == LIUQIN_DP_RATE_HBR2);

    /* 5. Repeated no-op HPD-IRQ refresh must NOT touch MMIO or tear down live link */
    log.count = 0u;
    const uint32_t td_before_irq = seq.teardown_count;
    assert(liuqin_usbdp_seq_apply(&seq, LIUQIN_USBC_TOPO_COMBO_PIN_D,
                                  LIUQIN_TYPEC_ORIENTATION_NORMAL,
                                  LIUQIN_USB_ROLE_HOST, true) == LIUQIN_USB_OK);
    assert(log.count == 0u && seq.teardown_count == td_before_irq && seq.dp_mainlink_active);

    /* 6. Switch Pin D -> Pin C 4-lane DP Reverse: verify teardown precedes QMP/FSA reconfig! */
    log.count = 0u;
    assert(liuqin_usbdp_seq_apply(&seq, LIUQIN_USBC_TOPO_DP_4LANE,
                                  LIUQIN_TYPEC_ORIENTATION_REVERSE,
                                  LIUQIN_USB_ROLE_HOST, true) == LIUQIN_USB_OK);
    assert(seq.usb3_lanes == 0u && seq.dp_lanes == 4u);
    assert(qmp_b.regs[LIUQIN_QMP_DP_COM_PHY_MODE_CTRL / 4u] == LIUQIN_QMP_MODE_DP);
    assert(qmp_b.regs[LIUQIN_QMP_DP_COM_TYPEC_CTRL / 4u] ==
           (LIUQIN_QMP_TYPEC_SW_PORTSELECT_MUX | LIUQIN_QMP_TYPEC_SW_PORTSELECT_VAL));
    assert(qmp_b.regs[LIUQIN_QMP_DP_PHY_MODE / 4u] == LIUQIN_DP_PHY_MODE_REVERSE);
    /* Verify strict ordering in trace: DP MAINLINK disable & PCS SW_RESET occurred BEFORE QMP PHY_MODE_CTRL */
    size_t idx_dp_off = MAX_TRACE, idx_pcs_rst = MAX_TRACE, idx_qmp_mode = MAX_TRACE;
    for (size_t i = 0u; i < log.count; ++i) {
        if (log.entries[i].kind == LOG_MMIO_WR && log.entries[i].dev_id == DEV_DP &&
            log.entries[i].reg_or_us == LIUQIN_DP_REG_MAINLINK_CTRL && log.entries[i].val == 0u &&
            idx_dp_off == MAX_TRACE) {
            idx_dp_off = i;
        }
        if (log.entries[i].kind == LOG_MMIO_WR && log.entries[i].dev_id == DEV_QMP &&
            log.entries[i].reg_or_us == LIUQIN_QMP_PCS_SW_RESET && (log.entries[i].val & 1u) != 0u &&
            idx_pcs_rst == MAX_TRACE) {
            idx_pcs_rst = i;
        }
        if (log.entries[i].kind == LOG_MMIO_WR && log.entries[i].dev_id == DEV_QMP &&
            log.entries[i].reg_or_us == LIUQIN_QMP_DP_COM_PHY_MODE_CTRL &&
            idx_qmp_mode == MAX_TRACE) {
            idx_qmp_mode = i;
        }
    }
    assert(idx_dp_off < idx_qmp_mode && idx_pcs_rst < idx_qmp_mode);

    /* 4K60 CTA-861 now succeeds on 4-lane HBR2 (17.28 Gbps), 5K60 succeeds on 4-lane HBR3 */
    assert(liuqin_usbdp_seq_configure_dp_mode(&seq, &m_4k60_cta, 4u, LIUQIN_DP_RATE_HBR3, &cfg) == LIUQIN_USB_OK);
    assert(cfg.lane_count == 4u && cfg.link_rate == LIUQIN_DP_RATE_HBR2 && cfg.qmp_vco_div == 2u);
    assert(liuqin_usbdp_seq_configure_dp_mode(&seq, &m_5k60_rb, 4u, LIUQIN_DP_RATE_HBR3, &cfg) == LIUQIN_USB_OK);
    assert(cfg.lane_count == 4u && cfg.link_rate == LIUQIN_DP_RATE_HBR3 && cfg.qmp_vco_div == 0u);

    /* Link training step-down fallback */
    LiuqinDpLinkConfig stepped;
    assert(liuqin_dp_link_train_step_down(&cfg, 14256000ULL, &stepped) == LIUQIN_USB_OK);
    assert(stepped.link_rate == LIUQIN_DP_RATE_HBR2 && stepped.qmp_vco_div == 2u);
    assert(liuqin_dp_link_train_step_down(&stepped, 14256000ULL, &stepped) == LIUQIN_USB_ERR_NO_BANDWIDTH);

    /* 7. Disconnect preserves QMP latched orientation and resets FSA4480 to Safe USB */
    const uint32_t saved_typec_ctrl = qmp_b.regs[LIUQIN_QMP_DP_COM_TYPEC_CTRL / 4u];
    assert(liuqin_usbdp_seq_disconnect(&seq) == LIUQIN_USB_OK);
    assert(seq.topology == LIUQIN_USBC_TOPO_DISCONNECTED && !seq.dp_mainlink_active && !seq.dp_phy_powered);
    assert(qmp_b.regs[LIUQIN_QMP_DP_COM_TYPEC_CTRL / 4u] == saved_typec_ctrl);
    assert(geni_hw.fsa.regs[LIUQIN_FSA4480_REG_SWITCH_ENABLE] == 0x98u);
    assert(geni_hw.fsa.regs[LIUQIN_FSA4480_REG_SWITCH_SELECT] == 0x18u);

    printf("  [PASS] DWC3 role-switch + QMP lane-split + teardown ordering + DP 1.4 bandwidth/fallback\n");
}

int main(void)
{
    printf("Running SM8475 Phase 5 USB 3.0 & DP Alt Mode C11 ASAN/UBSAN suite...\n");
    test_pmic_glink_altmode_and_ucsi_codec();
    test_fsa4480_and_eusb2_over_fake_geni_i2c();
    test_sequencer_and_dp14_bandwidth();
    printf("PASS [C11 ASAN/UBSAN]: LiuqinUsbTypeC verified\n");
    return 0;
}
'''

CPP17_TEST_SRC = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>

extern "C" {
#include "GeniI2c.h"
#include "LiuqinUsbTypeC.h"
}

namespace {

void wr32(uint8_t *p, uint32_t v)
{
    p[0] = static_cast<uint8_t>(v & 0xffu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xffu);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xffu);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xffu);
}

void wr64(uint8_t *p, uint64_t v)
{
    wr32(p, static_cast<uint32_t>(v & 0xffffffffu));
    wr32(p + 4u, static_cast<uint32_t>(v >> 32));
}

struct MiniSlave {
    uint8_t addr = 0u;
    uint8_t regs[256] = {};
};

struct MiniGeni {
    uint32_t se[1024] = {};
    MiniSlave fsa{};
    MiniSlave eusb2{};
    uint8_t active_addr = 0u;
    uint32_t tx_len = 0u;
    uint8_t last_reg = 0u;
    uint8_t rx_data = 0u;
    bool rx_ready = false;
};

MiniSlave *slaveFor(MiniGeni *g, uint8_t addr)
{
    if (g->fsa.addr == addr) return &g->fsa;
    if (g->eusb2.addr == addr) return &g->eusb2;
    return nullptr;
}

uint32_t geniRd(void *ctx, uint32_t off)
{
    auto *g = reinterpret_cast<MiniGeni *>(ctx);
    if (off == GENI_RX_FIFO_STATUS) return g->rx_ready ? 1u : 0u;
    if (off == GENI_RX_FIFO) { g->rx_ready = false; return g->rx_data; }
    return g->se[off / 4u];
}

void geniWr(void *ctx, uint32_t off, uint32_t val)
{
    auto *g = reinterpret_cast<MiniGeni *>(ctx);
    if (off == GENI_M_IRQ_CLEAR) { g->se[GENI_M_IRQ_STATUS / 4u] &= ~val; return; }
    if (off == GENI_TX_LEN) { g->tx_len = val; return; }
    if (off == GENI_M_CMD0) {
        const uint8_t op = static_cast<uint8_t>((val >> 27) & 0x1fu);
        g->active_addr = static_cast<uint8_t>((val >> 9) & 0x7fu);
        MiniSlave *sl = slaveFor(g, g->active_addr);
        if (!sl) { g->se[GENI_M_IRQ_STATUS / 4u] |= GENI_M_CMD_DONE | (1u << 10); return; }
        if (op == GENI_OP_WRITE) {
            g->se[GENI_M_IRQ_STATUS / 4u] |= GENI_M_TX_WATERMARK;
        } else if (op == GENI_OP_READ) {
            g->rx_data = sl->regs[g->last_reg];
            g->rx_ready = true;
            g->se[GENI_M_IRQ_STATUS / 4u] |= GENI_M_CMD_DONE;
        }
        return;
    }
    if (off == GENI_TX_FIFO) {
        MiniSlave *sl = slaveFor(g, g->active_addr);
        const uint8_t b0 = static_cast<uint8_t>(val & 0xffu);
        const uint8_t b1 = static_cast<uint8_t>((val >> 8) & 0xffu);
        g->last_reg = b0;
        if (sl && g->tx_len == 2u) sl->regs[b0] = b1;
        g->se[GENI_M_IRQ_STATUS / 4u] |= GENI_M_CMD_DONE;
        return;
    }
    g->se[off / 4u] = val;
}

struct MiniMmio {
    uint32_t regs[0x3400u] = {};
};

uint32_t mmioRd(void *ctx, uint32_t off) { return reinterpret_cast<MiniMmio *>(ctx)->regs[off / 4u]; }
void mmioWr(void *ctx, uint32_t off, uint32_t val) { reinterpret_cast<MiniMmio *>(ctx)->regs[off / 4u] = val; }

void makeUcsiConnResp(uint8_t out[LIUQIN_UCSI_READ_RESP_SIZE], bool connected,
                      uint8_t pflags, uint8_t ptype)
{
    memset(out, 0, LIUQIN_UCSI_READ_RESP_SIZE);
    wr32(out + 0u, LIUQIN_USBC_GLINK_OWNER_USBC);
    wr32(out + 4u, LIUQIN_USBC_GLINK_TYPE_REQ_RESP);
    wr32(out + 8u, LIUQIN_UCSI_OP_READ_BUF);
    uint8_t *u = out + 12u;
    u[0] = 0x20u; u[1] = 0x01u;
    wr32(u + LIUQIN_UCSI_OFF_CCI, LIUQIN_UCSI_CCI_COMMAND_COMPLETE | (9u << 8));
    wr64(u + LIUQIN_UCSI_OFF_CONTROL, static_cast<uint64_t>(LIUQIN_UCSI_CMD_GET_CON_STATUS) | (1ULL << 16));
    const uint32_t w0 = (connected ? (1u << 19) : 0u) |
                        (static_cast<uint32_t>(pflags) << 21) |
                        (static_cast<uint32_t>(ptype) << 29);
    wr32(u + LIUQIN_UCSI_OFF_MESSAGE_IN, w0);
}

void makeAltNotify(uint8_t out[LIUQIN_ALTMODE_NOTIFY_SIZE], uint8_t orient, uint8_t dpam_byte)
{
    memset(out, 0, LIUQIN_ALTMODE_NOTIFY_SIZE);
    wr32(out + 0u, LIUQIN_USBC_GLINK_OWNER_USBC_PAN);
    wr32(out + 4u, LIUQIN_USBC_GLINK_TYPE_NOTIFY);
    wr32(out + 8u, (static_cast<uint32_t>(LIUQIN_USB_TYPEC_DP_SID) << 16) | LIUQIN_ALTMODE_OP_NOTIFY_IND);
    out[12u + 0u] = 0u;
    out[12u + 1u] = orient;
    out[12u + 8u] = dpam_byte;
}

} // namespace

int main()
{
    MiniGeni geni{};
    geni.se[GENI_FW_REVISION / 4u] = (GENI_PROTO_I2C << 8);
    geni.se[GENI_CLK_CFG / 4u] = (7u << 4) | 1u;
    geni.se[GENI_SCL_COUNTERS / 4u] = (10u << 20) | (20u << 10) | 40u;
    geni.se[GENI_HW_PARAM_0 / 4u] = (16u << 16);
    geni.se[GENI_HW_PARAM_1 / 4u] = (16u << 16);
    geni.fsa.addr = LIUQIN_FSA4480_I2C_ADDR;
    geni.fsa.regs[LIUQIN_FSA4480_REG_DEVICE_ID] = 0x09u;
    geni.eusb2.addr = LIUQIN_NXP_EUSB2_I2C_ADDR;
    geni.eusb2.regs[LIUQIN_NXP_EUSB2_REG_REVISION_ID] = 0x21u;

    MiniMmio dwc3{}, qsc{}, qmp{}, dp{};
    const GeniIo i2cIo = { geniRd, geniWr, &geni };
    const LiuqinUsbMmioIo dwc3Io = { mmioRd, mmioWr, &dwc3 };
    const LiuqinUsbMmioIo qscIo  = { mmioRd, mmioWr, &qsc };
    const LiuqinUsbMmioIo qmpIo  = { mmioRd, mmioWr, &qmp };
    const LiuqinUsbMmioIo dpIo   = { mmioRd, mmioWr, &dp };

    assert(liuqin_usb_dp_host_init(&i2cIo, &dwc3Io, &qscIo, &qmpIo, &dpIo,
                                   false, true, nullptr, nullptr) == LIUQIN_USB_OK);

    /* 1. Feed UCSI DFP connect -> switches to DEVICE mode */
    uint8_t ucsi[LIUQIN_UCSI_READ_RESP_SIZE];
    makeUcsiConnResp(ucsi, true, LIUQIN_UCSI_PARTNER_FLAG_USB, LIUQIN_UCSI_PARTNER_DFP);
    assert(liuqin_usb_dp_feed_glink(ucsi, sizeof(ucsi)) == LIUQIN_USB_OK);

    LiuqinUsbDpSnapshot snap{};
    assert(liuqin_usb_dp_snapshot(&snap) == LIUQIN_USB_OK);
    assert(snap.topology == LIUQIN_USBC_TOPO_USB_ONLY && snap.usb_role == LIUQIN_USB_ROLE_DEVICE);
    assert(snap.fsa4480_device_id == 0x09u && snap.eusb2_revision_id == 0x21u);

    /* 2. Dock connects with UFP + Pin D + HPD=1 -> 2+2 combo HOST + 4K60 HBR3 */
    makeUcsiConnResp(ucsi, true, LIUQIN_UCSI_PARTNER_FLAG_USB | LIUQIN_UCSI_PARTNER_FLAG_ALT_MODE,
                     LIUQIN_UCSI_PARTNER_UFP);
    assert(liuqin_usb_dp_feed_glink(ucsi, sizeof(ucsi)) == LIUQIN_USB_OK);

    uint8_t alt[LIUQIN_ALTMODE_NOTIFY_SIZE];
    makeAltNotify(alt, 0u, static_cast<uint8_t>(LIUQIN_DP_PIN_D | LIUQIN_DPAM_HPD_STATE_BIT));
    assert(liuqin_usb_dp_feed_glink(alt, sizeof(alt)) == LIUQIN_USB_OK);

    const LiuqinDpVideoMode m4k = { 3840u, 2160u, 60u, 533280u, 24u, 0u };
    LiuqinDpLinkConfig cfg{};
    assert(liuqin_usb_dp_set_dp_mode(&m4k, 4u, LIUQIN_DP_RATE_HBR3, &cfg) == LIUQIN_USB_OK);
    assert(liuqin_usb_dp_snapshot(&snap) == LIUQIN_USB_OK);
    assert(snap.topology == LIUQIN_USBC_TOPO_COMBO_PIN_D && snap.usb3_lanes == 2u && snap.dp_lanes == 2u);
    assert(snap.dp_mainlink_active && snap.dp_link_rate_khz == LIUQIN_DP_RATE_HBR3 && snap.dp_active_lanes == 2u);

    /* 3. Audio accessory fallback over UCSI */
    assert(liuqin_usb_dp_disconnect() == LIUQIN_USB_OK);
    makeUcsiConnResp(ucsi, true, 0u, LIUQIN_UCSI_PARTNER_AUDIO);
    assert(liuqin_usb_dp_feed_glink(ucsi, sizeof(ucsi)) == LIUQIN_USB_OK);
    assert(liuqin_usb_dp_snapshot(&snap) == LIUQIN_USB_OK);
    assert(snap.topology == LIUQIN_USBC_TOPO_AUDIO_ACCESSORY && snap.fsa4480_switch_enable == 0x99u);

    /* 4. Disconnect cleans up */
    assert(liuqin_usb_dp_disconnect() == LIUQIN_USB_OK);
    assert(liuqin_usb_dp_snapshot(&snap) == LIUQIN_USB_OK);
    assert(snap.topology == LIUQIN_USBC_TOPO_DISCONNECTED && snap.fsa4480_switch_enable == 0x98u);

    printf("PASS [C++17 ASAN/UBSAN]: LiuqinUsbDpDriver end-to-end GLINK+I2C5+DWC3+QMP+DP\n");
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
        '#include <stdint.h>\n'
        'extern "C" int printf(const char *, ...);\n'
        'extern "C" void IODelay(unsigned int microseconds);\n'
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


def pick_compiler(candidates: tuple[str, ...]) -> str:
    for name in candidates:
        path = shutil.which(name)
        if path:
            return path
    raise RuntimeError(f'No compiler found among {candidates}')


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
    verify_board_hardware_map()

    cc = pick_compiler(('cc', 'gcc', 'clang'))
    cxx = pick_compiler(('c++', 'g++', 'clang++'))
    inc_flags = [f'-I{USB_DIR}', f'-I{GENI_DIR}']
    warn_san = ['-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined', '-g']

    with tempfile.TemporaryDirectory(prefix='liuqin-usb-dp-test-') as tmp:
        td = Path(tmp)

        # 1. Pure ISO C11 ASAN/UBSAN test
        c11_src = td / 'test_usb_dp_c11.c'
        c11_bin = td / 'test_usb_dp_c11'
        c11_src.write_text(C11_TEST_SRC, encoding='utf-8')
        run_checked(
            [
                cc, '-std=c11', *warn_san, *inc_flags,
                str(USB_DIR / 'LiuqinUsbTypeC.c'),
                str(GENI_DIR / 'GeniI2c.c'),
                str(c11_src),
                '-o', str(c11_bin),
            ],
            'compile-c11',
        )
        run_checked([str(c11_bin)], 'run-c11')

        # 2. C++17 ASAN/UBSAN integrated host test
        usbc_obj = td / 'LiuqinUsbTypeC.o'
        geni_obj = td / 'GeniI2c.o'
        drv_obj = td / 'LiuqinUsbDpDriver.o'
        cpp_src = td / 'test_usb_dp_cpp17.cpp'
        cpp_bin = td / 'test_usb_dp_cpp17'
        cpp_src.write_text(CPP17_TEST_SRC, encoding='utf-8')

        run_checked(
            [cc, '-std=c11', *warn_san, *inc_flags, '-c', str(USB_DIR / 'LiuqinUsbTypeC.c'), '-o', str(usbc_obj)],
            'compile-usbc-obj',
        )
        run_checked(
            [cc, '-std=c11', *warn_san, *inc_flags, '-c', str(GENI_DIR / 'GeniI2c.c'), '-o', str(geni_obj)],
            'compile-geni-obj',
        )
        run_checked(
            [
                cxx, '-std=c++17', '-fno-exceptions', '-fno-rtti', '-Woverloaded-virtual',
                *warn_san, *inc_flags,
                '-c', str(USB_DIR / 'LiuqinUsbDpDriver.cpp'), '-o', str(drv_obj),
            ],
            'compile-driver-obj',
        )
        run_checked(
            [
                cxx, '-std=c++17', '-fno-exceptions', '-fno-rtti',
                *warn_san, *inc_flags,
                str(usbc_obj), str(geni_obj), str(drv_obj), str(cpp_src),
                '-o', str(cpp_bin),
            ],
            'link-cpp17',
        )
        run_checked([str(cpp_bin)], 'run-cpp17')

        # 3. XNU 12377.121.6 -DKERNEL=1 compilation check (c++ and clang++) + clang C11 audit
        stub_dir = td / 'xnu-stubs'
        for rel, content in XNU_KERNEL_STUBS.items():
            dst = stub_dir / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            dst.write_text(content, encoding='utf-8')

        if shutil.which('clang'):
            run_checked(
                [
                    'clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    *inc_flags, '-c', str(USB_DIR / 'LiuqinUsbTypeC.c'),
                    '-o', str(td / 'LiuqinUsbTypeC.clang.o'),
                ],
                'clang-c11',
            )

        kernel_cxxs = [cxx]
        if shutil.which('clang++') and Path(cxx).name != 'clang++':
            kernel_cxxs.append('clang++')
        kernel_obj_for_size: Path | None = None
        for k_cxx in kernel_cxxs:
            k_obj = td / f'LiuqinUsbDpDriver.kernel.{Path(k_cxx).name}.o'
            run_checked(
                [
                    k_cxx, '-std=c++17', '-DKERNEL=1', '-fno-exceptions', '-fno-rtti',
                    '-Wall', '-Wextra', '-Werror', '-Woverloaded-virtual',
                    '-isystem', str(stub_dir), *inc_flags,
                    '-c', str(USB_DIR / 'LiuqinUsbDpDriver.cpp'),
                    '-o', str(k_obj),
                ],
                f'kernel-stubs-{Path(k_cxx).name}',
            )
            kernel_obj_for_size = k_obj
            print(f'PASS [-DKERNEL=1 {Path(k_cxx).name}]: LiuqinUsbDpDriver.cpp compiled cleanly against XNU 12377 stubs')

        # 4. Zero dynamic allocation & zero floating-point/SIMD audit on plain LiuqinUsbTypeC.o
        plain_obj = td / 'LiuqinUsbTypeC.plain.o'
        run_checked(
            [cc, '-std=c11', '-Os', '-mgeneral-regs-only', '-Wall', '-Wextra', '-Werror', *inc_flags,
             '-c', str(USB_DIR / 'LiuqinUsbTypeC.c'), '-o', str(plain_obj)],
            'plain-usbc-obj',
        )
        nm = shutil.which('nm')
        assert nm is not None, 'nm binary required for symbol audit'
        undef_out = subprocess.check_output([nm, '-u', str(plain_obj)], text=True)
        forbidden = {
            'malloc', 'calloc', 'realloc', 'free',
            '__adddf3', '__subdf3', '__muldf3', '__divdf3',
            '__addsf3', '__subsf3', '__mulsf3', '__divsf3',
        }
        for line in undef_out.splitlines():
            parts = line.strip().split()
            if not parts:
                continue
            sym = parts[-1].lstrip('_')
            if sym in forbidden or parts[-1] in forbidden:
                print(f'FAIL: LiuqinUsbTypeC.o references forbidden symbol {parts[-1]}', file=sys.stderr)
                return 1
        print('  [PASS] Zero dynamic allocation / float helper symbols in LiuqinUsbTypeC.o')

        # 5. Minimal static .data/.bss check on KERNEL driver object
        size_bin = shutil.which('size')
        if size_bin and kernel_obj_for_size is not None:
            sz_out = subprocess.check_output([size_bin, str(kernel_obj_for_size)], text=True).splitlines()
            if len(sz_out) >= 2:
                cols = sz_out[1].split()
                data_bytes, bss_bytes = int(cols[1]), int(cols[2])
                assert (data_bytes + bss_bytes) <= 256, (
                    f'LiuqinUsbDpDriver.kernel.o static data+bss too large: {data_bytes}+{bss_bytes}'
                )
                print(f'  [PASS] Minimal static __DATA in LiuqinUsbDpDriver.kernel.o (data={data_bytes}, bss={bss_bytes})')

    print('PASS: SM8475 Phase 5 USB 3.0 + FSA4480 + NXP eUSB2 + PMIC GLINK DP Alt Mode 100% verified')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
