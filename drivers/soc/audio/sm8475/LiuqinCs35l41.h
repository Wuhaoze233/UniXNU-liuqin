/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Xiaomi Pad 6 Pro (liuqin, Qualcomm SM8475 / cape) 4x Cirrus Logic CS35L41
 * Quad Speaker Amplifier Topology, Safe Gain Clamping, Thermal Derating,
 * Calibration Parser, Mute/Unmute Ramp Sequencer, and Landscape Quad Routing.
 *
 * Pure C11 / C++17 header: zero dynamic allocation, zero floating point,
 * compatible with Linux host clang/gcc and arm64e-apple-ios27.0 -mkernel.
 *
 * ---------------------------------------------------------------------------
 * VERIFIED HARDWARE FACTS (cross-checked against yzddmr6/linux-sm8450-liuqin
 * arch/arm64/boot/dts/qcom/sm8475-xiaomi-liuqin.dts, sm8450.dtsi, and
 * drivers/clk/qcom/gcc-sm8450.c):
 *   - Control buses: TWO GENI I2C buses under QUPv3 Wrapper 2 (0x008c0000,
 *     SMMU SID 0x483, GCC APCS vote2 reg 0x62010), 400 kHz from 19.2 MHz XO:
 *       * i2c15 @ 0x00880000 (QUP2 SE0, GIC_SPI 373, vote2 BIT(4), halt 0x2e00c, RCG 0x2e014):
 *           - Amp 0 "TL" (cs35l41_tl): I2C 0x43, RST TLMM gpio1  (active-high, 16 mA),
 *                                      IRQ TLMM gpio88 (level-low, pull-up), TDM slot 0
 *           - Amp 1 "TR" (cs35l41_tr): I2C 0x40, RST TLMM gpio3  (active-high, 16 mA),
 *                                      IRQ TLMM gpio63 (level-low, pull-up), TDM slot 1
 *       * i2c17 @ 0x00888000 (QUP2 SE2, GIC_SPI 584, vote2 BIT(6), halt 0x2e274, RCG 0x2e27c):
 *           - Amp 2 "BR" (cs35l41_br): I2C 0x40, RST TLMM gpio92 (active-high, 16 mA),
 *                                      IRQ TLMM gpio89 (level-low, pull-up), TDM slot 2
 *           - Amp 3 "BL" (cs35l41_bl): I2C 0x41, RST TLMM gpio87 (active-high, 16 mA),
 *                                      IRQ TLMM gpio90 (level-low, pull-up), TDM slot 3
 *     NOTE: TR (i2c15) and BR (i2c17) share 7-bit address 0x40 on separate I2C
 *     controllers; liuqin does NOT place all four amps on one bus at 0x40..0x43.
 *   - Audio transport: Tertiary TDM (TERTIARY_TDM_RX_0), NOT WSA SoundWire
 *     (wsamacro & wsa2macro are disabled in liuqin DTS, qcom,wsa-max-devs = 0).
 *     * TLMM pins (drive 8 mA): gpio121=mi2s2_sck, gpio122=mi2s2_data0 (DIN),
 *       gpio123=mi2s2_ws, gpio124=mi2s2_data1 (DOUT).
 *     * Format: 48 kHz, 4 x 32-bit physical slots (mask 0x0f), 24-bit word
 *       length, DSP_A 1-bit sync delay, SCLK = 6.144 MHz (CS35L41 PLL 0x28).
 *   - Internal boost & board properties (identical on all 4 amps in DTS):
 *     * boost-peak-milliamp = 4000 mA (IPK = 0x40)
 *     * boost-ind-nanohenry = 1000 nH (LBST = 0)
 *     * boost-cap-microfarad = 15 uF (K1 = 0x24, K2 = 0x24, SLOPE = 0x75)
 *     * asp-sdout-hiz = 3, gpio2-src-select = 4 (push-pull active-low INTB)
 *     * Hard-wired rails: VA = 1.8 V, VP = 3.7 V (battery)
 *
 * PLACEHOLDERS AWAITING ON-DEVICE DUMP (explicitly gated fail-closed):
 *   - Factory HALO speaker-protection firmware (cs35l41-dsp1-spk-prot*.wmfw/.bin
 *     from odm/firmware): DSP1 stays bypassed until verified on unlocked hardware.
 *   - Per-unit factory speaker DC resistance R0 / ambient calibration from
 *     /mnt/vendor/persist/audio/ (crus_cal / cs35l41_cal): without valid factory
 *     calibration for all 4 amps, digital gain is additionally capped at -6.0 dB
 *     (uncalibrated safety headroom) and analog gain at 14.5 dB.
 *   - Acoustic Left/Right polarity vs. landscape chassis rotation (0/90/180/270)
 *     should be ear/mic-verified on unlocked hardware; default 0 deg landscape
 *     maps Left={TL, BL}, Right={TR, BR}.
 */
#ifndef LIUQIN_CS35L41_H
#define LIUQIN_CS35L41_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#ifndef __cplusplus
#include <stdbool.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* =========================================================================
 * SM8475 / liuqin Verified Hardware Constants
 * ========================================================================= */

#define LIUQIN_CS35L41_AMP_COUNT            4u

/* QUPv3 Wrapper 2 & GENI I2C buses (verified from sm8450.dtsi & gcc-sm8450.c) */
#define LIUQIN_QUP2_WRAPPER_BASE            0x008C0000ULL
#define LIUQIN_QUP2_SMMU_SID                0x0483u
#define LIUQIN_GCC_BASE                     0x00100000ULL
#define LIUQIN_GCC_VOTE2_OFF                0x00062010u
#define LIUQIN_GCC_WRAP2_COMMON_BITS        ((1u << 0) | (1u << 1) | (1u << 2) | (1u << 3))

#define LIUQIN_I2C15_BASE                   0x00880000ULL /* QUP2 SE0: TL (0x43), TR (0x40) */
#define LIUQIN_I2C15_GIC_SPI                373u
#define LIUQIN_I2C15_GCC_VOTE2_BIT          (1u << 4)
#define LIUQIN_I2C15_GCC_HALT_OFF           0x0002E00Cu
#define LIUQIN_I2C15_GCC_RCG_OFF            0x0002E014u

#define LIUQIN_I2C17_BASE                   0x00888000ULL /* QUP2 SE2: BR (0x40), BL (0x41) */
#define LIUQIN_I2C17_GIC_SPI                584u
#define LIUQIN_I2C17_GCC_VOTE2_BIT          (1u << 6)
#define LIUQIN_I2C17_GCC_HALT_OFF           0x0002E274u
#define LIUQIN_I2C17_GCC_RCG_OFF            0x0002E27Cu

#define LIUQIN_CS35L41_I2C_FREQ_HZ          400000u       /* 400 kHz required by liuqin DTS */

/* Tertiary TDM TLMM GPIOs (verified from sm8475-xiaomi-liuqin.dts) */
#define LIUQIN_TLMM_BASE                    0x0F100000ULL
#define LIUQIN_TERT_TDM_SCK_GPIO            121u          /* mi2s2_sck */
#define LIUQIN_TERT_TDM_DIN_GPIO            122u          /* mi2s2_data0 */
#define LIUQIN_TERT_TDM_WS_GPIO             123u          /* mi2s2_ws */
#define LIUQIN_TERT_TDM_DOUT_GPIO           124u          /* mi2s2_data1 */
#define LIUQIN_TERT_TDM_SLOTS               4u
#define LIUQIN_TERT_TDM_SLOT_WIDTH          32u
#define LIUQIN_TERT_TDM_WORD_BITS           24u
#define LIUQIN_TERT_TDM_SLOT_MASK           0x0Fu
#define LIUQIN_TERT_TDM_SAMPLE_RATE         48000u
#define LIUQIN_TERT_TDM_SCLK_HZ             6144000u      /* 48000 * 4 * 32 */

