#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline host test suite for Phase 3 Display/KTZ8866 and Phase 4 Stage 0 Boot/Partitions.

Verifies:
  1. Hardware cross-check against boards/liuqin/board.toml, gop.toml, liuqin.dts, and LiuqinBacklight.cpp.
  2. C11 ASAN/UBSAN: LiuqinDisplayPipeline.c (dual-LM 900+900 split, 64x64 cursor 0/90/180/270 deg
     rotation & clipping, triple-buffered zero-copy swapchain fences at 60/120/144 Hz, 5 HiDPI modes,
     KTZ8866 CIE-1931 LUT monotonicity, 11-bit LSB/MSB packing, thermal/low-power cap, smooth ramp,
     blank/unblank) + boot/menu/liuqin_boot_guard.h (SHA-256 NIST vectors, CRC32 & corruption rejection,
     3-strike fallback LKG slot -> Android HyperOS 3, BOOT.BIN verifier, portrait/landscape touch & key FSM).
  3. C++17 ASAN/UBSAN: LiuqinDisplayBacklightBridge.cpp integrated with LiuqinDisplayPipeline.c
     plus C++17 header compilation of boot/menu/liuqin_boot_guard.h.
  4. -DKERNEL=1 compile check against XNU 12377 Kernel.framework stubs (c++ & clang++, -Werror).
  5. boot/config/multiboot.toml.in rendering & boot-args budget validation.
  6. tools/partition_plan.py dry-run planner across 512 GB, 256 GB, and 128 GB 4 KiB UFS GPT layouts.
