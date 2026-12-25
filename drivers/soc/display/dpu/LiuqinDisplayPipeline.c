/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Xiaomi Pad 6 Pro (liuqin, Qualcomm SM8475 / Snapdragon 8+ Gen 1)
 * Phase 3 Display Pipeline implementation (pure ISO C11, zero alloc, zero float).
 */

#include "LiuqinDisplayPipeline.h"

#include <string.h>

/* -------------------------------------------------------------------------
 * Static read-only tables (.rodata — zero writable __DATA footprint)
 * ------------------------------------------------------------------------- */

/* SM8475 DPU 8.1 SSPP catalog aligned with NativeLegacyDisplay.cpp & dpu_8_1_sm8450 */
static const LiuqinSsppPipeInfo kSsppCatalog[LIUQIN_SSPP_COUNT] = {
    { LIUQIN_SSPP_VIG0, LIUQIN_DPU_SSPP_VIG0_OFF, LIUQIN_DPU_FLUSH_VIG0, true  },
    { LIUQIN_SSPP_VIG1, LIUQIN_DPU_SSPP_VIG1_OFF, LIUQIN_DPU_FLUSH_VIG1, true  },
    { LIUQIN_SSPP_VIG2, LIUQIN_DPU_SSPP_VIG2_OFF, LIUQIN_DPU_FLUSH_VIG2, true  },
    { LIUQIN_SSPP_VIG3, LIUQIN_DPU_SSPP_VIG3_OFF, LIUQIN_DPU_FLUSH_VIG3, true  },
    { LIUQIN_SSPP_DMA0, LIUQIN_DPU_SSPP_DMA0_OFF, LIUQIN_DPU_FLUSH_DMA0, false },
    { LIUQIN_SSPP_DMA1, LIUQIN_DPU_SSPP_DMA1_OFF, LIUQIN_DPU_FLUSH_DMA1, false },
    { LIUQIN_SSPP_DMA2, LIUQIN_DPU_SSPP_DMA2_OFF, LIUQIN_DPU_FLUSH_DMA2, false },
    { LIUQIN_SSPP_DMA3, LIUQIN_DPU_SSPP_DMA3_OFF, LIUQIN_DPU_FLUSH_DMA3, false }
};

/*
 * 60 / 120 / 144 Hz CVT reduced-blanking timing profiles matching
 * NativeLegacyDisplay.cpp (h_blank=160: 48/32/80, v_blank=23: 3/6/14).
 */
static const LiuqinRefreshProfile kRefreshProfiles[LIUQIN_REFRESH_PROFILE_COUNT] = {
    {
        LIUQIN_TIMING_ID_60HZ,
        60u,
        LIUQIN_PANEL_LANDSCAPE_W,
        LIUQIN_PANEL_LANDSCAPE_H,
        LIUQIN_PANEL_PORTRAIT_W,
        LIUQIN_PANEL_PORTRAIT_H,
        48u, 32u, 80u, 3040u,
        3u,  6u,  14u, 1823u,
        332515200ULL,
        16666667u,
        16667u
    },
    {
        LIUQIN_TIMING_ID_120HZ,
        120u,
        LIUQIN_PANEL_LANDSCAPE_W,
        LIUQIN_PANEL_LANDSCAPE_H,
        LIUQIN_PANEL_PORTRAIT_W,
        LIUQIN_PANEL_PORTRAIT_H,
        48u, 32u, 80u, 3040u,
        3u,  6u,  14u, 1823u,
        665030400ULL,
        8333333u,
        8333u
    },
    {
        LIUQIN_TIMING_ID_144HZ,
        144u,
        LIUQIN_PANEL_LANDSCAPE_W,
        LIUQIN_PANEL_LANDSCAPE_H,
        LIUQIN_PANEL_PORTRAIT_W,
        LIUQIN_PANEL_PORTRAIT_H,
        48u, 32u, 80u, 3040u,
        3u,  6u,  14u, 1823u,
        798036480ULL,
        6944444u,
        6944u
    }
};

/*
 * HiDPI virtual scaling modes for Xiaomi Pad 6 Pro 11" 16:10 2880x1800 panel.
 * Index 1 (1440x900 @2x) is the default Retina mode.
 */
static const LiuqinHidpiMode kHidpiModes[LIUQIN_HIDPI_MODE_COUNT] = {
    { 0u, 2880u, 1800u, 2880u, 1800u, 1u, false, false, "2880x1800 @1x (Native)" },
    { 1u, 1440u,  900u, 2880u, 1800u, 2u, true,  true,  "1440x900 @2x (Default Retina)" },
    { 2u, 1680u, 1050u, 3360u, 2100u, 2u, true,  false, "1680x1050 @2x (HiDPI)" },
    { 3u, 1920u, 1200u, 3840u, 2400u, 2u, true,  false, "1920x1200 @2x (HiDPI)" },
    { 4u, 1280u,  800u, 2560u, 1600u, 2u, true,  false, "1280x800 @2x (Larger Text)" }
};

/*
 * Precomputed CIE-1931 lightness L* in [0, 100] -> KTZ8866 11-bit linear code [0..2047].
 * Y = L* / 903.3 for L* <= 8, else ((L* + 16) / 116)^3; code = round(Y * 2047).
 * 257 entries (514 bytes in .rodata), strictly monotonically non-decreasing.
 */
static const uint16_t kCie1931Lut[257] = {
       0u,    1u,    2u,    3u,    4u,    4u,    5u,    6u,    7u,    8u,    9u,   10u,   11u,   12u,   12u,   13u,
      14u,   15u,   16u,   17u,   18u,   19u,   20u,   20u,   21u,   22u,   23u,   25u,   26u,   27u,   28u,   29u,
      30u,   32u,   33u,   34u,   36u,   37u,   38u,   40u,   41u,   43u,   45u,   46u,   48u,   50u,   51u,   53u,
      55u,   57u,   59u,   61u,   63u,   65u,   67u,   69u,   71u,   73u,   76u,   78u,   80u,   83u,   85u,   88u,
      90u,   93u,   96u,   98u,  101u,  104u,  107u,  110u,  113u,  116u,  119u,  122u,  125u,  128u,  132u,  135u,
     138u,  142u,  145u,  149u,  153u,  156u,  160u,  164u,  168u,  172u,  176u,  180u,  184u,  188u,  192u,  196u,
     201u,  205u,  210u,  214u,  219u,  224u,  228u,  233u,  238u,  243u,  248u,  253u,  258u,  264u,  269u,  274u,
     280u,  285u,  291u,  297u,  302u,  308u,  314u,  320u,  326u,  332u,  338u,  345u,  351u,  357u,  364u,  370u,
     377u,  384u,  391u,  397u,  404u,  412u,  419u,  426u,  433u,  441u,  448u,  456u,  463u,  471u,  479u,  487u,
     495u,  503u,  511u,  519u,  527u,  536u,  544u,  553u,  562u,  570u,  579u,  588u,  597u,  606u,  616u,  625u,
     634u,  644u,  654u,  663u,  673u,  683u,  693u,  703u,  713u,  723u,  734u,  744u,  755u,  766u,  776u,  787u,
     798u,  809u,  821u,  832u,  843u,  855u,  866u,  878u,  890u,  902u,  914u,  926u,  938u,  951u,  963u,  976u,
     988u, 1001u, 1014u, 1027u, 1040u, 1053u, 1067u, 1080u, 1094u, 1107u, 1121u, 1135u, 1149u, 1163u, 1177u, 1192u,
    1206u, 1221u, 1235u, 1250u, 1265u, 1280u, 1296u, 1311u, 1326u, 1342u, 1357u, 1373u, 1389u, 1405u, 1421u, 1438u,
    1454u, 1471u, 1487u, 1504u, 1521u, 1538u, 1555u, 1572u, 1590u, 1607u, 1625u, 1643u, 1661u, 1679u, 1697u, 1715u,
    1734u, 1752u, 1771u, 1790u, 1809u, 1828u, 1847u, 1866u, 1886u, 1906u, 1925u, 1945u, 1965u, 1986u, 2006u, 2026u,
    2047u
};

