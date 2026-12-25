/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Xiaomi Pad 6 Pro (liuqin, Qualcomm SM8475 / Snapdragon 8+ Gen 1, cape)
 * Phase 5 Dual Camera (Rear Samsung S5KJN1 50MP + Front Sony IMX596 20MP)
 * SM8475 CAMSS (CSIPHY v2.1.3 / CSID 680 / VFE 680 RDI) & CCI v2 I2C Engine.
 *
 * Pure ISO C11, zero dynamic allocation, zero floating point, 0 B static
 * mutable .data/.bss, freestanding-compatible with Linux host cc/clang and
 * XNU arm64e-apple-ios27.0 (-mkernel -Wall -Wextra -Werror).
 *
 * HARDWARE VERIFICATION MATRIX
 * Cross-checked against yzddmr6/linux-sm8450-liuqin commit
 * ed0dad5d20d01abae222372e5c9981069311f22f:
 *   - arch/arm64/boot/dts/qcom/sm8450.dtsi
 *   - arch/arm64/boot/dts/qcom/sm8475-xiaomi-liuqin.dts
 *   - drivers/i2c/busses/i2c-qcom-cci.c (cci_v2_data, qcom,sm8450-cci)
 *   - drivers/media/i2c/s5kjn1.c (liuqin 19.2 MHz MCLK + standard modes)
 *   - drivers/media/platform/qcom/camss/{camss.c,camss-csiphy-3ph-1-0.c,
 *     camss-csid-680.c,camss-vfe-680.c}
 *
 * 1. VERIFIED FROM UPSTREAM SM8450/LIUQIN DTS (DT_VERIFIED):
 *    - CAMCC        : 0x0ADE0000 + 0x20000 (qcom,sm8475-camcc)
 *    - CCI0         : 0x0AC15000 + 0x1000  (GIC_SPI 460; M0=gpio110/111, M1=gpio112/113, 1 MHz)
 *    - CCI1         : 0x0AC16000 + 0x1000  (GIC_SPI 271; M0=gpio114/115, M1=gpio208/209, 1 MHz)
 *    - CAMSS VFE0   : 0x0AC62000 + 0xF000  (GIC_SPI 465; Titan 680 IFE0, apps_smmu SID 0x800/0x460)
 *    - CSID_WRAPPER : 0x0ACB6000 + 0x1000
 *    - CSID0        : 0x0ACB7000 + 0x0D00  (GIC_SPI 464; CSID 680)
 *    - CSIPHY0..3   : 0x0ACE4000 / 0x0ACE6000 / 0x0ACE8000 / 0x0ACEA000 (size 0x2000 each;
 *                     GIC_SPI 477 / 478 / 479 / 448; common block offset 0x1000;
 *                     supplies pm8350_l5 vdda-phy & pm8350c_l10 vdda-pll)
 *    - Rear S5KJN1  : cci0_i2c1 (CCI0 Master 1) @ 7-bit 0x10, CSIPHY3 (port@3, 4-lane,
 *                     clock-lane 7, data-lanes 0..3, 700 MHz DDR), CAM_CC_MCLK2_CLK
 *                     (gpio102, 19.2 MHz), reset_gpio = TLMM 126 (active-low),
 *                     avdd = TLMM 52 (2.8V fixed from pm8350c_bob),
 *                     dvdd = TLMM 85 (1.1V fixed), vddio = pm8350c_l1 (1.8V),
 *                     rotation = 180 deg, facing = back.
 *                     Upstream silicon MODEL_ID @ reg 0x0000 is 0x38E1
 *                     (verified in drivers/media/i2c/s5kjn1.c:24, Samsung S5K38E1).
 *
 * 2. PLACEHOLDER / GATED AWAITING ON-DEVICE CAMERA DT DUMP (AWAITING_DT_DUMP):
 *    - Front IMX596 : Sensor register map (MODEL_ID 0x0596 @ reg 0x0016, Sony MIPI CCS
 *                     0x0100/0x0101/0x0104/0x0202/0x0204/0x0340/0x0342), 4-lane MIPI CSI-2,
 *                     and landscape FaceTime/Zoom modes (2592x1944, 1920x1080, 1280x720)
 *                     are implemented, while liuqin board-specific CCI bus/master, I2C addr
 *                     (placeholder CCI1 M1 @ 0x10; Sony alt 0x1A), CSIPHY port (placeholder
 *                     CSIPHY2), MCLK index (placeholder MCLK3), reset/AVDD/DVDD GPIOs
 *                     (LIUQIN_CAM_GPIO_UNVERIFIED = 0xFFFF), and VDDIO regulator are NOT in
 *                     upstream sm8475-xiaomi-liuqin.dts yet and are FAIL-CLOSED gated until
 *                     supplied via liuqin_cam_apply_board_override().
 */
#ifndef LIUQIN_CAMERA_CAMSS_H
#define LIUQIN_CAMERA_CAMSS_H

#include <stddef.h>
#include <stdint.h>
#ifndef __cplusplus
#include <stdbool.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* =========================================================================
 * SM8475 (Cape / liuqin) Verified CAMSS / CCI / CAMCC Physical MMIO Map
 * ========================================================================= */

#define LIUQIN_CAM_CCI0_BASE              0x0AC15000ULL
#define LIUQIN_CAM_CCI0_SIZE              0x00001000ULL
#define LIUQIN_CAM_CCI0_SPI               460u

#define LIUQIN_CAM_CCI1_BASE              0x0AC16000ULL
#define LIUQIN_CAM_CCI1_SIZE              0x00001000ULL
#define LIUQIN_CAM_CCI1_SPI               271u

#define LIUQIN_CAM_VFE0_BASE              0x0AC62000ULL
#define LIUQIN_CAM_VFE0_SIZE              0x0000F000ULL
#define LIUQIN_CAM_VFE0_SPI               465u

#define LIUQIN_CAM_CSID_WRAPPER_BASE      0x0ACB6000ULL
#define LIUQIN_CAM_CSID_WRAPPER_SIZE      0x00001000ULL

#define LIUQIN_CAM_CSID0_BASE             0x0ACB7000ULL
#define LIUQIN_CAM_CSID0_SIZE             0x00000D00ULL
#define LIUQIN_CAM_CSID0_SPI              464u

