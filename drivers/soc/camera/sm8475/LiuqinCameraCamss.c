/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Xiaomi Pad 6 Pro (liuqin, Qualcomm SM8475 / cape) Phase 5 Dual Camera
 * CAMSS (CSIPHY v2.1.3 / CSID 680 / VFE 680 RDI) + CCI v2 I2C Engine +
 * Rear Samsung S5KJN1 (0x38E1) & Front Sony IMX596 (0x0596) Pipeline.
 *
 * Pure ISO C11, zero dynamic allocation, zero floating point, 0 B static
 * mutable .data/.bss. All state is caller-owned.
 */

#include "LiuqinCameraCamss.h"

#include <string.h>

/* =========================================================================
 * Immutable Hardware Tables (.rodata only — 0 B mutable .data/.bss)
 * ========================================================================= */

typedef struct CciHwTiming {
    uint16_t thigh;
    uint16_t tlow;
    uint16_t tsu_sto;
    uint16_t tsu_sta;
    uint16_t thd_dat;
    uint16_t thd_sta;
    uint16_t tbuf;
    uint8_t  scl_stretch_en;
    uint16_t trdhld;
    uint16_t tsp;
} CciHwTiming;

/* Exact cci_v2_data timing parameters (drivers/i2c/busses/i2c-qcom-cci.c:743-786) */
static const CciHwTiming kCciV2Timings[3] = {
    /* LIUQIN_CCI_SPEED_STANDARD_100K */
    { 201u, 174u, 204u, 231u, 22u, 162u, 227u, 0u, 6u, 3u },
    /* LIUQIN_CCI_SPEED_FAST_400K */
    {  38u,  56u,  40u,  40u, 22u,  35u,  62u, 0u, 6u, 3u },
    /* LIUQIN_CCI_SPEED_FAST_PLUS_1M (SM8475 DTS default) */
    {  16u,  22u,  17u,  18u, 16u,  15u,  24u, 0u, 3u, 3u },
};

/*
 * Rear Samsung S5KJN1 4-in-1 binned & cropped modes (4-lane MIPI CSI-2, 700 MHz DDR).
 * Mode 0: 4080x3072 @ 30fps (upstream s5kjn1_supported_modes 4-in-1 binned)
 * Mode 1: 4080x3060 @ 30fps (liuqin 19.2 MHz vendor table, s5kjn1.c:1018-1025)
 * Mode 2: 3840x2160 @ 30fps (4K UHD 16:9 crop)
 * Mode 3: 1920x1080 @ 30fps (1080p HD 16:9)
 */
static const LiuqinCamSensorMode kS5kjn1Modes[4] = {
    {
        .mode_index       = 0u,
        .width            = 4080u,
        .height           = 3072u,
        .fps              = 30u,
        .hts              = 4352u,
        .vts              = 4288u,
        .default_exposure = 3840u,
        .exposure_margin  = 22u,
        .x_start          = 0u,
        .y_start          = 0u,
        .x_end            = 8159u,
        .y_end            = 6143u,
        .csi_lanes        = 4u,
        .link_freq_hz     = LIUQIN_REAR_S5KJN1_LINK_FREQ_HZ,
    },
    {
        .mode_index       = 1u,
        .width            = 4080u,
        .height           = 3060u,
        .fps              = 30u,
        .hts              = 5888u,
        .vts              = 3164u,
        .default_exposure = 256u,
        .exposure_margin  = 22u,
        .x_start          = 0u,
        .y_start          = 12u,
        .x_end            = 8159u,
        .y_end            = 6131u,
        .csi_lanes        = 4u,
        .link_freq_hz     = LIUQIN_REAR_S5KJN1_LINK_FREQ_HZ,
    },
    {
        .mode_index       = 2u,
        .width            = 3840u,
        .height           = 2160u,
        .fps              = 30u,
        .hts              = 4352u,
        .vts              = 2280u,
        .default_exposure = 1800u,
        .exposure_margin  = 22u,
        .x_start          = 240u,
        .y_start          = 912u,
        .x_end            = 7919u,
        .y_end            = 5231u,
        .csi_lanes        = 4u,
        .link_freq_hz     = LIUQIN_REAR_S5KJN1_LINK_FREQ_HZ,
    },
    {
        .mode_index       = 3u,
        .width            = 1920u,
        .height           = 1080u,
        .fps              = 30u,
        .hts              = 4352u,
        .vts              = 1140u,
        .default_exposure = 900u,
        .exposure_margin  = 22u,
        .x_start          = 240u,
        .y_start          = 912u,
        .x_end            = 7919u,
        .y_end            = 5231u,
        .csi_lanes        = 4u,
        .link_freq_hz     = LIUQIN_REAR_S5KJN1_LINK_FREQ_HZ,
    },
};

/*
 * Front Sony IMX596 20MP landscape FaceTime/Zoom camera modes (4-lane MIPI CSI-2).
 * Mode 0: 2592x1944 @ 30fps (5MP 2x2 binned 4:3)
 * Mode 1: 1920x1080 @ 30fps (1080p FaceTime HD 16:9)
 * Mode 2: 1280x720  @ 30fps (720p video call 16:9)
 */
static const LiuqinCamSensorMode kImx596Modes[3] = {
    {
        .mode_index       = 0u,
        .width            = 2592u,
        .height           = 1944u,
        .fps              = 30u,
        .hts              = 3104u,
        .vts              = 2048u,
        .default_exposure = 1200u,
        .exposure_margin  = 10u,
        .x_start          = 0u,
        .y_start          = 0u,
        .x_end            = 5183u,
        .y_end            = 3887u,
        .csi_lanes        = 4u,
        .link_freq_hz     = 600000000ULL,
    },
    {
        .mode_index       = 1u,
        .width            = 1920u,
        .height           = 1080u,
        .fps              = 30u,
        .hts              = 3104u,
        .vts              = 1200u,
        .default_exposure = 800u,
        .exposure_margin  = 10u,
        .x_start          = 672u,
        .y_start          = 864u,
        .x_end            = 4511u,
        .y_end            = 3023u,
        .csi_lanes        = 4u,
        .link_freq_hz     = 480000000ULL,
    },
    {
        .mode_index       = 2u,
        .width            = 1280u,
        .height           = 720u,
        .fps              = 30u,
        .hts              = 3104u,
        .vts              = 800u,
        .default_exposure = 500u,
        .exposure_margin  = 10u,
        .x_start          = 672u,
        .y_start          = 864u,
        .x_end            = 4511u,
        .y_end            = 3023u,
        .csi_lanes        = 4u,
        .link_freq_hz     = 480000000ULL,
    },
};

/* Bayer order indexed by ((vflip ? 2 : 0) | (hmirror ? 1 : 0)) */
static const LiuqinCamBayerOrder kS5kjn1BayerMap[4] = {
    LIUQIN_CAM_BAYER_GRBG,
    LIUQIN_CAM_BAYER_RGGB,
    LIUQIN_CAM_BAYER_BGGR,
    LIUQIN_CAM_BAYER_GBRG,
};

static const LiuqinCamBayerOrder kImx596BayerMap[4] = {
    LIUQIN_CAM_BAYER_RGGB,
    LIUQIN_CAM_BAYER_GRBG,
    LIUQIN_CAM_BAYER_GBRG,
    LIUQIN_CAM_BAYER_BGGR,
};

/* SM8450/SM8475 CSIPHY v2.1.3 lane settle register offsets (camss-csiphy-3ph-1-0.c) */
static const uint32_t kCsiphySettleRegs[5] = {
    LIUQIN_CSIPHY_LN0_SETTLE_REG,
    LIUQIN_CSIPHY_LN1_SETTLE_REG,
    LIUQIN_CSIPHY_LN2_SETTLE_REG,
    LIUQIN_CSIPHY_LN3_SETTLE_REG,
    LIUQIN_CSIPHY_CLK_SETTLE_REG,
};

/* =========================================================================
 * Internal MMIO & Math Helpers
 * ========================================================================= */

static uint32_t mmio_read(const LiuqinCamMmioOps *ops, uint32_t off)
{
    return ops->read32(ops->ctx, off);
}

static void mmio_write(const LiuqinCamMmioOps *ops, uint32_t off, uint32_t val)
{
    ops->write32(ops->ctx, off, val);
}

static void mmio_delay(const LiuqinCamMmioOps *ops, uint32_t us)
{
    if (ops && ops->delay_us && us > 0u) {
        ops->delay_us(ops->ctx, us);
    }
}

static uint32_t align_up_u32(uint32_t val, uint32_t align)
{
    return (val + (align - 1u)) & ~(align - 1u);
}

static uint32_t clamp_u32(uint32_t val, uint32_t lo, uint32_t hi)
{
    if (val < lo) {
        return lo;
    }
    if (val > hi) {
        return hi;
    }
    return val;
}

static bool mmio_ops_valid(const LiuqinCamMmioOps *ops)
{
    return ops != NULL && ops->read32 != NULL && ops->write32 != NULL;
}

/* =========================================================================
 * Board Defaults, Capabilities, Layout & QTimer Helpers
 * ========================================================================= */

int liuqin_cam_default_board_config(LiuqinCamSensorSlot slot, LiuqinCamBoardConfig *out)
{
    if (!out) {
        return LIUQIN_CAM_ERR_NULL;
    }
    memset(out, 0, sizeof(*out));

    if (slot == LIUQIN_CAM_SLOT_REAR_S5KJN1) {
        /* 100% verified from yzddmr6/linux-sm8450-liuqin sm8475-xiaomi-liuqin.dts */
        out->slot             = LIUQIN_CAM_SLOT_REAR_S5KJN1;
        out->facing           = LIUQIN_CAM_FACING_BACK;
        out->board_flags      = LIUQIN_CAM_BOARD_FLAG_DT_VERIFIED;
        out->cci_index        = LIUQIN_REAR_S5KJN1_CCI_INDEX;
        out->cci_master       = LIUQIN_REAR_S5KJN1_CCI_MASTER;
        out->i2c_addr7        = LIUQIN_REAR_S5KJN1_I2C_ADDR;
        out->csiphy_id        = LIUQIN_REAR_S5KJN1_CSIPHY_ID;
        out->csid_id          = 0u;
        out->vfe_id           = 0u;
        out->rdi_channel      = 0u;
        out->csi_lanes        = 4u;
        out->clock_lane       = 7u;
        out->lane_assign      = 0x3210u;
        out->mclk_index       = LIUQIN_REAR_S5KJN1_MCLK_INDEX;
        out->mclk_gpio        = LIUQIN_REAR_S5KJN1_MCLK_GPIO;
        out->mclk_hz          = LIUQIN_REAR_S5KJN1_MCLK_HZ;
        out->reset_gpio       = LIUQIN_REAR_S5KJN1_RESET_GPIO;
        out->avdd_gpio        = LIUQIN_REAR_S5KJN1_AVDD_GPIO;
        out->dvdd_gpio        = LIUQIN_REAR_S5KJN1_DVDD_GPIO;
        out->rotation_deg     = LIUQIN_REAR_S5KJN1_ROTATION_DEG;
        out->chip_id_reg      = LIUQIN_S5KJN1_REG_CHIP_ID;
        out->expected_chip_id = LIUQIN_S5KJN1_CHIP_ID;
        return LIUQIN_CAM_OK;
    }

    if (slot == LIUQIN_CAM_SLOT_FRONT_IMX596) {
        /*
         * Front Sony IMX596: sensor silicon registers & modes are known, while
         * liuqin board GPIOs/regulators/CCI routing are NOT in upstream DTS yet.
         * Marked AWAITING_DT_DUMP so real hardware stays fail-closed until DT dump.
         */
        out->slot             = LIUQIN_CAM_SLOT_FRONT_IMX596;
        out->facing           = LIUQIN_CAM_FACING_FRONT;
        out->board_flags      = LIUQIN_CAM_BOARD_FLAG_AWAITING_DT_DUMP |
                                LIUQIN_CAM_BOARD_FLAG_FRONT_LANDSCAPE;
        out->cci_index        = LIUQIN_FRONT_IMX596_CCI_INDEX_PLACEHOLDER;
        out->cci_master       = LIUQIN_FRONT_IMX596_CCI_MASTER_PLACEHOLDER;
        out->i2c_addr7        = LIUQIN_FRONT_IMX596_I2C_ADDR_PLACEHOLDER;
        out->csiphy_id        = LIUQIN_FRONT_IMX596_CSIPHY_ID_PLACEHOLDER;
        out->csid_id          = 0u;
        out->vfe_id           = 0u;
        out->rdi_channel      = 1u;
        out->csi_lanes        = 4u;
        out->clock_lane       = 7u;
        out->lane_assign      = 0x3210u;
        out->mclk_index       = LIUQIN_FRONT_IMX596_MCLK_INDEX_PLACEHOLDER;
        out->mclk_gpio        = LIUQIN_CAM_GPIO_UNVERIFIED;
        out->mclk_hz          = LIUQIN_FRONT_IMX596_MCLK_HZ_PLACEHOLDER;
        out->reset_gpio       = LIUQIN_CAM_GPIO_UNVERIFIED;
        out->avdd_gpio        = LIUQIN_CAM_GPIO_UNVERIFIED;
        out->dvdd_gpio        = LIUQIN_CAM_GPIO_UNVERIFIED;
        out->rotation_deg     = LIUQIN_FRONT_IMX596_ROTATION_DEG;
        out->chip_id_reg      = LIUQIN_IMX596_REG_CHIP_ID;
        out->expected_chip_id = LIUQIN_IMX596_CHIP_ID;
        return LIUQIN_CAM_OK;
    }

    return LIUQIN_CAM_ERR_INVAL;
}

