/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Qualcomm SM8475 (Xiaomi Pad 6 Pro, liuqin) USB 3.0 + Type-C + DisplayPort Alt Mode
 * Protocol Codec, I2C5 Mux/Repeater Drivers, and DWC3/QMP/MDSS-DP Sequencer.
 *
 * Pure ISO C11, zero dynamic allocation, zero floating point, freestanding-
 * compatible with both Linux host toolchains (-Wall -Wextra -Werror) and
 * Apple arm64e-apple-ios27.0 (-mkernel -Werror).
 *
 * Hardware & wire formats cross-checked against yzddmr6/linux-sm8450-liuqin
 * commit ed0dad5d20d01abae222372e5c9981069311f22f:
 *   - arch/arm64/boot/dts/qcom/sm8475-xiaomi-liuqin.dts & sm8450.dtsi & sm8475.dtsi:
 *       * usb_1 (QSCRATCH):      0x0a6f8800, size 0x0400 (qcom,sm8450-dwc3)
 *       * usb_1_dwc3 (DWC3):     0x0a600000, size 0xcd00, GIC SPI 133, dr_mode="otg",
 *                                role-switch-default-mode="host"
 *       * usb_1_hsphy (eUSB2):   0x088e3000, size 0x0400 (qcom,sm8475-snps-eusb2-phy)
 *       * usb_1_qmpphy (Combo):  0x088e8000, size 0x3000 (qcom,sm8475-qmp-usb3-dp-phy,
 *                                4nm-v1 qcom,phy-version=0x420; COM=+0x0000,
 *                                USB3_SERDES=+0x1000 [0x088e9000], USB3_PCS=+0x1c00,
 *                                DP_SERDES=+0x2000, DP_PHY=+0x2a00)
 *       * mdss_dp0 (DP 1.4):     0x0ae90000 (AHB +0x000, AUX +0x200, LINK +0x400,
 *                                P0 +0x1000, P1 +0x1400, MDSS IRQ 12)
 *       * i2c5 (QUP0 SE5):       0x00994000, size 0x4000, 100 kHz, GIC SPI 606
 *         - typec-mux@42:        fcs,fsa4480 (SBU/AUX & Audio Mux)
 *         - eusb2-repeater@4f:   nxp,eusb2-repeater (vdd18=pm8350_s10, vdd3=pm8350_l2,
 *                                reset-gpios=pm8350c_gpios 7 GPIO_ACTIVE_HIGH,
 *                                qcom,param-override-seq / -host)
 *   - include/linux/soc/qcom/pmic_glink.h:
 *       * PMIC_GLINK_OWNER_BATTMGR=32778, OWNER_USBC=32779, OWNER_USBC_PAN=32780
 *   - drivers/soc/qcom/pmic_glink_altmode.c:
 *       * USBC_SC8180X_NOTIFY_IND=0x13, USBC_CMD_WRITE_REQ=0x15, USBC_NOTIFY_IND=0x16
 *       * ALTMODE_PAN_EN=0x10, ALTMODE_PAN_ACK=0x11, liuqin DP SVID=0xff01
 *       * liuqin orientation encoding: 0=normal, 1=reverse, 2=none (disconnect)
 *   - drivers/usb/typec/ucsi/ucsi_glink.c & ucsi.h:
 *       * UC_UCSI_READ_BUF_REQ=0x11, UC_UCSI_WRITE_BUF_REQ=0x12,
 *         UC_UCSI_USBC_NOTIFY_IND=0x13, UCSI_BUF_SIZE=48
 *   - drivers/usb/typec/mux/fsa4480.c
 *   - drivers/phy/qualcomm/phy-qcom-i2c-eusb2-repeater.c
 *   - drivers/phy/qualcomm/phy-qcom-qmp-combo.c & phy-qcom-qmp-dp-com-v3.h & dp-phy.h
 *   - drivers/usb/dwc3/core.h & dwc3-qcom.c
 *   - drivers/gpu/drm/msm/dp/dp_reg.h & dp_ctrl.c
 */
#ifndef LIUQIN_USB_TYPEC_H
#define LIUQIN_USB_TYPEC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if defined(__has_include)
#if __has_include("GeniI2c.h")
#include "GeniI2c.h"
#else
#include "../../../common/geni/GeniI2c.h"
#endif
#else
#include "GeniI2c.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* =========================================================================
 * Verified SM8475 / Xiaomi Pad 6 Pro (liuqin) MMIO & Bus Map
 * ========================================================================= */

#define LIUQIN_USB1_DWC3_BASE               0x0a600000u
#define LIUQIN_USB1_DWC3_SIZE               0x0000cd00u
#define LIUQIN_USB1_DWC3_GIC_SPI            133u

#define LIUQIN_USB1_QSCRATCH_BASE           0x0a6f8800u
#define LIUQIN_USB1_QSCRATCH_SIZE           0x00000400u

#define LIUQIN_USB1_HSPHY_BASE              0x088e3000u
#define LIUQIN_USB1_HSPHY_SIZE              0x00000400u

/* Unified QMP USB3/DP Combo PHY MMIO window (sm8450.dtsi:2630) */
#define LIUQIN_USB1_QMPPHY_BASE             0x088e8000u
#define LIUQIN_USB1_QMPPHY_SIZE             0x00003000u
/* Sub-block offsets matching qmp_combo_offsets_v3 (phy-qcom-qmp-combo.c:2047) */
#define LIUQIN_QMP_OFF_COM                  0x0000u
#define LIUQIN_QMP_OFF_USB3_SERDES          0x1000u /* 0x088e9000 */
#define LIUQIN_QMP_USB3_SERDES_BASE         0x088e9000u
#define LIUQIN_QMP_OFF_USB3_TXA             0x1200u
#define LIUQIN_QMP_OFF_USB3_RXA             0x1400u
#define LIUQIN_QMP_OFF_USB3_TXB             0x1600u
#define LIUQIN_QMP_OFF_USB3_RXB             0x1800u
#define LIUQIN_QMP_OFF_USB3_PCS_MISC        0x1a00u
#define LIUQIN_QMP_OFF_USB3_PCS             0x1c00u
#define LIUQIN_QMP_OFF_USB3_PCS_USB         0x1f00u
#define LIUQIN_QMP_OFF_DP_SERDES            0x2000u
#define LIUQIN_QMP_OFF_DP_TXA               0x2200u
#define LIUQIN_QMP_OFF_DP_TXB               0x2600u
#define LIUQIN_QMP_OFF_DP_PHY               0x2a00u

