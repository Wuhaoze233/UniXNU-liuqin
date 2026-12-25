#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compile and execute C11 ASAN/UBSAN host tests for GeniI2c.c and Wn8030.c."""
from __future__ import annotations

from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
GENI_DIR = ROOT / 'drivers/common/geni'
INPUT_DIR = ROOT / 'drivers/board/liuqin/input'

TEST_SRC = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "GeniI2c.h"
#include "Wn8030.h"

typedef struct {
    uint32_t regs[0x1000 / 4];
    uint32_t tx_words[32];
    uint32_t tx_count;
    uint32_t rx_words[32];
    uint32_t rx_head;
    uint32_t rx_tail;
    uint32_t write_log[64];
    uint32_t write_val[64];
    uint32_t write_count;
} FakeGeni;

static uint32_t fake_rd(void *ctx, uint32_t reg)
{
    FakeGeni *f = (FakeGeni *)ctx;
    assert(reg < 0x1000u && (reg & 3u) == 0);
    if (reg == GENI_RX_FIFO_STATUS) {
        return f->rx_tail - f->rx_head;
    }
    if (reg == GENI_RX_FIFO) {
        assert(f->rx_head < f->rx_tail);
        return f->rx_words[f->rx_head++];
    }
    if (reg == GENI_TX_FIFO_STATUS) {
        return 0;
    }
    return f->regs[reg / 4];
}

static void fake_wr(void *ctx, uint32_t reg, uint32_t value)
{
    FakeGeni *f = (FakeGeni *)ctx;
    assert(reg < 0x1000u && (reg & 3u) == 0);
    if (f->write_count < 64u) {
        f->write_log[f->write_count] = reg;
        f->write_val[f->write_count] = value;
        f->write_count++;
    }
    if (reg == GENI_TX_FIFO) {
        assert(f->tx_count < 32u);
        f->tx_words[f->tx_count++] = value;
        return;
    }
    if (reg == GENI_M_IRQ_CLEAR) {
        f->regs[GENI_M_IRQ_STATUS / 4] &= ~value;
        return;
    }
    f->regs[reg / 4] = value;
}

static void fake_push_rx(FakeGeni *f, const uint8_t *bytes, uint32_t len)
{
    for (uint32_t i = 0; i < len; i += 4) {
        uint32_t word = 0;
        for (uint32_t k = 0; k < 4 && i + k < len; ++k) {
            word |= (uint32_t)bytes[i + k] << (8u * k);
        }
        assert(f->rx_tail < 32u);
        f->rx_words[f->rx_tail++] = word;
    }
}