uint8_t liuqin_cam_get_mode_count(LiuqinCamSensorSlot slot)
{
    if (slot == LIUQIN_CAM_SLOT_REAR_S5KJN1) {
        return (uint8_t)(sizeof(kS5kjn1Modes) / sizeof(kS5kjn1Modes[0]));
    }
    if (slot == LIUQIN_CAM_SLOT_FRONT_IMX596) {
        return (uint8_t)(sizeof(kImx596Modes) / sizeof(kImx596Modes[0]));
    }
    return 0u;
}

const LiuqinCamSensorMode *liuqin_cam_get_mode(LiuqinCamSensorSlot slot, uint8_t mode_index)
{
    if (slot == LIUQIN_CAM_SLOT_REAR_S5KJN1) {
        if (mode_index < (uint8_t)(sizeof(kS5kjn1Modes) / sizeof(kS5kjn1Modes[0]))) {
            return &kS5kjn1Modes[mode_index];
        }
        return NULL;
    }
    if (slot == LIUQIN_CAM_SLOT_FRONT_IMX596) {
        if (mode_index < (uint8_t)(sizeof(kImx596Modes) / sizeof(kImx596Modes[0]))) {
            return &kImx596Modes[mode_index];
        }
        return NULL;
    }
    return NULL;
}

int liuqin_cam_get_capabilities(LiuqinCamSensorSlot slot,
                                const LiuqinCamBoardConfig *board_override,
                                LiuqinCamCapabilities *out)
{
    LiuqinCamBoardConfig cfg;
    uint8_t count;
    uint8_t i;

    if (!out) {
        return LIUQIN_CAM_ERR_NULL;
    }
    if (board_override != NULL) {
        if (board_override->slot != slot) {
            return LIUQIN_CAM_ERR_INVAL;
        }
        cfg = *board_override;
    } else {
        int rc = liuqin_cam_default_board_config(slot, &cfg);
        if (rc != LIUQIN_CAM_OK) {
            return rc;
        }
    }

    count = liuqin_cam_get_mode_count(slot);
    if (count == 0u || count > LIUQIN_CAM_MAX_MODES) {
        return LIUQIN_CAM_ERR_INVAL;
    }

    memset(out, 0, sizeof(*out));
    out->slot             = slot;
    out->facing           = cfg.facing;
    out->expected_chip_id = cfg.expected_chip_id;
    out->rotation_deg     = cfg.rotation_deg;
    out->dt_verified      = ((cfg.board_flags & LIUQIN_CAM_BOARD_FLAG_DT_VERIFIED) != 0u) &&
                            ((cfg.board_flags & LIUQIN_CAM_BOARD_FLAG_AWAITING_DT_DUMP) == 0u);
    out->landscape_native = (cfg.board_flags & LIUQIN_CAM_BOARD_FLAG_FRONT_LANDSCAPE) != 0u;
    out->supports_raw10   = true;
    out->supports_nv12    = true;
    out->csi_lanes        = cfg.csi_lanes;
    out->mode_count       = count;
    for (i = 0u; i < count; i++) {
        const LiuqinCamSensorMode *m = liuqin_cam_get_mode(slot, i);
        out->modes[i] = *m;
    }
    return LIUQIN_CAM_OK;
}

int liuqin_cam_calc_frame_layout(uint16_t width, uint16_t height,
                                 LiuqinCamPixelFormat pixfmt,
                                 LiuqinCamFrameLayout *out)
{
    if (!out) {
        return LIUQIN_CAM_ERR_NULL;
    }
    if (width == 0u || height == 0u || (width & 1u) != 0u || (height & 1u) != 0u) {
        return LIUQIN_CAM_ERR_INVAL;
    }

    memset(out, 0, sizeof(*out));
    out->pixfmt = pixfmt;
    out->width  = width;
    out->height = height;

    if (pixfmt == LIUQIN_CAM_PIXFMT_RAW10_PACKED) {
        /* MIPI CSI-2 RAW10: 4 pixels in 5 bytes -> ceil(width * 10 / 8), 16-byte DMA aligned */
        uint32_t raw_row = (((uint32_t)width * 10u) + 7u) / 8u;
        uint32_t stride0 = align_up_u32(raw_row, 16u);
        uint64_t plane0  = (uint64_t)stride0 * (uint64_t)height;
        if (plane0 == 0ULL || plane0 > 0x7FFFFFFFULL) {
            return LIUQIN_CAM_ERR_BOUNDS;
        }
        out->stride0      = stride0;
        out->plane0_bytes = (uint32_t)plane0;
        out->stride1      = 0u;
        out->plane1_bytes = 0u;
        out->uv_offset    = 0u;
        out->total_bytes  = (uint32_t)plane0;
        return LIUQIN_CAM_OK;
    }

    if (pixfmt == LIUQIN_CAM_PIXFMT_NV12) {
        uint32_t stride0   = align_up_u32((uint32_t)width, 16u);
        uint64_t plane0    = (uint64_t)stride0 * (uint64_t)height;
        uint64_t plane1    = (uint64_t)stride0 * (uint64_t)(height / 2u);
        uint64_t uv_off    = (plane0 + (LIUQIN_CAM_IOVA_ALIGN_BYTES - 1ULL)) &
                             ~(LIUQIN_CAM_IOVA_ALIGN_BYTES - 1ULL);
        uint64_t total     = uv_off + plane1;
        if (total == 0ULL || total > 0x7FFFFFFFULL) {
            return LIUQIN_CAM_ERR_BOUNDS;
        }
        out->stride0      = stride0;
        out->plane0_bytes = (uint32_t)plane0;
        out->stride1      = stride0;
        out->plane1_bytes = (uint32_t)plane1;
        out->uv_offset    = (uint32_t)uv_off;
        out->total_bytes  = (uint32_t)total;
        return LIUQIN_CAM_OK;
    }

    return LIUQIN_CAM_ERR_INVAL;
}

int liuqin_cam_validate_csi_link(uint8_t csi_lanes, uint64_t link_freq_hz,
                                 uint16_t width, uint16_t height, uint16_t fps,
                                 uint8_t bits_per_pixel)
{
    uint64_t link_bps;
    uint64_t required_bps;

    if (csi_lanes != 1u && csi_lanes != 2u && csi_lanes != 4u) {
        return LIUQIN_CAM_ERR_INVAL;
    }
    if (link_freq_hz < LIUQIN_CAM_LINK_FREQ_MIN_HZ ||
        link_freq_hz > LIUQIN_CAM_LINK_FREQ_MAX_HZ) {
        return LIUQIN_CAM_ERR_INVAL;
    }
    if (width == 0u || height == 0u || fps == 0u ||
        (bits_per_pixel != 8u && bits_per_pixel != 10u && bits_per_pixel != 12u)) {
        return LIUQIN_CAM_ERR_INVAL;
    }

    /* D-PHY DDR: 2 bits/Hz/lane */
    link_bps     = link_freq_hz * 2ULL * (uint64_t)csi_lanes;
    required_bps = (uint64_t)width * (uint64_t)height * (uint64_t)fps * (uint64_t)bits_per_pixel;
    if (required_bps > link_bps) {
        return LIUQIN_CAM_ERR_BANDWIDTH;
    }
    return LIUQIN_CAM_OK;
}

/* Exact integer match for camss-csiphy-3ph-1-0.c:csiphy_settle_cnt_calc() */
uint8_t liuqin_cam_calc_csiphy_settle_cnt(uint64_t link_freq_hz, uint32_t timer_clk_hz)
{
    uint64_t ui_ps;
    uint64_t t_hs_settle_ps;
    uint64_t timer_period_ps;
    uint64_t raw_cnt;

    if (link_freq_hz == 0ULL || timer_clk_hz == 0u) {
        return 0u;
    }

    ui_ps           = (1000000000000ULL / link_freq_hz) / 2ULL;
    t_hs_settle_ps  = 85000ULL + 6ULL * ui_ps;
    timer_period_ps = 1000000000000ULL / (uint64_t)timer_clk_hz;
    if (timer_period_ps == 0ULL) {
        return 0u;
    }

    raw_cnt = t_hs_settle_ps / timer_period_ps;
    if (raw_cnt <= 6ULL) {
        return 1u;
    }
    raw_cnt -= 6ULL;
    if (raw_cnt > 255ULL) {
        return 255u;
    }
    return (uint8_t)raw_cnt;
}

/* Exact zero-float QTimer 19.2 MHz ticks -> nanoseconds: 10^9 / 19.2e6 = 625 / 12 */
uint64_t liuqin_cam_qtimer_to_ns(uint64_t qtimer_ticks)
{
    uint64_t sec = qtimer_ticks / LIUQIN_CAM_QTIMER_FREQ_HZ;
    uint64_t rem = qtimer_ticks % LIUQIN_CAM_QTIMER_FREQ_HZ;
    return sec * 1000000000ULL + ((rem * 625ULL) / 12ULL);
}

/* =========================================================================
 * Qualcomm SM8475 CCI v2 I2C Master Engine (i2c-qcom-cci.c)
 * ========================================================================= */

static void cci_program_hw(LiuqinCciController *cci)
{
    uint32_t irq_mask;
    uint8_t m;

    irq_mask = LIUQIN_CCI_IRQ_M0_RD_DONE |
               LIUQIN_CCI_IRQ_M0_Q0_REPORT |
               LIUQIN_CCI_IRQ_M0_Q1_REPORT |
               LIUQIN_CCI_IRQ_M1_RD_DONE |
               LIUQIN_CCI_IRQ_M1_Q0_REPORT |
               LIUQIN_CCI_IRQ_M1_Q1_REPORT |
               LIUQIN_CCI_IRQ_RST_DONE_ACK |
               LIUQIN_CCI_IRQ_M0_Q0Q1_HALT_ACK |
               LIUQIN_CCI_IRQ_M1_Q0Q1_HALT_ACK |
               LIUQIN_CCI_IRQ_M0_ERROR |
               LIUQIN_CCI_IRQ_M1_ERROR;
    mmio_write(&cci->mmio, LIUQIN_CCI_IRQ_MASK_0, irq_mask);

    for (m = 0u; m < LIUQIN_CCI_NUM_MASTERS; m++) {
        const CciHwTiming *hw = &kCciV2Timings[cci->master_speed[m]];
        uint32_t val;

        val = ((uint32_t)hw->thigh << 16) | (uint32_t)hw->tlow;
        mmio_write(&cci->mmio, LIUQIN_CCI_I2C_Mm_SCL_CTL(m), val);

        val = ((uint32_t)hw->tsu_sto << 16) | (uint32_t)hw->tsu_sta;
        mmio_write(&cci->mmio, LIUQIN_CCI_I2C_Mm_SDA_CTL_0(m), val);

        val = ((uint32_t)hw->thd_dat << 16) | (uint32_t)hw->thd_sta;
        mmio_write(&cci->mmio, LIUQIN_CCI_I2C_Mm_SDA_CTL_1(m), val);

        mmio_write(&cci->mmio, LIUQIN_CCI_I2C_Mm_SDA_CTL_2(m), (uint32_t)hw->tbuf);

        val = ((uint32_t)hw->scl_stretch_en << 8) |
              ((uint32_t)hw->trdhld << 4) |
              (uint32_t)hw->tsp;
        mmio_write(&cci->mmio, LIUQIN_CCI_I2C_Mm_MISC_CTL(m), val);
    }
}

static void cci_clear_irq(const LiuqinCciController *cci, uint32_t bits)
{
    if (bits != 0u) {
        mmio_write(&cci->mmio, LIUQIN_CCI_IRQ_CLEAR_0, bits);
        mmio_write(&cci->mmio, LIUQIN_CCI_IRQ_GLOBAL_CLEAR_CMD, 1u);
    }
}