#define LIUQIN_CAM_CSIPHY0_BASE           0x0ACE4000ULL
#define LIUQIN_CAM_CSIPHY1_BASE           0x0ACE6000ULL
#define LIUQIN_CAM_CSIPHY2_BASE           0x0ACE8000ULL
#define LIUQIN_CAM_CSIPHY3_BASE           0x0ACEA000ULL
#define LIUQIN_CAM_CSIPHY_SIZE            0x00002000ULL
#define LIUQIN_CAM_CSIPHY0_SPI            477u
#define LIUQIN_CAM_CSIPHY1_SPI            478u
#define LIUQIN_CAM_CSIPHY2_SPI            479u
#define LIUQIN_CAM_CSIPHY3_SPI            448u

#define LIUQIN_CAM_CAMCC_BASE             0x0ADE0000ULL
#define LIUQIN_CAM_CAMCC_SIZE             0x00020000ULL

#define LIUQIN_CAM_RESERVED_MEM_BASE      0x9F500000ULL
#define LIUQIN_CAM_APPS_SMMU_SID          0x0800u
#define LIUQIN_CAM_APPS_SMMU_MASK         0x0460u

#define LIUQIN_CAM_QTIMER_FREQ_HZ         19200000ULL
#define LIUQIN_CAM_CSIPHY_TIMER_CLK_HZ    400000000u
#define LIUQIN_CAM_CCI_SRC_CLK_HZ         37500000u
#define LIUQIN_CAM_CAMNOC_AXI_HZ          300000000u

/* Verified Rear S5KJN1 board wiring (sm8475-xiaomi-liuqin.dts) */
#define LIUQIN_REAR_S5KJN1_CCI_INDEX      0u
#define LIUQIN_REAR_S5KJN1_CCI_MASTER     1u
#define LIUQIN_REAR_S5KJN1_I2C_ADDR       0x10u
#define LIUQIN_REAR_S5KJN1_CSIPHY_ID      3u
#define LIUQIN_REAR_S5KJN1_MCLK_INDEX     2u
#define LIUQIN_REAR_S5KJN1_MCLK_GPIO      102u
#define LIUQIN_REAR_S5KJN1_MCLK_HZ        19200000u
#define LIUQIN_REAR_S5KJN1_RESET_GPIO     126u
#define LIUQIN_REAR_S5KJN1_AVDD_GPIO      52u
#define LIUQIN_REAR_S5KJN1_DVDD_GPIO      85u
#define LIUQIN_REAR_S5KJN1_ROTATION_DEG   180u
#define LIUQIN_REAR_S5KJN1_LINK_FREQ_HZ   700000000ULL

/* Front IMX596 placeholder wiring (gated awaiting on-device camera DT dump) */
#define LIUQIN_FRONT_IMX596_CCI_INDEX_PLACEHOLDER   1u
#define LIUQIN_FRONT_IMX596_CCI_MASTER_PLACEHOLDER  1u
#define LIUQIN_FRONT_IMX596_I2C_ADDR_PLACEHOLDER    0x10u /* Sony alt: 0x1A */
#define LIUQIN_FRONT_IMX596_CSIPHY_ID_PLACEHOLDER   2u
#define LIUQIN_FRONT_IMX596_MCLK_INDEX_PLACEHOLDER  3u
#define LIUQIN_FRONT_IMX596_MCLK_HZ_PLACEHOLDER     19200000u
#define LIUQIN_FRONT_IMX596_ROTATION_DEG            0u    /* Landscape FaceTime bezel */

/* Sentinel for unverified board GPIOs awaiting on-device DT dump */
#define LIUQIN_CAM_GPIO_UNVERIFIED        0xFFFFu

/* =========================================================================
 * Qualcomm CCI v2 MMIO Register Layout (drivers/i2c/busses/i2c-qcom-cci.c)
 * ========================================================================= */

#define LIUQIN_CCI_HW_VERSION                   0x0000u
#define LIUQIN_CCI_RESET_CMD                    0x0004u
#define LIUQIN_CCI_RESET_CMD_MASK               0x0F73F3F7u
#define LIUQIN_CCI_RESET_CMD_M0_MASK            0x000003F1u
#define LIUQIN_CCI_RESET_CMD_M1_MASK            0x0003F001u
#define LIUQIN_CCI_QUEUE_START                  0x0008u
#define LIUQIN_CCI_HALT_REQ                     0x0034u
#define LIUQIN_CCI_HALT_REQ_I2C_M0_Q0Q1         (1u << 0)
#define LIUQIN_CCI_HALT_REQ_I2C_M1_Q0Q1         (1u << 1)

#define LIUQIN_CCI_I2C_Mm_SCL_CTL(m)            (0x0100u + 0x0100u * (uint32_t)(m))
#define LIUQIN_CCI_I2C_Mm_SDA_CTL_0(m)          (0x0104u + 0x0100u * (uint32_t)(m))
#define LIUQIN_CCI_I2C_Mm_SDA_CTL_1(m)          (0x0108u + 0x0100u * (uint32_t)(m))
#define LIUQIN_CCI_I2C_Mm_SDA_CTL_2(m)          (0x010Cu + 0x0100u * (uint32_t)(m))
#define LIUQIN_CCI_I2C_Mm_MISC_CTL(m)           (0x0110u + 0x0100u * (uint32_t)(m))
#define LIUQIN_CCI_I2C_Mm_READ_DATA(m)          (0x0118u + 0x0100u * (uint32_t)(m))
#define LIUQIN_CCI_I2C_Mm_READ_BUF_LEVEL(m)     (0x011Cu + 0x0100u * (uint32_t)(m))

#define LIUQIN_CCI_I2C_Mm_Qn_EXEC_WORD_CNT(m, n) \
    (0x0300u + 0x0200u * (uint32_t)(m) + 0x0100u * (uint32_t)(n))
#define LIUQIN_CCI_I2C_Mm_Qn_CUR_WORD_CNT(m, n) \
    (0x0304u + 0x0200u * (uint32_t)(m) + 0x0100u * (uint32_t)(n))