/* MDSS DisplayPort 1.4 controller (sm8450.dtsi:3486) */
#define LIUQIN_MDSS_DP0_BASE                0x0ae90000u
#define LIUQIN_MDSS_DP0_SIZE                0x00001800u
#define LIUQIN_MDSS_DP0_OFF_AHB             0x0000u
#define LIUQIN_MDSS_DP0_OFF_AUX             0x0200u
#define LIUQIN_MDSS_DP0_OFF_LINK            0x0400u
#define LIUQIN_MDSS_DP0_OFF_P0              0x1000u
#define LIUQIN_MDSS_DP0_OFF_P1              0x1400u
#define LIUQIN_MDSS_DP0_MDSS_IRQ            12u

/* GENI I2C5 bus (QUPv3 wrapper 0 SE 5, 100 kHz, hosts FSA4480 & NXP eUSB2) */
#define LIUQIN_I2C5_BASE                    0x00994000u
#define LIUQIN_I2C5_SIZE                    0x00004000u
#define LIUQIN_I2C5_GIC_SPI                 606u
#define LIUQIN_I2C5_CLOCK_HZ                100000u
#define LIUQIN_FSA4480_I2C_ADDR             0x42u
#define LIUQIN_NXP_EUSB2_I2C_ADDR           0x4fu

/* GLINK transport channel shared with BATTMGR on SM8475 ADSP */
#define LIUQIN_USBC_GLINK_CHANNEL           "PMIC_RTR_ADSP_APPS"

/* =========================================================================
 * PMIC GLINK USBC / ALTMODE / UCSI Wire Protocol Constants
 * ========================================================================= */

/* Owner IDs (include/linux/soc/qcom/pmic_glink.h) */
#define LIUQIN_USBC_GLINK_OWNER_BATTMGR     32778u
#define LIUQIN_USBC_GLINK_OWNER_USBC        32779u
#define LIUQIN_USBC_GLINK_OWNER_USBC_PAN    32780u

/* Message types */
#define LIUQIN_USBC_GLINK_TYPE_REQ_RESP     1u
#define LIUQIN_USBC_GLINK_TYPE_NOTIFY       2u

/* Header & frame wire sizes (bytes) */
#define LIUQIN_USBC_GLINK_HDR_SIZE          12u
#define LIUQIN_ALTMODE_WRITE_REQ_SIZE       24u /* 12B hdr + cmd + arg + reserved */
#define LIUQIN_ALTMODE_NOTIFY_SIZE          32u /* 12B hdr + 16B payload + 4B reserved */
#define LIUQIN_ALTMODE_SC8180X_NOTIFY_SIZE  24u /* 12B hdr + notif + 2x reserved */
#define LIUQIN_ALTMODE_PAYLOAD_SIZE         16u
#define LIUQIN_ALTMODE_MAX_PORTS            3u

/* ALTMODE opcodes & WRITE_REQ sub-commands (drivers/soc/qcom/pmic_glink_altmode.c) */
#define LIUQIN_ALTMODE_OP_SC8180X_NOTIFY    0x13u
#define LIUQIN_ALTMODE_OP_WRITE_REQ         0x15u
#define LIUQIN_ALTMODE_OP_NOTIFY_IND        0x16u
#define LIUQIN_ALTMODE_CMD_PAN_EN           0x10u
#define LIUQIN_ALTMODE_CMD_PAN_ACK          0x11u

/* USB-IF / liuqin DisplayPort Alt Mode SVIDs */
#define LIUQIN_USB_TYPEC_DP_SID             0xff01u
#define LIUQIN_USB_TYPEC_DP_SID_ALT         0x040eu

/* SC8280XP / SM8475 payload[8] bitfields */
#define LIUQIN_DPAM_MODE_MASK               0x3fu
#define LIUQIN_DPAM_HPD_STATE_BIT           (1u << 6)
#define LIUQIN_DPAM_HPD_IRQ_BIT             (1u << 7)

/* SC8180X legacy 32-bit notification bitfields */
#define LIUQIN_SC8180X_PORT_MASK            0x000000ffu
#define LIUQIN_SC8180X_ORIENTATION_MASK     0x0000ff00u
#define LIUQIN_SC8180X_MUX_MASK             0x00ff0000u
#define LIUQIN_SC8180X_MODE_MASK            0x3f000000u
#define LIUQIN_SC8180X_HPD_STATE_MASK       0x40000000u
#define LIUQIN_SC8180X_HPD_IRQ_MASK         0x80000000u

/* UCSI over PMIC GLINK (drivers/usb/typec/ucsi/ucsi_glink.c & ucsi.h) */
#define LIUQIN_UCSI_BUF_SIZE                48u
#define LIUQIN_UCSI_OP_READ_BUF             0x11u
#define LIUQIN_UCSI_OP_WRITE_BUF            0x12u
#define LIUQIN_UCSI_OP_NOTIFY_IND           0x13u
#define LIUQIN_UCSI_RECEIVER_UCSI           0x00u

#define LIUQIN_UCSI_READ_REQ_SIZE           12u /* hdr */
#define LIUQIN_UCSI_READ_RESP_SIZE          64u /* 12B hdr + 48B buf + 4B ret_code */
#define LIUQIN_UCSI_WRITE_REQ_SIZE          64u /* 12B hdr + 48B buf + 4B reserved */
#define LIUQIN_UCSI_WRITE_RESP_SIZE         16u /* 12B hdr + 4B ret_code */
#define LIUQIN_UCSI_NOTIFY_IND_SIZE         24u /* 12B hdr + notif + receiver + reserved */

