/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Xiaomi Pad 6 Pro (liuqin, Qualcomm SM8475) Register-Level 4x Cirrus Logic
 * CS35L41 Dual-Bus GENI I2C Codec Driver (i2c15@0x00880000 + i2c17@0x00888000).
 *
 * Pure ISO C11, zero dynamic allocation, zero floating point, freestanding-
 * compatible with Linux host clang/gcc and arm64e-apple-ios27.0 (-mkernel).
 *
 * VERIFIED HARDWARE REGISTERS (cross-checked against yzddmr6/linux-sm8450-liuqin
 * commit ed0dad5d20d01abae222372e5c9981069311f22f:
 *   include/sound/cs35l41.h, sound/soc/codecs/cs35l41.c,
 *   sound/soc/codecs/cs35l41-lib.c, arch/arm64/boot/dts/qcom/sm8475-xiaomi-liuqin.dts):
 *   - Dual GENI I2C buses (400 kHz, 32-bit BE reg addr + 32-bit BE data):
 *       * i2c15 @ 0x00880000 (QUP2 SE0, GIC_SPI 373): TL=0x43 (slot 0), TR=0x40 (slot 1)
 *       * i2c17 @ 0x00888000 (QUP2 SE2, GIC_SPI 584): BR=0x40 (slot 2), BL=0x41 (slot 3)
 *   - Upstream silicon register addresses (note corrections vs early header stubs):
 *       * DEVID = 0x00000000 (expected 0x00035A40; CS35L41R 0x00035B40)
 *       * REVID = 0x00000004, SFT_RESET = 0x00000020, TEST_KEY_CTL = 0x00000040
 *       * PWR_CTRL1..3 = 0x00002014..0x0000201C, GPIO_PAD_CONTROL = 0x0000242C
 *       * PLL_CLK_CTRL = 0x00002C04, GLOBAL_CLK_CTRL = 0x00002C0C, TST_FS_MON0 = 0x00002D10
 *       * BSTCVRT_VCTRL1/2 = 0x00003800/0x00003804, PEAK_CUR = 0x00003808,
 *         COEFF = 0x00003810, SLOPE_LBST = 0x00003814, DCM_CTRL = 0x0000381C
 *       * SP_ENABLES = 0x00004800, SP_RATE_CTRL = 0x00004804, SP_FORMAT = 0x00004808,
 *         SP_HIZ_CTRL = 0x0000480C, SP_FRAME_RX_SLOT = 0x00004820, SP_RX_WL = 0x00004840
 *       * DAC_PCM1_SRC = 0x00004C00, AMP_DIG_VOL_CTRL = 0x00006000
 *       * AMP_GAIN_CTRL = 0x00006C04 (verified upstream include/sound/cs35l41.h:114)
 *       * IRQ1_STATUS1..4     = 0x00010010..0x0001001C (verified upstream :118-121)
 *       * IRQ1_RAW_STATUS1..4 = 0x00010090..0x0001009C (OTP_BOOT_DONE = 0x02 in RAW_STATUS4)
 *       * IRQ1_MASK1..4       = 0x00010110..0x0001011C (INT1_MASK_DEFAULT = 0x7FFCFE3F)
 *       * GPIO2_CTRL1         = 0x0001100C (bit 31 = !out_en for push-pull INTB)
 */
#ifndef LIUQIN_CS35L41_BUS_H
#define LIUQIN_CS35L41_BUS_H

#include <stddef.h>
#include <stdint.h>
#ifndef __cplusplus
#include <stdbool.h>
#endif

#if defined(__has_include)
#if __has_include("GeniI2c.h")
#include "GeniI2c.h"
#else
#include "../../../common/geni/GeniI2c.h"
#endif
#else
#include "GeniI2c.h"
#endif

#include "LiuqinCs35l41.h"