#define LIUQIN_CCI_I2C_Mm_Qn_CUR_CMD(m, n) \
    (0x0308u + 0x0200u * (uint32_t)(m) + 0x0100u * (uint32_t)(n))
#define LIUQIN_CCI_I2C_Mm_Qn_REPORT_STATUS(m, n) \
    (0x030Cu + 0x0200u * (uint32_t)(m) + 0x0100u * (uint32_t)(n))
#define LIUQIN_CCI_I2C_Mm_Qn_LOAD_DATA(m, n) \
    (0x0310u + 0x0200u * (uint32_t)(m) + 0x0100u * (uint32_t)(n))

#define LIUQIN_CCI_IRQ_GLOBAL_CLEAR_CMD         0x0C00u
#define LIUQIN_CCI_IRQ_MASK_0                   0x0C04u
#define LIUQIN_CCI_IRQ_CLEAR_0                  0x0C08u
#define LIUQIN_CCI_IRQ_STATUS_0                 0x0C0Cu

#define LIUQIN_CCI_IRQ_M0_RD_DONE               (1u << 0)
#define LIUQIN_CCI_IRQ_M0_Q0_REPORT             (1u << 4)
#define LIUQIN_CCI_IRQ_M0_Q1_REPORT             (1u << 8)
#define LIUQIN_CCI_IRQ_M1_RD_DONE               (1u << 12)
#define LIUQIN_CCI_IRQ_M1_Q0_REPORT             (1u << 16)
#define LIUQIN_CCI_IRQ_M1_Q1_REPORT             (1u << 20)
#define LIUQIN_CCI_IRQ_RST_DONE_ACK             (1u << 24)
#define LIUQIN_CCI_IRQ_M0_Q0Q1_HALT_ACK         (1u << 25)
#define LIUQIN_CCI_IRQ_M1_Q0Q1_HALT_ACK         (1u << 26)
#define LIUQIN_CCI_IRQ_M0_Q0_NACK_ERR           (1u << 27)
#define LIUQIN_CCI_IRQ_M0_Q1_NACK_ERR           (1u << 28)
#define LIUQIN_CCI_IRQ_M1_Q0_NACK_ERR           (1u << 29)
#define LIUQIN_CCI_IRQ_M1_Q1_NACK_ERR           (1u << 30)
#define LIUQIN_CCI_IRQ_M0_ERROR                 0x18000EE6u
#define LIUQIN_CCI_IRQ_M1_ERROR                 0x60EE6000u

/* CCI v2 FIFO opcodes */
#define LIUQIN_CCI_OP_SET_PARAM                 1u
#define LIUQIN_CCI_OP_REPORT                    8u
#define LIUQIN_CCI_OP_WRITE                     9u
#define LIUQIN_CCI_OP_READ                      10u
#define LIUQIN_CCI_REPORT_IRQ_EN                (1u << 8)

#define LIUQIN_CCI_NUM_CONTROLLERS              2u
#define LIUQIN_CCI_NUM_MASTERS                  2u
#define LIUQIN_CCI_NUM_QUEUES                   2u
#define LIUQIN_CCI_QUEUE0_SIZE                  64u
#define LIUQIN_CCI_QUEUE1_SIZE                  16u
#define LIUQIN_CCI_MAX_WRITE_LEN                11u
#define LIUQIN_CCI_MAX_READ_LEN                 12u

/* =========================================================================
 * SM8475 CAMSS CSIPHY v2.1.3 / CSID 680 / VFE 680 MMIO Register Layout
 * ========================================================================= */

/* CSIPHY 3PH v2.1.3 (SM8450/SM8475 common block offset = 0x1000) */
#define LIUQIN_CSIPHY_CMN_OFFSET                0x1000u
#define LIUQIN_CSIPHY_CMN_CTRL(n)               (LIUQIN_CSIPHY_CMN_OFFSET + 4u * (uint32_t)(n))
#define LIUQIN_CSIPHY_CMN_STATUS(n)             (LIUQIN_CSIPHY_CMN_OFFSET + 0x00B0u + 4u * (uint32_t)(n))
#define LIUQIN_CSIPHY_CTRL5_CLK_ENABLE          (1u << 7)
#define LIUQIN_CSIPHY_CTRL6_COMMON_PWRDN_B      (1u << 0)
#define LIUQIN_CSIPHY_CTRL6_SHOW_REV_ID         (1u << 1)
#define LIUQIN_CSIPHY_LN0_SETTLE_REG            0x0008u
#define LIUQIN_CSIPHY_LN1_SETTLE_REG            0x0408u
#define LIUQIN_CSIPHY_LN2_SETTLE_REG            0x0808u
#define LIUQIN_CSIPHY_LN3_SETTLE_REG            0x0C08u
#define LIUQIN_CSIPHY_CLK_SETTLE_REG            0x0E08u

/* CSID Wrapper (0x0ACB6000) */
#define LIUQIN_CSID_TOP_IO_PATH_CFG0(id)        (0x0004u * (uint32_t)(id))
#define LIUQIN_CSID_TOP_IO_INTERNAL_CSID        (1u << 0)
#define LIUQIN_CSID_TOP_IO_OUTPUT_IFE_EN        (1u << 8)