/* -------------------------------------------------------------------------
 * Refresh profiles & HiDPI table API
 * ------------------------------------------------------------------------- */

const LiuqinRefreshProfile *liuqin_display_get_refresh_profile(uint32_t refresh_hz)
{
    for (uint32_t i = 0u; i < LIUQIN_REFRESH_PROFILE_COUNT; ++i) {
        if (kRefreshProfiles[i].refresh_hz == refresh_hz) {
            return &kRefreshProfiles[i];
        }
    }
    return NULL;
}

const LiuqinRefreshProfile *liuqin_display_get_refresh_profile_by_id(uint32_t timing_id)
{
    for (uint32_t i = 0u; i < LIUQIN_REFRESH_PROFILE_COUNT; ++i) {
        if (kRefreshProfiles[i].timing_id == timing_id) {
            return &kRefreshProfiles[i];
        }
    }
    return NULL;
}

bool liuqin_display_refresh_hz_supported(uint32_t refresh_hz)
{
    return liuqin_display_get_refresh_profile(refresh_hz) != NULL;
}

uint32_t liuqin_hidpi_mode_count(void)
{
    return LIUQIN_HIDPI_MODE_COUNT;
}

const LiuqinHidpiMode *liuqin_hidpi_get_mode(uint32_t index)
{
    if (index >= LIUQIN_HIDPI_MODE_COUNT) {
        return NULL;
    }
    return &kHidpiModes[index];
}

const LiuqinHidpiMode *liuqin_hidpi_default_mode(void)
{
    for (uint32_t i = 0u; i < LIUQIN_HIDPI_MODE_COUNT; ++i) {
        if (kHidpiModes[i].is_default) {
            return &kHidpiModes[i];
        }
    }
    return &kHidpiModes[1];
}

const LiuqinHidpiMode *liuqin_hidpi_find_mode(uint32_t logical_w,
                                              uint32_t logical_h,
                                              uint32_t scale_factor)
{
    for (uint32_t i = 0u; i < LIUQIN_HIDPI_MODE_COUNT; ++i) {
        if (kHidpiModes[i].logical_width == logical_w &&
            kHidpiModes[i].logical_height == logical_h &&
            (scale_factor == 0u || kHidpiModes[i].scale_factor == scale_factor)) {
            return &kHidpiModes[i];
        }
    }
    return NULL;
}

/* -------------------------------------------------------------------------
 * Dual Layer-Mixer (LM0 + LM1, 900 + 900 px) SSPP plane splitting
 * ------------------------------------------------------------------------- */

const LiuqinSsppPipeInfo *liuqin_dpu_pipe_info(LiuqinSsppPipeId pipe_id)
{
    if ((uint32_t)pipe_id >= LIUQIN_SSPP_COUNT) {
        return NULL;
    }
    return &kSsppCatalog[(uint32_t)pipe_id];
}

static void fill_lm_slice(LiuqinDpuLmSlice *slice,
                          uint8_t lm_index,
                          const LiuqinSsppPipeInfo *pipe,
                          const LiuqinDpuPlaneReq *req,
                          uint32_t src_x,
                          uint32_t src_y,
                          uint32_t src_w,
                          uint32_t src_h,
                          uint32_t panel_dst_x,
                          uint32_t dst_y,
                          uint32_t dst_w,
                          uint32_t dst_h)
{
    slice->enabled       = true;
    slice->lm_index      = lm_index;
    slice->pipe_id       = pipe->pipe_id;
    slice->sspp_mmio_off = pipe->mmio_offset;
    slice->flush_bit     = pipe->flush_bit;
    slice->fetch_iova    = req->iova +
                           ((uint64_t)src_y * (uint64_t)req->stride_bytes) +
                           ((uint64_t)src_x * (uint64_t)req->bpp);
    slice->stride_bytes  = req->stride_bytes;
    slice->src_x         = src_x;
    slice->src_y         = src_y;
    slice->src_w         = src_w;
    slice->src_h         = src_h;
    slice->panel_dst_x   = panel_dst_x;
    slice->lm_dst_x      = (lm_index == 0u) ? panel_dst_x : (panel_dst_x - LIUQIN_DPU_LM_SPLIT_X);
    slice->dst_y         = dst_y;
    slice->dst_w         = dst_w;
    slice->dst_h         = dst_h;
}