/* Boost & DT hardware properties (verified from sm8475-xiaomi-liuqin.dts) */
#define LIUQIN_CS35L41_BOOST_IPK_MA         4000u
#define LIUQIN_CS35L41_BOOST_IND_NH         1000u
#define LIUQIN_CS35L41_BOOST_CAP_UF         15u
#define LIUQIN_CS35L41_ASP_SDOUT_HIZ        3u
#define LIUQIN_CS35L41_GPIO2_SRC_INTB       4u
#define LIUQIN_CS35L41_VA_UV                1800000u
#define LIUQIN_CS35L41_VP_UV                3700000u

/* Expected CS35L41 silicon identity */
#define LIUQIN_CS35L41_DEVID_EXPECTED       0x00035A40u

/* =========================================================================
 * CS35L41 Register Map (32-bit addresses, big-endian on I2C wire)
 * Verified from linux-sm8450-liuqin include/sound/cs35l41.h
 * ========================================================================= */

#define CS35L41_REG_DEVID                   0x00000000u
#define CS35L41_REG_REVID                   0x00000004u
#define CS35L41_REG_OTPID                   0x00000010u
#define CS35L41_REG_SFT_RESET               0x00000020u
#define CS35L41_REG_TEST_KEY                0x00000040u
#define CS35L41_REG_PWR_CTRL1               0x00002014u
#define CS35L41_REG_PWR_CTRL2               0x00002018u
#define CS35L41_REG_PWR_CTRL3               0x0000201Cu
#define CS35L41_REG_PROTECT_REL_ERR_IGN     0x00002034u
#define CS35L41_REG_PUP_PDN_PATCH           0x00002084u
#define CS35L41_REG_GPIO_PAD_CONTROL        0x0000242Cu
#define CS35L41_REG_PWRMGT_STS              0x00002908u
#define CS35L41_REG_PLL_CLK_CTRL            0x00002C04u
#define CS35L41_REG_GLOBAL_CLK_CTRL         0x00002C0Cu
#define CS35L41_REG_TST_FS_MON0             0x00002D10u
#define CS35L41_REG_BSTCVRT_PEAK_CUR        0x00003808u
#define CS35L41_REG_BSTCVRT_COEFF           0x00003810u
#define CS35L41_REG_BSTCVRT_SLOPE_LBST      0x00003814u
#define CS35L41_REG_BSTCVRT_DCM_CTRL        0x0000381Cu
#define CS35L41_REG_VIMON_SPKMON_RESYNC     0x00004100u
#define CS35L41_REG_DTEMP_WARN_THLD         0x00004220u
#define CS35L41_REG_ERRATA_4310             0x00004310u
#define CS35L41_REG_VPVBST_FS_SEL           0x00004400u
#define CS35L41_REG_SP_ENABLES              0x00004800u
#define CS35L41_REG_SP_FORMAT               0x00004808u
#define CS35L41_REG_SP_HIZ_CTRL             0x0000480Cu
#define CS35L41_REG_SP_FRAME_RX_SLOT        0x00004820u
#define CS35L41_REG_SP_RX_WL                0x00004840u
#define CS35L41_REG_DAC_PCM1_SRC            0x00004C00u
#define CS35L41_REG_ASP_TX3_SRC             0x00004C28u
#define CS35L41_REG_ASP_TX4_SRC             0x00004C2Cu
#define CS35L41_REG_AMP_DIG_VOL_CTRL        0x00006000u
#define CS35L41_REG_AMP_GAIN_CTRL           0x00006008u
#define CS35L41_REG_IRQ1_STATUS1            0x00013000u
#define CS35L41_REG_IRQ1_STATUS2            0x00013004u
#define CS35L41_REG_IRQ1_STATUS3            0x00013008u
#define CS35L41_REG_IRQ1_STATUS4            0x0001300Cu
#define CS35L41_REG_IRQ1_MASK1              0x00013020u
#define CS35L41_REG_IRQ1_MASK2              0x00013024u
#define CS35L41_REG_IRQ1_MASK3              0x00013028u
#define CS35L41_REG_IRQ1_MASK4              0x0001302Cu
#define CS35L41_REG_DSP1_CCM_CORE_CTRL      0x02BC1000u
#define CS35L41_REG_DSP1_XM_ACCEL_PL0       0x02B80000u
#define CS35L41_REG_DSP1_YM_ACCEL_PL0       0x02B80400u

/* Key bitfields */
#define CS35L41_PWR_CTRL1_GLOBAL_EN         (1u << 0)
#define CS35L41_PWR_CTRL2_AMP_EN            (1u << 0)
#define CS35L41_PWR_CTRL2_BST_EN_MASK       (3u << 4)
#define CS35L41_PWR_CTRL2_BST_EN_INTERNAL   (2u << 4)
#define CS35L41_SP_ENABLES_ASP_RX1_EN       (1u << 16)
#define CS35L41_DAC_SRC_ASPRX1              0x08u
#define CS35L41_PLL_CLK_6P144MHZ            0x28u
#define CS35L41_FS_MON_6P144MHZ             (16u | (24u << 12))

/* IRQ1_STATUS1 flags (verified from Linux cs35l41.h) */
#define CS35L41_IRQ1_AMP_SHORT_ERR          (1u << 31)
#define CS35L41_IRQ1_BST_SHORT_ERR          (1u << 30)
#define CS35L41_IRQ1_BST_OVP_ERR            (1u << 29)
#define CS35L41_IRQ1_TEMP_ERR               (1u << 28)
#define CS35L41_IRQ1_TEMP_WARN              (1u << 27)
#define CS35L41_IRQ1_PUP_DONE               (1u << 16)
#define CS35L41_IRQ1_PDN_DONE               (1u << 15)

/* AMP_DIG_VOL_CTRL (0x00006000) bitfields:
 *   [2:0]  AMP_VOL_PCM_RAMP: 0=Off, 1=0.5ms, 2=1ms, 3=2ms, 4=4ms, 5=8ms, 6=15ms, 7=30ms
 *   [13:3] AMP_VOL_PCM: 11-bit signed two's complement in 0.125 dB (125 mdB) steps:
 *          0x000 = 0.000 dB (HARD HARDWARE SAFETY CEILING)
 *          0x7FF = -0.125 dB .. 0x4D0 = -102.000 dB
 *          0x4CF = hardware MUTE (-817)
 *          0x001..0x060 = +0.125..+12.000 dB (FORBIDDEN on micro-speakers!)
 */
#define CS35L41_DIG_VOL_RAMP_MASK           0x00000007u
#define CS35L41_DIG_VOL_PCM_SHIFT           3u
#define CS35L41_DIG_VOL_PCM_MASK            (0x7FFu << CS35L41_DIG_VOL_PCM_SHIFT)
#define CS35L41_DIG_VOL_PCM_MUTE_RAW        0x4CFu
#define CS35L41_DIG_VOL_STEP_MDB            125       /* 0.125 dB = 125 milli-dB */
#define CS35L41_DIG_VOL_MIN_STEPS           (-816)    /* -102.000 dB */
#define CS35L41_DIG_VOL_MIN_MDB             (-102000) /* -102.000 dB */

/* CRITICAL HARDWARE SAFETY CEILINGS (never overdrive tablet micro-speakers!) */
#define LIUQIN_CS35L41_HARD_MAX_DIG_MDB     0         /* 0.000 dB absolute ceiling */
#define LIUQIN_CS35L41_UNCAL_MAX_DIG_MDB    (-6000)   /* -6.000 dB until factory cal verified */
#define LIUQIN_CS35L41_ANALOG_GAIN_SHIFT    5u
#define LIUQIN_CS35L41_ANALOG_GAIN_MASK     (0x1Fu << LIUQIN_CS35L41_ANALOG_GAIN_SHIFT)
#define LIUQIN_CS35L41_ANALOG_GAIN_UNCAL_MAX 14u      /* +14.5 dB conservative uncalibrated */
#define LIUQIN_CS35L41_ANALOG_GAIN_CAL_MAX  18u       /* +18.5 dB calibrated ceiling (stock) */
#define LIUQIN_CS35L41_ANALOG_GAIN_HW_MAX   20u       /* CS35L41 hardware register limit */