static int cci_wait_irq(const LiuqinCciController *cci,
                        uint32_t want_mask,
                        uint32_t *out_status)
{
    uint32_t iter;

    for (iter = 0u; iter < cci->poll_limit; iter++) {
        uint32_t st = mmio_read(&cci->mmio, LIUQIN_CCI_IRQ_STATUS_0);
        if ((st & want_mask) != 0u) {
            cci_clear_irq(cci, st);
            if (out_status) {
                *out_status = st;
            }
            return LIUQIN_CAM_OK;
        }
        mmio_delay(&cci->mmio, cci->poll_delay_us);
    }
    return LIUQIN_CAM_ERR_TIMEOUT;
}

int liuqin_cci_reset(LiuqinCciController *cci)
{
    uint32_t st = 0u;
    int rc;

    if (!cci) {
        return LIUQIN_CAM_ERR_NULL;
    }
    if (!mmio_ops_valid(&cci->mmio)) {
        return LIUQIN_CAM_ERR_UNINIT;
    }

    /* Clear any stale pending IRQs before issuing reset */
    st = mmio_read(&cci->mmio, LIUQIN_CCI_IRQ_STATUS_0);
    cci_clear_irq(cci, st);

    mmio_write(&cci->mmio, LIUQIN_CCI_RESET_CMD, LIUQIN_CCI_RESET_CMD_MASK);
    rc = cci_wait_irq(cci, LIUQIN_CCI_IRQ_RST_DONE_ACK, &st);
    cci->reset_count++;
    if (rc != LIUQIN_CAM_OK) {
        return rc;
    }

    cci_program_hw(cci);
    return LIUQIN_CAM_OK;
}

static int cci_recover_master(LiuqinCciController *cci, uint8_t master)
{
    uint32_t halt_bit = (master == 0u) ? LIUQIN_CCI_HALT_REQ_I2C_M0_Q0Q1
                                       : LIUQIN_CCI_HALT_REQ_I2C_M1_Q0Q1;
    uint32_t halt_ack = (master == 0u) ? LIUQIN_CCI_IRQ_M0_Q0Q1_HALT_ACK
                                       : LIUQIN_CCI_IRQ_M1_Q0Q1_HALT_ACK;
    uint32_t rst_mask = (master == 0u) ? LIUQIN_CCI_RESET_CMD_M0_MASK
                                       : LIUQIN_CCI_RESET_CMD_M1_MASK;
    uint32_t st = 0u;
    int rc;

    mmio_write(&cci->mmio, LIUQIN_CCI_HALT_REQ, halt_bit);
    rc = cci_wait_irq(cci, halt_ack, &st);
    if (rc == LIUQIN_CAM_OK) {
        mmio_write(&cci->mmio, LIUQIN_CCI_RESET_CMD, rst_mask);
        rc = cci_wait_irq(cci, LIUQIN_CCI_IRQ_RST_DONE_ACK, &st);
        cci->reset_count++;
        if (rc == LIUQIN_CAM_OK) {
            cci_program_hw(cci);
            return LIUQIN_CAM_OK;
        }
    }

    /* Fallback to full CCI controller reset */
    return liuqin_cci_reset(cci);
}

int liuqin_cci_init(LiuqinCciController *cci,
                    uint8_t cci_index,
                    LiuqinCciSpeedMode m0_speed,
                    LiuqinCciSpeedMode m1_speed,
                    const LiuqinCamMmioOps *mmio)
{
    int rc;

    if (!cci || !mmio) {
        return LIUQIN_CAM_ERR_NULL;
    }
    if (cci_index >= LIUQIN_CCI_NUM_CONTROLLERS ||
        !mmio_ops_valid(mmio) ||
        (uint32_t)m0_speed > (uint32_t)LIUQIN_CCI_SPEED_FAST_PLUS_1M ||
        (uint32_t)m1_speed > (uint32_t)LIUQIN_CCI_SPEED_FAST_PLUS_1M) {
        return LIUQIN_CAM_ERR_INVAL;
    }

    memset(cci, 0, sizeof(*cci));
    cci->cci_index       = cci_index;
    cci->master_speed[0] = m0_speed;
    cci->master_speed[1] = m1_speed;
    cci->poll_limit      = 5000u;
    cci->poll_delay_us   = 20u;
    cci->mmio            = *mmio;

    cci->hw_version = mmio_read(&cci->mmio, LIUQIN_CCI_HW_VERSION);
    rc = liuqin_cci_reset(cci);
    if (rc != LIUQIN_CAM_OK) {
        return rc;
    }

    cci->initialized = true;
    return LIUQIN_CAM_OK;
}

static int cci_run_queue(LiuqinCciController *cci, uint8_t master, uint8_t queue)
{
    uint32_t word_cnt;
    uint32_t done_mask;
    uint32_t err_mask;
    uint32_t nack_mask;
    uint32_t st = 0u;
    int rc;

    word_cnt = mmio_read(&cci->mmio, LIUQIN_CCI_I2C_Mm_Qn_CUR_WORD_CNT(master, queue));
    mmio_write(&cci->mmio, LIUQIN_CCI_I2C_Mm_Qn_EXEC_WORD_CNT(master, queue), word_cnt);

    if (master == 0u) {
        done_mask = (queue == 0u) ? LIUQIN_CCI_IRQ_M0_Q0_REPORT
                                  : (LIUQIN_CCI_IRQ_M0_RD_DONE | LIUQIN_CCI_IRQ_M0_Q1_REPORT);
        err_mask  = LIUQIN_CCI_IRQ_M0_ERROR;
        nack_mask = LIUQIN_CCI_IRQ_M0_Q0_NACK_ERR | LIUQIN_CCI_IRQ_M0_Q1_NACK_ERR;
    } else {
        done_mask = (queue == 0u) ? LIUQIN_CCI_IRQ_M1_Q0_REPORT
                                  : (LIUQIN_CCI_IRQ_M1_RD_DONE | LIUQIN_CCI_IRQ_M1_Q1_REPORT);
        err_mask  = LIUQIN_CCI_IRQ_M1_ERROR;
        nack_mask = LIUQIN_CCI_IRQ_M1_Q0_NACK_ERR | LIUQIN_CCI_IRQ_M1_Q1_NACK_ERR;
    }

    mmio_write(&cci->mmio, LIUQIN_CCI_QUEUE_START, 1u << ((uint32_t)master * 2u + (uint32_t)queue));
    rc = cci_wait_irq(cci, done_mask | err_mask, &st);
    if (rc != LIUQIN_CAM_OK) {
        (void)liuqin_cci_reset(cci);
        return LIUQIN_CAM_ERR_TIMEOUT;
    }

    if ((st & err_mask) != 0u) {
        int err_code;
        if ((st & nack_mask) != 0u) {
            cci->nack_count++;
            err_code = LIUQIN_CAM_ERR_NACK;
        } else {
            cci->bus_error_count++;
            err_code = LIUQIN_CAM_ERR_BUS;
        }
        (void)cci_recover_master(cci, master);
        return err_code;
    }

    return LIUQIN_CAM_OK;
}

static int cci_validate_queue(LiuqinCciController *cci, uint8_t master, uint8_t queue)
{
    uint32_t q_max = (queue == 0u) ? LIUQIN_CCI_QUEUE0_SIZE : LIUQIN_CCI_QUEUE1_SIZE;
    uint32_t cur   = mmio_read(&cci->mmio, LIUQIN_CCI_I2C_Mm_Qn_CUR_WORD_CNT(master, queue));

    if (cur >= q_max) {
        return cci_recover_master(cci, master);
    }
    if (cur == 0u) {
        return LIUQIN_CAM_OK;
    }

    mmio_write(&cci->mmio,
               LIUQIN_CCI_I2C_Mm_Qn_LOAD_DATA(master, queue),
               LIUQIN_CCI_OP_REPORT | LIUQIN_CCI_REPORT_IRQ_EN);
    return cci_run_queue(cci, master, queue);
}

int liuqin_cci_write_bytes(LiuqinCciController *cci, uint8_t master, uint8_t addr7,
                           const uint8_t *buf, uint16_t len)
{
    uint8_t load[12];
    uint16_t i;
    uint16_t j;
    uint32_t val;
    int rc;

    if (!cci || !buf) {
        return LIUQIN_CAM_ERR_NULL;
    }
    if (!cci->initialized) {
        return LIUQIN_CAM_ERR_UNINIT;
    }
    if (master >= LIUQIN_CCI_NUM_MASTERS || addr7 > 0x7Fu ||
        len == 0u || len > LIUQIN_CCI_MAX_WRITE_LEN) {
        return LIUQIN_CAM_ERR_INVAL;
    }

    rc = cci_validate_queue(cci, master, 0u);
    if (rc != LIUQIN_CAM_OK) {
        return rc;
    }

    val = LIUQIN_CCI_OP_SET_PARAM | (((uint32_t)addr7 & 0x7Fu) << 4);
    mmio_write(&cci->mmio, LIUQIN_CCI_I2C_Mm_Qn_LOAD_DATA(master, 0u), val);

    memset(load, 0, sizeof(load));
    load[0] = (uint8_t)(LIUQIN_CCI_OP_WRITE | (((uint32_t)len & 0x0Fu) << 4));
    for (j = 0u; j < len; j++) {
        load[1u + j] = buf[j];
    }

    i = (uint16_t)(1u + len);
    for (j = 0u; j < i; j = (uint16_t)(j + 4u)) {
        val = (uint32_t)load[j] |
              ((uint32_t)load[j + 1u] << 8) |
              ((uint32_t)load[j + 2u] << 16) |
              ((uint32_t)load[j + 3u] << 24);
        mmio_write(&cci->mmio, LIUQIN_CCI_I2C_Mm_Qn_LOAD_DATA(master, 0u), val);
    }

    mmio_write(&cci->mmio,
               LIUQIN_CCI_I2C_Mm_Qn_LOAD_DATA(master, 0u),
               LIUQIN_CCI_OP_REPORT | LIUQIN_CCI_REPORT_IRQ_EN);

    rc = cci_run_queue(cci, master, 0u);
    if (rc == LIUQIN_CAM_OK) {
        cci->tx_count++;
    }
    return rc;
}

int liuqin_cci_read_bytes(LiuqinCciController *cci, uint8_t master, uint8_t addr7,
                          uint8_t *buf, uint16_t len)
{
    uint32_t words_read;
    uint32_t words_exp;
    uint32_t val;
    uint16_t index = 0u;
    bool first = true;
    int rc;

    if (!cci || !buf) {
        return LIUQIN_CAM_ERR_NULL;
    }
    if (!cci->initialized) {
        return LIUQIN_CAM_ERR_UNINIT;
    }
    if (master >= LIUQIN_CCI_NUM_MASTERS || addr7 > 0x7Fu ||
        len == 0u || len > LIUQIN_CCI_MAX_READ_LEN) {
        return LIUQIN_CAM_ERR_INVAL;
    }

    rc = cci_validate_queue(cci, master, 1u);
    if (rc != LIUQIN_CAM_OK) {
        return rc;
    }

    val = LIUQIN_CCI_OP_SET_PARAM | (((uint32_t)addr7 & 0x7Fu) << 4);
    mmio_write(&cci->mmio, LIUQIN_CCI_I2C_Mm_Qn_LOAD_DATA(master, 1u), val);

    val = LIUQIN_CCI_OP_READ | ((uint32_t)len << 4);
    mmio_write(&cci->mmio, LIUQIN_CCI_I2C_Mm_Qn_LOAD_DATA(master, 1u), val);

    rc = cci_run_queue(cci, master, 1u);
    if (rc != LIUQIN_CAM_OK) {
        return rc;
    }

    words_read = mmio_read(&cci->mmio, LIUQIN_CCI_I2C_Mm_READ_BUF_LEVEL(master));
    words_exp  = ((uint32_t)len / 4u) + 1u;
    if (words_read != words_exp) {
        cci->bus_error_count++;
        (void)cci_recover_master(cci, master);
        return LIUQIN_CAM_ERR_BUS;
    }

    /* Matches i2c-qcom-cci.c:368-382: skip leading dummy byte in word 0 */
    while (words_read > 0u) {
        uint32_t byte_idx;
        val = mmio_read(&cci->mmio, LIUQIN_CCI_I2C_Mm_READ_DATA(master));
        for (byte_idx = 0u; byte_idx < 4u && index < len; byte_idx++) {
            if (first) {
                first = false;
                continue;
            }
            buf[index++] = (uint8_t)((val >> (byte_idx * 8u)) & 0xFFu);
        }
        words_read--;
    }

    cci->rx_count++;
    return LIUQIN_CAM_OK;
}

int liuqin_cci_write_reg8(LiuqinCciController *cci, uint8_t master, uint8_t addr7,
                          uint16_t reg16, uint8_t val8)
{
    uint8_t pkt[3];
    pkt[0] = (uint8_t)((reg16 >> 8) & 0xFFu);
    pkt[1] = (uint8_t)(reg16 & 0xFFu);
    pkt[2] = val8;
    return liuqin_cci_write_bytes(cci, master, addr7, pkt, 3u);
}