#ifdef __cplusplus
extern "C" {
#endif

/* =========================================================================
 * Upstream-Verified CS35L41 Silicon Register Addresses & Bitmasks
 * ========================================================================= */

#define CS35L41_BUS_REG_DEVID                   0x00000000u
#define CS35L41_BUS_REG_REVID                   0x00000004u
#define CS35L41_BUS_REG_OTPID                   0x00000010u
#define CS35L41_BUS_REG_SFT_RESET               0x00000020u
#define CS35L41_BUS_REG_TEST_KEY_CTL            0x00000040u
#define CS35L41_BUS_REG_PWR_CTRL1               0x00002014u
#define CS35L41_BUS_REG_PWR_CTRL2               0x00002018u
#define CS35L41_BUS_REG_PWR_CTRL3               0x0000201Cu
#define CS35L41_BUS_REG_PROTECT_REL_ERR_IGN     0x00002034u
#define CS35L41_BUS_REG_PUP_PDN_PATCH           0x00002084u
#define CS35L41_BUS_REG_GPIO_PAD_CONTROL        0x0000242Cu
#define CS35L41_BUS_REG_PLL_CLK_CTRL            0x00002C04u
#define CS35L41_BUS_REG_GLOBAL_CLK_CTRL         0x00002C0Cu
#define CS35L41_BUS_REG_TST_FS_MON0             0x00002D10u
#define CS35L41_BUS_REG_BSTCVRT_VCTRL1          0x00003800u
#define CS35L41_BUS_REG_BSTCVRT_VCTRL2          0x00003804u
#define CS35L41_BUS_REG_BSTCVRT_PEAK_CUR        0x00003808u
#define CS35L41_BUS_REG_BSTCVRT_COEFF           0x00003810u
#define CS35L41_BUS_REG_BSTCVRT_SLOPE_LBST      0x00003814u
#define CS35L41_BUS_REG_BSTCVRT_DCM_CTRL        0x0000381Cu
#define CS35L41_BUS_REG_SP_ENABLES              0x00004800u
#define CS35L41_BUS_REG_SP_RATE_CTRL            0x00004804u
#define CS35L41_BUS_REG_SP_FORMAT               0x00004808u
#define CS35L41_BUS_REG_SP_HIZ_CTRL             0x0000480Cu
#define CS35L41_BUS_REG_SP_FRAME_RX_SLOT        0x00004820u
#define CS35L41_BUS_REG_SP_RX_WL                0x00004840u
#define CS35L41_BUS_REG_DAC_PCM1_SRC            0x00004C00u
#define CS35L41_BUS_REG_AMP_DIG_VOL_CTRL        0x00006000u
#define CS35L41_BUS_REG_AMP_GAIN_CTRL           0x00006C04u /* Verified include/sound/cs35l41.h:114 */
#define CS35L41_BUS_REG_IRQ1_STATUS1            0x00010010u /* Verified include/sound/cs35l41.h:118 */
#define CS35L41_BUS_REG_IRQ1_STATUS2            0x00010014u
#define CS35L41_BUS_REG_IRQ1_STATUS3            0x00010018u
#define CS35L41_BUS_REG_IRQ1_STATUS4            0x0001001Cu
#define CS35L41_BUS_REG_IRQ1_RAW_STATUS1        0x00010090u /* Verified include/sound/cs35l41.h:122 */
#define CS35L41_BUS_REG_IRQ1_RAW_STATUS2        0x00010094u
#define CS35L41_BUS_REG_IRQ1_RAW_STATUS3        0x00010098u
#define CS35L41_BUS_REG_IRQ1_RAW_STATUS4        0x0001009Cu
#define CS35L41_BUS_REG_IRQ1_MASK1              0x00010110u /* Verified include/sound/cs35l41.h:126 */
#define CS35L41_BUS_REG_IRQ1_MASK2              0x00010114u
#define CS35L41_BUS_REG_IRQ1_MASK3              0x00010118u
#define CS35L41_BUS_REG_IRQ1_MASK4              0x0001011Cu
#define CS35L41_BUS_REG_GPIO2_CTRL1             0x0001100Cu /* Verified include/sound/cs35l41.h:168 */
#define CS35L41_BUS_REG_DSP1_CCM_CORE_CTRL      0x02BC1000u

/* Silicon IDs */
#define CS35L41_BUS_CHIP_ID                     0x00035A40u
#define CS35L41_BUS_CHIP_ID_R                   0x00035B40u
#define CS35L41_BUS_MTLREVID_MASK               0x0000000Fu

/* PLL / Clocking bitfields (include/sound/cs35l41.h:659-675) */
#define CS35L41_BUS_PLL_CLK_SEL_MASK            0x00000007u
#define CS35L41_BUS_PLL_CLK_EN_MASK             0x00000010u
#define CS35L41_BUS_REFCLK_FREQ_SHIFT           5u
#define CS35L41_BUS_REFCLK_FREQ_MASK            0x000007E0u
#define CS35L41_BUS_PLL_OPENLOOP_MASK           0x00000800u
#define CS35L41_BUS_PLLSRC_SCLK                 0u
#define CS35L41_BUS_GLOBAL_FS_MASK              0x0000001Fu
#define CS35L41_BUS_GLOBAL_FS_48KHZ             0x03u

/* Boost bitfields (include/sound/cs35l41.h:565-580, cs35l41-lib.c:970-1071) */
#define CS35L41_BUS_BST_CTL_SEL_MASK            0x00000003u
#define CS35L41_BUS_BST_CTL_SEL_CLASSH          0x00000001u
#define CS35L41_BUS_BST_IPK_MASK                0x0000007Fu
#define CS35L41_BUS_BST_IPK_4000MA              0x00000040u /* ((4000-1600)/50)+0x10 */
#define CS35L41_BUS_BST_COEFF_1000NH_15UF       0x00002424u /* K1=0x24, K2=0x24 */
#define CS35L41_BUS_BST_SLOPE_LBST_1000NH       0x00007500u /* SLOPE=0x75<<8, LBST=0 */

/* Serial port / TDM bitfields (include/sound/cs35l41.h:612-643) */
#define CS35L41_BUS_SP_FORMAT_CFG_MASK          0xFF000755u /* WIDTH_RX | FMT | MSTR | INV */
#define CS35L41_BUS_ASP_WIDTH_RX_SHIFT          24u
#define CS35L41_BUS_ASP_HIZ_MASK                0x00000003u
#define CS35L41_BUS_ASP_RX1_SLOT_MASK           0x0000003Fu
#define CS35L41_BUS_ASP_RX_WL_MASK              0x0000003Fu
#define CS35L41_BUS_ASP_SOURCE_MASK             0x0000007Fu

/* GPIO2 INTB bitfields (include/sound/cs35l41.h:730-739) */
#define CS35L41_BUS_GPIO_DIR_MASK               0x80000000u /* 0 = output, 1 = input */
#define CS35L41_BUS_GPIO_POL_MASK               0x00001000u
#define CS35L41_BUS_GPIO2_CTRL_SHIFT            24u
#define CS35L41_BUS_GPIO2_CTRL_MASK             0x07000000u

/* Analog gain bitfields (include/sound/cs35l41.h:556-560) */
#define CS35L41_BUS_AMP_GAIN_PCM_SHIFT          5u
#define CS35L41_BUS_AMP_GAIN_PCM_MASK           0x000003E0u

/* Real silicon IRQ1_STATUS1..4 bits (verified include/sound/cs35l41.h:690-725) */
#define CS35L41_BUS_IRQ1_AMP_SHORT_ERR          0x80000000u /* STATUS1 bit 31 */
#define CS35L41_BUS_IRQ1_PUP_DONE               0x01000000u /* STATUS1 bit 24 */
#define CS35L41_BUS_IRQ1_PDN_DONE               0x00800000u /* STATUS1 bit 23 */
#define CS35L41_BUS_IRQ1_TEMP_ERR               0x00020000u /* STATUS1 bit 17 */
#define CS35L41_BUS_IRQ1_TEMP_WARN              0x00008000u /* STATUS1 bit 15 */
#define CS35L41_BUS_IRQ1_BST_SHORT_ERR          0x00000100u /* STATUS1 bit 8  */
#define CS35L41_BUS_IRQ1_BST_DCM_UVP_ERR        0x00000080u /* STATUS1 bit 7  */
#define CS35L41_BUS_IRQ1_BST_OVP_ERR            0x00000040u /* STATUS1 bit 6  */
#define CS35L41_BUS_IRQ1_CRITICAL_FAULTS        (CS35L41_BUS_IRQ1_AMP_SHORT_ERR | \
                                                 CS35L41_BUS_IRQ1_TEMP_ERR      | \
                                                 CS35L41_BUS_IRQ1_TEMP_WARN     | \
                                                 CS35L41_BUS_IRQ1_BST_SHORT_ERR | \
                                                 CS35L41_BUS_IRQ1_BST_DCM_UVP_ERR | \
                                                 CS35L41_BUS_IRQ1_BST_OVP_ERR)