/* UCSI 48-byte buffer offsets (ucsi.h) */
#define LIUQIN_UCSI_OFF_VERSION             0u
#define LIUQIN_UCSI_OFF_CCI                 4u
#define LIUQIN_UCSI_OFF_CONTROL             8u
#define LIUQIN_UCSI_OFF_MESSAGE_IN          16u
#define LIUQIN_UCSI_OFF_MESSAGE_OUT         32u
#define LIUQIN_UCSI_MESSAGE_IN_SIZE         16u
#define LIUQIN_UCSI_MESSAGE_OUT_SIZE        16u

/* UCSI CCI bits */
#define LIUQIN_UCSI_CCI_NOT_SUPPORTED       (1u << 25)
#define LIUQIN_UCSI_CCI_CANCEL_COMPLETE     (1u << 26)
#define LIUQIN_UCSI_CCI_RESET_COMPLETE      (1u << 27)
#define LIUQIN_UCSI_CCI_BUSY                (1u << 28)
#define LIUQIN_UCSI_CCI_ACK_COMPLETE        (1u << 29)
#define LIUQIN_UCSI_CCI_ERROR               (1u << 30)
#define LIUQIN_UCSI_CCI_COMMAND_COMPLETE    (1u << 31)

/* UCSI Commands */
#define LIUQIN_UCSI_CMD_PPM_RESET           0x01u
#define LIUQIN_UCSI_CMD_CANCEL              0x02u
#define LIUQIN_UCSI_CMD_CONNECTOR_RESET     0x03u
#define LIUQIN_UCSI_CMD_ACK_CC_CI           0x04u
#define LIUQIN_UCSI_CMD_SET_NOTIF_ENABLE    0x05u
#define LIUQIN_UCSI_CMD_GET_CAPABILITY      0x06u
#define LIUQIN_UCSI_CMD_GET_CON_CAP         0x07u
#define LIUQIN_UCSI_CMD_SET_UOR             0x09u
#define LIUQIN_UCSI_CMD_SET_PDR             0x0bu
#define LIUQIN_UCSI_CMD_GET_ALTMODES        0x0cu
#define LIUQIN_UCSI_CMD_GET_CON_STATUS      0x12u
#define LIUQIN_UCSI_CMD_GET_ERR_STATUS      0x13u

/* UCSI Connector Status partner flags (bits 21..28 of MESSAGE_IN) */
#define LIUQIN_UCSI_PARTNER_FLAG_USB        (1u << 0)
#define LIUQIN_UCSI_PARTNER_FLAG_ALT_MODE   (1u << 1)
#define LIUQIN_UCSI_PARTNER_FLAG_USB4_GEN3  (1u << 2)
#define LIUQIN_UCSI_PARTNER_FLAG_USB4_GEN4  (1u << 3)

/* =========================================================================
 * FSA4480 (0x42 on i2c5) Silicon Registers (drivers/usb/typec/mux/fsa4480.c)
 * ========================================================================= */

#define LIUQIN_FSA4480_REG_DEVICE_ID        0x00u
#define LIUQIN_FSA4480_REG_SWITCH_SETTINGS  0x04u /* SWITCH_ENABLE in Linux fsa4480.c */
#define LIUQIN_FSA4480_REG_SWITCH_ENABLE    0x04u
#define LIUQIN_FSA4480_REG_SWITCH_CONTROL   0x05u /* SWITCH_SELECT in Linux fsa4480.c */
#define LIUQIN_FSA4480_REG_SWITCH_SELECT    0x05u
#define LIUQIN_FSA4480_REG_SWITCH_STATUS0   0x06u
#define LIUQIN_FSA4480_REG_SWITCH_STATUS1   0x07u
#define LIUQIN_FSA4480_REG_SLOW_L           0x08u
#define LIUQIN_FSA4480_REG_SLOW_R           0x09u
#define LIUQIN_FSA4480_REG_SLOW_MIC         0x0au
#define LIUQIN_FSA4480_REG_SLOW_SENSE       0x0bu
#define LIUQIN_FSA4480_REG_SLOW_GND         0x0cu
#define LIUQIN_FSA4480_REG_DELAY_L_R        0x0du
#define LIUQIN_FSA4480_REG_DELAY_L_MIC      0x0eu
#define LIUQIN_FSA4480_REG_DELAY_L_SENSE    0x0fu
#define LIUQIN_FSA4480_REG_DELAY_L_AGND     0x10u
#define LIUQIN_FSA4480_REG_FUNCTION_ENABLE  0x12u
#define LIUQIN_FSA4480_REG_RESET            0x1eu

/* FSA4480 SWITCH_ENABLE (0x04) bits */
#define LIUQIN_FSA4480_ENABLE_DEVICE        (1u << 7)
#define LIUQIN_FSA4480_ENABLE_SBU           (3u << 5) /* 0x60 */
#define LIUQIN_FSA4480_ENABLE_USB           (3u << 3) /* 0x18 */
#define LIUQIN_FSA4480_ENABLE_SENSE         (1u << 2)
#define LIUQIN_FSA4480_ENABLE_MIC           (1u << 1)
#define LIUQIN_FSA4480_ENABLE_AGND          (1u << 0)

/* FSA4480 SWITCH_SELECT (0x05) bits */
#define LIUQIN_FSA4480_SEL_SBU_REVERSE      (3u << 5) /* 0x60 */
#define LIUQIN_FSA4480_SEL_USB              (3u << 3) /* 0x18 */
#define LIUQIN_FSA4480_SEL_SENSE            (1u << 2)
#define LIUQIN_FSA4480_SEL_MIC              (1u << 1)
#define LIUQIN_FSA4480_SEL_AGND             (1u << 0)

/* FSA4480 FUNCTION_ENABLE (0x12) & timing */
#define LIUQIN_FSA4480_AUTO_JACK_DETECT     (1u << 0)
#define LIUQIN_FSA4480_DELAY_L_AGND_DEFAULT 0x09u
#define LIUQIN_FSA4480_SBU_OFF_DELAY_US     35u
#define LIUQIN_FSA4480_SBU_ON_DELAY_US      15u
#define LIUQIN_FSA4480_RESET_DELAY_US       1000u