int liuqin_cci_write_reg16(LiuqinCciController *cci, uint8_t master, uint8_t addr7,
                           uint16_t reg16, uint16_t val16)
{
    uint8_t pkt[4];
    pkt[0] = (uint8_t)((reg16 >> 8) & 0xFFu);
    pkt[1] = (uint8_t)(reg16 & 0xFFu);
    pkt[2] = (uint8_t)((val16 >> 8) & 0xFFu);
    pkt[3] = (uint8_t)(val16 & 0xFFu);
    return liuqin_cci_write_bytes(cci, master, addr7, pkt, 4u);
}

int liuqin_cci_read_reg8(LiuqinCciController *cci, uint8_t master, uint8_t addr7,
                         uint16_t reg16, uint8_t *out_val8)
{
    uint8_t addr_pkt[2];
    int rc;

    if (!out_val8) {
        return LIUQIN_CAM_ERR_NULL;
    }
    addr_pkt[0] = (uint8_t)((reg16 >> 8) & 0xFFu);
    addr_pkt[1] = (uint8_t)(reg16 & 0xFFu);

    rc = liuqin_cci_write_bytes(cci, master, addr7, addr_pkt, 2u);
    if (rc != LIUQIN_CAM_OK) {
        return rc;
    }
    return liuqin_cci_read_bytes(cci, master, addr7, out_val8, 1u);
}

int liuqin_cci_read_reg16(LiuqinCciController *cci, uint8_t master, uint8_t addr7,
                          uint16_t reg16, uint16_t *out_val16)
{
    uint8_t addr_pkt[2];
    uint8_t rx[2];
    int rc;

    if (!out_val16) {
        return LIUQIN_CAM_ERR_NULL;
    }
    addr_pkt[0] = (uint8_t)((reg16 >> 8) & 0xFFu);
    addr_pkt[1] = (uint8_t)(reg16 & 0xFFu);

    rc = liuqin_cci_write_bytes(cci, master, addr7, addr_pkt, 2u);
    if (rc != LIUQIN_CAM_OK) {
        return rc;
    }
    rc = liuqin_cci_read_bytes(cci, master, addr7, rx, 2u);
    if (rc != LIUQIN_CAM_OK) {
        return rc;
    }
    *out_val16 = (uint16_t)(((uint16_t)rx[0] << 8) | (uint16_t)rx[1]);
    return LIUQIN_CAM_OK;
}

/* =========================================================================
 * Internal Pipeline Power, Sensor, CSIPHY, CSID, VFE & Privacy Helpers
 * ========================================================================= */

static bool pipeline_dt_verified(const LiuqinCamPipeline *pipe)
{
    return ((pipe->board.board_flags & LIUQIN_CAM_BOARD_FLAG_DT_VERIFIED) != 0u) &&
           ((pipe->board.board_flags & LIUQIN_CAM_BOARD_FLAG_AWAITING_DT_DUMP) == 0u);
}

static void pipeline_zero_ring_pointers(LiuqinCamPipeline *pipe)
{
    uint8_t i;
    for (i = 0u; i < LIUQIN_CAM_RING_MAX_SLOTS; i++) {
        pipe->ring.slots[i].iova         = 0ULL;
        pipe->ring.slots[i].uv_iova      = 0ULL;
        pipe->ring.slots[i].size_bytes   = 0u;
        pipe->ring.slots[i].frame_seq    = 0ULL;
        pipe->ring.slots[i].qtimer_ticks = 0ULL;
        pipe->ring.slots[i].timestamp_ns = 0ULL;
        pipe->ring.slots[i].state        = LIUQIN_CAM_SLOT_FREE;
    }
    pipe->ring.head         = 0u;
    pipe->ring.hw_cursor    = 0u;
    pipe->ring.tail         = 0u;
    pipe->ring.queued_count = 0u;
    pipe->ring.ready_count  = 0u;
}

static int pipeline_power_on(LiuqinCamPipeline *pipe)
{
    int rc;

    if (!pipeline_dt_verified(pipe)) {
        return LIUQIN_CAM_ERR_DT_UNVERIFIED;
    }
    if (pipe->powered) {
        return LIUQIN_CAM_OK;
    }

    /* Hold reset asserted while rails ramp up (s5kjn1_power_on order) */
    if (pipe->plat.set_reset) {
        rc = pipe->plat.set_reset(pipe->plat.ctx, pipe->board.slot, true);
        if (rc != LIUQIN_CAM_OK) {
            return LIUQIN_CAM_ERR_POWER;
        }
    }
    pipe->reset_asserted = true;

    if (pipe->plat.set_rails) {
        rc = pipe->plat.set_rails(pipe->plat.ctx, pipe->board.slot, true);
        if (rc != LIUQIN_CAM_OK) {
            return LIUQIN_CAM_ERR_POWER;
        }
    }
    pipe->rails_enabled = true;

    if (pipe->plat.set_mclk) {
        rc = pipe->plat.set_mclk(pipe->plat.ctx, pipe->board.slot, true, pipe->board.mclk_hz);
        if (rc != LIUQIN_CAM_OK) {
            if (pipe->plat.set_rails) {
                (void)pipe->plat.set_rails(pipe->plat.ctx, pipe->board.slot, false);
            }
            pipe->rails_enabled = false;
            return LIUQIN_CAM_ERR_POWER;
        }
    }
    pipe->mclk_enabled = true;

    /* Release active-low RESET and wait 10 ms sensor boot time (s5kjn1.c:1560-1561) */
    if (pipe->plat.set_reset) {
        rc = pipe->plat.set_reset(pipe->plat.ctx, pipe->board.slot, false);
        if (rc != LIUQIN_CAM_OK) {
            if (pipe->plat.set_mclk) {
                (void)pipe->plat.set_mclk(pipe->plat.ctx, pipe->board.slot, false, 0u);
            }
            if (pipe->plat.set_rails) {
                (void)pipe->plat.set_rails(pipe->plat.ctx, pipe->board.slot, false);
            }
            pipe->mclk_enabled  = false;
            pipe->rails_enabled = false;
            return LIUQIN_CAM_ERR_POWER;
        }
    }
    pipe->reset_asserted = false;

    if (pipe->cci && pipe->cci->mmio.delay_us) {
        pipe->cci->mmio.delay_us(pipe->cci->mmio.ctx, 10000u);
    }

    pipe->powered = true;
    return LIUQIN_CAM_OK;
}

static void pipeline_power_off_forced(LiuqinCamPipeline *pipe)
{
    /* Reverse order of s5kjn1_power_off(): assert reset -> gate MCLK -> cut rails */
    if (pipe->plat.set_reset) {
        (void)pipe->plat.set_reset(pipe->plat.ctx, pipe->board.slot, true);
    }
    pipe->reset_asserted = true;

    if (pipe->plat.set_mclk) {
        (void)pipe->plat.set_mclk(pipe->plat.ctx, pipe->board.slot, false, 0u);
    }
    pipe->mclk_enabled = false;

    if (pipe->plat.set_rails) {
        (void)pipe->plat.set_rails(pipe->plat.ctx, pipe->board.slot, false);
    }
    pipe->rails_enabled = false;
    pipe->powered       = false;
}

static uint8_t pipeline_primary_wm(const LiuqinCamPipeline *pipe)
{
    if (pipe->active_pixfmt == LIUQIN_CAM_PIXFMT_NV12) {
        return LIUQIN_VFE_WM_VIDEO_FULL_Y;
    }
    return (uint8_t)(LIUQIN_VFE_WM_RDI_BASE + pipe->board.rdi_channel);
}

static void pipeline_vfe_program_buffer(const LiuqinCamPipeline *pipe,
                                        const LiuqinCamRingSlot *slot)
{
    uint8_t wm;

    if (!mmio_ops_valid(&pipe->vfe_mmio)) {
        return;
    }

    wm = pipeline_primary_wm(pipe);
    mmio_write(&pipe->vfe_mmio, LIUQIN_VFE_BUS_IMAGE_ADDR(wm), (uint32_t)(slot->iova & 0xFFFFFFFFULL));

    if (pipe->active_pixfmt == LIUQIN_CAM_PIXFMT_NV12) {
        mmio_write(&pipe->vfe_mmio,
                   LIUQIN_VFE_BUS_IMAGE_ADDR(LIUQIN_VFE_WM_VIDEO_FULL_C),
                   (uint32_t)(slot->uv_iova & 0xFFFFFFFFULL));
    }

    if (mmio_ops_valid(&pipe->csid_mmio)) {
        uint8_t rdi = pipe->board.rdi_channel;
        uint32_t rup = (1u << (4u + (uint32_t)rdi)) | (1u << (20u + (uint32_t)rdi));
        mmio_write(&pipe->csid_mmio, LIUQIN_CSID_REG_UPDATE_CMD, rup);
    }
}