#define CS35L41_BUS_IRQ1_MASK_DEFAULT           0x7FFCFE3Fu

/* IRQ1_STATUS3 & IRQ1_RAW_STATUS4 / IRQ1_STATUS4 bits */
#define CS35L41_BUS_IRQ3_OTP_BOOT_ERR           0x80000000u
#define CS35L41_BUS_IRQ3_PLL_UNLOCK             0x00000010u
#define CS35L41_BUS_IRQ3_PLL_LOCK               0x00000002u
#define CS35L41_BUS_IRQ4_OTP_BOOT_DONE          0x00000002u

/* PROTECT_REL_ERR_IGN (0x00002034) error release bits */
#define CS35L41_BUS_ERR_RLS_AMP_SHORT           0x02u
#define CS35L41_BUS_ERR_RLS_BST_SHORT           0x04u
#define CS35L41_BUS_ERR_RLS_BST_OVP             0x08u
#define CS35L41_BUS_ERR_RLS_BST_UVP             0x10u
#define CS35L41_BUS_ERR_RLS_TEMP_WARN           0x20u
#define CS35L41_BUS_ERR_RLS_TEMP_ERR            0x40u

typedef enum {
    LIUQIN_CS35L41_BUS_OK               =  0,
    LIUQIN_CS35L41_BUS_ERR_NULL         = -1,
    LIUQIN_CS35L41_BUS_ERR_BAD_AMP      = -2,
    LIUQIN_CS35L41_BUS_ERR_UNINIT       = -3,
    LIUQIN_CS35L41_BUS_ERR_I2C_PREPARE  = -4,
    LIUQIN_CS35L41_BUS_ERR_I2C_XFER     = -5,
    LIUQIN_CS35L41_BUS_ERR_OTP_TIMEOUT  = -6,
    LIUQIN_CS35L41_BUS_ERR_OTP_ERR      = -7,
    LIUQIN_CS35L41_BUS_ERR_BAD_DEVID    = -8,
    LIUQIN_CS35L41_BUS_ERR_UNSAFE_GAIN  = -9,
    LIUQIN_CS35L41_BUS_ERR_FAULT_LOCKED = -10,
    LIUQIN_CS35L41_BUS_ERR_NOT_READY    = -11,
    LIUQIN_CS35L41_BUS_ERR_BAD_CAL      = -12,
} LiuqinCs35l41BusStatus;