static void test_geni_se_init_and_prepare(void)
{
    FakeGeni f;
    memset(&f, 0, sizeof f);
    f.regs[GENI_CGC_CTRL / 4] = 0x100u;
    f.regs[GENI_DMA_GENERAL_CFG / 4] = 0x10u;
    f.regs[GENI_DMA_MODE / 4] = 1u;
    f.regs[GENI_GSI_EVENT_EN / 4] = 0x3fu;
    const GeniIo io = {fake_rd, fake_wr, &f};

    geni_i2c_se_init(&io);
    assert(f.regs[GENI_GSI_EVENT_EN / 4] == 0u);
    assert(f.regs[GENI_CGC_CTRL / 4] == 0x17fu);
    assert(f.regs[GENI_DMA_GENERAL_CFG / 4] == 0x1fu);
    assert(f.regs[GENI_OUTPUT_CTRL / 4] == 0x7fu);
    assert(f.regs[GENI_FORCE_DEFAULT / 4] == 1u);
    assert((f.regs[GENI_DMA_MODE / 4] & 1u) == 0u);
    assert((f.regs[GENI_SE_IRQ_EN / 4] & GENI_SE_ALL_IRQ_EN) == GENI_SE_ALL_IRQ_EN);
    /* Verify irq_clear happened before io_init (FORCE_DEFAULT). */
    assert(f.write_log[0] == GENI_GSI_EVENT_EN);
    assert(f.write_log[1] == GENI_M_IRQ_CLEAR);
    assert(f.write_log[2] == GENI_S_IRQ_CLEAR);

    /* Reject unconfigured / non-I2C / FIFO-disabled engines. */
    GeniI2c g;
    uint32_t cfg = 0;
    assert(geni_i2c_prepare(&g, &io, WN8030_ADDRESS, &cfg) == -1);
    f.regs[GENI_FW_REVISION / 4] = (GENI_PROTO_I2C << 8);
    f.regs[GENI_CLK_CFG / 4] = (7u << 4) | 1u;
    f.regs[GENI_SCL_COUNTERS / 4] = (10u << 20) | (12u << 10) | 26u;
    f.regs[GENI_HW_PARAM_0 / 4] = (16u << 16);
    f.regs[GENI_HW_PARAM_1 / 4] = (16u << 16);
    f.regs[GENI_IF_DISABLE / 4] = 1u;
    assert(geni_i2c_prepare(&g, &io, WN8030_ADDRESS, &cfg) == -1);
    f.regs[GENI_IF_DISABLE / 4] = 0u;
    assert(geni_i2c_prepare(&g, &io, WN8030_ADDRESS, &cfg) == 0);
    assert(cfg == ((GENI_PROTO_I2C << 24) | ((7u << 4) | 1u)));
    assert(g.tx_fifo_words == 16u && g.rx_fifo_words == 16u);
    assert(f.regs[GENI_M_IRQ_EN / 4] == GENI_M_IRQ_WANTED);
}