/* Thermal derating thresholds (milli-Celsius) */
#define LIUQIN_CS35L41_THERM_NOMINAL_MC     65000     /* <= 65.0 C: 0 dB derating */
#define LIUQIN_CS35L41_THERM_WARN_MC        85000     /* 85.0 C: -12.0 dB derating */
#define LIUQIN_CS35L41_THERM_SHUTDOWN_MC    95000     /* >= 95.0 C: forced mute */
#define LIUQIN_CS35L41_THERM_WARN_CUT_MDB   (-12000)  /* -12.0 dB at 85 C */
#define LIUQIN_CS35L41_THERM_MAX_CUT_MDB    (-24000)  /* -24.0 dB just below 95 C */

/* Soft ramp codes for AMP_DIG_VOL_CTRL[2:0] */
typedef enum {
    LIUQIN_CS35L41_RAMP_OFF   = 0u,
    LIUQIN_CS35L41_RAMP_0P5MS = 1u,
    LIUQIN_CS35L41_RAMP_1MS   = 2u,
    LIUQIN_CS35L41_RAMP_2MS   = 3u,
    LIUQIN_CS35L41_RAMP_4MS   = 4u,
    LIUQIN_CS35L41_RAMP_8MS   = 5u,
    LIUQIN_CS35L41_RAMP_15MS  = 6u, /* Default pop-free ramp */
    LIUQIN_CS35L41_RAMP_30MS  = 7u,
} LiuqinCs35l41RampRate;

/* =========================================================================
 * 4x CS35L41 Amplifier Topology Table (DTS-verified)
 * ========================================================================= */

typedef enum {
    LIUQIN_AMP_TL = 0u, /* Top-Left     (i2c15 @ 0x43, RST gpio1,  IRQ gpio88, slot 0) */
    LIUQIN_AMP_TR = 1u, /* Top-Right    (i2c15 @ 0x40, RST gpio3,  IRQ gpio63, slot 1) */
    LIUQIN_AMP_BR = 2u, /* Bottom-Right (i2c17 @ 0x40, RST gpio92, IRQ gpio89, slot 2) */
    LIUQIN_AMP_BL = 3u, /* Bottom-Left  (i2c17 @ 0x41, RST gpio87, IRQ gpio90, slot 3) */
} LiuqinAmpId;

typedef enum {
    LIUQIN_I2C_BUS_15 = 15u,
    LIUQIN_I2C_BUS_17 = 17u,
} LiuqinCs35l41I2cBus;

typedef struct {
    LiuqinAmpId id;
    const char *prefix;       /* DTS sound-name-prefix: "TL", "TR", "BR", "BL" */
    uint8_t i2c_bus;          /* 15 (i2c15) or 17 (i2c17) */
    uint64_t i2c_mmio_base;   /* 0x00880000 or 0x00888000 */
    uint8_t i2c_addr;         /* 7-bit I2C address from liuqin DTS */
    uint8_t tdm_slot;         /* 0..3 matching speaker-playback-dai-link order */
    uint16_t reset_gpio;      /* TLMM GPIO, active-high, 16 mA */
    uint16_t irq_gpio;        /* TLMM GPIO, level-low, pull-up */
    uint16_t boost_ipk_ma;    /* 4000 mA */
    uint16_t boost_ind_nh;    /* 1000 nH */
    uint8_t boost_cap_uf;     /* 15 uF */
    uint8_t asp_sdout_hiz;    /* 3 */
    uint8_t gpio2_src_select; /* 4 (INTB) */
} LiuqinCs35l41AmpDesc;

static inline const LiuqinCs35l41AmpDesc *liuqin_cs35l41_topology(void)
{
    static const LiuqinCs35l41AmpDesc kTopology[LIUQIN_CS35L41_AMP_COUNT] = {
        {
            LIUQIN_AMP_TL, "TL",
            LIUQIN_I2C_BUS_15, LIUQIN_I2C15_BASE, 0x43u, 0u,
            1u, 88u,
            LIUQIN_CS35L41_BOOST_IPK_MA, LIUQIN_CS35L41_BOOST_IND_NH,
            LIUQIN_CS35L41_BOOST_CAP_UF, LIUQIN_CS35L41_ASP_SDOUT_HIZ,
            LIUQIN_CS35L41_GPIO2_SRC_INTB,
        },
        {
            LIUQIN_AMP_TR, "TR",
            LIUQIN_I2C_BUS_15, LIUQIN_I2C15_BASE, 0x40u, 1u,
            3u, 63u,
            LIUQIN_CS35L41_BOOST_IPK_MA, LIUQIN_CS35L41_BOOST_IND_NH,
            LIUQIN_CS35L41_BOOST_CAP_UF, LIUQIN_CS35L41_ASP_SDOUT_HIZ,
            LIUQIN_CS35L41_GPIO2_SRC_INTB,
        },
        {
            LIUQIN_AMP_BR, "BR",
            LIUQIN_I2C_BUS_17, LIUQIN_I2C17_BASE, 0x40u, 2u,
            92u, 89u,
            LIUQIN_CS35L41_BOOST_IPK_MA, LIUQIN_CS35L41_BOOST_IND_NH,
            LIUQIN_CS35L41_BOOST_CAP_UF, LIUQIN_CS35L41_ASP_SDOUT_HIZ,
            LIUQIN_CS35L41_GPIO2_SRC_INTB,
        },
        {
            LIUQIN_AMP_BL, "BL",
            LIUQIN_I2C_BUS_17, LIUQIN_I2C17_BASE, 0x41u, 3u,
            87u, 90u,
            LIUQIN_CS35L41_BOOST_IPK_MA, LIUQIN_CS35L41_BOOST_IND_NH,
            LIUQIN_CS35L41_BOOST_CAP_UF, LIUQIN_CS35L41_ASP_SDOUT_HIZ,
            LIUQIN_CS35L41_GPIO2_SRC_INTB,
        },
    };
    return kTopology;
}

static inline const LiuqinCs35l41AmpDesc *liuqin_cs35l41_amp_desc(unsigned idx)
{
    if (idx >= LIUQIN_CS35L41_AMP_COUNT) return NULL;
    return &liuqin_cs35l41_topology()[idx];
}

/* =========================================================================
 * Big-Endian 32-bit Wire Helpers (CS35L41 I2C uses 32-bit BE reg + 32-bit BE val)
 * ========================================================================= */

static inline void liuqin_cs35l41_put_be32(uint8_t out[4], uint32_t v)
{
    out[0] = (uint8_t)(v >> 24);
    out[1] = (uint8_t)(v >> 16);
    out[2] = (uint8_t)(v >> 8);
    out[3] = (uint8_t)v;
}

static inline uint32_t liuqin_cs35l41_get_be32(const uint8_t in[4])
{
    return ((uint32_t)in[0] << 24) |
           ((uint32_t)in[1] << 16) |
           ((uint32_t)in[2] << 8)  |
           (uint32_t)in[3];
}