/* =========================================================================
 * NXP eUSB2 Repeater (0x4f on i2c5) Silicon Registers
 * (drivers/phy/qualcomm/phy-qcom-i2c-eusb2-repeater.c + sm8475-xiaomi-liuqin.dts)
 * ========================================================================= */

#define LIUQIN_NXP_EUSB2_REG_RESET_CONTROL      0x01u
#define LIUQIN_NXP_EUSB2_REG_LINK_CONTROL1      0x02u
#define LIUQIN_NXP_EUSB2_REG_LINK_CONTROL2      0x03u
#define LIUQIN_NXP_EUSB2_REG_EUSB2_RX_CONTROL   0x04u
#define LIUQIN_NXP_EUSB2_REG_EUSB2_TX_CONTROL   0x05u
#define LIUQIN_NXP_EUSB2_REG_USB2_RX_CONTROL    0x06u
#define LIUQIN_NXP_EUSB2_REG_USB2_TX_CONTROL1   0x07u
#define LIUQIN_NXP_EUSB2_REG_USB2_TX_CONTROL2   0x08u
#define LIUQIN_NXP_EUSB2_REG_USB2_HS_TERM       0x09u
#define LIUQIN_NXP_EUSB2_REG_USB2_TUNE_0A       0x0au /* liuqin DTS override target */
#define LIUQIN_NXP_EUSB2_REG_RAP_SIGNATURE      0x0du
#define LIUQIN_NXP_EUSB2_REG_VDX_CONTROL        0x0eu
#define LIUQIN_NXP_EUSB2_REG_DEVICE_STATUS      0x0fu
#define LIUQIN_NXP_EUSB2_REG_LINK_STATUS        0x10u
#define LIUQIN_NXP_EUSB2_REG_REVISION_ID        0x13u
#define LIUQIN_NXP_EUSB2_REG_CHIP_ID_0          0x14u
#define LIUQIN_NXP_EUSB2_REG_CHIP_ID_1          0x15u
#define LIUQIN_NXP_EUSB2_REG_CHIP_ID_2          0x16u

#define LIUQIN_NXP_EUSB2_RESET_ASSERT           0x01u
#define LIUQIN_NXP_EUSB2_RESET_DEASSERT         0x00u

/* =========================================================================
 * DWC3 + QSCRATCH + QMP Combo PHY + MDSS DP Register Offsets & Bitfields
 * ========================================================================= */

/* Synopsys DWC3 core registers (drivers/usb/dwc3/core.h) */
#define LIUQIN_DWC3_REG_GCTL                    0xc110u
#define LIUQIN_DWC3_REG_GSTS                    0xc118u
#define LIUQIN_DWC3_REG_GSNPSID                 0xc120u
#define LIUQIN_DWC3_REG_GUSB2PHYCFG0            0xc200u
#define LIUQIN_DWC3_REG_GUSB3PIPECTL0           0xc2c0u

#define LIUQIN_DWC3_GCTL_CORESOFTRESET          (1u << 11)
#define LIUQIN_DWC3_GCTL_PRTCAP_SHIFT           12u
#define LIUQIN_DWC3_GCTL_PRTCAP_MASK            (3u << 12)
#define LIUQIN_DWC3_GCTL_PRTCAP_HOST            1u
#define LIUQIN_DWC3_GCTL_PRTCAP_DEVICE          2u
#define LIUQIN_DWC3_GCTL_PRTCAP_OTG             3u
#define LIUQIN_DWC3_GUSB2PHYCFG_PHYSOFTRST      (1u << 31)
#define LIUQIN_DWC3_GUSB2PHYCFG_SUSPHY          (1u << 6)
#define LIUQIN_DWC3_GUSB3PIPECTL_PHYSOFTRST     (1u << 31)
#define LIUQIN_DWC3_GUSB3PIPECTL_SUSPHY         (1u << 17)

/* Qualcomm QSCRATCH wrapper registers (drivers/usb/dwc3/dwc3-qcom.c) */
#define LIUQIN_QSCRATCH_REG_GENERAL_CFG         0x08u
#define LIUQIN_QSCRATCH_REG_HS_PHY_CTRL         0x10u
#define LIUQIN_QSCRATCH_REG_SS_PHY_CTRL         0x30u
#define LIUQIN_QSCRATCH_UTMI_OTG_VBUS_VALID     (1u << 20)
#define LIUQIN_QSCRATCH_SW_SESSVLD_SEL          (1u << 28)
#define LIUQIN_QSCRATCH_LANE0_PWR_PRESENT       (1u << 24)

/* QMP Combo PHY DP_COM (+0x0000) registers (phy-qcom-qmp-dp-com-v3.h) */
#define LIUQIN_QMP_DP_COM_PHY_MODE_CTRL         0x0000u
#define LIUQIN_QMP_DP_COM_SW_RESET              0x0004u
#define LIUQIN_QMP_DP_COM_POWER_DOWN_CTRL       0x0008u
#define LIUQIN_QMP_DP_COM_SWI_CTRL              0x000cu
#define LIUQIN_QMP_DP_COM_TYPEC_CTRL            0x0010u
#define LIUQIN_QMP_DP_COM_TYPEC_PWRDN_CTRL      0x0014u
#define LIUQIN_QMP_DP_COM_RESET_OVRD_CTRL       0x001cu

#define LIUQIN_QMP_MODE_USB3                    (1u << 0)
#define LIUQIN_QMP_MODE_DP                      (1u << 1)
#define LIUQIN_QMP_COM_SW_RESET_BIT             (1u << 0)
#define LIUQIN_QMP_COM_SW_PWRDN_BIT             (1u << 0)
#define LIUQIN_QMP_TYPEC_SW_PORTSELECT_VAL      (1u << 0)
#define LIUQIN_QMP_TYPEC_SW_PORTSELECT_MUX      (1u << 1)
#define LIUQIN_QMP_RST_SW_DPPHY_RESET           (1u << 0)
#define LIUQIN_QMP_RST_SW_DPPHY_RESET_MUX       (1u << 1)
#define LIUQIN_QMP_RST_SW_USB3PHY_RESET         (1u << 2)
#define LIUQIN_QMP_RST_SW_USB3PHY_RESET_MUX     (1u << 3)