static void test_geni_68b_buffered_read_and_recovery(void)
{
    FakeGeni f;
    memset(&f, 0, sizeof f);
    f.regs[GENI_FW_REVISION / 4] = (GENI_PROTO_I2C << 8);
    f.regs[GENI_CLK_CFG / 4] = (7u << 4) | 1u;
    f.regs[GENI_SCL_COUNTERS / 4] = (10u << 20) | (12u << 10) | 26u;
    f.regs[GENI_HW_PARAM_0 / 4] = (16u << 16);
    f.regs[GENI_HW_PARAM_1 / 4] = (16u << 16);
    const GeniIo io = {fake_rd, fake_wr, &f};
    GeniI2c g;
    assert(geni_i2c_prepare(&g, &io, WN8030_ADDRESS, NULL) == 0);

    /* Full WN8030 68-byte read: 1-byte write {0x4c} w/ STOP_STRETCH -> 68-byte RX over two FIFO waves. */
    uint8_t expected[WN8030_FRAME_BYTES];
    uint8_t actual[WN8030_FRAME_BYTES];
    memset(actual, 0, sizeof actual);
    for (uint32_t i = 0; i < WN8030_FRAME_BYTES; ++i) expected[i] = (uint8_t)(0x20u + i);
    const uint8_t reg = WN8030_REG_READ;

    assert(geni_i2c_start_read_buffer(&g, &reg, 1, actual, WN8030_FRAME_BYTES) == 0);
    assert(g.phase == GeniTxWait);
    assert(f.regs[GENI_M_CMD0 / 4] == ((GENI_OP_WRITE << 27) | ((uint32_t)WN8030_ADDRESS << 9) | GENI_STOP_STRETCH));
    assert(geni_i2c_event(&g, GENI_M_TX_WATERMARK) == GeniPending);
    assert(g.phase == GeniWriteDone);
    assert(f.tx_count == 1u && f.tx_words[0] == WN8030_REG_READ);

    /* Write phase completes -> engine launches 68-byte READ with RX_WATERMARK|RX_LAST enabled. */
    assert(geni_i2c_event(&g, GENI_M_CMD_DONE) == GeniPending);
    assert(g.phase == GeniReadDone);
    assert(f.regs[GENI_RX_LEN / 4] == WN8030_FRAME_BYTES);
    assert(f.regs[GENI_M_CMD0 / 4] == ((GENI_OP_READ << 27) | ((uint32_t)WN8030_ADDRESS << 9)));
    assert((f.regs[GENI_M_IRQ_EN / 4] & (GENI_M_RX_WATERMARK | GENI_M_RX_LAST)) ==
           (GENI_M_RX_WATERMARK | GENI_M_RX_LAST));

    /* Wave 1: 15 words (60 bytes) via RX_WATERMARK; Wave 2: 2 words (8 bytes) via RX_LAST | CMD_DONE. */
    fake_push_rx(&f, expected, 60u);
    assert(geni_i2c_event(&g, GENI_M_RX_WATERMARK) == GeniPending);
    assert(g.rx_done == 60u);
    fake_push_rx(&f, expected + 60u, 8u);
    assert(geni_i2c_event(&g, GENI_M_RX_LAST | GENI_M_CMD_DONE) == GeniDone);
    assert(memcmp(actual, expected, WN8030_FRAME_BYTES) == 0);
    assert(g.phase == GeniIdle && g.done == 1u);
    assert(f.regs[GENI_M_IRQ_EN / 4] == GENI_M_IRQ_WANTED);

    /* NACK error drains residual FIFO words and transitions cleanly to Idle. */
    assert(geni_i2c_start_read_buffer(&g, &reg, 1, actual, WN8030_FRAME_BYTES) == 0);
    fake_push_rx(&f, expected, 4u);
    assert(geni_i2c_event(&g, GENI_M_GP_IRQ | GENI_M_CMD_DONE) == GeniFailed);
    assert(g.phase == GeniIdle && g.error == GeniErrBus && f.rx_head == f.rx_tail);

    /* Timeout cancel -> abort -> forced timeout recovery. */
    assert(geni_i2c_start_read_buffer(&g, &reg, 1, actual, WN8030_FRAME_BYTES) == 0);
    assert(geni_i2c_timeout(&g) == GeniPending && g.phase == GeniCancelling);
    assert(f.regs[GENI_M_CMD_CTRL / 4] == GENI_CMD_CTRL_CANCEL);
    assert(geni_i2c_timeout(&g) == GeniPending && g.phase == GeniAborting);
    assert(f.regs[GENI_M_CMD_CTRL / 4] == GENI_CMD_CTRL_ABORT);
    assert(geni_i2c_timeout(&g) == GeniFailed && g.phase == GeniIdle && g.error == GeniErrTimeout);

    /* Bus recovery commands: I2C_BUS_CLEAR and I2C_STOP_ON_BUS. */
    assert(geni_i2c_start_bus_clear(&g) == 0);
    assert(f.regs[GENI_M_CMD0 / 4] == (GENI_OP_BUS_CLEAR << 27));
    assert(geni_i2c_event(&g, GENI_M_CMD_DONE) == GeniDone);
    assert(g.phase == GeniIdle);

    assert(geni_i2c_start_stop_on_bus(&g) == 0);
    assert(f.regs[GENI_M_CMD0 / 4] == (GENI_OP_STOP_ON_BUS << 27));
    assert(geni_i2c_event(&g, GENI_M_CMD_DONE) == GeniDone);
    assert(g.phase == GeniIdle);
}

typedef struct {
    uint8_t ids[8];
    uint32_t lens[8];
    uint8_t payloads[8][WN8030_TOUCHPAD_REPORT];
    unsigned count;
} CapturedReports;

static void capture_cb(void *ctx, uint8_t report_id, const uint8_t *report, uint32_t length)
{
    CapturedReports *c = (CapturedReports *)ctx;
    assert(c->count < 8u && length <= WN8030_TOUCHPAD_REPORT);
    c->ids[c->count] = report_id;
    c->lens[c->count] = length;
    memcpy(c->payloads[c->count], report, length);
    c->count++;
}