/* =========================================================================
 * Speaker Protection Calibration Record Parser
 *
 * Placeholder schema ready for on-device /mnt/vendor/persist/audio/ dump:
 *   1. Binary record (44 bytes, little-endian):
 *        [0..3]   magic = "CRUS" (0x53555243 LE)
 *        [4..5]   version = 1
 *        [6..7]   amp_count = 4
 *        [8..39]  4 x { uint16_t r0_mohm; int16_t ambient_c; uint16_t status; uint16_t sum; }
 *                 where sum == (uint16_t)(r0_mohm + (uint16_t)ambient_c + status)
 *        [40..43] FNV-1a-32 checksum over bytes [0..39]
 *   2. ASCII key=value text (e.g. persist calibration text dump):
 *        "r0_0=7200 ambient_0=25 status_0=1 ..." (one or more whitespace/newline separated pairs)
 *
 * Physical safety bounds for tablet micro-speakers:
 *   R0 DC resistance: 3000..15000 mOhm (3.0 .. 15.0 Ohm)
 *   Ambient temp:     5..50 deg C
 *   Status:           1 (calibrated)
 * ========================================================================= */

#define LIUQIN_CS35L41_CAL_MAGIC            0x53555243u /* "CRUS" LE */
#define LIUQIN_CS35L41_CAL_VERSION          1u
#define LIUQIN_CS35L41_CAL_BIN_BYTES        44u
#define LIUQIN_CS35L41_CAL_R0_MIN_MOHM      3000u       /* 3.0 Ohm min (rejects short) */
#define LIUQIN_CS35L41_CAL_R0_MAX_MOHM      15000u      /* 15.0 Ohm max (rejects open) */
#define LIUQIN_CS35L41_CAL_AMB_MIN_C        5
#define LIUQIN_CS35L41_CAL_AMB_MAX_C        50

typedef struct {
    uint16_t r0_mohm;   /* Factory DC coil resistance in milli-Ohms */
    int16_t ambient_c;  /* Ambient calibration temperature in deg C */
    uint8_t status;     /* 1 = valid factory calibration */
    bool valid;
} LiuqinCs35l41AmpCal;

typedef struct {
    LiuqinCs35l41AmpCal amp[LIUQIN_CS35L41_AMP_COUNT];
    bool all_calibrated;
} LiuqinCs35l41CalRecord;

static inline uint32_t liuqin_cs35l41_fnv1a32(const uint8_t *data, size_t len)
{
    uint32_t h = 0x811C9DC5u;
    for (size_t i = 0u; i < len; ++i) {
        h ^= (uint32_t)data[i];
        h *= 0x01000193u;
    }
    return h;
}