/* QMP Combo PHY USB3 PCS (+0x1c00) registers (phy-qcom-qmp-pcs-v6.h) */
#define LIUQIN_QMP_PCS_SW_RESET                 (LIUQIN_QMP_OFF_USB3_PCS + 0x000u)
#define LIUQIN_QMP_PCS_STATUS1                  (LIUQIN_QMP_OFF_USB3_PCS + 0x014u)
#define LIUQIN_QMP_PCS_POWER_DOWN_CONTROL       (LIUQIN_QMP_OFF_USB3_PCS + 0x040u)
#define LIUQIN_QMP_PCS_START_CONTROL            (LIUQIN_QMP_OFF_USB3_PCS + 0x044u)

/* QMP Combo PHY DP PHY (+0x2a00) registers (phy-qcom-qmp-dp-phy.h & v6.h) */
#define LIUQIN_QMP_DP_PHY_PD_CTL                (LIUQIN_QMP_OFF_DP_PHY + 0x018u)
#define LIUQIN_QMP_DP_PHY_MODE                  (LIUQIN_QMP_OFF_DP_PHY + 0x01cu)
#define LIUQIN_QMP_DP_PHY_VCO_DIV               (LIUQIN_QMP_OFF_DP_PHY + 0x070u)
#define LIUQIN_QMP_DP_PHY_STATUS                (LIUQIN_QMP_OFF_DP_PHY + 0x0e4u)

#define LIUQIN_DP_PHY_PD_PWRDN                  0x01u
#define LIUQIN_DP_PHY_PD_AUX_PWRDN              0x04u
#define LIUQIN_DP_PHY_PD_LANE_0_1_PWRDN         0x08u
#define LIUQIN_DP_PHY_PD_LANE_2_3_PWRDN         0x10u
#define LIUQIN_DP_PHY_PD_PLL_PWRDN              0x20u
#define LIUQIN_DP_PHY_PD_CLAMP_EN               0x40u
#define LIUQIN_DP_PHY_MODE_NORMAL               0x5cu
#define LIUQIN_DP_PHY_MODE_REVERSE              0x4cu

/* MDSS DP0 registers relative to LIUQIN_MDSS_DP0_BASE (dp_reg.h) */
#define LIUQIN_DP_REG_HW_VERSION                (LIUQIN_MDSS_DP0_OFF_AHB + 0x000u)
#define LIUQIN_DP_REG_SW_RESET                  (LIUQIN_MDSS_DP0_OFF_AHB + 0x010u)
#define LIUQIN_DP_REG_PHY_CTRL                  (LIUQIN_MDSS_DP0_OFF_AHB + 0x014u)
#define LIUQIN_DP_REG_HPD_CTRL                  (LIUQIN_MDSS_DP0_OFF_AUX + 0x000u)
#define LIUQIN_DP_REG_AUX_CTRL                  (LIUQIN_MDSS_DP0_OFF_AUX + 0x030u)
#define LIUQIN_DP_REG_MAINLINK_CTRL             (LIUQIN_MDSS_DP0_OFF_LINK + 0x000u)
#define LIUQIN_DP_REG_STATE_CTRL                (LIUQIN_MDSS_DP0_OFF_LINK + 0x004u)
#define LIUQIN_DP_REG_CONFIGURATION_CTRL        (LIUQIN_MDSS_DP0_OFF_LINK + 0x008u)
#define LIUQIN_DP_REG_LANE_MAPPING              (LIUQIN_MDSS_DP0_OFF_LINK + 0x038u)
#define LIUQIN_DP_REG_MAINLINK_READY            (LIUQIN_MDSS_DP0_OFF_LINK + 0x040u)

#define LIUQIN_DP_AUX_CTRL_ENABLE               0x01u
#define LIUQIN_DP_MAINLINK_CTRL_ENABLE          0x01u
#define LIUQIN_DP_STATE_CTRL_SEND_VIDEO         0x80u
#define LIUQIN_DP_STATE_CTRL_PUSH_IDLE          0x100u

/* =========================================================================
 * Types, Status Codes, and Data Structures
 * ========================================================================= */

typedef enum {
    LIUQIN_USB_OK                =  0,
    LIUQIN_USB_ERR_NULL          = -1,
    LIUQIN_USB_ERR_BUF_TOO_SMALL = -2,
    LIUQIN_USB_ERR_TRUNCATED     = -3,
    LIUQIN_USB_ERR_BAD_OWNER     = -4,
    LIUQIN_USB_ERR_BAD_TYPE      = -5,
    LIUQIN_USB_ERR_BAD_OPCODE    = -6,
    LIUQIN_USB_ERR_BAD_LENGTH    = -7,
    LIUQIN_USB_ERR_BAD_PORT      = -8,
    LIUQIN_USB_ERR_FW_ERROR      = -9,
    LIUQIN_USB_ERR_UNSUPPORTED   = -10,
    LIUQIN_USB_ERR_INVALID_ARG   = -11,
    LIUQIN_USB_ERR_UNINIT        = -12,
    LIUQIN_USB_ERR_I2C_PREPARE   = -13,
    LIUQIN_USB_ERR_I2C_XFER      = -14,
    LIUQIN_USB_ERR_NO_BANDWIDTH  = -15,
    LIUQIN_USB_ERR_BAD_STATE     = -16,
} LiuqinUsbStatus;

typedef enum {
    LIUQIN_TYPEC_ORIENTATION_NONE    = 0u,
    LIUQIN_TYPEC_ORIENTATION_NORMAL  = 1u,
    LIUQIN_TYPEC_ORIENTATION_REVERSE = 2u,
} LiuqinTypeCOrientation;