"""
from __future__ import annotations

import importlib.util
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import tomllib

ROOT = Path(__file__).resolve().parents[2]
DPU_DIR = ROOT / 'drivers/soc/display/dpu'
BL_DIR = ROOT / 'drivers/board/liuqin/backlight'
BOOT_MENU_DIR = ROOT / 'boot/menu'
BOARD_TOML = ROOT / 'boards/liuqin/board.toml'
GOP_TOML = ROOT / 'boards/liuqin/gop.toml'
MULTIBOOT_TOML_IN = ROOT / 'boot/config/multiboot.toml.in'
PARTITION_PLAN_PY = ROOT / 'tools/partition_plan.py'


def verify_hardware_alignment() -> dict:
    board = tomllib.loads(BOARD_TOML.read_text(encoding='utf-8'))
    gop = tomllib.loads(GOP_TOML.read_text(encoding='utf-8'))

    assert board['display']['panel_width'] == 1800
    assert board['display']['panel_height'] == 2880
    assert board['display']['landscape_width'] == 2880
    assert board['display']['landscape_height'] == 1800
    assert board['display']['dpi'] == 309
    assert board['display']['default_hz'] == 120
    assert board['display']['supported_hz'] == [60, 120, 144]
    assert board['display']['backlight_addr'] == 0x11
    assert board['identity']['board_id'] == 0x10008
    assert board['identity']['soc_id'] == 531

    assert gop['arm-io']['gop-display']['u32']['panel-width'] == 1800
    assert gop['arm-io']['gop-display']['u32']['panel-height'] == 2880
    assert gop['arm-io']['gop-display']['u32']['framebuffer-width'] == 2880
    assert gop['arm-io']['gop-display']['u32']['framebuffer-height'] == 1800
    assert gop['arm-io']['gop-display']['u32']['framebuffer-stride'] == 11520
    assert gop['arm-io']['gop-display']['u64']['framebuffer-base'] == 0xB8000000
    assert gop['arm-io']['gop-display']['u64']['framebuffer-size'] == 0x02B00000
    return board


def verify_multiboot_template(board: dict) -> None:
    kernel_args = ' '.join(board['boot']['kernel_args'])
    max_bytes = board['boot']['max_boot_args_bytes']
    dummy_sha = 'a' * 64

    raw = MULTIBOOT_TOML_IN.read_text(encoding='utf-8')
    # Raw template itself must parse cleanly as valid TOML
    tomllib.loads(raw)

    rendered = (
        raw.replace('@KERNEL_ARGS@', kernel_args)
           .replace('@BOOT_BIN_SHA256@', dummy_sha)
           .replace('@TOUCH_FW@', '0')
    )
    cfg = tomllib.loads(rendered)

    assert cfg['platform']['board'] == 'liuqin'
    assert cfg['platform']['board_id'] == board['identity']['board_id']
    assert cfg['platform']['soc_id'] == board['identity']['soc_id']
    assert cfg['platform']['panel_width'] == 1800
    assert cfg['platform']['panel_height'] == 2880
    assert cfg['platform']['supported_hz'] == [60, 120, 144]

    assert cfg['partitions']['sector_size'] == 4096
    assert cfg['partitions']['esp_label'] == 'macos_esp'
    assert cfg['partitions']['esp_size_mib'] == 512
    assert cfg['partitions']['nvram_label'] == 'macos_nvram'
    assert cfg['partitions']['nvram_size_mib'] == 16
    assert cfg['partitions']['apfs_label'] == 'macos'

    assert cfg['guard']['magic'] == 'LQBG'
    assert cfg['guard']['max_attempts'] == 3
    assert cfg['guard']['fallback_target'] == 'android'
    assert cfg['overlay']['magic'] == 'LQBN'
    assert cfg['overlay']['readonly'] is True
    assert cfg['overlay']['expected_sha256'] == dummy_sha

    entries = cfg['entry']
    assert [e['id'] for e in entries] == ['macos', 'android', 'macos-safe', 'recovery']
    for e in entries:
        if 'args' in e:
            blen = len(e['args'].encode('ascii'))
            assert blen <= max_bytes, f'Entry {e["id"]} args {blen} > {max_bytes}'
            assert 'data-reset=1' not in e['args']

    print('PASS [Config]: boot/config/multiboot.toml.in aligned with board.toml and boot-args budget')


C11_TEST_SRC = r'''
#include <assert.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "LiuqinDisplayPipeline.h"
#include "liuqin_boot_guard.h"

static void test_refresh_and_hidpi(void)
{
    assert(liuqin_display_refresh_hz_supported(60u));
    assert(liuqin_display_refresh_hz_supported(120u));
    assert(liuqin_display_refresh_hz_supported(144u));
    assert(!liuqin_display_refresh_hz_supported(0u));
    assert(!liuqin_display_refresh_hz_supported(90u));
    assert(!liuqin_display_refresh_hz_supported(240u));

    const LiuqinRefreshProfile *p60  = liuqin_display_get_refresh_profile(60u);
    const LiuqinRefreshProfile *p120 = liuqin_display_get_refresh_profile(120u);
    const LiuqinRefreshProfile *p144 = liuqin_display_get_refresh_profile(144u);
    assert(p60 && p120 && p144);
    assert(p60->timing_id == LIUQIN_TIMING_ID_60HZ);
    assert(p120->timing_id == LIUQIN_TIMING_ID_120HZ);
    assert(p144->timing_id == LIUQIN_TIMING_ID_144HZ);
    assert(liuqin_display_get_refresh_profile_by_id(LIUQIN_TIMING_ID_144HZ) == p144);
    assert(liuqin_display_get_refresh_profile_by_id(9999u) == NULL);
    assert(p120->panel_w == 1800u && p120->panel_h == 2880u);
    assert(p120->active_w == 2880u && p120->active_h == 1800u);
    assert(p60->frame_period_ns > p120->frame_period_ns);
    assert(p120->frame_period_ns > p144->frame_period_ns);
    assert(p144->pixel_clock_hz == (uint64_t)p144->h_total * (uint64_t)p144->v_total * 144ULL);

    /* HiDPI scaling table: 5 exact 16:10 modes, default = 1440x900 @2x */
    assert(liuqin_hidpi_mode_count() == 5u);
    const LiuqinHidpiMode *def = liuqin_hidpi_default_mode();
    assert(def && def->logical_width == 1440u && def->logical_height == 900u &&
           def->backing_width == 2880u && def->backing_height == 1800u &&
           def->scale_factor == 2u && def->is_hidpi && def->is_default);

    static const uint32_t exp[5][5] = {
        { 2880u, 1800u, 2880u, 1800u, 1u },
        { 1440u,  900u, 2880u, 1800u, 2u },
        { 1680u, 1050u, 3360u, 2100u, 2u },
        { 1920u, 1200u, 3840u, 2400u, 2u },
        { 1280u,  800u, 2560u, 1600u, 2u },
    };
    for (uint32_t i = 0u; i < 5u; ++i) {
        const LiuqinHidpiMode *m = liuqin_hidpi_get_mode(i);
        assert(m != NULL);
        assert(m->logical_width == exp[i][0] && m->logical_height == exp[i][1]);
        assert(m->backing_width == exp[i][2] && m->backing_height == exp[i][3]);
        assert(m->scale_factor == exp[i][4]);
        assert(m->logical_width * 10u == m->logical_height * 16u); /* exact 16:10 */
        assert(liuqin_hidpi_find_mode(exp[i][0], exp[i][1], exp[i][4]) == m);
    }
    assert(liuqin_hidpi_get_mode(5u) == NULL);
    assert(liuqin_hidpi_find_mode(1024u, 768u, 1u) == NULL);
}

static void test_dual_lm_splitting(void)
{
    LiuqinDpuPlaneReq req;
    LiuqinDpuDualLmPlan plan;

    /* 1. Full-screen 1800x2880 plane splits cleanly into 900 + 900 columns */
    memset(&req, 0, sizeof(req));
    req.iova         = 0xB8000000ULL;
    req.surface_w    = 1800u;
    req.surface_h    = 2880u;
    req.stride_bytes = 1800u * 4u;
    req.bpp          = 4u;
    req.src_x = 0u; req.src_y = 0u; req.src_w = 1800u; req.src_h = 2880u;
    req.dst_x = 0;  req.dst_y = 0;  req.dst_w = 1800u; req.dst_h = 2880u;
    req.left_pipe    = LIUQIN_SSPP_VIG0;
    req.right_pipe   = LIUQIN_SSPP_VIG1;

    assert(liuqin_dpu_split_plane_dual_lm(&req, &plan) == LIUQIN_DISP_OK);
    assert(plan.visible && plan.spans_seam && plan.lm_mask == 0x3u);
    assert(plan.left.enabled && plan.right.enabled);
    assert(plan.left.lm_index == 0u && plan.left.panel_dst_x == 0u && plan.left.lm_dst_x == 0u);
    assert(plan.left.dst_w == 900u && plan.left.src_x == 0u && plan.left.src_w == 900u);
    assert(plan.left.fetch_iova == 0xB8000000ULL);
    assert(plan.right.lm_index == 1u && plan.right.panel_dst_x == 900u && plan.right.lm_dst_x == 0u);
    assert(plan.right.dst_w == 900u && plan.right.src_x == 900u && plan.right.src_w == 900u);
    assert(plan.right.fetch_iova == 0xB8000000ULL + 900ULL * 4ULL);
    assert(plan.ctl_flush_mask == (LIUQIN_DPU_FLUSH_VIG0 | LIUQIN_DPU_FLUSH_VIG1 |
                                   LIUQIN_DPU_FLUSH_LM0 | LIUQIN_DPU_FLUSH_LM1));

    /* 2. Plane spanning the 900 px seam: dst [700..1200) -> Left [700..900) w=200, Right [0..300) w=300 */
    req.src_x = 40u; req.src_y = 10u; req.src_w = 500u; req.src_h = 400u;
    req.dst_x = 700; req.dst_y = 200; req.dst_w = 500u; req.dst_h = 400u;
    assert(liuqin_dpu_split_plane_dual_lm(&req, &plan) == LIUQIN_DISP_OK);
    assert(plan.visible && plan.spans_seam && plan.lm_mask == 0x3u);
    assert(plan.left.panel_dst_x == 700u && plan.left.lm_dst_x == 700u && plan.left.dst_w == 200u);
    assert(plan.left.src_x == 40u && plan.left.src_w == 200u && plan.left.src_y == 10u);
    assert(plan.left.fetch_iova == req.iova + 10ULL * req.stride_bytes + 40ULL * 4ULL);
    assert(plan.right.panel_dst_x == 900u && plan.right.lm_dst_x == 0u && plan.right.dst_w == 300u);
    assert(plan.right.src_x == 240u && plan.right.src_w == 300u && plan.right.src_y == 10u);
    assert(plan.right.fetch_iova == req.iova + 10ULL * req.stride_bytes + 240ULL * 4ULL);

    /* 3. Left-only plane [100..500) -> only LM0 */
    req.dst_x = 100; req.dst_w = 400u; req.src_w = 400u;
    assert(liuqin_dpu_split_plane_dual_lm(&req, &plan) == LIUQIN_DISP_OK);
    assert(plan.visible && !plan.spans_seam && plan.lm_mask == 0x1u);
    assert(plan.left.enabled && !plan.right.enabled);
    assert(plan.left.lm_dst_x == 100u && plan.left.dst_w == 400u);

    /* 4. Right-only plane [1050..1450) -> only LM1, lm_dst_x = 150 */
    req.dst_x = 1050; req.dst_w = 400u; req.src_w = 400u;
    assert(liuqin_dpu_split_plane_dual_lm(&req, &plan) == LIUQIN_DISP_OK);
    assert(plan.visible && !plan.spans_seam && plan.lm_mask == 0x2u);
    assert(!plan.left.enabled && plan.right.enabled);
    assert(plan.right.panel_dst_x == 1050u && plan.right.lm_dst_x == 150u && plan.right.dst_w == 400u);

    /* 5. Negative top-left clipping */
    req.src_x = 0u; req.src_y = 0u; req.src_w = 200u; req.src_h = 100u;
    req.dst_x = -50; req.dst_y = -20; req.dst_w = 200u; req.dst_h = 100u;
    assert(liuqin_dpu_split_plane_dual_lm(&req, &plan) == LIUQIN_DISP_OK);
    assert(plan.visible && !plan.spans_seam && plan.left.enabled);
    assert(plan.left.panel_dst_x == 0u && plan.left.dst_y == 0u);
    assert(plan.left.dst_w == 150u && plan.left.dst_h == 80u);
    assert(plan.left.src_x == 50u && plan.left.src_y == 20u);
    assert(plan.left.src_w == 150u && plan.left.src_h == 80u);

    /* 6. Completely off-screen */
    req.dst_x = 1800; req.dst_y = 0; req.dst_w = 100u; req.dst_h = 100u;
    assert(liuqin_dpu_split_plane_dual_lm(&req, &plan) == LIUQIN_DISP_OK);
    assert(!plan.visible && !plan.left.enabled && !plan.right.enabled && plan.lm_mask == 0u);

    /* 7. Reject identical pipe across seam, zero IOVA, bad stride */
    req.dst_x = 850; req.dst_w = 100u; req.src_w = 100u;
    req.right_pipe = req.left_pipe;
    assert(liuqin_dpu_split_plane_dual_lm(&req, &plan) == LIUQIN_DISP_ERR_INVALID_ARG);
    req.right_pipe = LIUQIN_SSPP_VIG1;
    req.iova = 0ULL;
    assert(liuqin_dpu_split_plane_dual_lm(&req, &plan) == LIUQIN_DISP_ERR_ZERO_COPY);
    req.iova = 0xB8000000ULL;
    req.stride_bytes = 100u;
    assert(liuqin_dpu_split_plane_dual_lm(&req, &plan) == LIUQIN_DISP_ERR_BOUNDS);
}

static void test_hardware_cursor(void)
{
    static uint32_t img0[LIUQIN_CURSOR_PIXELS];
    static uint32_t img90[LIUQIN_CURSOR_PIXELS];
    static uint32_t img180[LIUQIN_CURSOR_PIXELS];
    static uint32_t img270[LIUQIN_CURSOR_PIXELS];
    static uint32_t tmpA[LIUQIN_CURSOR_PIXELS];
    static uint32_t tmpB[LIUQIN_CURSOR_PIXELS];

    for (uint32_t y = 0u; y < 64u; ++y) {
        for (uint32_t x = 0u; x < 64u; ++x) {
            img0[y * 64u + x] = 0xFF000000u | (y << 8u) | x;
        }
    }

    uint32_t hx = 0u, hy = 0u;
    assert(liuqin_cursor_rotate_argb8888(img0, tmpA, LIUQIN_ROT_0, 5u, 11u, &hx, &hy) == LIUQIN_DISP_OK);
    assert(memcmp(img0, tmpA, sizeof(img0)) == 0 && hx == 5u && hy == 11u);

    assert(liuqin_cursor_rotate_argb8888(img0, img90, LIUQIN_ROT_90, 5u, 11u, &hx, &hy) == LIUQIN_DISP_OK);
    assert(hx == 52u && hy == 5u);
    assert(img90[0u * 64u + 63u] == img0[0u]);              /* (0,0) -> (63,0) */
    assert(img90[5u * 64u + 52u] == img0[11u * 64u + 5u]);  /* hotspot pixel moves to rotated hotspot */

    assert(liuqin_cursor_rotate_argb8888(img0, img180, LIUQIN_ROT_180, 5u, 11u, &hx, &hy) == LIUQIN_DISP_OK);
    assert(hx == 58u && hy == 52u);
    assert(img180[63u * 64u + 63u] == img0[0u]);

    assert(liuqin_cursor_rotate_argb8888(img0, img270, LIUQIN_ROT_270, 5u, 11u, &hx, &hy) == LIUQIN_DISP_OK);
    assert(hx == 11u && hy == 58u);
    assert(img270[63u * 64u + 0u] == img0[0u]);

    /* Verify Z4 rotation group closure: 2x90 == 180, 3x90 == 270, 4x90 == identity */
    assert(liuqin_cursor_rotate_argb8888(img90, tmpA, LIUQIN_ROT_90, 0u, 0u, NULL, NULL) == LIUQIN_DISP_OK);
    assert(memcmp(tmpA, img180, sizeof(img0)) == 0);
    assert(liuqin_cursor_rotate_argb8888(tmpA, tmpB, LIUQIN_ROT_90, 0u, 0u, NULL, NULL) == LIUQIN_DISP_OK);
    assert(memcmp(tmpB, img270, sizeof(img0)) == 0);
    assert(liuqin_cursor_rotate_argb8888(tmpB, tmpA, LIUQIN_ROT_90, 0u, 0u, NULL, NULL) == LIUQIN_DISP_OK);
    assert(memcmp(tmpA, img0, sizeof(img0)) == 0);

    /* Reject aliasing and out-of-range hotspot */
    assert(liuqin_cursor_rotate_argb8888(img0, img0, LIUQIN_ROT_90, 0u, 0u, NULL, NULL) == LIUQIN_DISP_ERR_INVALID_ARG);
    assert(liuqin_cursor_rotate_argb8888(img0, tmpA, LIUQIN_ROT_90, 64u, 0u, NULL, NULL) == LIUQIN_DISP_ERR_INVALID_ARG);

    /* Placement straddling the x=900 dual-LM seam under 0 deg portrait */
    LiuqinCursorConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.iova    = 0xBA000000ULL;
    cfg.pos_x   = 880;
    cfg.pos_y   = 500;
    cfg.hot_x   = 4u;
    cfg.hot_y   = 6u;
    cfg.visible = true;

    LiuqinCursorPlacement pl;
    assert(liuqin_cursor_place(&cfg, LIUQIN_ROT_0, LIUQIN_SSPP_DMA0, LIUQIN_SSPP_DMA1, &pl) == LIUQIN_DISP_OK);
    assert(pl.visible && pl.lm_plan.spans_seam);
    assert(pl.panel_box_x == 876 && pl.panel_box_y == 494);
    assert(pl.panel_hot_x == 880 && pl.panel_hot_y == 500);
    assert(pl.lm_plan.left.dst_w == 24u && pl.lm_plan.right.dst_w == 40u);
    assert(pl.lm_plan.left.dst_w + pl.lm_plan.right.dst_w == 64u);

    /* Placement in 90 deg landscape (2880x1800) straddling seam: ly near 900 -> panel x near 900 */
    cfg.pos_x = 1200;
    cfg.pos_y = 890;
    cfg.hot_x = 10u;
    cfg.hot_y = 10u;
    assert(liuqin_cursor_place(&cfg, LIUQIN_ROT_90, LIUQIN_SSPP_DMA0, LIUQIN_SSPP_DMA1, &pl) == LIUQIN_DISP_OK);
    assert(pl.visible && pl.lm_plan.spans_seam);
    assert(pl.panel_hot_x == (1799 - 890) && pl.panel_hot_y == 1200);
    assert(pl.lm_plan.left.dst_w + pl.lm_plan.right.dst_w == 64u);

    /* Edge clipping under 270 deg landscape (top-left desktop corner clips cleanly at panel bottom) */
    cfg.pos_x = 5;
    cfg.pos_y = 5;
    cfg.hot_x = 20u;
    cfg.hot_y = 20u;
    assert(liuqin_cursor_place(&cfg, LIUQIN_ROT_270, LIUQIN_SSPP_DMA0, LIUQIN_SSPP_DMA1, &pl) == LIUQIN_DISP_OK);
    assert(pl.visible && !pl.lm_plan.spans_seam);
    assert(pl.panel_hot_x == 5 && pl.panel_hot_y == (2879 - 5));
    assert(pl.lm_plan.left.dst_w == 49u && pl.lm_plan.left.dst_h == 49u);

    /* 180 deg hotspot consistency check */
    cfg.pos_x = 900;
    cfg.pos_y = 1000;
    cfg.hot_x = 5u;
    cfg.hot_y = 8u;
    assert(liuqin_cursor_place(&cfg, LIUQIN_ROT_180, LIUQIN_SSPP_DMA0, LIUQIN_SSPP_DMA1, &pl) == LIUQIN_DISP_OK);
    assert(pl.visible && pl.panel_hot_x == (1799 - 900) && pl.panel_hot_y == (2879 - 1000));

    /* Hidden cursor */
    cfg.visible = false;
    assert(liuqin_cursor_place(&cfg, LIUQIN_ROT_90, LIUQIN_SSPP_DMA0, LIUQIN_SSPP_DMA1, &pl) == LIUQIN_DISP_OK);
    assert(!pl.visible);
}

static void test_swapchain_zero_copy(void)
{
    LiuqinSwapchain sc;
    assert(liuqin_swapchain_init(&sc, 90u, 1800u, 2880u, 1800u * 4u) == LIUQIN_DISP_ERR_UNSUPPORTED);
    assert(liuqin_swapchain_init(&sc, 120u, 1800u, 2880u, 1800u * 4u) == LIUQIN_DISP_OK);

    /* Zero IOVA rejected (zero-copy enforcement) */
    assert(liuqin_swapchain_register_buffer(&sc, 0u, 0ULL, 0ULL, 1800u, 2880u, 1800u * 4u, LIUQIN_FMT_BGRX8888)
           == LIUQIN_DISP_ERR_ZERO_COPY);

    for (uint32_t i = 0u; i < LIUQIN_SWAPCHAIN_DEPTH; ++i) {
        const uint64_t iova = 0xB8000000ULL + (uint64_t)i * 0x01800000ULL;
        assert(liuqin_swapchain_register_buffer(&sc, i, iova, iova, 1800u, 2880u, 1800u * 4u, LIUQIN_FMT_BGRX8888)
               == LIUQIN_DISP_OK);
    }

    uint32_t s0 = 99u, s1 = 99u, s2 = 99u, s3 = 99u;
    uint64_t f0 = 0u, f1 = 0u, f2 = 0u, f3 = 0u;
    LiuqinVsyncResult vr;

    /* Frame 1: acquire slot 0, reject stale fence, queue, latch on vsync */
    assert(liuqin_swapchain_acquire(&sc, &s0, &f0) == LIUQIN_DISP_OK);
    assert(liuqin_swapchain_queue(&sc, s0, f0 + 1u, 1000ULL) == LIUQIN_DISP_ERR_FENCE);
    assert(liuqin_swapchain_queue(&sc, s0, f0, 1000ULL) == LIUQIN_DISP_OK);
    /* Cannot release QUEUED slot */
    assert(liuqin_swapchain_release(&sc, s0, f0) == LIUQIN_DISP_ERR_STATE);

    assert(liuqin_swapchain_vsync_retire(&sc, 8333333ULL, &vr) == LIUQIN_DISP_OK);
    assert(vr.flipped && !vr.retired && vr.scanning_slot == s0 && vr.scanning_fence == f0);
    assert(vr.scanout_plan.visible && vr.scanout_plan.spans_seam);
    assert(vr.scanout_plan.left.dst_w == 900u && vr.scanout_plan.right.dst_w == 900u);
    /* Cannot release actively SCANNING slot */
    assert(liuqin_swapchain_release(&sc, s0, f0) == LIUQIN_DISP_ERR_STATE);

    /* Triple-buffering: slot 0 scanning, acquire & queue slot 1 and acquire slot 2 simultaneously */
    assert(liuqin_swapchain_acquire(&sc, &s1, &f1) == LIUQIN_DISP_OK && s1 != s0);
    assert(liuqin_swapchain_queue(&sc, s1, f1, 9000000ULL) == LIUQIN_DISP_OK);
    assert(liuqin_swapchain_acquire(&sc, &s2, &f2) == LIUQIN_DISP_OK && s2 != s0 && s2 != s1);
    /* All 3 slots busy now -> 4th acquire returns BUSY */
    assert(liuqin_swapchain_acquire(&sc, &s3, &f3) == LIUQIN_DISP_ERR_BUSY);
    assert(sc.acquire_busy_count == 1ULL);

    /* Vsync 2 latches slot 1 and retires slot 0 */
    assert(liuqin_swapchain_vsync_retire(&sc, 16666666ULL, &vr) == LIUQIN_DISP_OK);
    assert(vr.flipped && vr.retired);
    assert(vr.scanning_slot == s1 && vr.scanning_fence == f1);
    assert(vr.retired_slot == s0 && vr.retired_fence == f0);
    /* Wrong fence cannot release slot 0 */
    assert(liuqin_swapchain_release(&sc, s0, f1) == LIUQIN_DISP_ERR_FENCE);
    assert(liuqin_swapchain_release(&sc, s0, f0) == LIUQIN_DISP_OK);

    /* Switch refresh rates 120 -> 144 -> 60 Hz cleanly */
    assert(liuqin_swapchain_set_refresh_hz(&sc, 144u) == LIUQIN_DISP_OK);
    assert(sc.refresh_hz == 144u && sc.frame_period_ns == 6944444u);
    assert(liuqin_swapchain_set_refresh_hz(&sc, 60u) == LIUQIN_DISP_OK);
    assert(sc.refresh_hz == 60u && sc.frame_period_ns == 16666667u);
    assert(liuqin_swapchain_set_refresh_hz(&sc, 75u) == LIUQIN_DISP_ERR_UNSUPPORTED);

    /* Queue slot 2, flip, idle vsync keeps scanning slot undisturbed */
    assert(liuqin_swapchain_queue(&sc, s2, f2, 20000000ULL) == LIUQIN_DISP_OK);
    assert(liuqin_swapchain_vsync_retire(&sc, 33333334ULL, &vr) == LIUQIN_DISP_OK);
    assert(vr.flipped && vr.retired && vr.scanning_slot == s2 && vr.retired_slot == s1);
    assert(liuqin_swapchain_release(&sc, s1, f1) == LIUQIN_DISP_OK);

    assert(liuqin_swapchain_vsync_retire(&sc, 50000001ULL, &vr) == LIUQIN_DISP_OK);
    assert(!vr.flipped && !vr.retired && vr.scanning_slot == s2);
    assert(sc.flips_completed == 3ULL && sc.zero_copy_flips == 3ULL && sc.cpu_copy_bytes == 0ULL);
}

static void test_ktz8866_brightness_and_ramp(void)
{
    /* Exhaustive 11-bit KTZ8866 BL_BRT_LSB [2:0] / BL_BRT_MSB [7:0] bit packing */
    for (uint32_t lvl = 0u; lvl <= LIUQIN_KTZ8866_MAX_LEVEL; ++lvl) {
        LiuqinKtz8866Regs r;
        liuqin_ktz8866_pack_regs((uint16_t)lvl, &r);
        assert(r.level == lvl);
        assert((r.lsb & ~0x07u) == 0u);
        assert(r.lsb == (uint8_t)(lvl & 0x07u));
        assert(r.msb == (uint8_t)((lvl >> 3u) & 0xFFu));
        assert(liuqin_ktz8866_unpack_regs(r.lsb, r.msb) == lvl);
    }
    /* Clamp > 2047 */
    LiuqinKtz8866Regs clamp_r;
    liuqin_ktz8866_pack_regs(4000u, &clamp_r);
    assert(clamp_r.level == 2047u && clamp_r.lsb == 0x07u && clamp_r.msb == 0xFFu);

    /* Exhaustive CIE-1931 monotonicity over ALL 0..65535 inputs */
    assert(liuqin_ktz8866_u16_to_level(0u) == 0u);
    assert(liuqin_ktz8866_u16_to_level(1u) >= 1u);
    assert(liuqin_ktz8866_u16_to_level(65535u) == 2047u);
    uint16_t prev = 0u;
    for (uint32_t u = 0u; u <= 65535u; ++u) {
        const uint16_t cur = liuqin_ktz8866_u16_to_level((uint16_t)u);
        assert(cur >= prev && cur <= 2047u);
        prev = cur;
    }
    /* Verify perceptual CIE-1931 non-linearity (50% slider ~= 18.4% luminance ~= 377/2047) */
    const uint16_t mid = liuqin_ktz8866_u16_to_level(32768u);
    assert(mid >= 370u && mid <= 385u);
    const uint16_t q1 = liuqin_ktz8866_u16_to_level(16384u);
    assert(q1 >= 85u && q1 <= 95u);
    const uint16_t q3 = liuqin_ktz8866_u16_to_level(49152u);
    assert(q3 >= 980u && q3 <= 996u);

    /* Exhaustive 0..1024 monotonicity */
    prev = 0u;
    for (uint32_t v = 0u; v <= 1024u; ++v) {
        const uint16_t cur = liuqin_ktz8866_1024_to_level(v);
        assert(cur >= prev && cur <= 2047u);
        prev = cur;
    }
    assert(liuqin_ktz8866_1024_to_level(0u) == 0u);
    assert(liuqin_ktz8866_1024_to_level(1024u) == 2047u);

    /* Inverse mapping round-trip consistency */
    assert(liuqin_ktz8866_level_to_u16(0u) == 0u);
    assert(liuqin_ktz8866_level_to_u16(2047u) == 65535u);
    const uint16_t rt_u16 = liuqin_ktz8866_level_to_u16(377u);
    assert(rt_u16 >= 32500u && rt_u16 <= 33050u);

    /* Smooth frame-stepped fade ramp up & down convergence */
    LiuqinBrightnessController ctrl;
    LiuqinKtz8866Regs regs;
    liuqin_brightness_init(&ctrl, 200u);
    assert(ctrl.current_hw == 200u && !liuqin_brightness_is_ramping(&ctrl));

    assert(liuqin_brightness_set_target_1024(&ctrl, 1024u, 16u, &regs) == LIUQIN_DISP_OK);
    assert(ctrl.effective_target_hw == 2047u && liuqin_brightness_is_ramping(&ctrl));
    uint16_t last = ctrl.current_hw;
    for (uint32_t step = 0u; step < 16u; ++step) {
        (void)liuqin_brightness_step_frame(&ctrl, &regs);
        assert(regs.level >= last && regs.level <= 2047u);
        last = regs.level;
    }
    assert(ctrl.current_hw == 2047u && !liuqin_brightness_is_ramping(&ctrl));
    assert(!liuqin_brightness_step_frame(&ctrl, &regs));

    /* Thermal cap dims smoothly without clobbering user_u16; releasing cap restores full brightness */
    assert(liuqin_brightness_set_thermal_cap(&ctrl, 900u, 10u, &regs) == LIUQIN_DISP_OK);
    assert(ctrl.user_u16 == 65535u && ctrl.desired_hw == 2047u && ctrl.effective_target_hw == 900u);
    last = ctrl.current_hw;
    for (uint32_t step = 0u; step < 10u; ++step) {
        (void)liuqin_brightness_step_frame(&ctrl, &regs);
        assert(regs.level <= last && regs.level >= 900u);
        last = regs.level;
    }
    assert(ctrl.current_hw == 900u);

    /* Low-power mode further caps below thermal cap */
    assert(liuqin_brightness_set_low_power(&ctrl, true, 600u, 0u, &regs) == LIUQIN_DISP_OK);
    assert(ctrl.current_hw == 600u && regs.level == 600u);
    assert(liuqin_brightness_set_low_power(&ctrl, false, 600u, 0u, &regs) == LIUQIN_DISP_OK);
    assert(ctrl.current_hw == 900u);
    assert(liuqin_brightness_set_thermal_cap(&ctrl, 2047u, 0u, &regs) == LIUQIN_DISP_OK);
    assert(ctrl.current_hw == 2047u);

    /* Safe blank / double-blank / unblank preservation */
    assert(liuqin_brightness_set_target_1024(&ctrl, 768u, 0u, &regs) == LIUQIN_DISP_OK);
    const uint16_t before_blank = ctrl.current_hw;
    assert(before_blank > 900u);
    assert(liuqin_brightness_set_blank(&ctrl, true, 0u, &regs) == LIUQIN_DISP_OK);
    assert(ctrl.blanked && ctrl.current_hw == 0u && regs.level == 0u);
    /* Second blank must NOT overwrite saved_unblank_hw with 0 */
    assert(liuqin_brightness_set_blank(&ctrl, true, 0u, &regs) == LIUQIN_DISP_OK);
    assert(ctrl.saved_unblank_hw == before_blank);
    /* Unblank smoothly restores preserved level */
    assert(liuqin_brightness_set_blank(&ctrl, false, 8u, &regs) == LIUQIN_DISP_OK);
    assert(!ctrl.blanked && ctrl.effective_target_hw == before_blank);
    for (uint32_t step = 0u; step < 8u; ++step) {
        (void)liuqin_brightness_step_frame(&ctrl, &regs);
    }
    assert(ctrl.current_hw == before_blank);
}

static void test_boot_guard_and_stage0_menu(void)
{
    /* 1. FIPS 180-4 SHA-256 known-answer vectors */
    uint8_t digest[32];
    static const uint8_t sha_empty[32] = {
        0xe3,0xb0,0xc4,0x42,0x98,0xfc,0x1c,0x14,0x9a,0xfb,0xf4,0xc8,0x99,0x6f,0xb9,0x24,
        0x27,0xae,0x41,0xe4,0x64,0x9b,0x93,0x4c,0xa4,0x95,0x99,0x1b,0x78,0x52,0xb8,0x55
    };
    static const uint8_t sha_abc[32] = {
        0xba,0x78,0x16,0xbf,0x8f,0x01,0xcf,0xea,0x41,0x41,0x40,0xde,0x5d,0xae,0x22,0x23,
        0xb0,0x03,0x61,0xa3,0x96,0x17,0x7a,0x9c,0xb4,0x10,0xff,0x61,0xf2,0x00,0x15,0xad
    };
    static const uint8_t sha_448[32] = {
        0x24,0x8d,0x6a,0x61,0xd2,0x06,0x38,0xb8,0xe5,0xc0,0x26,0x93,0x0c,0x3e,0x60,0x39,
        0xa3,0x3c,0xe4,0x59,0x64,0xff,0x21,0x67,0xf6,0xec,0xed,0xd4,0x19,0xdb,0x06,0xc1
    };
    liuqin_sha256((const uint8_t *)"", 0u, digest);
    assert(memcmp(digest, sha_empty, 32u) == 0);
    liuqin_sha256((const uint8_t *)"abc", 3u, digest);
    assert(memcmp(digest, sha_abc, 32u) == 0);
    const char *v448 = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    liuqin_sha256((const uint8_t *)v448, strlen(v448), digest);
    assert(memcmp(digest, sha_448, 32u) == 0);

    /* 2. Record CRC32 serialization & single-bit corruption rejection across all 96 bytes */
    LiuqinBootGuardRecord rec, decoded;
    liuqin_boot_guard_init(&rec);
    rec.flags = LIUQIN_BOOT_FLAG_PLATFORM_SLEEP | LIUQIN_BOOT_FLAG_TOUCH_FW_VALID;
    memcpy(rec.boot_bin_sha256, sha_abc, 32u);

    uint8_t raw[LIUQIN_BOOT_GUARD_RECORD_BYTES];
    assert(liuqin_boot_guard_serialize(&rec, raw, sizeof(raw)) == LIUQIN_GUARD_OK);
    assert(liuqin_boot_guard_deserialize(raw, sizeof(raw), &decoded) == LIUQIN_GUARD_OK);
    assert(decoded.magic == LIUQIN_BOOT_GUARD_MAGIC && decoded.max_attempts == 3u);
    assert(decoded.flags == rec.flags && memcmp(decoded.boot_bin_sha256, sha_abc, 32u) == 0);

    /* Truncation rejected */
    assert(liuqin_boot_guard_deserialize(raw, sizeof(raw) - 1u, &decoded) == LIUQIN_GUARD_ERR_TOO_SMALL);
    /* Every single byte flip MUST be rejected */
    for (size_t idx = 0u; idx < sizeof(raw); ++idx) {
        uint8_t bad[LIUQIN_BOOT_GUARD_RECORD_BYTES];
        memcpy(bad, raw, sizeof(bad));
        bad[idx] ^= 0x01u;
        assert(liuqin_boot_guard_deserialize(bad, sizeof(bad), &decoded) != LIUQIN_GUARD_OK);
    }

    /* Dual-copy NVRAM picks valid newer sequence even if older copy is intact or one copy corrupt */
    uint8_t copy_a[LIUQIN_BOOT_GUARD_RECORD_BYTES];
    uint8_t copy_b[LIUQIN_BOOT_GUARD_RECORD_BYTES];
    memcpy(copy_a, raw, sizeof(raw));
    rec.boot_sequence = 42ULL;
    assert(liuqin_boot_guard_serialize(&rec, copy_b, sizeof(copy_b)) == LIUQIN_GUARD_OK);
    assert(liuqin_boot_guard_load_dual(copy_a, sizeof(copy_a), copy_b, sizeof(copy_b), &decoded) == LIUQIN_GUARD_OK);
    assert(decoded.boot_sequence == 42ULL);
    copy_b[12] ^= 0x80u; /* corrupt newer copy -> cleanly recovers older valid copy_a */
    assert(liuqin_boot_guard_load_dual(copy_a, sizeof(copy_a), copy_b, sizeof(copy_b), &decoded) == LIUQIN_GUARD_OK);
    assert(decoded.boot_sequence == 1ULL);

    /* 3. 3-strike automatic boot-failure fallback FSM */
    liuqin_boot_guard_init(&rec);
    LiuqinBootDecision dec;

    /* Android / Recovery do not burn macOS attempts */
    assert(liuqin_boot_guard_begin_boot(&rec, LIUQIN_BOOT_TARGET_ANDROID_HYPEROS, &dec) == LIUQIN_GUARD_OK);
    assert(dec.target == LIUQIN_BOOT_TARGET_ANDROID_HYPEROS && !dec.fallback_triggered && !dec.nvram_dirty);
    assert(rec.boot_attempts == 0u);

    /* Successful boot on Slot A marks Slot A healthy / LKG */
    assert(liuqin_boot_guard_begin_boot(&rec, LIUQIN_BOOT_TARGET_MACOS, &dec) == LIUQIN_GUARD_OK);
    assert(dec.target == LIUQIN_BOOT_TARGET_MACOS && dec.slot == LIUQIN_BOOT_SLOT_A && dec.attempt_number == 1u);
    assert(liuqin_boot_guard_commit_boot_success(&rec) == LIUQIN_GUARD_OK);
    assert(rec.boot_attempts == 0u && rec.last_known_good_slot == LIUQIN_BOOT_SLOT_A);
    assert((rec.slot_health_mask & LIUQIN_SLOT_HEALTH_A) != 0u);

    /* Stage OTA update onto Slot B -> simulate 3 consecutive crashes on Slot B */
    assert(liuqin_boot_guard_stage_update_slot(&rec, sha_448) == LIUQIN_GUARD_OK);
    assert(rec.active_slot == LIUQIN_BOOT_SLOT_B && rec.boot_attempts == 0u);
    for (uint8_t strike = 1u; strike <= 3u; ++strike) {
        assert(liuqin_boot_guard_begin_boot(&rec, LIUQIN_BOOT_TARGET_MACOS, &dec) == LIUQIN_GUARD_OK);
        assert(dec.target == LIUQIN_BOOT_TARGET_MACOS && dec.slot == LIUQIN_BOOT_SLOT_B);
        assert(dec.attempt_number == strike && !dec.fallback_triggered);
    }
    /* 4th attempt after 3 strikes -> automatic rollback to healthy LKG Slot A! */
    assert(liuqin_boot_guard_begin_boot(&rec, LIUQIN_BOOT_TARGET_MACOS, &dec) == LIUQIN_GUARD_OK);
    assert(dec.fallback_triggered && dec.fallback_reason == LIUQIN_FALLBACK_STRIKE_SLOT_SWITCH);
    assert(dec.target == LIUQIN_BOOT_TARGET_MACOS && dec.slot == LIUQIN_BOOT_SLOT_A && dec.attempt_number == 1u);

    /* Now simulate 2 more crashes on Slot A (reaching 3 strikes on Slot A too) */
    assert(liuqin_boot_guard_begin_boot(&rec, LIUQIN_BOOT_TARGET_MACOS, &dec) == LIUQIN_GUARD_OK);
    assert(dec.attempt_number == 2u && !dec.fallback_triggered);
    assert(liuqin_boot_guard_begin_boot(&rec, LIUQIN_BOOT_TARGET_MACOS, &dec) == LIUQIN_GUARD_OK);
    assert(dec.attempt_number == 3u && !dec.fallback_triggered);

    /* Next boot: both slots failed 3x -> automatic fallback to Android HyperOS 3! */
    assert(liuqin_boot_guard_begin_boot(&rec, LIUQIN_BOOT_TARGET_MACOS, &dec) == LIUQIN_GUARD_OK);
    assert(dec.fallback_triggered && dec.fallback_reason == LIUQIN_FALLBACK_STRIKE_ANDROID);
    assert(dec.target == LIUQIN_BOOT_TARGET_ANDROID_HYPEROS);
    assert((rec.flags & LIUQIN_BOOT_FLAG_FORCE_MENU) != 0u);

    /* 4. BOOT.BIN read-only overlay header verifier */
    uint8_t overlay[LIUQIN_BOOT_BIN_HEADER_BYTES + 256u];
    for (size_t i = 0u; i < 256u; ++i) {
        overlay[LIUQIN_BOOT_BIN_HEADER_BYTES + i] = (uint8_t)((i * 37u) ^ 0xA5u);
    }
    assert(liuqin_boot_bin_build_header(overlay + LIUQIN_BOOT_BIN_HEADER_BYTES, 256u,
                                        LIUQIN_BOOT_BIN_FLAG_READONLY, overlay) == LIUQIN_GUARD_OK);
    uint8_t img_sha[32];
    liuqin_sha256(overlay, sizeof(overlay), img_sha);
    LiuqinBootBinHeader bhdr;
    assert(liuqin_boot_bin_verify(overlay, sizeof(overlay), img_sha, &bhdr) == LIUQIN_GUARD_OK);
    assert(bhdr.payload_size == 256u && bhdr.board_id == 0x10008u && bhdr.soc_id == 531u);

    /* Reject payload tamper, header tamper, missing READONLY flag, wrong expected hash, truncation */
    overlay[LIUQIN_BOOT_BIN_HEADER_BYTES + 100u] ^= 0x01u;
    assert(liuqin_boot_bin_verify(overlay, sizeof(overlay), NULL, &bhdr) == LIUQIN_GUARD_ERR_PAYLOAD_HASH);
    overlay[LIUQIN_BOOT_BIN_HEADER_BYTES + 100u] ^= 0x01u;

    uint8_t wrong_sha[32];
    memcpy(wrong_sha, img_sha, 32u);
    wrong_sha[0] ^= 0xFFu;
    assert(liuqin_boot_bin_verify(overlay, sizeof(overlay), wrong_sha, &bhdr) == LIUQIN_GUARD_ERR_IMAGE_HASH);
    assert(liuqin_boot_bin_verify(overlay, sizeof(overlay) - 1u, NULL, &bhdr) == LIUQIN_GUARD_ERR_TOO_SMALL);

    uint8_t rw_hdr[LIUQIN_BOOT_BIN_HEADER_BYTES + 32u];
    memset(rw_hdr + LIUQIN_BOOT_BIN_HEADER_BYTES, 0x5Au, 32u);
    assert(liuqin_boot_bin_build_header(rw_hdr + LIUQIN_BOOT_BIN_HEADER_BYTES, 32u, 0u, rw_hdr) == LIUQIN_GUARD_OK);
    assert(liuqin_boot_bin_verify(rw_hdr, sizeof(rw_hdr), NULL, &bhdr) == LIUQIN_GUARD_ERR_NOT_READONLY);

    /* 5. Stage 0 touch layout hit-testing (portrait 1800x2880 & landscape 2880x1800) + key FSM */
    static const uint32_t dims[2][2] = {
        { LIUQIN_STAGE0_PORTRAIT_W, LIUQIN_STAGE0_PORTRAIT_H },
        { LIUQIN_STAGE0_LANDSCAPE_W, LIUQIN_STAGE0_LANDSCAPE_H }
    };
    for (uint32_t d = 0u; d < 2u; ++d) {
        LiuqinStage0Layout lay;
        assert(liuqin_stage0_compute_layout(dims[d][0], dims[d][1], &lay) == LIUQIN_GUARD_OK);
        assert(lay.is_landscape == (d == 1u));

        for (uint32_t i = 0u; i < LIUQIN_STAGE0_TARGET_COUNT; ++i) {
            const LiuqinTouchRect *a = &lay.buttons[i];
            assert(a->width >= 200u && a->height >= 120u);
            assert(a->x + a->width <= dims[d][0] && a->y + a->height <= dims[d][1]);
            assert(a->target == (LiuqinBootTarget)i);

            /* Verify pairwise non-overlap */
            for (uint32_t j = i + 1u; j < LIUQIN_STAGE0_TARGET_COUNT; ++j) {
                const LiuqinTouchRect *b = &lay.buttons[j];
                const bool disjoint =
                    (a->x + a->width <= b->x) || (b->x + b->width <= a->x) ||
                    (a->y + a->height <= b->y) || (b->y + b->height <= a->y);
                assert(disjoint);
            }

            /* Center and inner corners hit exact target */
            LiuqinBootTarget hit = LIUQIN_BOOT_TARGET_UEFI_RECOVERY;
            assert(liuqin_stage0_hit_test(&lay, a->x + a->width / 2u, a->y + a->height / 2u, &hit));
            assert(hit == a->target);
            assert(liuqin_stage0_hit_test(&lay, a->x, a->y, &hit) && hit == a->target);
            assert(liuqin_stage0_hit_test(&lay, a->x + a->width - 1u, a->y + a->height - 1u, &hit) && hit == a->target);
        }
        /* Top margin & out-of-bounds miss */
        assert(!liuqin_stage0_hit_test(&lay, 10u, 10u, NULL));
        assert(!liuqin_stage0_hit_test(&lay, dims[d][0], 100u, NULL));
    }

    /* Volume-key wrap-around, countdown pause/expiry, and touch confirm */
    LiuqinStage0MenuState menu;
    liuqin_stage0_menu_init(&menu, LIUQIN_BOOT_TARGET_MACOS, 5000u, false);
    assert(!liuqin_stage0_menu_tick(&menu, 2000u) && menu.remaining_ms == 3000u);
    assert(!liuqin_stage0_menu_handle_key(&menu, LIUQIN_KEY_VOL_UP));
    assert(menu.countdown_paused && menu.selected_target == LIUQIN_BOOT_TARGET_UEFI_RECOVERY);
    /* Countdown paused: further ticks do NOT auto-boot */
    assert(!liuqin_stage0_menu_tick(&menu, 10000u) && !menu.confirmed);
    assert(!liuqin_stage0_menu_handle_key(&menu, LIUQIN_KEY_VOL_DOWN));
    assert(menu.selected_target == LIUQIN_BOOT_TARGET_MACOS);
    assert(!liuqin_stage0_menu_handle_key(&menu, LIUQIN_KEY_VOL_DOWN));
    assert(menu.selected_target == LIUQIN_BOOT_TARGET_ANDROID_HYPEROS);
    assert(liuqin_stage0_menu_handle_key(&menu, LIUQIN_KEY_POWER_CONFIRM));
    assert(menu.confirmed && menu.selected_target == LIUQIN_BOOT_TARGET_ANDROID_HYPEROS);

    /* Countdown auto-boot without input */
    liuqin_stage0_menu_init(&menu, LIUQIN_BOOT_TARGET_MACOS, 3000u, false);
    assert(liuqin_stage0_menu_tick(&menu, 3000u) && menu.confirmed && menu.selected_target == LIUQIN_BOOT_TARGET_MACOS);

    /* Touch selection (two-tap mode + single-tap mode) */
    LiuqinStage0Layout portrait;
    assert(liuqin_stage0_compute_layout(1800u, 2880u, &portrait) == LIUQIN_GUARD_OK);
    const LiuqinTouchRect *safe_btn = &portrait.buttons[LIUQIN_BOOT_TARGET_MACOS_SAFE_MODE];
    liuqin_stage0_menu_init(&menu, LIUQIN_BOOT_TARGET_MACOS, 5000u, false);
    assert(!liuqin_stage0_menu_handle_touch(&menu, &portrait, safe_btn->x + 50u, safe_btn->y + 50u, true));
    assert(menu.countdown_paused && menu.selected_target == LIUQIN_BOOT_TARGET_MACOS_SAFE_MODE && !menu.confirmed);
    assert(liuqin_stage0_menu_handle_touch(&menu, &portrait, safe_btn->x + 50u, safe_btn->y + 50u, true));
    assert(menu.confirmed && menu.selected_target == LIUQIN_BOOT_TARGET_MACOS_SAFE_MODE);
}

int main(void)
{
    test_refresh_and_hidpi();
    test_dual_lm_splitting();
    test_hardware_cursor();
    test_swapchain_zero_copy();
    test_ktz8866_brightness_and_ramp();
    test_boot_guard_and_stage0_menu();
    puts("PASS [C11 ASAN/UBSAN]: Phase 3 DPU/KTZ8866 pipeline + Phase 4 Stage 0 boot guard");
    return 0;
}
'''


CPP17_TEST_SRC = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "LiuqinDisplayPipeline.h"
#include "liuqin_boot_guard.h"

struct FakeKtzSink {
    uint32_t writes = 0u;
    uint32_t blanks = 0u;
    bool     lastBlank = false;
    uint16_t lastLevel = 0u;
    uint8_t  lastLsb = 0u;
    uint8_t  lastMsb = 0u;
    uint16_t history[64] = {};
    uint32_t histCount = 0u;
};

static void fake_write(uint16_t level, uint8_t lsb, uint8_t msb, void *ctx)
{
    auto *sink = static_cast<FakeKtzSink *>(ctx);
    assert(liuqin_ktz8866_unpack_regs(lsb, msb) == level);
    assert((lsb & ~0x07u) == 0u);
    sink->writes++;
    sink->lastLevel = level;
    sink->lastLsb   = lsb;
    sink->lastMsb   = msb;
    if (sink->histCount < 64u) {
        sink->history[sink->histCount++] = level;
    }
}

static void fake_blank(bool blank, void *ctx)
{
    auto *sink = static_cast<FakeKtzSink *>(ctx);
    sink->blanks++;
    sink->lastBlank = blank;
}

int main()
{
    FakeKtzSink sink{};
    liuqin_display_bridge_set_hw_hook(fake_write, fake_blank, &sink);
    assert(liuqin_display_bridge_init(1024u, 75u) == LIUQIN_DISP_ERR_UNSUPPORTED);
    assert(liuqin_display_bridge_init(1024u, 120u) == LIUQIN_DISP_OK);

    LiuqinDisplayBridgeStatus st{};
    assert(liuqin_display_bridge_get_status(&st) == LIUQIN_DISP_OK);
    assert(st.initialized && st.current_hw_level == 1024u && st.refresh_hz == 120u);
    assert(st.hidpi_mode_index == 1u && st.logical_width == 1440u && st.logical_height == 900u && st.scale_factor == 2u);

    /* Smooth brightness ramp via 0..1024 slider over 12 vsync frames */
    assert(liuqin_display_bridge_set_brightness_1024(1024u, 12u) == LIUQIN_DISP_OK);
    uint32_t ticks = 0u;
    while (liuqin_display_bridge_tick_vsync()) {
        ticks++;
        assert(ticks <= 16u);
    }
    assert(ticks == 12u);
    assert(sink.lastLevel == 2047u && sink.lastLsb == 0x07u && sink.lastMsb == 0xFFu);
    for (uint32_t i = 1u; i < sink.histCount; ++i) {
        assert(sink.history[i] >= sink.history[i - 1u]);
    }

    /* Thermal cap + low-power dimming */
    assert(liuqin_display_bridge_set_thermal_cap(1100u, 0u) == LIUQIN_DISP_OK);
    assert(sink.lastLevel == 1100u);
    assert(liuqin_display_bridge_set_low_power(true, 700u, 0u) == LIUQIN_DISP_OK);
    assert(sink.lastLevel == 700u);
    assert(liuqin_display_bridge_set_low_power(false, 700u, 0u) == LIUQIN_DISP_OK);
    assert(sink.lastLevel == 1100u);

    /* Blank / unblank via bridge */
    assert(liuqin_display_bridge_set_blank(true, 0u) == LIUQIN_DISP_OK);
    assert(sink.lastBlank && sink.lastLevel == 0u);
    assert(liuqin_display_bridge_set_blank(false, 4u) == LIUQIN_DISP_OK);
    assert(!sink.lastBlank);
    while (liuqin_display_bridge_tick_vsync()) {}
    assert(sink.lastLevel == 1100u);

    /* HiDPI mode switching + refresh rate switching */
    assert(liuqin_display_bridge_select_hidpi_mode(3u) == LIUQIN_DISP_OK);
    assert(liuqin_display_bridge_select_hidpi_mode(99u) == LIUQIN_DISP_ERR_INVALID_ARG);
    assert(liuqin_display_bridge_set_refresh_hz(144u) == LIUQIN_DISP_OK);
    assert(liuqin_display_bridge_set_refresh_hz(60u) == LIUQIN_DISP_OK);
    assert(liuqin_display_bridge_set_refresh_hz(90u) == LIUQIN_DISP_ERR_UNSUPPORTED);

    assert(liuqin_display_bridge_get_status(&st) == LIUQIN_DISP_OK);
    assert(st.hidpi_mode_index == 3u && st.logical_width == 1920u && st.logical_height == 1200u);
    assert(st.refresh_hz == 60u && st.timing_id == LIUQIN_TIMING_ID_60HZ);
    assert(st.hw_write_count == sink.writes);

    /* Also exercise liuqin_boot_guard.h in C++17 mode */
    LiuqinBootGuardRecord rec{};
    liuqin_boot_guard_init(&rec);
    uint8_t buf[LIUQIN_BOOT_GUARD_RECORD_BYTES] = {};
    assert(liuqin_boot_guard_serialize(&rec, buf, sizeof(buf)) == LIUQIN_GUARD_OK);
    LiuqinBootGuardRecord out{};
    assert(liuqin_boot_guard_deserialize(buf, sizeof(buf), &out) == LIUQIN_GUARD_OK);
    assert(out.magic == LIUQIN_BOOT_GUARD_MAGIC);

    liuqin_display_bridge_shutdown();
    puts("PASS [C++17 ASAN/UBSAN]: LiuqinDisplayBacklightBridge + liuqin_boot_guard.h");
    return 0;
}
'''


# Minimal faithful XNU 12377.121.6 Kernel.framework header stubs for -DKERNEL=1 compile audit.
XNU_KERNEL_STUBS: dict[str, str] = {
    'IOKit/IOLib.h': (
        '#pragma once\n'
        '#include <stdint.h>\n'
        'typedef int IOReturn;\n'
        '#define kIOReturnSuccess 0\n'
        '#define kIOReturnBadArgument (-536870206)\n'
        '#define kIOReturnUnsupported (-536870201)\n'
        'extern "C" void IOLog(const char *, ...);\n'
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
    'libkern/c++/OSArray.h': (
        '#pragma once\n'
        '#include <libkern/c++/OSObject.h>\n'
        'class OSArray : public OSObject {\n'
        'public:\n'
        '    static OSArray *withCapacity(unsigned int);\n'
        '    bool setObject(const OSObject *);\n'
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
    'libkern/c++/OSSymbol.h': (
        '#pragma once\n'
        '#include <libkern/c++/OSString.h>\n'
        'class OSSymbol : public OSString {\n'
        'public:\n'
        '    static const OSSymbol *withCString(const char *);\n'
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


def verify_partition_planner(tmp_root: Path) -> None:
    spec = importlib.util.spec_from_file_location('partition_plan', PARTITION_PLAN_PY)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = mod
    spec.loader.exec_module(mod)

    # 1. Validate 512 GB, 256 GB, and 128 GB simulated UFS 4 KiB GPT tables via API + CLI
    sku_cases = [
        ('512gb', 192, 440),
        ('512gb', 256, 440),
        ('512gb', 128, 440),
        ('256gb', 96, 199),
        ('128gb', 48, 95),
    ]
    for sku, macos_gib, expected_orig_gib in sku_cases:
        disk = mod.build_simulated_gpt(sku)
        assert disk.sector_size == 4096
        plan = mod.plan_partitions(disk, macos_gib=macos_gib)
        assert plan.dry_run is True
        assert plan.sector_size == 4096
        assert plan.alignment_sectors == 256
        assert int(round(plan.userdata_before.size_gib)) == expected_orig_gib

        esp, nvram, macos = plan.created_partitions
        assert esp.name == 'macos_esp' and esp.sectors == 512 * 256 and esp.aligned_1mib
        assert nvram.name == 'macos_nvram' and nvram.sectors == 16 * 256 and nvram.aligned_1mib
        assert macos.name == 'macos' and macos.sectors == macos_gib * 262144 and macos.aligned_1mib
        assert plan.userdata_after.start_lba == plan.userdata_before.start_lba
        assert plan.userdata_after.end_lba + 1 == esp.start_lba
        assert esp.end_lba + 1 == nvram.start_lba
        assert nvram.end_lba + 1 == macos.start_lba
        assert macos.end_lba <= plan.userdata_before.end_lba
        assert plan.userdata_after.size_gib >= 32.0

        # Verify zero overlap across full post-plan partition table
        ordered = sorted(plan.partitions_after, key=lambda p: p.start_lba)
        for a, b in zip(ordered, ordered[1:]):
            assert a.end_lba < b.start_lba

        # Verify all mandatory protected partitions present and byte-for-byte untouched
        before_map = {p.name: p for p in plan.partitions_before}
        after_map = {p.name: p for p in plan.partitions_after}
        for must_protect in (
            'xbl_a', 'xbl_b', 'xbl_config_a', 'abl_a', 'aop_a', 'tz_a', 'hyp_a', 'devcfg_a',
            'modem_a', 'persist', 'fsg', 'fsc', 'modemst1', 'modemst2', 'super',
            'boot_a', 'boot_b', 'vendor_boot_a', 'init_boot_a', 'dtbo_a',
            'vbmeta_a', 'vbmeta_system_a', 'misc', 'metadata', 'frp',
        ):
            assert must_protect in before_map
            assert before_map[must_protect] == after_map[must_protect]

    # 2. Protected-partition refusal tests (every protected partition MUST be refused)
    disk512 = mod.build_simulated_gpt('512gb')
    for bad_src in ('persist', 'super', 'boot_a', 'xbl_a', 'abl_a', 'tz_b', 'vbmeta_a', 'modemst1', 'fsg', 'metadata', 'frp'):
        try:
            mod.plan_partitions(disk512, source_partition=bad_src)
            raise AssertionError(f'Expected refusal for protected partition {bad_src}')
        except mod.PartitionPlanError as exc:
            assert 'protected' in str(exc).lower() or 'refused' in str(exc).lower()

    # 3. Insufficient Android headroom refusal (< 32 GiB remaining)
    disk128 = mod.build_simulated_gpt('128gb')
    for disk, too_big_gib in ((disk128, 70), (mod.build_simulated_gpt('256gb'), 175), (disk512, 415)):
        try:
            mod.plan_partitions(disk, macos_gib=too_big_gib)
            raise AssertionError(f'Expected headroom refusal for {disk.sku} macos={too_big_gib} GiB')
        except mod.PartitionPlanError as exc:
            assert 'headroom' in str(exc).lower() or 'insufficient' in str(exc).lower()

    # 4. Existing macOS partition refusal & overlapping GPT refusal
    already_plan = mod.plan_partitions(disk512, macos_gib=192)
    already_disk = mod.GptDisk(
        sku='512gb', device_hint='/dev/block/sda', sector_size=4096,
        first_usable_lba=disk512.first_usable_lba, last_usable_lba=disk512.last_usable_lba,
        total_sectors=disk512.total_sectors, max_entries=128,
        partitions=already_plan.partitions_after,
    )
    try:
        mod.plan_partitions(already_disk, macos_gib=128)
        raise AssertionError('Expected refusal when macos partitions already exist')
    except mod.PartitionPlanError as exc:
        assert 'already exists' in str(exc).lower()

    # 5. CLI tests: JSON output, table output, dry-run sgdisk script & bash syntax + dry-run execution
    out_json = tmp_root / 'plan-512gb.json'
    out_script = tmp_root / 'plan-512gb.sh'
    res = subprocess.run(
        [
            sys.executable, str(PARTITION_PLAN_PY),
            '--sku', '512gb', '--macos-gib', '192', '--format', 'json',
            '--out-json', str(out_json), '--out-script', str(out_script),
        ],
        check=True, capture_output=True, text=True,
    )
    parsed = json.loads(res.stdout)
    assert parsed['dry_run'] is True
    assert parsed['sector_size'] == 4096
    assert parsed['alignment_sectors'] == 256
    assert len(parsed['created_partitions']) == 3
    assert len(parsed['backup_checklist']) >= 5
    assert any('--backup=' in c for c in parsed['sgdisk_commands'])
    assert out_json.read_text(encoding='utf-8') == res.stdout

    script_text = out_script.read_text(encoding='utf-8')
    assert 'DRY_RUN="${DRY_RUN:-1}"' in script_text
    assert 'macos_esp' in script_text and 'macos_nvram' in script_text and ('AF0A' in script_text or '7C3457EF' in script_text)
    # Syntax-check and dry-run execute generated script (must only print [DRY-RUN], never call sgdisk)
    subprocess.run(['bash', '-n', str(out_script)], check=True)
    dry_exec = subprocess.run(['bash', str(out_script)], check=True, capture_output=True, text=True)
    assert '[DRY-RUN] sgdisk --backup=' in dry_exec.stdout
    assert '[EXEC]' not in dry_exec.stdout

    # CLI refusal exit code on protected partition & /dev/ output target
    bad_cli = subprocess.run(
        [sys.executable, str(PARTITION_PLAN_PY), '--sku', '512gb', '--source-partition', 'persist'],
        capture_output=True, text=True,
    )
    assert bad_cli.returncode != 0 and 'REFUSED' in bad_cli.stderr

    dev_cli = subprocess.run(
        [sys.executable, str(PARTITION_PLAN_PY), '--sku', '512gb', '--out-json', '/dev/null'],
        capture_output=True, text=True,
    )
    assert dev_cli.returncode != 0 and 'REFUSED' in dev_cli.stderr

    # sgdisk -p text parser round-trip test
    sample_sgdisk = (
        "Disk /dev/block/sda: 118101510 sectors, 450.5 GiB\n"
        "Sector size (logical/physical): 4096/4096 bytes\n"
        "First usable sector is 6, last usable sector is 118101503\n"
        "Number  Start (sector)    End (sector)  Size       Code  Name\n"
        "   1             256           16639   64.0 MiB    8300  persist\n"
        "   2           16640         2375935   9.0 GiB     8300  super\n"
        "   3         2758144       118101503   440.0 GiB   8300  userdata\n"
    )
    dump_path = tmp_root / 'sgdisk-p.txt'
    dump_path.write_text(sample_sgdisk, encoding='utf-8')
    dump_res = subprocess.run(
        [sys.executable, str(PARTITION_PLAN_PY), '--sgdisk-dump', str(dump_path), '--macos-gib', '160', '--format', 'json'],
        check=True, capture_output=True, text=True,
    )
    dump_parsed = json.loads(dump_res.stdout)
    assert dump_parsed['created_partitions'][2]['size_gib'] == 160.0

    print('PASS [Partitions]: tools/partition_plan.py verified on 512/256/128 GB UFS 4 KiB GPTs + refusals + dry-run sgdisk')


def main() -> int:
    board = verify_hardware_alignment()
    verify_multiboot_template(board)

    with tempfile.TemporaryDirectory(prefix='liuqin-p34-test-') as tmp:
        root = Path(tmp)

        # 1. C11 ASAN/UBSAN host test (cc) + clang C11 strict compile audit
        c11_src = root / 'test_p34_c11.c'
        c11_src.write_text(C11_TEST_SRC, encoding='utf-8')
        c11_exe = root / 'test_p34_c11'
        subprocess.run(
            [
                'cc', '-std=c11', '-Wall', '-Wextra', '-Werror',
                '-fsanitize=address,undefined', '-g',
                f'-I{DPU_DIR}', f'-I{BOOT_MENU_DIR}',
                str(DPU_DIR / 'LiuqinDisplayPipeline.c'),
                str(c11_src),
                '-o', str(c11_exe),
            ],
            check=True,
        )
        subprocess.run([str(c11_exe)], check=True)
        if shutil.which('clang'):
            subprocess.run(
                [
                    'clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    f'-I{DPU_DIR}', f'-I{BOOT_MENU_DIR}',
                    '-c', str(DPU_DIR / 'LiuqinDisplayPipeline.c'),
                    '-o', str(root / 'LiuqinDisplayPipeline.clang.o'),
                ],
                check=True,
            )

        # 2. C++17 ASAN/UBSAN integrated test linking LiuqinDisplayPipeline.c + LiuqinDisplayBacklightBridge.cpp
        cpp_src = root / 'test_p34_cpp17.cpp'
        cpp_src.write_text(CPP17_TEST_SRC, encoding='utf-8')
        pipe_obj = root / 'pipe_cc.o'
        bridge_obj = root / 'bridge_cxx.o'
        cpp_exe = root / 'test_p34_cpp17'
        subprocess.run(
            [
                'cc', '-std=c11', '-Wall', '-Wextra', '-Werror',
                '-fsanitize=address,undefined', '-g',
                f'-I{DPU_DIR}',
                '-c', str(DPU_DIR / 'LiuqinDisplayPipeline.c'),
                '-o', str(pipe_obj),
            ],
            check=True,
        )
        subprocess.run(
            [
                'c++', '-std=c++17', '-fno-exceptions', '-fno-rtti',
                '-Wall', '-Wextra', '-Werror', '-Woverloaded-virtual',
                '-fsanitize=address,undefined', '-g',
                f'-I{DPU_DIR}', f'-I{BL_DIR}',
                '-c', str(BL_DIR / 'LiuqinDisplayBacklightBridge.cpp'),
                '-o', str(bridge_obj),
            ],
            check=True,
        )
        subprocess.run(
            [
                'c++', '-std=c++17', '-fno-exceptions', '-fno-rtti',
                '-Wall', '-Wextra', '-Werror',
                '-fsanitize=address,undefined', '-g',
                f'-I{DPU_DIR}', f'-I{BOOT_MENU_DIR}',
                str(pipe_obj), str(bridge_obj), str(cpp_src),
                '-o', str(cpp_exe),
            ],
            check=True,
        )
        subprocess.run([str(cpp_exe)], check=True)

        # 3. Verify -DKERNEL=1 compilation against XNU 12377 Kernel.framework stubs (cc/c++ & clang/clang++)
        stub_dir = root / 'xnu-stubs'
        for rel, content in XNU_KERNEL_STUBS.items():
            dst = stub_dir / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            dst.write_text(content, encoding='utf-8')

        for k_cc in (['cc'] + (['clang'] if shutil.which('clang') else [])):
            subprocess.run(
                [
                    k_cc, '-std=c11', '-DKERNEL=1', '-Wall', '-Wextra', '-Werror',
                    f'-I{DPU_DIR}',
                    '-c', str(DPU_DIR / 'LiuqinDisplayPipeline.c'),
                    '-o', str(root / f'LiuqinDisplayPipeline.kernel.{k_cc}.o'),
                ],
                check=True,
            )

        for k_cxx in (['c++'] + (['clang++'] if shutil.which('clang++') else [])):
            subprocess.run(
                [
                    k_cxx, '-std=c++17', '-DKERNEL=1', '-fno-exceptions', '-fno-rtti',
                    '-Wall', '-Wextra', '-Werror', '-Woverloaded-virtual',
                    '-isystem', str(stub_dir), f'-I{DPU_DIR}', f'-I{BL_DIR}',
                    '-c', str(BL_DIR / 'LiuqinDisplayBacklightBridge.cpp'),
                    '-o', str(root / f'LiuqinDisplayBacklightBridge.kernel.{k_cxx}.o'),
                ],
                check=True,
            )
            print(f'PASS [-DKERNEL=1 {k_cxx}]: LiuqinDisplayBacklightBridge.cpp compiled cleanly against XNU 12377 stubs')

        # 4. Partition planner suite
        verify_partition_planner(root)

    print('PASS: Phase 3 DPU/KTZ8866 display pipeline + Phase 4 Stage 0 boot guard & partition planner verified')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