static void pipeline_camss_start_hw(LiuqinCamPipeline *pipe,
                                    const LiuqinCamSensorMode *mode,
                                    const LiuqinCamRingSlot *first_slot)
{
    uint8_t settle_cnt;
    uint8_t rdi = pipe->board.rdi_channel;
    uint8_t i;

    settle_cnt = liuqin_cam_calc_csiphy_settle_cnt(mode->link_freq_hz,
                                                   LIUQIN_CAM_CSIPHY_TIMER_CLK_HZ);
    pipe->last_settle_cnt = settle_cnt;

    /* 1. CSIPHY v2.1.3 (common offset 0x1000, lane settle regs 0x0008..0x0E08) */
    if (mmio_ops_valid(&pipe->csiphy_mmio)) {
        uint32_t ctrl5 = LIUQIN_CSIPHY_CTRL5_CLK_ENABLE;
        for (i = 0u; i < mode->csi_lanes; i++) {
            ctrl5 |= (1u << ((uint32_t)i * 2u));
        }

        /* Soft reset pulse */
        mmio_write(&pipe->csiphy_mmio, LIUQIN_CSIPHY_CMN_CTRL(0u), 0x01u);
        mmio_delay(&pipe->csiphy_mmio, 5000u);
        mmio_write(&pipe->csiphy_mmio, LIUQIN_CSIPHY_CMN_CTRL(0u), 0x00u);

        mmio_write(&pipe->csiphy_mmio, LIUQIN_CSIPHY_CMN_CTRL(5u), ctrl5);
        mmio_write(&pipe->csiphy_mmio, LIUQIN_CSIPHY_CMN_CTRL(6u), LIUQIN_CSIPHY_CTRL6_COMMON_PWRDN_B);
        mmio_write(&pipe->csiphy_mmio, LIUQIN_CSIPHY_CMN_CTRL(7u), 0x02u);
        mmio_write(&pipe->csiphy_mmio, LIUQIN_CSIPHY_CMN_CTRL(0u), 0x00u);

        for (i = 0u; i < 5u; i++) {
            mmio_write(&pipe->csiphy_mmio, kCsiphySettleRegs[i], (uint32_t)settle_cnt);
        }
        /* Mask all CSIPHY interrupts (CTRL11..21) */
        for (i = 11u; i < 22u; i++) {
            mmio_write(&pipe->csiphy_mmio, LIUQIN_CSIPHY_CMN_CTRL(i), 0u);
        }
    }

    /* 2. CSID Wrapper IO Path -> internal CSID routed to IFE0 */
    if (mmio_ops_valid(&pipe->csid_wrapper_mmio)) {
        uint32_t io_cfg = LIUQIN_CSID_TOP_IO_INTERNAL_CSID | LIUQIN_CSID_TOP_IO_OUTPUT_IFE_EN;
        mmio_write(&pipe->csid_wrapper_mmio,
                   LIUQIN_CSID_TOP_IO_PATH_CFG0(pipe->board.csid_id),
                   io_cfg);
    }

    /* 3. CSID 680 RX & RDI configuration */
    if (mmio_ops_valid(&pipe->csid_mmio)) {
        uint32_t rx_cfg0;
        uint32_t rdi_cfg0;
        uint32_t dt = (pipe->active_pixfmt == LIUQIN_CAM_PIXFMT_NV12)
                      ? LIUQIN_MIPI_CSI2_DT_YUV420_8BIT
                      : LIUQIN_MIPI_CSI2_DT_RAW10;

        rx_cfg0 = (((uint32_t)mode->csi_lanes - 1u) << 0) |
                  ((uint32_t)pipe->board.lane_assign << 4) |
                  (((uint32_t)pipe->board.csiphy_id + 1u) << 20);
        mmio_write(&pipe->csid_mmio, LIUQIN_CSID_CSI2_RX_CFG0, rx_cfg0);
        mmio_write(&pipe->csid_mmio, LIUQIN_CSID_CSI2_RX_CFG1, LIUQIN_CSID_RX_CFG1_ECC_EN);

        mmio_write(&pipe->csid_mmio, LIUQIN_CSID_RDI_FRM_DROP_PERIOD(rdi), 0u);
        rdi_cfg0 = (LIUQIN_CSID_DECODE_PAYLOAD_ONLY << 12) |
                   (dt << 16) |
                   (((uint32_t)rdi & 0x1Fu) << 22) |
                   (((uint32_t)rdi & 0x03u) << 27) |
                   LIUQIN_CSID_RDI_CFG0_ENABLE;
        mmio_write(&pipe->csid_mmio, LIUQIN_CSID_RDI_CFG0(rdi), rdi_cfg0);
        mmio_write(&pipe->csid_mmio, LIUQIN_CSID_RDI_CFG1(rdi), LIUQIN_CSID_RDI_CFG1_DEFAULT_MIPI);
        mmio_write(&pipe->csid_mmio, LIUQIN_CSID_RDI_IRQ_SUBSAMPLE_PER(rdi), 0u);
        mmio_write(&pipe->csid_mmio, LIUQIN_CSID_RDI_IRQ_SUBSAMPLE_PAT(rdi), 1u);

        mmio_write(&pipe->csid_mmio, LIUQIN_CSID_RDIN_IRQ_MASK(rdi), LIUQIN_CSID_RDIN_RUP_DONE);
        mmio_write(&pipe->csid_mmio, LIUQIN_CSID_BUF_DONE_IRQ_CLEAR, 0xFFFFFFFFu);
        mmio_write(&pipe->csid_mmio, LIUQIN_CSID_BUF_DONE_IRQ_MASK,
                   1u << (LIUQIN_CSID_BUF_DONE_RDI_OFFSET + (uint32_t)rdi));
        mmio_write(&pipe->csid_mmio, LIUQIN_CSID_TOP_IRQ_MASK, 0xFFFFFFFFu);

        mmio_write(&pipe->csid_mmio, LIUQIN_CSID_RDI_CTRL(rdi), LIUQIN_CSID_RDI_CTRL_RESUME);
    }

    /* 4. VFE 680 Write Master configuration (RDI WM24..26 for RAW10, WM0+WM1 for NV12) */
    if (mmio_ops_valid(&pipe->vfe_mmio)) {
        uint8_t wm = pipeline_primary_wm(pipe);
        uint32_t cfg0 = (((uint32_t)pipe->layout.height) << 16) | (pipe->layout.stride0 >> 4);

        mmio_write(&pipe->vfe_mmio, LIUQIN_VFE_TOP_IRQn_MASK(0u), 0u);
        mmio_write(&pipe->vfe_mmio, LIUQIN_VFE_TOP_IRQn_MASK(1u), 0u);
        mmio_write(&pipe->vfe_mmio, LIUQIN_VFE_BUS_IRQn_MASK(0u), 0u);
        mmio_write(&pipe->vfe_mmio, LIUQIN_VFE_BUS_IRQn_MASK(1u), 0u);

        mmio_write(&pipe->vfe_mmio, LIUQIN_VFE_BUS_IMAGE_CFG0(wm), cfg0);
        mmio_write(&pipe->vfe_mmio, LIUQIN_VFE_BUS_IMAGE_CFG1(wm), 0u);
        mmio_write(&pipe->vfe_mmio, LIUQIN_VFE_BUS_IMAGE_CFG2(wm), pipe->layout.stride0);
        mmio_write(&pipe->vfe_mmio, LIUQIN_VFE_BUS_PACKER_CFG(wm), 0u);
        mmio_write(&pipe->vfe_mmio, LIUQIN_VFE_BUS_FRAME_INCR(wm), pipe->layout.plane0_bytes);
        mmio_write(&pipe->vfe_mmio, LIUQIN_VFE_BUS_MMU_PREFETCH_CFG(wm), LIUQIN_VFE_BUS_MMU_PREFETCH_CFG_EN);
        mmio_write(&pipe->vfe_mmio, LIUQIN_VFE_BUS_MMU_PREFETCH_MAX_OFF(wm), pipe->layout.plane0_bytes);
        mmio_write(&pipe->vfe_mmio, LIUQIN_VFE_BUS_FRAMEDROP_PAT(wm), 1u);
        mmio_write(&pipe->vfe_mmio, LIUQIN_VFE_BUS_FRAMEDROP_PER(wm), 0u);
        mmio_write(&pipe->vfe_mmio, LIUQIN_VFE_BUS_IRQ_SUBSAMPLE_PAT(wm), 1u);
        mmio_write(&pipe->vfe_mmio, LIUQIN_VFE_BUS_IRQ_SUBSAMPLE_PER(wm), 0u);
        mmio_write(&pipe->vfe_mmio, LIUQIN_VFE_BUS_IMAGE_ADDR(wm),
                   (uint32_t)(first_slot->iova & 0xFFFFFFFFULL));
        mmio_write(&pipe->vfe_mmio, LIUQIN_VFE_BUS_WRITE_CLIENT_CFG(wm),
                   LIUQIN_VFE_BUS_WRITE_CLIENT_CFG_EN);

        if (pipe->active_pixfmt == LIUQIN_CAM_PIXFMT_NV12) {
            uint8_t wm_c = LIUQIN_VFE_WM_VIDEO_FULL_C;
            uint32_t cfg0_c = (((uint32_t)(pipe->layout.height / 2u)) << 16) |
                              (pipe->layout.stride1 >> 4);
            mmio_write(&pipe->vfe_mmio, LIUQIN_VFE_BUS_IMAGE_CFG0(wm_c), cfg0_c);
            mmio_write(&pipe->vfe_mmio, LIUQIN_VFE_BUS_IMAGE_CFG1(wm_c), 0u);
            mmio_write(&pipe->vfe_mmio, LIUQIN_VFE_BUS_IMAGE_CFG2(wm_c), pipe->layout.stride1);
            mmio_write(&pipe->vfe_mmio, LIUQIN_VFE_BUS_PACKER_CFG(wm_c), 0u);
            mmio_write(&pipe->vfe_mmio, LIUQIN_VFE_BUS_FRAME_INCR(wm_c), pipe->layout.plane1_bytes);
            mmio_write(&pipe->vfe_mmio, LIUQIN_VFE_BUS_MMU_PREFETCH_CFG(wm_c),
                       LIUQIN_VFE_BUS_MMU_PREFETCH_CFG_EN);
            mmio_write(&pipe->vfe_mmio, LIUQIN_VFE_BUS_MMU_PREFETCH_MAX_OFF(wm_c),
                       pipe->layout.plane1_bytes);
            mmio_write(&pipe->vfe_mmio, LIUQIN_VFE_BUS_IMAGE_ADDR(wm_c),
                       (uint32_t)(first_slot->uv_iova & 0xFFFFFFFFULL));
            mmio_write(&pipe->vfe_mmio, LIUQIN_VFE_BUS_WRITE_CLIENT_CFG(wm_c),
                       LIUQIN_VFE_BUS_WRITE_CLIENT_CFG_EN);
        }
    }

    if (mmio_ops_valid(&pipe->csid_mmio)) {
        uint32_t rup = (1u << (4u + (uint32_t)rdi)) | (1u << (20u + (uint32_t)rdi));
        mmio_write(&pipe->csid_mmio, LIUQIN_CSID_REG_UPDATE_CMD, rup);
    }

    pipe->dma_enabled = true;
}

static void pipeline_camss_stop_hw_forced(LiuqinCamPipeline *pipe)
{
    uint8_t rdi = pipe->board.rdi_channel;
    uint8_t rdi_wm = (uint8_t)(LIUQIN_VFE_WM_RDI_BASE + rdi);

    /* 1. Clear VFE DMA write-master enable bits and zero DMA target addresses */
    if (mmio_ops_valid(&pipe->vfe_mmio)) {
        mmio_write(&pipe->vfe_mmio, LIUQIN_VFE_BUS_WRITE_CLIENT_CFG(rdi_wm), 0u);
        mmio_write(&pipe->vfe_mmio, LIUQIN_VFE_BUS_IMAGE_ADDR(rdi_wm), 0u);
        mmio_write(&pipe->vfe_mmio, LIUQIN_VFE_BUS_WRITE_CLIENT_CFG(LIUQIN_VFE_WM_VIDEO_FULL_Y), 0u);
        mmio_write(&pipe->vfe_mmio, LIUQIN_VFE_BUS_IMAGE_ADDR(LIUQIN_VFE_WM_VIDEO_FULL_Y), 0u);
        mmio_write(&pipe->vfe_mmio, LIUQIN_VFE_BUS_WRITE_CLIENT_CFG(LIUQIN_VFE_WM_VIDEO_FULL_C), 0u);
        mmio_write(&pipe->vfe_mmio, LIUQIN_VFE_BUS_IMAGE_ADDR(LIUQIN_VFE_WM_VIDEO_FULL_C), 0u);
        mmio_write(&pipe->vfe_mmio, LIUQIN_VFE_TOP_IRQn_MASK(0u), 0u);
        mmio_write(&pipe->vfe_mmio, LIUQIN_VFE_TOP_IRQn_MASK(1u), 0u);
        mmio_write(&pipe->vfe_mmio, LIUQIN_VFE_BUS_IRQn_MASK(0u), 0u);
        mmio_write(&pipe->vfe_mmio, LIUQIN_VFE_BUS_IRQn_MASK(1u), 0u);
    }

    /* 2. Halt CSID RDI, clear RDI enable, clear IRQ masks, clear wrapper route */
    if (mmio_ops_valid(&pipe->csid_mmio)) {
        uint32_t cfg0 = mmio_read(&pipe->csid_mmio, LIUQIN_CSID_RDI_CFG0(rdi));
        cfg0 &= ~LIUQIN_CSID_RDI_CFG0_ENABLE;
        mmio_write(&pipe->csid_mmio, LIUQIN_CSID_RDI_CFG0(rdi), cfg0);
        mmio_write(&pipe->csid_mmio, LIUQIN_CSID_RDI_CTRL(rdi), LIUQIN_CSID_RDI_CTRL_HALT);
        mmio_write(&pipe->csid_mmio, LIUQIN_CSID_REG_UPDATE_CMD, 0u);
        mmio_write(&pipe->csid_mmio, LIUQIN_CSID_RDIN_IRQ_MASK(rdi), 0u);
        mmio_write(&pipe->csid_mmio, LIUQIN_CSID_BUF_DONE_IRQ_MASK, 0u);
        mmio_write(&pipe->csid_mmio, LIUQIN_CSID_TOP_IRQ_MASK, 0u);
        mmio_write(&pipe->csid_mmio, LIUQIN_CSID_BUF_DONE_IRQ_CLEAR, 0xFFFFFFFFu);
        mmio_write(&pipe->csid_mmio, LIUQIN_CSID_IRQ_CMD, LIUQIN_CSID_IRQ_CMD_CLEAR);
    }

    if (mmio_ops_valid(&pipe->csid_wrapper_mmio)) {
        mmio_write(&pipe->csid_wrapper_mmio,
                   LIUQIN_CSID_TOP_IO_PATH_CFG0(pipe->board.csid_id),
                   0u);
    }

    /* 3. Disable CSIPHY lanes & common power-down */
    if (mmio_ops_valid(&pipe->csiphy_mmio)) {
        mmio_write(&pipe->csiphy_mmio, LIUQIN_CSIPHY_CMN_CTRL(5u), 0u);
        mmio_write(&pipe->csiphy_mmio, LIUQIN_CSIPHY_CMN_CTRL(6u), 0u);
    }

    pipe->dma_enabled = false;
}

static uint32_t sensor_clamp_exposure(const LiuqinCamPipeline *pipe,
                                      const LiuqinCamSensorMode *mode,
                                      uint32_t req_exp)
{
    uint32_t min_exp = (pipe->board.slot == LIUQIN_CAM_SLOT_REAR_S5KJN1)
                       ? LIUQIN_S5KJN1_EXPOSURE_MIN
                       : LIUQIN_IMX596_EXPOSURE_MIN;
    uint32_t max_exp = (mode->vts > mode->exposure_margin)
                       ? (uint32_t)(mode->vts - mode->exposure_margin)
                       : min_exp;
    if (max_exp < min_exp) {
        max_exp = min_exp;
    }
    return clamp_u32(req_exp, min_exp, max_exp);
}

static uint32_t sensor_clamp_gain(const LiuqinCamPipeline *pipe, uint32_t req_gain)
{
    if (pipe->board.slot == LIUQIN_CAM_SLOT_REAR_S5KJN1) {
        return clamp_u32(req_gain, LIUQIN_S5KJN1_AGAIN_MIN, LIUQIN_S5KJN1_AGAIN_MAX);
    }
    return clamp_u32(req_gain, LIUQIN_IMX596_AGAIN_CODE_MIN, LIUQIN_IMX596_AGAIN_CODE_MAX);
}

