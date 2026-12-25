#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline host test suite for Phase 3 Adreno 730.1 TurnipMetal direct-dispatch GPU stack.

Verifies:
  1. Hardware cross-check against boards/liuqin/board.toml, LiuqinGmuVotes.c,
     LiuqinGpuBringup.cpp, LiuqinSmmu4KStreams.c, LiuqinTurnipAbi.h, and
     liuqin_shader_compiler_ipc.h.
  2. C11 ASAN/UBSAN: LiuqinTurnipRing.c + liuqin_shader_compiler_ipc.h
     - Adreno 730.1 PM4 Type-7 odd-parity bit accuracy across all opcodes & counts
     - Bounded power-of-two ringbuffer wrap-around, full-ring rejection, packet decoding
     - IB1/IB2 4 KiB GPU SMMU IOVA alignment, aperture bounds, and overlap rejection
     - UBWC 4.0 surface layout (64x16 32bpp, 32x16 64bpp, 64x32 16bpp, 256 B pitch,
       4 KiB meta/data planes on Xiaomi Pad 6 Pro 2880x1800 & 1800x2880 surfaces)
     - 2 MiB on-chip GMEM tile-binning optimizer (32x16 alignment, 1-4 MRT + D24S8,
       MSAA, zero bandwidth spill <= 2 MiB)
     - Direct-dispatch priority queue (HIGH/NORMAL/LOW), timeline fence gating/retirement,
       RPTR-progress hang watchdog, guilty/innocent reset attribution, context banning,
       and clean READY -> HUNG -> RESETTING -> READY / FAULTED state machine
     - Out-of-process Metal AIR -> NIR -> IR3 shader compiler IPC wire protocol:
       FIPS 180-4 SHA-256 vectors, deterministic order-independent pipeline cache key,
       encode/decode round-trips, single-bit CRC rejection, and strict bounds checking
  3. C++17 ASAN/UBSAN: LiuqinTurnipMetalBridge.cpp linked with LiuqinTurnipRing.c
     plus C++17 header compilation of liuqin_shader_compiler_ipc.h.
  4. -DKERNEL=1 compile audit against XNU 12377 Kernel.framework stubs (cc/clang & c++/clang++).
  5. Zero dynamic-allocation symbols in LiuqinTurnipRing.o (verified via nm -u on cc & clang builds).