typedef void (*LiuqinCs35l41DelayUsFn)(void *ctx, uint32_t us);

typedef struct {
    bool probed;
    bool configured;
    uint32_t devid;
    uint32_t revid;
    uint32_t last_irq1[4];
    uint32_t fault_count;
} LiuqinCs35l41AmpHw;

typedef struct {
    uint32_t status[4];
    uint32_t mask[4];
    uint32_t active[4];
    uint32_t fault_flags;    /* CS35L41_BUS_IRQ1_* fault bits observed */
    bool critical_fault;
    bool emergency_muted;
} LiuqinCs35l41IrqReport;

typedef struct {
    bool initialized;
    GeniI2c bus_i2c15;       /* QUP2 SE0 @ 0x00880000: TL (0x43), TR (0x40) */
    GeniI2c bus_i2c17;       /* QUP2 SE2 @ 0x00888000: BR (0x40), BL (0x41) */
    LiuqinCs35l41DelayUsFn delay_us;
    void *delay_ctx;
    uint32_t xfer_poll_limit;
    uint32_t otp_poll_limit;
    LiuqinCs35l41QuadState quad;
    LiuqinCs35l41AmpHw hw[LIUQIN_CS35L41_AMP_COUNT];
    uint32_t reg_reads;
    uint32_t reg_writes;
    uint32_t unsafe_gain_rejects;
    uint32_t emergency_mute_count;
} LiuqinCs35l41Bus;