/* DisplayPort Alt Mode pin assignments matching pmic_glink_altmode_pin_assignment. */
typedef enum {
    LIUQIN_DP_PIN_NONE = 0u, /* DPAM_HPD_OUT / not in DP Alt Mode */
    LIUQIN_DP_PIN_A    = 1u, /* Legacy 4-lane */
    LIUQIN_DP_PIN_B    = 2u, /* Legacy 2-lane + USB3 */
    LIUQIN_DP_PIN_C    = 3u, /* 4-lane DP */
    LIUQIN_DP_PIN_D    = 4u, /* 2-lane DP + USB 3.0 5 Gbps */
    LIUQIN_DP_PIN_E    = 5u, /* 4-lane DP (cable) */
    LIUQIN_DP_PIN_F    = 6u, /* Legacy 2-lane + USB3 */
} LiuqinDpPinAssignment;

typedef enum {
    LIUQIN_USB_ROLE_NONE   = 0u,
    LIUQIN_USB_ROLE_HOST   = 1u,
    LIUQIN_USB_ROLE_DEVICE = 2u,
} LiuqinUsbDataRole;

typedef enum {
    LIUQIN_USB_PWR_SINK   = 0u,
    LIUQIN_USB_PWR_SOURCE = 1u,
} LiuqinUsbPowerRole;

typedef enum {
    LIUQIN_UCSI_PARTNER_NONE          = 0u,
    LIUQIN_UCSI_PARTNER_DFP           = 1u,
    LIUQIN_UCSI_PARTNER_UFP           = 2u,
    LIUQIN_UCSI_PARTNER_CABLE         = 3u,
    LIUQIN_UCSI_PARTNER_CABLE_AND_UFP = 4u,
    LIUQIN_UCSI_PARTNER_DEBUG         = 5u,
    LIUQIN_UCSI_PARTNER_AUDIO         = 6u,
} LiuqinUcsiPartnerType;

typedef enum {
    LIUQIN_ALTMODE_EVT_NONE      = 0u,
    LIUQIN_ALTMODE_EVT_WRITE_ACK = 1u,
    LIUQIN_ALTMODE_EVT_NOTIFY    = 2u,
} LiuqinAltmodeEventKind;

typedef struct {
    LiuqinAltmodeEventKind kind;
    uint32_t owner;
    uint32_t opcode;
    uint8_t port;
    uint16_t svid;
    LiuqinTypeCOrientation orientation;
    LiuqinDpPinAssignment dp_pin;
    bool is_dp;
    bool safe_mode;       /* mode == 0xff (DPAM_HPD_OUT) */
    bool hpd_state;
    bool hpd_irq;
    bool dp_connected;    /* is_dp && !safe_mode && hpd_state */
    bool dp_connect_edge; /* true only on disconnect <-> connect transition */
} LiuqinAltmodeEvent;

typedef enum {
    LIUQIN_UCSI_EVT_NONE       = 0u,
    LIUQIN_UCSI_EVT_READ_RESP  = 1u,
    LIUQIN_UCSI_EVT_WRITE_RESP = 2u,
    LIUQIN_UCSI_EVT_NOTIFY_IND = 3u,
} LiuqinUcsiEventKind;

typedef struct {
    uint32_t raw;
    uint8_t connector_change;
    uint8_t data_length;
    bool not_supported;
    bool cancel_complete;
    bool reset_complete;
    bool busy;
    bool ack_complete;
    bool error;
    bool command_complete;
} LiuqinUcsiCci;

typedef struct {
    uint16_t status_change;
    uint8_t pwr_opmode;
    bool connected;
    LiuqinUsbPowerRole pwr_role;
    uint8_t partner_flags;
    LiuqinUcsiPartnerType partner_type;
    uint32_t rdo;
    uint8_t bc_status;
    LiuqinUsbDataRole raw_data_role;
    LiuqinUsbDataRole effective_data_role;
    bool audio_accessory;
} LiuqinUcsiConnectorStatus;

typedef struct {
    uint16_t version;
    LiuqinUcsiCci cci;
    uint64_t control;
    uint8_t message_in[LIUQIN_UCSI_MESSAGE_IN_SIZE];
    uint8_t message_out[LIUQIN_UCSI_MESSAGE_OUT_SIZE];
    uint8_t raw[LIUQIN_UCSI_BUF_SIZE];
} LiuqinUcsiBuffer;

typedef struct {
    LiuqinUcsiEventKind kind;
    uint32_t fw_ret_code;
    uint32_t notify_value;
    uint32_t notify_receiver;
    LiuqinUcsiBuffer buf;
} LiuqinUcsiEvent;

/* Delay and register MMIO callbacks (zero OS dependency). */
typedef void (*LiuqinUsbDelayUsFn)(void *ctx, uint32_t us);

typedef struct {
    uint32_t (*read)(void *ctx, uint32_t reg);
    void (*write)(void *ctx, uint32_t reg, uint32_t value);
    void *ctx;
} LiuqinUsbMmioIo;

/* FSA4480 Type-C SBU/AUX & Audio Mux state. */
typedef enum {
    LIUQIN_FSA4480_MODE_SAFE_USB        = 0u,
    LIUQIN_FSA4480_MODE_DP_ONLY         = 1u, /* Pin C / E (4-lane DP + SBU) */
    LIUQIN_FSA4480_MODE_DP_AND_USB      = 2u, /* Pin D / F (2-lane DP + USB + SBU) */
    LIUQIN_FSA4480_MODE_AUDIO_ACCESSORY = 3u, /* Analog headset + auto jack detect */
} LiuqinFsa4480Mode;

typedef struct {
    GeniI2c *i2c;
    LiuqinUsbDelayUsFn delay_us;
    void *delay_ctx;
    uint8_t i2c_addr;
    uint8_t device_id;
    uint8_t vendor_id;
    uint8_t version_id;
    uint8_t rev_id;
    uint8_t cur_enable;
    uint8_t cur_select;
    uint8_t last_status0;
    uint8_t last_status1;
    LiuqinFsa4480Mode mode;
    LiuqinTypeCOrientation orientation;
    bool swap_sbu_lanes;
    bool initialized;
    uint32_t switch_count;
    uint32_t bbm_count; /* Break-before-make SBU disable-before-switch cycles */
    uint32_t reset_count;
} LiuqinFsa4480;

/* NXP eUSB2 Repeater (0x4f) register-value override pair & state. */
typedef struct {
    uint8_t reg;
    uint8_t value;
} LiuqinEusb2RegPair;