static void test_wn8030_stream_and_pointer(void)
{
    uint8_t frame[WN8030_FRAME_BYTES];
    CapturedReports cap;

    /* Invalid magic / marker. */
    memset(frame, 0, sizeof frame);
    assert(wn8030_parse_stream(frame, capture_cb, &cap) == -1);
    frame[0] = 0x57u;
    frame[2] = 0x99u;
    assert(wn8030_parse_stream(frame, capture_cb, &cap) == -1);

    /* Empty / spurious IRQ frame (marker 0x00). */
    memset(&cap, 0, sizeof cap);
    frame[2] = 0x00u;
    assert(wn8030_parse_stream(frame, capture_cb, &cap) == 0);
    assert(cap.count == 0u);

    /* Stacked multi-report frame: 0x22(16B vendor) + 0x05(9B kbd) + 0x06(5B wire->3B consumer) + 0x19(21B tp) + 0x02(8B mouse) = 59B. */
    memset(frame, 0, sizeof frame);
    memset(&cap, 0, sizeof cap);
    frame[0] = 0x57u;
    frame[1] = 0x01u;
    frame[2] = 0x39u;
    uint32_t at = 3u;
    frame[at] = WN8030_VENDOR16_ID; at += WN8030_VENDOR16_WIRE;
    frame[at] = WN8030_KEYBOARD_ID; frame[at + 1] = 0x02u; frame[at + 3] = 0x04u; at += WN8030_KEYBOARD_REPORT;
    frame[at] = WN8030_CONSUMER_ID; frame[at + 1] = 0x6fu; frame[at + 2] = 0x00u; at += WN8030_CONSUMER_WIRE;
    frame[at] = WN8030_TOUCHPAD_ID; frame[at + 1] = 0x01u; at += WN8030_TOUCHPAD_REPORT;
    frame[at] = WN8030_MOUSE_ID; frame[at + 1] = 0x05u; frame[at + 6] = 0xf4u; frame[at + 7] = 0x01u; /* +500 */ at += WN8030_MOUSE_REPORT;
    assert(at <= WN8030_FRAME_BYTES);

    const int subpackets = wn8030_parse_stream(frame, capture_cb, &cap);
    assert(subpackets == 5);
    assert(cap.count == 4u);
    assert(cap.ids[0] == WN8030_KEYBOARD_ID && cap.lens[0] == WN8030_KEYBOARD_REPORT && cap.payloads[0][3] == 0x04u);
    assert(cap.ids[1] == WN8030_CONSUMER_ID && cap.lens[1] == WN8030_CONSUMER_REPORT && cap.payloads[1][1] == 0x6fu);
    assert(cap.ids[2] == WN8030_TOUCHPAD_ID && cap.lens[2] == WN8030_TOUCHPAD_REPORT);
    assert(cap.ids[3] == WN8030_MOUSE_ID && cap.lens[3] == WN8030_MOUSE_REPORT);

    /* Mouse-to-pointer translation clamps wheel (+500 -> +127) and masks buttons. */
    uint8_t ptr[WN8030_POINTER_REPORT] = {};
    wn8030_mouse_to_pointer(cap.payloads[3], ptr);
    assert(ptr[0] == WN8030_POINTER_ID && ptr[1] == 0x01u && (int8_t)ptr[6] == 127 && ptr[7] == 0);

    /* Truncated trailing touchpad packet stops cleanly without OOB. */
    memset(frame, 0, sizeof frame);
    memset(&cap, 0, sizeof cap);
    frame[0] = 0x57u; frame[2] = 0x4au;
    frame[3] = WN8030_VENDOR32_ID;
    frame[35] = WN8030_VENDOR16_ID;
    frame[51] = WN8030_TOUCHPAD_ID; /* Needs 21B, only 17B left. */
    assert(wn8030_parse_stream(frame, capture_cb, &cap) == 2);
    assert(cap.count == 0u);

    /* Firmware version extraction from 0x23 vendor packet following a keyboard packet. */
    memset(frame, 0, sizeof frame);
    frame[0] = 0x57u; frame[2] = 0x5bu;
    frame[3] = WN8030_KEYBOARD_ID;
    uint8_t *v = frame + 3 + WN8030_KEYBOARD_REPORT;
    v[0] = WN8030_VENDOR32_ID; v[2] = 0x18u; v[3] = 0x80u; v[4] = 0x01u;
    memcpy(v + 7, "WN8030-V1.2.3", 13);
    char ver[WN8030_VERSION_MAX] = {};
    assert(wn8030_extract_version(frame, ver) == 0);
    assert(strcmp(ver, "WN8030-V1.2.3") == 0);
    v[9] = 0x01u; /* Non-printable rejected. */
    assert(wn8030_extract_version(frame, ver) == -1);

    /* Touchpad Y-inversion, palm lifting, and 1-finger move / 2-finger scroll pointer conversion. */
    uint8_t tp_in[WN8030_TOUCHPAD_REPORT] = {};
    uint8_t tp_out[WN8030_TOUCHPAD_REPORT] = {};
    tp_in[0] = WN8030_TOUCHPAD_ID;
    /* Contact 0: valid finger (tip|in_range|confidence = 7) at X=100, Y=200. */
    tp_in[2] = 0x07u; tp_in[3] = 1u; tp_in[4] = 100u; tp_in[6] = 200u;
    /* Contact 1: palm (tip|in_range = 3, confidence=0) at X=500, Y=300 -> must be lifted. */
    tp_in[8] = 0x03u; tp_in[9] = 2u; tp_in[10] = 0xf4u; tp_in[11] = 0x01u; tp_in[12] = 0x2cu; tp_in[13] = 0x01u;
    assert(wn8030_touchpad_report(tp_in, tp_out) == 1u);
    assert((tp_out[8] & 3u) == 0u);
    assert(((uint16_t)tp_out[6] | ((uint16_t)tp_out[7] << 8)) == WN8030_TOUCHPAD_Y_MAX - 200u);

    struct wn8030_pointer st = {};
    /* First frame establishes anchor (no motion). */
    assert(wn8030_pointer_report(&st, tp_out, ptr) == 0u);
    /* Move finger +20 in X, +10 in raw Y -> inverted Y decreases by 10 -> dy = +10 -> mx=+10, my=+5. */
    tp_in[4] = 120u; tp_in[6] = 210u;
    assert(wn8030_touchpad_report(tp_in, tp_out) == 1u);
    assert(wn8030_pointer_report(&st, tp_out, ptr) == WN8030_POINTER_REPORT);
    assert((int16_t)((uint16_t)ptr[2] | ((uint16_t)ptr[3] << 8)) == 10);
    assert((int16_t)((uint16_t)ptr[4] | ((uint16_t)ptr[5] << 8)) == 5);
}

int main(void)
{
    test_geni_se_init_and_prepare();
    test_geni_68b_buffered_read_and_recovery();
    test_wn8030_stream_and_pointer();
    puts("PASS: GeniI2c SE init/68B FIFO/bus recovery + Wn8030 multi-report stream/version/touchpad/pointer");
    return 0;
}
'''


def main() -> int:
    with tempfile.TemporaryDirectory(prefix='liuqin-input-test-') as tmp:
        root = Path(tmp)
        src = root / 'test_input.c'
        exe = root / 'test_input'
        src.write_text(TEST_SRC, encoding='utf-8')
        subprocess.run(
            [
                'cc', '-std=c11', '-Wall', '-Wextra', '-Werror',
                '-fsanitize=address,undefined', '-g',
                f'-I{GENI_DIR}', f'-I{INPUT_DIR}',
                str(GENI_DIR / 'GeniI2c.c'),
                str(INPUT_DIR / 'Wn8030.c'),
                str(src),
                '-o', str(exe),
            ],
            check=True,
        )
        subprocess.run([str(exe)], check=True)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