LiuqinDisplayStatus liuqin_dpu_split_plane_dual_lm(const LiuqinDpuPlaneReq *req,
                                                   LiuqinDpuDualLmPlan *out_plan)
{
    if (!req || !out_plan) {
        return LIUQIN_DISP_ERR_INVALID_ARG;
    }
    memset(out_plan, 0, sizeof(*out_plan));

    if (req->iova == 0ULL) {
        return LIUQIN_DISP_ERR_ZERO_COPY;
    }
    if ((req->bpp != 4u && req->bpp != 8u) ||
        req->surface_w == 0u || req->surface_h == 0u ||
        req->src_w == 0u || req->src_h == 0u ||
        req->dst_w == 0u || req->dst_h == 0u) {
        return LIUQIN_DISP_ERR_INVALID_ARG;
    }

    const uint64_t min_stride = (uint64_t)req->surface_w * (uint64_t)req->bpp;
    if ((uint64_t)req->stride_bytes < min_stride) {
        return LIUQIN_DISP_ERR_BOUNDS;
    }
    if ((uint64_t)req->src_x + (uint64_t)req->src_w > (uint64_t)req->surface_w ||
        (uint64_t)req->src_y + (uint64_t)req->src_h > (uint64_t)req->surface_h) {
        return LIUQIN_DISP_ERR_BOUNDS;
    }

    const LiuqinSsppPipeInfo *left_pipe = liuqin_dpu_pipe_info(req->left_pipe);
    const LiuqinSsppPipeInfo *right_pipe = liuqin_dpu_pipe_info(req->right_pipe);
    if (!left_pipe || !right_pipe) {
        return LIUQIN_DISP_ERR_INVALID_ARG;
    }

    /* Clip destination rect against native 1800x2880 panel using 64-bit signed arithmetic. */
    const int64_t dst_x0 = (int64_t)req->dst_x;
    const int64_t dst_y0 = (int64_t)req->dst_y;
    const int64_t dst_x1 = dst_x0 + (int64_t)req->dst_w;
    const int64_t dst_y1 = dst_y0 + (int64_t)req->dst_h;

    const int64_t clip_x0 = (dst_x0 < 0) ? 0 : dst_x0;
    const int64_t clip_y0 = (dst_y0 < 0) ? 0 : dst_y0;
    const int64_t clip_x1 = (dst_x1 > (int64_t)LIUQIN_PANEL_PORTRAIT_W)
                                ? (int64_t)LIUQIN_PANEL_PORTRAIT_W
                                : dst_x1;
    const int64_t clip_y1 = (dst_y1 > (int64_t)LIUQIN_PANEL_PORTRAIT_H)
                                ? (int64_t)LIUQIN_PANEL_PORTRAIT_H
                                : dst_y1;

    if (clip_x0 >= clip_x1 || clip_y0 >= clip_y1) {
        out_plan->visible = false;
        return LIUQIN_DISP_OK;
    }

    const uint64_t trim_left = (uint64_t)(clip_x0 - dst_x0);
    const uint64_t trim_top  = (uint64_t)(clip_y0 - dst_y0);
    const uint64_t span_x1   = (uint64_t)(clip_x1 - dst_x0);
    const uint64_t span_y1   = (uint64_t)(clip_y1 - dst_y0);

    const uint32_t c_src_x0 = req->src_x + (uint32_t)((trim_left * (uint64_t)req->src_w) / (uint64_t)req->dst_w);
    const uint32_t c_src_y0 = req->src_y + (uint32_t)((trim_top  * (uint64_t)req->src_h) / (uint64_t)req->dst_h);
    uint32_t c_src_x1       = req->src_x + (uint32_t)((span_x1   * (uint64_t)req->src_w) / (uint64_t)req->dst_w);
    uint32_t c_src_y1       = req->src_y + (uint32_t)((span_y1   * (uint64_t)req->src_h) / (uint64_t)req->dst_h);

    if (c_src_x1 <= c_src_x0) {
        c_src_x1 = (c_src_x0 < req->src_x + req->src_w) ? (c_src_x0 + 1u) : c_src_x0;
    }
    if (c_src_y1 <= c_src_y0) {
        c_src_y1 = (c_src_y0 < req->src_y + req->src_h) ? (c_src_y0 + 1u) : c_src_y0;
    }
    if (c_src_x1 > req->src_x + req->src_w) {
        c_src_x1 = req->src_x + req->src_w;
    }
    if (c_src_y1 > req->src_y + req->src_h) {
        c_src_y1 = req->src_y + req->src_h;
    }

    const uint32_t c_src_w = c_src_x1 - c_src_x0;
    const uint32_t c_src_h = c_src_y1 - c_src_y0;
    const uint32_t c_dst_x = (uint32_t)clip_x0;
    const uint32_t c_dst_y = (uint32_t)clip_y0;
    const uint32_t c_dst_w = (uint32_t)(clip_x1 - clip_x0);
    const uint32_t c_dst_h = (uint32_t)(clip_y1 - clip_y0);

    if (c_src_w == 0u || c_src_h == 0u) {
        out_plan->visible = false;
        return LIUQIN_DISP_OK;
    }

    out_plan->visible = true;

    if ((uint32_t)clip_x1 <= LIUQIN_DPU_LM_SPLIT_X) {
        /* Wholly inside LM0 [0, 900) */
        fill_lm_slice(&out_plan->left, 0u, left_pipe, req,
                      c_src_x0, c_src_y0, c_src_w, c_src_h,
                      c_dst_x, c_dst_y, c_dst_w, c_dst_h);
        out_plan->spans_seam     = false;
        out_plan->lm_mask        = 0x1u;
        out_plan->ctl_flush_mask = left_pipe->flush_bit | LIUQIN_DPU_FLUSH_LM0;
    } else if (c_dst_x >= LIUQIN_DPU_LM_SPLIT_X) {
        /* Wholly inside LM1 [900, 1800) */
        fill_lm_slice(&out_plan->right, 1u, right_pipe, req,
                      c_src_x0, c_src_y0, c_src_w, c_src_h,
                      c_dst_x, c_dst_y, c_dst_w, c_dst_h);
        out_plan->spans_seam     = false;
        out_plan->lm_mask        = 0x2u;
        out_plan->ctl_flush_mask = right_pipe->flush_bit | LIUQIN_DPU_FLUSH_LM1;
    } else {
        /* Spans the 900 px LM0/LM1 seam: require distinct SSPP pipes */
        if (req->left_pipe == req->right_pipe) {
            memset(out_plan, 0, sizeof(*out_plan));
            return LIUQIN_DISP_ERR_INVALID_ARG;
        }
        const uint32_t left_dst_w  = LIUQIN_DPU_LM_SPLIT_X - c_dst_x;
        const uint32_t right_dst_w = c_dst_w - left_dst_w;

        uint32_t left_src_w  = 0u;
        uint32_t right_src_w = 0u;
        uint32_t right_src_x = c_src_x0;

        if (c_src_w == 1u) {
            left_src_w  = 1u;
            right_src_w = 1u;
            right_src_x = c_src_x0;
        } else {
            left_src_w = (uint32_t)(((uint64_t)c_src_w * (uint64_t)left_dst_w) / (uint64_t)c_dst_w);
            if (left_src_w == 0u) {
                left_src_w = 1u;
            } else if (left_src_w >= c_src_w) {
                left_src_w = c_src_w - 1u;
            }
            right_src_w = c_src_w - left_src_w;
            right_src_x = c_src_x0 + left_src_w;
        }

        fill_lm_slice(&out_plan->left, 0u, left_pipe, req,
                      c_src_x0, c_src_y0, left_src_w, c_src_h,
                      c_dst_x, c_dst_y, left_dst_w, c_dst_h);
        fill_lm_slice(&out_plan->right, 1u, right_pipe, req,
                      right_src_x, c_src_y0, right_src_w, c_src_h,
                      LIUQIN_DPU_LM_SPLIT_X, c_dst_y, right_dst_w, c_dst_h);

        out_plan->spans_seam     = true;
        out_plan->lm_mask        = 0x3u;
        out_plan->ctl_flush_mask = left_pipe->flush_bit | right_pipe->flush_bit |
                                   LIUQIN_DPU_FLUSH_LM0 | LIUQIN_DPU_FLUSH_LM1;
    }

    return LIUQIN_DISP_OK;
}