/* CSID 680 (0x0ACB7000) */
#define LIUQIN_CSID_RESET_CFG                   0x000Cu
#define LIUQIN_CSID_RESET_CFG_MODE_IMMEDIATE    (1u << 0)
#define LIUQIN_CSID_RESET_CFG_LOC_COMPLETE      (1u << 4)
#define LIUQIN_CSID_RESET_CMD                   0x0010u
#define LIUQIN_CSID_RESET_CMD_HW_RESET          (1u << 0)
#define LIUQIN_CSID_RESET_CMD_SW_RESET          (1u << 1)
#define LIUQIN_CSID_IRQ_CMD                     0x0014u
#define LIUQIN_CSID_IRQ_CMD_CLEAR               (1u << 0)
#define LIUQIN_CSID_REG_UPDATE_CMD              0x0018u
#define LIUQIN_CSID_TOP_IRQ_STATUS              0x007Cu
#define LIUQIN_CSID_TOP_IRQ_MASK                0x0080u
#define LIUQIN_CSID_TOP_IRQ_CLEAR               0x0084u
#define LIUQIN_CSID_TOP_IRQ_RESET               (1u << 0)
#define LIUQIN_CSID_BUF_DONE_IRQ_STATUS         0x008Cu
#define LIUQIN_CSID_BUF_DONE_IRQ_MASK           0x0090u
#define LIUQIN_CSID_BUF_DONE_IRQ_CLEAR          0x0094u
#define LIUQIN_CSID_BUF_DONE_RDI_OFFSET         14u
#define LIUQIN_CSID_CSI2_RX_IRQ_STATUS          0x009Cu
#define LIUQIN_CSID_CSI2_RX_IRQ_CLEAR           0x00A4u
#define LIUQIN_CSID_RDIN_IRQ_STATUS(r)          (0x00ECu + 0x0010u * (uint32_t)(r))
#define LIUQIN_CSID_RDIN_IRQ_MASK(r)            (0x00F0u + 0x0010u * (uint32_t)(r))
#define LIUQIN_CSID_RDIN_IRQ_CLEAR(r)           (0x00F4u + 0x0010u * (uint32_t)(r))
#define LIUQIN_CSID_RDIN_RUP_DONE               (1u << 23)
#define LIUQIN_CSID_CSI2_RX_CFG0                0x0200u
#define LIUQIN_CSID_CSI2_RX_CFG1                0x0204u
#define LIUQIN_CSID_RX_CFG1_ECC_EN              (1u << 0)
#define LIUQIN_CSID_RDI_CFG0(r)                 (0x0500u + 0x0100u * (uint32_t)(r))
#define LIUQIN_CSID_RDI_CFG0_ENABLE             (1u << 31)
#define LIUQIN_CSID_RDI_CTRL(r)                 (0x0504u + 0x0100u * (uint32_t)(r))
#define LIUQIN_CSID_RDI_CTRL_HALT               0u
#define LIUQIN_CSID_RDI_CTRL_RESUME             1u
#define LIUQIN_CSID_RDI_CFG1(r)                 (0x0510u + 0x0100u * (uint32_t)(r))
#define LIUQIN_CSID_RDI_CFG1_DEFAULT_MIPI       0x000081F5u /* STB|BYTE_CNTR|TS|DROP|CROP|MIPI */
#define LIUQIN_CSID_RDI_FRM_DROP_PERIOD(r)      (0x0544u + 0x0100u * (uint32_t)(r))
#define LIUQIN_CSID_RDI_IRQ_SUBSAMPLE_PAT(r)    (0x0548u + 0x0100u * (uint32_t)(r))
#define LIUQIN_CSID_RDI_IRQ_SUBSAMPLE_PER(r)    (0x054Cu + 0x0100u * (uint32_t)(r))

/* MIPI CSI-2 Data Types & CSID Decode Format */
#define LIUQIN_MIPI_CSI2_DT_YUV420_8BIT         0x18u
#define LIUQIN_MIPI_CSI2_DT_RAW10               0x2Bu
#define LIUQIN_CSID_DECODE_PAYLOAD_ONLY         0x0Fu

/* VFE 680 Full IFE0 (0x0AC62000; camss-vfe-680.c) */
#define LIUQIN_VFE_TOP_IRQn_MASK(n)             (0x0034u + 4u * (uint32_t)(n))
#define LIUQIN_VFE_TOP_IRQn_CLEAR(n)            (0x003Cu + 4u * (uint32_t)(n))
#define LIUQIN_VFE_TOP_IRQn_STATUS(n)           (0x0044u + 4u * (uint32_t)(n))
#define LIUQIN_VFE_TOP_IRQ_CMD                  0x0030u
#define LIUQIN_VFE_BUS_IRQn_MASK(n)             (0x0C18u + 4u * (uint32_t)(n))
#define LIUQIN_VFE_BUS_IRQn_CLEAR(n)            (0x0C20u + 4u * (uint32_t)(n))
#define LIUQIN_VFE_BUS_IRQn_STATUS(n)           (0x0C28u + 4u * (uint32_t)(n))
#define LIUQIN_VFE_BUS_IRQ_GLOBAL_CLEAR         0x0C30u
#define LIUQIN_VFE_BUS_WRITE_CLIENT_CFG(c)      (0x0E00u + 0x0100u * (uint32_t)(c))
#define LIUQIN_VFE_BUS_WRITE_CLIENT_CFG_EN      (1u << 0)
#define LIUQIN_VFE_BUS_IMAGE_ADDR(c)            (0x0E04u + 0x0100u * (uint32_t)(c))
#define LIUQIN_VFE_BUS_FRAME_INCR(c)            (0x0E08u + 0x0100u * (uint32_t)(c))
#define LIUQIN_VFE_BUS_IMAGE_CFG0(c)            (0x0E0Cu + 0x0100u * (uint32_t)(c))
#define LIUQIN_VFE_BUS_IMAGE_CFG1(c)            (0x0E10u + 0x0100u * (uint32_t)(c))
#define LIUQIN_VFE_BUS_IMAGE_CFG2(c)            (0x0E14u + 0x0100u * (uint32_t)(c))
#define LIUQIN_VFE_BUS_PACKER_CFG(c)            (0x0E18u + 0x0100u * (uint32_t)(c))
#define LIUQIN_VFE_BUS_IRQ_SUBSAMPLE_PER(c)     (0x0E30u + 0x0100u * (uint32_t)(c))
#define LIUQIN_VFE_BUS_IRQ_SUBSAMPLE_PAT(c)     (0x0E34u + 0x0100u * (uint32_t)(c))
#define LIUQIN_VFE_BUS_FRAMEDROP_PER(c)         (0x0E38u + 0x0100u * (uint32_t)(c))
#define LIUQIN_VFE_BUS_FRAMEDROP_PAT(c)         (0x0E3Cu + 0x0100u * (uint32_t)(c))
#define LIUQIN_VFE_BUS_MMU_PREFETCH_CFG(c)      (0x0E60u + 0x0100u * (uint32_t)(c))
#define LIUQIN_VFE_BUS_MMU_PREFETCH_CFG_EN      (1u << 0)
#define LIUQIN_VFE_BUS_MMU_PREFETCH_MAX_OFF(c)  (0x0E64u + 0x0100u * (uint32_t)(c))
#define LIUQIN_VFE_BUS_ADDR_STATUS0(c)          (0x0E70u + 0x0100u * (uint32_t)(c))