typedef struct {
    GeniI2c *i2c;
    LiuqinUsbDelayUsFn delay_us;
    void *delay_ctx;
    uint8_t i2c_addr;
    uint8_t revision_id;
    uint8_t chip_id[3];
    uint8_t device_status;
    LiuqinUsbDataRole tuned_role;
    bool initialized;
    uint32_t reg_writes;
    uint32_t reset_count;
} LiuqinNxpEusb2;

/* High-level USB-C / QMP Combo PHY / DP 1.4 operating topology. */
typedef enum {
    LIUQIN_USBC_TOPO_DISCONNECTED    = 0u,
    LIUQIN_USBC_TOPO_USB_ONLY        = 1u, /* 4-lane USB3 pipe, 0 DP lanes */
    LIUQIN_USBC_TOPO_COMBO_PIN_D     = 2u, /* 2-lane USB3 5 Gbps + 2-lane DP 1.4 */
    LIUQIN_USBC_TOPO_DP_4LANE        = 3u, /* 0 USB3 SS lanes + 4-lane DP 1.4 */
    LIUQIN_USBC_TOPO_AUDIO_ACCESSORY = 4u, /* Analog audio headset */
} LiuqinUsbCTopology;

/* DisplayPort 1.4 link rates (symbol clock in kHz). */
typedef enum {
    LIUQIN_DP_RATE_NONE = 0u,
    LIUQIN_DP_RATE_RBR  = 162000u, /* 1.62 Gbps/lane (DPCD 0x06) */
    LIUQIN_DP_RATE_HBR  = 270000u, /* 2.70 Gbps/lane (DPCD 0x0a) */
    LIUQIN_DP_RATE_HBR2 = 540000u, /* 5.40 Gbps/lane (DPCD 0x14) */
    LIUQIN_DP_RATE_HBR3 = 810000u, /* 8.10 Gbps/lane (DPCD 0x1e) */
} LiuqinDpLinkRate;

typedef struct {
    uint32_t width;
    uint32_t height;
    uint32_t refresh_hz;
    uint32_t pixel_clock_khz;
    uint8_t bpp;          /* Uncompressed bits per pixel (18, 24, 30) */
    uint16_t dsc_bpp_x16; /* 0 = uncompressed; non-zero = DSC target bpp * 16 (e.g. 128 = 8.0 bpp) */
} LiuqinDpVideoMode;

typedef struct {
    LiuqinDpLinkRate link_rate;
    uint8_t dpcd_link_bw;     /* 0x06 / 0x0a / 0x14 / 0x1e */
    uint8_t lane_count;       /* 1, 2, or 4 */
    uint8_t qmp_vco_div;      /* QSERDES_V6_DP_PHY_VCO_DIV: RBR=1, HBR=1, HBR2=2, HBR3=0 */
    uint64_t required_kbps;
    uint64_t effective_kbps;
    uint32_t mvid;
    uint32_t nvid;
    uint32_t tu_size;
    uint32_t tu_valid_symbols;
} LiuqinDpLinkConfig;

/* Unified SM8475 DWC3 + QMP Combo PHY + MDSS DP + I2C5 Sequencer. */
typedef struct {
    bool initialized;
    bool default_role_host; /* liuqin DTS role-switch-default-mode = "host" */
    bool has_i2c5;

    GeniI2c i2c5;
    LiuqinFsa4480 fsa4480;
    LiuqinNxpEusb2 eusb2;

    LiuqinUsbMmioIo dwc3_io;
    LiuqinUsbMmioIo qscratch_io;
    LiuqinUsbMmioIo qmp_io;
    LiuqinUsbMmioIo dp_io;

    LiuqinUsbDelayUsFn delay_us;
    void *delay_ctx;

    /* Live port & PHY state */
    LiuqinUsbCTopology topology;
    LiuqinTypeCOrientation orientation;
    LiuqinTypeCOrientation qmp_latched_orientation; /* Preserved on NONE to avoid xHCI reset */
    LiuqinUsbDataRole usb_role;
    LiuqinDpPinAssignment dp_pin;
    uint8_t usb3_lanes;
    uint8_t dp_lanes;
    bool hpd_high;
    bool dp_mainlink_active;
    bool dp_phy_powered;
    LiuqinDpLinkConfig active_dp_link;

    /* Telemetry & safety audit counters */
    uint32_t teardown_count;
    uint32_t reconfig_count;
    uint32_t role_switch_count;
    uint32_t hpd_edge_count;
    bool teardown_before_reconfig_ok;
} LiuqinUsbDpSequencer;

/* =========================================================================
 * PMIC GLINK ALTMODE & UCSI Codec API
 * ========================================================================= */

int liuqin_altmode_build_pan_enable(uint8_t *buf, size_t cap, uint32_t owner_id, size_t *out_len);
int liuqin_altmode_build_pan_ack(uint8_t *buf, size_t cap, uint32_t owner_id,
                                 uint32_t port, size_t *out_len);
int liuqin_altmode_parse_frame(const uint8_t *buf, size_t len, bool *in_out_dp_connected,
                               LiuqinAltmodeEvent *out_evt);

int liuqin_ucsi_build_read_buf_req(uint8_t *buf, size_t cap, size_t *out_len);
int liuqin_ucsi_build_write_buf_req(uint8_t *buf, size_t cap, size_t ucsi_offset,
                                    const uint8_t *payload, size_t payload_len,
                                    size_t *out_len);
int liuqin_ucsi_build_control_cmd(uint8_t *buf, size_t cap, uint64_t control_cmd, size_t *out_len);
int liuqin_ucsi_parse_frame(const uint8_t *buf, size_t len, LiuqinUcsiEvent *out_evt);
void liuqin_ucsi_decode_cci(uint32_t raw_cci, LiuqinUcsiCci *out_cci);
int liuqin_ucsi_decode_connector_status(const uint8_t message_in[LIUQIN_UCSI_MESSAGE_IN_SIZE],
                                        bool default_host_on_none,
                                        LiuqinUcsiConnectorStatus *out_status);