/* -------------------------------------------------------------------------
 * 64x64 ARGB8888 hardware cursor rotation & dual-LM placement
 * ------------------------------------------------------------------------- */

static bool valid_rotation(LiuqinRotation rot)
{
    return rot == LIUQIN_ROT_0 || rot == LIUQIN_ROT_90 ||
           rot == LIUQIN_ROT_180 || rot == LIUQIN_ROT_270;
}

static void rotate_hotspot(LiuqinRotation rot,
                           uint32_t hx,
                           uint32_t hy,
                           uint32_t *out_hx,
                           uint32_t *out_hy)
{
    const uint32_t last = LIUQIN_CURSOR_WIDTH - 1u; /* 63 */
    switch (rot) {
    case LIUQIN_ROT_0:
        *out_hx = hx;
        *out_hy = hy;
        break;
    case LIUQIN_ROT_90:
        *out_hx = last - hy;
        *out_hy = hx;
        break;
    case LIUQIN_ROT_180:
        *out_hx = last - hx;
        *out_hy = last - hy;
        break;
    case LIUQIN_ROT_270:
    default:
        *out_hx = hy;
        *out_hy = last - hx;
        break;
    }
}

LiuqinDisplayStatus liuqin_cursor_rotate_argb8888(const uint32_t *src_pixels,
                                                  uint32_t *dst_pixels,
                                                  LiuqinRotation rotation,
                                                  uint32_t hot_x,
                                                  uint32_t hot_y,
                                                  uint32_t *out_hot_x,
                                                  uint32_t *out_hot_y)
{
    if (!src_pixels || !dst_pixels || src_pixels == dst_pixels) {
        return LIUQIN_DISP_ERR_INVALID_ARG;
    }
    if (!valid_rotation(rotation) ||
        hot_x >= LIUQIN_CURSOR_WIDTH || hot_y >= LIUQIN_CURSOR_HEIGHT) {
        return LIUQIN_DISP_ERR_INVALID_ARG;
    }

    const uint32_t n = LIUQIN_CURSOR_WIDTH;
    for (uint32_t y = 0u; y < n; ++y) {
        for (uint32_t x = 0u; x < n; ++x) {
            const uint32_t px = src_pixels[y * n + x];
            uint32_t dx = x;
            uint32_t dy = y;
            switch (rotation) {
            case LIUQIN_ROT_0:
                dx = x;
                dy = y;
                break;
            case LIUQIN_ROT_90:
                dx = (n - 1u) - y;
                dy = x;
                break;
            case LIUQIN_ROT_180:
                dx = (n - 1u) - x;
                dy = (n - 1u) - y;
                break;
            case LIUQIN_ROT_270:
                dx = y;
                dy = (n - 1u) - x;
                break;
            }
            dst_pixels[dy * n + dx] = px;
        }
    }

    uint32_t rhx = 0u, rhy = 0u;
    rotate_hotspot(rotation, hot_x, hot_y, &rhx, &rhy);
    if (out_hot_x) {
        *out_hot_x = rhx;
    }
    if (out_hot_y) {
        *out_hot_y = rhy;
    }
    return LIUQIN_DISP_OK;
}

LiuqinDisplayStatus liuqin_cursor_place(const LiuqinCursorConfig *cursor,
                                        LiuqinRotation panel_rotation,
                                        LiuqinSsppPipeId left_pipe,
                                        LiuqinSsppPipeId right_pipe,
                                        LiuqinCursorPlacement *out_placement)
{
    if (!cursor || !out_placement || !valid_rotation(panel_rotation)) {
        return LIUQIN_DISP_ERR_INVALID_ARG;
    }
    memset(out_placement, 0, sizeof(*out_placement));
    out_placement->rotation = panel_rotation;

    if (!cursor->visible) {
        out_placement->visible = false;
        return LIUQIN_DISP_OK;
    }
    if (cursor->iova == 0ULL) {
        return LIUQIN_DISP_ERR_ZERO_COPY;
    }
    if (cursor->hot_x >= LIUQIN_CURSOR_WIDTH || cursor->hot_y >= LIUQIN_CURSOR_HEIGHT) {
        return LIUQIN_DISP_ERR_INVALID_ARG;
    }

    const int64_t lx0 = (int64_t)cursor->pos_x - (int64_t)cursor->hot_x;
    const int64_t ly0 = (int64_t)cursor->pos_y - (int64_t)cursor->hot_y;
    const int64_t csz = (int64_t)LIUQIN_CURSOR_WIDTH;
    const int64_t pw  = (int64_t)LIUQIN_PANEL_PORTRAIT_W;
    const int64_t ph  = (int64_t)LIUQIN_PANEL_PORTRAIT_H;

    int64_t box_x = 0;
    int64_t box_y = 0;
    switch (panel_rotation) {
    case LIUQIN_ROT_0:
        /* Portrait logical 1800x2880 -> panel 1800x2880 */
        box_x = lx0;
        box_y = ly0;
        break;
    case LIUQIN_ROT_90:
        /* Landscape logical 2880x1800 -> panel 1800x2880: (lx, ly) -> (1799 - ly, lx) */
        box_x = pw - (ly0 + csz);
        box_y = lx0;
        break;
    case LIUQIN_ROT_180:
        /* Inverted portrait 1800x2880 -> panel 1800x2880: (lx, ly) -> (1799 - lx, 2879 - ly) */
        box_x = pw - (lx0 + csz);
        box_y = ph - (ly0 + csz);
        break;
    case LIUQIN_ROT_270:
        /* Landscape 270° 2880x1800 -> panel 1800x2880: (lx, ly) -> (ly, 2879 - lx) */
        box_x = ly0;
        box_y = ph - (lx0 + csz);
        break;
    }

    /* Guard against absurd coordinates overflowing int32_t */
    if (box_x < -1000000 || box_x > 1000000 || box_y < -1000000 || box_y > 1000000) {
        out_placement->visible = false;
        return LIUQIN_DISP_OK;
    }

    uint32_t rhx = 0u, rhy = 0u;
    rotate_hotspot(panel_rotation, cursor->hot_x, cursor->hot_y, &rhx, &rhy);

    out_placement->rotated_hot_x = rhx;
    out_placement->rotated_hot_y = rhy;
    out_placement->panel_box_x   = (int32_t)box_x;
    out_placement->panel_box_y   = (int32_t)box_y;
    out_placement->panel_hot_x   = (int32_t)(box_x + (int64_t)rhx);
    out_placement->panel_hot_y   = (int32_t)(box_y + (int64_t)rhy);

    LiuqinDpuPlaneReq req;
    memset(&req, 0, sizeof(req));
    req.iova         = cursor->iova;
    req.surface_w    = LIUQIN_CURSOR_WIDTH;
    req.surface_h    = LIUQIN_CURSOR_HEIGHT;
    req.stride_bytes = LIUQIN_CURSOR_STRIDE;
    req.bpp          = LIUQIN_CURSOR_BPP;
    req.src_x        = 0u;
    req.src_y        = 0u;
    req.src_w        = LIUQIN_CURSOR_WIDTH;
    req.src_h        = LIUQIN_CURSOR_HEIGHT;
    req.dst_x        = (int32_t)box_x;
    req.dst_y        = (int32_t)box_y;
    req.dst_w        = LIUQIN_CURSOR_WIDTH;
    req.dst_h        = LIUQIN_CURSOR_HEIGHT;
    req.left_pipe    = left_pipe;
    req.right_pipe   = right_pipe;

    LiuqinDisplayStatus st = liuqin_dpu_split_plane_dual_lm(&req, &out_placement->lm_plan);
    if (st != LIUQIN_DISP_OK) {
        return st;
    }
    out_placement->visible = out_placement->lm_plan.visible;
    return LIUQIN_DISP_OK;
}