/* Maps real silicon IRQ1_STATUS1 bits into LiuqinCs35l41.h policy bitflags. */
uint32_t liuqin_cs35l41_hw_irq1_to_policy_flags(uint32_t hw_status1);

/* Initializes dual GENI I2C buses (i2c15 & i2c17) and safe muted quad state. */
int liuqin_cs35l41_bus_init(
    LiuqinCs35l41Bus *bus,
    const GeniIo *i2c15_io,
    const GeniIo *i2c17_io,
    LiuqinCs35l41DelayUsFn delay_us,
    void *delay_ctx
);

/* 32-bit big-endian register read/write/update over GeniI2c with hard gain safety interlock. */
int liuqin_cs35l41_bus_reg_read(
    LiuqinCs35l41Bus *bus,
    uint32_t amp_idx,
    uint32_t reg,
    uint32_t *out_val
);

int liuqin_cs35l41_bus_reg_write(
    LiuqinCs35l41Bus *bus,
    uint32_t amp_idx,
    uint32_t reg,
    uint32_t val
);

int liuqin_cs35l41_bus_reg_update(
    LiuqinCs35l41Bus *bus,
    uint32_t amp_idx,
    uint32_t reg,
    uint32_t mask,
    uint32_t val
);

/* Probes OTP_BOOT_DONE, OTP_BOOT_ERR, DEVID (0x35A40) and REVID on one or all 4 amps. */
int liuqin_cs35l41_bus_probe_amp(LiuqinCs35l41Bus *bus, uint32_t amp_idx);
int liuqin_cs35l41_bus_probe_all(LiuqinCs35l41Bus *bus);

/* Programs boost (4000mA/1000nH/15uF), 6.144MHz/48kHz clocks, Tertiary TDM DSP_A 4x32-bit
 * 24-bit WL per-amp slot (0..3), asp-sdout-hiz=3, INTB GPIO2, clamped analog gain, and MUTE. */
int liuqin_cs35l41_bus_configure_amp(
    LiuqinCs35l41Bus *bus,
    uint32_t amp_idx,
    uint32_t analog_gain_idx
);
int liuqin_cs35l41_bus_configure_all(LiuqinCs35l41Bus *bus, uint32_t analog_gain_idx);

/* Parses factory speaker calibration record (binary CRUS or text) into quad state. */
int liuqin_cs35l41_bus_load_calibration(
    LiuqinCs35l41Bus *bus,
    const uint8_t *blob,
    size_t len
);

/* Sets clamped digital volume across all 4 amps (hard <= 0 dB calibrated, <= -6 dB uncalibrated). */
int liuqin_cs35l41_bus_set_volume_mdb(
    LiuqinCs35l41Bus *bus,
    int32_t requested_mdb,
    bool muted
);

/* Updates speaker thermal sensor reading (milli-Celsius); derates or emergency-mutes >= 95 C. */
int liuqin_cs35l41_bus_update_temperature_mc(LiuqinCs35l41Bus *bus, int32_t temp_mc);

/* Pop-free PWR_CTRL1/PWR_CTRL2 unmute & mute sequencing across all 4 amps. */
int liuqin_cs35l41_bus_unmute_all(LiuqinCs35l41Bus *bus, int32_t target_mdb);
int liuqin_cs35l41_bus_mute_all(LiuqinCs35l41Bus *bus);

/* Immediate zero-ramp MUTE + AMP/BST/GLOBAL power-down across all 4 amps. */
int liuqin_cs35l41_bus_emergency_mute_all(LiuqinCs35l41Bus *bus);

/* Reads & decodes IRQ1_STATUS1..4; on any short/OVP/UVP/thermal fault immediately
 * triggers emergency mute across all 4 amps and acknowledges hardware error release. */
int liuqin_cs35l41_bus_handle_irq(
    LiuqinCs35l41Bus *bus,
    uint32_t amp_idx,
    LiuqinCs35l41IrqReport *out_report
);

/* Clears latched software fault lock after hardware fault cause has been resolved. */
int liuqin_cs35l41_bus_clear_faults(LiuqinCs35l41Bus *bus);

#ifdef __cplusplus
}
#endif

#endif /* LIUQIN_CS35L41_BUS_H */