static int sensor_write_exposure_gain_hw(LiuqinCamPipeline *pipe)
{
    uint8_t m = pipe->board.cci_master;
    uint8_t a = pipe->board.i2c_addr7;
    int rc;

    if (!pipe->cci || !pipe->cci->initialized) {
        return LIUQIN_CAM_ERR_UNINIT;
    }

    if (pipe->board.slot == LIUQIN_CAM_SLOT_REAR_S5KJN1) {
        uint16_t gain_reg = (uint16_t)(pipe->analog_gain << LIUQIN_S5KJN1_AGAIN_SHIFT);
        rc = liuqin_cci_write_reg16(pipe->cci, m, a, LIUQIN_S5KJN1_REG_EXPOSURE,
                                    (uint16_t)pipe->exposure_lines);
        if (rc != LIUQIN_CAM_OK) {
            return rc;
        }
        return liuqin_cci_write_reg16(pipe->cci, m, a, LIUQIN_S5KJN1_REG_AGAIN, gain_reg);
    }

    /* Front IMX596: wrap exposure + analog gain in Sony GROUPED_PARAMETER_HOLD (0x0104) */
    rc = liuqin_cci_write_reg8(pipe->cci, m, a, LIUQIN_IMX596_REG_GROUP_HOLD, 1u);
    if (rc != LIUQIN_CAM_OK) {
        return rc;
    }
    rc = liuqin_cci_write_reg16(pipe->cci, m, a, LIUQIN_IMX596_REG_EXPOSURE,
                                (uint16_t)pipe->exposure_lines);
    if (rc == LIUQIN_CAM_OK) {
        rc = liuqin_cci_write_reg16(pipe->cci, m, a, LIUQIN_IMX596_REG_AGAIN,
                                    (uint16_t)(pipe->analog_gain & 0x03FFu));
    }
    /* Always release group hold even if intermediate write failed */
    (void)liuqin_cci_write_reg8(pipe->cci, m, a, LIUQIN_IMX596_REG_GROUP_HOLD, 0u);
    return rc;
}

static int sensor_write_orientation_hw(LiuqinCamPipeline *pipe)
{
    uint8_t orient = (uint8_t)((pipe->vflip ? 2u : 0u) | (pipe->hmirror ? 1u : 0u));
    uint16_t reg = (pipe->board.slot == LIUQIN_CAM_SLOT_REAR_S5KJN1)
                   ? LIUQIN_S5KJN1_REG_ORIENTATION
                   : LIUQIN_IMX596_REG_ORIENTATION;

    if (!pipe->cci || !pipe->cci->initialized) {
        return LIUQIN_CAM_ERR_UNINIT;
    }
    return liuqin_cci_write_reg8(pipe->cci, pipe->board.cci_master, pipe->board.i2c_addr7,
                                 reg, orient);
}

static int sensor_program_mode_hw(LiuqinCamPipeline *pipe, const LiuqinCamSensorMode *mode)
{
    uint8_t m = pipe->board.cci_master;
    uint8_t a = pipe->board.i2c_addr7;
    int rc;

    if (!pipe->cci || !pipe->cci->initialized) {
        return LIUQIN_CAM_ERR_UNINIT;
    }

    if (pipe->board.slot == LIUQIN_CAM_SLOT_REAR_S5KJN1) {
        /* Samsung S5KJN1 page & reset preamble (s5kjn1.c:1221-1239) */
        rc = liuqin_cci_write_reg16(pipe->cci, m, a, LIUQIN_S5KJN1_REG_PAGE_SELECT, 0x4000u);
        if (rc != LIUQIN_CAM_OK) return rc;
        rc = liuqin_cci_write_reg16(pipe->cci, m, a, LIUQIN_S5KJN1_REG_SW_RESET_TRIG, 0x0001u);
        if (rc != LIUQIN_CAM_OK) return rc;
        mmio_delay(&pipe->cci->mmio, 5000u);
        rc = liuqin_cci_write_reg16(pipe->cci, m, a, LIUQIN_S5KJN1_REG_MCU_BOOT, 0x0001u);
        if (rc != LIUQIN_CAM_OK) return rc;
        mmio_delay(&pipe->cci->mmio, 10000u);

        rc = liuqin_cci_write_reg16(pipe->cci, m, a, LIUQIN_S5KJN1_REG_X_ADDR_START, mode->x_start);
        if (rc != LIUQIN_CAM_OK) return rc;
        rc = liuqin_cci_write_reg16(pipe->cci, m, a, LIUQIN_S5KJN1_REG_Y_ADDR_START, mode->y_start);
        if (rc != LIUQIN_CAM_OK) return rc;
        rc = liuqin_cci_write_reg16(pipe->cci, m, a, LIUQIN_S5KJN1_REG_X_ADDR_END, mode->x_end);
        if (rc != LIUQIN_CAM_OK) return rc;
        rc = liuqin_cci_write_reg16(pipe->cci, m, a, LIUQIN_S5KJN1_REG_Y_ADDR_END, mode->y_end);
        if (rc != LIUQIN_CAM_OK) return rc;
        rc = liuqin_cci_write_reg16(pipe->cci, m, a, LIUQIN_S5KJN1_REG_X_OUTPUT_SIZE, mode->width);
        if (rc != LIUQIN_CAM_OK) return rc;
        rc = liuqin_cci_write_reg16(pipe->cci, m, a, LIUQIN_S5KJN1_REG_Y_OUTPUT_SIZE, mode->height);
        if (rc != LIUQIN_CAM_OK) return rc;
        rc = liuqin_cci_write_reg16(pipe->cci, m, a, LIUQIN_S5KJN1_REG_HTS, mode->hts);
        if (rc != LIUQIN_CAM_OK) return rc;
        rc = liuqin_cci_write_reg16(pipe->cci, m, a, LIUQIN_S5KJN1_REG_VTS, mode->vts);
        if (rc != LIUQIN_CAM_OK) return rc;
    } else {
        /* Sony IMX596 ROI, output size, HTS, VTS */
        rc = liuqin_cci_write_reg16(pipe->cci, m, a, LIUQIN_IMX596_REG_X_ADDR_START, mode->x_start);
        if (rc != LIUQIN_CAM_OK) return rc;
        rc = liuqin_cci_write_reg16(pipe->cci, m, a, LIUQIN_IMX596_REG_Y_ADDR_START, mode->y_start);
        if (rc != LIUQIN_CAM_OK) return rc;
        rc = liuqin_cci_write_reg16(pipe->cci, m, a, LIUQIN_IMX596_REG_X_ADDR_END, mode->x_end);
        if (rc != LIUQIN_CAM_OK) return rc;
        rc = liuqin_cci_write_reg16(pipe->cci, m, a, LIUQIN_IMX596_REG_Y_ADDR_END, mode->y_end);
        if (rc != LIUQIN_CAM_OK) return rc;
        rc = liuqin_cci_write_reg16(pipe->cci, m, a, LIUQIN_IMX596_REG_X_OUTPUT_SIZE, mode->width);
        if (rc != LIUQIN_CAM_OK) return rc;
        rc = liuqin_cci_write_reg16(pipe->cci, m, a, LIUQIN_IMX596_REG_Y_OUTPUT_SIZE, mode->height);
        if (rc != LIUQIN_CAM_OK) return rc;
        rc = liuqin_cci_write_reg16(pipe->cci, m, a, LIUQIN_IMX596_REG_HTS, mode->hts);
        if (rc != LIUQIN_CAM_OK) return rc;
        rc = liuqin_cci_write_reg16(pipe->cci, m, a, LIUQIN_IMX596_REG_VTS, mode->vts);
        if (rc != LIUQIN_CAM_OK) return rc;
    }

    rc = sensor_write_orientation_hw(pipe);
    if (rc != LIUQIN_CAM_OK) {
        return rc;
    }
    return sensor_write_exposure_gain_hw(pipe);
}

/* =========================================================================
 * Public Pipeline Lifecycle, Sensor Controls, Capture Ring & Privacy API
 * ========================================================================= */

int liuqin_cam_pipeline_init(LiuqinCamPipeline *pipe,
                             LiuqinCamSensorSlot slot,
                             LiuqinCciController *cci,
                             const LiuqinCamMmioOps *csiphy_mmio,
                             const LiuqinCamMmioOps *csid_wrapper_mmio,
                             const LiuqinCamMmioOps *csid_mmio,
                             const LiuqinCamMmioOps *vfe_mmio,
                             const LiuqinCamPlatformOps *plat)
{
    const LiuqinCamSensorMode *def_mode;
    int rc;

    if (!pipe) {
        return LIUQIN_CAM_ERR_NULL;
    }
    if (slot >= LIUQIN_CAM_SLOT_COUNT) {
        return LIUQIN_CAM_ERR_INVAL;
    }

    memset(pipe, 0, sizeof(*pipe));
    rc = liuqin_cam_default_board_config(slot, &pipe->board);
    if (rc != LIUQIN_CAM_OK) {
        return rc;
    }

    def_mode = liuqin_cam_get_mode(slot, 0u);
    if (!def_mode) {
        return LIUQIN_CAM_ERR_INVAL;
    }

    pipe->cci               = cci;
    pipe->active_mode_index = 0u;
    pipe->active_pixfmt     = LIUQIN_CAM_PIXFMT_RAW10_PACKED;
    pipe->bayer_order       = (slot == LIUQIN_CAM_SLOT_REAR_S5KJN1)
                              ? kS5kjn1BayerMap[0]
                              : kImx596BayerMap[0];
    pipe->ae_mode           = LIUQIN_CAM_AE_MANUAL;
    pipe->exposure_lines    = def_mode->default_exposure;
    pipe->analog_gain       = (slot == LIUQIN_CAM_SLOT_REAR_S5KJN1)
                              ? LIUQIN_S5KJN1_AGAIN_DEFAULT
                              : LIUQIN_IMX596_AGAIN_CODE_DEFAULT;
    pipe->reset_asserted    = true;

    rc = liuqin_cam_calc_frame_layout(def_mode->width, def_mode->height,
                                      pipe->active_pixfmt, &pipe->layout);
    if (rc != LIUQIN_CAM_OK) {
        return rc;
    }

    pipe->ring.capacity = LIUQIN_CAM_RING_MAX_SLOTS;
    pipe->ring.max_iova = LIUQIN_CAM_IOVA_MAX_32BIT;
    pipeline_zero_ring_pointers(pipe);

    if (csiphy_mmio) {
        pipe->csiphy_mmio = *csiphy_mmio;
    }
    if (csid_wrapper_mmio) {
        pipe->csid_wrapper_mmio = *csid_wrapper_mmio;
    }
    if (csid_mmio) {
        pipe->csid_mmio = *csid_mmio;
    }
    if (vfe_mmio) {
        pipe->vfe_mmio = *vfe_mmio;
    }
    if (plat) {
        pipe->plat = *plat;
    }

    pipe->initialized = true;
    return LIUQIN_CAM_OK;
}

int liuqin_cam_apply_board_override(LiuqinCamPipeline *pipe,
                                    const LiuqinCamBoardConfig *cfg)
{
    if (!pipe || !cfg) {
        return LIUQIN_CAM_ERR_NULL;
    }
    if (!pipe->initialized) {
        return LIUQIN_CAM_ERR_UNINIT;
    }
    if (pipe->streaming || pipe->powered) {
        return LIUQIN_CAM_ERR_STATE;
    }
    if (cfg->slot != pipe->board.slot ||
        cfg->cci_index >= LIUQIN_CCI_NUM_CONTROLLERS ||
        cfg->cci_master >= LIUQIN_CCI_NUM_MASTERS ||
        cfg->i2c_addr7 > 0x7Fu ||
        cfg->csiphy_id > 3u ||
        (cfg->csi_lanes != 1u && cfg->csi_lanes != 2u && cfg->csi_lanes != 4u)) {
        return LIUQIN_CAM_ERR_INVAL;
    }
    /* Reject marking DT_VERIFIED if any critical GPIO is still unverified */
    if ((cfg->board_flags & LIUQIN_CAM_BOARD_FLAG_DT_VERIFIED) != 0u &&
        (cfg->reset_gpio == LIUQIN_CAM_GPIO_UNVERIFIED ||
         cfg->mclk_gpio == LIUQIN_CAM_GPIO_UNVERIFIED)) {
        return LIUQIN_CAM_ERR_DT_UNVERIFIED;
    }

    pipe->board = *cfg;
    return LIUQIN_CAM_OK;
}