/* -------------------------------------------------------------------------
 * Zero-copy triple-buffered multi-pipe swapchain
 * ------------------------------------------------------------------------- */

static uint32_t format_bpp(LiuqinPixelFormat fmt)
{
    switch (fmt) {
    case LIUQIN_FMT_BGRX8888:
    case LIUQIN_FMT_BGRA8888:
    case LIUQIN_FMT_ARGB8888:
        return 4u;
    case LIUQIN_FMT_RGBA16F:
        return 8u;
    default:
        return 0u;
    }
}

LiuqinDisplayStatus liuqin_swapchain_init(LiuqinSwapchain *sc,
                                          uint32_t refresh_hz,
                                          uint32_t width,
                                          uint32_t height,
                                          uint32_t stride_bytes)
{
    if (!sc || width == 0u || height == 0u || stride_bytes < width * 4u) {
        return LIUQIN_DISP_ERR_INVALID_ARG;
    }
    const LiuqinRefreshProfile *prof = liuqin_display_get_refresh_profile(refresh_hz);
    if (!prof) {
        return LIUQIN_DISP_ERR_UNSUPPORTED;
    }

    memset(sc, 0, sizeof(*sc));
    sc->scanning_slot   = -1;
    sc->next_generation = 1ULL;
    sc->refresh_hz      = prof->refresh_hz;
    sc->frame_period_ns = prof->frame_period_ns;
    sc->width           = width;
    sc->height          = height;
    sc->stride_bytes    = stride_bytes;
    sc->left_pipe       = LIUQIN_SSPP_VIG0;
    sc->right_pipe      = LIUQIN_SSPP_VIG1;

    for (uint32_t i = 0u; i < LIUQIN_SWAPCHAIN_DEPTH; ++i) {
        sc->slots[i].slot_index = i;
        sc->slots[i].state      = LIUQIN_SLOT_UNREGISTERED;
    }
    return LIUQIN_DISP_OK;
}

LiuqinDisplayStatus liuqin_swapchain_register_buffer(LiuqinSwapchain *sc,
                                                     uint32_t slot_index,
                                                     uint64_t iova,
                                                     uint64_t phys_addr,
                                                     uint32_t width,
                                                     uint32_t height,
                                                     uint32_t stride_bytes,
                                                     LiuqinPixelFormat format)
{
    if (!sc || slot_index >= LIUQIN_SWAPCHAIN_DEPTH) {
        return LIUQIN_DISP_ERR_INVALID_ARG;
    }
    if (iova == 0ULL) {
        return LIUQIN_DISP_ERR_ZERO_COPY;
    }
    const uint32_t bpp = format_bpp(format);
    if (bpp == 0u || width == 0u || height == 0u ||
        (uint64_t)stride_bytes < (uint64_t)width * (uint64_t)bpp) {
        return LIUQIN_DISP_ERR_INVALID_ARG;
    }

    LiuqinSwapBuffer *slot = &sc->slots[slot_index];
    if (slot->state != LIUQIN_SLOT_UNREGISTERED && slot->state != LIUQIN_SLOT_FREE) {
        return LIUQIN_DISP_ERR_STATE;
    }

    slot->slot_index     = slot_index;
    slot->state          = LIUQIN_SLOT_FREE;
    slot->iova           = iova;
    slot->phys_addr      = phys_addr;
    slot->width          = width;
    slot->height         = height;
    slot->stride_bytes   = stride_bytes;
    slot->format         = format;
    slot->generation     = 0ULL;
    slot->submit_time_ns = 0ULL;
    slot->latch_time_ns  = 0ULL;
    slot->retire_time_ns = 0ULL;
    slot->zero_copy      = true;
    return LIUQIN_DISP_OK;
}

LiuqinDisplayStatus liuqin_swapchain_set_refresh_hz(LiuqinSwapchain *sc,
                                                    uint32_t refresh_hz)
{
    if (!sc) {
        return LIUQIN_DISP_ERR_INVALID_ARG;
    }
    const LiuqinRefreshProfile *prof = liuqin_display_get_refresh_profile(refresh_hz);
    if (!prof) {
        return LIUQIN_DISP_ERR_UNSUPPORTED;
    }
    sc->refresh_hz      = prof->refresh_hz;
    sc->frame_period_ns = prof->frame_period_ns;
    return LIUQIN_DISP_OK;
}

LiuqinDisplayStatus liuqin_swapchain_acquire(LiuqinSwapchain *sc,
                                             uint32_t *out_slot,
                                             uint64_t *out_fence)
{
    if (!sc || !out_slot || !out_fence) {
        return LIUQIN_DISP_ERR_INVALID_ARG;
    }

    /* Select the oldest FREE slot (round-robin fairness via generation) */
    int32_t pick = -1;
    uint64_t oldest_gen = UINT64_MAX;
    for (uint32_t i = 0u; i < LIUQIN_SWAPCHAIN_DEPTH; ++i) {
        if (sc->slots[i].state == LIUQIN_SLOT_FREE && sc->slots[i].iova != 0ULL) {
            if (sc->slots[i].generation < oldest_gen) {
                oldest_gen = sc->slots[i].generation;
                pick = (int32_t)i;
            }
        }
    }

    if (pick < 0) {
        sc->acquire_busy_count++;
        return LIUQIN_DISP_ERR_BUSY;
    }

    LiuqinSwapBuffer *slot = &sc->slots[(uint32_t)pick];
    slot->state      = LIUQIN_SLOT_ACQUIRED;
    slot->generation = sc->next_generation++;
    *out_slot        = slot->slot_index;
    *out_fence       = slot->generation;
    return LIUQIN_DISP_OK;
}

