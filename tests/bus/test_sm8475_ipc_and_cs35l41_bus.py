#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compile and execute C11 and C++17 ASAN/UBSAN host tests for SM8475 IPCC,
SMEM v12, GLINK SMEM circular-FIFO transport (carrying real PMIC GLINK &
AudioReach GPR v2 traffic), dual-bus GENI I2C 4x CS35L41 codec driver,
and the LiuqinAudioBusGlue C++17 integration facade.
"""
from __future__ import annotations

from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
IPC_DIR = ROOT / 'drivers/common/ipc'
GENI_DIR = ROOT / 'drivers/common/geni'
AUDIO_DIR = ROOT / 'drivers/soc/audio/sm8475'
POWER_DIR = ROOT / 'drivers/soc/power/sm8475'

C11_TEST_SRC = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "QcomIpcc.h"
#include "QcomSmem.h"
#include "QcomGlinkSmem.h"
#include "GeniI2c.h"
#include "LiuqinCs35l41Bus.h"
#include "LiuqinAudioReach.h"
#include "LiuqinPmicGlink.h"

/* =========================================================================
 * Little-Endian / Big-Endian Test Helpers
 * ========================================================================= */

static void wr_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void wr_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static uint32_t rd_le32(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

/* =========================================================================
 * 1. Simulated SM8475 IPCC MMIO Register Block
 * ========================================================================= */

#define FAKE_IPCC_QUEUE_CAP 32u

typedef struct FakeIpcc {
    uint32_t config;
    uint32_t last_send;
    uint32_t last_enable;
    uint32_t last_disable;
    uint32_t last_clear;
    uint32_t config_writes;
    uint32_t send_writes;
    uint32_t clear_writes;
    uint32_t pending[FAKE_IPCC_QUEUE_CAP];
    uint32_t q_head;
    uint32_t q_tail;
    struct FakeIpcc *peer;
    uint16_t self_client_id;
} FakeIpcc;

static void fake_ipcc_enqueue(FakeIpcc *f, uint32_t hwirq)
{
    const uint32_t next = (f->q_tail + 1u) % FAKE_IPCC_QUEUE_CAP;
    if (next != f->q_head) {
        f->pending[f->q_tail] = hwirq;
        f->q_tail = next;
    }
}

static uint32_t fake_ipcc_rd(void *ctx, uint32_t off)
{
    FakeIpcc *f = (FakeIpcc *)ctx;
    switch (off) {
    case QCOM_IPCC_REG_CONFIG:
        return f->config;
    case QCOM_IPCC_REG_RECV_ID:
        if (f->q_head == f->q_tail) return QCOM_IPCC_NO_PENDING_IRQ;
        return f->pending[f->q_head];
    default:
        return 0u;
    }
}

static void fake_ipcc_wr(void *ctx, uint32_t off, uint32_t val)
{
    FakeIpcc *f = (FakeIpcc *)ctx;
    switch (off) {
    case QCOM_IPCC_REG_CONFIG:
        f->config = val;
        f->config_writes++;
        break;
    case QCOM_IPCC_REG_SEND_ID:
        f->last_send = val;
        f->send_writes++;
        if (f->peer) {
            const uint16_t sig = qcom_ipcc_decode_signal(val);
            fake_ipcc_enqueue(f->peer, qcom_ipcc_encode_id(f->self_client_id, sig));
        }
        break;
    case QCOM_IPCC_REG_RECV_SIGNAL_ENABLE:
        f->last_enable = val;
        break;
    case QCOM_IPCC_REG_RECV_SIGNAL_DISABLE:
        f->last_disable = val;
        break;
    case QCOM_IPCC_REG_RECV_SIGNAL_CLEAR:
        f->last_clear = val;
        f->clear_writes++;
        if (f->q_head != f->q_tail && f->pending[f->q_head] == val) {
            f->q_head = (f->q_head + 1u) % FAKE_IPCC_QUEUE_CAP;
        }
        break;
    default:
        break;
    }
}

typedef struct {
    uint16_t clients[8];
    uint16_t signals[8];
    uint32_t count;
} IpccDrainLog;

static void ipcc_drain_cb(void *ctx, uint16_t cid, uint16_t sid)
{
    IpccDrainLog *log = (IpccDrainLog *)ctx;
    assert(log->count < 8u);
    log->clients[log->count] = cid;
    log->signals[log->count] = sid;
    log->count++;
}

static void test_ipcc_mmio(void)
{
    /* Verify SM8475 DTS-verified IPCC constants. */
    assert(QCOM_IPCC_SM8475_MPROC_BASE == 0x0ED18000ULL);
    assert(QCOM_IPCC_SM8475_MMIO_SIZE == 0x1000u);
    assert(QCOM_IPCC_SM8475_GIC_SPI == 229u);
    assert(QCOM_IPCC_REG_CONFIG == 0x08u);
    assert(QCOM_IPCC_REG_SEND_ID == 0x0Cu);
    assert(QCOM_IPCC_REG_RECV_ID == 0x10u);
    assert(QCOM_IPCC_REG_RECV_SIGNAL_ENABLE == 0x14u);
    assert(QCOM_IPCC_REG_RECV_SIGNAL_DISABLE == 0x18u);
    assert(QCOM_IPCC_REG_RECV_SIGNAL_CLEAR == 0x1Cu);
    assert(QCOM_IPCC_CLIENT_LPASS == 3u);
    assert(QCOM_IPCC_CLIENT_APSS == 8u);
    assert(QCOM_IPCC_MPROC_SIGNAL_GLINK_QMP == 0u);

    FakeIpcc hw;
    memset(&hw, 0, sizeof(hw));
    hw.config = QCOM_IPCC_CLEAR_ON_RECV_RD | 0x10u;
    const QcomIpccIo io = { fake_ipcc_rd, fake_ipcc_wr, &hw };

    QcomIpcc ipcc;
    assert(qcom_ipcc_init(NULL, &io, 0u) == QCOM_IPCC_ERR_NULL);
    assert(qcom_ipcc_init(&ipcc, &io, 0u) == QCOM_IPCC_OK);
    assert(ipcc.phys_base == QCOM_IPCC_SM8475_MPROC_BASE);
    /* Bootloader CLEAR_ON_RECV_RD bit cleared while preserving other bits. */
    assert(hw.config == 0x10u && hw.config_writes == 1u);

    /* Second init with CLEAR_ON_RECV_RD already 0 should not rewrite CONFIG. */
    assert(qcom_ipcc_init(&ipcc, &io, QCOM_IPCC_SM8475_MPROC_BASE) == QCOM_IPCC_OK);
    assert(hw.config_writes == 1u);

    /* Enable / disable / send / clear exact bit packing. */
    assert(qcom_ipcc_enable_signal(&ipcc, QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_MPROC_SIGNAL_GLINK_QMP) == QCOM_IPCC_OK);
    assert(hw.last_enable == ((3u << 16) | 0u));

    assert(qcom_ipcc_disable_signal(&ipcc, QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_MPROC_SIGNAL_SMP2P) == QCOM_IPCC_OK);
    assert(hw.last_disable == ((3u << 16) | 2u));

    assert(qcom_ipcc_send(&ipcc, QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_MPROC_SIGNAL_GLINK_QMP) == QCOM_IPCC_OK);
    assert(hw.last_send == ((3u << 16) | 0u) && ipcc.send_count == 1u);

    assert(qcom_ipcc_send(&ipcc, 0xFFFFu, 0xFFFFu) == QCOM_IPCC_ERR_BAD_ARG);

    /* Empty RECV_ID returns 0. */
    uint16_t cid = 0u, sid = 0u;
    assert(qcom_ipcc_pop_recv(&ipcc, &cid, &sid, true) == 0);

    /* Queue 3 IRQs, pop 1 manually, drain remaining 2 with bounded callback. */
    fake_ipcc_enqueue(&hw, qcom_ipcc_encode_id(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_MPROC_SIGNAL_GLINK_QMP));
    fake_ipcc_enqueue(&hw, qcom_ipcc_encode_id(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_MPROC_SIGNAL_SMP2P));
    fake_ipcc_enqueue(&hw, qcom_ipcc_encode_id(QCOM_IPCC_CLIENT_AOP, QCOM_IPCC_MPROC_SIGNAL_GLINK_QMP));

    assert(qcom_ipcc_pop_recv(&ipcc, &cid, &sid, false) == 1);
    assert(cid == QCOM_IPCC_CLIENT_LPASS && sid == QCOM_IPCC_MPROC_SIGNAL_GLINK_QMP);
    assert(hw.clear_writes == 0u);
    assert(qcom_ipcc_clear_signal(&ipcc, cid, sid) == QCOM_IPCC_OK);
    assert(hw.clear_writes == 1u);

    IpccDrainLog dlog;
    memset(&dlog, 0, sizeof(dlog));
    assert(qcom_ipcc_drain_recv(&ipcc, ipcc_drain_cb, &dlog, 16u) == 2);
    assert(dlog.count == 2u);
    assert(dlog.clients[0] == QCOM_IPCC_CLIENT_LPASS && dlog.signals[0] == QCOM_IPCC_MPROC_SIGNAL_SMP2P);
    assert(dlog.clients[1] == QCOM_IPCC_CLIENT_AOP && dlog.signals[1] == QCOM_IPCC_MPROC_SIGNAL_GLINK_QMP);
    assert(qcom_ipcc_pop_recv(&ipcc, &cid, &sid, true) == 0);

    printf("  [PASS] SM8475 IPCC MMIO register init/send/enable/disable/clear/pop/drain\n");
}

/* =========================================================================
 * 2. Simulated SMEM v12 Image Builder & Lookup / Malformed Rejection Tests
 * ========================================================================= */

static void build_smem_v12_image(
    uint8_t *buf,
    size_t region_size,
    uint32_t adsp_part_off,
    uint32_t adsp_part_size,
    uint32_t global_part_off,
    uint32_t global_part_size
)
{
    memset(buf, 0, region_size);

    /* Primary SBL SMEM header at offset 0. */
    wr_le32(buf + QCOM_SMEM_HDR_VERSION_OFF + (QCOM_SMEM_MASTER_SBL_VERSION_INDEX * 4u),
            (QCOM_SMEM_GLOBAL_PART_VERSION << 16) | 0x0001u);
    wr_le32(buf + QCOM_SMEM_HDR_INITIALIZED_OFF, 1u);
    wr_le32(buf + QCOM_SMEM_HDR_FREE_OFF, 4096u);
    wr_le32(buf + QCOM_SMEM_HDR_AVAILABLE_OFF, (uint32_t)(region_size - 8192u));
    wr_le32(buf + QCOM_SMEM_HDR_RESERVED_OFF, 0u);

    /* $TOC partition table in the final 4 KiB. */
    uint8_t *pt = buf + (region_size - QCOM_SMEM_PTABLE_SIZE);
    wr_le32(pt + 0u, QCOM_SMEM_PTABLE_MAGIC_LE);
    wr_le32(pt + 4u, QCOM_SMEM_PTABLE_VERSION);
    wr_le32(pt + 8u, 2u); /* global + APPS<->ADSP */

    /* Entry 0: Global partition (0xFFFE, 0xFFFE). */
    uint8_t *e0 = pt + QCOM_SMEM_PTABLE_HDR_BYTES;
    wr_le32(e0 + 0u, global_part_off);
    wr_le32(e0 + 4u, global_part_size);
    wr_le16(e0 + 12u, QCOM_SMEM_HOST_GLOBAL);
    wr_le16(e0 + 14u, QCOM_SMEM_HOST_GLOBAL);
    wr_le32(e0 + 16u, 64u);

    /* Entry 1: APPS (0) <-> ADSP (2) private partition. */
    uint8_t *e1 = pt + QCOM_SMEM_PTABLE_HDR_BYTES + QCOM_SMEM_PTABLE_ENTRY_BYTES;
    wr_le32(e1 + 0u, adsp_part_off);
    wr_le32(e1 + 4u, adsp_part_size);
    wr_le16(e1 + 12u, QCOM_SMEM_HOST_APPS);
    wr_le16(e1 + 14u, QCOM_SMEM_HOST_ADSP);
    wr_le32(e1 + 16u, 64u);

    /* Optional SIII smem_info immediately after the 2 TOC entries. */
    uint8_t *info = pt + QCOM_SMEM_PTABLE_HDR_BYTES + (2u * QCOM_SMEM_PTABLE_ENTRY_BYTES);
    wr_le32(info + 0u, QCOM_SMEM_INFO_MAGIC_LE);
    wr_le32(info + 4u, (uint32_t)region_size);
    wr_le32(info + 8u, (uint32_t)QCOM_SMEM_SM8475_PHYS_BASE);
    wr_le16(info + 16u, 512u);

    /* Global partition $PRT header. */
    uint8_t *gp = buf + global_part_off;
    wr_le32(gp + 0u, QCOM_SMEM_PART_MAGIC_LE);
    wr_le16(gp + 4u, QCOM_SMEM_HOST_GLOBAL);
    wr_le16(gp + 6u, QCOM_SMEM_HOST_GLOBAL);
    wr_le32(gp + 8u, global_part_size);
    wr_le32(gp + 12u, QCOM_SMEM_PART_HDR_BYTES);
    wr_le32(gp + 16u, global_part_size);

    /* APPS <-> ADSP partition $PRT header. */
    uint8_t *ap = buf + adsp_part_off;
    wr_le32(ap + 0u, QCOM_SMEM_PART_MAGIC_LE);
    wr_le16(ap + 4u, QCOM_SMEM_HOST_APPS);
    wr_le16(ap + 6u, QCOM_SMEM_HOST_ADSP);
    wr_le32(ap + 8u, adsp_part_size);
    wr_le32(ap + 12u, QCOM_SMEM_PART_HDR_BYTES);
    wr_le32(ap + 16u, adsp_part_size);
}

static void test_smem_v12_and_malformed(void)
{
    const size_t region_size = 65536u;
    uint8_t *img = (uint8_t *)calloc(1u, region_size);
    assert(img != NULL);

    build_smem_v12_image(img, region_size, 0x2000u, 0xA000u, 0x1000u, 0x1000u);

    QcomSmemRegion smem;
    assert(qcom_smem_init(&smem, img, region_size, QCOM_SMEM_SM8475_PHYS_BASE) == QCOM_SMEM_OK);
    assert(smem.item_count == 512u && smem.num_partitions == 2u);

    /* Find both APPS<->ADSP (both host orders) and global partitions. */
    QcomSmemPartition adsp_part, rev_part, glob_part;
    assert(qcom_smem_find_partition(&smem, QCOM_SMEM_HOST_APPS, QCOM_SMEM_HOST_ADSP, &adsp_part) == QCOM_SMEM_OK);
    assert(qcom_smem_find_partition(&smem, QCOM_SMEM_HOST_ADSP, QCOM_SMEM_HOST_APPS, &rev_part) == QCOM_SMEM_OK);
    assert(adsp_part.base == rev_part.base && adsp_part.size == 0xA000u);
    assert(qcom_smem_find_partition(&smem, QCOM_SMEM_HOST_GLOBAL, QCOM_SMEM_HOST_GLOBAL, &glob_part) == QCOM_SMEM_OK);

    /* Allocate global item 137 (SoC info style) and verify QCOM_SMEM_HOST_ANY lookup. */
    QcomSmemItem soc_item;
    assert(qcom_smem_alloc_item(&glob_part, 137u, 12u, &soc_item) == QCOM_SMEM_OK);
    wr_le32(soc_item.data, 531u); /* SM8475 cape socid = 531 */
    QcomSmemItem looked;
    assert(qcom_smem_get_item(&smem, QCOM_SMEM_HOST_APPS, QCOM_SMEM_HOST_ANY, 137u, &looked) == QCOM_SMEM_OK);
    assert(looked.size == 12u && rd_le32(looked.data) == 531u && !looked.cached);

    /* Populate a cached item (ID 200, size 20 + pad 44 = 64) at tail of global partition. */
    const uint32_t cl = 64u;
    const uint32_t c_hdr_off = (uint32_t)glob_part.size - cl;
    const uint32_t c_data_off = c_hdr_off - 64u;
    uint8_t *chdr = glob_part.base + c_hdr_off;
    wr_le16(chdr + 0u, QCOM_SMEM_PRIVATE_CANARY);
    wr_le16(chdr + 2u, 200u);
    wr_le32(chdr + 4u, 64u);
    wr_le16(chdr + 8u, 44u); /* padding_data -> 20 real bytes */
    memcpy(glob_part.base + c_data_off, "LIUQIN-SM8475-CACHED", 20u);
    wr_le32(glob_part.base + 16u, c_data_off);
    assert(qcom_smem_partition_get_item(&glob_part, 200u, &looked) == QCOM_SMEM_OK);
    assert(looked.cached && looked.size == 20u && memcmp(looked.data, "LIUQIN-SM8475-CACHED", 20u) == 0);

    /* Allocate GLINK items 478 (32B), 479 (16 KiB), 480 (16 KiB) in APPS<->ADSP partition. */
    assert(qcom_smem_alloc_item(&adsp_part, QCOM_SMEM_GLINK_NATIVE_XPRT_DESCRIPTOR, 32u, NULL) == QCOM_SMEM_OK);
    assert(qcom_smem_alloc_item(&adsp_part, QCOM_SMEM_GLINK_NATIVE_XPRT_DESCRIPTOR, 32u, NULL) == QCOM_SMEM_ERR_EXISTS);
    assert(qcom_smem_alloc_item(&adsp_part, QCOM_SMEM_GLINK_NATIVE_XPRT_FIFO_0, 16384u, NULL) == QCOM_SMEM_OK);
    assert(qcom_smem_alloc_item(&adsp_part, QCOM_SMEM_GLINK_NATIVE_XPRT_FIFO_1, 16384u, NULL) == QCOM_SMEM_OK);

    QcomSmemGlinkXprt xprt;
    assert(qcom_smem_find_glink_xprt(&smem, QCOM_SMEM_HOST_APPS, QCOM_SMEM_HOST_ADSP, &xprt) == QCOM_SMEM_OK);
    assert(xprt.desc_size == 32u && xprt.fifo0_size == 16384u && xprt.fifo1_size == 16384u);

    /* Malformed rejection tests:
     * 1. Bad SBL initialized flag */
    uint8_t *bad = (uint8_t *)malloc(region_size);
    assert(bad != NULL);
    memcpy(bad, img, region_size);
    wr_le32(bad + QCOM_SMEM_HDR_INITIALIZED_OFF, 0u);
    assert(qcom_smem_init(&smem, bad, region_size, 0u) == QCOM_SMEM_ERR_NOT_INITIALIZED);

    /* 2. Unsupported SMEM v10 */
    memcpy(bad, img, region_size);
    wr_le32(bad + QCOM_SMEM_HDR_VERSION_OFF + (QCOM_SMEM_MASTER_SBL_VERSION_INDEX * 4u), 10u << 16);
    assert(qcom_smem_init(&smem, bad, region_size, 0u) == QCOM_SMEM_ERR_BAD_VERSION);

    /* 3. Corrupt $TOC magic */
    memcpy(bad, img, region_size);
    bad[region_size - QCOM_SMEM_PTABLE_SIZE] = 'X';
    assert(qcom_smem_init(&smem, bad, region_size, 0u) == QCOM_SMEM_ERR_BAD_PTABLE);

    /* 4. Overflowing num_entries */
    memcpy(bad, img, region_size);
    wr_le32(bad + region_size - QCOM_SMEM_PTABLE_SIZE + 8u, 1000u);
    assert(qcom_smem_init(&smem, bad, region_size, 0u) == QCOM_SMEM_ERR_BAD_PTABLE);

    /* 5. Partition overflowing into $TOC ptable */
    memcpy(bad, img, region_size);
    wr_le32(bad + region_size - QCOM_SMEM_PTABLE_SIZE + QCOM_SMEM_PTABLE_HDR_BYTES +
            QCOM_SMEM_PTABLE_ENTRY_BYTES + 4u, 0x10000u);
    assert(qcom_smem_init(&smem, bad, region_size, 0u) == QCOM_SMEM_OK);
    assert(qcom_smem_find_partition(&smem, QCOM_SMEM_HOST_APPS, QCOM_SMEM_HOST_ADSP, &adsp_part) == QCOM_SMEM_ERR_OVERFLOW);

    /* 6. Corrupt canary in uncached item */
    memcpy(bad, img, region_size);
    assert(qcom_smem_init(&smem, bad, region_size, 0u) == QCOM_SMEM_OK);
    wr_le16(bad + 0x2000u + QCOM_SMEM_PART_HDR_BYTES, 0xBEEFu);
    assert(qcom_smem_get_item(&smem, QCOM_SMEM_HOST_APPS, QCOM_SMEM_HOST_ADSP, 478u, &looked) == QCOM_SMEM_ERR_BAD_CANARY);

    /* 7. Invalid GLINK descriptor size (!= 32) */
    build_smem_v12_image(bad, region_size, 0x2000u, 0xA000u, 0x1000u, 0x1000u);
    assert(qcom_smem_init(&smem, bad, region_size, 0u) == QCOM_SMEM_OK);
    assert(qcom_smem_find_partition(&smem, QCOM_SMEM_HOST_APPS, QCOM_SMEM_HOST_ADSP, &adsp_part) == QCOM_SMEM_OK);
    assert(qcom_smem_alloc_item(&adsp_part, 478u, 16u, NULL) == QCOM_SMEM_OK);
    assert(qcom_smem_alloc_item(&adsp_part, 479u, 256u, NULL) == QCOM_SMEM_OK);
    assert(qcom_smem_alloc_item(&adsp_part, 480u, 256u, NULL) == QCOM_SMEM_OK);
    assert(qcom_smem_find_glink_xprt(&smem, QCOM_SMEM_HOST_APPS, QCOM_SMEM_HOST_ADSP, &xprt) == QCOM_SMEM_ERR_BAD_PARTITION);

    free(bad);
    free(img);
    printf("  [PASS] SMEM v12 partition-table, uncached/cached items, 478/479/480 & malformed rejection\n");
}

/* =========================================================================
 * 3. Full 2-Endpoint GLINK SMEM Loopback (Ring Wrap + Real PMIC & AudioReach)
 * ========================================================================= */

typedef struct {
    uint8_t payloads[32][1024];
    size_t lens[32];
    char names[32][QCOM_GLINK_NAME_MAX];
    uint32_t count;
} LoopbackRxLog;

static void log_rx_cb(void *ctx, int handle, const char *name, const uint8_t *data, size_t len)
{
    (void)handle;
    LoopbackRxLog *log = (LoopbackRxLog *)ctx;
    assert(log->count < 32u && len <= 1024u);
    memcpy(log->payloads[log->count], data, len);
    log->lens[log->count] = len;
    strncpy(log->names[log->count], name, QCOM_GLINK_NAME_MAX - 1u);
    log->names[log->count][QCOM_GLINK_NAME_MAX - 1u] = '\0';
    log->count++;
}

static void pump_pair(QcomGlinkSmem *a, QcomIpcc *ia, QcomGlinkSmem *b, QcomIpcc *ib)
{
    for (unsigned round = 0u; round < 16u; ++round) {
        uint16_t cid = 0u, sid = 0u;
        while (qcom_ipcc_pop_recv(ia, &cid, &sid, true) == 1) {}
        while (qcom_ipcc_pop_recv(ib, &cid, &sid, true) == 1) {}
        const int pa = qcom_glink_smem_poll_rx(a, 32u);
        const int pb = qcom_glink_smem_poll_rx(b, 32u);
        assert(pa >= 0 && pb >= 0);
        if (pa == 0 && pb == 0) break;
    }
}

static void test_glink_smem_wraparound_and_protocol(void)
{
    /* Small 256-byte FIFOs guarantee heavy circular ring wrap-around across 8-byte boundaries. */
    const size_t region_size = 16384u;
    uint8_t *img = (uint8_t *)calloc(1u, region_size);
    assert(img != NULL);
    build_smem_v12_image(img, region_size, 0x2000u, 0x1000u, 0x1000u, 0x1000u);

    QcomSmemRegion smem;
    QcomSmemPartition part;
    assert(qcom_smem_init(&smem, img, region_size, QCOM_SMEM_SM8475_PHYS_BASE) == QCOM_SMEM_OK);
    assert(qcom_smem_find_partition(&smem, QCOM_SMEM_HOST_APPS, QCOM_SMEM_HOST_ADSP, &part) == QCOM_SMEM_OK);
    assert(qcom_smem_alloc_item(&part, 478u, 32u, NULL) == QCOM_SMEM_OK);
    assert(qcom_smem_alloc_item(&part, 479u, 256u, NULL) == QCOM_SMEM_OK);
    assert(qcom_smem_alloc_item(&part, 480u, 256u, NULL) == QCOM_SMEM_OK);

    QcomSmemGlinkXprt xprt;
    assert(qcom_smem_find_glink_xprt(&smem, QCOM_SMEM_HOST_APPS, QCOM_SMEM_HOST_ADSP, &xprt) == QCOM_SMEM_OK);

    FakeIpcc hw_apps, hw_adsp;
    memset(&hw_apps, 0, sizeof(hw_apps));
    memset(&hw_adsp, 0, sizeof(hw_adsp));
    hw_apps.peer = &hw_adsp;
    hw_apps.self_client_id = QCOM_IPCC_CLIENT_APSS;
    hw_adsp.peer = &hw_apps;
    hw_adsp.self_client_id = QCOM_IPCC_CLIENT_LPASS;

    QcomIpcc ipcc_apps, ipcc_adsp;
    const QcomIpccIo io_apps = { fake_ipcc_rd, fake_ipcc_wr, &hw_apps };
    const QcomIpccIo io_adsp = { fake_ipcc_rd, fake_ipcc_wr, &hw_adsp };
    assert(qcom_ipcc_init(&ipcc_apps, &io_apps, QCOM_IPCC_SM8475_MPROC_BASE) == QCOM_IPCC_OK);
    assert(qcom_ipcc_init(&ipcc_adsp, &io_adsp, QCOM_IPCC_SM8475_MPROC_BASE) == QCOM_IPCC_OK);

    QcomGlinkIpccKick kick_apps = { &ipcc_apps, QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_MPROC_SIGNAL_GLINK_QMP };
    QcomGlinkIpccKick kick_adsp = { &ipcc_adsp, QCOM_IPCC_CLIENT_APSS,  QCOM_IPCC_MPROC_SIGNAL_GLINK_QMP };

    LoopbackRxLog rx_apps, rx_adsp;
    memset(&rx_apps, 0, sizeof(rx_apps));
    memset(&rx_adsp, 0, sizeof(rx_adsp));

    QcomGlinkSmem *g_apps = (QcomGlinkSmem *)calloc(1u, sizeof(*g_apps));
    QcomGlinkSmem *g_adsp = (QcomGlinkSmem *)calloc(1u, sizeof(*g_adsp));
    assert(g_apps && g_adsp);

    /* Exercise feature narrowing: APPS offers INTENT_REUSE|TRACER_PKT, ADSP offers INTENT_REUSE. */
    QcomGlinkSmemConfig cfg_apps;
    memset(&cfg_apps, 0, sizeof(cfg_apps));
    cfg_apps.role = QCOM_GLINK_ROLE_APPS;
    cfg_apps.local_features = QCOM_GLINK_FEATURE_INTENT_REUSE | QCOM_GLINK_FEATURE_TRACER_PKT;
    cfg_apps.reset_local_ptrs = true;
    cfg_apps.kick_fn = qcom_glink_smem_ipcc_kick;
    cfg_apps.kick_ctx = &kick_apps;
    cfg_apps.default_rx_cb = log_rx_cb;
    cfg_apps.default_rx_ctx = &rx_apps;

    QcomGlinkSmemConfig cfg_adsp = cfg_apps;
    cfg_adsp.role = QCOM_GLINK_ROLE_REMOTE;
    cfg_adsp.local_features = QCOM_GLINK_FEATURE_INTENT_REUSE;
    cfg_adsp.kick_ctx = &kick_adsp;
    cfg_adsp.default_rx_ctx = &rx_adsp;

    assert(qcom_glink_smem_init(g_apps, &xprt, &cfg_apps) == QCOM_GLINK_OK);
    assert(qcom_glink_smem_init(g_adsp, &xprt, &cfg_adsp) == QCOM_GLINK_OK);
    assert(qcom_glink_smem_start(g_apps) == QCOM_GLINK_OK);
    assert(qcom_glink_smem_start(g_adsp) == QCOM_GLINK_OK);
    pump_pair(g_apps, &ipcc_apps, g_adsp, &ipcc_adsp);

    assert(qcom_glink_smem_is_up(g_apps) && qcom_glink_smem_is_up(g_adsp));
    assert(g_apps->negotiated_features == QCOM_GLINK_FEATURE_INTENT_REUSE);
    assert(g_adsp->negotiated_features == QCOM_GLINK_FEATURE_INTENT_REUSE);

    /* Remote-initiated channel open: ADSP opens first, then APPS accepts. */
    int ch_adsp = -1, ch_apps = -1;
    assert(qcom_glink_smem_open_channel(g_adsp, "wrap_chan", log_rx_cb, &rx_adsp, &ch_adsp) == QCOM_GLINK_OK);
    pump_pair(g_apps, &ipcc_apps, g_adsp, &ipcc_adsp);
    assert(!qcom_glink_smem_channel_is_open(g_adsp, ch_adsp));
    assert(qcom_glink_smem_open_channel(g_apps, "wrap_chan", log_rx_cb, &rx_apps, &ch_apps) == QCOM_GLINK_OK);
    pump_pair(g_apps, &ipcc_apps, g_adsp, &ipcc_adsp);
    assert(qcom_glink_smem_channel_is_open(g_apps, ch_apps));
    assert(qcom_glink_smem_channel_is_open(g_adsp, ch_adsp));

    /* Test RX_INTENT_REQ -> INTENT + RX_INTENT_REQ_ACK. */
    assert(qcom_glink_smem_send(g_apps, ch_apps, "hi", 2u) == QCOM_GLINK_ERR_NO_INTENT);
    assert(qcom_glink_smem_request_intent(g_apps, ch_apps, 128u) == QCOM_GLINK_OK);
    pump_pair(g_apps, &ipcc_apps, g_adsp, &ipcc_adsp);
    assert(qcom_glink_smem_send(g_apps, ch_apps, "intent-req-ok!", 14u) == QCOM_GLINK_OK);
    pump_pair(g_apps, &ipcc_apps, g_adsp, &ipcc_adsp);
    assert(rx_adsp.count == 1u && rx_adsp.lens[0] == 14u && memcmp(rx_adsp.payloads[0], "intent-req-ok!", 14u) == 0);

    /* Queue reusable 256B intents on both ends and blast 20 unaligned frames to wrap rings repeatedly. */
    assert(qcom_glink_smem_queue_rx_intent(g_adsp, ch_adsp, 256u, true, NULL) == QCOM_GLINK_OK);
    assert(qcom_glink_smem_queue_rx_intent(g_apps, ch_apps, 256u, true, NULL) == QCOM_GLINK_OK);
    pump_pair(g_apps, &ipcc_apps, g_adsp, &ipcc_adsp);

    for (unsigned i = 0u; i < 20u; ++i) {
        uint8_t msg[96];
        const size_t mlen = 13u + ((i * 19u) % 73u); /* unaligned lengths 13..85 */
        for (size_t k = 0u; k < mlen; ++k) msg[k] = (uint8_t)((i * 31u + k * 7u) & 0xFFu);

        /* Exercise both single-frame and multi-chunk TX_DATA_CONT every 4th message. */
        const size_t chunk = (i % 4u == 0u) ? 29u : 0u;
        assert(qcom_glink_smem_send_chunked(g_apps, ch_apps, msg, mlen, chunk) == QCOM_GLINK_OK);
        pump_pair(g_apps, &ipcc_apps, g_adsp, &ipcc_adsp);
        assert(rx_adsp.count == i + 2u);
        assert(rx_adsp.lens[i + 1u] == mlen && memcmp(rx_adsp.payloads[i + 1u], msg, mlen) == 0);

        /* Echo back from ADSP -> APPS to wrap FIFO_1 as well. */
        assert(qcom_glink_smem_send_chunked(g_adsp, ch_adsp, msg, mlen, chunk) == QCOM_GLINK_OK);
        pump_pair(g_apps, &ipcc_apps, g_adsp, &ipcc_adsp);
        assert(rx_apps.count == i + 1u);
        assert(rx_apps.lens[i] == mlen && memcmp(rx_apps.payloads[i], msg, mlen) == 0);
    }

    assert(g_apps->wrap_tx_count >= 3u && g_apps->wrap_rx_count >= 3u);
    assert(g_adsp->wrap_tx_count >= 3u && g_adsp->wrap_rx_count >= 3u);
    assert(ipcc_apps.send_count > 20u && ipcc_adsp.send_count > 20u);

    /* Close channel cleanly. */
    assert(qcom_glink_smem_close_channel(g_apps, ch_apps) == QCOM_GLINK_OK);
    pump_pair(g_apps, &ipcc_apps, g_adsp, &ipcc_adsp);
    assert(!qcom_glink_smem_channel_is_open(g_apps, ch_apps));

    free(g_apps);
    free(g_adsp);
    free(img);
    printf("  [PASS] GLINK SMEM wrap-around, feature narrowing, INTENT_REQ, TX_DATA_CONT & CLOSE\n");
}

/* Simulated ADSP responder handling BOTH real PMIC GLINK BATTMGR and AudioReach GPR v2! */
typedef struct {
    QcomGlinkSmem *g_adsp;
    int pmic_ch;
    int audio_ch;
    uint32_t pmic_reqs;
    uint32_t gpr_reqs;
    uint32_t spf_data_writes;
} FakeAdspServer;

static void adsp_pmic_rx(void *ctx, int handle, const char *name, const uint8_t *data, size_t len)
{
    (void)name;
    FakeAdspServer *srv = (FakeAdspServer *)ctx;
    LiuqinPmicGlinkHdr hdr;
    assert(liuqin_pmic_decode_hdr(data, len, &hdr) == LIUQIN_PMIC_OK);
    assert(hdr.owner == LIUQIN_PMIC_GLINK_OWNER_BATTMGR);
    srv->pmic_reqs++;

    uint8_t resp[LIUQIN_PMIC_V1_INFO_SIZE];
    memset(resp, 0, sizeof(resp));

    if (hdr.opcode == LIUQIN_BATTMGR_OP_REQUEST_NOTIFICATION) {
        assert(liuqin_pmic_encode_hdr(resp, sizeof(resp), LIUQIN_PMIC_GLINK_OWNER_BATTMGR,
                                      LIUQIN_PMIC_GLINK_TYPE_REQ_RESP, hdr.opcode) == LIUQIN_PMIC_OK);
        wr_le32(resp + 12u, 0u);
        assert(qcom_glink_smem_send(srv->g_adsp, handle, resp, 16u) == QCOM_GLINK_OK);
    } else if (hdr.opcode == LIUQIN_BATTMGR_OP_BAT_INFO) {
        /* Build authentic 736-byte v1 BAT_INFO frame and send chunked over GLINK SMEM! */
        assert(liuqin_pmic_encode_hdr(resp, sizeof(resp), LIUQIN_PMIC_GLINK_OWNER_BATTMGR,
                                      LIUQIN_PMIC_GLINK_TYPE_REQ_RESP, LIUQIN_BATTMGR_OP_BAT_INFO) == LIUQIN_PMIC_OK);
        uint8_t *p = resp + 12u;
        wr_le32(p + 0u, LIUQIN_V1_UNIT_MAH);
        wr_le32(p + 4u, 8600u);  /* design_cap mAh */
        wr_le32(p + 8u, 8480u);  /* last_full_cap mAh */
        wr_le32(p + 16u, 3890u); /* design_voltage mV */
        wr_le32(p + 28u, 42u);   /* cycle_count */
        memcpy(p + 68u, "BM81-8600", 9u);
        memcpy(p + 196u, "LIUQIN-SN-001", 13u);
        memcpy(p + 580u, "LION", 4u);
        assert(qcom_glink_smem_send_chunked(srv->g_adsp, handle, resp, LIUQIN_PMIC_V1_INFO_SIZE, 192u) == QCOM_GLINK_OK);
    } else if (hdr.opcode == LIUQIN_BATTMGR_OP_BAT_PROPERTY_GET) {
        const uint32_t prop = rd_le32(data + 16u);
        uint32_t val = 0u;
        switch (prop) {
        case LIUQIN_BATT_PROP_PRESENT:      val = 1u; break;
        case LIUQIN_BATT_PROP_STATUS:       val = LIUQIN_PSY_STATUS_CHARGING; break;
        case LIUQIN_BATT_PROP_HEALTH:       val = LIUQIN_PSY_HEALTH_GOOD; break;
        case LIUQIN_BATT_PROP_CAPACITY:     val = 8450u; break; /* 84.50% -> 84% */
        case LIUQIN_BATT_PROP_VOLT_NOW:     val = 4210000u; break; /* 4210 mV */
        case LIUQIN_BATT_PROP_CURR_NOW:     val = (uint32_t)(-1850000); break; /* -1850 mA Qualcomm = +1850 mA charging */
        case LIUQIN_BATT_PROP_TEMP:         val = 3150u; break; /* 31.50 C */
        default:                            val = 0u; break;
        }
        assert(liuqin_pmic_encode_hdr(resp, sizeof(resp), LIUQIN_PMIC_GLINK_OWNER_BATTMGR,
                                      LIUQIN_PMIC_GLINK_TYPE_REQ_RESP, hdr.opcode) == LIUQIN_PMIC_OK);
        wr_le32(resp + 12u, prop);
        wr_le32(resp + 16u, val);
        wr_le32(resp + 20u, 0u);
        assert(qcom_glink_smem_send(srv->g_adsp, handle, resp, LIUQIN_PMIC_PROP_MSG_SIZE) == QCOM_GLINK_OK);
    } else if (hdr.opcode == LIUQIN_BATTMGR_OP_USB_PROPERTY_GET) {
        const uint32_t prop = rd_le32(data + 16u);
        uint32_t val = 0u;
        if (prop == LIUQIN_USB_PROP_ONLINE) val = 1u;
        else if (prop == LIUQIN_USB_PROP_VOLT_NOW) val = 9000000u;
        else if (prop == LIUQIN_USB_PROP_CURR_MAX) val = 3000000u;
        else if (prop == LIUQIN_USB_PROP_ADAP_TYPE) val = LIUQIN_USB_ADAP_PD_PPS;
        assert(liuqin_pmic_encode_hdr(resp, sizeof(resp), LIUQIN_PMIC_GLINK_OWNER_BATTMGR,
                                      LIUQIN_PMIC_GLINK_TYPE_REQ_RESP, hdr.opcode) == LIUQIN_PMIC_OK);
        wr_le32(resp + 12u, prop);
        wr_le32(resp + 16u, val);
        wr_le32(resp + 20u, 0u);
        assert(qcom_glink_smem_send(srv->g_adsp, handle, resp, LIUQIN_PMIC_PROP_MSG_SIZE) == QCOM_GLINK_OK);
    } else if (hdr.opcode == LIUQIN_BATTMGR_OP_XM_PROPERTY_GET) {
        const uint32_t prop = rd_le32(data + 16u);
        const uint32_t val = (prop == LIUQIN_XM_PROP_POWER_MAX) ? 67u : 1u;
        assert(liuqin_pmic_encode_hdr(resp, sizeof(resp), LIUQIN_PMIC_GLINK_OWNER_BATTMGR,
                                      LIUQIN_PMIC_GLINK_TYPE_REQ_RESP, hdr.opcode) == LIUQIN_PMIC_OK);
        wr_le32(resp + 12u, prop);
        wr_le32(resp + 16u, val);
        wr_le32(resp + 20u, 0u);
        assert(qcom_glink_smem_send(srv->g_adsp, handle, resp, LIUQIN_PMIC_PROP_MSG_SIZE) == QCOM_GLINK_OK);
    } else if (hdr.opcode == LIUQIN_BATTMGR_OP_BAT_PROPERTY_SET) {
        const uint32_t prop = rd_le32(data + 16u);
        const uint32_t val = rd_le32(data + 20u);
        assert(liuqin_pmic_encode_hdr(resp, sizeof(resp), LIUQIN_PMIC_GLINK_OWNER_BATTMGR,
                                      LIUQIN_PMIC_GLINK_TYPE_REQ_RESP, hdr.opcode) == LIUQIN_PMIC_OK);
        wr_le32(resp + 12u, prop);
        wr_le32(resp + 16u, val);
        wr_le32(resp + 20u, 0u);
        assert(qcom_glink_smem_send(srv->g_adsp, handle, resp, LIUQIN_PMIC_PROP_MSG_SIZE) == QCOM_GLINK_OK);
    }
}

static void adsp_audio_rx(void *ctx, int handle, const char *name, const uint8_t *data, size_t len)
{
    (void)name;
    FakeAdspServer *srv = (FakeAdspServer *)ctx;
    LiuqinGprPacket req;
    assert(liuqin_gpr_decode(data, len, &req) == (int)LIUQIN_GPR_OK);
    assert(req.src_domain == LIUQIN_GPR_DOMAIN_APPS && req.dst_domain == LIUQIN_GPR_DOMAIN_ADSP);
    srv->gpr_reqs++;

    LiuqinGprPacket rhdr;
    memset(&rhdr, 0, sizeof(rhdr));
    rhdr.version = LIUQIN_GPR_WIRE_VERSION;
    rhdr.src_domain = LIUQIN_GPR_DOMAIN_ADSP;
    rhdr.dst_domain = LIUQIN_GPR_DOMAIN_APPS;
    rhdr.src_port = req.dst_port;
    rhdr.dst_port = req.src_port;
    rhdr.token = req.token;

    uint8_t payload[16];
    uint32_t plen = 0u;
    if (req.opcode == LIUQIN_APM_OP_GET_SPF_STATE) {
        rhdr.opcode = LIUQIN_APM_OP_RSP_SPF_STATE;
        wr_le32(payload, 1u); /* SPF ready = 1 */
        plen = 4u;
    } else if (req.opcode == LIUQIN_APM_OP_MEM_MAP) {
        rhdr.opcode = LIUQIN_APM_OP_RSP_MEM_MAP;
        wr_le32(payload, 0xCAFE0001u); /* mem_map_handle */
        plen = 4u;
    } else if (req.opcode == LIUQIN_DATA_OP_WRITE_V2) {
        srv->spf_data_writes++;
        rhdr.opcode = LIUQIN_DATA_OP_WRITE_DONE_V2;
        wr_le32(payload + 0u, 0u);
        wr_le32(payload + 4u, 0u);
        plen = 8u;
    } else {
        rhdr.opcode = LIUQIN_GPR_OP_BASIC_RESULT;
        wr_le32(payload + 0u, req.opcode);
        wr_le32(payload + 4u, 0u); /* status = OK */
        plen = 8u;
    }

    uint8_t out[64];
    const int32_t out_len = liuqin_gpr_encode(out, sizeof(out), &rhdr, payload, plen);
    assert(out_len > 0);
    assert(qcom_glink_smem_send(srv->g_adsp, handle, out, (size_t)out_len) == QCOM_GLINK_OK);
}

typedef struct {
    LiuqinPmicBatteryState pmic;
    LiuqinSpfStream spf;
    uint32_t spf_ready;
    uint32_t prm_acks;
    uint32_t write_dones;
} AppsClientCtx;

static void apps_pmic_rx(void *ctx, int handle, const char *name, const uint8_t *data, size_t len)
{
    (void)handle;
    assert(strcmp(name, LIUQIN_PMIC_GLINK_CHANNEL) == 0);
    AppsClientCtx *c = (AppsClientCtx *)ctx;
    assert(liuqin_pmic_parse_message(&c->pmic, data, len, NULL) == LIUQIN_PMIC_OK);
}

static void apps_audio_rx(void *ctx, int handle, const char *name, const uint8_t *data, size_t len)
{
    (void)handle;
    assert(strcmp(name, LIUQIN_GLINK_AUDIO_CHANNEL) == 0);
    AppsClientCtx *c = (AppsClientCtx *)ctx;
    LiuqinGprPacket pkt;
    assert(liuqin_gpr_decode(data, len, &pkt) == (int)LIUQIN_GPR_OK);
    if (pkt.opcode == LIUQIN_APM_OP_RSP_SPF_STATE) {
        assert(liuqin_gpr_parse_spf_state(&pkt, &c->spf_ready) == (int)LIUQIN_GPR_OK);
    } else if (pkt.opcode == LIUQIN_DATA_OP_WRITE_DONE_V2) {
        c->write_dones++;
    } else if (pkt.src_port == LIUQIN_AR_IID_PRM) {
        uint32_t op = 0u, st = 1u;
        assert(liuqin_gpr_parse_basic_result(&pkt, &op, &st) == (int)LIUQIN_GPR_OK);
        assert(op == LIUQIN_PRM_OP_REQUEST && st == 0u);
        c->prm_acks++;
    } else {
        assert(liuqin_spf_handle_response(&c->spf, data, len) == 1);
    }
}

static void test_glink_smem_real_pmic_and_audioreach(void)
{
    const size_t region_size = 65536u;
    uint8_t *img = (uint8_t *)calloc(1u, region_size);
    assert(img != NULL);
    build_smem_v12_image(img, region_size, 0x2000u, 0xA000u, 0x1000u, 0x1000u);

    QcomSmemRegion smem;
    QcomSmemPartition part;
    assert(qcom_smem_init(&smem, img, region_size, QCOM_SMEM_SM8475_PHYS_BASE) == QCOM_SMEM_OK);
    assert(qcom_smem_find_partition(&smem, QCOM_SMEM_HOST_APPS, QCOM_SMEM_HOST_ADSP, &part) == QCOM_SMEM_OK);
    assert(qcom_smem_alloc_item(&part, 478u, 32u, NULL) == QCOM_SMEM_OK);
    assert(qcom_smem_alloc_item(&part, 479u, 16384u, NULL) == QCOM_SMEM_OK);
    assert(qcom_smem_alloc_item(&part, 480u, 16384u, NULL) == QCOM_SMEM_OK);

    QcomSmemGlinkXprt xprt;
    assert(qcom_smem_find_glink_xprt(&smem, QCOM_SMEM_HOST_APPS, QCOM_SMEM_HOST_ADSP, &xprt) == QCOM_SMEM_OK);

    FakeIpcc hw_apps, hw_adsp;
    memset(&hw_apps, 0, sizeof(hw_apps));
    memset(&hw_adsp, 0, sizeof(hw_adsp));
    hw_apps.peer = &hw_adsp; hw_apps.self_client_id = QCOM_IPCC_CLIENT_APSS;
    hw_adsp.peer = &hw_apps; hw_adsp.self_client_id = QCOM_IPCC_CLIENT_LPASS;

    QcomIpcc ipcc_apps, ipcc_adsp;
    const QcomIpccIo io_apps = { fake_ipcc_rd, fake_ipcc_wr, &hw_apps };
    const QcomIpccIo io_adsp = { fake_ipcc_rd, fake_ipcc_wr, &hw_adsp };
    assert(qcom_ipcc_init(&ipcc_apps, &io_apps, 0u) == QCOM_IPCC_OK);
    assert(qcom_ipcc_init(&ipcc_adsp, &io_adsp, 0u) == QCOM_IPCC_OK);

    QcomGlinkIpccKick kick_apps = { &ipcc_apps, QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_MPROC_SIGNAL_GLINK_QMP };
    QcomGlinkIpccKick kick_adsp = { &ipcc_adsp, QCOM_IPCC_CLIENT_APSS,  QCOM_IPCC_MPROC_SIGNAL_GLINK_QMP };

    QcomGlinkSmem *g_apps = (QcomGlinkSmem *)calloc(1u, sizeof(*g_apps));
    QcomGlinkSmem *g_adsp = (QcomGlinkSmem *)calloc(1u, sizeof(*g_adsp));
    assert(g_apps && g_adsp);

    QcomGlinkSmemConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.role = QCOM_GLINK_ROLE_APPS;
    cfg.reset_local_ptrs = true;
    cfg.kick_fn = qcom_glink_smem_ipcc_kick;
    cfg.kick_ctx = &kick_apps;
    assert(qcom_glink_smem_init(g_apps, &xprt, &cfg) == QCOM_GLINK_OK);

    cfg.role = QCOM_GLINK_ROLE_REMOTE;
    cfg.kick_ctx = &kick_adsp;
    assert(qcom_glink_smem_init(g_adsp, &xprt, &cfg) == QCOM_GLINK_OK);

    assert(qcom_glink_smem_start(g_apps) == QCOM_GLINK_OK);
    assert(qcom_glink_smem_start(g_adsp) == QCOM_GLINK_OK);
    pump_pair(g_apps, &ipcc_apps, g_adsp, &ipcc_adsp);
    assert(qcom_glink_smem_is_up(g_apps) && qcom_glink_smem_is_up(g_adsp));

    AppsClientCtx apps_ctx;
    memset(&apps_ctx, 0, sizeof(apps_ctx));
    liuqin_pmic_state_init(&apps_ctx.pmic);
    const LiuqinAudioFormat pb_fmt = { 48000u, 24u, 4u, 0x0Fu };
    assert(liuqin_spf_stream_init(&apps_ctx.spf, LIUQIN_SPF_ROLE_PLAYBACK_QUAD_TDM, 0x2001u, &pb_fmt) == 0);

    FakeAdspServer srv;
    memset(&srv, 0, sizeof(srv));
    srv.g_adsp = g_adsp;

    /* Open BOTH channels concurrently on the shared SMEM GLINK edge! */
    int ch_pmic_apps = -1, ch_audio_apps = -1;
    assert(qcom_glink_smem_open_channel(g_apps, LIUQIN_PMIC_GLINK_CHANNEL, apps_pmic_rx, &apps_ctx, &ch_pmic_apps) == QCOM_GLINK_OK);
    assert(qcom_glink_smem_open_channel(g_apps, LIUQIN_GLINK_AUDIO_CHANNEL, apps_audio_rx, &apps_ctx, &ch_audio_apps) == QCOM_GLINK_OK);
    assert(qcom_glink_smem_open_channel(g_adsp, LIUQIN_PMIC_GLINK_CHANNEL, adsp_pmic_rx, &srv, &srv.pmic_ch) == QCOM_GLINK_OK);
    assert(qcom_glink_smem_open_channel(g_adsp, LIUQIN_GLINK_AUDIO_CHANNEL, adsp_audio_rx, &srv, &srv.audio_ch) == QCOM_GLINK_OK);
    pump_pair(g_apps, &ipcc_apps, g_adsp, &ipcc_adsp);

    assert(qcom_glink_smem_channel_is_open(g_apps, ch_pmic_apps));
    assert(qcom_glink_smem_channel_is_open(g_apps, ch_audio_apps));

    for (unsigned i = 0u; i < 4u; ++i) {
        assert(qcom_glink_smem_queue_rx_intent(g_apps, ch_pmic_apps, 1024u, true, NULL) == QCOM_GLINK_OK);
        assert(qcom_glink_smem_queue_rx_intent(g_adsp, srv.pmic_ch,  1024u, true, NULL) == QCOM_GLINK_OK);
        assert(qcom_glink_smem_queue_rx_intent(g_apps, ch_audio_apps, 1024u, true, NULL) == QCOM_GLINK_OK);
        assert(qcom_glink_smem_queue_rx_intent(g_adsp, srv.audio_ch,  1024u, true, NULL) == QCOM_GLINK_OK);
    }
    pump_pair(g_apps, &ipcc_apps, g_adsp, &ipcc_adsp);

    /* Interleave real PMIC GLINK BATTMGR and AudioReach GPR v2 transactions! */
    uint8_t pkt[512];
    size_t plen = 0u;

    /* PMIC: enable notify + 736-byte v1 BAT_INFO + SM8475 v2 battery/USB/XM properties + cooling level */
    assert(liuqin_pmic_build_enable_notify(pkt, sizeof(pkt), 0u, 15u, 95u, &plen) == LIUQIN_PMIC_OK);
    assert(qcom_glink_smem_send(g_apps, ch_pmic_apps, pkt, plen) == QCOM_GLINK_OK);

    assert(liuqin_pmic_build_bat_info_req(pkt, sizeof(pkt), 0u, &plen) == LIUQIN_PMIC_OK);
    assert(qcom_glink_smem_send(g_apps, ch_pmic_apps, pkt, plen) == QCOM_GLINK_OK);

    /* AudioReach: GET_SPF_STATE + PRM clock request (TER_TDM_IBIT @ 6.144 MHz) */
    int32_t glen = liuqin_spf_build_get_state(pkt, sizeof(pkt), 0x2001u, 10u);
    assert(glen > 0 && qcom_glink_smem_send(g_apps, ch_audio_apps, pkt, (size_t)glen) == QCOM_GLINK_OK);
    glen = liuqin_spf_build_prm_clock(pkt, sizeof(pkt), 0x2001u, 11u, LIUQIN_PRM_CLK_TER_TDM_IBIT, 6144000u);
    assert(glen > 0 && qcom_glink_smem_send(g_apps, ch_audio_apps, pkt, (size_t)glen) == QCOM_GLINK_OK);
    pump_pair(g_apps, &ipcc_apps, g_adsp, &ipcc_adsp);

    assert(apps_ctx.pmic.notify_enabled);
    assert(strcmp(apps_ctx.pmic.model_number, "BM81-8600") == 0);
    assert(apps_ctx.spf_ready == 1u && apps_ctx.prm_acks == 1u);

    const uint32_t bat_props[] = {
        LIUQIN_BATT_PROP_PRESENT, LIUQIN_BATT_PROP_STATUS, LIUQIN_BATT_PROP_HEALTH,
        LIUQIN_BATT_PROP_CAPACITY, LIUQIN_BATT_PROP_VOLT_NOW, LIUQIN_BATT_PROP_CURR_NOW,
        LIUQIN_BATT_PROP_TEMP,
    };
    for (size_t i = 0u; i < sizeof(bat_props) / sizeof(bat_props[0]); ++i) {
        assert(liuqin_pmic_build_prop_get(pkt, sizeof(pkt), LIUQIN_BATTMGR_OP_BAT_PROPERTY_GET,
                                          0u, bat_props[i], &plen) == LIUQIN_PMIC_OK);
        assert(qcom_glink_smem_send(g_apps, ch_pmic_apps, pkt, plen) == QCOM_GLINK_OK);
        pump_pair(g_apps, &ipcc_apps, g_adsp, &ipcc_adsp);
    }
    const uint32_t usb_props[] = {
        LIUQIN_USB_PROP_ONLINE, LIUQIN_USB_PROP_VOLT_NOW, LIUQIN_USB_PROP_CURR_MAX, LIUQIN_USB_PROP_ADAP_TYPE
    };
    for (size_t i = 0u; i < sizeof(usb_props) / sizeof(usb_props[0]); ++i) {
        assert(liuqin_pmic_build_prop_get(pkt, sizeof(pkt), LIUQIN_BATTMGR_OP_USB_PROPERTY_GET,
                                          0u, usb_props[i], &plen) == LIUQIN_PMIC_OK);
        assert(qcom_glink_smem_send(g_apps, ch_pmic_apps, pkt, plen) == QCOM_GLINK_OK);
        pump_pair(g_apps, &ipcc_apps, g_adsp, &ipcc_adsp);
    }
    assert(liuqin_pmic_build_prop_get(pkt, sizeof(pkt), LIUQIN_BATTMGR_OP_XM_PROPERTY_GET,
                                      0u, LIUQIN_XM_PROP_POWER_MAX, &plen) == LIUQIN_PMIC_OK);
    assert(qcom_glink_smem_send(g_apps, ch_pmic_apps, pkt, plen) == QCOM_GLINK_OK);
    assert(liuqin_pmic_build_chg_ctrl_limit_req(pkt, sizeof(pkt), 5u, 15u, &plen) == LIUQIN_PMIC_OK);
    assert(qcom_glink_smem_send(g_apps, ch_pmic_apps, pkt, plen) == QCOM_GLINK_OK);
    pump_pair(g_apps, &ipcc_apps, g_adsp, &ipcc_adsp);

    LiuqinPowerSourceSnapshot snap;
    assert(liuqin_pmic_build_snapshot(&apps_ctx.pmic, &snap) == LIUQIN_PMIC_OK);
    assert(snap.present && snap.external_connected && snap.is_charging);
    assert(snap.soc_pct == 85u && snap.voltage_mv == 4210u && snap.current_ma == 1850);
    assert(snap.temp_valid && snap.temp_deci_c == 315);
    assert(snap.adapter_watts == 67u && snap.adapter_family_code == LIUQIN_IOPS_FAMILY_USBC_BRICK);
    assert(snap.chg_ctrl_level == 5u);

    /* Full AudioReach SPF graph lifecycle over GLINK SMEM:
     * OPEN -> CONFIGURE -> MEM_MAP -> PREPARE -> START -> DATA_WRITE -> STOP -> MEM_UNMAP -> CLOSE */
    glen = liuqin_spf_build_open(&apps_ctx.spf, pkt, sizeof(pkt));
    assert(glen > 0 && qcom_glink_smem_send(g_apps, ch_audio_apps, pkt, (size_t)glen) == QCOM_GLINK_OK);
    pump_pair(g_apps, &ipcc_apps, g_adsp, &ipcc_adsp);
    assert(apps_ctx.spf.state == LIUQIN_SPF_OPENED);

    glen = liuqin_spf_build_configure(&apps_ctx.spf, pkt, sizeof(pkt));
    assert(glen > 0 && qcom_glink_smem_send(g_apps, ch_audio_apps, pkt, (size_t)glen) == QCOM_GLINK_OK);
    pump_pair(g_apps, &ipcc_apps, g_adsp, &ipcc_adsp);
    assert(apps_ctx.spf.configured);

    glen = liuqin_spf_build_mem_map(&apps_ctx.spf, 0xF8000000ULL, 0x10000u, pkt, sizeof(pkt));
    assert(glen > 0 && qcom_glink_smem_send(g_apps, ch_audio_apps, pkt, (size_t)glen) == QCOM_GLINK_OK);
    pump_pair(g_apps, &ipcc_apps, g_adsp, &ipcc_adsp);
    assert(apps_ctx.spf.mem_handle == 0xCAFE0001u);

    glen = liuqin_spf_build_prepare(&apps_ctx.spf, pkt, sizeof(pkt));
    assert(glen > 0 && qcom_glink_smem_send(g_apps, ch_audio_apps, pkt, (size_t)glen) == QCOM_GLINK_OK);
    pump_pair(g_apps, &ipcc_apps, g_adsp, &ipcc_adsp);
    assert(apps_ctx.spf.state == LIUQIN_SPF_PREPARED);

    glen = liuqin_spf_build_start(&apps_ctx.spf, pkt, sizeof(pkt));
    assert(glen > 0 && qcom_glink_smem_send(g_apps, ch_audio_apps, pkt, (size_t)glen) == QCOM_GLINK_OK);
    pump_pair(g_apps, &ipcc_apps, g_adsp, &ipcc_adsp);
    assert(apps_ctx.spf.state == LIUQIN_SPF_RUNNING);

    glen = liuqin_spf_build_data_write(&apps_ctx.spf, 0u, 1920u, pkt, sizeof(pkt));
    assert(glen > 0 && qcom_glink_smem_send(g_apps, ch_audio_apps, pkt, (size_t)glen) == QCOM_GLINK_OK);
    pump_pair(g_apps, &ipcc_apps, g_adsp, &ipcc_adsp);
    assert(srv.spf_data_writes == 1u && apps_ctx.write_dones == 1u);

    glen = liuqin_spf_build_stop(&apps_ctx.spf, pkt, sizeof(pkt));
    assert(glen > 0 && qcom_glink_smem_send(g_apps, ch_audio_apps, pkt, (size_t)glen) == QCOM_GLINK_OK);
    pump_pair(g_apps, &ipcc_apps, g_adsp, &ipcc_adsp);
    assert(apps_ctx.spf.state == LIUQIN_SPF_STOPPED);

    glen = liuqin_spf_build_mem_unmap(&apps_ctx.spf, pkt, sizeof(pkt));
    assert(glen > 0 && qcom_glink_smem_send(g_apps, ch_audio_apps, pkt, (size_t)glen) == QCOM_GLINK_OK);
    pump_pair(g_apps, &ipcc_apps, g_adsp, &ipcc_adsp);
    assert(apps_ctx.spf.mem_handle == 0u);

    glen = liuqin_spf_build_close(&apps_ctx.spf, pkt, sizeof(pkt));
    assert(glen > 0 && qcom_glink_smem_send(g_apps, ch_audio_apps, pkt, (size_t)glen) == QCOM_GLINK_OK);
    pump_pair(g_apps, &ipcc_apps, g_adsp, &ipcc_adsp);
    assert(apps_ctx.spf.state == LIUQIN_SPF_CLOSED);

    assert(srv.pmic_reqs == 15u && srv.gpr_reqs == 11u);

    free(g_apps);
    free(g_adsp);
    free(img);
    printf("  [PASS] GLINK SMEM dual-channel end-to-end (real PMIC BATTMGR + AudioReach GPR v2)\n");
}

/* =========================================================================
 * 4. Simulated Dual-Bus GENI I2C (i2c15 + i2c17) + 4x CS35L41 Codec Chips
 * ========================================================================= */

#define FAKE_CS35_MAX_REGS 64u

typedef struct {
    uint8_t addr;
    uint32_t reg_addr[FAKE_CS35_MAX_REGS];
    uint32_t reg_val[FAKE_CS35_MAX_REGS];
    uint32_t reg_count;
    uint32_t write_seq_reg[128];
    uint32_t write_seq_val[128];
    uint32_t write_seq_len;
    uint32_t rls_pulses;
} FakeCs35Chip;

typedef struct {
    uint32_t geni_regs[0x1000u / 4u];
    FakeCs35Chip *chips[2];
    uint8_t pending_addr;
    uint8_t tx_bytes[16];
    uint32_t tx_expected;
    uint32_t tx_got;
    uint32_t latched_reg;
    bool has_latched_reg;
    uint32_t rx_word;
    bool rx_valid;
    uint32_t rx_words_avail;
} FakeGeniBus;

static uint32_t fake_cs35_get(const FakeCs35Chip *c, uint32_t reg)
{
    for (uint32_t i = 0u; i < c->reg_count; ++i) {
        if (c->reg_addr[i] == reg) return c->reg_val[i];
    }
    return 0u;
}

static void fake_cs35_set(FakeCs35Chip *c, uint32_t reg, uint32_t val, bool record_log)
{
    if (record_log && c->write_seq_len < 128u) {
        c->write_seq_reg[c->write_seq_len] = reg;
        c->write_seq_val[c->write_seq_len] = val;
        c->write_seq_len++;
    }
    /* W1C semantics on IRQ1_STATUS1..4 when written by driver. */
    if (record_log && (reg == CS35L41_BUS_REG_IRQ1_STATUS1 ||
                       reg == CS35L41_BUS_REG_IRQ1_STATUS2 ||
                       reg == CS35L41_BUS_REG_IRQ1_STATUS3 ||
                       reg == CS35L41_BUS_REG_IRQ1_STATUS4)) {
        for (uint32_t i = 0u; i < c->reg_count; ++i) {
            if (c->reg_addr[i] == reg) {
                c->reg_val[i] &= ~val;
                return;
            }
        }
        return;
    }
    if (record_log && reg == CS35L41_BUS_REG_PROTECT_REL_ERR_IGN && val != 0u) {
        c->rls_pulses++;
    }
    for (uint32_t i = 0u; i < c->reg_count; ++i) {
        if (c->reg_addr[i] == reg) {
            c->reg_val[i] = val;
            return;
        }
    }
    assert(c->reg_count < FAKE_CS35_MAX_REGS);
    c->reg_addr[c->reg_count] = reg;
    c->reg_val[c->reg_count] = val;
    c->reg_count++;
}

static FakeCs35Chip *bus_find_chip(FakeGeniBus *b, uint8_t addr)
{
    for (unsigned i = 0u; i < 2u; ++i) {
        if (b->chips[i] && b->chips[i]->addr == addr) return b->chips[i];
    }
    return NULL;
}

static uint32_t fake_geni_rd(void *ctx, uint32_t off)
{
    FakeGeniBus *b = (FakeGeniBus *)ctx;
    assert(off < 0x1000u && (off & 3u) == 0u);
    if (off == GENI_RX_FIFO_STATUS) return b->rx_words_avail;
    if (off == GENI_RX_FIFO) {
        assert(b->rx_words_avail > 0u);
        b->rx_words_avail--;
        return b->rx_word;
    }
    if (off == GENI_TX_FIFO_STATUS) return 0u;
    return b->geni_regs[off / 4u];
}

static void fake_geni_wr(void *ctx, uint32_t off, uint32_t val)
{
    FakeGeniBus *b = (FakeGeniBus *)ctx;
    assert(off < 0x1000u && (off & 3u) == 0u);

    if (off == GENI_M_IRQ_CLEAR) {
        b->geni_regs[GENI_M_IRQ_STATUS / 4u] &= ~val;
        return;
    }
    if (off == GENI_M_CMD0) {
        const uint32_t op = (val >> 27) & 0x1Fu;
        const uint8_t addr = (uint8_t)((val >> 9) & 0x7Fu);
        FakeCs35Chip *chip = bus_find_chip(b, addr);
        b->pending_addr = addr;

        if (!chip) {
            b->geni_regs[GENI_M_IRQ_STATUS / 4u] |= GENI_M_GP_IRQ | GENI_M_CMD_DONE;
            return;
        }
        if (op == GENI_OP_WRITE) {
            b->tx_expected = b->geni_regs[GENI_TX_LEN / 4u];
            b->tx_got = 0u;
            b->geni_regs[GENI_M_IRQ_STATUS / 4u] |= GENI_M_TX_WATERMARK;
        } else if (op == GENI_OP_READ) {
            assert(b->has_latched_reg && b->geni_regs[GENI_RX_LEN / 4u] == 4u);
            const uint32_t rv = fake_cs35_get(chip, b->latched_reg);
            uint8_t be[4];
            liuqin_cs35l41_put_be32(be, rv);
            /* Pack wire bytes into GENI RX FIFO word: wire byte 0 in bits [7:0]. */
            b->rx_word = (uint32_t)be[0] |
                         ((uint32_t)be[1] << 8) |
                         ((uint32_t)be[2] << 16) |
                         ((uint32_t)be[3] << 24);
            b->rx_words_avail = 1u;
            b->has_latched_reg = false;
            b->geni_regs[GENI_M_IRQ_STATUS / 4u] |= GENI_M_CMD_DONE;
        }
        return;
    }
    if (off == GENI_TX_FIFO) {
        for (unsigned k = 0u; k < 4u && b->tx_got < b->tx_expected; ++k) {
            b->tx_bytes[b->tx_got++] = (uint8_t)((val >> (8u * k)) & 0xFFu);
        }
        if (b->tx_got >= b->tx_expected) {
            FakeCs35Chip *chip = bus_find_chip(b, b->pending_addr);
            assert(chip != NULL);
            if (b->tx_expected == 4u) {
                b->latched_reg = liuqin_cs35l41_get_be32(b->tx_bytes);
                b->has_latched_reg = true;
            } else if (b->tx_expected == 8u) {
                const uint32_t reg = liuqin_cs35l41_get_be32(b->tx_bytes);
                const uint32_t dat = liuqin_cs35l41_get_be32(b->tx_bytes + 4u);
                fake_cs35_set(chip, reg, dat, true);
            }
            b->geni_regs[GENI_M_IRQ_STATUS / 4u] |= GENI_M_CMD_DONE;
        }
        return;
    }
    b->geni_regs[off / 4u] = val;
}

static void init_fake_geni(FakeGeniBus *b, FakeCs35Chip *c0, FakeCs35Chip *c1)
{
    memset(b, 0, sizeof(*b));
    b->chips[0] = c0;
    b->chips[1] = c1;
    b->geni_regs[GENI_FW_REVISION / 4u] = (GENI_PROTO_I2C << 8);
    b->geni_regs[GENI_CLK_CFG / 4u] = (2u << 4) | 1u;
    b->geni_regs[GENI_SCL_COUNTERS / 4u] = (5u << 20) | (11u << 10) | 22u;
    b->geni_regs[GENI_HW_PARAM_0 / 4u] = (16u << 16);
    b->geni_regs[GENI_HW_PARAM_1 / 4u] = (16u << 16);
}

static void init_fake_cs35(FakeCs35Chip *c, uint8_t addr)
{
    memset(c, 0, sizeof(*c));
    c->addr = addr;
    fake_cs35_set(c, CS35L41_BUS_REG_DEVID, CS35L41_BUS_CHIP_ID, false);
    fake_cs35_set(c, CS35L41_BUS_REG_REVID, 0x000000B2u, false);
    fake_cs35_set(c, CS35L41_BUS_REG_IRQ1_RAW_STATUS4, CS35L41_BUS_IRQ4_OTP_BOOT_DONE, false);
    fake_cs35_set(c, CS35L41_BUS_REG_GPIO2_CTRL1, CS35L41_BUS_GPIO_DIR_MASK, false);
}

static void build_valid_cal_blob(uint8_t out[LIUQIN_CS35L41_CAL_BIN_BYTES])
{
    memset(out, 0, LIUQIN_CS35L41_CAL_BIN_BYTES);
    wr_le32(out + 0u, LIUQIN_CS35L41_CAL_MAGIC);
    wr_le16(out + 4u, LIUQIN_CS35L41_CAL_VERSION);
    wr_le16(out + 6u, LIUQIN_CS35L41_AMP_COUNT);
    const uint16_t r0s[4] = { 7150u, 7220u, 7080u, 7310u };
    for (unsigned i = 0u; i < 4u; ++i) {
        uint8_t *e = out + 8u + (i * 8u);
        wr_le16(e + 0u, r0s[i]);
        wr_le16(e + 2u, 25u);
        wr_le16(e + 4u, 1u);
        wr_le16(e + 6u, (uint16_t)(r0s[i] + 25u + 1u));
    }
    wr_le32(out + 40u, liuqin_cs35l41_fnv1a32(out, 40u));
}

static void test_dual_bus_4x_cs35l41_codec(void)
{
    FakeCs35Chip chips[4];
    init_fake_cs35(&chips[LIUQIN_AMP_TL], 0x43u); /* i2c15 */
    init_fake_cs35(&chips[LIUQIN_AMP_TR], 0x40u); /* i2c15 */
    init_fake_cs35(&chips[LIUQIN_AMP_BR], 0x40u); /* i2c17 (same 0x40 addr, separate bus!) */
    init_fake_cs35(&chips[LIUQIN_AMP_BL], 0x41u); /* i2c17 */

    FakeGeniBus bus15, bus17;
    init_fake_geni(&bus15, &chips[LIUQIN_AMP_TL], &chips[LIUQIN_AMP_TR]);
    init_fake_geni(&bus17, &chips[LIUQIN_AMP_BR], &chips[LIUQIN_AMP_BL]);

    const GeniIo io15 = { fake_geni_rd, fake_geni_wr, &bus15 };
    const GeniIo io17 = { fake_geni_rd, fake_geni_wr, &bus17 };

    LiuqinCs35l41Bus codec;
    assert(liuqin_cs35l41_bus_init(&codec, &io15, &io17, NULL, NULL) == LIUQIN_CS35L41_BUS_OK);
    codec.otp_poll_limit = 4u;

    /* Probe failure checks: missing OTP_BOOT_DONE, OTP_BOOT_ERR, bad DEVID. */
    fake_cs35_set(&chips[LIUQIN_AMP_BL], CS35L41_BUS_REG_IRQ1_RAW_STATUS4, 0u, false);
    assert(liuqin_cs35l41_bus_probe_amp(&codec, LIUQIN_AMP_BL) == LIUQIN_CS35L41_BUS_ERR_OTP_TIMEOUT);
    fake_cs35_set(&chips[LIUQIN_AMP_BL], CS35L41_BUS_REG_IRQ1_RAW_STATUS4, CS35L41_BUS_IRQ4_OTP_BOOT_DONE, false);

    fake_cs35_set(&chips[LIUQIN_AMP_BL], CS35L41_BUS_REG_IRQ1_STATUS3, CS35L41_BUS_IRQ3_OTP_BOOT_ERR, false);
    assert(liuqin_cs35l41_bus_probe_amp(&codec, LIUQIN_AMP_BL) == LIUQIN_CS35L41_BUS_ERR_OTP_ERR);
    fake_cs35_set(&chips[LIUQIN_AMP_BL], CS35L41_BUS_REG_IRQ1_STATUS3, 0u, false);

    fake_cs35_set(&chips[LIUQIN_AMP_TR], CS35L41_BUS_REG_DEVID, 0x00012345u, false);
    assert(liuqin_cs35l41_bus_probe_amp(&codec, LIUQIN_AMP_TR) == LIUQIN_CS35L41_BUS_ERR_BAD_DEVID);
    fake_cs35_set(&chips[LIUQIN_AMP_TR], CS35L41_BUS_REG_DEVID, CS35L41_BUS_CHIP_ID, false);

    /* Full 4-amp probe + configure across both i2c15 and i2c17. */
    assert(liuqin_cs35l41_bus_probe_all(&codec) == LIUQIN_CS35L41_BUS_OK);
    for (uint32_t i = 0u; i < 4u; ++i) {
        assert(codec.hw[i].probed && codec.hw[i].devid == 0x00035A40u);
    }

    /* Request analog gain 20 (20.5 dB) while uncalibrated -> must be clamped to 14 (14.5 dB). */
    assert(liuqin_cs35l41_bus_configure_all(&codec, 20u) == LIUQIN_CS35L41_BUS_OK);
    for (uint32_t i = 0u; i < 4u; ++i) {
        assert(codec.hw[i].configured);
        /* Verify boost 4000 mA / 1000 nH / 15 uF */
        assert(fake_cs35_get(&chips[i], CS35L41_BUS_REG_BSTCVRT_PEAK_CUR) == 0x40u);
        assert(fake_cs35_get(&chips[i], CS35L41_BUS_REG_BSTCVRT_COEFF) == 0x2424u);
        assert(fake_cs35_get(&chips[i], CS35L41_BUS_REG_BSTCVRT_SLOPE_LBST) == 0x7500u);
        assert(fake_cs35_get(&chips[i], CS35L41_BUS_REG_BSTCVRT_VCTRL2) == 0x01u);
        assert((fake_cs35_get(&chips[i], CS35L41_BUS_REG_PWR_CTRL2) & CS35L41_PWR_CTRL2_BST_EN_MASK) ==
               CS35L41_PWR_CTRL2_BST_EN_INTERNAL);
        /* Verify clocks 48 kHz + 6.144 MHz SCLK PLL */
        assert(fake_cs35_get(&chips[i], CS35L41_BUS_REG_GLOBAL_CLK_CTRL) == 0x03u);
        assert(fake_cs35_get(&chips[i], CS35L41_BUS_REG_PLL_CLK_CTRL) == ((0x28u << 5) | 0x10u));
        assert(fake_cs35_get(&chips[i], CS35L41_BUS_REG_TST_FS_MON0) == (16u | (24u << 12)));
        /* Verify TERTIARY_TDM_RX_0 DSP_A 4x32-bit, 24-bit WL, independent slot 0..3 */
        assert(fake_cs35_get(&chips[i], CS35L41_BUS_REG_SP_FORMAT) == (32u << 24));
        assert(fake_cs35_get(&chips[i], CS35L41_BUS_REG_SP_RX_WL) == 24u);
        assert(fake_cs35_get(&chips[i], CS35L41_BUS_REG_SP_FRAME_RX_SLOT) == i);
        assert(fake_cs35_get(&chips[i], CS35L41_BUS_REG_SP_HIZ_CTRL) == 3u);
        assert(fake_cs35_get(&chips[i], CS35L41_BUS_REG_DAC_PCM1_SRC) == 0x08u);
        /* Verify GPIO2 push-pull active-low INTB */
        assert((fake_cs35_get(&chips[i], CS35L41_BUS_REG_GPIO2_CTRL1) & CS35L41_BUS_GPIO_DIR_MASK) == 0u);
        assert(((fake_cs35_get(&chips[i], CS35L41_BUS_REG_GPIO_PAD_CONTROL) >> 24) & 7u) == 4u);
        /* Verify clamped uncalibrated analog gain (14) & initial MUTE */
        assert(((fake_cs35_get(&chips[i], CS35L41_BUS_REG_AMP_GAIN_CTRL) >> 5) & 0x1Fu) == 14u);
        bool muted = false;
        (void)liuqin_cs35l41_decode_dig_vol_mdb(fake_cs35_get(&chips[i], CS35L41_BUS_REG_AMP_DIG_VOL_CTRL), &muted);
        assert(muted);
    }

    /* Verify TR (i2c15@0x40) and BR (i2c17@0x40) are distinct chips on independent buses! */
    assert(fake_cs35_get(&chips[LIUQIN_AMP_TR], CS35L41_BUS_REG_SP_FRAME_RX_SLOT) == 1u);
    assert(fake_cs35_get(&chips[LIUQIN_AMP_BR], CS35L41_BUS_REG_SP_FRAME_RX_SLOT) == 2u);

    /* HARD SAFETY INTERLOCK: raw register writes > ceiling MUST be refused! */
    const uint32_t pos_6db_raw = (0x030u << 3) | 6u;  /* +6.0 dB forbidden! */
    const uint32_t zero_db_raw = (0x000u << 3) | 6u;  /*  0.0 dB forbidden while uncalibrated! */
    assert(liuqin_cs35l41_bus_reg_write(&codec, LIUQIN_AMP_TL, CS35L41_BUS_REG_AMP_DIG_VOL_CTRL, pos_6db_raw) ==
           LIUQIN_CS35L41_BUS_ERR_UNSAFE_GAIN);
    assert(liuqin_cs35l41_bus_reg_write(&codec, LIUQIN_AMP_TL, CS35L41_BUS_REG_AMP_DIG_VOL_CTRL, zero_db_raw) ==
           LIUQIN_CS35L41_BUS_ERR_UNSAFE_GAIN);
    assert(liuqin_cs35l41_bus_reg_write(&codec, LIUQIN_AMP_TL, CS35L41_BUS_REG_AMP_GAIN_CTRL, 18u << 5) ==
           LIUQIN_CS35L41_BUS_ERR_UNSAFE_GAIN);
    assert(codec.unsafe_gain_rejects == 3u);

    /* Pop-free unmute while uncalibrated requesting +3.0 dB -> clamped to -6.0 dB! */
    chips[LIUQIN_AMP_TL].write_seq_len = 0u;
    assert(liuqin_cs35l41_bus_unmute_all(&codec, 3000) == LIUQIN_CS35L41_BUS_OK);
    assert(codec.quad.applied_dig_mdb == -6000 && !codec.quad.muted && codec.quad.powered);
    for (uint32_t i = 0u; i < 4u; ++i) {
        bool m = true;
        const int32_t mdb = liuqin_cs35l41_decode_dig_vol_mdb(
            fake_cs35_get(&chips[i], CS35L41_BUS_REG_AMP_DIG_VOL_CTRL), &m);
        assert(!m && mdb == -6000);
        assert((fake_cs35_get(&chips[i], CS35L41_BUS_REG_PWR_CTRL1) & CS35L41_PWR_CTRL1_GLOBAL_EN) != 0u);
        assert((fake_cs35_get(&chips[i], CS35L41_BUS_REG_PWR_CTRL2) & CS35L41_PWR_CTRL2_AMP_EN) != 0u);
    }
    /* Verify pop-free unmute order on TL: first write is MUTE, before PWR_CTRL1 GLOBAL_EN, before final vol. */
    assert(chips[LIUQIN_AMP_TL].write_seq_reg[0] == CS35L41_BUS_REG_AMP_DIG_VOL_CTRL);
    assert(chips[LIUQIN_AMP_TL].write_seq_reg[chips[LIUQIN_AMP_TL].write_seq_len - 1u] == CS35L41_BUS_REG_AMP_DIG_VOL_CTRL);

    /* Load valid factory calibration -> allows up to 0.0 dB (never > 0.0 dB) and analog up to 18. */
    uint8_t cal_blob[LIUQIN_CS35L41_CAL_BIN_BYTES];
    build_valid_cal_blob(cal_blob);
    assert(liuqin_cs35l41_bus_load_calibration(&codec, cal_blob, sizeof(cal_blob)) == LIUQIN_CS35L41_BUS_OK);
    assert(liuqin_cs35l41_bus_set_volume_mdb(&codec, 6000, false) == LIUQIN_CS35L41_BUS_OK);
    assert(codec.quad.applied_dig_mdb == 0);
    assert(liuqin_cs35l41_bus_reg_write(&codec, LIUQIN_AMP_TL, CS35L41_BUS_REG_AMP_DIG_VOL_CTRL, pos_6db_raw) ==
           LIUQIN_CS35L41_BUS_ERR_UNSAFE_GAIN);
    assert(liuqin_cs35l41_bus_reg_write(&codec, LIUQIN_AMP_TL, CS35L41_BUS_REG_AMP_GAIN_CTRL, 18u << 5) ==
           LIUQIN_CS35L41_BUS_OK);
    assert(liuqin_cs35l41_bus_reg_write(&codec, LIUQIN_AMP_TL, CS35L41_BUS_REG_AMP_GAIN_CTRL, 19u << 5) ==
           LIUQIN_CS35L41_BUS_ERR_UNSAFE_GAIN);

    /* Pop-free mute sequence */
    assert(liuqin_cs35l41_bus_mute_all(&codec) == LIUQIN_CS35L41_BUS_OK);
    assert(codec.quad.muted && !codec.quad.powered);
    for (uint32_t i = 0u; i < 4u; ++i) {
        assert((fake_cs35_get(&chips[i], CS35L41_BUS_REG_PWR_CTRL1) & CS35L41_PWR_CTRL1_GLOBAL_EN) == 0u);
        assert((fake_cs35_get(&chips[i], CS35L41_BUS_REG_PWR_CTRL2) & CS35L41_PWR_CTRL2_AMP_EN) == 0u);
    }

    /* Re-unmute, then inject AMP_SHORT_ERR on BR (i2c17@0x40) -> immediate emergency mute ALL 4 amps! */
    assert(liuqin_cs35l41_bus_unmute_all(&codec, -3000) == LIUQIN_CS35L41_BUS_OK);
    fake_cs35_set(&chips[LIUQIN_AMP_BR], CS35L41_BUS_REG_IRQ1_STATUS1, CS35L41_BUS_IRQ1_AMP_SHORT_ERR, false);

    LiuqinCs35l41IrqReport rep;
    assert(liuqin_cs35l41_bus_handle_irq(&codec, LIUQIN_AMP_BR, &rep) == LIUQIN_CS35L41_BUS_OK);
    assert(rep.critical_fault && rep.emergency_muted);
    assert((rep.fault_flags & CS35L41_BUS_IRQ1_AMP_SHORT_ERR) != 0u);
    assert(chips[LIUQIN_AMP_BR].rls_pulses == 1u);
    assert(fake_cs35_get(&chips[LIUQIN_AMP_BR], CS35L41_BUS_REG_IRQ1_STATUS1) == 0u);
    assert(codec.quad.thermal_fault_muted && codec.quad.muted && !codec.quad.powered);
    for (uint32_t i = 0u; i < 4u; ++i) {
        const uint32_t v = fake_cs35_get(&chips[i], CS35L41_BUS_REG_AMP_DIG_VOL_CTRL);
        assert(v == (CS35L41_DIG_VOL_PCM_MUTE_RAW << CS35L41_DIG_VOL_PCM_SHIFT)); /* instant zero-ramp MUTE */
        assert(fake_cs35_get(&chips[i], CS35L41_BUS_REG_PWR_CTRL1) == 0u);
        assert(fake_cs35_get(&chips[i], CS35L41_BUS_REG_PWR_CTRL2) == 0u);
    }

    /* Fault lock must refuse unmute and raw unmuted digital volume writes! */
    assert(liuqin_cs35l41_bus_unmute_all(&codec, -12000) == LIUQIN_CS35L41_BUS_ERR_FAULT_LOCKED);
    assert(liuqin_cs35l41_bus_reg_write(&codec, LIUQIN_AMP_TL, CS35L41_BUS_REG_AMP_DIG_VOL_CTRL,
                                        liuqin_cs35l41_encode_dig_vol_reg(-12000, 6u, false)) ==
           LIUQIN_CS35L41_BUS_ERR_FAULT_LOCKED);

    /* Clear faults, unmute, then test TEMP_ERR (bit 17) IRQ emergency mute + thermal 96 C shutdown! */
    assert(liuqin_cs35l41_bus_clear_faults(&codec) == LIUQIN_CS35L41_BUS_OK);
    assert(liuqin_cs35l41_bus_unmute_all(&codec, -6000) == LIUQIN_CS35L41_BUS_OK);
    fake_cs35_set(&chips[LIUQIN_AMP_TL], CS35L41_BUS_REG_IRQ1_STATUS1,
                  CS35L41_BUS_IRQ1_TEMP_ERR | CS35L41_BUS_IRQ1_BST_OVP_ERR, false);
    assert(liuqin_cs35l41_bus_handle_irq(&codec, LIUQIN_AMP_TL, &rep) == LIUQIN_CS35L41_BUS_OK);
    assert(rep.critical_fault && rep.emergency_muted && codec.quad.thermal_fault_muted);

    assert(liuqin_cs35l41_bus_clear_faults(&codec) == LIUQIN_CS35L41_BUS_OK);
    assert(liuqin_cs35l41_bus_unmute_all(&codec, -6000) == LIUQIN_CS35L41_BUS_OK);
    assert(liuqin_cs35l41_bus_update_temperature_mc(&codec, 96000) == LIUQIN_CS35L41_BUS_OK);
    assert(codec.quad.thermal_fault_muted && codec.quad.muted && !codec.quad.powered);

    printf("  [PASS] Dual-bus GENI I2C (i2c15/i2c17) 4x CS35L41 probe, boost/TDM, safety & IRQ mute\n");
}

int main(void)
{
    printf("Running SM8475 Phase 2 Bus Layer C11 ASAN/UBSAN suite...\n");
    test_ipcc_mmio();
    test_smem_v12_and_malformed();
    test_glink_smem_wraparound_and_protocol();
    test_glink_smem_real_pmic_and_audioreach();
    test_dual_bus_4x_cs35l41_codec();
    printf("ALL C11 BUS TESTS PASSED.\n");
    return 0;
}
'''

CPP17_TEST_SRC = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern "C" {
#include "QcomIpcc.h"
#include "QcomSmem.h"
#include "QcomGlinkSmem.h"
#include "GeniI2c.h"
#include "LiuqinCs35l41Bus.h"
#include "LiuqinAudioReach.h"
#include "LiuqinPmicGlink.h"
}

struct LiuqinAudioBusHostShell {
    QcomIpcc ipcc;
    QcomSmemRegion smem;
    QcomSmemGlinkXprt glinkXprt;
    QcomGlinkIpccKick ipccKick;
    QcomGlinkSmem glink;
    LiuqinCs35l41Bus cs35Bus;
    LiuqinSpfStream gprStream;
    LiuqinPmicBatteryState pmicState;
    int gprChannel;
    int pmicChannel;
    uint32_t gprRxCount;
    uint32_t pmicRxCount;
    int lastGprRc;
    int lastPmicRc;
};

extern "C" int liuqin_audio_bus_host_init(
    LiuqinAudioBusHostShell *sh,
    const QcomIpccIo *ipcc_io,
    void *smem_buf,
    size_t smem_size,
    const GeniIo *i2c15_io,
    const GeniIo *i2c17_io
);
extern "C" int liuqin_audio_bus_host_poll(LiuqinAudioBusHostShell *sh);

namespace {

void wr_le16(uint8_t *p, uint16_t v) { p[0] = uint8_t(v & 0xFFu); p[1] = uint8_t(v >> 8); }
void wr_le32(uint8_t *p, uint32_t v) {
    p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); p[2] = uint8_t(v >> 16); p[3] = uint8_t(v >> 24);
}

struct FakeIpccPair {
    uint32_t cfg = 0u;
    uint32_t pending = QCOM_IPCC_NO_PENDING_IRQ;
    FakeIpccPair *peer = nullptr;
    uint16_t self_cid = 0u;
};

uint32_t ipcc_rd(void *ctx, uint32_t off) {
    auto *p = reinterpret_cast<FakeIpccPair *>(ctx);
    if (off == QCOM_IPCC_REG_CONFIG) return p->cfg;
    if (off == QCOM_IPCC_REG_RECV_ID) return p->pending;
    return 0u;
}
void ipcc_wr(void *ctx, uint32_t off, uint32_t val) {
    auto *p = reinterpret_cast<FakeIpccPair *>(ctx);
    if (off == QCOM_IPCC_REG_CONFIG) p->cfg = val;
    else if (off == QCOM_IPCC_REG_SEND_ID && p->peer) {
        p->peer->pending = qcom_ipcc_encode_id(p->self_cid, qcom_ipcc_decode_signal(val));
    } else if (off == QCOM_IPCC_REG_RECV_SIGNAL_CLEAR && p->pending == val) {
        p->pending = QCOM_IPCC_NO_PENDING_IRQ;
    }
}

struct MiniCs35 {
    uint8_t addr = 0u;
    uint32_t regs_k[32] = {};
    uint32_t regs_v[32] = {};
    uint32_t n = 0u;
    uint32_t get(uint32_t k) const {
        for (uint32_t i = 0u; i < n; ++i) if (regs_k[i] == k) return regs_v[i];
        return 0u;
    }
    void set(uint32_t k, uint32_t v) {
        for (uint32_t i = 0u; i < n; ++i) if (regs_k[i] == k) { regs_v[i] = v; return; }
        assert(n < 32u);
        regs_k[n] = k; regs_v[n] = v; n++;
    }
};

struct MiniGeni {
    uint32_t r[0x1000u / 4u] = {};
    MiniCs35 *c[2] = {};
    uint8_t cur_addr = 0u;
    uint8_t tx[8] = {};
    uint32_t tx_exp = 0u, tx_got = 0u, latched = 0u, rx_w = 0u, rx_cnt = 0u;

    MiniCs35 *find(uint8_t a) {
        if (c[0] && c[0]->addr == a) return c[0];
        if (c[1] && c[1]->addr == a) return c[1];
        return nullptr;
    }
};

uint32_t geni_rd(void *ctx, uint32_t off) {
    auto *g = reinterpret_cast<MiniGeni *>(ctx);
    if (off == GENI_RX_FIFO_STATUS) return g->rx_cnt;
    if (off == GENI_RX_FIFO) { g->rx_cnt--; return g->rx_w; }
    if (off == GENI_TX_FIFO_STATUS) return 0u;
    return g->r[off / 4u];
}

void geni_wr(void *ctx, uint32_t off, uint32_t val) {
    auto *g = reinterpret_cast<MiniGeni *>(ctx);
    if (off == GENI_M_IRQ_CLEAR) { g->r[GENI_M_IRQ_STATUS / 4u] &= ~val; return; }
    if (off == GENI_M_CMD0) {
        const uint32_t op = (val >> 27) & 0x1Fu;
        g->cur_addr = uint8_t((val >> 9) & 0x7Fu);
        MiniCs35 *ch = g->find(g->cur_addr);
        if (!ch) { g->r[GENI_M_IRQ_STATUS / 4u] |= GENI_M_GP_IRQ | GENI_M_CMD_DONE; return; }
        if (op == GENI_OP_WRITE) {
            g->tx_exp = g->r[GENI_TX_LEN / 4u];
            g->tx_got = 0u;
            g->r[GENI_M_IRQ_STATUS / 4u] |= GENI_M_TX_WATERMARK;
        } else if (op == GENI_OP_READ) {
            uint8_t be[4];
            liuqin_cs35l41_put_be32(be, ch->get(g->latched));
            g->rx_w = uint32_t(be[0]) | (uint32_t(be[1]) << 8) | (uint32_t(be[2]) << 16) | (uint32_t(be[3]) << 24);
            g->rx_cnt = 1u;
            g->r[GENI_M_IRQ_STATUS / 4u] |= GENI_M_CMD_DONE;
        }
        return;
    }
    if (off == GENI_TX_FIFO) {
        for (unsigned k = 0u; k < 4u && g->tx_got < g->tx_exp; ++k) {
            g->tx[g->tx_got++] = uint8_t((val >> (8u * k)) & 0xFFu);
        }
        if (g->tx_got >= g->tx_exp) {
            MiniCs35 *ch = g->find(g->cur_addr);
            if (g->tx_exp == 4u) g->latched = liuqin_cs35l41_get_be32(g->tx);
            else if (g->tx_exp == 8u) ch->set(liuqin_cs35l41_get_be32(g->tx), liuqin_cs35l41_get_be32(g->tx + 4u));
            g->r[GENI_M_IRQ_STATUS / 4u] |= GENI_M_CMD_DONE;
        }
        return;
    }
    g->r[off / 4u] = val;
}

void init_smem_for_cpp(uint8_t *buf, size_t sz) {
    memset(buf, 0, sz);
    wr_le32(buf + QCOM_SMEM_HDR_VERSION_OFF + 7u * 4u, QCOM_SMEM_GLOBAL_PART_VERSION << 16);
    wr_le32(buf + QCOM_SMEM_HDR_INITIALIZED_OFF, 1u);
    uint8_t *pt = buf + sz - QCOM_SMEM_PTABLE_SIZE;
    wr_le32(pt + 0u, QCOM_SMEM_PTABLE_MAGIC_LE);
    wr_le32(pt + 4u, 1u);
    wr_le32(pt + 8u, 1u);
    uint8_t *e = pt + QCOM_SMEM_PTABLE_HDR_BYTES;
    wr_le32(e + 0u, 0x2000u);
    wr_le32(e + 4u, 0xA000u);
    wr_le16(e + 12u, QCOM_SMEM_HOST_APPS);
    wr_le16(e + 14u, QCOM_SMEM_HOST_ADSP);
    wr_le32(e + 16u, 64u);
    uint8_t *ph = buf + 0x2000u;
    wr_le32(ph + 0u, QCOM_SMEM_PART_MAGIC_LE);
    wr_le16(ph + 4u, QCOM_SMEM_HOST_APPS);
    wr_le16(ph + 6u, QCOM_SMEM_HOST_ADSP);
    wr_le32(ph + 8u, 0xA000u);
    wr_le32(ph + 12u, QCOM_SMEM_PART_HDR_BYTES);
    wr_le32(ph + 16u, 0xA000u);
}

void peer_evt(void *ctx, QcomGlinkEventKind kind, int handle, const char *name, uint32_t) {
    auto *g = reinterpret_cast<QcomGlinkSmem *>(ctx);
    if (kind == QCOM_GLINK_EVT_REMOTE_OPEN && name) {
        int h = -1;
        (void)qcom_glink_smem_open_channel(g, name, nullptr, nullptr, &h);
    } else if (kind == QCOM_GLINK_EVT_CHANNEL_OPEN && handle >= 0) {
        (void)qcom_glink_smem_queue_rx_intent(g, handle, 1024u, true, nullptr);
    }
}

} // namespace

int main()
{
    printf("Running SM8475 Phase 2 Bus Glue C++17 ASAN/UBSAN test...\n");

    const size_t smem_sz = 65536u;
    auto *smem_buf = reinterpret_cast<uint8_t *>(calloc(1u, smem_sz));
    assert(smem_buf != nullptr);
    init_smem_for_cpp(smem_buf, smem_sz);

    QcomSmemRegion smem{};
    QcomSmemPartition part{};
    assert(qcom_smem_init(&smem, smem_buf, smem_sz, QCOM_SMEM_SM8475_PHYS_BASE) == QCOM_SMEM_OK);
    assert(qcom_smem_find_partition(&smem, QCOM_SMEM_HOST_APPS, QCOM_SMEM_HOST_ADSP, &part) == QCOM_SMEM_OK);
    assert(qcom_smem_alloc_item(&part, 478u, 32u, nullptr) == QCOM_SMEM_OK);
    assert(qcom_smem_alloc_item(&part, 479u, 16384u, nullptr) == QCOM_SMEM_OK);
    assert(qcom_smem_alloc_item(&part, 480u, 16384u, nullptr) == QCOM_SMEM_OK);

    FakeIpccPair ip_apps{}, ip_adsp{};
    ip_apps.peer = &ip_adsp; ip_apps.self_cid = QCOM_IPCC_CLIENT_APSS;
    ip_adsp.peer = &ip_apps; ip_adsp.self_cid = QCOM_IPCC_CLIENT_LPASS;
    const QcomIpccIo ip_io_apps = { ipcc_rd, ipcc_wr, &ip_apps };
    const QcomIpccIo ip_io_adsp = { ipcc_rd, ipcc_wr, &ip_adsp };

    MiniCs35 chips[4];
    const uint8_t addrs[4] = { 0x43u, 0x40u, 0x40u, 0x41u };
    for (unsigned i = 0u; i < 4u; ++i) {
        chips[i].addr = addrs[i];
        chips[i].set(CS35L41_BUS_REG_DEVID, CS35L41_BUS_CHIP_ID);
        chips[i].set(CS35L41_BUS_REG_REVID, 0xB2u);
        chips[i].set(CS35L41_BUS_REG_IRQ1_RAW_STATUS4, CS35L41_BUS_IRQ4_OTP_BOOT_DONE);
    }

    MiniGeni g15{}, g17{};
    g15.c[0] = &chips[0]; g15.c[1] = &chips[1];
    g17.c[0] = &chips[2]; g17.c[1] = &chips[3];
    MiniGeni *geni_pair[2] = { &g15, &g17 };
    for (unsigned i = 0u; i < 2u; ++i) {
        MiniGeni *g = geni_pair[i];
        g->r[GENI_FW_REVISION / 4u] = (GENI_PROTO_I2C << 8);
        g->r[GENI_CLK_CFG / 4u] = (2u << 4) | 1u;
        g->r[GENI_SCL_COUNTERS / 4u] = (5u << 20) | (11u << 10) | 22u;
        g->r[GENI_HW_PARAM_0 / 4u] = (16u << 16);
        g->r[GENI_HW_PARAM_1 / 4u] = (16u << 16);
    }
    const GeniIo io15 = { geni_rd, geni_wr, &g15 };
    const GeniIo io17 = { geni_rd, geni_wr, &g17 };

    auto *sh = reinterpret_cast<LiuqinAudioBusHostShell *>(calloc(1u, sizeof(LiuqinAudioBusHostShell)));
    auto *peer = reinterpret_cast<QcomGlinkSmem *>(calloc(1u, sizeof(QcomGlinkSmem)));
    assert(sh && peer);

    assert(liuqin_audio_bus_host_init(sh, &ip_io_apps, smem_buf, smem_sz, &io15, &io17) == 0);

    QcomIpcc adsp_ipcc{};
    assert(qcom_ipcc_init(&adsp_ipcc, &ip_io_adsp, 0u) == QCOM_IPCC_OK);
    QcomGlinkIpccKick adsp_kick = { &adsp_ipcc, QCOM_IPCC_CLIENT_APSS, QCOM_IPCC_MPROC_SIGNAL_GLINK_QMP };
    QcomGlinkSmemConfig pcfg{};
    pcfg.role = QCOM_GLINK_ROLE_REMOTE;
    pcfg.reset_local_ptrs = true;
    pcfg.kick_fn = qcom_glink_smem_ipcc_kick;
    pcfg.kick_ctx = &adsp_kick;
    pcfg.evt_cb = peer_evt;
    pcfg.evt_ctx = peer;
    assert(qcom_glink_smem_init(peer, &sh->glinkXprt, &pcfg) == QCOM_GLINK_OK);
    assert(qcom_glink_smem_start(peer) == QCOM_GLINK_OK);

    for (unsigned r = 0u; r < 12u; ++r) {
        (void)qcom_glink_smem_poll_rx(peer, 32u);
        (void)liuqin_audio_bus_host_poll(sh);
    }
    assert(qcom_glink_smem_is_up(&sh->glink));
    assert(sh->gprChannel >= 0 && qcom_glink_smem_channel_is_open(&sh->glink, sh->gprChannel));
    assert(sh->pmicChannel >= 0 && qcom_glink_smem_channel_is_open(&sh->glink, sh->pmicChannel));

    /* Push an ADSP -> APPS PMIC notification into the C++ glue shell and verify parsing! */
    const int peer_pmic = qcom_glink_smem_find_channel(peer, QCOM_GLINK_CHAN_PMIC_ADSP);
    assert(peer_pmic >= 0);
    uint8_t notif[LIUQIN_PMIC_NOTIF_SIZE];
    assert(liuqin_pmic_encode_hdr(notif, sizeof(notif), LIUQIN_PMIC_GLINK_OWNER_BATTMGR,
                                  LIUQIN_PMIC_GLINK_TYPE_NOTIFY, LIUQIN_BATTMGR_OP_NOTIFICATION) == LIUQIN_PMIC_OK);
    wr_le32(notif + 12u, LIUQIN_BATTMGR_NOTIF_BAT_PROPERTY);
    assert(qcom_glink_smem_send(peer, peer_pmic, notif, sizeof(notif)) == QCOM_GLINK_OK);
    assert(liuqin_audio_bus_host_poll(sh) >= 1);
    assert(sh->pmicRxCount == 1u && sh->lastPmicRc == LIUQIN_PMIC_OK && sh->pmicState.notifications == 1u);

    free(peer);
    free(sh);
    free(smem_buf);
    printf("  [PASS] C++17 LiuqinAudioBusGlue host integration (IPCC+SMEM+GLINK+4xCS35L41)\n");
    return 0;
}
'''


def pick_compiler(candidates: tuple[str, ...]) -> str:
    for name in candidates:
        path = shutil.which(name)
        if path:
            return path
    raise RuntimeError(f'No compiler found among {candidates}')


def run_checked(cmd: list[str], label: str) -> None:
    res = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    if res.returncode != 0:
        print(f'FAIL ({label}): {" ".join(cmd)}', file=sys.stderr)
        print(res.stdout, file=sys.stderr)
        raise SystemExit(res.returncode)
    if res.stdout.strip():
        print(res.stdout.rstrip())


def main() -> int:
    cc = pick_compiler(('cc', 'gcc', 'clang'))
    cxx = pick_compiler(('c++', 'g++', 'clang++'))

    bus_c_sources = [
        str(IPC_DIR / 'QcomIpcc.c'),
        str(IPC_DIR / 'QcomSmem.c'),
        str(IPC_DIR / 'QcomGlinkSmem.c'),
        str(AUDIO_DIR / 'LiuqinCs35l41Bus.c'),
    ]
    c_sources = [
        *bus_c_sources,
        str(GENI_DIR / 'GeniI2c.c'),
        str(AUDIO_DIR / 'LiuqinAudioReach.c'),
        str(POWER_DIR / 'LiuqinPmicGlink.c'),
    ]
    inc_flags = [
        f'-I{IPC_DIR}',
        f'-I{GENI_DIR}',
        f'-I{AUDIO_DIR}',
        f'-I{POWER_DIR}',
    ]
    warn_san = ['-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined', '-g']

    with tempfile.TemporaryDirectory(prefix='liuqin-phase2-bus-') as tmp:
        td = Path(tmp)

        # 1. Pure ISO C11 compilation + ASAN/UBSAN test binary
        c_test = td / 'test_bus_c11.c'
        c_bin = td / 'test_bus_c11'
        c_test.write_text(C11_TEST_SRC, encoding='utf-8')
        run_checked(
            [cc, '-std=c11', *warn_san, *inc_flags, *c_sources, str(c_test), '-o', str(c_bin)],
            'compile-c11',
        )
        run_checked([str(c_bin)], 'run-c11')

        # 2. Compile C11 objects cleanly, then link with C++17 LiuqinAudioBusGlue + harness
        objs: list[str] = []
        for src in c_sources:
            obj = td / (Path(src).stem + '.o')
            run_checked(
                [cc, '-std=c11', *warn_san, *inc_flags, '-c', src, '-o', str(obj)],
                f'compile-obj-{Path(src).name}',
            )
            objs.append(str(obj))

        cpp_test = td / 'test_bus_cpp17.cpp'
        cpp_bin = td / 'test_bus_cpp17'
        cpp_test.write_text(CPP17_TEST_SRC, encoding='utf-8')
        run_checked(
            [
                cxx, '-std=c++17', *warn_san, *inc_flags,
                str(AUDIO_DIR / 'LiuqinAudioBusGlue.cpp'),
                str(cpp_test),
                *objs,
                '-o', str(cpp_bin),
            ],
            'compile-cpp17',
        )
        run_checked([str(cpp_bin)], 'run-cpp17')

        # 3. Verify clang/clang++ strict -Wall -Wextra -Werror compile cleanly across all TUs
        if shutil.which('clang') and shutil.which('clang++'):
            for src in [*c_sources, str(c_test)]:
                out_o = td / ('clang_' + Path(src).stem + '.o')
                run_checked(
                    ['clang', '-std=c11', '-Wall', '-Wextra', '-Werror', *inc_flags, '-c', src, '-o', str(out_o)],
                    f'clang-c11-{Path(src).name}',
                )
            for src in [str(AUDIO_DIR / 'LiuqinAudioBusGlue.cpp'), str(cpp_test)]:
                out_o = td / ('clang_' + Path(src).stem + '.o')
                run_checked(
                    ['clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror', *inc_flags, '-c', src, '-o', str(out_o)],
                    f'clang-cpp17-{Path(src).name}',
                )
            print('  [PASS] clang/clang++ C11 + C++17 -Wall -Wextra -Werror compile verification')

        # 4. Verify zero dynamic allocation symbols in freestanding C11 bus objects
        nm = shutil.which('nm')
        if nm:
            forbidden = {'malloc', 'calloc', 'realloc', 'free'}
            for src in bus_c_sources:
                plain_o = td / ('plain_' + Path(src).stem + '.o')
                run_checked(
                    [cc, '-std=c11', '-Wall', '-Wextra', '-Werror', *inc_flags, '-c', src, '-o', str(plain_o)],
                    f'plain-obj-{Path(src).name}',
                )
                out = subprocess.check_output([nm, '-u', str(plain_o)], text=True)
                for line in out.splitlines():
                    sym = line.strip().split()[-1].lstrip('_') if line.strip() else ''
                    if sym in forbidden:
                        print(f'FAIL: {Path(src).name} references forbidden allocator symbol {sym}', file=sys.stderr)
                        return 1
            print('  [PASS] Zero dynamic-allocation symbols in QcomIpcc/QcomSmem/QcomGlinkSmem/LiuqinCs35l41Bus')

    print('PASS: SM8475 Phase 2 Bus Layer (IPCC + SMEM + GLINK + Dual-Bus 4x CS35L41) 100% verified')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