int liuqin_cam_probe_sensor(LiuqinCamPipeline *pipe, uint16_t *out_chip_id)
{
    uint16_t chip_id = 0u;
    int rc;

    if (!pipe) {
        return LIUQIN_CAM_ERR_NULL;
    }
    if (!pipe->initialized || !pipe->cci || !pipe->cci->initialized) {
        return LIUQIN_CAM_ERR_UNINIT;
    }
    if (pipe->streaming) {
        return LIUQIN_CAM_ERR_STATE;
    }

    rc = pipeline_power_on(pipe);
    if (rc != LIUQIN_CAM_OK) {
        return rc;
    }

    rc = liuqin_cci_read_reg16(pipe->cci,
                               pipe->board.cci_master,
                               pipe->board.i2c_addr7,
                               pipe->board.chip_id_reg,
                               &chip_id);
    if (rc != LIUQIN_CAM_OK) {
        pipe->probed           = false;
        pipe->detected_chip_id = 0u;
        (void)liuqin_cam_emergency_privacy_shutdown(pipe);
        return rc;
    }

    if (out_chip_id) {
        *out_chip_id = chip_id;
    }

    if (chip_id != pipe->board.expected_chip_id) {
        pipe->probed           = false;
        pipe->detected_chip_id = chip_id;
        (void)liuqin_cam_emergency_privacy_shutdown(pipe);
        return LIUQIN_CAM_ERR_CHIP_ID;
    }

    pipe->probed           = true;
    pipe->detected_chip_id = chip_id;

    /* Privacy guarantee: always power sensor off cleanly immediately after probe */
    (void)liuqin_cam_emergency_privacy_shutdown(pipe);
    return LIUQIN_CAM_OK;
}

int liuqin_cam_client_open(LiuqinCamPipeline *pipe)
{
    if (!pipe) {
        return LIUQIN_CAM_ERR_NULL;
    }
    if (!pipe->initialized) {
        return LIUQIN_CAM_ERR_UNINIT;
    }
    if (!pipeline_dt_verified(pipe)) {
        return LIUQIN_CAM_ERR_DT_UNVERIFIED;
    }
    if (pipe->active_clients == 0xFFFFFFFFu) {
        return LIUQIN_CAM_ERR_BOUNDS;
    }
    pipe->active_clients++;
    return LIUQIN_CAM_OK;
}

int liuqin_cam_client_close(LiuqinCamPipeline *pipe)
{
    if (!pipe) {
        return LIUQIN_CAM_ERR_NULL;
    }
    if (!pipe->initialized) {
        return LIUQIN_CAM_ERR_UNINIT;
    }
    if (pipe->active_clients == 0u) {
        /* Fail-closed even on redundant close */
        return liuqin_cam_emergency_privacy_shutdown(pipe);
    }

    pipe->active_clients--;
    if (pipe->active_clients == 0u) {
        /* Closing last client MUST trigger strict hardware privacy power-down */
        return liuqin_cam_emergency_privacy_shutdown(pipe);
    }
    return LIUQIN_CAM_OK;
}

int liuqin_cam_set_mode(LiuqinCamPipeline *pipe,
                        uint8_t mode_index,
                        LiuqinCamPixelFormat pixfmt)
{
    const LiuqinCamSensorMode *mode;
    LiuqinCamFrameLayout new_layout;
    uint8_t bpp;
    int rc;

    if (!pipe) {
        return LIUQIN_CAM_ERR_NULL;
    }
    if (!pipe->initialized) {
        return LIUQIN_CAM_ERR_UNINIT;
    }
    if (pipe->streaming) {
        return LIUQIN_CAM_ERR_STATE;
    }

    mode = liuqin_cam_get_mode(pipe->board.slot, mode_index);
    if (!mode) {
        return LIUQIN_CAM_ERR_INVAL;
    }

    bpp = (pixfmt == LIUQIN_CAM_PIXFMT_NV12) ? 12u : 10u;
    rc = liuqin_cam_validate_csi_link(mode->csi_lanes, mode->link_freq_hz,
                                      mode->width, mode->height, mode->fps, bpp);
    if (rc != LIUQIN_CAM_OK) {
        return rc;
    }

    rc = liuqin_cam_calc_frame_layout(mode->width, mode->height, pixfmt, &new_layout);
    if (rc != LIUQIN_CAM_OK) {
        return rc;
    }

    pipe->active_mode_index = mode_index;
    pipe->active_pixfmt     = pixfmt;
    pipe->layout            = new_layout;
    pipe->exposure_lines    = sensor_clamp_exposure(pipe, mode, mode->default_exposure);
    pipe->analog_gain       = sensor_clamp_gain(pipe, pipe->analog_gain);

    /* Changing resolution/format invalidates any previously queued buffers */
    pipeline_zero_ring_pointers(pipe);
    return LIUQIN_CAM_OK;
}

int liuqin_cam_set_orientation(LiuqinCamPipeline *pipe, bool hmirror, bool vflip)
{
    uint8_t idx;

    if (!pipe) {
        return LIUQIN_CAM_ERR_NULL;
    }
    if (!pipe->initialized) {
        return LIUQIN_CAM_ERR_UNINIT;
    }

    pipe->hmirror = hmirror;
    pipe->vflip   = vflip;
    idx           = (uint8_t)((vflip ? 2u : 0u) | (hmirror ? 1u : 0u));
    pipe->bayer_order = (pipe->board.slot == LIUQIN_CAM_SLOT_REAR_S5KJN1)
                        ? kS5kjn1BayerMap[idx]
                        : kImx596BayerMap[idx];

    if (pipe->powered && pipe->cci && pipe->cci->initialized) {
        return sensor_write_orientation_hw(pipe);
    }
    return LIUQIN_CAM_OK;
}

int liuqin_cam_set_exposure_gain(LiuqinCamPipeline *pipe,
                                 LiuqinCamExposureMode ae_mode,
                                 uint32_t exposure_lines,
                                 uint32_t analog_gain)
{
    const LiuqinCamSensorMode *mode;

    if (!pipe) {
        return LIUQIN_CAM_ERR_NULL;
    }
    if (!pipe->initialized) {
        return LIUQIN_CAM_ERR_UNINIT;
    }
    if ((uint32_t)ae_mode > (uint32_t)LIUQIN_CAM_AE_AUTO) {
        return LIUQIN_CAM_ERR_INVAL;
    }

    mode = liuqin_cam_get_mode(pipe->board.slot, pipe->active_mode_index);
    if (!mode) {
        return LIUQIN_CAM_ERR_INVAL;
    }

    pipe->ae_mode        = ae_mode;
    pipe->exposure_lines = sensor_clamp_exposure(pipe, mode, exposure_lines);
    pipe->analog_gain    = sensor_clamp_gain(pipe, analog_gain);

    if (pipe->powered && pipe->cci && pipe->cci->initialized) {
        return sensor_write_exposure_gain_hw(pipe);
    }
    return LIUQIN_CAM_OK;
}

/* Pure-integer auto-exposure controller (zero float) with hysteresis deadband */
int liuqin_cam_ae_step(LiuqinCamPipeline *pipe,
                       uint8_t measured_luma,
                       uint8_t target_luma)
{
    const LiuqinCamSensorMode *mode;
    uint32_t exp_max;
    uint32_t exp_min;
    uint32_t gain_min;
    uint32_t gain_max;
    uint32_t next_exp;
    uint32_t next_gain;
    int32_t diff;

    if (!pipe) {
        return LIUQIN_CAM_ERR_NULL;
    }
    if (!pipe->initialized) {
        return LIUQIN_CAM_ERR_UNINIT;
    }
    if (pipe->ae_mode != LIUQIN_CAM_AE_AUTO) {
        return LIUQIN_CAM_ERR_STATE;
    }

    mode = liuqin_cam_get_mode(pipe->board.slot, pipe->active_mode_index);
    if (!mode) {
        return LIUQIN_CAM_ERR_INVAL;
    }

    diff = (int32_t)target_luma - (int32_t)measured_luma;
    if (diff >= -6 && diff <= 6) {
        return LIUQIN_CAM_OK; /* Inside deadband */
    }

    exp_min  = (pipe->board.slot == LIUQIN_CAM_SLOT_REAR_S5KJN1)
               ? LIUQIN_S5KJN1_EXPOSURE_MIN
               : LIUQIN_IMX596_EXPOSURE_MIN;
    exp_max  = (mode->vts > mode->exposure_margin)
               ? (uint32_t)(mode->vts - mode->exposure_margin)
               : exp_min;
    gain_min = (pipe->board.slot == LIUQIN_CAM_SLOT_REAR_S5KJN1)
               ? LIUQIN_S5KJN1_AGAIN_MIN
               : LIUQIN_IMX596_AGAIN_CODE_MIN;
    gain_max = (pipe->board.slot == LIUQIN_CAM_SLOT_REAR_S5KJN1)
               ? LIUQIN_S5KJN1_AGAIN_MAX
               : LIUQIN_IMX596_AGAIN_CODE_MAX;

    next_exp  = pipe->exposure_lines;
    next_gain = pipe->analog_gain;

    if (diff > 0) {
        /* Under-exposed: increase exposure by 25% first, then raise analog gain */
        uint32_t step = next_exp / 4u;
        if (step == 0u) {
            step = 1u;
        }
        if (next_exp < exp_max) {
            next_exp = (next_exp + step > exp_max) ? exp_max : (next_exp + step);
        } else if (next_gain < gain_max) {
            uint32_t gstep = (gain_max - gain_min) / 16u;
            if (gstep == 0u) {
                gstep = 1u;
            }
            next_gain = (next_gain + gstep > gain_max) ? gain_max : (next_gain + gstep);
        }
    } else {
        /* Over-exposed: lower gain first for better SNR, then shorten exposure */
        if (next_gain > gain_min) {
            uint32_t gstep = (gain_max - gain_min) / 16u;
            if (gstep == 0u) {
                gstep = 1u;
            }
            next_gain = (next_gain > gain_min + gstep) ? (next_gain - gstep) : gain_min;
        } else if (next_exp > exp_min) {
            uint32_t step = next_exp / 4u;
            if (step == 0u) {
                step = 1u;
            }
            next_exp = (next_exp > exp_min + step) ? (next_exp - step) : exp_min;
        }
    }

    return liuqin_cam_set_exposure_gain(pipe, LIUQIN_CAM_AE_AUTO, next_exp, next_gain);
}

int liuqin_cam_ring_queue_buffer(LiuqinCamPipeline *pipe,
                                 uint64_t iova,
                                 uint64_t uv_iova,
                                 uint32_t size_bytes)
{
    uint64_t resolved_uv = 0ULL;
    LiuqinCamRingSlot *slot;

    if (!pipe) {
        return LIUQIN_CAM_ERR_NULL;
    }
    if (!pipe->initialized) {
        return LIUQIN_CAM_ERR_UNINIT;
    }
    if (iova == 0ULL || (iova & (LIUQIN_CAM_IOVA_ALIGN_BYTES - 1ULL)) != 0ULL) {
        return LIUQIN_CAM_ERR_ALIGN;
    }
    if (size_bytes == 0u) {
        return LIUQIN_CAM_ERR_BOUNDS;
    }
    /* Overflow & upper IOVA range check */
    if (iova > pipe->ring.max_iova ||
        (uint64_t)size_bytes > (pipe->ring.max_iova - iova + 1ULL)) {
        return LIUQIN_CAM_ERR_BOUNDS;
    }

    if (pipe->active_pixfmt == LIUQIN_CAM_PIXFMT_RAW10_PACKED) {
        if (uv_iova != 0ULL) {
            return LIUQIN_CAM_ERR_INVAL;
        }
        if (size_bytes < pipe->layout.total_bytes) {
            return LIUQIN_CAM_ERR_BOUNDS;
        }
    } else if (pipe->active_pixfmt == LIUQIN_CAM_PIXFMT_NV12) {
        if (uv_iova == 0ULL) {
            if (size_bytes < pipe->layout.total_bytes) {
                return LIUQIN_CAM_ERR_BOUNDS;
            }
            resolved_uv = iova + (uint64_t)pipe->layout.uv_offset;
        } else {
            if ((uv_iova & (LIUQIN_CAM_IOVA_ALIGN_BYTES - 1ULL)) != 0ULL) {
                return LIUQIN_CAM_ERR_ALIGN;
            }
            if (size_bytes < pipe->layout.plane0_bytes ||
                uv_iova > pipe->ring.max_iova ||
                (uint64_t)pipe->layout.plane1_bytes > (pipe->ring.max_iova - uv_iova + 1ULL)) {
                return LIUQIN_CAM_ERR_BOUNDS;
            }
            resolved_uv = uv_iova;
        }
    } else {
        return LIUQIN_CAM_ERR_INVAL;
    }

    if ((uint32_t)pipe->ring.queued_count + (uint32_t)pipe->ring.ready_count >=
        (uint32_t)pipe->ring.capacity) {
        return LIUQIN_CAM_ERR_RING_FULL;
    }

    slot = &pipe->ring.slots[pipe->ring.tail];
    slot->iova         = iova;
    slot->uv_iova      = resolved_uv;
    slot->size_bytes   = size_bytes;
    slot->frame_seq    = 0ULL;
    slot->qtimer_ticks = 0ULL;
    slot->timestamp_ns = 0ULL;
    slot->state        = LIUQIN_CAM_SLOT_QUEUED;

    pipe->ring.tail = (uint8_t)((pipe->ring.tail + 1u) % pipe->ring.capacity);
    pipe->ring.queued_count++;

    /* If pipeline was starved during active streaming, immediately re-arm VFE DMA */
    if (pipe->streaming && pipe->ring.queued_count == 1u) {
        pipeline_vfe_program_buffer(pipe, &pipe->ring.slots[pipe->ring.hw_cursor]);
    }

    return LIUQIN_CAM_OK;
}