/* IFE0 Write Master IDs (camss-vfe-680.c:64-90) */
#define LIUQIN_VFE_WM_VIDEO_FULL_Y              0u
#define LIUQIN_VFE_WM_VIDEO_FULL_C              1u
#define LIUQIN_VFE_WM_RDI_BASE                  24u /* RDI0=24, RDI1=25, RDI2=26 */

/* =========================================================================
 * Sensor Register Maps (Samsung S5KJN1 & Sony IMX596)
 * ========================================================================= */

/* Rear Samsung S5KJN1 (50MP ISOCELL; drivers/media/i2c/s5kjn1.c) */
#define LIUQIN_S5KJN1_REG_CHIP_ID               0x0000u
#define LIUQIN_S5KJN1_CHIP_ID                   0x38E1u /* Verified s5kjn1.c:24 (S5K38E1) */
#define LIUQIN_S5KJN1_REG_CTRL_MODE             0x0100u
#define LIUQIN_S5KJN1_MODE_STANDBY              0x00u
#define LIUQIN_S5KJN1_MODE_STREAMING            0x01u
#define LIUQIN_S5KJN1_REG_ORIENTATION           0x0101u
#define LIUQIN_S5KJN1_ORIENT_HMIRROR            (1u << 0)
#define LIUQIN_S5KJN1_ORIENT_VFLIP              (1u << 1)
#define LIUQIN_S5KJN1_REG_EXPOSURE              0x0202u
#define LIUQIN_S5KJN1_EXPOSURE_MIN              8u
#define LIUQIN_S5KJN1_REG_AGAIN                 0x0204u
#define LIUQIN_S5KJN1_AGAIN_MIN                 1u      /* 1x -> reg 0x0020 (val << 5) */
#define LIUQIN_S5KJN1_AGAIN_MAX                 64u     /* 64x -> reg 0x0800 */
#define LIUQIN_S5KJN1_AGAIN_DEFAULT             6u
#define LIUQIN_S5KJN1_AGAIN_SHIFT               5u
#define LIUQIN_S5KJN1_REG_VTS                   0x0340u
#define LIUQIN_S5KJN1_REG_HTS                   0x0342u
#define LIUQIN_S5KJN1_REG_X_ADDR_START          0x0344u
#define LIUQIN_S5KJN1_REG_Y_ADDR_START          0x0346u
#define LIUQIN_S5KJN1_REG_X_ADDR_END            0x0348u
#define LIUQIN_S5KJN1_REG_Y_ADDR_END            0x034Au
#define LIUQIN_S5KJN1_REG_X_OUTPUT_SIZE         0x034Cu
#define LIUQIN_S5KJN1_REG_Y_OUTPUT_SIZE         0x034Eu
#define LIUQIN_S5KJN1_REG_TEST_PATTERN          0x0600u
#define LIUQIN_S5KJN1_REG_PAGE_SELECT           0x6028u
#define LIUQIN_S5KJN1_REG_SW_RESET_TRIG         0x6010u
#define LIUQIN_S5KJN1_REG_MCU_BOOT              0x6226u

/* Front Sony IMX596 (20MP Landscape FaceTime/Zoom; Sony MIPI CCS / Exmor RS) */
#define LIUQIN_IMX596_REG_CHIP_ID               0x0016u
#define LIUQIN_IMX596_CHIP_ID                   0x0596u
#define LIUQIN_IMX596_REG_CTRL_MODE             0x0100u
#define LIUQIN_IMX596_MODE_STANDBY              0x00u
#define LIUQIN_IMX596_MODE_STREAMING            0x01u
#define LIUQIN_IMX596_REG_ORIENTATION           0x0101u
#define LIUQIN_IMX596_ORIENT_HMIRROR            (1u << 0)
#define LIUQIN_IMX596_ORIENT_VFLIP              (1u << 1)
#define LIUQIN_IMX596_REG_GROUP_HOLD            0x0104u
#define LIUQIN_IMX596_REG_EXPOSURE              0x0202u
#define LIUQIN_IMX596_EXPOSURE_MIN              4u
#define LIUQIN_IMX596_REG_AGAIN                 0x0204u
#define LIUQIN_IMX596_AGAIN_CODE_MIN            0u      /* 1.0x: 1024 / (1024 - 0) */
#define LIUQIN_IMX596_AGAIN_CODE_MAX            960u    /* 16.0x: 1024 / (1024 - 960) */
#define LIUQIN_IMX596_AGAIN_CODE_DEFAULT        128u
#define LIUQIN_IMX596_REG_VTS                   0x0340u
#define LIUQIN_IMX596_REG_HTS                   0x0342u
#define LIUQIN_IMX596_REG_X_ADDR_START          0x0344u
#define LIUQIN_IMX596_REG_Y_ADDR_START          0x0346u
#define LIUQIN_IMX596_REG_X_ADDR_END            0x0348u
#define LIUQIN_IMX596_REG_Y_ADDR_END            0x034Au
#define LIUQIN_IMX596_REG_X_OUTPUT_SIZE         0x034Cu
#define LIUQIN_IMX596_REG_Y_OUTPUT_SIZE         0x034Eu
#define LIUQIN_IMX596_REG_TEST_PATTERN          0x0600u

/* =========================================================================
 * Constants, Error Codes, and Enumerations
 * ========================================================================= */

#define LIUQIN_CAM_IOVA_ALIGN_BYTES             4096ULL
#define LIUQIN_CAM_IOVA_MAX_32BIT               0xFFFFFFFFULL
#define LIUQIN_CAM_RING_MAX_SLOTS               8u
#define LIUQIN_CAM_MAX_MODES                    4u
#define LIUQIN_CAM_LINK_FREQ_MIN_HZ             80000000ULL
#define LIUQIN_CAM_LINK_FREQ_MAX_HZ             1250000000ULL