LiuqinDisplayStatus liuqin_swapchain_queue(LiuqinSwapchain *sc,
                                           uint32_t slot_index,
                                           uint64_t fence,
                                           uint64_t submit_time_ns)
{
    if (!sc || slot_index >= LIUQIN_SWAPCHAIN_DEPTH || fence == 0ULL) {
        return LIUQIN_DISP_ERR_INVALID_ARG;
    }

    LiuqinSwapBuffer *slot = &sc->slots[slot_index];
    if (slot->state != LIUQIN_SLOT_ACQUIRED) {
        return LIUQIN_DISP_ERR_STATE;
    }
    if (slot->generation != fence) {
        return LIUQIN_DISP_ERR_FENCE;
    }
    if (slot->iova == 0ULL || !slot->zero_copy) {
        return LIUQIN_DISP_ERR_ZERO_COPY;
    }
    if (sc->pending_count >= LIUQIN_SWAPCHAIN_DEPTH) {
        return LIUQIN_DISP_ERR_BUSY;
    }

    slot->state          = LIUQIN_SLOT_QUEUED;
    slot->submit_time_ns = submit_time_ns;
    sc->pending_queue[sc->pending_tail] = slot_index;
    sc->pending_tail = (sc->pending_tail + 1u) % LIUQIN_SWAPCHAIN_DEPTH;
    sc->pending_count++;
    return LIUQIN_DISP_OK;
}

LiuqinDisplayStatus liuqin_swapchain_vsync_retire(LiuqinSwapchain *sc,
                                                  uint64_t vsync_time_ns,
                                                  LiuqinVsyncResult *out_result)
{
    if (!sc || !out_result) {
        return LIUQIN_DISP_ERR_INVALID_ARG;
    }
    memset(out_result, 0, sizeof(*out_result));
    out_result->vsync_time_ns = vsync_time_ns;
    sc->vsync_count++;
    sc->last_vsync_ns = vsync_time_ns;

    if (sc->pending_count == 0u) {
        if (sc->scanning_slot >= 0) {
            out_result->scanning_slot  = (uint32_t)sc->scanning_slot;
            out_result->scanning_fence = sc->slots[sc->scanning_slot].generation;
        }
        return LIUQIN_DISP_OK;
    }

    const uint32_t next_idx = sc->pending_queue[sc->pending_head];
    LiuqinSwapBuffer *next_buf = &sc->slots[next_idx];
    if (next_buf->state != LIUQIN_SLOT_QUEUED || next_buf->iova == 0ULL) {
        return LIUQIN_DISP_ERR_STATE;
    }

    /* Build dual-LM SSPP zero-copy scanout plan for the newly latched frame */
    LiuqinDpuPlaneReq req;
    memset(&req, 0, sizeof(req));
    req.iova         = next_buf->iova;
    req.surface_w    = next_buf->width;
    req.surface_h    = next_buf->height;
    req.stride_bytes = next_buf->stride_bytes;
    req.bpp          = format_bpp(next_buf->format);
    req.src_x        = 0u;
    req.src_y        = 0u;
    req.src_w        = next_buf->width;
    req.src_h        = next_buf->height;
    req.dst_x        = 0;
    req.dst_y        = 0;
    req.dst_w        = LIUQIN_PANEL_PORTRAIT_W;
    req.dst_h        = LIUQIN_PANEL_PORTRAIT_H;
    req.left_pipe    = sc->left_pipe;
    req.right_pipe   = sc->right_pipe;

    LiuqinDisplayStatus plan_st = liuqin_dpu_split_plane_dual_lm(&req, &out_result->scanout_plan);
    if (plan_st != LIUQIN_DISP_OK) {
        return plan_st;
    }

    /* Advance FIFO head only after plan succeeds */
    sc->pending_head = (sc->pending_head + 1u) % LIUQIN_SWAPCHAIN_DEPTH;
    sc->pending_count--;

    /* Retire previous scanning buffer if one was active */
    if (sc->scanning_slot >= 0) {
        LiuqinSwapBuffer *prev_buf = &sc->slots[sc->scanning_slot];
        prev_buf->state          = LIUQIN_SLOT_RETIRED;
        prev_buf->retire_time_ns = vsync_time_ns;
        sc->last_retired_fence   = prev_buf->generation;
        out_result->retired       = true;
        out_result->retired_slot  = prev_buf->slot_index;
        out_result->retired_fence = prev_buf->generation;
    }

    /* Latch new scanning buffer directly via SSPP IOVA (zero CPU memcpy) */
    next_buf->state         = LIUQIN_SLOT_SCANNING;
    next_buf->latch_time_ns = vsync_time_ns;
    sc->scanning_slot       = (int32_t)next_idx;
    sc->flips_completed++;
    sc->zero_copy_flips++;

    out_result->flipped        = true;
    out_result->scanning_slot  = next_idx;
    out_result->scanning_fence = next_buf->generation;
    return LIUQIN_DISP_OK;
}

LiuqinDisplayStatus liuqin_swapchain_release(LiuqinSwapchain *sc,
                                             uint32_t slot_index,
                                             uint64_t fence)
{
    if (!sc || slot_index >= LIUQIN_SWAPCHAIN_DEPTH || fence == 0ULL) {
        return LIUQIN_DISP_ERR_INVALID_ARG;
    }

    LiuqinSwapBuffer *slot = &sc->slots[slot_index];
    /* Only RETIRED (or aborted ACQUIRED) buffers may be released; never SCANNING or QUEUED. */
    if (slot->state != LIUQIN_SLOT_RETIRED && slot->state != LIUQIN_SLOT_ACQUIRED) {
        return LIUQIN_DISP_ERR_STATE;
    }
    if (slot->generation != fence) {
        return LIUQIN_DISP_ERR_FENCE;
    }

    slot->state = LIUQIN_SLOT_FREE;
    return LIUQIN_DISP_OK;
}

/* -------------------------------------------------------------------------
 * Kinetic KTZ8866 CIE-1931 brightness curve, thermal cap, ramp & blanking
 * ------------------------------------------------------------------------- */

static uint16_t clamp_ktz_level(uint32_t level)
{
    return (level > LIUQIN_KTZ8866_MAX_LEVEL) ? (uint16_t)LIUQIN_KTZ8866_MAX_LEVEL : (uint16_t)level;
}

void liuqin_ktz8866_pack_regs(uint16_t level, LiuqinKtz8866Regs *out_regs)
{
    if (!out_regs) {
        return;
    }
    const uint16_t clamped = clamp_ktz_level(level);
    out_regs->level = clamped;
    out_regs->lsb   = (uint8_t)(clamped & 0x07u);
    out_regs->msb   = (uint8_t)((clamped >> 3u) & 0xFFu);
}

uint16_t liuqin_ktz8866_unpack_regs(uint8_t lsb, uint8_t msb)
{
    return (uint16_t)(((uint16_t)msb << 3u) | (uint16_t)(lsb & 0x07u));
}