int liuqin_cam_stream_start(LiuqinCamPipeline *pipe)
{
    const LiuqinCamSensorMode *mode;
    uint8_t bpp;
    uint16_t ctrl_reg;
    int rc;

    if (!pipe) {
        return LIUQIN_CAM_ERR_NULL;
    }
    if (!pipe->initialized || !pipe->cci || !pipe->cci->initialized) {
        return LIUQIN_CAM_ERR_UNINIT;
    }
    if (!pipeline_dt_verified(pipe)) {
        return LIUQIN_CAM_ERR_DT_UNVERIFIED;
    }
    if (pipe->streaming) {
        return LIUQIN_CAM_ERR_STATE;
    }
    if (!pipe->probed || pipe->active_clients == 0u) {
        return LIUQIN_CAM_ERR_STATE;
    }
    if (pipe->ring.queued_count == 0u) {
        return LIUQIN_CAM_ERR_NO_BUFFERS;
    }

    mode = liuqin_cam_get_mode(pipe->board.slot, pipe->active_mode_index);
    if (!mode) {
        return LIUQIN_CAM_ERR_INVAL;
    }

    bpp = (pipe->active_pixfmt == LIUQIN_CAM_PIXFMT_NV12) ? 12u : 10u;
    rc = liuqin_cam_validate_csi_link(mode->csi_lanes, mode->link_freq_hz,
                                      mode->width, mode->height, mode->fps, bpp);
    if (rc != LIUQIN_CAM_OK) {
        return rc;
    }

    rc = pipeline_power_on(pipe);
    if (rc != LIUQIN_CAM_OK) {
        (void)liuqin_cam_emergency_privacy_shutdown(pipe);
        return rc;
    }

    rc = sensor_program_mode_hw(pipe, mode);
    if (rc != LIUQIN_CAM_OK) {
        (void)liuqin_cam_emergency_privacy_shutdown(pipe);
        return rc;
    }

    /* Arm CSIPHY -> CSID -> VFE DMA BEFORE enabling sensor MIPI streaming */
    pipeline_camss_start_hw(pipe, mode, &pipe->ring.slots[pipe->ring.hw_cursor]);

    ctrl_reg = (pipe->board.slot == LIUQIN_CAM_SLOT_REAR_S5KJN1)
               ? LIUQIN_S5KJN1_REG_CTRL_MODE
               : LIUQIN_IMX596_REG_CTRL_MODE;
    rc = liuqin_cci_write_reg8(pipe->cci,
                               pipe->board.cci_master,
                               pipe->board.i2c_addr7,
                               ctrl_reg,
                               LIUQIN_S5KJN1_MODE_STREAMING);
    if (rc != LIUQIN_CAM_OK) {
        /* Fail-closed privacy teardown if STREAM_ON write fails */
        (void)liuqin_cam_emergency_privacy_shutdown(pipe);
        return rc;
    }

    pipe->streaming      = true;
    pipe->privacy_led_on = true;
    return LIUQIN_CAM_OK;
}

int liuqin_cam_emergency_privacy_shutdown(LiuqinCamPipeline *pipe)
{
    uint16_t ctrl_reg;

    if (!pipe) {
        return LIUQIN_CAM_ERR_NULL;
    }
    if (!pipe->initialized) {
        return LIUQIN_CAM_ERR_UNINIT;
    }

    /*
     * STRICT HARDWARE PRIVACY INTERLOCK (FAIL-CLOSED):
     * 1. Best-effort sensor STREAM_OFF (0x0100 = 0x00) over CCI while powered.
     *    Never abort teardown on CCI error so a wedged sensor cannot stay powered!
     */
    if ((pipe->streaming || pipe->powered) && pipe->cci && pipe->cci->initialized) {
        ctrl_reg = (pipe->board.slot == LIUQIN_CAM_SLOT_REAR_S5KJN1)
                   ? LIUQIN_S5KJN1_REG_CTRL_MODE
                   : LIUQIN_IMX596_REG_CTRL_MODE;
        (void)liuqin_cci_write_reg8(pipe->cci,
                                    pipe->board.cci_master,
                                    pipe->board.i2c_addr7,
                                    ctrl_reg,
                                    LIUQIN_S5KJN1_MODE_STANDBY);
    }

    /* 2. Halt CSID RDI, clear VFE DMA enable & zero DMA target addrs, disable CSIPHY */
    pipeline_camss_stop_hw_forced(pipe);

    /* 3. Assert RESET_N, gate MCLK, cut AVDD/DVDD/VDDIO power rails */
    pipeline_power_off_forced(pipe);

    /* 4. Zero ALL active capture ring pointers and clear privacy/streaming flags */
    pipeline_zero_ring_pointers(pipe);
    pipe->streaming      = false;
    pipe->privacy_led_on = false;
    pipe->privacy_shutdowns++;
    return LIUQIN_CAM_OK;
}

int liuqin_cam_stream_stop(LiuqinCamPipeline *pipe)
{
    return liuqin_cam_emergency_privacy_shutdown(pipe);
}

int liuqin_cam_handle_buf_done_irq(LiuqinCamPipeline *pipe, uint64_t qtimer_ticks)
{
    LiuqinCamRingSlot *slot;
    uint64_t ts_ticks;

    if (!pipe) {
        return LIUQIN_CAM_ERR_NULL;
    }
    if (!pipe->initialized) {
        return LIUQIN_CAM_ERR_UNINIT;
    }
    if (!pipe->streaming) {
        return LIUQIN_CAM_ERR_STATE;
    }

    if (mmio_ops_valid(&pipe->csid_mmio)) {
        uint32_t bd = mmio_read(&pipe->csid_mmio, LIUQIN_CSID_BUF_DONE_IRQ_STATUS);
        if (bd != 0u) {
            mmio_write(&pipe->csid_mmio, LIUQIN_CSID_BUF_DONE_IRQ_CLEAR, bd);
            mmio_write(&pipe->csid_mmio, LIUQIN_CSID_IRQ_CMD, LIUQIN_CSID_IRQ_CMD_CLEAR);
        }
    }

    if (pipe->ring.queued_count == 0u) {
        pipe->ring.frames_dropped++;
        pipe->ring.ring_overflows++;
        return LIUQIN_CAM_ERR_RING_FULL;
    }

    ts_ticks = qtimer_ticks;
    if (ts_ticks == 0ULL && pipe->plat.read_qtimer) {
        ts_ticks = pipe->plat.read_qtimer(pipe->plat.ctx);
    }

    slot = &pipe->ring.slots[pipe->ring.hw_cursor];
    pipe->ring.next_frame_seq++;
    slot->frame_seq    = pipe->ring.next_frame_seq;
    slot->qtimer_ticks = ts_ticks;
    slot->timestamp_ns = liuqin_cam_qtimer_to_ns(ts_ticks);
    slot->state        = LIUQIN_CAM_SLOT_READY;

    pipe->ring.hw_cursor = (uint8_t)((pipe->ring.hw_cursor + 1u) % pipe->ring.capacity);
    pipe->ring.queued_count--;
    pipe->ring.ready_count++;
    pipe->ring.frames_captured++;

    /* Re-arm VFE DMA with the next queued buffer if available */
    if (pipe->ring.queued_count > 0u) {
        pipeline_vfe_program_buffer(pipe, &pipe->ring.slots[pipe->ring.hw_cursor]);
    }
    return LIUQIN_CAM_OK;
}

int liuqin_cam_ring_dequeue_frame(LiuqinCamPipeline *pipe, LiuqinCamFrameMeta *out)
{
    LiuqinCamRingSlot *slot;

    if (!pipe || !out) {
        return LIUQIN_CAM_ERR_NULL;
    }
    if (!pipe->initialized) {
        return LIUQIN_CAM_ERR_UNINIT;
    }
    if (pipe->ring.ready_count == 0u) {
        return LIUQIN_CAM_ERR_RING_EMPTY;
    }

    slot = &pipe->ring.slots[pipe->ring.head];
    out->iova         = slot->iova;
    out->uv_iova      = slot->uv_iova;
    out->size_bytes   = slot->size_bytes;
    out->frame_seq    = slot->frame_seq;
    out->qtimer_ticks = slot->qtimer_ticks;
    out->timestamp_ns = slot->timestamp_ns;
    out->width        = pipe->layout.width;
    out->height       = pipe->layout.height;
    out->pixfmt       = pipe->layout.pixfmt;

    /* Clear slot pointer after handing frame back to consumer */
    slot->iova         = 0ULL;
    slot->uv_iova      = 0ULL;
    slot->size_bytes   = 0u;
    slot->frame_seq    = 0ULL;
    slot->qtimer_ticks = 0ULL;
    slot->timestamp_ns = 0ULL;
    slot->state        = LIUQIN_CAM_SLOT_FREE;

    pipe->ring.head = (uint8_t)((pipe->ring.head + 1u) % pipe->ring.capacity);
    pipe->ring.ready_count--;
    return LIUQIN_CAM_OK;
}

bool liuqin_cam_is_privacy_quiesced(const LiuqinCamPipeline *pipe)
{
    uint8_t i;

    if (!pipe) {
        return false;
    }
    if (pipe->streaming || pipe->powered || pipe->mclk_enabled ||
        pipe->rails_enabled || !pipe->reset_asserted ||
        pipe->dma_enabled || pipe->privacy_led_on) {
        return false;
    }
    if (pipe->ring.queued_count != 0u || pipe->ring.ready_count != 0u) {
        return false;
    }
    for (i = 0u; i < LIUQIN_CAM_RING_MAX_SLOTS; i++) {
        if (pipe->ring.slots[i].iova != 0ULL ||
            pipe->ring.slots[i].uv_iova != 0ULL ||
            pipe->ring.slots[i].state != LIUQIN_CAM_SLOT_FREE) {
            return false;
        }
    }
    return true;
}

void liuqin_cam_snapshot(const LiuqinCamPipeline *pipe, LiuqinCamSnapshot *out)
{
    const LiuqinCamSensorMode *mode;

    if (!pipe || !out) {
        return;
    }
    memset(out, 0, sizeof(*out));
    out->slot              = pipe->board.slot;
    out->initialized       = pipe->initialized;
    out->dt_verified       = pipeline_dt_verified(pipe);
    out->probed            = pipe->probed;
    out->detected_chip_id  = pipe->detected_chip_id;
    out->powered           = pipe->powered;
    out->mclk_enabled      = pipe->mclk_enabled;
    out->rails_enabled     = pipe->rails_enabled;
    out->reset_asserted    = pipe->reset_asserted;
    out->streaming         = pipe->streaming;
    out->dma_enabled       = pipe->dma_enabled;
    out->privacy_led_on    = pipe->privacy_led_on;
    out->privacy_quiesced  = liuqin_cam_is_privacy_quiesced(pipe);
    out->active_clients    = pipe->active_clients;
    out->mode_index        = pipe->active_mode_index;
    out->pixfmt            = pipe->active_pixfmt;
    out->bayer_order       = pipe->bayer_order;
    out->hmirror           = pipe->hmirror;
    out->vflip             = pipe->vflip;
    out->ae_mode           = pipe->ae_mode;
    out->exposure_lines    = pipe->exposure_lines;
    out->analog_gain       = pipe->analog_gain;
    out->settle_cnt        = pipe->last_settle_cnt;
    out->ring_queued       = pipe->ring.queued_count;
    out->ring_ready        = pipe->ring.ready_count;
    out->frames_captured   = pipe->ring.frames_captured;
    out->frames_dropped    = pipe->ring.frames_dropped;
    out->ring_overflows    = pipe->ring.ring_overflows;
    out->privacy_shutdowns = pipe->privacy_shutdowns;

    mode = liuqin_cam_get_mode(pipe->board.slot, pipe->active_mode_index);
    if (mode) {
        out->width  = mode->width;
        out->height = mode->height;
        out->fps    = mode->fps;
    }
    if (pipe->cci) {
        out->cci_nacks  = pipe->cci->nack_count;
        out->cci_resets = pipe->cci->reset_count;
    }
}