#define LIUQIN_CAM_BOARD_FLAG_DT_VERIFIED       (1u << 0)
#define LIUQIN_CAM_BOARD_FLAG_AWAITING_DT_DUMP  (1u << 1)
#define LIUQIN_CAM_BOARD_FLAG_FRONT_LANDSCAPE   (1u << 2)

typedef enum LiuqinCamStatus {
    LIUQIN_CAM_OK                 =  0,
    LIUQIN_CAM_ERR_NULL           = -1,
    LIUQIN_CAM_ERR_INVAL          = -2,
    LIUQIN_CAM_ERR_UNINIT         = -3,
    LIUQIN_CAM_ERR_TIMEOUT        = -4,
    LIUQIN_CAM_ERR_NACK           = -5,
    LIUQIN_CAM_ERR_BUS            = -6,
    LIUQIN_CAM_ERR_CHIP_ID        = -7,
    LIUQIN_CAM_ERR_STATE          = -8,
    LIUQIN_CAM_ERR_ALIGN          = -9,
    LIUQIN_CAM_ERR_BOUNDS         = -10,
    LIUQIN_CAM_ERR_RING_FULL      = -11,
    LIUQIN_CAM_ERR_RING_EMPTY     = -12,
    LIUQIN_CAM_ERR_NO_BUFFERS     = -13,
    LIUQIN_CAM_ERR_BANDWIDTH      = -14,
    LIUQIN_CAM_ERR_DT_UNVERIFIED  = -15,
    LIUQIN_CAM_ERR_POWER          = -16,
} LiuqinCamStatus;

typedef enum LiuqinCamSensorSlot {
    LIUQIN_CAM_SLOT_REAR_S5KJN1   = 0,
    LIUQIN_CAM_SLOT_FRONT_IMX596  = 1,
    LIUQIN_CAM_SLOT_COUNT         = 2,
} LiuqinCamSensorSlot;

typedef enum LiuqinCamFacing {
    LIUQIN_CAM_FACING_FRONT       = 0,
    LIUQIN_CAM_FACING_BACK        = 1,
} LiuqinCamFacing;

typedef enum LiuqinCciSpeedMode {
    LIUQIN_CCI_SPEED_STANDARD_100K  = 0,
    LIUQIN_CCI_SPEED_FAST_400K      = 1,
    LIUQIN_CCI_SPEED_FAST_PLUS_1M   = 2,
} LiuqinCciSpeedMode;

typedef enum LiuqinCamPixelFormat {
    LIUQIN_CAM_PIXFMT_RAW10_PACKED  = 0,
    LIUQIN_CAM_PIXFMT_NV12          = 1,
} LiuqinCamPixelFormat;

typedef enum LiuqinCamBayerOrder {
    LIUQIN_CAM_BAYER_GRBG         = 0,
    LIUQIN_CAM_BAYER_RGGB         = 1,
    LIUQIN_CAM_BAYER_BGGR         = 2,
    LIUQIN_CAM_BAYER_GBRG         = 3,
} LiuqinCamBayerOrder;

typedef enum LiuqinCamExposureMode {
    LIUQIN_CAM_AE_MANUAL          = 0,
    LIUQIN_CAM_AE_AUTO            = 1,
} LiuqinCamExposureMode;

typedef enum LiuqinCamRingSlotState {
    LIUQIN_CAM_SLOT_FREE          = 0,
    LIUQIN_CAM_SLOT_QUEUED        = 1,
    LIUQIN_CAM_SLOT_READY         = 2,
} LiuqinCamRingSlotState;

/* =========================================================================
 * Injected Hardware Callback Interfaces (Zero Global State / Host-Testable)
 * ========================================================================= */

typedef uint32_t (*LiuqinCamMmioRead32Fn)(void *ctx, uint32_t offset);
typedef void     (*LiuqinCamMmioWrite32Fn)(void *ctx, uint32_t offset, uint32_t value);
typedef void     (*LiuqinCamDelayUsFn)(void *ctx, uint32_t usec);

typedef struct LiuqinCamMmioOps {
    LiuqinCamMmioRead32Fn   read32;
    LiuqinCamMmioWrite32Fn  write32;
    LiuqinCamDelayUsFn      delay_us;
    void                   *ctx;
} LiuqinCamMmioOps;

typedef int (*LiuqinCamSetRailsFn)(void *ctx, LiuqinCamSensorSlot slot, bool enable);
typedef int (*LiuqinCamSetMclkFn)(void *ctx, LiuqinCamSensorSlot slot, bool enable, uint32_t rate_hz);
typedef int (*LiuqinCamSetResetFn)(void *ctx, LiuqinCamSensorSlot slot, bool assert_reset);
typedef uint64_t (*LiuqinCamReadQtimerFn)(void *ctx);

typedef struct LiuqinCamPlatformOps {
    LiuqinCamSetRailsFn    set_rails;
    LiuqinCamSetMclkFn     set_mclk;
    LiuqinCamSetResetFn    set_reset;
    LiuqinCamReadQtimerFn  read_qtimer;
    void                  *ctx;
} LiuqinCamPlatformOps;

/* =========================================================================
 * Board Configuration, Modes, Layout, and Telemetry Structures
 * ========================================================================= */

typedef struct LiuqinCamBoardConfig {
    LiuqinCamSensorSlot slot;
    LiuqinCamFacing     facing;
    uint32_t            board_flags;
    uint8_t             cci_index;      /* 0 = CCI0 (0x0AC15000), 1 = CCI1 (0x0AC16000) */
    uint8_t             cci_master;     /* 0 or 1 */
    uint8_t             i2c_addr7;      /* 7-bit I2C slave address */
    uint8_t             csiphy_id;      /* 0..3 */
    uint8_t             csid_id;        /* 0 */
    uint8_t             vfe_id;         /* 0 */
    uint8_t             rdi_channel;    /* 0..2 */
    uint8_t             csi_lanes;      /* 4 */
    uint8_t             clock_lane;     /* 7 on SM8475 CSIPHY */
    uint16_t            lane_assign;    /* 0x3210 */
    uint8_t             mclk_index;     /* CAM_CC_MCLK* */
    uint16_t            mclk_gpio;      /* TLMM GPIO or LIUQIN_CAM_GPIO_UNVERIFIED */
    uint32_t            mclk_hz;
    uint16_t            reset_gpio;     /* Active-low TLMM GPIO or UNVERIFIED */
    uint16_t            avdd_gpio;
    uint16_t            dvdd_gpio;
    uint16_t            rotation_deg;
    uint16_t            chip_id_reg;
    uint16_t            expected_chip_id;
} LiuqinCamBoardConfig;