uint16_t liuqin_ktz8866_u16_to_level(uint16_t value_u16)
{
    if (value_u16 == 0u) {
        return 0u;
    }
    if (value_u16 == LIUQIN_BRIGHTNESS_MAX_U16) {
        return LIUQIN_KTZ8866_MAX_LEVEL;
    }

    /* Piecewise-linear fixed-point interpolation over 256 intervals (zero float) */
    const uint32_t scaled = (uint32_t)value_u16 * 256u;
    const uint32_t idx    = scaled / LIUQIN_BRIGHTNESS_MAX_U16;
    const uint32_t rem    = scaled % LIUQIN_BRIGHTNESS_MAX_U16;

    const uint32_t v0 = kCie1931Lut[idx];
    const uint32_t v1 = kCie1931Lut[idx + 1u];
    uint32_t level    = v0 + (((v1 - v0) * rem + (LIUQIN_BRIGHTNESS_MAX_U16 / 2u)) /
                              LIUQIN_BRIGHTNESS_MAX_U16);
    if (level == 0u) {
        level = 1u; /* Keep non-zero slider perceptibly lit */
    }
    return clamp_ktz_level(level);
}

uint16_t liuqin_ktz8866_1024_to_level(uint32_t value_1024)
{
    if (value_1024 == 0u) {
        return 0u;
    }
    if (value_1024 >= LIUQIN_BRIGHTNESS_MAX_1024) {
        return LIUQIN_KTZ8866_MAX_LEVEL;
    }
    const uint16_t u16 = (uint16_t)((value_1024 * LIUQIN_BRIGHTNESS_MAX_U16 +
                                     (LIUQIN_BRIGHTNESS_MAX_1024 / 2u)) /
                                    LIUQIN_BRIGHTNESS_MAX_1024);
    return liuqin_ktz8866_u16_to_level(u16);
}

uint16_t liuqin_ktz8866_level_to_u16(uint16_t hw_level)
{
    const uint16_t lvl = clamp_ktz_level(hw_level);
    if (lvl == 0u) {
        return 0u;
    }
    if (lvl >= LIUQIN_KTZ8866_MAX_LEVEL) {
        return LIUQIN_BRIGHTNESS_MAX_U16;
    }

    /* Binary search largest index lo such that kCie1931Lut[lo] <= lvl */
    uint32_t lo = 0u;
    uint32_t hi = 256u;
    while (lo + 1u < hi) {
        const uint32_t mid = lo + (hi - lo) / 2u;
        if (kCie1931Lut[mid] <= lvl) {
            lo = mid;
        } else {
            hi = mid;
        }
    }

    const uint32_t v0 = kCie1931Lut[lo];
    const uint32_t v1 = kCie1931Lut[lo + 1u];
    const uint32_t base_u16 = (lo * LIUQIN_BRIGHTNESS_MAX_U16) / 256u;
    const uint32_t next_u16 = ((lo + 1u) * LIUQIN_BRIGHTNESS_MAX_U16) / 256u;

    if (v1 <= v0) {
        return (uint16_t)base_u16;
    }
    const uint32_t frac = ((uint32_t)(lvl - v0) * (next_u16 - base_u16) + ((v1 - v0) / 2u)) / (v1 - v0);
    const uint32_t res  = base_u16 + frac;
    return (res > LIUQIN_BRIGHTNESS_MAX_U16) ? (uint16_t)LIUQIN_BRIGHTNESS_MAX_U16 : (uint16_t)res;
}

uint32_t liuqin_ktz8866_level_to_1024(uint16_t hw_level)
{
    const uint16_t u16 = liuqin_ktz8866_level_to_u16(hw_level);
    return ((uint32_t)u16 * LIUQIN_BRIGHTNESS_MAX_1024 + (LIUQIN_BRIGHTNESS_MAX_U16 / 2u)) /
           LIUQIN_BRIGHTNESS_MAX_U16;
}

static uint16_t brightness_active_cap(const LiuqinBrightnessController *ctrl)
{
    uint16_t cap = ctrl->thermal_cap_hw;
    if (ctrl->low_power_enabled && ctrl->low_power_cap_hw < cap) {
        cap = ctrl->low_power_cap_hw;
    }
    return cap;
}

static void brightness_retarget(LiuqinBrightnessController *ctrl,
                                uint16_t ramp_frames,
                                LiuqinKtz8866Regs *out_immediate)
{
    if (ctrl->blanked) {
        ctrl->effective_target_hw = 0u;
        ctrl->current_hw          = 0u;
        ctrl->ramp_start_hw       = 0u;
        ctrl->ramp_step_index     = 0u;
        ctrl->ramp_total_steps    = 0u;
        if (out_immediate) {
            liuqin_ktz8866_pack_regs(0u, out_immediate);
        }
        return;
    }

    const uint16_t cap = brightness_active_cap(ctrl);
    const uint16_t eff = (ctrl->desired_hw <= cap) ? ctrl->desired_hw : cap;
    ctrl->effective_target_hw = eff;

    if (ramp_frames == 0u || ctrl->current_hw == eff) {
        ctrl->current_hw       = eff;
        ctrl->ramp_start_hw    = eff;
        ctrl->ramp_step_index  = 0u;
        ctrl->ramp_total_steps = 0u;
    } else {
        ctrl->ramp_start_hw    = ctrl->current_hw;
        ctrl->ramp_step_index  = 0u;
        ctrl->ramp_total_steps = ramp_frames;
    }

    if (out_immediate) {
        liuqin_ktz8866_pack_regs(ctrl->current_hw, out_immediate);
    }
}

void liuqin_brightness_init(LiuqinBrightnessController *ctrl, uint16_t initial_hw_level)
{
    if (!ctrl) {
        return;
    }
    memset(ctrl, 0, sizeof(*ctrl));
    const uint16_t lvl = clamp_ktz_level(initial_hw_level);
    const uint16_t u16 = liuqin_ktz8866_level_to_u16(lvl);

    ctrl->user_u16            = u16;
    ctrl->desired_hw          = lvl;
    ctrl->effective_target_hw = lvl;
    ctrl->current_hw          = lvl;
    ctrl->saved_unblank_hw    = (lvl >= LIUQIN_KTZ8866_MIN_VISIBLE)
                                    ? lvl
                                    : (uint16_t)LIUQIN_KTZ8866_DEFAULT_LEVEL;
    ctrl->saved_unblank_u16   = liuqin_ktz8866_level_to_u16(ctrl->saved_unblank_hw);
    ctrl->thermal_cap_hw      = LIUQIN_KTZ8866_MAX_LEVEL;
    ctrl->low_power_cap_hw    = LIUQIN_KTZ8866_MAX_LEVEL;
    ctrl->low_power_enabled   = false;
    ctrl->blanked             = false;
    ctrl->ramp_start_hw       = lvl;
}