"""
from __future__ import annotations

from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import tomllib

ROOT = Path(__file__).resolve().parents[2]
TURNIP_DIR = ROOT / 'drivers/soc/gpu/turnip_metal'
ADRENO_DIR = ROOT / 'drivers/soc/gpu/adreno730'
SMMU_DIR = ROOT / 'drivers/common/smmu'
USERLAND_DIR = ROOT / 'userland/turnip_metal'
BOARD_TOML = ROOT / 'boards/liuqin/board.toml'


def verify_hardware_alignment() -> None:
    board = tomllib.loads(BOARD_TOML.read_text(encoding='utf-8'))
    assert board['board']['soc'] == 'SM8475'
    assert board['board']['soc_codename'] == 'cape'
    assert board['display']['landscape_width'] == 2880
    assert board['display']['landscape_height'] == 1800
    assert board['display']['panel_width'] == 1800
    assert board['display']['panel_height'] == 2880

    votes_txt = (ADRENO_DIR / 'LiuqinGmuVotes.c').read_text(encoding='utf-8')
    bringup_txt = (ADRENO_DIR / 'LiuqinGpuBringup.cpp').read_text(encoding='utf-8')
    smmu_txt = (SMMU_DIR / 'LiuqinSmmu4KStreams.c').read_text(encoding='utf-8')
    abi_txt = (TURNIP_DIR / 'LiuqinTurnipAbi.h').read_text(encoding='utf-8')
    ipc_txt = (USERLAND_DIR / 'liuqin_shader_compiler_ipc.h').read_text(encoding='utf-8')

    assert '0x07030001u' in votes_txt
    assert '0x07030001u' in bringup_txt
    assert '0x07030001u' in abi_txt
    assert '0x07030001u' in ipc_txt
    assert '0x03C00000ULL' in abi_txt
    assert '2097152u' in abi_txt
    assert '0x03DA0000ULL' in abi_txt
    assert '0x400' in smmu_txt and '0x0400u' in abi_txt
    assert '2u << 20' in bringup_txt
    assert 'LIUQIN_GPU_UBWC_VERSION' in abi_txt and '4u' in abi_txt
    assert 'LIUQIN_GPU_HIGHEST_BANK_BIT' in abi_txt and '16u' in abi_txt
    assert 'LIUQIN_GPU_SURFACE_LANDSCAPE_W  2880u' in abi_txt
    assert 'LIUQIN_GPU_SURFACE_LANDSCAPE_H  1800u' in abi_txt

    print('PASS [HW Alignment]: SM8475 Adreno 730.1 constants matched across board.toml, adreno730, smmu, TurnipMetal')


C11_TEST_SRC = r'''
#include <assert.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "LiuqinTurnipAbi.h"
#include "liuqin_shader_compiler_ipc.h"

static uint32_t popcount32(uint32_t v)
{
    uint32_t c = 0u;
    while (v != 0u) {
        c += (v & 1u);
        v >>= 1u;
    }
    return c;
}

static void test_pm4_type7_parity(void)
{
    /* Verify exact odd-parity headers for all key A730 opcodes */
    static const struct {
        uint8_t  op;
        uint16_t cnt;
        uint32_t expected_hdr;
    } known[] = {
        /* CP_NOP (0x10: 1 bit -> op_par=0), cnt=0 (0 bits -> cnt_par=1) => 0x70108000 */
        { LIUQIN_CP_NOP,             0u, 0x70108000u },
        /* CP_WAIT_FOR_IDLE (0x26: 3 bits -> op_par=0), cnt=0 (cnt_par=1) => 0x70268000 */
        { LIUQIN_CP_WAIT_FOR_IDLE,   0u, 0x70268000u },
        /* CP_MEM_WRITE (0x3d: 5 bits -> op_par=0), cnt=3 (2 bits -> cnt_par=1) => 0x703d8003 */
        { LIUQIN_CP_MEM_WRITE,       3u, 0x703D8003u },
        /* CP_MEM_WRITE (0x3d: op_par=0), cnt=4 (1 bit -> cnt_par=0) => 0x703d0004 */
        { LIUQIN_CP_MEM_WRITE,       4u, 0x703D0004u },
        /* CP_INDIRECT_BUFFER (0x3f: 6 bits -> op_par=1), cnt=3 (cnt_par=1) => 0x70bf8003 */
        { LIUQIN_CP_INDIRECT_BUFFER, 3u, 0x70BF8003u },
        /* CP_EVENT_WRITE (0x46: 3 bits -> op_par=0), cnt=1 (1 bit -> cnt_par=0) => 0x70460001 */
        { LIUQIN_CP_EVENT_WRITE,     1u, 0x70460001u },
        /* CP_EVENT_WRITE (0x46: op_par=0), cnt=4 (1 bit -> cnt_par=0) => 0x70460004 */
        { LIUQIN_CP_EVENT_WRITE,     4u, 0x70460004u },
        /* CP_REG_WRITE (0x6d: 5 bits -> op_par=0), cnt=3 (cnt_par=1) => 0x706d8003 */
        { LIUQIN_CP_REG_WRITE,       3u, 0x706D8003u },
    };

    for (size_t i = 0u; i < sizeof(known) / sizeof(known[0]); ++i) {
        uint32_t hdr = 0u;
        assert(liuqin_pm4_encode_pkt7(known[i].op, known[i].cnt, &hdr) == LIUQIN_TURNIP_OK);
        assert(hdr == known[i].expected_hdr);
        assert((popcount32(hdr & 0xFFFFu) & 1u) == 1u);
        assert((popcount32((hdr >> 16u) & 0xFFu) & 1u) == 1u);

        uint8_t dec_op = 0u;
        uint16_t dec_cnt = 0u;
        assert(liuqin_pm4_decode_pkt7(hdr, &dec_op, &dec_cnt) == LIUQIN_TURNIP_OK);
        assert(dec_op == known[i].op && dec_cnt == known[i].cnt);

        /* Flipping count parity or opcode parity MUST fail with ERR_PARITY */
        assert(liuqin_pm4_decode_pkt7(hdr ^ (1u << 15u), &dec_op, &dec_cnt) == LIUQIN_TURNIP_ERR_PARITY);
        assert(liuqin_pm4_decode_pkt7(hdr ^ (1u << 23u), &dec_op, &dec_cnt) == LIUQIN_TURNIP_ERR_PARITY);
        /* Corrupting type nibble MUST fail with ERR_BAD_PACKET */
        assert(liuqin_pm4_decode_pkt7((hdr & 0x00FFFFFFu) | 0x40000000u, &dec_op, &dec_cnt)
               == LIUQIN_TURNIP_ERR_BAD_PACKET);
    }

    /* Exhaustive odd-parity sweep over all 128 valid opcodes and edge counts */
    static const uint16_t counts[] = {
        0u, 1u, 2u, 3u, 4u, 5u, 7u, 15u, 16u, 31u, 64u, 255u, 256u, 1023u, 0x5555u, 0x7FFEu, 0x7FFFu
    };
    for (uint32_t op = 0u; op <= LIUQIN_PM4_TYPE7_OPCODE_MAX; ++op) {
        for (size_t ci = 0u; ci < sizeof(counts) / sizeof(counts[0]); ++ci) {
            uint32_t hdr = 0u;
            assert(liuqin_pm4_encode_pkt7((uint8_t)op, counts[ci], &hdr) == LIUQIN_TURNIP_OK);
            assert((hdr & 0xFF000000u) == LIUQIN_PM4_TYPE7_PKT);
            assert((popcount32(hdr & 0xFFFFu) & 1u) == 1u);
            assert((popcount32((hdr >> 16u) & 0xFFu) & 1u) == 1u);
            uint8_t dop = 0u;
            uint16_t dcnt = 0u;
            assert(liuqin_pm4_decode_pkt7(hdr, &dop, &dcnt) == LIUQIN_TURNIP_OK);
            assert(dop == (uint8_t)op && dcnt == counts[ci]);
        }
    }

    /* Reject out-of-range opcode (> 0x7f) and count (> 0x7fff) */
    uint32_t bad_hdr = 0u;
    assert(liuqin_pm4_encode_pkt7(0x80u, 0u, &bad_hdr) == LIUQIN_TURNIP_ERR_BAD_PACKET);
    assert(liuqin_pm4_encode_pkt7(LIUQIN_CP_NOP, 0x8000u, &bad_hdr) == LIUQIN_TURNIP_ERR_BAD_PACKET);
    assert(liuqin_pm4_encode_pkt7(LIUQIN_CP_NOP, 0u, NULL) == LIUQIN_TURNIP_ERR_INVALID_ARG);
}

static void test_ring_wrap_and_iova_validation(void)
{
    uint32_t backing[64];
    memset(backing, 0, sizeof(backing));

    LiuqinTurnipRingConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.ring_cpu    = backing;
    cfg.ring_iova   = 0x0001000000ULL;
    cfg.ring_dwords = 64u;
    cfg.fence_iova  = 0x0001004000ULL;
    cfg.va_base     = LIUQIN_GPU_DEFAULT_VA_BASE;
    cfg.va_limit    = LIUQIN_GPU_DEFAULT_VA_LIMIT;

    LiuqinTurnipRing ring;

    /* Reject non-power-of-two size, zero IOVA, unaligned IOVA, overlapping fence/ring */
    cfg.ring_dwords = 96u;
    assert(liuqin_turnip_ring_init(&ring, &cfg) == LIUQIN_TURNIP_ERR_BOUNDS);
    cfg.ring_dwords = 64u;

    cfg.ring_iova = 0ULL;
    assert(liuqin_turnip_ring_init(&ring, &cfg) == LIUQIN_TURNIP_ERR_ZERO_IOVA);
    cfg.ring_iova = 0x0001000100ULL;
    assert(liuqin_turnip_ring_init(&ring, &cfg) == LIUQIN_TURNIP_ERR_UNALIGNED);
    cfg.ring_iova = 0x0001000000ULL;

    cfg.fence_iova = 0x0001000000ULL; /* Overlaps ring */
    assert(liuqin_turnip_ring_init(&ring, &cfg) == LIUQIN_TURNIP_ERR_IOVA_OVERLAP);
    cfg.fence_iova = 0x0001004000ULL;

    assert(liuqin_turnip_ring_init(&ring, &cfg) == LIUQIN_TURNIP_OK);
    assert(liuqin_turnip_ring_free_dwords(&ring) == 63u);
    assert(liuqin_turnip_ring_used_dwords(&ring) == 0u);

    /* Validate IB1 / IB2 rejections before submission */
    LiuqinTurnipIbDesc ib;
    memset(&ib, 0, sizeof(ib));
    ib.level = LIUQIN_IB_LEVEL_1;
    ib.dwords = 16u;

    /* Zero IOVA */
    ib.iova = 0ULL;
    assert(liuqin_turnip_ring_emit_ib(&ring, &ib) == LIUQIN_TURNIP_ERR_ZERO_IOVA);
    /* Non-4KiB aligned IB base */
    ib.iova = 0x0002000004ULL;
    assert(liuqin_turnip_ring_emit_ib(&ring, &ib) == LIUQIN_TURNIP_ERR_UNALIGNED);
    ib.iova = 0x0002000100ULL;
    assert(liuqin_turnip_ring_emit_ib(&ring, &ib) == LIUQIN_TURNIP_ERR_UNALIGNED);
    /* Unaligned offset within BO */
    ib.iova = 0x0002000000ULL;
    ib.offset_bytes = 2u;
    assert(liuqin_turnip_ring_emit_ib(&ring, &ib) == LIUQIN_TURNIP_ERR_UNALIGNED);
    ib.offset_bytes = 0u;
    /* Out of VA aperture (below base, above limit, UCHE trap) */
    ib.iova = 0x0000001000ULL;
    assert(liuqin_turnip_ring_emit_ib(&ring, &ib) == LIUQIN_TURNIP_ERR_IOVA_BOUNDS);
    ib.iova = LIUQIN_GPU_DEFAULT_VA_LIMIT;
    assert(liuqin_turnip_ring_emit_ib(&ring, &ib) == LIUQIN_TURNIP_ERR_IOVA_BOUNDS);
    ib.iova = LIUQIN_GPU_UCHE_TRAP_BASE;
    assert(liuqin_turnip_ring_emit_ib(&ring, &ib) == LIUQIN_TURNIP_ERR_IOVA_BOUNDS);
    /* Overlapping ringbuffer & fence page */
    ib.iova = cfg.ring_iova;
    assert(liuqin_turnip_ring_emit_ib(&ring, &ib) == LIUQIN_TURNIP_ERR_IOVA_OVERLAP);
    ib.iova = cfg.fence_iova;
    assert(liuqin_turnip_ring_emit_ib(&ring, &ib) == LIUQIN_TURNIP_ERR_IOVA_OVERLAP);
    /* Zero & oversized dwords */
    ib.iova = 0x0002000000ULL;
    ib.dwords = 0u;
    assert(liuqin_turnip_ring_emit_ib(&ring, &ib) == LIUQIN_TURNIP_ERR_BOUNDS);
    ib.dwords = LIUQIN_PM4_MAX_IB_DWORDS + 1u;
    assert(liuqin_turnip_ring_emit_ib(&ring, &ib) == LIUQIN_TURNIP_ERR_BOUNDS);
    ib.dwords = 32u;

    /* Sibling IB1/IB2 overlap rejection & IB2-only rejection */
    LiuqinTurnipIbDesc pair[2];
    memset(pair, 0, sizeof(pair));
    pair[0].iova = 0x0002000000ULL; pair[0].dwords = 64u; pair[0].mapped_bytes = 8192u; pair[0].level = LIUQIN_IB_LEVEL_1;
    pair[1].iova = 0x0002001000ULL; pair[1].dwords = 32u; pair[1].mapped_bytes = 4096u; pair[1].level = LIUQIN_IB_LEVEL_2;
    assert(liuqin_turnip_validate_ib_list(&ring, pair, 2u) == LIUQIN_TURNIP_ERR_IOVA_OVERLAP);
    pair[1].iova = 0x0002002000ULL;
    assert(liuqin_turnip_validate_ib_list(&ring, pair, 2u) == LIUQIN_TURNIP_OK);
    pair[0].level = LIUQIN_IB_LEVEL_2; /* No IB1 */
    assert(liuqin_turnip_validate_ib_list(&ring, pair, 2u) == LIUQIN_TURNIP_ERR_INVALID_ARG);

    /* Wrap-around stress test across all PM4 packet types */
    uint32_t mw_val = 0x05E9A730u;
    for (uint32_t iter = 0u; iter < 40u; ++iter) {
        const uint32_t start = ring.rb_wptr;
        assert(liuqin_turnip_ring_emit_ib(&ring, &ib) == LIUQIN_TURNIP_OK);
        assert(liuqin_turnip_ring_emit_reg_write(&ring, 0u, 0x08800u, 0x12345678u) == LIUQIN_TURNIP_OK);
        assert(liuqin_turnip_ring_emit_wait_for_idle(&ring) == LIUQIN_TURNIP_OK);
        assert(liuqin_turnip_ring_emit_event_write(&ring, LIUQIN_EVENT_CACHE_FLUSH_TS, true,
                                                   true, cfg.fence_iova + 8ULL, iter + 1u)
               == LIUQIN_TURNIP_OK);
        assert(liuqin_turnip_ring_emit_mem_write(&ring, cfg.fence_iova, &mw_val, 1u)
               == LIUQIN_TURNIP_OK);
        assert(liuqin_turnip_ring_emit_nop(&ring, 0u, NULL) == LIUQIN_TURNIP_OK);

        /* Verify every emitted packet header in circular buffer decodes cleanly */
        uint8_t op = 0u; uint16_t cnt = 0u;
        uint32_t pos = start;
        assert(liuqin_pm4_decode_pkt7(backing[pos], &op, &cnt) == LIUQIN_TURNIP_OK &&
               op == LIUQIN_CP_INDIRECT_BUFFER && cnt == 3u);
        pos = (pos + 4u) & ring.ring_mask;
        assert(liuqin_pm4_decode_pkt7(backing[pos], &op, &cnt) == LIUQIN_TURNIP_OK &&
               op == LIUQIN_CP_REG_WRITE && cnt == 3u);
        pos = (pos + 4u) & ring.ring_mask;
        assert(liuqin_pm4_decode_pkt7(backing[pos], &op, &cnt) == LIUQIN_TURNIP_OK &&
               op == LIUQIN_CP_WAIT_FOR_IDLE && cnt == 0u);
        pos = (pos + 1u) & ring.ring_mask;
        assert(liuqin_pm4_decode_pkt7(backing[pos], &op, &cnt) == LIUQIN_TURNIP_OK &&
               op == LIUQIN_CP_EVENT_WRITE && cnt == 4u);
        pos = (pos + 5u) & ring.ring_mask;
        assert(liuqin_pm4_decode_pkt7(backing[pos], &op, &cnt) == LIUQIN_TURNIP_OK &&
               op == LIUQIN_CP_MEM_WRITE && cnt == 3u);
        pos = (pos + 4u) & ring.ring_mask;
        assert(liuqin_pm4_decode_pkt7(backing[pos], &op, &cnt) == LIUQIN_TURNIP_OK &&
               op == LIUQIN_CP_NOP && cnt == 0u);

        assert(liuqin_turnip_ring_advance_rptr(&ring, ring.rb_wptr) == LIUQIN_TURNIP_OK);
        assert(liuqin_turnip_ring_used_dwords(&ring) == 0u);
    }
    assert(ring.wrap_count >= 10ULL);

    /* Fill ring completely and verify atomic rejection leaves rb_wptr untouched */
    while (liuqin_turnip_ring_free_dwords(&ring) >= 4u) {
        assert(liuqin_turnip_ring_emit_ib(&ring, &ib) == LIUQIN_TURNIP_OK);
    }
    const uint32_t full_wptr = ring.rb_wptr;
    assert(liuqin_turnip_ring_emit_ib(&ring, &ib) == LIUQIN_TURNIP_ERR_RING_FULL);
    assert(ring.rb_wptr == full_wptr);
}

static void test_ubwc4_and_gmem_2mib_tiling(void)
{
    /* 1. Xiaomi Pad 6 Pro landscape 2880x1800 BGRA8 (32 bpp) -> 64x16 macrotile */
    LiuqinUbwcSurfaceDesc sd;
    LiuqinUbwcLayout lay;
    memset(&sd, 0, sizeof(sd));
    sd.width = 2880u; sd.height = 1800u; sd.format = LIUQIN_GPU_FMT_BGRA8_UNORM; sd.samples = 1u;
    assert(liuqin_ubwc4_calc_layout(&sd, &lay) == LIUQIN_TURNIP_OK);
    assert(lay.macrotile_w == 64u && lay.macrotile_h == 16u);
    assert(lay.block_w == 16u && lay.block_h == 4u);
    assert(lay.aligned_width == 2880u && lay.aligned_height == 1808u);
    assert(lay.data_pitch_bytes == 11520u && (lay.data_pitch_bytes % 256u) == 0u);
    assert(lay.meta_pitch_bytes == 192u && (lay.meta_pitch_bytes % 64u) == 0u);
    assert(lay.meta_height == 464u && (lay.meta_height % 16u) == 0u);
    assert(lay.meta_plane_size == 90112ULL && (lay.meta_plane_size % 4096ULL) == 0ULL);
    assert(lay.data_plane_size == 20828160ULL && (lay.data_plane_size % 4096ULL) == 0ULL);
    assert(lay.meta_offset == 0ULL && lay.data_offset == lay.meta_plane_size);
    assert(lay.total_size == lay.meta_plane_size + lay.data_plane_size);
    assert(lay.ubwc_version == 4u && lay.highest_bank_bit == 16u &&
           lay.ubwc_swizzle == 6u && lay.macrotile_mode == 1u);

    /* 2. Xiaomi Pad 6 Pro portrait 1800x2880 BGRA8 (32 bpp) */
    sd.width = 1800u; sd.height = 2880u; sd.format = LIUQIN_GPU_FMT_BGRA8_UNORM; sd.samples = 1u;
    assert(liuqin_ubwc4_calc_layout(&sd, &lay) == LIUQIN_TURNIP_OK);
    assert(lay.macrotile_w == 64u && lay.macrotile_h == 16u);
    assert(lay.aligned_width == 1856u && lay.aligned_height == 2880u);
    assert(lay.data_pitch_bytes == 7424u && (lay.data_pitch_bytes % 256u) == 0u);
    assert(lay.meta_pitch_bytes == 128u && lay.meta_height == 720u);
    assert(lay.meta_plane_size == 94208ULL && (lay.meta_plane_size % 4096ULL) == 0ULL);
    assert(lay.data_plane_size == 21381120ULL && (lay.data_plane_size % 4096ULL) == 0ULL);

    /* 3. 64 bpp RGBA16F on 2880x1800 -> 32x16 macrotile */
    sd.width = 2880u; sd.height = 1800u; sd.format = LIUQIN_GPU_FMT_RGBA16F; sd.samples = 1u;
    assert(liuqin_ubwc4_calc_layout(&sd, &lay) == LIUQIN_TURNIP_OK);
    assert(lay.macrotile_w == 32u && lay.macrotile_h == 16u);
    assert(lay.block_w == 8u && lay.block_h == 4u);
    assert(lay.data_pitch_bytes == 23040u && (lay.data_pitch_bytes % 256u) == 0u);
    assert(lay.meta_pitch_bytes == 384u && lay.meta_height == 464u);
    assert(lay.meta_plane_size == 180224ULL && (lay.meta_plane_size % 4096ULL) == 0ULL);
    assert(lay.data_plane_size == 41656320ULL && (lay.data_plane_size % 4096ULL) == 0ULL);

    /* 4. 16 bpp RGB565 on 2880x1800 -> 64x32 macrotile, 256 B pitch alignment */
    sd.width = 2880u; sd.height = 1800u; sd.format = LIUQIN_GPU_FMT_RGB565; sd.samples = 1u;
    assert(liuqin_ubwc4_calc_layout(&sd, &lay) == LIUQIN_TURNIP_OK);
    assert(lay.macrotile_w == 64u && lay.macrotile_h == 32u);
    assert(lay.block_w == 16u && lay.block_h == 8u);
    assert(lay.aligned_width == 2880u && lay.aligned_height == 1824u);
    assert(lay.data_pitch_bytes == 5888u && (lay.data_pitch_bytes % 256u) == 0u);
    assert((lay.meta_plane_size % 4096ULL) == 0ULL && (lay.data_plane_size % 4096ULL) == 0ULL);

    /* 5. 8 bpp R8 (128x32) & 128 bpp RGBA32F (16x16) & 4x MSAA BGRA8 (16x16) */
    sd.width = 2880u; sd.height = 1800u; sd.format = LIUQIN_GPU_FMT_R8_UNORM; sd.samples = 1u;
    assert(liuqin_ubwc4_calc_layout(&sd, &lay) == LIUQIN_TURNIP_OK);
    assert(lay.macrotile_w == 128u && lay.macrotile_h == 32u);

    sd.format = LIUQIN_GPU_FMT_RGBA32F; sd.samples = 1u;
    assert(liuqin_ubwc4_calc_layout(&sd, &lay) == LIUQIN_TURNIP_OK);
    assert(lay.macrotile_w == 16u && lay.macrotile_h == 16u);

    sd.format = LIUQIN_GPU_FMT_BGRA8_UNORM; sd.samples = 4u;
    assert(liuqin_ubwc4_calc_layout(&sd, &lay) == LIUQIN_TURNIP_OK);
    assert(lay.effective_cpp == 16u && lay.macrotile_w == 16u && lay.macrotile_h == 16u);

    /* Invalid UBWC inputs rejected */
    sd.width = 0u;
    assert(liuqin_ubwc4_calc_layout(&sd, &lay) == LIUQIN_TURNIP_ERR_BOUNDS);
    sd.width = 2880u; sd.samples = 3u;
    assert(liuqin_ubwc4_calc_layout(&sd, &lay) == LIUQIN_TURNIP_ERR_UNSUPPORTED);
    sd.format = LIUQIN_GPU_FMT_RGBA32F; sd.samples = 2u; /* 32 B/px unsupported for UBWC */
    assert(liuqin_ubwc4_calc_layout(&sd, &lay) == LIUQIN_TURNIP_ERR_UNSUPPORTED);

    /* 6. 2 MiB GMEM tiling on 2880x1800 BGRA8 + D24S8 */
    LiuqinGmemPassDesc pass;
    LiuqinGmemTilingPlan plan;
    memset(&pass, 0, sizeof(pass));
    pass.fb_width          = 2880u;
    pass.fb_height         = 1800u;
    pass.color_count       = 1u;
    pass.color[0].format   = LIUQIN_GPU_FMT_BGRA8_UNORM;
    pass.color[0].samples  = 1u;
    pass.has_depth_stencil = true;
    pass.depth_stencil.format  = LIUQIN_GPU_FMT_D24_S8;
    pass.depth_stencil.samples = 1u;

    assert(liuqin_gmem_calc_tiling(&pass, &plan) == LIUQIN_TURNIP_OK);
    assert((plan.tile_w % 32u) == 0u && plan.tile_w <= 1024u);
    assert((plan.tile_h % 16u) == 0u && plan.tile_h <= 1024u);
    assert(plan.bins_x * plan.tile_w >= 2880u && plan.bins_y * plan.tile_h >= 1800u);
    assert(plan.total_bins == plan.bins_x * plan.bins_y && plan.total_bins == 24u);
    assert(plan.tile_w == 480u && plan.tile_h == 464u);
    assert(plan.total_gmem_bytes <= LIUQIN_GPU_GMEM_SIZE);
    assert(plan.zero_bandwidth_spill);
    assert(plan.color[0].active && plan.color[0].gmem_offset == 0u);
    assert(plan.color[0].gmem_addr == LIUQIN_GPU_GMEM_BASE);
    assert(plan.depth_stencil.active &&
           plan.depth_stencil.gmem_offset == plan.color[0].gmem_size_bytes);
    assert((plan.depth_stencil.gmem_offset % LIUQIN_GPU_GMEM_ALIGN) == 0u);
    assert(plan.depth_stencil.gmem_offset + plan.depth_stencil.gmem_size_bytes + plan.ccu_reserve_bytes
           <= LIUQIN_GPU_GMEM_SIZE);

    /* 7. Portrait 1800x2880 BGRA8 + D24S8 */
    pass.fb_width = 1800u; pass.fb_height = 2880u;
    assert(liuqin_gmem_calc_tiling(&pass, &plan) == LIUQIN_TURNIP_OK);
    assert((plan.tile_w % 32u) == 0u && (plan.tile_h % 16u) == 0u);
    assert(plan.bins_x * plan.tile_w >= 1800u && plan.bins_y * plan.tile_h >= 2880u);
    assert(plan.total_gmem_bytes <= LIUQIN_GPU_GMEM_SIZE && plan.zero_bandwidth_spill);

    /* 8. 1-4 MRT (RGBA8 & RGBA16F) + D24S8 + 4x MSAA on 2880x1800 */
    pass.fb_width = 2880u; pass.fb_height = 1800u;
    for (uint32_t mrt = 1u; mrt <= 4u; ++mrt) {
        pass.color_count = mrt;
        for (uint32_t i = 0u; i < mrt; ++i) {
            pass.color[i].format  = (i & 1u) ? LIUQIN_GPU_FMT_RGBA16F : LIUQIN_GPU_FMT_RGBA8_UNORM;
            pass.color[i].samples = 1u;
        }
        assert(liuqin_gmem_calc_tiling(&pass, &plan) == LIUQIN_TURNIP_OK);
        assert((plan.tile_w % 32u) == 0u && (plan.tile_h % 16u) == 0u);
        assert(plan.total_gmem_bytes <= LIUQIN_GPU_GMEM_SIZE && plan.zero_bandwidth_spill);
        uint32_t prev_end = 0u;
        for (uint32_t i = 0u; i < mrt; ++i) {
            assert(plan.color[i].active && plan.color[i].gmem_offset == prev_end);
            assert((plan.color[i].gmem_offset % LIUQIN_GPU_GMEM_ALIGN) == 0u);
            prev_end += plan.color[i].gmem_size_bytes;
        }
        assert(plan.depth_stencil.gmem_offset == prev_end);
    }

    /* 4 MRT RGBA16F + D32F_S8 at 4x MSAA still fits 100% in 2 MiB GMEM */
    pass.color_count = 4u;
    for (uint32_t i = 0u; i < 4u; ++i) {
        pass.color[i].format = LIUQIN_GPU_FMT_RGBA16F;
        pass.color[i].samples = 4u;
    }
    pass.depth_stencil.format = LIUQIN_GPU_FMT_D32F_S8;
    pass.depth_stencil.samples = 4u;
    assert(liuqin_gmem_calc_tiling(&pass, &plan) == LIUQIN_TURNIP_OK);
    assert(plan.total_gmem_bytes <= LIUQIN_GPU_GMEM_SIZE && plan.zero_bandwidth_spill);

    /* Reject invalid GMEM configurations */
    pass.ccu_reserve_bytes = LIUQIN_GPU_GMEM_SIZE;
    assert(liuqin_gmem_calc_tiling(&pass, &plan) == LIUQIN_TURNIP_ERR_GMEM_OVERFLOW);
    pass.ccu_reserve_bytes = 0u;
    pass.color_count = 0u;
    pass.has_depth_stencil = false;
    assert(liuqin_gmem_calc_tiling(&pass, &plan) == LIUQIN_TURNIP_ERR_INVALID_ARG);
}

static void test_priority_queue_fences_and_hang_recovery(void)
{
    static uint32_t ring_buf[256];
    LiuqinTurnipRingConfig rcfg;
    memset(&rcfg, 0, sizeof(rcfg));
    rcfg.ring_cpu    = ring_buf;
    rcfg.ring_iova   = 0x0001000000ULL;
    rcfg.ring_dwords = 256u;
    rcfg.fence_iova  = 0x0001004000ULL;
    rcfg.va_base     = LIUQIN_GPU_DEFAULT_VA_BASE;
    rcfg.va_limit    = LIUQIN_GPU_DEFAULT_VA_LIMIT;

    LiuqinTurnipQueue q;
    assert(liuqin_turnip_queue_init(&q, &rcfg, 1000000000ULL, 250000000ULL) == LIUQIN_TURNIP_OK);
    assert(q.gpu_state == LIUQIN_GPU_STATE_READY);

    uint32_t ctx_ws = 0u, ctx_app = 0u, ctx_bg = 0u;
    assert(liuqin_turnip_ctx_create(&q, 100u, LIUQIN_TURNIP_PRIO_HIGH, &ctx_ws) == LIUQIN_TURNIP_OK);
    assert(liuqin_turnip_ctx_create(&q, 200u, LIUQIN_TURNIP_PRIO_NORMAL, &ctx_app) == LIUQIN_TURNIP_OK);
    assert(liuqin_turnip_ctx_create(&q, 300u, LIUQIN_TURNIP_PRIO_LOW, &ctx_bg) == LIUQIN_TURNIP_OK);

    LiuqinTurnipSubmitReq req;
    memset(&req, 0, sizeof(req));
    req.ib_count = 2u;
    req.ibs[0].iova = 0x0003000000ULL; req.ibs[0].dwords = 32u; req.ibs[0].level = LIUQIN_IB_LEVEL_1;
    req.ibs[1].iova = 0x0003004000ULL; req.ibs[1].dwords = 16u; req.ibs[1].level = LIUQIN_IB_LEVEL_2;
    req.flags = LIUQIN_SUBMIT_FLAG_WAIT_IDLE | LIUQIN_SUBMIT_FLAG_IRQ_NOTIFY;

    /* Submit LOW, then NORMAL, then HIGH -> must dispatch HIGH -> NORMAL -> LOW */
    uint64_t f_bg = 0u, f_app = 0u, f_ws = 0u, f_wait = 0u;
    req.ctx_id = ctx_bg;
    assert(liuqin_turnip_queue_submit(&q, &req, 1000ULL, &f_bg) == LIUQIN_TURNIP_OK);
    req.ctx_id = ctx_app;
    assert(liuqin_turnip_queue_submit(&q, &req, 1001ULL, &f_app) == LIUQIN_TURNIP_OK);
    req.ctx_id = ctx_ws;
    assert(liuqin_turnip_queue_submit(&q, &req, 1002ULL, &f_ws) == LIUQIN_TURNIP_OK);

    /* Also submit a HIGH job gated by wait_fence = f_ws */
    req.ctx_id = ctx_ws;
    req.wait_fence = f_ws;
    assert(liuqin_turnip_queue_submit(&q, &req, 1003ULL, &f_wait) == LIUQIN_TURNIP_OK);
    req.wait_fence = 0ULL;

    uint64_t d1 = 0u, d2 = 0u, d3 = 0u, d4 = 0u;
    uint64_t s1 = 0u, s2 = 0u, s3 = 0u, s4 = 0u;
    uint32_t w1 = 0u, w2 = 0u, w3 = 0u, w4 = 0u;
    assert(liuqin_turnip_queue_dispatch_one(&q, 2000ULL, &d1, &s1, &w1) == LIUQIN_TURNIP_OK &&
           d1 == f_ws && s1 == 1ULL);
    /* Next ready job is NORMAL (f_app) because f_wait depends on f_ws which has not retired yet */
    assert(liuqin_turnip_queue_dispatch_one(&q, 2010ULL, &d2, &s2, &w2) == LIUQIN_TURNIP_OK &&
           d2 == f_app && s2 == 2ULL);
    assert(liuqin_turnip_queue_dispatch_one(&q, 2020ULL, &d3, &s3, &w3) == LIUQIN_TURNIP_OK &&
           d3 == f_bg && s3 == 3ULL);
    /* Only f_wait remains, still blocked on f_ws */
    assert(liuqin_turnip_queue_dispatch_one(&q, 2030ULL, &d4, &s4, &w4) == LIUQIN_TURNIP_OK &&
           d4 == 0ULL && s4 == 0ULL);

    /* Reject forged future hw_seq */
    uint32_t retired = 0u;
    assert(liuqin_turnip_queue_retire(&q, s3 + 10ULL, w3, 3000ULL, &retired)
           == LIUQIN_TURNIP_ERR_INVALID_FENCE);

    /* Retire ONLY hw_seq=1 (HIGH f_ws): must signal f_ws & unblock f_wait WITHOUT falsely retiring f_app/f_bg! */
    assert(!liuqin_turnip_queue_fence_signaled(&q, f_ws));
    assert(!liuqin_turnip_queue_fence_signaled(&q, f_app));
    assert(!liuqin_turnip_queue_fence_signaled(&q, f_bg));
    assert(liuqin_turnip_queue_retire(&q, s1, w1, 2500ULL, &retired) == LIUQIN_TURNIP_OK);
    assert(retired == 1u && q.inflight_count == 2u && q.completed_hw_seq == s1);
    assert(liuqin_turnip_queue_fence_signaled(&q, f_ws));
    assert(!liuqin_turnip_queue_fence_signaled(&q, f_app));
    assert(!liuqin_turnip_queue_fence_signaled(&q, f_bg));

    /* f_wait is now unblocked and dispatches immediately at hw_seq=4 */
    assert(liuqin_turnip_queue_dispatch_one(&q, 2600ULL, &d4, &s4, &w4) == LIUQIN_TURNIP_OK &&
           d4 == f_wait && s4 == 4ULL);
    /* Retire remaining hw_seq up to s4 (f_app, f_bg, f_wait) */
    assert(liuqin_turnip_queue_retire(&q, s4, w4, 4000ULL, &retired) == LIUQIN_TURNIP_OK &&
           retired == 3u && q.inflight_count == 0u);
    assert(liuqin_turnip_queue_fence_signaled(&q, f_app) &&
           liuqin_turnip_queue_fence_signaled(&q, f_bg) &&
           liuqin_turnip_queue_fence_signaled(&q, f_wait));

    /* Watchdog test: forward RPTR movement prevents false hang; stall triggers hang & clean recovery */
    uint64_t f_hang = 0u, f_innocent_inflight = 0u, f_innocent_pending = 0u, f_guilty_pending = 0u;
    req.ctx_id = ctx_app;
    assert(liuqin_turnip_queue_submit(&q, &req, 10000ULL, &f_hang) == LIUQIN_TURNIP_OK);
    req.ctx_id = ctx_bg;
    assert(liuqin_turnip_queue_submit(&q, &req, 10001ULL, &f_innocent_inflight) == LIUQIN_TURNIP_OK);
    assert(liuqin_turnip_queue_dispatch_one(&q, 10000ULL, &d1, &s1, &w1) == LIUQIN_TURNIP_OK && d1 == f_hang);
    assert(liuqin_turnip_queue_dispatch_one(&q, 10010ULL, &d2, &s2, &w2) == LIUQIN_TURNIP_OK && d2 == f_innocent_inflight);

    /* Queue extra pending work for both guilty (ctx_app) and innocent (ctx_ws) */
    req.ctx_id = ctx_app;
    assert(liuqin_turnip_queue_submit(&q, &req, 10020ULL, &f_guilty_pending) == LIUQIN_TURNIP_OK);
    req.ctx_id = ctx_ws;
    assert(liuqin_turnip_queue_submit(&q, &req, 10021ULL, &f_innocent_pending) == LIUQIN_TURNIP_OK);

    LiuqinTurnipHangInfo hi;
    /* RPTR moves forward at +900ms -> no hang */
    assert(liuqin_turnip_queue_poll_watchdog(&q, 910000000ULL, (q.ring.rb_rptr + 2u) & q.ring.ring_mask, &hi)
           == LIUQIN_TURNIP_OK && !hi.hung);
    /* RPTR stalls for only 100ms past +1s dispatch -> stall floor (250ms) not yet exceeded */
    assert(liuqin_turnip_queue_poll_watchdog(&q, 1010000000ULL, q.ring.rb_rptr, &hi)
           == LIUQIN_TURNIP_OK && !hi.hung);
    /* RPTR stays stalled > 250ms and elapsed > 1s -> HUNG! */
    assert(liuqin_turnip_queue_poll_watchdog(&q, 1200000000ULL, q.ring.rb_rptr, &hi)
           == LIUQIN_TURNIP_ERR_GPU_HUNG);
    assert(hi.hung && hi.guilty_ctx_id == ctx_app && hi.guilty_fence == f_hang && hi.guilty_hw_seq == s1);
    assert(q.gpu_state == LIUQIN_GPU_STATE_HUNG && q.hang_count == 1u);

    /* New submits rejected while HUNG */
    uint64_t tmp_f = 0u;
    req.ctx_id = ctx_ws;
    assert(liuqin_turnip_queue_submit(&q, &req, 1200000001ULL, &tmp_f) == LIUQIN_TURNIP_ERR_GPU_HUNG);

    /* Begin reset: guilty ctx blamed & purged, innocent pending preserved */
    uint32_t guilty = 0u;
    assert(liuqin_turnip_queue_begin_reset(&q, &guilty) == LIUQIN_TURNIP_OK);
    assert(guilty == ctx_app && q.gpu_state == LIUQIN_GPU_STATE_RESETTING);
    assert(liuqin_turnip_ctx_find(&q, ctx_app)->guilty_resets == 1u);
    assert(liuqin_turnip_ctx_find(&q, ctx_bg)->innocent_resets == 1u);
    assert(q.pending_count == 1u); /* Only f_innocent_pending survived */

    /* Complete reset -> READY, ring pointers zeroed, innocent job dispatches & retires */
    assert(liuqin_turnip_queue_complete_reset(&q, 1300000000ULL) == LIUQIN_TURNIP_OK);
    assert(q.gpu_state == LIUQIN_GPU_STATE_READY && q.ring.rb_wptr == 0u && q.ring.rb_rptr == 0u);
    assert(q.recovery_count == 1u && q.recovery_epoch == 1u);

    assert(liuqin_turnip_queue_dispatch_one(&q, 1300000010ULL, &d1, &s1, &w1) == LIUQIN_TURNIP_OK &&
           d1 == f_innocent_pending);
    assert(liuqin_turnip_queue_retire(&q, s1, w1, 1300001000ULL, &retired) == LIUQIN_TURNIP_OK);
    assert(retired == 1u && q.consecutive_resets == 0u &&
           liuqin_turnip_queue_fence_signaled(&q, f_innocent_pending));

    /* Trigger 2 more guilty hangs on ctx_app -> reaches 3 guilty resets -> permanently BANNED */
    for (uint32_t h = 0u; h < 2u; ++h) {
        const uint64_t t0 = 2000000000ULL * (uint64_t)(h + 1u);
        uint64_t fh = 0u;
        req.ctx_id = ctx_app;
        assert(liuqin_turnip_queue_submit(&q, &req, t0, &fh) == LIUQIN_TURNIP_OK);
        assert(liuqin_turnip_queue_dispatch_one(&q, t0, &d1, &s1, &w1) == LIUQIN_TURNIP_OK);
        assert(liuqin_turnip_queue_poll_watchdog(&q, t0 + 1500000000ULL, q.ring.rb_rptr, &hi)
               == LIUQIN_TURNIP_ERR_GPU_HUNG);
        assert(liuqin_turnip_queue_begin_reset(&q, &guilty) == LIUQIN_TURNIP_OK && guilty == ctx_app);
        assert(liuqin_turnip_queue_complete_reset(&q, t0 + 1600000000ULL) == LIUQIN_TURNIP_OK);
    }
    assert(liuqin_turnip_ctx_find(&q, ctx_app)->banned);
    req.ctx_id = ctx_app;
    assert(liuqin_turnip_queue_submit(&q, &req, 7000000000ULL, &tmp_f) == LIUQIN_TURNIP_ERR_CTX_BANNED);

    /* Healthy context ctx_ws still submits cleanly; verify consecutive-reset FAULTED latch */
    assert(liuqin_turnip_queue_begin_reset(&q, &guilty) == LIUQIN_TURNIP_OK);
    assert(liuqin_turnip_queue_complete_reset(&q, 7100000000ULL) == LIUQIN_TURNIP_OK); /* 3rd consecutive */
    assert(liuqin_turnip_queue_begin_reset(&q, &guilty) == LIUQIN_TURNIP_OK);
    assert(liuqin_turnip_queue_complete_reset(&q, 7200000000ULL) == LIUQIN_TURNIP_ERR_FAULTED); /* 4th -> FAULTED */
    assert(q.gpu_state == LIUQIN_GPU_STATE_FAULTED);
    req.ctx_id = ctx_ws;
    assert(liuqin_turnip_queue_submit(&q, &req, 7300000000ULL, &tmp_f) == LIUQIN_TURNIP_ERR_FAULTED);
}

static void test_shader_compiler_ipc_c11(void)
{
    /* 1. FIPS 180-4 SHA-256 vectors */
    uint8_t dig[32];
    static const uint8_t sha_empty[32] = {
        0xe3,0xb0,0xc4,0x42,0x98,0xfc,0x1c,0x14,0x9a,0xfb,0xf4,0xc8,0x99,0x6f,0xb9,0x24,
        0x27,0xae,0x41,0xe4,0x64,0x9b,0x93,0x4c,0xa4,0x95,0x99,0x1b,0x78,0x52,0xb8,0x55
    };
    static const uint8_t sha_abc[32] = {
        0xba,0x78,0x16,0xbf,0x8f,0x01,0xcf,0xea,0x41,0x41,0x40,0xde,0x5d,0xae,0x22,0x23,
        0xb0,0x03,0x61,0xa3,0x96,0x17,0x7a,0x9c,0xb4,0x10,0xff,0x61,0xf2,0x00,0x15,0xad
    };
    liuqin_sc_sha256((const uint8_t *)"", 0u, dig);
    assert(memcmp(dig, sha_empty, 32u) == 0);
    liuqin_sc_sha256((const uint8_t *)"abc", 3u, dig);
    assert(memcmp(dig, sha_abc, 32u) == 0);

    /* 2. Deterministic pipeline cache key & specialization constant canonicalization */
    static const uint8_t air_blob[64] = {
        0x42, 0x43, 0xC0, 0xDE, 0x01, 0x02, 0x03, 0x04,
        0x10, 0x20, 0x30, 0x40, 0xAA, 0xBB, 0xCC, 0xDD
    };
    LiuqinScPipelineState ps;
    memset(&ps, 0, sizeof(ps));
    ps.gpu_id          = LIUQIN_SC_GPU_ID_ADRENO730;
    ps.nir_ir3_abi_rev = 1u;
    ps.compiler_flags  = LIUQIN_SC_CFLAG_HALF_ALU_OPT | LIUQIN_SC_CFLAG_LOWER_Y_FLIP;
    ps.stage           = LIUQIN_SC_STAGE_FRAGMENT;
    ps.ubwc_version    = LIUQIN_SC_UBWC_VERSION_4_0;
    ps.ubwc_enabled    = 1u;
    ps.msaa_samples    = 1u;
    ps.sample_shading  = 0u;
    ps.gmem_tile_mode  = 1u;
    ps.color_rt_mask   = 0x01u;
    ps.fast_math       = 1u;

    LiuqinScSpecConst specs_a[3] = {
        { 5u, LIUQIN_SC_SPEC_UINT32,  42ULL },
        { 0u, LIUQIN_SC_SPEC_BOOL,    1ULL },
        { 2u, LIUQIN_SC_SPEC_FLOAT32, 0x3F800000ULL }
    };
    LiuqinScSpecConst specs_b[3] = {
        { 0u, LIUQIN_SC_SPEC_BOOL,    1ULL },
        { 2u, LIUQIN_SC_SPEC_FLOAT32, 0x3F800000ULL },
        { 5u, LIUQIN_SC_SPEC_UINT32,  42ULL }
    };

    uint8_t key_a[32], key_b[32], key_mod[32];
    const char *entry = "fragment_main_pbr";
    assert(liuqin_sc_compute_cache_key(air_blob, sizeof(air_blob), entry, (uint32_t)strlen(entry),
                                       &ps, specs_a, 3u, key_a) == LIUQIN_SC_OK);
    assert(liuqin_sc_compute_cache_key(air_blob, sizeof(air_blob), entry, (uint32_t)strlen(entry),
                                       &ps, specs_b, 3u, key_b) == LIUQIN_SC_OK);
    /* Reordered specialization constants MUST yield identical key */
    assert(memcmp(key_a, key_b, 32u) == 0);

    /* Changing GPU ID, UBWC, MSAA, GMEM mode, or spec constant MUST alter key */
    LiuqinScPipelineState ps2 = ps;
    ps2.gpu_id = 0x07040001u;
    assert(liuqin_sc_compute_cache_key(air_blob, sizeof(air_blob), entry, (uint32_t)strlen(entry),
                                       &ps2, specs_a, 3u, key_mod) == LIUQIN_SC_OK);
    assert(memcmp(key_a, key_mod, 32u) != 0);

    ps2 = ps; ps2.ubwc_enabled = 0u;
    assert(liuqin_sc_compute_cache_key(air_blob, sizeof(air_blob), entry, (uint32_t)strlen(entry),
                                       &ps2, specs_a, 3u, key_mod) == LIUQIN_SC_OK);
    assert(memcmp(key_a, key_mod, 32u) != 0);

    ps2 = ps; ps2.msaa_samples = 4u;
    assert(liuqin_sc_compute_cache_key(air_blob, sizeof(air_blob), entry, (uint32_t)strlen(entry),
                                       &ps2, specs_a, 3u, key_mod) == LIUQIN_SC_OK);
    assert(memcmp(key_a, key_mod, 32u) != 0);

    specs_b[0].raw_value = 0ULL;
    assert(liuqin_sc_compute_cache_key(air_blob, sizeof(air_blob), entry, (uint32_t)strlen(entry),
                                       &ps, specs_b, 3u, key_mod) == LIUQIN_SC_OK);
    assert(memcmp(key_a, key_mod, 32u) != 0);

    /* Duplicate spec constant index MUST be rejected */
    LiuqinScSpecConst dup_specs[2] = {
        { 3u, LIUQIN_SC_SPEC_UINT32, 1ULL },
        { 3u, LIUQIN_SC_SPEC_UINT32, 2ULL }
    };
    assert(liuqin_sc_compute_cache_key(air_blob, sizeof(air_blob), entry, (uint32_t)strlen(entry),
                                       &ps, dup_specs, 2u, key_mod) == LIUQIN_SC_ERR_DUP_SPEC_CONST);

    /* 3. HELLO_REQ / HELLO_RSP encode/decode */
    uint8_t wire[4096];
    size_t wlen = 0u;
    LiuqinScHelloReq hreq = { 1ULL, 0u, 1u, LIUQIN_SC_GPU_ID_ADRENO730, 4242u,
                              LIUQIN_SC_CAP_AIR_TO_NIR | LIUQIN_SC_CAP_NIR_TO_IR3_A730 };
    LiuqinScHelloReq hreq_dec;
    assert(liuqin_sc_encode_hello_req(&hreq, wire, sizeof(wire), &wlen) == LIUQIN_SC_OK);
    assert(liuqin_sc_decode_hello_req(wire, wlen, &hreq_dec) == LIUQIN_SC_OK);
    assert(hreq_dec.expected_gpu_id == LIUQIN_SC_GPU_ID_ADRENO730 && hreq_dec.client_pid == 4242u);

    LiuqinScHelloRsp hrsp = { 1ULL, 0u, LIUQIN_SC_OK, LIUQIN_SC_GPU_ID_ADRENO730,
                              LIUQIN_SC_IR3_ISA_GEN_A7XX, 1u,
                              LIUQIN_SC_CAP_AIR_TO_NIR | LIUQIN_SC_CAP_NIR_TO_IR3_A730 | LIUQIN_SC_CAP_UBWC4_OPT,
                              LIUQIN_SC_IPC_MAX_AIR_BYTES };
    LiuqinScHelloRsp hrsp_dec;
    assert(liuqin_sc_encode_hello_rsp(&hrsp, wire, sizeof(wire), &wlen) == LIUQIN_SC_OK);
    assert(liuqin_sc_decode_hello_rsp(wire, wlen, &hrsp_dec) == LIUQIN_SC_OK);
    assert(hrsp_dec.gpu_id == LIUQIN_SC_GPU_ID_ADRENO730 && hrsp_dec.ir3_isa_gen == 7u);

    /* 4. COMPILE_REQ round-trip + exhaustive single-bit CRC corruption rejection */
    LiuqinScCompileReq creq;
    memset(&creq, 0, sizeof(creq));
    creq.request_id     = 99ULL;
    creq.flags          = LIUQIN_SC_FRAME_FLAG_PRIORITY;
    creq.state          = ps;
    creq.entry_name     = entry;
    creq.entry_len      = (uint32_t)strlen(entry);
    creq.spec_count     = 3u;
    memcpy(creq.spec_consts, specs_a, sizeof(specs_a));
    creq.air_data       = air_blob;
    creq.air_bytes      = sizeof(air_blob);

    assert(liuqin_sc_encode_compile_req(&creq, wire, sizeof(wire), &wlen) == LIUQIN_SC_OK);
    LiuqinScCompileReq creq_dec;
    assert(liuqin_sc_decode_compile_req(wire, wlen, &creq_dec) == LIUQIN_SC_OK);
    assert(creq_dec.request_id == 99ULL && creq_dec.state.gpu_id == LIUQIN_SC_GPU_ID_ADRENO730);
    assert(creq_dec.entry_len == creq.entry_len &&
           memcmp(creq_dec.entry_name, entry, creq.entry_len) == 0);
    assert(creq_dec.spec_count == 3u && creq_dec.spec_consts[0].index == 0u &&
           creq_dec.spec_consts[1].index == 2u && creq_dec.spec_consts[2].index == 5u);
    assert(creq_dec.air_bytes == sizeof(air_blob) &&
           memcmp(creq_dec.air_data, air_blob, sizeof(air_blob)) == 0);

    /* Truncation & trailing garbage rejected */
    assert(liuqin_sc_decode_compile_req(wire, wlen - 1u, &creq_dec) == LIUQIN_SC_ERR_TOO_SMALL);
    wire[wlen] = 0xAAu;
    assert(liuqin_sc_decode_compile_req(wire, wlen + 1u, &creq_dec) == LIUQIN_SC_ERR_TRAILING_BYTES);

    /* Every single byte bit-flip across the entire frame MUST be rejected */
    for (size_t idx = 0u; idx < wlen; ++idx) {
        wire[idx] ^= 0x01u;
        assert(liuqin_sc_decode_compile_req(wire, wlen, &creq_dec) != LIUQIN_SC_OK);
        wire[idx] ^= 0x01u;
    }

    /* Reject embedded NUL in entry name */
    creq.entry_name = "bad\0name";
    creq.entry_len  = 8u;
    assert(liuqin_sc_encode_compile_req(&creq, wire, sizeof(wire), &wlen) == LIUQIN_SC_ERR_BAD_ENTRY_NAME);

    /* 5. COMPILE_RSP round-trip + IR3 8-byte alignment & register limit checks */
    static const uint8_t ir3_code[32] = { 0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77 };
    const char *diag = "ir3: ok (24 full regs, 0 spills)";
    LiuqinScCompileRsp crsp;
    memset(&crsp, 0, sizeof(crsp));
    crsp.request_id       = 99ULL;
    crsp.msg_type         = LIUQIN_SC_MSG_COMPILE_RSP;
    crsp.compile_status   = LIUQIN_SC_OK;
    crsp.gpu_id           = LIUQIN_SC_GPU_ID_ADRENO730;
    memcpy(crsp.cache_key, key_a, 32u);
    crsp.ir3_binary       = ir3_code;
    crsp.ir3_bytes        = sizeof(ir3_code);
    crsp.diag_text        = diag;
    crsp.diag_bytes       = (uint32_t)strlen(diag);
    crsp.full_regs        = 24u;
    crsp.half_regs        = 12u;
    crsp.const_len_vec4   = 8u;
    crsp.shared_mem_bytes = 4096u;
    crsp.branchstack      = 2u;
    crsp.cache_hit        = false;
    crsp.compile_time_us  = 1450ULL;

    assert(liuqin_sc_encode_compile_rsp(&crsp, wire, sizeof(wire), &wlen) == LIUQIN_SC_OK);
    LiuqinScCompileRsp crsp_dec;
    assert(liuqin_sc_decode_compile_rsp(wire, wlen, &crsp_dec) == LIUQIN_SC_OK);
    assert(crsp_dec.compile_status == LIUQIN_SC_OK && crsp_dec.ir3_bytes == 32u &&
           memcmp(crsp_dec.cache_key, key_a, 32u) == 0 && crsp_dec.full_regs == 24u);

    /* Reject unaligned IR3 binary length (not multiple of 8 bytes) and A730 reg overflow */
    crsp.ir3_bytes = 12u;
    assert(liuqin_sc_encode_compile_rsp(&crsp, wire, sizeof(wire), &wlen) == LIUQIN_SC_ERR_BAD_IR3_ALIGN);
    crsp.ir3_bytes = 32u;
    crsp.full_regs = LIUQIN_SC_A730_MAX_FULL_REGS + 1u;
    assert(liuqin_sc_encode_compile_rsp(&crsp, wire, sizeof(wire), &wlen) == LIUQIN_SC_ERR_BAD_STATE);

    /* 6. CACHE_QUERY_REQ / CACHE_QUERY_RSP (miss + hit) */
    LiuqinScCacheQueryReq qreq;
    memset(&qreq, 0, sizeof(qreq));
    qreq.request_id      = 100ULL;
    qreq.gpu_id          = LIUQIN_SC_GPU_ID_ADRENO730;
    qreq.nir_ir3_abi_rev = 1u;
    memcpy(qreq.cache_key, key_a, 32u);
    assert(liuqin_sc_encode_cache_query_req(&qreq, wire, sizeof(wire), &wlen) == LIUQIN_SC_OK);
    LiuqinScCacheQueryReq qreq_dec;
    assert(liuqin_sc_decode_cache_query_req(wire, wlen, &qreq_dec) == LIUQIN_SC_OK);
    assert(memcmp(qreq_dec.cache_key, key_a, 32u) == 0);

    crsp.full_regs = 0u; crsp.half_regs = 0u;
    crsp.msg_type = LIUQIN_SC_MSG_CACHE_QUERY_RSP;
    crsp.compile_status = LIUQIN_SC_STATUS_CACHE_MISS;
    crsp.ir3_binary = NULL; crsp.ir3_bytes = 0u;
    crsp.diag_text = NULL; crsp.diag_bytes = 0u;
    assert(liuqin_sc_encode_compile_rsp(&crsp, wire, sizeof(wire), &wlen) == LIUQIN_SC_OK);
    assert(liuqin_sc_decode_compile_rsp(wire, wlen, &crsp_dec) == LIUQIN_SC_OK);
    assert(crsp_dec.msg_type == LIUQIN_SC_MSG_CACHE_QUERY_RSP &&
           crsp_dec.compile_status == LIUQIN_SC_STATUS_CACHE_MISS && !crsp_dec.cache_hit);
}

int main(void)
{
    test_pm4_type7_parity();
    test_ring_wrap_and_iova_validation();
    test_ubwc4_and_gmem_2mib_tiling();
    test_priority_queue_fences_and_hang_recovery();
    test_shader_compiler_ipc_c11();
    puts("PASS [C11 ASAN/UBSAN]: Adreno 730.1 PM4 Type-7, UBWC 4.0, 2 MiB GMEM, queue/watchdog, shader IPC");
    return 0;
}
'''


CPP17_TEST_SRC = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "LiuqinTurnipAbi.h"
#include "liuqin_shader_compiler_ipc.h"

struct FakeGpuHw {
    uint32_t wptr = 0u;
    uint32_t rptr = 0u;
    uint64_t fence = 0ULL;
    uint32_t doorbells = 0u;
    uint32_t barriers = 0u;
    uint32_t resets = 0u;
    int      resetRc = 0;
};

static void fake_doorbell(uint32_t wptr, void *ctx)
{
    auto *hw = static_cast<FakeGpuHw *>(ctx);
    hw->wptr = wptr;
    hw->doorbells++;
}

static int fake_read_rptr_fence(uint32_t *out_rptr, uint64_t *out_fence, void *ctx)
{
    auto *hw = static_cast<FakeGpuHw *>(ctx);
    *out_rptr  = hw->rptr;
    *out_fence = hw->fence;
    return 0;
}

static int fake_hw_reset(void *ctx)
{
    auto *hw = static_cast<FakeGpuHw *>(ctx);
    hw->resets++;
    if (hw->resetRc == 0) {
        hw->wptr = 0u;
        hw->rptr = 0u;
    }
    return hw->resetRc;
}

static void fake_wc_barrier(void *ctx)
{
    auto *hw = static_cast<FakeGpuHw *>(ctx);
    hw->barriers++;
}

int main()
{
    static uint32_t ringMem[256] = {};
    FakeGpuHw hw{};

    LiuqinTurnipHwHooks hooks{};
    hooks.ring_doorbell   = fake_doorbell;
    hooks.read_rptr_fence = fake_read_rptr_fence;
    hooks.hw_reset        = fake_hw_reset;
    hooks.wc_barrier      = fake_wc_barrier;
    hooks.ctx             = &hw;
    liuqin_turnip_bridge_set_hooks(&hooks);

    LiuqinTurnipBridgeConfig cfg{};
    cfg.ring_cfg.ring_cpu    = ringMem;
    cfg.ring_cfg.ring_iova   = 0x0001000000ULL;
    cfg.ring_cfg.ring_dwords = 256u;
    cfg.ring_cfg.fence_iova  = 0x0001004000ULL;
    cfg.ring_cfg.va_base     = LIUQIN_GPU_DEFAULT_VA_BASE;
    cfg.ring_cfg.va_limit    = LIUQIN_GPU_DEFAULT_VA_LIMIT;
    cfg.watchdog_timeout_ns  = 500000000ULL;
    cfg.watchdog_stall_ns    = 200000000ULL;

    assert(liuqin_turnip_bridge_init(&cfg) == LIUQIN_TURNIP_OK);

    LiuqinTurnipBridgeStatus st{};
    assert(liuqin_turnip_bridge_get_status(&st) == LIUQIN_TURNIP_OK);
    assert(st.initialized && st.chip_id == LIUQIN_GPU_CHIP_ID &&
           st.gmem_size == LIUQIN_GPU_GMEM_SIZE && st.ubwc_version == 4u &&
           st.smmu_page_size == 4096u && st.gpu_state == LIUQIN_GPU_STATE_READY);

    uint32_t ctxWs = 0u, ctxApp = 0u;
    assert(liuqin_turnip_bridge_create_context(10u, LIUQIN_TURNIP_PRIO_HIGH, &ctxWs) == LIUQIN_TURNIP_OK);
    assert(liuqin_turnip_bridge_create_context(20u, LIUQIN_TURNIP_PRIO_NORMAL, &ctxApp) == LIUQIN_TURNIP_OK);

    LiuqinTurnipSubmitReq req{};
    req.ctx_id = ctxApp;
    req.ib_count = 1u;
    req.ibs[0].iova = 0x0004000000ULL;
    req.ibs[0].dwords = 64u;
    req.ibs[0].level = LIUQIN_IB_LEVEL_1;
    req.flags = LIUQIN_SUBMIT_FLAG_IRQ_NOTIFY | LIUQIN_SUBMIT_FLAG_WC_BARRIER;

    uint64_t f1 = 0ULL, f2 = 0ULL;
    assert(liuqin_turnip_bridge_submit(&req, 1000ULL, &f1) == LIUQIN_TURNIP_OK);
    req.ctx_id = ctxWs;
    req.ibs[0].iova = 0x0004008000ULL;
    assert(liuqin_turnip_bridge_submit(&req, 1001ULL, &f2) == LIUQIN_TURNIP_OK);

    uint32_t dispatched = 0u;
    assert(liuqin_turnip_bridge_dispatch_pending(2000ULL, &dispatched) == LIUQIN_TURNIP_OK);
    assert(dispatched == 2u && hw.doorbells == 1u && hw.barriers == 1u && hw.wptr > 0u);
    assert(!liuqin_turnip_bridge_fence_signaled(f1) && !liuqin_turnip_bridge_fence_signaled(f2));

    /* Retire hw_seq=1 first (HIGH ctxWs f2 dispatched ahead of NORMAL ctxApp f1) */
    hw.rptr  = hw.wptr / 2u;
    hw.fence = 1ULL;
    uint32_t retired = 0u;
    assert(liuqin_turnip_bridge_poll_fences(4000ULL, &retired) == LIUQIN_TURNIP_OK);
    assert(retired == 1u);
    assert(liuqin_turnip_bridge_fence_signaled(f2) && !liuqin_turnip_bridge_fence_signaled(f1));

    /* Retire hw_seq=2 (NORMAL ctxApp f1) */
    hw.rptr  = hw.wptr;
    hw.fence = 2ULL;
    assert(liuqin_turnip_bridge_poll_fences(5000ULL, &retired) == LIUQIN_TURNIP_OK);
    assert(retired == 1u && liuqin_turnip_bridge_fence_signaled(f1));

    /* Simulate a GPU hang on ctxApp -> automatic bridge watchdog + HW reset recovery */
    uint64_t fHang = 0ULL;
    req.ctx_id = ctxApp;
    req.ibs[0].iova = 0x0004000000ULL;
    assert(liuqin_turnip_bridge_submit(&req, 100000ULL, &fHang) == LIUQIN_TURNIP_OK);
    assert(liuqin_turnip_bridge_dispatch_pending(100000ULL, &dispatched) == LIUQIN_TURNIP_OK && dispatched == 1u);

    LiuqinTurnipHangInfo hi{};
    bool recovered = false;
    assert(liuqin_turnip_bridge_check_hang_and_recover(700000000ULL, &hi, &recovered) == LIUQIN_TURNIP_OK);
    assert(hi.hung && hi.guilty_ctx_id == ctxApp && hi.guilty_fence == fHang);
    assert(recovered && hw.resets == 1u);

    assert(liuqin_turnip_bridge_get_status(&st) == LIUQIN_TURNIP_OK);
    assert(st.gpu_state == LIUQIN_GPU_STATE_READY && st.hang_count == 1u &&
           st.recovery_count == 1u && st.hw_reset_calls == 1u && st.rb_wptr == 0u);

    /* Verify liuqin_shader_compiler_ipc.h compiles & executes cleanly in C++17 */
    static const uint8_t sampleAir[16] = { 0x42, 0x43, 0xC0, 0xDE, 7, 3, 0, 1 };
    LiuqinScPipelineState ps{};
    ps.gpu_id          = LIUQIN_SC_GPU_ID_ADRENO730;
    ps.nir_ir3_abi_rev = 1u;
    ps.stage           = LIUQIN_SC_STAGE_TILE;
    ps.ubwc_version    = LIUQIN_SC_UBWC_VERSION_4_0;
    ps.ubwc_enabled    = 1u;
    ps.msaa_samples    = 1u;
    ps.gmem_tile_mode  = 1u;
    ps.color_rt_mask   = 0x03u;

    uint8_t k1[32] = {}, k2[32] = {};
    assert(liuqin_sc_compute_cache_key(sampleAir, sizeof(sampleAir), "tile_resolve", 12u,
                                       &ps, nullptr, 0u, k1) == LIUQIN_SC_OK);
    assert(liuqin_sc_compute_cache_key(sampleAir, sizeof(sampleAir), "tile_resolve", 12u,
                                       &ps, nullptr, 0u, k2) == LIUQIN_SC_OK);
    assert(memcmp(k1, k2, 32u) == 0);

    assert(liuqin_turnip_bridge_destroy_context(ctxWs) == LIUQIN_TURNIP_OK);
    assert(liuqin_turnip_bridge_destroy_context(ctxApp) == LIUQIN_TURNIP_OK);
    liuqin_turnip_bridge_shutdown();
    puts("PASS [C++17 ASAN/UBSAN]: LiuqinTurnipMetalBridge + liuqin_shader_compiler_ipc.h");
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


FORBIDDEN_RING_SYMBOLS = re.compile(
    r'(^|_)(malloc|calloc|realloc|free|aligned_alloc|posix_memalign|strdup|strndup|'
    r'IOMalloc|IOFree|kalloc|kfree|_Znwm|_Znam|_ZdlPv)$'
)


def verify_zero_alloc_symbols(obj_path: Path, compiler_label: str) -> None:
    res = subprocess.run(['nm', '-u', str(obj_path)], check=True, capture_output=True, text=True)
    undefs = [line.strip().split()[-1] for line in res.stdout.splitlines() if line.strip()]
    bad = [sym for sym in undefs if FORBIDDEN_RING_SYMBOLS.search(sym)]
    assert not bad, f'{obj_path.name} ({compiler_label}) imported dynamic allocation symbols: {bad}'
    print(f'PASS [Zero-Alloc {compiler_label}]: {obj_path.name} undefined symbols={undefs}')


def main() -> int:
    verify_hardware_alignment()

    ring_c = TURNIP_DIR / 'LiuqinTurnipRing.c'
    bridge_cpp = TURNIP_DIR / 'LiuqinTurnipMetalBridge.cpp'

    with tempfile.TemporaryDirectory(prefix='liuqin-turnip-metal-test-') as tmp:
        root = Path(tmp)

        # 1. C11 ASAN/UBSAN test (cc) + strict C11 compile audit (clang)
        c11_src = root / 'test_turnip_c11.c'
        c11_src.write_text(C11_TEST_SRC, encoding='utf-8')
        c11_exe = root / 'test_turnip_c11'
        subprocess.run(
            [
                'cc', '-std=c11', '-Wall', '-Wextra', '-Werror',
                '-fsanitize=address,undefined', '-g',
                f'-I{TURNIP_DIR}', f'-I{USERLAND_DIR}',
                str(ring_c), str(c11_src),
                '-o', str(c11_exe),
            ],
            check=True,
        )
        subprocess.run([str(c11_exe)], check=True)

        if shutil.which('clang'):
            c11_clang_exe = root / 'test_turnip_c11_clang'
            subprocess.run(
                [
                    'clang', '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror',
                    f'-I{TURNIP_DIR}', f'-I{USERLAND_DIR}',
                    str(ring_c), str(c11_src),
                    '-o', str(c11_clang_exe),
                ],
                check=True,
            )
            subprocess.run([str(c11_clang_exe)], check=True)

        # 2. C++17 ASAN/UBSAN integrated bridge + IPC test (c++) + clang++ -O2 audit
        cpp_src = root / 'test_turnip_cpp17.cpp'
        cpp_src.write_text(CPP17_TEST_SRC, encoding='utf-8')
        ring_obj = root / 'ring_asan.o'
        bridge_obj = root / 'bridge_asan.o'
        cpp_exe = root / 'test_turnip_cpp17'
        subprocess.run(
            [
                'cc', '-std=c11', '-Wall', '-Wextra', '-Werror',
                '-fsanitize=address,undefined', '-g',
                f'-I{TURNIP_DIR}',
                '-c', str(ring_c), '-o', str(ring_obj),
            ],
            check=True,
        )
        subprocess.run(
            [
                'c++', '-std=c++17', '-fno-exceptions', '-fno-rtti',
                '-Wall', '-Wextra', '-Werror', '-Woverloaded-virtual',
                '-fsanitize=address,undefined', '-g',
                f'-I{TURNIP_DIR}',
                '-c', str(bridge_cpp), '-o', str(bridge_obj),
            ],
            check=True,
        )
        subprocess.run(
            [
                'c++', '-std=c++17', '-fno-exceptions', '-fno-rtti',
                '-Wall', '-Wextra', '-Werror',
                '-fsanitize=address,undefined', '-g',
                f'-I{TURNIP_DIR}', f'-I{USERLAND_DIR}',
                str(ring_obj), str(bridge_obj), str(cpp_src),
                '-o', str(cpp_exe),
            ],
            check=True,
        )
        subprocess.run([str(cpp_exe)], check=True)

        if shutil.which('clang') and shutil.which('clang++'):
            ring_cl_o = root / 'ring_cl.o'
            bridge_cl_o = root / 'bridge_cl.o'
            cpp_cl_exe = root / 'test_turnip_cpp17_clang'
            subprocess.run(
                [
                    'clang', '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror',
                    f'-I{TURNIP_DIR}', '-c', str(ring_c), '-o', str(ring_cl_o),
                ],
                check=True,
            )
            subprocess.run(
                [
                    'clang++', '-std=c++17', '-O2', '-fno-exceptions', '-fno-rtti',
                    '-Wall', '-Wextra', '-Werror', '-Woverloaded-virtual',
                    f'-I{TURNIP_DIR}', '-c', str(bridge_cpp), '-o', str(bridge_cl_o),
                ],
                check=True,
            )
            subprocess.run(
                [
                    'clang++', '-std=c++17', '-O2', '-fno-exceptions', '-fno-rtti',
                    '-Wall', '-Wextra', '-Werror',
                    f'-I{TURNIP_DIR}', f'-I{USERLAND_DIR}',
                    str(ring_cl_o), str(bridge_cl_o), str(cpp_src),
                    '-o', str(cpp_cl_exe),
                ],
                check=True,
            )
            subprocess.run([str(cpp_cl_exe)], check=True)

        # 3. Zero dynamic-allocation symbol check on optimized LiuqinTurnipRing.o (cc & clang)
        for c_bin in (['cc'] + (['clang'] if shutil.which('clang') else [])):
            opt_o = root / f'LiuqinTurnipRing.{c_bin}.o'
            subprocess.run(
                [
                    c_bin, '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror',
                    f'-I{TURNIP_DIR}',
                    '-c', str(ring_c), '-o', str(opt_o),
                ],
                check=True,
            )
            verify_zero_alloc_symbols(opt_o, c_bin)

        # 4. -DKERNEL=1 compilation audit against XNU 12377 Kernel.framework stubs
        stub_dir = root / 'xnu-stubs'
        for rel, content in XNU_KERNEL_STUBS.items():
            dst = stub_dir / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            dst.write_text(content, encoding='utf-8')

        for k_cc in (['cc'] + (['clang'] if shutil.which('clang') else [])):
            k_ring_o = root / f'LiuqinTurnipRing.kernel.{k_cc}.o'
            subprocess.run(
                [
                    k_cc, '-std=c11', '-O2', '-DKERNEL=1', '-Wall', '-Wextra', '-Werror',
                    f'-I{TURNIP_DIR}',
                    '-c', str(ring_c), '-o', str(k_ring_o),
                ],
                check=True,
            )
            verify_zero_alloc_symbols(k_ring_o, f'{k_cc} -DKERNEL=1')

        for k_cxx in (['c++'] + (['clang++'] if shutil.which('clang++') else [])):
            subprocess.run(
                [
                    k_cxx, '-std=c++17', '-DKERNEL=1', '-fno-exceptions', '-fno-rtti',
                    '-Wall', '-Wextra', '-Werror', '-Woverloaded-virtual',
                    '-isystem', str(stub_dir), f'-I{TURNIP_DIR}',
                    '-c', str(bridge_cpp),
                    '-o', str(root / f'LiuqinTurnipMetalBridge.kernel.{k_cxx}.o'),
                ],
                check=True,
            )
            print(f'PASS [-DKERNEL=1 {k_cxx}]: LiuqinTurnipMetalBridge.cpp compiled cleanly against XNU 12377 stubs')

    print('PASS: Phase 3 Adreno 730.1 TurnipMetal ring, UBWC 4.0, 2 MiB GMEM, bridge, and shader IPC verified')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