typedef struct LiuqinCamSensorMode {
    uint8_t   mode_index;
    uint16_t  width;
    uint16_t  height;
    uint16_t  fps;
    uint16_t  hts;
    uint16_t  vts;
    uint16_t  default_exposure;
    uint16_t  exposure_margin;
    uint16_t  x_start;
    uint16_t  y_start;
    uint16_t  x_end;
    uint16_t  y_end;
    uint8_t   csi_lanes;
    uint64_t  link_freq_hz;
} LiuqinCamSensorMode;

typedef struct LiuqinCamFrameLayout {
    LiuqinCamPixelFormat pixfmt;
    uint16_t             width;
    uint16_t             height;
    uint32_t             stride0;
    uint32_t             plane0_bytes;
    uint32_t             stride1;
    uint32_t             plane1_bytes;
    uint32_t             uv_offset;
    uint32_t             total_bytes;
} LiuqinCamFrameLayout;

typedef struct LiuqinCamFrameMeta {
    uint64_t             iova;
    uint64_t             uv_iova;
    uint32_t             size_bytes;
    uint64_t             frame_seq;
    uint64_t             qtimer_ticks;
    uint64_t             timestamp_ns;
    uint16_t             width;
    uint16_t             height;
    LiuqinCamPixelFormat pixfmt;
} LiuqinCamFrameMeta;

typedef struct LiuqinCamCapabilities {
    LiuqinCamSensorSlot slot;
    LiuqinCamFacing     facing;
    uint16_t            expected_chip_id;
    uint16_t            rotation_deg;
    bool                dt_verified;
    bool                landscape_native;
    bool                supports_raw10;
    bool                supports_nv12;
    uint8_t             csi_lanes;
    uint8_t             mode_count;
    LiuqinCamSensorMode modes[LIUQIN_CAM_MAX_MODES];
} LiuqinCamCapabilities;

/* =========================================================================
 * Stateful Subsystems (Caller-Owned, Zero Static Allocation)
 * ========================================================================= */

typedef struct LiuqinCciController {
    uint8_t            cci_index;
    bool               initialized;
    uint32_t           hw_version;
    LiuqinCciSpeedMode master_speed[LIUQIN_CCI_NUM_MASTERS];
    uint32_t           poll_limit;
    uint32_t           poll_delay_us;
    uint32_t           tx_count;
    uint32_t           rx_count;
    uint32_t           nack_count;
    uint32_t           bus_error_count;
    uint32_t           reset_count;
    LiuqinCamMmioOps   mmio;
} LiuqinCciController;

typedef struct LiuqinCamRingSlot {
    uint64_t              iova;
    uint64_t              uv_iova;
    uint32_t              size_bytes;
    uint64_t              frame_seq;
    uint64_t              qtimer_ticks;
    uint64_t              timestamp_ns;
    LiuqinCamRingSlotState state;
} LiuqinCamRingSlot;

typedef struct LiuqinCamCaptureRing {
    uint8_t           capacity;
    uint8_t           head;         /* Oldest completed frame for consumer dequeue */
    uint8_t           hw_cursor;    /* Next queued slot armed into VFE DMA */
    uint8_t           tail;         /* Next free slot for producer queue */
    uint8_t           queued_count; /* Waiting for hardware capture */
    uint8_t           ready_count;  /* Completed, awaiting dequeue */
    uint64_t          max_iova;
    uint64_t          next_frame_seq;
    uint64_t          frames_captured;
    uint64_t          frames_dropped;
    uint64_t          ring_overflows;
    LiuqinCamRingSlot slots[LIUQIN_CAM_RING_MAX_SLOTS];
} LiuqinCamCaptureRing;

typedef struct LiuqinCamPipeline {
    bool                  initialized;
    bool                  probed;
    bool                  powered;
    bool                  mclk_enabled;
    bool                  rails_enabled;
    bool                  reset_asserted;
    bool                  streaming;
    bool                  dma_enabled;
    bool                  privacy_led_on;
    uint32_t              active_clients;
    uint16_t              detected_chip_id;
    uint8_t               active_mode_index;
    LiuqinCamPixelFormat  active_pixfmt;
    LiuqinCamBayerOrder   bayer_order;
    bool                  hmirror;
    bool                  vflip;
    LiuqinCamExposureMode ae_mode;
    uint32_t              exposure_lines;
    uint32_t              analog_gain;
    uint8_t               last_settle_cnt;
    uint32_t              privacy_shutdowns;
    uint32_t              rx_errors;

    LiuqinCamBoardConfig  board;
    LiuqinCamFrameLayout  layout;
    LiuqinCamCaptureRing  ring;

    LiuqinCciController  *cci;
    LiuqinCamMmioOps      csiphy_mmio;
    LiuqinCamMmioOps      csid_wrapper_mmio;
    LiuqinCamMmioOps      csid_mmio;
    LiuqinCamMmioOps      vfe_mmio;
    LiuqinCamPlatformOps  plat;
} LiuqinCamPipeline;