/* =========================================================================
 * FSA4480 (0x42) & NXP eUSB2 Repeater (0x4f) GeniI2c Driver API
 * ========================================================================= */

int liuqin_fsa4480_init(LiuqinFsa4480 *fsa, GeniI2c *i2c, uint8_t i2c_addr,
                        bool swap_sbu_lanes, LiuqinUsbDelayUsFn delay_us, void *delay_ctx);
int liuqin_fsa4480_set_route(LiuqinFsa4480 *fsa, LiuqinFsa4480Mode mode,
                             LiuqinTypeCOrientation orientation);
int liuqin_fsa4480_reset(LiuqinFsa4480 *fsa);

int liuqin_eusb2_init(LiuqinNxpEusb2 *rptr, GeniI2c *i2c, uint8_t i2c_addr,
                      LiuqinUsbDelayUsFn delay_us, void *delay_ctx);
int liuqin_eusb2_soft_reset(LiuqinNxpEusb2 *rptr);
int liuqin_eusb2_apply_overrides(LiuqinNxpEusb2 *rptr, const LiuqinEusb2RegPair *pairs,
                                 size_t count);
int liuqin_eusb2_set_role(LiuqinNxpEusb2 *rptr, LiuqinUsbDataRole role);

/* =========================================================================
 * DP 1.4 Bandwidth / Link Training & SM8475 Lane-Split Sequencer API
 * ========================================================================= */

uint64_t liuqin_dp_effective_bandwidth_kbps(LiuqinDpLinkRate rate, uint8_t lanes);
uint64_t liuqin_dp_required_bandwidth_kbps(const LiuqinDpVideoMode *mode);
uint8_t liuqin_dp_rate_to_dpcd(LiuqinDpLinkRate rate);
uint8_t liuqin_dp_rate_to_qmp_vco_div(LiuqinDpLinkRate rate);
int liuqin_dp_select_link_config(const LiuqinDpVideoMode *mode,
                                 uint8_t max_phy_lanes,
                                 uint8_t sink_max_lanes,
                                 LiuqinDpLinkRate sink_max_rate,
                                 LiuqinDpLinkConfig *out_cfg);
int liuqin_dp_link_train_step_down(const LiuqinDpLinkConfig *current_cfg,
                                   uint64_t min_required_kbps,
                                   LiuqinDpLinkConfig *out_next_cfg);

LiuqinUsbCTopology liuqin_usbc_resolve_topology(const LiuqinAltmodeEvent *alt_evt,
                                                const LiuqinUcsiConnectorStatus *ucsi_status);

int liuqin_usbdp_seq_init(LiuqinUsbDpSequencer *seq,
                          const GeniIo *i2c5_io,
                          const LiuqinUsbMmioIo *dwc3_io,
                          const LiuqinUsbMmioIo *qscratch_io,
                          const LiuqinUsbMmioIo *qmp_io,
                          const LiuqinUsbMmioIo *dp_io,
                          bool swap_sbu_lanes,
                          bool default_role_host,
                          LiuqinUsbDelayUsFn delay_us,
                          void *delay_ctx);

int liuqin_usbdp_seq_apply(LiuqinUsbDpSequencer *seq,
                           LiuqinUsbCTopology target_topology,
                           LiuqinTypeCOrientation target_orientation,
                           LiuqinUsbDataRole target_usb_role,
                           bool hpd_high);

int liuqin_usbdp_seq_configure_dp_mode(LiuqinUsbDpSequencer *seq,
                                       const LiuqinDpVideoMode *mode,
                                       uint8_t sink_max_lanes,
                                       LiuqinDpLinkRate sink_max_rate,
                                       LiuqinDpLinkConfig *out_cfg);

int liuqin_usbdp_seq_handle_altmode(LiuqinUsbDpSequencer *seq,
                                    const LiuqinAltmodeEvent *evt,
                                    LiuqinUsbDataRole usb_role);

int liuqin_usbdp_seq_disconnect(LiuqinUsbDpSequencer *seq);

/* =========================================================================
 * Driver Facade Snapshot & Entry Points (LiuqinUsbDpDriver.cpp)
 * ========================================================================= */

typedef struct {
    bool initialized;
    bool has_i2c5;
    LiuqinUsbCTopology topology;
    LiuqinTypeCOrientation orientation;
    LiuqinUsbDataRole usb_role;
    LiuqinDpPinAssignment dp_pin;
    uint8_t usb3_lanes;
    uint8_t dp_lanes;
    bool hpd_high;
    bool dp_phy_powered;
    bool dp_mainlink_active;
    uint32_t dp_link_rate_khz;
    uint8_t dp_active_lanes;
    uint8_t fsa4480_device_id;
    uint8_t fsa4480_switch_enable;
    uint8_t fsa4480_switch_select;
    uint8_t eusb2_revision_id;
    uint32_t glink_altmode_frames;
    uint32_t glink_ucsi_frames;
    uint32_t teardown_count;
    uint32_t reconfig_count;
    uint32_t role_switch_count;
} LiuqinUsbDpSnapshot;

int liuqin_usb_dp_start(bool default_role_host);
int liuqin_usb_dp_feed_glink(const uint8_t *frame, size_t len);
int liuqin_usb_dp_set_dp_mode(const LiuqinDpVideoMode *mode,
                              uint8_t sink_max_lanes,
                              LiuqinDpLinkRate sink_max_rate,
                              LiuqinDpLinkConfig *out_cfg);
int liuqin_usb_dp_disconnect(void);
int liuqin_usb_dp_snapshot(LiuqinUsbDpSnapshot *out);

#ifndef KERNEL
int liuqin_usb_dp_host_init(const GeniIo *i2c5_io,
                            const LiuqinUsbMmioIo *dwc3_io,
                            const LiuqinUsbMmioIo *qscratch_io,
                            const LiuqinUsbMmioIo *qmp_io,
                            const LiuqinUsbMmioIo *dp_io,
                            bool swap_sbu_lanes,
                            bool default_role_host,
                            LiuqinUsbDelayUsFn delay_us,
                            void *delay_ctx);
#endif

#ifdef __cplusplus
}
#endif

#endif /* LIUQIN_USB_TYPEC_H */