LiuqinDisplayStatus liuqin_brightness_set_target_u16(LiuqinBrightnessController *ctrl,
                                                     uint16_t value_u16,
                                                     uint16_t ramp_frames,
                                                     LiuqinKtz8866Regs *out_immediate)
{
    if (!ctrl) {
        return LIUQIN_DISP_ERR_INVALID_ARG;
    }
    const uint16_t hw = liuqin_ktz8866_u16_to_level(value_u16);
    ctrl->user_u16   = value_u16;
    ctrl->desired_hw = hw;
    if (value_u16 > 0u) {
        ctrl->saved_unblank_u16 = value_u16;
        ctrl->saved_unblank_hw  = hw;
    }
    brightness_retarget(ctrl, ramp_frames, out_immediate);
    return LIUQIN_DISP_OK;
}

LiuqinDisplayStatus liuqin_brightness_set_target_1024(LiuqinBrightnessController *ctrl,
                                                      uint32_t value_1024,
                                                      uint16_t ramp_frames,
                                                      LiuqinKtz8866Regs *out_immediate)
{
    if (!ctrl) {
        return LIUQIN_DISP_ERR_INVALID_ARG;
    }
    if (value_1024 > LIUQIN_BRIGHTNESS_MAX_1024) {
        value_1024 = LIUQIN_BRIGHTNESS_MAX_1024;
    }
    const uint16_t u16 = (value_1024 == LIUQIN_BRIGHTNESS_MAX_1024)
                             ? (uint16_t)LIUQIN_BRIGHTNESS_MAX_U16
                             : (uint16_t)((value_1024 * LIUQIN_BRIGHTNESS_MAX_U16 +
                                           (LIUQIN_BRIGHTNESS_MAX_1024 / 2u)) /
                                          LIUQIN_BRIGHTNESS_MAX_1024);
    return liuqin_brightness_set_target_u16(ctrl, u16, ramp_frames, out_immediate);
}

LiuqinDisplayStatus liuqin_brightness_set_thermal_cap(LiuqinBrightnessController *ctrl,
                                                      uint16_t max_hw_level,
                                                      uint16_t ramp_frames,
                                                      LiuqinKtz8866Regs *out_immediate)
{
    if (!ctrl) {
        return LIUQIN_DISP_ERR_INVALID_ARG;
    }
    ctrl->thermal_cap_hw = clamp_ktz_level(max_hw_level);
    brightness_retarget(ctrl, ramp_frames, out_immediate);
    return LIUQIN_DISP_OK;
}

LiuqinDisplayStatus liuqin_brightness_set_low_power(LiuqinBrightnessController *ctrl,
                                                    bool enabled,
                                                    uint16_t cap_hw_level,
                                                    uint16_t ramp_frames,
                                                    LiuqinKtz8866Regs *out_immediate)
{
    if (!ctrl) {
        return LIUQIN_DISP_ERR_INVALID_ARG;
    }
    ctrl->low_power_enabled = enabled;
    ctrl->low_power_cap_hw  = clamp_ktz_level(cap_hw_level);
    brightness_retarget(ctrl, ramp_frames, out_immediate);
    return LIUQIN_DISP_OK;
}

bool liuqin_brightness_step_frame(LiuqinBrightnessController *ctrl,
                                  LiuqinKtz8866Regs *out_regs)
{
    if (!ctrl) {
        return false;
    }
    if (ctrl->blanked || ctrl->ramp_total_steps == 0u ||
        ctrl->ramp_step_index >= ctrl->ramp_total_steps) {
        if (out_regs) {
            liuqin_ktz8866_pack_regs(ctrl->current_hw, out_regs);
        }
        return false;
    }

    const uint16_t prev = ctrl->current_hw;
    ctrl->ramp_step_index++;

    uint16_t next = ctrl->effective_target_hw;
    if (ctrl->ramp_step_index < ctrl->ramp_total_steps) {
        const int32_t delta = (int32_t)ctrl->effective_target_hw - (int32_t)ctrl->ramp_start_hw;
        const int32_t step  = (int32_t)ctrl->ramp_step_index;
        const int32_t total = (int32_t)ctrl->ramp_total_steps;
        int32_t interp = 0;
        if (delta >= 0) {
            interp = (int32_t)ctrl->ramp_start_hw + ((delta * step + total / 2) / total);
        } else {
            interp = (int32_t)ctrl->ramp_start_hw - (((-delta) * step + total / 2) / total);
        }
        if (interp < 0) {
            interp = 0;
        }
        next = clamp_ktz_level((uint32_t)interp);
    } else {
        ctrl->ramp_total_steps = 0u;
        ctrl->ramp_step_index  = 0u;
        ctrl->ramp_start_hw    = ctrl->effective_target_hw;
    }

    ctrl->current_hw = next;
    if (out_regs) {
        liuqin_ktz8866_pack_regs(next, out_regs);
    }
    return next != prev;
}

LiuqinDisplayStatus liuqin_brightness_set_blank(LiuqinBrightnessController *ctrl,
                                                bool blank,
                                                uint16_t unblank_ramp_frames,
                                                LiuqinKtz8866Regs *out_regs)
{
    if (!ctrl) {
        return LIUQIN_DISP_ERR_INVALID_ARG;
    }

    if (blank) {
        if (!ctrl->blanked) {
            if (ctrl->user_u16 > 0u && ctrl->desired_hw > 0u) {
                ctrl->saved_unblank_u16 = ctrl->user_u16;
                ctrl->saved_unblank_hw  = ctrl->desired_hw;
            }
            ctrl->blanked = true;
        }
        brightness_retarget(ctrl, 0u, out_regs);
        return LIUQIN_DISP_OK;
    }

    /* Unblank: restore preserved non-zero level cleanly, respecting active caps */
    if (ctrl->blanked) {
        ctrl->blanked = false;
        if (ctrl->saved_unblank_u16 == 0u || ctrl->saved_unblank_hw == 0u) {
            ctrl->saved_unblank_hw  = LIUQIN_KTZ8866_DEFAULT_LEVEL;
            ctrl->saved_unblank_u16 = liuqin_ktz8866_level_to_u16(ctrl->saved_unblank_hw);
        }
        ctrl->user_u16   = ctrl->saved_unblank_u16;
        ctrl->desired_hw = liuqin_ktz8866_u16_to_level(ctrl->user_u16);
        brightness_retarget(ctrl, unblank_ramp_frames, out_regs);
    } else if (out_regs) {
        liuqin_ktz8866_pack_regs(ctrl->current_hw, out_regs);
    }
    return LIUQIN_DISP_OK;
}

bool liuqin_brightness_is_ramping(const LiuqinBrightnessController *ctrl)
{
    if (!ctrl) {
        return false;
    }
    return !ctrl->blanked &&
           ctrl->ramp_total_steps > 0u &&
           ctrl->ramp_step_index < ctrl->ramp_total_steps;
}