typedef struct LiuqinCamSnapshot {
    LiuqinCamSensorSlot   slot;
    bool                  initialized;
    bool                  dt_verified;
    bool                  probed;
    uint16_t              detected_chip_id;
    bool                  powered;
    bool                  mclk_enabled;
    bool                  rails_enabled;
    bool                  reset_asserted;
    bool                  streaming;
    bool                  dma_enabled;
    bool                  privacy_led_on;
    bool                  privacy_quiesced;
    uint32_t              active_clients;
    uint8_t               mode_index;
    uint16_t              width;
    uint16_t              height;
    uint16_t              fps;
    LiuqinCamPixelFormat  pixfmt;
    LiuqinCamBayerOrder   bayer_order;
    bool                  hmirror;
    bool                  vflip;
    LiuqinCamExposureMode ae_mode;
    uint32_t              exposure_lines;
    uint32_t              analog_gain;
    uint8_t               settle_cnt;
    uint8_t               ring_queued;
    uint8_t               ring_ready;
    uint64_t              frames_captured;
    uint64_t              frames_dropped;
    uint64_t              ring_overflows;
    uint32_t              privacy_shutdowns;
    uint32_t              cci_nacks;
    uint32_t              cci_resets;
} LiuqinCamSnapshot;

/* =========================================================================
 * Public API: Board Defaults, Capabilities, Layout & QTimer Helpers
 * ========================================================================= */

int liuqin_cam_default_board_config(LiuqinCamSensorSlot slot, LiuqinCamBoardConfig *out);
int liuqin_cam_get_capabilities(LiuqinCamSensorSlot slot,
                                const LiuqinCamBoardConfig *board_override,
                                LiuqinCamCapabilities *out);
const LiuqinCamSensorMode *liuqin_cam_get_mode(LiuqinCamSensorSlot slot, uint8_t mode_index);
uint8_t liuqin_cam_get_mode_count(LiuqinCamSensorSlot slot);

int liuqin_cam_calc_frame_layout(uint16_t width, uint16_t height,
                                 LiuqinCamPixelFormat pixfmt,
                                 LiuqinCamFrameLayout *out);
int liuqin_cam_validate_csi_link(uint8_t csi_lanes, uint64_t link_freq_hz,
                                 uint16_t width, uint16_t height, uint16_t fps,
                                 uint8_t bits_per_pixel);
uint8_t liuqin_cam_calc_csiphy_settle_cnt(uint64_t link_freq_hz, uint32_t timer_clk_hz);
uint64_t liuqin_cam_qtimer_to_ns(uint64_t qtimer_ticks);

/* =========================================================================
 * Public API: Qualcomm SM8475 CCI v2 I2C Master Engine
 * ========================================================================= */

int liuqin_cci_init(LiuqinCciController *cci,
                    uint8_t cci_index,
                    LiuqinCciSpeedMode m0_speed,
                    LiuqinCciSpeedMode m1_speed,
                    const LiuqinCamMmioOps *mmio);
int liuqin_cci_reset(LiuqinCciController *cci);
int liuqin_cci_write_bytes(LiuqinCciController *cci, uint8_t master, uint8_t addr7,
                           const uint8_t *buf, uint16_t len);
int liuqin_cci_read_bytes(LiuqinCciController *cci, uint8_t master, uint8_t addr7,
                          uint8_t *buf, uint16_t len);
int liuqin_cci_write_reg8(LiuqinCciController *cci, uint8_t master, uint8_t addr7,
                          uint16_t reg16, uint8_t val8);
int liuqin_cci_write_reg16(LiuqinCciController *cci, uint8_t master, uint8_t addr7,
                           uint16_t reg16, uint16_t val16);
int liuqin_cci_read_reg8(LiuqinCciController *cci, uint8_t master, uint8_t addr7,
                         uint16_t reg16, uint8_t *out_val8);
int liuqin_cci_read_reg16(LiuqinCciController *cci, uint8_t master, uint8_t addr7,
                          uint16_t reg16, uint16_t *out_val16);

/* =========================================================================
 * Public API: Pipeline Lifecycle, Sensor Controls, Capture Ring & Privacy
 * ========================================================================= */

int liuqin_cam_pipeline_init(LiuqinCamPipeline *pipe,
                             LiuqinCamSensorSlot slot,
                             LiuqinCciController *cci,
                             const LiuqinCamMmioOps *csiphy_mmio,
                             const LiuqinCamMmioOps *csid_wrapper_mmio,
                             const LiuqinCamMmioOps *csid_mmio,
                             const LiuqinCamMmioOps *vfe_mmio,
                             const LiuqinCamPlatformOps *plat);

int liuqin_cam_apply_board_override(LiuqinCamPipeline *pipe,
                                    const LiuqinCamBoardConfig *cfg);

int liuqin_cam_probe_sensor(LiuqinCamPipeline *pipe, uint16_t *out_chip_id);

int liuqin_cam_client_open(LiuqinCamPipeline *pipe);
int liuqin_cam_client_close(LiuqinCamPipeline *pipe);

int liuqin_cam_set_mode(LiuqinCamPipeline *pipe,
                        uint8_t mode_index,
                        LiuqinCamPixelFormat pixfmt);
int liuqin_cam_set_orientation(LiuqinCamPipeline *pipe, bool hmirror, bool vflip);
int liuqin_cam_set_exposure_gain(LiuqinCamPipeline *pipe,
                                 LiuqinCamExposureMode ae_mode,
                                 uint32_t exposure_lines,
                                 uint32_t analog_gain);
int liuqin_cam_ae_step(LiuqinCamPipeline *pipe,
                       uint8_t measured_luma,
                       uint8_t target_luma);

int liuqin_cam_ring_queue_buffer(LiuqinCamPipeline *pipe,
                                 uint64_t iova,
                                 uint64_t uv_iova,
                                 uint32_t size_bytes);
int liuqin_cam_stream_start(LiuqinCamPipeline *pipe);
int liuqin_cam_stream_stop(LiuqinCamPipeline *pipe);
int liuqin_cam_handle_buf_done_irq(LiuqinCamPipeline *pipe, uint64_t qtimer_ticks);
int liuqin_cam_ring_dequeue_frame(LiuqinCamPipeline *pipe, LiuqinCamFrameMeta *out);

/* Fail-closed hardware privacy kill-switch & invariant check */
int liuqin_cam_emergency_privacy_shutdown(LiuqinCamPipeline *pipe);
bool liuqin_cam_is_privacy_quiesced(const LiuqinCamPipeline *pipe);
void liuqin_cam_snapshot(const LiuqinCamPipeline *pipe, LiuqinCamSnapshot *out);

#ifdef __cplusplus
}
#endif

#endif /* LIUQIN_CAMERA_CAMSS_H */