static inline uint16_t liuqin_cs35l41_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t liuqin_cs35l41_le32(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static inline bool liuqin_cs35l41_amp_cal_plausible(uint16_t r0_mohm, int16_t ambient_c, uint8_t status)
{
    if (status != 1u) return false;
    if (r0_mohm < LIUQIN_CS35L41_CAL_R0_MIN_MOHM || r0_mohm > LIUQIN_CS35L41_CAL_R0_MAX_MOHM)
        return false;
    if (ambient_c < LIUQIN_CS35L41_CAL_AMB_MIN_C || ambient_c > LIUQIN_CS35L41_CAL_AMB_MAX_C)
        return false;
    return true;
}

static inline void liuqin_cs35l41_cal_reset(LiuqinCs35l41CalRecord *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
}

static inline bool liuqin_cs35l41_cal_parse_binary(const uint8_t *blob, size_t len, LiuqinCs35l41CalRecord *out)
{
    if (!out) return false;
    liuqin_cs35l41_cal_reset(out);
    if (!blob || len < LIUQIN_CS35L41_CAL_BIN_BYTES) return false;

    const uint32_t magic = liuqin_cs35l41_le32(blob);
    const uint16_t ver = liuqin_cs35l41_le16(blob + 4u);
    const uint16_t count = liuqin_cs35l41_le16(blob + 6u);
    if (magic != LIUQIN_CS35L41_CAL_MAGIC || ver != LIUQIN_CS35L41_CAL_VERSION ||
        count != LIUQIN_CS35L41_AMP_COUNT) {
        return false;
    }

    const uint32_t stored_crc = liuqin_cs35l41_le32(blob + 40u);
    const uint32_t calc_crc = liuqin_cs35l41_fnv1a32(blob, 40u);
    if (stored_crc != calc_crc) return false;

    for (unsigned i = 0u; i < LIUQIN_CS35L41_AMP_COUNT; ++i) {
        const uint8_t *e = blob + 8u + (size_t)i * 8u;
        const uint16_t r0 = liuqin_cs35l41_le16(e);
        const uint16_t amb_raw = liuqin_cs35l41_le16(e + 2u);
        const int16_t amb = (int16_t)amb_raw;
        const uint16_t st = liuqin_cs35l41_le16(e + 4u);
        const uint16_t sum = liuqin_cs35l41_le16(e + 6u);
        const uint16_t expect_sum = (uint16_t)(r0 + amb_raw + st);
        if (sum != expect_sum || st > 255u ||
            !liuqin_cs35l41_amp_cal_plausible(r0, amb, (uint8_t)st)) {
            liuqin_cs35l41_cal_reset(out);
            return false;
        }
        out->amp[i].r0_mohm = r0;
        out->amp[i].ambient_c = amb;
        out->amp[i].status = (uint8_t)st;
        out->amp[i].valid = true;
    }
    out->all_calibrated = true;
    return true;
}

static inline bool liuqin_cs35l41_parse_int32(const uint8_t *p, size_t len, int32_t *out)
{
    if (!p || !len || !out) return false;
    size_t i = 0u;
    bool neg = false;
    if (p[0] == '-') {
        neg = true;
        i = 1u;
    } else if (p[0] == '+') {
        i = 1u;
    }
    if (i >= len) return false;
    uint32_t acc = 0u;
    for (; i < len; ++i) {
        if (p[i] < '0' || p[i] > '9') return false;
        const uint32_t d = (uint32_t)(p[i] - '0');
        if (acc > 200000000u) return false;
        acc = acc * 10u + d;
    }
    *out = neg ? -(int32_t)acc : (int32_t)acc;
    return true;
}

static inline bool liuqin_cs35l41_cal_parse_text(const uint8_t *text, size_t len, LiuqinCs35l41CalRecord *out)
{
    if (!out) return false;
    liuqin_cs35l41_cal_reset(out);
    if (!text || len == 0u || len > 4096u) return false;

    uint8_t got_r0[LIUQIN_CS35L41_AMP_COUNT] = {0};
    uint8_t got_amb[LIUQIN_CS35L41_AMP_COUNT] = {0};
    uint8_t got_st[LIUQIN_CS35L41_AMP_COUNT] = {0};

    size_t pos = 0u;
    while (pos < len) {
        while (pos < len && (text[pos] == ' ' || text[pos] == '\t' || text[pos] == '\r' ||
                             text[pos] == '\n' || text[pos] == ',' || text[pos] == ';')) {
            ++pos;
        }
        if (pos >= len) break;
        const size_t kstart = pos;
        while (pos < len && text[pos] != '=' && text[pos] != '\n' && text[pos] != '\r' &&
               text[pos] != ' ' && text[pos] != '\t' && text[pos] != ',' && text[pos] != ';') {
            ++pos;
        }
        if (pos >= len || text[pos] != '=') {
            while (pos < len && text[pos] != '\n' && text[pos] != '\r' && text[pos] != ' ') ++pos;
            continue;
        }
        const size_t klen = pos - kstart;
        ++pos; /* skip '=' */
        const size_t vstart = pos;
        while (pos < len && text[pos] != ' ' && text[pos] != '\t' && text[pos] != '\r' &&
               text[pos] != '\n' && text[pos] != ',' && text[pos] != ';') {
            ++pos;
        }
        const size_t vlen = pos - vstart;
        int32_t val = 0;
        if (klen < 2u || !liuqin_cs35l41_parse_int32(text + vstart, vlen, &val)) {
            liuqin_cs35l41_cal_reset(out);
            return false;
        }

        const uint8_t idx_ch = text[kstart + klen - 1u];
        if (idx_ch < '0' || idx_ch > '3') continue;
        const unsigned idx = (unsigned)(idx_ch - '0');

        if (klen == 4u && memcmp(text + kstart, "r0_", 3u) == 0) {
            if (val < 0 || val > 65535) { liuqin_cs35l41_cal_reset(out); return false; }
            out->amp[idx].r0_mohm = (uint16_t)val;
            got_r0[idx] = 1u;
        } else if (klen == 9u && memcmp(text + kstart, "ambient_", 8u) == 0) {
            if (val < -32768 || val > 32767) { liuqin_cs35l41_cal_reset(out); return false; }
            out->amp[idx].ambient_c = (int16_t)val;
            got_amb[idx] = 1u;
        } else if (klen == 8u && memcmp(text + kstart, "status_", 7u) == 0) {
            if (val < 0 || val > 255) { liuqin_cs35l41_cal_reset(out); return false; }
            out->amp[idx].status = (uint8_t)val;
            got_st[idx] = 1u;
        }
    }

    for (unsigned i = 0u; i < LIUQIN_CS35L41_AMP_COUNT; ++i) {
        if (!got_r0[i] || !got_amb[i] || !got_st[i] ||
            !liuqin_cs35l41_amp_cal_plausible(out->amp[i].r0_mohm, out->amp[i].ambient_c, out->amp[i].status)) {
            liuqin_cs35l41_cal_reset(out);
            return false;
        }
        out->amp[i].valid = true;
    }
    out->all_calibrated = true;
    return true;
}

static inline bool liuqin_cs35l41_cal_parse(const uint8_t *blob, size_t len, LiuqinCs35l41CalRecord *out)
{
    if (!blob || !out || len == 0u) {
        if (out) liuqin_cs35l41_cal_reset(out);
        return false;
    }
    if (len >= 4u && liuqin_cs35l41_le32(blob) == LIUQIN_CS35L41_CAL_MAGIC) {
        return liuqin_cs35l41_cal_parse_binary(blob, len, out);
    }
    return liuqin_cs35l41_cal_parse_text(blob, len, out);
}

/* =========================================================================
 * Safe Gain Clamping (Hard <= 0.0 dB Ceiling) & Thermal Derating
 * ========================================================================= */

static inline int32_t liuqin_cs35l41_thermal_ceiling_mdb(int32_t temp_mc, uint32_t irq1_status, bool *force_mute)
{
    if (force_mute) *force_mute = false;
    if ((irq1_status & (CS35L41_IRQ1_TEMP_ERR | CS35L41_IRQ1_TEMP_WARN |
                        CS35L41_IRQ1_AMP_SHORT_ERR | CS35L41_IRQ1_BST_SHORT_ERR |
                        CS35L41_IRQ1_BST_OVP_ERR)) != 0u ||
        temp_mc >= LIUQIN_CS35L41_THERM_SHUTDOWN_MC) {
        if (force_mute) *force_mute = true;
        return CS35L41_DIG_VOL_MIN_MDB;
    }
    if (temp_mc <= LIUQIN_CS35L41_THERM_NOMINAL_MC) {
        return LIUQIN_CS35L41_HARD_MAX_DIG_MDB;
    }
    if (temp_mc <= LIUQIN_CS35L41_THERM_WARN_MC) {
        /* Linear 65..85 C: 0 to -12000 mdB (-600 mdB per deg C) */
        const int64_t excess = (int64_t)(temp_mc - LIUQIN_CS35L41_THERM_NOMINAL_MC);
        const int64_t span = (int64_t)(LIUQIN_CS35L41_THERM_WARN_MC - LIUQIN_CS35L41_THERM_NOMINAL_MC);
        /* Round magnitude UP (more conservative / lower ceiling). */
        const int64_t cut = (excess * (int64_t)(-LIUQIN_CS35L41_THERM_WARN_CUT_MDB) + span - 1) / span;
        return -(int32_t)cut;
    }
    /* Steep 85..95 C: -12000 to -24000 mdB (-1200 mdB per deg C) */
    const int64_t excess = (int64_t)(temp_mc - LIUQIN_CS35L41_THERM_WARN_MC);
    const int64_t span = (int64_t)(LIUQIN_CS35L41_THERM_SHUTDOWN_MC - LIUQIN_CS35L41_THERM_WARN_MC);
    const int64_t extra_cut = (excess * (int64_t)(LIUQIN_CS35L41_THERM_WARN_CUT_MDB - LIUQIN_CS35L41_THERM_MAX_CUT_MDB) +
                               span - 1) / span;
    return LIUQIN_CS35L41_THERM_WARN_CUT_MDB - (int32_t)extra_cut;
}

static inline int32_t liuqin_cs35l41_clamp_dig_gain_mdb(
    int32_t requested_mdb,
    bool calibrated,
    int32_t temp_mc,
    uint32_t irq1_status,
    bool *force_mute
)
{
    bool thermal_mute = false;
    int32_t ceiling = calibrated ? LIUQIN_CS35L41_HARD_MAX_DIG_MDB : LIUQIN_CS35L41_UNCAL_MAX_DIG_MDB;
    const int32_t therm_ceil = liuqin_cs35l41_thermal_ceiling_mdb(temp_mc, irq1_status, &thermal_mute);
    if (therm_ceil < ceiling) ceiling = therm_ceil;
    if (ceiling > LIUQIN_CS35L41_HARD_MAX_DIG_MDB) ceiling = LIUQIN_CS35L41_HARD_MAX_DIG_MDB;
    if (force_mute) *force_mute = thermal_mute;
    if (thermal_mute) return CS35L41_DIG_VOL_MIN_MDB;

    int32_t g = requested_mdb;
    if (g > ceiling) g = ceiling;
    if (g < CS35L41_DIG_VOL_MIN_MDB) g = CS35L41_DIG_VOL_MIN_MDB;
    return g;
}

static inline uint32_t liuqin_cs35l41_clamp_analog_gain(uint32_t requested_idx, bool calibrated)
{
    const uint32_t max_idx = calibrated ? LIUQIN_CS35L41_ANALOG_GAIN_CAL_MAX
                                        : LIUQIN_CS35L41_ANALOG_GAIN_UNCAL_MAX;
    const uint32_t hard = max_idx < LIUQIN_CS35L41_ANALOG_GAIN_HW_MAX
                              ? max_idx
                              : LIUQIN_CS35L41_ANALOG_GAIN_HW_MAX;
    return requested_idx > hard ? hard : requested_idx;
}

/* Encode AMP_DIG_VOL_CTRL (0x00006000) guaranteeing <= 0.0 dB on hardware.
 * Fractional milli-dB values round toward -infinity so output never exceeds request. */
static inline uint32_t liuqin_cs35l41_encode_dig_vol_reg(int32_t gain_mdb, uint8_t ramp_rate, bool muted)
{
    const uint32_t ramp = (uint32_t)ramp_rate & CS35L41_DIG_VOL_RAMP_MASK;
    if (muted || gain_mdb <= CS35L41_DIG_VOL_MIN_MDB) {
        return (CS35L41_DIG_VOL_PCM_MUTE_RAW << CS35L41_DIG_VOL_PCM_SHIFT) | ramp;
    }
    int32_t safe_mdb = gain_mdb > LIUQIN_CS35L41_HARD_MAX_DIG_MDB ? LIUQIN_CS35L41_HARD_MAX_DIG_MDB : gain_mdb;
    /* Floor division for non-positive safe_mdb: -1 mdB -> -1 step (-0.125 dB). */
    int32_t steps = -(((-safe_mdb) + (CS35L41_DIG_VOL_STEP_MDB - 1)) / CS35L41_DIG_VOL_STEP_MDB);
    if (steps > 0) steps = 0;
    if (steps < CS35L41_DIG_VOL_MIN_STEPS) {
        return (CS35L41_DIG_VOL_PCM_MUTE_RAW << CS35L41_DIG_VOL_PCM_SHIFT) | ramp;
    }
    const uint32_t raw11 = ((uint32_t)steps) & 0x7FFu;
    return (raw11 << CS35L41_DIG_VOL_PCM_SHIFT) | ramp;
}

/* Returns true iff a raw AMP_DIG_VOL_CTRL register word is safe (<= 0.0 dB or MUTE).
 * Rejects any positive gain encoding (raw11 in 0x001..0x3FF) and reserved < 0x4CF. */
static inline bool liuqin_cs35l41_validate_dig_vol_reg(uint32_t reg_val)
{
    const uint32_t raw11 = (reg_val & CS35L41_DIG_VOL_PCM_MASK) >> CS35L41_DIG_VOL_PCM_SHIFT;
    if (raw11 == 0u) return true;                          /* 0.000 dB */
    if (raw11 == CS35L41_DIG_VOL_PCM_MUTE_RAW) return true; /* MUTE */
    if (raw11 >= 0x4D0u && raw11 <= 0x7FFu) return true;   /* -102.000 .. -0.125 dB */
    return false;                                          /* positive gain or reserved */
}

static inline int32_t liuqin_cs35l41_decode_dig_vol_mdb(uint32_t reg_val, bool *is_muted)
{
    const uint32_t raw11 = (reg_val & CS35L41_DIG_VOL_PCM_MASK) >> CS35L41_DIG_VOL_PCM_SHIFT;
    if (raw11 == CS35L41_DIG_VOL_PCM_MUTE_RAW) {
        if (is_muted) *is_muted = true;
        return CS35L41_DIG_VOL_MIN_MDB;
    }
    if (is_muted) *is_muted = false;
    int32_t steps = (raw11 & 0x400u) ? (int32_t)(raw11 | ~0x7FFu) : (int32_t)raw11;
    return steps * CS35L41_DIG_VOL_STEP_MDB;
}

/* =========================================================================
 * Register Operation Sequencer (Init, Pop-Free Mute & Unmute Ramp)
 * ========================================================================= */

typedef enum {
    LIUQIN_CS35L41_OP_WRITE  = 1u,
    LIUQIN_CS35L41_OP_UPDATE = 2u,
    LIUQIN_CS35L41_OP_DELAY  = 3u,
} LiuqinCs35l41OpKind;

typedef struct {
    uint8_t op;
    uint32_t reg;
    uint32_t mask;
    uint32_t value;
} LiuqinCs35l41RegOp;

#define LIUQIN_CS35L41_MAX_SEQ_OPS          40u

static inline uint32_t liuqin_cs35l41_ramp_delay_ms(uint8_t ramp_rate)
{
    static const uint8_t kMs[8] = { 0u, 1u, 2u, 3u, 5u, 10u, 18u, 35u };
    return (uint32_t)kMs[ramp_rate & 7u];
}

static inline void liuqin_cs35l41_push_op(
    LiuqinCs35l41RegOp *out,
    unsigned *n,
    uint8_t op,
    uint32_t reg,
    uint32_t mask,
    uint32_t value
)
{
    LiuqinCs35l41RegOp item;
    item.op = op;
    item.reg = reg;
    item.mask = mask;
    item.value = value;
    out[(*n)++] = item;
}

static inline unsigned liuqin_cs35l41_build_init_seq(
    LiuqinCs35l41RegOp *out,
    unsigned capacity,
    const LiuqinCs35l41AmpDesc *amp,
    uint32_t analog_gain_idx,
    bool calibrated
)
{
    if (!out || !amp || capacity < 28u) return 0u;
    unsigned n = 0u;
    const uint32_t safe_analog = liuqin_cs35l41_clamp_analog_gain(analog_gain_idx, calibrated);
    const uint32_t ipk_code = ((amp->boost_ipk_ma - 1600u) / 50u) + 0x10u; /* 4000 mA -> 0x40 */
    const uint32_t mute_vol = liuqin_cs35l41_encode_dig_vol_reg(CS35L41_DIG_VOL_MIN_MDB, LIUQIN_CS35L41_RAMP_15MS, true);

    /* 1. Soft reset + settle */
    liuqin_cs35l41_push_op(out, &n, LIUQIN_CS35L41_OP_WRITE,  CS35L41_REG_SFT_RESET, 0u, 0x5A000000u);
    liuqin_cs35l41_push_op(out, &n, LIUQIN_CS35L41_OP_DELAY,  0u, 0u, 20u);
    /* 2. Errata unlock + bypass DSP1 (no wmfw yet -> fail-closed pure ASP path) */
    liuqin_cs35l41_push_op(out, &n, LIUQIN_CS35L41_OP_WRITE,  CS35L41_REG_TEST_KEY, 0u, 0x55u);
    liuqin_cs35l41_push_op(out, &n, LIUQIN_CS35L41_OP_WRITE,  CS35L41_REG_TEST_KEY, 0u, 0xAAu);
    liuqin_cs35l41_push_op(out, &n, LIUQIN_CS35L41_OP_WRITE,  CS35L41_REG_VIMON_SPKMON_RESYNC, 0u, 0u);
    liuqin_cs35l41_push_op(out, &n, LIUQIN_CS35L41_OP_WRITE,  CS35L41_REG_ERRATA_4310, 0u, 0u);
    liuqin_cs35l41_push_op(out, &n, LIUQIN_CS35L41_OP_WRITE,  CS35L41_REG_VPVBST_FS_SEL, 0u, 0u);
    liuqin_cs35l41_push_op(out, &n, LIUQIN_CS35L41_OP_WRITE,  CS35L41_REG_BSTCVRT_DCM_CTRL, 0u, 0x00000051u);
    liuqin_cs35l41_push_op(out, &n, LIUQIN_CS35L41_OP_WRITE,  CS35L41_REG_DSP1_CCM_CORE_CTRL, 0u, 0u);
    liuqin_cs35l41_push_op(out, &n, LIUQIN_CS35L41_OP_WRITE,  CS35L41_REG_PWR_CTRL2, 0u, 0u);
    liuqin_cs35l41_push_op(out, &n, LIUQIN_CS35L41_OP_WRITE,  CS35L41_REG_TEST_KEY, 0u, 0xCCu);
    liuqin_cs35l41_push_op(out, &n, LIUQIN_CS35L41_OP_WRITE,  CS35L41_REG_TEST_KEY, 0u, 0x33u);
    /* 3. Boost 1000 nH / 15 uF / 4000 mA (verified from liuqin DTS) */
    liuqin_cs35l41_push_op(out, &n, LIUQIN_CS35L41_OP_UPDATE, CS35L41_REG_BSTCVRT_COEFF, 0xFFFFu, (0x24u << 8) | 0x24u);
    liuqin_cs35l41_push_op(out, &n, LIUQIN_CS35L41_OP_UPDATE, CS35L41_REG_BSTCVRT_SLOPE_LBST, 0xFF03u, 0x75u << 8);
    liuqin_cs35l41_push_op(out, &n, LIUQIN_CS35L41_OP_UPDATE, CS35L41_REG_BSTCVRT_PEAK_CUR, 0x7Fu, ipk_code & 0x7Fu);
    liuqin_cs35l41_push_op(out, &n, LIUQIN_CS35L41_OP_UPDATE, CS35L41_REG_PWR_CTRL2, CS35L41_PWR_CTRL2_BST_EN_MASK,
                           CS35L41_PWR_CTRL2_BST_EN_INTERNAL);
    /* 4. Board pin / ASP Hi-Z / INTB GPIO2 settings */
    liuqin_cs35l41_push_op(out, &n, LIUQIN_CS35L41_OP_UPDATE, CS35L41_REG_SP_HIZ_CTRL, 0x3u, amp->asp_sdout_hiz & 0x3u);
    liuqin_cs35l41_push_op(out, &n, LIUQIN_CS35L41_OP_UPDATE, CS35L41_REG_GPIO_PAD_CONTROL, 0x07000000u,
                           ((uint32_t)amp->gpio2_src_select & 7u) << 24);
    /* 5. Tertiary TDM 4x32-bit slots, 24-bit WL, DSP_A (fmt=0), 48 kHz, 6.144 MHz SCLK */
    liuqin_cs35l41_push_op(out, &n, LIUQIN_CS35L41_OP_UPDATE, CS35L41_REG_SP_FORMAT, 0xFF000755u,
                           (LIUQIN_TERT_TDM_SLOT_WIDTH << 24));
    liuqin_cs35l41_push_op(out, &n, LIUQIN_CS35L41_OP_UPDATE, CS35L41_REG_SP_RX_WL, 0x3Fu, LIUQIN_TERT_TDM_WORD_BITS);
    liuqin_cs35l41_push_op(out, &n, LIUQIN_CS35L41_OP_UPDATE, CS35L41_REG_GLOBAL_CLK_CTRL, 0x1Fu, 0x03u);
    liuqin_cs35l41_push_op(out, &n, LIUQIN_CS35L41_OP_UPDATE, CS35L41_REG_PLL_CLK_CTRL, 0x0FF7u,
                           (CS35L41_PLL_CLK_6P144MHZ << 5) | 0x10u);
    liuqin_cs35l41_push_op(out, &n, LIUQIN_CS35L41_OP_WRITE,  CS35L41_REG_TST_FS_MON0, 0u, CS35L41_FS_MON_6P144MHZ);
    /* 6. Per-amp TDM slot assignment + ASP PCM source + safe analog gain + MUTED digital volume */
    liuqin_cs35l41_push_op(out, &n, LIUQIN_CS35L41_OP_UPDATE, CS35L41_REG_DAC_PCM1_SRC, 0x7Fu, CS35L41_DAC_SRC_ASPRX1);
    liuqin_cs35l41_push_op(out, &n, LIUQIN_CS35L41_OP_UPDATE, CS35L41_REG_SP_FRAME_RX_SLOT, 0x3Fu, amp->tdm_slot & 0x3Fu);
    liuqin_cs35l41_push_op(out, &n, LIUQIN_CS35L41_OP_UPDATE, CS35L41_REG_AMP_GAIN_CTRL,
                           LIUQIN_CS35L41_ANALOG_GAIN_MASK, safe_analog << LIUQIN_CS35L41_ANALOG_GAIN_SHIFT);
    liuqin_cs35l41_push_op(out, &n, LIUQIN_CS35L41_OP_UPDATE, CS35L41_REG_AMP_DIG_VOL_CTRL,
                           CS35L41_DIG_VOL_PCM_MASK | CS35L41_DIG_VOL_RAMP_MASK, mute_vol);
    return n;
}

/* Pop-free unmute sequence:
 *   Keep digital volume at MUTE -> enable ASP RX -> GLOBAL_EN -> settle -> AMP_EN -> soft-ramp to clamped target.
 *   If thermal/fault protection forces mute, returns 0 (refuses to unmute hardware). */
static inline unsigned liuqin_cs35l41_build_unmute_seq(
    LiuqinCs35l41RegOp *out,
    unsigned capacity,
    int32_t target_mdb,
    uint8_t ramp_rate,
    bool calibrated,
    int32_t temp_mc,
    uint32_t irq1_status
)
{
    if (!out || capacity < 9u) return 0u;
    bool force_mute = false;
    const int32_t safe_mdb = liuqin_cs35l41_clamp_dig_gain_mdb(target_mdb, calibrated, temp_mc, irq1_status, &force_mute);
    if (force_mute) return 0u;

    const uint32_t mute_reg = liuqin_cs35l41_encode_dig_vol_reg(CS35L41_DIG_VOL_MIN_MDB, ramp_rate, true);
    const uint32_t target_reg = liuqin_cs35l41_encode_dig_vol_reg(safe_mdb, ramp_rate, false);
    const uint32_t mask = CS35L41_DIG_VOL_PCM_MASK | CS35L41_DIG_VOL_RAMP_MASK;
    unsigned n = 0u;

    liuqin_cs35l41_push_op(out, &n, LIUQIN_CS35L41_OP_UPDATE, CS35L41_REG_AMP_DIG_VOL_CTRL, mask, mute_reg);
    liuqin_cs35l41_push_op(out, &n, LIUQIN_CS35L41_OP_UPDATE, CS35L41_REG_SP_ENABLES, CS35L41_SP_ENABLES_ASP_RX1_EN,
                           CS35L41_SP_ENABLES_ASP_RX1_EN);
    liuqin_cs35l41_push_op(out, &n, LIUQIN_CS35L41_OP_UPDATE, CS35L41_REG_PWR_CTRL1, CS35L41_PWR_CTRL1_GLOBAL_EN,
                           CS35L41_PWR_CTRL1_GLOBAL_EN);
    liuqin_cs35l41_push_op(out, &n, LIUQIN_CS35L41_OP_DELAY,  0u, 0u, 5u);
    liuqin_cs35l41_push_op(out, &n, LIUQIN_CS35L41_OP_WRITE,  CS35L41_REG_IRQ1_STATUS1, 0u, CS35L41_IRQ1_PUP_DONE);
    liuqin_cs35l41_push_op(out, &n, LIUQIN_CS35L41_OP_UPDATE, CS35L41_REG_PWR_CTRL2, CS35L41_PWR_CTRL2_AMP_EN,
                           CS35L41_PWR_CTRL2_AMP_EN);
    liuqin_cs35l41_push_op(out, &n, LIUQIN_CS35L41_OP_UPDATE, CS35L41_REG_AMP_DIG_VOL_CTRL, mask, target_reg);
    liuqin_cs35l41_push_op(out, &n, LIUQIN_CS35L41_OP_DELAY,  0u, 0u, liuqin_cs35l41_ramp_delay_ms(ramp_rate));
    return n;
}

/* Pop-free mute & power-down sequence:
 *   Soft-ramp digital volume down to MUTE + wait full ramp duration BEFORE clearing AMP_EN & GLOBAL_EN. */
static inline unsigned liuqin_cs35l41_build_mute_seq(
    LiuqinCs35l41RegOp *out,
    unsigned capacity,
    uint8_t ramp_rate
)
{
    if (!out || capacity < 7u) return 0u;
    const uint32_t mute_reg = liuqin_cs35l41_encode_dig_vol_reg(CS35L41_DIG_VOL_MIN_MDB, ramp_rate, true);
    const uint32_t mask = CS35L41_DIG_VOL_PCM_MASK | CS35L41_DIG_VOL_RAMP_MASK;
    unsigned n = 0u;

    liuqin_cs35l41_push_op(out, &n, LIUQIN_CS35L41_OP_UPDATE, CS35L41_REG_AMP_DIG_VOL_CTRL, mask, mute_reg);
    liuqin_cs35l41_push_op(out, &n, LIUQIN_CS35L41_OP_DELAY,  0u, 0u, liuqin_cs35l41_ramp_delay_ms(ramp_rate));
    liuqin_cs35l41_push_op(out, &n, LIUQIN_CS35L41_OP_UPDATE, CS35L41_REG_PWR_CTRL2, CS35L41_PWR_CTRL2_AMP_EN, 0u);
    liuqin_cs35l41_push_op(out, &n, LIUQIN_CS35L41_OP_UPDATE, CS35L41_REG_PWR_CTRL1, CS35L41_PWR_CTRL1_GLOBAL_EN, 0u);
    liuqin_cs35l41_push_op(out, &n, LIUQIN_CS35L41_OP_DELAY,  0u, 0u, 5u);
    liuqin_cs35l41_push_op(out, &n, LIUQIN_CS35L41_OP_WRITE,  CS35L41_REG_IRQ1_STATUS1, 0u, CS35L41_IRQ1_PDN_DONE);
    liuqin_cs35l41_push_op(out, &n, LIUQIN_CS35L41_OP_UPDATE, CS35L41_REG_SP_ENABLES, CS35L41_SP_ENABLES_ASP_RX1_EN, 0u);
    return n;
}

/* =========================================================================
 * Landscape Stereo-to-Quad Channel Matrix
 *
 * TDM slot order matches sm8475-xiaomi-liuqin.dts:
 *   slot 0 = TL (cs35l41_tl), slot 1 = TR (cs35l41_tr),
 *   slot 2 = BR (cs35l41_br), slot 3 = BL (cs35l41_bl).
 *
 * Each entry selects 0 = Left stereo channel, 1 = Right stereo channel.
 * Valid display rotations (0, 90, 180, 270 deg CW from landscape) always
 * produce a balanced 2-Left / 2-Right quad image; invalid angles fall back
 * to 0 deg landscape. Acoustic L/R polarity should be verified on device.
 * ========================================================================= */

typedef enum {
    LIUQIN_STEREO_LEFT  = 0u,
    LIUQIN_STEREO_RIGHT = 1u,
} LiuqinStereoSource;

typedef struct {
    uint8_t slot_src[LIUQIN_CS35L41_AMP_COUNT]; /* indexed by TDM slot 0..3: TL, TR, BR, BL */
    uint16_t degrees;
} LiuqinQuadRoute;

static inline LiuqinQuadRoute liuqin_cs35l41_route_for_rotation(uint32_t degrees)
{
    LiuqinQuadRoute r;
    /* Order: [0]=TL, [1]=TR, [2]=BR, [3]=BL */
    switch (degrees) {
    case 90u:  /* 90 deg CW: Left={BL, BR}, Right={TL, TR} */
        r.slot_src[0] = LIUQIN_STEREO_RIGHT;
        r.slot_src[1] = LIUQIN_STEREO_RIGHT;
        r.slot_src[2] = LIUQIN_STEREO_LEFT;
        r.slot_src[3] = LIUQIN_STEREO_LEFT;
        r.degrees = 90u;
        break;
    case 180u: /* 180 deg inverted landscape: Left={TR, BR}, Right={TL, BL} */
        r.slot_src[0] = LIUQIN_STEREO_RIGHT;
        r.slot_src[1] = LIUQIN_STEREO_LEFT;
        r.slot_src[2] = LIUQIN_STEREO_LEFT;
        r.slot_src[3] = LIUQIN_STEREO_RIGHT;
        r.degrees = 180u;
        break;
    case 270u: /* 270 deg CW: Left={TL, TR}, Right={BL, BR} */
        r.slot_src[0] = LIUQIN_STEREO_LEFT;
        r.slot_src[1] = LIUQIN_STEREO_LEFT;
        r.slot_src[2] = LIUQIN_STEREO_RIGHT;
        r.slot_src[3] = LIUQIN_STEREO_RIGHT;
        r.degrees = 270u;
        break;
    case 0u:   /* 0 deg default landscape: Left={TL, BL}, Right={TR, BR} */
    default:
        r.slot_src[0] = LIUQIN_STEREO_LEFT;
        r.slot_src[1] = LIUQIN_STEREO_RIGHT;
        r.slot_src[2] = LIUQIN_STEREO_RIGHT;
        r.slot_src[3] = LIUQIN_STEREO_LEFT;
        r.degrees = 0u;
        break;
    }
    return r;
}

static inline bool liuqin_cs35l41_route_is_balanced(const LiuqinQuadRoute *route)
{
    if (!route) return false;
    unsigned left_cnt = 0u;
    unsigned right_cnt = 0u;
    for (unsigned i = 0u; i < LIUQIN_CS35L41_AMP_COUNT; ++i) {
        if (route->slot_src[i] == LIUQIN_STEREO_LEFT) ++left_cnt;
        else if (route->slot_src[i] == LIUQIN_STEREO_RIGHT) ++right_cnt;
        else return false;
    }
    return left_cnt == 2u && right_cnt == 2u;
}

/* Convert a stereo 16-bit frame (L, R) to 4 TDM slots [TL, TR, BR, BL] with Q15 gain <= 32767 (0 dB). */
static inline void liuqin_cs35l41_mix_stereo_to_quad_s16(
    int16_t out_quad[LIUQIN_CS35L41_AMP_COUNT],
    int16_t left,
    int16_t right,
    const LiuqinQuadRoute *route,
    int32_t gain_q15
)
{
    if (!out_quad || !route) return;
    int32_t g = gain_q15;
    if (g < 0) g = 0;
    if (g > 32767) g = 32767; /* Hard <= 0.0 dB digital scale */
    const int16_t sl = (int16_t)(((int32_t)left * g) / 32767);
    const int16_t sr = (int16_t)(((int32_t)right * g) / 32767);
    for (unsigned i = 0u; i < LIUQIN_CS35L41_AMP_COUNT; ++i) {
        out_quad[i] = (route->slot_src[i] == LIUQIN_STEREO_RIGHT) ? sr : sl;
    }
}

/* Aggregate state tracker for the 4x CS35L41 quad speaker array. */
typedef struct {
    LiuqinCs35l41CalRecord cal;
    LiuqinQuadRoute route;
    int32_t requested_dig_mdb;
    int32_t applied_dig_mdb;
    uint32_t analog_gain_idx;
    int32_t max_temp_mc;
    uint32_t latched_irq1[LIUQIN_CS35L41_AMP_COUNT];
    uint8_t ramp_rate;
    bool muted;
    bool thermal_fault_muted;
    bool powered;
} LiuqinCs35l41QuadState;

static inline void liuqin_cs35l41_quad_init(LiuqinCs35l41QuadState *st)
{
    if (!st) return;
    memset(st, 0, sizeof(*st));
    st->route = liuqin_cs35l41_route_for_rotation(0u);
    st->requested_dig_mdb = CS35L41_DIG_VOL_MIN_MDB;
    st->applied_dig_mdb = CS35L41_DIG_VOL_MIN_MDB;
    st->analog_gain_idx = LIUQIN_CS35L41_ANALOG_GAIN_UNCAL_MAX;
    st->max_temp_mc = 25000;
    st->ramp_rate = (uint8_t)LIUQIN_CS35L41_RAMP_15MS;
    st->muted = true;
    st->thermal_fault_muted = false;
    st->powered = false;
}

static inline uint32_t liuqin_cs35l41_quad_combined_irq1(const LiuqinCs35l41QuadState *st)
{
    if (!st) return 0u;
    return st->latched_irq1[0] | st->latched_irq1[1] | st->latched_irq1[2] | st->latched_irq1[3];
}

static inline int32_t liuqin_cs35l41_quad_recompute_gain(LiuqinCs35l41QuadState *st)
{
    if (!st) return CS35L41_DIG_VOL_MIN_MDB;
    bool force_mute = false;
    const uint32_t irq_any = liuqin_cs35l41_quad_combined_irq1(st);
    const int32_t clamped = liuqin_cs35l41_clamp_dig_gain_mdb(
        st->requested_dig_mdb, st->cal.all_calibrated, st->max_temp_mc, irq_any, &force_mute);
    st->analog_gain_idx = liuqin_cs35l41_clamp_analog_gain(st->analog_gain_idx, st->cal.all_calibrated);
    st->thermal_fault_muted = force_mute;
    if (force_mute) {
        st->muted = true;
        st->applied_dig_mdb = CS35L41_DIG_VOL_MIN_MDB;
    } else {
        st->applied_dig_mdb = st->muted ? CS35L41_DIG_VOL_MIN_MDB : clamped;
    }
    return st->applied_dig_mdb;
}

#ifdef __cplusplus
}
#endif

#endif /* LIUQIN_CS35L41_H */
